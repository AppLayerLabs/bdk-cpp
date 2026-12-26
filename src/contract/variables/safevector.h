/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef SAFEVECTOR_H
#define SAFEVECTOR_H

#include <iterator>
#include <stack>
#include <tuple>
#include <type_traits>
#include <vector>

#include "safebase.h"

/**
 * Safe wrapper for `std::vector`.
 * This class employs a `std::map` for temporary storage of changes to the vector,
 * ensuring efficient memory usage without necessitating a full vector copy or
 * initializing an entire vector of nullptrs for each access.
 * `std::map` is preferred over `boost::unordered_flat_map` due to its inherent ordering.
 * This allows safe and efficient access to indices within the current size of the vector.
 * Additionally, ordered iteration over newly accessed keys and prior keys is required.
 * For instance, with a vector of size 10, accessing indices 3, 5, 7, 10, 11, 12, 13 should
 * allow for sequential iteration over those exact indices when committing.
 * Trying to access elements out of bounds will throw an exception.
 * @tparam T Defines the type of the vector elements.
 * @see SafeBase
 */
template <typename T> class SafeVector : public SafeBase {
  private:
    /**
     * Enum for partial vector modifying operations, used by the undo structure.
     * Full operations are not included since doing any of them disables the
     * use of the undo stack from that point until commit/revert.
     * NOTE: RESIZE can be either partial or total - resize(0) = clear(), every other size (for now) is considered partial
     */
    enum VectorOp {
      AT, OPERATOR_BRACKETS, FRONT, BACK, INSERT, EMPLACE, ERASE, INSERT_BULK, ERASE_BULK,
      PUSH_BACK, EMPLACE_BACK, POP_BACK, RESIZE_MORE, RESIZE_LESS
    };

    /// Helper alias for the undo operation structure (operation made, in which index, optionally which quantity, and one or more old values).
    using UndoOp = std::tuple<VectorOp, std::size_t, std::size_t, std::vector<T>>;

    std::vector<T> value_; ///< Current ("original") value.
    std::unique_ptr<std::vector<T>> copy_; ///< Full copy of the current value.
    std::unique_ptr<std::stack<UndoOp, std::vector<UndoOp>>> undo_; ///< Undo stack of the current value.

    /// Apply one recorded inverse operation to a target sequence.
    static void applyUndoOp(std::vector<T>& target, const UndoOp& op) {
      const auto& [opType, index, quantity, oldVals] = op;
      switch (opType) {
        case AT: target.at(index) = oldVals[0]; break;
        case OPERATOR_BRACKETS: target[index] = oldVals[0]; break;
        case FRONT: target.at(0) = oldVals[0]; break;
        case BACK: target.at(target.size() - 1) = oldVals[0]; break;
        case INSERT:
        case EMPLACE: target.erase(target.begin() + index); break;
        case ERASE: target.insert(target.begin() + index, oldVals[0]); break;
        case INSERT_BULK:
          for (std::size_t i = 0; i < quantity; i++) {
            target.erase(target.begin() + index);
          }
          break;
        case ERASE_BULK:
          for (std::size_t i = 0; i < quantity; i++) {
            target.insert(target.begin() + index + i, oldVals[i]);
          }
          break;
        case PUSH_BACK:
        case EMPLACE_BACK: target.pop_back(); break;
        case POP_BACK: target.push_back(oldVals[0]); break;
        // For resize(), treat index as quantity
        case RESIZE_MORE:
          for (std::size_t i = 0; i < index; i++) target.pop_back(); break;
        case RESIZE_LESS:
          for (std::size_t i = 0; i < index; i++) target.push_back(oldVals[i]); break;
        default:
          // Do nothing, for completeness
          break;
      }
    }

    /// Undo all changes in the undo stack on top of the current value.
    void processUndoStack() {
      while (!this->undo_->empty()) {
        applyUndoOp(this->value_, this->undo_->top());
        this->undo_->pop();
      }
    }

    /**
     * Take the full-operation snapshot of the pre-scope value. Any pending
     * partial undo records are folded into the snapshot first, so a later
     * revert() cannot replay them a second time.
     */
    void snapshotForFullOperation() {
      if (this->copy_ != nullptr) return;
      auto snapshot = std::make_unique<std::vector<T>>(this->value_);
      if (this->undo_ != nullptr && !this->undo_->empty()) {
        // Copy the records before replaying them: a throwing replay must leave
        // the live undo stack untouched so the class state stays consistent.
        auto pending = *this->undo_;
        while (!pending.empty()) {
          applyUndoOp(*snapshot, pending.top());
          pending.pop();
        }
      }
      this->copy_ = std::move(snapshot);
      this->undo_ = nullptr;
    }

    /**
     * Push a prepared inverse record, then run a mutation whose std::vector
     * operation provides the strong guarantee: push_back, emplace_back,
     * pop_back, and length_error/allocation failures detected before any
     * element is touched leave the live sequence unchanged. If the mutation
     * throws, the record is discarded so revert() never replays an operation
     * that did not take effect, and earlier valid records still roll back.
     */
    template <class Fn> decltype(auto) mutateWithUndo(UndoOp op, Fn&& fn) {
      if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
      this->undo_->push(std::move(op));
      try {
        return fn();
      } catch (...) {
        this->undo_->pop();
        throw;
      }
    }

    /**
     * Run a mutation whose std::vector operation only guarantees the basic
     * exception guarantee (middle insert/emplace/erase, bulk insert/erase and
     * resize may move or assign existing elements before throwing). The
     * pre-mutation sequence is snapshotted first; if the mutation or the
     * recording push throws, the snapshot is swapped back so the live sequence
     * and the surviving undo records stay mutually consistent. The swap is
     * noexcept, so no second exception escapes. A snapshot copy failure happens
     * before any mutation and propagates without touching the undo records.
     */
    template <class Fn> decltype(auto) mutateWithSnapshot(UndoOp op, Fn&& fn) {
      std::vector<T> pre = this->value_;
      try {
        if constexpr (std::is_void_v<std::invoke_result_t<Fn&>>) {
          fn();
          if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
          this->undo_->push(std::move(op));
        } else {
          decltype(auto) result = fn();
          if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
          this->undo_->push(std::move(op));
          return result;
        }
      } catch (...) {
        this->value_.swap(pre);
        throw;
      }
    }

  public:
    /**
     * Constructor with owner.
     * @param owner The owner of the variable.
     * @param vec (optional) A vector of T to use during construction. Defaults to an empty vector.
     */
    explicit SafeVector(DynamicContract* owner, const std::vector<T>& vec = {})
      : SafeBase(owner), value_(vec), copy_(nullptr), undo_(nullptr) {}

    /**
     * Empty constructor.
     * @param vec (optional) A vector of T to use during construction. Defaults to an empty vector.
     */
    explicit SafeVector(const std::vector<T>& vec = {}) : SafeBase(nullptr), value_(vec), copy_(nullptr), undo_(nullptr) {}

    /**
     * Constructor with repeating value.
     * @param count The number of copies to make.
     * @param value The value to copy.
     */
    SafeVector(std::size_t count, const T& value) :
      SafeBase(nullptr), value_(count, value), copy_(nullptr), undo_(nullptr) {}

    /**
     * Constructor with empty repeating value.
     * @param count The number of empty values to make.
     */
    explicit SafeVector(std::size_t count) : SafeBase(nullptr), value_(count), copy_(nullptr), undo_(nullptr) {}

    /**
     * Constructor with iterators.
     * @tparam InputIt Any iterator type.
     * @param first An iterator to the first value.
     * @param last An iterator to the last value.
     */
    template<class InputIt> SafeVector(InputIt first, InputIt last)
      : SafeBase(nullptr), value_(first, last), copy_(nullptr), undo_(nullptr) {}

    /**
     * Constructor with initializer list.
     * @param init The initializer list to use.
     */
    SafeVector(std::initializer_list<T> init)
      : SafeBase(nullptr), value_(init), copy_(nullptr), undo_(nullptr) {}

    /// Copy constructor. Only copies the CURRENT value.
    SafeVector(const SafeVector& other) : SafeBase(nullptr), value_(other.value_), copy_(nullptr), undo_(nullptr) {}

    /// Get the inner vector (for const functions).
    inline const std::vector<T>& get() const { return this->value_; }

    /**
     * Replace the contents of the vector with copies of a value.
     * @param count The number of copies to make.
     * @param value The value to copy.
     */
    inline void assign(std::size_t count, const T& value) {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_.assign(count, value);
    }

    /**
     * Replace the contents of the vector with elements from the input range [first, last).
     * @tparam InputIt A type of iterator to the element.
     * @param first An iterator to the first element.
     * @param last An iterator to the last element.
     */
    template<class InputIt> inline void assign(InputIt first, InputIt last) {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_.assign(first, last);
    }

    /**
     * Replace the contents with elements from an initializer list.
     * @param ilist The initializer list to use.
     */
    inline void assign(const std::initializer_list<T>& ilist) {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_.assign(ilist);
    }

    ///@{
    /**
     * Access a specified element of the vector.
     * @param pos The position of the index to access.
     * @return The element at the given index.
     * @throws std::out_of_range if pos is bigger than the vector's size.
     */
    inline T& at(std::size_t pos) {
      requireMutableAccess();
      T& ret = this->value_.at(pos);
      if (this->copy_ == nullptr) {
        if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
        this->undo_->emplace(VectorOp::AT, pos, 1, std::vector<T>{this->value_.at(pos)});
      }
      markAsUsed(); return ret;
    }
    inline const T& at(std::size_t pos) const { return this->value_.at(pos); }
    ///@}

    ///@{
    /**
     * Access a specified element of the vector (without bounds checking).
     * @param pos The position of the index to access.
     * @return The element at the given index.
     */
    inline T& operator[](std::size_t pos) {
      requireMutableAccess();
      if (this->copy_ == nullptr) {
        if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
        this->undo_->emplace(VectorOp::OPERATOR_BRACKETS, pos, 1, std::vector<T>{this->value_[pos]});
      }
      markAsUsed(); return this->value_[pos];
    }
    inline const T& operator[](std::size_t pos) const { return this->value_[pos]; }
    ///@}

    ///@{
    /** Access the first element of the vector. */
    inline T& front() {
      requireMutableAccess();
      if (this->copy_ == nullptr) {
        if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
        this->undo_->emplace(VectorOp::FRONT, 0, 1, std::vector<T>{this->value_.at(0)});
      }
      markAsUsed(); return this->value_.front();
    }
    inline const T& front() const { return this->value_.front(); }
    ///@}

    ///@{
    /** Access the last element of the vector. */
    inline T& back() {
      requireMutableAccess();
      if (this->copy_ == nullptr) {
        if (this->undo_ == nullptr) this->undo_ = std::make_unique<std::stack<UndoOp, std::vector<UndoOp>>>();
        this->undo_->emplace(VectorOp::BACK, this->value_.size() - 1, 1, std::vector<T>{this->value_.at(this->value_.size() - 1)});
      }
      markAsUsed(); return this->value_.back();
    }
    inline const T& back() const { return this->value_.back(); }
    ///@}

    /// Get a pointer to the underlying array serving as element storage.
    inline const T* data() const { return this->value_.data(); }

    /// Get an iterator to the beginning of the vector.
    inline typename std::vector<T>::const_iterator cbegin() const { return this->value_.cbegin(); }

    /// Get an iterator to the end of the vector.
    inline typename std::vector<T>::const_iterator cend() const { return this->value_.cend(); }

    /// Get a reverse iterator to the beginning of the vector.
    inline typename std::vector<T>::const_reverse_iterator crbegin() const { return this->value_.crbegin(); }

    /// Get a reverse iterator to the end of the vector.
    inline typename std::vector<T>::const_reverse_iterator crend() const { return this->value_.crend(); }

    /// Check if the vector is empty.
    inline bool empty() const { return this->value_.empty(); }

    /// Get the vector's current size.
    inline std::size_t size() const { return this->value_.size(); }

    /// Get the vector's maximum size.
    inline std::size_t max_size() const { return this->value_.max_size(); }

    /**
     * Reserve space for a new cap of items in the vector, if the new cap is
     * greater than current capacity.
     * Does NOT change the vector's size or contents, therefore we don't
     * consider it for a copy or undo operation.
     * @param new_cap The new cap for the vector.
     */
    inline void reserve(std::size_t new_cap) { markAsUsed(); this->value_.reserve(new_cap); }

    /// Get the number of items the vector has currently allocated space for.
    inline std::size_t capacity() const { return this->value_.capacity(); }

    /**
     * Reduce unused capacity on the vector to fit the current size.
     * Does NOT change the vector's size or contents, therefore we don't
     * consider it for a copy or undo operation.
     */
    inline void shrink_to_fit() { markAsUsed(); this->value_.shrink_to_fit(); }

    /// Clear the vector.
    inline void clear() {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_.clear();
    }

    /**
     * Insert an element into the vector.
     * @param pos The position to insert.
     * @param value The element to insert.
     * @return An iterator to the element that was inserted.
     */
    typename std::vector<T>::const_iterator insert(typename std::vector<T>::const_iterator pos, const T& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT, index, 1, std::vector<T>()),
          [&]() { return this->value_.insert(pos, value); });
      }
      return this->value_.insert(pos, value);
    }

    /**
     * Insert an element into the vector, using move.
     * @param pos The position to insert.
     * @param value The element to insert.
     * @return An iterator to the element that was inserted.
     */
    typename std::vector<T>::const_iterator insert(typename std::vector<T>::const_iterator pos, T&& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT, index, 1, std::vector<T>()),
          [&]() { return this->value_.insert(pos, std::move(value)); });
      }
      return this->value_.insert(pos, std::move(value));
    }

    /**
     * Insert a repeated number of the same element into the vector.
     * @param pos The position to insert.
     * @param count The number of times to insert.
     * @param value The element to insert.
     * @return An iterator to the first element that was inserted.
     */
    typename std::vector<T>::const_iterator insert(typename std::vector<T>::const_iterator pos, std::size_t count, const T& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT_BULK, index, count, std::vector<T>()),
          [&]() { return this->value_.insert(pos, count, value); });
      }
      return this->value_.insert(pos, count, value);
    }

    /**
     * Insert a range of elements into the vector using iterators.
     * @param pos The position to insert.
     * @param first An iterator to the first value.
     * @param last An iterator to the last value.
     * @return An iterator to the first element that was inserted.
     */
    template<class InputIt> requires std::input_iterator<InputIt> typename std::vector<T>::const_iterator insert(
      typename std::vector<T>::const_iterator pos, InputIt first, InputIt last
    ) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        if constexpr (std::forward_iterator<InputIt>) {
          // Multipass range: measuring then inserting reads the range twice,
          // which is valid for forward/random-access iterators.
          std::size_t diff = std::distance(first, last);
          return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT_BULK, index, diff, std::vector<T>()),
            [&]() { return this->value_.insert(pos, first, last); });
        } else {
          // Single-pass range: std::distance(first, last) would consume the
          // shared source before vector::insert reads it, so materialize the
          // supplied range exactly once and insert from that buffer. The undo
          // quantity is the actual number of elements inserted.
          std::vector<T> buffer(first, last);
          std::size_t diff = buffer.size();
          return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT_BULK, index, diff, std::vector<T>()),
            [&]() { return this->value_.insert(pos, buffer.cbegin(), buffer.cend()); });
        }
      }
      return this->value_.insert(pos, first, last);
    }

    /**
     * Insert a list of elements into the vector.
     * @param pos The position to insert.
     * @param ilist The list of elements to insert.
     * @return An iterator to the first element that was inserted.
     */
    typename std::vector<T>::const_iterator insert(typename std::vector<T>::const_iterator pos, std::initializer_list<T> ilist) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::INSERT_BULK, index, ilist.size(), std::vector<T>()),
          [&]() { return this->value_.insert(pos, ilist); });
      }
      return this->value_.insert(pos, ilist);
    }

    /**
     * Emplace (construct in-place) an element into the vector.
     * @param pos The position to emplace.
     * @param args The element to emplace.
     * @return An iterator to the element that was emplaced.
     */
    template <class... Args> typename std::vector<T>::const_iterator emplace(typename std::vector<T>::const_iterator pos, Args&&... args) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::EMPLACE, index, 1, std::vector<T>()),
          [&]() { return this->value_.emplace(pos, args...); });
      }
      return this->value_.emplace(pos, args...);
    }

    /**
     * Erase an element from the vector.
     * @param pos The index of the element to erase.
     * @return An iterator to the element after the removed one.
     */
    typename std::vector<T>::const_iterator erase(typename std::vector<T>::const_iterator pos) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), pos);
        return this->mutateWithSnapshot(UndoOp(VectorOp::ERASE, index, 1, std::vector<T>{this->value_.at(index)}),
          [&]() { return this->value_.erase(pos); });
      }
      return this->value_.erase(pos);
    }

    /**
     * Erase a range of elements from the vector.
     * @param first An iterator to the first value.
     * @param last An iterator to the last value.
     * @return An iterator to the element after the last removed one.
     */
    typename std::vector<T>::const_iterator erase(
      typename std::vector<T>::const_iterator first, typename std::vector<T>::const_iterator last
    ) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        std::size_t index = std::distance(this->value_.cbegin(), first);
        std::size_t diff = std::distance(first, last);
        std::vector<T> oldVals = std::vector<T>(first, last);
        return this->mutateWithSnapshot(UndoOp(VectorOp::ERASE_BULK, index, diff, std::move(oldVals)),
          [&]() { return this->value_.erase(first, last); });
      }
      return this->value_.erase(first, last);
    }

    /**
     * Append an element to the end of the vector.
     * @param value The value to append.
     */
    void push_back(const T& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        this->mutateWithUndo(UndoOp(VectorOp::PUSH_BACK, 0, 0, std::vector<T>()),
          [&]() { this->value_.push_back(value); });
        return;
      }
      this->value_.push_back(value);
    }

    /**
     * Append an element to the end of the vector, using move.
     * @param value The value to append.
     */
    void push_back(T&& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        this->mutateWithUndo(UndoOp(VectorOp::PUSH_BACK, 0, 0, std::vector<T>()),
          [&]() { this->value_.push_back(std::move(value)); });
        return;
      }
      this->value_.push_back(std::move(value));
    }

    /**
     * Emplace an element at the end of the vector.
     * @param value The value to emplace.
     */
    T& emplace_back(T&& value) {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        return this->mutateWithUndo(UndoOp(VectorOp::EMPLACE_BACK, 0, 0, std::vector<T>()),
          [&]() -> T& { return this->value_.emplace_back(value); });
      }
      return this->value_.emplace_back(value);
    }

    /// Erase the element at the end of the vector.
    void pop_back() {
      requireMutableAccess();
      markAsUsed();
      if (this->copy_ == nullptr) {
        this->mutateWithUndo(UndoOp(VectorOp::POP_BACK, 0, 0, std::vector<T>{this->value_.back()}),
          [&]() { this->value_.pop_back(); });
        return;
      }
      this->value_.pop_back();
    }

    /**
     * Resize the vector to hold a given number of elements.
     * Default-constructed elements are appended.
     * @param count The number of items for the new size.
     */
    void resize(std::size_t count) {
      requireMutableAccess();
      markAsUsed();
      if (count == 0) { // Treat as full operation if resize(0), otherwise treat as partial
        this->snapshotForFullOperation();
        this->value_.resize(count);
        return;
      }
      if (this->copy_ != nullptr || count == this->value_.size()) {
        this->value_.resize(count);
        return;
      }
      VectorOp vecOp; // RESIZE_MORE (will be bigger) or RESIZE_LESS (will be smaller)
      std::size_t diff = 0; // Size difference between old and new vector
      std::vector<T> vals = {}; // Old values from before the operation
      if (count > this->value_.size()) {
        vecOp = VectorOp::RESIZE_MORE;
        diff = count - this->value_.size();
      } else {
        vecOp = VectorOp::RESIZE_LESS;
        diff = this->value_.size() - count;
        vals = std::vector<T>(this->value_.end() - diff, this->value_.end());
      }
      this->mutateWithSnapshot(UndoOp(vecOp, diff, 0, std::move(vals)), [&]() { this->value_.resize(count); });
    }

    /**
     * Resize the vector to hold a given number of elements.
     * If new size is bigger, new elements are appended and initialized.
     * @param count The number of items for the new size.
     * @param value The value to append and initialize.
     */
    void resize(std::size_t count, const T& value) {
      requireMutableAccess();
      markAsUsed();
      if (count == 0) { // Treat as full operation if resize(0), otherwise treat as partial
        this->snapshotForFullOperation();
        this->value_.resize(count, value);
        return;
      }
      if (this->copy_ != nullptr || count == this->value_.size()) {
        this->value_.resize(count, value);
        return;
      }
      VectorOp vecOp; // RESIZE_MORE (will be bigger) or RESIZE_LESS (will be smaller)
      std::size_t diff = 0; // Size difference between old and new vector
      std::vector<T> vals = {}; // Old values from before the operation
      if (count > this->value_.size()) {
        vecOp = VectorOp::RESIZE_MORE;
        diff = count - this->value_.size();
      } else {
        vecOp = VectorOp::RESIZE_LESS;
        diff = this->value_.size() - count;
        vals = std::vector<T>(this->value_.end() - diff, this->value_.end());
      }
      this->mutateWithSnapshot(UndoOp(vecOp, diff, 0, std::move(vals)), [&]() { this->value_.resize(count, value); });
    }

    ///@{
    /**
     * Assignment operator. Assigns only the CURRENT value.
     * @param other The new value to assign.
     */
    inline SafeVector& operator=(const std::vector<T>& other) {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_ = other; return *this;
    }
    inline SafeVector& operator=(const SafeVector<T>& other) {
      requireMutableAccess();
      this->snapshotForFullOperation();
      markAsUsed(); this->value_ = other.get(); return *this;
    }
    ///@}

    ///@{
    /**
     * Equality operator. Checks only the CURRENT value.
     * @param other The value to check against.
     */
    inline bool operator==(const std::vector<T>& other) const { return (this->value_ == other); }
    inline bool operator==(const SafeVector<T>& other) const { return (this->value_ == other.get()); }
    ///@}

    /// Commit the value.
  private:
    void applyCommit() noexcept override { this->copy_ = nullptr; this->undo_ = nullptr; this->registered_ = false; }

  public:
    /// Revert the value.
    void revert() override {
      this->requireMutableAccess();
      if (this->copy_ != nullptr) this->value_ = *this->copy_;
      if (this->undo_ != nullptr && !this->undo_->empty()) this->processUndoStack();
      this->copy_ = nullptr; this->undo_ = nullptr; this->registered_ = false;
    }
};

#endif /// SAFEVECTOR_H
