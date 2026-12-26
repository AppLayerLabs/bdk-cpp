/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for calls to targets without code.
//
// The defect: MessageDispatcher only returned the empty no-code success when the
// ABI-encoded calldata was empty (isPayment()). A non-empty encoded call to an
// address without executable code threw instead of succeeding with empty
// returndata. Generic DELEGATECALL also succeeds at an empty code address,
// without transferring its inherited value or materializing either account.
//
// The oracles below drive the real ContractHost -> MessageDispatcher ->
// {EVM, precompile, native} path offline. No CometBFT, HTTP or P2P is used.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contract.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/encodedmessages.h"
#include "contract/packedmessages.h"
#include "core/blockchain.h"
#include "core/storage.h"
#include "evmone/evmone.h"

#include "bytes/hex.h"
#include "utils/options.h"
#include "utils/uintconv.h"
#include "utils/utils.h"

#include "../sdktestsuite.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

const uint256_t START_BALANCE = uint256_t(100);
constexpr uint64_t START_NONCE = 3;
constexpr uint64_t HOST_GAS_LIMIT = 1'000'000;
// ContractHost charges the fixed call cost before dispatching. A no-code target
// consumes nothing beyond it, so this is also the child gas-left expectation.
constexpr uint64_t NO_CODE_FIXED_CALL_COST = 21'000;

const Address sender = bytes::hex("0x00dead00665771855a34155f5e7405489df2c3c6");
const Address missingTarget = bytes::hex("0x0000000000000000000000000000000000000e11");
const Address eoaTarget = bytes::hex("0x0000000000000000000000000000000000000e22");
const Address evmEmptyTarget = bytes::hex("0x0000000000000000000000000000000000000e33");
const Address delegateTo = bytes::hex("0x0000000000000000000000000000000000000e44");
const Address codeTarget = bytes::hex("0x0000000000000000000000000000000000000e55");
const Address nativeTarget = bytes::hex("0x0000000000000000000000000000000000000e66");
// 0x04 is the identity precompile: it echoes its input verbatim. Using it as
// the routing oracle keeps the expectation independent of any hardcoded hash
// and proves that precompile dispatch runs ahead of the no-code fallback.
const Address precompileTarget = bytes::hex("0x0000000000000000000000000000000000000004");

struct Outcome {
  bool succeeded = false;
  Bytes output;
  uint64_t gasLeft = 0;
};

// A native contract type used only to build a packed call whose target has no
// native implementation. The argument is the poison: it must never be
// executed because the wrong target is rejected first.
class PoisonNativeMethod final : public DynamicContract {
 public:
  explicit PoisonNativeMethod(const Address& address)
    : DynamicContract("Poison", address, Address{}, 1) {}

  uint256_t poison(const uint256_t&) {
    ++poisonCalls;
    return 0;
  }

  // Observable poison counter: a wrong-target packed call must be rejected
  // before this method is ever invoked.
  static uint64_t poisonCalls;
};

uint64_t PoisonNativeMethod::poisonCalls = 0;

// Keeps an EVM contract that returns a single constant word.
Bytes constantWordCode(Byte value) {
  return Bytes{0x60, value, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
}

// Socket-free core Storage for the ContractHost constructor. Options is built
// with explicit non-negative ports and the Blockchain is constructed but never
// started, so no CometBFT process, RPC socket or P2P listener is created. The
// fixture matrix creates many hosts, so the chain is built once per process.
Storage& offlineStorage() {
  static const std::string root = [] {
    const std::string path =
      Utils::getTestDumpPath() + "/noCodeSemantics";
    std::filesystem::create_directories(path);
    return path;
  }();
  static Options options = SDKTestSuite::getOptionsForTest(
    root, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
  static Blockchain chain(options, "no-code-semantics");
  return chain.storage();
}

class OfflineFixture {
 public:
  explicit OfflineFixture(const Hash& txHash = Hash{})
    : vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    accounts.emplace(sender, NonNullUniquePtr<Account>(START_BALANCE, START_NONCE));
    context_ = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(HOST_GAS_LIMIT).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(txHash)
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).buildPtr();
  }

  void addEoa(const Address& address, const uint256_t& balance = uint256_t(0)) {
    accounts.emplace(address, NonNullUniquePtr<Account>(balance, uint64_t(0)));
  }

  void addEvmAccount(const Address& address, const Bytes& code) {
    auto shared = std::make_shared<Bytes>(code);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    account->contractType = ContractType::EVM;
    accounts.emplace(address, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  void addNativeAccount(const Address& address) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
  }

  Outcome encodedCall(const Address& target, const uint256_t& value, const Bytes& input,
                      bool staticCall = false) {
    Gas gas(HOST_GAS_LIMIT);
    Outcome result;
    {
      ContractHost host(vm.get(), offlineStorage(), Hash{}, *context_);
      try {
        if (staticCall) {
          EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(input));
          result.output = host.execute(msg);
        } else {
          EncodedCallMessage msg(sender, target, gas, value, View<Bytes>(input));
          result.output = host.execute(msg);
        }
        result.succeeded = true;
      } catch (const std::exception&) {
        // ContractHost rolls the frame back before the exception escapes.
      }
    }
    result.gasLeft = uint64_t(gas);
    return result;
  }

  Outcome delegateCall(const Address& to, const Address& codeAddress,
                       const uint256_t& value, const Bytes& input) {
    Gas gas(HOST_GAS_LIMIT);
    Outcome result;
    {
      ContractHost host(vm.get(), offlineStorage(), Hash{}, *context_);
      try {
        EncodedDelegateCallMessage msg(
          sender, to, gas, value, View<Bytes>(input), codeAddress);
        result.output = host.execute(msg);
        result.succeeded = true;
      } catch (const std::exception&) {
        // ContractHost rolls the failed delegate frame back.
      }
    }
    result.gasLeft = uint64_t(gas);
    return result;
  }

  bool packedCallThrows(const Address& target, const uint256_t& value) {
    Gas gas(HOST_GAS_LIMIT);
    PoisonNativeMethod caller(sender);
    ContractHost host(vm.get(), offlineStorage(), Hash{}, *context_);
    PackedCallMessage<decltype(&PoisonNativeMethod::poison), uint256_t> msg(
      sender, target, gas, value, caller, &PoisonNativeMethod::poison, uint256_t(0xD03));
    try {
      host.execute(msg);
      return false;
    } catch (const std::exception&) {
      return true;
    }
  }

  const Account& account(const Address& address) const { return *accounts.at(address); }
  bool has(const Address& address) const { return accounts.count(address) != 0; }
  std::size_t eventCount() const { return context_->getEvents().size(); }

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  std::unique_ptr<ExecutionContext> context_;
};

} // namespace

TEST_CASE(
  "Generic encoded calls to code-less addresses succeed regardless of calldata",
  "[no-code-semantics]"
) {
  enum class TargetKind { Missing, Eoa, EvmEmpty };
  const Bytes emptyInput;
  const Bytes nonEmptyInput{0xa5, 0x01, 0x02};

  for (const TargetKind kind : {TargetKind::Missing, TargetKind::Eoa, TargetKind::EvmEmpty}) {
    for (const bool nonEmpty : {false, true}) {
      for (const bool staticCall : {false, true}) {
        for (const uint64_t value : {uint64_t(0), uint64_t(7)}) {
          if (staticCall && value != 0) continue; // STATICCALL cannot carry value.
          const Address target = kind == TargetKind::Missing ? missingTarget
                               : kind == TargetKind::Eoa     ? eoaTarget
                                                             : evmEmptyTarget;
          OfflineFixture fixture;
          if (kind == TargetKind::Eoa) fixture.addEoa(target);
          if (kind == TargetKind::EvmEmpty) fixture.addEvmAccount(target, Bytes());
          const Bytes& input = nonEmpty ? nonEmptyInput : emptyInput;

          CAPTURE(static_cast<int>(kind), nonEmpty, staticCall, value);
          const Outcome result =
            fixture.encodedCall(target, uint256_t(value), input, staticCall);

          // Input-independent empty success.
          CHECK(result.succeeded);
          CHECK(result.output.empty());
          // The no-code path refunds everything above the fixed call cost.
          CHECK(result.gasLeft == HOST_GAS_LIMIT - NO_CODE_FIXED_CALL_COST);
          // Exactly one transfer for CALL; STATICCALL never moves value.
          CHECK(fixture.account(sender).balance == START_BALANCE - uint256_t(value));
          CHECK(fixture.account(sender).nonce == START_NONCE);
          CHECK(fixture.eventCount() == 0);
          if (value > 0) {
            // A nonzero CALL may create and credit a missing recipient.
            REQUIRE(fixture.has(target));
            CHECK(fixture.account(target).balance == uint256_t(value));
          } else if (kind == TargetKind::Missing) {
            // Zero-value reads must not materialise a missing account, so the
            // account lookup must not be performed on an absent address.
            CHECK_FALSE(fixture.has(target));
          } else {
            CHECK(fixture.account(target).balance == uint256_t(0));
          }
        }
      }
    }
  }
}

TEST_CASE(
  "Encoded delegate calls resolve codeAddress and never move inherited value",
  "[no-code-semantics]"
) {
  const Bytes nonEmptyInput{0xa5, 0x01, 0x02};
  const Bytes emptyInput;

  // Both payload lengths succeed for empty code. The value is inherited
  // execution context, not a transfer to the recipient or code address.
  for (const bool nonEmpty : {false, true}) {
    OfflineFixture fixture;
    CAPTURE(nonEmpty);
    const Outcome result = fixture.delegateCall(
      delegateTo, missingTarget, uint256_t(7), nonEmpty ? nonEmptyInput : emptyInput);
    CHECK(result.succeeded);
    CHECK(result.output.empty());
    CHECK(result.gasLeft == HOST_GAS_LIMIT - NO_CODE_FIXED_CALL_COST);
    // Delegate calls carry no transfer: neither address is created or credited.
    CHECK(fixture.account(sender).balance == START_BALANCE);
    CHECK(fixture.account(sender).nonce == START_NONCE);
    CHECK_FALSE(fixture.has(delegateTo));
    CHECK_FALSE(fixture.has(missingTarget));
    CHECK(fixture.eventCount() == 0);
  }

  // A code-less existing EOA has the same outcome.
  {
    OfflineFixture fixture;
    fixture.addEoa(eoaTarget);
    CHECK(fixture.delegateCall(
      delegateTo, eoaTarget, uint256_t(0), nonEmptyInput).succeeded);
    CHECK_FALSE(fixture.has(delegateTo));
  }

  // The delegate executes the code at codeAddress(), not the code at to().
  // The callee returns the constant word 0x2a, which is only reachable through
  // the EVM code stored at codeAddress().
  {
    OfflineFixture fixture;
    fixture.addEoa(delegateTo);
    fixture.addEvmAccount(codeTarget, constantWordCode(0x2a));
    const Outcome executed = fixture.delegateCall(
      delegateTo, codeTarget, uint256_t(7), emptyInput);
    REQUIRE(executed.succeeded);
    REQUIRE(executed.output.size() == 32);
    CHECK(executed.output.back() == Byte(0x2a));
    // Delegate calls never transfer, even with a nonzero value field.
    CHECK(fixture.account(sender).balance == START_BALANCE);
    CHECK(fixture.account(delegateTo).balance == uint256_t(0));
    CHECK(fixture.has(codeTarget));
  }

  // A native (CPP) code target cannot serve an encoded delegate call.
  {
    OfflineFixture fixture;
    fixture.addEoa(delegateTo);
    fixture.addNativeAccount(nativeTarget);
    CHECK_FALSE(fixture.delegateCall(
      delegateTo, nativeTarget, uint256_t(7), nonEmptyInput).succeeded);
    CHECK(fixture.account(sender).balance == START_BALANCE);
    CHECK(fixture.account(delegateTo).balance == uint256_t(0));
  }
}

TEST_CASE(
  "Precompile and native routing precede the encoded no-code fallback",
  "[no-code-semantics]"
) {
  // A precompile is not an account in this fixture, so only precompile routing
  // (which runs ahead of the no-code fallback) can echo the calldata back.
  {
    OfflineFixture fixture;
    const Bytes input{0xa5, 0x01, 0x02};
    const Outcome result = fixture.encodedCall(precompileTarget, uint256_t(0), input);
    REQUIRE(result.succeeded);
    CHECK(result.output == input);
    CHECK_FALSE(fixture.has(precompileTarget));
  }

  // A CPP-typed account is routed to the native executor and must not fall
  // through to the generic no-code success. No native contract is registered at
  // this address, so native dispatch fails.
  {
    OfflineFixture fixture;
    fixture.addNativeAccount(nativeTarget);
    const Outcome result = fixture.encodedCall(
      nativeTarget, uint256_t(0), Bytes{0xa5, 0x01, 0x02});
    CHECK_FALSE(result.succeeded);
    CHECK(fixture.account(sender).balance == START_BALANCE);
    CHECK(fixture.account(sender).nonce == START_NONCE);
  }

  // A packed native message aimed at a CPP-typed target without a registered
  // native implementation is rejected by native dispatch, and the poison
  // argument is never executed. The nonzero-value transfer performed before
  // dispatch is rolled back with the failed frame.
  {
    OfflineFixture fixture;
    fixture.addNativeAccount(nativeTarget);
    PoisonNativeMethod::poisonCalls = 0;
    CHECK(fixture.packedCallThrows(nativeTarget, uint256_t(7)));
    CHECK(PoisonNativeMethod::poisonCalls == 0);
    CHECK(fixture.account(sender).balance == START_BALANCE);
    CHECK(fixture.has(nativeTarget));
    CHECK(fixture.account(nativeTarget).balance == uint256_t(0));
    CHECK(fixture.eventCount() == 0);
  }
}

TEST_CASE(
  "No-code calls persist a successful empty CALL/STATICCALL trace",
  "[no-code-semantics]"
) {
  enum class TargetKind { Missing, Eoa, EvmEmpty };
  const Bytes emptyInput;
  const Bytes nonEmptyInput{0xa5, 0x01, 0x02};
  Byte counter = 0;

  for (const TargetKind kind : {TargetKind::Missing, TargetKind::Eoa, TargetKind::EvmEmpty}) {
    for (const bool nonEmpty : {false, true}) {
      for (const bool staticCall : {false, true}) {
        for (const uint64_t value : {uint64_t(0), uint64_t(7)}) {
          if (staticCall && value != 0) continue; // STATICCALL cannot carry value.
          const Address target = kind == TargetKind::Missing ? missingTarget
                               : kind == TargetKind::Eoa     ? eoaTarget
                                                             : evmEmptyTarget;
          // Each case uses its own transaction hash so the persisted trace can be
          // read back unambiguously from the shared offline Storage.
          Hash txHash{};
          txHash[31] = Byte(++counter);
          OfflineFixture fixture(txHash);
          if (kind == TargetKind::Eoa) fixture.addEoa(target);
          if (kind == TargetKind::EvmEmpty) fixture.addEvmAccount(target, Bytes());
          const Bytes& input = nonEmpty ? nonEmptyInput : emptyInput;

          CAPTURE(static_cast<int>(kind), nonEmpty, staticCall, value);
          const Outcome result = fixture.encodedCall(
            target, uint256_t(value), input, staticCall);
          REQUIRE(result.succeeded);
          REQUIRE(result.output.empty());

          const std::optional<trace::Call> call = offlineStorage().getCallTrace(txHash);
          REQUIRE(call);
          REQUIRE(call->type == (staticCall ? trace::CallType::STATICCALL
                                            : trace::CallType::CALL));
          REQUIRE(call->status == trace::CallStatus::SUCCEEDED);
          REQUIRE(call->from == sender);
          REQUIRE(call->to == target);
          REQUIRE(call->value == FixedBytes<32>(
            UintConv::uint256ToBytes(uint256_t(staticCall ? 0 : value))));
          // Only the fixed call cost is charged before the no-code dispatch, and
          // the no-code path itself consumes no additional child gas.
          REQUIRE(call->gas == HOST_GAS_LIMIT - NO_CODE_FIXED_CALL_COST);
          REQUIRE(call->gasUsed == 0);
          REQUIRE(call->input == input);
          REQUIRE(call->output.empty());
          REQUIRE(call->calls.empty());
        }
      }
    }
  }
}

namespace {
Bytes nestedNoCode(const Address& target,bool isStatic,bool input,uint8_t value,bool revert) {
  Bytes code;
  if (input) code.insert(code.end(),{0x60,0xa5,0x5f,0x53});
  code.insert(code.end(),{0x5f,0x5f,0x60,uint8_t(input),0x5f});
  if (!isStatic) code.insert(code.end(),{0x60,value});
  code.push_back(0x73);code.insert(code.end(),target.begin(),target.end());
  code.insert(code.end(),{0x5a,uint8_t(isStatic?0xfa:0xf1)});
  if (revert) code.insert(code.end(),{0x50,0x5f,0x5f,0xfd});
  else code.insert(code.end(),{0x5f,0x52,0x60,0x20,0x5f,0xf3});
  return code;
}
}

TEST_CASE("Nested no-code calls preserve exact membership value and enclosing rollback",
          "[regression][no-code-semantics]") {
  for (unsigned kind=0;kind<3;++kind) {
    for (const bool isStatic:{false,true}) {
      for (const bool input:{false,true}) {
        for (const uint8_t value:{uint8_t(0),uint8_t(7)}) {
          if (isStatic && value) continue;
          for (const bool revert:{false,true}) {
            DYNAMIC_SECTION("kind="<<kind<<" static="<<isStatic<<" input="<<input
                            <<" value="<<unsigned(value)<<" revert="<<revert) {
              OfflineFixture fixture;
              if (kind==1) fixture.addEoa(missingTarget);
              if (kind==2) fixture.addEvmAccount(missingTarget,Bytes{});
              fixture.addEvmAccount(codeTarget,nestedNoCode(missingTarget,isStatic,input,value,revert));
              fixture.accounts.at(codeTarget)->balance=100;
              const auto result=fixture.encodedCall(codeTarget,uint256_t(0),Bytes{});
              CHECK(result.succeeded==!revert);
              if (revert) CHECK(result.output.empty());
              else {
                REQUIRE(result.output.size()==32);
                CHECK(result.output==Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(1))));
              }
              CHECK(result.gasLeft<HOST_GAS_LIMIT);CHECK(result.gasLeft>0);
              const bool created=kind==0 && value!=0 && !revert;
              CHECK(fixture.has(missingTarget)==(kind!=0 || created));
              CHECK(fixture.accounts.size()==size_t(2+(kind!=0 || created)));
              CHECK(fixture.account(codeTarget).balance==uint256_t(100-(!revert?value:0)));
              CHECK(fixture.account(codeTarget).nonce==1);
              CHECK(fixture.account(sender).balance==100);
              CHECK(fixture.account(sender).nonce==START_NONCE);
              if (fixture.has(missingTarget)) {
                CHECK(fixture.account(missingTarget).balance==uint256_t(!revert?value:0));
                CHECK(fixture.account(missingTarget).nonce==(kind==2?1:0));
                CHECK(fixture.account(missingTarget).contractType==(kind==2?ContractType::EVM:ContractType::NOT_A_CONTRACT));
              }
              CHECK(fixture.slots.empty());CHECK(fixture.eventCount()==0);
            }
          }
        }
      }
    }
  }
}

TEST_CASE("No-code fallback keeps packed native rejection and failed transfers atomic",
          "[regression][no-code-semantics]") {
  for (const bool present:{false,true}) {
    DYNAMIC_SECTION("present="<<present) {
      OfflineFixture fixture;
      if (present) fixture.addEoa(missingTarget);
      const auto size=fixture.accounts.size();
      PoisonNativeMethod::poisonCalls=0;
      CHECK(fixture.packedCallThrows(missingTarget,uint256_t(7)));
      CHECK(PoisonNativeMethod::poisonCalls==0);
      CHECK(fixture.has(missingTarget)==present);CHECK(fixture.accounts.size()==size);
      CHECK(fixture.account(sender).balance==100);CHECK(fixture.account(sender).nonce==START_NONCE);
      if (present) CHECK(fixture.account(missingTarget).balance==0);
      CHECK(fixture.eventCount()==0);CHECK(fixture.slots.empty());
    }
  }
  OfflineFixture fixture;
  CHECK_FALSE(fixture.encodedCall(missingTarget,uint256_t(101),Bytes{0xa5}).succeeded);
  CHECK_FALSE(fixture.has(missingTarget));CHECK(fixture.accounts.size()==1);
  CHECK(fixture.account(sender).balance==100);CHECK(fixture.account(sender).nonce==START_NONCE);
}
