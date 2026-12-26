/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/variables/safebytes.h"
#include "contract/variables/safevector.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace TSafeVectorBytesSinglePass {
  /// Shared state for a deliberately single-pass source. Copies of an iterator
  /// share one cursor, exactly like an istream_iterator shares its stream, so
  /// measuring the range with std::distance consumes it before it can be read.
  template <typename T> struct SinglePassState {
    std::vector<T> values;
    std::size_t cursor = 0;
    std::size_t end = 0;
    std::size_t derefs = 0;
    std::size_t throwOnDeref = static_cast<std::size_t>(-1);
  };

  /// Minimal C++23 input iterator (input_iterator_tag) over shared state.
  template <typename T> class SinglePassIt {
   public:
    using iterator_category = std::input_iterator_tag;
    using iterator_concept = std::input_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = const T*;
    using reference = const T&;

    SinglePassIt() = default;
    explicit SinglePassIt(std::shared_ptr<SinglePassState<T>> state) : state_(std::move(state)) {}

    reference operator*() const {
      if (state_->derefs >= state_->throwOnDeref) {
        throw std::runtime_error("single-pass source read failure");
      }
      ++state_->derefs;
      return state_->values.at(state_->cursor);
    }

    pointer operator->() const { return &**this; }

    SinglePassIt& operator++() {
      ++state_->cursor;
      return *this;
    }
    void operator++(int) { ++(*this); }

    bool operator==(const SinglePassIt&) const { return state_->cursor == state_->end; }

   private:
    std::shared_ptr<SinglePassState<T>> state_;
  };

  template <typename T> struct SinglePassRange {
    SinglePassIt<T> first;
    SinglePassIt<T> last;
    std::shared_ptr<SinglePassState<T>> state;
  };

  template <typename T> SinglePassRange<T> makeSinglePass(const std::vector<T>& values) {
    auto state = std::make_shared<SinglePassState<T>>();
    state->values = values;
    state->end = values.size();
    return {SinglePassIt<T>(state), SinglePassIt<T>(state), state};
  }

  static_assert(std::input_iterator<SinglePassIt<uint8_t>>);
  static_assert(std::input_iterator<SinglePassIt<int>>);
  static_assert(!std::forward_iterator<SinglePassIt<uint8_t>>);
  static_assert(!std::forward_iterator<SinglePassIt<int>>);

  TEST_CASE("Single-pass range insertion consumes the source once and undoes exactly",
            "[regression-safevector-bytes-single-pass]") {
    SECTION("SafeBytes single-pass insert at a nonzero index then revert") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      auto [first, last, state] = makeSinglePass<uint8_t>({0x10, 0x20, 0x30});
      bytes.insert(bytes.cbegin() + 1, first, last);
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x01, 0x10, 0x20, 0x30, 0x02, 0x03}));
      REQUIRE(state->derefs == 3);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes duplicate values from a single-pass source") {
      SafeBytes bytes({0x00, 0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x00, 0x01, 0x02, 0x03});
      auto [first, last, state] = makeSinglePass<uint8_t>({0x05, 0x05, 0x05});
      bytes.insert(bytes.cbegin() + 2, first, last);
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x00, 0x01, 0x05, 0x05, 0x05, 0x02, 0x03}));
      REQUIRE(state->derefs == 3);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes zero-length single-pass range is a no-op") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      auto [first, last, state] = makeSinglePass<uint8_t>({});
      bytes.insert(bytes.cbegin() + 1, first, last);
      REQUIRE(state->derefs == 0);
      REQUIRE(bytes.get() == model);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes multipass iterators still insert and revert") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      const std::vector<uint8_t> source({0xAA, 0xBB});
      bytes.insert(bytes.cbegin() + 1, source.cbegin(), source.cend());
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x01, 0xAA, 0xBB, 0x02, 0x03}));
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes insert after an earlier valid mutation still rolls back") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      bytes.push_back(0x04);
      auto [first, last, state] = makeSinglePass<uint8_t>({0x10, 0x20});
      bytes.insert(bytes.cbegin() + 2, first, last);
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x01, 0x02, 0x10, 0x20, 0x03, 0x04}));
      REQUIRE(state->derefs == 2);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes single-pass insert commits and a later revert is a no-op") {
      SafeBytes bytes({0x01, 0x02});
      auto [first, last, state] = makeSinglePass<uint8_t>({0x07, 0x08});
      bytes.insert(bytes.cbegin() + 1, first, last);
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x01, 0x07, 0x08, 0x02}));
      REQUIRE(state->derefs == 2);
      bytes.commit();
      bytes.revert();
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x01, 0x07, 0x08, 0x02}));
    }

    SECTION("SafeBytes full-operation copy path consumes a single-pass range once") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      bytes.clear();
      auto [first, last, state] = makeSinglePass<uint8_t>({0x10, 0x20});
      bytes.insert(bytes.cbegin(), first, last);
      REQUIRE(bytes.get() == std::vector<uint8_t>({0x10, 0x20}));
      REQUIRE(state->derefs == 2);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeBytes throwing source read leaves the live sequence unchanged") {
      SafeBytes bytes({0x01, 0x02, 0x03});
      const std::vector<uint8_t> model({0x01, 0x02, 0x03});
      auto state = std::make_shared<SinglePassState<uint8_t>>();
      state->values = {0x10, 0x20, 0x30};
      state->end = state->values.size();
      state->throwOnDeref = 1; // first element reads, second throws
      SinglePassIt<uint8_t> first(state);
      SinglePassIt<uint8_t> last(state);
      REQUIRE_THROWS_AS(bytes.insert(bytes.cbegin() + 1, first, last), std::runtime_error);
      REQUIRE(bytes.get() == model);
      bytes.revert();
      REQUIRE(bytes.get() == model);
    }

    SECTION("SafeVector single-pass insert at a nonzero index then revert") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      auto [first, last, state] = makeSinglePass<int>({10, 20, 30});
      vec.insert(vec.cbegin() + 1, first, last);
      REQUIRE(vec.get() == std::vector<int>({1, 10, 20, 30, 2, 3}));
      REQUIRE(state->derefs == 3);
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector duplicate values from a single-pass source") {
      SafeVector<int> vec({0, 1, 2, 3});
      const std::vector<int> model({0, 1, 2, 3});
      auto [first, last, state] = makeSinglePass<int>({5, 5, 5});
      vec.insert(vec.cbegin() + 2, first, last);
      REQUIRE(vec.get() == std::vector<int>({0, 1, 5, 5, 5, 2, 3}));
      REQUIRE(state->derefs == 3);
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector zero-length single-pass range is a no-op") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      auto [first, last, state] = makeSinglePass<int>({});
      vec.insert(vec.cbegin() + 1, first, last);
      REQUIRE(state->derefs == 0);
      REQUIRE(vec.get() == model);
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector multipass iterators still insert and revert") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      const std::vector<int> source({-1, -2});
      vec.insert(vec.cbegin() + 1, source.cbegin(), source.cend());
      REQUIRE(vec.get() == std::vector<int>({1, -1, -2, 2, 3}));
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector insert after an earlier valid mutation still rolls back") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      vec.push_back(4);
      auto [first, last, state] = makeSinglePass<int>({10, 20});
      vec.insert(vec.cbegin() + 2, first, last);
      REQUIRE(vec.get() == std::vector<int>({1, 2, 10, 20, 3, 4}));
      REQUIRE(state->derefs == 2);
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector single-pass insert commits and a later revert is a no-op") {
      SafeVector<int> vec({1, 2});
      auto [first, last, state] = makeSinglePass<int>({7, 8});
      vec.insert(vec.cbegin() + 1, first, last);
      REQUIRE(vec.get() == std::vector<int>({1, 7, 8, 2}));
      REQUIRE(state->derefs == 2);
      vec.commit();
      vec.revert();
      REQUIRE(vec.get() == std::vector<int>({1, 7, 8, 2}));
    }

    SECTION("SafeVector full-operation copy path consumes a single-pass range once") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      vec.clear();
      auto [first, last, state] = makeSinglePass<int>({10, 20});
      vec.insert(vec.cbegin(), first, last);
      REQUIRE(vec.get() == std::vector<int>({10, 20}));
      REQUIRE(state->derefs == 2);
      vec.revert();
      REQUIRE(vec.get() == model);
    }

    SECTION("SafeVector throwing source read leaves the live sequence unchanged") {
      SafeVector<int> vec({1, 2, 3});
      const std::vector<int> model({1, 2, 3});
      auto state = std::make_shared<SinglePassState<int>>();
      state->values = {10, 20, 30};
      state->end = state->values.size();
      state->throwOnDeref = 1;
      SinglePassIt<int> first(state);
      SinglePassIt<int> last(state);
      REQUIRE_THROWS_AS(vec.insert(vec.cbegin() + 1, first, last), std::runtime_error);
      REQUIRE(vec.get() == model);
      vec.revert();
      REQUIRE(vec.get() == model);
    }
  }
}
