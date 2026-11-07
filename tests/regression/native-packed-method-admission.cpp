/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/encodedmessages.h"
#include "contract/packedmessages.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <tuple>

namespace {

// Blockchain construction provides Storage without start(), so the real
// ContractHost/CppContractExecutor path runs without Comet or ABCI.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

// Encode a registered functor into the exact four-byte selector followed by
// optional ABI arguments, matching how encoded messages reach evmEthCall.
Bytes selectorOf(const Functor& functor, const Bytes& args = {}) {
  Bytes out{
    static_cast<uint8_t>((functor.value >> 24) & 0xFF),
    static_cast<uint8_t>((functor.value >> 16) & 0xFF),
    static_cast<uint8_t>((functor.value >> 8) & 0xFF),
    static_cast<uint8_t>(functor.value & 0xFF)
  };
  out.insert(out.end(), args.begin(), args.end());
  return out;
}

// Native contract whose registered mutability is the only authority for packed
// member admission. Every packed message below is built by the test and driven
// through the public ContractHost entry point, exactly like a real dispatch.
class PackedAdmissionProbe final : public DynamicContract {
 public:
  PackedAdmissionProbe(const Address& address, const Address& creator, uint64_t chainId)
    : DynamicContract("PackedAdmissionProbe", address, creator, chainId),
      executions_(this, 0) {
    // Enroll the durable counter so a reverted frame restores its value; the
    // rollback assertions below would otherwise observe the mutated value.
    executions_.enableRegister();
    registerContractFunctions();
  }

  // Registered View (const): used by the static and nested-view dispatches.
  // A packed value-bearing call cannot be expressed for it, because View
  // registration requires a const member pointer and the packed non-static
  // path carries non-const member pointers; the value-bearing View rule is
  // therefore exercised through the encoded dispatch below.
  uint256_t ping() const { return uint256_t(7); }

  // Registered NonPayable: writes a durable SafeVar so body execution and its
  // rollback are both observable.
  uint256_t addOne() {
    executions_ = executions_ + 1;
    return executions_.get();
  }

  // Registered Payable: the only method admitted to carry value.
  uint256_t payableAddOne() {
    executions_ = executions_ + 1;
    return executions_.get();
  }

  // Registered NonPayable that writes no SafeVar, so a baseline static call can
  // reach the body without tripping the storage mutability guard.
  uint256_t touch() {
    plainTouches_ = plainTouches_ + 1;
    return uint256_t(3);
  }

  // Registered NonPayable (const) used as the nested target of a View frame;
  // the inherited static capability must reject it before its body runs.
  uint256_t constNonPayable() const { return uint256_t(3); }

  // Registered View that dispatches a nested View through the product path.
  uint256_t nestedView() const {
    return this->callContractViewFunction(
      this->getContractAddress(), &PackedAdmissionProbe::ping);
  }

  // Registered View that dispatches a nested static call to a NonPayable
  // method; the inherited static capability must reject it.
  uint256_t nestedNonPayableViewCall() const {
    return this->callContractViewFunction(
      this->getContractAddress(), &PackedAdmissionProbe::constNonPayable);
  }

  // Registered NonPayable that writes durable state and then swallows a nested
  // rejection. The dispatcher's C++ revert latch must still fail the outer call.
  uint256_t parentCatchAndReturn() {
    executions_ = executions_ + 1;
    try {
      this->callContractFunction(
        this->getContractAddress(), &PackedAdmissionProbe::unregistered);
    } catch (const std::exception&) {
      return uint256_t(0);
    }
    return uint256_t(1);
  }

  // Registered Payable variant of the catch-and-return parent. Value is
  // transferred before the body runs, so a swallowed nested rejection must
  // still poison the whole outer frame and roll back the transfer and state.
  uint256_t parentCatchAndReturnPayable() {
    executions_ = executions_ + 1;
    try {
      this->callContractFunction(
        this->getContractAddress(), &PackedAdmissionProbe::unregistered);
    } catch (const std::exception&) {
      return uint256_t(0);
    }
    return uint256_t(1);
  }

  // Registered Payable deposit-shaped path: mirrors the authorized
  // NativeWrapper::deposit packed value entry point without depending on the
  // ERC20 wrapper constructor/state.
  void deposit() {
    executions_ = executions_ + 1;
  }

  // Deliberately never registered with this instance.
  uint256_t unregistered() {
    executions_ = executions_ + 1;
    return uint256_t(99);
  }

  // Registered twice below with conflicting mutability (NonPayable and
  // Payable). The member pointer is therefore ambiguous on this instance and
  // must be rejected before its body runs, even with zero value.
  uint256_t ambiguous() {
    executions_ = executions_ + 1;
    return uint256_t(5);
  }

  uint256_t executions() const { return executions_.get(); }
  uint256_t plainTouches() const { return plainTouches_; }

 private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("ping", &PackedAdmissionProbe::ping, FunctionTypes::View, this),
      std::make_tuple("addOne", &PackedAdmissionProbe::addOne, FunctionTypes::NonPayable, this),
      std::make_tuple("payableAddOne", &PackedAdmissionProbe::payableAddOne, FunctionTypes::Payable, this),
      std::make_tuple("touch", &PackedAdmissionProbe::touch, FunctionTypes::NonPayable, this),
      std::make_tuple("constNonPayable", &PackedAdmissionProbe::constNonPayable, FunctionTypes::NonPayable, this),
      std::make_tuple("nestedView", &PackedAdmissionProbe::nestedView, FunctionTypes::View, this),
      std::make_tuple("nestedNonPayableViewCall", &PackedAdmissionProbe::nestedNonPayableViewCall, FunctionTypes::View, this),
      std::make_tuple("parentCatchAndReturn", &PackedAdmissionProbe::parentCatchAndReturn, FunctionTypes::NonPayable, this),
      std::make_tuple("parentCatchAndReturnPayable", &PackedAdmissionProbe::parentCatchAndReturnPayable, FunctionTypes::Payable, this),
      std::make_tuple("deposit", &PackedAdmissionProbe::deposit, FunctionTypes::Payable, this),
      std::make_tuple("ambiguousNonPayable", &PackedAdmissionProbe::ambiguous, FunctionTypes::NonPayable, this),
      std::make_tuple("ambiguousPayable", &PackedAdmissionProbe::ambiguous, FunctionTypes::Payable, this));
  }

  SafeUint_t<256> executions_;
  uint256_t plainTouches_ = 0;
};

} // namespace

TEST_CASE(
  "Packed native admission binds method, mutability and value to the target instance",
  "[native-packed-method-admission]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("nativePackedMethodAdmission");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain(options, "native-packed-method-admission");

  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address owner = options.getChainOwner();
  const Address sender(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Address target(Hex::toBytes("0x00000000000000000000000000000000000000bb"));

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000), uint64_t(0)));
  {
    auto account = NonNullUniquePtr<Account>(uint256_t(1'000), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(target, std::move(account));
  }
  contracts.emplace(
    target,
    std::make_unique<PackedAdmissionProbe>(
      target, owner, uint64_t(options.getChainID())));
  auto* probe = dynamic_cast<PackedAdmissionProbe*>(contracts.at(target).get());
  REQUIRE(probe != nullptr);

  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();

  ContractHost host(vm.get(), chain.storage(), Hash{}, context);

  const uint256_t senderBefore = context.getAccount(sender).getBalance();
  const uint256_t targetBefore = context.getAccount(target).getBalance();

  SECTION("unregistered packed method is rejected before its body runs") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::unregistered)> msg(
      sender, target, gas, uint256_t(0), *probe, &PackedAdmissionProbe::unregistered);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
    CHECK(context.getAccount(target).getBalance() == targetBefore);
  }

  SECTION("ambiguous registration is rejected before its body runs") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::ambiguous)> msg(
      sender, target, gas, uint256_t(0), *probe, &PackedAdmissionProbe::ambiguous);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
  }

  SECTION("value-bearing NonPayable packed call is rejected and value rolls back") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::addOne)> msg(
      sender, target, gas, uint256_t(5), *probe, &PackedAdmissionProbe::addOne);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
    CHECK(context.getAccount(target).getBalance() == targetBefore);
  }

  SECTION("registered Payable packed call with value succeeds and transfers value") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::payableAddOne)> msg(
      sender, target, gas, uint256_t(5), *probe, &PackedAdmissionProbe::payableAddOne);
    CHECK(host.execute(msg) == uint256_t(1));
    CHECK(probe->executions() == uint256_t(1));
    CHECK(context.getAccount(sender).getBalance() == senderBefore - uint256_t(5));
    CHECK(context.getAccount(target).getBalance() == targetBefore + uint256_t(5));
  }

  SECTION("zero-value NonPayable packed call remains permitted") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::addOne)> msg(
      sender, target, gas, uint256_t(0), *probe, &PackedAdmissionProbe::addOne);
    CHECK(host.execute(msg) == uint256_t(1));
    CHECK(probe->executions() == uint256_t(1));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
  }

  SECTION("zero-value Payable packed call remains permitted") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::payableAddOne)> msg(
      sender, target, gas, uint256_t(0), *probe, &PackedAdmissionProbe::payableAddOne);
    CHECK(host.execute(msg) == uint256_t(1));
    CHECK(probe->executions() == uint256_t(1));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
  }

  SECTION("value-bearing call to an unregistered method is rejected and value rolls back") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::unregistered)> msg(
      sender, target, gas, uint256_t(5), *probe, &PackedAdmissionProbe::unregistered);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
    CHECK(context.getAccount(target).getBalance() == targetBefore);
  }

  SECTION("static frame rejects a NonPayable packed call before its body runs") {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&PackedAdmissionProbe::touch)> msg(
      sender, target, gas, *probe, &PackedAdmissionProbe::touch);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->plainTouches() == uint256_t(0));
  }

  SECTION("static frame permits a View packed call and propagates through nested dispatch") {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&PackedAdmissionProbe::nestedView)> msg(
      sender, target, gas, *probe, &PackedAdmissionProbe::nestedView);
    CHECK(host.execute(msg) == uint256_t(7));
  }

  SECTION("nested static NonPayable call inside a View frame is rejected") {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&PackedAdmissionProbe::nestedNonPayableViewCall)> msg(
      sender, target, gas, *probe, &PackedAdmissionProbe::nestedNonPayableViewCall);
    CHECK_THROWS(host.execute(msg));
  }

  SECTION("parent catch-and-return cannot swallow the nested rejection") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::parentCatchAndReturn)> msg(
      sender, target, gas, uint256_t(0), *probe, &PackedAdmissionProbe::parentCatchAndReturn);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
  }

  // A View is not payable. Positive value must be refused by
  // the target instance's registered mutability even though the method exists
  // and even though a View body would otherwise succeed. Baseline runs the body
  // and transfers the value.
  //
  // The packed non-static path cannot express a View call at all: View
  // registration requires a const member pointer, while the packed non-static
  // dispatch carries non-const member pointers. The encoded dispatch is the
  // product path that reaches a View selector with value, so it carries this
  // rule here; the packed static sections above carry the View/static rule.
  SECTION("encoded value-bearing View call is rejected before its body runs") {
    const Bytes pingData = selectorOf(Utils::makeFunctor("ping()"));
    Gas gas(3'000'000);
    EncodedCallMessage msg(sender, target, gas, uint256_t(5), View<Bytes>(pingData));
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
  }

  // An eth_call-shaped encoded static dispatch admits a View and
  // preserves its ABI return tuple without durable effects.
  SECTION("read-only encoded View dispatch is admitted and preserves its ABI return") {
    const Bytes pingData = selectorOf(Utils::makeFunctor("ping()"));
    Gas gas(3'000'000);
    EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(pingData));
    const Bytes output = host.execute(msg);
    CHECK(std::get<0>(ABI::Decoder::decodeData<uint256_t>(output)) == uint256_t(7));
    CHECK(probe->executions() == uint256_t(0));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
    CHECK(context.getAccount(target).getBalance() == targetBefore);
  }

  // Encoded static (STATICCALL-shaped) dispatch must reject a
  // registered NonPayable selector before its body runs.
  SECTION("encoded static dispatch rejects a NonPayable selector before its body runs") {
    const Bytes touchData = selectorOf(Utils::makeFunctor("touch()"));
    Gas gas(3'000'000);
    EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(touchData));
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->plainTouches() == uint256_t(0));
  }

  // Inherited static capability must cross the encoded outer
  // frame into a nested packed dispatch and reject the NonPayable target.
  // Baseline executes constNonPayable directly and returns success.
  SECTION("encoded static dispatch propagates read-only into a nested packed NonPayable call") {
    const Bytes nestedData = selectorOf(Utils::makeFunctor("nestedNonPayableViewCall()"));
    Gas gas(3'000'000);
    EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(nestedData));
    CHECK_THROWS(host.execute(msg));
  }

  // The same encoded static frame must still admit a nested
  // View dispatch, preserving the temporary read-only View execution.
  SECTION("encoded static dispatch admits a nested packed View call") {
    const Bytes nestedData = selectorOf(Utils::makeFunctor("nestedView()"));
    Gas gas(3'000'000);
    EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(nestedData));
    const Bytes output = host.execute(msg);
    CHECK(std::get<0>(ABI::Decoder::decodeData<uint256_t>(output)) == uint256_t(7));
  }

  // Value is transferred before the body runs. A Payable
  // parent that catches a nested admission rejection must still poison the
  // outer frame; the transfer, SafeVar write and durable counter all roll back.
  SECTION("payable parent that swallows a nested rejection is poisoned and rolls back value") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::parentCatchAndReturnPayable)> msg(
      sender, target, gas, uint256_t(5), *probe, &PackedAdmissionProbe::parentCatchAndReturnPayable);
    CHECK_THROWS(host.execute(msg));
    CHECK(probe->executions() == uint256_t(0));
    CHECK(context.getAccount(sender).getBalance() == senderBefore);
    CHECK(context.getAccount(target).getBalance() == targetBefore);
  }

  // The authorized packed value path (deposit-shaped Payable)
  // still succeeds and transfers value.
  SECTION("payable deposit packed value path succeeds and transfers value") {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&PackedAdmissionProbe::deposit)> msg(
      sender, target, gas, uint256_t(5), *probe, &PackedAdmissionProbe::deposit);
    host.execute(msg);
    CHECK(probe->executions() == uint256_t(1));
    CHECK(context.getAccount(sender).getBalance() == senderBefore - uint256_t(5));
    CHECK(context.getAccount(target).getBalance() == targetBefore + uint256_t(5));
  }

  // The public ABI selector tuple is preserved; the encoded
  // deposit selector reaches the same Payable admission as the packed call.
  SECTION("encoded deposit selector preserves the ABI tuple and admits value") {
    const Bytes depositData = selectorOf(Utils::makeFunctor("deposit()"));
    Gas gas(3'000'000);
    EncodedCallMessage msg(sender, target, gas, uint256_t(5), View<Bytes>(depositData));
    host.execute(msg);
    CHECK(probe->executions() == uint256_t(1));
    CHECK(context.getAccount(sender).getBalance() == senderBefore - uint256_t(5));
    CHECK(context.getAccount(target).getBalance() == targetBefore + uint256_t(5));
  }
}
