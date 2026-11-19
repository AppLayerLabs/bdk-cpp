/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the isolation of consensus proposals.
//
// CometBFT's ProcessProposal path (`Blockchain::validateBlockProposal`) must be a
// deterministic read of the canonical State plus a call-local proposal model. It must
// never read, remove from, or set an eject flag on the real `State::mempoolModel_`,
// because that model belongs to local CheckTx replacement/ejection policy and to
// proposer selection. A PrepareProposal/RPC preflight, or a proposal that simply
// disagrees with the local mempool, must therefore not poison a later ProcessProposal
// or a later CheckTx recheck.
//
// The proposal model must also track, per sender, the next expected proposal nonce and
// the cumulative reserved cost, so that within one proposal:
//   - the nonce sequence is contiguous from the canonical account nonce,
//   - at most one transaction occupies each nonce (an exact-byte duplicate or a distinct
//     replacement at an already-used nonce is rejected), and
//   - the cumulative `value + gasLimit * fixedPrice` stays within the balance.
//
// Every vector below is built through the real product `TxBlock` constructor and
// serialized with `rlpSerialize()`, and every decision is driven through the real
// `Blockchain::checkTx` / `Blockchain::validateBlockProposal` entry points. The file
// is byte-identical for the old code and must fail there because
// the baseline (a) lets two transactions share one proposal nonce, and (b) ejects an
// already-CheckTx-admitted transaction from the real mempool model when a proposal
// disagrees with it.
//
// This file uses no network: the `Blockchain` objects are
// constructed directly (without `start()`), so no socket, HTTP, P2P or CometBFT
// endpoint runs.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/ecdsa.h"
#include "utils/hex.h"
#include "utils/tx.h"

#include <optional>
#include <string>
#include <vector>

namespace {

constexpr uint64_t fixedPrice = 2'500'000'000ULL;

// A balance large enough that per-transaction and cumulative cost checks only fire
// when the test deliberately wants them to (each probe transaction costs 21016).
const uint256_t& fundedBalance() {
  static const uint256_t value = 1'000'000'000'000'000'000ULL;
  return value;
}

struct TestSigner {
  PrivKey priv;
  Address address;
};

TestSigner accountFor(uint8_t index) {
  Bytes keyBytes(32, 0);
  keyBytes[31] = index;
  PrivKey priv = Hash(keyBytes);
  return TestSigner{priv, Secp256k1::toAddress(Secp256k1::toUPub(priv))};
}

const Address& recipient() {
  static const Address address(
    Hex::toBytes("1234567890123456789012345678901234567890"));
  return address;
}

// Build a signed type-2 envelope through the product constructor and return its
// canonical RLP bytes. `gasLimit` is chosen so the type-2 intrinsic cost is exactly
// the limit (21000 base + 16 per nonzero calldata byte).
Bytes makeRaw(
  const TestSigner& from, const uint256_t& nonce, const Bytes& data,
  const uint64_t chainId, const uint256_t& gasLimit, const uint256_t& maxFeePerGas
) {
  TxBlock tx(
    std::optional<Address>(recipient()), from.address, data, chainId, nonce,
    uint256_t(0), uint256_t(0), maxFeePerGas, gasLimit, from.priv, {});
  return tx.rlpSerialize();
}

// The exact type-2 intrinsic boundary for one nonzero calldata byte.
const uint256_t& oneByteGas() {
  static const uint256_t value = 21016;
  return value;
}

bool propose(Blockchain& blockchain, const std::vector<Bytes>& txs) {
  CometBlock block;
  block.height = 10;
  block.timeNanos = 1700000000000000000ULL;
  block.hash = Bytes(32, 0x11);
  block.txs = txs;
  // The last entry is the mandatory 32-byte random hash, not a transaction.
  block.txs.push_back(Bytes(32, 0x42));
  bool accept = false;
  blockchain.validateBlockProposal(block, accept);
  return accept;
}

bool checkTx(Blockchain& blockchain, const Bytes& raw, bool recheck) {
  int64_t gasWanted = 0;
  bool accept = false;
  blockchain.checkTx(raw, recheck, gasWanted, accept);
  return accept;
}

// ProcessProposal must never create local-mempool entries for transactions it reads.
void requireNoRealMempoolEntries(Blockchain& blockchain, const std::vector<Bytes>& txs) {
  for (const Bytes& raw : txs) {
    REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(raw)) == nullptr);
  }
}

void requireCanonicalStateUnchanged(
  State& state, const Address& sender, const uint256_t& balance, uint64_t nonce,
  uint64_t height
) {
  REQUIRE(state.getNativeBalance(sender) == balance);
  REQUIRE(state.getNativeNonce(sender) == nonce);
  REQUIRE(state.getHeight() == height);
}

} // namespace

// Two distinct transactions may not occupy the same proposal nonce. The baseline
// skips its call-local sequence check whenever `txNonce == accNonce`, so it accepts
// both and returns `accept == true`.
TEST_CASE("Proposal rejects two distinct transactions at one nonce",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-duplicate-nonce]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationDupNonce");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(1);
  state.setBalance(sender.address, fundedBalance());
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Bytes txB = makeRaw(sender, uint256_t(0), Bytes{0x02},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Bytes txBNext = makeRaw(sender, uint256_t(1), Bytes{0x02},
                                options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(Utils::sha3(txA) != Utils::sha3(txB));

  // The defect: both transactions are accepted at nonce 0.
  REQUIRE_FALSE(propose(blockchain, {txA, txB}));
  requireCanonicalStateUnchanged(state, sender.address, balanceBefore, nonceBefore, heightBefore);
  requireNoRealMempoolEntries(blockchain, {txA, txB});

  // Non-vacuous controls: one transaction at the canonical nonce is accepted, and so
  // is a contiguous nonce sequence.
  REQUIRE(propose(blockchain, {txA}));
  REQUIRE(propose(blockchain, {txA, txBNext}));
  requireNoRealMempoolEntries(blockchain, {txA, txBNext});
  requireCanonicalStateUnchanged(state, sender.address, balanceBefore, nonceBefore, heightBefore);
}

// An exact-byte duplicate of an already-admitted proposal transaction must be
// rejected; the baseline re-admits it because it also skips the sequence check.
TEST_CASE("Proposal rejects an exact-byte duplicate",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-exact-duplicate]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationExactDup");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(2);
  state.setBalance(sender.address, fundedBalance());
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));

  REQUIRE_FALSE(propose(blockchain, {txA, txA}));
  requireCanonicalStateUnchanged(state, sender.address, balanceBefore, nonceBefore, heightBefore);
  requireNoRealMempoolEntries(blockchain, {txA});

  // A rejected round leaves no residual admission state behind.
  REQUIRE(propose(blockchain, {txA}));
}

// A proposal that disagrees with the local mempool must not eject the transaction
// that local CheckTx already admitted. The baseline marks the real mempool entry as
// ejected while ProcessProposal is deciding, so the subsequent recheck fails.
TEST_CASE("ProcessProposal does not eject an already-admitted transaction",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-no-eject]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationNoEject");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(3);
  state.setBalance(sender.address, fundedBalance());

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Hash txAHash = Utils::sha3(txA);

  // Local CheckTx admits the transaction into the real mempool model.
  REQUIRE(checkTx(blockchain, txA, false));
  REQUIRE(blockchain.getUnconfirmedTx(txAHash) != nullptr);

  // Make the canonical account unable to fund it, then run ProcessProposal. Both the
  // baseline and the fix reject this proposal; only the baseline poisons the real
  // mempool model as a side effect.
  state.setBalance(sender.address, uint256_t(0));
  REQUIRE_FALSE(propose(blockchain, {txA}));

  // Restore funding. The already-admitted transaction must still be admissible: the
  // rejected proposal must not have ejected it.
  state.setBalance(sender.address, fundedBalance());
  REQUIRE(checkTx(blockchain, txA, true));
  REQUIRE(blockchain.getUnconfirmedTx(txAHash) != nullptr);
}

// A single valid transaction at the canonical nonce is a valid "replacement" of
// whatever the local mempool holds, and it must not eject the locally admitted one.
TEST_CASE("Proposal accepts one valid replacement without ejecting the local entry",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-valid-replacement]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationReplacement");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(4);
  state.setBalance(sender.address, fundedBalance());

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Bytes txB = makeRaw(sender, uint256_t(0), Bytes{0x02},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Hash txAHash = Utils::sha3(txA);

  REQUIRE(checkTx(blockchain, txA, false));
  REQUIRE(blockchain.getUnconfirmedTx(txAHash) != nullptr);

  REQUIRE(propose(blockchain, {txB}));

  // Local replacement/ejection policy stays in CheckTx: the local entry is intact.
  REQUIRE(checkTx(blockchain, txA, true));
  REQUIRE(blockchain.getUnconfirmedTx(txAHash) != nullptr);
}

// A same-object lifetime reset must clear admission state derived from the previous
// lifetime; otherwise a stale per-sender nonce coverage makes a nonce-gap proposal
// look valid after the accounts were wiped and re-created.
TEST_CASE("resetState clears proposal admission coverage",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-reset-state]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationResetState");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(5);
  state.setBalance(sender.address, fundedBalance());

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(checkTx(blockchain, txA, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(txA)) != nullptr);

  state.resetState();
  state.setBalance(sender.address, fundedBalance());

  // The canonical account nonce is 0 again. A lone nonce-1 transaction is a gap and
  // must be rejected; the baseline still sees the pre-reset nonce-0 coverage.
  const Bytes txBNext = makeRaw(sender, uint256_t(1), Bytes{0x02},
                                options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE_FALSE(checkTx(blockchain, txBNext, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(txBNext)) == nullptr);

  // The reconstructed lifetime is usable: nonce 0 is admitted again.
  const Bytes txAFresh = makeRaw(sender, uint256_t(0), Bytes{0x03},
                                 options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(checkTx(blockchain, txAFresh, false));
}

// A same-object snapshot load is a lifetime reset too: it replaces the canonical
// accounts, so it must also discard the admission state built from the old ones.
TEST_CASE("Snapshot load into the same object clears proposal admission coverage",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-load-snapshot]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationSnapshot");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  // A snapshot must carry a validator set to be loadable.
  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000009"))).asBytes();
  state.initChain(9, 1700000000, {{validatorPub, 10}});

  const TestSigner sender = accountFor(6);
  state.setBalance(sender.address, fundedBalance());

  const std::string snapshotPath = path + "/snapshot";
  state.saveSnapshot(snapshotPath);

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(checkTx(blockchain, txA, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(txA)) != nullptr);

  // Same-object load: canonical balance/nonce are restored from the snapshot.
  state.loadSnapshot(snapshotPath, false);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance());
  REQUIRE(state.getNativeNonce(sender.address) == 0);

  const Bytes txBNext = makeRaw(sender, uint256_t(1), Bytes{0x02},
                                options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE_FALSE(checkTx(blockchain, txBNext, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(txBNext)) == nullptr);
}

// Cumulative reserved cost across a contiguous sequence is enforced against the
// canonical balance, not just per transaction.
TEST_CASE("Proposal enforces cumulative reserved cost across sequential nonces",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-cumulative-cost]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationCumulative");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(7);
  // One wei below the total reservation still funds either transaction alone.
  const uint256_t twoReservations = 2 * oneByteGas() * fixedPrice;
  state.setBalance(sender.address, twoReservations - 1);

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Bytes txBNext = makeRaw(sender, uint256_t(1), Bytes{0x02},
                                options.getChainID(), oneByteGas(), uint256_t(fixedPrice));

  REQUIRE(propose(blockchain, {txA}));
  REQUIRE_FALSE(propose(blockchain, {txA, txBNext}));

  // Non-vacuous control: with enough balance the same sequence is accepted.
  state.setBalance(sender.address, twoReservations);
  REQUIRE(propose(blockchain, {txA, txBNext}));
}

// A wrong-domain proposal is rejected identically whether or not the local mempool
// has history, and the canonical parser runs before any mempool state is consulted.
TEST_CASE("Wrong-domain proposal rejection is independent of mempool history",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-wrong-domain]") {
  const std::string freshPath = SDKTestSuite::createTestDumpPath("proposalIsolationDomainFresh");
  const Options freshOptions = SDKTestSuite::getOptionsForTest(freshPath);
  Blockchain fresh(freshOptions, freshPath);
  State& freshState = fresh.state();

  const TestSigner sender = accountFor(8);
  freshState.setBalance(sender.address, fundedBalance());

  const Bytes wrongDomain = makeRaw(
    sender, uint256_t(0), Bytes{0x01}, freshOptions.getChainID() + 1,
    oneByteGas(), uint256_t(fixedPrice));
  REQUIRE_FALSE(propose(fresh, {wrongDomain}));

  // Populated history: an admitted local transaction must not change the verdict and
  // must not be ejected by the rejected proposal.
  const std::string usedPath = SDKTestSuite::createTestDumpPath("proposalIsolationDomainUsed");
  const Options usedOptions = SDKTestSuite::getOptionsForTest(usedPath);
  Blockchain used(usedOptions, usedPath);
  State& usedState = used.state();
  usedState.setBalance(sender.address, fundedBalance());

  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            usedOptions.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(checkTx(used, txA, false));
  REQUIRE(used.getUnconfirmedTx(Utils::sha3(txA)) != nullptr);

  const Bytes wrongDomainUsed = makeRaw(
    sender, uint256_t(0), Bytes{0x01}, usedOptions.getChainID() + 1,
    oneByteGas(), uint256_t(fixedPrice));
  REQUIRE_FALSE(propose(used, {wrongDomainUsed}));
  REQUIRE(used.getUnconfirmedTx(Utils::sha3(txA)) != nullptr);
  REQUIRE(checkTx(used, txA, true));

  // Control: the same envelope with the configured domain is a valid proposal.
  REQUIRE(propose(used, {txA}));
}

// Policy control: only type-2 envelopes are accepted by the canonical parser, so
// a type-1/legacy envelope is rejected by ProcessProposal.
TEST_CASE("Proposal rejects a non-type-2 envelope",
          "[regression-consensus-proposal-isolation]"
          "[consensus-proposal-isolation-non-type-2]") {
  const std::string path = SDKTestSuite::createTestDumpPath("proposalIsolationNonType2");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(9);
  state.setBalance(sender.address, fundedBalance());

  const Bytes legacyEnvelope{0x01, 0xc0};
  REQUIRE_FALSE(propose(blockchain, {legacyEnvelope}));

  // Control: the same sender with a well-formed type-2 envelope is accepted.
  const Bytes txA = makeRaw(sender, uint256_t(0), Bytes{0x01},
                            options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(propose(blockchain, {txA}));
}
