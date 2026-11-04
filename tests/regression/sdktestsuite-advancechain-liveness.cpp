/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace TSDKTestSuiteAdvanceChainLiveness {

namespace {

/// Outcome of a blocking call executed on a watchdog thread.
struct BoundedCall {
  bool finished = false; ///< The call returned (or threw) before the watchdog deadline.
  bool threw = false;    ///< The call reported a failure through an exception.
  std::string what;      ///< Exception message, when `threw` is set.
};

/**
 * Run `fn` on a detached thread and wait at most `timeoutMs` for it to finish.
 *
 * The pre-fix `advanceChain()` spins forever when a transaction is never
 * included (or when the local node refuses the dispatch), so a plain call would
 * hang the whole Catch2 process and only produce a runner timeout. Waiting on a
 * watchdog instead turns that hang into an explicit, attributable oracle
 * failure: `finished == false` means the helper never returned.
 *
 * The watchdog intentionally leaks the thread and the shared state when the call
 * never returns, so the test can report the defect instead of blocking.
 */
template <typename Fn>
BoundedCall runBounded(Fn fn, const uint64_t timeoutMs) {
  auto state = std::make_shared<BoundedCall>();
  auto mutex = std::make_shared<std::mutex>();
  auto cv = std::make_shared<std::condition_variable>();
  auto done = std::make_shared<bool>(false);

  std::thread([state, mutex, cv, done, fn]() {
    BoundedCall local;
    try {
      fn();
    } catch (const std::exception& error) {
      local.threw = true;
      local.what = std::string(error.what());
    } catch (...) {
      local.threw = true;
      local.what = std::string("non-std exception");
    }
    local.finished = true;
    {
      std::lock_guard<std::mutex> lock(*mutex);
      *state = local;
      *done = true;
    }
    cv->notify_all();
  }).detach();

  std::unique_lock<std::mutex> lock(*mutex);
  cv->wait_for(lock, std::chrono::milliseconds(timeoutMs), [&done] { return *done; });
  return *state;
}

} // namespace

/**
 * Rejected send fixture (fully local and deterministic): a CometBFT driver that
 * is not RUNNING cannot queue a transaction, so `Comet::sendTransaction()`
 * returns 0. Only the Comet driver is stopped; stopping the whole
 * `Blockchain` would reset the State and turn this into a preflight rejection
 * instead of a dispatch rejection.
 *
 * The helper must surface that as a dispatch failure instead of inserting a
 * pending hash and waiting forever for a block that can never contain the
 * transaction.
 */
TEST_CASE("advanceChain reports a rejected dispatch instead of waiting for a block",
          "[sdktestsuite-advancechain-liveness]") {
  std::shared_ptr<SDKTestSuite> sdk(new SDKTestSuite(SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessRejectedDispatch")));
  const TestAccount owner = sdk->getChainOwnerAccount();
  const Address recipient = TestAccount::newRandomAccount().address;
  // Build the transaction while the node is still usable, then stop the local
  // CometBFT driver: this is a fully local, deterministic "send is rejected"
  // fixture.
  TxBlock tx = sdk->createNewTx(owner, recipient, uint256_t(1));
  (void) sdk->getComet().stop();

  const BoundedCall call = runBounded([sdk, tx]() { sdk->advanceChain({tx}); }, 10000);
  REQUIRE(call.finished); // Pre-fix: unbounded wait, never returns.
  REQUIRE(call.threw);    // A transaction that was never dispatched cannot be "included".
  REQUIRE(call.what.find("failed to dispatch") != std::string::npos);
}

/**
 * No-inclusion fixture: nothing can ever be included once the local node is
 * stopped. The helper must bound the wait and fail with a clear outcome; the
 * pre-fix code spins forever on `while (true)` and only the watchdog reveals
 * it.
 */
TEST_CASE("advanceChain bounds an empty-chain wait with a clear timeout",
          "[sdktestsuite-advancechain-liveness]") {
  std::shared_ptr<SDKTestSuite> sdk(new SDKTestSuite(SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessNoInclusion")));
  sdk->stop(); // No block can arrive: inclusion is impossible.

  const BoundedCall call = runBounded([sdk]() { sdk->advanceChain({}); }, 30000);
  REQUIRE(call.finished); // Pre-fix: unbounded spin.
  REQUIRE(call.threw);    // Must not report success for a chain that never advanced.
  REQUIRE(call.what.find("timed out") != std::string::npos);
}

/**
 * Early inclusion callback fixture: re-passing a transaction whose receipt was
 * already recorded by `incomingBlock()` simulates the inclusion callback racing
 * ahead of registration. The recorded receipt is authoritative evidence that
 * the transaction was already included, so it must be reused instead of being
 * re-validated against a state where its nonce has already been consumed (which
 * the pre-fix code does, throwing "is invalid").
 */
TEST_CASE("advanceChain reuses a receipt recorded before registration",
          "[sdktestsuite-advancechain-liveness]") {
  const TestAccount recipient = TestAccount::newRandomAccount();
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessIdempotent", {recipient});
  const TestAccount owner = sdk.getChainOwnerAccount();

  const uint256_t balanceBefore = sdk.getNativeBalance(recipient.address);
  TxBlock tx = sdk.createNewTx(owner, recipient.address, uint256_t(1));
  sdk.advanceChain({tx});
  REQUIRE(sdk.getNativeBalance(recipient.address) == balanceBefore + uint256_t(1));

  const BoundedCall call = runBounded([&sdk, tx]() { sdk.advanceChain({tx}); }, 10000);
  REQUIRE(call.finished);    // Pre-fix: throws "is invalid" immediately.
  REQUIRE_FALSE(call.threw); // Fixed: receipt reused, no re-validation/re-dispatch.
  // The transaction was not executed a second time.
  REQUIRE(sdk.getNativeBalance(recipient.address) == balanceBefore + uint256_t(1));
}

/**
 * Preflight rejection fixture: both transactions are built while the owner nonce
 * is still N, so `stale` shares the nonce that `first` consumes. Validating
 * `stale` against the advanced state fails before any dispatch, which must stay
 * distinguishable from the dispatch failure and timeout outcomes above.
 */
TEST_CASE("advanceChain reports preflight rejection before dispatch",
          "[sdktestsuite-advancechain-liveness]") {
  const TestAccount recipientA = TestAccount::newRandomAccount();
  const TestAccount recipientB = TestAccount::newRandomAccount();
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessPreflight", {recipientA, recipientB});
  const TestAccount owner = sdk.getChainOwnerAccount();

  TxBlock first = sdk.createNewTx(owner, recipientA.address, uint256_t(1));
  TxBlock stale = sdk.createNewTx(owner, recipientB.address, uint256_t(1));
  REQUIRE(first.hash() != stale.hash());

  sdk.advanceChain({first});

  const BoundedCall call = runBounded([&sdk, stale]() { sdk.advanceChain({stale}); }, 10000);
  REQUIRE(call.finished);
  REQUIRE(call.threw);
  REQUIRE(call.what.find("is invalid") != std::string::npos); // Preflight rejection.
  REQUIRE(call.what.find("failed to dispatch") == std::string::npos);
  REQUIRE(call.what.find("timed out") == std::string::npos);
}

#if defined(SDKTESTSUITE_ADVANCE_CHAIN_STATUS_API)
/**
 * Inclusion/execution status is exposed separately from the compatibility
 * `advanceChain()` contract: a caller can tell "included and executed" apart from
 * "included but failed" using the per-transaction receipt, while the plain
 * `advanceChain()` keeps returning normally for the same transactions.
 */
TEST_CASE("advanceChainWithStatus reports inclusion and execution separately",
          "[sdktestsuite-advancechain-liveness]") {
  const TestAccount recipient = TestAccount::newRandomAccount();
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessStatus", {recipient});
  const TestAccount owner = sdk.getChainOwnerAccount();

  const uint256_t balanceBefore = sdk.getNativeBalance(recipient.address);
  TxBlock tx = sdk.createNewTx(owner, recipient.address, uint256_t(1));

  // The compatibility helper must keep its historical behavior for a normal,
  // successfully executed transaction.
  sdk.advanceChain({tx});
  REQUIRE(sdk.getNativeBalance(recipient.address) == balanceBefore + uint256_t(1));

  // The status API must report inclusion and execution separately, with the
  // receipt (height, gas used, execution code) attached.
  TxBlock second = sdk.createNewTx(owner, recipient.address, uint256_t(1));
  const std::vector<SDKTestSuite::AdvanceChainTxResult> results =
    sdk.advanceChainWithStatus({second});
  REQUIRE(results.size() == 1);
  REQUIRE(results[0].hash == Utils::sha3(second.rlpSerialize()));
  REQUIRE(results[0].status == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);
  REQUIRE(results[0].height > 0);
  REQUIRE(results[0].code == 0);
  REQUIRE(results[0].gasUsed >= 0);
  REQUIRE(sdk.getNativeBalance(recipient.address) == balanceBefore + uint256_t(2));
}

/**
 * Included-failure fixture (fully local and deterministic): a contract creation
 * whose init code is `PUSH1 0, PUSH1 0, REVERT`. `validateTransaction()` does not
 * simulate execution, so the transaction is dispatched and included, and the
 * block carries a non-zero CometExecTxResult code. The status API must report
 * that as an included execution failure, distinct from both a successful
 * inclusion and a non-inclusion, while the compatibility `advanceChain()` keeps
 * its historical non-throwing contract for an included transaction.
 */
TEST_CASE("advanceChainWithStatus reports an included execution failure",
          "[sdktestsuite-advancechain-liveness][sdktestsuite-advancechain-liveness-included-failed]") {
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessIncludedFailed");
  const TestAccount owner = sdk.getChainOwnerAccount();

  // 0x6000 0x6000 0xfd: PUSH1 0, PUSH1 0, REVERT -> execution fails, tx is still included.
  const Bytes revertingInitCode = Hex::toBytes("0x60006000fd");
  TxBlock revertingTx(
    Address(), owner.address, revertingInitCode,
    sdk.getOptions().getChainID(),
    sdk.getState().getNativeNonce(owner.address),
    uint256_t(0),
    uint256_t(1000000000),
    uint256_t(1000000000),
    uint256_t(100000),
    owner.privKey
  );

  // The compatibility helper must not throw for a transaction that was included,
  // even though its execution failed.
  const BoundedCall call = runBounded([&sdk, revertingTx]() {
    sdk.advanceChain({revertingTx});
  }, 15000);
  REQUIRE(call.finished);
  REQUIRE_FALSE(call.threw);

  // The status API exposes the inclusion separately from the failed execution.
  TxBlock second(
    Address(), owner.address, revertingInitCode,
    sdk.getOptions().getChainID(),
    sdk.getState().getNativeNonce(owner.address),
    uint256_t(0),
    uint256_t(1000000000),
    uint256_t(1000000000),
    uint256_t(100000),
    owner.privKey
  );
  const std::vector<SDKTestSuite::AdvanceChainTxResult> results =
    sdk.advanceChainWithStatus({second});
  REQUIRE(results.size() == 1);
  REQUIRE(results[0].hash == Utils::sha3(second.rlpSerialize()));
  REQUIRE(results[0].status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
  REQUIRE(results[0].height > 0);
  REQUIRE(results[0].code != 0);
}

/**
 * Callback-before-registration fixture: the inclusion receipt for the
 * transaction is recorded before `advanceChain()` ever sees it, exactly as
 * `incomingBlock()` would if the inclusion callback won the race against
 * registration. The helper must reuse that receipt instead of dispatching (and
 * re-validating) a transaction that is already included. Reuse is observable
 * behaviorally: the transaction is never dispatched or executed, so neither the
 * recipient balance nor the owner nonce changes.
 */
TEST_CASE("advanceChain reuses a receipt injected before dispatch",
          "[sdktestsuite-advancechain-liveness][sdktestsuite-advancechain-liveness-ordering]") {
  const TestAccount recipient = TestAccount::newRandomAccount();
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
    "testAdvanceChainLivenessOrdering", {recipient});
  const TestAccount owner = sdk.getChainOwnerAccount();

  const uint256_t balanceBefore = sdk.getNativeBalance(recipient.address);
  TxBlock tx = sdk.createNewTx(owner, recipient.address, uint256_t(1));
  const Hash txHash = Utils::sha3(tx.rlpSerialize());
  const uint64_t nonceBefore = sdk.getNativeNonce(owner.address);

  // Inclusion callback races ahead of registration: record the receipt first.
  sdk.recordAdvanceChainReceiptForTest(txHash, 7, 21000, 0);

  const BoundedCall call = runBounded([&sdk, tx]() { sdk.advanceChain({tx}); }, 10000);
  REQUIRE(call.finished);
  REQUIRE_FALSE(call.threw);
  // Receipt reused: no dispatch, no execution, no state change.
  REQUIRE(sdk.getNativeBalance(recipient.address) == balanceBefore);
  REQUIRE(sdk.getNativeNonce(owner.address) == nonceBefore);
}
#endif // SDKTESTSUITE_ADVANCE_CHAIN_STATUS_API

} // namespace TSDKTestSuiteAdvanceChainLiveness
