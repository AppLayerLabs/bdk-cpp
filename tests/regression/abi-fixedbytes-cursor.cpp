#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/abi.h"
#include <array>
#include <limits>
#include <tuple>

namespace TFixedBytes {
Bytes word(uint64_t value) {
  Bytes out(32, 0);
  for (size_t i = 0; i < 8; ++i) out[31-i] = uint8_t(value >> (8*i));
  return out;
}
Bytes fixed(std::initializer_list<uint8_t> value) {
  Bytes out(32, 0); std::copy(value.begin(), value.end(), out.begin()); return out;
}
Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes out; for (const auto& part : parts) out.insert(out.end(), part.begin(), part.end()); return out;
}
}

TEST_CASE("Independent FixedBytes widths preserve every local cursor and reject incomplete words",
          "[regression][fixedbytes-cursor-edge]") {
  using namespace TFixedBytes;
  const auto check = []<size_t N>(std::integral_constant<size_t, N>) {
    for (const uint64_t start : {0ULL, 32ULL, 96ULL}) {
      CAPTURE(N, start);
      Bytes payload(32, 0);
      for (size_t i = 0; i < N; ++i) payload[i] = uint8_t((17*N + 13*i) % 255 + 1);
      Bytes wire(start, 0x99);
      wire.insert(wire.end(), payload.begin(), payload.end());
      const auto tail = word(0x1122334455667788ULL);
      wire.insert(wire.end(), tail.begin(), tail.end());
      const View<Bytes> view(wire);
      ABI::Decoder::DecodeContext context(view);
      uint64_t cursor = start;
      const auto actual = ABI::Decoder::decodeValue<FixedBytes<N>>(view, cursor, context);
      REQUIRE(actual.asBytes() == Bytes(payload.begin(), payload.begin()+N));
      REQUIRE(cursor == start + 32);
      REQUIRE(ABI::Decoder::decodeValue<uint256_t>(view, cursor, context) == uint256_t(0x1122334455667788ULL));
      REQUIRE(cursor == start + 64);
      wire.resize(start + 31);
      const View<Bytes> shortView(wire);
      ABI::Decoder::DecodeContext shortContext(shortView);
      cursor = start;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeValue<FixedBytes<N>>(shortView, cursor, shortContext), std::length_error);
      REQUIRE(cursor == start);
    }
    const Bytes wire(64, 0);
    const View<Bytes> view(wire);
    for (const uint64_t start : {uint64_t(33), uint64_t(64), UINT64_MAX-31, UINT64_MAX}) {
      ABI::Decoder::DecodeContext context(view);
      uint64_t cursor = start;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeValue<FixedBytes<N>>(view, cursor, context), std::length_error);
      REQUIRE(cursor == start);
    }
  };
  [&]<size_t... I>(std::index_sequence<I...>) {
    (check(std::integral_constant<size_t, I+1>{}), ...);
  }(std::make_index_sequence<32>{});
}

TEST_CASE("FixedBytes inside dynamic tuple vectors retains element-local offsets and outer siblings",
          "[regression][fixedbytes-cursor-edge]") {
  using namespace TFixedBytes;
  // Outer vector offset=64; sibling=77; length=2. Element offsets are based
  // AFTER the length: tuple0 at 160 (relative64), tuple1 at288 (relative192).
  // Each tuple has a local string offset64 and a distinct one-byte tail.
  const Bytes wire = concat({word(64),word(77),word(2),word(64),word(192),
    fixed({0x11,0x22,0x33,0x44}),word(64),word(1),fixed({'A'}),
    fixed({0x55,0x66,0x77,0x88}),word(64),word(1),fixed({'B'})});
  const auto result = ABI::Decoder::decodeData<std::vector<std::tuple<Bytes4,std::string>>,uint256_t>(wire);
  const auto& elements = std::get<0>(result);
  REQUIRE(elements.size() == 2);
  CHECK(std::get<0>(elements[0]) == Bytes4(Bytes{0x11,0x22,0x33,0x44}));
  CHECK(std::get<1>(elements[0]) == "A");
  CHECK(std::get<0>(elements[1]) == Bytes4(Bytes{0x55,0x66,0x77,0x88}));
  CHECK(std::get<1>(elements[1]) == "B");
  CHECK(std::get<1>(result) == uint256_t(77));
}

TEST_CASE("Legacy FixedBytes array consumes its complete inline body before the next field",
          "[regression][fixedbytes-cursor-edge]") {
  using namespace TFixedBytes;
  const auto wire = concat({word(2),fixed({1,2,3,4}),fixed({5,6,7,8}),word(77)});
  const auto result = ABI::Decoder::decodeData<std::array<Bytes4,2>,uint256_t>(wire);
  CHECK(std::get<0>(result)[0] == Bytes4(Bytes{1,2,3,4}));
  CHECK(std::get<0>(result)[1] == Bytes4(Bytes{5,6,7,8}));
  CHECK(std::get<1>(result) == uint256_t(77));
}
