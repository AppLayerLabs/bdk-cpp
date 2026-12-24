/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef SAFEUNORDEREDMAP_H
#define SAFEUNORDEREDMAP_H

#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include "safealiasregistry.h"
#include "safebase.h"
#include "../../utils/safehash.h"

namespace SafeUnorderedMapDetail {
// Equality for these native nested maps describes their full stored state.
// Generic mapped types retain the saved copy even if they define equality.
template <typename T> inline constexpr bool hasExactComparison =
  std::is_same_v<T, boost::unordered_flat_map<Address, Address, SafeHash>> ||
  std::is_same_v<T, boost::unordered_flat_map<Address, bool, SafeHash>> ||
  std::is_same_v<T, boost::unordered_flat_map<Address, uint256_t, SafeHash>> ||
  std::is_same_v<T, boost::unordered_flat_map<PubKey, uint64_t, SafeHash>> ||
  std::is_same_v<T, std::unordered_map<Address, uint256_t, SafeHash>>;

// Transaction undo for single entries of a nested native map, kept
// only for outer keys whose whole inner map is not already journaled.
struct NoNestedJournal {};
template <typename Key, typename T> struct NestedJournalOf { using type = NoNestedJournal; };
template <typename Key, typename InnerKey, typename InnerValue>
struct NestedJournalOf<Key, boost::unordered_flat_map<InnerKey, InnerValue, SafeHash>> {
  using type = boost::unordered_flat_map<
    Key, boost::unordered_flat_map<InnerKey, std::optional<InnerValue>, SafeHash>, SafeHash>;
};
}

// TODO: somehow figure out a way to make loops work with this class (for (const auto& [key, value] : map) { ... })
/**
 * Safe wrapper for a `boost::unordered_flat_map`. Used to safely store an unordered map within a contract.
 *
 * Rule for contract code: never keep a map reference, pointer or iterator after the transaction ends.
 * operator[], at(), find() and begin() on a non-const map return direct access to the stored value. The map
 * restores a write made through it only while the transaction that obtained it is running. After
 * ContractActivation::lastLegacyHeight, a write in a later transaction through a kept reference is not
 * undone if that transaction fails. Look the entry up again in each transaction.
 *
 * @tparam Key The map's key type.
 * @tparam T The map's value type.
 * @see SafeBase
 */
template <typename Key, typename T> class SafeUnorderedMap : public SafeBase {
  private:
    friend class SystemContract;
    using Map = boost::unordered_flat_map<Key, T, SafeHash>;
    using Journal = boost::unordered_flat_map<Key, std::optional<T>, SafeHash>;
    Map value_; ///< Current value.
    Journal copy_; ///< First values for changed or exposed entries.
    bool resetJournalAtActivation_ = false;

    // Rollback state of a post-legacy host transaction. It is
    // allocated on first use under such a host and released when the host
    // commits or reverts the map, so it never outlives the transaction.
    struct ScopedAliasState {
      boost::unordered_flat_set<Key, SafeHash> aliasedKeys; ///< Entries with a mutable alias.
      boost::unordered_flat_map<Key, uint64_t, SafeHash> frameLogged; ///< Last frame epoch logged per entry.
      uint64_t wholeLoggedEpoch = 0; ///< Last frame epoch with a whole-map undo.
      bool iteratorAliased = false; ///< A mutable iterator can reach every entry.
      bool listed = false; ///< Registered with the host for frame captures.
      typename SafeUnorderedMapDetail::NestedJournalOf<Key, T>::type nested;
    };
    std::unique_ptr<ScopedAliasState> scoped_;
    // ContractStack::generation() of the transaction that owns scoped_. Kept
    // beside the pointer: the map grows by 16 bytes, so every contract layout
    // keeps its subobject offsets modulo 16 (UBSan reports misaligned access otherwise).
    uint64_t scopedGeneration_ = 0;

    ContractStack* scopedStack() const {
      if (getOwner() == nullptr) return nullptr;
      auto* host = getActiveHost();
      return host == nullptr ? nullptr : SafeAliasJournal::scoped(*host);
    }

    // State left by another transaction (for example a map that only logged
    // a no-op erase and was never enrolled) is discarded, never reused.
    ScopedAliasState& scopedState(const ContractStack& stack) {
      const uint64_t generation = SafeAliasJournal::generation(stack);
      if (!scoped_ || scopedGeneration_ != generation) {
        scoped_ = std::make_unique<ScopedAliasState>();
        scopedGeneration_ = generation;
      }
      return *scoped_;
    }

    void restoreFrameKey(const Key& key, const std::optional<T>& saved) {
      if (saved) restoreSavedValue(key, *saved);
      else value_.erase(key);
    }

    // Log the value an entry had before its first change in the current
    // nested frame (an absent entry is logged as nullopt). Rolling a failed
    // frame's log back newest first leaves every entry at its earliest logged
    // value, which is its value at the start of that frame.
    void logFrameKey(const Key& key, bool knownAbsent = false) {
      auto* stack = scopedStack();
      if (stack == nullptr) return;
      const uint64_t epoch = SafeAliasJournal::frameEpoch(*stack);
      if (epoch == 0) return;
      auto& state = scopedState(*stack);
      if (state.wholeLoggedEpoch == epoch) return;
      auto logged = state.frameLogged.try_emplace(key, 0).first;
      if (logged->second == epoch) return;
      std::optional<T> saved;
      if (!knownAbsent) {
        if (auto current = value_.find(key); current != value_.end()) saved.emplace(current->second);
      }
      SafeAliasJournal::logUndo(*stack, [this, key, saved = std::move(saved)] { restoreFrameKey(key, saved); });
      logged->second = epoch;
    }

    // Whole-map operations (clear, assignment, mutable iterators) log the
    // whole map once per nested frame; they already cost a full pass.
    void logFrameWhole() {
      auto* stack = scopedStack();
      if (stack == nullptr) return;
      const uint64_t epoch = SafeAliasJournal::frameEpoch(*stack);
      if (epoch == 0) return;
      auto& state = scopedState(*stack);
      if (state.wholeLoggedEpoch == epoch) return;
      SafeAliasJournal::logUndo(*stack, [this, saved = value_] { restoreFrame(saved); });
      state.wholeLoggedEpoch = epoch;
    }

    void noteScopedAlias(const Key* key) {
      auto* stack = scopedStack();
      if (stack == nullptr) return;
      auto& state = scopedState(*stack);
      if (key != nullptr) state.aliasedKeys.insert(*key);
      else state.iteratorAliased = true;
      if (!state.listed) {
        SafeAliasJournal::noteAliased(*stack, *this, captureScopedAliases);
        state.listed = true;
      }
    }

    // Frame-start capture: an alias handed out earlier in the transaction can
    // write without a map call, so its entry's current value is saved.
    static SafeAliasRegistry::Action captureScopedAliases(SafeBase& variable) {
      auto& map = static_cast<SafeUnorderedMap&>(variable);
      if (!map.scoped_) return {};
      const auto& state = *map.scoped_;
      if (state.iteratorAliased) return [&map, saved = map.value_] { map.restoreFrame(saved); };
      if (state.aliasedKeys.empty()) return {};
      std::vector<std::pair<Key, std::optional<T>>> saved;
      saved.reserve(state.aliasedKeys.size());
      for (const auto& key : state.aliasedKeys) {
        auto current = map.value_.find(key);
        if (current == map.value_.end()) saved.emplace_back(key, std::nullopt);
        else saved.emplace_back(key, current->second);
      }
      return [&map, saved = std::move(saved)] {
        for (const auto& [key, value] : saved) map.restoreFrameKey(key, value);
      };
    }

    // Apply single-entry nested undo after the whole-entry journal.
    void restoreNestedJournal() {
      if constexpr (!std::is_same_v<typename SafeUnorderedMapDetail::NestedJournalOf<Key, T>::type,
                                    SafeUnorderedMapDetail::NoNestedJournal>) {
        if (!scoped_) return;
        for (const auto& [key, entries] : scoped_->nested) {
          auto outer = value_.find(key);
          if (outer == value_.end()) continue;
          for (const auto& [innerKey, saved] : entries) {
            if (saved) outer->second.insert_or_assign(innerKey, *saved);
            else outer->second.erase(innerKey);
          }
        }
      }
    }

    void retainValues(Journal& journal) const {
      for (const auto& [key, value] : value_) {
        journal.try_emplace(key, std::in_place, value);
      }
    }

    void restoreSavedValue(const Key& key, const T& saved) {
      auto current = value_.find(key);
      if (current == value_.end()) {
        value_.try_emplace(key, saved);
        return;
      }
      // Replacing a logically unchanged nested container could invalidate
      // references into it even when the frame never used the map.
      if constexpr (SafeUnorderedMapDetail::hasExactComparison<T>) {
        if (current->second == saved) return;
      }
      current->second = saved;
    }

    // Full frame restore writes existing entries in place so a valid raw alias
    // survives a nonstructural rollback. Erased entries still follow Boost's
    // reference and iterator invalidation rules.
    void restoreFrame(const Map& saved) {
      for (auto it = value_.begin(); it != value_.end();) {
        auto current = it++;
        if (!saved.contains(current->first)) value_.erase(current);
      }
      for (const auto& [key, value] : saved) restoreSavedValue(key, value);
    }

    static SafeAliasRegistry::Action captureAlias(
      SafeBase& variable, int64_t height, SafeAliasRegistry::Boundary boundary
    ) {
      auto& map = static_cast<SafeUnorderedMap&>(variable);
      if (boundary == SafeAliasRegistry::Boundary::Root) {
        // Root aliases are captured before dispatch binds a host to their
        // owner. Start the first post-legacy undo from current state here.
        map.resetLegacyJournalAtActivation(map.registrationActiveAtHeight(height));
        Journal undo(map.copy_);
        map.retainValues(undo);
        return [&map, undo = std::move(undo)]() mutable {
          map.copy_.swap(undo);
          map.registered_ = true;
        };
      }
      return [&map, saved = map.value_] { map.restoreFrame(saved); };
    }

    void resetLegacyJournalAtActivation(bool active) {
      if (resetJournalAtActivation_ && active) {
        // Preserve the old journal through the last legacy height, then start the first
        // post-activation mutation from the current committed map value.
        // Existing-key aliases can remain valid across this boundary; their
        // persistent registry entries must still enroll later raw writes.
        copy_.clear();
        resetJournalAtActivation_ = false;
      }
    }

    void resetLegacyJournalAtActivation() {
      resetLegacyJournalAtActivation(getActiveHost() != nullptr && registrationActive());
    }

    void requireMutableAccess() {
      resetLegacyJournalAtActivation();
      SafeBase::requireMutableAccess();
    }

    void markAsUsed() {
      resetLegacyJournalAtActivation();
      SafeBase::markAsUsed();
      // A parent can enroll the map by an ordinary mutation before a child
      // exposes its first alias. Register it now so that child's frame-start
      // snapshot can restore the parent's value on child rollback.
      if (getOwner() != nullptr) SafeAliasRegistry::rememberWithHeight(*this, getOwner(), captureAlias, false);
    }

    void rememberMutableAlias() {
      if (getOwner() == nullptr && !SafeAliasRegistry::contains(*this)) {
        // Preserve any earlier first-state entries from ordinary mutations.
        retainValues(copy_);
      }
      SafeAliasRegistry::rememberWithHeight(*this, getOwner(), captureAlias);
    }

    bool hasStandaloneBaseline() const {
      return getOwner() == nullptr && SafeAliasRegistry::contains(*this);
    }

    // Called only by SystemContract after transaction hosts have completed.
    // A block-scoped accumulator is consumed here, outside any native frame.
    void clearForBlockFinalizer() {
      if (getActiveHost() != nullptr || registered_)
        throw std::logic_error("Block finalizer requires a completed native frame");
      value_.clear();
      copy_.clear();
      SafeAliasRegistry::forget(*this);
    }

    // Called before the first post-legacy block begins, outside transaction
    // rollback. A discarded legacy simulation may have left an ownerless
    // block accumulator that must not become a validator delta.
    void discardUnboundBlockValuesAtActivation() {
      if (getOwner() == nullptr) clearForBlockFinalizer();
    }

    // SystemContract restores its last completed legacy block image before
    // the first activated transaction. Keep this outside any host journal.
    void restoreCommittedBlockValuesAtActivation(const Map& committed) {
      if (getActiveHost() != nullptr || registered_)
        throw std::logic_error("Activation restore requires a completed native frame");
      Map replacement(committed);
      value_.swap(replacement);
      copy_.clear();
      SafeAliasRegistry::forget(*this);
    }

    /**
     * Retain the transaction-start value of every element before exposing a
     * mutable iterator. A raw unordered-map iterator may advance to any later
     * element, so retaining only the initially referenced key cannot make the
     * public iterator API rollback-safe.
     */
    void snapshotForMutableIterator() {
      // Enroll before any allocation or value copy can throw so a failed
      // snapshot cannot leave partial undo state outside host finalization.
      markAsUsed();
      retainValues(copy_);
      logFrameWhole();
      rememberMutableAlias();
      noteScopedAlias(nullptr);
    }

    /** Undo a genuine insertion if enrollment or its new-key marker fails. */
    template <typename Iterator> void journalInserted(Iterator inserted) {
      try {
        markAsUsed();
        // Preserve any earlier first-state entry for an erased/reinserted key.
        this->copy_.try_emplace(inserted->first, std::nullopt);
        logFrameKey(inserted->first, true);
      } catch (...) {
        this->value_.erase(inserted);
        throw;
      }
    }

  public:
    void bindOwnerForActivation(DynamicContract* owner, int64_t firstHeight) {
      if (getOwner() == owner) return;
      if (getOwner() != nullptr || owner == nullptr)
        throw std::logic_error("Safe map owner mismatch at activation");
      // Legacy ownerless aliases and undo journals must not become the first
      // post-legacy host's rollback baseline.
      SafeAliasRegistry::forget(*this);
      copy_.clear();
      SafeBase::bindOwnerForActivation(owner);
      enableRegisterFromHeight(firstHeight);
    }

    void enableRegisterFromHeight(int64_t firstHeight) {
      SafeBase::enableRegisterFromHeight(firstHeight);
      resetJournalAtActivation_ = true;
    }

    /**
     * Constructor.
     * @param owner The contract that owns the variable.
     * @param map The initial value. Defaults to an empty map.
     */
    explicit SafeUnorderedMap(
      DynamicContract* owner, const boost::unordered_flat_map<Key, T, SafeHash>& map = {}
    ) : SafeBase(owner), value_(map), copy_() {}

    /**
     * Empty constructor.
     * @param map The initial value. Defaults to an empty map.
     */
    explicit SafeUnorderedMap(const boost::unordered_flat_map<Key, T, SafeHash>& map = {})
      : SafeBase(nullptr), value_(map), copy_() {}

    /// Copy constructor. Copies only the CURRENT value.
    SafeUnorderedMap(const SafeUnorderedMap& other) : SafeBase(nullptr), value_(other.value_), copy_() {}

    SafeUnorderedMap& operator=(const SafeUnorderedMap& other) {
      if (this == &other) return *this;
      requireMutableAccess();
      Map values(other.value_);
      const bool owned = getOwner() != nullptr;
      Journal undo(owned ? copy_ : other.copy_);
      if (owned) {
        // Keep the destination's first-state records and journal any new keys
        // before replacing its values. The source's undo belongs to its owner.
        retainValues(undo);
        for (const auto& entry : values) undo.try_emplace(entry.first, std::nullopt);
        markAsUsed();
        logFrameWhole();
      }
      value_.swap(values);
      copy_.swap(undo);
      // Replacement invalidates old aliases. Its owned destination remains
      // visible to child frames for this transaction, then can be retired.
      if (owned) SafeAliasRegistry::demote(*this);
      else SafeAliasRegistry::forget(*this);
      return *this;
    }

    ~SafeUnorderedMap() { SafeAliasRegistry::forget(*this); }

    /// Get the current value.
    boost::unordered_flat_map<Key, T, SafeHash> get() const { return this->value_; }

    /**
     * Get the number of values with the given key.
     * @param key The key of the values to count.
     * @return The number of values with the given key.
     */
    inline size_t count(const Key &key) const { return this->value_.count(key); }

    // Mutable iterators retain a whole-map first-state snapshot because callers
    // can advance a raw iterator beyond the initially returned element.

    /**
     * Find a given key (non-const).
     * @param key The key to find.
     * @return An iterator to the found key and its value.
     */
    const typename boost::unordered_flat_map<Key, T, SafeHash>::iterator find(const Key& key) {
      auto it = this->value_.find(key);
      if (it != this->value_.end()) snapshotForMutableIterator();
      return it;
    }

    /**
     * Find a given key (const).
     * @param key The key to find.
     * @return An iterator to the found key and its value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator find(const Key& key) const {
      return this->value_.find(key);
    }

    /**
     * Check if the map contains a given key.
     * @param key The key to check.
     * @return `true` if the unordered_map contains the given key, `false` otherwise.
     */
    inline bool contains(const Key &key) const { return this->value_.contains(key); }

    /// Get an iterator to the start of the original map value.
    inline const typename boost::unordered_flat_map<Key, T>::iterator begin() {
      // An empty begin() only returns end(), so no element alias escapes.
      // Preserve enrollment without making the registry entry persistent.
      if (this->value_.empty()) {
        markAsUsed();
        return this->value_.begin();
      }
      snapshotForMutableIterator();
      return this->value_.begin();
    }

    /// Get an iterator to the end of the original map value.
    inline const typename boost::unordered_flat_map<Key, T>::iterator end() {
      // No element is reachable by forward progression from end(). Keep the
      // registration behavior without repeatedly copying the map in loop
      // comparisons.
      markAsUsed();
      return this->value_.end();
    }

    /// Get a const iterator to the start of the original map value.
    inline typename boost::unordered_flat_map<Key, T>::const_iterator cbegin() const noexcept { return this->value_.cbegin(); }

    /// Get a const iterator to the end of the original map value.
    inline typename boost::unordered_flat_map<Key, T>::const_iterator cend() const noexcept { return this->value_.cend(); }

    /**
     * Check if the map is empty (has no values).
     * @return `true` if map is empty, `false` otherwise.
     */
    inline bool empty() const noexcept { return this->value_.empty(); }

    /**
     * Get the size of the map.
     * @return The current size of the map.
     */
    inline size_t size() const noexcept { return this->value_.size(); }

    /// Clear the map.
    inline void clear() {
      requireMutableAccess();
      for (const auto& [key, value] : this->value_) {
        // try_emplace will only insert if the key doesn't exist.
        this->copy_.try_emplace(key, std::in_place, value);
      }
      markAsUsed(); logFrameWhole(); this->value_.clear();
    }

    /**
     * Insert a value into the map. Does nothing if the key already exists.
     * @param value The value to insert.
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool> insert(
      const typename boost::unordered_flat_map<Key, T, SafeHash>::value_type& value
    ) {
      requireMutableAccess();
      auto ret = this->value_.insert(value);
      // Only register as changed if insert was successful.
      if (ret.second) journalInserted(ret.first);
      return ret;
    }

    ///@{
    /**
     * Insert a value into the map, using move.
     * @param value The value to insert.
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool> insert(
      typename boost::unordered_flat_map<Key, T, SafeHash>::value_type&& value
    ) {
      requireMutableAccess();
      auto ret = this->value_.insert(std::move(value));
      // Only register as changed if insert was successful.
      if (ret.second) journalInserted(ret.first);
      return ret;
    }

    template <typename P> requires std::is_same_v<P, std::pair<Key, T>>
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool> insert(P&& value) {
      requireMutableAccess();
      auto ret = this->value_.insert(std::move(value));
      // Only register as changed if insert was successful.
      if (ret.second) journalInserted(ret.first);
      return ret;
    }
    ///@}

    /**
     * Insert a value into the map, using copy and a hint (the position before the insertion).
     * @param hint The hint to use.
     * @param value The value to insert.
     * @return An iterator to the inserted value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint,
      const typename boost::unordered_flat_map<Key, T, SafeHash>::value_type& value
    ) {
      requireMutableAccess();
      const auto sizeBefore = this->value_.size();
      auto ret = this->value_.insert(hint, value);
      if (this->value_.size() != sizeBefore) journalInserted(ret);
      return ret;
    }

    ///@{
    /**
     * Insert a value into the map, using move and a hint (the position before the insertion).
     * @param hint The hint to use.
     * @param value The value to insert.
     * @return An iterator to the inserted value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint,
      typename boost::unordered_flat_map<Key, T, SafeHash>::value_type&& value
    ) {
      requireMutableAccess();
      const auto sizeBefore = this->value_.size();
      auto ret = this->value_.insert(hint, std::move(value));
      if (this->value_.size() != sizeBefore) journalInserted(ret);
      return ret;
    }
    template <class P> typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint, P&& value
    ) {
      requireMutableAccess();
      const auto sizeBefore = this->value_.size();
      auto ret = this->value_.insert(hint, std::forward<decltype(value)>(value));
      if (this->value_.size() != sizeBefore) journalInserted(ret);
      return ret;
    }
    ///@}

    /**
     * Insert a range of values into the map.
     *
     * The source is consumed exactly once. Each entry is staged into a stable
     * value, its transaction-start state is journaled, and only then is it
     * inserted. A single-pass source can therefore never be traversed twice,
     * while existing keys still retain their values and absent keys are
     * journaled for rollback before they appear in the live map.
     * @tparam InputIt Any type of iterator.
     * @param first An iterator to the first value of the range.
     * @param last An iterator to the last value of the range.
     */
    template <class InputIt> void insert(InputIt first, InputIt last) {
      requireMutableAccess();
      // Enroll before consuming the source or allocating journal state so a
      // failure cannot leave partial undo state outside host finalization.
      markAsUsed();
      for (auto it = first; it != last; ++it) {
        // Stage one stable entry: a single-pass iterator may invalidate the
        // referenced value as soon as the source advances.
        typename boost::unordered_flat_map<Key, T, SafeHash>::init_type entry(*it);
        if (auto valueIt = this->value_.find(entry.first); valueIt != this->value_.end()) {
          this->copy_.try_emplace(entry.first, std::in_place, valueIt->second);
        } else {
          this->copy_.try_emplace(entry.first, std::nullopt);
        }
        logFrameKey(entry.first);
        this->value_.insert(std::move(entry));
      }
    }

    /**
     * Insert a list of values into the map.
     * @param ilist The list of values to insert.
     */
    void insert(std::initializer_list<
      typename boost::unordered_flat_map<Key, T, SafeHash>::value_type
    > ilist) {
      requireMutableAccess();
      for (const std::pair<Key, T>& item : ilist) {
        auto valueIt = this->value_.find(item.first);
        if (valueIt != this->value_.end()) {
          // Try to make a original copy of the value.
          this->copy_.try_emplace(item.first, std::in_place, valueIt->second);
        } else {
          // No value found, insert a empty optional.
          this->copy_.try_emplace(item.first, std::nullopt);
        }
        logFrameKey(item.first);
      }
      markAsUsed(); this->value_.insert(ilist);
    }

    /**
     * Insert a value into the map, using move with a node handle.
     * @param nh The value to insert.
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::iterator, bool>
    insert(typename boost::unordered_flat_map<Key, T, SafeHash>::init_type&& nh) {
      // Enroll and preserve the old values before fallible insertion. A
      // mutable iterator becomes an alias only if insertion returns one.
      markAsUsed();
      retainValues(copy_);
      if (!this->value_.contains(nh.first)) this->copy_.try_emplace(nh.first, std::nullopt);
      logFrameWhole();
      auto result = this->value_.insert(std::move(nh));
      rememberMutableAlias();
      noteScopedAlias(nullptr);
      return result;
    }

    /**
     * Insert a value into the map, using move with a node handle and a hint (the position before the insertion).
     * @param nh The value to insert.
     * @param hint The hint to use.
     * @return An iterator to the inserted value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint,
      typename boost::unordered_flat_map<Key, T, SafeHash>::init_type&& nh
    ) {
      requireMutableAccess();
      // Since node will be moved we can't rely on insert return as it'll be empty,
      // so we have to predict if insert will fail or not
      if (!this->value_.contains(nh.first)) {
        markAsUsed(); this->copy_.try_emplace(nh.first, std::nullopt); logFrameKey(nh.first, true);
      }
      return this->value_.insert(hint, std::move(nh));
    }

    /**
     * Insert a value into the map, or assign it if the key already exists.
     * @param k The key to insert.
     * @param obj The value to insert.
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool>
    insert_or_assign(const Key& k, const T& obj) {
      requireMutableAccess();
      if (auto valueIt = this->value_.find(k); valueIt != this->value_.end()) {
        this->copy_.try_emplace(k, std::in_place, (*valueIt).second);
      } else {
        this->copy_.try_emplace(k, std::nullopt);
      }
      markAsUsed(); logFrameKey(k); return this->value_.insert_or_assign(k, obj);
    }

    /**
     * Insert a value into the map, or assign it if the key already exists, using move.
     * @param k The key to insert.
     * @param obj The value to insert.
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool> insert_or_assign(Key&& k, T&& obj) {
      requireMutableAccess();
      if (auto valueIt = this->value_.find(k); valueIt != this->value_.end()) {
        this->copy_.try_emplace(k, std::in_place, valueIt->second);
      } else {
        this->copy_.try_emplace(k, std::nullopt);
      }
      markAsUsed(); logFrameKey(k); return this->value_.insert_or_assign(std::move(k), std::move(obj));
    }

    /**
     * Insert a value into the map, or assign it if the key already exists,
     * using a hint (the position before the insertion).
     * @param hint The hint to use.
     * @param k The key to insert.
     * @param obj The value to insert.
     * @return An iterator to the inserted value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert_or_assign(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint,
      const Key& k, const T& obj
    ) {
      requireMutableAccess();
      if (auto valueIt = this->value_.find(k); valueIt != this->value_.end()) {
        this->copy_.try_emplace(k, std::in_place, valueIt->second);
      } else {
        this->copy_.try_emplace(k, std::nullopt);
      }
      markAsUsed(); logFrameKey(k); return this->value_.insert_or_assign(hint, k, obj);
    }

    /**
     * Insert a value into the map, or assign it if the key already exists,
     * using move and a hint (the position before the insertion).
     * @param hint The hint to use.
     * @param k The key to insert.
     * @param obj The value to insert.
     * @return An iterator to the inserted value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator insert_or_assign(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint,
      Key&& k, T&& obj
    ) {
      requireMutableAccess();
      if (auto valueIt = this->value_.find(k); valueIt != this->value_.end()) {
        this->copy_.try_emplace(k, std::in_place, valueIt->second);
      } else {
        this->copy_.try_emplace(k, std::nullopt);
      }
      markAsUsed(); logFrameKey(k); return this->value_.insert_or_assign(hint, std::move(k), std::move(obj));
    }

    /**
     * Emplace a value into the map.
     * @param args The argument to build the value for insertion (not variadic! it's just one value).
     * @return A pair consisting of an iterator to the inserted value and a
     *         boolean indicating whether the insertion was successful.
     */
    template <typename... Args> std::pair<
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool
    > emplace(Args&&... args) {
      requireMutableAccess();
      // emplace is the same as insert, it doesn`t replace the value if it already exists.
      // So as there is no "copy" is the
      auto ret = this->value_.emplace(std::forward<Args>(args)...);
      if (ret.second) journalInserted(ret.first);
      markAsUsed(); return ret;
    }

    /**
     * Emplace a value into the map, using a hint (the position before the insertion).
     * @param hint The hint to use.
     * @param args The arguments to build the value for insertion.
     * @return An iterator to the inserted value.
     */
    template <typename... Args> typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator emplace_hint(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint, Args&&... args
    ) {
      requireMutableAccess();
      const auto sizeBefore = this->value_.size();
      auto ret = this->value_.emplace_hint(hint, std::forward<Args>(args)...);
      if (this->value_.size() != sizeBefore) journalInserted(ret);
      return ret;
    }

    /**
     * Try emplacing a value into the map, do nothing if key already exists.
     * @param key The key to emplace.
     * @param args The argument to build the value for emplace (not variadic! it's just one value).
     * @return A pair consisting of an iterator to the emplaced value and a
     *         boolean indicating whether the emplace was successful.
     */
    template <typename... Args> std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool>
    try_emplace(const Key& key, Args&&... args) {
      requireMutableAccess();
      auto ret = this->value_.try_emplace(key, std::forward<Args>(args)...);
      if (ret.second) journalInserted(ret.first);
      return ret;
    }

    /**
     * Try emplacing a value into the map, using move/forward on the key.
     * @param key The key to emplace.
     * @param args The argument to build the value for emplace (not variadic! it's just one value).
     * @return A pair consisting of an iterator to the emplaced value and a
     *         boolean indicating whether the emplace was successful.
     */
    template <typename... Args> std::pair<typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator, bool>
    try_emplace(Key&& key, Args&&... args) {
      requireMutableAccess();
      if (!this->value_.contains(key)) {
        this->copy_.try_emplace(key, std::nullopt);
        markAsUsed();
        logFrameKey(key, true);
      }
      return this->value_.try_emplace(std::move(key), std::forward<Args>(args)...);
    }

    /**
     * Try emplacing a value into the map, using a hint.
     * @param hint The hint to use.
     * @param key The key to emplace.
     * @param args The argument to build the value for emplace (not variadic! it's just one value).
     * @return An iterator to the emplaced value.
     */
    template <typename... Args> typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator
    try_emplace(typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint, const Key& key, Args&&... args) {
      requireMutableAccess();
      // Only copy the value if key already exists (this overload doesn't return
      // a pair so we don't know if insertion was successful)
      if (!this->value_.contains(key)) {
        markAsUsed(); this->copy_.try_emplace(key, std::nullopt); logFrameKey(key, true);
      }
      return this->value_.try_emplace(hint, key, std::forward<Args>(args)...);
    }

    /**
     * Try emplacing a value into the map, using a hint and move/forward.
     * @param hint The hint to use.
     * @param key The key to emplace.
     * @param args The argument to build the value for emplace (not variadic! it's just one value).
     * @return An iterator to the emplaced value.
     */
    template <typename... Args> typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator
    try_emplace(typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator hint, Key&& key, Args&&... args) {
      requireMutableAccess();
      // Only copy the value if key already exists (this overload doesn't return
      // a pair so we don't know if insertion was successful)
      if (!this->value_.contains(key)) {
        markAsUsed(); this->copy_.try_emplace(key, std::nullopt); logFrameKey(key, true);
      }
      return this->value_.try_emplace(hint, std::move(key), std::forward<Args>(args)...);
    }

    /**
     * Erase a value from the map. Segfaults if value is already non-existant.
     * @param pos The position of the value to erase.
     * @return An iterator to the next value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator erase(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator pos
    ) {
      requireMutableAccess();
      if (auto itValue = this->value_.find((*pos).first); itValue != this->value_.end()) {
        this->copy_.try_emplace((*itValue).first, std::in_place, (*itValue).second);
        logFrameKey((*itValue).first);
      }
      markAsUsed(); return this->value_.erase(pos); // segfaults if itValue == end() (doesn't exist), seems to be intended behaviour from std
    }

    /**
     * Erase a range of values from the map. Segfaults if any of the values are already non-existant.
     * @param first The first position to erase.
     * @param last The last position to erase.
     * @return An iterator to the next value.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator erase(
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator first,
      typename boost::unordered_flat_map<Key, T, SafeHash>::const_iterator last
    ) {
      requireMutableAccess();
      for (auto it = first; it != last; ++it) {
        if (auto itValue = this->value_.find((*it).first); itValue != this->value_.end()) {
          this->copy_.try_emplace((*itValue).first, std::in_place, (*itValue).second);
          logFrameKey((*itValue).first);
        }
      }
      markAsUsed(); return this->value_.erase(first, last);
    }

    /**
     * Erase a value from the map, using a key. Does nothing if the key is already non-existant.
     * @param key The key of the value to erase.
     * @return The number of values erased.
     */
    typename boost::unordered_flat_map<Key, T, SafeHash>::size_type erase(const Key& key) {
      requireMutableAccess();
      if (auto itValue = this->value_.find(key); itValue != this->value_.end()) {
        this->copy_.try_emplace((*itValue).first, std::in_place, (*itValue).second);
        logFrameKey((*itValue).first);
      }
      markAsUsed(); return this->value_.erase(key);
    }

    ///@{
    /**
     * Get the value with the given key.
     * @param key The key to get the value from.
     * @return A reference to the value within the key.
     * @throws std::out_of_range if key does not exist in the map.
     */
    inline T& at(const Key& key) {
      requireMutableAccess();
      const bool owned = getOwner() != nullptr;
      // Register an owned map before a journal copy can throw. Its entry is
      // transient until an alias has actually become returnable.
      if (owned) markAsUsed();
      if (auto valueIt = this->value_.find(key); valueIt != this->value_.end()) {
        this->copy_.try_emplace(key, std::in_place, (*valueIt).second);
        if (!owned) rememberMutableAlias();
      } else {
        this->copy_.try_emplace(key, std::nullopt);
      }
      if (!owned) markAsUsed();
      logFrameKey(key);
      T& result = this->value_.at(key);
      if (owned) {
        rememberMutableAlias();
        noteScopedAlias(&key);
      }
      return result;
    }
    inline const T& at(const Key& key) const { return this->value_.at(key); }
    ///@}

    ///@{
    /** Subscript/indexing operator. Creates the key if it doesn't exist. */
    T& operator[](const Key& key) {
      requireMutableAccess();
      const bool owned = getOwner() != nullptr;
      if (owned) markAsUsed();
      else rememberMutableAlias();
      if (auto valueIt = this->value_.find(key); valueIt != this->value_.end()) {
        this->copy_.try_emplace(key, std::in_place, valueIt->second);
      } else {
        this->copy_.try_emplace(key, std::nullopt);
      }
      if (!owned) markAsUsed();
      logFrameKey(key);
      T& result = this->value_[key];
      if (owned) {
        rememberMutableAlias();
        noteScopedAlias(&key);
      }
      return result;
    }
    T& operator[](Key&& key) {
      requireMutableAccess();
      const bool owned = getOwner() != nullptr;
      if (owned) markAsUsed();
      else rememberMutableAlias();
      if (auto valueIt = this->value_.find(key); valueIt != this->value_.end()) {
        this->copy_.try_emplace(key, std::in_place, valueIt->second);
      } else {
        this->copy_.try_emplace(key, std::nullopt);
      }
      if (!owned) markAsUsed();
      logFrameKey(key);
      const Key aliased(key);
      T& result = this->value_[std::move(key)];
      if (owned) {
        rememberMutableAlias();
        noteScopedAlias(&aliased);
      }
      return result;
    }
    ///@}

    /**
     * Assign one entry of a nested native map, `map[key][innerKey] = value`,
     * without exposing a mutable alias to the inner map. Under a post-legacy
     * host only that (key, innerKey) entry is journaled, so the cost does not
     * grow with the inner map. Elsewhere it is exactly the expression above.
     */
    template <typename InnerKey, typename InnerValue>
      requires std::is_same_v<T, boost::unordered_flat_map<InnerKey, InnerValue, SafeHash>>
    void assignNested(const Key& key, const InnerKey& innerKey, const InnerValue& value) {
      auto* stack = scopedStack();
      if (stack == nullptr) {
        (*this)[key][innerKey] = value;
        return;
      }
      requireMutableAccess();
      markAsUsed();
      if (!this->value_.contains(key)) {
        // A created outer entry is undone whole: erased.
        this->copy_.try_emplace(key, std::nullopt);
        logFrameKey(key, true);
        this->value_[key].insert_or_assign(innerKey, value);
        return;
      }
      std::optional<InnerValue> saved;
      {
        const auto& inner = this->value_.find(key)->second;
        if (auto current = inner.find(innerKey); current != inner.end()) saved.emplace(current->second);
      }
      if (!this->copy_.contains(key)) {
        scopedState(*stack).nested[key].try_emplace(innerKey, saved);
      }
      if (SafeAliasJournal::frameEpoch(*stack) != 0) {
        SafeAliasJournal::logUndo(*stack, [this, key, innerKey, saved] {
          auto outer = value_.find(key);
          if (outer == value_.end()) return;
          if (saved) outer->second.insert_or_assign(innerKey, *saved);
          else outer->second.erase(innerKey);
        });
      }
      this->value_.find(key)->second.insert_or_assign(innerKey, value);
    }

    ///@{
    /** Equality operator. Checks only the CURRENT value. */
    inline bool operator==(const boost::unordered_flat_map<Key, T, SafeHash>& other) const { return this->value_ == other; }
    inline bool operator==(const SafeUnorderedMap& other) const { return this->value_ == other.get(); }
    ///@}

  protected:
    void revertFramePreservingUndo() override {
      requireMutableAccess();
      for (const auto& [key, value] : copy_) {
        if (!value) value_.erase(key);
        else restoreSavedValue(key, *value);
      }
      restoreNestedJournal();
      // Keep copy_ and enrollment: a still-live alias can write without
      // another map API call before the poisoned transaction reaches root.
      registered_ = true;
    }

    void prepareCommit() override {
      requireMutableAccess();
      if (hasStandaloneBaseline()) {
        Journal baseline;
        retainValues(baseline);
        copy_.swap(baseline);
      }
    }

    void applyCommit() noexcept override {
      if (!hasStandaloneBaseline()) copy_.clear();
      scoped_.reset();
      registered_ = false;
    }

  public:
    /// Revert the value.
    void revert() override {
      this->requireMutableAccess();
      for (const auto& [key, value] : this->copy_) {
        if (value == std::nullopt) {
          this->value_.erase(key);
        } else {
          restoreSavedValue(key, *value);
        }
      }
      restoreNestedJournal();
      if (hasStandaloneBaseline()) {
        // Keys introduced since the explicit boundary have already been erased.
        for (auto it = copy_.begin(); it != copy_.end();) {
          auto current = it++;
          if (!current->second) copy_.erase(current);
        }
      } else {
        copy_.clear();
      }
      scoped_.reset();
      registered_ = false;
    }
};

#endif // SAFEUNORDEREDMAP_H
