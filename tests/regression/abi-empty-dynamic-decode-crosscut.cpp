#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/abi.h"
#include <array>
#include <string>
#include <tuple>
#include <vector>

namespace TEmptyCrosscut {
Bytes word(uint64_t number) {
  Bytes result(32, 0);
  for (unsigned i = 0; i < 8; ++i) result[31-i] = uint8_t(number >> (8*i));
  return result;
}
Bytes frame(std::initializer_list<Bytes> words) {
  Bytes result;
  for (const auto& item : words) result.insert(result.end(), item.begin(), item.end());
  return result;
}
Bytes b() { Bytes result(32, 0); result[0] = 0x42; return result; }
}

TEST_CASE("Empty tuple string bytes and vector tails accept canonical and aliased boundaries",
          "[regression][regression-abi-empty-dynamic-decode-crosscut][empty-dynamic-crosscut]") {
  using namespace TEmptyCrosscut;
  using Value = std::tuple<std::string, Bytes, std::vector<Bytes>>;
  const Value value{};
  // Root tuple pointer, three tuple-local pointers, then three zero lengths.
  const Bytes literal = frame({word(0x20), word(0x60), word(0x80), word(0xa0),
                               word(0), word(0), word(0)});
  CHECK(ABI::Encoder::encodeData(value) == literal);
  CHECK(std::get<0>(ABI::Decoder::decodeData<Value>(literal)) == value);
  // Each type has the same valid empty length/count body. Shared tail targets
  // are permitted, with no phantom data word beyond the end of this frame.
  const Bytes aliased = frame({word(0x20), word(0x60), word(0x60), word(0x60), word(0)});
  CHECK(std::get<0>(ABI::Decoder::decodeData<Value>(aliased)) == value);
  const Bytes pastEnd = frame({word(0x20), word(0x80), word(0x80), word(0x80), word(0)});
  CHECK_THROWS_AS(ABI::Decoder::decodeData<Value>(pastEnd), std::length_error);
}

TEST_CASE("Legacy array propagates empty padding through vector and preserves scalar cursor",
          "[regression][regression-abi-empty-dynamic-decode-crosscut][empty-dynamic-crosscut]") {
  using namespace TEmptyCrosscut;
  using Legacy = std::array<std::vector<Bytes>, 1>;
  const Legacy value{std::vector<Bytes>{Bytes{0x42}, Bytes{}}};
  // Legacy count, vector offset/count, vector-local offsets, B payload,
  // final empty length + mandatory historical padding, then scalar seven.
  const Bytes literal = frame({word(1), word(0x20), word(2), word(0x40), word(0x80),
                               word(1), b(), word(0), word(0), word(7)});
  CHECK(ABI::Encoder::encodeData(value, uint256_t(7)) == literal);
  const auto decoded = ABI::Decoder::decodeData<Legacy, uint256_t>(literal);
  CHECK(std::get<0>(decoded) == value);
  CHECK(std::get<1>(decoded) == uint256_t(7));
  Bytes nonzeroPadding = literal;
  nonzeroPadding[8*32+31] = 7;
  CHECK_THROWS_AS((ABI::Decoder::decodeData<Legacy, uint256_t>(nonzeroPadding)), std::length_error);
  const Bytes missingPadding = frame({word(1), word(0x20), word(2), word(0x40), word(0x80),
                                      word(1), b(), word(0), word(7)});
  CHECK_THROWS_AS((ABI::Decoder::decodeData<Legacy, uint256_t>(missingPadding)), std::length_error);
}

TEST_CASE("Ordinary vector of dynamic tuples retains minimal final empty tail",
          "[regression][regression-abi-empty-dynamic-decode-crosscut][empty-dynamic-crosscut]") {
  using namespace TEmptyCrosscut;
  using Pair = std::tuple<Bytes, uint256_t>;
  using Values = std::vector<Pair>;
  const Values values{Pair{Bytes{0x42}, uint256_t(8)}, Pair{Bytes{}, uint256_t(7)}};
  // Two vector-local tuple offsets. First tuple has length+data, second
  // ends exactly at its zero-length word, with no legacy array scope.
  const Bytes literal = frame({word(0x20), word(2), word(0x40), word(0xc0),
                               word(0x40), word(8), word(1), b(),
                               word(0x40), word(7), word(0)});
  CHECK(ABI::Encoder::encodeData(values) == literal);
  CHECK(std::get<0>(ABI::Decoder::decodeData<Values>(literal)) == values);
  Bytes truncated = literal;
  truncated.pop_back();
  CHECK_THROWS_AS(ABI::Decoder::decodeData<Values>(truncated), std::length_error);
}

TEST_CASE("Explicit array resets legacy padding inside a vector nested in a legacy array",
          "[regression][regression-abi-empty-dynamic-decode-crosscut][empty-dynamic-crosscut]") {
  using namespace TEmptyCrosscut;
  using Explicit = ABI::FixedArray<Bytes, 2>;
  using Legacy = std::array<std::vector<Explicit>, 1>;
  const Legacy value{std::vector<Explicit>{Explicit{Bytes{0x42}, Bytes{}}}};
  // Legacy count -> vector -> explicit bytes[2]. The explicit type boundary
  // ends the last empty tail at its length, before the scalar sibling.
  const Bytes literal = frame({word(1), word(0x20), word(1), word(0x20),
                               word(0x40), word(0x80), word(1), b(), word(0), word(7)});
  CHECK(ABI::Encoder::encodeData(value, uint256_t(7)) == literal);
  const auto decoded = ABI::Decoder::decodeData<Legacy, uint256_t>(literal);
  CHECK(std::get<0>(decoded) == value);
  CHECK(std::get<1>(decoded) == uint256_t(7));
}
