/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for signed outer nonces at UINT64_MAX.
//
// The canonical account nonce is a `uint64_t` (8 bytes on the wire; unchanged by
// this fix). A signed type-2 envelope may carry a `uint256_t` nonce, so the
// maximum representable nonce `UINT64_MAX` parses fine. If such a transaction is
// admitted while the account nonce is already `UINT64_MAX`, the execution path
// does `++fromNonce` and wraps the account back to zero: a nonce-replay
// catastrophe that silently re-opens every historical nonce of that account.
//
// The fix rejects a nonce of `UINT64_MAX` at every admission gate
// (JSON-RPC/eth_sendRawTransaction, CheckTx, recheck, PrepareProposal,
// ProcessProposal) before any mirror-mempool, `State::mempoolModel_`, account,
// receipt/index, event or persistence mutation, and keeps a defensive
// finalization guard in `State::processBlock()`/`State::processTransaction()` for
// direct finalization/replay fixtures that bypass the ABCI admission path.
// `UINT64_MAX - 1` stays executable: it advances the account nonce to exactly
// `UINT64_MAX` once, charges `gasUsed * fixedPrice` once and leaves matching
// durable metadata.
//
// Every transaction below is built through the real product `TxBlock` constructor
// and serialized with `rlpSerialize()`; every decision is driven through the real
// product entry points. Nonces near `UINT64_MAX` are materialized through the
// public genesis snapshot API (`State::initChain(..., genesisSnapshot)`), because
// no public API advances a nonce without executing 2^64 transactions. A separate
// control below confirms that changing a certified post-init snapshot row is
// rejected by the product loader.
//
// This file uses no network: the `Blockchain` objects are
// constructed directly (without `start()`), so no socket, HTTP, P2P or CometBFT
// endpoint runs.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "core/blockchain.h"
#include "core/comet.h"
#include "net/http/jsonrpc/error.h"
#include "utils/db.h"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/tx.h"
#include "utils/utils.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr uint64_t fixedPrice = 2'500'000'000ULL;

constexpr uint64_t kUint64Max = std::numeric_limits<uint64_t>::max();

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

// Build a signed type-2 transfer envelope through the product constructor and
// return its canonical RLP bytes.
Bytes makeRaw(
  const TestSigner& from, const uint256_t& nonce, const Bytes& data,
  const uint64_t chainId, const uint256_t& gasLimit, const uint256_t& maxFeePerGas,
  const uint256_t& value = uint256_t(0)
) {
  TxBlock tx(
    std::optional<Address>(recipient()), from.address, data, chainId, nonce,
    value, uint256_t(0), maxFeePerGas, gasLimit, from.priv, {});
  return tx.rlpSerialize();
}

// Build a signed type-2 CREATE envelope (no `to`) through the product constructor.
Bytes makeCreateRaw(
  const TestSigner& from, const uint256_t& nonce, const Bytes& initCode,
  const uint64_t chainId, const uint256_t& gasLimit, const uint256_t& maxFeePerGas,
  const uint256_t& value = uint256_t(0)
) {
  TxBlock tx(
    std::nullopt, from.address, initCode, chainId, nonce,
    value, uint256_t(0), maxFeePerGas, gasLimit, from.priv, {});
  return tx.rlpSerialize();
}

// The exact type-2 intrinsic cost of a one-nonzero-byte transfer.
const uint256_t& oneByteGas() {
  static const uint256_t value = 21016;
  return value;
}

bool checkTx(Blockchain& blockchain, const Bytes& raw, bool recheck) {
  int64_t gasWanted = 0;
  bool accept = false;
  blockchain.checkTx(raw, recheck, gasWanted, accept);
  return accept;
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

// Capture the JSON-RPC error message produced by an ingress call, so the oracle
// can distinguish the checked-preflight rejection ("Invalid transaction") from
// reaching the CometBFT relay branch ("Error relaying transaction via CometBFT").
template <typename Callable>
std::string captureRpcError(Callable&& call) {
  try {
    call();
  } catch (const jsonrpc::Error& error) {
    return std::string(error.message());
  }
  return std::string();
}

void requireAccountUnchanged(
  State& state, const Address& sender, const uint256_t& balance, uint64_t nonce
) {
  REQUIRE(state.getNativeBalance(sender) == balance);
  REQUIRE(state.getNativeNonce(sender) == nonce);
}

FinalizedBlock makeFinalizedBlock(
  const Bytes& validatorPub, const uint64_t height, std::vector<Bytes> raws,
  const uint64_t chainId
) {
  std::vector<std::shared_ptr<TxBlock>> txs;
  for (const Bytes& raw : raws) {
    txs.push_back(std::make_shared<TxBlock>(raw, chainId));
  }
  return FinalizedBlock(
    Address(Comet::getCometAddressFromPubKey(validatorPub)),
    Hash(), Hash(), 1'700'000'000'000'001ULL, height, std::move(txs), Hash(), Hash());
}

const Bytes& validatorPub() {
  static const Bytes pub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  return pub;
}

struct AccountSeed {
  Address address;
  uint256_t balance;
  uint64_t nonce;
};

// Genesis snapshots have no post-init SystemContract or certification digest.
// Supply their complete metadata, validator schedule and account rows before
// initChain() loads them and installs the SystemContract. Post-init snapshots
// remain certified and must never have their rows rewritten for fixture setup.
void seedAccounts(
  State& state, const std::string& snapshotDir, const std::vector<AccountSeed>& seeds
) {
  constexpr uint64_t genesisHeight = 9;
  constexpr uint64_t genesisTimeSeconds = 1'700'000'000ULL;
  {
    DB db(snapshotDir);
    DBBatch batch;
    batch.push_back(StrConv::stringToBytes("height_"),
                    UintConv::uint64ToBytes(genesisHeight), DBPrefix::snapshotMetadata);
    batch.push_back(StrConv::stringToBytes("timeMicros_"),
                    UintConv::uint64ToBytes(genesisTimeSeconds * 1'000'000ULL),
                    DBPrefix::snapshotMetadata);
    batch.push_back(StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata);

    Bytes validators = validatorPub();
    const auto power = IntConv::int64ToBytes(10);
    validators.insert(validators.end(), power.begin(), power.end());
    batch.push_back(UintConv::uint64ToBytes(genesisHeight), validators, DBPrefix::validatorSets);

    for (const AccountSeed& seed : seeds) {
      Account crafted(seed.balance, seed.nonce);
      batch.push_back(seed.address, crafted.serialize(), DBPrefix::nativeAccounts);
    }
    db.putBatch(batch);
  }
  state.initChain(genesisHeight, genesisTimeSeconds,
                  {{validatorPub(), 10}}, snapshotDir);
  REQUIRE(state.getHeight() == genesisHeight);
  REQUIRE(state.getTimeMicros() == genesisTimeSeconds * 1'000'000ULL);
  for (const AccountSeed& seed : seeds) {
    REQUIRE(state.getNativeNonce(seed.address) == seed.nonce);
    REQUIRE(state.getNativeBalance(seed.address) == seed.balance);
  }
}

} // namespace

TEST_CASE("Certified two-account signed nonce snapshot reloads and rejects row tampering atomically",
          "[signed-outer-nonce-u64-max-two-row-edge]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceTwoRowEdge");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  const TestSigner terminal = accountFor(17);
  const TestSigner control = accountFor(18);
  const uint256_t terminalBalance = fundedBalance() + 100;
  const uint256_t controlBalance = fundedBalance() + 200;
  seedAccounts(state, path + "/genesis", {
    {terminal.address, terminalBalance, kUint64Max},
    {control.address, controlBalance, kUint64Max - 1},
  });

  const std::string certifiedPath = path + "/certified";
  state.saveSnapshot(certifiedPath);
  state.setBalance(terminal.address, terminalBalance + 1);
  state.loadSnapshot(certifiedPath, false);
  REQUIRE(state.getNativeNonce(terminal.address) == kUint64Max);
  REQUIRE(state.getNativeBalance(terminal.address) == terminalBalance);
  REQUIRE(state.getNativeNonce(control.address) == kUint64Max - 1);
  REQUIRE(state.getNativeBalance(control.address) == controlBalance);

  // A failed reload must preserve a live state distinct from the saved image.
  state.setBalance(control.address, controlBalance + 1);
  {
    DB db(certifiedPath);
    DBBatch tamper;
    tamper.push_back(terminal.address,
                     Account(terminalBalance, kUint64Max - 1).serialize(),
                     DBPrefix::nativeAccounts);
    db.putBatch(tamper);
  }
  REQUIRE_THROWS_WITH(state.loadSnapshot(certifiedPath, false),
                      "Refusing to certify snapshot; logical row digest mismatch.");
  REQUIRE(state.getHeight() == 9);
  REQUIRE(state.getTimeMicros() == 1'700'000'000'000'000ULL);
  REQUIRE(state.getNativeNonce(terminal.address) == kUint64Max);
  REQUIRE(state.getNativeBalance(terminal.address) == terminalBalance);
  REQUIRE(state.getNativeNonce(control.address) == kUint64Max - 1);
  REQUIRE(state.getNativeBalance(control.address) == controlBalance + 1);
}

TEST_CASE("Certified signed nonce snapshot rejects a tampered account row",
          "[signed-outer-nonce-u64-max-snapshot-integrity]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceCertifiedRowTamper");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  const TestSigner sender = accountFor(16);
  seedAccounts(state, path + "/genesis", {
    {sender.address, fundedBalance(), kUint64Max - 1},
  });

  const std::string certifiedPath = path + "/certified";
  state.saveSnapshot(certifiedPath);
  {
    DB db(certifiedPath);
    DBBatch tamper;
    tamper.push_back(sender.address, Account(fundedBalance(), kUint64Max).serialize(),
                     DBPrefix::nativeAccounts);
    db.putBatch(tamper);
  }
  REQUIRE_THROWS_WITH(state.loadSnapshot(certifiedPath, false),
                      "Refusing to certify snapshot; logical row digest mismatch.");
  REQUIRE(state.getHeight() == 9);
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max - 1);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance());
}

// (a) CheckTx and recheck must reject a signed transaction whose nonce is
// UINT64_MAX while the account nonce is UINT64_MAX, without touching the mirror
// mempool or the State's nonce-sequencing model. The baseline accepts it.
TEST_CASE("CheckTx and recheck reject a UINT64_MAX nonce before admission",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-checktx]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxCheckTx");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(1);
  const TestSigner control = accountFor(2);
  seedAccounts(state, path + "/seed", {
    {sender.address, fundedBalance(), kUint64Max},
    {control.address, fundedBalance(), kUint64Max - 1},
  });
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);

  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{0x01},
                               options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Hash maxHash = Utils::sha3(maxRaw);

  // Fresh admission.
  REQUIRE_FALSE(checkTx(blockchain, maxRaw, false));
  REQUIRE(blockchain.getUnconfirmedTx(maxHash) == nullptr);
  requireAccountUnchanged(state, sender.address, balanceBefore, kUint64Max);
  REQUIRE(state.getHeight() == heightBefore);

  // Recheck must reject identically (and must not create a model entry).
  REQUIRE_FALSE(checkTx(blockchain, maxRaw, true));
  REQUIRE(blockchain.getUnconfirmedTx(maxHash) == nullptr);
  requireAccountUnchanged(state, sender.address, balanceBefore, kUint64Max);
  REQUIRE(state.getHeight() == heightBefore);

  // Non-vacuous control: the immediately preceding nonce is admissible.
  const Bytes controlRaw = makeRaw(control, uint256_t(kUint64Max - 1), Bytes{0x01},
                                   options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(checkTx(blockchain, controlRaw, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(controlRaw)) != nullptr);
}

// (a) The JSON-RPC ingress must reject the UINT64_MAX envelope as invalid rather
// than admitting it and reaching the CometBFT relay.
TEST_CASE("JSON-RPC eth_sendRawTransaction rejects a UINT64_MAX nonce without mutation",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-rpc]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxRpc");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(3);
  const TestSigner control = accountFor(4);
  seedAccounts(state, path + "/seed", {
    {sender.address, fundedBalance(), kUint64Max},
    {control.address, fundedBalance(), kUint64Max - 1},
  });

  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{0x01},
                               options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Hash maxHash = Utils::sha3(maxRaw);

  REQUIRE(captureRpcError([&] {
    blockchain.eth_sendRawTransaction(json{{
      "params", json::array({Hex::fromBytes(maxRaw, true).get()})}});
  }) == "Invalid transaction");
  REQUIRE(blockchain.getUnconfirmedTx(maxHash) == nullptr);
  requireAccountUnchanged(state, sender.address, balanceBefore, kUint64Max);
  REQUIRE(state.getHeight() == heightBefore);

  // Non-vacuous control: UINT64_MAX - 1 passes the checked preflight and reaches
  // the relay branch. This test without network never calls `start()`, so the relay
  // error is surfaced instead of "Invalid transaction".
  const Bytes controlRaw = makeRaw(control, uint256_t(kUint64Max - 1), Bytes{0x01},
                                   options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(captureRpcError([&] {
    blockchain.eth_sendRawTransaction(json{{
      "params", json::array({Hex::fromBytes(controlRaw, true).get()})}});
  }) == "Error relaying transaction via CometBFT");
}

// (a) PrepareProposal must exclude the UINT64_MAX candidate while keeping a valid
// UINT64_MAX - 1 candidate from another account, without mutating State.
TEST_CASE("PrepareProposal excludes a UINT64_MAX nonce candidate",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-prepare]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxPrepare");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner maxSender = accountFor(5);
  const TestSigner controlSender = accountFor(6);
  seedAccounts(state, path + "/seed", {
    {maxSender.address, fundedBalance(), kUint64Max},
    {controlSender.address, fundedBalance(), kUint64Max - 1},
  });

  const uint256_t maxBalanceBefore = state.getNativeBalance(maxSender.address);
  const uint256_t controlBalanceBefore = state.getNativeBalance(controlSender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes maxRaw = makeRaw(maxSender, uint256_t(kUint64Max), Bytes{0x01},
                               options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  const Bytes controlRaw = makeRaw(controlSender, uint256_t(kUint64Max - 1), Bytes{0x01},
                                   options.getChainID(), oneByteGas(), uint256_t(fixedPrice));

  CometBlock block;
  block.height = 10;
  block.timeNanos = 1700000000000000000ULL;
  block.hash = Bytes(32, 0x33);
  block.txs = {maxRaw, controlRaw};
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  blockchain.buildBlockProposal(1'000'000, block, noChange, txIds, injectTxs);

  REQUIRE_FALSE(noChange);
  REQUIRE(std::find(txIds.begin(), txIds.end(), size_t(0)) == txIds.end());
  REQUIRE(std::find(txIds.begin(), txIds.end(), size_t(1)) != txIds.end());
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(maxRaw)) == nullptr);
  requireAccountUnchanged(state, maxSender.address, maxBalanceBefore, kUint64Max);
  requireAccountUnchanged(state, controlSender.address, controlBalanceBefore, kUint64Max - 1);
  REQUIRE(state.getHeight() == heightBefore);
}

// (a) ProcessProposal must reject the UINT64_MAX transaction (baseline accepts it
// and stores a wrapping nextNonce), leaving the canonical State untouched.
TEST_CASE("ProcessProposal rejects a UINT64_MAX nonce transaction",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-processproposal]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxProcessProposal");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(7);
  const TestSigner control = accountFor(8);
  seedAccounts(state, path + "/seed", {
    {sender.address, fundedBalance(), kUint64Max},
    {control.address, fundedBalance(), kUint64Max - 1},
  });

  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{0x01},
                               options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE_FALSE(propose(blockchain, {maxRaw}));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(maxRaw)) == nullptr);
  requireAccountUnchanged(state, sender.address, balanceBefore, kUint64Max);
  REQUIRE(state.getHeight() == heightBefore);

  // Non-vacuous control: UINT64_MAX - 1 is a valid proposal transaction.
  const Bytes controlRaw = makeRaw(control, uint256_t(kUint64Max - 1), Bytes{0x01},
                                   options.getChainID(), oneByteGas(), uint256_t(fixedPrice));
  REQUIRE(propose(blockchain, {controlRaw}));
}

// (a) FinalizeBlock/replay must reject a finalized body whose transaction is at
// UINT64_MAX before any account, receipt/index, event, contract or persistence
// mutation. The baseline executes it and wraps the nonce to zero.
TEST_CASE("FinalizeBlock rejects a UINT64_MAX nonce body before any mutation",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-finalize]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxFinalize");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(9);
  const uint256_t initialBalance = fundedBalance();
  seedAccounts(state, path + "/seed", {{sender.address, initialBalance, kUint64Max}});
  const size_t evmContractsBefore = state.getEvmContracts().size();

  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{},
                               options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));
  const Hash maxHash = Utils::sha3(maxRaw);

  auto makeBlock = [&]() {
    return makeFinalizedBlock(validatorPub(), 10, {maxRaw}, options.getChainID());
  };

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  bool bodyAccepted = true;
  try {
    state.processBlock(makeBlock(), succeeded, gasUsed, validatorUpdates);
  } catch (const DynamicException&) {
    bodyAccepted = false;
  }

  // Observe the durable outcome BEFORE asserting that the body was rejected: on the
  // unpatched baseline `processBlock()` returns normally, executes the UINT64_MAX
  // transaction and wraps the account nonce to zero, so this assertion is the
  // regression check for this oracle.
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);
  REQUIRE(state.getNativeBalance(sender.address) == initialBalance);
  REQUIRE(state.getHeight() == 9);
  REQUIRE(state.getEvmContracts().size() == evmContractsBefore);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(maxHash).has_value());
  REQUIRE_FALSE(blockchain.storage().getCallTrace(maxHash).has_value());
  REQUIRE(blockchain.storage().events().getEvents({.fromBlock = 10, .toBlock = 10}, 100).empty());
  REQUIRE_FALSE(bodyAccepted);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  // Deterministic replay of the same decided body is rejected identically.
  succeeded.clear();
  gasUsed.clear();
  REQUIRE_THROWS_AS(
    state.processBlock(makeBlock(), succeeded, gasUsed, validatorUpdates), DynamicException);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  requireAccountUnchanged(state, sender.address, initialBalance, kUint64Max);
  REQUIRE(state.getHeight() == 9);
  REQUIRE(state.getEvmContracts().size() == evmContractsBefore);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(maxHash).has_value());
  REQUIRE_FALSE(blockchain.storage().getCallTrace(maxHash).has_value());
  REQUIRE(blockchain.storage().events().getEvents({.fromBlock = 10, .toBlock = 10}, 100).empty());
}

// (a) The whole finalized body is rejected atomically: a valid transaction that
// precedes the UINT64_MAX one must not be applied or settled.
TEST_CASE("FinalizeBlock rejects a mixed body atomically when a later tx is at UINT64_MAX",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-finalize-mixed]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxFinalizeMixed");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner validSender = accountFor(10);
  const TestSigner maxSender = accountFor(11);
  seedAccounts(state, path + "/seed", {
    {validSender.address, fundedBalance(), 0},
    {maxSender.address, fundedBalance(), kUint64Max},
  });

  const uint256_t validBalanceBefore = state.getNativeBalance(validSender.address);
  const uint256_t maxBalanceBefore = state.getNativeBalance(maxSender.address);

  const Bytes validRaw = makeRaw(validSender, uint256_t(0), Bytes{},
                                 options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));
  const Bytes maxRaw = makeRaw(maxSender, uint256_t(kUint64Max), Bytes{},
                               options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));

  auto makeBlock = [&]() {
    return makeFinalizedBlock(
      validatorPub(), 10, {validRaw, maxRaw}, options.getChainID());
  };

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  bool bodyAccepted = true;
  try {
    state.processBlock(makeBlock(), succeeded, gasUsed, validatorUpdates);
  } catch (const DynamicException&) {
    bodyAccepted = false;
  }

  // Observed before the rejection assertion: on the baseline the earlier valid
  // transaction is applied (nonce 0 -> 1) and the UINT64_MAX one wraps its account,
  // so the untouched-state assertions below are the regression check.
  requireAccountUnchanged(state, validSender.address, validBalanceBefore, 0);
  requireAccountUnchanged(state, maxSender.address, maxBalanceBefore, kUint64Max);
  REQUIRE(state.getHeight() == 9);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(Utils::sha3(validRaw)).has_value());
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(Utils::sha3(maxRaw)).has_value());
  REQUIRE_FALSE(bodyAccepted);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());
}

// (b) Defensive State execution guard: a direct finalization fixture that calls
// `State::processBlock()` without any ABCI admission (PrepareProposal /
// ProcessProposal / CheckTx) must still refuse the UINT64_MAX nonce before any
// mutation, outside the caught execution body.
TEST_CASE("Direct State finalization refuses a UINT64_MAX nonce outside ABCI admission",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-execution-guard]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxExecutionGuard");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(12);
  const uint256_t initialBalance = fundedBalance();
  seedAccounts(state, path + "/seed", {{sender.address, initialBalance, kUint64Max}});

  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{},
                               options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));
  const Hash maxHash = Utils::sha3(maxRaw);

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_THROWS_AS(
    state.processBlock(
      makeFinalizedBlock(validatorPub(), 10, {maxRaw}, options.getChainID()),
      succeeded, gasUsed, validatorUpdates),
    DynamicException);

  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());
  requireAccountUnchanged(state, sender.address, initialBalance, kUint64Max);
  REQUIRE(state.getHeight() == 9);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(maxHash).has_value());
}

// (c) A UINT64_MAX - 1 transaction reaches exactly UINT64_MAX once, with one
// legitimate fee and matching durable metadata; the resulting terminal nonce is
// preserved across snapshot load, and replay of a body containing UINT64_MAX is
// rejected deterministically without wrapping.
TEST_CASE("A UINT64_MAX-1 transaction settles exactly once and reaches the terminal nonce",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-positive]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxPositive");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(13);
  const uint256_t initialBalance = fundedBalance();
  const uint256_t maxFee = uint256_t(3'000'000'000ULL);
  seedAccounts(state, path + "/seed", {{sender.address, initialBalance, kUint64Max - 1}});
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max - 1);

  const Bytes raw = makeRaw(sender, uint256_t(kUint64Max - 1), Bytes{},
                            options.getChainID(), uint256_t(21000), maxFee);
  const Hash txHash = Utils::sha3(raw);

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  state.processBlock(
    makeFinalizedBlock(validatorPub(), 10, {raw}, options.getChainID()),
    succeeded, gasUsed, validatorUpdates);

  REQUIRE(succeeded.size() == 1);
  REQUIRE(gasUsed.size() == 1);
  REQUIRE(succeeded[0]);
  REQUIRE(gasUsed[0] == uint64_t(21000));
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);
  REQUIRE(state.getNativeBalance(sender.address)
          == initialBalance - uint256_t(gasUsed[0]) * fixedPrice);

  const auto metadata = blockchain.storage().getTxAdditionalData(txHash);
  REQUIRE(metadata.has_value());
  REQUIRE(metadata->succeeded);
  REQUIRE(metadata->gasUsed == gasUsed[0]);

  // Terminal admission: at UINT64_MAX, another UINT64_MAX transaction is dead on
  // arrival and must not create a mempool entry.
  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{},
                               options.getChainID(), uint256_t(21000), maxFee);
  REQUIRE_FALSE(checkTx(blockchain, maxRaw, false));
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(maxRaw)) == nullptr);
  REQUIRE_FALSE(propose(blockchain, {maxRaw}));
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);

  // Snapshot load restores the terminal nonce; replay of a next-height body that
  // contains the UINT64_MAX transaction is rejected without wrapping the nonce.
  const std::string snapshotPath = path + "/snapshot";
  state.saveSnapshot(snapshotPath);
  state.loadSnapshot(snapshotPath, false);
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);

  const uint64_t heightAfterLoad = state.getHeight();
  auto makeReplayBlock = [&]() {
    return makeFinalizedBlock(
      validatorPub(), heightAfterLoad + 1, {maxRaw}, options.getChainID());
  };

  std::vector<bool> replaySucceeded;
  std::vector<uint64_t> replayGas;
  std::vector<CometValidatorUpdate> replayUpdates;
  REQUIRE_THROWS_AS(
    state.processBlock(makeReplayBlock(), replaySucceeded, replayGas, replayUpdates),
    DynamicException);
  REQUIRE(replaySucceeded.empty());
  REQUIRE(replayGas.empty());

  // Deterministic replay: the same body is rejected again.
  REQUIRE_THROWS_AS(
    state.processBlock(makeReplayBlock(), replaySucceeded, replayGas, replayUpdates),
    DynamicException);
  REQUIRE(replaySucceeded.empty());
  REQUIRE(replayGas.empty());

  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);
  REQUIRE(state.getHeight() == heightAfterLoad);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(Utils::sha3(maxRaw)).has_value());
}

// (a) An account that has reached terminal UINT64_MAX must never admit a signed
// nonce-zero replay: not through JSON-RPC, CheckTx, ProcessProposal or direct
// finalization/replay. The baseline executes the UINT64_MAX body, wraps the
// account nonce to zero and thereby makes the same signed zero-nonce envelope
// valid again, so this oracle fails there on the observed wrapped nonce.
TEST_CASE("A terminal UINT64_MAX account never admits a signed nonce-zero replay",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-replay-zero]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxReplayZero");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(15);
  const uint256_t initialBalance = fundedBalance();
  seedAccounts(state, path + "/seed", {{sender.address, initialBalance, kUint64Max}});
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);

  // Baseline-observable step: a decided body carrying the UINT64_MAX transaction.
  const Bytes maxRaw = makeRaw(sender, uint256_t(kUint64Max), Bytes{},
                               options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));
  const Hash maxHash = Utils::sha3(maxRaw);

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  bool maxBodyAccepted = true;
  try {
    state.processBlock(
      makeFinalizedBlock(validatorPub(), 10, {maxRaw}, options.getChainID()),
      succeeded, gasUsed, validatorUpdates);
  } catch (const DynamicException&) {
    maxBodyAccepted = false;
  }

  // Observed BEFORE asserting rejection: the baseline wraps the nonce to zero here.
  REQUIRE(state.getNativeNonce(sender.address) == kUint64Max);
  REQUIRE(state.getNativeBalance(sender.address) == initialBalance);
  REQUIRE(state.getHeight() == 9);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(maxHash).has_value());
  REQUIRE_FALSE(maxBodyAccepted);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  // The signed nonce-zero replay from the terminal account must be rejected by
  // every admission gate and by direct finalization.
  const Bytes zeroRaw = makeRaw(sender, uint256_t(0), Bytes{},
                                options.getChainID(), uint256_t(21000), uint256_t(fixedPrice));
  const Hash zeroHash = Utils::sha3(zeroRaw);

  REQUIRE(captureRpcError([&] {
    blockchain.eth_sendRawTransaction(json{{
      "params", json::array({Hex::fromBytes(zeroRaw, true).get()})}});
  }) == "Invalid transaction");
  REQUIRE_FALSE(checkTx(blockchain, zeroRaw, false));
  REQUIRE_FALSE(checkTx(blockchain, zeroRaw, true));
  REQUIRE_FALSE(propose(blockchain, {zeroRaw}));
  REQUIRE(blockchain.getUnconfirmedTx(zeroHash) == nullptr);

  requireAccountUnchanged(state, sender.address, initialBalance, kUint64Max);
  const std::string healthySnapshot = path + "/healthy";
  state.saveSnapshot(healthySnapshot);

  REQUIRE_THROWS_MATCHES(
    state.processBlock(
      makeFinalizedBlock(validatorPub(), 10, {zeroRaw}, options.getChainID()),
      succeeded, gasUsed, validatorUpdates),
    DynamicException, Catch::Matchers::Message("Transaction nonce mismatch"));
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());
  REQUIRE(validatorUpdates.empty());
  REQUIRE(state.getHeight() == 9);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(zeroHash).has_value());

  // A failure during block application latches recovery and refuses account reads.
  const auto recovery = Catch::Matchers::Message("State requires recovery after failed execution");
  REQUIRE_THROWS_MATCHES(state.getNativeNonce(sender.address), DynamicException, recovery);
  REQUIRE_THROWS_MATCHES(state.getNativeBalance(sender.address), DynamicException, recovery);

  const std::string recoveredPath = SDKTestSuite::createTestDumpPath("nonceMaxReplayZeroRecovered");
  const Options recoveredOptions = SDKTestSuite::getOptionsForTest(recoveredPath);
  Blockchain recovered(recoveredOptions, recoveredPath);
  State& recoveredState = recovered.state();
  recoveredState.loadSnapshot(healthySnapshot, false);
  REQUIRE(recoveredState.getHeight() == 9);
  requireAccountUnchanged(recoveredState, sender.address, initialBalance, kUint64Max);
}

// (d) Ordinary nonce k keeps exactly one outer increment and a legitimate fee for
// both a successful included transaction and a body-failed included
// transaction, with full body rollback for the failing body. This control passes on
// both the baseline and the fix and guards against over-broad nonce rejection.
TEST_CASE("Ordinary nonce k advances once with one fee for success and body failure",
          "[signed-outer-nonce-u64-max]"
          "[signed-outer-nonce-u64-max-ordinary-nonce]") {
  const std::string path = SDKTestSuite::createTestDumpPath("nonceMaxOrdinaryNonce");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(14);
  const uint256_t initialBalance = fundedBalance();
  const uint256_t gasLimit = uint256_t(100'000);
  const uint256_t maxFeePerGas = uint256_t(3'000'000'000ULL);
  const uint256_t transferValue = uint256_t(1'000);
  seedAccounts(state, path + "/seed", {
    {sender.address, initialBalance, uint64_t(7)},
    {recipient(), uint256_t(0), uint64_t(0)},
  });
  REQUIRE(state.getNativeNonce(sender.address) == uint64_t(7));
  REQUIRE(state.getNativeBalance(recipient()) == 0);

  // Successful included transfer at ordinary nonce k = 7: exactly one outer
  // increment, exactly one fee, and the value credited to the recipient.
  const Bytes transferRaw = makeRaw(
    sender, uint256_t(7), Bytes{}, options.getChainID(), gasLimit, maxFeePerGas,
    transferValue);
  TxBlock transferTx(transferRaw, options.getChainID());
  const Hash transferHash = transferTx.hash();

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  state.processBlock(
    makeFinalizedBlock(validatorPub(), 10, {transferRaw}, options.getChainID()),
    succeeded, gasUsed, validatorUpdates);

  REQUIRE(succeeded.size() == 1);
  REQUIRE(gasUsed.size() == 1);
  REQUIRE(succeeded[0]);
  REQUIRE(gasUsed[0] == uint64_t(21'000));
  REQUIRE(state.getNativeNonce(sender.address) == uint64_t(8));
  REQUIRE(state.getNativeBalance(recipient()) == transferValue);
  REQUIRE(state.getNativeBalance(sender.address)
          == initialBalance - transferValue - uint256_t(gasUsed[0]) * fixedPrice);

  const auto transferMetadata = blockchain.storage().getTxAdditionalData(transferHash);
  REQUIRE(transferMetadata.has_value());
  REQUIRE(transferMetadata->hash == transferHash);
  REQUIRE(transferMetadata->succeeded);
  REQUIRE(transferMetadata->gasUsed == gasUsed[0]);

  // Included-failure settlement at ordinary nonce k = 8: the CREATE body
  // reverts, so the value transfer and any contract creation are rolled back and
  // only gas is charged.
  const uint256_t balanceBeforeCreate = state.getNativeBalance(sender.address);
  const size_t contractsBefore = state.getEvmContracts().size();

  const Bytes initCode{0x60, 0x00, 0x60, 0x00, 0xfd}; // REVERT(0, 0)
  const uint256_t createValue = uint256_t(500);
  const Bytes raw = makeCreateRaw(
    sender, uint256_t(8), initCode, options.getChainID(), gasLimit, maxFeePerGas,
    createValue);
  TxBlock tx(raw, options.getChainID());
  const Hash txHash = tx.hash();

  succeeded.clear();
  gasUsed.clear();
  validatorUpdates.clear();
  state.processBlock(
    makeFinalizedBlock(validatorPub(), 11, {raw}, options.getChainID()),
    succeeded, gasUsed, validatorUpdates);

  REQUIRE(succeeded.size() == 1);
  REQUIRE(gasUsed.size() == 1);
  REQUIRE_FALSE(succeeded[0]);
  REQUIRE(gasUsed[0] >= uint64_t(21'000));
  REQUIRE(gasUsed[0] <= uint64_t(100'000));
  REQUIRE(state.getNativeNonce(sender.address) == uint64_t(9));
  // Only gas is charged: the CREATE value is rolled back and the recipient's
  // earlier credit is untouched.
  REQUIRE(state.getNativeBalance(sender.address)
          == balanceBeforeCreate - uint256_t(gasUsed[0]) * fixedPrice);
  REQUIRE(state.getNativeBalance(recipient()) == transferValue);
  REQUIRE(state.getEvmContracts().size() == contractsBefore);

  const auto metadata = blockchain.storage().getTxAdditionalData(txHash);
  REQUIRE(metadata.has_value());
  REQUIRE(metadata->hash == txHash);
  REQUIRE_FALSE(metadata->succeeded);
  REQUIRE(metadata->gasUsed == gasUsed[0]);
}
