/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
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
#include <memory>
#include <map>
#include <mutex>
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

void revert0(Code& code) {
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xfd);
}

template <typename... Args>
Bytes selectorCalldata(const char* signature, const Bytes& args = {}) {
  const auto encoded = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<Args...>(signature).value);
  Bytes input(encoded.begin(), encoded.end());
  input.insert(input.end(), args.begin(), args.end());
  return input;
}

// EVM receive/fallback callback. It only reports success when the payout frame
// carries the requested value, the paying contract as CALLER and the
// transaction origin as ORIGIN, then records that the callback ran in slot 1.
Code checkedReceive(uint8_t expectedValue, const Address& caller, const Address& origin) {
  Code code;
  std::vector<std::pair<std::size_t, std::size_t>> patches;
  std::vector<std::size_t> labels;
  auto requireAndContinue = [&](auto emitCondition) {
    emitCondition();
    code.push_back(0x60); // PUSH1 <success label>
    const std::size_t operand = code.size();
    code.push_back(0x00);
    code.push_back(0x57); // JUMPI
    revert0(code);
    labels.push_back(code.size());
    code.push_back(0x5b); // JUMPDEST
    patches.emplace_back(operand, labels.size() - 1);
  };
  requireAndContinue([&] {
    code.push_back(0x34); // CALLVALUE
    push1(code, expectedValue);
    code.push_back(0x14); // EQ
  });
  requireAndContinue([&] {
    code.push_back(0x33); // CALLER
    push20(code, caller);
    code.push_back(0x14);
  });
  requireAndContinue([&] {
    code.push_back(0x32); // ORIGIN
    push20(code, origin);
    code.push_back(0x14);
  });
  push1(code, 0x2a);
  push1(code, 0x01);
  code.push_back(0x55); // SSTORE slot 1 = 42
  code.push_back(0x00); // STOP
  for (const auto& patch : patches) code[patch.first] = static_cast<uint8_t>(labels[patch.second]);
  return code;
}

// EVM receive/fallback callback that succeeds at most once per transaction. A
// second execution in the same body reverts, so a successful payout proves the
// value call was dispatched exactly once.
Code onceOnlyReceive() {
  Code code;
  push1(code, 0x01);
  code.push_back(0x54); // SLOAD slot 1
  code.push_back(0x60);
  const std::size_t operand = code.size();
  code.push_back(0x00);
  code.push_back(0x57); // JUMPI to revert when already executed
  push1(code, 0x01);
  push1(code, 0x01);
  code.push_back(0x55); // SSTORE slot 1 = 1
  code.push_back(0x00); // STOP
  const std::size_t revertTarget = code.size();
  code.push_back(0x5b); // JUMPDEST
  revert0(code);
  code[operand] = static_cast<uint8_t>(revertTarget);
  return code;
}

Code revertReceive() {
  Code code;
  revert0(code);
  return code;
}

Code logThenRevert() {
  Code code;
  push1(code, 0x00);
  push1(code, 0x00);
  code.push_back(0xa0); // LOG0
  revert0(code);
  return code;
}

Code outOfGasReceive() {
  // JUMPDEST; PUSH1 0; JUMP -> infinite loop.
  return Code{0x5b, 0x60, 0x00, 0x56};
}

// Native payout source. Its only payout entry point is the pre-existing
// DynamicContract::sendTokens call path, so this exact test source compiles
// against both the defective baseline and the fixed implementation.
class PayoutProbe final : public DynamicContract {
 private:
  void registerContractFunctions() override {
    this->registerMemberFunctions(
      std::make_tuple("send", &PayoutProbe::send, FunctionTypes::NonPayable, this),
      std::make_tuple("sendThenFail", &PayoutProbe::sendThenFail, FunctionTypes::NonPayable, this),
      std::make_tuple("sendCatching", &PayoutProbe::sendCatching, FunctionTypes::NonPayable, this));
  }

 public:
  using ConstructorArguments = std::tuple<>;

  PayoutProbe(const Address& address, const Address& creator, const uint64_t& chainId)
    : DynamicContract("PayoutProbe", address, creator, chainId) {
    this->registerContractFunctions();
  }

  void send(const Address& to, const uint256_t& amount) {
    this->sendTokens(to, amount);
  }

  void sendThenFail(const Address& to, const uint256_t& amount) {
    this->sendTokens(to, amount);
    throw DynamicException("late payout parent failure");
  }

  void sendCatching(const Address& to, const uint256_t& amount) {
    try { this->sendTokens(to, amount); }
    catch (...) { /* A failed native descendant still poisons the root. */ }
  }
};

struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

struct Outcome {
  bool succeeded = false;
  Bytes output;
  std::string error;
  bool transientCleared = false;
};

class PayoutFixture {
 public:
  explicit PayoutFixture(const std::string& root)
    : options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, "native-evm-payout-dispatch"),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    sender = rawAddress(0x55, 0x01);
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    SimpleContract::registerContract();
    probeAddress = rawAddress(0x00, 0xd1);
    addCpp(probeAddress, std::make_unique<PayoutProbe>(probeAddress, sender, uint64_t(1)), uint256_t(1'000));
  }

  void addCpp(const Address& address, std::unique_ptr<BaseContract> contract, const uint256_t& balance) {
    auto account = NonNullUniquePtr<Account>(balance, uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    contracts.emplace(address, std::move(contract));
  }

  void addEvm(const Address& address, const Bytes& code) {
    auto shared = std::make_shared<Bytes>(code);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    accounts.emplace(address, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  void addEoa(const Address& address, const uint256_t& balance) {
    accounts.emplace(address, NonNullUniquePtr<Account>(balance, uint64_t(0)));
  }

  SimpleContract* addSimple(const Address& address, const Address& creator) {
    auto owned = std::make_unique<SimpleContract>(
      "initial", uint256_t(7), std::make_tuple("initial", uint256_t(7)),
      address, creator, uint64_t(1));
    SimpleContract* raw = owned.get();
    addCpp(address, std::move(owned), uint256_t(0));
    return raw;
  }

  uint256_t balanceOf(const Address& address) const {
    const auto it = accounts.find(address);
    return it == accounts.end() ? uint256_t(0) : it->second->balance;
  }

  Outcome send(const Address& to, const uint256_t& amount, const char* method = "send") {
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
        const Bytes input = selectorCalldata<Address, uint256_t>(
          method, ABI::Encoder::encodeData(to, amount));
        EncodedCallMessage msg(sender, probeAddress, gas, uint256_t(0), View<Bytes>(input));
        result.output = host.execute(msg);
        result.succeeded = true;
      } catch (const std::exception& err) {
        result.succeeded = false;
        result.error = err.what() != nullptr ? err.what() : "";
      }
    }
    result.transientCleared = context.retrieveTransient(to, Hash{}) == Hash{};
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
  Address probeAddress;
};

} // namespace

// The single tag of this test. Old code (direct ledger transfer)
// fails the EVM sections because the receive/fallback callback never runs and
// no revert/OOG propagates; the fixed target-aware payout dispatches exactly
// one empty-calldata value call and passes every section.
TEST_CASE(
  "native payout dispatches EVM receive as one empty-calldata value call",
  "[regression-native-evm-payout-dispatch]"
) {
  SECTION("EVM receive runs with payer source, requested value and tx origin") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEvmReceive"));
    const Address recipient = rawAddress(0xC1, 0x01);
    fixture.addEvm(recipient, checkedReceive(7, fixture.probeAddress, fixture.sender));
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(recipient, uint256_t(7));
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
    CHECK(fixture.balanceOf(recipient) == uint256_t(7));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore - uint256_t(7));
  }

  SECTION("EVM receive is dispatched exactly once and credits value exactly once") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEvmOnce"));
    const Address recipient = rawAddress(0xC1, 0x02);
    fixture.addEvm(recipient, onceOnlyReceive());
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(recipient, uint256_t(9));
    CHECK(result.succeeded);
    CHECK_FALSE(fixture.slots.empty());
    CHECK(fixture.balanceOf(recipient) == uint256_t(9));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore - uint256_t(9));
  }

  SECTION("EVM revert propagates and restores balances and storage") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEvmRevert"));
    const Address recipient = rawAddress(0xC1, 0x03);
    fixture.addEvm(recipient, revertReceive());
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(recipient, uint256_t(11));
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.slots.empty());
    CHECK(fixture.balanceOf(recipient) == uint256_t(0));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }

  SECTION("EVM out-of-gas propagates and restores balances") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEvmOog"));
    const Address recipient = rawAddress(0xC1, 0x04);
    fixture.addEvm(recipient, outOfGasReceive());
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(recipient, uint256_t(13));
    CHECK_FALSE(result.succeeded);
    CHECK_FALSE(result.error.empty());
    CHECK(fixture.balanceOf(recipient) == uint256_t(0));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore);
  }

  SECTION("EVM logs are rolled back when the payout reverts") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEvmLogs"));
    const Address recipient = rawAddress(0xC1, 0x05);
    fixture.addEvm(recipient, logThenRevert());
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(recipient, uint256_t(17));
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.balanceOf(recipient) == uint256_t(0));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore);
    CHECK(fixture.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }

  SECTION("EOA payout stays a ledger transfer") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutEoa"));
    const Address eoa = rawAddress(0xE0, 0x01);
    fixture.addEoa(eoa, uint256_t(0));
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(eoa, uint256_t(500));
    CHECK(result.succeeded);
    CHECK(fixture.balanceOf(eoa) == uint256_t(500));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore - uint256_t(500));
    CHECK(fixture.slots.empty());
  }

  SECTION("CPP payout stays ledger-only and does not execute native code") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutCpp"));
    const Address cpp = rawAddress(0xC0, 0x01);
    SimpleContract* simple = fixture.addSimple(cpp, fixture.sender);
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(cpp, uint256_t(300));
    CHECK(result.succeeded);
    CHECK(fixture.balanceOf(cpp) == uint256_t(300));
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore - uint256_t(300));
    CHECK(fixture.slots.empty());
    CHECK(simple->getNumber() == uint256_t(7));
  }

  SECTION("zero-value payout does not materialize an absent account") {
    PayoutFixture fixture(SDKTestSuite::createTestDumpPath("payoutZero"));
    const Address absent = rawAddress(0xE0, 0x02);
    REQUIRE(fixture.accounts.count(absent) == 0);
    const uint256_t probeBefore = fixture.balanceOf(fixture.probeAddress);

    const Outcome result = fixture.send(absent, uint256_t(0));
    CHECK(result.succeeded);
    CHECK(fixture.accounts.count(absent) == 0);
    CHECK(fixture.balanceOf(fixture.probeAddress) == probeBefore);
    CHECK(fixture.slots.empty());
  }
}

namespace {
// The receiver records entry before reentering the payer, ignores the nested
// status, records completion, and emits one event. The nested transfer goes to
// a distinct beneficiary: both payments are deliberate in the positive case.
Code reenterPayer(const Address& payer, const Address& beneficiary, const uint256_t& amount) {
  const Bytes input = selectorCalldata<Address, uint256_t>(
    "send", ABI::Encoder::encodeData(beneficiary, amount));
  Code code{0x60,0x01,0x5f,0x55,0x60,0x07,0x5f,0x5d}; // SSTORE(0,1); TSTORE(0,7)
  push1(code, static_cast<uint8_t>(input.size()));
  code.push_back(0x60);
  const size_t dataOffset = code.size();
  code.push_back(0);
  code.push_back(0x5f); code.push_back(0x39); // CODECOPY
  code.push_back(0x5f); code.push_back(0x5f); // return length/offset
  push1(code, static_cast<uint8_t>(input.size()));
  code.push_back(0x5f); code.push_back(0x5f); // input offset/value
  push20(code, payer);
  code.push_back(0x5a); code.push_back(0xf1); code.push_back(0x50); // GAS; CALL; POP
  const Bytes tail{0x60,0x02,0x60,0x01,0x55,0x5f,0x5f,0xa0,0x00};
  code.insert(code.end(), tail.begin(), tail.end());
  REQUIRE(code.size() < 256);
  code[dataOffset] = static_cast<uint8_t>(code.size());
  code.insert(code.end(), input.begin(), input.end());
  return code;
}

struct PayoutImage {
  std::map<Address, Bytes> accounts;
  std::map<StorageKey, Hash> words;
  std::map<Address, const BaseContract*> native;
  std::map<Hash, Bytes> code;
  explicit PayoutImage(const PayoutFixture& env) {
    for (const auto& [address, account] : env.accounts) accounts.emplace(address, account->serialize());
    for (const auto& [key, value] : env.slots) words.emplace(key, value);
    for (const auto& [address, object] : env.contracts) native.emplace(address, object.get());
    for (const auto& [hash, bytes] : env.evmContracts) code.emplace(hash, *bytes);
  }
  void requireEqual(const PayoutFixture& env) const {
    const PayoutImage actual(env);
    CHECK(actual.accounts == accounts);
    CHECK(actual.words == words);
    CHECK(actual.native == native);
    CHECK(actual.code == code);
    CHECK(env.chain.storage().events().getEvents(EventsDB::Filters{}, 100).empty());
  }
};
}

TEST_CASE("Payout callback schedules conserve every account and discard masked native failures",
          "[regression][native-payout-edge]") {
  for (const uint8_t amount : {1, 7, 31}) {
    for (const bool invalid : {false, true}) {
      for (const bool catchInNative : {false, true}) {
        DYNAMIC_SECTION("outer=" << unsigned(amount) << " invalid=" << invalid << " catch=" << catchInNative) {
          PayoutFixture env(SDKTestSuite::createTestDumpPath("payoutReentry"));
          const Address receiver = rawAddress(0xC2, 1), beneficiary = rawAddress(0xE2, 1);
          const uint256_t nested = invalid ? uint256_t(1001) : uint256_t(5);
          env.addEoa(beneficiary, uint256_t(23));
          env.addEvm(receiver, reenterPayer(env.probeAddress, beneficiary, nested));
          const PayoutImage before(env);
          const Outcome result = env.send(receiver, uint256_t(amount), catchInNative ? "sendCatching" : "send");
          CHECK(result.transientCleared);
          if (invalid) {
            REQUIRE_FALSE(result.succeeded);
            REQUIRE_FALSE(result.error.empty());
            before.requireEqual(env);
          } else {
            REQUIRE(result.succeeded);
            CHECK(env.balanceOf(env.probeAddress) == uint256_t(1000 - amount - 5));
            CHECK(env.balanceOf(receiver) == uint256_t(amount));
            CHECK(env.balanceOf(beneficiary) == uint256_t(28));
            CHECK(env.balanceOf(env.sender) == uint256_t(1'000'000));
            uint256_t total = 0;
            for (const auto& [address, account] : env.accounts) total += account->balance;
            CHECK(total == uint256_t(1'001'023));
            CHECK(env.accounts.size() == before.accounts.size());
            for (const auto& [address, row] : before.accounts) {
              const Account previous(row);
              CHECK(env.accounts.at(address)->nonce == previous.nonce);
              CHECK(env.accounts.at(address)->contractType == previous.contractType);
              CHECK(env.accounts.at(address)->codeHash == previous.codeHash);
            }
            REQUIRE(env.slots.size() == 2);
            CHECK(env.slots.at(StorageKey(receiver, Hash{})) == Hash(uint256_t(1)));
            CHECK(env.slots.at(StorageKey(receiver, Hash(uint256_t(1)))) == Hash(uint256_t(2)));
            CHECK(env.chain.storage().events().getEvents(EventsDB::Filters{}, 100).size() == 1);
          }
        }
      }
    }
  }
}

TEST_CASE("Late native parent failure restores a successful reentrant payout and receiver effects",
          "[regression][native-payout-edge]") {
  PayoutFixture env(SDKTestSuite::createTestDumpPath("payoutLateParent"));
  const Address receiver = rawAddress(0xC2, 2), beneficiary = rawAddress(0xE2, 2);
  env.addEoa(beneficiary, uint256_t(23));
  env.addEvm(receiver, reenterPayer(env.probeAddress, beneficiary, uint256_t(5)));
  const PayoutImage before(env);
  const Outcome result = env.send(receiver, uint256_t(7), "sendThenFail");
  REQUIRE_FALSE(result.succeeded);
  CHECK(result.error.find("late payout parent failure") != std::string::npos);
  CHECK(result.transientCleared);
  before.requireEqual(env);
}

TEST_CASE("Failed payout callbacks restore full maps after receiver writes and logs",
          "[regression][native-payout-edge]") {
  for (const bool exhaust : {false, true}) {
    DYNAMIC_SECTION("out of gas=" << exhaust) {
      PayoutFixture env(SDKTestSuite::createTestDumpPath("payoutFailureImage"));
      const Address receiver = rawAddress(0xC2, 3);
      Code runtime{0x60,0x01,0x5f,0x55,0x60,0x07,0x5f,0x5d,0x5f,0x5f,0xa0};
      if (exhaust) {
        const auto loop = uint8_t(runtime.size());
        runtime.insert(runtime.end(), {0x5b,0x60,loop,0x56});
      } else revert0(runtime);
      env.addEvm(receiver, runtime);
      const PayoutImage before(env);
      const Outcome result = env.send(receiver, uint256_t(13));
      REQUIRE_FALSE(result.succeeded);
      CHECK_FALSE(result.error.empty());
      CHECK(result.transientCleared);
      before.requireEqual(env);
    }
  }
}
