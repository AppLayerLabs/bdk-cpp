#ifndef BDK_MESSAGES_MESSAGEDISPATCHER_H
#define BDK_MESSAGES_MESSAGEDISPATCHER_H

#include "common.h"
#include "bytes/hex.h"
#include "utils/utils.h"
#include "concepts.h"
#include "contractstack.h"
#include "executioncontext.h"
#include "contractmanager.h"
#include "evmcontractexecutor.h"
#include "cppcontractexecutor.h"
#include "precompiledcontractexecutor.h"

class MessageDispatcher {
public:
  /**
   * Pairs the ContractStack reference mark of one message frame with that
   * frame's ExecutionContext checkpoint. It is declared after the checkpoint so
   * that, on failure, its destructor restores newly enrolled variables while
   * their owners are still alive. It retains a map's root undo by registry
   * identity; the later root finalizer skips maps whose provisional owners
   * were destroyed by the checkpoint.
   */
  class ContractStackFrame {
  public:
    ContractStackFrame(ContractStack& stack, ContractStack::Size mark) noexcept
      : stack_(stack), mark_(mark) {}

    ContractStackFrame(ContractStack& stack, const ExecutionContext& context, size_t& depth)
      : ContractStackFrame(stack, stack.checkpoint()) {
      if (depth != 0) {
        if (stack.scoped()) {
          // Capture only entries aliased earlier in this
          // transaction; first changes inside the frame are logged by the maps.
          scopedCaptures_ = stack.captureAliasedMaps();
          scopedLogMark_ = stack.frameLogMark();
          stack.openFrame();
          scopedFrame_ = true;
        } else {
          snapshots_ = SafeAliasRegistry::snapshot(context, SafeAliasRegistry::Boundary::Frame);
        }
      }
      depth_ = &depth;
      ++depth;
    }
    ContractStackFrame(const ContractStackFrame&) = delete;
    ContractStackFrame& operator=(const ContractStackFrame&) = delete;
    ~ContractStackFrame() noexcept {
      if (depth_ != nullptr) --*depth_;
      if (!this->committed_) {
        stack_.rollbackFrameFrom(mark_);
        if (scopedFrame_) {
          stack_.rollbackFrameLog(scopedLogMark_);
          stack_.restoreFrameCaptures(scopedCaptures_);
        } else {
          stack_.restorePersistentAliases(snapshots_);
        }
      }
      if (scopedFrame_) stack_.closeFrame(this->committed_);
    }
    void commit() noexcept {
      this->committed_ = true;
      this->stack_.promoteFrom(this->mark_);
    }
  private:
    ContractStack& stack_;
    ContractStack::Size mark_;
    size_t* depth_ = nullptr;
    std::vector<SafeAliasRegistry::Snapshot> snapshots_;
    std::vector<SafeAliasRegistry::Action> scopedCaptures_;
    ContractStack::Size scopedLogMark_ = 0;
    bool scopedFrame_ = false;
    bool committed_ = false;
  };

  MessageDispatcher(ExecutionContext& context, ContractStack& stack, CppContractExecutor cppExecutor, EvmContractExecutor evmExecutor, PrecompiledContractExecutor precompiledExecutor)
    : context_(context), stack_(stack), cppExecutor_(std::move(cppExecutor)), evmExecutor_(std::move(evmExecutor)), precompiledExecutor_(std::move(precompiledExecutor)) {}

  template<concepts::Message M, typename R = traits::MessageResult<M>>
  R onMessage(M&& msg) {
    ExecutionContext::ReadOnlyFrame readOnlyFrame(context_, concepts::StaticCallMessage<M>);
    if constexpr (concepts::CreateMessage<M>) context_.requireMutable();
    if (context_.messageFrameLimitReached()) [[unlikely]] {
      // EVMC callbacks check admission before dispatch. An overflow here is
      // a native dispatch failure and follows the existing body-poison rule.
      cppContractReverted_ = true;
      throw DynamicException("Message call depth exceeded");
    }
    ExecutionContext::MessageFrame messageFrame(context_);
    // EIP-2929: the target of every call is warm for the rest of the caller's
    // frame. The VM already did this for calls made by EVM code; the transaction
    // target and calls made by native code are marked here. Native frames pay
    // their own fixed entry price, never the cold surcharge.
    if constexpr (concepts::CallMessage<M>) context_.warmAccount(messageCodeAddress(msg));
    auto checkpoint = context_.checkpoint();
    ContractStackFrame stackFrame(stack_, context_, frameDepth_);

    if constexpr (std::same_as<R, void>) {
      dispatchMessage(std::forward<M>(msg));
      checkCppContractReverted();
      stackFrame.commit();
      checkpoint.commit();
    } else {
      R result = dispatchMessage(std::forward<M>(msg));
      checkCppContractReverted();
      stackFrame.commit();
      checkpoint.commit();
      return result;
    }
  }

  Address dispatchMessage(concepts::CreateMessage auto&& msg) requires concepts::EncodedMessage<decltype(msg)> {
    return evmExecutor_.execute(std::forward<decltype(msg)>(msg));
  }

  Address dispatchMessage(concepts::CreateMessage auto&& msg) requires concepts::PackedMessage<decltype(msg)> {
    // Constructor, collision and charging failures poison the native root,
    // including when the calling native body catches the child exception.
    return dispatchCppCall(std::forward<decltype(msg)>(msg));
  }

  decltype(auto) dispatchMessage(concepts::CallMessage auto&& msg) {
    if constexpr (!concepts::DelegateCallMessage<decltype(msg)> && !concepts::CallCodeMessage<decltype(msg)>) {
      if constexpr (concepts::EncodedMessage<decltype(msg)> &&
                    !concepts::StaticCallMessage<decltype(msg)>) {
        const Address& managerAddress = ProtocolContractAddresses.at("ContractManager");
        if (msg.to() == managerAddress &&
            context_.getAccount(managerAddress).getContractType() == ContractType::CPP) {
          const auto* manager = dynamic_cast<const ContractManager*>(&context_.getContract(managerAddress));
          if (manager != nullptr && manager->creationDestinationCollides(msg.input(), msg.from(), context_)) {
            // The ordinary native call charges this cost before reaching the
            // factory. Charge it once on the earlier collision path too.
            cppContractReverted_ = true;
            msg.gas().use(CPP_CONTRACT_CREATION_COST);
            throw DynamicException(
              "ContractManager: creation destination collides with existing state");
          }
        }
      }
      // If it is NOT a DELEGATECALL or CALLCODE
      // We need to transfer the funds before executing the message
      transferFunds(msg);
    }

    if constexpr (concepts::EncodedMessage<decltype(msg)>) {
      const auto codeAddress = messageCodeAddress(msg);
      bool nativePayout = false;
      if constexpr (std::same_as<std::remove_cvref_t<decltype(msg)>, EncodedCallMessage>) {
        nativePayout = msg.nativePayout;
      }
      if (!nativePayout && PrecompiledContractExecutor::usesOsaka(context_.getBlockNumber()) &&
          PrecompiledContractExecutor::isOsakaPrecompile(codeAddress)) {
        return PrecompiledContractExecutor::executeOsaka(codeAddress, msg.input(), msg.gas());
      }
    }

    // CALLCODE executes the code found at codeAddress() in the recipient's
    // context, so it selects its precompile from codeAddress(). Every other
    // call kind keeps selecting by the recipient (to()).
    if constexpr (concepts::CallCodeMessage<decltype(msg)>) {
      if (precompiledExecutor_.isPrecompiled(msg.codeAddress())) {
        return precompiledExecutor_.execute(std::forward<decltype(msg)>(msg));
      }
    } else if (precompiledExecutor_.isPrecompiled(msg.to())) {
      return precompiledExecutor_.execute(std::forward<decltype(msg)>(msg));
    }
    auto account = context_.getAccount(messageCodeAddress(msg));

    switch (account.getContractType()) {
      case ContractType::CPP:
        if constexpr (concepts::CallCodeMessage<decltype(msg)>) {
          // A native contract is selected by its packed message type, not by
          // an address, so CALLCODE into one has no representable target.
          // Fail deterministically instead of silently running the recipient.
          throw DynamicException("CALLCODE to native contract is not supported from: " + msg.from().hex(true).get() + " to: " + msg.to().hex(true).get() + " code address: " + msg.codeAddress().hex(true).get());
        } else {
          return dispatchCppCall(std::forward<decltype(msg)>(msg));
        }
        break;

      case ContractType::EVM:
        return dispatchEvmCall(std::forward<decltype(msg)>(msg));
        break;
      default: {} // Do nothing
    }

    if constexpr (concepts::EncodedMessage<decltype(msg)>) {
      // Generic calls to code-less accounts succeed with empty returndata,
      // independently of calldata. Value transfer and precompile/CPP/EVM
      // routing have already run. Packed native calls retain their target
      // checks below; inherited DELEGATECALL value is never transferred.
      return Bytes();
    }

    if constexpr (concepts::DelegateCallMessage<decltype(msg)>) {
      // Delegate calls can never be Packed so we dont need to check for PackedMessage
      throw DynamicException("Attempt to invoke non-contract or inexistent address from: " + msg.to().hex(true).get() + " to: " + msg.from().hex(true).get() + " calldata: " + Hex::fromBytes(msg.input()).forRPC() + " this was a delegated call with code address: " + msg.codeAddress().hex(true).get());
    }
    if constexpr (concepts::HasInputField<decltype(msg)>) {
      throw DynamicException("Attempt to invoke non-contract or inexistent address from: " + msg.to().hex(true).get() + " to: " + msg.from().hex(true).get() + " calldata: " + Hex::fromBytes(msg.input()).forRPC());
    }
    if constexpr (concepts::PackedMessage<decltype(msg)>) {
      // If it is a packed message, we need to decode the packed arguments
      if constexpr (std::is_same_v<decltype(msg.args()), std::tuple<>>) {
        throw DynamicException("Attempt to invoke non-contract or inexistent address from: " + msg.to().hex(true).get() + " to: " + msg.from().hex(true).get() + " apparently no calldata/arguments");
      } else {
        Bytes packedArgs = ABI::Encoder::encodeData(msg.args());
        throw DynamicException("Attempt to invoke non-contract or inexistent address from: " + msg.to().hex(true).get() + " to: " + msg.from().hex(true).get() + " calldata: " + Hex::fromBytes(packedArgs).forRPC());
      }
    }
    throw DynamicException("Attempt to invoke non-contract or inexistent address from: " + msg.to().hex(true).get() + " to: " + msg.from().hex(true).get() + " apparently no calldata/arguments");
  }

  decltype(auto) dispatchCppCall(auto&& msg) {
    try {
      return cppExecutor_.execute(std::forward<decltype(msg)>(msg));
    } catch (...) {
      cppContractReverted_ = true;
      throw;
    }
  }

  decltype(auto) dispatchEvmCall(auto&& msg) {
    return evmExecutor_.execute(std::forward<decltype(msg)>(msg));
  }

  CppContractExecutor& cppExecutor() { return cppExecutor_; }

  EvmContractExecutor& evmExecutor() { return evmExecutor_; }

  PrecompiledContractExecutor& precompiledExecutor() { return precompiledExecutor_; }

private:
  void transferFunds(const concepts::Message auto& msg) {
    const uint256_t value = messageValueOrZero(msg);
    if (value > 0) {
      context_.transferBalance(msg.from(), msg.to(), value);
    }
  }

  void checkCppContractReverted() const {
    if (cppContractReverted_) [[unlikely]] {
      throw DynamicException("Reverted due to C++ call failure");
    }
  }

  ExecutionContext& context_;
  ContractStack& stack_;
  CppContractExecutor cppExecutor_;
  EvmContractExecutor evmExecutor_;
  PrecompiledContractExecutor precompiledExecutor_;
  bool cppContractReverted_ = false;
  size_t frameDepth_ = 0;
};

#endif // BDK_MESSAGES_MESSAGEDISPATCHER_H
