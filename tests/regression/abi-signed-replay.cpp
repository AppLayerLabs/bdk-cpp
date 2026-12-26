#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <array>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// Signed, included
// and persisted transactions carrying each malformed ABI shape. Height 10 is
// the last legacy height and accepts every shape with its historical value;
// height 11 rejects each one. A restarted node restored from the persisted
// snapshots replays both heights with identical success flags, gas, receipts
// and state rows. A rejected decode inside a full transaction, called
// directly or by an EVM contract that wrote its own storage first, leaves
// the native contract and the EVM storage unchanged.

#ifndef BUILD_TESTNET

using HeadBoundOne = std::array<std::string, 1>;
using HeadBoundPair = std::tuple<uint256_t, std::string>;

class AbiReplayProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  AbiReplayProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("AbiReplayProbe", self, creator, chain) {
    initialize();
  }

  AbiReplayProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    calls_ = UintConv::bytesToUint256(db.get(std::string_view("calls"), getDBPrefix()));
    bytes_ = UintConv::bytesToUint256(db.get(std::string_view("bytes"), getDBPrefix()));
    numbers_ = UintConv::bytesToUint256(db.get(std::string_view("numbers"), getDBPrefix()));
    initialize();
  }

  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("calls"), UintConv::uint256ToBytes(calls_.get()), getDBPrefix());
    batch.push_back(StrConv::stringToBytes("bytes"), UintConv::uint256ToBytes(bytes_.get()), getDBPrefix());
    batch.push_back(StrConv::stringToBytes("numbers"), UintConv::uint256ToBytes(numbers_.get()), getDBPrefix());
    return batch;
  }

  void pair(const std::string& left, const std::string& right) { note(left.size() + right.size(), 0); }

  void list(const std::vector<std::string>& values) {
    size_t total = 0;
    for (const auto& value : values) total += value.size();
    note(total, 0);
  }

  void tuples(const std::vector<HeadBoundPair>& values) {
    size_t total = 0;
    uint256_t numbers = 0;
    for (const auto& [number, value] : values) { total += value.size(); numbers += number; }
    note(total, numbers);
  }

  void headBound(const HeadBoundOne& array, const uint256_t& number, const std::string& value) {
    note(array[0].size() + value.size(), number);
  }

  void wrapped(const std::tuple<HeadBoundOne>& tuple, const std::string& value) {
    note(std::get<0>(tuple)[0].size() + value.size(), 0);
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<AbiReplayProbe>(
        std::vector<std::string>{},
        std::make_tuple("pair", &AbiReplayProbe::pair, FunctionTypes::NonPayable,
                        std::vector<std::string>{"left", "right"}),
        std::make_tuple("list", &AbiReplayProbe::list, FunctionTypes::NonPayable,
                        std::vector<std::string>{"values"}),
        std::make_tuple("tuples", &AbiReplayProbe::tuples, FunctionTypes::NonPayable,
                        std::vector<std::string>{"values"}),
        std::make_tuple("headBound", &AbiReplayProbe::headBound, FunctionTypes::NonPayable,
                        std::vector<std::string>{"array", "number", "value"}),
        std::make_tuple("wrapped", &AbiReplayProbe::wrapped, FunctionTypes::NonPayable,
                        std::vector<std::string>{"tuple", "value"}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("pair", &AbiReplayProbe::pair, FunctionTypes::NonPayable, this),
      std::make_tuple("list", &AbiReplayProbe::list, FunctionTypes::NonPayable, this),
      std::make_tuple("tuples", &AbiReplayProbe::tuples, FunctionTypes::NonPayable, this),
      std::make_tuple("headBound", &AbiReplayProbe::headBound, FunctionTypes::NonPayable, this),
      std::make_tuple("wrapped", &AbiReplayProbe::wrapped, FunctionTypes::NonPayable, this));
  }

private:
  void note(size_t bytes, const uint256_t& numbers) {
    calls_ += uint256_t(1);
    bytes_ += uint256_t(bytes);
    numbers_ += numbers;
  }

  void initialize() {
    calls_.commit();
    bytes_.commit();
    numbers_.commit();
    calls_.enableRegister();
    bytes_.enableRegister();
    numbers_.enableRegister();
    registerContractFunctions();
  }

  SafeUint256_t calls_{this};
  SafeUint256_t bytes_{this};
  SafeUint256_t numbers_{this};
};

namespace {

const PrivKey signingKey(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const Address probe = generateContractAddress(uint64_t(0), sender);
const Address forwarder = generateContractAddress(uint64_t(1), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
constexpr uint64_t transactionGas = 1'000'000;
constexpr uint64_t price = 2'500'000'000;

void install() {
  AbiReplayProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "AbiReplayProbe",
    &AbiReplayProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<AbiReplayProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<AbiReplayProbe>(address, db);
    }
  });
}

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

Bytes chars(const std::string& value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < value.size(); ++i) result[i] = static_cast<uint8_t>(value[i]);
  return result;
}

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

// Bodies after the selector, from the sibling-frame fixtures and the
// head-bound cases. Height-10 decoded bytes and numbers are noted for each.
Bytes containedBody() { return concat({word(0x40), word(0x60), word(64), word(32), chars("Z")}); } // 64 + 32
Bytes partialBody() {
  return concat({word(0x40), word(0x80), word(64), chars("X"), word(64), chars("Y"), chars("W")}); // 64 + 64
}
Bytes vec(const Bytes& body) { return concat({word(0x20), word(2), body}); }
Bytes pairInterleaveBody() { // "A" 7, "B" 8
  return concat({word(0x40), word(0x80), word(7), word(0x80), word(8), word(0x80),
                 word(1), chars("A"), word(1), chars("B")});
}
Bytes pairSharedBody() { // "A" 7, "A" 8
  return concat({word(0x40), word(0x80), word(7), word(0x80), word(8), word(0x40), word(1), chars("A")});
}
Bytes headBoundBody() { // "A" + 32-byte string, number 0x20
  return concat({word(1), word(0x20), word(1), chars("A"), word(0x20), word(0x80)});
}
Bytes wrappedBody() { return concat({word(1), word(0x20), word(1), chars("A"), word(0x40)}); } // "A" + "A"
Bytes wrappedValidBody() { // "A" + "BC"
  return concat({word(1), word(0x20), word(1), chars("A"), word(0xa0), word(2), chars("BC")});
}

template <typename... Args> Bytes call(const char* name, const Bytes& body) {
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<Args...>(name).value);
  Bytes data(selector.begin(), selector.end());
  Utils::appendBytes(data, body);
  return data;
}

Bytes rawCall(const std::string& signature) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(digest.begin(), digest.begin() + 4);
}

Bytes forwarded(const Bytes& data) {
  Bytes result(12, 0);
  result.insert(result.end(), probe.begin(), probe.end());
  Utils::appendBytes(result, data);
  return result;
}

// Runtime: SSTORE(0, NUMBER); CALL(gas, calldata[0:32], 0, calldata[32:]);
// REVERT unless the call succeeded. The storage write precedes the native
// decode, so a rejected decode must roll it back with the transaction.
const Bytes forwarderRuntime{
  0x43, 0x60, 0x00, 0x55,                   // SSTORE(0, NUMBER)
  0x60, 0x20, 0x36, 0x03, 0x80,             // len = CALLDATASIZE - 32; DUP1
  0x60, 0x20, 0x60, 0x00, 0x37,             // CALLDATACOPY(0, 32, len)
  0x60, 0x00, 0x60, 0x00, 0x82,             // retSize, retOffset, argsSize = len
  0x60, 0x00, 0x60, 0x00,                   // argsOffset, value
  0x60, 0x00, 0x35, 0x5a, 0xf1,             // CALL(GAS, CALLDATALOAD(0), ...)
  0x60, 0x23, 0x57,                         // JUMPI(ok, success)
  0x60, 0x00, 0x80, 0xfd,                   // REVERT(0, 0)
  0x5b, 0x00                                // ok: JUMPDEST; STOP
};

Bytes forwarderInit() {
  const auto length = static_cast<uint8_t>(forwarderRuntime.size());
  Bytes init{0x60, length, 0x60, 0x0a, 0x5f, 0x39, 0x60, length, 0x5f, 0xf3};
  Utils::appendBytes(init, forwarderRuntime);
  return init;
}

struct Signed {
  std::optional<Address> to;
  Bytes data;
};

struct Outcome {
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  bool operator==(const Outcome&) const = default;
};

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }

  std::unique_ptr<FinalizedBlock> block(const std::vector<Signed>& calls) {
    const uint64_t height = state().getHeight() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& item : calls) {
      const TxBlock tx(item.to, sender, item.data, options.getChainID(), nonce++,
                       0, 0, price, transactionGas, signingKey, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    return std::make_unique<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  // Apply a block and check its persisted receipts against the outcome.
  Outcome apply(const FinalizedBlock& block) {
    Outcome outcome;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, outcome.succeeded, outcome.gas, updates);
    REQUIRE(outcome.succeeded.size() == block.getTxs().size());
    REQUIRE(outcome.gas.size() == block.getTxs().size());
    for (size_t i = 0; i < outcome.gas.size(); ++i) {
      const auto receipt = chain.storage().getTxAdditionalData(block.getTxs().at(i)->hash());
      REQUIRE(receipt.has_value());
      CHECK(receipt->succeeded == outcome.succeeded[i]);
      CHECK(receipt->gasUsed == outcome.gas[i]);
    }
    return outcome;
  }

  std::string snapshot(const std::string& label) {
    auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

std::map<Bytes, Bytes> rows(const std::string& path, const Bytes& prefix = Bytes{}) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(prefix)) result.emplace(row.key, row.value);
  return result;
}

Bytes probePrefix() {
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, probe);
  return prefix;
}

uint256_t stored(const std::string& path, std::string_view key) {
  DB db(path, DB::OpenMode::ReadOnly);
  return UintConv::bytesToUint256(db.get(key, probePrefix()));
}

void sameRows(const std::string& replayPath, const std::string& originalPath) {
  const auto replayRows = rows(replayPath);
  const auto originalRows = rows(originalPath);
  INFO("replay snapshot: " << replayPath);
  REQUIRE(replayRows.size() == originalRows.size());
  CHECK(static_cast<bool>(replayRows == originalRows));
}

// The same receipts are persisted by the replaying node.
void sameReceipts(Node& node, const FinalizedBlock& block, const Outcome& outcome) {
  for (size_t i = 0; i < outcome.gas.size(); ++i) {
    const auto receipt = node.chain.storage().getTxAdditionalData(block.getTxs().at(i)->hash());
    REQUIRE(receipt.has_value());
    CHECK(receipt->succeeded == outcome.succeeded[i]);
    CHECK(receipt->gasUsed == outcome.gas[i]);
  }
}

} // namespace

TEST_CASE("Signed malformed ABI calls persist and replay across the height-ten boundary",
          "[regression][abi-signed-replay]") {
  install();
  const auto manager = ProtocolContractAddresses.at("ContractManager");
  const std::vector<Signed> malformed{
    {probe, call<std::string, std::string>("pair", containedBody())},
    {probe, call<std::string, std::string>("pair", partialBody())},
    {probe, call<std::vector<std::string>>("list", vec(containedBody()))},
    {probe, call<std::vector<std::string>>("list", vec(partialBody()))},
    {probe, call<std::vector<HeadBoundPair>>("tuples", vec(pairInterleaveBody()))},
    {probe, call<std::vector<HeadBoundPair>>("tuples", vec(pairSharedBody()))},
    {probe, call<HeadBoundOne, uint256_t, std::string>("headBound", headBoundBody())},
    {probe, call<std::tuple<HeadBoundOne>, std::string>("wrapped", wrappedBody())},
    {forwarder, forwarded(call<std::string, std::string>("pair", containedBody()))},
    {forwarder, forwarded(call<std::tuple<HeadBoundOne>, std::string>("wrapped", wrappedBody()))},
  };
  const uint256_t legacyBytes = 96 + 128 + 96 + 128 + 2 + 2 + 33 + 2 + 96 + 2;
  const uint256_t legacyNumbers = 15 + 15 + 32;
  const std::vector<Signed> canonical{
    {probe, call<std::string, std::string>("pair", ABI::Encoder::encodeData(std::string("A"), std::string("BC")))},
    {forwarder, forwarded(call<std::tuple<HeadBoundOne>, std::string>("wrapped", wrappedValidBody()))},
  };

  Node original("abiReplayOriginal");
  original.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
  original.state().setBalance(sender, uint256_t("1000000000000000000000"));
  const auto deployment = original.block({
    {manager, rawCall("createNewAbiReplayProbeContract()")},
    {std::nullopt, forwarderInit()}
  });
  REQUIRE((original.apply(*deployment).succeeded == std::vector<bool>{true, true}));
  REQUIRE(original.state().getContractCode(forwarder) == forwarderRuntime);
  const auto beforeTen = original.snapshot("height-nine");

  // Height 10: every malformed shape is accepted with its historical value.
  const auto legacy = original.block(malformed);
  const auto legacyOutcome = original.apply(*legacy);
  REQUIRE(legacyOutcome.succeeded == std::vector<bool>(malformed.size(), true));
  const auto heightTen = original.snapshot("height-ten");
  CHECK(stored(heightTen, "calls") == uint256_t(malformed.size()));
  CHECK(stored(heightTen, "bytes") == legacyBytes);
  CHECK(stored(heightTen, "numbers") == legacyNumbers);
  REQUIRE_FALSE(rows(heightTen, DBPrefix::vmStorage).empty());

  // Height 11: every shape is rejected. The included failures charge gas and
  // advance the nonce, and nothing else changes: neither the native probe nor
  // the forwarder's storage write that preceded the rejected native decode.
  const auto nonceBefore = original.state().getNativeNonce(sender);
  const auto balanceBefore = original.state().getNativeBalance(sender);
  const auto activated = original.block(malformed);
  const auto activatedOutcome = original.apply(*activated);
  CHECK(activatedOutcome.succeeded == std::vector<bool>(malformed.size(), false));
  uint256_t charged = 0;
  for (const uint64_t gas : activatedOutcome.gas) charged += uint256_t(gas) * price;
  CHECK(original.state().getNativeNonce(sender) == nonceBefore + malformed.size());
  CHECK(original.state().getNativeBalance(sender) == balanceBefore - charged);
  const auto heightEleven = original.snapshot("height-eleven");
  CHECK(static_cast<bool>(rows(heightEleven, probePrefix()) == rows(heightTen, probePrefix())));
  CHECK(static_cast<bool>(rows(heightEleven, DBPrefix::vmStorage) == rows(heightTen, DBPrefix::vmStorage)));

  // Height 12: canonical calls still work, directly and through the forwarder.
  const auto later = original.block(canonical);
  const auto laterOutcome = original.apply(*later);
  REQUIRE((laterOutcome.succeeded == std::vector<bool>{true, true}));
  const auto heightTwelve = original.snapshot("height-twelve");
  CHECK(stored(heightTwelve, "calls") == uint256_t(malformed.size() + 2));
  CHECK(stored(heightTwelve, "bytes") == legacyBytes + 6);
  CHECK_FALSE(static_cast<bool>(rows(heightTwelve, DBPrefix::vmStorage) == rows(heightEleven, DBPrefix::vmStorage)));

  // A node restarted from the persisted height-9 snapshot replays both heights.
  {
    Node replay("abiReplayFromNine");
    replay.state().loadSnapshot(beforeTen, false);
    CHECK(replay.apply(*legacy) == legacyOutcome);
    sameReceipts(replay, *legacy, legacyOutcome);
    sameRows(replay.snapshot("height-ten"), heightTen);
    CHECK(replay.apply(*activated) == activatedOutcome);
    sameReceipts(replay, *activated, activatedOutcome);
    sameRows(replay.snapshot("height-eleven"), heightEleven);
    CHECK(replay.apply(*later) == laterOutcome);
    sameRows(replay.snapshot("height-twelve"), heightTwelve);
  }
  // A node restored from the height-10 snapshot (probe and forwarder loaded
  // from the database) replays the rejections and the later block.
  {
    Node restored("abiReplayFromTen");
    restored.state().loadSnapshot(heightTen, false);
    CHECK(restored.apply(*activated) == activatedOutcome);
    sameReceipts(restored, *activated, activatedOutcome);
    sameRows(restored.snapshot("height-eleven"), heightEleven);
    CHECK(restored.apply(*later) == laterOutcome);
    sameRows(restored.snapshot("height-twelve"), heightTwelve);
  }
}

#endif // BUILD_TESTNET
