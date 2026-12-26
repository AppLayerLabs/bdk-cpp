#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/templates/ownable.h"

#include <array>
#include <initializer_list>
#include <string>
#include <tuple>

namespace {

Bytes abiWord(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (i * 8));
  return result;
}

Bytes abiWords(std::initializer_list<Bytes> words) {
  Bytes result;
  for (const Bytes& word : words) Utils::appendBytes(result, word);
  return result;
}

Address address(uint8_t last) {
  Bytes bytes(20, 0);
  bytes.back() = last;
  return Address(bytes);
}

} // namespace

TEST_CASE("A separately compiled ABI consumer keeps historical and explicit fixed-array wires distinct",
          "[regression][abi-consumer]") {
  using Legacy = std::array<std::string, 2>;
  using Current = ABI::FixedArray<std::string, 2>;
  const Legacy oldValue{"A", ""};
  const Current currentValue{"A", ""};
  Bytes a(32, 0);
  a.front() = 'A';
  // The historical std::array is a dynamic string[] with a length word and
  // one additional zero data word for the final empty element. The explicitly
  // tagged string[2] has a distinct local-offset body and minimal empty tail.
  const Bytes historical = abiWords({abiWord(2), abiWord(64), abiWord(128),
                                     abiWord(1), a, abiWord(0), abiWord(0)});
  const Bytes current = abiWords({abiWord(32), abiWord(64), abiWord(128),
                                  abiWord(1), a, abiWord(0)});
  REQUIRE(historical != current);
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Legacy>() == "string[]");
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Current>() == "string[2]");
  REQUIRE(ABI::FunctorEncoder::encode<Legacy>("accept").value !=
          ABI::FunctorEncoder::encode<Current>("accept").value);
  REQUIRE(ABI::Encoder::encodeData(oldValue) == historical);
  REQUIRE(ABI::Encoder::encodeData(currentValue) == current);
  REQUIRE(ABI::Decoder::decodeDataAsTuple<std::tuple<Legacy>>::decode(historical) ==
          std::tuple<Legacy>{oldValue});
  REQUIRE(ABI::Decoder::decodeDataAsTuple<std::tuple<Current>>::decode(current) ==
          std::tuple<Current>{currentValue});

  Bytes oldWithSibling = historical;
  Utils::appendBytes(oldWithSibling, abiWord(7));
  const auto restored = ABI::Decoder::decodeDataAsTuple<std::tuple<Legacy, uint256_t>>::decode(oldWithSibling);
  REQUIRE(std::get<0>(restored) == oldValue);
  REQUIRE(std::get<1>(restored) == uint256_t(7));
}

TEST_CASE("A separately compiled native consumer enforces public packed-call admission",
          "[regression][abi-consumer]") {
  Ownable::registerContract();
  Ownable contract(address(1), address(2), address(3), 8080);
  REQUIRE(contract.owner() == address(1));
  REQUIRE_NOTHROW(contract.requirePackedCallAdmission(&Ownable::owner, uint256_t(0), true));
  REQUIRE_NOTHROW(contract.requirePackedCallAdmission(&Ownable::transferOwnership, uint256_t(0), false));
  REQUIRE_THROWS_AS(contract.requirePackedCallAdmission(&Ownable::transferOwnership, uint256_t(0), true),
                    DynamicException);
  REQUIRE_THROWS_AS(contract.requirePackedCallAdmission(&Ownable::owner, uint256_t(1), false),
                    DynamicException);
}
