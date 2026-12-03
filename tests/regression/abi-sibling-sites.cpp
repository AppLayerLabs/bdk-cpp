#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// The
// strict height-11 sibling-frame rule at every offset-addressed sibling site
// beyond the explicit FixedArray: std::vector<dynamic>, the historical
// counted std::array<dynamic,N> body, dynamic members of a dynamic tuple, and
// the top-level argument list. At height 11 each sibling element owns one
// contiguous frame, from its validated offset to the furthest byte its
// decoder consumed. Partial overlap, containment, interleaved tails with no
// shared byte, and one nested tail shared by siblings with different heads
// are rejected. Exact whole-element aliases, out-of-order and gapped tails,
// zero-byte children and head-only static members stay accepted. Height 10
// is the last legacy height: its results and visit/work/byte accounting must
// not change. Every decoder input below is written from literal 32-byte
// words; the encoder is only used for the canonical round trips.

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

// A left-aligned string data word.
Bytes chars(const std::string& value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < value.size(); ++i) result[i] = static_cast<uint8_t>(value[i]);
  return result;
}

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

std::string text(const Bytes& data) { return std::string(data.begin(), data.end()); }

using Pair = std::tuple<uint256_t, std::string>;
using Empty = ABI::FixedArray<std::string, 0>;
using StrVec = std::vector<std::string>;
using PairVec = std::vector<Pair>;
using EmptyVec = std::vector<Empty>;
using StrArr = std::array<std::string, 2>;
using PairArr = std::array<Pair, 2>;
using EmptyArr = std::array<Empty, 2>;
using StrTuple = std::tuple<std::string, std::string>;
using PairTuple = std::tuple<Pair, Pair>;
using EmptyTuple = std::tuple<Empty, Empty>;
using EmptyStrTuple = std::tuple<Empty, std::string>;
using Pairs = ABI::FixedArray<Pair, 2>;
using Validation = ABI::Decoder::TailValidation;

const std::string overlapMessage = "ABI sibling element frames overlap";

template <typename... Args> std::tuple<Args...> args(const Bytes& data, int64_t height) {
  return ABI::Decoder::decodeDataAtHeight<Args...>(data, height);
}

template <typename T> T at(const Bytes& data, int64_t height) {
  return std::get<0>(args<T>(data, height));
}

// Height 11 and the default complete-word decoder both reject the input
// with the sibling-frame diagnostic, not with some other length error.
template <typename... Args> void rejectsFrom11(const Bytes& data) {
  REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<Args...>(data, 11)), overlapMessage);
  REQUIRE_THROWS_WITH((ABI::Decoder::decodeData<Args...>(data)), overlapMessage);
}

// Shared string bodies, relative to the first sibling offset base B.
// canonical: B+0x40 "A", B+0x80 "BC".
// contained: element 0 is a 64-byte string at B+0x40; element 1 starts at
//   B+0x60, inside it, reads element 0's first data word as a 32-byte length
//   and ends with it at B+0xa0.
// partial: element 0 is a 64-byte string [B+0x40,B+0xa0); element 1 is a
//   64-byte string [B+0x80,B+0xe0) whose length word is element 0's second
//   data word.
Bytes canonicalBody(uint64_t first, uint64_t second) {
  return concat({word(first), word(second), word(1), chars("A"), word(2), chars("BC")});
}
Bytes aliasBody() { return concat({word(0x40), word(0x40), word(1), chars("A")}); }
Bytes gapBody() {
  return concat({word(0x40), word(0xa0), word(1), chars("A"), word(0), word(2), chars("BC")});
}
Bytes containedBody() { return concat({word(0x40), word(0x60), word(64), word(32), chars("Z")}); }
Bytes partialBody() {
  return concat({word(0x40), word(0x80), word(64), chars("X"), word(64), chars("Y"), chars("W")});
}
std::string containedOuter() { return text(concat({word(32), chars("Z")})); }
std::string containedInner() { return text(chars("Z")); }
std::string partialFirst() { return text(concat({chars("X"), word(64)})); }
std::string partialSecond() { return text(concat({chars("Y"), chars("W")})); }

// Two (uint256,string) sibling frames relative to base B.
// interleave: heads at B+0x40 and B+0x80, strings at B+0xc0 and B+0x100.
//   No byte is shared, but frames [B+0x40,B+0x100) and [B+0x80,B+0x140)
//   interleave.
// shared: heads at B+0x40 and B+0x80 both select the one string at B+0xc0.
// overlap: element 1 starts inside element 0's frame.
Bytes pairInterleaveBody() {
  return concat({word(0x40), word(0x80), word(7), word(0x80), word(8), word(0x80),
                 word(1), chars("A"), word(1), chars("B")});
}
Bytes pairSharedBody() {
  return concat({word(0x40), word(0x80), word(7), word(0x80), word(8), word(0x40),
                 word(1), chars("A")});
}
Bytes pairOverlapBody() {
  return concat({word(0x40), word(0x80), word(7), word(0x40), word(1), word(0x40),
                 word(8), word(0x40), word(1), chars("B")});
}
// Canonical and reordered tuple frames: heads at B+0x40 and B+0xc0, each
// followed by its own string.
Bytes pairCanonicalBody(uint64_t first, uint64_t second) {
  return concat({word(first), word(second), word(7), word(0x40), word(1), chars("A"),
                 word(8), word(0x40), word(1), chars("B")});
}
Bytes pairAliasBody() {
  return concat({word(0x40), word(0x40), word(7), word(0x40), word(1), chars("A")});
}

const StrVec canonicalStrings{"A", "BC"};
const StrVec reversedStrings{"BC", "A"};
const StrVec aliasedStrings{"A", "A"};
const StrVec containedStrings{containedOuter(), containedInner()};
const StrVec partialStrings{partialFirst(), partialSecond()};
const PairVec interleavedPairs{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}};
const PairVec sharedPairs{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "A"}};
const PairVec overlapPairs{Pair{uint256_t(7), std::string(1, '\0')},
                      Pair{uint256_t(1), std::string(8, '\0')}};
const PairVec canonicalPairs{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}};
const PairVec reversedPairs{Pair{uint256_t(8), "B"}, Pair{uint256_t(7), "A"}};
const PairVec aliasedPairs{Pair{uint256_t(7), "A"}, Pair{uint256_t(7), "A"}};

StrArr arr(const StrVec& values) { return StrArr{values[0], values[1]}; }
PairArr arr(const PairVec& values) { return PairArr{values[0], values[1]}; }
StrTuple tup(const StrVec& values) { return StrTuple{values[0], values[1]}; }
PairTuple tup(const PairVec& values) { return PairTuple{values[0], values[1]}; }

// Site prefixes. vector: root offset word and length word, so B is root 64.
// std::array of strings: the historical inline counted body, so B is root
// 32. std::array of dynamic tuples is classified dynamic by the historical
// trait, so its counted body is offset-addressed like a vector's.
// tuple: root offset word to the tuple body, so B is root 32.
// argument list: B is root 0.
Bytes vec(const Bytes& body) { return concat({word(0x20), word(2), body}); }
Bytes cnt(const Bytes& body) { return concat({word(2), body}); }
Bytes cntAt(const Bytes& body) { return concat({word(0x20), word(2), body}); }
Bytes tpl(const Bytes& body) { return concat({word(0x20), body}); }

} // namespace

TEST_CASE("std::vector dynamic siblings follow the strict frame rule from height 11",
          "[regression][abi-sibling-sites]") {
  SECTION("canonical, reversed, aliased and gapped string frames decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<StrVec>(vec(canonicalBody(0x40, 0x80)), height) == canonicalStrings);
      REQUIRE(at<StrVec>(vec(canonicalBody(0x80, 0x40)), height) == reversedStrings);
      REQUIRE(at<StrVec>(vec(aliasBody()), height) == aliasedStrings);
      REQUIRE(at<StrVec>(vec(gapBody()), height) == canonicalStrings);
    }
  }
  SECTION("canonical, reversed and aliased tuple frames decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<PairVec>(vec(pairCanonicalBody(0x40, 0xc0)), height) == canonicalPairs);
      REQUIRE(at<PairVec>(vec(pairCanonicalBody(0xc0, 0x40)), height) == reversedPairs);
      REQUIRE(at<PairVec>(vec(pairAliasBody()), height) == aliasedPairs);
    }
  }
  SECTION("zero-byte children decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<EmptyVec>(concat({word(0x20), word(2), word(0x40), word(0x40)}), height) == EmptyVec(2));
      REQUIRE(at<EmptyVec>(concat({word(0x20), word(2), word(0x40), word(0x60), word(0)}), height) == EmptyVec(2));
    }
  }
  SECTION("contained string frame") {
    REQUIRE(at<StrVec>(vec(containedBody()), 10) == containedStrings);
    rejectsFrom11<StrVec>(vec(containedBody()));
  }
  SECTION("partially overlapping string frames") {
    REQUIRE(at<StrVec>(vec(partialBody()), 10) == partialStrings);
    rejectsFrom11<StrVec>(vec(partialBody()));
  }
  SECTION("tuples with overlapping frames inside a vector") {
    REQUIRE(at<PairVec>(vec(pairOverlapBody()), 10) == overlapPairs);
    rejectsFrom11<PairVec>(vec(pairOverlapBody()));
  }
  SECTION("interleaved tuple frames with no shared byte") {
    REQUIRE(at<PairVec>(vec(pairInterleaveBody()), 10) == interleavedPairs);
    rejectsFrom11<PairVec>(vec(pairInterleaveBody()));
  }
  SECTION("one nested tail shared by tuples with different heads") {
    REQUIRE(at<PairVec>(vec(pairSharedBody()), 10) == sharedPairs);
    rejectsFrom11<PairVec>(vec(pairSharedBody()));
  }
}

TEST_CASE("Historical std::array dynamic siblings follow the strict frame rule from height 11",
          "[regression][abi-sibling-sites]") {
  SECTION("canonical, reversed, aliased and gapped string frames decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<StrArr>(cnt(canonicalBody(0x40, 0x80)), height) == arr(canonicalStrings));
      REQUIRE(at<StrArr>(cnt(canonicalBody(0x80, 0x40)), height) == arr(reversedStrings));
      REQUIRE(at<StrArr>(cnt(aliasBody()), height) == arr(aliasedStrings));
      REQUIRE(at<StrArr>(cnt(gapBody()), height) == arr(canonicalStrings));
    }
  }
  SECTION("zero-byte children decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<EmptyArr>(concat({word(2), word(0x40), word(0x40), word(0)}), height) == EmptyArr{});
      REQUIRE(at<EmptyArr>(concat({word(2), word(0x40), word(0x60), word(0), word(0)}), height) == EmptyArr{});
    }
  }
  SECTION("contained string frame") {
    REQUIRE(at<StrArr>(cnt(containedBody()), 10) == arr(containedStrings));
    rejectsFrom11<StrArr>(cnt(containedBody()));
  }
  SECTION("partially overlapping string frames") {
    REQUIRE(at<StrArr>(cnt(partialBody()), 10) == arr(partialStrings));
    rejectsFrom11<StrArr>(cnt(partialBody()));
  }
  SECTION("canonical, reversed and aliased offset-addressed tuple frames decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<PairArr>(cntAt(pairCanonicalBody(0x40, 0xc0)), height) == arr(canonicalPairs));
      REQUIRE(at<PairArr>(cntAt(pairCanonicalBody(0xc0, 0x40)), height) == arr(reversedPairs));
      REQUIRE(at<PairArr>(cntAt(pairAliasBody()), height) == arr(aliasedPairs));
    }
  }
  SECTION("tuples with overlapping frames inside a historical array") {
    REQUIRE(at<PairArr>(cntAt(pairOverlapBody()), 10) == arr(overlapPairs));
    rejectsFrom11<PairArr>(cntAt(pairOverlapBody()));
  }
  SECTION("interleaved tuple frames with no shared byte") {
    REQUIRE(at<PairArr>(cntAt(pairInterleaveBody()), 10) == arr(interleavedPairs));
    rejectsFrom11<PairArr>(cntAt(pairInterleaveBody()));
  }
  SECTION("one nested tail shared by tuples with different heads") {
    REQUIRE(at<PairArr>(cntAt(pairSharedBody()), 10) == arr(sharedPairs));
    rejectsFrom11<PairArr>(cntAt(pairSharedBody()));
  }
}

TEST_CASE("Dynamic tuple members follow the strict frame rule from height 11",
          "[regression][abi-sibling-sites]") {
  SECTION("canonical, reversed, aliased and gapped member frames decode at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<StrTuple>(tpl(canonicalBody(0x40, 0x80)), height) == tup(canonicalStrings));
      REQUIRE(at<StrTuple>(tpl(canonicalBody(0x80, 0x40)), height) == tup(reversedStrings));
      REQUIRE(at<StrTuple>(tpl(aliasBody()), height) == tup(aliasedStrings));
      REQUIRE(at<StrTuple>(tpl(gapBody()), height) == tup(canonicalStrings));
    }
  }
  SECTION("zero-byte members claim no bytes at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<EmptyTuple>(concat({word(0x20), word(0x40), word(0x40)}), height) == EmptyTuple{});
      REQUIRE(at<EmptyTuple>(concat({word(0x20), word(0x40), word(0x60), word(0)}), height) == EmptyTuple{});
      // The zero-extent member's offset lies inside its string sibling's frame.
      REQUIRE(at<EmptyStrTuple>(concat({word(0x20), word(0x60), word(0x40), word(1), chars("A")}), height) ==
              EmptyStrTuple{Empty{}, "A"});
    }
  }
  SECTION("contained member frame") {
    REQUIRE(at<StrTuple>(tpl(containedBody()), 10) == tup(containedStrings));
    rejectsFrom11<StrTuple>(tpl(containedBody()));
  }
  SECTION("partially overlapping member frames") {
    REQUIRE(at<StrTuple>(tpl(partialBody()), 10) == tup(partialStrings));
    rejectsFrom11<StrTuple>(tpl(partialBody()));
  }
  SECTION("interleaved nested tuple frames with no shared byte") {
    REQUIRE(at<PairTuple>(tpl(pairInterleaveBody()), 10) == tup(interleavedPairs));
    rejectsFrom11<PairTuple>(tpl(pairInterleaveBody()));
  }
  SECTION("one nested tail shared by members with different heads") {
    REQUIRE(at<PairTuple>(tpl(pairSharedBody()), 10) == tup(sharedPairs));
    rejectsFrom11<PairTuple>(tpl(pairSharedBody()));
  }
}

TEST_CASE("Top-level argument list follows the strict frame rule from height 11",
          "[regression][abi-sibling-sites]") {
  using Mixed = std::tuple<std::string, uint256_t, std::string>;
  SECTION("canonical, reversed, aliased, gapped and static-separated arguments decode at heights 10 and 11") {
    const Bytes mixed = concat({word(0x60), word(5), word(0xa0), word(1), chars("A"), word(2), chars("BC")});
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE((args<std::string, std::string>(canonicalBody(0x40, 0x80), height)) == tup(canonicalStrings));
      REQUIRE((args<std::string, std::string>(canonicalBody(0x80, 0x40), height)) == tup(reversedStrings));
      REQUIRE((args<std::string, std::string>(aliasBody(), height)) == tup(aliasedStrings));
      REQUIRE((args<std::string, std::string>(gapBody(), height)) == tup(canonicalStrings));
      REQUIRE((args<std::string, uint256_t, std::string>(mixed, height)) == Mixed{"A", uint256_t(5), "BC"});
    }
  }
  SECTION("zero-byte arguments claim no bytes at heights 10 and 11") {
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE((args<Empty, Empty>(concat({word(0x40), word(0x40)}), height)) == EmptyTuple{});
      REQUIRE((args<Empty, Empty>(concat({word(0x40), word(0x60), word(0)}), height)) == EmptyTuple{});
      REQUIRE((args<Empty, std::string>(concat({word(0x60), word(0x40), word(1), chars("A")}), height)) ==
              EmptyStrTuple{Empty{}, "A"});
    }
  }
  SECTION("contained argument frame") {
    REQUIRE((args<std::string, std::string>(containedBody(), 10)) == tup(containedStrings));
    rejectsFrom11<std::string, std::string>(containedBody());
  }
  SECTION("contained argument frame across a head-only static argument") {
    const Bytes wire = concat({word(0x60), word(5), word(0x80), word(64), word(32), chars("Z")});
    REQUIRE((args<std::string, uint256_t, std::string>(wire, 10)) ==
            Mixed{containedOuter(), uint256_t(5), containedInner()});
    rejectsFrom11<std::string, uint256_t, std::string>(wire);
  }
  SECTION("partially overlapping argument frames") {
    REQUIRE((args<std::string, std::string>(partialBody(), 10)) == tup(partialStrings));
    rejectsFrom11<std::string, std::string>(partialBody());
  }
  SECTION("interleaved tuple arguments with no shared byte") {
    REQUIRE((args<Pair, Pair>(pairInterleaveBody(), 10)) == tup(interleavedPairs));
    rejectsFrom11<Pair, Pair>(pairInterleaveBody());
  }
  SECTION("one nested tail shared by tuple arguments with different heads") {
    REQUIRE((args<Pair, Pair>(pairSharedBody(), 10)) == tup(sharedPairs));
    rejectsFrom11<Pair, Pair>(pairSharedBody());
  }
  SECTION("a string argument that is also a tuple argument's nested tail") {
    // Argument 0 selects the string at root 128; argument 1 is a tuple at
    // root 64 whose string offset selects the same bytes.
    const Bytes wire = concat({word(0x80), word(0x40), word(7), word(0x40), word(1), chars("A")});
    REQUIRE((args<std::string, Pair>(wire, 10)) == std::tuple<std::string, Pair>{"A", Pair{uint256_t(7), "A"}});
    rejectsFrom11<std::string, Pair>(wire);
  }
}

TEST_CASE("Pins interleave and shared nested tails for explicit FixedArray siblings",
          "[regression][abi-sibling-sites]") {
  const Pairs interleaved{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}};
  const Pairs shared{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "A"}};
  REQUIRE(at<Pairs>(tpl(pairInterleaveBody()), 10) == interleaved);
  rejectsFrom11<Pairs>(tpl(pairInterleaveBody()));
  REQUIRE(at<Pairs>(tpl(pairSharedBody()), 10) == shared);
  rejectsFrom11<Pairs>(tpl(pairSharedBody()));
}

namespace {

template <typename... Args> void roundTrips(const Args&... values) {
  const Bytes encoded = ABI::Encoder::encodeData(values...);
  const std::tuple<Args...> expected{values...};
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    REQUIRE(ABI::Decoder::decodeDataAtHeight<Args...>(encoded, height) == expected);
  }
  REQUIRE(ABI::Decoder::decodeData<Args...>(encoded) == expected);
}

} // namespace

TEST_CASE("Canonical encodings with nested dynamic members and empty values stay accepted",
          "[regression][abi-sibling-sites]") {
  using Bundle = std::tuple<std::string, StrVec, uint256_t, Bytes>;
  SECTION("empty and nonempty strings and bytes around a static argument") {
    roundTrips(std::string(), std::string("x"), Bytes{}, uint256_t(9), std::string());
  }
  SECTION("vectors of empty strings and bytes") {
    roundTrips(StrVec{"", "a", ""}, std::vector<Bytes>{Bytes{}, Bytes{1, 2}});
  }
  SECTION("historical array with padded empty elements before a scalar") {
    roundTrips(std::array<std::string, 3>{"", "a", ""}, uint256_t(7));
  }
  SECTION("nested dynamic tuple with empty members") {
    roundTrips(Bundle{"", StrVec{"", "b"}, uint256_t(3), Bytes{}}, std::string());
  }
  SECTION("vector of tuples with an empty nested string") {
    roundTrips(PairVec{Pair{uint256_t(1), ""}, Pair{uint256_t(2), "b"}});
  }
  SECTION("explicit fixed array beside an empty string") {
    roundTrips(ABI::FixedArray<std::string, 2>{"", "z"}, std::string());
  }
  SECTION("vector of vectors including an empty vector") {
    roundTrips(std::vector<StrVec>{StrVec{"", "a"}, StrVec{}, StrVec{"b"}});
  }
  SECTION("historical array of tuples with an empty nested string") {
    roundTrips(PairArr{Pair{uint256_t(1), ""}, Pair{uint256_t(2), "b"}});
  }
  SECTION("inline static fixed array between dynamic arguments") {
    roundTrips(std::string("p"), ABI::FixedArray<uint256_t, 2>{uint256_t(1), uint256_t(2)}, std::string());
  }
  SECTION("dynamic tuple argument with an empty string followed by a string argument") {
    roundTrips(Pair{uint256_t(5), ""}, std::string("q"));
  }
}

namespace {

struct Counters {
  size_t work;
  size_t visits;
  size_t bytes;
  size_t peak;
  uint64_t cursor;
};

// One value through the shared decodeValue entry point with an explicit
// legacy (height 10) or complete-word (height 11) context.
template <typename T>
Counters charges(const Bytes& data, Validation validation, const T& expected) {
  const View<Bytes> view(data);
  ABI::Decoder::DecodeContext context(view, validation);
  uint64_t cursor = 0;
  REQUIRE(ABI::Decoder::decodeValue<T>(view, cursor, context) == expected);
  REQUIRE(context.depth == 0);
  return Counters{context.work, context.visits, context.logicalBytes, context.peakDepth, cursor};
}

// The argument list exactly as decodeData decodes it: one context, one
// SiblingLayout over the argument heads, decodeTupleHelper, then validate.
template <typename... Args>
Counters argumentCharges(const Bytes& data, Validation validation, const std::tuple<Args...>& expected) {
  const View<Bytes> view(data);
  ABI::Decoder::DecodeContext context(view, validation);
  context.signedDomainValidation = validation == Validation::CompleteWord;
  ABI::Decoder::SiblingLayout layout;
  layout.minimumTail = ABI::Decoder::tupleMinimumHeadBytes<std::tuple<Args...>>(
    std::make_index_sequence<sizeof...(Args)>{});
  std::tuple<Args...> decoded;
  uint64_t cursor = 0;
  ABI::Decoder::decodeTupleHelper<0, Args...>(view, cursor, decoded, context, layout);
  layout.validate(static_cast<size_t>(cursor));
  REQUIRE(decoded == expected);
  REQUIRE(context.depth == 0);
  return Counters{context.work, context.visits, context.logicalBytes, context.peakDepth, cursor};
}

void requireCharges(const Counters& actual, size_t work, size_t visits, size_t bytes, size_t peak,
                    uint64_t cursor) {
  CHECK(actual.work == work);
  CHECK(actual.visits == visits);
  CHECK(actual.bytes == bytes);
  CHECK(actual.peak == peak);
  CHECK(actual.cursor == cursor);
}

} // namespace

TEST_CASE("Decode charges at the new sibling sites stay identical at heights 10 and 11",
          "[regression][abi-sibling-sites]") {
  // Existing rules: each decodeValue visit charges one visit and one work
  // unit; each structural word one work unit; each string copy one work unit
  // per started data word and its length in bytes; vector and historical
  // array bodies 32 logical bytes per element head. Tuples charge no body
  // bytes. The historical array is inline, so its cursor ends after the
  // furthest byte its elements consumed.
  for (const Validation validation : {Validation::Legacy, Validation::CompleteWord}) {
    INFO("complete-word validation " << (validation == Validation::CompleteWord));
    const int64_t height = validation == Validation::CompleteWord ? 11 : 10;
    requireCharges(charges<StrVec>(vec(canonicalBody(0x40, 0x80)), validation, canonicalStrings),
                   13, 3, 67, 2, 32);
    requireCharges(charges<StrArr>(cnt(canonicalBody(0x40, 0x80)), validation, arr(canonicalStrings)),
                   12, 3, 67, 2, 224);
    requireCharges(charges<StrTuple>(tpl(canonicalBody(0x40, 0x80)), validation, tup(canonicalStrings)),
                   12, 3, 3, 2, 32);
    requireCharges(argumentCharges(canonicalBody(0x40, 0x80), validation, tup(canonicalStrings)),
                   10, 2, 3, 1, 64);
    // The mirrored argument decode agrees with the public height entry point.
    REQUIRE((args<std::string, std::string>(canonicalBody(0x40, 0x80), height)) == tup(canonicalStrings));
  }
  // Historical acceptance of contained siblings is charged exactly as before.
  requireCharges(charges<StrVec>(vec(containedBody()), Validation::Legacy, containedStrings),
                 14, 3, 160, 2, 32);
  requireCharges(charges<StrArr>(cnt(containedBody()), Validation::Legacy, arr(containedStrings)),
                 13, 3, 160, 2, 192);
  requireCharges(charges<StrTuple>(tpl(containedBody()), Validation::Legacy, tup(containedStrings)),
                 13, 3, 96, 2, 32);
  requireCharges(argumentCharges(containedBody(), Validation::Legacy, tup(containedStrings)),
                 11, 2, 96, 1, 64);
}

namespace {

class SiblingSiteProbe final : public DynamicContract {
public:
  SiblingSiteProbe() : DynamicContract("AbiSiblingSiteProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(
      std::make_tuple("inspectPair", &SiblingSiteProbe::inspectPair, FunctionTypes::NonPayable, this),
      std::make_tuple("inspectList", &SiblingSiteProbe::inspectList, FunctionTypes::NonPayable, this));
  }

  uint64_t inspectPair(const std::string& left, const std::string& right) {
    ++invocations;
    lastLength = left.size() + right.size();
    return lastLength;
  }

  uint64_t inspectList(const std::vector<std::string>& values) {
    ++invocations;
    lastLength = 0;
    for (const auto& value : values) lastLength += value.size();
    return lastLength;
  }

  uint64_t invocations = 0;
  uint64_t lastLength = 0;
};

} // namespace

TEST_CASE("Native argument-list and vector dispatch keep height 10 and reject sibling overlap at 11 before invocation",
          "[regression][abi-sibling-sites]") {
  const auto calldata = [](uint32_t functor, const Bytes& arguments) {
    const BytesArr<4> selector = UintConv::uint32ToBytes(functor);
    Bytes input(selector.begin(), selector.end());
    input.insert(input.end(), arguments.begin(), arguments.end());
    return input;
  };
  const uint32_t pairFunctor = ABI::FunctorEncoder::encode<std::string, std::string>("inspectPair").value;
  const uint32_t listFunctor = ABI::FunctorEncoder::encode<StrVec>("inspectList").value;
  const Bytes pairValid = calldata(pairFunctor, canonicalBody(0x40, 0x80));
  const Bytes pairAliased = calldata(pairFunctor, aliasBody());
  const Bytes pairContained = calldata(pairFunctor, containedBody());
  const Bytes listValid = calldata(listFunctor, vec(canonicalBody(0x40, 0x80)));
  const Bytes listContained = calldata(listFunctor, vec(containedBody()));

  const auto root = SDKTestSuite::createTestDumpPath("abi-sibling-sites");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    auto context = ExecutionContext::Builder()
      .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(1'000'000).blockNumber(height).blockTimestamp(height).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    SiblingSiteProbe probe;
    const auto invoke = [&](const Bytes& input) {
      evmc_message message{};
      message.input_data = input.data();
      message.input_size = input.size();
      message.gas = 1'000'000;
      return probe.evmEthCall(message, &host);
    };
    REQUIRE(invoke(pairValid) == ABI::Encoder::encodeData(uint64_t(3)));
    REQUIRE(invoke(pairAliased) == ABI::Encoder::encodeData(uint64_t(2)));
    REQUIRE(invoke(listValid) == ABI::Encoder::encodeData(uint64_t(3)));
    REQUIRE(probe.invocations == 3);
    if (height == 10) {
      REQUIRE(invoke(pairContained) == ABI::Encoder::encodeData(uint64_t(96)));
      REQUIRE(invoke(listContained) == ABI::Encoder::encodeData(uint64_t(96)));
      REQUIRE(probe.invocations == 5);
      REQUIRE(probe.lastLength == 96);
    } else {
      REQUIRE_THROWS_WITH(invoke(pairContained), overlapMessage);
      REQUIRE_THROWS_WITH(invoke(listContained), overlapMessage);
      REQUIRE(probe.invocations == 3); // Neither member function ran.
      REQUIRE(probe.lastLength == 3);
    }
  }
}
