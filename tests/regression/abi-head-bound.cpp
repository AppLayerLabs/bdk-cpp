#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// The head bound
// that the sibling-frame checks leave open. The historical decoder sizes an
// inline std::array as one head word, but its counted body is longer. At
// height 11 a dynamic argument or tuple-member target must still lie at or
// after the actual end of the head, so it can neither alias a later static
// word or offset word nor share the nested tail of an inline array that a
// static tuple wraps. Height 10 is the last legacy height and keeps its
// historical results. Every decoder input is written from literal 32-byte
// words; the historical encoder is used only where its own output is the
// subject of the case.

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

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

std::string text(const Bytes& data) { return std::string(data.begin(), data.end()); }

using One = std::array<std::string, 1>;
using Wrapped = std::tuple<One>;
using Word1 = std::array<uint256_t, 1>;

const std::string headMessage = "ABI dynamic tail overlaps tuple head";

template <typename... Args> std::tuple<Args...> args(const Bytes& data, int64_t height) {
  return ABI::Decoder::decodeDataAtHeight<Args...>(data, height);
}

template <typename... Args> void rejectsFrom11(const Bytes& data) {
  REQUIRE_THROWS_WITH((ABI::Decoder::decodeDataAtHeight<Args...>(data, 11)), headMessage);
  REQUIRE_THROWS_WITH((ABI::Decoder::decodeData<Args...>(data)), headMessage);
}

// (string[1] inline, uint256, string). The string target 0x80 is past
// the static minimum (3 words) and outside the inline body [0,0x80), but it
// is the uint256 word, so the string's length is that scalar and its data is
// the string's own offset word. The actual head ends at 0xc0.
Bytes inlineArrayInput() { return concat({word(1), word(0x20), word(1), chars("A"), word(0x20), word(0x80)}); }
// The same values laid out correctly: the string tail starts at the head end.
Bytes inlineArrayInputValid() {
  return concat({word(1), word(0x20), word(1), chars("A"), word(7), word(0xc0), word(2), chars("BC")});
}

// ((string[1]) static tuple, string). The string target 0x40 is the
// wrapped array element's own tail, so two different heads share it.
Bytes inlineArrayTupleInput() { return concat({word(1), word(0x20), word(1), chars("A"), word(0x40)}); }
Bytes inlineArrayTupleInputValid() {
  return concat({word(1), word(0x20), word(1), chars("A"), word(0xa0), word(2), chars("BC")});
}

// Head bound after the dynamic member: (string, uint256[1] inline, uint256).
// The string target 0x60 equals the static minimum and is outside the inline
// body [0x20,0x60), but it is the trailing uint256 word. Only the complete
// head end 0x80 shows it.
Bytes late() { return concat({word(0x60), word(1), word(5), word(1), chars("Q")}); }
Bytes lateValid() { return concat({word(0x80), word(1), word(5), word(9), word(1), chars("Q")}); }

} // namespace

TEST_CASE("A dynamic argument cannot point into the head after an inline historical array",
          "[regression][abi-head-bound]") {
  SECTION("target on a later static word: height-10 value, rejected from height 11") {
    const auto legacy = args<One, uint256_t, std::string>(inlineArrayInput(), 10);
    REQUIRE(std::get<0>(legacy) == One{"A"});
    REQUIRE(std::get<1>(legacy) == uint256_t(0x20));
    REQUIRE(std::get<2>(legacy) == text(word(0x80)));
    rejectsFrom11<One, uint256_t, std::string>(inlineArrayInput());
  }
  SECTION("shape inside a dynamic tuple member: height-10 value, rejected from height 11") {
    using Inner = std::tuple<One, uint256_t, std::string>;
    const Bytes data = concat({word(0x20), inlineArrayInput()});
    const auto legacy = std::get<0>(args<Inner>(data, 10));
    REQUIRE(std::get<0>(legacy) == One{"A"});
    REQUIRE(std::get<1>(legacy) == uint256_t(0x20));
    REQUIRE(std::get<2>(legacy) == text(word(0x80)));
    rejectsFrom11<Inner>(data);
  }
  SECTION("tail shared with an array wrapped in a static tuple: height-10 value, rejected from height 11") {
    const auto legacy = args<Wrapped, std::string>(inlineArrayTupleInput(), 10);
    REQUIRE(std::get<0>(std::get<0>(legacy)) == One{"A"});
    REQUIRE(std::get<1>(legacy) == "A");
    rejectsFrom11<Wrapped, std::string>(inlineArrayTupleInput());
  }
  SECTION("a target on a static word after a later inline array: height-10 value, rejected from height 11") {
    const auto legacy = args<std::string, Word1, uint256_t>(late(), 10);
    REQUIRE(std::get<0>(legacy) == "Q");
    REQUIRE(std::get<1>(legacy) == Word1{uint256_t(5)});
    REQUIRE(std::get<2>(legacy) == uint256_t(1));
    rejectsFrom11<std::string, Word1, uint256_t>(late());
  }
}

TEST_CASE("Tails placed at the actual head end stay accepted at heights 10 and 11",
          "[regression][abi-head-bound]") {
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    const auto first = args<One, uint256_t, std::string>(inlineArrayInputValid(), height);
    REQUIRE(first == std::make_tuple(One{"A"}, uint256_t(7), std::string("BC")));
    using Inner = std::tuple<One, uint256_t, std::string>;
    REQUIRE(std::get<0>(args<Inner>(concat({word(0x20), inlineArrayInputValid()}), height)) ==
            std::make_tuple(One{"A"}, uint256_t(7), std::string("BC")));
    const auto second = args<Wrapped, std::string>(inlineArrayTupleInputValid(), height);
    REQUIRE(std::get<0>(std::get<0>(second)) == One{"A"});
    REQUIRE(std::get<1>(second) == "BC");
    REQUIRE((args<std::string, Word1, uint256_t>(lateValid(), height)) ==
            std::make_tuple(std::string("Q"), Word1{uint256_t(5)}, uint256_t(9)));
  }
  // Canonical encodings without inline historical arrays: head-only static
  // members, nested dynamic tuples, empty values and an exact alias whose
  // target is the head end.
  const Bytes mixed = ABI::Encoder::encodeData(std::string(""), uint256_t(3),
    std::tuple<std::string, uint256_t>("x", 4), std::vector<std::string>{"", "yz"}, Bytes{});
  const Bytes alias = concat({word(0x40), word(0x40), word(1), chars("A")});
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    const auto decoded = args<std::string, uint256_t, std::tuple<std::string, uint256_t>,
                              std::vector<std::string>, Bytes>(mixed, height);
    REQUIRE(std::get<0>(decoded).empty());
    REQUIRE(std::get<1>(decoded) == uint256_t(3));
    REQUIRE(std::get<2>(decoded) == std::make_tuple(std::string("x"), uint256_t(4)));
    REQUIRE(std::get<3>(decoded) == std::vector<std::string>{"", "yz"});
    REQUIRE(std::get<4>(decoded).empty());
    REQUIRE((args<std::string, std::string>(alias, height)) == std::make_tuple(std::string("A"), std::string("A")));
  }
}

// The historical encoder sized an inline std::array as one head word, so a
// dynamic sibling's offset landed inside the array body. For the tuple-wrapped
// type it lands exactly on the wrapped element's tail, and height 10 decodes
// the wrong value ("A" instead of "BC"). That historical result is kept at
// height 10; from height 11 the head bound rejects it instead of returning a
// value that was never encoded. The unwrapped type was already rejected at
// every height by the existing (ungated) inline-array check, because its
// target lies in the directly listed inline array body. A later fix corrected
// the encoder: its output for both types now places the string after the
// actual head (inlineArrayTupleInputValid) and decodes to the encoded values at heights 10 and
// 11; the historical wire is kept below as a literal.
TEST_CASE("Historical encoder output with an inline array before a dynamic sibling",
          "[regression][abi-head-bound]") {
  REQUIRE(ABI::Encoder::encodeData(Wrapped{One{"A"}}, std::string("BC")) == inlineArrayTupleInputValid());
  REQUIRE(ABI::Encoder::encodeData(One{"A"}, std::string("BC")) == inlineArrayTupleInputValid());
  const Bytes wrapped = concat({word(1), word(0x20), word(1), chars("A"), word(0x40), word(2), chars("BC")});
  const auto legacy = args<Wrapped, std::string>(wrapped, 10);
  REQUIRE(std::get<0>(std::get<0>(legacy)) == One{"A"});
  REQUIRE(std::get<1>(legacy) == "A");
  rejectsFrom11<Wrapped, std::string>(wrapped);

  const Bytes direct = wrapped;
  REQUIRE_THROWS_WITH((args<One, std::string>(direct, 10)), "ABI dynamic sibling overlaps inline array");
  REQUIRE_THROWS_AS((args<One, std::string>(direct, 11)), std::length_error);
}
