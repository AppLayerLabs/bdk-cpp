#ifndef BDK_MESSAGES_CPPCONTRACTEXECUTOR_H
#define BDK_MESSAGES_CPPCONTRACTEXECUTOR_H

#include <boost/any/fwd.hpp>

#include "errortext.h"
#include "executioncontext.h"
#include "traits.h"
#include "bytes/cast.h"
#include "utils/evmcconv.h"
#include "utils/contractreflectioninterface.h"
#include "contract/costs.h"

struct ContractHost;

class CppContractExecutor {
public:
  CppContractExecutor(ExecutionContext& context, ContractHost& host)
    : context_(context), host_(host) {}

  template<concepts::Message M>
  auto execute(M&& msg) -> traits::MessageResult<M> {
    if constexpr (concepts::CreateMessage<M>) context_.requireMutable();
    if constexpr (concepts::DelegateCallMessage<M>) {
      throw DynamicException("Delegate call not supported for C++ contracts");
    }    

    auto guard = transactional::checkpoint(currentGas_);
    currentGas_ = &msg.gas();

    if constexpr (concepts::CreateMessage<M>) {
      return createContract(std::forward<M>(msg));
    } else {
      return callContract(std::forward<M>(msg));
    }
  }

  Gas& currentGas() { return *currentGas_; }

private:
  decltype(auto) callContract(concepts::PackedMessage auto&& msg) {
    msg.gas().use(CPP_CONTRACT_CALL_COST);
    auto& contract = getContractAs<traits::MessageContract<decltype(msg)>>(msg.to());

    const Address caller(msg.from());
    const uint256_t value = messageValueOrZero(msg);
    const auto packedMethod = msg.method();

    // Bind the packed member invocation to this exact target instance's own
    // registration authority before any method body (or host-dependent
    // operation) can run. Unregistered, ambiguous, value-incompatible and
    // static/read-only-incompatible methods are rejected here.
    contract.requirePackedCallAdmission(
      packedMethod, value,
      concepts::StaticCallMessage<decltype(msg)> || context_.isReadOnly());

    BaseContract::NativeExecutionFrame frame(contract, &host_, caller, value);

    return std::apply([&] (auto&&... args) {
      if constexpr (concepts::StaticCallMessage<decltype(msg)>) {
        return contract.withHost(&host_, [&]() -> decltype(auto) {
          return std::invoke(packedMethod, contract, std::forward<decltype(args)>(args)...);
        });
      } else {
        return contract.callContractFunction(&host_, packedMethod, std::forward<decltype(args)>(args)...);
      }
    }, std::forward<decltype(msg)>(msg).args());
  }

  decltype(auto) callContract(concepts::EncodedMessage auto&& msg) {
    if (msg.to() == ProtocolContractAddresses.at("ContractManager")) [[unlikely]] {
      msg.gas().use(CPP_CONTRACT_CREATION_COST);
    } else [[likely]] {
      msg.gas().use(CPP_CONTRACT_CALL_COST);
      if (const uint64_t size = msg.input().size(); size > CPP_CONTRACT_CALL_FREE_BYTES &&
          context_.getBlockNumber() > ContractActivation::lastLegacyHeight) {
        msg.gas().use((size - CPP_CONTRACT_CALL_FREE_BYTES + 31) / 32 * CPP_CONTRACT_CALL_WORD_COST);
      }
    }

    const Address caller(msg.from());
    const uint256_t value = messageValueOrZero(msg);

    const evmc_message evmcMsg{
      .kind = EVMC_CALL,
      .flags = context_.isReadOnly() ? EVMC_STATIC : evmc_flags(0),
      .depth = context_.messageFrameDepth(),
      .gas = int64_t(msg.gas()),
      .recipient = bytes::cast<evmc_address>(msg.to()),
      .sender = bytes::cast<evmc_address>(msg.from()),
      .input_data = msg.input().data(),
      .input_size = msg.input().size(),
      .value = EVMCConv::uint256ToEvmcUint256(value),
      .code_address = bytes::cast<evmc_address>(msg.to())
    };

    auto& contract = context_.getContract(msg.to());

    BaseContract::NativeExecutionFrame frame(contract, &host_, caller, value);
    try {
      return contract.evmEthCall(evmcMsg, &host_);
    } catch (VMExecutionError &e) {
      // Just rethrow the error, it will be handled by the caller
      throw;
    } catch (std::exception &e) {
      if (isActivatedOutOfGas(e)) throw;
      std::string errorMessage = std::string("C++ Contract execution failed with reason \"") + ErrorText::reason(e.what(), context_.getBlockNumber()) + "\"" +
        " with from: " + Address(msg.from()).hex(true).get();
      if constexpr(concepts::HasToField<decltype(msg)>) {
        errorMessage += " with to: " + Address(msg.to()).hex(true).get();
      }
      if constexpr(concepts::HasInputField<decltype(msg)>) {
        errorMessage += " and input: " + ErrorText::input(View<Bytes>(msg.input()), true, context_.getBlockNumber());
      }
      throw VMExecutionError({
        -32000,
        errorMessage,
        (e.what() ? ABI::Encoder::encodeError(e.what()) : Bytes())
      });
    }
  }

  Address createContract(concepts::CreateMessage auto&& msg) {
    msg.gas().use(CPP_CONTRACT_CREATION_COST);

    const std::string createSignature = "createNew"
      + Utils::getRealTypeName<traits::MessageContract<decltype(msg)>>()
      + "Contract("
      + ContractReflectionInterface::getConstructorArgumentTypesString<traits::MessageContract<decltype(msg)>>()
      + ")";

    // We only need the first 4 bytes for the function signature
    Bytes fullData = Utils::makeBytes(Utils::sha3(View<Bytes>(bytes::view(createSignature))) | std::views::take(4));

    std::apply(Utils::Overloaded{
      [] () {},
      [&fullData] (const auto&... args) {
        Utils::appendBytes(fullData, ABI::Encoder::encodeData(args...));
      }
    }, msg.args());

    const Address& to = ProtocolContractAddresses.at("ContractManager");
    const int32_t sharedDepth = context_.messageFrameDepth();

    const evmc_message evmcMsg{
      .kind = EVMC_CREATE,
      .flags = 0,
      .depth = sharedDepth == 0 ? 1 : sharedDepth,
      .gas = int64_t(msg.gas()),
      .recipient = bytes::cast<evmc_address>(to),
      .sender = bytes::cast<evmc_address>(msg.from()),
      .input_data = fullData.data(),
      .input_size = fullData.size(),
      .value = EVMCConv::uint256ToEvmcUint256(msg.value()),
      .code_address = bytes::cast<evmc_address>(to)
    };

    auto& contract = context_.getContract(to);

    const Address caller(msg.from());
    const uint256_t value = 0;

    BaseContract::NativeExecutionFrame frame(contract, &host_, caller, value);

    auto account = context_.getAccount(msg.from());
    const Address contractAddress = generateContractAddress(account.getNonce(), msg.from());

    try {
      auto returnBytes = contract.evmEthCall(evmcMsg, &host_);
    } catch (VMExecutionError &e) {
      // Just rethrow the error, it will be handled by the caller
      throw;
    } catch (std::exception &e) {
      if (isActivatedOutOfGas(e)) throw;
      std::string errorMessage = std::string("C++ Contract execution failed with reason \"") + ErrorText::reason(e.what(), context_.getBlockNumber()) + "\"" +
        " with from: " + Address(msg.from()).hex(true).get();
      if constexpr(concepts::HasToField<decltype(msg)>) {
        errorMessage += " with to: " + Address(msg.to()).hex(true).get();
      }
      if constexpr(concepts::HasInputField<decltype(msg)>) {
        errorMessage += " and input: " + ErrorText::input(View<Bytes>(msg.input()), false, context_.getBlockNumber());
      }
      throw VMExecutionError({
        -32000,
        errorMessage,
        (e.what() ? ABI::Encoder::encodeError(e.what()) : Bytes())
      });
    }
    // ContractManager owns the internal creator nonce for both adapters.
    return contractAddress;
  }

  // From the first height after activation native code that runs out of gas is
  // reported as out of gas, exactly like EVM code.
  // Earlier heights keep the wrapped execution error.
  bool isActivatedOutOfGas(const std::exception& e) const noexcept {
    return context_.getBlockNumber() > ContractActivation::lastLegacyHeight &&
           dynamic_cast<const OutOfGas*>(&e) != nullptr;
  }

  template<typename C> C& getContractAs(View<Address> address) {
    C* ptr = dynamic_cast<C*>(&context_.getContract(address));
    if (ptr == nullptr) throw DynamicException("Wrong contract type"); // TODO: add more info
    return *ptr;
  }

  ExecutionContext& context_;
  ContractHost& host_;
  Gas *currentGas_ = nullptr;
};

#endif // BDK_MESSAGES_CPPCONTRACTEXECUTOR_H
