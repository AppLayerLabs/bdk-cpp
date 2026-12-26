/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "contract/templates/simplecontract.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "utils/eventsdb.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using Code = Bytes;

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

// Copies `calldata` from the contract's own code into memory, performs a
// CALL/STATICCALL/DELEGATECALL to `target` using `opcode`, pops the status and
// then unconditionally REVERTs. Used both as a child EVM contract and as
// CREATE/CREATE2 init code.
Code nativeThenRevertOp(const Address& target, const Bytes& calldata, uint8_t opcode) {
  Code code;
  push1(code, static_cast<uint8_t>(calldata.size())); // size
  code.push_back(0x60);
  const std::size_t dataOffsetOperand = code.size();
  code.push_back(0x00);
  push1(code, 0x00); // destOffset
  code.push_back(0x39); // CODECOPY
  push1(code, 0x00); // retSize
  push1(code, 0x00); // retOffset
  push1(code, static_cast<uint8_t>(calldata.size())); // argsSize
  push1(code, 0x00); // argsOffset
  if (opcode == 0xf1) push1(code, 0x00); // value (CALL only)
  push20(code, target);
  code.push_back(0x5a); // GAS
  code.push_back(opcode);
  code.push_back(0x50); // POP status
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xfd); // REVERT(0, 0)
  const std::size_t dataOffset = code.size();
  code.insert(code.end(), calldata.begin(), calldata.end());
  code[dataOffsetOperand] = static_cast<uint8_t>(dataOffset);
  return code;
}

Code nativeThenRevert(const Address& target, const Bytes& calldata, bool staticCall) {
  return nativeThenRevertOp(target, calldata, staticCall ? 0xfa : 0xf1);
}

// Same as nativeThenRevert, but reaches the same native target `count` times
// before reverting. The second access reuses the already-enrolled SafeVariable
// and must behave exactly like the first one.
Code nativeRepeatThenRevert(
  const Address& target, const Bytes& calldata, uint8_t opcode, unsigned count
) {
  Code code;
  push1(code, static_cast<uint8_t>(calldata.size()));
  code.push_back(0x60);
  const std::size_t dataOffsetOperand = code.size();
  code.push_back(0x00);
  push1(code, 0x00);
  code.push_back(0x39); // CODECOPY
  for (unsigned i = 0; i < count; ++i) {
    push1(code, 0x00); // retSize
    push1(code, 0x00); // retOffset
    push1(code, static_cast<uint8_t>(calldata.size())); // argsSize
    push1(code, 0x00); // argsOffset
    if (opcode == 0xf1) push1(code, 0x00); // value (CALL only)
    push20(code, target);
    code.push_back(0x5a); // GAS
    code.push_back(opcode);
    code.push_back(0x50); // POP status
  }
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xfd); // REVERT(0, 0)
  const std::size_t dataOffset = code.size();
  code.insert(code.end(), calldata.begin(), calldata.end());
  code[dataOffsetOperand] = static_cast<uint8_t>(dataOffset);
  return code;
}

// Calls `target` with `calldata`, deliberately discards the status flag, then
// writes storage slot 1 and reports success. A failed inner scope is invisible
// to this caller unless the failure latches a transaction-body abort.
Code callIgnoringFailure(const Address& target, uint8_t opcode, const Bytes& calldata) {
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
  if (opcode == 0xf1) push1(code, 0x00); // value
  push20(code, target);
  code.push_back(0x5a); // GAS
  code.push_back(opcode);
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

// Calls each (target, opcode) pair in order, discarding every status flag, then
// writes storage slot 1 and reports success. This lets an outer frame hide a
// successful mixed scope and a later failing mixed scope from its own result.
Code callSequenceIgnoringFailure(const std::vector<std::pair<Address, uint8_t>>& calls) {
  Code code;
  for (const auto& call : calls) {
    push1(code, 0x00); // retSize
    push1(code, 0x00); // retOffset
    push1(code, 0x00); // argsSize
    push1(code, 0x00); // argsOffset
    if (call.second == 0xf1) push1(code, 0x00); // value
    push20(code, call.first);
    code.push_back(0x5a); // GAS
    code.push_back(call.second);
    code.push_back(0x50); // POP status
  }
  push1(code, 0x2a); // value
  push1(code, 0x01); // key
  code.push_back(0x55); // SSTORE
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xf3); // RETURN(0, 0)
  return code;
}

// Embeds `initCode` in the caller and performs CREATE or CREATE2 with a
// zero-value, zero-salt deployment, then discards the returned address.
Code createIgnoringFailure(const Bytes& initCode, bool create2) {
  Code code;
  push1(code, static_cast<uint8_t>(initCode.size()));
  code.push_back(0x60);
  const std::size_t initOffsetOperand = code.size();
  code.push_back(0x00);
  push1(code, 0x00);
  code.push_back(0x39); // CODECOPY
  if (create2) {
    push1(code, 0x00); // salt
    push1(code, static_cast<uint8_t>(initCode.size()));
    push1(code, 0x00); // offset
    push1(code, 0x00); // value
    code.push_back(0xf5); // CREATE2
  } else {
    push1(code, static_cast<uint8_t>(initCode.size()));
    push1(code, 0x00); // offset
    push1(code, 0x00); // value
    code.push_back(0xf0); // CREATE
  }
  code.push_back(0x50); // POP address
  push1(code, 0x2a); // value
  push1(code, 0x01); // key
  code.push_back(0x55); // SSTORE
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xf3); // RETURN(0, 0)
  const std::size_t initOffset = code.size();
  code.insert(code.end(), initCode.begin(), initCode.end());
  code[initOffsetOperand] = static_cast<uint8_t>(initOffset);
  return code;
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

class MixedScopeFixture {
 public:
  explicit MixedScopeFixture(const std::string& root)
    : options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, "mixed-native-failure-boundary"),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    sender = rawAddress(0x55, 0x01);
    nativeAddress = rawAddress(0x00, 0xa1);
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    SimpleContract::registerContract();
    simple = addSimple(nativeAddress, "initial", uint256_t(7), sender);
  }

  void addNative(const Address& address, std::unique_ptr<BaseContract> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    contracts.emplace(address, std::move(contract));
  }

  SimpleContract* addSimple(
    const Address& address, const std::string& name,
    const uint256_t& number, const Address& creator
  ) {
    auto owned = std::make_unique<SimpleContract>(
      name, number, std::make_tuple(name, number), address, creator, uint64_t(1));
    SimpleContract* raw = owned.get();
    addNative(address, std::move(owned));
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

  Outcome call(const Address& target, const Bytes& input) {
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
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
        // The host rolls the failed body back; keep the reason so controls can
        // prove which failure boundary produced the rejection.
        result.succeeded = false;
        result.error = err.what() != nullptr ? err.what() : "";
      }
    }
    return result;
  }

  Outcome simulate(const Address& target, const Bytes& input) {
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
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
  Address nativeAddress;
  SimpleContract* simple = nullptr;
};

} // namespace

// CALL, DELEGATECALL, CREATE and CREATE2 child scopes that ran native code and
// then failed must latch a whole-body abort even though the enclosing frame
// discards the converted EVMC status flag.
TEST_CASE(
  "mixed native participation failure aborts CALL DELEGATECALL CREATE and CREATE2 scopes",
  "[mixed-native-scope-boundary]"
) {
  const Bytes viewData = selectorCalldata<>("getName");

  SECTION("CALL child") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeCall"));
    const Address child = rawAddress(0xC1, 0x01);
    const Address outer = rawAddress(0x0E, 0x01);
    fixture.addEvmContract(child, nativeThenRevert(fixture.nativeAddress, viewData, false));
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xf1, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
  }

  SECTION("DELEGATECALL child") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeDelegateCall"));
    const Address child = rawAddress(0xC1, 0x03);
    const Address outer = rawAddress(0x0E, 0x03);
    fixture.addEvmContract(child, nativeThenRevert(fixture.nativeAddress, viewData, false));
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xf4, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
  }

  SECTION("CREATE init code") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeCreate"));
    const Address outer = rawAddress(0x0E, 0x04);
    const Bytes initCode = nativeThenRevert(fixture.nativeAddress, viewData, false);
    fixture.addEvmContract(outer, createIgnoringFailure(initCode, false));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
  }

  SECTION("CREATE2 init code") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeCreate2"));
    const Address outer = rawAddress(0x0E, 0x05);
    const Bytes initCode = nativeThenRevert(fixture.nativeAddress, viewData, false);
    fixture.addEvmContract(outer, createIgnoringFailure(initCode, true));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
  }
}

// STATICCALL child that successfully ran native code and then reverted must
// latch a body abort. The pure-EVM control in the same case proves a failing
// child without native participation stays an ordinary catchable EVM revert.
TEST_CASE(
  "static native participation failure aborts the body but pure EVM failure does not",
  "[mixed-native-static-participation]"
) {
  const Bytes viewData = selectorCalldata<>("getName");

  SECTION("participating STATICCALL child reverts") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeStaticCall"));
    const Address child = rawAddress(0xC1, 0x02);
    const Address outer = rawAddress(0x0E, 0x02);
    fixture.addEvmContract(child, nativeThenRevert(fixture.nativeAddress, viewData, true));
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xfa, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
  }

  SECTION("pure EVM STATICCALL child reverts") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativePureEvmControl"));
    const Address child = rawAddress(0xC2, 0x01);
    const Address outer = rawAddress(0x0E, 0x11);
    fixture.addEvmContract(child, Bytes{0x60, 0x00, 0x60, 0x00, 0xfd});
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xfa, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
  }
}

// A static-capability rejection happens before native participation is
// recorded, so it stays distinct from mixed-scope failure. A successful mixed
// native scope must still commit normally.
TEST_CASE(
  "static capability rejection stays distinct and successful mixed scope commits",
  "[mixed-native-static-control]"
) {
  SECTION("static native capability rejection is catchable") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeStaticCapControl"));
    const Address outer = rawAddress(0x0E, 0x12);
    fixture.addEvmContract(
      outer, callIgnoringFailure(fixture.nativeAddress, 0xfa, selectorCalldata<>("getNameNonView")));

    const Outcome result = fixture.call(outer, {});
    // The native non-view call is rejected before any native participation is
    // recorded, so this stays the ordinary C++ call-failure boundary rather
    // than the mixed-scope body abort, and the outer writes are rolled back.
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("C++ call failure") != std::string::npos);
    CHECK(result.error.find("Mixed EVM/native scope failed") == std::string::npos);
    CHECK(fixture.slots.empty());
  }

  SECTION("successful mixed native scope commits") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeSuccessControl"));
    const Address outer = rawAddress(0x0E, 0x13);
    fixture.addEvmContract(
      outer, callIgnoringFailure(fixture.nativeAddress, 0xfa, selectorCalldata<>("getName")));

    const Outcome result = fixture.call(outer, {});
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
  }
}

// A named precompile (sha256, address 0x02) is not native-contract
// participation: a frame that calls it and then reverts stays an ordinary
// catchable EVM failure and must not latch a body abort.
TEST_CASE(
  "named precompile failures remain ordinary catchable reverts",
  "[mixed-native-precompile-control]"
) {
  MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativePrecompileControl"));
  const Address precompile = rawAddress(0x00, 0x02); // sha256
  const Address child = rawAddress(0xC3, 0x01);
  const Address outer = rawAddress(0x0E, 0x21);
  fixture.addEvmContract(child, nativeThenRevert(precompile, Bytes(32, 0), true));
  fixture.addEvmContract(outer, callIgnoringFailure(child, 0xfa, {}));

  const Outcome result = fixture.call(outer, {});
  CHECK(result.succeeded);
  CHECK_FALSE(fixture.slots.empty());
}

// The acceptance oracle: an outer EVM frame calls a native writer that mutates
// native application state, then calls a second mixed scope that runs native
// code and fails, and finally reports success itself. The fix must reject
// that apparent root success and restore every observable piece of state the
// transaction touched: the outer return, native application values, EVM storage
// and code, object/account membership and published events. The same fixture
// state is then replayed to prove the rollback is deterministic.
TEST_CASE(
  "mixed native scope failure restores state and rejects apparent root success",
  "[mixed-native-acceptance]"
) {
  const Bytes viewData = selectorCalldata<>("getName");
  const Bytes setData = selectorCalldata<uint256_t>(
    "setNumber", ABI::Encoder::encodeData(uint256_t(99)));

  SECTION("native write then failing mixed child is fully rolled back") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeAcceptance"));
    const Address writer = rawAddress(0xC4, 0x01);
    const Address failing = rawAddress(0xC4, 0x02);
    const Address outer = rawAddress(0x0E, 0x31);
    const Address targetAddress = rawAddress(0x00, 0xa2);
    SimpleContract* target = fixture.addSimple(targetAddress, "initial", uint256_t(7), writer);

    const Bytes writerCode = callIgnoringFailure(targetAddress, 0xf1, setData);
    const Bytes failingCode = nativeThenRevert(targetAddress, viewData, true);
    fixture.addEvmContract(writer, writerCode);
    fixture.addEvmContract(failing, failingCode);
    const Bytes outerCode = callSequenceIgnoringFailure({{writer, 0xf1}, {failing, 0xf1}});
    fixture.addEvmContract(outer, outerCode);

    const uint256_t senderBalanceBefore = fixture.accounts.at(fixture.sender)->balance;
    const Hash writerCodeHash = fixture.accounts.at(writer)->codeHash;

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("Mixed EVM/native scope failed after native participation")
          != std::string::npos);
    CHECK(result.output.empty());
    CHECK(fixture.slots.empty());
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(target->getName() == "initial");
    CHECK(fixture.accounts.at(fixture.sender)->balance == senderBalanceBefore);
    CHECK(fixture.accounts.at(writer)->codeHash == writerCodeHash);
    CHECK(fixture.accounts.count(targetAddress) == 1);
    CHECK(fixture.contracts.count(targetAddress) == 1);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());

    // Deterministic replay of the same call on the same fixture state produces
    // the same rejected outcome and restores the same values.
    const Outcome replay = fixture.call(outer, {});
    CHECK_FALSE(replay.succeeded);
    CHECK(replay.error == result.error);
    CHECK(replay.output.empty());
    CHECK(fixture.slots.empty());
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }

  SECTION("repeated already-enrolled native variable still latches the body abort") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeRepeat"));
    const Address child = rawAddress(0xC4, 0x11);
    const Address outer = rawAddress(0x0E, 0x32);
    fixture.addEvmContract(
      child, nativeRepeatThenRevert(fixture.nativeAddress, viewData, 0xfa, 2));
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xfa, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("Mixed EVM/native scope failed after native participation")
          != std::string::npos);
    CHECK(fixture.slots.empty());
  }

  SECTION("escaped native exception stays a distinct catchable failure") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeEscapedException"));
    const Address outer = rawAddress(0x0E, 0x35);
    // fixture.simple was created by the EOA sender, so an EVM frame calling
    // setNumber triggers the native creator check and an escaped exception.
    fixture.addEvmContract(outer, callIgnoringFailure(fixture.nativeAddress, 0xf1, setData));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("C++ call failure") != std::string::npos);
    CHECK(result.error.find("Mixed EVM/native scope failed") == std::string::npos);
    CHECK(fixture.slots.empty());
  }

  SECTION("pure EVM DELEGATECALL failure remains catchable") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeDelegateControl"));
    const Address child = rawAddress(0xC4, 0x22);
    const Address outer = rawAddress(0x0E, 0x34);
    fixture.addEvmContract(child, Bytes{0x60, 0x00, 0x60, 0x00, 0xfd});
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xf4, {}));

    const Outcome result = fixture.call(outer, {});
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
  }
}

// Always-discard simulation must publish no state or index even when the
// simulated execution itself succeeds and mutates native application state.
TEST_CASE(
  "always-discard simulation publishes no state or index",
  "[mixed-native-simulation-control]"
) {
  const Bytes viewData = selectorCalldata<>("getName");
  const Bytes setData = selectorCalldata<uint256_t>(
    "setNumber", ABI::Encoder::encodeData(uint256_t(99)));

  SECTION("successful simulation discards native writes, storage and events") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeSimulation"));
    const Address outer = rawAddress(0x0E, 0x41);
    const Address targetAddress = rawAddress(0x00, 0xa3);
    SimpleContract* target = fixture.addSimple(targetAddress, "initial", uint256_t(7), outer);
    fixture.addEvmContract(outer, callIgnoringFailure(targetAddress, 0xf1, setData));

    const Outcome result = fixture.simulate(outer, {});
    CHECK(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    CHECK(fixture.accounts.count(targetAddress) == 1);
  }

  SECTION("simulated mixed failure publishes nothing") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeSimulationFailure"));
    const Address child = rawAddress(0xC5, 0x01);
    const Address outer = rawAddress(0x0E, 0x42);
    fixture.addEvmContract(child, nativeThenRevert(fixture.nativeAddress, viewData, true));
    fixture.addEvmContract(outer, callIgnoringFailure(child, 0xfa, {}));

    const Outcome result = fixture.simulate(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
    CHECK(fixture.simple->getNumber() == uint256_t(7));
  }
}

// Remaining cases: a finalizer (host destructor) entered while an
// exception is already unwinding after a latched mixed abort, an injected store
// fault inside a mixed-abort body, a native->EVM->native control chain, the
// persisted call trace for a mixed scope, and included-transaction sender nonce
// plus fixed burned-fee settlement through State::processTransaction.

#include <optional>
#include <stdexcept>

namespace {

ExecutionContext mixedContext(
  ExecutionContext::Storage& slots, ExecutionContext::Accounts& accounts,
  ExecutionContext::Contracts& contracts, ExecutionContext::EVMContracts& evmContracts,
  const Address& sender, const Hash& txHash
) {
  return ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(txHash)
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
}

Options withIndexingMode(const Options& base, IndexingMode mode) {
  return Options(
    base.getRootPath(), base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
    base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
    mode, base.getCometBFT());
}

} // namespace

// Finalizer failure: the ContractHost destructor runs while another exception is
// actively unwinding, with a mixed-scope body abort already latched. It must
// revert and never let the apparent root success publish native state. Store
// failure: an armed storage/journal fault inside the same mixed-abort body must
// leave no published native, storage or event effect.
TEST_CASE(
  "finalizer unwinding and injected store failure during a mixed abort publish nothing",
  "[mixed-native-finalizer-store-failure]"
) {
  const Bytes viewData = selectorCalldata<>("getName");
  const Bytes setData = selectorCalldata<uint256_t>(
    "setNumber", ABI::Encoder::encodeData(uint256_t(99)));

  SECTION("destructor entered while unwinding reverts the latched mixed abort") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeFinalizerUnwind"));
    const Address writer = rawAddress(0xC6, 0x01);
    const Address failing = rawAddress(0xC6, 0x02);
    const Address outer = rawAddress(0x0E, 0x51);
    const Address targetAddress = rawAddress(0x00, 0xa4);
    // The EVM writer is the native creator, so the native write is legitimate.
    SimpleContract* target =
      fixture.addSimple(targetAddress, "initial", uint256_t(7), writer);
    fixture.addEvmContract(writer, callIgnoringFailure(targetAddress, 0xf1, setData));
    fixture.addEvmContract(failing, nativeThenRevert(targetAddress, viewData, true));
    fixture.addEvmContract(outer, callSequenceIgnoringFailure({{writer, 0xf1}, {failing, 0xf1}}));

    bool markerCaught = false;
    try {
      ExecutionContext context = mixedContext(
        fixture.slots, fixture.accounts, fixture.contracts, fixture.evmContracts,
        fixture.sender, Hash{});
      auto host = std::make_unique<ContractHost>(
        fixture.vm.get(), fixture.chain.storage(), Hash{}, context);
      Gas gas(30'000'000);
      const Bytes input;
      try {
        EncodedCallMessage msg(fixture.sender, outer, gas, uint256_t(0), View<Bytes>(input));
        (void)host->execute(msg);
      } catch (const std::exception&) {
        // The latched mixed abort is expected. The marker below forces the host
        // destructor to run while an exception is already unwinding.
      }
      throw std::runtime_error("marker");
    } catch (const std::runtime_error&) {
      markerCaught = true;
    }

    CHECK(markerCaught);
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(fixture.slots.empty());
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }

  SECTION("injected storage fault inside a mixed abort body publishes nothing") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeStoreFailure"));
    const Address writer = rawAddress(0xC6, 0x11);
    const Address failing = rawAddress(0xC6, 0x12);
    const Address outer = rawAddress(0x0E, 0x52);
    const Address targetAddress = rawAddress(0x00, 0xa5);
    SimpleContract* target =
      fixture.addSimple(targetAddress, "initial", uint256_t(7), writer);
    fixture.addEvmContract(writer, callIgnoringFailure(targetAddress, 0xf1, setData));
    fixture.addEvmContract(failing, nativeThenRevert(targetAddress, viewData, true));
    fixture.addEvmContract(outer, callSequenceIgnoringFailure({{writer, 0xf1}, {failing, 0xf1}}));

    ExecutionContext context = mixedContext(
      fixture.slots, fixture.accounts, fixture.contracts, fixture.evmContracts,
      fixture.sender, Hash{});
    context.armStorageFault(ExecutionContext::StorageFaultPoint::JournalPush);

    Outcome result;
    {
      ContractHost host(fixture.vm.get(), fixture.chain.storage(), Hash{}, context);
      Gas gas(30'000'000);
      const Bytes input;
      try {
        EncodedCallMessage msg(fixture.sender, outer, gas, uint256_t(0), View<Bytes>(input));
        (void)host.execute(msg);
        result.succeeded = true;
      } catch (const std::exception& err) {
        result.succeeded = false;
        result.error = err.what() != nullptr ? err.what() : "";
      }
    }

    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }
}

// Control fixture for the native->EVM->native shape. A successful chain commits
// every layer; replacing the last native step with a participating failure must
// abort the whole body even though the outer frame ignores the status flag.
TEST_CASE(
  "native to EVM to native control keeps mixed scopes distinct",
  "[mixed-native-chain-control]"
) {
  const Bytes viewData = selectorCalldata<>("getName");
  const Bytes setData = selectorCalldata<uint256_t>(
    "setNumber", ABI::Encoder::encodeData(uint256_t(99)));

  SECTION("native then EVM then native success commits every layer") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeChainSuccess"));
    const Address writer = rawAddress(0xC7, 0x01);
    const Address inner = rawAddress(0xC7, 0x02);
    const Address outer = rawAddress(0x0E, 0x61);
    const Address targetAddress = rawAddress(0x00, 0xa6);
    SimpleContract* target =
      fixture.addSimple(targetAddress, "initial", uint256_t(7), writer);
    fixture.addEvmContract(writer, callIgnoringFailure(targetAddress, 0xf1, setData));
    fixture.addEvmContract(inner, callIgnoringFailure(targetAddress, 0xfa, viewData));
    fixture.addEvmContract(outer, callSequenceIgnoringFailure({{writer, 0xf1}, {inner, 0xf1}}));

    const Outcome result = fixture.call(outer, {});
    CHECK(result.succeeded);
    CHECK(target->getNumber() == uint256_t(99));
    CHECK_FALSE(fixture.slots.empty());
  }

  SECTION("native then EVM then failing native aborts the whole body") {
    MixedScopeFixture fixture(SDKTestSuite::createTestDumpPath("mixedNativeChainFailure"));
    const Address writer = rawAddress(0xC7, 0x11);
    const Address failing = rawAddress(0xC7, 0x12);
    const Address outer = rawAddress(0x0E, 0x62);
    const Address targetAddress = rawAddress(0x00, 0xa7);
    SimpleContract* target =
      fixture.addSimple(targetAddress, "initial", uint256_t(7), writer);
    fixture.addEvmContract(writer, callIgnoringFailure(targetAddress, 0xf1, setData));
    fixture.addEvmContract(failing, nativeThenRevert(targetAddress, viewData, true));
    fixture.addEvmContract(outer, callSequenceIgnoringFailure({{writer, 0xf1}, {failing, 0xf1}}));

    const Outcome result = fixture.call(outer, {});
    CHECK_FALSE(result.succeeded);
    CHECK(result.error.find("Mixed EVM/native scope failed after native participation")
          != std::string::npos);
    CHECK(target->getNumber() == uint256_t(7));
    CHECK(fixture.slots.empty());
  }
}

// Trace metadata: with RPC_TRACE indexing enabled, the real ContractHost path
// must persist a call trace keyed by the transaction hash for a successful
// mixed native scope, and no trace must exist before the transaction runs.
TEST_CASE(
  "mixed native success persists the transaction call trace",
  "[mixed-native-trace-metadata]"
) {
  const std::string root = SDKTestSuite::createTestDumpPath("mixedNativeTrace");
  const Options options =
    withIndexingMode(SDKTestSuite::getOptionsForTest(root), IndexingMode::RPC_TRACE);
  OfflineChain chain(options, "mixed-native-trace-metadata");
  REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);

  auto vm = std::unique_ptr<evmc_vm, void(*)(evmc_vm*)>(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address sender = rawAddress(0x55, 0x01);
  const Address nativeAddress = rawAddress(0x00, 0xb1);
  const Address outer = rawAddress(0x0E, 0x71);
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  SimpleContract::registerContract();
  {
    auto owned = std::make_unique<SimpleContract>(
      "initial", uint256_t(7), std::make_tuple("initial", uint256_t(7)),
      nativeAddress, sender, uint64_t(1));
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(nativeAddress, std::move(account));
    contracts.emplace(nativeAddress, std::move(owned));
  }
  {
    auto shared = std::make_shared<Bytes>(
      callIgnoringFailure(nativeAddress, 0xfa, selectorCalldata<>("getName")));
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    accounts.emplace(outer, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  const Hash txHash = Utils::sha3(Bytes{0x71});
  CHECK_FALSE(chain.storage().getCallTrace(txHash).has_value());

  ExecutionContext context = mixedContext(slots, accounts, contracts, evmContracts, sender, txHash);
  {
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    Gas gas(30'000'000);
    const Bytes input;
    EncodedCallMessage msg(sender, outer, gas, uint256_t(0), View<Bytes>(input));
    REQUIRE_NOTHROW((void)host.execute(msg));
  }

  const auto trace = chain.storage().getCallTrace(txHash);
  REQUIRE(trace.has_value());
  CHECK(trace->from == sender);
  CHECK(trace->to == outer);
}

// Included-transaction settlement: State::processBlock (the public entry point
// that drives State::processTransaction) must still advance the sender nonce and
// burn the fixed price for every unit of gross gas when the included transaction fails, and
// must persist the matching TxAdditionalData metadata.
TEST_CASE(
  "included transaction preserves sender nonce and fixed burned fee on a failed call",
  "[mixed-native-tx-settlement]"
) {
  const std::string root = SDKTestSuite::createTestDumpPath("mixedNativeTxSettlement");
  const Options options =
    withIndexingMode(SDKTestSuite::getOptionsForTest(root), IndexingMode::RPC_TRACE);
  OfflineChain chain(options, "mixed-native-tx-settlement");
  State& state = chain.state();

  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});

  TestAccount account = TestAccount::newRandomAccount();
  const uint256_t initialBalance = uint256_t(1'000'000'000'000'000ULL);
  state.setBalance(account.address, initialBalance);

  const Bytes initCode{0x60, 0x00, 0x60, 0x00, 0xfd}; // REVERT(0, 0)
  const uint256_t gasLimit = uint256_t(100'000);
  const uint256_t expectedFixedPrice = uint256_t(2'500'000'000ULL);
  const uint256_t maxFeePerGas = uint256_t(3'000'000'000ULL);
  auto tx = std::make_shared<TxBlock>(
    std::nullopt, account.address, initCode, options.getChainID(), uint256_t(0),
    uint256_t(0), uint256_t(1), maxFeePerGas, gasLimit, account.privKey);
  const Hash txHash = tx->hash();
  std::vector<std::shared_ptr<TxBlock>> txs;
  txs.push_back(tx);

  FinalizedBlock block(
    Address(Comet::getCometAddressFromPubKey(validatorPub)),
    Hash(), Hash(), 1'700'000'000'000'001ULL, 10, std::move(txs), Hash(), Hash());
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  state.processBlock(block, succeeded, gasUsed, validatorUpdates);

  REQUIRE(succeeded.size() == 1);
  REQUIRE(gasUsed.size() == 1);
  CHECK_FALSE(succeeded[0]);
  CHECK(gasUsed[0] >= 21'000);
  CHECK(gasUsed[0] <= 100'000);
  CHECK(state.getNativeNonce(account.address) == uint64_t(1));
  CHECK(state.getNativeBalance(account.address)
        == initialBalance - uint256_t(gasUsed[0]) * expectedFixedPrice);

  const auto metadata = chain.storage().getTxAdditionalData(txHash);
  REQUIRE(metadata.has_value());
  CHECK(metadata->hash == txHash);
  CHECK_FALSE(metadata->succeeded);
  CHECK(metadata->gasUsed == gasUsed[0]);
}
