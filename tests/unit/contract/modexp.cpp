/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/precompiles/precompiles.h"
#include "contract/gas.h"
#include "contract/outofgas.h"
#include "utils/uintconv.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>

// Counting global allocator used only by the bounded-pre-work oracle below.
// While tracking is disabled every allocation is a plain malloc/free pair, so
// the rest of the test binary is unaffected.
namespace {
std::atomic<bool> g_trackAllocations{false};
std::atomic<std::size_t> g_trackedBytes{0};
}

void* operator new(std::size_t size) {
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) throw std::bad_alloc();
  if (g_trackAllocations.load(std::memory_order_relaxed)) {
    g_trackedBytes.fetch_add(size, std::memory_order_relaxed);
  }
  return p;
}

void* operator new[](std::size_t size) {
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) throw std::bad_alloc();
  if (g_trackAllocations.load(std::memory_order_relaxed)) {
    g_trackedBytes.fetch_add(size, std::memory_order_relaxed);
  }
  return p;
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p != nullptr && g_trackAllocations.load(std::memory_order_relaxed)) {
    g_trackedBytes.fetch_add(size, std::memory_order_relaxed);
  }
  return p;
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p != nullptr && g_trackAllocations.load(std::memory_order_relaxed)) {
    g_trackedBytes.fetch_add(size, std::memory_order_relaxed);
  }
  return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {

void appendWord(Bytes& out, uint64_t value) {
  for (int i = 0; i < 24; ++i) out.push_back(0);
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<uint8_t>((value >> shift) & 0xff));
  }
}

Bytes makeInput(uint64_t baseLen, uint64_t expLen, uint64_t modLen,
                const Bytes& operands) {
  Bytes input;
  appendWord(input, baseLen);
  appendWord(input, expLen);
  appendWord(input, modLen);
  input.insert(input.end(), operands.begin(), operands.end());
  return input;
}

Bytes fromHex(const std::string& hex) {
  Bytes out;
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    unsigned value = 0;
    for (int j = 0; j < 2; ++j) {
      const char c = hex[i + j];
      unsigned digit = 0;
      if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
      else digit = static_cast<unsigned>(c - 'A' + 10);
      value = value * 16 + digit;
    }
    out.push_back(static_cast<uint8_t>(value));
  }
  return out;
}

uint256_t gasLeft(const Gas& gas) {
  return static_cast<uint256_t>(gas);
}

} // namespace

TEST_CASE("MODEXP common semantics", "[modexp-common-semantics]") {
  // Output is exactly modLen bytes, right aligned: the magnitude 3 in a two
  // byte modulus field is {0x00, 0x03}, never {0x03, 0x00}.
  SECTION("result is right-aligned and zero padded to modLen") {
    Bytes input = makeInput(1, 1, 2, Bytes{0x02, 0x03, 0x00, 0x05});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00, 0x03});
    REQUIRE(gasLeft(gas) == 0);
  }

  // A declared operand that is short in the input is virtually right-zero
  // padded: the bytes present are the most significant ones. A one-byte 0x05
  // in a two-byte modulus slot is 0x0500, so 2^3 mod 0x0500 == 8.
  SECTION("missing trailing operand bytes read as least-significant zeros") {
    Bytes input = makeInput(1, 1, 2, Bytes{0x02, 0x03, 0x05});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00, 0x08});
    REQUIRE(gasLeft(gas) == 0);
  }

  // Bytes beyond baseLen + expLen + modLen are ignored, not rejected.
  SECTION("trailing bytes after the declared operands are ignored") {
    Bytes input = makeInput(1, 1, 2, Bytes{0x02, 0x03, 0x00, 0x05});
    input.push_back(0xde);
    input.push_back(0xad);
    input.push_back(0xbe);
    input.push_back(0xef);
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00, 0x03});
    REQUIRE(gasLeft(gas) == 0);
  }

  // Empty input means three zero length words: minimum gas, empty output.
  SECTION("empty input is a valid all-zero call") {
    Bytes input;
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output.empty());
    REQUIRE(gasLeft(gas) == 0);
  }

  // Header-only calls must not require the declared operand bytes to exist.
  SECTION("header-only input with modLen zero yields empty output") {
    Bytes input = makeInput(1, 1, 0, Bytes{});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output.empty());
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("header-only input with non-zero modLen yields zero bytes") {
    Bytes input = makeInput(1, 1, 2, Bytes{});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00, 0x00});
    REQUIRE(gasLeft(gas) == 0);
  }

  // modSize == 0 is an empty result even when operand bytes are present.
  SECTION("modLen zero with operand bytes yields empty output") {
    Bytes input = makeInput(1, 1, 0, Bytes{0x02, 0x03});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output.empty());
    REQUIRE(gasLeft(gas) == 0);
  }

  // A zero modulus has no remainder: modLen zero bytes, no division by zero.
  SECTION("zero modulus yields modLen zero bytes") {
    Bytes input = makeInput(1, 1, 2, Bytes{0x02, 0x03, 0x00, 0x00});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00, 0x00});
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("modulus one yields a zero remainder") {
    Bytes input = makeInput(1, 1, 1, Bytes{0x02, 0x03, 0x01});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00});
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("zero exponent yields one") {
    Bytes input = makeInput(1, 1, 1, Bytes{0x02, 0x00, 0x07});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x01});
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("zero base yields zero") {
    Bytes input = makeInput(1, 1, 1, Bytes{0x00, 0x03, 0x07});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00});
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("zero result is emitted as modLen zero bytes") {
    Bytes input = makeInput(1, 1, 1, Bytes{0x02, 0x03, 0x08});
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes{0x00});
    REQUIRE(gasLeft(gas) == 0);
  }

  // Independent Fermat oracle: 3^(p-1) mod p == 1 for the secp256k1 prime p.
  SECTION("Fermat little theorem vector on the secp256k1 prime") {
    const Bytes p = fromHex(
      "fffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc2f");
    const Bytes pMinusOne = fromHex(
      "fffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc2e");
    REQUIRE(p.size() == 32);
    REQUIRE(pMinusOne.size() == 32);

    Bytes operands;
    operands.push_back(0x03);
    operands.insert(operands.end(), pMinusOne.begin(), pMinusOne.end());
    operands.insert(operands.end(), p.begin(), p.end());

    Bytes input = makeInput(1, 32, 32, operands);
    Gas gas(1360);
    const Bytes output = precompiles::modexp(input, gas);

    Bytes expected(32, 0x00);
    expected.back() = 0x01;
    REQUIRE(output == expected);
    REQUIRE(gasLeft(gas) == 0);
  }

  // Gas uses only the first min(32, expLen) exponent bytes. A 0x01 in the most
  // significant head byte of a 33-byte exponent contributes 8 * 1 + 248.
  SECTION("gas uses the exponent head, not the full exponent") {
    Bytes operands(64, 0x00);
    Bytes expBytes(33, 0x00);
    expBytes[0] = 0x01;
    operands.insert(operands.end(), expBytes.begin(), expBytes.end());
    Bytes modBytes(64, 0x00);
    modBytes.back() = 0x01;
    operands.insert(operands.end(), modBytes.begin(), modBytes.end());

    Bytes input = makeInput(64, 33, 64, operands);
    Gas gas(5461);
    Bytes output;
    REQUIRE_NOTHROW(output = precompiles::modexp(input, gas));
    REQUIRE(output == Bytes(64, 0x00));
    REQUIRE(gasLeft(gas) == 0);
  }

  // Tail bytes past the 32-byte head still count through expLen - 32; a zero
  // head adds zero.
  SECTION("zero exponent head adds zero to the adjusted length") {
    Bytes operands(64, 0x00);
    Bytes expBytes(33, 0x00);
    expBytes.back() = 0x01;
    operands.insert(operands.end(), expBytes.begin(), expBytes.end());
    Bytes modBytes(64, 0x00);
    modBytes.back() = 0x01;
    operands.insert(operands.end(), modBytes.begin(), modBytes.end());

    Bytes input = makeInput(64, 33, 64, operands);
    Gas gas(200);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes(64, 0x00));
    REQUIRE(gasLeft(gas) == 0);
  }

  SECTION("all-zero exponent head still charges the tail length") {
    Bytes operands(128, 0x00);
    Bytes expBytes(33, 0x00);
    operands.insert(operands.end(), expBytes.begin(), expBytes.end());
    Bytes modBytes(128, 0x00);
    modBytes.back() = 0x01;
    operands.insert(operands.end(), modBytes.begin(), modBytes.end());

    Bytes input = makeInput(128, 33, 128, operands);
    Gas gas(682);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes(128, 0x00));
    REQUIRE(gasLeft(gas) == 0);
  }

  // Exact gas boundary: cost - 1 fails, cost succeeds exactly, cost + 1 leaves
  // one unit. The vector's cost is max(200, 1 * 1 / 3) == 200.
  SECTION("gas boundary is exact") {
    Bytes input = makeInput(1, 1, 2, Bytes{0x02, 0x03, 0x00, 0x05});

    Gas tooLittle(199);
    REQUIRE_THROWS_AS(precompiles::modexp(input, tooLittle), OutOfGas);

    Gas exact(200);
    REQUIRE(precompiles::modexp(input, exact) == Bytes{0x00, 0x03});
    REQUIRE(gasLeft(exact) == 0);

    Gas oneMore(201);
    REQUIRE(precompiles::modexp(input, oneMore) == Bytes{0x00, 0x03});
    REQUIRE(gasLeft(oneMore) == 1);
  }

  // The pre-existing 65535 operand cap is retained.
  SECTION("length word above the 65535 cap is rejected") {
    Bytes input = makeInput(65536, 0, 0, Bytes{});
    Gas gas(200);
    REQUIRE_THROWS_AS(precompiles::modexp(input, gas), std::invalid_argument);
  }

  // Length words are read as full 256-bit values before narrowing, so a word
  // with the top bit set is rejected instead of wrapping into a small length.
  SECTION("high-bit length word is rejected before narrowing") {
    Bytes input;
    input.push_back(0x80);
    input.insert(input.end(), 31, 0x00);
    appendWord(input, 0);
    appendWord(input, 0);
    Gas gas(200);
    REQUIRE_THROWS_AS(precompiles::modexp(input, gas), std::invalid_argument);
  }

  // 65535 / 1 / 65535 with no operand bytes: complexity is ceil(65535/8)^2 =
  // 2^26 and the adjusted exponent length is 1, so cost is floor(2^26 / 3).
  SECTION("65535 byte header-only call charges the full complexity") {
    Bytes input = makeInput(65535, 1, 65535, Bytes{});
    Gas gas(22369621);
    const Bytes output = precompiles::modexp(input, gas);
    REQUIRE(output == Bytes(65535, 0x00));
    REQUIRE(gasLeft(gas) == 0);
  }

  // Gas is charged before any operand is imported or the output is allocated.
  // With zero gas the call must fail after touching only a bounded amount of
  // memory, never after materialising three 65535-byte operands.
  SECTION("gas is charged before operand import and output allocation") {
    Bytes input = makeInput(65535, 65535, 65535, Bytes{});
    input.resize(96 + 3 * 65535, 0xff);

    Gas gas(0);
    g_trackedBytes.store(0, std::memory_order_relaxed);
    g_trackAllocations.store(true, std::memory_order_relaxed);
    bool threw = false;
    try {
      precompiles::modexp(input, gas);
    } catch (const OutOfGas&) {
      threw = true;
    }
    g_trackAllocations.store(false, std::memory_order_relaxed);

    REQUIRE(threw);
    REQUIRE(g_trackedBytes.load(std::memory_order_relaxed) < 4096);
  }
}
