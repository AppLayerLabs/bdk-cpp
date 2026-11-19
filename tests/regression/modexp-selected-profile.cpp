#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/precompiledcontractexecutor.h"
#include "contract/precompiles/precompiles.h"

namespace {
const Address modexpAddress = bytes::hex("0x0000000000000000000000000000000000000005");
constexpr uint64_t budget = 1'000'000;

Bytes modexpInput(uint16_t base, uint16_t exponent, uint16_t modulus) {
  Bytes input(96 + size_t(base) + exponent + modulus, 0);
  const auto sizeAt = [&](size_t word, uint16_t bytes) {
    input[word * 32 + 30] = uint8_t(bytes >> 8);
    input[word * 32 + 31] = uint8_t(bytes);
  };
  sizeAt(0, base);
  sizeAt(1, exponent);
  sizeAt(2, modulus);
  if (base) input[96 + base - 1] = 2;
  if (exponent) input[96 + base + exponent - 1] = exponent == 1 ? 16 : 1;
  if (modulus) input.back() = 17;
  return input;
}
}

TEST_CASE("Osaka MODEXP checks each operand at 1023, 1024 and 1025 bytes",
          "[osaka-modexp-profile]") {
  const int axis = GENERATE(0, 1, 2);
  const uint16_t length = GENERATE(1023, 1024, 1025);
  CAPTURE(axis, length);
  const uint16_t modulus = axis == 2 ? length : 1;
  const auto input = modexpInput(axis == 0 ? length : 1, axis == 1 ? length : 1, modulus);
  Bytes expected(modulus, 0);
  expected.back() = axis == 1 ? 2 : 1;

  Gas historical(budget);
  CHECK(precompiles::modexp(input, historical) == expected);
  const uint64_t oldCharge = axis == 1
    ? (length == 1023 ? 2642 : length == 1024 ? 2645 : 2648)
    : (length == 1025 ? 22188 : 21845);
  CHECK(uint64_t(historical) == budget - oldCharge);

  Gas active(budget);
  if (length == 1025) {
    CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, active), PrecompileFailure);
    CHECK(uint64_t(active) == 0);
  } else {
    CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, active) == expected);
    const uint64_t charge = axis == 1 ? (length == 1023 ? 253696 : 253952) : 131072;
    CHECK(uint64_t(active) == budget - charge);
  }
}

TEST_CASE("Osaka MODEXP prices cheap inputs and full-width headers",
          "[osaka-modexp-profile]") {
  Gas empty(500);
  CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, {}, empty).empty());
  CHECK(uint64_t(empty) == 0);

  Gas insufficient(499);
  CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, {}, insufficient), OutOfGas);
  CHECK(uint64_t(insufficient) == 0);

  const auto cheapLegacy = modexpInput(0, 1025, 0);
  Gas legacy(200);
  CHECK(precompiles::modexp(cheapLegacy, legacy).empty());
  CHECK(uint64_t(legacy) == 0);

  for (const auto& input : {Bytes{0x80}, cheapLegacy}) {
    Gas gas(budget);
    CHECK_THROWS_AS(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, gas), PrecompileFailure);
    CHECK(uint64_t(gas) == 0);
  }
}

TEST_CASE("Osaka MODEXP doubles the exponent tail and transitions at 32 operand bytes",
          "[osaka-modexp-profile]") {
  for (const uint16_t base : {32, 33}) {
    CAPTURE(base);
    auto input = modexpInput(base, 33, 1);
    input[96 + base] = 1; // 248 head-bit shifts and one length-tail byte.
    input.back() = 1;
    Gas gas(budget);
    CHECK(PrecompiledContractExecutor::executeOsaka(modexpAddress, input, gas) == Bytes{0});
    CHECK(uint64_t(gas) == budget - (base == 32 ? 4224 : 13200));
  }
}
