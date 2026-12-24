
#ifndef CONTRACT_HOST_H
#define CONTRACT_HOST_H

// utils/{contractreflectioninterface.h, db.h, safehash.h, (strings.h -> hex.h, evmc/evmc.hpp), utils.h},
#include "contractmanager.h"
#include "../core/storage.h"
#include "calltracer.h"
#include "bytes/join.h"
#include "bytes/cast.h"
#include "gas.h"
#include "concepts.h"
#include "executioncontext.h"
#include "messagedispatcher.h"
#include "packedmessages.h"
#include "calltracer.h"
#include "costs.h"
#include "activation.h"

// TODO: EVMC Static Mode Handling
// TODO: Contract creating other contracts (EVM Factories)
// TODO: Proper gas limit tests.

/**
 * The ContractHost class is the class which holds a single line of execution for a contract. (This also includes nested calls)
 * It MUST be unique for each line of execution, as it holds the used stack, accounts, and storage for the contract.
 * The ContractHost class have the following responsibilities:
 * - Be the EVMC Host implementation for EVM contracts
 * - Hold the stack (ContractStack) of the execution.
 * - Allow both C++ and EVM contracts to be called.
 * - Allow interoperability between C++ and EVM contracts.
 * - Stage the body and apply its checked outcome while the execution owners are alive.
 */

/**
 * GasLimit Rules
 * Any call: 21000
 * C++ Call: 1000
 * EVM Call: 5000
 * Any EVM Contract: 100000
 * Any CPP Contract: 50000
 */

class ContractHost {
  // Post-legacy safe maps journal into the stack of their host.
  friend struct SafeAliasJournal;

  public:
    enum class ExecutionMode { IncludedTransaction, Simulation };
    enum class Outcome { Success, Failure, DiscardSimulation };

  private:
    Storage& storage_;
    mutable ContractStack stack_;
    bool stagedSuccessfully_ = false;
    bool dispatched_ = false;
    bool finalized_ = false;
    ExecutionMode executionMode_;
    ExecutionContext& context_;
    bool* recoveryRequired_;
    ContractGlobals::Scope blockScope_;
    CallTracer<MessageDispatcher> messageHandler_;

  public:
    ContractHost(evmc_vm* vm,
                 Storage& storage,
                 const Hash& randomnessSeed,
                 ExecutionContext& context,
                 ExecutionMode executionMode = ExecutionMode::IncludedTransaction,
                 bool* recoveryRequired = nullptr) :
    storage_(storage),
    // From the first post-legacy height the stack keeps map rollback
    // state for this transaction only (same height source as the native work gas).
    stack_(context.getBlockNumber() > ContractActivation::lastLegacyHeight),
    executionMode_(executionMode),
    context_(context),
    recoveryRequired_(recoveryRequired),
    blockScope_(context.getBlockCoinbase(), context.getBlockHash(),
                uint64_t(context.getBlockNumber()), uint64_t(context.getBlockTimestamp())),
    messageHandler_(MessageDispatcher(context_, stack_, CppContractExecutor(context_, *this), EvmContractExecutor(context_, vm, storage.getIndexingMode()), PrecompiledContractExecutor(RandomGen(randomnessSeed), context_.getBlockNumber())),
      // The trace of a simulation is never stored, so do not collect it.
      executionMode == ExecutionMode::Simulation ? IndexingMode(IndexingMode::DISABLED) : storage.getIndexingMode()) {
      messageHandler_.handler().evmExecutor().setMessageHandler(AnyEncodedMessageHandler::from(messageHandler_)); // TODO: is this really required?
    }

    // Rule of five, no copy/move allowed.
    ContractHost(const ContractHost&) = delete;
    ContractHost(ContractHost&&) = delete;
    ContractHost& operator=(const ContractHost&) = delete;
    ContractHost& operator=(ContractHost&&) = delete;
    ~ContractHost() noexcept;

    void finalize(Outcome outcome, EventsDB::BlockWriter* blockEvents = nullptr);

    decltype(auto) simulate(concepts::Message auto&& msg) {
      executionMode_ = ExecutionMode::Simulation;
      return stage(std::forward<decltype(msg)>(msg));
    }

    // Direct callers may execute a single message through a checked boundary.
    // State stages the message itself so body errors and finalizer errors use
    // different channels and events belong to the block's write transaction.
    decltype(auto) execute(concepts::Message auto&& msg) {
      if (executionMode_ == ExecutionMode::Simulation) return stage(std::forward<decltype(msg)>(msg));
      const auto run = [&]() -> decltype(auto) {
        try {
          return stage(std::forward<decltype(msg)>(msg));
        } catch (const std::bad_alloc&) {
          throw;
        } catch (...) {
          finalize(Outcome::Failure);
          throw;
        }
      };
      using Result = traits::MessageResult<std::remove_reference_t<decltype(msg)>>;
      if constexpr (std::same_as<Result, void>) {
        run();
        finalize(Outcome::Success);
      } else {
        decltype(auto) result = run();
        finalize(Outcome::Success);
        return result;
      }
    }

    decltype(auto) stage(concepts::Message auto&& msg) {
      finalized_ = false;
      stagedSuccessfully_ = false;
      dispatched_ = false;
      try {
        msg.gas().use(CONTRACT_EXECUTION_COST);
        stack_.preparePersistentAliases(context_);
        dispatched_ = true;
        context_.warmAccessList();
        using Result = traits::MessageResult<std::remove_reference_t<decltype(msg)>>;
        if constexpr (std::same_as<Result, void>) {
          dispatchMessage(std::forward<decltype(msg)>(msg));
          rejectLatchedBodyAbort();
          stagedSuccessfully_ = true;
        } else {
          decltype(auto) result = dispatchMessage(std::forward<decltype(msg)>(msg));
          rejectLatchedBodyAbort();
          stagedSuccessfully_ = true;
          return result;
        }
      } catch (const std::exception&) {
        throw;
      } catch (...) {
        // Native non-std exceptions use the ordinary body failure channel.
        messageHandler_.handler().evmExecutor().latchBodyAbort();
        throw VMExecutionError(-32000, "Native contract threw a non-standard exception", Bytes());
      }
    }

    /**
     * Call a contract view function based on the basic requirements of a contract call.
     * @tparam R The return type of the view function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the view function.
     * @param caller Pointer to the contract that made the call.
     * @param targetAddr The address of the contract to call.
     * @param func The view function to call.
     * @param args The arguments to pass to the view function.
     * @return The result of the view function.
     */
    template <typename R, typename C, typename... Args>
    R callContractViewFunction(const BaseContract* caller, const Address& targetAddr, R(C::*func)(const Args&...) const, const Args&... args) {
      PackedStaticCallMessage<decltype(func), const Args&...> msg(
        caller->getContractAddress(),
        targetAddr,
        this->getCurrentGas(),
        *caller,
        func,
        args...);

      return this->dispatchMessage(std::move(msg));
    }

    /**
     * Call a contract non-view function based on the basic requirements of a contract call.
     * @tparam R The return type of the view function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the view function.
     * @param caller Pointer to the contract that made the call.
     * @param targetAddr The address of the contract to call.
     * @param value The value to use in the call.
     * @param func The view function to call.
     * @param args The arguments to pass to the view function.
     * @return The result of the non-view function.
     */
    template <typename R, typename C, typename... Args>
    R callContractFunction(
      BaseContract* caller, const Address& targetAddr,
      const uint256_t& value,
      R(C::*func)(const Args&...), const Args&... args) {

      PackedCallMessage<decltype(func), const Args&...> msg(
        caller->getContractAddress(),
        targetAddr,
        this->getCurrentGas(),
        value,
        *caller,
        func,
        args...);

      return this->dispatchMessage(std::move(msg));
    }

    /**
     * Call a contract non-view function and require the declared bool result
     * to be canonical true.
     *
     * This is the single checked transfer/transferFrom boundary used
     * by the ERC20Wrapper, DEXV2Pair, DEXV2Router02 and OrderBook consumers.
     * Revert, empty and short returndata continue to be rejected by the
     * underlying decode path; this helper only adds rejection of a
     * successfully decoded canonical false before the caller publishes any
     * claims, reserve changes, nominal returns, orders, fills or
     * cancellations.
     *
     * @throw DynamicException if the function returns anything other than true.
     */
    template <typename C, typename... Args>
    bool callContractFunctionChecked(
      BaseContract* caller, const Address& targetAddr,
      const uint256_t& value,
      bool(C::*func)(const Args&...), const Args&... args) {

      const bool result =
        this->callContractFunction(caller, targetAddr, value, func, args...);
      if (!result) {
        throw DynamicException("Contract call returned false");
      }
      return true;
    }

    /**
     * Call the createNewContract function of a contract.
     * Used by DynamicContract to create new contracts.
     * @tparam TContract The contract type.
     * @param caller Pointer to the contract that made the call.
     * @param fullData The caller data.
     * @return The address of the new contract.
     */
    template<typename ContractType, typename... Args>
    Address callCreateContract(BaseContract& caller, Args&&... args) {
      context_.requireMutable();
      const uint256_t value = 0;
      PackedCreateMessage<ContractType, Args...> msg(
        caller.getContractAddress(),
        this->getCurrentGas(),
        value,
        caller,
        std::forward<decltype(args)>(args)...
      );

      return this->dispatchMessage(std::move(msg));
    }

    /**
     * Get a contract by its address.
     * Used by DynamicContract to access view/const functions of other contracts.
     * @tparam T The contract type.
     * @param address The address of the contract.
     * @return A pointer to the contract.
     * @throw DynamicException if contract is not found or not of the requested type.
     */
    template <typename T>
    const T* getContract(View<Address> address) const {
      const T* pointer = dynamic_cast<const T*>(&context_.getContract(address));

      if (pointer == nullptr) {
        throw DynamicException("Wrong contract type");
      }

      return pointer;
    }

    /**
     * Get a contract by its address (non-const).
     * Used by DynamicContract to access view/const functions of other contracts.
     * @tparam T The contract type.
     * @param address The address of the contract.
     * @return A pointer to the contract.
     * @throw DynamicException if contract is not found or not of the requested type.
     */
    template <typename T> T* getContract(const Address& address) {
      T* pointer = dynamic_cast<T*>(&context_.getContract(address));
      if (pointer == nullptr) throw DynamicException("Wrong contract type");
      return pointer;
    }

    /**
     * Emit a contract event.
     * @tparam Args The event's arguments.
     * @tparam Flags The event's indexed flags.
     * @param name The event's name.
     * @param contract The address of the contract that emitted the event.
     * @param args A list of event arguments.
     * @param anonymous Whether the event is anonymous or not.
     */
    template <typename... Args, bool... Flags> void emitEvent(
      const std::string& name,
      const Address& contract,
      const std::tuple<EventParam<Args, Flags>...>& args,
      bool anonymous
    ) {
      context_.requireMutable();
      context_.addEvent(name, contract, args, anonymous);
    }

    ExecutionContext& context() { return context_; }

    const ExecutionContext& context() const { return context_; }

    void registerVariableUse(SafeBase& var) { stack_.registerVariableUse(var); }

    uint256_t getRandomValue();

    /**
     * Charge state-proportional native work
     * on the gas meter of the active native frame. Registered native methods
     * run only under CppContractExecutor, which binds that meter; it is the
     * same Gas object as the signed transaction, the calling EVM frame or the
     * eth_call. Callers gate this on height (BaseContract::chargeNativeWork).
     */
    void useNativeWorkGas(const uint256_t& amount) { this->getCurrentGas().use(amount); }

private:
  void abort() noexcept;

  // A failed EVM scope that involved native execution latches a monotonic
  // transaction-body abort. An enclosing EVM frame may catch the converted
  // EVMC status and keep running, so an apparent root success must be rejected
  // here. Rollback drains enrolled variables before destroying their owners.
  void rejectLatchedBodyAbort() {
    if (messageHandler_.handler().evmExecutor().hasBodyAbort()) {
      throw VMExecutionError(
        -32000,
        "Mixed EVM/native scope failed after native participation",
        Bytes());
    }
  }

  decltype(auto) dispatchMessage(auto&& msg) {
    return messageHandler_.onMessage(std::forward<decltype(msg)>(msg));
  }

  Gas& getCurrentGas() {
    return messageHandler_.handler().cppExecutor().currentGas();
  }

public:
  /**
   * Pay `value` from `caller` to `target` with target-aware dispatch.
   *
   * This is the single native payout boundary. It classifies the recipient
   * without inserting an account:
   *  - EVM contracts receive exactly one empty-calldata value call, so their
   *    receive/fallback code runs and the value is transferred by the
   *    dispatcher immediately before that frame executes.
   *  - Precompile addresses are dispatched the same way (empty-calldata value
   *    call); all callers rely on this one behavior.
   *  - CPP contracts keep ledger-only semantics.
   *  - EOAs and absent addresses receive a plain ledger transfer.
   *
   * The recipient is never credited directly before an EVM dispatch, so the
   * balance increases exactly once and a revert/OOG propagates to the caller.
   * A zero-value payout never materializes an absent account.
   *
   * @param caller The contract that pays.
   * @param target The recipient address.
   * @param value The native value to pay.
   */
  void payTo(BaseContract* caller, const Address& target, const uint256_t& value) {
    if (caller == nullptr) {
      throw DynamicException("Contracts going haywire! trying to pay without a caller!");
    }
    const Address from = caller->getContractAddress();

    const bool evmRecipient =
      messageHandler_.handler().precompiledExecutor().isPrecompiled(target) ||
      (context_.accountExists(target) &&
       context_.getAccount(target).getContractType() == ContractType::EVM);

    if (evmRecipient) {
      EncodedCallMessage msg(
        from,
        target,
        this->getCurrentGas(),
        value,
        View<Bytes>(ExecutionContext::emptyBytes));
      msg.nativePayout = true;
      this->dispatchMessage(std::move(msg));
      return;
    }

    // Nobody can take coins out of the
    // ContractManager. After the last legacy height a payout to it fails, which
    // returns the coins. A plain call with coins already fails at every height.
    if (value != 0 && context_.getBlockNumber() > ContractActivation::lastLegacyHeight &&
        target == ProtocolContractAddresses.at("ContractManager")) {
      throw DynamicException("ContractManager: Value transfer to the ContractManager is not allowed");
    }

    // CPP contracts stay ledger-only. EOAs and absent addresses are a
    // plain ledger transfer; transferBalance is a no-op for zero value, so
    // no absent account is materialized.
    context_.transferBalance(from, target, value);
  }
};

#endif // CONTRACT_HOST_H
