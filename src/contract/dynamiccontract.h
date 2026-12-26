/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef DYNAMICCONTRACT_H
#define DYNAMICCONTRACT_H

#include "../utils/evmcconv.h" // getFunctor, getFunctionArgs

#include "contracthost.h" // contractmanager.h -> contract.h, ...utils/utils.h,safehash.h
#include "variables/safebase.h" // SafeBase::getActiveHost (defined at the end of this header)
#include <boost/unordered/unordered_flat_set.hpp>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>


/// Template for a smart contract. All contracts must inherit this class.
class DynamicContract : public BaseContract {
  private:
    /**
     * Boolean that accompany a PointerNullifier to identify if it has been registered already
     */
    mutable bool nullifiable_ = true;

   /**
    * Set of non-payable functions that can be called by the contract.
    * The key is the function signature (first 4 hex bytes of keccak).
    */
    boost::unordered_flat_set<
      Functor, SafeHash
    > nonpayableFunctions_;

   /**
    * Set of payable functions that can be called by the contract.
    * The key is the function signature (first 4 hex bytes of keccak).
    */
    boost::unordered_flat_set<
      Functor, SafeHash
    > payableFunctions_;

   /**
    * Set of view functions that can be called by the contract.
    * The key is the function signature (first 4 hex bytes of keccak).
    */
    boost::unordered_flat_set<
      Functor, SafeHash
    > viewFunctions_;

    /**
     * Per-instance admission record for packed native member invocations.
     *
     * The key is the type-erased representation of the member function pointer
     * that was actually registered by this exact contract instance. It is only
     * a lookup key into this instance's own registration authority, never an
     * authority token on its own. A member function registered twice with
     * conflicting mutability becomes ambiguous (std::nullopt) and is rejected.
     */
    std::map<
      std::array<unsigned char, 64>, std::optional<FunctionTypes>
    > packedMethodAdmissions_;

    /**
     * Map for all the functions, regardless of mutability
     * The reason for having all these functions in a single mapping is because
     * EVM expects a contract call to actually return the ABI serialized data
     * So this map is exactly for that, it is a second representation of all the functions
     * stored in the previous 3 maps but with the ABI serialized data as the return value
     * We still check if we are calling a payable if the evmc_message has value.
     */
    boost::unordered_flat_map<
      Functor, std::function<Bytes(const evmc_message& callInfo)>, SafeHash
    > evmFunctions_;

    /**
     *  Vector containing all the supported ERC-165 interfaces
     *  See more: https://eips.ethereum.org/EIPS/eip-165
     *  ERC-165 Hashes are directly generated while registering contract functiosn
     *  by calling DynamicContract::registerMemberFunctions().
     *  Where all the functors of the functions inside the arguments of registerMemberFunctions
     *  Are XOR'ed together to generate a single hash compatible with ERC-165.
     *  0x01ffc9a7 is the ERC-165 interface ID for ERC-165 itself.
     *  0x01ffc9a7 == 33540519
     */
    std::vector<Functor> supportedInterfaces_ = { Functor(33540519) };

    /**
     * Register a callable function (a function that is called by a transaction),
     * adding it to the callable functions map.
     * @param functor Solidity function signature (first 4 hex bytes of keccak).
     * @param f Function to be called.
     * @param type The type of the function (payable, non-payable or view).
     */
    void registerFunction(
      const Functor& functor, const std::function<Bytes(const evmc_message& tx)>& f, const FunctionTypes& type
    ) {
      if (type != FunctionTypes::NonPayable && type != FunctionTypes::Payable && type != FunctionTypes::View) {
        throw DynamicException("Invalid function type for registerFunction.");
      }
      this->evmFunctions_[functor] = f;
      this->nonpayableFunctions_.erase(functor);
      this->payableFunctions_.erase(functor);
      this->viewFunctions_.erase(functor);
      if (type == FunctionTypes::NonPayable) {
        this->nonpayableFunctions_.insert(functor);
      } else if (type == FunctionTypes::Payable) {
        this->payableFunctions_.insert(functor);
      } else {
        this->viewFunctions_.insert(functor);
      }
    }

    /**
     * Build a type-erased lookup key for a member function pointer.
     * @param memFunc The member function pointer registered by this instance.
     * @return The zero-padded object representation of the pointer.
     */
    template <typename M>
    static std::array<unsigned char, 64> makePackedMethodKey(M memFunc) {
      static_assert(std::is_member_function_pointer_v<M>,
        "Packed call admission requires a member function pointer");
      static_assert(sizeof(M) <= 64,
        "Unsupported packed member function pointer representation");
      std::array<unsigned char, 64> key{};
      std::memcpy(key.data(), &memFunc, sizeof(M));
      return key;
    }

    /**
     * Record the registered mutability of a member function on this instance.
     * A repeated registration with a conflicting mutability is ambiguous.
     * @param memFunc The member function pointer registered by this instance.
     * @param methodMutability The mutability declared at registration.
     */
    template <typename M>
    void recordPackedMethodAdmission(M memFunc, const FunctionTypes& methodMutability) {
      const auto key = makePackedMethodKey(memFunc);
      auto [it, inserted] = this->packedMethodAdmissions_.emplace(key, methodMutability);
      if (!inserted && it->second.has_value() && *it->second != methodMutability) {
        it->second = std::nullopt;
      }
    }

    /**
     * Register a variable that was used by the contract.
     * @param variable Reference to the variable.
     */
    inline void registerVariableUse(SafeBase& variable) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to register variable use without a host_!");
      }
      host_->context().requireMutable();
      host_->registerVariableUse(variable);
    }

  public:
    void requireMutableVariableUse() const {
      requireMutableBoundContext();
      if (host_ != nullptr) host_->context().requireMutable();
    }

    /**
     * Get the execution host currently bound to this contract.
     * Used by safe variables to verify that a cross-variable operation stays
     * within a single active execution host.
     * @return Pointer to the active ContractHost, or nullptr when unbound.
     */
    ContractHost* getHost() const { return this->host_; }

    template<typename F> decltype(auto) withHost(ContractHost* host, F&& call) const {
      // Only own the binding when this frame introduces it. An enclosing native
      // execution frame may already have bound this exact contract; arming the
      // nullifier in that case would null the parent host on unwind.
      if (this->host_ != nullptr) {
        return std::forward<F>(call)();
      }
      PointerNullifier nullifier(this->host_, this->nullifiable_);
      this->host_ = host;
      return std::forward<F>(call)();
    }

  private:

    /**
     * Template for registering a const member function with no arguments.
     * @param funcSignature Solidity function signature.
     * @param memFunc Pointer to the member function.
     * @param methodMutability The mutability of the function.
     * @param instance Pointer to the instance of the class.
     */
    template <typename R, typename T> Functor registerMemberFunction(
      const std::string& funcSignature, R(T::*memFunc)() const, const FunctionTypes& methodMutability, T* instance
    ) {
      std::string functStr = funcSignature + "()";
      Functor functor = Utils::makeFunctor(functStr);
      auto registerFunction = [this, instance, memFunc]([[maybe_unused]] const evmc_message& callInfo) -> Bytes {
        if constexpr (std::is_same_v<R, void>) {
          // If the function's return type is void, return an empty Bytes object
          (instance->*memFunc)(); // Call the member function without capturing its return
          return Bytes();         // Return an empty Bytes object
        } else {
          // If the function's return type is not void, encode and return its result
          return ABI::Encoder::encodeData<R>((instance->*memFunc)());
        }
      };
      this->registerFunction(functor, registerFunction, methodMutability);
      this->recordPackedMethodAdmission(memFunc, methodMutability);
      return functor;
    }

    /**
     * Template for registering a non-const member function with no arguments.
     * @param funcSignature Solidity function signature.
     * @param memFunc Pointer to the member function.
     * @param methodMutability The mutability of the function.
     * @param instance Pointer to the instance of the class.
     */
    template <typename R, typename T> Functor registerMemberFunction(
      const std::string& funcSignature, R(T::*memFunc)(), const FunctionTypes& methodMutability, T* instance
    ) {
      std::string functStr = funcSignature + "()";
      Functor functor = Utils::makeFunctor(functStr);
      auto registerFunction = [this, instance, memFunc]([[maybe_unused]] const evmc_message& callInfo) -> Bytes {
        if constexpr (std::is_same_v<R, void>) {
          // If the function's return type is void, return an empty Bytes object
          (instance->*memFunc)(); // Call the member function without capturing its return
          return Bytes();         // Return an empty Bytes object
        } else {
          // If the function's return type is not void, encode and return its result
          return ABI::Encoder::encodeData<R>((instance->*memFunc)());
        }
      };
      if (methodMutability == FunctionTypes::View) {
        throw DynamicException("View must be const because it does not modify the state.");
      }
      this->registerFunction(functor, registerFunction, methodMutability);
      this->recordPackedMethodAdmission(memFunc, methodMutability);
      return functor;
    }

    /**
     * Template for registering a non-const member function with arguments.
     * @param funcSignature Solidity function signature.
     * @param memFunc Pointer to the member function.
     * @param methodMutability The mutability of the function.
     * @param instance Pointer to the instance of the class.
     */
    template <typename R, typename... Args, typename T> Functor registerMemberFunction(
      const std::string& funcSignature, R(T::*memFunc)(Args...), const FunctionTypes& methodMutability, T* instance
    ) {
      Functor functor = ABI::FunctorEncoder::encode<Args...>(funcSignature);
      auto registrationFunc = [this, instance, memFunc](const evmc_message &callInfo) -> Bytes {
        using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
        DecayedArgsTuple decodedData = ABI::Decoder::decodeDataAtHeight<std::decay_t<Args>...>(
          EVMCConv::getFunctionArgs(callInfo), this->host_->context().getBlockNumber());
        if constexpr (std::is_same_v<R, void>) {
          std::apply([instance, memFunc](auto&&... args) {
              (instance->*memFunc)(std::forward<decltype(args)>(args)...);
          }, decodedData);
          return Bytes();
        } else {
          return std::apply([instance, memFunc](auto&&... args) -> Bytes {
              return ABI::Encoder::encodeData((instance->*memFunc)(std::forward<decltype(args)>(args)...));
          }, decodedData);
        }
      };
      if (methodMutability == FunctionTypes::View) {
        throw DynamicException("View must be const because it does not modify the state.");
      }
      this->registerFunction(functor, registrationFunc, methodMutability);
      this->recordPackedMethodAdmission(memFunc, methodMutability);
      return functor;
    }

    /**
     * Template for registering a const member function with arguments.
     * @param funcSignature Solidity function signature.
     * @param memFunc Pointer to the member function.
     * @param methodMutability The mutability of the function.
     * @param instance Pointer to the instance of the class.
     */
    template <typename R, typename... Args, typename T> Functor registerMemberFunction(
      const std::string& funcSignature, R(T::*memFunc)(Args...) const, const FunctionTypes& methodMutability, T* instance
    ) {
      Functor functor = ABI::FunctorEncoder::encode<Args...>(funcSignature);
      auto registrationFunc =  [this, instance, memFunc](const evmc_message &callInfo) -> Bytes {
        using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
        DecayedArgsTuple decodedData = ABI::Decoder::decodeDataAtHeight<std::decay_t<Args>...>(
          EVMCConv::getFunctionArgs(callInfo), this->host_->context().getBlockNumber());
        if constexpr (std::is_same_v<R, void>) {
          // If the function's return type is void, call the member function and return an empty Bytes object
          std::apply([instance, memFunc](Args... args) {
            (instance->*memFunc)(std::forward<decltype(args)>(args)...);
          }, decodedData);
          return Bytes(); // Return an empty Bytes object
        } else {
          // If the function's return type is not void, call the member function and return its encoded result
          return std::apply([instance, memFunc](Args... args) -> Bytes {
            if constexpr (std::is_same_v<R, void>) {
              // If the function's return type is void, call the member function and return an empty Bytes object
              (instance->*memFunc)(std::forward<decltype(args)>(args)...);
              return Bytes(); // Return an empty Bytes object
            } else {
              // If the function's return type is not void, call the member function and return its encoded result
              return ABI::Encoder::encodeData((instance->*memFunc)(std::forward<decltype(args)>(args)...));
            }
          }, decodedData);
        }
      };
      this->registerFunction(functor, registrationFunc, methodMutability);
      this->recordPackedMethodAdmission(memFunc, methodMutability);
      return functor;
    }

  protected:
    /**
     * Template for registering all functions of a class.
     * @param methods The methods to register.
     */
    template<typename ...Methods>
    void registerMemberFunctions(Methods&& ... methods) {
      Functor xorFunctor;
      // ERC-165 requires that all functions are XOR'ed together to create a single hash
      ((
        xorFunctor ^= this->registerMemberFunction(std::get<0>(methods), std::get<1>(methods), std::get<2>(methods), std::get<3>(methods))
      ), ...);
      this->supportedInterfaces_.push_back(xorFunctor);
    }

    /**
     * Template function for calling the register functions.
     * Should be called by the derived class.
     * @throw DynamicException if the derived class does not override this.
     */
    virtual void registerContractFunctions() {
      throw DynamicException("Derived Class from Contract does not override registerContractFunctions()");
    }

    /**
     * Forcely register a given Functor as a supported interface.
     * @param functor The functor to register.
     */
    void registerInterface(const Functor& functor) {
      this->supportedInterfaces_.push_back(functor);
    }

    /**
     * receive() is a special function when there is ether + no function signature
     * it MUST be overriden by the derived class.
     * @param callInfo The evmc_message containing the call information.
     */
    virtual void receive(const evmc_message& callInfo) {
      // Receive does not exists, so we call fallback...
      this->fallback(callInfo);
    }

    /**
     * fallback() is a special function when there is no function signature.
     * it may return or not return anything, thus Bytes (can return empty Bytes)
     */
    virtual Bytes fallback(const evmc_message& callInfo) {
      Functor funcName = EVMCConv::getFunctor(callInfo);
      throw DynamicException("Function not found for evmEthCall: " + funcName.hex().get() + " and fallback OR receive is not implemented for this contract");
    }

  public:
    /**
     * Constructor for creating the contract from scratch.
     * @param contractName The name of the contract.
     * @param address The address where the contract will be deployed.
     * @param creator The address of the creator of the contract.
     * @param chainId The chain where the contract wil be deployed.
     */
    DynamicContract(const std::string& contractName,
      const Address& address, const Address& creator, const uint64_t& chainId
    ) : BaseContract(contractName, address, creator, chainId) {
      // We need to create the ERC-165 function and register it accordingly
      this->registerMemberFunction("supportsInterface", &DynamicContract::supportsInterface, FunctionTypes::View, this);
    }

    /**
     * Constructor for loading the contract from the database.
     * @param address The address where the contract will be deployed.
     * @param db Reference to the database object.
     */
    DynamicContract(const Address& address, const DB& db) : BaseContract(address, db) {
      this->registerMemberFunction("supportsInterface", &DynamicContract::supportsInterface, FunctionTypes::View, this);
    };

    Bytes evmEthCall(const evmc_message& callInfo, ContractHost* host) final {
      // TODO: properly review the evmc_message to call the appropriate functions (fallback, receive, payable, nonpayable and finally view)
      // Bind only when this entry point owns the host. An enclosing native
      // execution frame may already have bound the same host for the parent
      // frame, and nulling it on unwind would corrupt that parent.
      std::unique_ptr<PointerNullifier<ContractHost>> hostNullifier;
      if (this->host_ == nullptr) {
        this->host_ = host;
        hostNullifier = std::make_unique<PointerNullifier<ContractHost>>(
          this->host_, this->nullifiable_);
      }
      Functor funcName = EVMCConv::getFunctor(callInfo);
      // Check if functor exists
      auto funcIt = this->evmFunctions_.find(funcName);
      if (funcIt == this->evmFunctions_.end()) {
        if ((callInfo.flags & EVMC_STATIC) != 0 || host_->context().isReadOnly()) {
          throw DynamicException("Function not found for evmEthCall, cannot call fallback or receive in static context");
        }
        if (callInfo.input_size == 0) {
          this->receive(callInfo);
          // DynamicContract::receive will call this->fallback if derived class does not override it
          return Bytes(); // the function is not found and the functor is zero, we call fallback
        }
        return this->fallback(callInfo); // DynamicContract::fallback will throw an exception if not overridden
      }
      // Now we filter view, payable and non-payable functions
      if ((callInfo.flags & EVMC_STATIC) != 0 || host_->context().isReadOnly()) {
        if (!this->viewFunctions_.contains(funcName)) {
          throw DynamicException("Function not found for evmEthCall, cannot call non-view function in static context");
        }
        return funcIt->second(callInfo);
      } else {
        // Delegate call is already treated by whoever calls evmEthCall, so only 0 flags exists
        // Ordinary calls with value require explicit Payable registration.
        // View methods are callable with zero value, but are not payable.
        if (!evmc::is_zero(callInfo.value) && !this->payableFunctions_.contains(funcName)) {
          throw DynamicException("Non-payable function called with value");
        }
        return funcIt->second(callInfo);
      }
    }

    /**
     * Validate a packed native member invocation against this instance's own
     * registered callable and mutability before any method body executes.
     *
     * The member pointer is only a lookup key into the registration authority
     * recorded by this exact instance; it is never accepted as an authority
     * token by itself. Unregistered and conflicting (ambiguous) registrations
     * are rejected. A non-zero value requires Payable registration, while
     * zero-value NonPayable and View calls remain permitted. A static or
     * read-only context permits only View methods.
     *
     * @param memFunc The member function pointer carried by the packed message.
     * @param value The native value carried by the packed message.
     * @param readOnly Whether the current frame is static or read-only.
     * @throw DynamicException if the invocation is not admitted.
     */
    template <typename M>
    void requirePackedCallAdmission(M memFunc, const uint256_t& value, bool readOnly) const {
      const auto it = this->packedMethodAdmissions_.find(makePackedMethodKey(memFunc));
      if (it == this->packedMethodAdmissions_.end()) {
        throw DynamicException("Packed call rejected: method is not registered on the target contract");
      }
      if (!it->second.has_value()) {
        throw DynamicException("Packed call rejected: method registration is ambiguous on the target contract");
      }
      const FunctionTypes mutability = *it->second;
      if (readOnly) {
        if (mutability != FunctionTypes::View) {
          throw DynamicException("Packed call rejected: only View methods may execute in a static or read-only context");
        }
        return;
      }
      if (value > 0 && mutability != FunctionTypes::Payable) {
        throw DynamicException("Packed call rejected: non-zero value requires a Payable method");
      }
    }

    /**
     * Emit an event. Remember this is an "empty" event, it lacks state info
     * that will be filled by EventManager::commitEvents().
     * @tparam Args The argument types of the event.
     * @tparam Flags The indexing flags of the event.
     * @param name The event's name.
     * @param args The event's arguments. Defaults to none (empty tuple).
     * @param anonymous Whether the event is anonymous or not. Defaults to false.
     */
    template <typename... Args, bool... Flags>
    void emitEvent(
      const std::string& name,
      const std::tuple<EventParam<Args, Flags>...>& args = std::make_tuple(),
      bool anonymous = false
    ) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to emit a event without a host!");
      }
      this->host_->emitEvent(name, this->getContractAddress(), args, anonymous);
    }

    /**
     * Check if a functor is registered as a payable function.
     * @param functor The functor to check.
     * @return `true` if the functor is registered as a payable function, `false` otherwise.
     */
    bool isPayableFunction(const Functor& functor) const {
      return this->payableFunctions_.contains(functor);
    }

    /**
     * Call a contract view function based on the basic requirements of a contract call.
     * @tparam R The return type of the view function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the view function.
     * @param address The address of the contract to call.
     * @param func The view function to call.
     * @param args The arguments to pass to the view function.
     * @return The result of the view function.
     */
    template <typename R, typename C, typename... Args>
    R callContractViewFunction(
      const Address& address, R(C::*func)(const Args&...) const, const Args&... args
    ) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractViewFunction(this, address, func, args...);
    }

    /**
     * Call a contract view function based on the basic requirements of a contract call.
     * @tparam R The return type of the view function.
     * @tparam C The contract type.
     * @param address The address of the contract to call.
     * @param func The view function to call.
     * @return The result of the view function.
     */
    template <typename R, typename C>
    R callContractViewFunction(
      const Address& address, R(C::*func)() const
    ) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractViewFunction(this, address, func);
    }

    /**
     * Call a contract function (non-view) based on the basic requirements of a contract call.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the function.
     * @param targetAddr The address of the contract to call.
     * @param func The function to call.
     * @param args The arguments to pass to the function.
     * @return The result of the function.
     */
    template <typename R, typename C, typename... Args> R callContractFunction(
      const Address& targetAddr, R(C::*func)(const Args&...), const Args&... args
    ) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractFunction(this, targetAddr, 0, func, args...);
    }

    /**
     * Call a contract function (non-view) based on the basic requirements of a contract call with the value flag.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the function.
     * @param value Flag to send value with the call.
     * @param address The address of the contract to call.
     * @param func The function to call.
     * @param args The arguments to pass to the function.
     * @return The result of the function.
     */
    template <typename R, typename C, typename... Args> R callContractFunction(
      const uint256_t& value, const Address& address, R(C::*func)(const Args&...), const Args&... args
    ) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractFunction(this, address, value, func, args...);
    }

    /**
     * Call a contract function (non-view) based on the basic requirements of a contract call with no arguments.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @param targetAddr The address of the contract to call.
     * @param func The function to call.
     * @return The result of the function.
     */
    template <typename R, typename C> R callContractFunction(const Address& targetAddr, R(C::*func)()) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractFunction(this, targetAddr, 0, func);
    }

    /**
     * Call a contract function (non-view) based on the basic requirements of a contract call with the value flag and no arguments.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @param value Flag to send value with the call.
     * @param address The address of the contract to call.
     * @param func The function to call.
     * @return The result of the function.
     */
    template <typename R, typename C> R callContractFunction(
      const uint256_t& value, const Address& address, R(C::*func)()
    ) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to create a contract without a host!");
      }
      return this->host_->callContractFunction(this, address, value, func);
    }

    /**
     * Call a contract function (non-view) requiring a canonical true bool
     * result, with no value attached.
     * @throw DynamicException if the call returns anything other than true.
     */
    template <typename C, typename... Args>
    bool callContractFunctionChecked(
      const Address& targetAddr, bool(C::*func)(const Args&...), const Args&... args
    ) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractFunctionChecked(this, targetAddr, 0, func, args...);
    }

    /**
     * Call a contract function (non-view) requiring a canonical true bool
     * result, with a value attached.
     * @throw DynamicException if the call returns anything other than true.
     */
    template <typename C, typename... Args>
    bool callContractFunctionChecked(
      const uint256_t& value, const Address& address, bool(C::*func)(const Args&...), const Args&... args
    ) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to call a contract function without a host!");
      }
      return this->host_->callContractFunctionChecked(this, address, value, func, args...);
    }

    /**
     * Wrapper for calling a contract function (non-view) based on the basic requirements of a contract call.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @tparam Args The argument types of the function.
     * @param contractHost Pointer to the contract host.
     * @param func The function to call.
     * @param args The arguments to pass to the function.
     * @return The result of the function.
     */
    template <typename R, typename C, typename... Args> R callContractFunction(
      ContractHost* contractHost, R (C::*func)(const Args&...), const Args&... args
    ) {
      // We don't want to ever overwrite the host_ pointer if it's already set
      // (nested calls), and arming the nullifier while a parent frame owns the
      // binding would null that parent host on unwind.
      if (this->host_ != nullptr) {
        return (dynamic_cast<C*>(this)->*func)(args...);
      }
      PointerNullifier nullifier(this->host_, this->nullifiable_);
      this->host_ = contractHost;
      return (dynamic_cast<C*>(this)->*func)(args...);
    }

    /**
     * Wrapper for calling a contract function (non-view) based on the basic requirements of a contract call with no arguments.
     * @tparam R The return type of the function.
     * @tparam C The contract type.
     * @param contractHost Pointer to the contract host.
     * @param func The function to call.
     * @return The result of the function.
     */
    template <typename R, typename C> R callContractFunction(ContractHost* contractHost, R (C::*func)()) {
      try {
        // We don't want to ever overwrite the host_ pointer if it's already set (nested calls)
        if (this->host_ == nullptr) {
          this->host_ = contractHost;
          PointerNullifier nullifier(this->host_, this->nullifiable_);
          return (dynamic_cast<C*>(this)->*func)();
        }
        return (dynamic_cast<C*>(this)->*func)();
      } catch (const std::exception& e) {
        // Out of gas keeps its identity from the first height after activation.
        if (ContractGlobals::getBlockHeight() > static_cast<uint64_t>(ContractActivation::lastLegacyHeight) &&
            dynamic_cast<const OutOfGas*>(&e) != nullptr) throw;
        throw DynamicException(e.what());
      }
    }

    /**
     * Call the create function of a contract.
     * @tparam TContract The contract type.
     * @tparam Args The arguments of the contract constructor.
     * @param args The arguments to pass to the constructor.
     * @return The address of the created contract.
     */
    template<typename TContract, typename... Args> Address callCreateContract(Args&&... args) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to create a contract without a host!");
      }
      return this->host_->callCreateContract<TContract>(*this, std::forward<Args>(args)...);
    }

    /**
     * Get the balance of a contract.
     * @param address The address of the contract.
     * @return The balance of the contract.
     */
    uint256_t getBalance(const Address& address) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to get balance without a host!");
      }
      return host_->context().getAccount(address).getBalance();
    }

    /**
     * Pay an amount of native value from the contract to another address.
     *
     * The host classifies the recipient so EVM contracts (and precompiles)
     * receive an empty-calldata value call instead of a direct ledger credit.
     * CPP contracts keep ledger-only semantics and EOAs receive a plain
     * ledger transfer.
     *
     * @param to The address to pay.
     * @param amount The amount of native value to pay.
     */
    void payTo(const Address& to, const uint256_t& amount) {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to send tokens without a host!");
      }
      host_->payTo(this, to, amount);
    }

    /**
     * Send an amount of tokens from the contract to another address.
     * Retained for source compatibility; delegates to the target-aware
     * payTo boundary so existing callers get EVM receive/fallback dispatch.
     * @param to The address to send the tokens to.
     * @param amount The amount of tokens to send.
     */
    void sendTokens(const Address& to, const uint256_t& amount) {
      this->payTo(to, amount);
    }

    /**
     * Get the cryptographically secure random number.
     * @return The random number.
     */
    uint256_t getRandom() const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to get random number without a host!");
      }
      return host_->getRandomValue();
    }

    /**
     * Register a variable as used by the contract.
     * @param contract The contract that uses the variable.
     * @param variable The variable that is used.
     */
    friend void registerVariableUse(DynamicContract& contract, SafeBase& variable);

    /**
     * Check if the address is a existing contract.
     * @return
     */
    bool isContract(const Address& address) const {
      if (this->host_ == nullptr) {
        throw DynamicException("Contracts going haywire! trying to check if address is a contract without a host!");
      }
      return host_->context().getAccount(address).getContractType() != ContractType::NOT_A_CONTRACT;
    }

    /**
     * Implementation for the ERC-165 compliance.
     * See more at: https://eips.ethereum.org/EIPS/eip-165
     * @param interfaceId The interface ID to check.
     * @return `true` if the contract supports the interface, `false` otherwise.
     */
    bool supportsInterface(const Bytes4& interfaceId) const {
      Functor interfaceFunctor(UintConv::bytesToUint32(interfaceId));
      return std::ranges::any_of(supportedInterfaces_.begin(), supportedInterfaces_.end(),
        [&interfaceFunctor](const Functor& functor) { return functor == interfaceFunctor; });
    }

    /**
     * Helper function used by
     * This function is utilized to be able to inject a extra function (ERC-165, supportsInterface)
     * Into the ABI generator.
     * @tparam TContract The contract type.
     * @tparam Methods Type to allow template deduction for the methods.
     * @param ctorArgs The constructor arguments string names.
     * @param methods The methods to register.
     */
    template <typename TContract, typename... Methods>
    static void inline registerContractMethods(const std::vector<std::string>& ctorArgs, Methods&&... methods) {
      ContractReflectionInterface::registerContractMethods<
        TContract>(ctorArgs,
        std::make_tuple("supportsInterface", &TContract::supportsInterface, FunctionTypes::View, std::vector<std::string>{"interfaceId"}),
        methods...
      );
    }

    /**
     * Register a variable as used by the contract.
     * @param contract The contract that uses the variable.
     * @param variable The variable that is used.
     */
    friend void registerVariableUse(DynamicContract& contract, SafeBase& variable);
};

/**
 * Resolve the active execution host of this variable's owner.
 * Ownerless variables (locals and copies) have no host, so they are never
 * treated as an incompatible cross-host operand.
 */
inline ContractHost* SafeBase::getActiveHost() const {
  return this->owner_ == nullptr ? nullptr : this->owner_->getHost();
}

#endif // DYNAMICCONTRACT_H
