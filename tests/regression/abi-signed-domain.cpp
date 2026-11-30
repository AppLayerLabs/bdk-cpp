#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <algorithm>
#include <stdexcept>

namespace {
Bytes positiveLimit(bool overflow) {
  Bytes word(32, 0);
  word[15] = overflow ? 0x80 : 0x7f;
  if (!overflow)
    std::fill(word.begin() + 16, word.end(), 0xff);
  return word;
}

Bytes negativeLimit(bool underflow) {
  Bytes word(32, 0xff);
  word[15] = underflow ? 0x7f : 0x80;
  if (!underflow)
    std::fill(word.begin() + 16, word.end(), 0);
  return word;
}
} // namespace

TEST_CASE("ABI int136 rejects values outside its signed domain at height 11",
          "[regression][abi-signed-domain]") {
  const int256_t threshold = int256_t(1) << 135;
  SECTION("positive 2^135 is outside int136") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(false), 11))
            == static_cast<int136_t>(threshold - 1));
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(true), 10));
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<int136_t>(positiveLimit(true), 11),
                      std::invalid_argument);
  }
  SECTION("negative -2^135-1 is outside int136") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(false), 11))
            == static_cast<int136_t>(-threshold));
    REQUIRE_NOTHROW(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(true), 10));
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<int136_t>(negativeLimit(true), 11),
                      std::invalid_argument);
  }
}
