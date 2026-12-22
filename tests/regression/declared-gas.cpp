// The declared gas limit, the used gas and the gas estimates.
//
// From the first height above ContractActivation::lastLegacyHeight:
//   - the sender pays the declared gas limit x 2.5 gwei, all burned, whatever the
//     transaction result; receipts, FinalizeBlock and block totals show that gas;
//   - the really used gas, max(gross gas, EIP-7623 floor), is a separate field;
//   - a gas limit must cover max(intrinsic, floor) at every admission point;
//   - eth_estimateGas uses the next block's rules, the access list, the floor and
//     the EIP-7825 cap.
// eth_call refuses gas above INT64_MAX at every height.
//
// Oracles come from the EIP texts, not from product helpers:
//   intrinsic = 21000 + 4/zero byte + 16/nonzero byte + 2400/address + 1900/key
//               + 2/initcode word (CREATE)
//   floor     = 21000 + 10 * (zero bytes + 4 * nonzero bytes)
#include "libs/catch2/catch_amalgamated.hpp"
#include "libs/zpp_bits.h"

#include "contract/activation.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "net/http/jsonrpc/call.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace DeclaredGas {

constexpr uint64_t legacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t txCap = 16'777'216;
constexpr uint64_t epochSeconds = 1'700'000'000;

const PrivKey signerKey(Hash(uint256_t(21)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address eoa(Hex::toBytes("0xa0000000000000000000000000000000000000f1"));

// The field does not exist before this change; the tests must still build there.
template <typename Row> std::optional<uint64_t> executionGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed;
  else return std::nullopt;
}

uint64_t intrinsicOf(const Bytes& data, bool create = false, uint64_t addresses = 0, uint64_t keys = 0) {
  uint64_t gas = 21'000 + 2'400 * addresses + 1'900 * keys;
  for (const auto byte : data) gas += byte == 0 ? 4 : 16;
  if (create) gas += 2 * ((uint64_t(data.size()) + 31) / 32);
  return gas;
}
uint64_t floorOf(const Bytes& data) {
  uint64_t gas = 21'000;
  for (const auto byte : data) gas += byte == 0 ? 10 : 40;
  return gas;
}

std::string quantity(uint64_t value) { return std::format("0x{:x}", value); }

Bytes deployment(const Bytes& runtime) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  return init;
}

const Bytes reverter{0x5f, 0x5f, 0xfd};
const Bytes looper{0x5b, 0x5f, 0x56}; // JUMPDEST PUSH0 JUMP
// No calldata: SSTORE(0, BALANCE(ORIGIN)). Any calldata: return SLOAD(0).
const Bytes balanceProbe{0x36, 0x60, 0x09, 0x57, 0x32, 0x31, 0x5f, 0x55, 0x00,
                         0x5b, 0x5f, 0x54, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
// Writes slot 0 only when NUMBER is the first height with the new rules.
const Bytes heightGate = [] {
  const uint64_t first = legacy + 1;
  Bytes code{0x43, 0x63};
  for (int shift = 24; shift >= 0; shift -= 8) code.push_back(static_cast<uint8_t>(first >> shift));
  const Bytes rest{0x14, 0x60, 0x0b, 0x57, 0x00, 0x5b, 0x60, 0x01, 0x5f, 0x55, 0x00};
  code.insert(code.end(), rest.begin(), rest.end());
  return code;
}();

const Address reverterAt = generateContractAddress(uint64_t(0), sender);
const Address looperAt = generateContractAddress(uint64_t(1), sender);
const Address probeAt = generateContractAddress(uint64_t(2), sender);
const Address gateAt = generateContractAddress(uint64_t(3), sender);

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

struct Node {
  const std::string root;
  const Options options;
  std::unique_ptr<Blockchain> owner;
  Blockchain& chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      owner(std::make_unique<Blockchain>(options, root)), chain(*owner) {}

  State& state() { return chain.state(); }
  uint64_t nonce() { return state().getNativeNonce(sender); }

  Bytes sign(const std::optional<Address>& to, const Bytes& data, uint64_t nonce, uint64_t gas,
             const std::vector<AccessListEntry>& accessList = {}, const uint256_t& value = 0,
             uint64_t maxFee = price) const {
    return TxBlock(to, sender, data, options.getChainID(), nonce, value, 0, maxFee, gas, signerKey,
                   accessList).rlpSerialize();
  }
  std::vector<CometExecTxResult> finalize(const CometBlock& block) {
    std::vector<CometExecTxResult> results;
    Bytes appHash;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
    return results;
  }
  void replay(const CometBlock& body, std::vector<bool>& succeeded, std::vector<uint64_t>& gas) {
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(FinalizedBlock::fromCometBlock(body, options.getChainID()), succeeded, gas, updates);
  }
  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
  // Genesis, then the four contracts, then empty blocks up to `height`.
  void start(uint64_t height) {
    state().initChain(legacy - 3, epochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
    std::vector<Bytes> deployments;
    for (const auto& runtime : {reverter, looper, balanceProbe, heightGate}) {
      deployments.push_back(sign(std::nullopt, deployment(runtime), deployments.size(), 1'000'000));
    }
    const auto results = finalize(blockAt(legacy - 2, deployments));
    for (const auto& result : results) REQUIRE(result.code == 0);
    REQUIRE(state().getContractCode(gateAt) == heightGate);
    while (state().getHeight() < height) (void)finalize(blockAt(state().getHeight() + 1, {}));
  }
};

json transactionRequest(json transaction) { return json{{"params", json::array({std::move(transaction), "latest"})}}; }
json hashRequest(const Bytes& raw) { return json{{"params", json::array({Utils::sha3(raw).hex(true).get()})}}; }

json estimateRequest(const std::optional<Address>& to, const Bytes& data, const json& accessList = nullptr,
                     const std::optional<std::string>& gas = std::nullopt) {
  json transaction{{"from", sender.hex(true).get()}, {"data", Hex::fromBytes(data, true).get()}};
  if (to) transaction["to"] = to->hex(true).get();
  if (!accessList.is_null()) transaction["accessList"] = accessList;
  if (gas) transaction["gas"] = *gas;
  return transactionRequest(transaction);
}
uint64_t estimate(Node& node, const json& request) {
  return std::stoull(node.chain.eth_estimateGas(request).get<std::string>().substr(2), nullptr, 16);
}

} // namespace DeclaredGas

TEST_CASE("Charges the declared gas for every transaction result from the first height after activation",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  Node node("declaredGasSettlement");
  node.start(legacy - 1);
  const auto base = node.snapshot("base");
  const Bytes wide(1'000, 0x01);
  const Bytes initStop{0x00};
  const Bytes initRevert{0x5f, 0x5f, 0xfd};
  const uint256_t value = 7;

  std::vector<CometBlock> bodies;
  std::map<Bytes, json> receipts;
  for (const uint64_t height : {legacy, legacy + 1}) {
    INFO("height " << height);
    const bool activated = height > legacy;
    const uint64_t n = node.nonce();
    const auto balance = node.state().getNativeBalance(sender);
    const auto paid = node.state().getNativeBalance(eoa);
    struct Case { std::string label; Bytes raw; uint64_t limit; bool succeeds; uint64_t legacyUsed; uint64_t used; };
    const std::vector<Case> cases{
      {"transfer", node.sign(eoa, {}, n, 90'000, {}, value), 90'000, true, 21'000, 21'000},
      {"calldata below its floor", node.sign(eoa, wide, n + 1, 100'000), 100'000, true, 21'000, 61'000},
      {"revert", node.sign(reverterAt, {}, n + 2, 80'000, {}, value), 80'000, false, 21'004, 21'004},
      {"out of gas", node.sign(looperAt, {}, n + 3, 70'000), 70'000, false, 70'000, 70'000},
      {"creation", node.sign(std::nullopt, initStop, n + 4, 300'000), 300'000, true, 121'000, 121'006},
      {"reverted creation", node.sign(std::nullopt, initRevert, n + 5, 300'000), 300'000, false,
       121'004, 121'004 + 3 * 16 + 2},
      {"exact limit", node.sign(eoa, {}, n + 6, 21'000), 21'000, true, 21'000, 21'000},
    };
    std::vector<Bytes> raws;
    for (const auto& c : cases) raws.push_back(c.raw);
    const auto body = blockAt(height, raws);
    bool accepted = false;
    node.chain.validateBlockProposal(body, accepted);
    REQUIRE(accepted);
    const auto results = node.finalize(body);
    REQUIRE(results.size() == cases.size() + 1);
    bodies.push_back(body);

    uint64_t total = 0;
    for (size_t i = 0; i < cases.size(); ++i) {
      const auto& c = cases[i];
      INFO(c.label);
      const uint64_t charged = activated ? c.limit : c.legacyUsed;
      total += charged;
      CHECK((results[i].code == 0) == c.succeeds);
      CHECK(results[i].gasWanted == static_cast<int64_t>(c.limit));
      CHECK(results[i].gasUsed == static_cast<int64_t>(charged));
      const auto row = node.chain.storage().getTxAdditionalData(Utils::sha3(c.raw));
      REQUIRE(row.has_value());
      CHECK(row->gasUsed == charged);
      CHECK(row->succeeded == c.succeeds);
      CHECK(executionGas(*row) == (activated ? std::optional<uint64_t>(c.used) : std::nullopt));
      const json receipt = node.chain.eth_getTransactionReceipt(hashRequest(c.raw));
      CHECK(receipt.at("status") == (c.succeeds ? "0x1" : "0x0"));
      CHECK(receipt.at("gasUsed") == quantity(charged));
      CHECK(receipt.at("cumulativeGasUsed") == quantity(total));
      CHECK(receipt.contains("executionGasUsed") == activated);
      if (receipt.contains("executionGasUsed")) CHECK(receipt.at("executionGasUsed") == quantity(c.used));
      receipts[c.raw] = receipt;
    }
    const json block = node.chain.eth_getBlockByNumber(json{{"params", json::array({quantity(height), false})}});
    CHECK(block.at("gasUsed") == quantity(total));
    // Only the successful transfer moved value; everything else the sender lost is burned.
    CHECK(node.state().getNativeBalance(eoa) == paid + value);
    CHECK(node.state().getNativeBalance(sender) == balance - value - uint256_t(total) * price);
    CHECK(node.state().getNativeBalance(Secp256k1::toAddress(PubKey(validator))) == 0);
    CHECK(node.nonce() == n + cases.size());
  }
  const auto after = node.snapshot("after");

  SECTION("replay from a snapshot is identical") {
    Node replay("settlementReplay");
    replay.state().loadSnapshot(base, false);
    for (const auto& body : bodies) (void)replay.finalize(body);
    for (const auto& [raw, receipt] : receipts) {
      CHECK(replay.chain.eth_getTransactionReceipt(hashRequest(raw)) == receipt);
    }
    CHECK(static_cast<bool>(rows(replay.snapshot("after")) == rows(after)));
  }
  SECTION("stored rows survive a restart") {
    const auto root = node.root;
    const auto options = node.options;
    node.owner.reset();
    Blockchain reopened(options, root);
    for (const auto& [raw, receipt] : receipts) {
      const auto row = reopened.storage().getTxAdditionalData(Utils::sha3(raw));
      REQUIRE(row.has_value());
      CHECK(quantity(row->gasUsed) == receipt.at("gasUsed").get<std::string>());
      CHECK(executionGas(*row).has_value() == receipt.contains("executionGasUsed"));
      if (receipt.contains("executionGasUsed")) {
        CHECK(quantity(executionGas(*row).value_or(0)) == receipt.at("executionGasUsed").get<std::string>());
      }
    }
  }
}

TEST_CASE("Execution sees the sender balance after the whole declared fee",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  Node node("observedBalance");
  node.start(legacy - 1);
  for (const uint64_t height : {legacy, legacy + 1}) {
    INFO("height " << height);
    const auto before = node.state().getNativeBalance(sender);
    const auto results = node.finalize(blockAt(height, {node.sign(probeAt, {}, node.nonce(), 500'000)}));
    REQUIRE(results.front().code == 0);
    Gas gas(1'000'000);
    const Bytes any{0x01};
    const uint256_t observed = UintConv::bytesToUint256(
      node.state().ethCall(EncodedCallMessage(sender, probeAt, gas, uint256_t(0), any)));
    CHECK(observed == before - uint256_t(500'000) * price);
    // Legacy returns unused gas after the body. Afterwards nothing comes back:
    // what the contract saw is the final balance.
    const auto after = node.state().getNativeBalance(sender);
    if (height > legacy) CHECK(after == observed);
    else CHECK(after > observed);
  }
}

TEST_CASE("The calldata floor boundary is the same at every admission point",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  const Bytes wide(1'000, 0x01);
  Bytes mixed(300, 0x01);
  mixed.resize(1'000, 0x00);
  // The access list lifts the intrinsic side only, never the floor.
  const std::vector<AccessListEntry> small{AccessListEntry{eoa, {Bytes(32, 0x01)}}};
  const std::vector<AccessListEntry> large{AccessListEntry{eoa, std::vector<Bytes>(20, Bytes(32, 0x02))}};
  Bytes initcode(1'000, 0x01);
  initcode[0] = 0x00;
  struct Case { std::string label; std::optional<Address> to; Bytes data; std::vector<AccessListEntry> list;
                uint64_t intrinsic; uint64_t floor; };
  const std::vector<Case> cases{
    {"empty", eoa, {}, {}, 21'000, 21'000},
    {"nonzero bytes", eoa, wide, {}, 37'000, 61'000},
    {"mixed bytes", eoa, mixed, {}, 28'600, 40'000},
    {"floor above a small access list", eoa, wide, small, 41'300, 61'000},
    {"access list above the floor", eoa, wide, large, 77'400, 61'000},
    {"initcode", std::nullopt, initcode, {}, 37'052, 60'970},
  };
  for (const auto& c : cases) {
    DYNAMIC_SECTION(c.label) {
      REQUIRE(c.intrinsic == intrinsicOf(c.data, !c.to, c.list.size(), c.list.empty() ? 0 : c.list[0].storageKeys.size()));
      REQUIRE(c.floor == floorOf(c.data));
      Node node("declaredGasFloor");
      node.start(legacy - 1);
      for (const uint64_t height : {legacy, legacy + 1}) {
        INFO("height " << height);
        const uint64_t minimum = height > legacy ? std::max(c.intrinsic, c.floor) : c.intrinsic;
        const uint64_t n = node.nonce();
        const auto below = node.sign(c.to, c.data, n, minimum - 1, c.list);
        const auto exact = node.sign(c.to, c.data, n, minimum, c.list);
        for (const bool enough : {false, true}) {
          INFO("limit covers the minimum: " << enough);
          const Bytes& raw = enough ? exact : below;
          const json sent = jsonrpc::call(json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "eth_sendRawTransaction"},
            {"params", json::array({Hex::fromBytes(raw, true).get()})}}, node.chain);
          REQUIRE(sent.contains("error"));
          // The chain is offline: an admitted transaction gets as far as the relay.
          CHECK((sent.at("error").at("message") == "Error relaying transaction via CometBFT") == enough);
          int64_t wanted = 0;
          bool admitted = !enough;
          node.chain.checkTx(raw, false, wanted, admitted);
          CHECK(admitted == enough);
          auto prepare = blockAt(height, {raw});
          prepare.txs.pop_back();
          bool noChange = true;
          std::vector<size_t> selected;
          std::vector<Bytes> injected;
          node.chain.buildBlockProposal(1'000'000, prepare, noChange, selected, injected);
          CHECK(selected == (enough ? std::vector<size_t>{0} : std::vector<size_t>{}));
          bool accepted = !enough;
          node.chain.validateBlockProposal(blockAt(height, {raw}), accepted);
          CHECK(accepted == enough);
        }
        // Validity follows the block's own height when State is one block behind.
        if (height == legacy && c.floor > c.intrinsic) {
          const TxBlock tx(exact, node.options.getChainID());
          CHECK(node.state().validateTransaction(tx, false, nullptr, legacy));
          CHECK_FALSE(node.state().validateTransaction(tx, false, nullptr, legacy + 1));
        }
        const auto balance = node.state().getNativeBalance(sender);
        std::vector<bool> succeeded;
        std::vector<uint64_t> gas;
        CHECK_THROWS_WITH(node.finalize(blockAt(height, {below})),
                          Catch::Matchers::ContainsSubstring("gas-domain/intrinsic preflight"));
        CHECK_THROWS_WITH(node.replay(blockAt(height, {below}), succeeded, gas),
                          Catch::Matchers::ContainsSubstring("gas-domain/intrinsic preflight"));
        CHECK(node.state().getNativeBalance(sender) == balance);
        CHECK(node.state().getHeight() == height - 1);
        std::vector<CometExecTxResult> results;
        REQUIRE_NOTHROW(results = node.finalize(blockAt(height, {exact})));
        // A creation also needs the 100,000 creation charge, so it runs out of gas.
        CHECK((results.front().code == 0) == c.to.has_value());
        if (height > legacy) {
          CHECK(results.front().gasUsed == static_cast<int64_t>(minimum));
          CHECK(executionGas(*node.chain.storage().getTxAdditionalData(Utils::sha3(exact))) == minimum);
          CHECK(node.state().getNativeBalance(sender) == balance - uint256_t(minimum) * price);
        }
      }
    }
  }
}

TEST_CASE("A transaction below the floor cannot displace a valid one with the same nonce in a proposal",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  Node node("proposalRanking");
  node.start(legacy);
  // The invalid candidate declares more gas, so it ranks first by total fee.
  const uint64_t n = node.nonce();
  auto prepare = blockAt(legacy + 1, {node.sign(eoa, Bytes(1'000, 0x01), n, 60'999), node.sign(eoa, {}, n, 21'000)});
  prepare.txs.pop_back();
  bool noChange = true;
  std::vector<size_t> selected;
  std::vector<Bytes> injected;
  node.chain.buildBlockProposal(1'000'000, prepare, noChange, selected, injected);
  CHECK(selected == std::vector<size_t>{1});
}

TEST_CASE("Gas estimates use the next block's rules, the access list, the floor and the cap",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  // The margin is 1.05 for an inclusion height past the legacy heights.
  const auto margin = [](uint64_t used) { return static_cast<uint64_t>(static_cast<double>(used) * 1.05); };
  const Bytes wide(1'000, 0x01);
  const json list = json::array({json{{"address", eoa.hex(true).get()},
    {"storageKeys", json::array({Hash(uint256_t(1)).hex(true).get(), Hash(uint256_t(2)).hex(true).get()})}}});
  const std::vector<AccessListEntry> entries{
    AccessListEntry{eoa, {Hash(uint256_t(1)).asBytes(), Hash(uint256_t(2)).asBytes()}}};
  Node node("declaredGasEstimate");
  node.start(legacy - 1);

  // The transaction would enter the last legacy block: nothing changes.
  CHECK(estimate(node, estimateRequest(eoa, wide)) == 24'149);
  CHECK(estimate(node, estimateRequest(eoa, wide, list)) == 24'149);
  const uint64_t gateLegacy = estimate(node, estimateRequest(gateAt, {}));
  CHECK(gateLegacy < 25'000);

  (void)node.finalize(blockAt(legacy, {}));
  const auto before = node.snapshot("before");
  CHECK(estimate(node, estimateRequest(eoa, {})) == margin(21'000));
  // 37,000 x 1.05 = 38,850 is below the exact floor.
  CHECK(estimate(node, estimateRequest(eoa, wide)) == 61'000);
  CHECK(estimate(node, estimateRequest(eoa, {}, list)) == margin(21'000 + 2'400 + 2 * 1'900));
  CHECK(estimate(node, estimateRequest(std::nullopt, Bytes{0x00})) == margin(121'006));
  // The contract writes storage only at the first new height: State is still at
  // the last legacy height, the estimate already covers that write.
  const uint64_t gate = estimate(node, estimateRequest(gateAt, {}));
  CHECK(gate > 40'000);
  // Declared gas alone does not raise the estimate, and it never passes the cap.
  CHECK(estimate(node, estimateRequest(eoa, {}, nullptr, "0x3b9aca00")) == margin(21'000));
  CHECK(estimate(node, estimateRequest(eoa, {}, nullptr, "0x7fffffffffffffff")) == margin(21'000));
  const Bytes bulk(1'600'000, 0x00);
  CHECK(estimate(node, estimateRequest(eoa, bulk, nullptr, "0xffffffff")) == 16'021'000);
  const Bytes heavy(950'000, 0x01); // intrinsic 15,221,000; floor 38,021,000 is above the cap
  CHECK_THROWS(node.chain.eth_estimateGas(estimateRequest(eoa, heavy, nullptr, "0xffffffff")));
  json longList = json::array({json{{"address", eoa.hex(true).get()}, {"storageKeys", json::array()}}});
  for (uint64_t i = 0; i < 8'500; ++i) longList[0]["storageKeys"].push_back(Hash(uint256_t(i)).hex(true).get());
  // 21,000 + 2,400 + 16,150,000 = 16,173,400 fits; x 1.05 would not.
  CHECK(estimate(node, estimateRequest(eoa, {}, longList, "0xffffffff")) == txCap);
  // A transaction that cannot be admitted with the offered gas has no estimate.
  CHECK_THROWS(node.chain.eth_estimateGas(estimateRequest(eoa, wide, nullptr, quantity(60'999))));
  CHECK(estimate(node, estimateRequest(eoa, wide, nullptr, quantity(61'000))) == 61'000);
  // No simulation changed State.
  CHECK(static_cast<bool>(rows(node.snapshot("unchanged")) == rows(before)));

  for (const auto& malformed : {json("0x"), json::array({json::object()}), json::array({"0x"}),
                                json::array({json{{"address", eoa.hex(true).get()}, {"storageKeys", "0x"}}})}) {
    bool threw = false;
    try {
      (void)node.chain.eth_estimateGas(estimateRequest(eoa, {}, malformed));
    } catch (const jsonrpc::Error&) {
      threw = true;
    }
    CHECK(threw);
  }

  // Every estimate is a usable gas limit in the first new block.
  const uint64_t n = node.nonce();
  const auto body = blockAt(legacy + 1, {
    node.sign(eoa, wide, n, 61'000),
    node.sign(eoa, {}, n + 1, margin(21'000 + 2'400 + 2 * 1'900), entries),
    node.sign(gateAt, {}, n + 2, gate),
    node.sign(std::nullopt, Bytes{0x00}, n + 3, margin(121'006)),
  });
  std::vector<CometExecTxResult> results;
  REQUIRE_NOTHROW(results = node.finalize(body));
  for (const auto& result : results) CHECK(result.code == 0);
}

TEST_CASE("The estimate margin is 1.15 for a legacy inclusion height and 1.05 after it",
          "[regression][declared-gas][estimate-margin]") {
  using namespace DeclaredGas;
  // Truncated double products, as the product computes them.
  const auto times = [](uint64_t used, double factor) {
    return static_cast<uint64_t>(static_cast<double>(used) * factor);
  };
  Node node("estimateMargin");
  node.start(legacy - 1);
  // The transaction would enter the last legacy block: 1.15, bit for bit.
  CHECK(estimate(node, estimateRequest(eoa, {})) == 24'149); // 21,000 x 1.15 = 24,149.999...
  CHECK(times(21'000, 1.15) == 24'149);
  CHECK(estimate(node, estimateRequest(eoa, Bytes(1'000, 0x01))) == 24'149); // calldata is not charged there

  (void)node.finalize(blockAt(legacy, {}));
  // The transaction would enter the first new block: 1.05.
  CHECK(estimate(node, estimateRequest(eoa, {})) == 22'050);
  CHECK(times(21'000, 1.05) == 22'050);
  CHECK(estimate(node, estimateRequest(std::nullopt, Bytes{0x00})) == 127'056);
  CHECK(times(121'006, 1.05) == 127'056);
  const json pair = json::array({json{{"address", eoa.hex(true).get()},
    {"storageKeys", json::array({Hash(uint256_t(1)).hex(true).get(), Hash(uint256_t(2)).hex(true).get()})}}});
  CHECK(estimate(node, estimateRequest(eoa, {}, pair)) == 28'560); // (21,000 + 2,400 + 2 x 1,900) x 1.05
  // 21,000 + 2,400 + 8,000 x 1,900 = 15,223,400: x 1.05 = 15,984,570 fits under
  // the cap, x 1.15 = 17,506,910 would have been capped.
  json keys = json::array({json{{"address", eoa.hex(true).get()}, {"storageKeys", json::array()}}});
  for (uint64_t i = 0; i < 8'000; ++i) keys[0]["storageKeys"].push_back(Hash(uint256_t(i)).hex(true).get());
  CHECK(estimate(node, estimateRequest(eoa, {}, keys, "0xffffffff")) == 15'984'570);
  CHECK(15'984'570 < txCap);
  CHECK(times(15'223'400, 1.15) > txCap);
}

TEST_CASE("Simulations refuse gas above the signed EVM domain at every height",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  Node node("gasDomain");
  node.start(legacy - 1);
  for (const uint64_t height : {legacy - 1, legacy, legacy + 1}) {
    INFO("state height " << height);
    if (node.state().getHeight() < height) (void)node.finalize(blockAt(height, {}));
    for (const bool create : {false, true}) {
      INFO("create " << create);
      const auto request = [&](const std::string& method, const std::string& gas) {
        json transaction{{"from", sender.hex(true).get()}, {"gas", gas}, {"data", "0x00"}};
        if (!create) transaction["to"] = eoa.hex(true).get();
        return jsonrpc::call(json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", method},
          {"params", json::array({transaction, "latest"})}}, node.chain);
      };
      for (const std::string method : {"eth_call", "eth_estimateGas"}) {
        INFO(method);
        for (const std::string gas : {"0x8000000000000000", "0xffffffffffffffff"}) {
          const json refused = request(method, gas);
          REQUIRE(refused.contains("error"));
          CHECK(refused.at("error").at("code") == -32602);
        }
        CHECK(request(method, "0x7fffffffffffffff").contains("result"));
      }
    }
  }
}

TEST_CASE("Transaction rows written before the new field stay readable and byte identical",
          "[regression][declared-gas]") {
  using namespace DeclaredGas;
  const auto root = SDKTestSuite::createTestDumpPath("declaredGasStoredRows");
  const auto options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  // hash | gasUsed little endian | succeeded | contractAddress: 61 bytes.
  const Hash hash(uint256_t(77));
  Bytes row(hash.begin(), hash.end());
  const Bytes gas{0x08, 0x52, 0, 0, 0, 0, 0, 0};
  row.insert(row.end(), gas.begin(), gas.end());
  row.push_back(1);
  row.insert(row.end(), eoa.begin(), eoa.end());
  REQUIRE(row.size() == 61);
  TxAdditionalData data{.hash = hash, .gasUsed = 21'000, .succeeded = true, .contractAddress = eoa};
  chain.storage().putTxAdditionalData(data);
  const auto read = chain.storage().getTxAdditionalData(hash);
  REQUIRE(read.has_value());
  CHECK(read->gasUsed == 21'000);
  CHECK(read->succeeded);
  CHECK(read->contractAddress == eoa);
  CHECK_FALSE(executionGas(*read).has_value());
  Bytes encoded;
  zpp::bits::out out(encoded);
  REQUIRE(zpp::bits::success(out(data)));
  CHECK(encoded == row);
  TxAdditionalData decoded;
  zpp::bits::in in(row);
  REQUIRE(zpp::bits::success(in(decoded)));
  CHECK(decoded.hash == hash);
  CHECK(decoded.gasUsed == 21'000);
}
