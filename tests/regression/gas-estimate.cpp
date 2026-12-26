/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// A transaction sent with exactly the gas that
// eth_estimateGas returns must succeed. The sender pays the whole declared gas, so
// a limit that is too low costs that whole amount for a failed transaction.
//
// The estimate was the gas used in one run with a high limit, times 1.05. That is
// too low for a contract that needs more gas left than it uses:
//   - a contract may ask how much gas is left (the GAS opcode);
//   - every call passes on at most 63/64 of the remaining gas, so work that is many
//     calls deep needs more gas at the start than the work uses.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/common.h"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gas_estimate {

constexpr uint64_t kLegacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t kPrice = 2'500'000'000;
constexpr uint64_t kEpochSeconds = 1'700'000'000;
constexpr uint32_t kThreshold = 300'000;

const PrivKey signerKey(Hash(uint256_t(0x5132)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address receiver(Hex::toBytes("0x00000000000000000000000000000000000005f2"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

// Reverts unless more than kThreshold gas is left. Uses almost nothing itself.
const Bytes thresholdRuntime{
  0x62, uint8_t(kThreshold >> 16), uint8_t((kThreshold >> 8) & 0xff), uint8_t(kThreshold & 0xff), // PUSH3
  0x5a, 0x11, 0x60, 0x0c, 0x57, // GAS > threshold: jump to the end
  0x5f, 0x5f, 0xfd,             // REVERT(0, 0)
  0x5b, 0x00};                  // STOP

// Calldata word n: call itself with n - 1 and revert when that call fails. With
// n = 0 it writes 1 to the storage slots 8 down to 1.
const Bytes deepRuntime{
  0x5f, 0x35, 0x80, 0x60, 0x16, 0x57,                   // n != 0: jump to 0x16
  0x60, 0x08,                                           // i = 8
  0x5b, 0x60, 0x01, 0x81, 0x55,                         // 0x08: SSTORE(i, 1)
  0x60, 0x01, 0x90, 0x03, 0x80, 0x60, 0x08, 0x57, 0x00, // i -= 1, repeat until 0
  0x5b, 0x60, 0x01, 0x90, 0x03, 0x5f, 0x52,             // 0x16: memory word 0 = n - 1
  0x5f, 0x5f, 0x60, 0x20, 0x5f, 0x5f, 0x30, 0x5a, 0xf1, // CALL(self, memory word 0)
  0x60, 0x2c, 0x57, 0x5f, 0x5f, 0xfd,                   // failed: REVERT(0, 0)
  0x5b, 0x00};                                          // 0x2c: STOP

const Bytes revertRuntime{0x5f, 0x5f, 0xfd};

const Address thresholdAt = generateContractAddress(uint64_t(0), sender);
const Address deepAt = generateContractAddress(uint64_t(1), sender);
const Address revertAt = generateContractAddress(uint64_t(2), sender);

Bytes deployment(const Bytes& runtime) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  return init;
}

Bytes word(uint64_t value) { return Hash(uint256_t(value)).asBytes(); }

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> out;
  for (const auto& row : db.getBatch(Bytes{})) out.emplace(row.key, row.value);
  return out;
}

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {
    state().initChain(kLegacy - 4, kEpochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
    for (const auto& runtime : {thresholdRuntime, deepRuntime, revertRuntime}) {
      REQUIRE(send(std::nullopt, deployment(runtime), 1'000'000));
    }
    REQUIRE(state().getContractCode(thresholdAt) == thresholdRuntime);
    REQUIRE(state().getContractCode(deepAt) == deepRuntime);
    REQUIRE(state().getContractCode(revertAt) == revertRuntime);
    REQUIRE(height() == kLegacy - 1);
  }

  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }

  // One block with one transaction, or an empty one. Returns whether it succeeded.
  bool block(const std::optional<Bytes>& raw) {
    const uint64_t next = height() + 1;
    std::vector<Bytes> txs;
    if (raw) txs.push_back(*raw);
    txs.emplace_back(32, 0);
    CometBlock body{
      .height = next,
      .timeNanos = kEpochSeconds * 1'000'000'000 + next * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator),
      .txs = std::move(txs),
      .hash = Hash(uint256_t(next)).asBytes(),
      .prevHash = Hash(uint256_t(next - 1)).asBytes(),
    };
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(std::move(body)), appHash, results, updates);
    REQUIRE(height() == next);
    REQUIRE_FALSE(results.empty());
    return results.front().code == 0;
  }

  // One transaction of the sender with exactly this gas limit.
  bool send(const std::optional<Address>& to, const Bytes& data, uint64_t gas) {
    return block(TxBlock(to, sender, data, options.getChainID(), state().getNativeNonce(sender), 0, 0, kPrice, gas,
                         signerKey, {}).rlpSerialize());
  }

  // eth_call with exactly this gas limit.
  bool callable(const Address& to, const Bytes& data, uint64_t gas) {
    Gas left(gas);
    try {
      (void)state().ethCall(EncodedCallMessage(sender, to, left, uint256_t(0), data));
    } catch (const VMExecutionError&) {
      return false;
    }
    return true;
  }

  // The gas eth_call uses when it has more than enough. It does not charge for calldata.
  uint64_t used(const Address& to, const Bytes& data) {
    constexpr uint64_t plenty = 10'000'000;
    Gas left(plenty);
    (void)state().ethCall(EncodedCallMessage(sender, to, left, uint256_t(0), data));
    return plenty - static_cast<uint64_t>(left);
  }

  // eth_estimateGas, with the sender's own limit if there is one.
  uint64_t estimate(const Address& to, const Bytes& data, std::optional<uint64_t> gas = std::nullopt) {
    json transaction{{"from", sender.hex(true).get()}, {"to", to.hex(true).get()},
                     {"data", Hex::fromBytes(data, true).get()}};
    if (gas) transaction["gas"] = std::format("0x{:x}", *gas);
    const json result = chain.eth_estimateGas(json{{"params", json::array({transaction, "latest"})}});
    return std::stoull(result.get<std::string>().substr(2), nullptr, 16);
  }

  // The lowest gas limit with which eth_call succeeds.
  uint64_t lowest(const Address& to, const Bytes& data) {
    uint64_t low = 21'000;
    uint64_t high = 10'000'000;
    REQUIRE_FALSE(callable(to, data, low));
    REQUIRE(callable(to, data, high));
    while (high - low > 1) {
      const uint64_t middle = low + (high - low) / 2;
      (callable(to, data, middle) ? high : low) = middle;
    }
    return high;
  }

  std::map<Bytes, Bytes> stateRows(const std::string& label) {
    const std::string path = root + "/" + label;
    state().saveSnapshot(path);
    return rows(path);
  }
};

} // namespace gas_estimate

TEST_CASE("A call sent with exactly its estimated gas succeeds",
          "[regression][gas-estimate]") {
  using namespace gas_estimate;
  Node node("gasEstimate");
  while (node.height() <= kLegacy) REQUIRE(node.block(std::nullopt));

  struct Case { std::string label; Address to; Bytes data; uint64_t calldataGas; };
  const std::vector<Case> cases{
    {"asks for the remaining gas", thresholdAt, {}, 0},
    {"writes storage ten calls deep", deepAt, word(10), 31 * 4 + 16},
  };
  const auto before = node.stateRows("before");
  for (const auto& c : cases) {
    INFO(c.label);
    const uint64_t estimate = node.estimate(c.to, c.data);
    CAPTURE(estimate);
    CHECK(node.callable(c.to, c.data, estimate));
    // The sender pays the whole limit, so it must not be much more than needed.
    const uint64_t needed = node.lowest(c.to, c.data) + c.calldataGas;
    CAPTURE(needed);
    CHECK(estimate >= needed);
    CHECK(estimate <= needed + needed / 32);
    // The sender's own limit is kept when it is enough and reported when it is not.
    CHECK(node.estimate(c.to, c.data, needed + 1'000) <= needed + 1'000);
    CHECK_THROWS_AS(node.estimate(c.to, c.data, needed - 1'000), VMExecutionError);
  }
  // Trying several limits leaves no trace in the state.
  CHECK(static_cast<bool>(node.stateRows("after") == before));

  // The real transactions.
  for (const auto& c : cases) {
    INFO(c.label);
    CHECK(node.send(c.to, c.data, node.estimate(c.to, c.data)));
  }
}

TEST_CASE("An estimate that was already enough does not change",
          "[regression][gas-estimate]") {
  using namespace gas_estimate;
  Node node("gasEstimatePlain");
  // The transaction would enter the last legacy block: used gas times 1.15.
  CHECK(node.estimate(receiver, {}) == 24'149);
  CHECK(node.estimate(thresholdAt, {}) < kThreshold);
  CHECK_THROWS_AS(node.estimate(revertAt, {}), VMExecutionError);

  REQUIRE(node.block(std::nullopt));
  REQUIRE(node.height() == kLegacy);
  // The first block with the new rules. A simple transfer: used gas times 1.05.
  CHECK(node.estimate(receiver, {}) == 22'050);

  REQUIRE(node.block(std::nullopt));
  const auto before = node.stateRows("before");
  CHECK(node.estimate(receiver, {}) == 22'050);
  // Work in the called contract itself: the margin is enough, so nothing is added.
  const uint64_t direct = node.used(deepAt, word(0)) + 32 * 4;
  CHECK(node.estimate(deepAt, word(0)) == static_cast<uint64_t>(static_cast<double>(direct) * 1.05));
  // A call that always fails has no estimate. The error is the contract's own.
  try {
    (void)node.estimate(revertAt, {});
    FAIL_CHECK("a call that always reverts got an estimate");
  } catch (const VMExecutionError& error) {
    CHECK(error.code() == -32000);
    CHECK_THAT(std::string(error.message()), Catch::Matchers::ContainsSubstring("EVM Contract execution failed"));
  }
  // The sender's limit is too low for the contract.
  CHECK_THROWS_AS(node.estimate(thresholdAt, {}, kThreshold), VMExecutionError);
  CHECK(static_cast<bool>(node.stateRows("after") == before));
}
