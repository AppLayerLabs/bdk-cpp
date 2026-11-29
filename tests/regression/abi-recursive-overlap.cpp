#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

void append(Bytes& target, const Bytes& part) {
  Utils::appendBytes(target, part);
}

// A one-element vector of (uint256,dynamic value). The vector element begins
// after its 32-byte offset head; the dynamic value begins after its tuple's
// two-word head. The final data word contains the independent value 'A'.
Bytes literal() {
  Bytes result = word(32); // Root points to vector.
  append(result, word(1)); // One element.
  append(result, word(32)); // Element follows its offset head.
  append(result, word(7)); // Tuple's first member.
  append(result, word(64)); // Dynamic tail follows the tuple head.
  append(result, word(1)); // One data byte.
  Bytes data(32, 0);
  data[0] = 'A';
  append(result, data);
  return result;
}

} // namespace

TEST_CASE("Recursive ABI dynamic members reject a pointer into their own tuple head",
          "[regression][abi-recursive-overlap]") {
  const Bytes valid = literal();
  SECTION("nested bytes") {
    using Element = std::tuple<uint256_t, Bytes>;
    const auto decoded = ABI::Decoder::decodeData<std::vector<Element>>(valid);
    const std::vector<Element> expected{Element{uint256_t(7), Bytes{'A'}}};
    REQUIRE(std::get<0>(decoded) == expected);
    Bytes overlapping = valid;
    overlapping[4 * 32 + 31] = 32; // Points to the tuple's own bytes-offset word.
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 10));
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      valid, 11)) == expected);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 11)), std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(overlapping),
                      std::length_error);
  }
  SECTION("nested string") {
    using Element = std::tuple<uint256_t, std::string>;
    const auto decoded = ABI::Decoder::decodeData<std::vector<Element>>(valid);
    const std::vector<Element> expected{Element{uint256_t(7), "A"}};
    REQUIRE(std::get<0>(decoded) == expected);
    Bytes overlapping = valid;
    overlapping[4 * 32 + 31] = 32;
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 10));
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      valid, 11)) == expected);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<std::vector<Element>>(
      overlapping, 11)), std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(overlapping),
                      std::length_error);
  }
}
