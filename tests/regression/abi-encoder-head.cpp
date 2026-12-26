#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <tuple>
#include <vector>

// This file checks: "ABI head offsets must account for each
// inline static component's full recursively encoded size."
//
// The historical std::array<T, N> mapping is classified static unless T is a
// dynamic tuple (isArrayV never matches), and its encoder writes the count
// word and the whole body inline. calculateOffsetForType counted such an array
// as one word, so the first dynamic sibling offset pointed inside the array
// body. The corrected encoder sizes the head from the actual inline encoding,
// only for layouts that contain such an array; every other layout keeps the
// same constexpr head width and the same bytes.
//
// Every expected value below is written from literal 32-byte words; the
// encoder under test is never used as its own oracle.

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

Bytes chars(const std::string& value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < value.size(); ++i) result[i] = static_cast<uint8_t>(value[i]);
  return result;
}

Bytes ones() { return Bytes(32, 0xff); }

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

// Decode with every external entry point: height 10 (Legacy), height 11
// (CompleteWord) and the default decoder.
template <typename... Args> void decodesTo(const Bytes& data, const std::tuple<Args...>& expected) {
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    REQUIRE(ABI::Decoder::decodeDataAtHeight<Args...>(data, height) == expected);
  }
  REQUIRE(ABI::Decoder::decodeData<Args...>(data) == expected);
}

using U2 = std::array<uint256_t, 2>;
using U1 = std::array<uint256_t, 1>;
using One = std::array<std::string, 1>;
using Wrapped = std::tuple<One>;

} // namespace

TEST_CASE("Encoder output without an inline historical array is unchanged",
          "[regression][abi-invariance]") {
  SECTION("scalars") {
    REQUIRE(ABI::Encoder::encodeData(uint256_t(5), true, int256_t(-1), uint8_t(7)) ==
            concat({word(5), word(1), ones(), word(7)}));
  }
  SECTION("strings, empty bytes and a trailing scalar") {
    REQUIRE(ABI::Encoder::encodeData(std::string("ab"), Bytes{}, uint256_t(7)) ==
            concat({word(0x60), word(0xa0), word(7), word(2), chars("ab"), word(0)}));
  }
  SECTION("empty string and empty vector") {
    REQUIRE(ABI::Encoder::encodeData(std::string(""), std::vector<uint256_t>{}) ==
            concat({word(0x40), word(0x60), word(0), word(0)}));
  }
  SECTION("static FixedArray before a dynamic sibling") {
    const ABI::FixedArray<uint256_t, 2> value(uint256_t(1), uint256_t(2));
    const Bytes expected = concat({word(1), word(2), word(0x60), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("x")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("x")));
  }
  SECTION("dynamic FixedArray of strings before a scalar") {
    const ABI::FixedArray<std::string, 2> value(std::string("a"), std::string(""));
    const Bytes expected = concat({word(0x40), word(9), word(0x40), word(0x80), word(1), chars("a"), word(0)});
    REQUIRE(ABI::Encoder::encodeData(value, uint256_t(9)) == expected);
    decodesTo(expected, std::make_tuple(value, uint256_t(9)));
  }
  SECTION("FixedArray of a historical array uses the canonical dynamic element") {
    const ABI::FixedArray<U1, 1> value(U1{uint256_t(5)});
    const Bytes expected = concat({word(0x40), word(0xa0), word(0x20), word(1), word(5), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("x")) == expected);
  }
  SECTION("nested static tuple before a dynamic sibling") {
    const std::tuple<uint256_t, std::tuple<bool, uint256_t>> value(uint256_t(1), std::make_tuple(true, uint256_t(2)));
    const Bytes expected = concat({word(1), word(1), word(2), word(0x80), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("x")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("x")));
  }
  SECTION("dynamic tuple, vector of strings and bytes") {
    const std::tuple<std::string, uint256_t> tuple("x", uint256_t(4));
    const std::vector<std::string> strings{"", "yz"};
    const Bytes bytes{0xab};
    Bytes tail(32, 0);
    tail[0] = 0xab;
    const Bytes expected = concat({
      word(0x60), word(0xe0), word(0x1a0),
      word(0x40), word(4), word(1), chars("x"),
      word(2), word(0x40), word(0x60), word(0), word(2), chars("yz"),
      word(1), tail});
    REQUIRE(ABI::Encoder::encodeData(tuple, strings, bytes) == expected);
    decodesTo(expected, std::make_tuple(tuple, strings, bytes));
  }
  SECTION("vector of scalars and vector of dynamic tuples") {
    const std::vector<uint256_t> numbers{uint256_t(3), uint256_t(4)};
    const std::vector<std::tuple<uint256_t, std::string>> pairs{{uint256_t(1), "a"}};
    const Bytes expected = concat({
      word(0x40), word(0xa0),
      word(2), word(3), word(4),
      word(1), word(0x20), word(1), word(0x40), word(1), chars("a")});
    REQUIRE(ABI::Encoder::encodeData(numbers, pairs) == expected);
    decodesTo(expected, std::make_tuple(numbers, pairs));
  }
  SECTION("dynamic-classified historical array of dynamic tuples") {
    using Elements = std::array<std::tuple<uint256_t, std::string>, 1>;
    const Elements value{{{uint256_t(7), "a"}}};
    const Bytes expected = concat({
      word(0x40), word(0x100),
      word(1), word(0x20), word(7), word(0x40), word(1), chars("a"),
      word(1), chars("z")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("z")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("z")));
  }
  SECTION("tuple encoder with a nested static tuple member") {
    using Tuple = std::tuple<std::tuple<uint256_t, uint256_t>, std::string>;
    const Tuple value(std::make_tuple(uint256_t(1), uint256_t(2)), "x");
    REQUIRE(ABI::Encoder::TypeEncoder<Tuple>::encode(value) ==
            concat({word(1), word(2), word(0x60), word(1), chars("x")}));
  }
  SECTION("event data filters indexed parameters") {
    const uint256_t id(1);
    const ABI::FixedArray<uint256_t, 2> fixed(uint256_t(3), uint256_t(4));
    const std::string tag("t");
    const std::string text("x");
    const std::tuple<uint256_t, uint256_t> pair(uint256_t(5), uint256_t(6));
    const auto params = std::make_tuple(
      EventParam<uint256_t, true>(id), EventParam<ABI::FixedArray<uint256_t, 2>, false>(fixed),
      EventParam<std::string, true>(tag), EventParam<std::string, false>(text),
      EventParam<std::tuple<uint256_t, uint256_t>, false>(pair));
    const Bytes expected = concat({word(3), word(4), word(0xa0), word(5), word(6), word(1), chars("x")});
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    decodesTo(expected, std::make_tuple(fixed, text, pair));
  }
}

TEST_CASE("Encoder places dynamic siblings after an inline historical array",
          "[regression][abi-encoder]") {
  SECTION("array of scalars before a string") {
    const U2 value{uint256_t(1), uint256_t(2)};
    const Bytes expected = concat({word(2), word(1), word(2), word(0x80), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("x")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("x")));
  }
  SECTION("string before an array of scalars and a scalar") {
    const U1 value{uint256_t(5)};
    const Bytes expected = concat({word(0x80), word(1), word(5), word(9), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(std::string("x"), value, uint256_t(9)) == expected);
    decodesTo(expected, std::make_tuple(std::string("x"), value, uint256_t(9)));
  }
  SECTION("array of strings before a string") {
    const One value{"A"};
    const Bytes expected = concat({word(1), word(0x20), word(1), chars("A"), word(0xa0), word(2), chars("BC")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("BC")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("BC")));
  }
  SECTION("static tuple wrapping an array of strings before a string") {
    const Wrapped value{One{"A"}};
    const Bytes expected = concat({word(1), word(0x20), word(1), chars("A"), word(0xa0), word(2), chars("BC")});
    REQUIRE(ABI::Encoder::encodeData(value, std::string("BC")) == expected);
    decodesTo(expected, std::make_tuple(value, std::string("BC")));
  }
  SECTION("dynamic tuple member: tuple encoder") {
    using Tuple = std::tuple<U2, std::string>;
    const Tuple value(U2{uint256_t(1), uint256_t(2)}, "x");
    const Bytes expected = concat({word(0x20), word(2), word(1), word(2), word(0x80), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    decodesTo(expected, std::make_tuple(value));
  }
  SECTION("historical array element tuple: legacy element encoder") {
    using Element = std::tuple<U1, std::string>;
    using Elements = std::array<Element, 1>;
    const Elements value{{Element(U1{uint256_t(5)}, "x")}};
    const Bytes expected = concat({
      word(0x20), word(1), word(0x20), word(1), word(5), word(0x60), word(1), chars("x")});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    decodesTo(expected, std::make_tuple(value));
  }
  SECTION("event data: array of scalars and a nonindexed string") {
    const U2 value{uint256_t(1), uint256_t(2)};
    const std::string tag("t");
    const std::string text("x");
    const auto params = std::make_tuple(
      EventParam<U2, false>(value), EventParam<std::string, true>(tag), EventParam<std::string, false>(text));
    const Bytes expected = concat({word(2), word(1), word(2), word(0x80), word(1), chars("x")});
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    decodesTo(expected, std::make_tuple(value, text));
  }
}
