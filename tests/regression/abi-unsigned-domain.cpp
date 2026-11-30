#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <cstdint>
#include <stdexcept>

namespace {
Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (i * 8));
  return result;
}
} // namespace

TEST_CASE("ABI narrow unsigned words reject out-of-domain values at height 11",
          "[regression][abi-unsigned-domain]") {
  SECTION("uint8 value 256 aliases zero under the legacy cast") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(255), 11)) == 255);
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(256), 10)) == 0);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<uint8_t>(word(256), 11),
                      std::invalid_argument);
  }
  SECTION("uint16 value 65536 aliases zero under the legacy cast") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint16_t>(word(65535), 11)) == 65535);
    REQUIRE(std::get<0>(ABI::Decoder::decodeDataAtHeight<uint16_t>(word(65536), 10)) == 0);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeDataAtHeight<uint16_t>(word(65536), 11),
                      std::invalid_argument);
  }
}
