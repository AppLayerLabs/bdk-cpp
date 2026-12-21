// Joined selected-profile gas matrix.
//
// Oracles are written from the protocol constants, not read from BDK helpers:
//   type-2 intrinsic = 21000 + 4 per zero calldata byte + 16 per nonzero byte
//                      + 2 per 32-byte initcode word (top-level CREATE only)
//                      + 2400 per access-list address + 1900 per storage key
//   EIP-7825 per-transaction cap (height >= 11) = 16,777,216
//   activation-bound block budget (sum of declared gas limits) = 30,000,000
//   BDK native entry charges: 1,000 per native call, 50,000 per native create
//   fixed gross price 2.5 gwei per gas, no refunds.
//
// Trust model: native contracts are operator-registered,
// compiled-in code; users cannot deploy them. Their work is bounded by the gas
// charged at every native entry plus the existing tx cap, block budget, shared
// ABI decode budget and the 1024 frame depth limit. A loop inside one native body
// that makes no native/EVM entry is not metered (pinned below by `burn`); a loop
// that enters other frames is metered per entry and therefore ends at the tx gas
// limit with a clean failed receipt, rolled-back state and the full fee charged.
//
// Tags:
//   [gas-joined-matrix]   signed joined matrix at heights 9-12
//   [native-entry-charge] every native entry charges; pure native CPU is not metered
//   [intrinsic-charge]    height-11 full intrinsic charge (standard gas)
//   [calldata-bulk]       largest zero calldata a capped tx can carry at 10 and (floor) at 11
//
// Used gas: heights <= 10 keep the flat 21000 base;
// from height 11 the full type-2 intrinsic above is taken exactly once.
// From height 11: the sender pays the declared limit,
// gasUsed reports it, the used gas is a separate receipt field, and the limit and
// the used gas are at least the EIP-7623 floor 21000 + 10 per zero / 40 per
// nonzero calldata byte.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class LoopProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  LoopProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("LoopProbe", self, creator, chain) {
    initialize();
  }

  LoopProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) {
    ticks_ = UintConv::bytesToUint256(db.get(std::string_view("ticks"), getDBPrefix()));
    spins_ = UintConv::bytesToUint256(db.get(std::string_view("spins"), getDBPrefix()));
    sink_ = UintConv::bytesToUint256(db.get(std::string_view("sink"), getDBPrefix()));
    initialize();
  }

  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("ticks"), UintConv::uint256ToBytes(ticks_.get()), getDBPrefix());
    batch.push_back(StrConv::stringToBytes("spins"), UintConv::uint256ToBytes(spins_.get()), getDBPrefix());
    batch.push_back(StrConv::stringToBytes("sink"), UintConv::uint256ToBytes(sink_.get()), getDBPrefix());
    return batch;
  }

  void tick() { ticks_ += 1; }

  // Native loop that enters a native frame per round: metered per entry.
  void spin(const uint256_t& rounds) {
    if (rounds > uint256_t(100000)) throw DynamicException("LoopProbe rounds out of range");
    const uint64_t count = static_cast<uint64_t>(rounds);
    for (uint64_t i = 0; i < count; ++i) {
      callContractFunction(getContractAddress(), &LoopProbe::tick);
    }
    spins_ += 1;
  }

  // Native loop with no frame entry: trusted CPU work, not metered.
  void burn(const uint256_t& rounds) {
    if (rounds > uint256_t(1000000)) throw DynamicException("LoopProbe rounds out of range");
    const uint64_t count = static_cast<uint64_t>(rounds);
    uint64_t acc = 0x9e3779b97f4a7c15ULL;
    for (uint64_t i = 0; i < count; ++i) acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
    sink_ = uint256_t(acc);
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<LoopProbe>(
        std::vector<std::string>{},
        std::make_tuple("tick", &LoopProbe::tick, FunctionTypes::NonPayable,
                        std::vector<std::string>{}),
        std::make_tuple("spin", &LoopProbe::spin, FunctionTypes::NonPayable,
                        std::vector<std::string>{"rounds"}),
        std::make_tuple("burn", &LoopProbe::burn, FunctionTypes::NonPayable,
                        std::vector<std::string>{"rounds"}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("tick", &LoopProbe::tick, FunctionTypes::NonPayable, this),
      std::make_tuple("spin", &LoopProbe::spin, FunctionTypes::NonPayable, this),
      std::make_tuple("burn", &LoopProbe::burn, FunctionTypes::NonPayable, this));
  }

private:
  void initialize() {
    ticks_.commit();
    spins_.commit();
    sink_.commit();
    ticks_.enableRegister();
    spins_.enableRegister();
    sink_.enableRegister();
    registerContractFunctions();
  }

  SafeUint256_t ticks_{this};
  SafeUint256_t spins_{this};
  SafeUint256_t sink_{this};
};

namespace JoinedGasMatrix {

constexpr uint64_t txCap = 16'777'216;
constexpr uint64_t blockBudget = 30'000'000;
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t baseGas = 21'000;
constexpr uint64_t nativeCall = 1'000;
constexpr uint64_t nativeCreate = 50'000;
constexpr uint64_t epochSeconds = 1'700'000'000;

const PrivKey signerKey(Hash(uint256_t(7)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address probe = generateContractAddress(uint64_t(0), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address eoa(Hex::toBytes("0xa0000000000000000000000000000000000000e1"));

void install() {
  LoopProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "LoopProbe",
    &LoopProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<LoopProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<LoopProbe>(address, db);
    }
  });
}

Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(data, args);
  return data;
}

Bytes spinData(uint64_t rounds) { return calldata("spin(uint256)", ABI::Encoder::encodeData(uint256_t(rounds))); }
Bytes burnData(uint64_t rounds) { return calldata("burn(uint256)", ABI::Encoder::encodeData(uint256_t(rounds))); }
Bytes tickData() { return calldata("tick()"); }
Bytes createProbeData() { return calldata("createNewLoopProbeContract()"); }

// Independent spec oracle (see file header).
uint64_t intrinsicOf(const Bytes& data, bool create, uint64_t alAddresses = 0, uint64_t alKeys = 0) {
  uint64_t gas = 21'000;
  for (const auto byte : data) gas += (byte == 0) ? 4 : 16;
  if (create) gas += 2 * ((uint64_t(data.size()) + 31) / 32);
  gas += 2'400 * alAddresses + 1'900 * alKeys;
  return gas;
}

// EIP-7623 calldata floor (from height 11).
uint64_t floorOf(const Bytes& data) {
  uint64_t gas = 21'000;
  for (const auto byte : data) gas += (byte == 0) ? 10 : 40;
  return gas;
}

template<class Row>
uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

// Calldata/access-list part of the intrinsic gas above the 21000 base.
uint64_t intrinsicExtra(const Bytes& data, bool create, uint64_t alAddresses = 0, uint64_t alKeys = 0) {
  return intrinsicOf(data, create, alAddresses, alKeys) - baseGas;
}

// 64 nonzero bytes and 32 zero bytes, plus one address with two storage keys.
const Bytes richData = [] {
  Bytes data(64, 0x11);
  data.insert(data.end(), 32, 0x00);
  return data;
}();
const std::vector<AccessListEntry> richAccessList{
  AccessListEntry{Address(Hex::toBytes("0xa0000000000000000000000000000000000000a1")),
                  {Bytes(32, 0xbb), Bytes(32, 0xcc)}}};
const uint64_t richIntrinsic = 21'000 + 64 * 16 + 32 * 4 + 2'400 + 2 * 1'900;

CometBlock blockAt(uint64_t height, std::vector<Bytes> transactions) {
  transactions.emplace_back(32, 0);
  return CometBlock{
    .height = height,
    .timeNanos = epochSeconds * 1'000'000'000 + height * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .txs = std::move(transactions),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
}

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

uint256_t stored(const std::string& path, const std::string& key) {
  DB db(path, DB::OpenMode::ReadOnly);
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, probe);
  return UintConv::bytesToUint256(db.get(std::string_view(key), prefix));
}

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root((install(), SDKTestSuite::createTestDumpPath(label))),
      options(SDKTestSuite::getOptionsForTest(root)), chain(options, root) {}

  State& state() { return chain.state(); }
  uint64_t nonce() { return state().getNativeNonce(sender); }

  Bytes sign(const std::optional<Address>& to, const Bytes& data, uint64_t nonce, uint64_t gas,
             const std::vector<AccessListEntry>& accessList = {}) const {
    return TxBlock(to, sender, data, options.getChainID(), nonce, 0, 0, price, gas, signerKey,
                   accessList).rlpSerialize();
  }

  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }

  // Direct State replay of a decided body (persisted replay path).
  void replay(const CometBlock& body, std::vector<bool>& succeeded, std::vector<uint64_t>& gas) {
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(FinalizedBlock::fromCometBlock(body, options.getChainID()),
                         succeeded, gas, updates);
  }
};

struct Step {
  CometBlock body;
  bool rejected;
  std::string reason;
  std::vector<CometExecTxResult> results;
  std::vector<uint64_t> used = {};  // really used gas per transaction
};

void finalize(Blockchain& chain, const CometBlock& block, std::vector<CometExecTxResult>& results) {
  Bytes appHash;
  std::vector<CometValidatorUpdate> updates;
  chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
}

// A rejected decided body: ProcessProposal refuses it, FinalizeBlock and the direct
// replay path throw before any mutation, and no receipt is written.
Step reject(Node& node, const CometBlock& body, const std::string& reason) {
  INFO("rejected body at height " << body.height << ": " << reason);
  const auto height = node.state().getHeight();
  const auto nonce = node.nonce();
  const auto balance = node.state().getNativeBalance(sender);
  bool accepted = true;
  node.chain.validateBlockProposal(body, accepted);
  CHECK_FALSE(accepted);
  std::vector<CometExecTxResult> results;
  CHECK_THROWS_WITH(finalize(node.chain, body, results), Catch::Matchers::ContainsSubstring(reason));
  CHECK(results.empty());
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  CHECK_THROWS_WITH(node.replay(body, succeeded, gas), Catch::Matchers::ContainsSubstring(reason));
  CHECK(succeeded.empty());
  CHECK(gas.empty());
  CHECK(node.state().getHeight() == height);
  CHECK(node.nonce() == nonce);
  CHECK(node.state().getNativeBalance(sender) == balance);
  for (size_t i = 0; i + 1 < body.txs.size(); ++i) {
    CHECK_FALSE(node.chain.storage().getTxAdditionalData(Utils::sha3(body.txs[i])).has_value());
  }
  return Step{body, true, reason, {}, {}};
}

// An accepted decided body through ProcessProposal and FinalizeBlock, with the
// FinalizeBlock results, stored receipts, nonce and gross fee settlement checked.
Step accept(Node& node, const CometBlock& body, const std::vector<uint64_t>& declared) {
  INFO("accepted body at height " << body.height);
  REQUIRE(declared.size() + 1 == body.txs.size());
  uint64_t declaredTotal = 0;
  for (const auto gas : declared) declaredTotal += gas;
  CHECK(declaredTotal <= blockBudget);
  const auto nonce = node.nonce();
  const auto balance = node.state().getNativeBalance(sender);
  bool accepted = false;
  node.chain.validateBlockProposal(body, accepted);
  REQUIRE(accepted);
  std::vector<CometExecTxResult> results;
  REQUIRE_NOTHROW(finalize(node.chain, body, results));
  REQUIRE(results.size() == body.txs.size());
  uint256_t fees = 0;
  std::vector<uint64_t> used;
  for (size_t i = 0; i < declared.size(); ++i) {
    INFO("tx " << i);
    CHECK(results[i].gasWanted == static_cast<int64_t>(declared[i]));
    CHECK(results[i].gasUsed >= static_cast<int64_t>(baseGas));
    CHECK(results[i].gasUsed <= static_cast<int64_t>(declared[i]));
    if (body.height >= 11) CHECK(results[i].gasUsed == static_cast<int64_t>(declared[i]));
    const auto receipt = node.chain.storage().getTxAdditionalData(Utils::sha3(body.txs[i]));
    REQUIRE(receipt.has_value());
    CHECK(receipt->gasUsed == static_cast<uint64_t>(results[i].gasUsed));
    CHECK(receipt->succeeded == (results[i].code == 0));
    used.push_back(executedGas(*receipt));
    CHECK(used.back() <= receipt->gasUsed);
    if (body.height <= 10) CHECK(used.back() == receipt->gasUsed);
    fees += uint256_t(static_cast<uint64_t>(results[i].gasUsed)) * price;
  }
  CHECK(node.state().getHeight() == body.height);
  CHECK(node.nonce() == nonce + declared.size());
  CHECK(node.state().getNativeBalance(sender) == balance - fees);
  return Step{body, false, "", results, used};
}

// Replays every step on a node restored from a persisted snapshot.
void replaySteps(Node& node, const std::vector<Step>& steps) {
  for (const auto& step : steps) {
    INFO("replay height " << step.body.height << (step.rejected ? " rejected" : " accepted"));
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    if (step.rejected) {
      CHECK_THROWS_WITH(node.replay(step.body, succeeded, gas),
                        Catch::Matchers::ContainsSubstring(step.reason));
      CHECK(gas.empty());
      continue;
    }
    REQUIRE_NOTHROW(node.replay(step.body, succeeded, gas));
    REQUIRE(gas.size() + 1 == step.results.size());
    for (size_t i = 0; i < gas.size(); ++i) {
      CHECK(gas[i] == static_cast<uint64_t>(step.results[i].gasUsed));
      CHECK(succeeded[i] == (step.results[i].code == 0));
      const auto receipt = node.chain.storage().getTxAdditionalData(Utils::sha3(step.body.txs[i]));
      REQUIRE(receipt.has_value());
      CHECK(receipt->gasUsed == gas[i]);
      CHECK(executedGas(*receipt) == step.used[i]);
      CHECK(receipt->succeeded == succeeded[i]);
    }
  }
}

// Measures the used gas of spin(rounds) at `height` on a scratch node restored
// from `snapshot`, so the first-decline cells hold under either intrinsic profile.
uint64_t measureSpin(const std::string& snapshot, uint64_t height, uint64_t rounds, const std::string& label) {
  Node scratch(label);
  scratch.state().loadSnapshot(snapshot, false);
  REQUIRE(scratch.state().getHeight() + 1 == height);
  const auto body = blockAt(height, {scratch.sign(probe, spinData(rounds), scratch.nonce(), 1'000'000)});
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  REQUIRE_NOTHROW(scratch.replay(body, succeeded, gas));
  REQUIRE(succeeded == std::vector<bool>{true});
  const auto receipt = scratch.chain.storage().getTxAdditionalData(Utils::sha3(body.txs.front()));
  REQUIRE(receipt.has_value());
  return executedGas(*receipt);
}

void checkSameRows(const std::string& replayed, const std::string& original) {
  const auto replayRows = rows(replayed);
  const auto originalRows = rows(original);
  REQUIRE(replayRows.size() == originalRows.size());
  CHECK(static_cast<bool>(replayRows == originalRows));
}

// Deploys the native probe at `height` and returns the creation receipt gas.
uint64_t deployProbe(Node& node, uint64_t height, std::vector<Step>* steps = nullptr) {
  const auto body = blockAt(height, {node.sign(ProtocolContractAddresses.at("ContractManager"),
                                               createProbeData(), node.nonce(), 1'000'000)});
  auto step = accept(node, body, {1'000'000});
  REQUIRE(step.results.front().code == 0);
  REQUIRE_FALSE(node.state().getContractCode(probe).empty());
  if (steps != nullptr) steps->push_back(step);
  return static_cast<uint64_t>(step.results.front().gasUsed);
}

} // namespace JoinedGasMatrix

TEST_CASE("Joined signed tx/block intrinsic, tx-cap, block-budget and native-loop first-decline matrix "
          "with receipts, rollback and persisted replay at heights 9 to 12",
          "[regression][gas-joined-matrix]") {
  using namespace JoinedGasMatrix;
  Node original("gasMatrixOriginal");
  original.state().initChain(7, epochSeconds, {{validator, 10}});
  original.state().setBalance(sender, uint256_t("1000000000000000000000"));
  std::vector<Step> steps;

  // Height 8: native creation pays 21000 + the 50,000 native create entry.
  CHECK(deployProbe(original, 8) == baseGas + nativeCreate);
  const auto base = original.snapshot("base-8");

  // ---- Height 9 (legacy): exact block budget, above-cap tx still admitted. ----
  {
    const uint64_t n = original.nonce();
    const auto bigLoop = original.sign(probe, spinData(20'000), n, 21'500'000);
    const auto overFill = original.sign(eoa, {}, n + 1, 8'500'001);
    auto over = blockAt(9, {bigLoop, overFill});
    // PrepareProposal keeps only the first transaction within the budget.
    auto prepare = over;
    prepare.txs.pop_back();
    bool noChange = true;
    std::vector<size_t> selected;
    std::vector<Bytes> injected;
    original.chain.buildBlockProposal(1'000'000, prepare, noChange, selected, injected);
    CHECK(selected == std::vector<size_t>{0});
    steps.push_back(reject(original, over, "block gas budget"));

    const auto fill = original.sign(eoa, {}, n + 1, 8'500'000);
    steps.push_back(accept(original, blockAt(9, {bigLoop, fill}), {21'500'000, 8'500'000}));
    const auto& r = steps.back().results;
    CHECK(r[0].code == 0);
    CHECK(r[0].gasUsed == static_cast<int64_t>(baseGas + nativeCall + 20'000 * nativeCall));
    CHECK(r[1].code == 0);
    CHECK(r[1].gasUsed == static_cast<int64_t>(baseGas));
  }
  const auto after9 = original.snapshot("after-9");
  CHECK(stored(after9, "ticks") == 20'000);
  CHECK(stored(after9, "spins") == 1);

  // ---- Heights 10 (legacy) and 11 (Osaka): intrinsic and native-loop first decline. ----
  std::string afterPrevious = after9;
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    INFO("height " << height);
    const bool osaka = height >= 11;
    const auto pre = afterPrevious;
    const auto ticksBefore = stored(pre, "ticks");
    const auto spinsBefore = stored(pre, "spins");

    const uint64_t used = measureSpin(pre, height, 5, "gasMatrixMeasure" + std::to_string(height));
    const uint64_t legacySpin = baseGas + nativeCall + 5 * nativeCall;
    const uint64_t spinExtra = intrinsicExtra(spinData(5), false);
    CHECK(used == (osaka ? legacySpin + spinExtra : legacySpin));

    const uint64_t n = original.nonce();
    // Under-intrinsic by one gas: refused at CheckTx and every block boundary.
    const auto under = original.sign(eoa, richData, n, richIntrinsic - 1, richAccessList);
    REQUIRE(richIntrinsic == intrinsicOf(richData, false, 1, 2));
    int64_t gasWanted = 0;
    bool admitted = true;
    original.chain.checkTx(under, false, gasWanted, admitted);
    CHECK_FALSE(admitted);
    CHECK(original.chain.getUnconfirmedTx(Utils::sha3(under)) == nullptr);
    steps.push_back(reject(original, blockAt(height, {under}), "gas-domain/intrinsic preflight"));

    if (osaka) {
      // One gas above the Osaka cap, for a plain call and for the native loop
      // transaction form that was admitted at height 9.
      const auto overCap = original.sign(eoa, {}, n, txCap + 1);
      admitted = true;
      original.chain.checkTx(overCap, false, gasWanted, admitted);
      CHECK_FALSE(admitted);
      CHECK(original.chain.getUnconfirmedTx(Utils::sha3(overCap)) == nullptr);
      steps.push_back(reject(original, blockAt(height, {overCap}), "Osaka transaction gas limit"));
      steps.push_back(reject(original, blockAt(height, {original.sign(probe, spinData(20'000), n, 21'500'000)}),
                             "Osaka transaction gas limit"));
    }

    const auto atIntrinsic = original.sign(eoa, richData, n, richIntrinsic, richAccessList);
    const auto exact = original.sign(probe, spinData(5), n + 1, used);
    const auto decline = original.sign(probe, spinData(5), n + 2, used - 1);
    const auto exhaust = original.sign(probe, spinData(20'000), n + 3, txCap);
    steps.push_back(accept(original, blockAt(height, {atIntrinsic, exact, decline, exhaust}),
                           {richIntrinsic, used, used - 1, txCap}));
    const auto& r = steps.back().results;
    CHECK(r[0].code == 0);
    CHECK(r[0].gasUsed == static_cast<int64_t>(osaka ? richIntrinsic : baseGas));
    REQUIRE(floorOf(richData) < richIntrinsic);
    // Exact measured gas succeeds; one gas less is the first decline.
    CHECK(r[1].code == 0);
    CHECK(r[1].gasUsed == static_cast<int64_t>(used));
    CHECK(r[2].code != 0);
    CHECK(r[2].gasUsed == static_cast<int64_t>(used - 1));
    // The native loop entering one frame per round is ended by the tx gas cap.
    CHECK(r[3].code != 0);
    CHECK(r[3].gasUsed == static_cast<int64_t>(txCap));
    CHECK(steps.back().used == std::vector<uint64_t>{osaka ? richIntrinsic : baseGas, used, used - 1, txCap});

    const auto after = original.snapshot("after-" + std::to_string(height));
    // Only the successful spin(5) persisted; failed loops rolled back every tick.
    CHECK(stored(after, "ticks") == ticksBefore + 5);
    CHECK(stored(after, "spins") == spinsBefore + 1);
    afterPrevious = after;
  }
  const auto after10 = original.root + "/after-10";

  // ---- Height 12 (Osaka): exact block budget with cap-sized txs; one gas over is refused. ----
  {
    const uint64_t n = original.nonce();
    const auto first = original.sign(eoa, {}, n, txCap);
    const auto over = original.sign(eoa, {}, n + 1, blockBudget - txCap + 1);
    auto overBody = blockAt(12, {first, over});
    auto prepare = overBody;
    prepare.txs.pop_back();
    bool noChange = true;
    std::vector<size_t> selected;
    std::vector<Bytes> injected;
    original.chain.buildBlockProposal(1'000'000, prepare, noChange, selected, injected);
    CHECK(selected == std::vector<size_t>{0});
    steps.push_back(reject(original, overBody, "block gas budget"));
    const auto fit = original.sign(eoa, {}, n + 1, blockBudget - txCap);
    steps.push_back(accept(original, blockAt(12, {first, fit}), {txCap, blockBudget - txCap}));
    CHECK(steps.back().used == std::vector<uint64_t>{baseGas, baseGas});
  }
  const auto final12 = original.snapshot("after-12");
  CHECK(stored(final12, "ticks") == 20'010);
  CHECK(stored(final12, "spins") == 3);

  // ---- Persisted replay from the height-8 snapshot: every step, receipts and rows. ----
  {
    Node replay("gasMatrixReplay8");
    replay.state().loadSnapshot(base, false);
    REQUIRE(replay.state().getHeight() == 8);
    replaySteps(replay, steps);
    checkSameRows(replay.snapshot("after-12"), final12);
  }
  // ---- Persisted replay of the Osaka half from the height-10 snapshot. ----
  {
    Node replay("gasMatrixReplay10");
    replay.state().loadSnapshot(after10, false);
    REQUIRE(replay.state().getHeight() == 10);
    std::vector<Step> osakaSteps;
    for (const auto& step : steps) if (step.body.height >= 11) osakaSteps.push_back(step);
    REQUIRE(osakaSteps.size() == 6);
    replaySteps(replay, osakaSteps);
    checkSameRows(replay.snapshot("after-12"), final12);
  }
}

TEST_CASE("Every native entry charges and native CPU inside one body is not metered at heights 10 and 11",
          "[regression][native-entry-charge]") {
  using namespace JoinedGasMatrix;
  Node node("nativeEntryCharge");
  node.state().initChain(8, epochSeconds, {{validator, 10}});
  node.state().setBalance(sender, uint256_t("1000000000000000000000"));
  CHECK(deployProbe(node, 9) == baseGas + nativeCreate);
  const auto base = node.snapshot("base-9");

  const std::vector<Bytes> forms{
    tickData(), spinData(0), spinData(1), spinData(7), burnData(1), burnData(200'000)};
  // Legacy oracle: 21000 tx base + 1000 native entry + 1000 per nested native entry.
  const std::vector<uint64_t> legacy{
    baseGas + nativeCall,
    baseGas + nativeCall,
    baseGas + nativeCall + 1 * nativeCall,
    baseGas + nativeCall + 7 * nativeCall,
    baseGas + nativeCall,
    baseGas + nativeCall};

  std::vector<Step> steps;
  std::vector<std::vector<int64_t>> used;
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    INFO("height " << height);
    const uint64_t n = node.nonce();
    std::vector<Bytes> txs;
    std::vector<uint64_t> declared;
    for (size_t i = 0; i < forms.size(); ++i) {
      txs.push_back(node.sign(probe, forms[i], n + i, 1'000'000));
      declared.push_back(1'000'000);
    }
    steps.push_back(accept(node, blockAt(height, txs), declared));
    std::vector<int64_t> gas;
    for (size_t i = 0; i < forms.size(); ++i) {
      CHECK(steps.back().results[i].code == 0);
      gas.push_back(static_cast<int64_t>(steps.back().used[i]));
    }
    used.push_back(gas);
  }
  for (size_t i = 0; i < forms.size(); ++i) {
    INFO("form " << i);
    CHECK(used[0][i] == static_cast<int64_t>(legacy[i]));
  }
  // Height 11 keeps the same native entry charges and adds the calldata intrinsic once.
  for (size_t i = 0; i < forms.size(); ++i) {
    INFO("form " << i);
    CHECK(used[1][i] == used[0][i] + static_cast<int64_t>(intrinsicExtra(forms[i], false)));
  }
  // 200,000 burn rounds cost the same as one round: trusted native CPU is not metered.
  CHECK(used[0][4] == used[0][5]);
  const auto after = node.snapshot("after-11");
  CHECK(stored(after, "ticks") == 2 * (1 + 0 + 1 + 7));
  CHECK(stored(after, "spins") == 2 * 3);
  CHECK(stored(after, "sink") != 0);

  Node replay("nativeEntryChargeReplay");
  replay.state().loadSnapshot(base, false);
  replaySteps(replay, steps);
  checkSameRows(replay.snapshot("after-11"), after);
}

TEST_CASE("Height 11 charges the full type-2 intrinsic exactly once; height 10 unchanged",
          "[regression][intrinsic-charge]") {
  using namespace JoinedGasMatrix;
  Node node("intrinsicCharge");
  node.state().initChain(8, epochSeconds, {{validator, 10}});
  node.state().setBalance(sender, uint256_t("1000000000000000000000"));
  deployProbe(node, 9);
  const auto base = node.snapshot("base-9");

  const Bytes wide(1'000, 0x01);
  const uint64_t wideIntrinsic = 21'000 + 1'000 * 16;
  REQUIRE(wideIntrinsic == intrinsicOf(wide, false));
  {
    // Inclusion height 10: the historical estimate is unchanged.
    Gas gas(10'000'000);
    CHECK(node.state().estimateGas(EncodedCallMessage(sender, eoa, gas, uint256_t(0), wide)) == 24'149);
  }

  const Bytes initStop{0x00};
  const uint64_t tickIntrinsic = intrinsicOf(tickData(), false);
  std::vector<Step> steps;
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    INFO("height " << height);
    const bool osaka = height >= 11;
    const uint64_t n = node.nonce();
    std::vector<Bytes> txs{
      node.sign(eoa, richData, n, richIntrinsic, richAccessList),
      node.sign(probe, tickData(), n + 1, 1'000'000),
      node.sign(probe, spinData(3), n + 2, 1'000'000),
      node.sign(std::nullopt, initStop, n + 3, 1'000'000),
      node.sign(probe, tickData(), n + 4, tickIntrinsic + nativeCall - 1),
    };
    REQUIRE(floorOf(tickData()) < tickIntrinsic + nativeCall - 1);
    std::vector<uint64_t> declared{richIntrinsic, 1'000'000, 1'000'000, 1'000'000, tickIntrinsic + nativeCall - 1};
    uint64_t estimate = 0;
    if (osaka) {
      // Inclusion height 11: the estimate covers the full intrinsic and is admissible.
      Gas gas(10'000'000);
      const int64_t value = node.state().estimateGas(EncodedCallMessage(sender, eoa, gas, uint256_t(0), wide));
      CHECK(value == static_cast<int64_t>(floorOf(wide)));
      REQUIRE(floorOf(wide) > wideIntrinsic);
      estimate = static_cast<uint64_t>(std::max<int64_t>(value, 1));
      txs.push_back(node.sign(eoa, wide, n + 5, estimate));
      declared.push_back(estimate);
    }
    steps.push_back(accept(node, blockAt(height, txs), declared));
    const auto& r = steps.back().results;
    const auto& used = steps.back().used;
    CHECK(r[0].code == 0);
    CHECK(r[1].code == 0);
    CHECK(r[2].code == 0);
    CHECK(r[3].code == 0);
    if (!osaka) {
      CHECK(r[0].gasUsed == static_cast<int64_t>(baseGas));
      CHECK(r[1].gasUsed == static_cast<int64_t>(baseGas + nativeCall));
      CHECK(r[2].gasUsed == static_cast<int64_t>(baseGas + 4 * nativeCall));
      CHECK(r[3].gasUsed == 121'000);
      CHECK(r[4].code == 0);
      CHECK(r[4].gasUsed == static_cast<int64_t>(baseGas + nativeCall));
    } else {
      CHECK(used[0] == richIntrinsic);
      CHECK(used[1] == tickIntrinsic + nativeCall);
      CHECK(used[2] == intrinsicOf(spinData(3), false) + 4 * nativeCall);
      CHECK(used[3] == 121'000 + intrinsicExtra(initStop, true));
      // First decline: one gas below intrinsic + native entry fails, full limit charged.
      CHECK(r[4].code != 0);
      CHECK(r[4].gasUsed == static_cast<int64_t>(tickIntrinsic + nativeCall - 1));
      CHECK(r[5].code == 0);
      CHECK(used[5] == floorOf(wide));
    }
  }
  const auto after = node.snapshot("after-11");
  // tick (1) + spin(3) (3) per height; the declined height-11 tick rolled back.
  CHECK(stored(after, "ticks") == (1 + 3 + 1) + (1 + 3));

  Node replay("intrinsicChargeReplay");
  replay.state().loadSnapshot(base, false);
  replaySteps(replay, steps);
  checkSameRows(replay.snapshot("after-11"), after);
}

TEST_CASE("Cap-sized zero calldata pays the calldata floor at height 11 and is refused above the cap",
          "[regression][calldata-bulk]") {
  using namespace JoinedGasMatrix;
  // 21000 + 4 * 4,189,054 = 16,777,216: the largest zero calldata by intrinsic gas alone.
  constexpr uint64_t fitting = (txCap - 21'000) / 4;
  static_assert(21'000 + 4 * fitting == txCap);
  const Bytes fits(fitting, 0x00);
  REQUIRE(intrinsicOf(fits, false) == txCap);
  // From height 11 the EIP-7623 floor decides: 21000 + 10 * 1,675,621 = 16,777,210.
  constexpr uint64_t floorFitting = (txCap - 21'000) / 10;
  const Bytes floorFits(floorFitting, 0x00);
  const Bytes over(floorFitting + 1, 0x00);
  REQUIRE(floorOf(floorFits) == txCap - 6);
  REQUIRE(floorOf(over) == txCap + 4);

  Node node("calldataBulk");
  node.state().initChain(9, epochSeconds, {{validator, 10}});
  node.state().setBalance(sender, uint256_t("1000000000000000000000"));
  const auto base = node.snapshot("base-9");
  std::vector<Step> steps;

  // Height 10: the historical flat base charge is unchanged.
  steps.push_back(accept(node, blockAt(10, {node.sign(eoa, fits, node.nonce(), txCap)}), {txCap}));
  CHECK(steps.back().results[0].code == 0);
  CHECK(steps.back().results[0].gasUsed == static_cast<int64_t>(baseGas));

  // Height 11: one byte more cannot be admitted at any gas limit.
  const uint64_t n = node.nonce();
  const auto underFloor = node.sign(eoa, over, n, txCap);
  const auto legacyFitting = node.sign(eoa, fits, n, txCap);
  const auto overCap = node.sign(eoa, over, n, txCap + 4);
  for (const auto& raw : {underFloor, legacyFitting, overCap}) {
    int64_t wanted = 0;
    bool admitted = true;
    node.chain.checkTx(raw, false, wanted, admitted);
    CHECK_FALSE(admitted);
    CHECK(node.chain.getUnconfirmedTx(Utils::sha3(raw)) == nullptr);
  }
  steps.push_back(reject(node, blockAt(11, {underFloor}), "gas-domain/intrinsic preflight"));
  steps.push_back(reject(node, blockAt(11, {legacyFitting}), "gas-domain/intrinsic preflight"));
  steps.push_back(reject(node, blockAt(11, {overCap}), "Osaka transaction gas limit"));

  // The fitting tx is charged the whole cap and pays the whole fee.
  steps.push_back(accept(node, blockAt(11, {node.sign(eoa, floorFits, n, txCap)}), {txCap}));
  CHECK(steps.back().results[0].code == 0);
  CHECK(steps.back().results[0].gasUsed == static_cast<int64_t>(txCap));
  CHECK(steps.back().used[0] == floorOf(floorFits));
  const auto after = node.snapshot("after-11");

  Node replay("calldataBulkReplay");
  replay.state().loadSnapshot(base, false);
  replaySteps(replay, steps);
  checkSameRows(replay.snapshot("after-11"), after);
}
