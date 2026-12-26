/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"
#include "libs/base64.hpp"

#include "core/blockchain.h"
#include "utils/intconv.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"
#include "contract/templates/systemcontract.h"
#include "contract/contract.h"

#include "../../sdktestsuite.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>

#include <signal.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "net/http/jsonrpc/error.h"

namespace {

  constexpr uint64_t fixedPrice = 2'500'000'000ULL;

  // Detects the eth_getLogs backend-query observation seam. The discarded branch is
  // dependent, so this translation unit also compiles against a tree without the seam.
  template <class T>
  concept HasEventsQueryCount = requires(T& chain) {
    { chain.getEventsQueryCount() } -> std::convertible_to<uint64_t>;
  };

  template <class T>
  uint64_t eventsQueryCountOf(T& chain) {
    if constexpr (HasEventsQueryCount<T>) {
      return chain.getEventsQueryCount();
    } else {
      return 0;
    }
  }

  std::string hexBlockNumber(const uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
  }

  json getLogsRangeRequest(const uint64_t fromBlock, const uint64_t toBlock) {
    json filter = json::object();
    filter["fromBlock"] = hexBlockNumber(fromBlock);
    filter["toBlock"] = hexBlockNumber(toBlock);
    return json{{"method", "eth_getLogs"}, {"params", json::array({filter})}};
  }

  // Seed a genesis validator set and execution context for offline snapshots.
  void initSnapshotFixtureChain(Blockchain& blockchain, const Options& options) {
    const Bytes validatorKeyBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
    const PrivKey validatorKey(validatorKeyBytes);
    const Bytes validatorPubKey = Secp256k1::toPub(validatorKey).asBytes();
    Bytes appHash;
    blockchain.initChain(
      0, std::to_string(options.getChainID()), {}, 1,
      {{validatorPubKey, 10}}, appHash
    );
  }

}

// Overflow-safe log range: the inclusive block span of eth_getLogs must be
// enforced for every uint64_t endpoint and cap without forming (to - from + 1).
// Socket-free: the Blockchain object is constructed directly, as in the other core
// tests, and no CometBFT node, RPC listener or P2P endpoint is started.
TEST_CASE("eth_getLogs inclusive span cap rejects wrapping ranges [rpc-getlogs-range]",
          "[rpc-getlogs-range]") {
  const std::string path = SDKTestSuite::createTestDumpPath("getLogsSpanCap");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  EventsDB& events = blockchain.storage().events();

  // Independent indexed local event fixture: one event in block 0 and one in
  // block 1. Distinct block hashes, emitters and topics make the blockHash and
  // filtered control queries exact and distinguishable.
  const Hash blockHash0(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000b0"));
  const Hash blockHash1(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000b1"));
  const Hash topicA(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000a0"));
  const Hash topicB(Hex::toBytes("0x00000000000000000000000000000000000000000000000000000000000000a1"));
  const Address emitter = bytes::hex("0x42000000000000000000000000000000000000a7");
  const Address otherEmitter = bytes::hex("0x42000000000000000000000000000000000000a8");
  const Event firstEvent(0, Hash{}, 0, blockHash0, 0, emitter, Bytes{}, std::vector<Hash>{topicA}, false);
  const Event secondEvent(0, Hash{}, 0, blockHash1, 1, otherEmitter, Bytes{}, std::vector<Hash>{topicB}, false);
  events.putEvent(firstEvent);
  events.putEvent(secondEvent);
  REQUIRE(events.getEvents({.fromBlock = 0, .toBlock = 1}, 100).size() == 2);

  const uint64_t blockCap = blockchain.opt().getEventBlockCap();
  REQUIRE(blockCap >= 2);

  // Valid control: exactly blockCap blocks (0..blockCap-1) is in-cap and returns the
  // fixture events in serialized order.
  const json inCapRequest = getLogsRangeRequest(0, blockCap - 1);
  const json inCapResult = blockchain.eth_getLogs(inCapRequest);
  REQUIRE(inCapResult.is_array());
  REQUIRE(inCapResult.size() == 2);
  REQUIRE(inCapResult.at(0) == firstEvent.serializeForRPC());
  REQUIRE(inCapResult.at(1) == secondEvent.serializeForRPC());

  // blockHash special handling is preserved: no range guard applies and exactly
  // the event stored under that hash is returned.
  json blockHashRequest = json::object();
  blockHashRequest["method"] = "eth_getLogs";
  blockHashRequest["params"] = json::array({json{{"blockHash", blockHash1.hex(true).get()}}});
  const json blockHashResult = blockchain.eth_getLogs(blockHashRequest);
  REQUIRE(blockHashResult.is_array());
  REQUIRE(blockHashResult.size() == 1);
  REQUIRE(blockHashResult.at(0) == secondEvent.serializeForRPC());

  // Address filtering within an in-cap range is preserved.
  json addressFilter = getLogsRangeRequest(0, blockCap - 1);
  addressFilter["params"][0]["address"] = "0x42000000000000000000000000000000000000a7";
  const json addressResult = blockchain.eth_getLogs(addressFilter);
  REQUIRE(addressResult.is_array());
  REQUIRE(addressResult.size() == 1);
  REQUIRE(addressResult.at(0) == firstEvent.serializeForRPC());

  // Topic filtering within an in-cap range is preserved.
  json topicFilter = getLogsRangeRequest(0, blockCap - 1);
  topicFilter["params"][0]["topics"] = json::array({topicB.hex(true).get()});
  const json topicResult = blockchain.eth_getLogs(topicFilter);
  REQUIRE(topicResult.is_array());
  REQUIRE(topicResult.size() == 1);
  REQUIRE(topicResult.at(0) == secondEvent.serializeForRPC());

  // A single-block query at the top of the uint64 domain stays in-cap.
  REQUIRE_NOTHROW(blockchain.eth_getLogs(getLogsRangeRequest(UINT64_MAX, UINT64_MAX)));

  const uint64_t acceptedQueries = eventsQueryCountOf(blockchain);

  auto expectRejected = [&](const json& request, const char* label) {
    try {
      blockchain.eth_getLogs(request);
      FAIL("eth_getLogs accepted an out-of-cap range: " << label);
    } catch (const jsonrpc::Error& error) {
      CHECK(error.code() == -32000);
    }
  };

  // blockCap + 1 blocks must be rejected.
  expectRejected(getLogsRangeRequest(0, blockCap), "span == blockCap + 1");
  // Full uint64 domain: the previous (to - from + 1) form wrapped to zero.
  expectRejected(getLogsRangeRequest(0, UINT64_MAX), "0..UINT64_MAX");
  // Inverted endpoints must be rejected explicitly.
  expectRejected(getLogsRangeRequest(5, 3), "inverted 5..3");

  // No backend query ran for any rejected range.
  REQUIRE(eventsQueryCountOf(blockchain) == acceptedQueries);

  // Rejected calls neither mutated state nor truncated valid results.
  REQUIRE(blockchain.eth_getLogs(inCapRequest) == inCapResult);
}

TEST_CASE("Discarded account simulation preserves snapshot keys",
          "[integration][core][account-presence]") {
  const std::string path = SDKTestSuite::createTestDumpPath("accountPresenceSnapshot");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  initSnapshotFixtureChain(blockchain, options);
  State& state = blockchain.state();
  const Address sender = bytes::hex("0x4200000000000000000000000000000000000001");
  const Address absent = bytes::hex("0x4200000000000000000000000000000000000002");
  const Address presentEmpty = bytes::hex("0x4200000000000000000000000000000000000003");
  state.setBalance(sender, uint256_t(100));
  state.setBalance(presentEmpty, uint256_t(0));
  const Bytes input;

  SECTION("zero value route") {
    Gas gas(1'000'000);
    EncodedCallMessage message(sender, absent, gas, uint256_t(0), input);
    REQUIRE_NOTHROW(state.estimateGas(EncodedMessageVariant{message}));
  }
  SECTION("positive value route is discarded") {
    Gas gas(1'000'000);
    EncodedCallMessage message(sender, absent, gas, uint256_t(5), input);
    REQUIRE_NOTHROW(state.estimateGas(EncodedMessageVariant{message}));
  }
  SECTION("insufficient transfer is discarded") {
    Gas gas(1'000'000);
    EncodedCallMessage message(sender, absent, gas, uint256_t(101), input);
    REQUIRE_THROWS(state.estimateGas(EncodedMessageVariant{message}));
  }
  SECTION("static call to missing destination is noninserting") {
    Gas gas(1'000'000);
    EncodedStaticCallMessage message(sender, absent, gas, input);
    REQUIRE(state.ethCall(message).empty());
  }

  const std::string snapshotPath = path + "/account-presence-keys";
  state.saveSnapshot(snapshotPath);
  const DB snapshot(snapshotPath);
  REQUIRE(snapshot.has(sender, DBPrefix::nativeAccounts));
  REQUIRE(snapshot.has(presentEmpty, DBPrefix::nativeAccounts));
  REQUIRE_FALSE(snapshot.has(absent, DBPrefix::nativeAccounts));
  REQUIRE(state.getNativeBalance(sender) == uint256_t(100));
  REQUIRE(state.getNativeBalance(presentEmpty) == uint256_t(0));
  REQUIRE(state.getNativeBalance(absent) == uint256_t(0));
}

TEST_CASE("Snapshot discovery selects only canonical generations [snapshot-db-status]",
          "[integration][core][snapshot-db-status]") {
  // No Comet/RPC/P2P process is started; discovery is exercised directly.
  const std::string path = SDKTestSuite::createTestDumpPath("snapshotDiscoveryStatus");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  initSnapshotFixtureChain(blockchain, options);

  const std::filesystem::path snapshots = std::filesystem::path(path) / "snapshots";
  std::filesystem::create_directories(snapshots);

  State& state = blockchain.state();
  const Address marker = bytes::hex("0x4200000000000000000000000000000000000042");

  // A numeric-prefix alias that is itself a complete, loadable snapshot. A
  // parser that accepts the numeric prefix must not install this generation.
  state.setBalance(marker, uint256_t(123123));
  const std::filesystem::path alias = snapshots / "123junk";
  state.saveSnapshot(alias.string());
  REQUIRE(std::filesystem::is_directory(alias));

  // Positive half of the oracle: a canonical final generation must be
  // discovered and loaded, not merely tolerated alongside rejected artifacts.
  // A canonical directory name must equal the height embedded in the
  // generation, so this genesis-height (0) generation is published as
  // snapshots/0. A numeric name claiming a different height is not certifiable.
  state.setBalance(marker, uint256_t(4242));
  const std::filesystem::path canonical = snapshots / "0";
  state.saveSnapshot(canonical.string());
  REQUIRE(std::filesystem::is_directory(canonical));
  // Mutate after saving so a successful load is observable.
  state.setBalance(marker, uint256_t(1));
  REQUIRE(state.getNativeBalance(marker) == uint256_t(1));

  // Each artifact is a real directory whose numeric prefix could be parsed as
  // another generation by the historical std::stoull path. The overflowing
  // name aborts that collection entirely. A nested marker directory proves the
  // artifact itself was not rewritten.
  const std::vector<std::string> artifacts = {
    "007", "+9", " 12", "18446744073709551616", "9x"
  };
  for (const std::string& name : artifacts) {
    std::filesystem::create_directories(snapshots / name / "marker");
  }

  const std::vector<std::string> aliases = {"123", "7", "9", "12"};
  for (const std::string& aliasName : aliases) {
    REQUIRE_FALSE(std::filesystem::exists(snapshots / aliasName));
  }

  blockchain.currentCometBFTHeight(1000, json::object());

  // The canonical generation was selected and loaded: the snapshot value
  // replaces the post-save mutation, and the alias generation was not loaded.
  CHECK(state.getNativeBalance(marker) == uint256_t(4242));
  CHECK(state.getNativeBalance(marker) != uint256_t(123123));
  CHECK(std::filesystem::is_directory(canonical));
  CHECK(std::filesystem::is_directory(alias));

  // Only exact canonical nonoverflowing final directory names may be selected.
  for (const std::string& aliasName : aliases) {
    INFO("discovery must not reinterpret an artifact as generation " << aliasName);
    CHECK_FALSE(std::filesystem::exists(snapshots / aliasName));
  }
  for (const std::string& name : artifacts) {
    INFO("artifact directory must remain untouched: " << name);
    CHECK(std::filesystem::is_directory(snapshots / name));
    CHECK(std::filesystem::is_directory(snapshots / name / "marker"));
  }
}

TEST_CASE("Snapshot discovery rejects a lone numeric-prefix alias [snapshot-db-status]",
          "[integration][core][snapshot-db-status]") {
  // No canonical sibling exists, so the only way to reach a load is to
  // reinterpret the alias name. No Comet/RPC/P2P process is started.
  const std::string path = SDKTestSuite::createTestDumpPath("snapshotDiscoveryAliasOnly");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  initSnapshotFixtureChain(blockchain, options);

  const std::filesystem::path snapshots = std::filesystem::path(path) / "snapshots";
  std::filesystem::create_directories(snapshots);

  State& state = blockchain.state();
  const Address marker = bytes::hex("0x4200000000000000000000000000000000000042");

  state.setBalance(marker, uint256_t(123123));
  const std::filesystem::path alias = snapshots / "123junk";
  state.saveSnapshot(alias.string());
  REQUIRE(std::filesystem::is_directory(alias));

  // Mutate after saving so a load is observable: loading the alias would
  // restore 123123, while rejecting it leaves 7.
  state.setBalance(marker, uint256_t(7));
  REQUIRE(state.getNativeBalance(marker) == uint256_t(7));

  blockchain.currentCometBFTHeight(1000, json::object());

  CHECK(state.getNativeBalance(marker) == uint256_t(7));
  CHECK(std::filesystem::is_directory(alias));
  // The parsed prefix must never be reconstructed as the load path: opening
  // snapshots/123 would create that directory even when the load then fails.
  CHECK_FALSE(std::filesystem::exists(snapshots / "123"));
}

TEST_CASE("State admits only signed-representable type-2 gas [gas-width-edge]", "[gas-width-edge]") {
  // Use the local State admission path without starting Comet or RPC services.
  const std::string path = SDKTestSuite::createTestDumpPath("edgeGasWidth");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const uint256_t fundedBalance = uint256_t(1) << 100;
  state.setBalance(sender.address, fundedBalance);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance);
  REQUIRE(state.getNativeNonce(sender.address) == 0);

  const uint256_t signedMax(std::numeric_limits<int64_t>::max());
  const std::array<std::tuple<const char*, uint256_t, bool>, 5> cases{{
    {"ordinary gas", uint256_t(21'000), true},
    {"INT64_MAX", signedMax, true},
    {"INT64_MAX plus one", signedMax + 1, false},
    {"UINT64_MAX", uint256_t(std::numeric_limits<uint64_t>::max()), false},
    {"uint64 alias plus ordinary gas", (uint256_t(1) << 64) + 21'000, false},
  }};

  for (const auto& [label, gasLimit, expectedAdmission] : cases) {
    INFO(label << " declared gas=" << gasLimit);
    // A real signature and canonical type-2 RLP roundtrip establish that the
    // full-width field reaches admission with an affordable, valid fee cap.
    const TxBlock signedTx(recipient, sender.address, {}, options.getChainID(),
      0, 0, 0, fixedPrice, gasLimit, sender.privKey);
    const Bytes raw = signedTx.rlpSerialize();
    REQUIRE(raw.front() == 0x02);
    const TxBlock parsed(raw, options.getChainID());
    REQUIRE(parsed.getGasLimit() == gasLimit);
    REQUIRE(parsed.getFrom() == sender.address);
    REQUIRE(parsed.rlpSerialize() == raw);

    MempoolModel model;
    const uint256_t senderBalanceBefore = state.getNativeBalance(sender.address);
    const uint64_t senderNonceBefore = state.getNativeNonce(sender.address);
    const uint256_t recipientBalanceBefore = state.getNativeBalance(recipient);
    const uint64_t recipientNonceBefore = state.getNativeNonce(recipient);
    bool admitted = false;
    REQUIRE_NOTHROW(admitted = state.validateTransaction(parsed, true, &model));
    CHECK(admitted == expectedAdmission);
    if (expectedAdmission) {
      CHECK(model.count(sender.address) == 1);
      if (model.count(sender.address) == 1) {
        const auto nonceIt = model.at(sender.address).find(senderNonceBefore);
        REQUIRE(nonceIt != model.at(sender.address).end());
        CHECK(nonceIt->second.count(parsed.hash()) == 1);
      }
    } else {
      CHECK(model.empty());
    }
    CHECK(state.getNativeBalance(sender.address) == senderBalanceBefore);
    CHECK(state.getNativeNonce(sender.address) == senderNonceBefore);
    CHECK(state.getNativeBalance(recipient) == recipientBalanceBefore);
    CHECK(state.getNativeNonce(recipient) == recipientNonceBefore);
  }
}

// Independent literal-vector oracle for type-2 access-list admission. The RLP
// encoder is authored from the specification instead of from TxBlock so the
// signed envelope is an independent input, and nothing here calls the new
// access-list API, keeping this source compilable against the unpatched tree
// where a nonempty list must be rejected before any state or mempool effect.
namespace AccessListAdmission {

inline Bytes alLengthHeader(const size_t length, const uint8_t offset) {
  if (length <= 55) return Bytes{static_cast<uint8_t>(offset + length)};
  Bytes lenBytes;
  size_t remaining = length;
  while (remaining > 0) {
    lenBytes.insert(lenBytes.begin(), static_cast<uint8_t>(remaining & 0xff));
    remaining >>= 8;
  }
  Bytes ret{static_cast<uint8_t>(offset + 55 + lenBytes.size())};
  ret.insert(ret.end(), lenBytes.begin(), lenBytes.end());
  return ret;
}

inline Bytes alBytes(const Bytes& value) {
  if (value.size() == 1 && value[0] < 0x80) return value;
  Bytes ret = alLengthHeader(value.size(), 0x80);
  ret.insert(ret.end(), value.begin(), value.end());
  return ret;
}

inline Bytes alList(const std::vector<Bytes>& items) {
  Bytes payload;
  for (const Bytes& item : items) payload.insert(payload.end(), item.begin(), item.end());
  Bytes ret = alLengthHeader(payload.size(), 0xc0);
  ret.insert(ret.end(), payload.begin(), payload.end());
  return ret;
}

inline Bytes alUintBytes(uint64_t value) {
  Bytes out;
  while (value > 0) {
    out.insert(out.begin(), static_cast<uint8_t>(value & 0xff));
    value >>= 8;
  }
  return out;
}

inline Bytes alScalar(uint64_t value) { return alBytes(alUintBytes(value)); }

inline Bytes alStripLeadingZeros(const Bytes& value) {
  size_t start = 0;
  while (start < value.size() && value[start] == 0x00) ++start;
  return Bytes(value.begin() + static_cast<std::ptrdiff_t>(start), value.end());
}

// Address is not implicitly convertible to Bytes, so make the byte range explicit.
inline Bytes alAddressBytes(const Address& address) {
  return Bytes(address.data(), address.data() + address.size());
}

inline Bytes alEntry(const Bytes& address, const std::vector<Bytes>& storageKeys) {
  std::vector<Bytes> keyItems;
  for (const Bytes& key : storageKeys) keyItems.push_back(alBytes(key));
  return alList({alBytes(address), alList(keyItems)});
}

inline Bytes alAccessList(const std::vector<Bytes>& entries) { return alList(entries); }

inline Bytes alToItem(const Bytes& to) { return alBytes(to); }

inline std::vector<Bytes> alBaseFields(
  const uint64_t chainId, const uint64_t gasLimit,
  const Bytes& toItem, const Bytes& accessList
) {
  return {
    alScalar(chainId),
    alBytes(Bytes{}),
    alBytes(Bytes{}),
    alScalar(fixedPrice),
    alScalar(gasLimit),
    toItem,
    alBytes(Bytes{}),
    alBytes(Bytes{}),
    accessList
  };
}

inline Bytes alUnsigned(
  const uint64_t chainId, const uint64_t gasLimit,
  const Bytes& toItem, const Bytes& accessList
) {
  const Bytes list = alList(alBaseFields(chainId, gasLimit, toItem, accessList));
  Bytes ret{0x02};
  ret.insert(ret.end(), list.begin(), list.end());
  return ret;
}

inline Bytes alSigned(
  const uint64_t chainId, const uint64_t gasLimit,
  const Bytes& toItem, const Bytes& accessList, const PrivKey& key
) {
  std::vector<Bytes> fields = alBaseFields(chainId, gasLimit, toItem, accessList);
  const Bytes preimage = alUnsigned(chainId, gasLimit, toItem, accessList);
  const Signature signature = Secp256k1::sign(Utils::sha3(preimage), key);
  const auto rView = signature.view(0, 32);
  const auto sView = signature.view(32, 32);
  fields.push_back(alScalar(signature[64]));
  fields.push_back(alBytes(alStripLeadingZeros(Bytes(rView.begin(), rView.end()))));
  fields.push_back(alBytes(alStripLeadingZeros(Bytes(sView.begin(), sView.end()))));
  const Bytes list = alList(fields);
  Bytes ret{0x02};
  ret.insert(ret.end(), list.begin(), list.end());
  return ret;
}

} // namespace AccessListAdmission

TEST_CASE("State admits type-2 nonempty access lists at the intrinsic boundary [access-list-admission]",
          "[integration][core][access-list-admission]") {
  using namespace AccessListAdmission;
  // Drive the local State admission path without starting Comet, RPC or P2P.
  const std::string path = SDKTestSuite::createTestDumpPath("accessListAdmission");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const uint256_t fundedBalance = uint256_t(1) << 100;
  state.setBalance(sender.address, fundedBalance);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance);
  REQUIRE(state.getNativeNonce(sender.address) == 0);

  // One address with two storage keys: 21000 + 2400 + 2 * 1900 = 27200.
  const Bytes key1 = Bytes(32, 0x11);
  const Bytes key2 = Bytes(32, 0x22);
  const Bytes nonemptyList = alAccessList({alEntry(alAddressBytes(recipient), {key1, key2})});
  const Bytes emptyList = alAccessList({});

  struct AdmissionCase {
    const char* label;
    const Bytes* accessList;
    uint64_t gasLimit;
    bool admitted;
  };
  const std::array<AdmissionCase, 4> cases{{
    {"nonempty list, gas above intrinsic", &nonemptyList, 30'000, true},
    {"nonempty list, one gas below intrinsic", &nonemptyList, 27'199, false},
    {"nonempty list, gas exactly at intrinsic", &nonemptyList, 27'200, true},
    {"empty list, base intrinsic", &emptyList, 21'000, true},
  }};

  for (const AdmissionCase& testCase : cases) {
    INFO(testCase.label << " declared gas=" << testCase.gasLimit);
    const Bytes raw = alSigned(options.getChainID(), testCase.gasLimit,
                               alToItem(alAddressBytes(recipient)), *testCase.accessList, sender.privKey);
    REQUIRE(raw.front() == 0x02);
    // Exact signed bytes, hash and sender must survive parsing and re-encoding.
    const TxBlock parsed(raw, options.getChainID());
    REQUIRE(parsed.rlpSerialize() == raw);
    REQUIRE(parsed.hash() == Utils::sha3(raw));
    REQUIRE(parsed.getFrom() == sender.address);
    REQUIRE(parsed.getGasLimit() == uint256_t(testCase.gasLimit));
    REQUIRE(parsed.getTo() == recipient);

    MempoolModel model;
    const uint256_t senderBalanceBefore = state.getNativeBalance(sender.address);
    const uint64_t senderNonceBefore = state.getNativeNonce(sender.address);
    const uint256_t recipientBalanceBefore = state.getNativeBalance(recipient);
    const uint64_t recipientNonceBefore = state.getNativeNonce(recipient);
    bool admitted = false;
    REQUIRE_NOTHROW(admitted = state.validateTransaction(parsed, true, &model));
    CHECK(admitted == testCase.admitted);
    if (testCase.admitted) {
      CHECK(model.count(sender.address) == 1);
      if (model.count(sender.address) == 1) {
        const auto nonceIt = model.at(sender.address).find(senderNonceBefore);
        REQUIRE(nonceIt != model.at(sender.address).end());
        CHECK(nonceIt->second.count(parsed.hash()) == 1);
      }
    } else {
      CHECK(model.empty());
    }
    // Rejection and admission both leave account state untouched here.
    CHECK(state.getNativeBalance(sender.address) == senderBalanceBefore);
    CHECK(state.getNativeNonce(sender.address) == senderNonceBefore);
    CHECK(state.getNativeBalance(recipient) == recipientBalanceBefore);
    CHECK(state.getNativeNonce(recipient) == recipientNonceBefore);
  }
}

/**
 * Create a test transaction that calls a CPP contract with some arguments.
 */
template <typename ReturnType, typename TContract, typename ...Args>
void blockchainCallCpp(
  Blockchain& blockchain,
  const TestAccount& callerTestAccount,
  const Address& contractAddress,
  const uint256_t& value,
  ReturnType(TContract::*func)(const Args&...),
  const Args&... args
) {
  TContract::registerContract();
  Functor txFunctor = ABI::FunctorEncoder::encode<Args...>(
    ContractReflectionInterface::getFunctionName(func)
  );
  Bytes txData;
  Utils::appendBytes(txData, UintConv::uint32ToBytes(txFunctor.value));
  if constexpr (sizeof...(Args) > 0) {
    Utils::appendBytes(
      txData, ABI::Encoder::encodeData<Args...>(std::forward<decltype(args)>(args)...)
    );
  }
  Gas gas(1'000'000'000);

  //
  // FIXME: I don't know why the estimateGas() function is not reverting.
  //        It actually applies e.g. the stake or delegation, and it shows in logs.
  //
  //const uint64_t gasUsed = 10'000 + blockchain.state().estimateGas(
  //  EncodedCallMessage(callerTestAccount.address, contractAddress, gas, value, txData)
  //);
  //const uint64_t gasUsed = 10'000 + std::invoke([&] () {
  //  return blockchain.state().estimateGas(EncodedCallMessage(callerTestAccount.address, contractAddress, gas, value, txData));
  //});
  const uint64_t gasUsed = 1'000'000;  // Just use a big number for now

  Bytes txBytes = TxBlock(
    contractAddress,
    callerTestAccount.address,
    txData,
    blockchain.opt().getChainID(),
    blockchain.state().getNativeNonce(callerTestAccount.address),
    value,
    0,
    fixedPrice,
    gasUsed,
    callerTestAccount.privKey
  ).rlpSerialize();
  // Comet::sendTransaction() is fully asynchronous.
  // If it returns 0, we know it failed, but if it returns > 0, we don't know if
  //  the transaction will be accepted in the mempool, then included in a block,
  //  and then executed successfully. The only way to know is to monitor the
  //  blockchain's machine state for the expected transaction effects given a
  //  certain timeout, or we would have to add some extra facilities to
  //  Blockchain to make testing contracts easier.
  REQUIRE(blockchain.comet().sendTransaction(txBytes) > 0);
}

TEST_CASE("Type-2 gas limit admission preserves execution domain [gas-guard]", "[gas-guard]") {
  // State admission is exercised directly. The Blockchain is never started,
  // so no Comet node, RPC listener, or transaction relay participates.
  const std::string path = SDKTestSuite::createTestDumpPath("gasLimitAdmission");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const uint256_t fundedBalance = uint256_t(1) << 100;
  state.setBalance(sender.address, fundedBalance);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance);
  REQUIRE(state.getNativeNonce(sender.address) == 0);

  const std::array<std::pair<const char*, uint256_t>, 4> cases{{
    {"ordinary gas 21000", uint256_t(21000)},
    {"largest signed EVMC gas INT64_MAX", uint256_t(std::numeric_limits<int64_t>::max())},
    {"signed EVMC boundary 2^63", uint256_t(1) << 63},
    {"uint64 alias 2^64+21000", (uint256_t(1) << 64) + 21000}
  }};
  for (const auto& [label, gasLimit] : cases) {
    DYNAMIC_SECTION(label) {
      // The sender can fund the largest signed gas value at the fixed price.
      const TxBlock signedTx(recipient, sender.address, {}, options.getChainID(),
        0, 0, 0, fixedPrice, gasLimit, sender.privKey);
      const Bytes raw = signedTx.rlpSerialize();
      REQUIRE(raw[0] == 0x02);
      const TxBlock parsed(raw, options.getChainID());
      REQUIRE(parsed.getGasLimit() == gasLimit);
      REQUIRE(parsed.getFrom() == sender.address);
      REQUIRE(parsed.rlpSerialize() == raw);

      MempoolModel model;
      const uint256_t senderBalanceBefore = state.getNativeBalance(sender.address);
      const uint64_t senderNonceBefore = state.getNativeNonce(sender.address);
      const uint256_t recipientBalanceBefore = state.getNativeBalance(recipient);
      const uint64_t recipientNonceBefore = state.getNativeNonce(recipient);
      const bool admitted = state.validateTransaction(parsed, true, &model);
      const bool representable = gasLimit <= uint256_t(std::numeric_limits<int64_t>::max());
      INFO("declared gas=" << gasLimit << " admitted=" << admitted
        << " model senders=" << model.size());
      CHECK(admitted == representable);
      if (representable) {
        CHECK(model.count(sender.address) == 1);
        if (model.count(sender.address) == 1) {
          CHECK(model.at(sender.address).at(senderNonceBefore).count(parsed.hash()) == 1);
        }
      } else {
        CHECK(model.empty());
      }
      CHECK(state.getNativeBalance(sender.address) == senderBalanceBefore);
      CHECK(state.getNativeNonce(sender.address) == senderNonceBefore);
      CHECK(state.getNativeBalance(recipient) == recipientBalanceBefore);
      CHECK(state.getNativeNonce(recipient) == recipientNonceBefore);
    }
  }
}

TEST_CASE("Oversized canonical type-2 gas is rejected before pending insertion [gas-guard]", "[gas-guard]") {
  const std::string path = SDKTestSuite::createTestDumpPath("gasGuardStandalone");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const uint256_t fundedBalance = uint256_t(1) << 100;
  state.setBalance(sender.address, fundedBalance);
  const uint256_t highGas = uint256_t(1) << 63;
  const TxBlock signedTx(recipient, sender.address, {}, options.getChainID(),
    0, 0, 0, fixedPrice, highGas, sender.privKey);
  const Bytes raw = signedTx.rlpSerialize();
  REQUIRE(raw[0] == 0x02);
  const TxBlock parsed(raw, options.getChainID());
  REQUIRE(parsed.getGasLimit() == highGas);
  REQUIRE(parsed.getFrom() == sender.address);
  REQUIRE(parsed.rlpSerialize() == raw);

  MempoolModel model;
  CHECK_FALSE(state.validateTransaction(parsed, true, &model));
  CHECK(model.empty());
  CHECK(state.getNativeBalance(sender.address) == fundedBalance);
  CHECK(state.getNativeNonce(sender.address) == 0);
  CHECK(state.getNativeBalance(recipient) == 0);
  CHECK(state.getNativeNonce(recipient) == 0);
}

void blockchainSendNativeTokens(
  Blockchain& blockchain,
  const TestAccount& fromAccount,
  const Address& toAddress,
  const uint256_t& value
) {
  Bytes txData;
  Gas gas(1'000'000'000);
  // TODO/REVIEW: is this "estimateGas" reverting or does it have the same problem
  //              as blockchainCallCpp() above?
  const uint64_t gasUsed = 10'000 + blockchain.state().estimateGas(
    EncodedCallMessage(fromAccount.address, toAddress, gas, value, txData)
  );
  Bytes txBytes = TxBlock(
    toAddress,
    fromAccount.address,
    txData,
    blockchain.opt().getChainID(),
    blockchain.state().getNativeNonce(fromAccount.address),
    value,
    0,
    fixedPrice,
    gasUsed,
    fromAccount.privKey
  ).rlpSerialize();
  REQUIRE(blockchain.comet().sendTransaction(txBytes) > 0);
}

/**
 * Wait for a deposit to clear on a blockchain, or error out on timeout.
 */
bool blockchainCheckDeposit(
  Blockchain& blockchain,
  const Address& accountAddress,
  const uint256_t& value
) {
  int tries = 1000; // func waitbal
  while (--tries > 0) {
    uint256_t bal = blockchain.state().getNativeBalance(accountAddress);
    if (bal == value) { break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return tries > 0;
}

/**
 * Tests for the new Blockchain class.
 * Here we are using and testing the Blockchain class itself, not the SDKTestSuite test helper subclass.
 */
namespace TBlockchain {
  auto createTestDumpPath = SDKTestSuite::createTestDumpPath;
  TEST_CASE("High nonce rejection preserves pending models and accounts", "[integration][core][nonce-admission-edge]") {
    // A direct State check needs no running Comet process or RPC endpoint.
    const std::string dumpPath = createTestDumpPath("FullNonceAdmission");
    const Options options = SDKTestSuite::getOptionsForTest(
      dumpPath, false, "", SDKTestSuite::getTestPort(), SDKTestSuite::getTestPort(),
      0, 1, {}, 0
    );
    Blockchain blockchain(options, dumpPath);

    const Bytes validatorKeyBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
    const PrivKey validatorKey(validatorKeyBytes);
    const Bytes validatorPubKey = Secp256k1::toPub(validatorKey).asBytes();
    Bytes appHash;
    blockchain.initChain(0, std::to_string(options.getChainID()), {}, 1,
                         {{validatorPubKey, 10}}, appHash);

    const TestAccount sender(PrivKey(Hex::toBytes(
      "b9cabd91158568020828a524ccd77e3500ed1d83c0bd07b402db9444bd951484"
    )));
    const Address recipient(Hex::toBytes("0x000000000000000000000000000000000000dead"));
    const uint256_t balance("1000000000000000000");
    const uint256_t cost = uint256_t(21'000) * fixedPrice;
    const uint256_t nonce2To64("18446744073709551616");
    const uint256_t nonce2To64Plus1("18446744073709551617");
    blockchain.state().setBalance(sender.address, balance);
    REQUIRE(blockchain.state().getNativeNonce(sender.address) == 0);
    REQUIRE(blockchain.state().getNativeBalance(sender.address) == balance);
    const uint256_t recipientBalance = blockchain.state().getNativeBalance(recipient);

    auto signedAndParsed = [&](const uint256_t& nonce) {
      const TxBlock signedTx(recipient, sender.address, {}, options.getChainID(),
                             nonce, 0, 0, fixedPrice, 21000, sender.privKey);
      const Bytes wire = signedTx.rlpSerialize();
      const TxBlock parsed(wire, options.getChainID());
      REQUIRE(parsed.getNonce() == nonce);
      REQUIRE(parsed.getFrom() == sender.address);
      REQUIRE(parsed.rlpSerialize() == wire);
      REQUIRE(parsed.hash() == signedTx.hash());
      return parsed;
    };

    const TxBlock pending0 = signedAndParsed(0);
    const TxBlock ordinary1 = signedAndParsed(1);
    const TxBlock high0 = signedAndParsed(nonce2To64);
    const TxBlock high1 = signedAndParsed(nonce2To64Plus1);
    REQUIRE(pending0.hash() != ordinary1.hash());
    REQUIRE(pending0.hash() != high0.hash());
    REQUIRE(pending0.hash() != high1.hash());
    REQUIRE(high0.hash() != high1.hash());

    MempoolModel seeded;
    REQUIRE(blockchain.state().validateTransaction(pending0, false, &seeded));
    REQUIRE(seeded.size() == 1);
    REQUIRE(seeded.at(sender.address).size() == 1);
    REQUIRE(seeded.at(sender.address).at(0).size() == 1);
    REQUIRE(seeded.at(sender.address).at(0).at(pending0.hash()).first == cost);
    REQUIRE_FALSE(seeded.at(sender.address).at(0).at(pending0.hash()).second);

    MempoolModel ordinary = seeded;
    REQUIRE(blockchain.state().validateTransaction(ordinary1, false, &ordinary));
    REQUIRE(ordinary.at(sender.address).at(1).at(ordinary1.hash()).first == cost);
    REQUIRE_FALSE(ordinary.at(sender.address).at(1).at(ordinary1.hash()).second);

    // An empty model probes the early guard but is not the seeded alias case.
    MempoolModel empty;
    bool emptyAdmitted = false;
    std::string emptyError;
    try {
      emptyAdmitted = blockchain.state().validateTransaction(high0, false, &empty);
    } catch (const std::exception& ex) {
      emptyError = ex.what();
    }
    INFO("Empty-model high nonce exception: " << emptyError);
    CHECK(emptyError.empty());
    CHECK_FALSE(emptyAdmitted);
    CHECK(empty.empty());

    // The oracle uses the full literal nonce, independent of the uint64 key type.
    // Both attempts must reject without changing the valid pending transaction.
    for (const TxBlock* high : {&high0, &high1}) {
      MempoolModel probe = seeded;
      bool admitted = false;
      std::string error;
      try {
        admitted = blockchain.state().validateTransaction(*high, false, &probe);
      } catch (const std::exception& ex) {
        error = ex.what();
      }
      INFO("High nonce " << high->getNonce().str() << " exception: " << error);
      CHECK(error.empty());
      CHECK_FALSE(admitted);
      CHECK(probe == seeded);
      CHECK(blockchain.state().getNativeNonce(sender.address) == 0);
      CHECK(blockchain.state().getNativeBalance(sender.address) == balance);
      CHECK(blockchain.state().getNativeBalance(recipient) == recipientBalance);
    }

    // Public State admission creates a canonical sender entry. This sends the
    // two high values through the earlier lookup conversion in state.cpp.
    REQUIRE(blockchain.state().validateTransaction(pending0, true));
    for (const TxBlock* high : {&high0, &high1}) {
      MempoolModel probe = seeded;
      bool admitted = false;
      std::string error;
      try {
        admitted = blockchain.state().validateTransaction(*high, true, &probe);
      } catch (const std::exception& ex) {
        error = ex.what();
      }
      INFO("Canonical pending sender, high nonce " << high->getNonce().str()
           << " exception: " << error);
      CHECK(error.empty());
      CHECK_FALSE(admitted);
      CHECK(probe == seeded);
      CHECK(blockchain.state().getNativeNonce(sender.address) == 0);
      CHECK(blockchain.state().getNativeBalance(sender.address) == balance);
      CHECK(blockchain.state().getNativeBalance(recipient) == recipientBalance);
      CHECK(blockchain.state().validateTransaction(pending0, false));
    }
    // A contiguous ordinary nonce remains admissible in the canonical model.
    CHECK(blockchain.state().validateTransaction(ordinary1, true));
  }

  TEST_CASE("Stopping a locked blockchain drains pending finalization [validator-shutdown]", "[validator-shutdown]") {
    const std::string path = SDKTestSuite::createTestDumpPath("ValidatorShutdownLocked");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", p2pPort, rpcPort, 0, 1, {}, 0
    );
    Blockchain blockchain(options, path);
    blockchain.start();

    // A failing assertion in the validator section unwinds before its manual
    // unlock. Reproduce that exit while a later FinalizeBlock callback waits.
    blockchain.lockBlockProcessing();
    const uint64_t lockedHeight = blockchain.state().getHeight();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(blockchain.state().getHeight() == lockedHeight);
    bool caught = false;
    try {
      throw std::runtime_error("validator assertion before unlock");
    } catch (const std::runtime_error&) {
      caught = true;
    }
    REQUIRE(caught);
    blockchain.stop();
  }

  TEST_CASE("Locked validator teardown worker", "[.validator-teardown-worker]") {
    // The parent starts this fresh process before any Blockchain threads exist.
    // Descriptor 60 reports that an exception left the lock held immediately
    // before stop(); descriptor 61 lets the parent release it after a timeout.
    constexpr int reachedStopFd = 60;
    constexpr int releaseFd = 61;
    REQUIRE(::fcntl(reachedStopFd, F_GETFD) != -1);
    REQUIRE(::fcntl(releaseFd, F_GETFD) != -1);

    const std::string path = SDKTestSuite::createTestDumpPath("ValidatorTeardownEdge");
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", SDKTestSuite::getTestPort(), SDKTestSuite::getTestPort(), 0, 1, {}, 0
    );
    Blockchain blockchain(options, path);
    blockchain.start();

    std::atomic<bool> finished{false};
    std::thread releaseWatch([&] {
      while (!finished.load()) {
        pollfd input{releaseFd, POLLIN, 0};
        const int ready = ::poll(&input, 1, 100);
        if (ready > 0 && (input.revents & POLLIN)) {
          uint64_t command = 0;
          if (::read(releaseFd, &command, sizeof(command)) == sizeof(command) && command == 1) {
            blockchain.unlockBlockProcessing();
          }
          break;
        }
        if (ready > 0 && (input.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (ready < 0 && errno != EINTR) break;
      }
    });

    struct PreUnlockException {};
    bool caught = false;
    const auto validatorStep = [&] {
      blockchain.lockBlockProcessing();
      const uint64_t lockedHeight = blockchain.state().getHeight();
      std::this_thread::sleep_for(std::chrono::seconds(3));
      CHECK(blockchain.state().getHeight() == lockedHeight);
      throw PreUnlockException{};
      blockchain.unlockBlockProcessing();
    };
    try {
      validatorStep();
    } catch (const PreUnlockException&) {
      caught = true;
    }
    CHECK(caught);
    const char marker = 'S';
    CHECK(::write(reachedStopFd, &marker, 1) == 1);
    ::close(reachedStopFd);
    blockchain.stop();
    finished = true;
    releaseWatch.join();
    ::close(releaseFd);
  }

  TEST_CASE("Pre-unlock validator exception has bounded teardown",
            "[validator-teardown-edge]") {
    using namespace std::chrono_literals;
    int markerPipe[2]{};
    REQUIRE(::pipe(markerPipe) == 0);
    int releaseEvent = ::eventfd(0, EFD_CLOEXEC);
    REQUIRE(releaseEvent >= 0);
    // The worker gets descriptors 60 and 61. Keep ours above them: when many files
    // are open, one of ours can have such a number and the copies would destroy it.
    for (int* descriptor : {&markerPipe[0], &markerPipe[1], &releaseEvent}) {
      const int high = ::fcntl(*descriptor, F_DUPFD_CLOEXEC, 100);
      REQUIRE(high >= 100);
      ::close(*descriptor);
      *descriptor = high;
    }
    REQUIRE(::fcntl(markerPipe[0], F_SETFL, O_NONBLOCK) == 0);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(::posix_spawnattr_init(&attributes) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, markerPipe[1], 60) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, releaseEvent, 61) == 0);
    REQUIRE(::posix_spawn_file_actions_addclose(&actions, markerPipe[0]) == 0);
    REQUIRE(::posix_spawnattr_setpgroup(&attributes, 0) == 0);
    REQUIRE(::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) == 0);

    char executable[] = "/proc/self/exe";
    char selection[] = "[.validator-teardown-worker]";
    char* argv[] = {executable, selection, nullptr};
    pid_t child = -1;
    const int spawnError = ::posix_spawn(&child, executable, &actions, &attributes, argv, environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::posix_spawnattr_destroy(&attributes);
    ::close(markerPipe[1]);
    if (spawnError != 0) {
      ::close(markerPipe[0]);
      ::close(releaseEvent);
      FAIL("Could not start validator teardown worker: " << spawnError);
    }

    int status = 0;
    pid_t observed = 0;
    bool reachedStop = false;
    const auto setupDeadline = std::chrono::steady_clock::now() + 25s;
    while (std::chrono::steady_clock::now() < setupDeadline) {
      char phase = 0;
      reachedStop = ::read(markerPipe[0], &phase, 1) == 1 && phase == 'S';
      if (reachedStop) break;
      observed = ::waitpid(child, &status, WNOHANG);
      if (observed == child || (observed < 0 && errno != EINTR)) break;
      std::this_thread::sleep_for(10ms);
    }
    if (!reachedStop) {
      char phase = 0;
      reachedStop = ::read(markerPipe[0], &phase, 1) == 1 && phase == 'S';
    }
    if (reachedStop && observed != child) {
      const auto teardownDeadline = std::chrono::steady_clock::now() + 20s;
      while (std::chrono::steady_clock::now() < teardownDeadline) {
        observed = ::waitpid(child, &status, WNOHANG);
        if (observed == child || (observed < 0 && errno != EINTR)) break;
        std::this_thread::sleep_for(10ms);
      }
    }
    const bool completedInTime = reachedStop && observed == child;

    // A timeout after 'S' means stop() could not drain the handler while the
    // pre-unlock exception left processing locked. Release it for clean teardown.
    const uint64_t release = 1;
    if (observed != child) {
      (void)::write(releaseEvent, &release, sizeof(release));
      const auto cleanupDeadline = std::chrono::steady_clock::now() + 15s;
      while (std::chrono::steady_clock::now() < cleanupDeadline) {
        observed = ::waitpid(child, &status, WNOHANG);
        if (observed == child || (observed < 0 && errno != EINTR)) break;
        std::this_thread::sleep_for(10ms);
      }
      if (observed != child) {
        // Comet's launcher may call setsid(), placing it outside the worker's
        // process group. It is still a direct child of this worker at this
        // point, so terminate it explicitly before terminating the worker.
        const std::string childrenPath = "/proc/" + std::to_string(child) +
          "/task/" + std::to_string(child) + "/children";
        std::ifstream children(childrenPath);
        pid_t descendant = -1;
        while (children >> descendant) ::kill(descendant, SIGKILL);
        ::kill(-child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
      }
    }
    ::close(releaseEvent);
    ::close(markerPipe[0]);

    if (!reachedStop) FAIL("Worker setup failed before reaching Blockchain::stop()");
    if (!completedInTime) FAIL("Blockchain::stop() did not drain after a pre-unlock exception");
    REQUIRE(observed == child);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
  }

  TEST_CASE("Blockchain Class", "[integration][core][blockchain]") {
    std::string testDumpPath = Utils::getTestDumpPath();

    // Check that we can't deploy SystemContract twice in Blockchain
    // (SDKTestSuite is a Blockchain subclass)
    SECTION("BlockchainSystemContractSingletonTest") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("BlockchainSystemContractSingletonTest");
      // The constructor arguments can be whatever that won't make the actual class ctor itself throw.
      std::vector<std::string> initialValidatorPubKeys = {"030000000000000000000000000000000000000000000000000000000000000000"};
      uint64_t initialNumSlots = 12;
      uint64_t maxSlots = 34;
      // If `SystemContract` is added to the `ContractTypes` tuple (in `customcontracts.h`) then this does NOT throw.
      // Which means that not including `SystemContract` in `ContractTypes` is sufficient to render it undeployable by transactions.
      GLOGDEBUG("TEST: trying to spawn a SystemContract");
      REQUIRE_THROWS(
        sdk.deployContract<SystemContract>(initialValidatorPubKeys, initialNumSlots, maxSlots)
      );
      GLOGDEBUG("TEST: finished trying to spawn a SystemContract");
    }

    SECTION("BlockchainBootTest") {
      std::string testDumpPath = createTestDumpPath("BlockchainBootTest");

      GLOGDEBUG("TEST: creating Options for Blockchain");

      // Standard single node test setup
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2p_port, rpc_port, 0, 1, {}, 0);

      GLOGDEBUG("TEST: creating Blockchain");

      // Create a blockchain node
      Blockchain blockchain(options, testDumpPath);

      GLOGDEBUG("TEST: starting Blockchain");

      // Start the blockchain node
      // This waits until it reaches CometState::RUNNING, then starts the RPC endpoint.
      blockchain.start();

      GLOGDEBUG("TEST: stopping Blockchain");

      // Then just check that we can stop it without any problems.
      blockchain.stop();

      GLOGDEBUG("TEST: done");
    }

    SECTION("BlockchainAccountNonceTest") {
      // Perform various account/nonce tests (repeat nonce, nonce sequence w/ same account in same block, ...)
      std::string testDumpPath = createTestDumpPath("BlockchainAccountNonceTest");

      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(testDumpPath, false, "", p2p_port, rpc_port, 0, 1, {}, 0);

      Blockchain blockchain(options, testDumpPath);

      // Here we have to create the CometBFT address that corresponds to the Eth address that we want the coinbase to be set to.
      // Unfortunately this has to be valid otherwise the coinbase processing step in State::processBlock() will blow up.
      // Fortunately, we know getOptionsForTest() will use cometTestKeys[0] for our first and only validator.
      Bytes accValidatorPrivKeyBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
      PrivKey accValidatorPrivKey(accValidatorPrivKeyBytes);
      Bytes accValidatorPubKeyBytes = Secp256k1::toPub(accValidatorPrivKey).asBytes();
      Bytes accValidatorCometAddress = Comet::getCometAddressFromPubKey(accValidatorPubKeyBytes);
      TestAccount accValidator(accValidatorPrivKey);

      // Need to emulate initChain() call to force initialization of the validator set.
      Bytes dummyBytes;
      std::string chainIdStr = std::to_string(options.getChainID());
      blockchain.initChain(0, chainIdStr, dummyBytes, 1, {{accValidatorPubKeyBytes, 10}}, dummyBytes);

      // For this test, we will not do blockchain start() and stop().
      // Instead, we will just fool Blockchain/State and inject some
      //  TxBlock and FinalizedBlock objects we create here, which is
      //  faster, doesn't involve networking, and allows better control.
      // We can write a networked test as well which takes transactions
      //  via the BDK RPC or the CometBFT RPC port (blockchain.comet().rpcSyncCall('tx',... )
      //  but the BDK RPC will validate the tx and prevent us from sending invalid txs to
      //  the mempool.

      // give lots of tokens to account A
      // tx A --> AA nonce 0 X token
      // tx A --> AA nonce 1 X token
      // tx A --> AA nonce 2 X token
      // tx A --> AA nonce 3 X token
      // verify all included in block, balance of AA is now 4*X token

      TestAccount accA = TestAccount::newRandomAccount();
      TestAccount accAA = TestAccount::newRandomAccount();

      blockchain.state().setBalance(accA.address, uint256_t("1000000000000000000000")); // +1,000 eth
      blockchain.state().setBalance(accAA.address, uint256_t("1000000000000000000000")); // +1,000 eth

      uint256_t accAbal0 = blockchain.state().getNativeBalance(accA.address);
      uint256_t accAAbal0 = blockchain.state().getNativeBalance(accAA.address);
      GLOGDEBUG("TEST: accA starting balance: " + accAbal0.str());
      GLOGDEBUG("TEST: accAA starting balance: " + accAAbal0.str());
      REQUIRE(accAbal0 == uint256_t("1000000000000000000000"));
      REQUIRE(accAAbal0 == uint256_t("1000000000000000000000"));

      TxBlock tx_A_AA_0 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        0, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_1 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        1, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_2 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        2, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_3 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        3, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_0, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_1, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_2, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_3, true) == true);

      // Fake an ABCI block here with the transactions
      CometBlock cometBlock;
      cometBlock.height = 1;
      cometBlock.timeNanos = 1;
      cometBlock.proposerAddr = accValidatorCometAddress;
      cometBlock.txs.push_back(tx_A_AA_0.rlpSerialize());
      cometBlock.txs.push_back(tx_A_AA_1.rlpSerialize());
      cometBlock.txs.push_back(tx_A_AA_2.rlpSerialize());
      cometBlock.txs.push_back(tx_A_AA_3.rlpSerialize());
      cometBlock.txs.push_back(Utils::randBytes(32)); // append a randomHash non-tx tx (required by our protocol / FinalizedBlock::fromCometBlock())
      cometBlock.hash.resize(32); // The block hash can be whatever, it's not checked.
      cometBlock.prevHash.resize(32); // The prev block hash can be whatever, it's not checked.

      // Create a BDK FinalizedBlock from the fake ABCI block and send it to the machine state
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> validatorUpdates;
      FinalizedBlock finBlock1 = FinalizedBlock::fromCometBlock(cometBlock);
      blockchain.state().processBlock(finBlock1, succeeded, gasUsed, validatorUpdates);

      REQUIRE(succeeded.size() == 4);
      REQUIRE(succeeded[0] == true);
      REQUIRE(succeeded[1] == true);
      REQUIRE(succeeded[2] == true);
      REQUIRE(succeeded[3] == true);
      REQUIRE(gasUsed[0] == 21000);
      REQUIRE(gasUsed[1] == 21000);
      REQUIRE(gasUsed[2] == 21000);
      REQUIRE(gasUsed[3] == 21000);

      uint256_t accNonce1 = blockchain.state().getNativeNonce(accA.address);
      REQUIRE(accNonce1 == 4);

      uint256_t accAbal1 = blockchain.state().getNativeBalance(accA.address);
      uint256_t accAAbal1 = blockchain.state().getNativeBalance(accAA.address);
      GLOGDEBUG("TEST: accA block 1 balance: " + accAbal1.str());
      GLOGDEBUG("TEST: accAA block 1 balance: " + accAAbal1.str());
      REQUIRE(accAbal1 == accAbal0 - uint256_t(4'000'000'000'000'000'000ULL) - uint256_t(84'000) * fixedPrice);
      REQUIRE(accAAbal1 == uint256_t("1004000000000000000000"));

      // For the next tests, we will go even deeper and pretend we are the ABCI, and call
      // Blockchain::buildBlockProposal directly with a bunch of weird transactions.
      // This is easier than torturing CometBFT to stuff "bad" transactions in the mempool
      // (which would require us to actually bypass checks that are in the Blockchain class)
      // Afterwards, we manually check for what the block builder did.

      // Test nonce in past, nonce in future OK, and nonce in future with a hole (fails)

      // Build the transactions

      TxBlock tx_A_AA_3_PastNonce (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        3, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_4_PresentNonce (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        4, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_5_FutureNonce (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        5, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      TxBlock tx_A_AA_6_TooExpensive (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        6, // nonce
        uint256_t("10000000000000000000000"), // value 10,000 eth: can't pay so will reject
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      // Nonce 6 is missing because the tx with nonce 6 is too expensive so it was never added to the mempool
      TxBlock tx_A_AA_7_MissingNonce6 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        7, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      // Fake CheckTx calls (not really necessary, but mimics what would happen more closely)
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_3_PastNonce, true) == false); // expected to fail
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_4_PresentNonce, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_5_FutureNonce, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_6_TooExpensive, true) == false); // expected to fail
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_7_MissingNonce6, true) == false); // expected to fail

      // Create a more profitable alternative for nonce 4
      TxBlock tx_A_AA_4_PresentNonce_MoreProfitable (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        4, // nonce
        100000000000000000, // value (10x smaller than value of tx_A_AA_4_PresentNonce)
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        25'000, // gasLimit and larger fixed-price reservation
        accA.privKey // privKey
      );
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_4_PresentNonce_MoreProfitable, true) == true);

      // Fake the CometBlock that is the pre-proposal (just stuff all the txs there)
      cometBlock.height = 2;
      cometBlock.timeNanos = 2;
      cometBlock.txs.clear();
      cometBlock.txs.push_back(tx_A_AA_3_PastNonce.rlpSerialize()); // should be excluded by block builder
      cometBlock.txs.push_back(tx_A_AA_4_PresentNonce.rlpSerialize()); // should be excluded by block builder
      cometBlock.txs.push_back(tx_A_AA_4_PresentNonce_MoreProfitable.rlpSerialize());
      cometBlock.txs.push_back(tx_A_AA_5_FutureNonce.rlpSerialize());
      cometBlock.txs.push_back(tx_A_AA_7_MissingNonce6.rlpSerialize()); // should be excluded by block builder

      // Call buildBlockProposal
      GLOGDEBUG("TEST: calling buildBlockProposal");
      bool noChange;
      std::vector<size_t> txIds;
      std::vector<Bytes> injectTxs;
      blockchain.buildBlockProposal(100'000'000, cometBlock, noChange, txIds, injectTxs);
      for (const size_t txId : txIds) {
        GLOGDEBUG("TEST: proposal has included txId: " + std::to_string(txId));
      }
      REQUIRE(txIds.size() == 2);
      REQUIRE(txIds[0] == 2); // tx_A_AA_4_PresentNonce_MoreProfitable
      REQUIRE(txIds[1] == 3); // tx_A_AA_5_FutureNonce

      // Fix the block according to the block builder
      std::vector<Bytes> newTxs;
      for (const size_t txId : txIds) {
        newTxs.push_back(cometBlock.txs[txId]);
      }
      cometBlock.txs = newTxs;
      REQUIRE(cometBlock.txs.size() == 2);

      // Send it to processBlock() for good measure.
      succeeded.clear();
      gasUsed.clear();
      cometBlock.txs.push_back(Utils::randBytes(32)); // append a randomHash non-tx tx (required by our protocol / FinalizedBlock::fromCometBlock())
      FinalizedBlock finBlock2 = FinalizedBlock::fromCometBlock(cometBlock);
      blockchain.state().processBlock(finBlock2, succeeded, gasUsed, validatorUpdates);

      // Check that the transactions picked by the block builder each have the expected outcome.
      uint256_t accAbal2 = blockchain.state().getNativeBalance(accA.address);
      uint256_t accAAbal2 = blockchain.state().getNativeBalance(accAA.address);
      GLOGDEBUG("TEST: accA block 2 balance: " + accAbal2.str());
      GLOGDEBUG("TEST: accAA block 2 balance: " + accAAbal2.str());
      REQUIRE((succeeded == std::vector<bool>{true, true}));
      REQUIRE((gasUsed == std::vector<uint64_t>{21'000, 21'000}));
      REQUIRE(accAbal2 == accAbal1 - uint256_t(1'100'000'000'000'000'000ULL) - uint256_t(42'000) * fixedPrice);
      REQUIRE(accAAbal2 == uint256_t("1005100000000000000000"));

      // Test eject tx from memory model then build a nonce sequence that depends on it.

      // Massively expensive tx
      TxBlock tx_A_AA_6 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        6, // nonce
        uint256_t("900000000000000000000"), // value is 900 ETH, account A has 994.89... ETH right now
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      // Regular tx
      TxBlock tx_A_AA_7 (
        accAA.address, // to
        accA.address, // from
        Bytes(), // data
        options.getChainID(), // chainId
        7, // nonce
        1000000000000000000, // value
        0, // maxPriorityFeePerGas
        fixedPrice, // maxFeePerGas
        21'000, // gasLimit
        accA.privKey // privKey
      );

      // For now, we can afford both, emulate CheckTx
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_6, true) == true);
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_7, true) == true);

      // Take 900 ETH out of A, so now it can't afford tx 6, though it can afford tx 7
      uint256_t preHackBalance = accAbal2;
      uint256_t hackedBalance = accAbal2 - uint256_t("900000000000000000000");
      blockchain.state().setBalance(accA.address, hackedBalance); // -900 eth
      uint256_t accAbal2hacked = blockchain.state().getNativeBalance(accA.address);
      GLOGDEBUG("TEST: accA block 2 balance (after -900 eth hack): " + accAbal2hacked.str());
      REQUIRE(accAbal2hacked == hackedBalance);

      // Do a recheck for tx 6, but turn off affectsMempool so it will flag it as
      //   ejected in the State's mempoolModel_ instead of just removing it.
      GLOGDEBUG("TEST: forcing flag tx nonce=6 as ejected in the State's mempool model due to insufficient balance");
      REQUIRE(blockchain.state().validateTransaction(tx_A_AA_6, false) == false);

      // Give the money back to A, so now it can afford tx 6 again.
      // But it should no longer matter, as tx 6 has already been ejected from the mempool
      //   according to the State's mempool model.
      GLOGDEBUG("TEST: restoring accA block 2 balance");
      blockchain.state().setBalance(accA.address, preHackBalance); // +900 eth

      // Now send both txs to the block builder, both should be excluded
      cometBlock.height = 2;
      cometBlock.timeNanos = 2;
      cometBlock.txs.clear();
      cometBlock.txs.push_back(tx_A_AA_6.rlpSerialize()); // should be excluded by block builder: flagged as ejected
      cometBlock.txs.push_back(tx_A_AA_7.rlpSerialize()); // should be excluded by block builder: nonce path deleted
      txIds.clear();
      blockchain.buildBlockProposal(100'000'000, cometBlock, noChange, txIds, injectTxs);
      REQUIRE(txIds.size() == 0);
    }

    SECTION("BlockchainStateDumpTriggerTest") {
      std::string testDumpPath = createTestDumpPath("BlockchainStateDumpTriggerTest");

      GLOGDEBUG("TEST: creating Options for Blockchain");

      int snapshotCount = 5;
      int stateDumpTrigger = 4; // # blocks between auto snapshot save
      int p2p_port = SDKTestSuite::getTestPort();
      int rpc_port = SDKTestSuite::getTestPort();
      const Options options = SDKTestSuite::getOptionsForTest(
        testDumpPath, false, "", p2p_port, rpc_port, 0, 1, {}, 0, stateDumpTrigger, "100ms"
      );

      GLOGDEBUG("TEST: creating Blockchain with stateDumpTrigger = " + std::to_string(stateDumpTrigger));

      Blockchain blockchain(options, testDumpPath);

      GLOGDEBUG("TEST: starting Blockchain");

      blockchain.start();

      GLOGDEBUG("TEST: starting Blockchain");

      // Wait until a minimum height is reached
      while (blockchain.state().getHeight() < stateDumpTrigger * snapshotCount) {
        GLOGDEBUG("TEST: Blockchain height = " + std::to_string(blockchain.state().getHeight()));
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
      }

      // Test getBlockHash
      Hash prevHash;
      Hash blockHash;
      for (int i = 1; i <= stateDumpTrigger * snapshotCount; ++i) {
        prevHash = blockHash;
        blockHash = blockchain.getBlockHash(i, true); // force RPC query
        GLOGDEBUG("TEST: Block #" + std::to_string(i) + " hash: " + blockHash.hex().get());
        REQUIRE(blockHash != Hash());
        REQUIRE(blockHash != prevHash);
        auto fbPtr = blockchain.getBlock(i);
        REQUIRE(fbPtr->getHash() == blockHash);
      }

      GLOGDEBUG("TEST: stopping Blockchain");

      blockchain.stop();

      // Check we have created snapshotCount snapshot directories
      std::filesystem::path snapshotsDir = std::filesystem::path(testDumpPath) / "snapshots";
      REQUIRE(std::filesystem::exists(snapshotsDir));
      REQUIRE(std::filesystem::is_directory(snapshotsDir));
      for (int i = 1; i <= snapshotCount; ++i) {
        int expectedHeight = i * stateDumpTrigger;
        std::filesystem::path expectedSnapshotDir = snapshotsDir / std::to_string(expectedHeight);
        GLOGDEBUG("TEST: Checking existence of snapshot directory: " + expectedSnapshotDir.string());
        REQUIRE(std::filesystem::exists(expectedSnapshotDir));
        REQUIRE(std::filesystem::is_directory(expectedSnapshotDir));
      }

      GLOGDEBUG("TEST: done");
    }
    // SystemContract integration test with Blockchain
    SECTION("BlockchainValidatorSetTest") {
      const int numNodes = 6;
      const int numNonValidators = 2;
      const int numValidators = numNodes - numNonValidators;

      auto ports = SDKTestSuite::generateCometTestPorts(numNodes);

      // Unfortunately, BDK HTTP ports were a late addition to getOptionsForTest()
      std::vector<int> httpPorts;
      for (int i = 0; i < numNodes; ++i) { httpPorts.push_back(SDKTestSuite::getTestPort()); }

      std::vector<Options> options;
      for (int i = 0; i < numNodes; ++i) {
        options.emplace_back(
          SDKTestSuite::getOptionsForTest(
            createTestDumpPath("BlockchainValidatorSetTest_" + std::to_string(i)), false, "",
            ports[i].p2p, ports[i].rpc, i, numNodes, ports, numNonValidators, 0,
            "500ms", "500ms", httpPorts[i]
          )
        );
      }

      GLOGDEBUG("TEST: Starting Blockchain instances one by one; this will take a while...");

      std::vector<std::unique_ptr<Blockchain>> blockchains;
      for (int i = 0; i < numNodes; ++i) {
        blockchains.emplace_back(std::make_unique<Blockchain>(options[i], std::to_string(i)));
        // NOTE: Blockchain::start() waits for CometState::RUNNING, so it blocks for a while.
        //       This is fine (the test still works, nodes eventually manage to dial each other) but
        //       this could be parallelized so that the test would finish faster.
        blockchains.back()->start();
      }

      GLOGDEBUG("TEST: Started all Blockchain instances");

      std::vector<CometValidatorUpdate> origValidatorSet;
      uint64_t origValidatorSetHeight = 0;

      // Ensure all nodes see numValidator validators in the currently active validator set,
      // which is the genesis set so it is immediately active.
      for (int i = 0; i < numNodes; ++i) {
        blockchains[i]->state().getValidatorSet(origValidatorSet, origValidatorSetHeight);
        REQUIRE(origValidatorSet.size() == numValidators);
      }

      // From now on we are making some calls, so we need TestAccount for
      // the chain owner and all the validators, which will be calling the
      // SystemContract, staking tokens, etc.

      // Create a TestAccount for each node based on its validator privkey
      std::vector<TestAccount> nodeAccs;
      for (int i = 0; i < numNodes; ++i) {
        // We know that SDKTestSuite::getOptionsForTest() uses cometTestKeys
        std::string privKeyStrBase64 = cometTestKeys[i].priv_key;
        Bytes privBytes = base64::decode_into<Bytes>(privKeyStrBase64);
        PrivKey privKey(privBytes);
        nodeAccs.emplace_back(TestAccount(privKey));
      }

      Address systemContractAddr = ProtocolContractAddresses.at("SystemContract");
      uint256_t aThousandNativeTokens = uint256_t("1000000000000000000000"); // 1'000 eth

      for (int i = 0; i < numNodes; ++i) {
        // Chain owner gives 5,000 tokens to each test node...
        GLOGDEBUG("TEST: Send native tokens: " + std::to_string(i));
        blockchainSendNativeTokens(
          *blockchains[0], // use node 0 to call (could be any node)
          SDKTestSuite::chainOwnerAccount(), // from: chain owner
          nodeAccs[i].address, // to: each node's address (controlled by its validator private key)
          aThousandNativeTokens * 5 // 5,000 eth
        );

        for (int j = 0; j < numNodes; ++j) {
          REQUIRE(blockchainCheckDeposit(*blockchains[j], nodeAccs[i].address, aThousandNativeTokens * 5));
        }
        // ...and each test node stakes 1,000 tokens in the chain governance contract, so
        //    each node can actually "register" (delegate to themselves).
        blockchainCallCpp(
          *blockchains[0], // use node 0 to call (could be any node)
          nodeAccs[i], // from: node i
          systemContractAddr, // to: SystemContract
          aThousandNativeTokens, // node i is depositing (staking) this much in the SystemContract
          &SystemContract::stake // calls SystemContract::stake() to deposit tokens from node i
        );
        // Balance in SystemContract account must grow by 1,000 eth for each validator account,
        // and all running nodes agree on this.
        for (int j = 0; j < numNodes; ++j) {
          REQUIRE(blockchainCheckDeposit(*blockchains[j], systemContractAddr, aThousandNativeTokens * (i + 1)));
        }
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(3000)); // this should be more than enough
      GLOGDEBUG("TEST: Start first delegations");

      // Nodes #4 and #5 are not genesis validators, so the chain owner (who created the SystemContract)
      // must approve their keys with a delegation before they can delegate to themselves.
      const uint256_t oneVote("1000000000");
      const TestAccount chainOwner = SDKTestSuite::chainOwnerAccount();
      // Sends one transaction of the chain owner and waits until all nodes have executed it.
      const auto ownerTx = [&](const auto& send) {
        const uint64_t nonce = blockchains[0]->state().getNativeNonce(chainOwner.address);
        send();
        for (int i = 0; i < numNodes; ++i) {
          for (int tries = 0; tries < 600 && blockchains[i]->state().getNativeNonce(chainOwner.address) <= nonce; ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
          REQUIRE(blockchains[i]->state().getNativeNonce(chainOwner.address) == nonce + 1);
        }
      };
      const auto approveNode = [&](int node) {
        GLOGDEBUG("TEST: The chain owner approves node " + std::to_string(node));
        ownerTx([&] {
          blockchainCallCpp(*blockchains[0], chainOwner, systemContractAddr, oneVote, &SystemContract::stake);
        });
        ownerTx([&] {
          blockchainCallCpp(*blockchains[0], chainOwner, systemContractAddr, 0, &SystemContract::delegate,
                            Hex::fromBytes(nodeAccs[node].pubKey).get(), oneVote);
        });
      };

      // Nodes #0 .. #4 delegate 5, 4, 3, 2, 1 for themselves, respectively
      // This results in nodes #0, #1, #2, #3 elected, since there are 4 validator slots (set on genesis)
      // These are the same 4 validator keys that were set on genesis
      // Node #4 only gets 1 vote (from self) so it loses the election to the other 4 nodes
      for (int i = 0; i < 5; ++i) {
        if (i == 4) approveNode(4);
        blockchainCallCpp(
          *blockchains[0], // use node 0 to call (could be any node)
          nodeAccs[i], // node i is delegating
          systemContractAddr, // to: SystemContract
          0, // delegate does not send native tokens
          &SystemContract::delegate, // calls SystemContract::delegate() to stake tokens on specific validator
          Hex::fromBytes(nodeAccs[i].pubKey).get(), // the delegation is to node i (self)
          uint256_t("1000000000000000000") * (5 - i) // node 0 delegates 5 eth, node 1 delegates 4 eth ... node 4 delegates 1 eth
        );
      }

      // After all transactions went through, the validator set with 4 slots should contain the same validators,
      //   but possibly (and probably) in a different order, because the voting power has changed from 10,10,10,10
      //   to 5 eth, 4 eth, 3 th and 2 eth. The original sorting order was arbitrarily determined by the genesis set.
      // NOTE: just wait a while and then read the blockchain's validator set, as the blockchain's validator set
      //       is modified (or not) by the system contract when it receives delegate calls.
      //       it could be that the system contract changed but the blockchain validator set wasn't notified, but
      //       this check won't catch that kind of bug here.
      GLOGDEBUG("TEST: End first delegations");
      std::this_thread::sleep_for(std::chrono::milliseconds(5'000)); // we actually need to wait for H+2 activation!
      GLOGDEBUG("TEST: Checking that the exact same validator keys are still elected (order and voting power is OK to change)");
      for (int i = 0; i < 5; ++i) {
        std::vector<CometValidatorUpdate> validatorSet;
        uint64_t validatorSetHeight = 0;
        blockchains[i]->state().getValidatorSet(validatorSet, validatorSetHeight);
        REQUIRE(origValidatorSet.size() == validatorSet.size()); // == numValidators, already asserted above
        std::set<PubKey> keysToMatch;
        for (int j = 0; j < validatorSet.size(); ++j) {
          keysToMatch.insert(PubKey(origValidatorSet[j].publicKey));
        }
        for (int j = 0; j < validatorSet.size(); ++j) {
          keysToMatch.erase(PubKey(validatorSet[j].publicKey));
        }
        REQUIRE(keysToMatch.empty()); // orig and current were same size and had the exact same keys (in whatever order, doesn't matter)
        REQUIRE(origValidatorSetHeight != validatorSetHeight); // they should be different, obviously (orig is 0, current is > 0)
      }

      // Delegates 10 tokens for node #5
      approveNode(5);
      GLOGDEBUG("TEST: Delegating to node 5, should push node 3 out and be (5, 0, 1, 2)");
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[5],
        systemContractAddr, // to: SystemContract
        0, // delegate does not send native tokens
        &SystemContract::delegate, // calls SystemContract::delegate() to stake tokens on specific validator
        Hex::fromBytes(nodeAccs[5].pubKey).get(), // self delegation (node is "registering" itself; the chain owner approved it before)
        uint256_t("1000000000000000000") * 10 // node 5 delegates 10 eth to itself
      );

      // After tx goes through, resulting validator set should be #5, #0, #1, #2 for the 4 slots (node #3 gets pushed out)
      std::this_thread::sleep_for(std::chrono::milliseconds(5'000)); // we actually need to wait for H+2 activation!
      GLOGDEBUG("TEST: Checking node 5 pushes node 3 out (5, 0, 1, 2)");
      for (int i = 0; i < 5; ++i) {
        std::vector<CometValidatorUpdate> validatorSet;
        uint64_t validatorSetHeight = 0;
        blockchains[i]->state().getValidatorSet(validatorSet, validatorSetHeight);
        REQUIRE(validatorSet.size() == numValidators); // still 4 slots
        std::set<PubKey> keysToMatch;
        keysToMatch.insert(nodeAccs[5].pubKey);
        keysToMatch.insert(nodeAccs[0].pubKey);
        keysToMatch.insert(nodeAccs[1].pubKey);
        keysToMatch.insert(nodeAccs[2].pubKey);
        for (int j = 0; j < validatorSet.size(); ++j) {
          keysToMatch.erase(PubKey(validatorSet[j].publicKey));
        }
        REQUIRE(keysToMatch.empty());
      }

      // Node #3 is no longer elected, so it cannot vote for slots
      GLOGDEBUG("TEST: Node #3 votes for 4 slots (vote should not be accepted since node #3 is no longer elected)");
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[3],
        systemContractAddr, // to: SystemContract
        0,
        &SystemContract::voteSlots,
        Hex::fromBytes(nodeAccs[3].pubKey).get(), // caller key
        4UL // or static_cast<uint64_t>(4)
      );

      // Validators #5, #0 vote to change number of slots to 5, 5
      GLOGDEBUG("TEST: Nodes #5 and #0 vote for 5 slots");
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[5],
        systemContractAddr, // to: SystemContract
        0,
        &SystemContract::voteSlots,
        Hex::fromBytes(nodeAccs[5].pubKey).get(), // caller key
        5UL
      );
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[0],
        systemContractAddr, // to: SystemContract
        0,
        &SystemContract::voteSlots,
        Hex::fromBytes(nodeAccs[0].pubKey).get(), // caller key
        5UL
      );

      // If node #3's vote is considered (which is an error), it will change to 4 after all three votes go through since there are 4 slots and 3 votes (>2/3)
      // So we expect the number of slots to not change.
      std::this_thread::sleep_for(std::chrono::milliseconds(5'000)); // we actually need to wait for H+2 activation!
      GLOGDEBUG("TEST: Checking number of slots is unchanged across the entire network");
      for (int i = 0; i < 5; ++i) {
        std::vector<CometValidatorUpdate> validatorSet;
        uint64_t validatorSetHeight = 0;
        blockchains[i]->state().getValidatorSet(validatorSet, validatorSetHeight);
        REQUIRE(validatorSet.size() == numValidators); // still 4 slots
      }

      // Node #1 vote to change the number of slots to 6
      GLOGDEBUG("TEST: Node #1 votes for 6 slots");
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[1],
        systemContractAddr, // to: SystemContract
        0,
        &SystemContract::voteSlots,
        Hex::fromBytes(nodeAccs[1].pubKey).get(), // caller key
        6UL // valid votes should now be 5, 5, 6 (75% of elected validators want to change upwards), and 5 is the greatest increase that 2/3 agree with
      );

      // After tx goes through, number of slots should change to 5, making the validator set be: #5, #0, #1, #2, #3
      std::this_thread::sleep_for(std::chrono::milliseconds(5'000)); // we actually need to wait for H+2 activation!
      GLOGDEBUG("TEST: Checking number of slots changed to 5 and elected validators are 5, 0, 1, 2, 3 (in order)");
      for (int i = 0; i < 5; ++i) {
        std::vector<CometValidatorUpdate> validatorSet;
        uint64_t validatorSetHeight = 0;
        blockchains[i]->state().getValidatorSet(validatorSet, validatorSetHeight);
        REQUIRE(validatorSet.size() == 5); // slot increase
        REQUIRE(PubKey(validatorSet[0].publicKey) == nodeAccs[5].pubKey);
        REQUIRE(PubKey(validatorSet[1].publicKey) == nodeAccs[0].pubKey);
        REQUIRE(PubKey(validatorSet[2].publicKey) == nodeAccs[1].pubKey);
        REQUIRE(PubKey(validatorSet[3].publicKey) == nodeAccs[2].pubKey);
        REQUIRE(PubKey(validatorSet[4].publicKey) == nodeAccs[3].pubKey);
      }

      // Validator #1 gets fully undelegated (-4 tokens).
      GLOGDEBUG("TEST: Fully undelegating from node 1, should push node 1 out and be (5, 0, 2, 3, 4)");
      blockchainCallCpp(
        *blockchains[0], // use node 0 to call (could be any node)
        nodeAccs[1],
        systemContractAddr, // to: SystemContract
        0,
        &SystemContract::undelegate, // calls SystemContract::undelegate() to unvote validator
        Hex::fromBytes(nodeAccs[1].pubKey).get(), // self undelegation
        uint256_t("1000000000000000000") * 4 // node 1 undelegates 4 eth from itself, now 0 votes total, node 4 gets elected in its place
      );

      // After tx goes through, validator set should be #5, #0, #2, #3, #4
      std::this_thread::sleep_for(std::chrono::milliseconds(5'000)); // we actually need to wait for H+2 activation!
      GLOGDEBUG("TEST: Checking elected validators are 5, 0, 2, 3, 4 (in order)");
      for (int i = 0; i < 5; ++i) {
        std::vector<CometValidatorUpdate> validatorSet;
        uint64_t validatorSetHeight = 0;
        blockchains[i]->state().getValidatorSet(validatorSet, validatorSetHeight);
        REQUIRE(validatorSet.size() == 5); // same number of slots and we still have at least 5 validators to fill in these 5 slots
        // (if node 4 had also fully undelegated and the chain owner had taken its vote back, we'd see only 4 validators)
        REQUIRE(PubKey(validatorSet[0].publicKey) == nodeAccs[5].pubKey);
        REQUIRE(PubKey(validatorSet[1].publicKey) == nodeAccs[0].pubKey);
        REQUIRE(PubKey(validatorSet[2].publicKey) == nodeAccs[2].pubKey);
        REQUIRE(PubKey(validatorSet[3].publicKey) == nodeAccs[3].pubKey);
        REQUIRE(PubKey(validatorSet[4].publicKey) == nodeAccs[4].pubKey);
      }

      // Start right after a block, on all nodes: the next one is half a second away (timeout_commit).
      // A block that is already on its way could take only some of the transactions below, and
      // CometBFT reads nothing from the other nodes while it waits for a locked incomingBlock().
      GLOGDEBUG("TEST: Waiting until all nodes have just finished the same block");
      const uint64_t heightBeforeLock = blockchains[0]->state().getHeight();
      const auto newBlockDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (true) {
        const uint64_t height = blockchains[0]->state().getHeight();
        if (height > heightBeforeLock && std::ranges::all_of(blockchains, [height](const auto& chain) {
          return chain->state().getHeight() == height;
        })) {
          break;
        }
        REQUIRE(std::chrono::steady_clock::now() < newBlockDeadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }

      // for the next test, we need to lock block finalization (incomingBlock() on the entire network, which will essentially stall
      // block proposal and thus mempool tx selection for blocks). we need this because we need all CPP calls below to go in the same block.
      GLOGDEBUG("TEST: Locking block processing across entire network");
      struct BlockProcessingGuard {
        std::vector<std::unique_ptr<Blockchain>>& chains;
        size_t locked = 0;

        void lockAll() {
          for (auto& chain : chains) {
            chain->lockBlockProcessing();
            ++locked;
          }
        }

        void unlock() noexcept {
          while (locked != 0) {
            chains[--locked]->unlockBlockProcessing();
          }
        }

        ~BlockProcessingGuard() { unlock(); }
      } blockProcessingGuard{blockchains};
      blockProcessingGuard.lockAll();

      // set decrease numslot votes: 1, 1, 2, 3, 4 by sending 5 voteSlots txs
      GLOGDEBUG("TEST: Elected validators will vote for numslots decrease: 1,1,2,3,4 (doesn't matter which validator votes what)");
      // Every node gets every vote directly, so no node needs the others to receive it.
      const auto voteSlots = [&](int voter, uint64_t slots) {
        for (auto& chain : blockchains) {
          blockchainCallCpp(
            *chain,
            nodeAccs[voter],
            systemContractAddr, // to: SystemContract
            0,
            &SystemContract::voteSlots,
            Hex::fromBytes(nodeAccs[voter].pubKey).get(), // caller key
            slots
          );
        }
      };
      voteSlots(0, 1);
      voteSlots(2, 1);
      voteSlots(3, 2);
      voteSlots(4, 3);
      voteSlots(5, 4);

      // wait a little bit to ensure all 5 voteSlots txs above can enter all mempools
      GLOGDEBUG("TEST: Waiting for all 5 txs to enter mempools across the entire network");
      int decvoteTxsTimeout = 31;
      while (--decvoteTxsTimeout > 0) { // 30 iterations = 30s
        int ok = 0;
        for (int i = 0; i < numNodes; ++i) {
          if (blockchains[i]->getNumUnconfirmedTxs() >= 5) {
            ++ok;
          }
        }
        if (ok == numNodes) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
      }
      REQUIRE(decvoteTxsTimeout > 0);

      // Before unlocking block processing, store the current validators_hash and next_validators_hash at node 0
      // to use as a baseline before the validator set changes.
      uint64_t height0 = blockchains[0]->state().getHeight();
      json block0;
      blockchains[0]->getBlock(height0, &block0);
      std::string validatorsHash0 = block0["result"]["block"]["header"]["validators_hash"].get<std::string>();
      std::string nextValidatorsHash0 = block0["result"]["block"]["header"]["next_validators_hash"].get<std::string>();
      GLOGDEBUG("TEST: validators_hash at node 0, before validator set changes: " + validatorsHash0);
      GLOGDEBUG("TEST: next_validators_hash at node 0, before validator set changes: " + nextValidatorsHash0);
      REQUIRE(validatorsHash0 == nextValidatorsHash0);

      // now that the txs are in all mempools, unlock block processing so all the 5 txs can go to the same prepareproposal (block)
      // by whatever validator gets picked as the next proposer.
      // this works because holding up the FinalizeBlock ABCI callback across the entire network will prevent the next proposer
      // from advancing to the PrepareProposal step, which includes flushing the mempool into the next block (since it's just a
      // tiny amount of tx data and blocks tolerate megabytes of data, it's 100% odds that all of them go in the next block).
      GLOGDEBUG("TEST: Unlocking block processing across entire network");
      blockProcessingGuard.unlock();

      // This time, we are going to busy loop and monitor the evolution of the next_validators_hash and validators_hash
      // in the subsequent blocks, instead of just sleeping. When we detect the validator set change, we let it proceed
      // to the assertion that the validator set changed the way we wanted it to.
      int phase = 0;
      uint64_t voteSlotsInclusionHeight = 0;
      uint64_t nextValidatorsHashChangeHeight = 0;
      uint64_t validatorsHashChangeHeight = 0;
      uint64_t prevHeight0 = height0;
      while (phase < 3) {
        // Use blockchain[0] to check network state (it's replicated, so it doesn't matter which one we use).
        height0 = blockchains[0]->state().getHeight();
        if (height0 != prevHeight0) {
          std::string prevValidatorsHash0 = validatorsHash0;
          std::string prevNextValidatorsHash0 = nextValidatorsHash0;
          prevHeight0 = height0;
          blockchains[0]->getBlock(height0, &block0);
          validatorsHash0 = block0["result"]["block"]["header"]["validators_hash"].get<std::string>();
          nextValidatorsHash0 = block0["result"]["block"]["header"]["next_validators_hash"].get<std::string>();
          if (phase == 0) {
            // Figure out whether we are in the block that actually got the voteSlots transactions,
            // which do cause a change in the validator set at height+2 from its own height.
            size_t txCount = block0["result"]["block"]["data"]["txs"].size();
            if (txCount > 1) {
              // If there's more than one transaction in the raw json block (which is the
              // randomgen non-transaction), then we must find more than the expected
              // voteSlots transactions.
              REQUIRE(txCount > 5); // Must find 6 txs (5 voteSlots + 1 randomgen) in the same block.
              voteSlotsInclusionHeight = height0;
              GLOGDEBUG("TEST: All voteSlots transactions included in block at height " + std::to_string(voteSlotsInclusionHeight));
              REQUIRE(validatorsHash0 == prevValidatorsHash0);
              REQUIRE(nextValidatorsHash0 == prevNextValidatorsHash0);
              ++phase;
            }
          } else if (phase == 1) {
            REQUIRE(validatorsHash0 == prevValidatorsHash0); // This will hold if our polling is not missing blocks
            if (nextValidatorsHash0 != prevNextValidatorsHash0) {
              // The next_validator_hash field changes in H+1
              nextValidatorsHashChangeHeight = height0;
              GLOGDEBUG("TEST: next_validators_hash change detected at height " + std::to_string(nextValidatorsHashChangeHeight));
              GLOGDEBUG("TEST: validators_hash at node 0 (unchanged): " + validatorsHash0);
              GLOGDEBUG("TEST: next_validators_hash at node 0 is now: " + nextValidatorsHash0);
              REQUIRE(nextValidatorsHashChangeHeight == voteSlotsInclusionHeight + 1);
              ++phase;
            }
          } else if (phase == 2) {
            REQUIRE(nextValidatorsHash0 == prevNextValidatorsHash0);
            if (validatorsHash0 != prevValidatorsHash0) {
              // Then the validator_hash field changes in H+2
              validatorsHashChangeHeight = height0;
              GLOGDEBUG("TEST: validators_hash change detected at height " + std::to_string(validatorsHashChangeHeight));
              GLOGDEBUG("TEST: validators_hash at node 0 is now: " + validatorsHash0);
              GLOGDEBUG("TEST: next_validators_hash at node 0 (unchanged): " + nextValidatorsHash0);
              REQUIRE(validatorsHashChangeHeight == nextValidatorsHashChangeHeight + 1);
              ++phase; // quit loop and continue
            }
          }
        }
        // This sleep works because we are using a large timeout_commit (500ms >> 10ms)
        // to space out block production. It is very unlikely that our polling will miss a block.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }

      // should reduce to 3, not 4, since 2/3 threshold is met by 3 (the vote on 4 is skipped)
      // no need for a massive sleep this time because we manually checked for the full validator set
      // transition (H, H+1, H+2) above for node 0 (checking node 0 is enough).
      GLOGDEBUG("TEST: Checking elected validators are 5, 0, 2 (in order) at node #0.");
      std::vector<CometValidatorUpdate> validatorSet;
      uint64_t validatorSetHeight = 0;
      blockchains[0]->state().getValidatorSet(validatorSet, validatorSetHeight);
      REQUIRE(validatorSet.size() == 3); // decrease slots vote should have evaluated to 3
      REQUIRE(PubKey(validatorSet[0].publicKey) == nodeAccs[5].pubKey);
      REQUIRE(PubKey(validatorSet[1].publicKey) == nodeAccs[0].pubKey);
      REQUIRE(PubKey(validatorSet[2].publicKey) == nodeAccs[2].pubKey);
      GLOGDEBUG("TEST: Validator set test finished.");
    }
  }
}

namespace {
  // Builds a minimal well-formed CometBFT `/block` RPC response. Only the
  // fields consumed by FinalizedBlock::fromRPC() are populated; the last
  // entry in data.txs is the 32-byte block randomness payload.
  json makeCometRpcBlock(uint64_t height, const std::string& time) {
    const Bytes randomness(32, 0x42);
    json block;
    block["result"]["block_id"]["hash"] = std::string(64, 'a');
    block["result"]["block"]["header"]["height"] = std::to_string(height);
    block["result"]["block"]["header"]["time"] = time;
    block["result"]["block"]["header"]["proposer_address"] = std::string(40, 'b');
    block["result"]["block"]["header"]["last_block_id"]["hash"] = std::string();
    block["result"]["block"]["data"]["txs"] = json::array();
    block["result"]["block"]["data"]["txs"].push_back(
      base64::encode_into<std::string>(randomness.begin(), randomness.end()));
    return block;
  }

  // Single source of truth for both the cache path and the direct
  // FinalizedBlock::fromRPC() path, so the two oracles cannot drift apart.
  struct TimestampFixture {
    const char* time;
    bool accepted;
    uint64_t micros;
  };

  const std::array<TimestampFixture, 16> timestampFixtures{{
    // Accepted values, including exact-second, short/long fractions,
    // the epoch, the 2000 century leap day and the uint64 nanosecond limit.
    {"2025-01-15T16:46:34.326703208Z", true, 1736959594326703ULL},
    {"2025-01-15T16:46:34Z", true, 1736959594000000ULL},
    {"2025-01-15T16:46:34.1Z", true, 1736959594100000ULL},
    {"2025-01-15T16:46:34.000000001Z", true, 1736959594000000ULL},
    {"1970-01-01T00:00:00Z", true, 0ULL},
    {"2000-02-29T00:00:00Z", true, 951782400000000ULL},
    {"2554-07-21T23:34:33.709551615Z", true, 18446744073709551ULL},
    // Rejected values: pre-epoch (whole and fractional), nanosecond
    // overflow, malformed fraction/trailing data, invalid calendar dates
    // (including the non-leap century 2100) and a wrong date/time separator.
    {"1969-12-31T23:59:59Z", false, 0ULL},
    {"1969-12-31T23:59:59.999999999Z", false, 0ULL},
    {"2554-07-21T23:34:33.709551616Z", false, 0ULL},
    {"2554-07-21T23:34:34Z", false, 0ULL},
    {"2025-01-15T16:46:34.1234567890Z", false, 0ULL},
    {"2025-01-15T16:46:34Zjunk", false, 0ULL},
    {"2023-02-29T00:00:00Z", false, 0ULL},
    {"2100-02-29T00:00:00Z", false, 0ULL},
    {"2025-01-15 16:46:34Z", false, 0ULL},
  }};
}

// Exposes the protected cacheBlock()/fbCache_ surface so the regression can
// observe that a rejected timestamp never reaches the finalized block cache.
class FinalizedBlockCacheProbe : public Blockchain {
  public:
    using Blockchain::Blockchain;
    using Blockchain::cacheBlock;

    std::shared_ptr<const FinalizedBlock> cachedAt(uint64_t height) {
      return this->fbCache_.getByHeight(height);
    }
};

TEST_CASE("RPC timestamps are fully validated before cache insertion",
          "[integration][core][rpc-timestamp-finalizedblock-cache]") {
  const std::string path = SDKTestSuite::createTestDumpPath("rpcTimestampCheckedParse");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  FinalizedBlockCacheProbe probe(options, path);

  SECTION("cache path uses the shared fixture table and never inserts rejects") {
    for (std::size_t i = 0; i < timestampFixtures.size(); ++i) {
      const TimestampFixture& fixture = timestampFixtures[i];
      const uint64_t height = 100 + i; // Distinct heights avoid ring-buffer eviction.
      const json block = makeCometRpcBlock(height, fixture.time);

      bool threw = false;
      std::shared_ptr<const FinalizedBlock> cached;
      try {
        cached = probe.cacheBlock(block);
      } catch (const DynamicException&) {
        threw = true;
      }

      if (fixture.accepted) {
        CHECK_FALSE(threw);
        CHECK(cached != nullptr);
        if (cached != nullptr) {
          CHECK(cached->getNHeight() == height);
          CHECK(cached->getTimestamp() == fixture.micros); // nanoseconds / 1000
          CHECK(probe.cachedAt(height) == cached);
        }
      } else {
        // Unconditional so the cache-non-insertion oracle always runs.
        CHECK(threw);
        CHECK(cached == nullptr);
        CHECK(probe.cachedAt(height) == nullptr);
      }
    }
  }

  SECTION("direct fromRPC applies the same fixture table without the cache") {
    for (std::size_t i = 0; i < timestampFixtures.size(); ++i) {
      const TimestampFixture& fixture = timestampFixtures[i];
      const uint64_t height = 200 + i;
      const json block = makeCometRpcBlock(height, fixture.time);

      bool threw = false;
      std::optional<FinalizedBlock> parsed;
      try {
        // FinalizedBlock has const members, so it is move-constructible but not
        // move-assignable; construct the optional in place instead of assigning.
        parsed.emplace(FinalizedBlock::fromRPC(block));
      } catch (const DynamicException&) {
        threw = true;
      }

      if (fixture.accepted) {
        CHECK_FALSE(threw);
        CHECK(parsed.has_value());
        if (parsed.has_value()) {
          CHECK(parsed->getNHeight() == height);
          CHECK(parsed->getTimestamp() == fixture.micros); // nanoseconds / 1000
        }
      } else {
        CHECK(threw);
        CHECK_FALSE(parsed.has_value());
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Regression oracle for the height/time metadata pair of State.
//
// Assertions use the public State surface only. In the old code,
// processBlock() advances height_ but not timeMicros_, loadSnapshot() treats the
// two metadata keys independently, and the old-chain migration branch of
// initChain() wipes migrated containers. No CometBFT/RPC/P2P endpoint starts.
// ---------------------------------------------------------------------------
namespace {
  Bytes stmValidatorPubKey() {
    const Bytes keyBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
    return Secp256k1::toPub(PrivKey(keyBytes)).asBytes();
  }

  Bytes stmProposerAddress() {
    return Comet::getCometAddressFromPubKey(stmValidatorPubKey());
  }

  Bytes stmSerializedValidatorSet(int64_t power) {
    Bytes serialized;
    Utils::appendBytes(serialized, stmValidatorPubKey());
    Utils::appendBytes(serialized, IntConv::int64ToBytes(power));
    return serialized;
  }

  void stmInitChain(Blockchain& blockchain, const Options& options, uint64_t height, uint64_t timeSeconds) {
    // Drive State::initChain() directly: this is the explicit caller-supplied
    // (height, timeMicros) genesis surface under test. Blockchain::initChain()
    // intentionally forwards initialHeight - 1 for the ABCI Init skew, which
    // would conflate that unrelated convention with this pair's semantics.
    (void)options;
    blockchain.state().initChain(height, timeSeconds, {{stmValidatorPubKey(), 10}});
  }

  void stmProcessEmptyBlock(State& state, uint64_t height, uint64_t timestamp) {
    FinalizedBlock block(
      Address(stmProposerAddress()), Hash(), Hash(), timestamp, height,
      std::vector<std::shared_ptr<TxBlock>>(), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.empty());
  }

  // A legacy V1 genesis snapshot: valid __END__ marker and a current validator
  // set, but optionally without the height_/timeMicros_ metadata pair.
  void stmWriteLegacyGenesisSnapshot(const std::string& path, bool withHeight, bool withTime) {
    DB db(path);
    DBBatch meta;
    meta.push_back(StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata);
    if (withHeight) {
      meta.push_back(
        StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(55), DBPrefix::snapshotMetadata
      );
    }
    if (withTime) {
      meta.push_back(
        StrConv::stringToBytes("timeMicros_"), UintConv::uint64ToBytes(66), DBPrefix::snapshotMetadata
      );
    }
    db.putBatch(meta);

    DBBatch vsets;
    vsets.push_back(
      UintConv::uint64ToBytes(0), stmSerializedValidatorSet(10), DBPrefix::validatorSets
    );
    db.putBatch(vsets);
  }
}

TEST_CASE("Snapshot publication certifies a versioned checked generation [snapshot-publication-checked]",
          "[integration][core][snapshot-publication-checked]") {
  SECTION("saveSnapshot publishes schema, activation provenance, logical counts and digest") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationChecked");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 7, 70);
    const Address marker = bytes::hex("0x42000000000000000000000000000000000000ab");
    state.setBalance(marker, uint256_t(424242));

    const std::string snapshotPath = path + "/checked-publication-snapshot";
    state.saveSnapshot(snapshotPath);

    {
      DB published(snapshotPath);
      REQUIRE(published.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK(
        StrConv::bytesToString(published.get(std::string("schema_"), DBPrefix::snapshotMetadata))
        == "bdk-snapshot-v2"
      );
      REQUIRE(published.has(std::string("activation_"), DBPrefix::snapshotMetadata));
      REQUIRE(published.has(std::string("rows_"), DBPrefix::snapshotMetadata));
      REQUIRE(published.has(std::string("digest_"), DBPrefix::snapshotMetadata));
      REQUIRE(published.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      CHECK(
        UintConv::bytesToUint64(published.get(std::string("rows_"), DBPrefix::snapshotMetadata)) > 0
      );
    }

    // The certified generation still round-trips through the product loader.
    state.loadSnapshot(snapshotPath, false);
    CHECK(state.getHeight() == 7);
  }

  SECTION("a pre-fix __END__-only generation is refused as ambiguous") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationAmbiguous");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 9, 90);

    const std::string ambiguousPath = path + "/ambiguous-prefix-snapshot";
    {
      DB out(ambiguousPath);
      DBBatch metadata;
      metadata.push_back(
        StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(9), DBPrefix::snapshotMetadata
      );
      metadata.push_back(
        StrConv::stringToBytes("timeMicros_"), UintConv::uint64ToBytes(90'000'000ULL),
        DBPrefix::snapshotMetadata
      );
      metadata.push_back(
        StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata
      );
      out.putBatch(metadata);
      out.flush(true);
    }

    bool refused = false;
    try {
      state.loadSnapshot(ambiguousPath, false);
    } catch (const DynamicException& e) {
      refused = true;
      CHECK(std::string(e.what()).find("publication schema") != std::string::npos);
    }
    CHECK(refused);
  }
}

namespace {
  // Fault selector for the checked-publication writer: reject the terminal
  // "__END__" marker. The marker is written last, so a writer that commits it
  // before (or without) every data batch leaves a certifiable generation behind.
  bool bdkSnapshotTerminalFault(const Bytes& fullKey, const Bytes&) {
    static const Bytes terminal = StrConv::stringToBytes("__END__");
    if (fullKey.size() < terminal.size()) {
      return false;
    }
    return Bytes(
      fullKey.end() - static_cast<std::ptrdiff_t>(terminal.size()), fullKey.end()
    ) == terminal;
  }

  // The seam only exists in the current code; the dependent requires-expression
  // keeps the baseline (unfixed) translation unit compiling.
  template <typename S>
  void bdkRunSnapshotWriteFault(S& state, const std::string& failedPath) {
    if constexpr (requires { S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotTerminalFault); }) {
      S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotTerminalFault);
      bool threw = false;
      try {
        state.saveSnapshot(failedPath);
      } catch (const DynamicException&) {
        threw = true;
      }
      S::clearSnapshotWriteFaultPredicateForTest();
      CHECK(threw);
    } else {
      FAIL(
        "checked-publication write-fault seam is absent: the unchecked writer "
        "cannot refuse a failed generation"
      );
    }
  }
}

TEST_CASE("Checked publication refuses to complete on an injected write fault [snapshot-publication-write-fault]",
          "[integration][core][snapshot-publication-write-fault]") {
  SECTION("an injected fault at the terminal marker prevents any certifiable generation") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationWriteFault");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 11, 110);
    const Address marker = bytes::hex("0x42000000000000000000000000000000000000ac");
    state.setBalance(marker, uint256_t(5));

    const std::string failedPath = path + "/write-fault-snapshot";
    bdkRunSnapshotWriteFault(state, failedPath);

    // No completion marker and no completeness metadata may survive the failure.
    {
      DB failed(failedPath);
      CHECK_FALSE(failed.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("rows_"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("digest_"), DBPrefix::snapshotMetadata));
    }

    // The failed directory cannot be certified by the product loader.
    bool refused = false;
    try {
      state.loadSnapshot(failedPath, false);
    } catch (const DynamicException&) {
      refused = true;
    }
    CHECK(refused);

    // The injection is one-shot state, not a permanently poisoned writer.
    const std::string goodPath = path + "/write-fault-recovery-snapshot";
    state.saveSnapshot(goodPath);
    {
      DB good(goodPath);
      CHECK(good.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      CHECK(good.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK(good.has(std::string("digest_"), DBPrefix::snapshotMetadata));
    }
  }
}

TEST_CASE("State advances and restores the block height/time metadata pair",
          "[integration][core][state-time-metadata]") {
  SECTION("accepted block advances height and time at the same boundary") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeAcceptedBlock");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 10, 1000);
    REQUIRE(state.getHeight() == 10);
    REQUIRE(state.getTimeMicros() == 1'000'000'000ULL);

    stmProcessEmptyBlock(state, 11, 1'234'567'890ULL);

    CHECK(state.getHeight() == 11);
    CHECK(state.getTimeMicros() == 1'234'567'890ULL);
  }

  SECTION("wrong-height block is rejected without moving either half of the pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeWrongHeight");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 20, 2000);
    REQUIRE(state.getHeight() == 20);
    REQUIRE(state.getTimeMicros() == 2'000'000'000ULL);

    FinalizedBlock block(
      Address(stmProposerAddress()), Hash(), Hash(), 9'999'999'999ULL, 22,
      std::vector<std::shared_ptr<TxBlock>>(), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    REQUIRE_THROWS_AS(
      state.processBlock(block, succeeded, gasUsed, validatorUpdates), DynamicException
    );

    CHECK(state.getHeight() == 20);
    CHECK(state.getTimeMicros() == 2'000'000'000ULL);
  }

  SECTION("save and non-genesis load round-trip the native-microsecond pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeSaveLoad");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 5, 100);
    const Address marker = bytes::hex("0x42000000000000000000000000000000000000aa");
    state.setBalance(marker, uint256_t(777));
    const std::string snapshotPath = path + "/state-time-snapshot";
    state.saveSnapshot(snapshotPath);

    // Move both halves of the live pair away from the saved values.
    stmProcessEmptyBlock(state, 6, 200'000'000ULL);
    REQUIRE(state.getHeight() == 6);
    REQUIRE(state.getTimeMicros() == 200'000'000ULL);

    state.loadSnapshot(snapshotPath, false);

    CHECK(state.getHeight() == 5);
    CHECK(state.getTimeMicros() == 100'000'000ULL);
    CHECK(state.getNativeBalance(marker) == uint256_t(777));

    // Replay after a restore must advance the pair again from the loaded values.
    stmProcessEmptyBlock(state, 6, 600'000'000ULL);
    CHECK(state.getHeight() == 6);
    CHECK(state.getTimeMicros() == 600'000'000ULL);
  }

  SECTION("snapshot metadata keeps its key names, uint64 encoding and microsecond units") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeMetadataEncoding");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 32, 100);
    const Bytes blockHash(32, 0x5a);
    FinalizedBlock block(
      Address(stmProposerAddress()), Hash(), Hash(), 100'000'044ULL, 33,
      std::vector<std::shared_ptr<TxBlock>>(), Hash(blockHash), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.empty());
    const std::string snapshotPath = path + "/state-time-encoding";
    state.saveSnapshot(snapshotPath);

    {
      DB snapshot(snapshotPath);
      REQUIRE(snapshot.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      REQUIRE(snapshot.has(std::string("height_"), DBPrefix::snapshotMetadata));
      REQUIRE(snapshot.has(std::string("timeMicros_"), DBPrefix::snapshotMetadata));

      const Bytes heightBytes = snapshot.get(std::string("height_"), DBPrefix::snapshotMetadata);
      const Bytes timeBytes = snapshot.get(std::string("timeMicros_"), DBPrefix::snapshotMetadata);
      CHECK(heightBytes.size() == 8);
      CHECK(timeBytes.size() == 8);
      CHECK(heightBytes == Hex::toBytes("0000000000000021"));
      CHECK(timeBytes == Hex::toBytes("0000000005f5e12c")); // 100 seconds plus 44 microseconds.

      const std::string historyKey = "blockHashHistory_v1_";
      REQUIRE(snapshot.has(historyKey, DBPrefix::snapshotMetadata));
      Bytes expectedHistory = Hex::toBytes("00000000000000200000000000000021");
      Utils::appendBytes(expectedHistory, blockHash);
      CHECK(snapshot.get(historyKey, DBPrefix::snapshotMetadata) == expectedHistory);
    }

    // Restore from a different live pair to exercise both metadata reads.
    stmProcessEmptyBlock(state, 34, 200'000'000ULL);
    REQUIRE(state.getHeight() == 34);
    REQUIRE(state.getTimeMicros() == 200'000'000ULL);
    state.loadSnapshot(snapshotPath, false);
    CHECK(state.getHeight() == 33);
    CHECK(state.getTimeMicros() == 100'000'044ULL);
  }

  SECTION("snapshot height inconsistent with BLOCKHASH history leaves the live pair intact") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeMetadataHistoryMismatch");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 5, 100);
    const std::string snapshotPath = path + "/state-time-history-mismatch";
    state.saveSnapshot(snapshotPath);

    {
      DB snapshot(snapshotPath);
      // Change only the metadata height so the certified history still ends at 5.
      REQUIRE(snapshot.put(
        std::string("height_"), UintConv::uint64ToBytes(33), DBPrefix::snapshotMetadata
      ));
    }

    stmProcessEmptyBlock(state, 6, 200'000'000ULL);
    REQUIRE_THROWS_WITH(state.loadSnapshot(snapshotPath, false), "Incomplete BLOCKHASH history");
    CHECK(state.getHeight() == 6);
    CHECK(state.getTimeMicros() == 200'000'000ULL);
  }

  SECTION("legacy genesis snapshot restores the explicit caller height/time fallback") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeLegacyGenesis");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    const std::string legacyPath = path + "/legacy-genesis";
    stmWriteLegacyGenesisSnapshot(legacyPath, false, false);

    // Drive the explicit caller-supplied fallback through the public genesis
    // path: initChain(genesisSnapshot=...) threads the (height, timeMicros)
    // pair into loadSnapshot(). The legacy DB has neither metadata key.
    state.initChain(7, 42, {{stmValidatorPubKey(), 10}}, legacyPath);

    CHECK(state.getHeight() == 7);
    CHECK(state.getTimeMicros() == 42'000'000ULL);

    stmProcessEmptyBlock(state, 8, 8'500'000ULL);
    CHECK(state.getHeight() == 8);
    CHECK(state.getTimeMicros() == 8'500'000ULL);
  }

  SECTION("genesis snapshot metadata overrides the explicit caller fallback") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimePresentMetadataTarget");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    const std::string snapshotPath = path + "/present-metadata-genesis";
    // A handcrafted legacy-format genesis snapshot (no SystemContract) that
    // nevertheless carries both metadata keys: height 55 and timeMicros 66.
    stmWriteLegacyGenesisSnapshot(snapshotPath, true, true);

    // The snapshot's own pair must win over the explicit (7, 42) caller pair.
    state.initChain(7, 42, {{stmValidatorPubKey(), 10}}, snapshotPath);

    CHECK(state.getHeight() == 55);
    CHECK(state.getTimeMicros() == 66);
  }

  SECTION("partial metadata is rejected instead of silently keeping one stale field") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimePartialMetadata");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 3, 3);
    REQUIRE(state.getHeight() == 3);
    REQUIRE(state.getTimeMicros() == 3'000'000ULL);

    const std::string heightOnlyPath = path + "/height-only";
    stmWriteLegacyGenesisSnapshot(heightOnlyPath, true, false);
    REQUIRE_THROWS_AS(state.loadSnapshot(heightOnlyPath, true), DynamicException);
    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);

    const std::string timeOnlyPath = path + "/time-only";
    stmWriteLegacyGenesisSnapshot(timeOnlyPath, false, true);
    REQUIRE_THROWS_AS(state.loadSnapshot(timeOnlyPath, true), DynamicException);
    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);
  }

  SECTION("non-genesis snapshot without metadata pair is rejected and preserves the pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimeNonGenesisMissingMetadata");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 3, 3);
    REQUIRE(state.getHeight() == 3);
    REQUIRE(state.getTimeMicros() == 3'000'000ULL);

    // A __END__-complete, non-genesis snapshot that has validator sets but
    // neither metadata key is corrupt: it must be rejected before the live
    // pair is touched, not silently loaded with a stale/zero half.
    const std::string noMetadataPath = path + "/non-genesis-no-metadata";
    stmWriteLegacyGenesisSnapshot(noMetadataPath, false, false);
    REQUIRE_THROWS_AS(state.loadSnapshot(noMetadataPath, false), DynamicException);
    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);
  }

  SECTION("poisoned reverting create still advances the height/time pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("stateTimePoisonedTx");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 1, 1);
    const TestAccount sender(PrivKey(Hex::toBytes(
      "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
    state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));

    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(
      std::nullopt, sender.address, Hex::toBytes("60006000fd"), options.getChainID(),
      uint256_t(0), uint256_t(0), uint256_t(0), uint256_t(fixedPrice), uint256_t(1'000'000), sender.privKey
    ));
    FinalizedBlock block(
      Address(stmProposerAddress()), Hash(), Hash(), 2'000'000ULL, 2,
      std::move(txs), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    REQUIRE_NOTHROW(state.processBlock(block, succeeded, gasUsed, validatorUpdates));

    REQUIRE(succeeded.size() == 1);
    CHECK_FALSE(succeeded[0]);
    CHECK(state.getHeight() == 2);
    CHECK(state.getTimeMicros() == 2'000'000ULL);
  }

  SECTION("old-chain migration installs metadata without wiping migrated accounts") {
    const std::string seedPath = SDKTestSuite::createTestDumpPath("stateTimeMigrationSeed");
    const Options seedOptions = SDKTestSuite::getOptionsForTest(seedPath);
    Blockchain seedChain(seedOptions, seedPath);
    const Address sentinel = bytes::hex("0x42000000000000000000000000000000000000bb");
    seedChain.state().setBalance(sentinel, uint256_t(999));
    const std::string seedSnapshot = seedPath + "/old-snapshot";
    seedChain.state().saveSnapshot(seedSnapshot);

    const std::string targetPath = SDKTestSuite::createTestDumpPath("stateTimeMigrationTarget");
    const std::string oldSnapshotPath = targetPath + "/old-snapshot";
    // A migrated EVM storage slot: 20-byte address + 32-byte slot key. The
    // migration branch of initChain() must not clear vmStorage_.
    Bytes vmKey(52, 0x5a);
    // vmStorage_ values are 32-byte EVM words. The persisted value must decode
    // as a Hash; an 8-byte value is rejected by loadOldSnapshot() before the
    // migration behavior under test is ever exercised.
    Bytes vmValue(32, 0xa5);
    {
      DB seedDb(seedSnapshot);
      DB targetDb(oldSnapshotPath);
      DBBatch accounts;
      for (const DBEntry& entry : seedDb.getBatch(DBPrefix::nativeAccounts)) {
        // Copy only the sentinel EOA. Protocol contract accounts belong to the
        // destination chain's freshly constructed ContractManager.
        if (Address(entry.key) == sentinel) {
          accounts.push_back(entry.key, entry.value, DBPrefix::nativeAccounts);
        }
      }
      targetDb.putBatch(accounts);

      DBBatch vmStorage;
      vmStorage.push_back(vmKey, vmValue, DBPrefix::vmStorage);
      targetDb.putBatch(vmStorage);
    }

    const Options targetOptions = SDKTestSuite::getOptionsForTest(targetPath);
    Blockchain targetChain(targetOptions, targetPath);
    State& state = targetChain.state();
    state.loadOldSnapshot(oldSnapshotPath);
    REQUIRE(state.getNativeBalance(sentinel) == uint256_t(999));

    state.initChain(9, 1234, {{stmValidatorPubKey(), 10}}, "");

    CHECK(state.getHeight() == 9);
    CHECK(state.getTimeMicros() == 1'234'000'000ULL);
    CHECK(state.getNativeBalance(sentinel) == uint256_t(999));

    // Re-snapshot the migrated state. A resetState() on the migration branch
    // would have cleared vmStorage_ (and contracts_), so the sentinel slot and
    // the persisted contract table must still be present.
    const std::string resavedPath = targetPath + "/resaved-migrated";
    state.saveSnapshot(resavedPath);
    {
      DB resaved(resavedPath);
      bool foundVmSentinel = false;
      for (const DBEntry& entry : resaved.getBatch(DBPrefix::vmStorage)) {
        if (entry.key == vmKey) {
          foundVmSentinel = true;
          CHECK(entry.value == vmValue);
        }
      }
      CHECK(foundVmSentinel);
      CHECK_FALSE(resaved.getBatch(DBPrefix::contractManager).empty());
    }
  }
}

// ---------------------------------------------------------------------------
// Regression oracle for the transactional snapshot load.
//
// Drives State::loadSnapshot() directly on hand-built snapshot DBs. No
// CometBFT/RPC/P2P endpoint starts. In the old code the loader calls
// resetState() and then mutates the live containers while it decodes, so a
// rejected candidate leaves the live accounts/metadata wiped; a later
// successful load also accumulates evmContracts_ instead of replacing them.
// ---------------------------------------------------------------------------
namespace {
  void stlWriteMetadata(DB& db, bool withHeightTime, uint64_t height, uint64_t timeMicros) {
    DBBatch meta;
    meta.push_back(StrConv::stringToBytes("__END__"), Bytes(), DBPrefix::snapshotMetadata);
    if (withHeightTime) {
      meta.push_back(
        StrConv::stringToBytes("height_"), UintConv::uint64ToBytes(height),
        DBPrefix::snapshotMetadata
      );
      meta.push_back(
        StrConv::stringToBytes("timeMicros_"), UintConv::uint64ToBytes(timeMicros),
        DBPrefix::snapshotMetadata
      );
    }
    db.putBatch(meta);
  }

  void stlWriteValidatorSet(DB& db, const Bytes& serialized) {
    DBBatch vsets;
    vsets.push_back(UintConv::uint64ToBytes(0), serialized, DBPrefix::validatorSets);
    db.putBatch(vsets);
  }

  void stlWriteEvmCode(DB& db, const Bytes& codeHash, const Bytes& code) {
    DBBatch codes;
    codes.push_back(codeHash, code, DBPrefix::evmContracts);
    db.putBatch(codes);
  }

  void stlWriteGenesisSnapshot(
    const std::string& path, const Bytes& codeHash, const Bytes& code,
    uint64_t height, uint64_t timeMicros
  ) {
    DB db(path);
    stlWriteMetadata(db, true, height, timeMicros);
    stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
    stlWriteEvmCode(db, codeHash, code);
  }

  // Persist one ERC721Test contract candidate. The operator row is written only
  // when requested, so a candidate with zero operator approvals exercises the
  // "never synthesize missing approvals" invariant.
  void stlWriteErc721Candidate(
    const std::string& path, const Address& contractAddress,
    const Bytes& operatorKey, const Bytes& operatorValue, bool writeOperatorRow,
    uint64_t height, uint64_t timeMicros
  ) {
    DB db(path);
    stlWriteMetadata(db, true, height, timeMicros);
    stlWriteValidatorSet(db, stmSerializedValidatorSet(10));

    DBBatch managerRows;
    managerRows.push_back(
      Bytes(contractAddress.asBytes()), StrConv::stringToBytes("ERC721Test"),
      DBPrefix::contractManager
    );
    db.putBatch(managerRows);

    Bytes contractPrefix = DBPrefix::contracts;
    Utils::appendBytes(contractPrefix, contractAddress.asBytes());
    DBBatch contractRows;
    contractRows.push_back(
      StrConv::stringToBytes("contractName_"), StrConv::stringToBytes("ERC721Test"),
      contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("contractCreator_"), Bytes(20, 0x01), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("contractChainId_"), UintConv::uint64ToBytes(1), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("name_"), StrConv::stringToBytes("TestNFT"), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("symbol_"), StrConv::stringToBytes("TNFT"), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("tokenIdCounter_"), UintConv::uint64ToBytes(0), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("maxTokens_"), UintConv::uint64ToBytes(10), contractPrefix
    );
    contractRows.push_back(
      StrConv::stringToBytes("totalSupply_"), UintConv::uint64ToBytes(0), contractPrefix
    );
    db.putBatch(contractRows);

    if (writeOperatorRow) {
      Bytes operatorPrefix = contractPrefix;
      Utils::appendBytes(operatorPrefix, StrConv::stringToBytes("operatorAddressApprovals_"));
      DBBatch operatorRows;
      operatorRows.push_back(operatorKey, operatorValue, operatorPrefix);
      db.putBatch(operatorRows);
    }
  }

  // The baseline Blockchain has no selection accessor. These helpers keep the
  // same test source compilable against both trees: on the current code they
  // read the explicit selection identity, on the baseline they report "absent"
  // (-1 / 0) so the identity assertions fail behaviorally instead of compiling
  // against a nonexistent API.
  template <typename T>
  concept StlHasSnapshotSelection = requires(const T& t) { t.getSnapshotSelection(); };

  template <typename T>
  int stlSnapshotSelectionSource(const T& t) {
    if constexpr (StlHasSnapshotSelection<T>) {
      auto selection = t.getSnapshotSelection();
      return static_cast<int>(selection.source);
    } else {
      return -1;
    }
  }

  template <typename T>
  uint64_t stlSnapshotSelectionHeight(const T& t) {
    if constexpr (StlHasSnapshotSelection<T>) {
      return t.getSnapshotSelection().height;
    } else {
      return 0;
    }
  }
}

// ---------------------------------------------------------------------------
// Checked snapshot publication: native ERC721 operator approval rows are
// part of the completed-generation logical counts/digest. The fixture seeds a
// real ERC721Test contract with one operatorAddressApprovals_ row and drives
// the product loader/writer pair; no CometBFT/RPC/P2P endpoint starts.
// ---------------------------------------------------------------------------
namespace {
  void bdkSeedErc721OperatorSnapshot(
    const std::string& snapshotPath, const Address& contractAddress,
    const Address& owner, const Bytes& operatorKey, const Bytes& operatorValue
  ) {
    stlWriteErc721Candidate(
      snapshotPath, contractAddress, operatorKey, operatorValue, true, 21, 21'000'000ULL
    );
    DB db(snapshotPath);
    Account contractAccount;
    contractAccount.nonce = 1;
    contractAccount.contractType = ContractType::CPP;
    Account ownerAccount;
    DBBatch accountRows;
    accountRows.push_back(
      Bytes(contractAddress.asBytes()), contractAccount.serialize(), DBPrefix::nativeAccounts
    );
    accountRows.push_back(
      Bytes(owner.asBytes()), ownerAccount.serialize(), DBPrefix::nativeAccounts
    );
    db.putBatch(accountRows);
  }

  bool bdkSnapshotContractsPrefixFault(const Bytes& fullKey, const Bytes&) {
    if (fullKey.size() < 2) {
      return false;
    }
    return fullKey[0] == DBPrefix::contracts[0] && fullKey[1] == DBPrefix::contracts[1];
  }

  template <typename S>
  void bdkRunSnapshotContractsWriteFault(S& state, const std::string& failedPath) {
    if constexpr (requires { S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotContractsPrefixFault); }) {
      S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotContractsPrefixFault);
      bool threw = false;
      try {
        state.saveSnapshot(failedPath);
      } catch (const DynamicException&) {
        threw = true;
      }
      S::clearSnapshotWriteFaultPredicateForTest();
      CHECK(threw);
    } else {
      FAIL(
        "checked-publication write-fault seam is absent: an ERC721 operator "
        "write fault cannot prevent completion"
      );
    }
  }
}

TEST_CASE("Checked publication counts native ERC721 operator approvals [snapshot-publication-checked]",
          "[integration][core][snapshot-publication-checked]") {
  SECTION("completed-generation counts and digest include the operator approval row") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationErc721Counts");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 21, 21);

    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000f1");
    const Address owner = bytes::hex("0x0202020202020202020202020202020202020202");
    const Address operatorAddress = bytes::hex("0x0303030303030303030303030303030303030303");
    Bytes operatorKey;
    Utils::appendBytes(operatorKey, owner.asBytes());
    Utils::appendBytes(operatorKey, operatorAddress.asBytes());
    const Bytes operatorValue(1, 0x01);

    const std::string seedPath = path + "/erc721-operator-seed";
    bdkSeedErc721OperatorSnapshot(seedPath, contractAddress, owner, operatorKey, operatorValue);
    state.loadSnapshot(seedPath, true, 0, 0);
    REQUIRE(state.getHeight() == 21);

    const std::string snapshotPath = path + "/erc721-operator-certified";
    state.saveSnapshot(snapshotPath);

    {
      DB published(snapshotPath);
      REQUIRE(published.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK(
        StrConv::bytesToString(published.get(std::string("schema_"), DBPrefix::snapshotMetadata))
        == "bdk-snapshot-v2"
      );
      const std::string contractsCountKey = "count.0006";
      REQUIRE(published.has(contractsCountKey, DBPrefix::snapshotMetadata));
      const uint64_t declaredContracts = UintConv::bytesToUint64(
        published.get(contractsCountKey, DBPrefix::snapshotMetadata)
      );
      CHECK(
        declaredContracts
        == static_cast<uint64_t>(published.getBatch(DBPrefix::contracts).size())
      );
      CHECK(declaredContracts >= 2);
      CHECK(
        UintConv::bytesToUint64(published.get(std::string("rows_"), DBPrefix::snapshotMetadata))
        >= declaredContracts
      );
      CHECK(published.has(std::string("digest_"), DBPrefix::snapshotMetadata));

      Bytes approvalPrefix = DBPrefix::contracts;
      Utils::appendBytes(approvalPrefix, contractAddress.asBytes());
      Utils::appendBytes(
        approvalPrefix, StrConv::stringToBytes("operatorAddressApprovals_")
      );
      bool approvalPersisted = false;
      for (const DBEntry& entry : published.getBatch(approvalPrefix)) {
        if (entry.key == operatorKey && entry.value == operatorValue) {
          approvalPersisted = true;
        }
      }
      CHECK(approvalPersisted);
    }
  }

  SECTION("a collided contract-relation row count is refused") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationCollidedContracts");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 12, 120);

    const std::string snapshotPath = path + "/collided-contracts-snapshot";
    state.saveSnapshot(snapshotPath);

    uint64_t declaredContracts = 0;
    {
      DB published(snapshotPath);
      REQUIRE(published.has(std::string("count.0006"), DBPrefix::snapshotMetadata));
      declaredContracts = UintConv::bytesToUint64(
        published.get(std::string("count.0006"), DBPrefix::snapshotMetadata)
      );
    }
    {
      DB tampered(snapshotPath);
      DBBatch bad;
      bad.push_back(
        StrConv::stringToBytes("count.0006"), UintConv::uint64ToBytes(declaredContracts + 1),
        DBPrefix::snapshotMetadata
      );
      tampered.putBatch(bad);
      tampered.flush(true);
    }

    bool refused = false;
    try {
      state.loadSnapshot(snapshotPath, false);
    } catch (const DynamicException& e) {
      refused = true;
      CHECK(std::string(e.what()).find("collided row set") != std::string::npos);
    }
    CHECK(refused);
  }
}

TEST_CASE("Checked publication refuses to complete on an ERC721 operator write fault [snapshot-publication-write-fault]",
          "[integration][core][snapshot-publication-write-fault]") {
  SECTION("an injected fault on the contracts relation prevents any certifiable generation") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotPublicationErc721Fault");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 22, 22);

    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000f1");
    const Address owner = bytes::hex("0x0202020202020202020202020202020202020202");
    const Address operatorAddress = bytes::hex("0x0303030303030303030303030303030303030303");
    Bytes operatorKey;
    Utils::appendBytes(operatorKey, owner.asBytes());
    Utils::appendBytes(operatorKey, operatorAddress.asBytes());
    const Bytes operatorValue(1, 0x01);

    const std::string seedPath = path + "/erc721-operator-seed";
    bdkSeedErc721OperatorSnapshot(seedPath, contractAddress, owner, operatorKey, operatorValue);
    state.loadSnapshot(seedPath, true, 0, 0);

    const std::string failedPath = path + "/erc721-operator-write-fault";
    bdkRunSnapshotContractsWriteFault(state, failedPath);

    {
      DB failed(failedPath);
      CHECK_FALSE(failed.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("rows_"), DBPrefix::snapshotMetadata));
      CHECK_FALSE(failed.has(std::string("digest_"), DBPrefix::snapshotMetadata));
    }

    bool refused = false;
    try {
      state.loadSnapshot(failedPath, false);
    } catch (const DynamicException&) {
      refused = true;
    }
    CHECK(refused);

    const std::string goodPath = path + "/erc721-operator-recovery";
    state.saveSnapshot(goodPath);
    {
      DB good(goodPath);
      CHECK(good.has(std::string("__END__"), DBPrefix::snapshotMetadata));
      CHECK(good.has(std::string("schema_"), DBPrefix::snapshotMetadata));
      CHECK(good.has(std::string("count.0006"), DBPrefix::snapshotMetadata));
    }
  }
}

// ---------------------------------------------------------------------------
// Checked snapshot publication: staging + atomic publication, same-height
// retry with evidence preservation, directory/embedded-height binding and
// loader provenance. Every section drives the product writer/loader; no
// CometBFT/RPC/P2P endpoint starts.
// ---------------------------------------------------------------------------
#include <filesystem>

namespace {
  bool bdkIsDecimalName(const std::string& name) {
    if (name.empty()) return false;
    for (char c : name) {
      if (c < '0' || c > '9') return false;
    }
    return true;
  }

  bool bdkSnapshotNativeAccountFault(const Bytes& fullKey, const Bytes&) {
    if (fullKey.size() < DBPrefix::nativeAccounts.size()) return false;
    return Bytes(
      fullKey.begin(),
      fullKey.begin() + static_cast<std::ptrdiff_t>(DBPrefix::nativeAccounts.size())
    ) == DBPrefix::nativeAccounts;
  }

  // Template-dependent seam probe: the baseline translation unit has no
  // fault-predicate member, so this instantiates to `return false` there and
  // the calling section fails behaviorally instead of failing to compile.
  template <typename S>
  bool bdkRunSnapshotNativeAccountWriteFault(S& state, const std::string& failedPath) {
    if constexpr (requires { S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotNativeAccountFault); }) {
      S::setSnapshotWriteFaultPredicateForTest(&bdkSnapshotNativeAccountFault);
      bool threw = false;
      try {
        state.saveSnapshot(failedPath);
      } catch (const DynamicException&) {
        threw = true;
      }
      S::clearSnapshotWriteFaultPredicateForTest();
      CHECK(threw);
      return true;
    } else {
      return false;
    }
  }
}

TEST_CASE("Checked publication stages and publishes atomically [snapshot-publication-staging]",
          "[integration][core][snapshot-publication-staging]") {
  SECTION("a mid-write fault leaves the final path absent and any staging name nonnumeric") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotStagingFault");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 91, 910);
    state.setBalance(bytes::hex("0x42000000000000000000000000000000000000b1"), uint256_t(1));

    const std::string finalPath = path + "/staged-91";
    const bool seamPresent = bdkRunSnapshotNativeAccountWriteFault(state, finalPath);
    REQUIRE(seamPresent);
    // The checked writer must never expose a partially written generation under
    // the final name; only a nonnumeric staging name may exist.
    CHECK_FALSE(std::filesystem::exists(finalPath));
    for (const auto& entry : std::filesystem::directory_iterator(path)) {
      const std::string name = entry.path().filename().string();
      if (name.find("staging") != std::string::npos) {
        CHECK_FALSE(bdkIsDecimalName(name));
      }
    }
  }

  SECTION("a complete generation is only visible under its final name") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotStagingPublish");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 92, 920);
    const std::string finalPath = path + "/published-92";
    state.saveSnapshot(finalPath);
    REQUIRE(std::filesystem::is_directory(finalPath));
    bool stagingSibling = false;
    for (const auto& entry : std::filesystem::directory_iterator(path)) {
      if (entry.path().filename().string().find(".staging.") != std::string::npos) {
        stagingSibling = true;
      }
    }
    CHECK_FALSE(stagingSibling);
    state.loadSnapshot(finalPath, false);
    CHECK(state.getHeight() == 92);
  }
}

TEST_CASE("Blockchain publication retries the same height idempotently [snapshot-publication-retry]",
          "[integration][core][snapshot-publication-retry]") {
  SECTION("a second save at the same height returns the already-complete generation") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotSameHeightRetry");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 41, 410);
    blockchain.saveSnapshot();
    const std::string published = path + "/snapshots/41";
    REQUIRE(std::filesystem::is_directory(published));
    blockchain.saveSnapshot();
    REQUIRE(std::filesystem::is_directory(published));
    blockchain.state().loadSnapshot(published, false);
    CHECK(blockchain.state().getHeight() == 41);
  }

  SECTION("an incomplete same-height generation is preserved as evidence before publication") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotSameHeightEvidence");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 42, 420);
    (void)std::filesystem::create_directories(path + "/snapshots");
    const std::string finalPath = path + "/snapshots/42";
    (void)std::filesystem::create_directories(finalPath);
    {
      DB partial(finalPath);
      DBBatch data;
      data.push_back(Bytes(20, 0x11), Bytes(1, 0x01), DBPrefix::nativeAccounts);
      partial.putBatch(data);
      partial.flush(true);
    }
    blockchain.saveSnapshot();
    REQUIRE(std::filesystem::is_directory(finalPath));
    bool foundEvidence = false;
    for (const auto& entry : std::filesystem::directory_iterator(path + "/snapshots")) {
      if (entry.path().filename().string().rfind("42.incomplete.", 0) == 0) {
        foundEvidence = true;
      }
    }
    CHECK(foundEvidence);
    blockchain.state().loadSnapshot(finalPath, false);
    CHECK(blockchain.state().getHeight() == 42);
  }
}

TEST_CASE("Snapshot cadence counts live commits only and zero disables it [snapshot-cadence-replay]",
          "[integration][core][snapshot-cadence-replay]") {
  // Count only canonical numeric generations directly under <root>/snapshots.
  const auto generationCount = [](const std::string& root) -> uint64_t {
    uint64_t count = 0;
    const std::filesystem::path snapshots = std::filesystem::path(root) / "snapshots";
    if (!std::filesystem::is_directory(snapshots)) return count;
    for (const auto& entry : std::filesystem::directory_iterator(snapshots)) {
      if (!entry.is_directory()) continue;
      const std::string name = entry.path().filename().string();
      bool numeric = !name.empty();
      for (const char c : name) {
        if (c < '0' || c > '9') numeric = false;
      }
      if (numeric) ++count;
    }
    return count;
  };

  const auto hasGeneration = [](const std::string& root, uint64_t height) {
    return std::filesystem::is_directory(
      std::filesystem::path(root) / "snapshots" / std::to_string(height)
    );
  };

  const auto hasIncompleteEvidence = [](const std::string& root, uint64_t height) {
    const std::filesystem::path snapshots = std::filesystem::path(root) / "snapshots";
    if (!std::filesystem::is_directory(snapshots)) return false;
    const std::string prefix = std::to_string(height) + ".incomplete.";
    for (const auto& entry : std::filesystem::directory_iterator(snapshots)) {
      if (entry.path().filename().string().rfind(prefix, 0) == 0) return true;
    }
    return false;
  };

  // Drive one Commit exactly as the Comet listener does: advance State, then call
  // persistState(), which owns the automatic snapshot cadence.
  const auto commit = [](Blockchain& blockchain, uint64_t height, uint64_t timestamp) {
    stmProcessEmptyBlock(blockchain.state(), height, timestamp);
    uint64_t retainHeight = 0;
    blockchain.persistState(retainHeight);
    REQUIRE(retainHeight == 0);
  };

  SECTION("stateDumpTrigger zero disables automatic snapshot generation") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCadenceZero");
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", -1, -1, 0, 1, {}, 0, 0, "100ms"
    );
    Blockchain blockchain(options, path);
    blockchain.currentCometBFTHeight(0, json());
    stmInitChain(blockchain, options, 1, 1000);
    for (uint64_t h = 2; h <= 7; ++h) {
      commit(blockchain, h, 1000 + h);
    }
    CHECK(generationCount(path) == 0);
    for (uint64_t h = 2; h <= 7; ++h) {
      CHECK_FALSE(hasGeneration(path, h));
    }
  }

  SECTION("live commits publish every N while replay commits never do") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCadenceLiveReplay");
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", -1, -1, 0, 1, {}, 0, 3, "100ms"
    );
    {
      Blockchain blockchain(options, path);
      // The pinned custom Comet reports the block-store tip before replay starts.
      blockchain.currentCometBFTHeight(10, json());
      stmInitChain(blockchain, options, 5, 1000);
      for (uint64_t h = 6; h <= 10; ++h) { // replay/catch-up
        commit(blockchain, h, 1000 + h);
      }
      CHECK(generationCount(path) == 0);
      for (uint64_t h = 11; h <= 13; ++h) { // live
        commit(blockchain, h, 1000 + h);
      }
      CHECK(hasGeneration(path, 13));
      CHECK_FALSE(hasGeneration(path, 11));
      CHECK_FALSE(hasGeneration(path, 12));
      CHECK(generationCount(path) == 1);
      REQUIRE(hasGeneration(path, 13));
      blockchain.state().loadSnapshot(path + "/snapshots/13", false);
      CHECK(blockchain.state().getHeight() == 13);
    }

    // Restart: a fresh process restores the certified generation into its own
    // database root and learns the pinned custom Comet block-store tip (13)
    // before serving new blocks.
    const std::string restartPath = SDKTestSuite::createTestDumpPath("snapshotCadenceRestart");
    const Options restartOptions = SDKTestSuite::getOptionsForTest(
      restartPath, false, "", -1, -1, 0, 1, {}, 0, 3, "100ms"
    );
    Blockchain restarted(restartOptions, restartPath);
    restarted.currentCometBFTHeight(13, json());
    restarted.state().loadSnapshot(path + "/snapshots/13", false);
    CHECK(restarted.state().getHeight() == 13);
    CHECK(generationCount(restartPath) == 0);
    for (uint64_t h = 14; h <= 16; ++h) { // later-height live progress
      commit(restarted, h, 1000 + h);
    }
    CHECK(hasGeneration(restartPath, 16));
    CHECK_FALSE(hasGeneration(restartPath, 14));
    CHECK_FALSE(hasGeneration(restartPath, 15));
    CHECK(generationCount(restartPath) == 1);
    // The generation published before the restart is still intact and unique.
    CHECK(hasGeneration(path, 13));
    CHECK(generationCount(path) == 1);
  }

  SECTION("replayed cadence never disturbs an incomplete same-height generation") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCadenceReplayEvidence");
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", -1, -1, 0, 1, {}, 0, 3, "100ms"
    );
    Blockchain blockchain(options, path);
    blockchain.currentCometBFTHeight(10, json());
    stmInitChain(blockchain, options, 5, 1000);
    const std::string incomplete = path + "/snapshots/8";
    (void)std::filesystem::create_directories(incomplete);
    {
      DB partial(incomplete);
      DBBatch data;
      data.push_back(Bytes(20, 0x11), Bytes(1, 0x01), DBPrefix::nativeAccounts);
      partial.putBatch(data);
      partial.flush(true);
    }
    for (uint64_t h = 6; h <= 10; ++h) { // replay/catch-up includes height 8
      commit(blockchain, h, 1000 + h);
    }
    CHECK(std::filesystem::is_directory(incomplete));
    CHECK_FALSE(hasIncompleteEvidence(path, 8));
    CHECK_FALSE(hasGeneration(path, 9));
    CHECK_FALSE(hasGeneration(path, 10));
    for (uint64_t h = 11; h <= 13; ++h) { // live
      commit(blockchain, h, 1000 + h);
    }
    CHECK(hasGeneration(path, 13));
    CHECK_FALSE(hasGeneration(path, 11));
    CHECK(std::filesystem::is_directory(incomplete));
    CHECK_FALSE(hasIncompleteEvidence(path, 8));
  }

  SECTION("a second trigger value keeps the same live-only cadence") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCadenceSecondTrigger");
    const Options options = SDKTestSuite::getOptionsForTest(
      path, false, "", -1, -1, 0, 1, {}, 0, 2, "100ms"
    );
    Blockchain blockchain(options, path);
    blockchain.currentCometBFTHeight(4, json());
    stmInitChain(blockchain, options, 2, 1000);
    for (uint64_t h = 3; h <= 4; ++h) { // replay/catch-up
      commit(blockchain, h, 1000 + h);
    }
    CHECK(generationCount(path) == 0);
    for (uint64_t h = 5; h <= 8; ++h) { // live: snapshots at 6 and 8
      commit(blockchain, h, 1000 + h);
    }
    CHECK(hasGeneration(path, 6));
    CHECK(hasGeneration(path, 8));
    CHECK_FALSE(hasGeneration(path, 5));
    CHECK_FALSE(hasGeneration(path, 7));
    CHECK(generationCount(path) == 2);
  }
}

TEST_CASE("Snapshot loader binds provenance to the certified generation [snapshot-publication-loader-provenance]",
          "[integration][core][snapshot-publication-loader-provenance]") {
  SECTION("a numeric directory name must match the embedded snapshot height") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotDirectoryHeight");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 51, 510);
    const std::string saved = path + "/51";
    state.saveSnapshot(saved);
    state.loadSnapshot(saved, false);
    CHECK(state.getHeight() == 51);

    const std::string mismatched = path + "/52";
    std::filesystem::rename(saved, mismatched);
    REQUIRE_THROWS_AS(state.loadSnapshot(mismatched, false), DynamicException);
  }

  SECTION("a nonmatching activation value is refused") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotActivationProvenance");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 53, 530);
    const std::string saved = path + "/activation-53";
    state.saveSnapshot(saved);
    {
      DB tampered(saved);
      DBBatch bad;
      bad.push_back(
        StrConv::stringToBytes("activation_"), StrConv::stringToBytes("bogus-activation"),
        DBPrefix::snapshotMetadata
      );
      tampered.putBatch(bad);
      tampered.flush(true);
    }
    bool refused = false;
    try {
      state.loadSnapshot(saved, false);
    } catch (const DynamicException& e) {
      refused = true;
      CHECK(std::string(e.what()).find("activation") != std::string::npos);
    }
    CHECK(refused);
  }
}

TEST_CASE("Snapshot crash cutpoints never certify a partial generation [snapshot-publication-crash-cutpoints]",
          "[integration][core][snapshot-publication-crash-cutpoints]") {
  SECTION("data rows without a terminal marker are refused") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCutpointData");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 61, 610);
    const std::string cut = path + "/cut-61";
    {
      DB db(cut);
      DBBatch data;
      data.push_back(Bytes(20, 0x22), Bytes(1, 0x01), DBPrefix::nativeAccounts);
      db.putBatch(data);
      db.flush(true);
    }
    REQUIRE_THROWS_AS(state.loadSnapshot(cut, false), DynamicException);
  }

  SECTION("metadata without a terminal marker is refused") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCutpointMeta");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 62, 620);
    const std::string cut = path + "/cut-62";
    state.saveSnapshot(cut);
    {
      DB db(cut);
      db.del(std::string("__END__"), DBPrefix::snapshotMetadata);
      db.flush(true);
    }
    REQUIRE_THROWS_AS(state.loadSnapshot(cut, false), DynamicException);
  }

  SECTION("a declared row total larger than the stored rows is refused") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotCutpointRows");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 63, 630);
    const std::string cut = path + "/cut-63";
    state.saveSnapshot(cut);
    uint64_t declaredRows = 0;
    {
      DB db(cut);
      REQUIRE(db.has(std::string("rows_"), DBPrefix::snapshotMetadata));
      declaredRows = UintConv::bytesToUint64(db.get(std::string("rows_"), DBPrefix::snapshotMetadata));
    }
    {
      DB db(cut);
      DBBatch bad;
      bad.push_back(
        StrConv::stringToBytes("rows_"), UintConv::uint64ToBytes(declaredRows + 1),
        DBPrefix::snapshotMetadata
      );
      db.putBatch(bad);
      db.flush(true);
    }
    REQUIRE_THROWS_AS(state.loadSnapshot(cut, false), DynamicException);
  }
}

namespace {
  constexpr const char* snapshotExitRoot = "BDK_TEST_A3_SNAPSHOT_EXIT_ROOT";
  constexpr int snapshotPreflightExit = 71;

  bool exitDuringSnapshotPreflight(const Bytes& key, const Bytes& value) {
    if (bdkSnapshotTerminalFault(key, value)) ::_exit(snapshotPreflightExit);
    return false;
  }
}

TEST_CASE("Snapshot publication crash worker", "[.snapshot-publication-crash-worker]") {
  const char* path = std::getenv(snapshotExitRoot);
  REQUIRE(path != nullptr);
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain chain(options, path);
  chain.state().loadSnapshot(std::string(path) + "/snapshots/71", false);
  stmProcessEmptyBlock(chain.state(), 72, 720);
  State::setSnapshotWriteFaultPredicateForTest(&exitDuringSnapshotPreflight);
  chain.saveSnapshot();
  FAIL("The snapshot preflight was not reached");
}

TEST_CASE("Snapshot publication retries after abrupt staging exit",
          "[integration][core][snapshot-publication-crash-retry]") {
  using namespace std::chrono_literals;
  const std::string path = std::filesystem::absolute(
    SDKTestSuite::createTestDumpPath("snapshotPublicationAbruptExit")).string();
  const Options options = SDKTestSuite::getOptionsForTest(path);
  const std::string previous = path + "/snapshots/71";
  const std::string next = path + "/snapshots/72";
  const auto digest = [](const std::string& generation) {
    const DB db(generation, DB::OpenMode::ReadOnly);
    return db.get(std::string("digest_"), DBPrefix::snapshotMetadata);
  };
  {
    Blockchain chain(options, path);
    stmInitChain(chain, options, 71, 710);
    REQUIRE(chain.saveSnapshot() == 71);
  }
  const Bytes previousDigest = digest(previous);
  REQUIRE_FALSE(previousDigest.empty());

  std::string executable = "/proc/self/exe";
  std::string filter = "[.snapshot-publication-crash-worker]";
  char* args[] = {executable.data(), filter.data(), nullptr};
  const std::string envPrefix = std::string(snapshotExitRoot) + "=";
  std::string rootEntry = envPrefix + path;
  std::vector<char*> childEnv;
  for (char** variable = ::environ; *variable; ++variable) {
    if (!std::string_view(*variable).starts_with(envPrefix)) childEnv.push_back(*variable);
  }
  childEnv.push_back(rootEntry.data());
  childEnv.push_back(nullptr);

  pid_t child = 0;
  REQUIRE(::posix_spawn(&child, executable.c_str(), nullptr, nullptr, args, childEnv.data()) == 0);
  int status = 0;
  pid_t observed = 0;
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (std::chrono::steady_clock::now() < deadline) {
    observed = ::waitpid(child, &status, WNOHANG);
    if (observed == child || (observed < 0 && errno != EINTR)) break;
    std::this_thread::sleep_for(10ms);
  }
  if (observed != child) {
    if (observed >= 0 || errno != ECHILD) ::kill(child, SIGKILL);
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    FAIL("Snapshot crash worker did not reach the preflight exit within the deadline");
  }
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == snapshotPreflightExit);
  REQUIRE_FALSE(std::filesystem::exists(next));
  CHECK(digest(previous) == previousDigest);

  const auto staging = std::filesystem::path(path) / "snapshots";
  const auto orphanExists = std::ranges::any_of(
    std::filesystem::directory_iterator(staging), [](const auto& entry) {
      return entry.is_directory() && entry.path().filename().string().starts_with(".72.staging.");
    });
  REQUIRE(orphanExists);

  Blockchain retry(options, path);
  retry.state().loadSnapshot(previous, false);
  REQUIRE(retry.state().getHeight() == 71);
  stmProcessEmptyBlock(retry.state(), 72, 720);
  REQUIRE(retry.saveSnapshot() == 72);
  retry.state().loadSnapshot(next, false);
  CHECK(retry.state().getHeight() == 72);
  CHECK(digest(previous) == previousDigest);

  const auto cleanPath = SDKTestSuite::createTestDumpPath("snapshotPublicationAbruptExitControl");
  Blockchain clean(SDKTestSuite::getOptionsForTest(cleanPath), cleanPath);
  clean.state().loadSnapshot(previous, false);
  stmProcessEmptyBlock(clean.state(), 72, 720);
  REQUIRE(clean.saveSnapshot() == 72);
  CHECK(digest(next) == digest(cleanPath + "/snapshots/72"));
}

namespace {
  constexpr const char* snapshotMilestoneRoot = "BDK_TEST_F_SNAPSHOT_ROOT";
  constexpr const char* snapshotMilestoneCut = "BDK_TEST_F_SNAPSHOT_CUT";
  constexpr const char* snapshotMilestoneMarker = "BDK_TEST_F_SNAPSHOT_MARKER";
  constexpr int snapshotMilestoneExit = 74;

  void exitAtSnapshotMilestone(const char* milestone) {
    const char* selected = std::getenv(snapshotMilestoneCut);
    if (selected == nullptr || std::string_view(selected) != milestone) return;
    const char* marker = std::getenv(snapshotMilestoneMarker);
    if (marker == nullptr) ::_exit(75);
    const int fd = ::open(marker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) ::_exit(76);
    const size_t length = std::char_traits<char>::length(milestone);
    if (::write(fd, milestone, length) != static_cast<ssize_t>(length)
        || ::fsync(fd) != 0 || ::close(fd) != 0) ::_exit(77);
    ::_exit(snapshotMilestoneExit);
  }
}

TEST_CASE("Snapshot late publication crash worker", "[.snapshot-publication-late-worker]") {
  const char* root = std::getenv(snapshotMilestoneRoot);
  REQUIRE(root != nullptr);
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  chain.state().loadSnapshot(std::string(root) + "/snapshots/71", false);
  stmProcessEmptyBlock(chain.state(), 72, 720);
  State::setSnapshotPublicationMilestoneHookForTest(&exitAtSnapshotMilestone);
  chain.saveSnapshot();
  FAIL("The requested late snapshot milestone was not reached");
}

TEST_CASE("Abrupt write, terminal, flush, close and publication cuts preserve snapshot replay [snapshot-publication-late-cuts]",
          "[integration][core][snapshot-publication-late-cuts]") {
  using namespace std::chrono_literals;
  for (const char* cut : {"postwrite", "postterminal", "postflush", "postclose", "postrename", "postfsync"}) {
    DYNAMIC_SECTION(cut) {
      const std::string path = std::filesystem::absolute(
        SDKTestSuite::createTestDumpPath(std::string("snapshotLateCut-") + cut)).string();
      const Options options = SDKTestSuite::getOptionsForTest(path);
      const std::string previous = path + "/snapshots/71";
      const std::string next = path + "/snapshots/72";
      const std::string marker = path + "/late-cut-marker";
      const Address persistedAccount = bytes::hex("0x4545454545454545454545454545454545454501");
      const uint256_t persistedBalance(123'456'789);
      const auto metadata = [](const std::string& generation, const char* key) {
        const DB db(generation, DB::OpenMode::ReadOnly);
        return db.get(std::string(key), DBPrefix::snapshotMetadata);
      };
      const auto logicalRows = [](const std::string& generation) {
        const DB db(generation, DB::OpenMode::ReadOnly);
        std::map<Bytes, Bytes> rows;
        for (const DBEntry& row : db.getBatch(Bytes{})) rows.emplace(row.key, row.value);
        return rows;
      };
      {
        Blockchain chain(options, path);
        stmInitChain(chain, options, 71, 710);
        chain.state().setBalance(persistedAccount, persistedBalance);
        REQUIRE(chain.saveSnapshot() == 71);
      }
      const Bytes oldDigest = metadata(previous, "digest_");
      const Bytes oldRows = metadata(previous, "rows_");
      const auto oldLogicalRows = logicalRows(previous);
      REQUIRE_FALSE(oldDigest.empty());
      REQUIRE_FALSE(oldLogicalRows.empty());

      std::string executable = "/proc/self/exe";
      std::string filter = "[.snapshot-publication-late-worker]";
      char* args[] = {executable.data(), filter.data(), nullptr};
      std::string rootEntry = std::string(snapshotMilestoneRoot) + "=" + path;
      std::string cutEntry = std::string(snapshotMilestoneCut) + "=" + cut;
      std::string markerEntry = std::string(snapshotMilestoneMarker) + "=" + marker;
      std::vector<char*> childEnv;
      for (char** variable = ::environ; *variable; ++variable) {
        const std::string_view entry(*variable);
        if (entry.starts_with(std::string(snapshotMilestoneRoot) + "=")
            || entry.starts_with(std::string(snapshotMilestoneCut) + "=")
            || entry.starts_with(std::string(snapshotMilestoneMarker) + "=")) continue;
        childEnv.push_back(*variable);
      }
      childEnv.push_back(rootEntry.data());
      childEnv.push_back(cutEntry.data());
      childEnv.push_back(markerEntry.data());
      childEnv.push_back(nullptr);

      pid_t child = 0;
      REQUIRE(::posix_spawn(&child, executable.c_str(), nullptr, nullptr, args, childEnv.data()) == 0);
      int status = 0;
      pid_t observed = 0;
      const auto deadline = std::chrono::steady_clock::now() + 20s;
      while (std::chrono::steady_clock::now() < deadline) {
        observed = ::waitpid(child, &status, WNOHANG);
        if (observed == child || (observed < 0 && errno != EINTR)) break;
        std::this_thread::sleep_for(10ms);
      }
      if (observed != child) {
        if (observed >= 0 || errno != ECHILD) ::kill(child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        FAIL("Snapshot worker did not reach the selected late cut within the deadline");
      }
      REQUIRE(WIFEXITED(status));
      REQUIRE(WEXITSTATUS(status) == snapshotMilestoneExit);
      {
        std::ifstream reached(marker);
        REQUIRE(reached.good());
        std::string actual;
        reached >> actual;
        REQUIRE(actual == cut);
      }
      CHECK(metadata(previous, "digest_") == oldDigest);
      CHECK(metadata(previous, "rows_") == oldRows);
      CHECK(logicalRows(previous) == oldLogicalRows);

      const bool published = std::string_view(cut) == "postrename"
          || std::string_view(cut) == "postfsync";
      REQUIRE(std::filesystem::exists(next) == published);
      if (!published) {
        const std::filesystem::path stagingRoot = std::filesystem::path(path) / "snapshots";
        bool staged = false;
        for (const auto& entry : std::filesystem::directory_iterator(stagingRoot)) {
          if (!entry.is_directory()
              || !entry.path().filename().string().starts_with(".72.staging.")) continue;
          staged = true;
          if (std::string_view(cut) == "postwrite") {
            {
              const DB partial(entry.path(), DB::OpenMode::ReadOnly);
              CHECK_FALSE(partial.has(std::string("__END__"), DBPrefix::snapshotMetadata));
            }
            Blockchain probe(options, path);
            bool rejectedMissingTerminal = false;
            try {
              probe.state().loadSnapshot(entry.path().string(), false);
            } catch (const DynamicException& e) {
              rejectedMissingTerminal = std::string_view(e.what()).find("missing __END__")
                  != std::string_view::npos;
            }
            CHECK(rejectedMissingTerminal);
            CHECK(probe.state().getHeight() == 0);
          }
        }
        REQUIRE(staged);
      }

      Blockchain retry(options, path);
      retry.state().loadSnapshot(previous, false);
      REQUIRE(retry.state().getHeight() == 71);
      CHECK(retry.state().getNativeBalance(persistedAccount) == persistedBalance);
      stmProcessEmptyBlock(retry.state(), 72, 720);
      REQUIRE(retry.saveSnapshot() == 72);
      retry.state().loadSnapshot(next, false);
      CHECK(retry.state().getHeight() == 72);
      CHECK(retry.state().getTimeMicros() == 720);
      CHECK(retry.state().getNativeBalance(persistedAccount) == persistedBalance);
      CHECK(metadata(previous, "digest_") == oldDigest);
      CHECK(logicalRows(previous) == oldLogicalRows);

      const std::string cleanPath = SDKTestSuite::createTestDumpPath(
        std::string("snapshotLateCutControl-") + cut);
      Blockchain clean(SDKTestSuite::getOptionsForTest(cleanPath), cleanPath);
      clean.state().loadSnapshot(previous, false);
      stmProcessEmptyBlock(clean.state(), 72, 720);
      REQUIRE(clean.saveSnapshot() == 72);
      const std::string cleanNext = cleanPath + "/snapshots/72";
      clean.state().loadSnapshot(cleanNext, false);
      CHECK(clean.state().getNativeBalance(persistedAccount) == persistedBalance);
      CHECK(metadata(next, "digest_") == metadata(cleanNext, "digest_"));
      CHECK(metadata(next, "rows_") == metadata(cleanNext, "rows_"));
      CHECK(logicalRows(next) == logicalRows(cleanNext));
    }
  }
}

TEST_CASE("Checked publication certifies the complete ERC721 operator row set [snapshot-publication-operator-set]",
          "[integration][core][snapshot-publication-operator-set]") {
  SECTION("published counts and digest cover exactly the stored certified rows") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotOperatorCertifiedSet");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 21, 21);

    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000f1");
    const Address owner = bytes::hex("0x0202020202020202020202020202020202020202");
    const Address operatorAddress = bytes::hex("0x0303030303030303030303030303030303030303");
    Bytes operatorKey;
    Utils::appendBytes(operatorKey, owner.asBytes());
    Utils::appendBytes(operatorKey, operatorAddress.asBytes());
    const Bytes operatorValue(1, 0x01);

    const std::string seedPath = path + "/erc721-operator-seed";
    bdkSeedErc721OperatorSnapshot(seedPath, contractAddress, owner, operatorKey, operatorValue);
    state.loadSnapshot(seedPath, true, 0, 0);
    REQUIRE(state.getHeight() == 21);

    const std::string snapshotPath = path + "/erc721-operator-certified-set";
    state.saveSnapshot(snapshotPath);

    {
      DB published(snapshotPath);
      REQUIRE(published.has(std::string("rows_"), DBPrefix::snapshotMetadata));
      REQUIRE(published.has(std::string("digest_"), DBPrefix::snapshotMetadata));
      const uint64_t declaredRows = UintConv::bytesToUint64(
        published.get(std::string("rows_"), DBPrefix::snapshotMetadata)
      );
      const std::string historyKey = "blockHashHistory_v1_";
      const std::string contextKey = "blockExecutionContext_v1_";
      Bytes historyPrefix = DBPrefix::snapshotMetadata;
      Utils::appendBytes(historyPrefix, StrConv::stringToBytes(historyKey));
      Bytes contextPrefix = DBPrefix::snapshotMetadata;
      Utils::appendBytes(contextPrefix, StrConv::stringToBytes(contextKey));

      REQUIRE(published.has(historyKey, DBPrefix::snapshotMetadata));
      REQUIRE(published.has(contextKey, DBPrefix::snapshotMetadata));
      const Bytes expectedHistory = Utils::makeBytes(UintConv::uint64ToBytes(21));
      Bytes expectedContext = expectedHistory;
      Utils::appendBytes(expectedContext, UintConv::uint64ToBytes(21'000'000));
      expectedContext.resize(16 + ADDRESS_SIZE + HASH_SIZE, 0);
      CHECK(published.get(historyKey, DBPrefix::snapshotMetadata) == expectedHistory);
      CHECK(published.get(contextKey, DBPrefix::snapshotMetadata) == expectedContext);
      CHECK_FALSE(published.has(std::string("nativeRegistryGenesis_v1_"), DBPrefix::snapshotMetadata));

      std::map<Bytes, Bytes> certifiedRows;
      for (const Bytes& prefix : {
             DBPrefix::validatorSets, DBPrefix::nativeAccounts, DBPrefix::evmContracts,
             DBPrefix::vmStorage, DBPrefix::contractManager, DBPrefix::contracts,
             historyPrefix, contextPrefix}) {
        const std::string countKey = "count." + Hex::fromBytes(prefix).get();
        CAPTURE(countKey);
        REQUIRE(published.has(countKey, DBPrefix::snapshotMetadata));
        const auto rows = published.getBatch(prefix);
        CHECK(UintConv::bytesToUint64(published.get(countKey, DBPrefix::snapshotMetadata)) == rows.size());
        if (prefix == DBPrefix::contracts) CHECK(rows.size() >= 2);
        if (prefix == historyPrefix || prefix == contextPrefix) CHECK(rows.size() == 1);
        for (const DBEntry& entry : rows) {
          Bytes fullKey = prefix;
          Utils::appendBytes(fullKey, entry.key);
          REQUIRE(certifiedRows.emplace(std::move(fullKey), entry.value).second);
        }
      }
      CHECK(declaredRows == certifiedRows.size());

      // The v2 digest folds each sorted full key and value with a boundary
      // marker, then stores the two accumulators in little-endian order.
      uint64_t first = 1469598103934665603ULL;
      uint64_t second = 1099511628211ULL;
      const auto digestField = [&](const Bytes& bytes) {
        for (uint8_t byte : bytes) {
          first = 1099511628211ULL * (first ^ byte);
          second = 1099511628211ULL * (second + byte + 0x9eU);
          second ^= second >> 29;
        }
        first ^= 0xffU;
        second += 0x9e3779b97f4a7c15ULL;
      };
      for (const auto& [key, value] : certifiedRows) {
        digestField(key);
        digestField(value);
      }
      Bytes expectedDigest;
      for (uint64_t accumulator : {first, second}) {
        for (unsigned shift = 0; shift < 64; shift += 8) {
          expectedDigest.push_back(static_cast<uint8_t>(accumulator >> shift));
        }
      }
      CHECK(published.get(std::string("digest_"), DBPrefix::snapshotMetadata) == expectedDigest);

      Bytes approvalPrefix = DBPrefix::contracts;
      Utils::appendBytes(approvalPrefix, contractAddress.asBytes());
      Utils::appendBytes(approvalPrefix, StrConv::stringToBytes("operatorAddressApprovals_"));
      const auto approvals = published.getBatch(approvalPrefix);
      REQUIRE(approvals.size() == 1);
      CHECK(approvals.front().key == operatorKey);
      CHECK(approvals.front().value == operatorValue);
    }

    // The seed generation is a genesis generation (it deliberately carries no
    // SystemContract row), so its certified descendant must be reloaded through
    // the genesis path; a non-genesis load would require the SystemContract row
    // this fixture omits. Genesis loads intentionally skip the publication
    // provenance/count/digest gate, so the logical counts and digest above are
    // asserted directly against the published generation instead; the
    // non-genesis count/collision gate is exercised by the collided-contract
    // section and by the checked-publication tag.
    state.loadSnapshot(snapshotPath, true);
    CHECK(state.getHeight() == 21);
  }

  SECTION("an operator write fault prevents the generation from being published") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotOperatorFaultPublish");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 22, 22);

    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000f1");
    const Address owner = bytes::hex("0x0202020202020202020202020202020202020202");
    const Address operatorAddress = bytes::hex("0x0303030303030303030303030303030303030303");
    Bytes operatorKey;
    Utils::appendBytes(operatorKey, owner.asBytes());
    Utils::appendBytes(operatorKey, operatorAddress.asBytes());
    const Bytes operatorValue(1, 0x01);
    const std::string seedPath = path + "/erc721-operator-seed";
    bdkSeedErc721OperatorSnapshot(seedPath, contractAddress, owner, operatorKey, operatorValue);
    state.loadSnapshot(seedPath, true, 0, 0);

    const std::string failedPath = path + "/erc721-operator-unpublished";
    bdkRunSnapshotContractsWriteFault(state, failedPath);
    CHECK_FALSE(std::filesystem::exists(failedPath));
  }
}

TEST_CASE("Rejected snapshot candidates leave the live State untouched [snapshot-txload-atomic]",
          "[snapshot-txload-atomic]") {
  SECTION("a truncated validator schedule cannot wipe live accounts or the metadata pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadRejected");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 9, 999);
    stmProcessEmptyBlock(state, 10, 1'000'000'000ULL);
    const Address marker = bytes::hex("0x42000000000000000000000000000000000000cc");
    state.setBalance(marker, uint256_t(777));
    REQUIRE(state.getHeight() == 10);
    REQUIRE(state.getTimeMicros() == 1'000'000'000ULL);
    REQUIRE(ContractGlobals::getBlockHeight() == 10);
    REQUIRE(ContractGlobals::getBlockTimestamp() == 1'000'000'000ULL);

    const std::string snapshotPath = path + "/truncated-validator-set";
    {
      DB db(snapshotPath);
      stlWriteMetadata(db, false, 0, 0);
      // 40 bytes is not a whole number of 41-byte serialized validators.
      stlWriteValidatorSet(db, Bytes(40, 0x7f));
    }
    REQUIRE_THROWS_AS(
      state.loadSnapshot(snapshotPath, true, 3, 3'000'000ULL), DynamicException
    );

    CHECK(state.getNativeBalance(marker) == uint256_t(777));
    CHECK(state.getHeight() == 10);
    CHECK(state.getTimeMicros() == 1'000'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 10);
    CHECK(ContractGlobals::getBlockTimestamp() == 1'000'000'000ULL);
  }

  SECTION("successful loads replace evmContracts_ and restore the block globals") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadReplace");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 1, 1);

    const Bytes codeA{0x60, 0x00, 0x00};
    const Bytes codeB{0x60, 0x01, 0x00};
    const Bytes codeHashA = Utils::makeBytes(Utils::sha3(codeA));
    const Bytes codeHashB = Utils::makeBytes(Utils::sha3(codeB));
    const std::string snapshotA = path + "/candidate-a";
    const std::string snapshotB = path + "/candidate-b";
    stlWriteGenesisSnapshot(snapshotA, codeHashA, codeA, 5, 5'000'000ULL);
    stlWriteGenesisSnapshot(snapshotB, codeHashB, codeB, 7, 7'000'000ULL);

    state.loadSnapshot(snapshotA, true, 0, 0);
    REQUIRE(state.getHeight() == 5);
    REQUIRE(state.getTimeMicros() == 5'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 5);
    CHECK(ContractGlobals::getBlockTimestamp() == 5'000'000ULL);

    state.loadSnapshot(snapshotB, true, 0, 0);
    CHECK(state.getHeight() == 7);
    CHECK(state.getTimeMicros() == 7'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 7);
    CHECK(ContractGlobals::getBlockTimestamp() == 7'000'000ULL);

    const std::string resavedPath = path + "/resaved-after-b";
    state.saveSnapshot(resavedPath);
    std::vector<Bytes> resavedHashes;
    {
      DB resaved(resavedPath);
      for (const DBEntry& entry : resaved.getBatch(DBPrefix::evmContracts)) {
        resavedHashes.push_back(entry.key);
      }
    }
    REQUIRE(resavedHashes.size() == 1);
    CHECK(resavedHashes[0] == codeHashB);
    CHECK(resavedHashes[0] != codeHashA);
  }

  SECTION("a malformed ERC721 operator row cannot wipe live accounts or the metadata pair") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadErc721Operator");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 6, 666);
    stmProcessEmptyBlock(state, 7, 2'000'000'000ULL);
    const Address marker = bytes::hex("0x42000000000000000000000000000000000000dd");
    state.setBalance(marker, uint256_t(888));
    REQUIRE(state.getHeight() == 7);
    REQUIRE(state.getTimeMicros() == 2'000'000'000ULL);
    REQUIRE(ContractGlobals::getBlockHeight() == 7);
    REQUIRE(ContractGlobals::getBlockTimestamp() == 2'000'000'000ULL);

    // Candidate snapshot with a real ERC721Test contract row whose persisted
    // operatorAddressApprovals_ key is truncated inside the owner||operator
    // payload (39 bytes instead of 40). The ERC721 loader decodes the operator
    // half with Address(view.subspan(20)), so the fixed-width Address ctor
    // rejects the row while the candidate is still being staged.
    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000ee");
    const std::string snapshotPath = path + "/malformed-erc721-operator";
    {
      DB db(snapshotPath);
      stlWriteMetadata(db, true, 6, 666'000'000ULL);
      stlWriteValidatorSet(db, stmSerializedValidatorSet(10));

      DBBatch managerRows;
      managerRows.push_back(
        Bytes(contractAddress.asBytes()), StrConv::stringToBytes("ERC721Test"),
        DBPrefix::contractManager
      );
      db.putBatch(managerRows);

      Bytes contractPrefix = DBPrefix::contracts;
      Utils::appendBytes(contractPrefix, contractAddress.asBytes());
      DBBatch contractRows;
      contractRows.push_back(
        StrConv::stringToBytes("contractName_"), StrConv::stringToBytes("ERC721Test"),
        contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("contractCreator_"), Bytes(20, 0x01), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("contractChainId_"), UintConv::uint64ToBytes(1), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("name_"), StrConv::stringToBytes("TestNFT"), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("symbol_"), StrConv::stringToBytes("TNFT"), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("tokenIdCounter_"), UintConv::uint64ToBytes(0), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("maxTokens_"), UintConv::uint64ToBytes(10), contractPrefix
      );
      contractRows.push_back(
        StrConv::stringToBytes("totalSupply_"), UintConv::uint64ToBytes(0), contractPrefix
      );
      db.putBatch(contractRows);

      Bytes operatorPrefix = contractPrefix;
      Utils::appendBytes(operatorPrefix, StrConv::stringToBytes("operatorAddressApprovals_"));
      Bytes malformedOperatorKey;
      Utils::appendBytes(malformedOperatorKey, Bytes(20, 0x02)); // owner (full width)
      Utils::appendBytes(malformedOperatorKey, Bytes(19, 0x03)); // operator (truncated)
      DBBatch operatorRows;
      operatorRows.push_back(malformedOperatorKey, Bytes(1, 0x01), operatorPrefix);
      db.putBatch(operatorRows);
    }
    REQUIRE_THROWS_AS(state.loadSnapshot(snapshotPath, true, 0, 0), DynamicException);

    CHECK(state.getNativeBalance(marker) == uint256_t(888));
    CHECK(state.getHeight() == 7);
    CHECK(state.getTimeMicros() == 2'000'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 7);
    CHECK(ContractGlobals::getBlockTimestamp() == 2'000'000'000ULL);

    // Product-level residue check: persist the surviving live state and prove
    // that neither the malformed candidate's contract row nor any operator
    // approval row reached the published ContractManager container. A fixed
    // loader decodes the ERC721 row inside the candidate and never publishes
    // it; a loader that mutated live State first would leak the row here.
    const std::string resavedPath = path + "/malformed-erc721-resaved";
    state.saveSnapshot(resavedPath);
    bool rejectedContractPresent = false;
    {
      DB resaved(resavedPath);
      for (const DBEntry& entry : resaved.getBatch(DBPrefix::contractManager)) {
        if (entry.key == contractAddress.asBytes()) rejectedContractPresent = true;
      }
    }
    CHECK_FALSE(rejectedContractPresent);
  }

  SECTION("a rejected candidate does not discard a previously loaded candidate") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadCrossCandidate");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 1, 1);

    const Bytes acceptedCode{0x60, 0x04, 0x00};
    const Bytes acceptedHash = Utils::makeBytes(Utils::sha3(acceptedCode));
    const std::string acceptedPath = path + "/accepted-candidate";
    stlWriteGenesisSnapshot(acceptedPath, acceptedHash, acceptedCode, 5, 5'000'000ULL);
    state.loadSnapshot(acceptedPath, true, 0, 0);
    REQUIRE(state.getHeight() == 5);
    REQUIRE(state.getTimeMicros() == 5'000'000ULL);

    const Address marker = bytes::hex("0x42000000000000000000000000000000000000ef");
    state.setBalance(marker, uint256_t(999));

    // The next candidate fails while decoding its validator schedule. Its EVM
    // code row must never reach the containers that the accepted candidate
    // already published.
    const std::string rejectedPath = path + "/rejected-after-accepted";
    {
      DB db(rejectedPath);
      stlWriteMetadata(db, false, 0, 0);
      stlWriteValidatorSet(db, Bytes(40, 0x7f));
    }
    REQUIRE_THROWS_AS(
      state.loadSnapshot(rejectedPath, true, 9, 9'000'000ULL), DynamicException
    );

    CHECK(state.getNativeBalance(marker) == uint256_t(999));
    CHECK(state.getHeight() == 5);
    CHECK(state.getTimeMicros() == 5'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 5);
    CHECK(ContractGlobals::getBlockTimestamp() == 5'000'000ULL);

    // Cross-candidate isolation, observed through the persisted product: the
    // resaved snapshot must contain exactly the accepted candidate's code.
    const std::string resavedPath = path + "/resaved-after-rejection";
    state.saveSnapshot(resavedPath);
    std::vector<Bytes> resavedHashes;
    {
      DB resaved(resavedPath);
      for (const DBEntry& entry : resaved.getBatch(DBPrefix::evmContracts)) {
        resavedHashes.push_back(entry.key);
      }
    }
    REQUIRE(resavedHashes.size() == 1);
    CHECK(resavedHashes[0] == acceptedHash);
  }

  SECTION("a legacy genesis snapshot restores the caller pair and replays identically") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadGenesisReplay");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 1, 1);

    const Bytes code{0x60, 0x05, 0x00};
    const Bytes codeHash = Utils::makeBytes(Utils::sha3(code));
    const std::string genesisPath = path + "/legacy-genesis";
    {
      DB db(genesisPath);
      // Legacy genesis snapshots may omit height_/timeMicros_ entirely.
      stlWriteMetadata(db, false, 0, 0);
      stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
      stlWriteEvmCode(db, codeHash, code);
    }
    state.loadSnapshot(genesisPath, true, 3, 3'000'000ULL);
    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 3);
    CHECK(ContractGlobals::getBlockTimestamp() == 3'000'000ULL);

    // An uninterrupted save followed by a replay of the saved snapshot must
    // reproduce the same selection identity (height/time/block globals).
    const std::string resavedPath = path + "/legacy-genesis-resaved";
    state.saveSnapshot(resavedPath);
    state.loadSnapshot(resavedPath, true, 0, 0);
    CHECK(state.getHeight() == 3);
    CHECK(state.getTimeMicros() == 3'000'000ULL);
    CHECK(ContractGlobals::getBlockHeight() == 3);
    CHECK(ContractGlobals::getBlockTimestamp() == 3'000'000ULL);
  }

  SECTION("every malformed ERC721 operator key/value width is rejected without residue") {
    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000ff");
    auto checkRejected = [&](const std::string& name, const Bytes& key, const Bytes& value) {
      const std::string path = SDKTestSuite::createTestDumpPath(name);
      const Options options = SDKTestSuite::getOptionsForTest(path);
      Blockchain blockchain(options, path);
      State& state = blockchain.state();
      stmInitChain(blockchain, options, 6, 666);
      stmProcessEmptyBlock(state, 7, 2'000'000'000ULL);
      const Address marker = bytes::hex("0x42000000000000000000000000000000000000ab");
      state.setBalance(marker, uint256_t(1234));
      REQUIRE(state.getHeight() == 7);
      REQUIRE(state.getTimeMicros() == 2'000'000'000ULL);
      REQUIRE(ContractGlobals::getBlockHeight() == 7);
      REQUIRE(ContractGlobals::getBlockTimestamp() == 2'000'000'000ULL);

      const std::string snapshotPath = path + "/malformed";
      stlWriteErc721Candidate(snapshotPath, contractAddress, key, value, true, 6, 666'000'000ULL);

      bool rejected = false;
      try {
        state.loadSnapshot(snapshotPath, true, 0, 0);
      } catch (const DynamicException& ex) {
        rejected = true;
        CHECK(std::string(ex.what()).find("operatorAddressApprovals_") != std::string::npos);
      }
      CHECK(rejected);
      CHECK(state.getNativeBalance(marker) == uint256_t(1234));
      CHECK(state.getHeight() == 7);
      CHECK(state.getTimeMicros() == 2'000'000'000ULL);
      CHECK(ContractGlobals::getBlockHeight() == 7);
      CHECK(ContractGlobals::getBlockTimestamp() == 2'000'000'000ULL);

      const std::string resavedPath = path + "/resaved";
      state.saveSnapshot(resavedPath);
      bool contractPresent = false;
      bool approvalPresent = false;
      {
        const DB resaved(resavedPath);
        for (const DBEntry& entry : resaved.getBatch(DBPrefix::contractManager)) {
          if (entry.key == contractAddress.asBytes()) contractPresent = true;
        }
        // No rejected candidate row may survive as a persisted approval either.
        Bytes approvalPrefix = DBPrefix::contracts;
        Utils::appendBytes(approvalPrefix, contractAddress.asBytes());
        Utils::appendBytes(
          approvalPrefix, StrConv::stringToBytes("operatorAddressApprovals_")
        );
        for (const DBEntry& entry : resaved.getBatch(approvalPrefix)) {
          if (entry.key == key) approvalPresent = true;
        }
      }
      CHECK_FALSE(contractPresent);
      CHECK_FALSE(approvalPresent);
    };

    // Truncated operator half: owner(20) + operator(19) with a one-byte bool.
    checkRejected("snapshotTxLoadErc721ShortOperator", Bytes(39, 0x03), Bytes(1, 0x01));
    // Key too short and no value byte at all.
    checkRejected("snapshotTxLoadErc721ShortKeyEmptyValue", Bytes(20, 0x02), Bytes{});
    // Full key but a two-byte value where exactly one bool byte is expected.
    checkRejected("snapshotTxLoadErc721WideValue", Bytes(40, 0x04), Bytes(2, 0x01));
    // Full key but the required bool byte is missing.
    checkRejected("snapshotTxLoadErc721EmptyValue", Bytes(40, 0x05), Bytes{});
  }

  SECTION("valid ERC721 operator approvals are observable through the product call path") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadErc721Valid");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    State& state = blockchain.state();
    stmInitChain(blockchain, options, 6, 666);

    const Address contractAddress = bytes::hex("0x42000000000000000000000000000000000000f1");
    const Address owner = bytes::hex("0x0202020202020202020202020202020202020202");
    const Address operatorAddress = bytes::hex("0x0303030303030303030303030303030303030303");
    Bytes operatorKey;
    Utils::appendBytes(operatorKey, owner.asBytes());
    Utils::appendBytes(operatorKey, operatorAddress.asBytes());
    const Bytes operatorValue(1, 0x01);

    // The generic transactional loader only decodes and publishes persisted
    // rows. A valid candidate therefore needs the native account rows that make
    // the persisted C++ contract reachable through the normal State call path.
    auto writeNativeAccounts = [&](const std::string& snapshotPath) {
      DB db(snapshotPath);
      Account contractAccount;
      contractAccount.nonce = 1;
      contractAccount.contractType = ContractType::CPP;
      Account ownerAccount;
      DBBatch accountRows;
      accountRows.push_back(
        Bytes(contractAddress.asBytes()), contractAccount.serialize(), DBPrefix::nativeAccounts
      );
      accountRows.push_back(
        Bytes(owner.asBytes()), ownerAccount.serialize(), DBPrefix::nativeAccounts
      );
      db.putBatch(accountRows);
    };

    auto ethCallIsApprovedForAll = [&](const Address& approvedOwner, const Address& approvedOperator) {
      Bytes callData;
      Utils::appendBytes(
        callData,
        UintConv::uint32ToBytes(
          ABI::FunctorEncoder::encode<Address, Address>("isApprovedForAll").value
        )
      );
      Utils::appendBytes(
        callData,
        ABI::Encoder::encodeData<Address, Address>(approvedOwner, approvedOperator)
      );
      Gas gas(10'000'000);
      EncodedStaticCallMessage msg(owner, contractAddress, gas, callData);
      return state.ethCall(msg);
    };

    const std::string snapshotPath = path + "/valid-erc721-operator";
    stlWriteErc721Candidate(
      snapshotPath, contractAddress, operatorKey, operatorValue, true, 6, 666'000'000ULL
    );
    writeNativeAccounts(snapshotPath);

    // This fixture intentionally omits the SystemContract rows, so it is a
    // genesis-style candidate. What this case proves is that a well-formed
    // ERC721 operator row is decoded and published: the product read path
    // observes the approval without any re-persistence or synthesis step.
    state.loadSnapshot(snapshotPath, true, 0, 0);
    CHECK(state.getHeight() == 6);
    CHECK(state.getTimeMicros() == 666'000'000ULL);

    const Bytes approvedResult = ethCallIsApprovedForAll(owner, operatorAddress);
    REQUIRE_FALSE(approvedResult.empty());
    CHECK(std::get<0>(ABI::Decoder::decodeData<bool>(approvedResult)));

    // A candidate with the same contract but no operator rows must not gain a
    // synthesized approval during generic transactional load.
    const std::string noRowsPath = path + "/valid-erc721-no-operator";
    stlWriteErc721Candidate(noRowsPath, contractAddress, Bytes{}, Bytes{}, false, 6, 666'000'000ULL);
    writeNativeAccounts(noRowsPath);
    state.loadSnapshot(noRowsPath, true, 0, 0);
    const Bytes noRowsResult = ethCallIsApprovedForAll(owner, operatorAddress);
    REQUIRE_FALSE(noRowsResult.empty());
    CHECK_FALSE(std::get<0>(ABI::Decoder::decodeData<bool>(noRowsResult)));
  }

  SECTION("recovery selection identity is bound for embedded, canonical and replay baselines") {
    // EMBEDDED: /snapshots/0 is handed to State::initChain() as the genesis
    // snapshot, so the successful embedded selection is bound by Blockchain.
    const std::string embeddedPath = SDKTestSuite::createTestDumpPath("snapshotTxLoadSelectionEmbedded");
    std::filesystem::create_directories(std::filesystem::path(embeddedPath) / "snapshots" / "0");
    {
      DB db(embeddedPath + "/snapshots/0");
      stlWriteMetadata(db, true, 0, 0);
      stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
    }
    const Options embeddedOptions = SDKTestSuite::getOptionsForTest(embeddedPath);
    Blockchain embeddedChain(embeddedOptions, embeddedPath);
    Bytes embeddedAppHash;
    embeddedChain.initChain(
      0, std::to_string(embeddedOptions.getChainID()), {}, 1,
      {{stmValidatorPubKey(), 10}}, embeddedAppHash
    );
    CHECK(stlSnapshotSelectionSource(embeddedChain) == 1); // EMBEDDED
    CHECK(stlSnapshotSelectionHeight(embeddedChain) == 0);

    // CANONICAL: a canonical decimal generation directory below the requested
    // CometBFT height is selected. State height 0 keeps block lookup network-free.
    const std::string canonicalPath = SDKTestSuite::createTestDumpPath("snapshotTxLoadSelectionCanonical");
    const Options canonicalOptions = SDKTestSuite::getOptionsForTest(canonicalPath);
    Blockchain canonicalChain(canonicalOptions, canonicalPath);
    canonicalChain.state().initChain(0, 0, {{stmValidatorPubKey(), 10}});
    std::filesystem::create_directories(std::filesystem::path(canonicalPath) / "snapshots");
    canonicalChain.state().saveSnapshot(canonicalPath + "/snapshots/0");
    canonicalChain.currentCometBFTHeight(1, json::object());
    CHECK(stlSnapshotSelectionSource(canonicalChain) == 3); // CANONICAL
    CHECK(stlSnapshotSelectionHeight(canonicalChain) == 0);

    // REPLAY_BASELINE: every candidate fails, but the State is at the verified
    // genesis height, so the explicit baseline is bound instead of publishing an
    // unselected or nonzero height.
    const std::string replayPath = SDKTestSuite::createTestDumpPath("snapshotTxLoadSelectionReplay");
    const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
    Blockchain replayChain(replayOptions, replayPath);
    replayChain.state().initChain(0, 0, {{stmValidatorPubKey(), 10}});
    std::filesystem::create_directories(std::filesystem::path(replayPath) / "snapshots" / "5");
    {
      DB db(replayPath + "/snapshots/5");
      stlWriteMetadata(db, false, 0, 0);
      stlWriteValidatorSet(db, Bytes(40, 0x7f));
    }
    replayChain.currentCometBFTHeight(6, json::object());
    CHECK(stlSnapshotSelectionSource(replayChain) == 4); // REPLAY_BASELINE
    CHECK(stlSnapshotSelectionHeight(replayChain) == 0);
  }
}

// ---------------------------------------------------------------------------
// Transactional snapshot load: regression oracle for the EMBEDDED recovery
// identity across the one-time CometBFT height callback.
//
// Blockchain::initChain() binds an EMBEDDED selection when /snapshots/0 is
// supplied as the genesis snapshot. The following currentCometBFTHeight()
// discovery pass must preserve that verified identity (and its bound height)
// instead of relabelling the very same directory as CANONICAL/DIRECTORY or
// replacing it with the REPLAY_BASELINE fallback. In the old code no
// explicit selection identity exists at all, so the same assertions fail
// behaviorally. No CometBFT/RPC/P2P endpoint starts: when the embedded height
// is nonzero the requested height equals the State height, so the supplied
// lastBlock is served from the finalized-block cache.
// ---------------------------------------------------------------------------
TEST_CASE("Embedded snapshot selection survives the CometBFT height callback [snapshot-txload-embedded-selection]",
          "[snapshot-txload-embedded-selection]") {
  SECTION("the genesis /snapshots/0 selection is not relabelled canonical or replay") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadEmbeddedSelectionGenesis");
    std::filesystem::create_directories(std::filesystem::path(path) / "snapshots" / "0");
    {
      DB db(path + "/snapshots/0");
      stlWriteMetadata(db, true, 0, 0);
      stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
    }
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    Bytes appHash;
    blockchain.initChain(
      0, std::to_string(options.getChainID()), {}, 1,
      {{stmValidatorPubKey(), 10}}, appHash
    );
    CHECK(stlSnapshotSelectionSource(blockchain) == 1); // EMBEDDED
    CHECK(stlSnapshotSelectionHeight(blockchain) == 0);
    REQUIRE(blockchain.state().getHeight() == 0);

    // height 0 cannot select the "0" generation (0 < 0 is false), so a fix
    // that resets the selection would fall back to REPLAY_BASELINE (4) or, on
    // the pre-fix candidate, reload "0" as CANONICAL (3). The embedded identity
    // must survive the callback unchanged.
    blockchain.currentCometBFTHeight(1, json::object());
    CHECK(stlSnapshotSelectionSource(blockchain) == 1); // still EMBEDDED
    CHECK(stlSnapshotSelectionHeight(blockchain) == 0);
    CHECK(blockchain.state().getHeight() == 0);
  }

  SECTION("a nonzero embedded height is preserved, not reinterpreted as canonical") {
    const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadEmbeddedSelectionHeight");
    std::filesystem::create_directories(std::filesystem::path(path) / "snapshots" / "0");
    {
      DB db(path + "/snapshots/0");
      // Legacy V1 genesis form: no height_/timeMicros_ metadata pair. The
      // caller-supplied initialHeight (8 -> State height 7) is restored by
      // State::initChain() -> loadSnapshot(..., genesisSnapshot=true, 7, 0).
      // A numeric "0" directory may not carry a contradicting embedded height:
      // State::loadSnapshot() refuses to certify a generation whose directory
      // name does not match its metadata height, so this is the only
      // representation of a nonzero embedded /snapshots/0.
      stlWriteMetadata(db, false, 0, 0);
      stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
    }
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    Bytes appHash;
    blockchain.initChain(
      0, std::to_string(options.getChainID()), {}, 8,
      {{stmValidatorPubKey(), 10}}, appHash
    );
    REQUIRE(blockchain.state().getHeight() == 7);
    CHECK(stlSnapshotSelectionSource(blockchain) == 1); // EMBEDDED
    CHECK(stlSnapshotSelectionHeight(blockchain) == 7);

    // Discovery reloads /snapshots/0 (directory height 0 < 7). Reloading the
    // metadata-absent genesis with genesisSnapshot=false is rejected before it
    // can wipe the State, so the nonzero embedded recovery height must be
    // preserved: the selection must stay EMBEDDED 7 rather than become
    // CANONICAL 7 or REPLAY_BASELINE 0.
    const json lastBlock = makeCometRpcBlock(7, "2025-01-15T16:46:34Z");
    blockchain.currentCometBFTHeight(7, lastBlock);
    CHECK(stlSnapshotSelectionSource(blockchain) == 1); // still EMBEDDED
    CHECK(stlSnapshotSelectionHeight(blockchain) == 7);
    CHECK(blockchain.state().getHeight() == 7);
  }
}

// ---------------------------------------------------------------------------
// Transactional snapshot load: negative oracle for the all-candidates-failed
// branch. Every canonical candidate is rejected, the State is at a nonzero
// height, and no verified genesis/replay baseline exists. The current code
// must throw before block lookup/caching/ABCI/RPC publication; the unguarded
// baseline instead proceeds to block lookup. No CometBFT/RPC/P2P endpoint
// starts on either tree: the supplied lastBlock would be served from the
// finalized-block cache and its height matches the State height.
// ---------------------------------------------------------------------------
namespace {
  template <typename T>
  bool stlSnapshotSelectionSelected(const T& t) {
    if constexpr (StlHasSnapshotSelection<T>) {
      return t.getSnapshotSelection().selected;
    } else {
      return false;
    }
  }
}

TEST_CASE("All rejected snapshot candidates fail before block lookup [snapshot-txload-noselection-throw]",
          "[snapshot-txload-noselection-throw]") {
  const std::string path = SDKTestSuite::createTestDumpPath("snapshotTxLoadNoSelection");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  FinalizedBlockCacheProbe blockchain(options, path);
  State& state = blockchain.state();
  stmInitChain(blockchain, options, 9, 999);
  stmProcessEmptyBlock(state, 10, 1'000'000'000ULL);

  // Publish a real live candidate first: a well-formed genesis snapshot installs
  // an EVM code entry and restores the block globals. That published state is
  // what every subsequent rejected candidate must leave untouched.
  const Bytes liveCode{0x60, 0x06, 0x00};
  const Bytes liveCodeHash = Utils::makeBytes(Utils::sha3(liveCode));
  const std::string livePath = path + "/live-candidate";
  stlWriteGenesisSnapshot(livePath, liveCodeHash, liveCode, 10, 1'000'000'000ULL);
  state.loadSnapshot(livePath, true, 0, 0);
  REQUIRE(state.getHeight() == 10);
  REQUIRE(state.getTimeMicros() == 1'000'000'000ULL);
  REQUIRE(ContractGlobals::getBlockHeight() == 10);
  REQUIRE(ContractGlobals::getBlockTimestamp() == 1'000'000'000ULL);

  const Address marker = bytes::hex("0x42000000000000000000000000000000000000a1");
  state.setBalance(marker, uint256_t(4242));

  // The only candidate below the requested CometBFT height has a 40-byte
  // validator schedule, which is not a whole number of 41-byte entries, so
  // State::loadSnapshot() rejects it and Blockchain records no selection.
  std::filesystem::create_directories(std::filesystem::path(path) / "snapshots" / "5");
  {
    DB db(path + "/snapshots/5");
    stlWriteMetadata(db, false, 0, 0);
    stlWriteValidatorSet(db, Bytes(40, 0x7f));
  }

  // height == state height and a well-formed lastBlock: the unguarded baseline
  // reaches cacheBlock()/getBlock() and returns silently (no RPC), publishing an
  // unselected state. The current code must throw before that lookup.
  const json lastBlock = makeCometRpcBlock(10, "2025-01-15T16:46:34Z");
  bool threw = false;
  std::string message;
  try {
    blockchain.currentCometBFTHeight(10, lastBlock);
  } catch (const DynamicException& ex) {
    threw = true;
    message = ex.what();
  }
  CHECK(threw);
  CHECK(message == "No snapshot candidate was selected and the State is not at a verified genesis baseline");

  // The throw precedes block lookup: the supplied lastBlock never reached the
  // finalized-block cache, and no recovery source was bound.
  CHECK(blockchain.cachedAt(10) == nullptr);
  CHECK_FALSE(stlSnapshotSelectionSelected(blockchain));

  // The rejected candidate contributed no residue: the live metadata pair,
  // block globals, native account and published EVM code all survive.
  CHECK(state.getHeight() == 10);
  CHECK(state.getTimeMicros() == 1'000'000'000ULL);
  CHECK(ContractGlobals::getBlockHeight() == 10);
  CHECK(ContractGlobals::getBlockTimestamp() == 1'000'000'000ULL);
  CHECK(state.getNativeBalance(marker) == uint256_t(4242));

  const std::string resavedPath = path + "/noselection-resaved";
  state.saveSnapshot(resavedPath);
  std::vector<Bytes> resavedHashes;
  {
    DB resaved(resavedPath);
    for (const DBEntry& entry : resaved.getBatch(DBPrefix::evmContracts)) {
      resavedHashes.push_back(entry.key);
    }
  }
  REQUIRE(resavedHashes.size() == 1);
  CHECK(resavedHashes[0] == liveCodeHash);
}

// ---------------------------------------------------------------------------
// Regression oracle for the bounds of cumulative SystemContract claims.
//
// Drives State::processBlock() synchronously with manually built transactions;
// no CometBFT/RPC/P2P endpoint starts, and rejected transactions set
// succeeded=false instead of waiting on chain advancement. On the unfixed
// baseline the uint64_t liquid-stake and per-user delegation accumulators wrap,
// and an oversized undelegate debits the raw requested amount instead of the
// clamped effective amount. All assertions use the public State/SystemContract
// surface only.
// ---------------------------------------------------------------------------
namespace {
  constexpr uint64_t sccbScale = 1000000000ULL;
  constexpr uint64_t sccbGasLimit = 1'000'000;
  constexpr uint64_t sccbMaxFee = sccbGasLimit * fixedPrice;

  Bytes sccbValidatorPubKey(const std::string& privKeyB64) {
    return Secp256k1::toPub(PrivKey(base64::decode_into<Bytes>(privKeyB64))).asBytes();
  }

  std::string sccbPubKeyString(const Bytes& pubKey) {
    return Hex::fromBytes(pubKey).get();
  }

  Bytes sccbStakeData() {
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>("stake").value));
    return data;
  }

  Bytes sccbUnstakeData(const uint256_t& amount) {
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<uint256_t>("unstake").value));
    Utils::appendBytes(data, ABI::Encoder::encodeData<uint256_t>(amount));
    return data;
  }

  Bytes sccbDelegateData(const std::string& validatorPubKey, const uint256_t& amount) {
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<std::string, uint256_t>("delegate").value));
    Utils::appendBytes(
      data, ABI::Encoder::encodeData<std::string, uint256_t>(validatorPubKey, amount));
    return data;
  }

  Bytes sccbUndelegateData(const std::string& validatorPubKey, const uint256_t& amount) {
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<std::string, uint256_t>("undelegate").value));
    Utils::appendBytes(
      data, ABI::Encoder::encodeData<std::string, uint256_t>(validatorPubKey, amount));
    return data;
  }

  bool sccbRunTx(
    State& state, const TestAccount& from, const Bytes& data, const uint256_t& value,
    const uint64_t& chainId, const uint64_t& height, const uint64_t& timestamp,
    uint256_t* burnedFees = nullptr
  ) {
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(
      ProtocolContractAddresses.at("SystemContract"), from.address, data, chainId,
      uint256_t(state.getNativeNonce(from.address)), value,
      uint256_t(0), uint256_t(fixedPrice), uint256_t(sccbGasLimit), from.privKey
    ));
    FinalizedBlock block(
      Address(Comet::getCometAddressFromPubKey(sccbValidatorPubKey(cometTestKeys[0].priv_key))),
      Hash(), Hash(), timestamp, height, std::move(txs), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    REQUIRE(gasUsed[0] > 0);
    if (burnedFees) *burnedFees += uint256_t(gasUsed[0]) * fixedPrice;
    return succeeded[0];
  }

  void sccbAdvanceEmptyBlocks(State& state, uint64_t first, uint64_t last) {
    for (uint64_t height = first; height <= last; ++height) {
      std::vector<std::shared_ptr<TxBlock>> transactions;
      FinalizedBlock block(
        Address(Comet::getCometAddressFromPubKey(sccbValidatorPubKey(cometTestKeys[0].priv_key))),
        Hash(), Hash(), height, height, std::move(transactions), Hash(), Hash()
      );
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> validatorUpdates;
      state.processBlock(block, succeeded, gasUsed, validatorUpdates);
      REQUIRE(succeeded.empty());
      REQUIRE(gasUsed.empty());
    }
  }

  /// Read the committed aggregate vote total for one validator from the live
  /// SystemContract singleton. State::processBlock() calls finishBlock() before
  /// returning, so this block's delegation deltas are already applied.
  uint64_t sccbValidatorVotes(State& state, const Bytes& validatorPubKey) {
    SystemContract* systemContract = state.getSystemContract();
    const PubKey target(validatorPubKey);
    auto& validators = systemContract->getValidators();
    auto& votes = systemContract->getValidatorVotes();
    for (uint32_t i = 0; i < validators.size(); ++i) {
      if (validators[i] == target) {
        return votes[i];
      }
    }
    return 0;
  }

  struct SccbEnv {
    std::string path;
    Options options;
    Blockchain blockchain;
    State& state;
    uint64_t chainId;
    TestAccount caller;
    uint256_t callerBurnedFees = 0;

    SccbEnv(const std::string& name, const PrivKey& callerKey)
      : path(SDKTestSuite::createTestDumpPath(name)),
        options(SDKTestSuite::getOptionsForTest(path)),
        blockchain(options, path),
        state(blockchain.state()),
        chainId(options.getChainID()),
        caller(callerKey) {}

    bool run(const Bytes& data, const uint256_t& value, const uint64_t height) {
      return sccbRunTx(state, caller, data, value, chainId, height, height, &callerBurnedFees);
    }
  };

  const Bytes sccbValidatorA = sccbValidatorPubKey(cometTestKeys[0].priv_key);
  const Bytes sccbValidatorB = sccbValidatorPubKey(cometTestKeys[1].priv_key);
  const PrivKey sccbCallerKey = PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d"));

  void sccbInitChain(State& state) {
    state.initChain(1, 1, {{sccbValidatorA, 10}, {sccbValidatorB, 10}});
  }

  const PrivKey sccbValidatorAKey = PrivKey(base64::decode_into<Bytes>(cometTestKeys[0].priv_key));
  const PrivKey sccbValidatorBKey = PrivKey(base64::decode_into<Bytes>(cometTestKeys[1].priv_key));

  /// delegate() only accepts a third-party delegation once that validator key already
  /// holds a self-delegation entry of its own. Register that entry with the smallest
  /// encodable amount so the caller-facing scenarios exercise the cumulative claim
  /// arithmetic instead of the "Unregistered validator" guard. The registered amount
  /// stays staked in the contract, which the expected reserve balances below account for.
  void sccbRegisterSelfDelegation(
    SccbEnv& env, const PrivKey& validatorKey, const std::string& validatorStr, const uint64_t& height
  ) {
    const TestAccount validator(validatorKey);
    env.state.setBalance(validator.address, uint256_t(1'000) * sccbScale + 2 * sccbMaxFee);
    REQUIRE(sccbRunTx(env.state, validator, sccbStakeData(),
                      uint256_t(1) * uint256_t(sccbScale), env.chainId, height, height));
    REQUIRE(sccbRunTx(env.state, validator,
                      sccbDelegateData(validatorStr, uint256_t(1) * uint256_t(sccbScale)),
                      uint256_t(0), env.chainId, height + 1, height + 1));
  }
}

TEST_CASE("Height-10 replay retains the legacy discarded-delta outcome",
          "[legacy]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv env("legacyDiscardedUndelegation", sccbCallerKey);
  sccbInitChain(env.state);
  env.state.setBalance(env.caller.address, uint256_t(1'000) * unit + 10 * sccbMaxFee);
  sccbRegisterSelfDelegation(env, sccbValidatorAKey, validator, 2);

  REQUIRE(env.run(sccbStakeData(), 100 * unit, 4));
  REQUIRE(env.run(sccbDelegateData(validator, 100 * unit), 0, 5));
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  const Bytes partial = sccbUndelegateData(validator, 35 * unit);
  Gas gas(sccbGasLimit);
  EncodedCallMessage simulation(env.caller.address, system, gas, uint256_t(0), partial);
  REQUIRE_NOTHROW(env.state.ethCall(EncodedMessageVariant{simulation}, std::nullopt));
  REQUIRE_FALSE(env.run(sccbUndelegateData(validator, 0), 0, 6));
  REQUIRE(env.run(partial, 0, 7));
  // The old two-delta result is consensus history. The height-11 correction
  // must not rewrite blocks through the activation height of 10.
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 31);
  REQUIRE(env.run(sccbUnstakeData(36 * unit), 0, 8));
}

TEST_CASE("Discarded undelegation leaves signed claims and votes consistent at height 11",
          "[discarded-undelegation]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const uint256_t startBalance = uint256_t(1'000) * unit + 10 * sccbMaxFee;
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv env("discardedUndelegation", sccbCallerKey);
  sccbInitChain(env.state);
  env.state.setBalance(env.caller.address, startBalance);
  sccbRegisterSelfDelegation(env, sccbValidatorAKey, validator, 2);
  sccbAdvanceEmptyBlocks(env.state, 4, 10);

  REQUIRE(env.run(sccbStakeData(), 100 * unit, 11));
  REQUIRE(env.run(sccbDelegateData(validator, 100 * unit), 0, 12));
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  REQUIRE(env.state.getNativeBalance(system) == 101 * unit);

  REQUIRE_FALSE(env.run(sccbUndelegateData(validator, 0), 0, 13));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);
  CHECK(env.state.getNativeBalance(env.caller.address)
        == startBalance - 100 * unit - env.callerBurnedFees);

  const Bytes partial = sccbUndelegateData(validator, 35 * unit);
  Gas gas(sccbGasLimit);
  EncodedCallMessage message(env.caller.address, system, gas, uint256_t(0), partial);
  REQUIRE_NOTHROW(env.state.ethCall(EncodedMessageVariant{message}, std::nullopt));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);

  REQUIRE(env.run(partial, 0, 14));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 66);
  REQUIRE_FALSE(env.run(sccbUnstakeData(36 * unit), 0, 15));
  REQUIRE(env.run(sccbUnstakeData(35 * unit), 0, 16));
  CHECK(env.state.getNativeBalance(system) == 66 * unit);
  CHECK(env.state.getNativeBalance(env.caller.address)
        == startBalance - 65 * unit - env.callerBurnedFees);

  REQUIRE(env.run(sccbUndelegateData(validator, 65 * unit), 0, 17));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 1);
  REQUIRE_FALSE(env.run(sccbUndelegateData(validator, unit), 0, 18));
  REQUIRE(env.run(sccbUnstakeData(65 * unit), 0, 19));
  CHECK(env.state.getNativeBalance(system) == unit);
  CHECK(env.state.getNativeBalance(env.caller.address) == startBalance - env.callerBurnedFees);
}

TEST_CASE("Simulated liquid credit and vote delta are discarded",
          "[discarded-state-edge]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv env("edgeDiscardedDelegation", sccbCallerKey);
  sccbInitChain(env.state);
  env.state.setBalance(env.caller.address, uint256_t(1'000) * unit + 10 * sccbMaxFee);
  sccbRegisterSelfDelegation(env, sccbValidatorAKey, validator, 2);
  sccbAdvanceEmptyBlocks(env.state, 4, 10);

  REQUIRE(env.run(sccbStakeData(), 150 * unit, 11));
  REQUIRE(env.run(sccbDelegateData(validator, 100 * unit), 0, 12));
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  REQUIRE(env.state.getNativeBalance(system) == 151 * unit);

  REQUIRE_FALSE(env.run(sccbUndelegateData(validator, 0), 0, 13));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);

  // Keep calldata alive: EncodedCallMessage views these bytes rather than owning them.
  const Bytes simulationData = sccbUndelegateData(validator, 20 * unit);
  Gas gas(sccbGasLimit);
  EncodedCallMessage simulation(env.caller.address, system, gas, uint256_t(0), simulationData);
  REQUIRE_NOTHROW(env.state.ethCall(EncodedMessageVariant{simulation}, std::nullopt));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  CHECK(env.state.getNativeBalance(system) == 151 * unit);

  REQUIRE(env.run(sccbStakeData(), unit, 14));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  REQUIRE_FALSE(env.run(sccbUnstakeData(52 * unit), 0, 15));
  REQUIRE(env.run(sccbUnstakeData(51 * unit), 0, 16));
  CHECK(env.state.getNativeBalance(system) == 101 * unit);
  REQUIRE_FALSE(env.run(sccbUndelegateData(validator, 0), 0, 17));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 101);
  REQUIRE(env.run(sccbUndelegateData(validator, 10 * unit), 0, 18));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 91);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);
  REQUIRE(env.run(sccbUnstakeData(10 * unit), 0, 19));
  CHECK(env.state.getNativeBalance(system) == 91 * unit);
}

TEST_CASE("First height-11 host discards a failed mutator before a same-block commit",
          "[first-host]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const uint256_t startBalance = uint256_t(1'000) * unit + 10 * sccbMaxFee;
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv env("firstHostAfterLegacy", sccbCallerKey);
  sccbInitChain(env.state);
  env.state.setBalance(env.caller.address, startBalance);
  sccbRegisterSelfDelegation(env, sccbValidatorAKey, validator, 2);
  REQUIRE(env.run(sccbStakeData(), 100 * unit, 4));
  REQUIRE(env.run(sccbDelegateData(validator, 60 * unit), 0, 5));
  sccbAdvanceEmptyBlocks(env.state, 6, 10);
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 61);

  // At the last legacy height, discard a real mutation while the accounting
  // maps still use their ownerless journals. Calldata outlives the message.
  const Bytes legacyData = sccbUndelegateData(validator, 25 * unit);
  Gas simulationGas(sccbGasLimit);
  EncodedCallMessage simulation(env.caller.address, system, simulationGas,
                                uint256_t(0), legacyData);
  REQUIRE_NOTHROW(env.state.ethCall(EncodedMessageVariant{simulation}, std::nullopt));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 61);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);

  // Two actual included transactions share the activation block. The first
  // binds the maps to a host and fails; the second must see the legacy claim,
  // clamp its request to 60, and commit exactly one negative vote delta.
  const Bytes rejectedData = sccbUndelegateData(validator, 0);
  const Bytes committedData = sccbUndelegateData(validator, 75 * unit);
  const uint64_t firstNonce = env.state.getNativeNonce(env.caller.address);
  std::vector<std::shared_ptr<TxBlock>> txs;
  for (const auto& [data, nonce] : {
         std::pair<const Bytes*, uint64_t>{&rejectedData, firstNonce},
         std::pair<const Bytes*, uint64_t>{&committedData, firstNonce + 1}}) {
    txs.push_back(std::make_shared<TxBlock>(
      system, env.caller.address, *data, env.chainId, uint256_t(nonce),
      uint256_t(0), uint256_t(0), uint256_t(fixedPrice),
      uint256_t(sccbGasLimit), env.caller.privKey));
  }
  FinalizedBlock block(
    Address(Comet::getCometAddressFromPubKey(sccbValidatorPubKey(cometTestKeys[0].priv_key))),
    Hash(), Hash(), 11, 11, std::move(txs), Hash(), Hash());
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  env.state.processBlock(block, succeeded, gasUsed, validatorUpdates);
  REQUIRE(succeeded.size() == 2);
  CHECK_FALSE(succeeded[0]);
  CHECK(succeeded[1]);
  REQUIRE(gasUsed.size() == 2);
  CHECK(gasUsed[0] > 0);
  CHECK(gasUsed[1] > 0);
  env.callerBurnedFees += uint256_t(gasUsed[0] + gasUsed[1]) * fixedPrice;
  CHECK(env.state.getNativeNonce(env.caller.address) == firstNonce + 2);
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 1);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);

  REQUIRE(env.run(sccbDelegateData(validator, 40 * unit), 0, 12));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 41);
  REQUIRE(env.run(sccbUnstakeData(60 * unit), 0, 13));
  CHECK(env.state.getNativeBalance(system) == 41 * unit);
  CHECK(env.state.getNativeBalance(env.caller.address)
        == startBalance - 40 * unit - env.callerBurnedFees);
}

TEST_CASE("Height-10 snapshot replay activates accounting on first height-11 host",
          "[replay]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv live("height10AccountingSnapshotLive", sccbCallerKey);
  sccbInitChain(live.state);
  live.state.setBalance(live.caller.address, uint256_t(1'000) * unit + 10 * sccbMaxFee);
  sccbRegisterSelfDelegation(live, sccbValidatorAKey, validator, 2);
  REQUIRE(live.run(sccbStakeData(), 100 * unit, 4));
  REQUIRE(live.run(sccbDelegateData(validator, 60 * unit), 0, 5));
  sccbAdvanceEmptyBlocks(live.state, 6, 10);

  // Persist the clean height-10 boundary, then replay a discarded legacy
  // mutation on both the live and freshly loaded SystemContract instances.
  REQUIRE(sccbValidatorVotes(live.state, sccbValidatorA) == 61);
  const std::string snapshot = live.path + "/accounting-activation-10";
  live.state.saveSnapshot(snapshot);

  SccbEnv replay("height10AccountingSnapshotReplay", sccbCallerKey);
  replay.state.loadSnapshot(snapshot, false);
  REQUIRE(replay.state.getHeight() == 10);
  REQUIRE(sccbValidatorVotes(replay.state, sccbValidatorA) == 61);
  REQUIRE(replay.state.getNativeBalance(system) == live.state.getNativeBalance(system));
  REQUIRE(replay.state.getNativeBalance(replay.caller.address)
          == live.state.getNativeBalance(live.caller.address));
  REQUIRE(replay.state.getNativeNonce(replay.caller.address)
          == live.state.getNativeNonce(live.caller.address));

  const Bytes legacyData = sccbUndelegateData(validator, 25 * unit);
  Gas liveSimulationGas(sccbGasLimit);
  EncodedCallMessage liveSimulation(live.caller.address, system, liveSimulationGas,
                                    uint256_t(0), legacyData);
  Gas replaySimulationGas(sccbGasLimit);
  EncodedCallMessage replaySimulation(replay.caller.address, system, replaySimulationGas,
                                      uint256_t(0), legacyData);
  REQUIRE_NOTHROW(live.state.ethCall(EncodedMessageVariant{liveSimulation}, std::nullopt));
  REQUIRE_NOTHROW(replay.state.ethCall(EncodedMessageVariant{replaySimulation}, std::nullopt));
  CHECK(sccbValidatorVotes(live.state, sccbValidatorA) == 61);
  CHECK(sccbValidatorVotes(replay.state, sccbValidatorA) == 61);
  CHECK(replay.state.getNativeBalance(system) == live.state.getNativeBalance(system));

  const Bytes rejected = sccbUndelegateData(validator, 0);
  const Bytes partial = sccbUndelegateData(validator, 20 * unit);
  REQUIRE_FALSE(live.run(rejected, 0, 11));
  REQUIRE_FALSE(replay.run(rejected, 0, 11));
  CHECK(sccbValidatorVotes(live.state, sccbValidatorA) == 61);
  CHECK(sccbValidatorVotes(replay.state, sccbValidatorA) == 61);
  REQUIRE(live.run(partial, 0, 12));
  REQUIRE(replay.run(partial, 0, 12));
  CHECK(sccbValidatorVotes(live.state, sccbValidatorA) == 41);
  CHECK(sccbValidatorVotes(replay.state, sccbValidatorA) == 41);
  CHECK(replay.state.getNativeBalance(system) == live.state.getNativeBalance(system));
  CHECK(replay.state.getNativeBalance(replay.caller.address)
        == live.state.getNativeBalance(live.caller.address));
  CHECK(replay.state.getNativeNonce(replay.caller.address)
        == live.state.getNativeNonce(live.caller.address));

  REQUIRE(live.run(sccbUnstakeData(20 * unit), 0, 13));
  REQUIRE(replay.run(sccbUnstakeData(20 * unit), 0, 13));
  CHECK(sccbValidatorVotes(live.state, sccbValidatorA) == 41);
  CHECK(sccbValidatorVotes(replay.state, sccbValidatorA) == 41);
  CHECK(replay.state.getNativeBalance(system) == 81 * unit);
  CHECK(replay.state.getNativeBalance(system) == live.state.getNativeBalance(system));
  CHECK(replay.state.getNativeBalance(replay.caller.address)
        == live.state.getNativeBalance(live.caller.address));
}

TEST_CASE("Empty activation block ignores a discarded legacy vote delta",
          "[empty-boundary]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const auto validator = sccbPubKeyString(sccbValidatorA);
  SccbEnv env("emptyActivationBlock", sccbCallerKey);
  sccbInitChain(env.state);
  env.state.setBalance(env.caller.address, uint256_t(1'000) * unit + 10 * sccbMaxFee);
  sccbRegisterSelfDelegation(env, sccbValidatorAKey, validator, 2);
  REQUIRE(env.run(sccbStakeData(), 100 * unit, 4));
  REQUIRE(env.run(sccbDelegateData(validator, 60 * unit), 0, 5));
  sccbAdvanceEmptyBlocks(env.state, 6, 10);
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 61);

  const Bytes legacyData = sccbUndelegateData(validator, 25 * unit);
  Gas simulationGas(sccbGasLimit);
  EncodedCallMessage simulation(env.caller.address, system, simulationGas,
                                uint256_t(0), legacyData);
  REQUIRE_NOTHROW(env.state.ethCall(EncodedMessageVariant{simulation}, std::nullopt));
  REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 61);

  // Height 11 has no SystemContract mutator. Its hostless finalizer must not
  // treat a local height-10 simulation as a committed validator vote delta.
  sccbAdvanceEmptyBlocks(env.state, 11, 11);
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 61);
  CHECK(env.state.getNativeBalance(system) == 101 * unit);
  REQUIRE(env.run(sccbUndelegateData(validator, 20 * unit), 0, 12));
  CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 41);
}

TEST_CASE("Discarded slot vote cannot supply quorum after a snapshot reload",
          "[discarded-state-edge]") {
  const Address system = ProtocolContractAddresses.at("SystemContract");
  const auto validatorA = sccbPubKeyString(sccbValidatorA);
  const auto validatorB = sccbPubKeyString(sccbValidatorB);
  const TestAccount voterA(sccbValidatorAKey);
  const TestAccount voterB(sccbValidatorBKey);
  const uint256_t funded = 8 * sccbMaxFee;
  const auto voteForOneSlot = [](const std::string& pubKey) {
    Bytes data;
    Utils::appendBytes(data, UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<std::string, uint64_t>("voteSlots").value));
    Utils::appendBytes(data, ABI::Encoder::encodeData<std::string, uint64_t>(pubKey, 1));
    return data;
  };

  SccbEnv live("edgeDiscardedSlotQuorum", sccbValidatorAKey);
  sccbInitChain(live.state);
  live.state.setBalance(voterA.address, funded);
  live.state.setBalance(voterB.address, funded);
  sccbAdvanceEmptyBlocks(live.state, 2, 11);
  REQUIRE(live.state.getSystemContract()->getNumSlots() == 2);
  REQUIRE(live.state.getNativeNonce(voterA.address) == 0);
  REQUIRE(live.state.getNativeNonce(voterB.address) == 0);

  // The first height-11 vote uses a real host, but the RPC simulation discards
  // its targetSlots_ entry and targetSlotsModified_ flag together.
  const Bytes simulatedVote = voteForOneSlot(validatorA);
  Gas simulationGas(sccbGasLimit);
  EncodedCallMessage simulation(voterA.address, system, simulationGas,
                                uint256_t(0), simulatedVote);
  REQUIRE_NOTHROW(live.state.ethCall(EncodedMessageVariant{simulation}, std::nullopt));
  CHECK(live.state.getSystemContract()->getNumSlots() == 2);
  sccbAdvanceEmptyBlocks(live.state, 12, 12);
  REQUIRE(live.state.getSystemContract()->getNumSlots() == 2);
  CHECK(live.state.getNativeNonce(voterA.address) == 0);
  CHECK(live.state.getNativeBalance(voterA.address) == funded);

  const std::string snapshot = live.path + "/discarded-slot-vote-12";
  live.state.saveSnapshot(snapshot);
  SccbEnv replay("edgeSlotQuorumReplay", sccbValidatorAKey);
  replay.state.loadSnapshot(snapshot, false);
  REQUIRE(replay.state.getHeight() == 12);
  REQUIRE(replay.state.getSystemContract()->getNumSlots() == 2);
  REQUIRE(replay.state.getNativeNonce(voterA.address) == 0);
  REQUIRE(replay.state.getNativeNonce(voterB.address) == 0);

  // B alone is below the two-of-two quorum. A leaked simulated vote would
  // incorrectly lower the slot count in this block's hostless finalizer.
  const Bytes voteB = voteForOneSlot(validatorB);
  uint256_t burnedB = 0;
  REQUIRE(sccbRunTx(replay.state, voterB, voteB, uint256_t(0), replay.chainId,
                    13, 13, &burnedB));
  CHECK(replay.state.getSystemContract()->getNumSlots() == 2);
  CHECK(replay.state.getNativeNonce(voterB.address) == 1);
  CHECK(replay.state.getNativeNonce(voterA.address) == 0);
  CHECK(replay.state.getNativeBalance(voterB.address) == funded - burnedB);
  CHECK(burnedB > 0);

  // A's later committed vote completes the quorum and must survive another
  // hostless finalizer and snapshot reload.
  const Bytes voteA = voteForOneSlot(validatorA);
  uint256_t burnedA = 0;
  REQUIRE(sccbRunTx(replay.state, voterA, voteA, uint256_t(0), replay.chainId,
                    14, 14, &burnedA));
  REQUIRE(replay.state.getSystemContract()->getNumSlots() == 1);
  CHECK(replay.state.getNativeNonce(voterA.address) == 1);
  CHECK(replay.state.getNativeBalance(voterA.address) == funded - burnedA);
  CHECK(burnedA > 0);
  const std::string finalSnapshot = replay.path + "/committed-slot-vote-14";
  replay.state.saveSnapshot(finalSnapshot);
  SccbEnv restored("edgeSlotQuorumRestored", sccbValidatorAKey);
  restored.state.loadSnapshot(finalSnapshot, false);
  CHECK(restored.state.getHeight() == 14);
  CHECK(restored.state.getSystemContract()->getNumSlots() == 1);
  CHECK(restored.state.getNativeNonce(voterA.address) == 1);
  CHECK(restored.state.getNativeNonce(voterB.address) == 1);
  CHECK(restored.state.getNativeBalance(voterA.address) == funded - burnedA);
  CHECK(restored.state.getNativeBalance(voterB.address) == funded - burnedB);
}

TEST_CASE("Cumulative SystemContract claims stay within uint64 bounds [system-cumulative-claim-bounds]",
          "[integration][core][system-cumulative-claim-bounds]") {
  const Address systemContract = ProtocolContractAddresses.at("SystemContract");
  const uint256_t unit(sccbScale);
  const uint256_t feeBudget = 8 * sccbMaxFee;
  const uint256_t maxEncoded(std::numeric_limits<uint64_t>::max());
  const std::string validatorAStr = sccbPubKeyString(sccbValidatorA);
  const std::string validatorBStr = sccbPubKeyString(sccbValidatorB);

  SECTION("repeated individually encodable stakes cannot wrap the liquid claim") {
    SccbEnv env("sccbStakeOverflow", sccbCallerKey);
    sccbInitChain(env.state);
    env.state.setBalance(env.caller.address, (maxEncoded + uint256_t(10)) * unit + feeBudget);

    const uint64_t firstStake = std::numeric_limits<uint64_t>::max() / 2 + 1;
    const uint64_t secondStake = firstStake; // firstStake + secondStake == UINT64_MAX + 1

    REQUIRE(env.run(sccbStakeData(),
      uint256_t(firstStake) * unit, 2));
    CHECK(env.state.getNativeBalance(systemContract) == uint256_t(firstStake) * unit);

    const bool secondAccepted = env.run(sccbStakeData(), uint256_t(secondStake) * unit, 3);
    // Fixed: the over-width cumulative claim is rejected and the message checkpoint
    // discards its value transfer. Baseline: the sum wraps to zero and the stake is kept.
    CHECK_FALSE(secondAccepted);
    CHECK(env.state.getNativeBalance(systemContract) == uint256_t(firstStake) * unit);
    CHECK(env.state.getNativeBalance(env.caller.address)
          == (maxEncoded + uint256_t(10) - uint256_t(firstStake)) * unit
            + feeBudget - env.callerBurnedFees);

    // Read back the stored uint64 liquid claim through one accepted top-up, one
    // rejected over-width deposit and one accepted withdrawal. The native reserve
    // alone can look consistent after a checkpoint rollback even if the stored
    // stakes_ cell had already wrapped, so this sequence fails unless the rejected
    // message left the claim exactly at firstStake.
    const uint64_t topUp = std::numeric_limits<uint64_t>::max() - firstStake;
    REQUIRE(env.run(sccbStakeData(),
      uint256_t(topUp) * unit, 4));
    CHECK(env.state.getNativeBalance(systemContract) == maxEncoded * unit);

    const bool overWidthAccepted = env.run(sccbStakeData(), uint256_t(1) * unit, 5);
    CHECK_FALSE(overWidthAccepted);
    CHECK(env.state.getNativeBalance(systemContract) == maxEncoded * unit);

    REQUIRE(env.run(sccbUnstakeData(uint256_t(topUp) * unit),
      uint256_t(0), 6));
    CHECK(env.state.getNativeBalance(systemContract) == uint256_t(firstStake) * unit);
  }

  SECTION("exact uint64 boundary deposits are accepted without loss") {
    SccbEnv env("sccbStakeBoundary", sccbCallerKey);
    sccbInitChain(env.state);
    env.state.setBalance(env.caller.address, (maxEncoded + uint256_t(10)) * unit + feeBudget);

    const uint64_t firstStake = std::numeric_limits<uint64_t>::max() / 2;
    const uint64_t secondStake = std::numeric_limits<uint64_t>::max() - firstStake;

    REQUIRE(env.run(sccbStakeData(),
      uint256_t(firstStake) * unit, 2));
    REQUIRE(env.run(sccbStakeData(),
      uint256_t(secondStake) * unit, 3));

    CHECK(env.state.getNativeBalance(systemContract) == maxEncoded * unit);
    CHECK(env.state.getNativeBalance(env.caller.address)
          == uint256_t(10) * unit + feeBudget - env.callerBurnedFees);
  }

  SECTION("oversized undelegate debits only the clamped claim from delegation and votes") {
    SccbEnv env("sccbUndelegateClamp", sccbCallerKey);
    sccbInitChain(env.state);
    env.state.setBalance(env.caller.address, uint256_t(10'000) * unit + feeBudget);
    sccbRegisterSelfDelegation(env, sccbValidatorAKey, validatorAStr, 2);
    sccbRegisterSelfDelegation(env, sccbValidatorBKey, validatorBStr, 4);

    REQUIRE(env.run(sccbStakeData(),
      uint256_t(1'000) * unit, 6));
    REQUIRE(env.run(sccbDelegateData(validatorAStr, uint256_t(100) * unit), uint256_t(0), 7));
    REQUIRE(env.run(sccbDelegateData(validatorBStr, uint256_t(200) * unit), uint256_t(0), 8));
    // Validator A's aggregate votes are its 1-unit self-delegation plus the
    // caller's 100-unit claim.
    REQUIRE(sccbValidatorVotes(env.state, sccbValidatorA) == 101);

    // Caller delegation to A is 100 units. Requesting 101 (one above the claim but
    // still inside A's 101 aggregate votes) is accepted by the unfixed code as
    // well; that code subtracts the raw 101 from the 100-unit per-user destination,
    // which wraps it to UINT64_MAX and records a 101 vote delta.
    const bool clampedAccepted = env.run(sccbUndelegateData(validatorAStr, uint256_t(101) * unit),
      uint256_t(0), 9);
    CHECK(clampedAccepted);

    // The clamped 100-unit debit must erase the claim destination, so a follow-up
    // undelegate has no destination and is rejected. A partial fix that clamps
    // only the vote delta and the liquid credit but leaves the raw per-user
    // subtraction would still accept this and mint another unit of stake.
    const bool followUpAccepted = env.run(sccbUndelegateData(validatorAStr, uint256_t(1) * unit),
      uint256_t(0), 10);
    CHECK_FALSE(followUpAccepted);

    // The single effective amount is also the vote delta, so only the caller's
    // 100-unit claim leaves A; the validator's own 1-unit self-delegation remains.
    // The unfixed raw-101 delta would retire A to zero votes instead.
    CHECK(sccbValidatorVotes(env.state, sccbValidatorA) == 1);

    // Liquid claim after the clamp is 800 units, so withdrawing 750 must succeed.
    const bool unstakeAccepted = env.run(sccbUnstakeData(uint256_t(750) * unit), uint256_t(0), 11);
    CHECK(unstakeAccepted);
    // 250 units of caller claim plus the two 1-unit validator self-stakes.
    CHECK(env.state.getNativeBalance(systemContract) == uint256_t(252) * unit);
    CHECK(env.state.getNativeBalance(env.caller.address)
          == uint256_t(9'750) * unit + feeBudget - env.callerBurnedFees);
  }

  SECTION("returned multi-validator claim that would wrap is rejected atomically") {
    SccbEnv env("sccbReturnedClaimOverflow", sccbCallerKey);
    sccbInitChain(env.state);
    env.state.setBalance(env.caller.address, (maxEncoded + uint256_t(1'000)) * unit + feeBudget);
    sccbRegisterSelfDelegation(env, sccbValidatorAKey, validatorAStr, 2);
    sccbRegisterSelfDelegation(env, sccbValidatorBKey, validatorBStr, 4);

    REQUIRE(env.run(sccbStakeData(),
                      maxEncoded * unit, 6));
    REQUIRE(env.run(sccbDelegateData(validatorAStr, uint256_t(100) * unit), uint256_t(0), 7));
    REQUIRE(env.run(sccbDelegateData(validatorBStr, uint256_t(200) * unit), uint256_t(0), 8));
    REQUIRE(env.run(sccbStakeData(),
      uint256_t(100) * unit, 9));

    // Return A's own 100-unit claim exactly: stakes_ becomes UINT64_MAX - 100 and
    // A's aggregate votes drop from 101 to 1, so the unfixed vote check accepts
    // this step and does not mask the returned-claim overflow below.
    REQUIRE(env.run(sccbUndelegateData(validatorAStr, uint256_t(100) * unit), uint256_t(0), 10));

    // Returning B's 200-unit claim would make stakes_ UINT64_MAX + 100: the
    // checked credit must reject the whole message. The old code instead
    // wraps the liquid claim to 99 and accepts, so this assertion isolates the
    // cumulative liquid-stake overflow rather than a vote-delta underflow.
    const bool returnedAccepted = env.run(sccbUndelegateData(validatorBStr, uint256_t(200) * unit),
      uint256_t(0), 11);
    CHECK_FALSE(returnedAccepted);

    // The message checkpoint must roll back the delegation debit that runs before
    // the throwing credit: B's destination and aggregate votes survive the
    // rejected message, and a smaller follow-up claim is still payable.
    CHECK(sccbValidatorVotes(env.state, sccbValidatorB) == 201);
    const bool followUpAccepted = env.run(sccbUndelegateData(validatorBStr, uint256_t(1) * unit),
      uint256_t(0), 12);
    CHECK(followUpAccepted);
    CHECK(sccbValidatorVotes(env.state, sccbValidatorB) == 200);

    // Caller claims plus the two 1-unit validator self-stakes.
    CHECK(env.state.getNativeBalance(systemContract) == (maxEncoded + uint256_t(102)) * unit);
    CHECK(env.state.getNativeBalance(env.caller.address)
          == uint256_t(900) * unit + feeBudget - env.callerBurnedFees);
  }
}

// ---------------------------------------------------------------------------
// End-to-end type-2 access-list pipeline oracle: CheckTx, PrepareProposal,
// ProcessProposal, finalized decode (Comet block and /block RPC), RPC
// accessList emission, and snapshot replay. Every transaction here is the
// independent literal signed vector built above, so this source compiles and
// fails in the old code, where a nonempty list is rejected before any
// state or mempool effect.
// ---------------------------------------------------------------------------
namespace {
  class AccessListRpcProbe : public Blockchain {
   public:
    using Blockchain::Blockchain;
    using Blockchain::getEIP1559TransactionJson;
  };
}

TEST_CASE("Type-2 access list survives admission and output pipelines [access-list-pipeline]",
          "[integration][core][access-list-pipeline]") {
  using namespace AccessListAdmission;
  const std::string path = SDKTestSuite::createTestDumpPath("accessListPipeline");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  // The probe subclass is the primary node so the RPC formatting oracle runs on
  // the same open database instead of reopening the same RocksDB root (which
  // fails with "No locks available" while the first instance is alive).
  AccessListRpcProbe blockchain(options, path);
  State& state = blockchain.state();
  stmInitChain(blockchain, options, 5, 100);

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97c2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const uint256_t fundedBalance = uint256_t(1) << 100;
  state.setBalance(sender.address, fundedBalance);
  REQUIRE(state.getNativeBalance(sender.address) == fundedBalance);

  // Leading zero bytes make the storage-key width observable: RPC output must
  // stay 32-byte DATA (0x00..0011), not a trimmed quantity (0x11).
  Bytes key1(32, 0x00);
  key1[31] = 0x11;
  Bytes key2(32, 0x00);
  key2[31] = 0x22;
  const Bytes list = alAccessList({alEntry(alAddressBytes(recipient), {key1, key2})});
  const Bytes raw = alSigned(options.getChainID(), 30'000,
                             alToItem(alAddressBytes(recipient)), list, sender.privKey);
  REQUIRE(raw.front() == 0x02);

  // CheckTx: the nonempty list is admitted and no durable or mempool side
  // effect is applied before the transaction is actually included.
  int64_t gasWanted = 0;
  bool accepted = false;
  REQUIRE_NOTHROW(blockchain.checkTx(raw, false, gasWanted, accepted));
  REQUIRE(accepted);
  CHECK(state.getHeight() == 5);
  CHECK(state.getNativeBalance(sender.address) == fundedBalance);
  CHECK(state.getNativeNonce(sender.address) == 0);
  const std::shared_ptr<TxBlock> mempoolTx = blockchain.getUnconfirmedTx(Utils::sha3(raw));
  REQUIRE(mempoolTx != nullptr);
  CHECK(mempoolTx->rlpSerialize() == raw);
  CHECK(mempoolTx->getFrom() == sender.address);

  // Negative admission control: a legacy (non-type-2) envelope is rejected at
  // CheckTx and leaves no height, balance, nonce or mempool effect. Both trees
  // reject it, so this is a control; the nonempty-list acceptance above is the
  // regression signal.
  const Bytes legacyEnvelope = Bytes{0xc0};
  int64_t legacyGasWanted = 0;
  bool legacyAccepted = true;
  try {
    blockchain.checkTx(legacyEnvelope, false, legacyGasWanted, legacyAccepted);
  } catch (...) {
    legacyAccepted = false;
  }
  CHECK_FALSE(legacyAccepted);
  CHECK(state.getHeight() == 5);
  CHECK(state.getNativeBalance(sender.address) == fundedBalance);
  CHECK(state.getNativeNonce(sender.address) == 0);
  CHECK(blockchain.getUnconfirmedTx(Utils::sha3(legacyEnvelope)) == nullptr);

  // PrepareProposal: the transaction is selected and a 32-byte randomness
  // transaction is injected as the last element.
  CometBlock proposal;
  proposal.height = 6;
  proposal.timeNanos = 1'700'000'000'000'000'000ULL;
  proposal.proposerAddr = Bytes(20, 0x33);
  proposal.txs = {raw};
  proposal.hash = Bytes(32, 0x44);
  proposal.prevHash = Bytes(32, 0x55);
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  REQUIRE_NOTHROW(blockchain.buildBlockProposal(100'000'000, proposal, noChange, txIds, injectTxs));
  CHECK_FALSE(noChange);
  REQUIRE(txIds.size() == 1);
  CHECK(txIds.front() == 0);
  REQUIRE(injectTxs.size() == 1);
  CHECK(injectTxs.front().size() == 32);

  // ProcessProposal: the same signed bytes validate when the injected
  // randomness is the last transaction.
  const Bytes randomness(32, 0x42);
  CometBlock decision;
  decision.height = 6;
  decision.timeNanos = proposal.timeNanos;
  decision.proposerAddr = proposal.proposerAddr;
  decision.txs = {raw, randomness};
  decision.hash = proposal.hash;
  decision.prevHash = proposal.prevHash;
  bool proposalAccepted = false;
  REQUIRE_NOTHROW(blockchain.validateBlockProposal(decision, proposalAccepted));
  REQUIRE(proposalAccepted);

  // Finalized decode from a Comet block keeps the exact signed bytes, hash
  // and recovered sender.
  CometBlock finalizedComet;
  finalizedComet.height = 6;
  finalizedComet.timeNanos = proposal.timeNanos;
  finalizedComet.proposerAddr = proposal.proposerAddr;
  finalizedComet.txs = {raw, randomness};
  finalizedComet.hash = proposal.hash;
  finalizedComet.prevHash = proposal.prevHash;
  const FinalizedBlock fromComet = FinalizedBlock::fromCometBlock(finalizedComet);
  CHECK(fromComet.getNHeight() == 6);
  REQUIRE(fromComet.getTxs().size() == 1);
  CHECK(fromComet.getTxs().front()->rlpSerialize() == raw);
  CHECK(fromComet.getTxs().front()->hash() == Utils::sha3(raw));
  CHECK(fromComet.getTxs().front()->getFrom() == sender.address);

  // Finalized decode from a CometBFT /block RPC response keeps the same
  // bytes and hash.
  json rpcBlock = makeCometRpcBlock(6, "2025-01-15T16:46:34Z");
  json rpcTxs = json::array();
  rpcTxs.push_back(base64::encode_into<std::string>(raw.begin(), raw.end()));
  rpcTxs.push_back(base64::encode_into<std::string>(randomness.begin(), randomness.end()));
  rpcBlock["result"]["block"]["data"]["txs"] = rpcTxs;
  const FinalizedBlock fromRpc = FinalizedBlock::fromRPC(rpcBlock);
  CHECK(fromRpc.getNHeight() == 6);
  REQUIRE(fromRpc.getTxs().size() == 1);
  CHECK(fromRpc.getTxs().front()->rlpSerialize() == raw);
  CHECK(fromRpc.getTxs().front()->hash() == Utils::sha3(raw));

  // RPC output: the parsed access list must be reported, not [].
  const TxBlock rpcTx(raw, options.getChainID());
  const json rpcTxJson = blockchain.getEIP1559TransactionJson(rpcTx, nullptr, nullptr, nullptr);
  const json& rpcList = rpcTxJson["accessList"];
  REQUIRE(rpcList.is_array());
  REQUIRE(rpcList.size() == 1);
  CHECK(rpcList.at(0).at("address").get<std::string>()
        == std::string("0x13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const json& rpcKeys = rpcList.at(0).at("storageKeys");
  REQUIRE(rpcKeys.is_array());
  REQUIRE(rpcKeys.size() == 2);
  CHECK(rpcKeys.at(0).get<std::string>()
        == std::string("0x") + std::string(62, '0') + std::string("11"));
  CHECK(rpcKeys.at(1).get<std::string>()
        == std::string("0x") + std::string(62, '0') + std::string("22"));

  // Snapshot save/load preserves the account state and the signed vector is
  // still admitted after replay.
  const std::string snapshotPath = SDKTestSuite::createTestDumpPath("accessListPipelineSnapshot");
  state.saveSnapshot(snapshotPath);
  // A replay node must own its own database root: the second Blockchain
  // constructor argument is an instance id, and the data root always comes from
  // Options, so reuse of `options` here would reopen the live database.
  const std::string replayPath = SDKTestSuite::createTestDumpPath("accessListPipelineReplay");
  const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
  REQUIRE(replayOptions.getChainID() == options.getChainID());
  Blockchain replay(replayOptions, replayPath);
  replay.state().loadSnapshot(snapshotPath, false);
  CHECK(replay.state().getHeight() == 5);
  CHECK(replay.state().getNativeBalance(sender.address) == fundedBalance);
  CHECK(replay.state().getNativeNonce(sender.address) == 0);
  const TxBlock reparsed(raw, options.getChainID());
  CHECK(reparsed.rlpSerialize() == raw);
  MempoolModel replayModel;
  CHECK(replay.state().validateTransaction(reparsed, true, &replayModel));
  CHECK(replayModel.count(sender.address) == 1);
}

// ---------------------------------------------------------------------------
// Negative envelope oracle: malformed access-list shapes and legacy/type-1/
// type-3/type-4 envelopes must be rejected at CheckTx, PrepareProposal and
// ProcessProposal before any height, balance, nonce or mempool effect. The
// canonical nonempty vector at the end is the positive
// control, since the old code rejects every nonempty list.
// ---------------------------------------------------------------------------
TEST_CASE("Malformed and unsupported envelopes are rejected at every admission path [access-list-envelopes]",
          "[integration][core][access-list-envelopes]") {
  using namespace AccessListAdmission;
  const std::string path = SDKTestSuite::createTestDumpPath("accessListEnvelopes");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  stmInitChain(blockchain, options, 5, 100);

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97f2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const Bytes address = alAddressBytes(recipient);
  const Bytes key1(32, 0x11);
  const Bytes canonicalList = alAccessList({alEntry(address, {key1})});
  const Bytes canonicalSigned = alSigned(options.getChainID(), 30'000,
                                         alToItem(address), canonicalList, sender.privKey);

  std::vector<Bytes> badLists;
  badLists.push_back(alBytes(address)); // access-list field is not a list
  badLists.push_back(alAccessList({alBytes(address)})); // entry is not a list
  badLists.push_back(alAccessList({alList({alBytes(Bytes(19, 0x00)), alList({})})})); // short address
  badLists.push_back(alAccessList({alList({alBytes(Bytes(21, 0x00)), alList({})})})); // long address
  badLists.push_back(alAccessList({alList({alBytes(address), alList({alBytes(Bytes(31, 0x00))})})})); // short key
  badLists.push_back(alAccessList({alList({alBytes(address), alList({alBytes(Bytes(33, 0x00))})})})); // long key
  badLists.push_back(alAccessList({alList({alBytes(address)})})); // missing storage-key list
  badLists.push_back(alAccessList({alList({alBytes(address), alList({}), alBytes(Bytes{})})})); // extra field

  std::vector<Bytes> envelopes;
  for (const Bytes& list : badLists) {
    envelopes.push_back(alSigned(options.getChainID(), 30'000, alToItem(address), list, sender.privKey));
  }
  for (const uint8_t type : {uint8_t(0x01), uint8_t(0x03), uint8_t(0x04)}) {
    Bytes tagged = canonicalSigned;
    tagged[0] = type;
    envelopes.push_back(tagged);
  }
  envelopes.push_back(Bytes{0xc0}); // legacy RLP-list envelope

  const uint64_t heightBefore = state.getHeight();
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  for (const Bytes& envelope : envelopes) {
    INFO("envelope size=" << envelope.size() << " first="
                          << static_cast<unsigned>(envelope.empty() ? 0 : envelope.front()));
    int64_t gasWanted = 0;
    bool accepted = true;
    REQUIRE_NOTHROW(blockchain.checkTx(envelope, false, gasWanted, accepted));
    CHECK_FALSE(accepted);
    CHECK(blockchain.getUnconfirmedTx(Utils::sha3(envelope)) == nullptr);

    CometBlock proposal;
    proposal.height = heightBefore + 1;
    proposal.timeNanos = 1'700'000'000'000'000'000ULL;
    proposal.proposerAddr = Bytes(20, 0x33);
    proposal.txs = {envelope};
    proposal.hash = Bytes(32, 0x44);
    proposal.prevHash = Bytes(32, 0x55);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    REQUIRE_NOTHROW(blockchain.buildBlockProposal(1'000'000, proposal, noChange, txIds, injectTxs));
    CHECK_FALSE(noChange);
    CHECK(txIds.empty());
    REQUIRE(injectTxs.size() == 1);
    CHECK(injectTxs.front().size() == 32);

    const Bytes randomness(32, 0x42);
    CometBlock decision;
    decision.height = proposal.height;
    decision.timeNanos = proposal.timeNanos;
    decision.proposerAddr = proposal.proposerAddr;
    decision.txs = {envelope, randomness};
    decision.hash = proposal.hash;
    decision.prevHash = proposal.prevHash;
    bool proposalAccepted = true;
    REQUIRE_NOTHROW(blockchain.validateBlockProposal(decision, proposalAccepted));
    CHECK_FALSE(proposalAccepted);

    CHECK(state.getHeight() == heightBefore);
    CHECK(state.getNativeBalance(sender.address) == balanceBefore);
    CHECK(state.getNativeNonce(sender.address) == nonceBefore);
  }

  // Positive control: the canonical nonempty envelope is admitted by every
  // path. In the old code this check fails because the list is rejected.
  int64_t gasWanted = 0;
  bool accepted = false;
  REQUIRE_NOTHROW(blockchain.checkTx(canonicalSigned, false, gasWanted, accepted));
  CHECK(accepted);
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(canonicalSigned)) != nullptr);

  CometBlock proposal;
  proposal.height = heightBefore + 1;
  proposal.timeNanos = 1'700'000'000'000'000'000ULL;
  proposal.proposerAddr = Bytes(20, 0x33);
  proposal.txs = {canonicalSigned};
  proposal.hash = Bytes(32, 0x44);
  proposal.prevHash = Bytes(32, 0x55);
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  REQUIRE_NOTHROW(blockchain.buildBlockProposal(1'000'000, proposal, noChange, txIds, injectTxs));
  CHECK_FALSE(noChange);
  REQUIRE(txIds.size() == 1);
  CHECK(txIds.front() == 0);

  const Bytes randomness(32, 0x42);
  CometBlock decision;
  decision.height = proposal.height;
  decision.timeNanos = proposal.timeNanos;
  decision.proposerAddr = proposal.proposerAddr;
  decision.txs = {canonicalSigned, randomness};
  decision.hash = proposal.hash;
  decision.prevHash = proposal.prevHash;
  bool proposalAccepted = false;
  REQUIRE_NOTHROW(blockchain.validateBlockProposal(decision, proposalAccepted));
  CHECK(proposalAccepted);
}

// ---------------------------------------------------------------------------
// Access-list intrinsic cost oracle: duplicate and multi-address entries are each
// charged exactly once (2400 per address + 1900 per key), so the accept/reject
// boundary sits exactly at the computed intrinsic. The accepted rows fail on
// the old code, which rejects every nonempty list.
// ---------------------------------------------------------------------------
TEST_CASE("Type-2 access list charges duplicate and multi-address entries exactly once [access-list-gas]",
          "[integration][core][access-list-gas]") {
  using namespace AccessListAdmission;
  const std::string path = SDKTestSuite::createTestDumpPath("accessListGas");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97f2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  const Address other(Hex::toBytes("00000000000000000000000000000000000000aa"));
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));

  const Bytes key1(32, 0x11);
  const Bytes key2(32, 0x22);

  // Duplicate address and duplicate key: two entries, three keys total.
  // 21000 + 2 * 2400 + 3 * 1900 = 31500.
  const Bytes duplicateList = alAccessList({
    alEntry(alAddressBytes(recipient), {key1, key2}),
    alEntry(alAddressBytes(recipient), {key1})
  });
  // Two distinct addresses, one key each: 21000 + 2 * 2400 + 2 * 1900 = 29600.
  const Bytes multiList = alAccessList({
    alEntry(alAddressBytes(recipient), {key1}),
    alEntry(alAddressBytes(other), {key2})
  });
  // Single-entry control: 21000 + 2400 + 1900 = 25300.
  const Bytes singleList = alAccessList({alEntry(alAddressBytes(recipient), {key1})});

  struct GasCase {
    const char* label;
    const Bytes* list;
    uint64_t gasLimit;
    uint64_t intrinsic;
    bool admitted;
  };
  const std::array<GasCase, 6> cases{{
    {"duplicate/multi-key at intrinsic", &duplicateList, 31'500, 31'500, true},
    {"duplicate/multi-key one below intrinsic", &duplicateList, 31'499, 31'500, false},
    {"multi-address at intrinsic", &multiList, 29'600, 29'600, true},
    {"multi-address one below intrinsic", &multiList, 29'599, 29'600, false},
    {"single entry at intrinsic", &singleList, 25'300, 25'300, true},
    {"single entry one below intrinsic", &singleList, 25'299, 25'300, false},
  }};

  for (const GasCase& testCase : cases) {
    INFO(testCase.label << " gas=" << testCase.gasLimit);
    const Bytes raw = alSigned(options.getChainID(), testCase.gasLimit,
                               alToItem(alAddressBytes(recipient)), *testCase.list, sender.privKey);
    const TxBlock parsed(raw, options.getChainID());
    REQUIRE(parsed.rlpSerialize() == raw);
    REQUIRE(parsed.hash() == Utils::sha3(raw));
    REQUIRE(parsed.getFrom() == sender.address);
    REQUIRE(parsed.getGasLimit() == uint256_t(testCase.gasLimit));

    MempoolModel model;
    const uint256_t balanceBefore = state.getNativeBalance(sender.address);
    const uint64_t nonceBefore = state.getNativeNonce(sender.address);
    bool admitted = false;
    REQUIRE_NOTHROW(admitted = state.validateTransaction(parsed, true, &model));
    CHECK(admitted == testCase.admitted);
    if (testCase.admitted) {
      CHECK(model.count(sender.address) == 1);
    } else {
      CHECK(model.empty());
    }
    CHECK(state.getNativeBalance(sender.address) == balanceBefore);
    CHECK(state.getNativeNonce(sender.address) == nonceBefore);
  }
}

// ---------------------------------------------------------------------------
// Access-list provenance/replay oracle. BDK defines no
// access-list activation height, so admission is deterministic from genesis and
// must not rewrite historical empty-list hashes. The same signed vectors are
// re-admitted after snapshot replay and at a much later initialized height.
// The nonempty acceptance rows fail in the old code.
// ---------------------------------------------------------------------------
TEST_CASE("Type-2 access list admission is deterministic across heights and replay [access-list-replay]",
          "[integration][core][access-list-replay]") {
  using namespace AccessListAdmission;
  const std::string path = SDKTestSuite::createTestDumpPath("accessListReplay");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();
  stmInitChain(blockchain, options, 5, 100);

  const TestAccount sender(PrivKey(Hex::toBytes(
    "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97f2c58c6ea2038e4fa6d8d")));
  const Address recipient(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));

  const Bytes key1(32, 0x11);
  const Bytes key2(32, 0x22);
  const Bytes emptyRaw = alSigned(options.getChainID(), 21'000,
                                  alToItem(alAddressBytes(recipient)),
                                  alAccessList({}), sender.privKey);
  const Bytes nonemptyRaw = alSigned(options.getChainID(), 27'200,
                                     alToItem(alAddressBytes(recipient)),
                                     alAccessList({alEntry(alAddressBytes(recipient), {key1, key2})}),
                                     sender.privKey);

  // The historical empty-list envelope keeps its exact bytes and hash.
  const TxBlock emptyTx(emptyRaw, options.getChainID());
  const auto emptyHash = Utils::sha3(emptyRaw);
  CHECK(emptyTx.rlpSerialize() == emptyRaw);
  CHECK(emptyTx.hash() == emptyHash);
  MempoolModel emptyModel;
  CHECK(state.validateTransaction(emptyTx, true, &emptyModel));

  // Admission at the initialized height.
  const TxBlock nonemptyTx(nonemptyRaw, options.getChainID());
  MempoolModel modelAtHeight;
  CHECK(state.validateTransaction(nonemptyTx, true, &modelAtHeight));
  CHECK(modelAtHeight.count(sender.address) == 1);

  const std::string snapshotPath = SDKTestSuite::createTestDumpPath("accessListReplaySnapshot");
  state.saveSnapshot(snapshotPath);
  const std::string replayPath = SDKTestSuite::createTestDumpPath("accessListReplayNode");
  const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
  Blockchain replay(replayOptions, replayPath);
  replay.state().loadSnapshot(snapshotPath, false);
  CHECK(replay.state().getHeight() == 5);
  CHECK(replay.state().getNativeBalance(sender.address) == uint256_t(1'000'000'000'000'000'000ULL));

  const TxBlock reparsed(nonemptyRaw, options.getChainID());
  CHECK(reparsed.rlpSerialize() == nonemptyRaw);
  CHECK(reparsed.hash() == Utils::sha3(nonemptyRaw));
  MempoolModel replayModel;
  CHECK(replay.state().validateTransaction(reparsed, true, &replayModel));
  CHECK(replayModel.count(sender.address) == 1);

  const TxBlock emptyReparsed(emptyRaw, options.getChainID());
  CHECK(emptyReparsed.rlpSerialize() == emptyRaw);
  CHECK(emptyReparsed.hash() == emptyHash);
  MempoolModel replayEmptyModel;
  CHECK(replay.state().validateTransaction(emptyReparsed, true, &replayEmptyModel));

  // A node initialized at a much later height admits the same vector, showing
  // admission is not accidentally height-dependent.
  const std::string laterPath = SDKTestSuite::createTestDumpPath("accessListReplayLater");
  const Options laterOptions = SDKTestSuite::getOptionsForTest(laterPath);
  Blockchain later(laterOptions, laterPath);
  stmInitChain(later, laterOptions, 100, 1'000);
  later.state().setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const TxBlock laterTx(nonemptyRaw, options.getChainID());
  MempoolModel laterModel;
  CHECK(later.state().validateTransaction(laterTx, true, &laterModel));
  CHECK(laterModel.count(sender.address) == 1);
}

// ---------------------------------------------------------------------------
// Regression oracle for the block resource budget.
//
// The activation-bound block gas budget is independently pinned to the literal
// 30'000'000 below; byte limits are tracked separately by the product code and
// are never conflated with gas. These tests drive the real CheckTx,
// PrepareProposal, ProcessProposal, incoming FinalizeBlock and
// State::processBlock/replay paths without starting CometBFT, RPC or P2P.
// In the old code CheckTx never populates gas_wanted and no product
// path enforces the cumulative gas budget, so the regression rows are
// behavioural rather than textual.
// ---------------------------------------------------------------------------
namespace {
  constexpr uint64_t brbBudget = 30'000'000;
  constexpr uint64_t brbOsakaTxCap = 16'777'216;

  TestAccount brbSenderA() {
    return TestAccount(PrivKey(Hex::toBytes(
      "ce974dad85cf9593db9d5c3e89ca8c67ca0f841dc97f2c58c6ea2038e4fa6d8d")));
  }

  TestAccount brbSenderB() {
    return TestAccount(PrivKey(Hex::toBytes(
      "1111111111111111111111111111111111111111111111111111111111111111")));
  }

  Address brbRecipient() {
    return Address(Hex::toBytes("13b5c424686de186bc5268d5cfe6aa4200ca9aee"));
  }

  Bytes brbRaw(
    const TestAccount& sender, const Options& options, const uint64_t nonce,
    const uint64_t gasLimit, const uint64_t maxFeePerGas
  ) {
    return TxBlock(
      brbRecipient(), sender.address, Bytes{}, options.getChainID(),
      uint256_t(nonce), uint256_t(0), uint256_t(0),
      uint256_t(maxFeePerGas), uint256_t(gasLimit), sender.privKey
    ).rlpSerialize();
  }

  std::shared_ptr<TxBlock> brbParsed(
    const TestAccount& sender, const Options& options, const uint64_t nonce,
    const uint64_t gasLimit, const uint64_t maxFeePerGas
  ) {
    const Bytes raw = brbRaw(sender, options, nonce, gasLimit, maxFeePerGas);
    return std::make_shared<TxBlock>(raw, options.getChainID());
  }

  void brbFund(State& state) {
    const uint256_t balance(1'000'000'000'000'000'000ULL);
    state.setBalance(brbSenderA().address, balance);
    state.setBalance(brbSenderB().address, balance);
  }

  void brbCometBlock(CometBlock& block, const std::vector<Bytes>& txs, const uint64_t height) {
    block.height = height;
    block.timeNanos = 1'700'000'000'000'000'000ULL;
    block.proposerAddr = stmProposerAddress();
    block.txs = txs;
    block.hash = Bytes(32, 0x44);
    block.prevHash = Bytes(32, 0x55);
  }

  FinalizedBlock brbFinalized(
    std::vector<std::shared_ptr<TxBlock>> txs, const uint64_t height
  ) {
    return FinalizedBlock(
      Address(stmProposerAddress()), Hash(), Hash(), 1'700'000'000'000'000ULL,
      height, std::move(txs), Hash(), Hash()
    );
  }

  struct BrbTxSpec {
    const TestAccount* sender;
    uint64_t nonce;
    uint64_t gasLimit;
    uint64_t maxFeePerGas;
  };

  struct BrbProposal {
    uint64_t chainId = 0;
    std::vector<Bytes> txs;
    std::vector<size_t> txIds;
    bool noChange = true;
    std::vector<Bytes> injectTxs;
  };

  BrbProposal brbBuildProposal(const std::string& name, const std::vector<BrbTxSpec>& specs) {
    const std::string path = SDKTestSuite::createTestDumpPath("brbProposal" + name);
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());

    BrbProposal result;
    result.chainId = options.getChainID();
    for (const BrbTxSpec& spec : specs) {
      result.txs.push_back(
        brbRaw(*spec.sender, options, spec.nonce, spec.gasLimit, spec.maxFeePerGas)
      );
    }
    CometBlock block;
    brbCometBlock(block, result.txs, 11);
    blockchain.buildBlockProposal(
      100'000'000, block, result.noChange, result.txIds, result.injectTxs
    );
    return result;
  }

  bool brbValidateProposal(
    const std::string& name, const std::vector<BrbTxSpec>& specs, const size_t randomnessSize
  ) {
    const std::string path = SDKTestSuite::createTestDumpPath("brbValidate" + name);
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());

    std::vector<Bytes> txs;
    for (const BrbTxSpec& spec : specs) {
      txs.push_back(brbRaw(*spec.sender, options, spec.nonce, spec.gasLimit, spec.maxFeePerGas));
    }
    txs.push_back(Bytes(randomnessSize, 0x42));
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool accept = false;
    blockchain.validateBlockProposal(block, accept);
    return accept;
  }
}

TEST_CASE("CheckTx populates gas_wanted for every accepted transaction [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount sender = brbSenderA();
  const std::array<uint64_t, 3> gasLimits{{21'000, 25'000, 16'777'216}};
  for (const uint64_t gasLimit : gasLimits) {
    INFO("gasLimit=" << gasLimit);
    const std::string path = SDKTestSuite::createTestDumpPath(
      "brbCheckTx" + std::to_string(gasLimit));
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const Bytes raw = brbRaw(sender, options, 0, gasLimit, fixedPrice);
    int64_t gasWanted = -1;
    bool accepted = false;
    REQUIRE_NOTHROW(blockchain.checkTx(raw, false, gasWanted, accepted));
    REQUIRE(accepted);
    CHECK(gasWanted == static_cast<int64_t>(gasLimit));
    CHECK(gasWanted > 0);
    CHECK(blockchain.getUnconfirmedTx(Utils::sha3(raw)) != nullptr);
  }

  // A rejected transaction must not advertise positive gas_wanted.
  const std::string path = SDKTestSuite::createTestDumpPath("brbCheckTxRejected");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  const Bytes raw = brbRaw(sender, options, 0, 20'999, fixedPrice);
  int64_t gasWanted = -1;
  bool accepted = true;
  REQUIRE_NOTHROW(blockchain.checkTx(raw, false, gasWanted, accepted));
  CHECK_FALSE(accepted);
  CHECK_FALSE(gasWanted > 0);
}

TEST_CASE("PrepareProposal enforces the cumulative block gas budget [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const TestAccount b = brbSenderB();

  const auto checkIncludedGas = [](const BrbProposal& result) {
    uint256_t includedGas = 0;
    for (const size_t idx : result.txIds) {
      REQUIRE(idx < result.txs.size());
      const TxBlock parsed(result.txs[idx], result.chainId);
      includedGas += parsed.getGasLimit();
    }
    CHECK(includedGas <= uint256_t(brbBudget));
  };

  SECTION("exactly at budget") {
    const BrbProposal result = brbBuildProposal("exact", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 15'000'000, fixedPrice}
    });
    CHECK(result.txIds.size() == 2);
    CHECK_FALSE(result.noChange);
    REQUIRE(result.injectTxs.size() == 1);
    CHECK(result.injectTxs.front().size() == 32);
    checkIncludedGas(result);
  }

  SECTION("one below budget") {
    const BrbProposal result = brbBuildProposal("below", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 14'999'999, fixedPrice}
    });
    CHECK(result.txIds.size() == 2);
    checkIncludedGas(result);
  }

  SECTION("one above budget") {
    const BrbProposal result = brbBuildProposal("above", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 15'000'001, fixedPrice}
    });
    CHECK(result.txIds.size() == 1);
    checkIncludedGas(result);
  }

  SECTION("third transaction over budget") {
    const BrbProposal result = brbBuildProposal("third", {
      {&a, 0, 11'000'000, fixedPrice}, {&a, 1, 11'000'000, fixedPrice}, {&a, 2, 11'000'000, fixedPrice}
    });
    CHECK(result.txIds.size() == 2);
    checkIncludedGas(result);
  }

  SECTION("across accounts exactly at budget") {
    const BrbProposal result = brbBuildProposal("accountsExact", {
      {&a, 0, 15'000'000, fixedPrice}, {&b, 0, 15'000'000, fixedPrice}
    });
    CHECK(result.txIds.size() == 2);
    checkIncludedGas(result);
  }

  SECTION("across accounts one above budget") {
    const BrbProposal result = brbBuildProposal("accountsAbove", {
      {&a, 0, 15'000'000, fixedPrice}, {&b, 0, 15'000'001, fixedPrice}
    });
    CHECK(result.txIds.size() == 1);
    checkIncludedGas(result);
  }

  SECTION("same-nonce replacement ranks by fixed-price reservation") {
    const BrbProposal result = brbBuildProposal("replacement", {
      {&a, 0, 10'000'000, 4'000'000'000ULL},
      {&a, 0, 12'000'000, fixedPrice},
      {&a, 1, 10'000'000, fixedPrice}
    });
    REQUIRE(result.txIds.size() == 2);
    CHECK(result.txIds[0] == 1);
    CHECK(result.txIds[1] == 2);
    checkIncludedGas(result);
  }

  SECTION("proposer input order does not change nonce ordering") {
    const BrbProposal result = brbBuildProposal("nonceOrder", {
      {&a, 1, 10'000'000, fixedPrice}, {&a, 0, 10'000'000, fixedPrice}
    });
    REQUIRE(result.txIds.size() == 2);
    CHECK(result.txIds[0] == 1);
    CHECK(result.txIds[1] == 0);
    checkIncludedGas(result);
  }
}

TEST_CASE("ProcessProposal independently recomputes the block gas budget [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const TestAccount b = brbSenderB();

  SECTION("exactly at budget with randomness is accepted") {
    CHECK(brbValidateProposal("exact", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 15'000'000, fixedPrice}
    }, 32));
  }

  SECTION("one below budget is accepted") {
    CHECK(brbValidateProposal("below", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 14'999'999, fixedPrice}
    }, 32));
  }

  SECTION("one above budget is rejected") {
    CHECK_FALSE(brbValidateProposal("above", {
      {&a, 0, 15'000'000, fixedPrice}, {&a, 1, 15'000'001, fixedPrice}
    }, 32));
  }

  SECTION("cumulative over-budget across transactions is rejected") {
    CHECK_FALSE(brbValidateProposal("cumulative", {
      {&a, 0, 11'000'000, fixedPrice}, {&a, 1, 11'000'000, fixedPrice}, {&a, 2, 11'000'000, fixedPrice}
    }, 32));
  }

  SECTION("over-budget across accounts is rejected") {
    CHECK_FALSE(brbValidateProposal("accounts", {
      {&a, 0, 15'000'000, fixedPrice}, {&b, 0, 15'000'001, fixedPrice}
    }, 32));
  }

  SECTION("nonce order is not trusted") {
    CHECK_FALSE(brbValidateProposal("nonceOrder", {
      {&a, 1, 10'000'000, fixedPrice}, {&a, 0, 10'000'000, fixedPrice}
    }, 32));
  }

  SECTION("randomness must be a 32-byte payload") {
    CHECK_FALSE(brbValidateProposal("randomness", {
      {&a, 0, 15'000'000, fixedPrice}
    }, 31));
  }
}

TEST_CASE("FinalizeBlock and replay reject over-budget bodies before mutation [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();

  SECTION("over-budget decided body is rejected without partial state") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbProcessOver");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const uint256_t balanceBefore = blockchain.state().getNativeBalance(a.address);
    const uint64_t nonceBefore = blockchain.state().getNativeNonce(a.address);
    std::vector<std::shared_ptr<TxBlock>> txs{
      brbParsed(a, options, 0, 11'000'000, fixedPrice),
      brbParsed(a, options, 1, 11'000'000, fixedPrice),
      brbParsed(a, options, 2, 11'000'000, fixedPrice),
    };
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    CHECK_THROWS_AS(
      blockchain.state().processBlock(brbFinalized(txs, 11), succeeded, gasUsed, validatorUpdates),
      DynamicException
    );
    CHECK(blockchain.state().getHeight() == 10);
    CHECK(blockchain.state().getNativeBalance(a.address) == balanceBefore);
    CHECK(blockchain.state().getNativeNonce(a.address) == nonceBefore);
    CHECK(succeeded.empty());
    CHECK(gasUsed.empty());
    CHECK(validatorUpdates.empty());

    // Restart/replay observes the same unmutated state.
    const std::string snapshotPath = SDKTestSuite::createTestDumpPath("brbProcessOverSnapshot");
    blockchain.state().saveSnapshot(snapshotPath);
    const std::string replayPath = SDKTestSuite::createTestDumpPath("brbProcessOverReplay");
    const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
    Blockchain replay(replayOptions, replayPath);
    replay.state().loadSnapshot(snapshotPath, false);
    CHECK(replay.state().getHeight() == 10);
    CHECK(replay.state().getNativeBalance(a.address) == balanceBefore);
    CHECK(replay.state().getNativeNonce(a.address) == nonceBefore);
  }

  SECTION("exactly-at-budget body is accepted and deterministic across nodes") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbProcessExact");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    std::vector<std::shared_ptr<TxBlock>> txs{
      brbParsed(a, options, 0, 15'000'000, fixedPrice),
      brbParsed(a, options, 1, 15'000'000, fixedPrice),
    };
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    REQUIRE_NOTHROW(
      blockchain.state().processBlock(brbFinalized(txs, 11), succeeded, gasUsed, validatorUpdates)
    );
    CHECK(blockchain.state().getHeight() == 11);
    REQUIRE(succeeded.size() == 2);
    CHECK(succeeded[0] == true);
    CHECK(succeeded[1] == true);
    CHECK(gasUsed.size() == 2);

    const std::string twinPath = SDKTestSuite::createTestDumpPath("brbProcessExactTwin");
    const Options twinOptions = SDKTestSuite::getOptionsForTest(twinPath);
    Blockchain twin(twinOptions, twinPath);
    stmInitChain(twin, twinOptions, 10, 1'000);
    brbFund(twin.state());
    std::vector<std::shared_ptr<TxBlock>> twinTxs{
      brbParsed(a, twinOptions, 0, 15'000'000, fixedPrice),
      brbParsed(a, twinOptions, 1, 15'000'000, fixedPrice),
    };
    std::vector<bool> twinSucceeded;
    std::vector<uint64_t> twinGasUsed;
    std::vector<CometValidatorUpdate> twinValidatorUpdates;
    REQUIRE_NOTHROW(
      twin.state().processBlock(
        brbFinalized(twinTxs, 11), twinSucceeded, twinGasUsed, twinValidatorUpdates
      )
    );
    CHECK(twin.state().getHeight() == blockchain.state().getHeight());
    CHECK(twin.state().getNativeBalance(a.address) == blockchain.state().getNativeBalance(a.address));
    CHECK(twin.state().getNativeNonce(a.address) == blockchain.state().getNativeNonce(a.address));
  }
}

TEST_CASE("Incoming finalized block rejects over-budget bodies before publication [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const std::string path = SDKTestSuite::createTestDumpPath("brbIncomingOver");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  const uint256_t balanceBefore = blockchain.state().getNativeBalance(a.address);
  const uint64_t nonceBefore = blockchain.state().getNativeNonce(a.address);

  std::vector<Bytes> rawTxs{
    brbRaw(a, options, 0, 11'000'000, fixedPrice),
    brbRaw(a, options, 1, 11'000'000, fixedPrice),
    brbRaw(a, options, 2, 11'000'000, fixedPrice),
    Bytes(32, 0x42), // block randomness, not a transaction
  };
  std::unique_ptr<CometBlock> block = std::make_unique<CometBlock>();
  brbCometBlock(*block, rawTxs, 11);
  Bytes appHash;
  std::vector<CometExecTxResult> txResults;
  std::vector<CometValidatorUpdate> validatorUpdates;
  CHECK_THROWS_AS(
    blockchain.incomingBlock(std::move(block), appHash, txResults, validatorUpdates),
    DynamicException
  );
  CHECK(blockchain.state().getHeight() == 10);
  CHECK(blockchain.state().getNativeBalance(a.address) == balanceBefore);
  CHECK(blockchain.state().getNativeNonce(a.address) == nonceBefore);
  CHECK(txResults.empty());
  CHECK(validatorUpdates.empty());
}

// Additional block resource budget oracles: gas-domain boundaries,
// failed-body gas accounting, EVMC/RPC propagation, independent byte-limit
// enforcement and restart/replay identity. Every bound is a literal so this
// same source compiles against the unpatched baseline.
namespace {
  Bytes brbRawGas256(
    const TestAccount& sender, const Options& options, const uint64_t nonce,
    const uint256_t& gasLimit, const uint256_t& maxFeePerGas
  ) {
    return TxBlock(
      brbRecipient(), sender.address, Bytes{}, options.getChainID(),
      uint256_t(nonce), uint256_t(0), uint256_t(0), maxFeePerGas,
      gasLimit, sender.privKey
    ).rlpSerialize();
  }

  Bytes brbCreateRaw(
    const TestAccount& sender, const Options& options, const uint64_t nonce,
    const uint64_t gasLimit, const Bytes& initcode, const uint64_t maxFee
  ) {
    return TxBlock(
      std::optional<Address>(), sender.address, initcode, options.getChainID(),
      uint256_t(nonce), uint256_t(0), uint256_t(0), uint256_t(maxFee),
      uint256_t(gasLimit), sender.privKey
    ).rlpSerialize();
  }
}

TEST_CASE("Signed type-2 nonempty access lists survive included blocks and snapshot reload",
          "[integration][core][access-list-inclusion]") {
  using namespace AccessListAdmission;
  const TestAccount sender = brbSenderA();
  const Address recipient = brbRecipient();
  const Bytes key1(32, 0x11);
  const Bytes key2(32, 0x22);
  const Bytes list = alAccessList({alEntry(alAddressBytes(recipient), {key1, key2})});
  // 21000 base + 2400 address + 2 * 1900 storage keys.
  constexpr uint64_t intrinsic = 27'200;
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    DYNAMIC_SECTION("height=" << height) {
      const std::string path = SDKTestSuite::createTestDumpPath(
        "accessListInclusion" + std::to_string(height)
      );
      const Options options = SDKTestSuite::getOptionsForTest(path);
      Blockchain blockchain(options, path);
      stmInitChain(blockchain, options, height - 1, 1'000);
      brbFund(blockchain.state());
      const uint256_t initialBalance = blockchain.state().getNativeBalance(sender.address);
      const Bytes raw = alSigned(options.getChainID(), intrinsic,
        alToItem(alAddressBytes(recipient)), list, sender.privKey);
      const TxBlock parsed(raw, options.getChainID());
      REQUIRE(parsed.rlpSerialize() == raw);
      REQUIRE(parsed.hash() == Utils::sha3(raw));
      REQUIRE(parsed.getFrom() == sender.address);
      REQUIRE(parsed.getTo() == recipient);
      REQUIRE(parsed.getAccessList().size() == 1);
      CHECK(parsed.getAccessList()[0].address == recipient);
      CHECK(parsed.getAccessList()[0].storageKeys == std::vector<Bytes>{key1, key2});

      std::vector<std::shared_ptr<TxBlock>> txs{
        std::make_shared<TxBlock>(raw, options.getChainID())
      };
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> validatorUpdates;
      REQUIRE_NOTHROW(blockchain.state().processBlock(
        brbFinalized(txs, height), succeeded, gasUsed, validatorUpdates
      ));
      REQUIRE(succeeded == std::vector<bool>{true});
      REQUIRE(gasUsed.size() == 1);
      // Height 10 keeps BDK's coarse 21,000 charge, where the larger
      // access-list intrinsic is only an admission floor. From height 11
      // the full type-2 intrinsic is charged exactly once.
      CHECK(gasUsed[0] == (height >= 11 ? intrinsic : 21'000));
      CHECK(blockchain.state().getHeight() == height);
      CHECK(blockchain.state().getNativeNonce(sender.address) == 1);
      CHECK(blockchain.state().getNativeBalance(sender.address) ==
            initialBalance - uint256_t(gasUsed[0]) * fixedPrice);

      const std::string snapshotPath = SDKTestSuite::createTestDumpPath(
        "accessListInclusionSnapshot" + std::to_string(height)
      );
      blockchain.state().saveSnapshot(snapshotPath);
      const std::string replayPath = SDKTestSuite::createTestDumpPath(
        "accessListInclusionReplay" + std::to_string(height)
      );
      const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
      Blockchain replay(replayOptions, replayPath);
      replay.state().loadSnapshot(snapshotPath, false);
      CHECK(replay.state().getHeight() == height);
      CHECK(replay.state().getNativeNonce(sender.address) == 1);
      CHECK(replay.state().getNativeBalance(sender.address) ==
            blockchain.state().getNativeBalance(sender.address));
    }
  }
}

namespace {
  Bytes targetRaw(
    const uint64_t chainId, const Bytes& destinationItem,
    const Bytes& initcode, const PrivKey& key
  ) {
    using namespace AccessListAdmission;
    auto fields = alBaseFields(chainId, 1'000'000, destinationItem, alAccessList({}));
    fields[7] = alBytes(initcode);
    const Bytes unsignedList = alList(fields);
    Bytes preimage{0x02};
    preimage.insert(preimage.end(), unsignedList.begin(), unsignedList.end());
    const Signature signature = Secp256k1::sign(Utils::sha3(preimage), key);
    const auto r = signature.view(0, 32);
    const auto s = signature.view(32, 32);
    fields.push_back(alScalar(signature[64]));
    fields.push_back(alBytes(alStripLeadingZeros(Bytes(r.begin(), r.end()))));
    fields.push_back(alBytes(alStripLeadingZeros(Bytes(s.begin(), s.end()))));
    const Bytes signedList = alList(fields);
    Bytes raw{0x02};
    raw.insert(raw.end(), signedList.begin(), signedList.end());
    return raw;
  }
}

TEST_CASE("Signed type-2 absent and zero destinations execute distinct included paths",
          "[integration][core][target-execution]") {
  const TestAccount sender = brbSenderA();
  // The same nonempty input becomes initcode for CREATE and calldata for CALL.
  // It returns a one-byte STOP runtime when executed as initcode.
  const Bytes initcode = Hex::toBytes("600060005360016000f3");
  const Address created = generateContractAddress(uint64_t(0), sender.address);
  for (const uint64_t height : {uint64_t(10), uint64_t(11)}) {
    for (const bool presentZero : {false, true}) {
      DYNAMIC_SECTION("height=" << height << " presentZero=" << presentZero) {
        const std::string path = SDKTestSuite::createTestDumpPath(
          "targetExecution" + std::to_string(height) + (presentZero ? "Call" : "Create")
        );
        const Options options = SDKTestSuite::getOptionsForTest(path);
        Blockchain blockchain(options, path);
        stmInitChain(blockchain, options, height - 1, 1'000);
        brbFund(blockchain.state());
        const Bytes destinationItem = AccessListAdmission::alToItem(
          presentZero ? Bytes(20, 0) : Bytes{}
        );
        const Bytes raw = targetRaw(
          options.getChainID(), destinationItem, initcode, sender.privKey
        );
        const TxBlock parsed(raw, options.getChainID());
        REQUIRE(parsed.rlpSerialize() == raw);
        REQUIRE(parsed.hash() == Utils::sha3(raw));
        REQUIRE(parsed.getFrom() == sender.address);
        REQUIRE(parsed.hasTo() == presentZero);
        REQUIRE(parsed.getTo() == Address{});
        REQUIRE(parsed.txToMessage().kind == (presentZero ? EVMC_CALL : EVMC_CREATE));

        std::vector<std::shared_ptr<TxBlock>> txs{
          std::make_shared<TxBlock>(raw, options.getChainID())
        };
        std::vector<bool> succeeded;
        std::vector<uint64_t> gasUsed;
        std::vector<CometValidatorUpdate> validatorUpdates;
        REQUIRE_NOTHROW(blockchain.state().processBlock(
          brbFinalized(txs, height), succeeded, gasUsed, validatorUpdates
        ));
        REQUIRE(succeeded == std::vector<bool>{true});
        REQUIRE(gasUsed.size() == 1);
        CHECK(gasUsed[0] > 0);
        CHECK(blockchain.state().getHeight() == height);
        CHECK(blockchain.state().getNativeNonce(sender.address) == 1);
        CHECK(blockchain.state().getNativeNonce(created) == (presentZero ? 0 : 1));
        CHECK(blockchain.state().getNativeNonce(Address{}) == 0);
        const Bytes expectedCode = presentZero ? Bytes{} : Bytes{0x00};
        CHECK(blockchain.state().getContractCode(created) == expectedCode);
        CHECK(blockchain.state().getContractCode(Address{}) == Bytes{});

        const std::string snapshotPath = SDKTestSuite::createTestDumpPath(
          "targetExecutionSnapshot" + std::to_string(height) + (presentZero ? "Call" : "Create")
        );
        blockchain.state().saveSnapshot(snapshotPath);
        const std::string replayPath = SDKTestSuite::createTestDumpPath(
          "targetExecutionReplay" + std::to_string(height) + (presentZero ? "Call" : "Create")
        );
        const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
        Blockchain replay(replayOptions, replayPath);
        replay.state().loadSnapshot(snapshotPath, false);
        CHECK(replay.state().getHeight() == height);
        CHECK(replay.state().getNativeNonce(sender.address) == 1);
        CHECK(replay.state().getNativeNonce(created) == (presentZero ? 0 : 1));
        CHECK(replay.state().getNativeNonce(Address{}) == 0);
        CHECK(replay.state().getContractCode(created) == expectedCode);
        CHECK(replay.state().getContractCode(Address{}) == Bytes{});
      }
    }
  }
}

TEST_CASE("CheckTx gas_wanted domain is checked and never zero or negative [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const auto submit = [&](uint64_t height, const uint256_t& gasLimit, bool& accepted, int64_t& gasWanted) {
    const std::string path = SDKTestSuite::createTestDumpPath("brbCheckTxDomain");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, height - 1, 1'000);
    // 2^100 covers the fixed-price reservation even for INT64_MAX gas.
    blockchain.state().setBalance(a.address, uint256_t("1267650600228229401496703205376"));
    const Bytes raw = brbRawGas256(a, options, 0, gasLimit, uint256_t(fixedPrice));
    accepted = false;
    gasWanted = -1;
    blockchain.checkTx(raw, false, gasWanted, accepted);
  };

  SECTION("zero gas is rejected") {
    bool accepted = true;
    int64_t gasWanted = -1;
    submit(10, uint256_t(0), accepted, gasWanted);
    CHECK_FALSE(accepted);
    CHECK_FALSE(gasWanted > 0);
  }

  SECTION("negative (high-bit) gas is rejected") {
    bool accepted = true;
    int64_t gasWanted = -1;
    submit(10, uint256_t("57896044618658097711785492504343953926634992332820282019728792003956564819968"),
           accepted, gasWanted);
    CHECK_FALSE(accepted);
    CHECK_FALSE(gasWanted > 0);
  }

  SECTION("maxRepresentableGasLimit + 1 is rejected") {
    bool accepted = true;
    int64_t gasWanted = -1;
    submit(10, uint256_t(uint64_t(1) << 63), accepted, gasWanted);
    CHECK_FALSE(accepted);
    CHECK_FALSE(gasWanted > 0);
  }

  SECTION("maxRepresentableGasLimit is accepted with exact signed gas_wanted") {
    bool accepted = false;
    int64_t gasWanted = -1;
    submit(10, uint256_t("9223372036854775807"), accepted, gasWanted);
    REQUIRE(accepted);
    CHECK(gasWanted == int64_t(9223372036854775807LL));
    CHECK(gasWanted > 0);
  }

  SECTION("height 11 accepts exactly the Osaka cap and rejects one more") {
    bool accepted = false;
    int64_t gasWanted = -1;
    submit(11, uint256_t(brbOsakaTxCap), accepted, gasWanted);
    REQUIRE(accepted);
    CHECK(gasWanted == static_cast<int64_t>(brbOsakaTxCap));
    submit(11, uint256_t(brbOsakaTxCap + 1), accepted, gasWanted);
    CHECK_FALSE(accepted);
    CHECK_FALSE(gasWanted > 0);
  }
}

TEST_CASE("Failed transaction bodies still count toward the block gas budget [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const Bytes revertingCreate = Hex::toBytes("60006000fd");
  constexpr uint64_t createGas = 16'000'000;
  constexpr uint64_t remaining = brbBudget - createGas;

  SECTION("PrepareProposal counts a failed CREATE declared gas") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbFailedPrepare");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    std::vector<Bytes> txs{
      brbCreateRaw(a, options, 0, createGas, revertingCreate, fixedPrice),
      brbRaw(a, options, 1, remaining + 1, fixedPrice),
    };
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    blockchain.buildBlockProposal(100'000'000, block, noChange, txIds, injectTxs);
    // The reverting CREATE never succeeds, but its declared gas is still charged.
    // If failed-body gas were ignored the following CALL would fit; it must not.
    REQUIRE(txIds.size() == 1);
    CHECK(txIds[0] == 0);
    CHECK_FALSE(noChange);
    REQUIRE(injectTxs.size() == 1);
    CHECK(injectTxs.front().size() == 32);
  }

  SECTION("PrepareProposal includes both when the failed body fits exactly") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbFailedPrepareFit");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    std::vector<Bytes> txs{
      brbCreateRaw(a, options, 0, createGas, revertingCreate, fixedPrice),
      brbRaw(a, options, 1, remaining, fixedPrice),
    };
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    blockchain.buildBlockProposal(100'000'000, block, noChange, txIds, injectTxs);
    CHECK(txIds == std::vector<size_t>{0, 1});
  }

  SECTION("ProcessProposal rejects a failed-body body over budget") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbFailedProcess");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const auto acceptsBody = [&](uint64_t callGas) {
      const std::vector<Bytes> txs{
        brbCreateRaw(a, options, 0, createGas, revertingCreate, fixedPrice),
        brbRaw(a, options, 1, callGas, fixedPrice),
        Bytes(32, 0x42),
      };
      CometBlock block;
      brbCometBlock(block, txs, 11);
      bool accepted = false;
      blockchain.validateBlockProposal(block, accepted);
      return accepted;
    };
    CHECK(acceptsBody(remaining));
    CHECK_FALSE(acceptsBody(remaining + 1));
  }

  SECTION("processBlock charges gas for a failed body without aborting the block") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbFailedExecute");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const auto balanceBefore = blockchain.state().getNativeBalance(a.address);
    std::vector<std::shared_ptr<TxBlock>> txs{
      std::make_shared<TxBlock>(
        brbCreateRaw(a, options, 0, createGas, revertingCreate, fixedPrice), options.getChainID()
      ),
      brbParsed(a, options, 1, 21'000, fixedPrice),
    };
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    REQUIRE_NOTHROW(
      blockchain.state().processBlock(brbFinalized(txs, 11), succeeded, gasUsed, validatorUpdates)
    );
    CHECK(blockchain.state().getHeight() == 11);
    CHECK(succeeded == std::vector<bool>{false, true});
    REQUIRE(gasUsed.size() == 2);
    CHECK(gasUsed[0] > 0);
    CHECK(gasUsed[0] <= createGas);
    CHECK(gasUsed[1] == 21'000);
    CHECK(blockchain.state().getNativeNonce(a.address) == 2);
    CHECK(blockchain.state().getNativeBalance(a.address) ==
          balanceBefore - uint256_t(gasUsed[0] + gasUsed[1]) * fixedPrice);
  }
}

TEST_CASE("EVMC context exposes the activation-bound block gas limit [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  // Initcode: succeed only when GASLIMIT == 30000000, otherwise revert.
  // PUSH4 0x01c9c380; GASLIMIT; EQ; PUSH1 15; JUMPI; PUSH1 0; PUSH1 0; REVERT;
  // JUMPDEST; PUSH1 0; PUSH1 0; RETURN
  const Bytes gasLimitCheck = Hex::toBytes("6301c9c3804514600f5760006000fd5b60006000f3");
  const std::string path = SDKTestSuite::createTestDumpPath("brbEvmcGasLimit");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  std::vector<std::shared_ptr<TxBlock>> txs{
    std::make_shared<TxBlock>(
      brbCreateRaw(a, options, 0, 1'000'000, gasLimitCheck, fixedPrice), options.getChainID()
    ),
  };
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_NOTHROW(
    blockchain.state().processBlock(brbFinalized(txs, 11), succeeded, gasUsed, validatorUpdates)
  );
  REQUIRE(succeeded.size() == 1);
  CHECK(succeeded[0] == true);
}

TEST_CASE("ProcessProposal over-budget rejection leaves state untouched [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const std::string path = SDKTestSuite::createTestDumpPath("brbProcessProposalState");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  const uint256_t balanceBefore = blockchain.state().getNativeBalance(a.address);
  const uint64_t nonceBefore = blockchain.state().getNativeNonce(a.address);
  std::vector<Bytes> txs{
    brbRaw(a, options, 0, 15'000'000, fixedPrice),
    brbRaw(a, options, 1, 15'000'001, fixedPrice),
    Bytes(32, 0x42),
  };
  CometBlock block;
  brbCometBlock(block, txs, 11);
  bool accept = true;
  blockchain.validateBlockProposal(block, accept);
  CHECK_FALSE(accept);
  CHECK(blockchain.state().getHeight() == 10);
  CHECK(blockchain.state().getNativeBalance(a.address) == balanceBefore);
  CHECK(blockchain.state().getNativeNonce(a.address) == nonceBefore);
}

TEST_CASE("Restart and replay reproduce an accepted block identically [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const std::string path = SDKTestSuite::createTestDumpPath("brbRestartPrimary");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain node(options, path);
  stmInitChain(node, options, 10, 1'000);
  brbFund(node.state());
  const std::string snapshotPath = SDKTestSuite::createTestDumpPath("brbRestartSnapshot");
  node.state().saveSnapshot(snapshotPath);

  std::vector<std::shared_ptr<TxBlock>> txs{
    brbParsed(a, options, 0, 15'000'000, fixedPrice),
    brbParsed(a, options, 1, 15'000'000, fixedPrice),
  };
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_NOTHROW(
    node.state().processBlock(brbFinalized(txs, 11), succeeded, gasUsed, validatorUpdates)
  );
  REQUIRE(node.state().getHeight() == 11);

  const std::string replayPath = SDKTestSuite::createTestDumpPath("brbRestartReplay");
  const Options replayOptions = SDKTestSuite::getOptionsForTest(replayPath);
  Blockchain replay(replayOptions, replayPath);
  replay.state().loadSnapshot(snapshotPath, false);
  REQUIRE(replay.state().getHeight() == 10);
  std::vector<std::shared_ptr<TxBlock>> replayTxs{
    brbParsed(a, replayOptions, 0, 15'000'000, fixedPrice),
    brbParsed(a, replayOptions, 1, 15'000'000, fixedPrice),
  };
  std::vector<bool> replaySucceeded;
  std::vector<uint64_t> replayGasUsed;
  std::vector<CometValidatorUpdate> replayValidatorUpdates;
  REQUIRE_NOTHROW(
    replay.state().processBlock(
      brbFinalized(replayTxs, 11), replaySucceeded, replayGasUsed, replayValidatorUpdates
    )
  );
  CHECK(replay.state().getHeight() == node.state().getHeight());
  CHECK(replay.state().getNativeBalance(a.address) == node.state().getNativeBalance(a.address));
  CHECK(replay.state().getNativeNonce(a.address) == node.state().getNativeNonce(a.address));
  CHECK(replaySucceeded == succeeded);
  CHECK(replayGasUsed == gasUsed);
}

TEST_CASE("Block byte limit and gas budget are enforced independently [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();

  SECTION("gas-over but byte-under is excluded") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbLimitsGasOver");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const std::vector<Bytes> txs{
      brbRaw(a, options, 0, 15'000'000, fixedPrice),
      brbRaw(a, options, 1, 15'000'001, fixedPrice),
    };
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    blockchain.buildBlockProposal(100'000'000, block, noChange, txIds, injectTxs);
    CHECK(txIds == std::vector<size_t>{0});
  }

  SECTION("byte-over but gas-under is excluded") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbLimitsByteOver");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const Bytes raw = brbRaw(a, options, 0, 15'000'000, fixedPrice);
    std::vector<Bytes> txs{raw};
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    // 32 bytes are reserved for the randomness payload, so this leaves one byte
    // less than the transaction needs while the gas budget is untouched.
    blockchain.buildBlockProposal(raw.size() + 31, block, noChange, txIds, injectTxs);
    CHECK(txIds.empty());
  }

  SECTION("gas-under and byte-under is included") {
    const std::string path = SDKTestSuite::createTestDumpPath("brbLimitsFit");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain blockchain(options, path);
    stmInitChain(blockchain, options, 10, 1'000);
    brbFund(blockchain.state());
    const Bytes raw = brbRaw(a, options, 0, 15'000'000, fixedPrice);
    const std::vector<Bytes> txs{raw};
    CometBlock block;
    brbCometBlock(block, txs, 11);
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    blockchain.buildBlockProposal(raw.size() + 32, block, noChange, txIds, injectTxs);
    CHECK(txIds == std::vector<size_t>{0});
  }
}

TEST_CASE("RPC block JSON reports the activation-bound block gas limit [block-resource-budget]",
          "[integration][core][block-resource-budget]") {
  const TestAccount a = brbSenderA();
  const std::string path = SDKTestSuite::createTestDumpPath("brbRpcGasLimit");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  std::vector<Bytes> rawTxs{
    brbRaw(a, options, 0, 15'000'000, fixedPrice),
    brbRaw(a, options, 1, 15'000'000, fixedPrice),
    Bytes(32, 0x42),
  };
  std::unique_ptr<CometBlock> block = std::make_unique<CometBlock>();
  brbCometBlock(*block, rawTxs, 11);
  Bytes appHash;
  std::vector<CometExecTxResult> txResults;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_NOTHROW(
    blockchain.incomingBlock(std::move(block), appHash, txResults, validatorUpdates)
  );

  const json blockJson = blockchain.eth_getBlockByNumber(
    json{{"params", json::array({"0xb", false})}}
  );
  const std::string expected =
    Hex::fromBytes(Utils::uintToBytes(uint64_t(30'000'000)), true).forRPC();
  CHECK(blockJson["gasLimit"] == expected);
  // The RPC value is the activation-bound budget, not the uint64 sentinel.
  CHECK(blockJson["gasLimit"] !=
        Hex::fromBytes(Utils::uintToBytes(uint64_t(18'446'744'073'709'551'615ULL)), true).forRPC());
}

TEST_CASE("RPC block gasUsed is the checked accounted block execution gas [rpc-block-gas-used]",
          "[integration][core][rpc-block-gas-used]") {
  const TestAccount a = brbSenderA();
  const std::string path = SDKTestSuite::createTestDumpPath("brbRpcGasUsed");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  stmInitChain(blockchain, options, 10, 1'000);
  brbFund(blockchain.state());
  // Exactly-at-budget declared limits: two transfers of 15,000,000 gas each.
  std::vector<Bytes> rawTxs{
    brbRaw(a, options, 0, 15'000'000, fixedPrice),
    brbRaw(a, options, 1, 15'000'000, fixedPrice),
    Bytes(32, 0x42),
  };
  std::unique_ptr<CometBlock> block = std::make_unique<CometBlock>();
  brbCometBlock(*block, rawTxs, 11);
  Bytes appHash;
  std::vector<CometExecTxResult> txResults;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_NOTHROW(
    blockchain.incomingBlock(std::move(block), appHash, txResults, validatorUpdates)
  );

  // One ABCI result per included transaction plus the trailing randomness marker.
  REQUIRE(txResults.size() == rawTxs.size());
  uint64_t accountedGas = 0;
  for (size_t i = 0; i + 1 < txResults.size(); ++i) {
    REQUIRE(txResults[i].gasUsed >= 0);
    accountedGas += static_cast<uint64_t>(txResults[i].gasUsed);
  }
  REQUIRE(accountedGas > 0);
  REQUIRE(accountedGas <= brbBudget);

  const json blockJson = blockchain.eth_getBlockByNumber(
    json{{"params", json::array({"0xb", false})}}
  );
  const std::string expectedLimit =
    Hex::fromBytes(Utils::uintToBytes(uint64_t(brbBudget)), true).forRPC();
  const std::string expectedUsed =
    Hex::fromBytes(Utils::uintToBytes(accountedGas), true).forRPC();
  CHECK(blockJson["gasLimit"] == expectedLimit);
  // The published gasUsed is the checked sum of the accounted per-transaction execution
  // gas reported through ABCI, never the historical hardcoded 1,000,000,000 sentinel.
  CHECK(blockJson["gasUsed"] == expectedUsed);
  CHECK(blockJson["gasUsed"] !=
        Hex::fromBytes(Utils::uintToBytes(uint64_t(1'000'000'000)), true).forRPC());
  // Independent numeric invariant on the same RPC block object: gasUsed <= gasLimit.
  const auto parseQuantity = [](const json& q) -> uint64_t {
    return std::stoull(q.get<std::string>(), nullptr, 16);
  };
  CHECK(parseQuantity(blockJson["gasUsed"]) <= parseQuantity(blockJson["gasLimit"]));
}

TEST_CASE("Staged snapshot writer propagates non-OK batch flush WAL and close statuses before publication",
          "[integration][core][snapshot-writer-status]") {
  struct ScopedWriterStatusFault {
    explicit ScopedWriterStatusFault(const char* operation) {
      State::setSnapshotWriterStatusFaultForTest(operation);
    }
    ~ScopedWriterStatusFault() { State::clearSnapshotWriterStatusFaultForTest(); }
  };
  const auto image = [](const std::string& path) {
    const DB db(path, DB::OpenMode::ReadOnly);
    std::map<Bytes, Bytes> result;
    for (const DBEntry& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
    return result;
  };
  const Address persisted = bytes::hex("0x4545454545454545454545454545454545454518");
  for (const char* operation : {"batch write", "flush", "sync WAL", "close"}) {
    DYNAMIC_SECTION(operation) {
      const std::string root = SDKTestSuite::createTestDumpPath(
        std::string("snapshotWriterStatus-") + operation);
      const Options options = SDKTestSuite::getOptionsForTest(root);
      const std::string previous = root + "/snapshots/71";
      const std::string next = root + "/snapshots/72";
      std::map<Bytes, Bytes> priorRows;
      {
        Blockchain chain(options, root);
        stmInitChain(chain, options, 71, 710);
        chain.state().setBalance(persisted, uint256_t(123'456'789));
        REQUIRE(chain.saveSnapshot() == 71);
        priorRows = image(previous);
        REQUIRE_FALSE(priorRows.empty());
        stmProcessEmptyBlock(chain.state(), 72, 720);
        {
          ScopedWriterStatusFault fault(operation);
          if (std::string_view(operation) == "close") {
            CHECK_THROWS_WITH(chain.saveSnapshot(),
              Catch::Matchers::ContainsSubstring("database close did not complete"));
          } else {
            CHECK_THROWS_WITH(chain.saveSnapshot(),
              Catch::Matchers::ContainsSubstring(std::string("RocksDB ") + operation + " failed"));
          }
        }
        CHECK_FALSE(std::filesystem::exists(next));
      }
      CHECK(image(previous) == priorRows);
      Blockchain retry(options, root);
      retry.state().loadSnapshot(previous, false);
      REQUIRE(retry.state().getHeight() == 71);
      CHECK(retry.state().getNativeBalance(persisted) == uint256_t(123'456'789));
      stmProcessEmptyBlock(retry.state(), 72, 720);
      REQUIRE(retry.saveSnapshot() == 72);
      retry.state().loadSnapshot(next, false);
      CHECK(retry.state().getHeight() == 72);
      CHECK(retry.state().getNativeBalance(persisted) == uint256_t(123'456'789));
      CHECK(image(previous) == priorRows);
    }
  }
}

TEST_CASE("Later staged snapshot batch status faults preserve prior generation and replay",
          "[integration][core][snapshot-late-status]") {
  struct ScopedStatusFault {
    explicit ScopedStatusFault(const char* operation) {
      State::setSnapshotWriterStatusFaultForTest(operation);
    }
    ~ScopedStatusFault() { State::clearSnapshotWriterStatusFaultForTest(); }
  };
  const auto image = [](const std::string& path) {
    const DB db(path, DB::OpenMode::ReadOnly);
    std::map<Bytes, Bytes> result;
    for (const DBEntry& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
    return result;
  };
  const Address persisted = bytes::hex("0x4545454545454545454545454545454545454520");
  for (const char* operation : {"second data batch write", "terminal metadata batch write"}) {
    DYNAMIC_SECTION(operation) {
      const std::string root = SDKTestSuite::createTestDumpPath(
        std::string("snapshotLateStatus-") + operation);
      const Options options = SDKTestSuite::getOptionsForTest(root);
      const std::string previous = root + "/snapshots/71";
      const std::string next = root + "/snapshots/72";
      const std::string future = root + "/snapshots/73";
      std::map<Bytes, Bytes> priorRows;
      {
        Blockchain chain(options, root);
        stmInitChain(chain, options, 71, 710);
        chain.state().setBalance(persisted, uint256_t(123'456'789));
        REQUIRE(chain.saveSnapshot() == 71);
        priorRows = image(previous);
        REQUIRE_FALSE(priorRows.empty());
        stmProcessEmptyBlock(chain.state(), 72, 720);
        {
          ScopedStatusFault fault(operation);
          CHECK_THROWS_WITH(chain.saveSnapshot(),
            Catch::Matchers::ContainsSubstring("RocksDB batch write failed"));
        }
        REQUIRE_FALSE(std::filesystem::exists(next));
      }
      REQUIRE(image(previous) == priorRows);
      bool foundIncompleteStaging = false;
      for (const auto& entry : std::filesystem::directory_iterator(root + "/snapshots")) {
        if (!entry.is_directory() ||
            !entry.path().filename().string().starts_with(".72.staging.")) continue;
        const DB staged(entry.path(), DB::OpenMode::ReadOnly);
        CHECK_FALSE(staged.has(std::string("__END__"), DBPrefix::snapshotMetadata));
        foundIncompleteStaging = true;
      }
      REQUIRE(foundIncompleteStaging);

      // Reconstruct from the certified prior generation, replay the retained
      // height and make the same-height retry. Then prove later progress.
      Blockchain replay(options, root);
      replay.state().loadSnapshot(previous, false);
      REQUIRE(replay.state().getHeight() == 71);
      REQUIRE(replay.state().getNativeBalance(persisted) == uint256_t(123'456'789));
      stmProcessEmptyBlock(replay.state(), 72, 720);
      REQUIRE(replay.saveSnapshot() == 72);
      replay.state().loadSnapshot(next, false);
      REQUIRE(replay.state().getHeight() == 72);
      REQUIRE(replay.state().getNativeBalance(persisted) == uint256_t(123'456'789));
      REQUIRE(image(previous) == priorRows);
      stmProcessEmptyBlock(replay.state(), 73, 730);
      REQUIRE(replay.saveSnapshot() == 73);
      replay.state().loadSnapshot(future, false);
      CHECK(replay.state().getHeight() == 73);
      CHECK(replay.state().getTimeMicros() == 730);
      CHECK(replay.state().getNativeBalance(persisted) == uint256_t(123'456'789));
      CHECK(image(previous) == priorRows);
    }
  }
}

namespace {
  thread_local std::filesystem::path renameFaultRoot;
  thread_local bool renameFaultReached = false;

  void removeStagedSnapshotBeforeRename(const char* milestone) {
    if (std::string_view(milestone) != "postclose") return;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(renameFaultRoot, ec)) {
      if (ec) return;
      if (!entry.is_directory()
          || !entry.path().filename().string().starts_with(".72.staging.")) continue;
      renameFaultReached = std::filesystem::remove_all(entry.path(), ec) > 0 && !ec;
      return;
    }
  }
}

TEST_CASE("Staged snapshot publication reports an actual rename failure and preserves retry",
          "[integration][core][snapshot-writer-status]") {
  struct ScopedMilestoneHook {
    ScopedMilestoneHook() {
      State::setSnapshotPublicationMilestoneHookForTest(&removeStagedSnapshotBeforeRename);
    }
    ~ScopedMilestoneHook() {
      State::clearSnapshotPublicationMilestoneHookForTest();
    }
  };
  const auto image = [](const std::string& path) {
    const DB db(path, DB::OpenMode::ReadOnly);
    std::map<Bytes, Bytes> result;
    for (const DBEntry& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
    return result;
  };
  const auto root = SDKTestSuite::createTestDumpPath("snapshotRenameFailure");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const std::string previous = root + "/snapshots/71";
  const std::string next = root + "/snapshots/72";
  const Address persisted = bytes::hex("0x4545454545454545454545454545454545454519");
  std::map<Bytes, Bytes> priorRows;
  {
    Blockchain chain(options, root);
    stmInitChain(chain, options, 71, 710);
    chain.state().setBalance(persisted, uint256_t(987'654'321));
    REQUIRE(chain.saveSnapshot() == 71);
    priorRows = image(previous);
    REQUIRE_FALSE(priorRows.empty());
    stmProcessEmptyBlock(chain.state(), 72, 720);
    renameFaultRoot = std::filesystem::path(root) / "snapshots";
    renameFaultReached = false;
    {
      ScopedMilestoneHook fault;
      CHECK_THROWS_WITH(chain.saveSnapshot(),
        Catch::Matchers::ContainsSubstring("atomic publication rename did not complete"));
    }
    CHECK(renameFaultReached);
    CHECK_FALSE(std::filesystem::exists(next));
  }
  CHECK(image(previous) == priorRows);
  Blockchain retry(options, root);
  retry.state().loadSnapshot(previous, false);
  CHECK(retry.state().getNativeBalance(persisted) == uint256_t(987'654'321));
  stmProcessEmptyBlock(retry.state(), 72, 720);
  REQUIRE(retry.saveSnapshot() == 72);
  retry.state().loadSnapshot(next, false);
  CHECK(retry.state().getHeight() == 72);
  CHECK(retry.state().getNativeBalance(persisted) == uint256_t(987'654'321));
  CHECK(image(previous) == priorRows);
}


// ---------------------------------------------------------------------------
// Certified snapshot publication.
//
// Incomplete publications, including injected store and crash
// failures, are never certified; the prior complete state is preserved and a
// clean same-height retry and replay work.
//
// The source below uses only interfaces that exist on the integration base:
// the BUILD_TESTS publication milestone hook (an in-process hook may throw to
// inject a failure at that exact step; the hidden worker may exit abruptly or
// arm a real fsync EIO there), Blockchain::saveSnapshot(),
// Blockchain::initChain(), Blockchain::currentCometBFTHeight() and the snapshot
// selection identity. On the base tree the publication steps after the numeric
// rename are not certified, so an uncertified upgraded generation is selected
// and the new steps are never reached: the same source fails behaviorally.
//
// Policy: existing numeric snapshots
// stay trusted; no activation height; new snapshots are certified; a
// post-upgrade uncertified generation is never mistaken for legacy;
// same-height retry works. A legacy generation is modeled exactly as the
// pre-upgrade writer left it: a complete checked generation under its numeric
// name with no publication evidence of any kind.
// ---------------------------------------------------------------------------
#include <cstddef>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

namespace {
  constexpr const char* pubEnvRoot = "BDK_TEST_SNAPSHOT_ROOT";
  constexpr const char* pubEnvCut = "BDK_TEST_SNAPSHOT_CUT";
  constexpr const char* pubEnvMode = "BDK_TEST_SNAPSHOT_MODE";
  constexpr const char* pubEnvExpect = "BDK_TEST_SNAPSHOT_EXPECT";
  constexpr int pubExitCrash = 84;
  constexpr int pubExitExpectedError = 85;
  constexpr int pubExitOtherError = 86;
  constexpr int pubExitNoError = 87;
  constexpr int pubExitSeccomp = 88;
  constexpr int pubSourceEmbedded = 1;
  constexpr int pubSourceCanonical = 3;
  constexpr const char* pubCertificate = ".publication-certified-v1";

  Address pubAccount() { return bytes::hex("0x4e32000000000000000000000000000000000072"); }
  uint256_t pubBalance() { return uint256_t(72'000'072); }

  // Every later fsync(2) of this process returns EIO, as a failing device would.
  void pubArmFsyncEio() {
    sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_fsync, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EIO),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
    sock_fprog program{static_cast<unsigned short>(std::size(instructions)), instructions};
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0
        || ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) ::_exit(pubExitSeccomp);
  }

  void pubWorkerMilestone(const char* milestone) {
    const char* cut = std::getenv(pubEnvCut);
    if (cut == nullptr || std::string_view(cut) != std::string_view(milestone)) return;
    const char* mode = std::getenv(pubEnvMode);
    if (mode != nullptr && std::string_view(mode) == "eio") {
      pubArmFsyncEio();
      return;
    }
    ::_exit(pubExitCrash);
  }
}

TEST_CASE("Snapshot publication fault worker", "[.snapshot-worker]") {
  const char* root = std::getenv(pubEnvRoot);
  REQUIRE(root != nullptr);
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  chain.state().loadSnapshot(std::string(root) + "/snapshots/71", false);
  stmProcessEmptyBlock(chain.state(), 72, 720);
  State::setSnapshotPublicationMilestoneHookForTest(&pubWorkerMilestone);
  try {
    chain.saveSnapshot();
  } catch (const std::exception& e) {
    const char* expected = std::getenv(pubEnvExpect);
    if (expected != nullptr && std::string_view(e.what()).find(expected) != std::string_view::npos) {
      ::_exit(pubExitExpectedError);
    }
    ::_exit(pubExitOtherError);
  }
  ::_exit(pubExitNoError);
}

namespace {
  struct PubRoot {
    std::string path;
    Options options;
    std::filesystem::path snapshots;
    std::string previous;
    std::string next;
  };

  PubRoot pubMakeRoot(const std::string& label) {
    const std::string path = std::filesystem::absolute(SDKTestSuite::createTestDumpPath(label)).string();
    return PubRoot{
      path, SDKTestSuite::getOptionsForTest(path), std::filesystem::path(path) / "snapshots",
      path + "/snapshots/71", path + "/snapshots/72"
    };
  }

  std::map<Bytes, Bytes> pubRows(const std::string& generation) {
    const DB db(generation, DB::OpenMode::ReadOnly);
    std::map<Bytes, Bytes> rows;
    for (const DBEntry& row : db.getBatch(Bytes{})) rows.emplace(row.key, row.value);
    return rows;
  }

  // Leave a pre-upgrade numeric generation: complete and checked, saved under
  // a nonnumeric name by the plain writer and moved to its numeric name, with
  // no attempt marker and no certificate.
  void pubMakeLegacy(State& state, const PubRoot& root, uint64_t height) {
    std::filesystem::create_directories(root.snapshots);
    const std::string staged = root.path + "/legacy-" + std::to_string(height);
    state.saveSnapshot(staged);
    std::filesystem::rename(staged, root.snapshots / std::to_string(height));
  }

  // Publish height 71, either through the upgraded canonical writer or as legacy.
  void pubPublishPrevious(const PubRoot& root, bool legacy) {
    Blockchain chain(root.options, root.path);
    stmInitChain(chain, root.options, 71, 710);
    chain.state().setBalance(pubAccount(), pubBalance());
    if (legacy) {
      pubMakeLegacy(chain.state(), root, 71);
    } else {
      REQUIRE(chain.saveSnapshot() == 71);
    }
  }

  // A fresh process image restarts from the prior generation, replays block 72
  // and publishes it at the same height again.
  void pubReplayAndPublishNext(const PubRoot& root) {
    Blockchain retry(root.options, root.path);
    retry.state().loadSnapshot(root.previous, false);
    REQUIRE(retry.state().getHeight() == 71);
    stmProcessEmptyBlock(retry.state(), 72, 720);
    REQUIRE(retry.saveSnapshot() == 72);
  }

  // The same replay into an unrelated clean root, as the content oracle.
  std::map<Bytes, Bytes> pubControlRows(const PubRoot& root, const std::string& label) {
    const std::string cleanPath = SDKTestSuite::createTestDumpPath(label);
    {
      Blockchain clean(SDKTestSuite::getOptionsForTest(cleanPath), cleanPath);
      clean.state().loadSnapshot(root.previous, false);
      stmProcessEmptyBlock(clean.state(), 72, 720);
      REQUIRE(clean.saveSnapshot() == 72);
    }
    return pubRows(cleanPath + "/snapshots/72");
  }

  struct PubSelection {
    int source = -1;
    uint64_t height = 0;
    uint64_t stateHeight = 0;
    uint256_t balance = 0;
  };

  // Startup discovery in a fresh Blockchain over the same root. The selection
  // identity is bound before the block lookup that follows it; no CometBFT
  // process runs here, so a nonzero selection ends at that lookup.
  PubSelection pubSelectAtStartup(const PubRoot& root, uint64_t tip) {
    Blockchain chain(root.options, root.path);
    try {
      chain.currentCometBFTHeight(tip, json::object());
    } catch (const std::exception& e) {
      INFO(e.what());
      CHECK(std::string_view(e.what()).find("cometbft RPC block call failed") != std::string_view::npos);
    }
    PubSelection selection;
    selection.source = stlSnapshotSelectionSource(chain);
    selection.height = stlSnapshotSelectionHeight(chain);
    selection.stateHeight = chain.state().getHeight();
    selection.balance = chain.state().getNativeBalance(pubAccount());
    return selection;
  }

  bool pubHasEvidence(const PubRoot& root, uint64_t height) {
    const std::string prefix = std::to_string(height) + ".incomplete.";
    for (const auto& entry : std::filesystem::directory_iterator(root.snapshots)) {
      if (entry.path().filename().string().starts_with(prefix)) return true;
    }
    return false;
  }

  int pubRunWorker(const PubRoot& root, const std::string& mode, const std::string& cut, const std::string& expect) {
    using namespace std::chrono_literals;
    std::string executable = "/proc/self/exe";
    std::string filter = "[.snapshot-worker]";
    char* args[] = {executable.data(), filter.data(), nullptr};
    std::string rootEntry = std::string(pubEnvRoot) + "=" + root.path;
    std::string cutEntry = std::string(pubEnvCut) + "=" + cut;
    std::string modeEntry = std::string(pubEnvMode) + "=" + mode;
    std::string expectEntry = std::string(pubEnvExpect) + "=" + expect;
    std::vector<char*> childEnv;
    for (char** variable = ::environ; *variable; ++variable) {
      if (std::string_view(*variable).starts_with("BDK_TEST_SNAPSHOT_")) continue;
      childEnv.push_back(*variable);
    }
    childEnv.push_back(rootEntry.data());
    childEnv.push_back(cutEntry.data());
    childEnv.push_back(modeEntry.data());
    childEnv.push_back(expectEntry.data());
    childEnv.push_back(nullptr);
    pid_t child = 0;
    if (::posix_spawn(&child, executable.c_str(), nullptr, nullptr, args, childEnv.data()) != 0) return -1;
    int status = 0;
    pid_t observed = 0;
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < deadline) {
      observed = ::waitpid(child, &status, WNOHANG);
      if (observed == child || (observed < 0 && errno != EINTR)) break;
      std::this_thread::sleep_for(10ms);
    }
    if (observed != child) {
      if (observed >= 0 || errno != ECHILD) ::kill(child, SIGKILL);
      while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
      return -2;
    }
    if (!WIFEXITED(status)) return -3;
    return WEXITSTATUS(status);
  }

  // In-process injection: a hook that throws at one exact publication step,
  // optionally also failing the unpublish step, and records every step reached.
  thread_local std::string pubThrowAt;
  thread_local bool pubFailUnpublish = false;
  thread_local std::vector<std::string> pubReached;

  void pubInjectingMilestone(const char* milestone) {
    pubReached.emplace_back(milestone);
    if (pubFailUnpublish && std::string_view(milestone) == "unpublish") {
      throw DynamicException("injected unpublish failure");
    }
    if (!pubThrowAt.empty() && pubThrowAt == milestone) {
      throw DynamicException("injected publication failure at " + pubThrowAt);
    }
  }

  struct PubInjection {
    PubInjection(const std::string& at, bool failUnpublish) {
      pubThrowAt = at;
      pubFailUnpublish = failUnpublish;
      pubReached.clear();
      State::setSnapshotPublicationMilestoneHookForTest(&pubInjectingMilestone);
    }
    ~PubInjection() {
      State::clearSnapshotPublicationMilestoneHookForTest();
      pubThrowAt.clear();
      pubFailUnpublish = false;
    }
    PubInjection(const PubInjection&) = delete;
    PubInjection& operator=(const PubInjection&) = delete;
  };

  long pubIndexOf(const std::string& milestone) {
    const auto it = std::find(pubReached.begin(), pubReached.end(), milestone);
    return it == pubReached.end() ? -1L : static_cast<long>(std::distance(pubReached.begin(), it));
  }

  // Every upgraded attempt re-establishes a durable attempt marker before the
  // numeric name changes and certifies only after the snapshots-root fsync.
  void pubCheckFullPublicationOrder() {
    const long markerFile = pubIndexOf("postmarkerfile");
    const long markerRenamed = pubIndexOf("postmarkerrename");
    const long markerDurable = pubIndexOf("postmarker");
    const long renamed = pubIndexOf("postrename");
    const long rootSynced = pubIndexOf("postfsync");
    const long certificateFile = pubIndexOf("postcertfile");
    const long certificateRenamed = pubIndexOf("postcertrename");
    const long certificateDurable = pubIndexOf("postcertfsync");
    CHECK(markerFile >= 0);
    CHECK(markerFile < markerRenamed);
    CHECK(markerRenamed < markerDurable);
    CHECK(markerDurable < renamed);
    CHECK(renamed < rootSynced);
    CHECK(rootSynced < certificateFile);
    CHECK(certificateFile < certificateRenamed);
    CHECK(certificateRenamed < certificateDurable);
  }
}

TEST_CASE("Real fsync EIO at each publication step leaves no selectable generation and retries cleanly",
          "[integration][core][snapshot-certificate]") {
  struct Cut { const char* milestone; const char* expect; };
  const std::vector<Cut> cuts = {
    {"postclose", "publication file fsync failed"},                    // attempt-marker file fsync
    {"postmarkerrename", "parent directory fsync did not complete"},   // snapshots-root fsync of the marker
    {"postrename", "parent directory fsync did not complete"},         // snapshots-root fsync of the numeric rename
    {"postfsync", "publication file fsync failed"},                    // certificate file fsync
    {"postcertrename", "parent directory fsync did not complete"},     // generation-directory fsync of the certificate
  };
  for (const Cut& cut : cuts) {
    DYNAMIC_SECTION("fsync EIO from " << cut.milestone) {
      const PubRoot root = pubMakeRoot(std::string("pubEio-") + cut.milestone);
      pubPublishPrevious(root, false);
      const auto priorRows = pubRows(root.previous);
      REQUIRE_FALSE(priorRows.empty());

      CHECK(pubRunWorker(root, "eio", cut.milestone, cut.expect) == pubExitExpectedError);
      CHECK(pubRows(root.previous) == priorRows);
      CHECK_FALSE(std::filesystem::exists(root.next));
      const PubSelection after = pubSelectAtStartup(root, 73);
      CHECK(after.source == pubSourceCanonical);
      CHECK(after.height == 71);
      CHECK(after.stateHeight == 71);
      CHECK(after.balance == pubBalance());

      pubReplayAndPublishNext(root);
      CHECK(std::filesystem::exists(root.next + "/" + pubCertificate));
      const PubSelection retried = pubSelectAtStartup(root, 73);
      CHECK(retried.source == pubSourceCanonical);
      CHECK(retried.height == 72);
      CHECK(retried.balance == pubBalance());
      CHECK(pubRows(root.next) == pubControlRows(root, std::string("pubEioControl-") + cut.milestone));
      CHECK(pubRows(root.previous) == priorRows);
    }
  }
}

TEST_CASE("Abrupt exit at each publication step never certifies a partial generation",
          "[integration][core][snapshot-certificate]") {
  // The prior generation is legacy here, so every section also proves that a
  // trusted pre-upgrade generation is kept while a post-upgrade uncertified
  // generation above it is skipped.
  struct Cut { const char* milestone; bool numericVisible; bool certified; };
  const std::vector<Cut> cuts = {
    {"postclose", false, false},         // staged DB closed, nothing published yet
    {"postmarkerfile", false, false},    // marker file synced, not yet renamed
    {"postmarkerrename", false, false},  // marker renamed, root not yet synced
    {"postmarker", false, false},        // marker durable, numeric name not yet exposed
    {"postrename", true, false},         // numeric name exposed, root not yet synced
    {"postfsync", true, false},          // root synced, no certificate yet
    {"postcertfile", true, false},       // certificate file synced, not yet renamed
    {"postcertrename", true, true},      // certificate visible: every prerequisite already succeeded
    {"postcertfsync", true, true},       // publication complete
  };
  for (const Cut& cut : cuts) {
    DYNAMIC_SECTION("abrupt exit at " << cut.milestone) {
      const PubRoot root = pubMakeRoot(std::string("pubCrash-") + cut.milestone);
      pubPublishPrevious(root, true);
      const auto priorRows = pubRows(root.previous);
      REQUIRE_FALSE(priorRows.empty());
      const PubSelection legacy = pubSelectAtStartup(root, 73);
      CHECK(legacy.source == pubSourceCanonical);
      CHECK(legacy.height == 71);
      CHECK(legacy.balance == pubBalance());

      CHECK(pubRunWorker(root, "crash", cut.milestone, "") == pubExitCrash);
      CHECK(pubRows(root.previous) == priorRows);
      CHECK(std::filesystem::exists(root.next) == cut.numericVisible);
      const PubSelection after = pubSelectAtStartup(root, 73);
      CHECK(after.source == pubSourceCanonical);
      CHECK(after.height == (cut.certified ? 72U : 71U));
      CHECK(after.balance == pubBalance());

      pubReplayAndPublishNext(root);
      CHECK(std::filesystem::exists(root.next + "/" + pubCertificate));
      if (cut.numericVisible && !cut.certified) {
        // The uncertified generation was preserved as nonnumeric evidence.
        CHECK(pubHasEvidence(root, 72));
      }
      const PubSelection retried = pubSelectAtStartup(root, 73);
      CHECK(retried.source == pubSourceCanonical);
      CHECK(retried.height == 72);
      CHECK(retried.balance == pubBalance());
      CHECK(pubRows(root.next) == pubControlRows(root, std::string("pubCrashControl-") + cut.milestone));
      CHECK(pubRows(root.previous) == priorRows);
    }
  }
}

TEST_CASE("Injected failures at each publication step unpublish, keep the prior generation and retry cleanly",
          "[integration][core][snapshot-certificate]") {
  struct Cut { const char* milestone; bool failUnpublish; bool numericVisible; uint64_t selected; };
  const std::vector<Cut> cuts = {
    {"postmarkerfile", false, false, 71},    // marker rename fails
    {"postmarkerrename", false, false, 71},  // snapshots-root fsync of the marker fails
    {"postmarker", false, false, 71},        // failure after the marker, before the numeric rename
    {"postrename", false, false, 71},        // snapshots-root fsync of the numeric rename fails
    {"postfsync", false, false, 71},         // certificate write fails
    {"postcertfile", false, false, 71},      // certificate rename fails
    {"postcertrename", false, false, 71},    // generation-directory fsync of the certificate fails
    {"postrename", true, true, 71},          // ... and unpublishing fails as well
    {"postfsync", true, true, 71},
    {"postcertfile", true, true, 71},
    // Only the certificate's own directory entry is unconfirmed here; a visible
    // certificate still implies a synced DB and a synced numeric rename.
    {"postcertrename", true, true, 72},
  };
  for (const Cut& cut : cuts) {
    DYNAMIC_SECTION("failure at " << cut.milestone << (cut.failUnpublish ? " with unpublish failure" : "")) {
      const PubRoot root = pubMakeRoot(
        std::string("pubInject-") + cut.milestone + (cut.failUnpublish ? "-stuck" : ""));
      pubPublishPrevious(root, false);
      const auto priorRows = pubRows(root.previous);
      REQUIRE_FALSE(priorRows.empty());
      {
        Blockchain chain(root.options, root.path);
        chain.state().loadSnapshot(root.previous, false);
        stmProcessEmptyBlock(chain.state(), 72, 720);
        PubInjection injection(cut.milestone, cut.failUnpublish);
        CHECK_THROWS_WITH(chain.saveSnapshot(), Catch::Matchers::ContainsSubstring(
          std::string("injected publication failure at ") + cut.milestone));
        CHECK(pubIndexOf(cut.milestone) >= 0);
      }
      CHECK(pubRows(root.previous) == priorRows);
      CHECK(std::filesystem::exists(root.next) == cut.numericVisible);
      const PubSelection after = pubSelectAtStartup(root, 73);
      CHECK(after.source == pubSourceCanonical);
      CHECK(after.height == cut.selected);
      CHECK(after.balance == pubBalance());

      {
        Blockchain retry(root.options, root.path);
        retry.state().loadSnapshot(root.previous, false);
        stmProcessEmptyBlock(retry.state(), 72, 720);
        PubInjection observe("", false);
        REQUIRE(retry.saveSnapshot() == 72);
        if (cut.selected == 71) {
          pubCheckFullPublicationOrder();
        } else {
          // Idempotent same-height save of a certified generation: no new
          // numeric rename, but the certificate is made durable again.
          CHECK(pubIndexOf("postrename") < 0);
          CHECK(pubIndexOf("postcertrename") >= 0);
          CHECK(pubIndexOf("postcertfsync") > pubIndexOf("postcertrename"));
        }
      }
      CHECK(std::filesystem::exists(root.next + "/" + pubCertificate));
      if (cut.numericVisible && cut.selected == 71) CHECK(pubHasEvidence(root, 72));
      const PubSelection retried = pubSelectAtStartup(root, 73);
      CHECK(retried.source == pubSourceCanonical);
      CHECK(retried.height == 72);
      CHECK(retried.balance == pubBalance());
      CHECK(pubRows(root.next) == pubControlRows(root,
        std::string("pubInjectControl-") + cut.milestone + (cut.failUnpublish ? "-stuck" : "")));
      CHECK(pubRows(root.previous) == priorRows);
    }
  }
}

TEST_CASE("Startup selects the newest certified or legacy generation, never an uncertified upgraded one",
          "[integration][core][snapshot-certificate]") {
  SECTION("a legacy generation alone is loaded without action, and the upgraded writer certifies above it") {
    const PubRoot root = pubMakeRoot("pubSelectLegacyOnly");
    pubPublishPrevious(root, true);
    CHECK_FALSE(std::filesystem::exists(root.previous + "/" + pubCertificate));
    const PubSelection legacy = pubSelectAtStartup(root, 73);
    CHECK(legacy.source == pubSourceCanonical);
    CHECK(legacy.height == 71);
    CHECK(legacy.balance == pubBalance());

    pubReplayAndPublishNext(root);
    CHECK(std::filesystem::exists(root.next + "/" + pubCertificate));
    CHECK_FALSE(std::filesystem::exists(root.previous + "/" + pubCertificate));
    const PubSelection newest = pubSelectAtStartup(root, 73);
    CHECK(newest.height == 72);
    CHECK(newest.balance == pubBalance());
    const PubSelection older = pubSelectAtStartup(root, 72);
    CHECK(older.source == pubSourceCanonical);
    CHECK(older.height == 71);
  }

  SECTION("a newer legacy generation above a certified one stays trusted") {
    const PubRoot root = pubMakeRoot("pubSelectLegacyAboveCertified");
    {
      Blockchain chain(root.options, root.path);
      stmInitChain(chain, root.options, 70, 700);
      chain.state().setBalance(pubAccount(), pubBalance());
      REQUIRE(chain.saveSnapshot() == 70);
      stmProcessEmptyBlock(chain.state(), 71, 710);
      pubMakeLegacy(chain.state(), root, 71);
    }
    CHECK(std::filesystem::exists(root.path + "/snapshots/70/" + pubCertificate));
    const PubSelection newest = pubSelectAtStartup(root, 73);
    CHECK(newest.source == pubSourceCanonical);
    CHECK(newest.height == 71);
    CHECK(newest.balance == pubBalance());
    const PubSelection certified = pubSelectAtStartup(root, 71);
    CHECK(certified.source == pubSourceCanonical);
    CHECK(certified.height == 70);
  }

  SECTION("an uncertified upgraded generation is skipped, also below a newer certified one") {
    const PubRoot root = pubMakeRoot("pubSelectSkipUncertified");
    pubPublishPrevious(root, true);
    {
      Blockchain chain(root.options, root.path);
      chain.state().loadSnapshot(root.previous, false);
      stmProcessEmptyBlock(chain.state(), 72, 720);
      PubInjection injection("postfsync", true);
      CHECK_THROWS(chain.saveSnapshot());
    }
    REQUIRE(std::filesystem::exists(root.next));
    CHECK_FALSE(std::filesystem::exists(root.next + "/" + pubCertificate));
    {
      Blockchain chain(root.options, root.path);
      chain.state().loadSnapshot(root.previous, false);
      stmProcessEmptyBlock(chain.state(), 72, 720);
      stmProcessEmptyBlock(chain.state(), 73, 730);
      REQUIRE(chain.saveSnapshot() == 73);
    }
    CHECK(std::filesystem::exists(root.path + "/snapshots/73/" + pubCertificate));
    const PubSelection newest = pubSelectAtStartup(root, 74);
    CHECK(newest.source == pubSourceCanonical);
    CHECK(newest.height == 73);
    const PubSelection below = pubSelectAtStartup(root, 73);
    CHECK(below.source == pubSourceCanonical);
    CHECK(below.height == 71);
    CHECK(below.balance == pubBalance());
  }

  SECTION("a missing or foreign certificate makes an upgraded generation unselectable") {
    const PubRoot root = pubMakeRoot("pubSelectBadCertificate");
    pubPublishPrevious(root, false);
    pubReplayAndPublishNext(root);
    const std::string certificate = root.next + "/" + pubCertificate;
    CHECK(std::filesystem::exists(certificate));
    {
      std::ofstream foreign(certificate, std::ios::binary | std::ios::trunc);
      foreign << "v1:71\n";
    }
    const PubSelection foreignSelection = pubSelectAtStartup(root, 73);
    CHECK(foreignSelection.height == 71);
    std::error_code ec;
    std::filesystem::remove(certificate, ec);
    CHECK_FALSE(std::filesystem::exists(certificate));
    const PubSelection missingSelection = pubSelectAtStartup(root, 73);
    CHECK(missingSelection.source == pubSourceCanonical);
    CHECK(missingSelection.height == 71);
    CHECK(missingSelection.balance == pubBalance());
  }

  SECTION("a repeated save of a certified height is idempotent and stays certified") {
    const PubRoot root = pubMakeRoot("pubSelectIdempotent");
    pubPublishPrevious(root, false);
    {
      Blockchain chain(root.options, root.path);
      chain.state().loadSnapshot(root.previous, false);
      stmProcessEmptyBlock(chain.state(), 72, 720);
      REQUIRE(chain.saveSnapshot() == 72);
      PubInjection observe("", false);
      REQUIRE(chain.saveSnapshot() == 72);
      CHECK(pubIndexOf("postrename") < 0);
      CHECK(pubIndexOf("postcertrename") >= 0);
    }
    CHECK_FALSE(pubHasEvidence(root, 72));
    const PubSelection selection = pubSelectAtStartup(root, 73);
    CHECK(selection.height == 72);
  }

  SECTION("a repeated save over a complete legacy generation leaves it untouched and trusted") {
    const PubRoot root = pubMakeRoot("pubSelectLegacyIdempotent");
    pubPublishPrevious(root, true);
    const auto priorRows = pubRows(root.previous);
    {
      Blockchain chain(root.options, root.path);
      chain.state().loadSnapshot(root.previous, false);
      REQUIRE(chain.saveSnapshot() == 71);
    }
    CHECK_FALSE(pubHasEvidence(root, 71));
    CHECK(pubRows(root.previous) == priorRows);
    const PubSelection selection = pubSelectAtStartup(root, 73);
    CHECK(selection.source == pubSourceCanonical);
    CHECK(selection.height == 71);
    CHECK(selection.balance == pubBalance());
  }

  SECTION("a legacy genesis /snapshots/0 is embedded; an unfinished upgraded one is refused until certified") {
    // A genesis snapshot must not hold SystemContract, so it is built directly,
    // as the operator-supplied file it is. The marker and certificate below use
    // the documented v1 publication format (exactly "v1:<height>\n").
    const auto genesisRoot = [](const std::string& label, bool marker, bool certificate) {
      const PubRoot root = pubMakeRoot(label);
      const std::filesystem::path zero = root.snapshots / "0";
      std::filesystem::create_directories(zero);
      {
        DB db(zero.string());
        stlWriteMetadata(db, true, 0, 0);
        stlWriteValidatorSet(db, stmSerializedValidatorSet(10));
      }
      if (marker) {
        std::ofstream file(root.snapshots / ".publication-attempt-v1-0", std::ios::binary | std::ios::trunc);
        file << "v1:0\n";
      }
      if (certificate) {
        std::ofstream file(zero / pubCertificate, std::ios::binary | std::ios::trunc);
        file << "v1:0\n";
      }
      return root;
    };
    const auto initGenesis = [](const PubRoot& root) {
      Blockchain chain(root.options, root.path);
      Bytes appHash;
      chain.initChain(0, std::to_string(root.options.getChainID()), {}, 1, {{stmValidatorPubKey(), 10}}, appHash);
      return stlSnapshotSelectionSource(chain);
    };
    const PubRoot legacy = genesisRoot("pubGenesisLegacy", false, false);
    int legacySource = -1;
    CHECK_NOTHROW(legacySource = initGenesis(legacy));
    CHECK(legacySource == pubSourceEmbedded);

    const PubRoot unfinished = genesisRoot("pubGenesisUnfinished", true, false);
    CHECK_THROWS_WITH(initGenesis(unfinished), Catch::Matchers::ContainsSubstring("uncertified"));

    const PubRoot certified = genesisRoot("pubGenesisCertified", true, true);
    int certifiedSource = -1;
    CHECK_NOTHROW(certifiedSource = initGenesis(certified));
    CHECK(certifiedSource == pubSourceEmbedded);
  }
}
