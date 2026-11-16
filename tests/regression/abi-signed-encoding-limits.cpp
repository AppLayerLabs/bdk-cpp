#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/abi.h"
#include <array>
#include <tuple>

TEST_CASE("Signed encoding covers every byte carry boundary with public construction histories",
          "[signed-edge]") {
  for (unsigned bytes = 1; bytes < 32; ++bytes) {
    CAPTURE(bytes);
    const int256_t power = int256_t(1) << (bytes*8);
    Bytes exact(32,0xff);
    std::fill(exact.end()-bytes,exact.end(),0);
    Bytes next = exact;
    next.back() = 1;
    Bytes previous(32,0xff);
    previous[31-bytes] = 0xfe;
    const std::pair<int256_t,Bytes> vectors[] = {
      {-power,exact},{-power+1,next},{-power-1,previous}
    };
    for (const auto& [value,expected] : vectors) {
      CHECK(ABI::Encoder::encodeInt(value) == expected);
      CHECK(ABI::EventEncoder::TypeEncoder<int256_t>::encode(value) == expected);
      const int256_t decimal(value.convert_to<std::string>());
      CHECK(ABI::Encoder::encodeInt(decimal) == expected);
      int256_t assigned = 123;
      assigned = value;
      CHECK(ABI::Encoder::encodeInt(assigned) == expected);
      int256_t arithmetic = value + 17;
      arithmetic -= 17;
      CHECK(ABI::Encoder::encodeInt(arithmetic) == expected);
    }
  }
}

TEST_CASE("Signed encoding compares composite event preimages with literal words",
          "[signed-edge]") {
  const Bytes minusOne(32,0xff);
  Bytes minusTwo(32,0xff); minusTwo.back() = 0xfe;
  Bytes minus256(32,0xff); minus256.back() = 0;
  Bytes min136(32,0xff);
  std::fill(min136.begin()+15,min136.end(),0);
  min136[15] = 0x80;
  const auto join = [](std::initializer_list<Bytes> words) {
    Bytes out; for (const auto& word : words) out.insert(out.end(),word.begin(),word.end()); return out;
  };
  const auto pair = std::make_tuple(int24_t(-256),int136_t(-(int256_t(1)<<135)));
  using Pair = std::remove_cv_t<decltype(pair)>;
  const Bytes pairPreimage = join({minus256,min136});
  CHECK(ABI::EventEncoder::TypeEncoder<Pair>::encode(pair) == pairPreimage);
  CHECK(ABI::EventEncoder::encodeTopicSignature(pair) == Utils::sha3(pairPreimage));
  const std::vector<int24_t> vector{int24_t(-1),int24_t(-2),int24_t(-256)};
  using Vector = std::remove_cv_t<decltype(vector)>;
  const Bytes elements = join({minusOne,minusTwo,minus256});
  CHECK(ABI::EventEncoder::TypeEncoder<Vector>::encode(vector) == elements);
  CHECK(ABI::EventEncoder::encodeTopicSignature(vector) == Utils::sha3(elements));
  const std::array<int24_t,3> array{int24_t(-1),int24_t(-2),int24_t(-256)};
  using Array = std::remove_cv_t<decltype(array)>;
  CHECK(ABI::EventEncoder::TypeEncoder<Array>::encode(array) == elements);
  Bytes length(32,0); length.back() = 3;
  const Bytes legacyArray = join({length,minusOne,minusTwo,minus256});
  CHECK(ABI::Encoder::TypeEncoder<Array>::encode(array) == legacyArray);
  // Legacy std::array indexed topic recognition itself is tested elsewhere.
}

TEST_CASE("Signed encoding separates public ABI schema from raw positive int136 storage domain",
          "[signed-edge]") {
  for (const int136_t value : {int136_t(1)<<135,(int136_t(1)<<135)+1}) {
    CAPTURE(value);
    const auto raw = IntConv::int136ToBytes(value);
    CHECK(raw.front() == 0x80);
    CHECK(IntConv::bytesToInt136(raw) == value);
    CHECK_THROWS_AS(ABI::Encoder::encodeData(value), std::out_of_range);
    CHECK_THROWS_AS(ABI::EventEncoder::encodeTopicSignature(value), std::out_of_range);
  }
}
