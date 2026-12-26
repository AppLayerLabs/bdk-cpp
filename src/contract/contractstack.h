/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef STACKTRACE_H
#define STACKTRACE_H

#include <algorithm>
#include <atomic>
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

    // Only at heights after ContractActivation::lastLegacyHeight.
    // Map registrations are scoped to this host's transaction: nothing from
    // the global alias registry is captured, and nested frames restore from
    // a first-touch undo log plus the entries aliased in this transaction.
    struct AliasedMap {
      SafeBase* variable;
      uint64_t token;
      SafeAliasJournal::FrameCapture capture;
    };
    bool scoped_ = false;
    uint64_t generation_ = 0; ///< Process-unique id of this scoped stack (0 when not scoped).
    uint64_t nextFrameEpoch_ = 0;
    std::vector<uint64_t> openFrameEpochs_;
    std::vector<SafeAliasRegistry::Action> frameLog_;
    std::vector<AliasedMap> aliasedMaps_;

    void clearScopedJournal() noexcept {
      frameLog_.clear();
      aliasedMaps_.clear();
      openFrameEpochs_.clear();
    }

    void releaseRegistration(const SafeBase& variable) noexcept {
      // A post-legacy host retires every registration of the maps it used,
      // including persistent ones from legacy heights or load constructors.
      if (scoped_) SafeAliasRegistry::forget(variable);
      else SafeAliasRegistry::forgetTransient(variable);
    }

  public:
    ContractStack() = default;
    explicit ContractStack(bool scoped) : scoped_(scoped), generation_(scoped ? nextGeneration() : 0) {}

    /// True when this stack belongs to a host running after the last legacy height.
    bool scoped() const noexcept { return scoped_; }

    /// Identifies this transaction's map rollback state; never reused in the process,
    /// so a map's state left by an earlier transaction is never mistaken for this one's.
    uint64_t generation() const noexcept { return generation_; }

    static uint64_t nextGeneration() noexcept {
      static std::atomic<uint64_t> counter{0};
      return counter.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    /// Epoch of the innermost open nested frame, or 0 outside nested frames.
    uint64_t frameEpoch() const noexcept {
      return openFrameEpochs_.empty() ? 0 : openFrameEpochs_.back();
    }

    /// Record how to undo one first change made inside the current nested frame.
    void logFrameUndo(SafeAliasRegistry::Action undo) { frameLog_.push_back(std::move(undo)); }

    /// Remember a map that handed out a mutable alias in this transaction.
    void noteAliasedMap(SafeBase& variable, SafeAliasJournal::FrameCapture capture) {
      aliasedMaps_.push_back(AliasedMap{&variable, SafeAliasRegistry::token(&variable), capture});
    }

    /// Current values of every entry aliased so far in this transaction.
    std::vector<SafeAliasRegistry::Action> captureAliasedMaps() const {
      std::vector<SafeAliasRegistry::Action> captures;
      captures.reserve(aliasedMaps_.size());
      for (const auto& map : aliasedMaps_) {
        // The owner of a map first aliased in a failed child may be gone.
        if (!SafeAliasRegistry::matches(map.variable, map.token)) continue;
        auto restore = map.capture(*map.variable);
        if (restore) captures.push_back(std::move(restore));
      }
      return captures;
    }

    Size frameLogMark() const noexcept { return frameLog_.size(); }

    void openFrame() { openFrameEpochs_.push_back(++nextFrameEpoch_); }

    /// Undo, newest first, every change logged since @p mark.
    void rollbackFrameLog(Size mark) noexcept {
      while (frameLog_.size() > mark) {
        auto undo = std::move(frameLog_.back());
        frameLog_.pop_back();
        try {
          undo();
        } catch (...) {
          rollbackFailed_ = true;
        }
      }
    }

    void restoreFrameCaptures(std::vector<SafeAliasRegistry::Action>& captures) noexcept {
      for (auto it = captures.rbegin(); it != captures.rend(); ++it) {
        try {
          (*it)();
        } catch (...) {
          rollbackFailed_ = true;
        }
      }
    }

    /// A committed frame's log stays with its enclosing nested frame.
    void closeFrame(bool committed) noexcept {
      if (!openFrameEpochs_.empty()) openFrameEpochs_.pop_back();
      if (committed && openFrameEpochs_.empty()) frameLog_.clear();
    }

    inline void registerVariableUse(SafeBase& var) {
      this->usedVars_.push_back(UsedVariable{&var});
    }

    inline const std::vector<UsedVariable>& getUsedVars() const { return this->usedVars_; }

    /// Snapshot of the transaction-global reference list at the start of a frame.
    inline Size checkpoint() const noexcept { return this->usedVars_.size(); }

    void preparePersistentAliases(const ExecutionContext& context) {
      // From the first post-legacy height a mutable alias does not
      // outlive its transaction, so there is nothing to
      // capture at the root boundary.
      if (scoped_) return;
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
        releaseRegistration(*used.variable);
      }
      if (mark == 0 && scoped_) clearScopedJournal();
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
        releaseRegistration(*used.variable);
      }
      usedVars_.clear();
      if (scoped_) clearScopedJournal();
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
