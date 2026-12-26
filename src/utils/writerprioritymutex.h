/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef WRITERPRIORITYMUTEX_H
#define WRITERPRIORITYMUTEX_H

#include <mutex>
#include <shared_mutex>

/**
 * Shared mutex in which a waiting writer goes before readers that come later.
 * std::shared_mutex on Linux lets new readers in while a writer waits, so
 * overlapping readers can keep a writer out for as long as they keep coming.
 * Here the writer holds the gate while it waits: it only waits for the readers
 * that are already inside.
 *
 * Works with std::unique_lock and std::shared_lock. A thread must not take the
 * shared lock twice, because the second one can wait for a writer that waits
 * for the first one.
 */
class WriterPriorityMutex {
  private:
    std::mutex gate_;         ///< Held by a writer while it waits and works, and by a reader only while it enters.
    std::shared_mutex mutex_; ///< The actual lock.

  public:
    /// Lock for writing.
    void lock() {
      std::unique_lock gate(this->gate_);
      this->mutex_.lock();
      gate.release(); // Kept until unlock().
    }

    /// Unlock after writing.
    void unlock() {
      this->mutex_.unlock();
      this->gate_.unlock();
    }

    /// Lock for reading.
    void lock_shared() {
      std::scoped_lock gate(this->gate_);
      this->mutex_.lock_shared();
    }

    /// Unlock after reading.
    void unlock_shared() { this->mutex_.unlock_shared(); }
};

#endif // WRITERPRIORITYMUTEX_H
