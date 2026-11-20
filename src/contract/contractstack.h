/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef STACKTRACE_H
#define STACKTRACE_H

#include <algorithm>
#include <cstdint>

// leave it in to avoid "AddressSanitizer unknown-crash" runtime errors
#include "contract.h"
#include "event.h"
#include "variables/safealiasregistry.h"

/**
 * ContractStack is a class/object required to initialize a sequence of contract executions (1 tx == 1 contract stack).
 * The ContractStack have the following responsabilities:
 * - Store original values of state variables (e.g. balance, code, nonce, evm storage, used C++ variables) etc
 */
class ContractStack {
  public:
    struct UsedVariable {
      SafeBase* variable;
      uint64_t retainedToken = 0;
      SafeBase& get() const noexcept { return *variable; }
      bool live() const noexcept {
        return retainedToken == 0 || SafeAliasRegistry::matches(variable, retainedToken);
      }
    };
    using Size = std::vector<UsedVariable>::size_type;

  private:
    std::vector<UsedVariable> usedVars_;
    bool rollbackFailed_ = false;

  public:
    inline void registerVariableUse(SafeBase& var) {
      this->usedVars_.push_back(UsedVariable{&var});
    }

    inline const std::vector<UsedVariable>& getUsedVars() const { return this->usedVars_; }

    /// Snapshot of the transaction-global reference list at the start of a frame.
    inline Size checkpoint() const noexcept { return this->usedVars_.size(); }

    void preparePersistentAliases(const ExecutionContext& context) {
      auto snapshots = SafeAliasRegistry::snapshot(context, SafeAliasRegistry::Boundary::Root);
      // Complete every fallible copy and allocation before enrolling maps.
      usedVars_.reserve(usedVars_.size() + snapshots.size());
      for (auto& snapshot : snapshots) {
        const auto registered = std::ranges::find_if(usedVars_, [&](const auto& used) {
          return used.live() && used.variable == snapshot.variable;
        });
        if (registered != usedVars_.end()) continue;
        snapshot.apply();
        registerVariableUse(*snapshot.variable);
      }
    }

    void restorePersistentAliases(std::vector<SafeAliasRegistry::Snapshot>& snapshots) noexcept {
      for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it) {
        try {
          it->apply();
        } catch (...) {
          rollbackFailed_ = true;
        }
      }
    }

    /**
     * Finalize and remove every reference enrolled at or after @p mark. Root
     * completion checks retained registry identities before dereferencing a
     * map whose provisional owner may have been destroyed by a child frame.
     * Entries are removed before revert() is invoked so a throwing finalizer
     * can never leave a dangling reference behind for host completion.
     */
    void revertFrom(Size mark) noexcept {
      while (usedVars_.size() > mark) {
        const UsedVariable used = usedVars_.back();
        usedVars_.pop_back();
        if (!used.live()) continue;
        try {
          used.get().revert();
        } catch (...) {
          // The owner may be destroyed immediately after this frame exits.
          // Drop every reference while it is valid, then refuse publication.
          rollbackFailed_ = true;
        }
        SafeAliasRegistry::forgetTransient(*used.variable);
      }
    }

    // Retain only maps whose registry identity can be checked after the
    // paired context checkpoint destroys provisional owners. Other variables
    // follow the original immediate cleanup path.
    void rollbackFrameFrom(Size mark) noexcept {
      for (Size i = usedVars_.size(); i > mark; --i) {
        auto& used = usedVars_[i - 1];
        // A deeper checkpoint can destroy a provisional map owner before
        // this enclosing frame unwinds. Its retained slot is only an identity.
        if (used.retainedToken != 0 && !used.live()) continue;
        const uint64_t token = SafeAliasRegistry::token(used.variable);
        if (token != 0) used.retainedToken = token;
        try {
          if (token != 0) used.get().revertFramePreservingUndo();
          else used.get().revert();
        } catch (...) {
          rollbackFailed_ = true;
        }
      }
      usedVars_.erase(std::remove_if(usedVars_.begin() + mark, usedVars_.end(),
        [](const UsedVariable& used) { return used.retainedToken == 0 || !used.live(); }), usedVars_.end());
    }

    bool rollbackFailed() const noexcept { return rollbackFailed_; }

    void prepareCommit() {
      for (const auto& used : usedVars_) if (used.live()) used.get().prepareCommit();
    }

    void applyCommit() noexcept {
      for (const auto& used : usedVars_) {
        if (!used.live()) continue;
        used.get().applyCommit();
        SafeAliasRegistry::forgetTransient(*used.variable);
      }
      usedVars_.clear();
    }

    /**
     * Promote every reference enrolled by a successful nested frame. Here
     * a native failure poisons the whole transaction, so successful children
     * deliberately leave their references transaction-global: the enclosing
     * frame (or host completion) remains responsible for the single eventual
     * commit/revert against the transaction-start baseline.
     */
    inline void promoteFrom(Size /*mark*/) noexcept {}

    /**
     * Finalize every remaining transaction-global entry exactly once and clear
     * the list. Called by ContractHost at host completion while owners are
     * still alive; the host then commits or reverts the context.
     */
    inline void finalize(bool shouldRevert) {
      if (shouldRevert) {
        revertFrom(0);
      } else {
        prepareCommit();
        applyCommit();
      }
    }
    ///@}
};

#endif // STACKTRACE_H
