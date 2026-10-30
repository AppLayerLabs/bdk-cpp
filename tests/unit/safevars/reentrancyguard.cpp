/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include <type_traits>

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/reentrancyguard.h"

namespace TReentrancyGuard {
  // Copy/move lifetime oracle. The overlapping-copy attempt is only
  // instantiated when the guard type is copy-constructible, so this exact file
  // compiles in both the baseline (implicitly copyable) and the current
  // (non-copyable) tree. On the baseline, destroying the duplicate guard clears
  // the shared lock while the original guard lifetime is still active, which
  // fails the runtime assertion. On the current tree the discarded branch is
  // not instantiated, and the else-branch static assertions prove the guard is
  // neither copyable nor movable at compile time.
  template <typename T>
  void copyLifetimeOracle(bool& lock) {
    if constexpr (std::is_copy_constructible_v<T>) {
      T first(lock);
      REQUIRE(lock == true);
      {
        T second(first);  // Baseline: duplicate borrows the same bool reference.
        REQUIRE(lock == true);
      }
      // Baseline: the duplicate's destructor already released the lock while
      // `first` is still alive, so the guard no longer protects its lifetime.
      REQUIRE(lock == true);
    } else {
      static_assert(!std::is_copy_constructible_v<T>, "guard must not be copy-constructible");
      static_assert(!std::is_move_constructible_v<T>, "guard must not be move-constructible");
      static_assert(!std::is_copy_assignable_v<T>, "guard must not be copy-assignable");
      static_assert(!std::is_move_assignable_v<T>, "guard must not be move-assignable");
    }
  }

  TEST_CASE("ReentrancyGuard class", "[unit][safevars][reentrancyguard]") {
    SECTION("Direct stack construction and nested rejection") {
      bool lock = false;
      {
        ReentrancyGuard guard(lock);
        REQUIRE(lock == true);
        REQUIRE_THROWS_AS(ReentrancyGuard(lock), DynamicException);
        REQUIRE(lock == true);
      }
      REQUIRE(lock == false);

      // A normal lexical scope exit releases the lock exactly once and permits
      // the next independent acquisition.
      {
        ReentrancyGuard guard(lock);
        REQUIRE(lock == true);
      }
      REQUIRE(lock == false);
    }

    SECTION("Exceptional scope exit unlocks exactly once") {
      bool lock = false;
      try {
        ReentrancyGuard guard(lock);
        REQUIRE(lock == true);
        throw DynamicException("ReentrancyGuard test unwind");
      } catch (const DynamicException&) {
        // Unwinding must run the guard destructor exactly once.
      }
      REQUIRE(lock == false);

      {
        ReentrancyGuard guard(lock);
        REQUIRE(lock == true);
      }
      REQUIRE(lock == false);
    }
  }

  TEST_CASE("ReentrancyGuard copy lifetime regression", "[reentrancyguard-copy-lifetime]") {
    bool lock = false;
    copyLifetimeOracle<ReentrancyGuard>(lock);
    REQUIRE(lock == false);
  }
}
