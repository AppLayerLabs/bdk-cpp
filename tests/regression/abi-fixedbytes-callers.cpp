#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/abi.h"
#include <tuple>

TEST_CASE("Every FixedBytes padding position rejects without advancing the local cursor",
          "[regression][fixedbytes-callers]") {
  const auto check = []<size_t N>(std::integral_constant<size_t, N>) {
    Bytes wire(128, 0);
    for (size_t i = 0; i < N; ++i) wire[32+i] = uint8_t(i+1);
    wire[95] = 77; // independently authored following uint256 word
    for (size_t pad = N; pad < 32; ++pad) {
      CAPTURE(N, pad);
      wire[32+pad] = 0x80;
      const View<Bytes> view(wire);
      ABI::Decoder::DecodeContext context(view);
      uint64_t cursor = 32;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeValue<FixedBytes<N>>(view, cursor, context), std::invalid_argument);
      CHECK(cursor == 32);
      wire[32+pad] = 0;
    }
    const View<Bytes> view(wire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 32;
    CHECK(ABI::Decoder::decodeValue<FixedBytes<N>>(view, cursor, context).asBytes() ==
          Bytes(wire.begin()+32, wire.begin()+32+N));
    REQUIRE(cursor == 64);
    CHECK(ABI::Decoder::decodeValue<uint256_t>(view, cursor, context) == uint256_t(77));
    CHECK(cursor == 96); // trailing bytes are permitted, not consumed
  };
  [&]<size_t... I>(std::index_sequence<I...>) {
    (check(std::integral_constant<size_t, I+1>{}), ...);
  }(std::make_index_sequence<32>{});
}

TEST_CASE("FixedBytes padding validation composes with legacy arrays and tuple siblings",
          "[regression][fixedbytes-callers]") {
  // Legacy std::array is length-prefixed inline here, preserving its T[] ABI.
  Bytes wire(128, 0);
  wire[31] = 2;
  wire[32] = 0x11; wire[64] = 0x22; wire[127] = 77;
  const auto good = ABI::Decoder::decodeData<std::tuple<std::array<Bytes4,2>,uint256_t>>(wire);
  CHECK(std::get<0>(std::get<0>(good))[0] == Bytes4(Bytes{0x11,0,0,0}));
  CHECK(std::get<0>(std::get<0>(good))[1] == Bytes4(Bytes{0x22,0,0,0}));
  CHECK(std::get<1>(std::get<0>(good)) == uint256_t(77));
  for (const size_t position : {size_t(36),size_t(63),size_t(68),size_t(95)}) {
    CAPTURE(position);
    wire[position] = 1;
    // A named callable keeps Catch's preprocessor away from template commas.
    const auto decode = [&] { return ABI::Decoder::decodeData<std::tuple<std::array<Bytes4,2>,uint256_t>>(wire); };
    CHECK_THROWS_AS(decode(), std::invalid_argument);
    wire[position] = 0;
  }
}
