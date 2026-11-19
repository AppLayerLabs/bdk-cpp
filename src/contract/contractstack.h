/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef STACKTRACE_H
#define STACKTRACE_H

#include <algorithm>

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
    using Size = std::vector<std::reference_wrapper<SafeBase>>::size_type;

  private:
    std::vector<std::reference_wrapper<SafeBase>> usedVars_;
    bool rollbackFailed_ = false;

  public:
    inline void registerVariableUse(SafeBase& var) {
      this->usedVars_.emplace_back(var);
    }

    inline const std::vector<std::reference_wrapper<SafeBase>>& getUsedVars() const { return this->usedVars_; }

    /// Snapshot of the transaction-global reference list at the start of a frame.
    inline Size checkpoint() const noexcept { return this->usedVars_.size(); }

    void preparePersistentAliases(const ExecutionContext& context) {
      auto snapshots = SafeAliasRegistry::snapshot(context, SafeAliasRegistry::Boundary::Root);
      // Complete every fallible copy and allocation before enrolling maps.
      usedVars_.reserve(usedVars_.size() + snapshots.size());
      for (auto& snapshot : snapshots) {
        const auto registered = std::ranges::find_if(usedVars_, [&](const auto& used) {
          return &used.get() == snapshot.variable;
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
     * Finalize and remove every reference enrolled at or after @p mark. This
     * must run while the referenced SafeBase members and their owning contracts
     * are still alive, i.e. before the paired ExecutionContext checkpoint
     * reverts and physically destroys contracts created by the failing frame.
     * Entries are removed before revert() is invoked so a throwing finalizer
     * can never leave a dangling reference behind for host completion.
     */
    void revertFrom(Size mark) noexcept {
      while (usedVars_.size() > mark) {
        SafeBase& var = usedVars_.back().get();
        usedVars_.pop_back();
        try {
          var.revert();
        } catch (...) {
          // The owner may be destroyed immediately after this frame exits.
          // Drop every reference while it is valid, then refuse publication.
          rollbackFailed_ = true;
        }
      }
    }

    bool rollbackFailed() const noexcept { return rollbackFailed_; }

    void prepareCommit() {
      for (SafeBase& var : usedVars_) var.prepareCommit();
    }

    void applyCommit() noexcept {
      for (SafeBase& var : usedVars_) var.applyCommit();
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
