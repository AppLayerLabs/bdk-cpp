/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// A non-std exception thrown by a native contract body must never be
// reported as accepted body success, must never commit accounts, native
// SafeVariables, EVM storage, events or the persisted call trace, and must
// never cross the noexcept EVMC C ABI. The fixture below is a real
// DynamicContract whose registered bodies throw an integer and a local tag
// type (both non-std), plus a std::runtime_error control and a success
// control. Every call goes through the production dispatcher, ContractHost and
// EvmContractExecutor code paths.
//
// Throw inventory: every throw expression shipped
// in the production native/host paths under src/contract is std::exception
// derived -- std::runtime_error, std::overflow_error, std::underflow_error,
// std::domain_error, and DynamicException, which is declared as
// "class DynamicException : public std::exception" in
// src/utils/dynamicexception.h. There is no shipped non-std throw in that
// production surface, and no ordinary calldata route reaches this case, so the
// NonStdTag/integer throws below are a deterministic LOCAL fixture. They are
// not a claim that shipped code throws non-std types.
//
// Receipts: this fixture drives ContractHost
// directly over Blockchain::storage() (no Storage::start(), no State, no
// processBlock/processTransaction). Receipts are materialized only by
// State::processBlock/processTransaction, so this offline fixture cannot
// produce a receipt. The required included-transaction receipt status and the
// outer nonce/fee settlement are asserted by the sibling oracle
// "[mixed-native-tx-settlement]" in
// tests/regression/mixed-evm-native-failure-boundary.cpp, so they are
// not repeated in this file. The trace
// state of included calls IS reachable
// here: ContractHost's destructor persists messageHandler_.getCallTrace() under
// the transaction hash (src/contract/contracthost.cpp), so every section below
// enables IndexingMode::RPC_TRACE and asserts the persisted trace, using a
// distinct transaction hash per call so no row is masked by a previous one.
//
// Every TEST_CASE below also carries the shared tag
// "[nonstandard-native-throw]" so one exact tag filter exercises the
// top-level, EVM-to-native nested, simulation and repeated-state boundaries.
//
// The State included-body boundary is covered structurally rather than by a
// receipt assertion: ContractHost::execute converts the non-std fault into a
// VMExecutionError (std::exception derived) before State can observe it, and
// State's only catch(...) is the snapshot verification at
// src/core/state.cpp. The settlement oracle named above exercises that
// boundary through State::processBlock.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "contract/templates/simplecontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "utils/eventsdb.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using Code = Bytes;

/// Deliberately not derived from std::exception.
struct NonStdTag {};

/// Native contract whose registered bodies throw non-std exceptions.
class ThrowingNativeContract final : public DynamicContract {
 private:
  SafeUint256_t number_;

  void registerContractFunctions() override;

 public:
  /// Constructor argument types.
  using ConstructorArguments = std::tuple<const Address&, const Address&, const uint64_t&>;

  ThrowingNativeContract(const Address& address, const Address& creator, const uint64_t& chainId)
    : DynamicContract("ThrowingNativeContract", address, creator, chainId), number_(this) {
    this->number_ = uint256_t(7);
    this->number_.commit();
    registerContractFunctions();
    this->number_.enableRegister();
  }

  /// Mutates native application state, then throws a non-std tag.
  void mutateThenBoomTag() {
    this->number_ += uint256_t(1);
    throw NonStdTag{};
  }

  /// Throws a non-std integer.
  void boomInt() { throw 0x5EED; }

  /// Throws a non-std local tag type.
  void boomTag() { throw NonStdTag{}; }

  /// std::exception control: must keep the pre-existing native failure path.
  void boomStd() { throw std::runtime_error("throwing native runtime error"); }

  /// Success control: mutates and returns normally.
  void poke() { this->number_ += uint256_t(1); }

  /// Success control: returns the stored native value.
  uint256_t peek() { return this->number_.get(); }

  uint256_t getNumber() const { return this->number_.get(); }

  /// Register the contract structure.
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, []() {
      DynamicContract::registerContractMethods<ThrowingNativeContract>(
        std::vector<std::string>{"address", "creator", "chainId"},
        std::make_tuple("mutateThenBoomTag", &ThrowingNativeContract::mutateThenBoomTag, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("boomInt", &ThrowingNativeContract::boomInt, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("boomTag", &ThrowingNativeContract::boomTag, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("boomStd", &ThrowingNativeContract::boomStd, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("poke", &ThrowingNativeContract::poke, FunctionTypes::NonPayable, std::vector<std::string>{}),
        std::make_tuple("peek", &ThrowingNativeContract::peek, FunctionTypes::NonPayable, std::vector<std::string>{})
      );
    });
  }

  /// Dump method.
  DBBatch dump() const override {
    DBBatch dbBatch = BaseContract::dump();
    dbBatch.push_back(
      StrConv::stringToBytes("number_"),
      UintConv::uint256ToBytes(this->number_.get()),
      this->getDBPrefix());
    return dbBatch;
  }
};

void ThrowingNativeContract::registerContractFunctions() {
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("mutateThenBoomTag", &ThrowingNativeContract::mutateThenBoomTag, FunctionTypes::NonPayable, this),
    std::make_tuple("boomInt", &ThrowingNativeContract::boomInt, FunctionTypes::NonPayable, this),
    std::make_tuple("boomTag", &ThrowingNativeContract::boomTag, FunctionTypes::NonPayable, this),
    std::make_tuple("boomStd", &ThrowingNativeContract::boomStd, FunctionTypes::NonPayable, this),
    std::make_tuple("poke", &ThrowingNativeContract::poke, FunctionTypes::NonPayable, this),
    std::make_tuple("peek", &ThrowingNativeContract::peek, FunctionTypes::NonPayable, this)
  );
}

Address rawAddress(uint8_t prefix, uint8_t last) {
  Bytes raw(20, 0);
  raw[0] = prefix;
  raw[19] = last;
  return Address(raw);
}

void push1(Code& code, uint8_t value) {
  code.push_back(0x60);
  code.push_back(value);
}

void push20(Code& code, const Address& address) {
  code.push_back(0x73);
  code.insert(code.end(), address.begin(), address.end());
}

// The ABI selector must include the argument types, exactly like the native
// dispatcher derives it from the registered member pointer.
template <typename... Args>
Bytes selectorCalldata(const char* signature, const Bytes& args = {}) {
  const auto encoded = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<Args...>(signature).value);
  Bytes input(encoded.begin(), encoded.end());
  input.insert(input.end(), args.begin(), args.end());
  return input;
}

// Calls `target` with `calldata`, deliberately discards the status flag, then
// writes storage slot 1 and reports success. A failed inner scope is invisible
// to this caller unless the failure latches a transaction-body abort.
Code callIgnoringFailure(const Address& target, const Bytes& calldata) {
  Code code;
  std::size_t dataOffsetOperand = 0;
  if (!calldata.empty()) {
    push1(code, static_cast<uint8_t>(calldata.size()));
    code.push_back(0x60);
    dataOffsetOperand = code.size();
    code.push_back(0x00);
    push1(code, 0x00);
    code.push_back(0x39); // CODECOPY
  }
  push1(code, 0x00); // retSize
  push1(code, 0x00); // retOffset
  push1(code, static_cast<uint8_t>(calldata.size())); // argsSize
  push1(code, 0x00); // argsOffset
  push1(code, 0x00); // value (CALL)
  push20(code, target);
  code.push_back(0x5a); // GAS
  code.push_back(0xf1); // CALL
  code.push_back(0x50); // POP status
  push1(code, 0x2a); // value
  push1(code, 0x01); // key
  code.push_back(0x55); // SSTORE
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xf3); // RETURN(0, 0)
  if (!calldata.empty()) {
    const std::size_t dataOffset = code.size();
    code.insert(code.end(), calldata.begin(), calldata.end());
    code[dataOffsetOperand] = static_cast<uint8_t>(dataOffset);
  }
  return code;
}

// CallTracer short-circuits to the raw handler unless the storage indexing mode
// is RPC_TRACE, so the fixture must opt in to get a persisted trace at all.
Options withIndexingMode(const Options& base, IndexingMode mode) {
  return Options(
    base.getRootPath(), base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
    base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
    mode, base.getCometBFT());
}

// Blockchain construction provides Storage without start(), so this fixture
// executes the real ContractHost path without launching Comet or ABCI.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

struct Outcome {
  bool succeeded = false;
  Bytes output;
  std::string error;
};

class ThrowFixture {
 public:
  explicit ThrowFixture(const std::string& root)
    : options(withIndexingMode(SDKTestSuite::getOptionsForTest(root), IndexingMode::RPC_TRACE)),
      chain(options, "nonstandard-native-throw"),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
    sender = rawAddress(0x55, 0x01);
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    ThrowingNativeContract::registerContract();
  }

  ThrowingNativeContract* addThrowing(const Address& address, const Address& creator) {
    auto owned = std::make_unique<ThrowingNativeContract>(address, creator, uint64_t(1));
    ThrowingNativeContract* raw = owned.get();
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    contracts.emplace(address, std::move(owned));
    return raw;
  }

  void addEvmContract(const Address& address, const Bytes& code) {
    auto shared = std::make_shared<Bytes>(code);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    accounts.emplace(address, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  /// Distinct transaction hash per host invocation so each persisted trace row
  /// is addressable and cannot be masked by a previous call's row.
  Hash nextTxHash() {
    Bytes seed{
      0x52, 0x42,
      static_cast<uint8_t>(callCounter_ & 0xFF),
      static_cast<uint8_t>((callCounter_ >> 8) & 0xFF)};
    ++callCounter_;
    return Utils::sha3(seed);
  }

  /// Persisted trace of the most recent host invocation. The ContractHost
  /// destructor writes it under the transaction hash used for that call.
  std::optional<trace::Call> lastTrace() { return chain.storage().getCallTrace(lastTxHash); }

  Outcome call(const Address& target, const Bytes& input) {
    lastTxHash = nextTxHash();
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(lastTxHash)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    Gas gas(30'000'000);
    Outcome result;
    {
      ContractHost host(vm.get(), chain.storage(), Hash{}, context);
      try {
        EncodedCallMessage msg(sender, target, gas, uint256_t(0), View<Bytes>(input));
        result.output = host.execute(msg);
        result.succeeded = true;
      } catch (const std::exception& err) {
        // A contained failure is reported through the ordinary error channel.
        // A non-std escape is not caught here on purpose: on the unpatched tree
        // it leaves the test case, which is exactly the defect.
        result.succeeded = false;
        result.error = err.what() != nullptr ? err.what() : "";
      }
    }
    return result;
  }

  Outcome simulate(const Address& target, const Bytes& input) {
    lastTxHash = nextTxHash();
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(lastTxHash)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    Gas gas(30'000'000);
    Outcome result;
    {
      ContractHost host(vm.get(), chain.storage(), Hash{}, context);
      try {
        EncodedCallMessage msg(sender, target, gas, uint256_t(0), View<Bytes>(input));
        result.output = host.simulate(msg);
        result.succeeded = true;
      } catch (const std::exception& err) {
        result.succeeded = false;
        result.error = err.what() != nullptr ? err.what() : "";
      }
    }
    return result;
  }

  const Options options;
  OfflineChain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  Address sender;
  Hash lastTxHash{};
  std::size_t callCounter_ = 0;
};

// Requires the persisted trace of the most recent host invocation to exist and
// returns it by value.
trace::Call lastTraceOrFail(ThrowFixture& fixture) {
  auto trace = fixture.lastTrace();
  REQUIRE(trace.has_value());
  return *trace;
}

// True when the trace contains a child frame calling `to` that ended reverted.
bool hasRevertedCallTo(const trace::Call& trace, const Address& to) {
  for (const auto& child : trace.calls) {
    if (child.to == to && child.status == trace::CallStatus::EXECUTION_REVERTED) return true;
  }
  return false;
}

} // namespace

// A non-std throw from a native body reached through the top-level host boundary
// must be contained: no accepted result, no committed state, and the process
// must survive so the following success control still runs.
TEST_CASE(
  "top-level native non-std throws are contained without committing",
  "[nonstandard-native-throw]"
) {
  SECTION("non-std tag throw is contained") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2TopLevelTag"));
    const Address native = rawAddress(0x00, 0xb1);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
    const uint256_t balanceBefore = fixture.accounts.at(native)->balance;
    const Hash codeHashBefore = fixture.accounts.at(native)->codeHash;

    const Outcome result = fixture.call(native, selectorCalldata<>("boomTag"));
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("non-standard exception") != std::string::npos);
    CHECK(result.output.empty());
    CHECK(fixture.slots.empty());
    CHECK(fixture.accounts.at(native)->balance == balanceBefore);
    CHECK(fixture.accounts.at(native)->codeHash == codeHashBefore);
    CHECK(fixture.accounts.count(native) == 1);
    CHECK(fixture.contracts.count(native) == 1);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    CHECK(contract->getNumber() == uint256_t(7));

    // The persisted trace must record the failed frame as reverted, not as an
    // accepted body success.
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == native);

    // Process/host survival: the same host path still answers a normal call.
    const Outcome after = fixture.call(native, selectorCalldata<>("peek"));
    CHECK(after.succeeded);
    CHECK(after.output == ABI::Encoder::encodeData(uint256_t(7)));
    const trace::Call successTrace = lastTraceOrFail(fixture);
    CHECK(successTrace.status == trace::CallStatus::SUCCEEDED);
    CHECK(successTrace.to == native);
  }

  SECTION("non-std integer throw is contained") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2TopLevelInt"));
    const Address native = rawAddress(0x00, 0xb2);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);

    const Outcome result = fixture.call(native, selectorCalldata<>("boomInt"));
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("non-standard exception") != std::string::npos);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == native);
  }

  SECTION("native mutation then non-std throw does not commit") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2TopLevelMutation"));
    const Address native = rawAddress(0x00, 0xb3);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
    const uint256_t balanceBefore = fixture.accounts.at(native)->balance;

    const Outcome result = fixture.call(native, selectorCalldata<>("mutateThenBoomTag"));
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("non-standard exception") != std::string::npos);
    CHECK(fixture.slots.empty());
    // The pre-throw SafeVariable write is rolled back with the body.
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.accounts.at(native)->balance == balanceBefore);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == native);
  }

  SECTION("std::runtime_error keeps the pre-existing native failure path") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2TopLevelStd"));
    const Address native = rawAddress(0x00, 0xb4);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);

    const Outcome result = fixture.call(native, selectorCalldata<>("boomStd"));
    CHECK_FALSE(result.succeeded);
    CHECK_FALSE(result.error.empty());
    CHECK(result.error.find("non-standard exception") == std::string::npos);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    // A std::runtime_error stays on the ordinary reverted path (not the
    // poison channel) and the trace still records the failed frame.
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.to == native);
  }

  SECTION("success control still commits the native body") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2TopLevelSuccess"));
    const Address native = rawAddress(0x00, 0xb5);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);

    const Outcome result = fixture.call(native, selectorCalldata<>("poke"));
    CHECK(result.succeeded);
    CHECK(result.error.empty());
    CHECK(contract->getNumber() == uint256_t(8));
    const trace::Call pokeTrace = lastTraceOrFail(fixture);
    CHECK(pokeTrace.status == trace::CallStatus::SUCCEEDED);
    CHECK(pokeTrace.from == fixture.sender);
    CHECK(pokeTrace.to == native);

    const Outcome peeked = fixture.call(native, selectorCalldata<>("peek"));
    CHECK(peeked.succeeded);
    CHECK(peeked.output == ABI::Encoder::encodeData(uint256_t(8)));
    const trace::Call peekTrace = lastTraceOrFail(fixture);
    CHECK(peekTrace.status == trace::CallStatus::SUCCEEDED);
    CHECK(peekTrace.to == native);
  }
}

// The nested EVM-to-native path does not pass through ContractHost::execute.
// A non-std throw from the native body must be contained at the noexcept EVMC
// callback: the enclosing EVM frame must not be able to hide the fault and
// commit its own storage or the native mutation.
TEST_CASE(
  "nested EVM to native non-std throws abort the enclosing body",
  "[nonstandard-native-throw][nonstandard-native-throw-evm]"
) {
  SECTION("non-std tag throw inside a CALL is not swallowed") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2NestedTag"));
    const Address native = rawAddress(0x00, 0xc1);
    const Address outer = rawAddress(0x0E, 0xc1);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
    fixture.addEvmContract(outer, callIgnoringFailure(native, selectorCalldata<>("boomTag")));
    const uint256_t balanceBefore = fixture.accounts.at(native)->balance;
    const Hash codeHashBefore = fixture.accounts.at(native)->codeHash;

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK_FALSE(result.error.empty());
    CHECK(result.output.empty());
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.accounts.at(native)->balance == balanceBefore);
    CHECK(fixture.accounts.at(native)->codeHash == codeHashBefore);
    CHECK(fixture.accounts.count(native) == 1);
    CHECK(fixture.contracts.count(native) == 1);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());

    // The enclosing EVM frame superficially succeeds, but the trace must still
    // show the child native frame as reverted: the fault was not swallowed.
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == outer);
    CHECK(hasRevertedCallTo(trace, native));
  }

  SECTION("non-std mutation then throw rolls the native mutation back") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2NestedMutation"));
    const Address native = rawAddress(0x00, 0xc2);
    const Address outer = rawAddress(0x0E, 0xc2);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
    fixture.addEvmContract(outer, callIgnoringFailure(native, selectorCalldata<>("mutateThenBoomTag")));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());

    // Deterministic replay on the same fixture state.
    const Outcome replay = fixture.call(outer, {});
    CHECK_FALSE(replay.succeeded);
    CHECK(replay.error == result.error);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));

    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.to == outer);
    CHECK(hasRevertedCallTo(trace, native));
  }

  SECTION("std::runtime_error nested control stays an ordinary native failure") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2NestedStd"));
    const Address native = rawAddress(0x00, 0xc3);
    const Address outer = rawAddress(0x0E, 0xc3);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
    fixture.addEvmContract(outer, callIgnoringFailure(native, selectorCalldata<>("boomStd")));

    // An ordinary std::exception is a catchable CALL failure, not the
    // whole-body abort: it must not be converted to the non-standard poison and
    // must not be treated as a native-participation abort.
    const Outcome result = fixture.call(outer, {});
    CHECK(result.error.find("non-standard exception") == std::string::npos);
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.contracts.count(native) == 1);

    // Process/host survival after an ordinary nested native failure.
    const Outcome after = fixture.call(native, selectorCalldata<>("peek"));
    CHECK(after.succeeded);
    CHECK(after.output == ABI::Encoder::encodeData(uint256_t(7)));
    const trace::Call successTrace = lastTraceOrFail(fixture);
    CHECK(successTrace.status == trace::CallStatus::SUCCEEDED);
    CHECK(successTrace.to == native);
  }

  SECTION("pure EVM child failure is not converted into native poison") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2NestedPureEvm"));
    const Address child = rawAddress(0xC2, 0x01);
    const Address outer = rawAddress(0x0E, 0xc4);
    fixture.addEvmContract(child, Bytes{0x60, 0x00, 0x60, 0x00, 0xfd}); // REVERT(0, 0)
    fixture.addEvmContract(outer, callIgnoringFailure(child, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::SUCCEEDED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == outer);
  }
}

// Always-discard simulation must publish nothing, including when a native body
// throws non-std and when it succeeds and mutates native state.
TEST_CASE(
  "simulated non-std native throws and successes publish nothing",
  "[nonstandard-native-throw][nonstandard-native-throw-simulate]"
) {
  SECTION("simulated non-std throw publishes nothing") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2SimulateThrow"));
    const Address native = rawAddress(0x00, 0xd1);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);

    const Outcome result = fixture.simulate(native, selectorCalldata<>("mutateThenBoomTag"));
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    CHECK(fixture.accounts.count(native) == 1);
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == native);
  }

  SECTION("simulated native success publishes nothing") {
    ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2SimulateSuccess"));
    const Address native = rawAddress(0x00, 0xd2);
    ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);

    const Outcome result = fixture.simulate(native, selectorCalldata<>("poke"));
    CHECK(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::SUCCEEDED);
    CHECK(trace.from == fixture.sender);
    CHECK(trace.to == native);
  }
}

// Repeated contained failures must leave the same account, native and event
// state as a single failure, and the process must keep serving calls.
TEST_CASE(
  "repeated contained native non-std throws leave state unchanged",
  "[nonstandard-native-throw][nonstandard-native-throw-state]"
) {
  ThrowFixture fixture(SDKTestSuite::createTestDumpPath("rb2Repeated"));
  const Address native = rawAddress(0x00, 0xe1);
  ThrowingNativeContract* contract = fixture.addThrowing(native, fixture.sender);
  const uint256_t balanceBefore = fixture.accounts.at(native)->balance;
  const Hash codeHashBefore = fixture.accounts.at(native)->codeHash;
  std::vector<Hash> seenTxHashes;

  for (int i = 0; i < 3; ++i) {
    const Outcome result = fixture.call(native, selectorCalldata<>("mutateThenBoomTag"));
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("non-standard exception") != std::string::npos);
    CHECK(fixture.slots.empty());
    CHECK(contract->getNumber() == uint256_t(7));
    CHECK(fixture.accounts.at(native)->balance == balanceBefore);
    CHECK(fixture.accounts.at(native)->codeHash == codeHashBefore);
    CHECK(fixture.accounts.count(native) == 1);
    CHECK(fixture.contracts.count(native) == 1);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());

    // Each failure keeps its own reverted trace row under a distinct tx hash,
    // and earlier rows stay addressable instead of being overwritten.
    for (const Hash& earlier : seenTxHashes) {
      CHECK(earlier != fixture.lastTxHash);
      CHECK(fixture.chain.storage().getCallTrace(earlier).has_value());
    }
    seenTxHashes.push_back(fixture.lastTxHash);
    const trace::Call trace = lastTraceOrFail(fixture);
    CHECK(trace.status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(trace.to == native);
  }

  const Outcome after = fixture.call(native, selectorCalldata<>("peek"));
  CHECK(after.succeeded);
  CHECK(after.output == ABI::Encoder::encodeData(uint256_t(7)));
  const trace::Call successTrace = lastTraceOrFail(fixture);
  CHECK(successTrace.status == trace::CallStatus::SUCCEEDED);
  CHECK(successTrace.to == native);
}
