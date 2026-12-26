/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/templates/snailtracer.h"
#include "utils/db.h"
#include "utils/hex.h"
#include "utils/intconv.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>

namespace {
  // Build a 32-byte big-endian word from four explicit 64-bit limbs. The
  // vectors below are written as independent literal constants rather than
  // derived from the encoder under test.
  BytesArr<32> makeWord(
    const uint64_t w0, const uint64_t w1, const uint64_t w2, const uint64_t w3
  ) {
    const uint64_t limbs[4] = {w0, w1, w2, w3};
    BytesArr<32> out{};
    for (int i = 0; i < 4; i++) {
      for (int j = 0; j < 8; j++) {
        out[(i * 8) + j] = static_cast<uint8_t>(limbs[i] >> (8 * (7 - j)));
      }
    }
    return out;
  }

  struct DecodeVector {
    BytesArr<32> wire;
    const char* expectedDecimal;
  };

  // Canonical two's-complement 32-byte wire word for -256.
  BytesArr<32> minus256Word() {
    return makeWord(
      0xffffffffffffffffULL, 0xffffffffffffffffULL,
      0xffffffffffffffffULL, 0xffffffffffffff00ULL
    );
  }

  bool hasKeySuffix(const Bytes& key, const std::string& suffix) {
    if (key.size() < suffix.size()) return false;
    const std::size_t offset = key.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); i++) {
      if (key[offset + i] != static_cast<uint8_t>(suffix[i])) return false;
    }
    return true;
  }

  const DBEntry* findEntryBySuffix(const DBBatch& batch, const std::string& suffix) {
    for (const DBEntry& entry : batch.getPuts()) {
      if (hasKeySuffix(entry.key, suffix)) return &entry;
    }
    return nullptr;
  }
}

TEST_CASE(
  "Negative int256 decoding handles trailing zero bytes",
  "[regression-int256-negative-decode-trailing-zero]"
) {
  // Two's-complement 32-byte words and their exact signed decimal values.
  // -256 is the canonical trailing-zero case: the pre-fix decoder subtracted
  // per-byte powers of two and produced -512 instead of -256.
  const DecodeVector vectors[] = {
    {makeWord(0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL), "-1"},
    {makeWord(0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffff01ULL), "-255"},
    {makeWord(0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffff00ULL), "-256"},
    {makeWord(0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xfffffffffffffeffULL), "-257"},
    {makeWord(0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffff0000ULL), "-65536"},
    {makeWord(0x8000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL), "-57896044618658097711785492504343953926634992332820282019728792003956564819968"},
    {makeWord(0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL), "0"},
    {makeWord(0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000100ULL), "256"},
  };

  SECTION("bytesToInt256 decodes each literal word exactly") {
    for (const auto& vector : vectors) {
      INFO("expected int256 value: " << vector.expectedDecimal);
      const int256_t expected(vector.expectedDecimal);
      REQUIRE(IntConv::bytesToInt256(vector.wire) == expected);
    }
  }

  SECTION("negative wire layout survives int256ToBytes/bytesToInt256 round-trip") {
    // Mirrors the old-producer width/height dump (int256ToBytes) and load
    // (bytesToInt256) path without requiring database or contract state.
    for (const auto& vector : vectors) {
      INFO("expected int256 value: " << vector.expectedDecimal);
      const int256_t expected(vector.expectedDecimal);
      const BytesArr<32> encoded = IntConv::int256ToBytes(expected);
      REQUIRE(encoded == vector.wire);
      REQUIRE(IntConv::bytesToInt256(encoded) == expected);
    }
  }

  SECTION("non-32-byte input is still rejected") {
    const Bytes tooShort(31, 0x00);
    const Bytes tooLong(33, 0xff);
    REQUIRE_THROWS(IntConv::bytesToInt256(tooShort));
    REQUIRE_THROWS(IntConv::bytesToInt256(tooLong));
  }
}

TEST_CASE(
  "ABI caller decodes a trailing-zero negative int256 argument",
  "[regression-int256-negative-decode-trailing-zero]"
) {
  // This is the exact path an ABI caller takes: decodeData<int256_t>() feeds
  // the 32-byte argument word into IntConv::bytesToInt256(). The pre-fix
  // decoder returned -512 for this -256 word.
  const BytesArr<32> wire = minus256Word();
  const Bytes encoded(wire.begin(), wire.end());
  const std::tuple<int256_t> decoded = ABI::Decoder::decodeData<int256_t>(encoded);
  REQUIRE(std::get<0>(decoded) == int256_t(-256));
}

TEST_CASE(
  "SnailTracer clamp and old-producer negative width/height dump/load",
  "[regression-int256-negative-decode-trailing-zero]"
) {
  const Address address(Hex::toBytes("0x1111111111111111111111111111111111111111"));
  const Address creator(Hex::toBytes("0x2222222222222222222222222222222222222222"));
  const int256_t minus256(-256);

  // Registered SnailTracer instance built from scratch; the constructor calls
  // registerContractFunctions() and does not need a database or host.
  SnailTracer tracer(minus256, minus256, address, creator, 1);

  SECTION("registered clamp receives the ABI-decoded negative argument") {
    const BytesArr<32> wire = minus256Word();
    const Bytes encoded(wire.begin(), wire.end());
    const int256_t decoded = std::get<0>(ABI::Decoder::decodeData<int256_t>(encoded));
    REQUIRE(decoded == minus256);
    REQUIRE(tracer.clamp(decoded) == int256_t(0));
  }

  SECTION("old-producer width/height dump decodes back to the negative values") {
    const DBBatch batch = tracer.dump();
    const DBEntry* widthEntry = findEntryBySuffix(batch, "width_");
    const DBEntry* heightEntry = findEntryBySuffix(batch, "height_");
    REQUIRE(widthEntry != nullptr);
    REQUIRE(heightEntry != nullptr);

    // The encoder is untouched by this fix, so the stored wire layout must
    // still be the canonical 32-byte two's-complement word for -256.
    const BytesArr<32> expectedWire = minus256Word();
    const Bytes expected(expectedWire.begin(), expectedWire.end());
    REQUIRE(widthEntry->value == expected);
    REQUIRE(heightEntry->value == expected);

    // Mirrors the load constructor: bytesToInt256(db.get("width_", prefix)).
    REQUIRE(IntConv::bytesToInt256(widthEntry->value) == minus256);
    REQUIRE(IntConv::bytesToInt256(heightEntry->value) == minus256);
  }
}
