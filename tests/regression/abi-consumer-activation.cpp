#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/customcontracts.h"
#include "utils/utils.h"

#include <array>
#include <string>
#include <tuple>

namespace {

Bytes word(std::size_t value) {
  Bytes result(32, 0);
  for (std::size_t i = 0; i < sizeof(value); ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (i * 8));
  return result;
}

void append(Bytes& into, const Bytes& from) {
  into.insert(into.end(), from.begin(), from.end());
}

Bytes stringBody(const std::string& value, bool historical) {
  Bytes result = word(value.size());
  append(result, Bytes(value.begin(), value.end()));
  const std::size_t padded = value.empty() && historical
    ? 32 : ((value.size() + 31) / 32) * 32;
  result.resize(32 + padded, 0);
  return result;
}

// Literal versioned wire recipe of both forms: historical std::array has
// a count and a padded empty element; explicit FixedArray has neither.
Bytes wire(const std::array<std::string, 2>& value, bool historical) {
  const Bytes first = stringBody(value[0], historical);
  const Bytes second = stringBody(value[1], historical);
  Bytes result;
  if (historical) append(result, word(2));
  else append(result, word(32));
  append(result, word(64));
  append(result, word(64 + first.size()));
  append(result, first);
  append(result, second);
  return result;
}

} // namespace

TEST_CASE("Historical and explicit fixed-array migration vectors preserve distinct wires",
          "[regression][abi-consumer-activation]") {
  using Legacy = std::array<std::string, 2>;
  using Explicit = ABI::FixedArray<std::string, 2>;
  const std::array<Legacy, 4> examples{{
    Legacy{"", ""},
    Legacy{"A", ""},
    Legacy{std::string(31, 'x'), std::string(32, 'y')},
    Legacy{std::string(32, 'p'), std::string(33, 'q')}
  }};
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Legacy>() == "string[]");
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Explicit>() == "string[2]");
  for (const Legacy& value : examples) {
    CAPTURE(value[0].size(), value[1].size());
    const Explicit explicitValue{value[0], value[1]};
    const Bytes oldWire = wire(value, true);
    const Bytes newWire = wire(value, false);
    REQUIRE(oldWire != newWire);
    REQUIRE(ABI::Encoder::encodeData(value) == oldWire);
    REQUIRE(ABI::Encoder::encodeData(explicitValue) == newWire);
    REQUIRE(ABI::Decoder::decodeDataAsTuple<std::tuple<Legacy>>::decode(oldWire) ==
            std::tuple<Legacy>{value});
    REQUIRE(ABI::Decoder::decodeDataAsTuple<std::tuple<Explicit>>::decode(newWire) ==
            std::tuple<Explicit>{explicitValue});
  }
}

TEST_CASE("Native consumer identities use historical names across profile registries",
          "[regression][abi-consumer-activation]") {
  REQUIRE(Utils::getRealTypeName<ERC20>() == "ERC20");
  REQUIRE(Utils::getRealTypeName<NativeWrapper>() == "NativeWrapper");
  REQUIRE(Utils::getRealTypeName<Ownable>() == "Ownable");
  REQUIRE(Utils::getRealTypeName<ERC20Mintable>() == "ERC20Mintable");
  REQUIRE(Utils::getRealTypeName<ERC721URIStorage>() == "ERC721URIStorage");
  REQUIRE(Utils::getRealTypeName<SystemContract>() == "SystemContract");
  static_assert(NativeIdentity::validRegistry(static_cast<PersistedContractTypes*>(nullptr)));
}
