/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef SAFEBASE_H
#define SAFEBASE_H

#include <cassert>
#include <cstdint>
#include <stdexcept>

// Forward declarations.
class ContractHost;
class DynamicContract;
class SystemContract;
class SafeBase;
void registerVariableUse(DynamicContract &contract, SafeBase &variable);
void requireMutableVariableUse(DynamicContract &contract);
bool variableRegistrationActive(DynamicContract &contract, int64_t firstHeight);

/**
 * Base class for all safe variables. Used to safely store a variable within a contract.
 * @see SafeArray, SafeAddress, SafeBool, SafeInt_t, SafeUint_t, SafeString, SafeUnorderedMap, SafeTuple, SafeVector
 */
class SafeBase {
  friend class ContractStack;
  friend class SystemContract;

  private:
    virtual void prepareCommit() { requireMutableAccess(); }
    virtual void applyCommit() noexcept = 0;
    // A failed child restores its local value while a surviving raw alias
    // still needs the transaction-start undo at root completion.
    virtual void revertFramePreservingUndo() { revert(); }

  private:
    /**
     * Pointer to the contract that owns the variable. Why pointer and not reference?
     * Certain operators return a new copy of the variable, and such copy is
     * not stored within the contract, only within the function.
     * Thus, the contract pointer is not available because we don't need to register
     * a variable that will be destroyed, regardless of whether it reverts or not.
     * Variables of the contract should be initialized during the constructor of
     * such contract. Passing the contract as a pointer allows us to register it
     * to the contract, and call commit() and/or revert() properly.
     */
    DynamicContract* owner_ = nullptr;
    int64_t registrationFirstHeight_ = 0;
    bool mutableGuardFromActivation_ = false;

  protected:
    mutable bool registered_ = false; ///< Indicates whether the variable is already registered within the contract.
    bool shouldRegister_ = false; ///< Indicates whether the variable should be registered within the contract.
    // Keep the preexisting member offsets and size for derived native contracts.
    // This flag occupies trailing padding instead of shifting the 64-bit field.
    bool systemBlockState_ = false;

    void bindOwnerForActivation(DynamicContract* owner) {
      if (owner_ != nullptr || owner == nullptr)
        throw std::logic_error("Safe variable owner can be bound only once at activation");
      owner_ = owner;
      systemBlockState_ = true;
    }

    bool usesSystemStateJournal() const noexcept;
    DynamicContract* getOwner() const {
      return systemBlockState_ && !usesSystemStateJournal() ? nullptr : owner_;
    }
    bool registrationActiveAtHeight(int64_t height) const {
      return getOwner() != nullptr &&
        (registrationFirstHeight_ == 0 || height >= registrationFirstHeight_);
    }
    bool registrationActive() const {
      return getOwner() != nullptr &&
        (registrationFirstHeight_ == 0 || variableRegistrationActive(*owner_, registrationFirstHeight_));
    }

    /**
     * Get the execution host currently bound to this variable's owner.
     * Defined inline in dynamiccontract.h because it needs the complete
     * DynamicContract type. Returns nullptr for ownerless variables.
     * @return Pointer to the active ContractHost, or nullptr when unbound.
     */
    ContractHost* getActiveHost() const;

    /**
     * Check if the variable is registered within the contract.
     * @return `true` if the variable is registered, `false` otherwise.
     */
    inline bool isRegistered() const { return this->registered_; }

    void requireMutableAccess() const;

    /// Register the use of the variable within the contract.
    void markAsUsed();

    /**
     * Check if the variable is initialized (and initialize it if not).
     * @throw std::runtime_error if not overridden by the child class.
     */
    inline virtual void check() const {
      throw std::runtime_error("Derived Class from SafeBase does not override check()");
    };

  public:
    /// Empty constructor. Should be used only within local variables within functions.
    SafeBase() : owner_(nullptr) {};

    /**
     * Constructor with owner. Only variables built with this constructor will be registered within the contract.
     * @param owner A pointer to the owner contract.
     */
    explicit SafeBase(DynamicContract* owner) : owner_(owner) {};

    /**
     * Constructor for variables that are not registered within the contract.
     * Should be used only within local variables within functions.
     */
    SafeBase(const SafeBase&) : owner_(nullptr) {};

    void enableRegister() {
      if (owner_ == nullptr) throw std::logic_error("SafeVariable registration requires a contract owner");
      // Enabling registration is itself the remedy for an intentionally
      // disabled owned field; the mutation guard must not reject this call.
      requireMutableVariableUse(*owner_);
      shouldRegister_ = true;
    }
    // Existing SnailTracer scenes intentionally keep ownerless local state.
    // Their opt-in preserves the old constructor and replay behavior.
    void enableLegacyOwnerlessRegistration() {
      if (owner_ != nullptr) throw std::logic_error("Legacy registration requires an ownerless variable");
      shouldRegister_ = true;
    }
    void enableRegisterFromHeight(int64_t firstHeight, bool mutableGuardFromActivation = false) {
      requireMutableAccess();
      this->registrationFirstHeight_ = firstHeight;
      this->mutableGuardFromActivation_ = mutableGuardFromActivation;
      this->shouldRegister_ = true;
    }

    /**
     * Commit a structure value. Should always be overridden by the child class.
     * This function should simply discard the previous/temporary value, as the
     * current/original value is always operated on (optimist approach).
     * Child class should always do `this->registered = false;` at the end of commit().
     * Preparation can throw while the previous value is still available.
     */
    void commit() {
      prepareCommit();
      applyCommit();
    }

    /**
     * Revert a structure value. Should always be overridden by the child class.
     * This function should copy the previous/temporary value back to the current/original value.
     * Child class should always do `this->registered = false;` at the end of revert().
     * @throw DynamicException if not overridden by the child class.
     */
    inline virtual void revert() { assert(false); }
};

#endif // SAFEBASE_H
