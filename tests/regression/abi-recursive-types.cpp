#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <algorithm>
#include <cstdint>
#include <array>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

using Pair = std::tuple<Bytes, std::vector<Bytes>>;
using Pairs = std::vector<Pair>;

Bytes word(size_t value) {
  Bytes out(32, 0);
  for (size_t i = 0; i < sizeof(size_t); ++i)
    out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return out;
}

void append(Bytes& out, const Bytes& part) { Utils::appendBytes(out, part); }

Bytes blob(const Bytes& data) {
  Bytes out = word(data.size());
  append(out, data);
  out.resize(32 + ((data.size() + 31) / 32) * 32, 0);
  return out;
}

Bytes byteVector(const std::vector<Bytes>& values) {
  Bytes out = word(values.size());
  Bytes heads, tails;
  for (const auto& value : values) {
    append(heads, word(values.size() * 32 + tails.size()));
    append(tails, blob(value));
  }
  append(out, heads);
  append(out, tails);
  return out;
}

Bytes pairFrame(const Pair& value) {
  const Bytes first = blob(std::get<0>(value));
  const Bytes second = byteVector(std::get<1>(value));
  Bytes out = word(64);
  append(out, word(64 + first.size()));
  append(out, first);
  append(out, second);
  return out;
}

// The offsets in each vector are relative to the element head after its count.
// The two offsets in each tuple are relative to that tuple's own head.
Bytes literal(const Pairs& values) {
  Bytes out = word(91);
  append(out, word(64));
  append(out, word(values.size()));
  Bytes heads, tails;
  for (const auto& value : values) {
    append(heads, word(values.size() * 32 + tails.size()));
    append(tails, pairFrame(value));
  }
  append(out, heads);
  append(out, tails);
  return out;
}

void rejects(const Bytes& data) {
  REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(data, 11)),
                    std::length_error);
}

} // namespace

TEST_CASE("Recursive ABI literal nested corpus and absolute cursor",
          "[regression][abi-recursive-types]") {
  const Pairs values{
    Pair{Bytes{'A'}, std::vector<Bytes>{Bytes{'b'}, Bytes(33, 0xc3)}},
    Pair{Bytes(31, 0xd4), std::vector<Bytes>{Bytes(2, 0xe5)}}};
  const Bytes data = literal(values);
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    CAPTURE(height);
    const auto decoded = ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(data, height);
    REQUIRE(std::get<0>(decoded) == uint256_t(91));
    REQUIRE(std::get<1>(decoded) == values);
  }
  Bytes prefixed(32, 0xee);
  append(prefixed, data);
  prefixed[32 + 32 + 31] = 96; // Root offset is absolute for a nonzero cursor.
  const auto decoded = ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(prefixed, 11, 32);
  REQUIRE(std::get<0>(decoded) == uint256_t(91));
  REQUIRE(std::get<1>(decoded) == values);
}

TEST_CASE("Recursive ABI full-width structural words and nested heads reject",
          "[regression][abi-recursive-types]") {
  const Pairs values{
    Pair{Bytes{'A'}, std::vector<Bytes>{Bytes{'b'}, Bytes(33, 0xc3)}},
    Pair{Bytes(31, 0xd4), std::vector<Bytes>{Bytes(2, 0xe5)}}};
  const Bytes valid = literal(values);
  const auto damage = [&](size_t wordIndex, size_t byteIndex, uint8_t value) {
    Bytes changed = valid;
    changed.at(wordIndex * 32 + byteIndex) = value;
    rejects(changed);
  };
  damage(1, 0, 1);  // Root offset exceeds machine width.
  damage(2, 0, 1);  // Outer vector count exceeds machine width.
  damage(3, 0, 1);  // First tuple offset exceeds machine width.
  damage(3, 31, 32); // First tuple points into the element head.
  damage(3, 31, 65); // First tuple offset is unaligned.
  damage(6, 0, 1);  // First tuple's nested vector offset exceeds machine width.
  damage(6, 31, 32); // Nested vector points into its tuple head.
  damage(7, 0, 1);  // First Bytes length exceeds machine width.
  Bytes shortened = valid;
  shortened.pop_back();
  rejects(shortened); // Last nested data byte exists, but its full word does not.
}

TEST_CASE("Recursive ABI legal aliases and cumulative nested copy bound",
          "[regression][abi-recursive-types]") {
  const Pair shared{Bytes{0xa5}, std::vector<Bytes>{Bytes{'R'}}};
  const auto aliases = [&](size_t count, size_t firstLength) {
    Pair value{Bytes(firstLength, 0xa5), std::vector<Bytes>{Bytes{'R'}}};
    Bytes out = word(91);
    append(out, word(64));
    append(out, word(count));
    for (size_t i = 0; i < count; ++i) append(out, word(count * 32));
    append(out, pairFrame(value));
    return out;
  };
  const auto small = ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(aliases(4, 1), 11);
  REQUIRE(std::get<1>(small) == Pairs(4, shared));
  bool bounded = false;
  try {
    (void)ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(aliases(128, 1024), 11);
  } catch (const std::length_error& error) {
    bounded = true;
    REQUIRE(std::string(error.what()).find("cumulative decode budget") != std::string::npos);
  }
  REQUIRE(bounded);
}

TEST_CASE("Recursive ABI final padding accepts no truncated word",
          "[regression][abi-recursive-proof]") {
  const Pairs values{Pair{Bytes{'A'}, std::vector<Bytes>{Bytes{'B'}}}};
  const Bytes valid = literal(values);
  REQUIRE(std::get<1>(ABI::Decoder::decodeDataAtHeight<uint256_t, Pairs>(valid, 11)) == values);
  for (size_t missing = 1; missing <= 31; ++missing) {
    CAPTURE(missing);
    Bytes truncated(valid.begin(), valid.end() - missing);
    rejects(truncated);
  }
}

TEST_CASE("Independent nested fixed and historical array literals",
          "[regression][abi-recursive-proof]") {
  using Element = std::tuple<uint256_t, std::string>;
  using Fixed = ABI::FixedArray<Element, 2>;
  Bytes fixed = word(32); // Fixed array body is dynamic, so the root points to it.
  append(fixed, word(64)); // First tuple starts after the two offset words.
  append(fixed, word(192)); // Second tuple follows the first 128-byte frame.
  append(fixed, word(7));
  append(fixed, word(64)); // First string follows its tuple head.
  append(fixed, word(1));
  Bytes a(32, 0); a[0] = 'A'; append(fixed, a);
  append(fixed, word(8));
  append(fixed, word(64));
  append(fixed, word(1));
  Bytes b(32, 0); b[0] = 'B'; append(fixed, b);
  const Fixed expected{Element{uint256_t(7), "A"}, Element{uint256_t(8), "B"}};
  REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<Fixed>(fixed, 11)) == expected);
  Bytes overlap = fixed;
  overlap[2 * 32 + 31] = 128; // Second element starts inside first tuple's string tail.
  const Bytes validStringOffset = word(64);
  std::copy(validStringOffset.begin(), validStringOffset.end(), overlap.begin() + 6 * 32);
  // The two tuple frames are independently valid. Only their partial overlap
  // within one array should make the combined frame invalid.
  const Bytes firstFrame(overlap.begin() + 3 * 32, overlap.begin() + 7 * 32);
  const Bytes secondFrame(overlap.begin() + 5 * 32, overlap.begin() + 9 * 32);
  const auto firstDecoded = ABI::Decoder::decodeDataAtHeight<uint256_t, std::string>(firstFrame, 11);
  REQUIRE(std::get<0>(firstDecoded) == uint256_t(7));
  REQUIRE(std::get<1>(firstDecoded) == std::string(1, '\0'));
  const auto secondDecoded = ABI::Decoder::decodeDataAtHeight<uint256_t, std::string>(secondFrame, 11);
  REQUIRE(std::get<0>(secondDecoded) == uint256_t(1));
  REQUIRE(std::get<1>(secondDecoded) == std::string(8, '\0'));
  REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<Fixed>(overlap, 11), std::length_error);

  Bytes historical = word(2); // std::array keeps count-prefixed T[] wire.
  append(historical, word(7));
  append(historical, word(8));
  using Historical = std::array<uint256_t, 2>;
  REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<Historical>(historical, 10)) ==
          Historical{uint256_t(7), uint256_t(8)});
  REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<Historical>(historical, 11)) ==
          Historical{uint256_t(7), uint256_t(8)});
}
