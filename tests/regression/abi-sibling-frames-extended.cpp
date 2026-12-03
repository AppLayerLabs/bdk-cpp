#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// Extension: recursive 128-frame, aliasing-budget and parent-container
// cells for explicit FixedArray sibling frames. Inputs are literal words.

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

Bytes chars(const std::string& value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < value.size(); ++i) result[i] = static_cast<uint8_t>(value[i]);
  return result;
}

void append(Bytes& target, const Bytes& part) { target.insert(target.end(), part.begin(), part.end()); }

std::string text(const Bytes& data) { return std::string(data.begin(), data.end()); }

using Strings = ABI::FixedArray<std::string, 2>;

// Depth explicit one-element FixedArray wrappers around Leaf.
template <typename Leaf, size_t Depth> struct Wrapped {
  using type = ABI::FixedArray<typename Wrapped<Leaf, Depth - 1>::type, 1>;
};
template <typename Leaf> struct Wrapped<Leaf, 0> { using type = Leaf; };

// The innermost value, reached without a deep recursive operator==.
template <typename Leaf, size_t Depth>
const Leaf& leafOf(const typename Wrapped<Leaf, Depth>::type& value) {
  if constexpr (Depth == 0) return value;
  else return leafOf<Leaf, Depth - 1>(value.values[0]);
}

// Root offset word plus one 0x20 head per wrapper: each wrapper body holds a
// single relative offset to the next body, which starts one word later.
Bytes wrapperHeads(size_t wrappers) {
  Bytes result;
  for (size_t i = 0; i <= wrappers; ++i) append(result, word(0x20));
  return result;
}

std::string containedOuter() {
  Bytes data = word(32);
  append(data, chars("Z"));
  return text(data);
}
std::string containedInner() { return text(chars("Z")); }

// A FixedArray<string,2> body whose element 1 frame lies inside element 0's.
Bytes containedStringsBody() {
  Bytes result = word(0x40);
  append(result, word(0x60));
  append(result, word(64));
  append(result, word(32));
  append(result, chars("Z"));
  return result;
}

template <typename T> T at(const Bytes& data, int64_t height) {
  return std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(data, height));
}

} // namespace

TEST_CASE("Recursive FixedArray frames keep the 128-visit limit and check siblings at the deepest frame",
          "[regression][abi-sibling-frames]") {
  // decodeData's outermost visit is depth 1, so 127 FixedArray levels put
  // the string at visit depth 128, the deepest accepted frame.
  using Deepest = Wrapped<std::string, 127>::type;
  using TooDeep = Wrapped<std::string, 128>::type;
  Bytes deepest = wrapperHeads(127);
  append(deepest, word(1));
  append(deepest, chars("A"));
  Bytes tooDeep = wrapperHeads(128);
  append(tooDeep, word(1));
  append(tooDeep, chars("A"));

  // 126 wrappers around FixedArray<string,2> also place both strings at the
  // deepest accepted visit depth; their frames overlap.
  using DeepStrings = Wrapped<Strings, 126>::type;
  Bytes deepOverlap = wrapperHeads(126);
  append(deepOverlap, containedStringsBody());
  const Strings historical{containedOuter(), containedInner()};

  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    const Deepest decoded = at<Deepest>(deepest, height);
    REQUIRE(leafOf<std::string, 127>(decoded) == "A");
    REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<TooDeep>(tooDeep, height)),
                        "ABI nesting budget exceeded");
  }
  const DeepStrings decodedOverlap = at<DeepStrings>(deepOverlap, 10);
  REQUIRE(leafOf<Strings, 126>(decodedOverlap) == historical);
  REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<DeepStrings>(deepOverlap, 11)),
                      "ABI sibling element frames overlap");
}

TEST_CASE("Exact FixedArray aliases stay bounded by the cumulative budget at heights 10 and 11",
          "[regression][abi-sibling-frames]") {
  // FixedArray<FixedArray<string,32>,32>: all 32 outer offsets alias one
  // inner array, whose 32 offsets alias one 1024-byte string. The 3136-byte
  // input would copy 1 MiB; every alias is an exact equal frame, so only the
  // existing cumulative budget can and must reject it.
  using Inner = ABI::FixedArray<std::string, 32>;
  using Outer = ABI::FixedArray<Inner, 32>;
  Bytes input = word(0x20);
  for (size_t i = 0; i < 32; ++i) append(input, word(32 * 32));
  for (size_t i = 0; i < 32; ++i) append(input, word(32 * 32));
  append(input, word(1024));
  input.insert(input.end(), 1024, 0x41);
  REQUIRE(input.size() == 3136);
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<Outer>(input, height)),
                        "ABI cumulative decode budget exceeded");
  }
  // A 4x4 shape of the same exact aliases, with a one-byte string, stays
  // within budget and decodes at both heights.
  using SmallInner = ABI::FixedArray<std::string, 4>;
  using SmallOuter = ABI::FixedArray<SmallInner, 4>;
  Bytes small = word(0x20);
  for (size_t i = 0; i < 4; ++i) append(small, word(4 * 32));
  for (size_t i = 0; i < 4; ++i) append(small, word(4 * 32));
  append(small, word(1));
  append(small, chars("A"));
  REQUIRE(small.size() == 352);
  SmallInner inner;
  for (auto& value : inner.values) value = "A";
  SmallOuter outer;
  for (auto& value : outer.values) value = inner;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    REQUIRE(at<SmallOuter>(small, height) == outer);
  }
}

TEST_CASE("FixedArray sibling overlap is rejected through vector and argument parents from height 11",
          "[regression][abi-sibling-frames]") {
  const Strings historical{containedOuter(), containedInner()};
  SECTION("inside a dynamic vector element") {
    Bytes wire = word(0x20);
    append(wire, word(1));
    append(wire, word(0x20));
    append(wire, containedStringsBody());
    const std::vector<Strings> expected{historical};
    REQUIRE(at<std::vector<Strings>>(wire, 10) == expected);
    REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<std::vector<Strings>>(wire, 11)),
                        "ABI sibling element frames overlap");
  }
  SECTION("as an argument followed by a static scalar") {
    Bytes wire = word(0x40);
    append(wire, word(7));
    append(wire, containedStringsBody());
    const auto decoded = ABI::Decoder::decodeDataAtHeight<Strings, uint256_t>(wire, 10);
    REQUIRE(std::get<0>(decoded) == historical);
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
    REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<Strings, uint256_t>(wire, 11)),
                        "ABI sibling element frames overlap");
  }
}
