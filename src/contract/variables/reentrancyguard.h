/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef REENTRANCY_GUARD_H
#define REENTRANCY_GUARD_H

#include "../../utils/dynamicexception.h"

/**
 * RAII object used to prevent reentrancy attacks, similar to std::unique_lock or std::shared_lock.
 * It is meant to be used within the first line of the function you want to protect against reentrancy attacks.
 * The constructor of ReentrancyGuard will check the bool and set it to true.
 * If the bool is already true, the constructor will throw an exception.
 * The destructor of ReentrancyGuard will set the bool to false.
 *
 * The guard owns exactly one lock lifetime and is intentionally non-copyable
 * and non-movable: copying the borrowed reference would let a duplicate
 * object release the lock while the original guard is still alive.
 */
class ReentrancyGuard {
  private:
    bool& lock_; ///< Reference to the mutex.

  public:
    /**
     * Constructor.
     * @param lock Reference to the mutex.
     * @throw DynamicException if the mutex is already locked.
     */
    explicit ReentrancyGuard(bool& lock) : lock_(lock) {
      if (lock_) throw DynamicException("ReentrancyGuard: reentrancy attack detected");
      lock_ = true;
    }

    /// A guard cannot be copied; one object owns one lock lifetime.
    ReentrancyGuard(const ReentrancyGuard&) = delete;
    /// A guard cannot be copy-assigned.
    ReentrancyGuard& operator=(const ReentrancyGuard&) = delete;
    /// Moving would transfer or duplicate the lock lifetime; reject it.
    ReentrancyGuard(ReentrancyGuard&&) = delete;
    /// Move-assignment is rejected for the same reason.
    ReentrancyGuard& operator=(ReentrancyGuard&&) = delete;

    /// Destructor.
    ~ReentrancyGuard() { lock_ = false; }
};

#endif  // REENTRANCY_GUARD_H
