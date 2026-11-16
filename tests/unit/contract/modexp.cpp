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

TEST_CASE("MODEXP checks literal truncation and fixed output independently",
          "[modexp-common-edge]") {
  // 2^9 mod 257 == 255, encoded 00ff. Prefix99 has modulus 0x0100,
  // so it gives 0000. This distinguishes virtual padding and right alignment.
  const Bytes full = makeInput(1,1,2,Bytes{2,9,1,1});
  for (size_t length = 0; length <= full.size(); ++length) {
    CAPTURE(length);
    const Bytes prefix(full.begin(),full.begin()+length);
    const Bytes expected = length < 96 ? Bytes{} :
      (length == 100 ? Bytes{0,0xff} : Bytes{0,0});
    for (const uint64_t budget : {199ULL,200ULL,201ULL}) {
      CAPTURE(budget);
      Gas gas(budget);
      if (budget == 199) CHECK_THROWS_AS(precompiles::modexp(prefix,gas), OutOfGas);
      else {
        CHECK(precompiles::modexp(prefix,gas) == expected);
        CHECK(gasLeft(gas) == budget-200);
      }
    }
  }
  Bytes trailer = full;
  trailer.insert(trailer.end(), {0xde,0xad,0xbe,0xef});
  Gas gas(200);
  CHECK(precompiles::modexp(trailer,gas) == Bytes{0,0xff});
  CHECK(gasLeft(gas) == 0);
}

TEST_CASE("MODEXP small arithmetic corpus uses repeated modular multiplication",
          "[modexp-common-edge]") {
  // Independent bounded integer oracle, with no multiprecision, import/export,
  // or square-and-multiply helper shared with the production implementation.
  for (uint64_t base = 0; base < 18; ++base) {
    for (uint64_t exponent = 0; exponent < 10; ++exponent) {
      for (const uint64_t modulus : {0ULL,1ULL,2ULL,5ULL,17ULL,257ULL}) {
        CAPTURE(base,exponent,modulus);
        uint64_t residue = modulus > 1 ? 1 : 0;
        if (modulus > 1) {
          for (uint64_t i = 0; i < exponent; ++i) residue = residue*base % modulus;
        }
        const Bytes expected{uint8_t(residue >> 8),uint8_t(residue)};
        const Bytes input = makeInput(1,1,2,
          Bytes{uint8_t(base),uint8_t(exponent),uint8_t(modulus >> 8),uint8_t(modulus)});
        Gas gas(201);
        CHECK(precompiles::modexp(input,gas) == expected);
        CHECK(gasLeft(gas) == 1);
      }
    }
  }
}

TEST_CASE("MODEXP unmasks exponent head tail and zero-head gas edges",
          "[modexp-common-edge]") {
  struct Vector { size_t exponentLength; size_t headPosition; uint8_t head; uint8_t tail; uint64_t cost; };
  // maxlen129 -> ceil(129/8)^2 == 289. Independent adjusted counts:
  // 255, 1, 256, 8, 256, 256, 263. None of the zero-head long cases
  // hides a one-iteration error behind minimum200.
  const Vector vectors[] = {
    {32,0,0x80,0,24565}, {32,31,1,1,200},
    {33,0,1,0x80,24661}, {33,0,0,0x80,770},
    {64,0,0,0x80,24661}, {64,31,1,0x80,24661},
    {33,0,0x80,1,25335}
  };
  for (const auto& v : vectors) {
    CAPTURE(v.exponentLength,v.headPosition,v.head,v.tail,v.cost);
    Bytes operands(129,0);
    Bytes exponent(v.exponentLength,0);
    exponent[v.headPosition] = v.head;
    // For len32, the last byte belongs to the head; it is intentional here.
    exponent.back() = v.tail;
    operands.insert(operands.end(),exponent.begin(),exponent.end());
    operands.insert(operands.end(),129,0);
    operands.back() = 1; // unit modulus makes the mathematical output literal
    const Bytes input = makeInput(129,v.exponentLength,129,operands);
    Gas low(v.cost-1);
    CHECK_THROWS_AS(precompiles::modexp(input,low), OutOfGas);
    for (const uint64_t extra : {0ULL,1ULL}) {
      Gas gas(v.cost+extra);
      CHECK(precompiles::modexp(input,gas) == Bytes(129,0));
      CHECK(gasLeft(gas) == extra);
    }
  }
  // Only the first exponent byte is physically present, but its weight is
  // still 2^248 in the virtual 32-byte head. modLen0 keeps output empty.
  Bytes partial(129,0);
  partial.push_back(1);
  const Bytes input = makeInput(129,33,0,partial);
  Gas low(24660);
  CHECK_THROWS_AS(precompiles::modexp(input,low), OutOfGas);
  Gas exact(24661);
  CHECK(precompiles::modexp(input,exact).empty());
  CHECK(gasLeft(exact) == 0);
}

TEST_CASE("MODEXP preserves full width cap checks in all three length fields",
          "[modexp-common-edge]") {
  for (const size_t field : {size_t(0),size_t(32),size_t(64)}) {
    // Every byte above the retained uint16 domain must survive decoding.
    for (size_t byte = 0; byte < 30; ++byte) {
      CAPTURE(field,byte);
      Bytes input(96,0);
      input[field+byte] = 1;
      Gas gas(201);
      CHECK_THROWS_AS(precompiles::modexp(input,gas), std::invalid_argument);
      CHECK(gasLeft(gas) == 201);
      // Missing header bytes are right-zero padding, not left-zero padding.
      input.resize(field+byte+1);
      Gas partialGas(201);
      CHECK_THROWS_AS(precompiles::modexp(input,partialGas), std::invalid_argument);
    }
  }
}

TEST_CASE("MODEXP rejects unpaid declared work before allocation",
          "[modexp-common-edge]") {
  // No huge physical operands. Declared base/modulus65535 has raw cost22369621.
  // Count only the production call, with an exception-safe tracking lifetime.
  const Bytes input = makeInput(65535,0,65535,Bytes{});
  for (const uint64_t budget : {0ULL,22369620ULL}) {
    CAPTURE(budget);
    Gas gas(budget);
    bool outOfGas = false;
    struct Tracking {
      Tracking() {
        g_trackedBytes.store(0,std::memory_order_relaxed);
        g_trackAllocations.store(true,std::memory_order_relaxed);
      }
      ~Tracking() { g_trackAllocations.store(false,std::memory_order_relaxed); }
    };
    {
      Tracking tracking;
      try { (void)precompiles::modexp(input,gas); }
      catch (const OutOfGas&) { outOfGas = true; }
    }
    CHECK(outOfGas);
    CHECK(g_trackedBytes.load(std::memory_order_relaxed) < 4096);
  }
}
