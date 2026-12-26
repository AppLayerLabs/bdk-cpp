#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/abi.h"
#include "contract/templates/snailtracer.h"
#include "contract/templates/snailtraceroptimized.h"
#include "utils/db.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <tuple>
#include <unistd.h>

namespace TSigned {
using Types = std::tuple<int8_t,int16_t,int24_t,int32_t,int40_t,int48_t,int56_t,int64_t,
  int72_t,int80_t,int88_t,int96_t,int104_t,int112_t,int120_t,int128_t,
  int136_t,int144_t,int152_t,int160_t,int168_t,int176_t,int184_t,int192_t,
  int200_t,int208_t,int216_t,int224_t,int232_t,int240_t,int248_t,int256_t>;

template<size_t I> void width() {
  using T = std::tuple_element_t<I,Types>;
  constexpr size_t bytes = I+1;
  const int256_t limit = int256_t(1) << (bytes*8-1);
  const T minimum(-limit), maximum(limit-1);
  // Expected words come from declared sign-bit position and literal fills,
  // independently of magnitude export, complement/carry, and the decoder.
  Bytes minWord(32,0xff), maxWord(32,0);
  std::fill(minWord.end()-bytes,minWord.end(),0);
  minWord[32-bytes] = 0x80;
  std::fill(maxWord.end()-bytes,maxWord.end(),0xff);
  maxWord[32-bytes] = 0x7f;
  CAPTURE(bytes);
  CHECK(ABI::Encoder::encodeData(minimum) == minWord);
  CHECK(ABI::Encoder::encodeData(maximum) == maxWord);
  CHECK(ABI::EventEncoder::TypeEncoder<T>::encode(minimum) == minWord);
  CHECK(ABI::EventEncoder::TypeEncoder<T>::encode(maximum) == maxWord);
  CHECK(ABI::EventEncoder::encodeTopicSignature(minimum).asBytes() == minWord);
  CHECK(ABI::EventEncoder::encodeTopicSignature(maximum).asBytes() == maxWord);
  // int24 and the other custom aliases have M magnitude bits plus sign.
  // Native signed aliases have only M-1 value bits, so cannot hold these.
  if constexpr (!std::is_integral_v<T>) {
    const T above(limit), below(-limit-1);
    CHECK_THROWS_AS(ABI::Encoder::encodeData(above), std::out_of_range);
    CHECK_THROWS_AS(ABI::Encoder::encodeData(below), std::out_of_range);
    CHECK_THROWS_AS(ABI::EventEncoder::TypeEncoder<T>::encode(above), std::out_of_range);
    CHECK_THROWS_AS(ABI::EventEncoder::encodeTopicSignature(below), std::out_of_range);
    CHECK_THROWS_AS(ABI::Encoder::encodeData(std::vector<T>{T(0),above}), std::out_of_range);
    CHECK_THROWS_AS(ABI::EventEncoder::encodeTopicSignature(std::make_tuple(T(0),below)), std::out_of_range);
  }
}
}

TEST_CASE("Signed ABI declaration boundaries and recursive range guards", "[abi-signed]") {
  [&]<size_t... I>(std::index_sequence<I...>) { (TSigned::width<I>(),...); }(std::make_index_sequence<32>{});
  const int256_t outside = int256_t(1) << 255;
  CHECK_THROWS_AS(ABI::Encoder::encodeInt(outside), std::out_of_range);
  CHECK_THROWS_AS(ABI::Encoder::encodeInt(-outside-1), std::out_of_range);
}

TEST_CASE("Signed ABI independent negative carry words and storage helper controls", "[abi-signed]") {
  const std::pair<int256_t,const char*> vectors[] = {
    {0,"0000000000000000000000000000000000000000000000000000000000000000"},
    {1,"0000000000000000000000000000000000000000000000000000000000000001"},
    {-1,"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"},
    {-2,"fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffe"},
    {-256,"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff00"},
    {-65536,"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff0000"},
    {-(int256_t(1)<<255),"8000000000000000000000000000000000000000000000000000000000000000"}
  };
  for (const auto& [value,hex] : vectors) {
    CAPTURE(hex);
    const Bytes expected = Hex::toBytes(hex);
    CHECK(ABI::Encoder::encodeInt(value) == expected);
    CHECK(ABI::Encoder::encodeData(value) == expected);
    CHECK(ABI::EventEncoder::encodeTopicSignature(value).asBytes() == expected);
    const auto raw = IntConv::int256ToBytes(value);
    CHECK(Bytes(raw.begin(),raw.end()) == expected);
    int256_t history = (int256_t(1)<<240) + value;
    history -= int256_t(1)<<240;
    CHECK(ABI::Encoder::encodeInt(history) == expected);
  }
}

TEST_CASE("Capture old Snail scene producer and reload complete dump", "[signed-scene-old-producer]") {
  const Address address(Hex::toBytes("0000000000000000000000000000000000000a01"));
  const Address creator(Hex::toBytes("0000000000000000000000000000000000000a02"));
  std::ofstream fixture("signed-scene-producer.hex",std::ios::trunc);
  REQUIRE(fixture.good());
  const auto capture = [&]<typename Tracer,typename Int>() {
    Tracer tracer(Int(2),Int(2),address,creator,uint64_t(1));
    const auto batch = tracer.dump();
    const std::string name = std::is_same_v<Tracer,SnailTracer> ? "normal" : "optimized";
    for (const auto& entry : batch.getPuts()) {
      fixture << name << ' ' << Hex::fromBytes(entry.key).get() << ' ' << Hex::fromBytes(entry.value).get() << '\n';
    }
    const auto path = std::filesystem::temp_directory_path()/
      ("bdk-signed-scene-"+name+std::to_string(::getpid()));
    {
      DB db(path);
      REQUIRE(db.putBatch(batch));
      Tracer loaded(address,db);
      const auto after = loaded.dump();
      REQUIRE(after.getPuts().size() == batch.getPuts().size());
      for (size_t i=0;i<batch.getPuts().size();++i) {
        CHECK(after.getPuts()[i].key == batch.getPuts()[i].key);
        CHECK(after.getPuts()[i].value == batch.getPuts()[i].value);
      }
    }
    std::filesystem::remove_all(path);
  };
  capture.template operator()<SnailTracer,int256_t>();
  capture.template operator()<SnailTracerOptimized,int136_t>();
  fixture.flush();
  REQUIRE(fixture.good());
}
