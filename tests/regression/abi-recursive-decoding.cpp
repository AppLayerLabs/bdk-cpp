#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using Element = std::tuple<uint256_t, Bytes>;

struct Input {
  uint64_t marker;
  Bytes data;
};

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

void append(Bytes& target, const Bytes& part) {
  Utils::appendBytes(target, part);
}

// Top-level (tuple[],uint256) has two head words. Vector element offsets are
// relative to its element-head start, and each tuple's bytes offset is local
// to that tuple. This wire builder uses only the ABI layout, never the BDK
// encoder or decoder whose behavior the tests check.
Bytes framed(const std::vector<Input>& inputs, uint64_t sibling) {
  Bytes result = word(64);
  append(result, word(sibling));
  append(result, word(inputs.size()));
  Bytes tails;
  const size_t elementHeadBytes = inputs.size() * 32;
  for (const Input& input : inputs) {
    append(result, word(elementHeadBytes + tails.size()));
    append(tails, word(input.marker));
    append(tails, word(64));
    append(tails, word(input.data.size()));
    Bytes padded = input.data;
    padded.resize(((padded.size() + 31) / 32) * 32, 0);
    append(tails, padded);
  }
  append(result, tails);
  return result;
}

std::vector<Element> valuesOf(const std::vector<Input>& inputs) {
  std::vector<Element> values;
  for (const Input& input : inputs)
    values.emplace_back(uint256_t(input.marker), input.data);
  return values;
}

void rejectsFrame(const Bytes& frame) {
  REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Element>, uint256_t>(frame)),
                    std::length_error);
}

Bytes aliasedBytesVector(size_t count, size_t length) {
  Bytes result = word(32);
  append(result, word(count));
  const Bytes sharedOffset = word(count * 32);
  for (size_t i = 0; i < count; ++i) append(result, sharedOffset);
  append(result, word(length));
  Bytes data(length, 0xa5);
  data.resize(((data.size() + 31) / 32) * 32, 0);
  append(result, data);
  return result;
}

} // namespace

TEST_CASE("Recursive ABI literal corpus preserves nested tails and following scalar",
          "[regression][abi-recursive-decoding]") {
  constexpr std::array<size_t, 6> lengths{1, 2, 31, 32, 33, 63};
  for (size_t seed = 1; seed <= lengths.size(); ++seed) {
    CAPTURE(seed);
    std::vector<Input> inputs;
    for (size_t i = 0; i < seed; ++i) {
      Bytes data(lengths[(seed + i - 1) % lengths.size()]);
      for (size_t j = 0; j < data.size(); ++j)
        data[j] = static_cast<uint8_t>(0x10 + ((seed * 13 + i * 7 + j) % 0xb0));
      inputs.push_back(Input{100 + seed * 10 + i, std::move(data)});
    }
    const uint64_t sibling = 900 + seed;
    const Bytes literal = framed(inputs, sibling);
    const auto expected = valuesOf(inputs);
    REQUIRE(ABI::Encoder::encodeData(expected, uint256_t(sibling)) == literal);
    const auto decoded = ABI::Decoder::decodeData<std::vector<Element>, uint256_t>(literal);
    REQUIRE(std::get<0>(decoded) == expected);
    REQUIRE(std::get<1>(decoded) == uint256_t(sibling));
  }
}

TEST_CASE("Recursive ABI structural words and every shortened final padding reject",
          "[regression][abi-recursive-decoding]") {
  const std::vector<Input> inputs{{11, Bytes(1, 0xa1)}, {22, Bytes(31, 0xb2)},
                                  {33, Bytes(33, 0xc3)}};
  const Bytes literal = framed(inputs, 77);
  const size_t firstTupleWord = 3 + inputs.size();
  const auto mutate = [&](size_t wordIndex, size_t byteIndex, uint8_t value) {
    Bytes damaged = literal;
    damaged.at(wordIndex * 32 + byteIndex) = value;
    rejectsFrame(damaged);
  };
  mutate(0, 0, 1);                    // Top-level pointer exceeds machine size.
  mutate(2, 0, 1);                    // Vector count exceeds machine size.
  mutate(3, 0, 1);                    // First tuple offset exceeds machine size.
  mutate(3, 31, 32);                 // First tuple points inside vector head.
  mutate(3, 31, 97);                 // First tuple offset is unaligned.
  mutate(firstTupleWord + 1, 0, 1);  // Nested bytes offset exceeds machine size.
  mutate(firstTupleWord + 2, 0, 1);  // Nested bytes length exceeds machine size.
  for (size_t missing = 1; missing <= 31; ++missing) {
    CAPTURE(missing);
    Bytes shortTail = literal;
    shortTail.resize(literal.size() - missing);
    rejectsFrame(shortTail);         // All data bytes exist; final word does not.
  }
}

TEST_CASE("Recursive ABI shared tails stay bounded under repeated decode",
          "[regression][abi-recursive-decoding]") {
  const Bytes small = aliasedBytesVector(128, 1);
  const auto decoded = ABI::Decoder::decodeData<std::vector<Bytes>>(small);
  REQUIRE(std::get<0>(decoded).size() == 128);
  REQUIRE(std::get<0>(decoded).front() == Bytes{0xa5});
  REQUIRE(std::get<0>(decoded).back() == Bytes{0xa5});

  const Bytes amplified = aliasedBytesVector(128, 1024);
  bool rejected = false;
  try {
    (void)ABI::Decoder::decodeData<std::vector<Bytes>>(amplified);
  } catch (const std::length_error& error) {
    rejected = true;
    REQUIRE(std::string(error.what()).find("cumulative decode budget") != std::string::npos);
  }
  REQUIRE(rejected);
}
