#ifndef BDK_MESSAGES_EVMCONTRACTEXECUTOR_H
#define BDK_MESSAGES_EVMCONTRACTEXECUTOR_H

#include <evmc/evmc.hpp>
#include <optional>
#include <string_view>
#include "utils/hash.h"
#include "utils/contractreflectioninterface.h"
#include "contract/contractstack.h"
#include "anyencodedmessagehandler.h"
#include "executioncontext.h"
#include "traits.h"
#include "utils/options.h"

// One read-only view of the bytes exposed to EVM code introspection and RPC.
// A native contract keeps its historical synthetic byte representation.
class AccountCodeIdentity {
public:
  AccountCodeIdentity(ExecutionContext::AccountView account, bool exists, const BaseContract* nativeContract)
    : account_(account), exists_(exists), nativeContract_(nativeContract) {}

  size_t size() const;
  Hash hash() const;
  size_t copy(size_t offset, uint8_t* buffer, size_t bufferSize) const;
  Bytes bytes() const;

private:
  Bytes nativeCode() const;

  ExecutionContext::AccountView account_;
  bool exists_;
  const BaseContract* nativeContract_;
  static constexpr std::string_view nativePrefix_ = "PrecompileContract-";
};

class EvmContractExecutor : public evmc::Host {
public:
  // Retain the mode argument for existing callers. ContractHost controls publication.
  EvmContractExecutor(
    AnyEncodedMessageHandler messageHandler, ExecutionContext& context, evmc_vm *vm, IndexingMode)
      : messageHandler_(messageHandler), context_(context), vm_(vm), depth_(0), deepestError_(nullptr) {}

  EvmContractExecutor(ExecutionContext& context, evmc_vm *vm, IndexingMode)
      : context_(context), vm_(vm), depth_(0), deepestError_(nullptr) {}

  void setMessageHandler(AnyEncodedMessageHandler messageHandler) { messageHandler_ = messageHandler; }

  // Native participation is counted per executing EvmContractExecutor, which is
  // unique to one ContractHost (one transaction body). The counter is monotonic
  // and is only advanced after a native call actually returned successfully, so
  // a static-capability rejection that never ran native code stays distinct.
  void noteNativeParticipation() noexcept { ++nativeParticipation_; }

  uint64_t nativeParticipationCount() const noexcept { return nativeParticipation_; }

  void latchBodyAbort() noexcept { bodyAbort_ = true; }

  bool hasBodyAbort() const noexcept { return bodyAbort_; }

  Bytes execute(EncodedCallMessage& msg);

  Bytes execute(EncodedStaticCallMessage& msg);

  Bytes execute(EncodedDelegateCallMessage& msg);

  Bytes execute(EncodedCallCodeMessage& msg);

  template<concepts::PackedMessage M>
    requires concepts::CallMessage<M>
  auto execute(M&& msg) -> traits::MessageResult<M> {
    const Bytes input = messageInputEncoded(msg);
    Bytes output;

    if constexpr (concepts::StaticCallMessage<M>) {
      EncodedStaticCallMessage encodedMessage(msg.from(), msg.to(), msg.gas(), input);
      output = this->execute(encodedMessage);
    } else if constexpr (concepts::DelegateCallMessage<M>) {
      EncodedDelegateCallMessage encodedMessage(msg.from(), msg.to(), msg.gas(), msg.value(), input, msg.codeAddress());
      output = this->execute(encodedMessage);
    } else if constexpr (concepts::CallCodeMessage<M>) {
      EncodedCallCodeMessage encodedMessage(msg.from(), msg.to(), msg.gas(), msg.value(), input, msg.codeAddress());
      output = this->execute(encodedMessage);
    } else {
      EncodedCallMessage encodedMessage(msg.from(), msg.to(), msg.gas(), msg.value(), input);
      output = this->execute(encodedMessage);
    }

    if constexpr (not std::same_as<traits::MessageResult<M>, void>) {
      return std::get<0>(ABI::Decoder::decodeDataAtHeight<traits::MessageResult<M>>(
        output, context_.getBlockNumber()));
    }
  }

  Address execute(EncodedCreateMessage& msg);

  Address execute(EncodedSaltCreateMessage& msg);

  decltype(auto) execute(auto&& msg) {
    return execute(msg);
  }

  bool account_exists(const evmc::address& addr) const noexcept override final;

  evmc::bytes32 get_storage(const evmc::address& addr, const evmc::bytes32& key) const noexcept override final;

  evmc_storage_status set_storage(const evmc::address& addr, const evmc::bytes32& key, const evmc::bytes32& value) noexcept override final;

  evmc::uint256be get_balance(const evmc::address& addr) const noexcept override final;

  uint64_t get_nonce(const evmc::address& addr) const noexcept override final;

  size_t get_code_size(const evmc::address& addr) const noexcept override final;

  evmc::bytes32 get_code_hash(const evmc::address& addr) const noexcept override final;

  size_t copy_code(const evmc::address& addr, size_t code_offset, uint8_t* buffer_data, size_t buffer_size) const noexcept override final;

  bool selfdestruct(const evmc::address& addr, const evmc::address& beneficiary) noexcept override final;

  evmc_tx_context get_tx_context() const noexcept override final;

  evmc::bytes32 get_block_hash(int64_t number) const noexcept override final;

  void emit_log(const evmc::address& addr, const uint8_t* data, size_t data_size, const evmc::bytes32 topics[], size_t topics_count) noexcept override final;

  evmc_access_status access_account(const evmc::address& addr) noexcept override final;

  evmc_access_status access_storage(const evmc::address& addr, const evmc::bytes32& key) noexcept override final;

  evmc::bytes32 get_transient_storage(const evmc::address &addr, const evmc::bytes32 &key) const noexcept override final;

  void set_transient_storage(const evmc::address &addr, const evmc::bytes32 &key, const evmc::bytes32 &value) noexcept override final;

  evmc::Result call(const evmc_message& msg) noexcept override final;

private:
  struct StaticViolationFrame {
    EvmContractExecutor& executor;
    bool violated = false;
    bool* previous;
    explicit StaticViolationFrame(EvmContractExecutor& executor) noexcept
      : executor(executor), previous(executor.staticViolation_) {
      executor.staticViolation_ = &violated;
    }
    StaticViolationFrame(const StaticViolationFrame&) = delete;
    ~StaticViolationFrame() { executor.staticViolation_ = previous; }
  };

  void latchStaticViolation() noexcept {
    if (staticViolation_ != nullptr) *staticViolation_ = true;
  }

  // Every active EVM scope (CALL, STATICCALL, DELEGATECALL, CREATE, CREATE2)
  // snapshots the monotonic native-participation counter. If the scope fails
  // after native code actually ran inside it, the failure is not an ordinary
  // EVM revert that an enclosing frame may catch and ignore: latch a monotonic
  // transaction-body abort before the converted EVMC status is observed.
  // Successful scopes commit the frame and never latch.
  struct MixedScopeFrame {
    EvmContractExecutor& executor;
    uint64_t participation;
    bool committed = false;
    explicit MixedScopeFrame(EvmContractExecutor& executor) noexcept
      : executor(executor), participation(executor.nativeParticipationCount()) {}
    MixedScopeFrame(const MixedScopeFrame&) = delete;
    MixedScopeFrame& operator=(const MixedScopeFrame&) = delete;
    ~MixedScopeFrame() {
      if (!committed && executor.nativeParticipationCount() > participation) {
        executor.latchBodyAbort();
      }
    }
    void commit() noexcept { committed = true; }
  };

  AccountCodeIdentity codeIdentity(const evmc::address& addr) const;
  AnyEncodedMessageHandler messageHandler_;
  ExecutionContext& context_;
  evmc_vm *vm_;
  uint64_t depth_;
  std::unique_ptr<VMExecutionError> deepestError_;
  bool* staticViolation_ = nullptr;
  uint64_t nativeParticipation_ = 0;
  // For a VM-created child, ABI 19 supplies the destination before call()
  // journals the creator's nonce increment. The child consumes this address
  // once. A direct creation derives its own destination.
  std::optional<Address> pendingCreateAddress_;
  mutable bool bodyAbort_ = false;
  bool selfdestructFault_ = false;
  Bytes executeEvmcMessage(evmc_vm* vm, const evmc_host_interface* host, evmc_host_context* context, evmc_message msg, Gas& gas, View<Bytes> code);
  int32_t enterEvmFrameDepth() noexcept;
  void createContractImpl(auto& msg, ExecutionContext& context, View<Address> contractAddress, evmc_vm *vm, evmc::Host& host, int32_t depth);
};

#endif // BDK_MESSAGES_EVMCONTRACTEXECUTOR_H
