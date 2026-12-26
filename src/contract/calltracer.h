/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef CONTRACT_CALLTRACER_H
#define CONTRACT_CALLTRACER_H

#include "utils/utils.h"
#include "utils/options.h"
#include "contract/concepts.h"
#include "contract/outofgas.h"
#include "contract/trace/call.h"
#include "contract/traits.h"
#include "contract/abi.h"

#include <new>

/**
 * Records the calls of one transaction for debug_trace*.
 * A trace keeps the input and output of every frame, which can be far more than
 * the memory a transaction pays for. When the record passes its limit the tracer
 * drops the data and reports that there is no trace. Execution is not affected.
 */
template<typename MessageHandler>
class CallTracer {
public:
  /// Largest trace of one transaction, in bytes of memory.
  static constexpr size_t maxTraceBytes = size_t{16} * 1024 * 1024;

  CallTracer(MessageHandler handler, IndexingMode indexingMode) 
    : handler_(std::move(handler)), rootCall_(), callStack_(), indexingMode_(indexingMode) {}

  template<concepts::CallMessage Message>
  decltype(auto) onMessage(Message&& msg) {
    using Result = traits::MessageResult<Message>;

    if (!startFrame()) {
      return handler_.onMessage(std::forward<Message>(msg));
    }

    trace::Call& callTrace = callStack_.empty()
      ? *(rootCall_ = std::make_unique<trace::Call>())
      : callStack_.top()->calls.emplace_back();

    Gas& gas = msg.gas();
    
    callTrace.type = trace::getMessageCallType(msg);
    callTrace.status = trace::CallStatus::SUCCEEDED;
    callTrace.from = Address(msg.from());
    callTrace.to = Address(msg.to());
    callTrace.value = FixedBytes<32>(UintConv::uint256ToBytes(messageValueOrZero(msg)));
    callTrace.gas = uint64_t(gas);

    try {
      callTrace.input = messageInputEncoded(msg);
      charge(callTrace.input);
    } catch (const std::bad_alloc&) {
      // Allocation failure while building the diagnostic input is
      // nonrecoverable and must not be swallowed as a benign encoding error.
      throw;
    } catch (const std::exception& ignored) {}

    // The guard owns the single completion path for this frame: it pushes the
    // frame here and, on every return or unwind, records gasUsed and pops
    // exactly this frame. This keeps void-returning calls, nonvoid calls and
    // both std and non-std exception unwinds balanced without duplicating the
    // completion logic in each branch.
    FrameGuard guard(callStack_, callTrace, gas);

    try {
      if constexpr (not std::same_as<void, Result>) {
        Result result = handler_.onMessage(std::forward<Message>(msg));

        // Output encoding is diagnostic only. A recoverable serialization
        // error must not turn an already successful execution into a failure,
        // so it is contained here. std::bad_alloc is nonrecoverable and is
        // rethrown unchanged (classified separately from diagnostic encoding
        // errors) instead of being recorded as a benign empty output.
        try {
          if constexpr (concepts::PackedMessage<Message>) {
            callTrace.output = ABI::Encoder::encodeData<Result>(result);
          } else if (!limitReached_) {
            callTrace.output = result;
          }
          charge(callTrace.output);
        } catch (const std::bad_alloc&) {
          throw;
        } catch (const std::exception& ignored) {}

        return result;
      }

      handler_.onMessage(std::forward<Message>(msg));
    } catch (const OutOfGas& outOfGas) {
      callTrace.status = trace::CallStatus::OUT_OF_GAS;

      throw;
    } catch (const std::exception& error) {
      callTrace.status = trace::CallStatus::EXECUTION_REVERTED;

      if (error.what()) {
        try {
          callTrace.output = ABI::Encoder::encodeError(error.what());
          charge(callTrace.output);
        } catch (const std::exception& ignored) {}
      }

      throw;
    } catch (...) {
      // Non-std exception: still close the frame, then rethrow unchanged so
      // the dispatcher's poison semantics are preserved.
      callTrace.status = trace::CallStatus::EXECUTION_REVERTED;

      throw;
    }
  }

  decltype(auto) onMessage(concepts::CreateMessage auto&& msg) {
    if (!startFrame()) {
      return handler_.onMessage(std::forward<decltype(msg)>(msg));
    }

    trace::Call& callTrace = callStack_.empty()
      ? *(rootCall_ = std::make_unique<trace::Call>())
      : callStack_.top()->calls.emplace_back();

    Gas& gas = msg.gas();

    callTrace.type = trace::getMessageCallType(msg);
    callTrace.status = trace::CallStatus::SUCCEEDED;
    callTrace.from = Address(msg.from());
    // Creation messages have no recipient. Do not invent a destination: the
    // created address is filled in only after the handler succeeds, and the
    // zero sentinel is kept for failed creation.
    callTrace.to = Address{};
    callTrace.value = FixedBytes<32>(UintConv::uint256ToBytes(messageValueOrZero(msg)));
    callTrace.gas = uint64_t(gas);

    try {
      callTrace.input = creationInput(msg);
      charge(callTrace.input);
    } catch (const std::bad_alloc&) {
      // Nonrecoverable allocation failure in diagnostic payload construction.
      throw;
    } catch (const std::exception& ignored) {}

    FrameGuard guard(callStack_, callTrace, gas);

    try {
      Address created = handler_.onMessage(std::forward<decltype(msg)>(msg));
      callTrace.to = created;

      return created;
    } catch (const OutOfGas& outOfGas) {
      callTrace.status = trace::CallStatus::OUT_OF_GAS;

      throw;
    } catch (const std::exception& error) {
      callTrace.status = trace::CallStatus::EXECUTION_REVERTED;

      if (error.what()) {
        try {
          callTrace.output = ABI::Encoder::encodeError(error.what());
          charge(callTrace.output);
        } catch (const std::exception& ignored) {}
      }

      throw;
    } catch (...) {
      callTrace.status = trace::CallStatus::EXECUTION_REVERTED;

      throw;
    }
  }

  const MessageHandler& handler() const { return handler_; }

  MessageHandler& handler() { return handler_; }

  bool hasCallTrace() const { return rootCall_ != nullptr && !limitReached_; }

  const trace::Call& getCallTrace() const { return *rootCall_; }

private:
  /// Whether the next message gets a frame. Once the limit is reached no later
  /// message does, so a nested frame cannot end up under the wrong parent.
  bool startFrame() {
    if (indexingMode_ != IndexingMode::RPC_TRACE) return false;
    if (callStack_.empty()) { // A new root call starts a new record.
      traceBytes_ = 0;
      limitReached_ = false;
    }
    return use(sizeof(trace::Call));
  }

  /// Count recorded data, and free it when the limit is reached.
  void charge(Bytes& data) {
    if (!use(data.size())) Bytes().swap(data);
  }

  bool use(size_t bytes) {
    if (limitReached_ || bytes > maxTraceBytes - traceBytes_) limitReached_ = true;
    else traceBytes_ += bytes;
    return !limitReached_;
  }

  /**
   * Pushes a frame on construction and completes it exactly once on
   * destruction. Completion records the consumed gas and pops the frame, so
   * the same path serves void/nonvoid success and exception unwinds.
   */
  class FrameGuard {
  public:
    FrameGuard(std::stack<trace::Call*>& stack, trace::Call& frame, Gas& gas)
      : stack_(stack), frame_(frame), gas_(gas) {
      stack_.push(&frame_);
    }

    FrameGuard(const FrameGuard&) = delete;
    FrameGuard& operator=(const FrameGuard&) = delete;

    ~FrameGuard() {
      frame_.gasUsed = frame_.gas - uint64_t(gas_);
      stack_.pop();
    }

  private:
    std::stack<trace::Call*>& stack_;
    trace::Call& frame_;
    Gas& gas_;
  };

  /**
   * Diagnostic creation payload. Encoded CREATE/CREATE2 carry their code.
   * Packed native creation has no code bytes (the target is C++ code), so its
   * constructor arguments are recorded as the justified input descriptor.
   */
  template<typename Message>
  static Bytes creationInput(const Message& msg) {
    using M = std::remove_cvref_t<Message>;

    if constexpr (concepts::HasCodeField<M>) {
      return Bytes(msg.code());
    } else if constexpr (concepts::PackedMessage<M>) {
      return std::apply([](const auto&... args) -> Bytes {
        if constexpr (sizeof...(args) == 0) {
          return Bytes{};
        } else {
          return ABI::Encoder::encodeData<std::remove_cvref_t<decltype(args)>...>(args...);
        }
      }, msg.args());
    } else {
      return Bytes{};
    }
  }

  MessageHandler handler_;
  std::unique_ptr<trace::Call> rootCall_;
  std::stack<trace::Call*> callStack_;
  IndexingMode indexingMode_;
  size_t traceBytes_ = 0;     ///< Bytes recorded for the current root call.
  bool limitReached_ = false; ///< Set when the record passed maxTraceBytes.
};

#endif // CONTRACT_CALLTRACER_H
