#ifndef BDK_CONTRACT_PRECOMPILEDCONTRACTEXECUTOR_H
#define BDK_CONTRACT_PRECOMPILEDCONTRACTEXECUTOR_H

#include "utils/randomgen.h"
#include "traits.h"
#include "contract/encodedmessages.h"
#include "contract/abi.h"
#include "contract/activation.h"
#include "contract/costs.h"

struct PrecompileFailure final : std::exception {
  const char* what() const noexcept override { return "EVM precompile execution failed"; }
};

class PrecompiledContractExecutor {
public:
  PrecompiledContractExecutor(RandomGen randomGen,
                              int64_t height = ContractActivation::lastLegacyHeight + 1)
    : randomGen_(std::move(randomGen)), height_(height) {}

  Bytes execute(EncodedStaticCallMessage& msg);

  Bytes execute(EncodedCallCodeMessage& msg);

  template<concepts::CallMessage Message, typename Result = traits::MessageResult<Message>>
  Result execute(Message&& msg) {
    if constexpr (concepts::DelegateCallMessage<decltype(msg)>) {
      throw DynamicException("Delegate calls not allowed for precompiled contracts");
    }

    msg.gas().use(CPP_CONTRACT_CALL_COST);

    const Bytes input = messageInputEncoded(msg);
    EncodedStaticCallMessage encodedMessage(msg.from(), msg.to(), msg.gas(), input);

    if constexpr (concepts::PackedMessage<Message>) {
      if constexpr (std::same_as<Result, void>) {
        this->execute(encodedMessage);
      } else {
        return std::get<0>(ABI::Decoder::decodeDataAtHeight<Result>(
          this->execute(encodedMessage), height_));
      }
    } else {
      return this->execute(encodedMessage);
    }
  }

  RandomGen& randomGenerator() { return randomGen_; }

  static bool isPrecompiled(View<Address> address);

  static constexpr bool usesOsaka(int64_t height) noexcept {
    return height > ContractActivation::lastLegacyHeight;
  }
  static bool isOsakaPrecompile(View<Address> address);
  static Bytes executeOsaka(View<Address> address, View<Bytes> input, Gas& gas);

private:
  RandomGen randomGen_;
  int64_t height_;
};

#endif // BDK_CONTRACT_PRECOMPILEDCONTRACTEXECUTOR_H
