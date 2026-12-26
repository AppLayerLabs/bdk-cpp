#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// Tests only, no source change. The ABI decoder
// has rejected noncanonical bool, address and bytesN words at every height
// since the scalar canonicality checks. These cases pin that behavior at the
// last legacy height (10) and the first activated height (11): the decoder
// itself, native dispatch before the method runs, and signed, persisted
// transactions replayed by a node restored from snapshots.
//
// Validity follows the Solidity ABI specification and the ABI coder v2
// decoder, which reverts on a word outside the static type's range:
//
//   type     word                                   Solidity   BDK (10 and 11)
//   bool     0 / 1                                  valid      false / true
//   bool     2, 0x100, high byte set, all ones      invalid    rejected
//   address  upper 12 bytes zero                    valid      the low 20 bytes
//   address  any upper 12 bytes nonzero             invalid    rejected
//   bytesN   bytes N..31 zero (right padding)       valid      the first N bytes
//   bytesN   any padding byte nonzero               invalid    rejected
//   bytes32  any word (no padding)                  valid      the word
//   uint8    0..255                                 valid      the value
//   uint8    0x100 and above                        invalid    rejected; the text is the
//            checked conversion's at 10 and the ABI check's from 11

#ifndef BUILD_TESTNET

class AbiCanonicalScalarProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  AbiCanonicalScalarProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("AbiCanonicalScalarProbe", self, creator, chain) {
    initialize();
  }

  AbiCanonicalScalarProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    calls_ = UintConv::bytesToUint256(db.get(std::string_view("calls"), getDBPrefix()));
    seen_ = UintConv::bytesToUint256(db.get(std::string_view("seen"), getDBPrefix()));
    initialize();
  }

  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("calls"), UintConv::uint256ToBytes(calls_.get()), getDBPrefix());
    batch.push_back(StrConv::stringToBytes("seen"), UintConv::uint256ToBytes(seen_.get()), getDBPrefix());
    return batch;
  }

  void flag(const bool& value) { note(value ? 1 : 0); }
  void owner(const Address& value) { note(value[19]); }
  void tag(const Bytes4& value) { note(value[0]); }
  void mixed(const bool& value, const Address& account, const Bytes4& data) {
    note((value ? 1 : 0) + account[19] + data[0]);
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<AbiCanonicalScalarProbe>(
        std::vector<std::string>{},
        std::make_tuple("flag", &AbiCanonicalScalarProbe::flag, FunctionTypes::NonPayable,
                        std::vector<std::string>{"value"}),
        std::make_tuple("owner", &AbiCanonicalScalarProbe::owner, FunctionTypes::NonPayable,
                        std::vector<std::string>{"value"}),
        std::make_tuple("tag", &AbiCanonicalScalarProbe::tag, FunctionTypes::NonPayable,
                        std::vector<std::string>{"value"}),
        std::make_tuple("mixed", &AbiCanonicalScalarProbe::mixed, FunctionTypes::NonPayable,
                        std::vector<std::string>{"value", "account", "data"}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("flag", &AbiCanonicalScalarProbe::flag, FunctionTypes::NonPayable, this),
      std::make_tuple("owner", &AbiCanonicalScalarProbe::owner, FunctionTypes::NonPayable, this),
      std::make_tuple("tag", &AbiCanonicalScalarProbe::tag, FunctionTypes::NonPayable, this),
      std::make_tuple("mixed", &AbiCanonicalScalarProbe::mixed, FunctionTypes::NonPayable, this));
  }

private:
  void note(uint64_t value) {
    calls_ += uint256_t(1);
    seen_ += uint256_t(value);
  }

  void initialize() {
    calls_.commit();
    seen_.commit();
    calls_.enableRegister();
    seen_.enableRegister();
    registerContractFunctions();
  }

  SafeUint256_t calls_{this};
  SafeUint256_t seen_{this};
};

namespace {

Bytes zero() { return Bytes(32, 0); }

Bytes with(std::initializer_list<std::pair<size_t, uint8_t>> bytes) {
  Bytes result(32, 0);
  for (const auto& [index, value] : bytes) result[index] = value;
  return result;
}

Bytes ones() { return Bytes(32, 0xff); }

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

// One row of the validity table: the word, whether Solidity accepts it, and
// for a valid word the bytes BDK must return (bool: one byte, 0 or 1).
struct Row {
  std::string name;
  Bytes word;
  bool valid;
  Bytes expected;
};

const std::string boolMessage = "ABI: noncanonical bool word";
const std::string addressMessage = "ABI: noncanonical address word";
const std::string fixedMessage = "ABI: noncanonical fixed-bytes word";

std::vector<Row> boolRows() {
  return {
    {"bool 0", zero(), true, Bytes{0}},
    {"bool 1", word(1), true, Bytes{1}},
    {"bool 2", word(2), false, {}},
    {"bool 0x100", word(0x100), false, {}},
    {"bool 0x101", word(0x101), false, {}},
    {"bool high byte set, low byte 1", with({{0, 0x80}, {31, 1}}), false, {}},
    {"bool high byte set, low byte 0", with({{0, 0x01}}), false, {}},
    {"bool 0xff", word(0xff), false, {}},
    {"bool all ones", ones(), false, {}},
  };
}

Bytes lowTwenty(uint8_t value) {
  Bytes result(32, 0);
  for (size_t i = 12; i < 32; ++i) result[i] = value;
  return result;
}

std::vector<Row> addressRows() {
  return {
    {"address zero", zero(), true, Bytes(20, 0)},
    {"address low 20 bytes ff", lowTwenty(0xff), true, Bytes(20, 0xff)},
    {"address byte 0 nonzero", with({{0, 1}}), false, {}},
    {"address byte 11 nonzero", with({{11, 1}, {31, 7}}), false, {}},
    {"address all ones", ones(), false, {}},
  };
}

std::vector<Row> bytes4Rows() {
  return {
    {"bytes4 zero", zero(), true, Bytes(4, 0)},
    {"bytes4 deadbeef", with({{0, 0xde}, {1, 0xad}, {2, 0xbe}, {3, 0xef}}), true, Bytes{0xde, 0xad, 0xbe, 0xef}},
    {"bytes4 padding byte 4 nonzero", with({{0, 0xde}, {4, 1}}), false, {}},
    {"bytes4 padding byte 31 nonzero", with({{31, 1}}), false, {}},
    {"bytes4 all ones", ones(), false, {}},
  };
}

std::vector<Row> bytes1Rows() {
  return {
    {"bytes1 ab", with({{0, 0xab}}), true, Bytes{0xab}},
    {"bytes1 padding byte 1 nonzero", with({{0, 0xab}, {1, 1}}), false, {}},
    {"bytes1 padding byte 31 nonzero", with({{31, 1}}), false, {}},
  };
}

std::vector<Row> bytes32Rows() {
  return {
    {"bytes32 all ones", ones(), true, ones()},
    {"bytes32 high and low bytes", with({{0, 1}, {31, 2}}), true, with({{0, 1}, {31, 2}})},
  };
}

template <typename T> Bytes value(const T& decoded) {
  if constexpr (std::is_same_v<T, bool>) return Bytes{static_cast<uint8_t>(decoded ? 1 : 0)};
  else return Bytes(decoded.begin(), decoded.end());
}

// Every decoder entry point a native call or a persisted load may use:
// height 10 (Legacy), height 11 (CompleteWord) and the default decodeData.
template <typename T> void table(const std::vector<Row>& rows, const std::string& message) {
  for (const Row& row : rows) {
    INFO(row.name);
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      if (row.valid) {
        REQUIRE(value(std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(row.word, height))) == row.expected);
      } else {
        REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<T>(row.word, height)), message);
      }
    }
    if (row.valid) {
      REQUIRE(value(std::get<0>(ABI::Decoder::decodeData<T>(row.word))) == row.expected);
    } else {
      REQUIRE_THROWS_WITH((ABI::Decoder::decodeData<T>(row.word)), message);
    }
  }
}

} // namespace

TEST_CASE("ABI scalar words follow the Solidity validity table at heights 10 and 11",
          "[regression][abi-scalar-canonical]") {
  SECTION("bool") { table<bool>(boolRows(), boolMessage); }
  SECTION("address") { table<Address>(addressRows(), addressMessage); }
  SECTION("bytes4") { table<Bytes4>(bytes4Rows(), fixedMessage); }
  SECTION("bytes1") { table<Bytes1>(bytes1Rows(), fixedMessage); }
  SECTION("bytes32 has no padding to check") { table<Bytes32>(bytes32Rows(), fixedMessage); }

  SECTION("a noncanonical word is rejected wherever it sits") {
    // Second argument, vector element and dynamic tuple member.
    const Bytes badBool = word(2);
    const Bytes badAddress = with({{0, 1}});
    const Bytes badBytes4 = with({{4, 1}});
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<uint256_t, bool>(concat({word(7), badBool}), height)),
                          boolMessage);
      REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<std::vector<bool>>(
                             concat({word(0x20), word(2), word(1), badBool}), height)),
                          boolMessage);
      REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<std::vector<Address>>(
                             concat({word(0x20), word(1), badAddress}), height)),
                          addressMessage);
      REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<std::tuple<Bytes4, std::string>>(
                             concat({word(0x20), badBytes4, word(0x40), word(1), with({{0, 'A'}})}), height)),
                          fixedMessage);
      REQUIRE(std::get<1>(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::tuple<Bytes4, std::string>>(
                concat({word(0x20), with({{0, 9}}), word(0x40), word(1), with({{0, 'A'}})}), height))) == "A");
      // Controls: the same shapes with canonical words decode.
      REQUIRE(std::get<1>(ABI::Decoder::decodeDataAtHeight<uint256_t, bool>(concat({word(7), word(1)}), height)));
      REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::vector<bool>>(
                concat({word(0x20), word(2), word(1), word(0)}), height)) == std::vector<bool>{true, false});
    }
  }
}

namespace {

// A native contract dispatched directly (ContractHost, evmEthCall) at a given
// block height. Each method counts its own invocations, so a rejection that
// happens before the method body leaves the count unchanged.
class DispatchProbe final : public DynamicContract {
public:
  DispatchProbe() : DynamicContract("DispatchProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(
      std::make_tuple("flag", &DispatchProbe::flag, FunctionTypes::NonPayable, this),
      std::make_tuple("owner", &DispatchProbe::owner, FunctionTypes::NonPayable, this),
      std::make_tuple("tag", &DispatchProbe::tag, FunctionTypes::NonPayable, this),
      std::make_tuple("mixed", &DispatchProbe::mixed, FunctionTypes::NonPayable, this),
      std::make_tuple("small", &DispatchProbe::small, FunctionTypes::NonPayable, this));
  }
  uint64_t flag(const bool& value) { ++calls; last = value ? 1 : 0; return 1; }
  uint64_t owner(const Address& value) { ++calls; last = value[19]; return 1; }
  uint64_t tag(const Bytes4& value) { ++calls; last = value[0]; return 1; }
  uint64_t mixed(const bool& value, const Address& account, const Bytes4& data) {
    ++calls; last = (value ? 1 : 0) + account[19] + data[0]; return 1;
  }
  uint64_t small(const uint8_t& value) { ++calls; last = value; return 1; }
  uint64_t calls = 0;
  uint64_t last = 0;
};

template <typename... Args> Bytes call(const char* name, std::initializer_list<Bytes> words) {
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<Args...>(name).value);
  Bytes data(selector.begin(), selector.end());
  for (const Bytes& item : words) Utils::appendBytes(data, item);
  return data;
}

struct Dispatch {
  std::string root;
  Blockchain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  explicit Dispatch(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), chain(SDKTestSuite::getOptionsForTest(root), root) {}

  Bytes invoke(DispatchProbe& probe, int64_t height, const Bytes& input) {
    auto context = ExecutionContext::Builder()
      .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(1'000'000).blockNumber(height).blockTimestamp(height).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    evmc_message message{};
    message.input_data = input.data();
    message.input_size = input.size();
    message.gas = 1'000'000;
    return probe.evmEthCall(message, &host);
  }
};

} // namespace

TEST_CASE("Native dispatch rejects noncanonical scalar words before the method runs at heights 10 and 11",
          "[regression][abi-scalar-dispatch]") {
  Dispatch dispatch("abiScalarDispatch");
  const Bytes one = ABI::Encoder::encodeData(uint64_t(1));
  const Bytes goodAddress = with({{31, 7}});
  const Bytes goodTag = with({{0, 9}});
  const std::vector<std::pair<std::string, Bytes>> malformed{
    {"flag(2)", call<bool>("flag", {word(2)})},
    {"flag(0x100)", call<bool>("flag", {word(0x100)})},
    {"flag(high byte set)", call<bool>("flag", {with({{0, 0x80}, {31, 1}})})},
    {"owner(byte 0 nonzero)", call<Address>("owner", {with({{0, 1}, {31, 7}})})},
    {"owner(byte 11 nonzero)", call<Address>("owner", {with({{11, 1}, {31, 7}})})},
    {"tag(padding byte 4 nonzero)", call<Bytes4>("tag", {with({{0, 9}, {4, 1}})})},
    {"tag(padding byte 31 nonzero)", call<Bytes4>("tag", {with({{0, 9}, {31, 1}})})},
    {"mixed(bool 2, ...)", call<bool, Address, Bytes4>("mixed", {word(2), goodAddress, goodTag})},
    {"mixed(..., address upper byte, ...)",
     call<bool, Address, Bytes4>("mixed", {word(1), with({{5, 1}, {31, 7}}), goodTag})},
    {"mixed(..., bytes4 padding)", call<bool, Address, Bytes4>("mixed", {word(1), goodAddress, with({{0, 9}, {30, 1}})})},
  };
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    DispatchProbe probe;
    REQUIRE(dispatch.invoke(probe, height, call<bool>("flag", {word(1)})) == one);
    REQUIRE(probe.last == 1);
    REQUIRE(dispatch.invoke(probe, height, call<Address>("owner", {goodAddress})) == one);
    REQUIRE(probe.last == 7);
    REQUIRE(dispatch.invoke(probe, height, call<Bytes4>("tag", {goodTag})) == one);
    REQUIRE(probe.last == 9);
    REQUIRE(dispatch.invoke(probe, height, call<bool, Address, Bytes4>("mixed", {word(1), goodAddress, goodTag})) == one);
    REQUIRE(probe.last == 17);
    REQUIRE(probe.calls == 4);
    for (const auto& [name, input] : malformed) {
      INFO(name);
      REQUIRE_THROWS_AS(dispatch.invoke(probe, height, input), std::invalid_argument);
      REQUIRE(probe.calls == 4);
      REQUIRE(probe.last == 17);
    }
  }
}

namespace {

// An unsigned word one past the type's maximum, and the maximum itself.
template <typename T> void uintRange(unsigned bits) {
  const uint256_t maximum = (uint256_t(1) << bits) - 1;
  const Bytes atMaximum = ABI::Encoder::encodeData(maximum);
  const Bytes beyond = ABI::Encoder::encodeData(maximum + 1);
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("uint" << bits << " height " << height);
    REQUIRE(uint256_t(std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(atMaximum, height))) == maximum);
    REQUIRE_THROWS(ABI::Decoder::decodeDataAtHeight<T>(beyond, height));
    REQUIRE_THROWS(ABI::Decoder::decodeDataAtHeight<T>(ones(), height));
  }
  REQUIRE_THROWS(ABI::Decoder::decodeData<T>(beyond));
}

} // namespace

TEST_CASE("Observed: uintN words above the type range are rejected at heights 10 and 11",
          "[regression][abi-uint-range-observed]") {
  // Solidity's ABI coder v2 reverts on these words and BDK never truncated
  // them. Only the error has changed: its type is that of
  // the other noncanonical words, and from height 11 its text is too.
  const std::string conversion = "Could not convert to the target type - -value is out of range.";
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    const std::string message = height == 10 ? conversion : "ABI: noncanonical uint word";
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(0xff), height)) == 0xff);
    REQUIRE_THROWS_WITH(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(0x100), height), message);
    REQUIRE_THROWS_WITH(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(0x1ff), height), message);
  }
  uintRange<uint8_t>(8);
  uintRange<uint16_t>(16);
  uintRange<uint24_t>(24);
  uintRange<uint32_t>(32);
  uintRange<uint64_t>(64);
  uintRange<uint136_t>(136);
  uintRange<uint248_t>(248);

  // Native dispatch: the word is rejected before the method body runs.
  Dispatch dispatch("abiUintRange");
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    DispatchProbe probe;
    REQUIRE(dispatch.invoke(probe, height, call<uint8_t>("small", {word(0xff)})) ==
            ABI::Encoder::encodeData(uint64_t(1)));
    REQUIRE(probe.calls == 1);
    REQUIRE(probe.last == 0xff);
    REQUIRE_THROWS(dispatch.invoke(probe, height, call<uint8_t>("small", {word(0x100)})));
    REQUIRE(probe.calls == 1);
    REQUIRE(probe.last == 0xff);
  }
}

namespace {

const PrivKey signingKey(Hash(uint256_t(5)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const Address scalarProbe = generateContractAddress(uint64_t(0), sender);
const Address forwarder = generateContractAddress(uint64_t(1), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
constexpr uint64_t transactionGas = 1'000'000;
constexpr uint64_t price = 2'500'000'000;

void install() {
  AbiCanonicalScalarProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "AbiCanonicalScalarProbe",
    &AbiCanonicalScalarProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<AbiCanonicalScalarProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<AbiCanonicalScalarProbe>(address, db);
    }
  });
}

Bytes rawCall(const std::string& signature) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(digest.begin(), digest.begin() + 4);
}

Bytes forwarded(const Bytes& data) {
  Bytes result(12, 0);
  result.insert(result.end(), scalarProbe.begin(), scalarProbe.end());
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

// The field does not exist in older revisions; the file must still build there.
template <typename Row> uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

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

  Outcome apply(const FinalizedBlock& block) {
    Outcome outcome;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, outcome.succeeded, outcome.gas, updates);
    REQUIRE(outcome.succeeded.size() == block.getTxs().size());
    REQUIRE(outcome.gas.size() == block.getTxs().size());
    sameReceipts(block, outcome);
    return outcome;
  }

  // The persisted receipts match the outcome.
  void sameReceipts(const FinalizedBlock& block, const Outcome& outcome) {
    for (size_t i = 0; i < outcome.gas.size(); ++i) {
      const auto receipt = chain.storage().getTxAdditionalData(block.getTxs().at(i)->hash());
      REQUIRE(receipt.has_value());
      CHECK(receipt->succeeded == outcome.succeeded[i]);
      CHECK(receipt->gasUsed == outcome.gas[i]);
    }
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
  Utils::appendBytes(prefix, scalarProbe);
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

// Failed transactions: none succeeded, each paid at least the intrinsic gas,
// the sender paid exactly the gas used and advanced its nonce once per tx.
void failedAndCharged(Node& node, const FinalizedBlock& block, const Outcome& outcome,
                      uint64_t nonceBefore, const uint256_t& balanceBefore) {
  CHECK(outcome.succeeded == std::vector<bool>(block.getTxs().size(), false));
  uint256_t charged = 0;
  for (const uint64_t gas : outcome.gas) {
    CHECK(gas >= 21'000);
    CHECK(gas <= transactionGas);
    charged += uint256_t(gas) * price;
  }
  CHECK(node.state().getNativeNonce(sender) == nonceBefore + block.getTxs().size());
  CHECK(node.state().getNativeBalance(sender) == balanceBefore - charged);
}

} // namespace

TEST_CASE("Signed noncanonical scalar calls fail identically at heights 10 and 11 and after restore",
          "[regression][abi-scalar-signed-replay]") {
  install();
  const auto manager = ProtocolContractAddresses.at("ContractManager");
  const Bytes goodAddress = with({{31, 7}});
  const Bytes goodTag = with({{0, 9}});
  const std::vector<Signed> malformed{
    {scalarProbe, call<bool>("flag", {word(2)})},
    {scalarProbe, call<bool>("flag", {word(0x100)})},
    {scalarProbe, call<bool>("flag", {with({{0, 0x80}, {31, 1}})})},
    {scalarProbe, call<Address>("owner", {with({{0, 1}, {31, 7}})})},
    {scalarProbe, call<Bytes4>("tag", {with({{0, 9}, {4, 1}})})},
    {scalarProbe, call<bool, Address, Bytes4>("mixed", {word(1), goodAddress, with({{0, 9}, {31, 1}})})},
    {forwarder, forwarded(call<bool>("flag", {word(2)}))},
    {forwarder, forwarded(call<Address>("owner", {with({{11, 1}, {31, 7}})}))},
  };
  const std::vector<Signed> canonical{
    {scalarProbe, call<bool>("flag", {word(1)})},
    {forwarder, forwarded(call<bool, Address, Bytes4>("mixed", {word(1), goodAddress, goodTag}))},
  };

  Node original("abiScalarOriginal");
  original.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
  original.state().setBalance(sender, uint256_t("1000000000000000000000"));
  const auto deployment = original.block({
    {manager, rawCall("createNewAbiCanonicalScalarProbeContract()")},
    {std::nullopt, forwarderInit()}
  });
  REQUIRE((original.apply(*deployment).succeeded == std::vector<bool>{true, true}));
  REQUIRE(original.state().getContractCode(forwarder) == forwarderRuntime);
  const auto heightNine = original.snapshot("height-nine");
  REQUIRE(stored(heightNine, "calls") == 0);

  // Height 10, the last legacy height: every noncanonical word is rejected
  // before the method runs. Neither the probe nor the forwarder's storage
  // write that preceded the native decode changes.
  auto nonceBefore = original.state().getNativeNonce(sender);
  auto balanceBefore = original.state().getNativeBalance(sender);
  const auto legacy = original.block(malformed);
  const auto legacyOutcome = original.apply(*legacy);
  failedAndCharged(original, *legacy, legacyOutcome, nonceBefore, balanceBefore);
  const auto heightTen = original.snapshot("height-ten");
  CHECK(static_cast<bool>(rows(heightTen, probePrefix()) == rows(heightNine, probePrefix())));
  CHECK(static_cast<bool>(rows(heightTen, DBPrefix::vmStorage) == rows(heightNine, DBPrefix::vmStorage)));

  // Height 11, the first activated height: the same rejections, with the
  // same execution gas plus the type-2 calldata intrinsic that is charged
  // once from height 11: 4 per zero byte, 16 per nonzero byte.
  nonceBefore = original.state().getNativeNonce(sender);
  balanceBefore = original.state().getNativeBalance(sender);
  const auto activated = original.block(malformed);
  const auto activatedOutcome = original.apply(*activated);
  failedAndCharged(original, *activated, activatedOutcome, nonceBefore, balanceBefore);
  REQUIRE(activatedOutcome.gas.size() == legacyOutcome.gas.size());
  REQUIRE(activated->getTxs().size() == legacyOutcome.gas.size());
  // From height 11 gasUsed is the declared gas
  // limit, and the gas really used is the receipt's executionGasUsed, which is
  // at least the EIP-7623 floor: 21000 + 10 per zero byte + 40 per
  // nonzero byte.
  for (size_t i = 0; i < legacyOutcome.gas.size(); ++i) {
    uint64_t calldata = 0, floor = 21'000;
    for (const auto byte : activated->getTxs()[i]->getData()) {
      calldata += byte == 0 ? 4 : 16;
      floor += byte == 0 ? 10 : 40;
    }
    const auto receipt = original.chain.storage().getTxAdditionalData(activated->getTxs()[i]->hash());
    REQUIRE(receipt.has_value());
    CHECK(activatedOutcome.gas[i] == transactionGas);
    // EIP-2929: through the forwarder, the native probe is a cold
    // account (+2,500) and the forwarder's SSTORE to a new slot adds the 2,100
    // cold charge at height 11.
    const uint64_t cold = activated->getTxs()[i]->getTo() == forwarder ? 2'500 + 2'100 : 0;
    CHECK(executedGas(*receipt) == std::max(legacyOutcome.gas[i] + calldata + cold, floor));
  }
  const auto heightEleven = original.snapshot("height-eleven");
  CHECK(static_cast<bool>(rows(heightEleven, probePrefix()) == rows(heightNine, probePrefix())));
  CHECK(static_cast<bool>(rows(heightEleven, DBPrefix::vmStorage) == rows(heightNine, DBPrefix::vmStorage)));

  // Height 12: canonical words still reach the method, directly and through
  // the forwarder.
  const auto later = original.block(canonical);
  const auto laterOutcome = original.apply(*later);
  REQUIRE((laterOutcome.succeeded == std::vector<bool>{true, true}));
  const auto heightTwelve = original.snapshot("height-twelve");
  CHECK(stored(heightTwelve, "calls") == 2);
  CHECK(stored(heightTwelve, "seen") == 1 + 17);
  CHECK_FALSE(static_cast<bool>(rows(heightTwelve, DBPrefix::vmStorage) == rows(heightEleven, DBPrefix::vmStorage)));

  // A node restored from the height-9 snapshot replays heights 10 to 12.
  {
    Node replay("abiScalarFromNine");
    replay.state().loadSnapshot(heightNine, false);
    CHECK(replay.apply(*legacy) == legacyOutcome);
    sameRows(replay.snapshot("height-ten"), heightTen);
    CHECK(replay.apply(*activated) == activatedOutcome);
    sameRows(replay.snapshot("height-eleven"), heightEleven);
    CHECK(replay.apply(*later) == laterOutcome);
    sameRows(replay.snapshot("height-twelve"), heightTwelve);
  }
  // A node restored from the height-10 snapshot, with the probe and the
  // forwarder loaded from the database, replays heights 11 and 12.
  {
    Node restored("abiScalarFromTen");
    restored.state().loadSnapshot(heightTen, false);
    CHECK(restored.apply(*activated) == activatedOutcome);
    sameRows(restored.snapshot("height-eleven"), heightEleven);
    CHECK(restored.apply(*later) == laterOutcome);
    sameRows(restored.snapshot("height-twelve"), heightTwelve);
  }
}

#endif // BUILD_TESTNET
