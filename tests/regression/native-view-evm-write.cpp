// SPDX-License-Identifier: MIT
//
// A C++ read-only (View) method calls an
// EVM contract, and that contract tries to change state.
//
//   [native-view-evm-write]
//
// Each EVM contract makes one attempt and stops.  The attempt must fail whether the
// native method is reached by a transaction or by eth_call, and the state image and
// the event and contract indexes must be unchanged.  A second native method catches
// the failure, so the transaction itself succeeds and nothing is hidden by a rollback
// of the whole transaction.  A direct call of the same EVM contract is the control
// that its attempt really works outside a read-only frame.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"

#include "../integration/contract/staticcapabilityprobe.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace native_view {

constexpr uint64_t kGasLimit = 2'000'000;
const PrivKey kKey(Hash(uint256_t(0xe604)));
const Address kSender = Secp256k1::toAddress(Secp256k1::toUPub(kKey));
const uint256_t kFunds("1000000000000000000000");

Address sink() {
  Bytes raw(20, 0);
  raw[18] = 0xe6;
  raw[19] = 0x05;
  return Address(raw);
}

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

std::string encoded(const auto& value) {
  return Hex::fromBytes(ABI::Encoder::encodeData(value), true).get();
}

// Runs `prologue`, then deploys `runtime`.
Bytes initCode(const Bytes& runtime, const Bytes& prologue = {}) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes code(prologue);
  Utils::appendBytes(code, Bytes{0x60, size, 0x60, static_cast<uint8_t>(prologue.size() + 10),
                                 0x5f, 0x39, 0x60, size, 0x5f, 0xf3});
  Utils::appendBytes(code, runtime);
  return code;
}

Bytes withSink(Bytes before, const Bytes& after) {
  before.push_back(0x73); // PUSH20
  Utils::appendBytes(before, sink());
  Utils::appendBytes(before, after);
  return before;
}

struct Attempt { std::string name; Bytes runtime; bool persists; };

std::vector<Attempt> attempts() {
  return {
    {"SSTORE", {0x60, 0x2a, 0x5f, 0x55, 0x00}, true},
    {"TSTORE", {0x60, 0x2a, 0x5f, 0x5d, 0x00}, false}, // Transient: gone after its transaction.
    {"LOG1", {0x60, 0x2a, 0x5f, 0x5f, 0xa1, 0x00}, true},
    {"CREATE", {0x5f, 0x5f, 0x5f, 0xf0, 0x00}, true},
    {"CREATE2", {0x5f, 0x5f, 0x5f, 0x5f, 0xf5, 0x00}, true},
    {"CALL with value", withSink({0x5f, 0x5f, 0x5f, 0x5f, 0x60, 0x01}, {0x5a, 0xf1, 0x00}), true},
    {"SELFDESTRUCT", withSink({}, {0xff}), true},
  };
}

using Rows = std::vector<std::pair<Bytes, Bytes>>;

Rows rows(const std::string& path, const Bytes& prefix = {}) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows result;
  for (const auto& row : db.getBatch(prefix)) result.emplace_back(row.key, row.value);
  return result;
}

std::vector<std::string> eventRows(const std::string& root) {
  SQLite::Database db(root + "/newEventsDb/events.db3", SQLite::OPEN_READONLY);
  SQLite::Statement query(db,
    "SELECT quote(address)||'|'||quote(block_number)||'|'||quote(tx_hash)||'|'||quote(data)||'|'||"
    "quote(topic_0) FROM events ORDER BY rowid");
  std::vector<std::string> result;
  while (query.executeStep()) result.push_back(query.getColumn(0).getString());
  return result;
}

Options makeOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(
    root, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
    base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
    IndexingMode::RPC_TRACE, base.getCometBFT());
}

// The state image and the indexes, without what every transaction changes: the
// sender's own account row and the height.
struct Image {
  std::vector<Rows> state;
  std::vector<std::string> events;
  std::vector<std::pair<std::string, Address>> native;
  std::vector<Address> evm;
  bool operator==(const Image&) const = default;
};

// An offline chain: Blockchain::start() is never called, so nothing opens a socket.
struct Fixture {
  const std::string root;
  const Options options;
  Blockchain chain;
  uint64_t nonce = 0;
  uint64_t height = 0;
  uint64_t images = 0;
  Hash parent;
  Address probe;

  struct Receipt { bool succeeded; uint64_t executionGas; };

  explicit Fixture(const std::string& name)
    : root((installStaticCapabilityProbeFixture(), StaticCapabilityProbe::registerContract(),
            SDKTestSuite::createTestDumpPath(name))),
      options(makeOptions(root)), chain(options, name)
  {
    const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(0xe606)))).asBytes();
    chain.state().initChain(0, 1'700'000'000, {{validator, 10}});
    chain.state().setBalance(kSender, kFunds);
    const auto before = chain.state().getCppContracts();
    REQUIRE(apply(ProtocolContractAddresses.at("ContractManager"),
                  call("createNewStaticCapabilityProbeContract()")).succeeded);
    for (const auto& contract : chain.state().getCppContracts()) {
      if (std::find(before.begin(), before.end(), contract) == before.end()) probe = contract.second;
    }
    REQUIRE(probe != Address());
    while (height <= static_cast<uint64_t>(ContractActivation::lastLegacyHeight)) {
      REQUIRE(apply(probe, call("enroll()")).succeeded);
    }
  }

  Receipt apply(const std::optional<Address>& to, const Bytes& data, uint64_t value = 0) {
    TxBlock tx(to, kSender, data, options.getChainID(), uint256_t(nonce++), uint256_t(value),
               FeeProfile::price, FeeProfile::price, uint256_t(kGasLimit), kKey, {});
    const Hash txHash = tx.hash();
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx)};
    ++height;
    const Hash hash(uint256_t(0xe600 + height));
    const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(0xe606)))).asBytes();
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash(parent), Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(hash), Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, succeeded, gasUsed, updates);
    parent = hash;
    REQUIRE(succeeded.size() == 1);
    const auto receipt = chain.storage().getTxAdditionalData(txHash);
    REQUIRE(receipt.has_value());
    CHECK(receipt->succeeded == succeeded.front());
    return {succeeded.front(), receipt->executionGasUsed.value_or(receipt->gasUsed)};
  }

  Address deploy(const Bytes& runtime, const Bytes& prologue = {}, uint64_t value = 0) {
    const Address address = generateContractAddress(nonce, kSender);
    REQUIRE(apply(std::nullopt, initCode(runtime, prologue), value).succeeded);
    REQUIRE(chain.state().getContractCode(address) == runtime);
    return address;
  }

  // The returned hex text.
  std::string ethCall(const Bytes& data) {
    const json request{{"params", json::array({json{
      {"from", kSender.hex(true).get()}, {"to", probe.hex(true).get()},
      {"gas", Hex::fromBytes(Utils::uintToBytes(kGasLimit), true).forRPC()},
      {"data", Hex::fromBytes(data, true).get()}}, "latest"})}};
    return chain.eth_call(request).get<std::string>();
  }

  std::string snapshot() {
    const std::string path = root + "/image" + std::to_string(++images);
    chain.state().saveSnapshot(path);
    return path;
  }

  Image image() {
    const std::string path = snapshot();
    Image result{{}, eventRows(root), chain.state().getCppContracts(), chain.state().getEvmContracts()};
    std::sort(result.native.begin(), result.native.end()); // The maps have no fixed order.
    std::sort(result.evm.begin(), result.evm.end());
    for (const Bytes& prefix : {DBPrefix::nativeAccounts, DBPrefix::contracts, DBPrefix::contractManager,
                                DBPrefix::vmStorage, DBPrefix::evmContracts}) {
      result.state.push_back(rows(path, prefix));
    }
    std::erase_if(result.state.front(), [](const auto& row) {
      return row.first == Bytes(kSender.begin(), kSender.end());
    });
    return result;
  }

  // eth_call changes nothing at all: not even the sender, the height or a receipt.
  template <typename Operation> void unchanged(Operation operation) {
    const Rows state = rows(snapshot());
    const Rows blocks = rows(root + "/blocksDb/");
    const auto events = eventRows(root);
    const auto inventory = chain.state().simulationInventoryForTest();
    operation();
    CHECK((rows(snapshot()) == state));
    CHECK((rows(root + "/blocksDb/") == blocks));
    CHECK(eventRows(root) == events);
    CHECK((chain.state().simulationInventoryForTest() == inventory));
  }
};

} // namespace native_view

TEST_CASE("An EVM contract called by a native view cannot write by transaction or by eth_call",
          "[regression][native-view-evm-write]") {
  using namespace native_view;
  Fixture env("nativeViewEvmWrite");

  // Control: an EVM contract that only reads returns its stored word to the view.
  // Its constructor stores 42; its runtime returns SLOAD(0).
  const Address reader = env.deploy({0x5f, 0x54, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3},
                                    {0x60, 0x2a, 0x5f, 0x55});
  const Image beforeRead = env.image();
  CHECK(env.apply(env.probe, call("readOther(address)", reader)).succeeded);
  CHECK(env.apply(env.probe, call("visitOther(address)", reader)).succeeded);
  CHECK((env.image() == beforeRead));
  env.unchanged([&] {
    CHECK(env.ethCall(call("readOther(address)", reader)) == encoded(uint256_t(42)));
    CHECK(env.ethCall(call("visitOtherFails(address)", reader)) == encoded(false));
  });

  for (const auto& attempt : attempts()) {
    CAPTURE(attempt.name);
    const Address writer = env.deploy(attempt.runtime, {}, 5);
    const Bytes visit = call("visitOther(address)", writer);
    const Bytes visitCaught = call("visitOtherFails(address)", writer);
    const Image before = env.image();

    // Transaction, failure propagated: the transaction fails.
    const auto failed = env.apply(env.probe, visit);
    CHECK_FALSE(failed.succeeded);
    CHECK((env.image() == before));

    // Transaction, failure caught by the view: the transaction succeeds, and the
    // static violation has taken all the gas, so the attempt was not just skipped.
    const auto caught = env.apply(env.probe, visitCaught);
    CHECK(caught.succeeded);
    CHECK(caught.executionGas == kGasLimit);
    CHECK((env.image() == before));

    env.unchanged([&] {
      try {
        env.ethCall(visit);
        FAIL_CHECK("eth_call accepted the write");
      } catch (const VMExecutionError& error) {
        // The failing frame is the EVM contract called by the view, not the view itself.
        const std::string frame = "fail from: " + env.probe.hex(true).get() + " to: " + writer.hex(true).get();
        CHECK_THAT(std::string(error.message()), Catch::Matchers::ContainsSubstring(frame));
      }
      CHECK(env.ethCall(visitCaught) == encoded(true));
    });

    // Control: called directly, outside a read-only frame, the same attempt works.
    CHECK(env.apply(writer, {}).succeeded);
    CHECK((env.image() != before) == attempt.persists);
  }
}
