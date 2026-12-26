/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h" // utils.h -> strings.h, libs/json.hpp -> vector
#include "contract/templates/snailtracer.h" // SnailTracer::Material domain oracle
#include "utils/ecdsa.h" // PrivKey control for the FixedBytes cursor oracles
#include "utils/jsonabi.h" // JSON ABI mapping for explicit fixed-array spelling

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using Catch::Matchers::Equals;

// Enum domain: the probe enum is test-local. Its domain registration
// is compiled only when the decoder exposes the registration hook. The
// assertions below stay ungated, so the identical oracle also runs against the
// unpatched decoder: there the undeclared value is accepted and the test fails
// behaviorally instead of being skipped.
enum class EnumDomainProbe : uint8_t { First = 0, Second = 1, Third = 2 };

#if defined(BDK_ABI_ENUM_DOMAIN_V1)
template <> struct ABI::Decoder::EnumDomain<EnumDomainProbe> {
  static constexpr bool registered = true;
  static constexpr uint64_t maxValue = 2;
};
#endif

namespace TABI {
namespace {
template <typename Fn>
void requireNoncanonical(Fn&& fn) {
  bool rejected = false;
  try {
    fn();
  } catch (const std::invalid_argument& error) {
    rejected = true;
    REQUIRE(std::string(error.what()).find("noncanonical") != std::string::npos);
  }
  REQUIRE(rejected);
}
}

TEST_CASE("ABI scalar canonicality literal words", "[abi-scalar-canonicality]") {
  // Independently authored wire words. These are not encoder output.
  const Bytes boolZero = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  const Bytes boolOne = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001");
  const Bytes boolTwo = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002");
  const Bytes boolHighByte = Hex::toBytes(
    "8000000000000000000000000000000000000000000000000000000000000000");
  const Bytes boolHighAndLow = Hex::toBytes(
    "0100000000000000000000000000000000000000000000000000000000000001");
  const Bytes addressCanonical = Hex::toBytes(
    "0000000000000000000000001111111111111111111111111111111111111111");
  const Bytes addressByte0 = Hex::toBytes(
    "0100000000000000000000001111111111111111111111111111111111111111");
  const Bytes addressByte8 = Hex::toBytes(
    "0000000000000000010000001111111111111111111111111111111111111111");
  const Bytes bytes4Canonical = Hex::toBytes(
    "1122334400000000000000000000000000000000000000000000000000000000");
  const Bytes bytes4Padding = Hex::toBytes(
    "1122334401000000000000000000000000000000000000000000000000000000");
  const Bytes bytes32Full = Hex::toBytes(
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Address expectedAddress(Hex::toBytes("0x1111111111111111111111111111111111111111"));

  SECTION("bool accepts exactly zero and one") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<bool>(boolZero)) == false);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<bool>(boolOne)) == true);
  }
  SECTION("bool rejects noncanonical low and upper bytes") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<bool>(boolTwo); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<bool>(boolHighByte); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<bool>(boolHighAndLow); });
  }
  SECTION("address accepts twelve zero high bytes") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Address>(addressCanonical)) == expectedAddress);
  }
  SECTION("address rejects high-byte mutations") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<Address>(addressByte0); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<Address>(addressByte8); });
  }
  SECTION("bytes4 accepts data plus zero right padding") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Bytes4>(bytes4Canonical)) ==
      Bytes4(Hex::toBytes("0x11223344")));
  }
  SECTION("bytes4 rejects first padding-byte mutation") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<Bytes4>(bytes4Padding); });
  }
  SECTION("bytes32 accepts arbitrary full-width data") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedBytes<32>>(bytes32Full)) ==
      FixedBytes<32>(Hex::toBytes("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff")));
  }
}

TEST_CASE("ABI Namespace", "[unit][contract][abi]") {
  // This should cover all types for functor, including nested.
  SECTION("Encode Functor for FunnsiesFunc(std::tuple<std::vector<std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>>, std::string, uint256_t, std::vector<std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>> arg)")
  {
    struct Test {
      void FunnsiesFunc(const std::tuple<
        std::vector<std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>>,
        std::string,
        uint256_t,
        std::vector<std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>
      >& a){};
    };
    auto result = ABI::FunctorEncoder::encode<const std::tuple<
      std::vector<std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>>,
      std::string,
      uint256_t,
      std::vector<std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>
    >>("FunnsiesFunc");
    REQUIRE(result.value == 3730907155);
  }

  SECTION("Encode Uint256 (Single)") {
      auto functor = ABI::FunctorEncoder::encode<uint256_t>("testUint");
      Bytes eS = ABI::Encoder::encodeData(uint256_t("12038189571283151234217456623442137"));

      REQUIRE(functor.value == 3349244261);
      REQUIRE(eS == Hex::toBytes(
        "0000000000000000000000000000000000025187505f9a7cca5c5178e81858d9"
      ));
    }

  SECTION("Encode Uint256 (Multiple)") {
      auto eS = ABI::Encoder::encodeData(uint256_t("985521342366467353964568564348544758443523147426"),
        uint256_t("3453441424448154428346543455122894428593523456453894523"),
        uint256_t("238745423894452554435879784534423784946532544278453254451345"));
      auto functor = ABI::FunctorEncoder::encode<uint256_t, uint256_t, uint256_t>("testMultipleUint");

      REQUIRE(functor.value == 2863972667);

      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "000000000000000000000000aca04e2e6a9c731a64f56964ab72e6c8270786a2"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "000000000000000000240e3c8296e085da6a626254ed08dd8b03286c83bbe17b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "000000000000002608ca87ae5c3b4312e205f41a89f288579ccd19f908317091"
      ));
    }

  SECTION("Encode Uint256 (Array)") {

      auto eS = ABI::Encoder::encodeData(std::vector<uint256_t>{
        uint256_t("19283178512315252514312458124312935128381523"),
        uint256_t("31482535189448189541125434144"),
        uint256_t("1123444185124184138124378143891242186794252455823414458"),
        uint256_t("215345189442554346421356134551234851234484")});

      auto functor = ABI::FunctorEncoder::encode<std::vector<uint256_t>>("testUintArr");

      REQUIRE(functor.value == 3517244486);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000dd5c2b23fbb5fb408500075ff573e1383853"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "000000000000000000000000000000000000000065b9be246336b3f36607ab20"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "0000000000000000000bbab3b46bd0328e1d17617db2abfefc19046a083e14ba"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "00000000000000000000000000000278d7b6df6a4c94873a7d6559bcab95e2b4"
      ));
    }

  SECTION("Encode Int256 (Single)") {

    auto eS = ABI::Encoder::encodeData(int256_t("-123456789012345678901234567890123456789012345678901234567890"));
    auto functor = ABI::FunctorEncoder::encode<int256_t>("testInt");

      REQUIRE(functor.value == 1612174621);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "ffffffffffffffec550afb1b43e19de8c0785bc873c84b6373300e6931c0f52e"
      ));
    }

  SECTION("Encode Int256 (Multiple)") {

    auto eS = ABI::Encoder::encodeData(int256_t("-123456789012345678901234567890123456789012345678901234567890"),
      int256_t("123456789012345678901234567890123456789012345678901234567890"),
      int256_t("-56789012345678901234567890123456789012345678901234567890"),
      int256_t("56789012345678901234567890123456789012345678901234567890"));

      Functor functor = ABI::FunctorEncoder::encode<int256_t, int256_t>("testMultipleInt");

      REQUIRE(functor.value == 3288499546);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "ffffffffffffffec550afb1b43e19de8c0785bc873c84b6373300e6931c0f52e"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000013aaf504e4bc1e62173f87a4378c37b49c8ccff196ce3f0ad2"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "fffffffffffffffffdaf1854f62f44391b682b86c9106cac85300e6931c0f52e"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "00000000000000000250e7ab09d0bbc6e497d47936ef93537acff196ce3f0ad2"
      ));
    }

  SECTION("Encode Int256 (Array)") {

    auto eS = ABI::Encoder::encodeData(std::vector<int256_t>{
      int256_t("-123456789012345678901234567890123456789012345678901234567890"),
      int256_t("123456789012345678901234567890123456789012345678901234567890"),
      int256_t("-56789012345678901234567890123456789012345678901234567890"),
      int256_t("56789012345678901234567890123456789012345678901234567890")});

      Functor functor = ABI::FunctorEncoder::encode<std::vector<int256_t>>("testIntArr");

      REQUIRE(functor.value == 1195402566);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "ffffffffffffffec550afb1b43e19de8c0785bc873c84b6373300e6931c0f52e"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "0000000000000013aaf504e4bc1e62173f87a4378c37b49c8ccff196ce3f0ad2"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "fffffffffffffffffdaf1854f62f44391b682b86c9106cac85300e6931c0f52e"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "00000000000000000250e7ab09d0bbc6e497d47936ef93537acff196ce3f0ad2"
      ));
    }

  SECTION("Encode String (Single)") {

      auto eS = ABI::Encoder::encodeData(std::string("Hello World!"));

      Functor functor = ABI::FunctorEncoder::encode<std::string>("testString");

      REQUIRE(functor.value == 1640716801);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000c"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "48656c6c6f20576f726c64210000000000000000000000000000000000000000"
      ));
    }

  SECTION("Encode Bool (Multiple)") {

      auto eS = ABI::Encoder::encodeData(true, false, true);

      Functor functor = ABI::FunctorEncoder::encode<bool, bool, bool>("testMultipleBool");

      REQUIRE(functor.value == 1241378576);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000001"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000001"
      ));
    }

    SECTION("Encode String (Array) + Uint256 (Array)") {

      auto eS = ABI::Encoder::encodeData(std::vector<std::string>{
        "First String", "Second String", "Third String"
      }, std::vector<uint256_t>{
        uint256_t("129838151824165123321245841287434198"),
        uint256_t("2134584124125984418451243118545129854235"),
        uint256_t("1234812315823541285534458693557693548423844235"),
        uint256_t("32452893445892345238552138945234454324523194514")});

      Functor functor = ABI::FunctorEncoder::encode<std::vector<std::string>, std::vector<uint256_t>>("testStringArrWithUintArr");

      REQUIRE(functor.value == 37505630);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000040"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000180"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000003"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000060"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000a0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000c"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "466972737420537472696e670000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000d"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 9, eS.begin() + 32 * 10) == Hex::toBytes(
        "5365636f6e6420537472696e6700000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 10, eS.begin() + 32 * 11) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000c"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 11, eS.begin() + 32 * 12) == Hex::toBytes(
        "546869726420537472696e670000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 12, eS.begin() + 32 * 13) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 13, eS.begin() + 32 * 14) == Hex::toBytes(
        "0000000000000000000000000000000000190183df26aa795c3b01e079ae4fd6"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 14, eS.begin() + 32 * 15) == Hex::toBytes(
        "0000000000000000000000000000000645e1f2c6dad3d9f1675c8163df32551b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 15, eS.begin() + 32 * 16)== Hex::toBytes(
        "00000000000000000000000000375ef34102454b2b5222061ed99b03a148918b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 16, eS.begin() + 32 * 17) == Hex::toBytes(
        "00000000000000000000000005af3cf248a13bc919ac44299b86c8a94ba65892"
      ));
    }

    SECTION("Encode Address (Single)") {

      auto eS = ABI::Encoder::encodeData(Address(Hex::toBytes("0x873630b0fAE5F8c69392Abdabb3B15270D137Ca1")));

      Functor functor = ABI::FunctorEncoder::encode<Address>("testAddress");

      REQUIRE(functor.value == 1123309456);
      REQUIRE(Bytes(eS.begin(), eS.end()) == Hex::toBytes(
        "000000000000000000000000873630b0fae5f8c69392abdabb3b15270d137ca1"
      ));
    }

  SECTION("Encode Bytes (Single)") {

      auto eS = ABI::Encoder::encodeData(Hex::toBytes("0xc8191d2e98e7cd9201cef777f85bf857"));

      Functor functor = ABI::FunctorEncoder::encode<Bytes>("testBytes");

      REQUIRE(functor.value == 1017688487);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "c8191d2e98e7cd9201cef777f85bf85700000000000000000000000000000000"
      ));
    }

    SECTION("Encode Bytes (Array) + String (Array)") {

      auto eS = ABI::Encoder::encodeData(std::vector<Bytes>{
        Hex::toBytes("0x81a1217428d6d8ff7a419e87cfc948d2"),
        Hex::toBytes("0x2d96cf448d1d455d9013572ac07edefc"),
        Hex::toBytes("0xc584d0de5dbddca6e74686a3c154bb28"),
        Hex::toBytes("0xdb6f06ea16ab61dca14053001c6b5815")},
        std::vector<std::string>{
        "First String", "Second String", "Third String",
        "Fourth String"
      });

      Functor functor = ABI::FunctorEncoder::encode<std::vector<Bytes>, std::vector<std::string>>("testBytesArrWithStrArr");

      REQUIRE(functor.value == 4052229535);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000040"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000001e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000100"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "81a1217428d6d8ff7a419e87cfc948d200000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 9, eS.begin() + 32 * 10) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 10, eS.begin() + 32 * 11) == Hex::toBytes(
        "2d96cf448d1d455d9013572ac07edefc00000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 11, eS.begin() + 32 * 12) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 12, eS.begin() + 32 * 13) == Hex::toBytes(
        "c584d0de5dbddca6e74686a3c154bb2800000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 13, eS.begin() + 32 * 14) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 14, eS.begin() + 32 * 15) == Hex::toBytes(
        "db6f06ea16ab61dca14053001c6b581500000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 15, eS.begin() + 32 * 16) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 16, eS.begin() + 32 * 17) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 17, eS.begin() + 32 * 18) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 18, eS.begin() + 32 * 19) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000100"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 19, eS.begin() + 32 * 20) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 20, eS.begin() + 32 * 21) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000c"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 21, eS.begin() + 32 * 22) == Hex::toBytes(
        "466972737420537472696e670000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 22, eS.begin() + 32 * 23) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000d"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 23, eS.begin() + 32 * 24) == Hex::toBytes(
        "5365636f6e6420537472696e6700000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 24, eS.begin() + 32 * 25)== Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000c"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 25, eS.begin() + 32 * 26) == Hex::toBytes(
        "546869726420537472696e670000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 26, eS.begin() + 32 * 27) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000d"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 27, eS.begin() + 32 * 28) == Hex::toBytes(
        "466f7572746820537472696e6700000000000000000000000000000000000000"
      ));
    }

  SECTION("Encode All") {

    auto eS = ABI::Encoder::encodeData(uint256_t("19283816759128317851231551416451212"),
      std::vector<uint256_t>{
        uint256_t("1239381517249318561241694412"),
        uint256_t("2395843472138412758912309213482574123672567"),
        uint256_t("9138482765346472349817634647689124123"),
        uint256_t("9234782382341248283491")
      },
      true,
      std::vector<bool>{false, true, false},
      Address(Hex::toBytes("0x873630b0fAE5F8c69392Abdabb3B15270D137Ca1")),
      std::vector<Address>{
        Address(Hex::toBytes("0x2D061c095b06efed6A54b6e9B3f50f1b55cce2FF")),
        Address(Hex::toBytes("0x873630b0fAE5F8c69392Abdabb3B15270D137Ca1")),
        Address(Hex::toBytes("0xA462f6A66CC4465fA2d5E90EFA6757f615125760"))
      },
      Hex::toBytes("0xec05537ed99fc9053e29368726573b25"),
      std::vector<Bytes>{
        Hex::toBytes("0xadfae295d92644d19f69e4f20f28d0ae"),
        Hex::toBytes("0x6777b56cd127407ae1b1cc309905521e"),
        Hex::toBytes("0x52719fe16375c2446b109dfcf9336c38"),
        Hex::toBytes("0x6763b32cbd1c695a694d66fe2e729c97")},
      std::string("This is a string"),
      std::vector<std::string>{"Yes", "This", "Is", "A", "String",
                                "Array", "How stupid lol"});

      Functor functor = ABI::FunctorEncoder::encode<uint256_t, std::vector<uint256_t>, bool, std::vector<bool>, Address, std::vector<Address>, Bytes, std::vector<Bytes>, std::string, std::vector<std::string>>("testAll");

      REQUIRE(functor.value == 3637667916);
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "000000000000000000000000000000000003b6c3fc7f2d151440685a319c408c"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000001"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000001e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "000000000000000000000000873630b0fae5f8c69392abdabb3b15270d137ca1"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000260"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000002e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000320"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000004c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 9, eS.begin() + 32 * 10) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000500"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 10, eS.begin() + 32 * 11) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 11, eS.begin() + 32 * 12) == Hex::toBytes(
        "00000000000000000000000000000000000000000401313ead502c4caecd00cc"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 12, eS.begin() + 32 * 13) == Hex::toBytes(
        "00000000000000000000000000001b80c04c816f5d3f60d46e2c568de014a3f7"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 13, eS.begin() + 32 * 14) == Hex::toBytes(
        "0000000000000000000000000000000006e001fc95fc94cdd826174c57e3d91b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 14, eS.begin() + 32 * 15) == Hex::toBytes(
        "0000000000000000000000000000000000000000000001f49e59b0c3edac7363"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 15, eS.begin() + 32 * 16) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000003"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 16, eS.begin() + 32 * 17) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 17, eS.begin() + 32 * 18) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000001"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 18, eS.begin() + 32 * 19) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 19, eS.begin() + 32 * 20) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000003"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 20, eS.begin() + 32 * 21) == Hex::toBytes(
        "0000000000000000000000002d061c095b06efed6a54b6e9b3f50f1b55cce2ff"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 21, eS.begin() + 32 * 22) == Hex::toBytes(
        "000000000000000000000000873630b0fae5f8c69392abdabb3b15270d137ca1"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 22, eS.begin() + 32 * 23)== Hex::toBytes(
        "000000000000000000000000a462f6a66cc4465fa2d5e90efa6757f615125760"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 23, eS.begin() + 32 * 24) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 24, eS.begin() + 32 * 25) == Hex::toBytes(
        "ec05537ed99fc9053e29368726573b2500000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 25, eS.begin() + 32 * 26) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 26, eS.begin() + 32 * 27) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 27, eS.begin() + 32 * 28) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 28, eS.begin() + 32 * 29) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000100"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 29, eS.begin() + 32 * 30) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 30, eS.begin() + 32 * 31) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 31, eS.begin() + 32 * 32) == Hex::toBytes(
        "adfae295d92644d19f69e4f20f28d0ae00000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 32, eS.begin() + 32 * 33) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 33, eS.begin() + 32 * 34) == Hex::toBytes(
        "6777b56cd127407ae1b1cc309905521e00000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 34, eS.begin() + 32 * 35) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 35, eS.begin() + 32 * 36) == Hex::toBytes(
        "52719fe16375c2446b109dfcf9336c3800000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 36, eS.begin() + 32 * 37) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 37, eS.begin() + 32 * 38)== Hex::toBytes(
        "6763b32cbd1c695a694d66fe2e729c9700000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 38, eS.begin() + 32 * 39) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000010"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 39, eS.begin() + 32 * 40) == Hex::toBytes(
        "54686973206973206120737472696e6700000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 40, eS.begin() + 32 * 41) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000007"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 41, eS.begin() + 32 * 42) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 42, eS.begin() + 32 * 43) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000120"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 43, eS.begin() + 32 * 44) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000160"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 44, eS.begin() + 32 * 45) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000001a0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 45, eS.begin() + 32 * 46) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000001e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 46, eS.begin() + 32 * 47) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000220"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 47, eS.begin() + 32 * 48) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000260"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 48, eS.begin() + 32 * 49) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000003"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 49, eS.begin() + 32 * 50) == Hex::toBytes(
        "5965730000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 50, eS.begin() + 32 * 51) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000004"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 51, eS.begin() + 32 * 52) == Hex::toBytes(
        "5468697300000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 52, eS.begin() + 32 * 53) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000002"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 53, eS.begin() + 32 * 54) == Hex::toBytes(
        "4973000000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 54, eS.begin() + 32 * 55) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000001"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 55, eS.begin() + 32 * 56) == Hex::toBytes(
        "4100000000000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 56, eS.begin() + 32 * 57) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000006"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 57, eS.begin() + 32 * 58) == Hex::toBytes(
        "537472696e670000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 58, eS.begin() + 32 * 59) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000005"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 59, eS.begin() + 32 * 60) == Hex::toBytes(
        "4172726179000000000000000000000000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 60, eS.begin() + 32 * 61) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000e"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 61, eS.begin() + 32 * 62) == Hex::toBytes(
        "486f7720737475706964206c6f6c000000000000000000000000000000000000"
      ));
    }

    SECTION("Encode std::tuple<uint256_t,uint256_t,uint256_t>") {
      const auto eS = ABI::Encoder::encodeData<std::tuple<uint256_t, uint256_t, uint256_t>>({ 2312415123141231511, 2734526262645, 389234263123421 });
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000002017594d84130397"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000027cae776d75"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000016201a9fce5dd"
      ));
    }

    SECTION("Encode std::tuple<uint256_t, std::tuple<uint256_t, uint256_t>, uint256_t, uint256_t>") {
      const auto eS = ABI::Encoder::encodeData<std::tuple<uint256_t, std::tuple<uint256_t, uint256_t>, uint256_t, uint256_t>>(
        { 19238561734821, { 98125781723,9812738158 } , 81273854512, 172831642124124}
      );
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000117f53a360a5"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000016d8c09adb"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000248e2806e"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000012ec4c9a30"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000009d3080a27f5c"
      ));
    }

    SECTION("Encode std::tuple<uint256_t, std::string, uint256_t, std::string>") {
      const auto eS = ABI::Encoder::encodeData<std::tuple<uint256_t, std::string, uint256_t, std::string>>({81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"});
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000049e26567d9a3"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000012ec4c9a30"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
      ));
    }



    SECTION("Encode std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>") {
      const auto eS = ABI::Encoder::encodeData<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>({
        {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
        {3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
        }
      );
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000002"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000040"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000049e26567d9a3"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000012ec4c9a30"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 9, eS.begin() + 32 * 10) == Hex::toBytes(
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 10, eS.begin() + 32 * 11) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 11, eS.begin() + 32 * 12) == Hex::toBytes(
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 12, eS.begin() + 32 * 13) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000037e5d62cd03"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 13, eS.begin() + 32 * 14) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 14, eS.begin() + 32 * 15) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000004b83eb5817b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 15, eS.begin() + 32 * 16) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 16, eS.begin() + 32 * 17) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 17, eS.begin() + 32 * 18) == Hex::toBytes(
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 18, eS.begin() + 32 * 19) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 19, eS.begin() + 32 * 20) == Hex::toBytes(
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
      ));
    }

    SECTION("Encode std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>, std::string, uint256_t, std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>") {
    const auto eS = ABI::Encoder::encodeData<
      std::tuple<
        std::vector<
          std::tuple<uint256_t, std::string, uint256_t, std::string>
        >,
        std::string,
        uint256_t,
        std::vector<
          std::tuple<uint256_t, std::string, uint256_t, std::string>>>>(
      {
        {
          {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
          {3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
        },
        "Hello World v5!",
        1298318812,
        {
          {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
          {3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
        }
      });
      REQUIRE(Bytes(eS.begin(), eS.begin() + 32) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
      ));
      REQUIRE(Bytes(eS.begin() + 32, eS.begin() + 32 * 2) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 2, eS.begin() + 32 * 3) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000002e0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 3, eS.begin() + 32 * 4) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000004d62c5dc"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 4, eS.begin() + 32 * 5) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000320"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 5, eS.begin() + 32 * 6) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000002"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 6, eS.begin() + 32 * 7) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000040"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 7, eS.begin() + 32 * 8) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 8, eS.begin() + 32 * 9) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000049e26567d9a3"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 9, eS.begin() + 32 * 10) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 10, eS.begin() + 32 * 11) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000012ec4c9a30"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 11, eS.begin() + 32 * 12) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 12, eS.begin() + 32 * 13) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 13, eS.begin() + 32 * 14) == Hex::toBytes(
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 14, eS.begin() + 32 * 15) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 15, eS.begin() + 32 * 16) == Hex::toBytes(
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 16, eS.begin() + 32 * 17) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000037e5d62cd03"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 17, eS.begin() + 32 * 18) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 18, eS.begin() + 32 * 19) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000004b83eb5817b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 19, eS.begin() + 32 * 20) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 20, eS.begin() + 32 * 21) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 21, eS.begin() + 32 * 22) == Hex::toBytes(
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 22, eS.begin() + 32 * 23) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 23, eS.begin() + 32 * 24) == Hex::toBytes(
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 24, eS.begin() + 32 * 25) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 25, eS.begin() + 32 * 26) == Hex::toBytes(
        "48656c6c6f20576f726c64207635210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 26, eS.begin() + 32 * 27) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000002"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 27, eS.begin() + 32 * 28) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000040"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 28, eS.begin() + 32 * 29) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000140"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 29, eS.begin() + 32 * 30) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000049e26567d9a3"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 30, eS.begin() + 32 * 31) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 31, eS.begin() + 32 * 32) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000012ec4c9a30"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 32, eS.begin() + 32 * 33) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 33, eS.begin() + 32 * 34) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 34, eS.begin() + 32 * 35) == Hex::toBytes(
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 35, eS.begin() + 32 * 36) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 36, eS.begin() + 32 * 37) == Hex::toBytes(
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 37, eS.begin() + 32 * 38) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000037e5d62cd03"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 38, eS.begin() + 32 * 39) == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000080"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 39, eS.begin() + 32 * 40) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000004b83eb5817b"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 40, eS.begin() + 32 * 41) == Hex::toBytes(
        "00000000000000000000000000000000000000000000000000000000000000c0"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 41, eS.begin() + 32 * 42) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 42, eS.begin() + 32 * 43) == Hex::toBytes(
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 43, eS.begin() + 32 * 44) == Hex::toBytes(
        "000000000000000000000000000000000000000000000000000000000000000f"
      ));
      REQUIRE(Bytes(eS.begin() + 32 * 44, eS.begin() + 32 * 45) == Hex::toBytes(
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
      ));
    }

    SECTION("Encode std::tuple<std::vector<std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>,std::string,uint256_t,std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>>>>,std::string,std::vector<std::tuple<std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>>,std::string,uint256_t,std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>>>"){
      const auto eS = ABI::Encoder::encodeData<std::tuple<
                                           std::vector<
                                             std::tuple<
                                               std::vector<
                                                 std::tuple<uint256_t, std::string, uint256_t, std::string>
                                               >,
                                               std::string,
                                               uint256_t,
                                               std::vector<
                                                 std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                               >
                                             >
                                           >,
                                           std::string,
                                           std::vector<
                                             std::tuple<
                                               std::vector<
                                                 std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                               >,
                                               std::string,
                                               uint256_t,
                                               std::vector<
                                                 std::tuple<uint256_t, std::string, uint256_t, std::string>
                                               >
                                             >
                                           >
                                          >>( {
                                            {
                                              {
                                                {
                                                  {4564563453, "Hello World v1!", 38834534, "Hello World v2!"},
                                                  {4564564534, "Hello World v3!", 4564898948 , "Hello World v4!"}
                                                },
                                                "Hello World v34!",
                                                1298318812,
                                                {
                                                  {334896856, {"Hello World v1!", 34523742}, "Hello World v2!"},
                                                  {52546448, {"Hello World v3!", 56378953}, "Hello World v4!"}
                                                }
                                              },
                                              {
                                                {
                                                  {1235968763, "Hello World v7!", 72727537, "Hello World v8!"},
                                                  {357695652, "Hello World v9!", 9834651, "Hello World v10!"}
                                                },
                                                "Hello World v33!",
                                                38575343,
                                                {
                                                  {3546863423486, {"Hello World v11!", 38412343}, "Hello World v12!"},
                                                  {2579873228, {"Hello World v13!", 35489531}, "Hello World v14!"}
                                                }
                                              }
                                            },
                                            "bbbbbbbbbbbbb",
                                          {
                                            {
                                              {
                                                {45678973455364, {"Hello World v15!", 4537897321}, "Hello World v16!"},
                                                {789564, {"Hello World v17!", 56748923}, "Hello World v18!"}
                                              },
                                              "Hello World v32!",
                                              4567824123,
                                              {
                                                {543245, "Hello World v19!", 3756542341564 , "Hello World v20!"},
                                                {987324387943, "Hello World v21!", 6534654234212, "Hello World v22!"}
                                              }
                                            },
                                            {
                                              {
                                                {74567867456421, {"Hello World v23!", 564523426453413}, "Hello World v24!"},
                                                {246543678546, {"Hello World v25!", 89865243124856}, "Hello World v26!"}
                                              },
                                              "Hello World v31!",
                                              5453212,
                                              {
                                                {789763245678574, "Hello World v27!", 214545978566375, "Hello World v28!"},
                                                {898967565456789, "Hello World v29!", 3215678923489, "Hello World v30!"}
                                              }
                                            }
                                          }
                                        });
      REQUIRE(eS == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "0000000000000000000000000000000000000000000000000000000000000c40"
        "0000000000000000000000000000000000000000000000000000000000000c80"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000600"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000000000000002e0"
        "000000000000000000000000000000000000000000000000000000004d62c5dc"
        "0000000000000000000000000000000000000000000000000000000000000320"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "000000000000000000000000000000000000000000000000000000011011b5fd"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000000002509166"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000011011ba36"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "000000000000000000000000000000000000000000000000000000011016d484"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207633342100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000160"
        "0000000000000000000000000000000000000000000000000000000013f61ed8"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "00000000000000000000000000000000000000000000000000000000020eca5e"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000321cb90"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "00000000000000000000000000000000000000000000000000000000035c4649"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000000000000002e0"
        "00000000000000000000000000000000000000000000000000000000024c9cef"
        "0000000000000000000000000000000000000000000000000000000000000320"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000000000049ab62fb"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "000000000000000000000000000000000000000000000000000000000455bbf1"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207637210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207638210000000000000000000000000000000000"
        "00000000000000000000000000000000000000000000000000000000155200a4"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "000000000000000000000000000000000000000000000000000000000096109b"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631302100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207633332100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000160"
        "00000000000000000000000000000000000000000000000000000339d188cffe"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "00000000000000000000000000000000000000000000000000000000024a2037"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631312100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631322100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000099c5bdcc"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "00000000000000000000000000000000000000000000000000000000021d86fb"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631332100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631342100000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000d"
        "6262626262626262626262626200000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000600"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000000000000320"
        "00000000000000000000000000000000000000000000000000000001104376fb"
        "0000000000000000000000000000000000000000000000000000000000000360"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000160"
        "0000000000000000000000000000000000000000000000000000298b76fc8c04"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "000000000000000000000000000000000000000000000000000000010e7ad169"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631352100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631362100000000000000000000000000000000"
        "00000000000000000000000000000000000000000000000000000000000c0c3c"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "000000000000000000000000000000000000000000000000000000000361eb7b"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631372100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631382100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207633322100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000000000000084a0d"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000036aa35f31bc"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207631392100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632302100000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000e5e11e9267"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "000000000000000000000000000000000000000000000000000005f177be8e64"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632312100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632322100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000000000000320"
        "000000000000000000000000000000000000000000000000000000000053359c"
        "0000000000000000000000000000000000000000000000000000000000000360"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000160"
        "000000000000000000000000000000000000000000000000000043d1af405ba5"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000002016e5a4d17a5"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632332100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632342100000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000396725fc52"
        "0000000000000000000000000000000000000000000000000000000000000060"
        "00000000000000000000000000000000000000000000000000000000000000e0"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "000000000000000000000000000000000000000000000000000051bb61e4e478"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632352100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632362100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207633312100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000002ce4915b71fee"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000c320e0d726e7"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632372100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632382100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000003319b32675595"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "000000000000000000000000000000000000000000000000000002ecb56662e1"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207632392100000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000010"
        "48656c6c6f20576f726c64207633302100000000000000000000000000000000"
      ));
    }

    SECTION("Encode std::tuple<std::vector<std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>>, std::string, uint256_t, std::vector<std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>>") {
    const auto eS = ABI::Encoder::encodeData<
                                    std::tuple<
                                      std::vector<
                                        std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>
                                      >,
                                      std::string,
                                      uint256_t,
                                      std::vector<
                                        std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>
                                      >
                                    >({
         {
           {56231324512, 756345627234, 752345265276, 5623452352363},
           {76345236, 645164352134, 7653453246734, 564623412351}
         },
         "Hello World v9!",
         1231987517237125123,
         {
           {"Hello World v1!",{ 32984187651723, 82984751723315}, "Hello World v2!"},
           {"Hello World v3!",{ 193568712831546, 5156713223 }, "Hello World v4!"}
         }
      });
      REQUIRE(eS == Hex::toBytes(
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000000000000001a0"
        "0000000000000000000000000000000000000000000000001118e61e9ca26003"
        "00000000000000000000000000000000000000000000000000000000000001e0"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000d17a5eb60"
        "000000000000000000000000000000000000000000000000000000b019b66262"
        "000000000000000000000000000000000000000000000000000000af2b45b47c"
        "0000000000000000000000000000000000000000000000000000051d4fe13f6b"
        "00000000000000000000000000000000000000000000000000000000048cef94"
        "0000000000000000000000000000000000000000000000000000009636cac286"
        "000000000000000000000000000000000000000000000000000006f5f55cb10e"
        "00000000000000000000000000000000000000000000000000000083762d8c7f"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "0000000000000000000000000000000000000000000000000000000000000040"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000001dffbac9c68b"
        "00000000000000000000000000000000000000000000000000004b7964a5f333"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "0000000000000000000000000000000000000000000000000000b00cba5e323a"
        "00000000000000000000000000000000000000000000000000000001335d3307"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000f"
        "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
      ));
    }

    SECTION("Encode std::vector<std::vector<std::tuple<uint256_t,uint256_t,uint256_t>>>") {
      const auto eS = ABI::Encoder::encodeData<
                                                std::vector<
                                                  std::vector<
                                                    std::tuple<uint256_t,uint256_t,uint256_t>
                                                    >
                                                  >
                                                >({
                                                  {{1,2,3},{4,5,6},{7,8,9}},
                                                  {{10,11,12},{13,14,15},{16,17,18}},
                                                  {{19,20,21},{22,23,24},{25,26,27}}
      });

      REQUIRE(eS == Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                 "0000000000000000000000000000000000000000000000000000000000000003"
                                 "0000000000000000000000000000000000000000000000000000000000000060"
                                 "00000000000000000000000000000000000000000000000000000000000001a0"
                                 "00000000000000000000000000000000000000000000000000000000000002e0"
                                 "0000000000000000000000000000000000000000000000000000000000000003"
                                 "0000000000000000000000000000000000000000000000000000000000000001"
                                 "0000000000000000000000000000000000000000000000000000000000000002"
                                 "0000000000000000000000000000000000000000000000000000000000000003"
                                 "0000000000000000000000000000000000000000000000000000000000000004"
                                 "0000000000000000000000000000000000000000000000000000000000000005"
                                 "0000000000000000000000000000000000000000000000000000000000000006"
                                 "0000000000000000000000000000000000000000000000000000000000000007"
                                 "0000000000000000000000000000000000000000000000000000000000000008"
                                 "0000000000000000000000000000000000000000000000000000000000000009"
                                 "0000000000000000000000000000000000000000000000000000000000000003"
                                 "000000000000000000000000000000000000000000000000000000000000000a"
                                 "000000000000000000000000000000000000000000000000000000000000000b"
                                 "000000000000000000000000000000000000000000000000000000000000000c"
                                 "000000000000000000000000000000000000000000000000000000000000000d"
                                 "000000000000000000000000000000000000000000000000000000000000000e"
                                 "000000000000000000000000000000000000000000000000000000000000000f"
                                 "0000000000000000000000000000000000000000000000000000000000000010"
                                 "0000000000000000000000000000000000000000000000000000000000000011"
                                 "0000000000000000000000000000000000000000000000000000000000000012"
                                 "0000000000000000000000000000000000000000000000000000000000000003"
                                 "0000000000000000000000000000000000000000000000000000000000000013"
                                 "0000000000000000000000000000000000000000000000000000000000000014"
                                 "0000000000000000000000000000000000000000000000000000000000000015"
                                 "0000000000000000000000000000000000000000000000000000000000000016"
                                 "0000000000000000000000000000000000000000000000000000000000000017"
                                 "0000000000000000000000000000000000000000000000000000000000000018"
                                 "0000000000000000000000000000000000000000000000000000000000000019"
                                 "000000000000000000000000000000000000000000000000000000000000001a"
                                 "000000000000000000000000000000000000000000000000000000000000001b"));
    }

    SECTION("Decode Uint256 (Array)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000003"
        "0000000000000000000000000000000000000000000000002017594d84130397"
        "0000000000000000000000000000000000000000000000000000027cae776d75"
        "00000000000000000000000000000000000000000000000000016201a9fce5dd"
      );

      auto decodedData = ABI::Decoder::decodeData<std::vector<uint256_t>>(ABI);
      std::vector<uint256_t> decodedVector = std::get<0>(decodedData);

      REQUIRE(decodedVector[0] == uint256_t(2312415123141231511));
      REQUIRE(decodedVector[1] == uint256_t(2734526262645));
      REQUIRE(decodedVector[2] == uint256_t(389234263123421));

      // For coverage
      Bytes ABIWrongSize = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000003"
        "0000000000000000000000000000000000000000000000002017594d84130397"
        "0000000000000000000000000000000000000000000000000000027cae776d75"
        "00000000000000000000000000000000000000000000000000016201a9fce5" // missing last "dd"
      );

      REQUIRE_THROWS(ABI::Decoder::decodeData<std::vector<uint256_t>>(ABIWrongSize));
    }

    SECTION("Decode Int256") {
      Bytes ABI = Hex::toBytes("0x"
        "fffffffffffffffffdaf1854f62f44391b682b86c9106cac85300e6931c0f52e"
      );

      auto decodedData = ABI::Decoder::decodeData<int256_t>(ABI);
      int256_t decodedInt = std::get<0>(decodedData);

      REQUIRE(decodedInt == int256_t("-56789012345678901234567890123456789012345678901234567890"));

      // For coverage
      Bytes ABIWrongSize = Hex::toBytes("0x"
        "fffffffffffffffffdaf1854f62f44391b682b86c9106cac85300e6931c0f5" // missing last "2e"
      );

      REQUIRE_THROWS(ABI::Decoder::decodeData<int256_t>(ABIWrongSize));
    }

    SECTION("Decode Int256 (Array)") {
      Bytes ABI = Hex::toBytes("0x"
      "0000000000000000000000000000000000000000000000000000000000000020"
       "0000000000000000000000000000000000000000000000000000000000000004"
       "ffffffffffffffec550afb1b43e19de8c0785bc873c84b6373300e6931c0f52e0000000000000013aaf504e4bc1e62173f87a4378c37b49c8ccff196ce3f0ad2fffffffffffffffffdaf1854f62f44391b682b86c9106cac85300e6931c0f52e00000000000000000250e7ab09d0bbc6e497d47936ef93537acff196ce3f0ad2"
      );

    auto decodedData = ABI::Decoder::decodeData<std::vector<int256_t>>(ABI);
    std::vector<int256_t> decodedVector = std::get<0>(decodedData);

    REQUIRE(decodedVector[0] == int256_t("-123456789012345678901234567890123456789012345678901234567890"));
    REQUIRE(decodedVector[1] == int256_t("123456789012345678901234567890123456789012345678901234567890"));
    REQUIRE(decodedVector[2] == int256_t("-56789012345678901234567890123456789012345678901234567890"));
    REQUIRE(decodedVector[3] == int256_t("56789012345678901234567890123456789012345678901234567890"));
  }

    SECTION("Decode Address (Array)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000003"
        "0000000000000000000000005b38da6a701c568545dcfcb03fcb875f56beddc4"
        "000000000000000000000000ab8483f64d9c6d1ecf9b849ae677dd3315835cb2"
        "0000000000000000000000004b20993bc481177ec7e8f571cecae8a9e22c02db"
      );

    auto decodedData = ABI::Decoder::decodeData<std::vector<Address>>(ABI);
    std::vector<Address> decodedVector = std::get<0>(decodedData);

      REQUIRE(decodedVector[0] == Address(Hex::toBytes("0x5B38Da6a701c568545dCfcB03FcB875f56beddC4")));
      REQUIRE(decodedVector[1] == Address(Hex::toBytes("0xAb8483F64d9C6d1EcF9b849Ae677dD3315835cb2")));
      REQUIRE(decodedVector[2] == Address(Hex::toBytes("0x4B20993Bc481177ec7E8f571ceCaE8A9e22C02db")));
    }

    SECTION("Decode Bool (Array)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000003"
        "0000000000000000000000000000000000000000000000000000000000000001"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000001"
      );

    auto decodedData = ABI::Decoder::decodeData<std::vector<bool>>(ABI);
    std::vector<bool> decodedVector = std::get<0>(decodedData);

    REQUIRE(decodedVector[0] == true);
    REQUIRE(decodedVector[1] == false);
    REQUIRE(decodedVector[2] == true);
  }

    SECTION("Decode Bytes (Single)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000004"
        "0adf1f1a00000000000000000000000000000000000000000000000000000000"
      );

      auto decodedData = ABI::Decoder::decodeData<Bytes>(ABI);
      Bytes decodedBytes = std::get<0>(decodedData);

    REQUIRE(decodedBytes == Hex::toBytes("0x0adf1f1a"));
  }

    SECTION("Decode Bytes (Array)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000004"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000100"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000000000000000004"
        "0adf1f1a00000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000004"
        "fffadcba00000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000006"
        "0113ffedc2310000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000002"
        "aaaa000000000000000000000000000000000000000000000000000000000000"
      );

      auto decodedData = ABI::Decoder::decodeData<std::vector<Bytes>>(ABI);
      std::vector<Bytes> decodedBytes = std::get<0>(decodedData);

    REQUIRE(decodedBytes[0] == Hex::toBytes("0x0adf1f1a"));
    REQUIRE(decodedBytes[1] == Hex::toBytes("0xfffadcba"));
    REQUIRE(decodedBytes[2] == Hex::toBytes("0x0113ffedc231"));
    REQUIRE(decodedBytes[3] == Hex::toBytes("0xaaaa"));
  }

    SECTION("Decode String (Single)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "000000000000000000000000000000000000000000000000000000000000000e"
        "5468697320697320612074657374000000000000000000000000000000000000"
      );

    auto decodedData = ABI::Decoder::decodeData<std::string>(ABI);
    std::string decodedString = std::get<0>(decodedData);

    REQUIRE(decodedString == "This is a test");
  }

    SECTION("Decode String (Array)") {
      Bytes ABI = Hex::toBytes("0x"
        "0000000000000000000000000000000000000000000000000000000000000020"
        "0000000000000000000000000000000000000000000000000000000000000004"
        "0000000000000000000000000000000000000000000000000000000000000080"
        "00000000000000000000000000000000000000000000000000000000000000c0"
        "0000000000000000000000000000000000000000000000000000000000000100"
        "0000000000000000000000000000000000000000000000000000000000000140"
        "0000000000000000000000000000000000000000000000000000000000000016"
        "5468697320697320746865206669727374207465737400000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000017"
        "5468697320697320746865207365636f6e642074657374000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000016"
        "5468697320697320746865207468697264207465737400000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000016"
        "546869732069732074686520666f727468207465737400000000000000000000"
      );

    auto decodedData = ABI::Decoder::decodeData<std::vector<std::string>>(ABI);
    std::vector<std::string> decodedString = std::get<0>(decodedData);

    REQUIRE(decodedString[0] == "This is the first test");
    REQUIRE(decodedString[1] == "This is the second test");
    REQUIRE(decodedString[2] == "This is the third test");
    REQUIRE(decodedString[3] == "This is the forth test"); // Someone fix this typo for the
                                                // love of the cosmos
  }

    SECTION("Decode Bytes (Array) + String (Array)") {
      Bytes ABI = Hex::toBytes("0x"
                               "0000000000000000000000000000000000000000000000000000000000000040"
                               "00000000000000000000000000000000000000000000000000000000000001e0"
                               "0000000000000000000000000000000000000000000000000000000000000004"
                               "0000000000000000000000000000000000000000000000000000000000000080"
                               "00000000000000000000000000000000000000000000000000000000000000c0"
                               "0000000000000000000000000000000000000000000000000000000000000100"
                               "0000000000000000000000000000000000000000000000000000000000000140"
                               "0000000000000000000000000000000000000000000000000000000000000016"
                               "5468697320697320746865206669727374207465737400000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000017"
                               "5468697320697320746865207365636f6e642074657374000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000016"
                               "5468697320697320746865207468697264207465737400000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000016"
                               "546869732069732074686520666f727468207465737400000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000004"
                               "0000000000000000000000000000000000000000000000000000000000000080"
                               "00000000000000000000000000000000000000000000000000000000000000c0"
                               "0000000000000000000000000000000000000000000000000000000000000100"
                               "0000000000000000000000000000000000000000000000000000000000000140"
                               "0000000000000000000000000000000000000000000000000000000000000004"
                               "0adf1f1a00000000000000000000000000000000000000000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000004"
                               "fffadcba00000000000000000000000000000000000000000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000006"
                               "0113ffedc2310000000000000000000000000000000000000000000000000000"
                               "0000000000000000000000000000000000000000000000000000000000000002"
                               "aaaa000000000000000000000000000000000000000000000000000000000000"
      );

      auto decodedData = ABI::Decoder::decodeData<std::vector<std::string>, std::vector<Bytes>>(ABI);
      std::vector<std::string> decodedString = std::get<0>(decodedData);
      std::vector<Bytes> decodedBytes = std::get<1>(decodedData);

      REQUIRE(decodedString[0] == "This is the first test");
      REQUIRE(decodedString[1] == "This is the second test");
      REQUIRE(decodedString[2] == "This is the third test");
      REQUIRE(decodedString[3] ==
              "This is the forth test");
      REQUIRE(decodedBytes[0] == Hex::toBytes("0x0adf1f1a"));
      REQUIRE(decodedBytes[1] == Hex::toBytes("0xfffadcba"));
      REQUIRE(decodedBytes[2] == Hex::toBytes("0x0113ffedc231"));
      REQUIRE(decodedBytes[3] == Hex::toBytes("0xaaaa"));
    }

    SECTION("Decode Encode std::tuple<uint256_t,uint256_t,uint256_t>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000002017594d84130397"
                                     "0000000000000000000000000000000000000000000000000000027cae776d75"
                                     "00000000000000000000000000000000000000000000000000016201a9fce5dd");

      // Expected = { 2312415123141231511, 2734526262645, 389234263123421 }
      auto decodedData = ABI::Decoder::decodeData<std::tuple<uint256_t, uint256_t, uint256_t>>(ABI);
      // The internal tuple is nested in a std::tuple
      auto decodedTuple = std::get<0>(decodedData);
      REQUIRE(std::get<0>(decodedTuple) == uint256_t(2312415123141231511));
      REQUIRE(std::get<1>(decodedTuple) == uint256_t(2734526262645));
      REQUIRE(std::get<2>(decodedTuple) == uint256_t(389234263123421));
    }

    SECTION("Decode std::tuple<uint256_t, std::tuple<uint256_t, uint256_t>, uint256_t, uint256_t>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000117f53a360a5"
                                     "00000000000000000000000000000000000000000000000000000016d8c09adb"
                                     "0000000000000000000000000000000000000000000000000000000248e2806e"
                                     "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                     "00000000000000000000000000000000000000000000000000009d3080a27f5c");

      // Expected = { 19238561734821, { 98125781723,9812738158 } , 81273854512, 172831642124124}
      auto decodedData = ABI::Decoder::decodeData<std::tuple<uint256_t, std::tuple<uint256_t, uint256_t>, uint256_t, uint256_t>>(ABI);
      // The internal tuple is nested in a std::tuple
      auto decodedTuple = std::get<0>(decodedData);
      REQUIRE(std::get<0>(decodedTuple) == uint256_t(19238561734821));
      REQUIRE(std::get<0>(std::get<1>(decodedTuple)) == uint256_t(98125781723));
      REQUIRE(std::get<1>(std::get<1>(decodedTuple)) == uint256_t(9812738158));
      REQUIRE(std::get<2>(decodedTuple) == uint256_t(81273854512));
      REQUIRE(std::get<3>(decodedTuple) == uint256_t(172831642124124));
    }

    SECTION("Decode std::tuple<uint256_t, std::string, uint256_t, std::string>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207632210000000000000000000000000000000000");
      // Expected = {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"}
      auto decodedData = ABI::Decoder::decodeData<std::tuple<uint256_t, std::string, uint256_t, std::string>>(ABI);
      auto decodedTuple = std::get<0>(decodedData);
      REQUIRE(std::get<0>(decodedTuple) == uint256_t(81236712741283));
      REQUIRE(std::get<1>(decodedTuple) == "Hello World v1!");
      REQUIRE(std::get<2>(decodedTuple) == uint256_t(81273854512));
      REQUIRE(std::get<3>(decodedTuple) == "Hello World v2!");
    }

    SECTION("Decode std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000000000040"
                                     "0000000000000000000000000000000000000000000000000000000000000140"
                                     "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                     "0000000000000000000000000000000000000000000000000000037e5d62cd03"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "000000000000000000000000000000000000000000000000000004b83eb5817b"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207634210000000000000000000000000000000000");

      // Expected = {
      //              { 81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
      //              { 3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
      //            }
      auto decodedData = ABI::Decoder::decodeData<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>(ABI);
      auto decodedVector = std::get<0>(decodedData);
      REQUIRE(std::get<0>(decodedVector[0]) == uint256_t(81236712741283));
      REQUIRE(std::get<1>(decodedVector[0]) == "Hello World v1!");
      REQUIRE(std::get<2>(decodedVector[0]) == uint256_t(81273854512));
      REQUIRE(std::get<3>(decodedVector[0]) == "Hello World v2!");
      REQUIRE(std::get<0>(decodedVector[1]) == uint256_t(3841267518723));
      REQUIRE(std::get<1>(decodedVector[1]) == "Hello World v3!");
      REQUIRE(std::get<2>(decodedVector[1]) == uint256_t(5189372576123));
      REQUIRE(std::get<3>(decodedVector[1]) == "Hello World v4!");
    }

    SECTION("Decode std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>, std::string, uint256_t, std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>") {
      auto ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000000000002e0"
                                       "000000000000000000000000000000000000000000000000000000004d62c5dc"
                                       "0000000000000000000000000000000000000000000000000000000000000320"
                                       "0000000000000000000000000000000000000000000000000000000000000002"
                                       "0000000000000000000000000000000000000000000000000000000000000040"
                                       "0000000000000000000000000000000000000000000000000000000000000140"
                                       "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000037e5d62cd03"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "000000000000000000000000000000000000000000000000000004b83eb5817b"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207635210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000000000000002"
                                       "0000000000000000000000000000000000000000000000000000000000000040"
                                       "0000000000000000000000000000000000000000000000000000000000000140"
                                       "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000037e5d62cd03"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "000000000000000000000000000000000000000000000000000004b83eb5817b"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207634210000000000000000000000000000000000");
      // Expected =      {
      //                     {
      //                       {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
      //                       {3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
      //                     },
      //                     "Hello World v5!",
      //                     1298318812,
      //                     {
      //                       {81236712741283, "Hello World v1!", 81273854512, "Hello World v2!"},
      //                       {3841267518723, "Hello World v3!", 5189372576123, "Hello World v4!"}
      //                     }
      //                 }
      auto decodedData = ABI::Decoder::decodeData<std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>, std::string, uint256_t, std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>>(ABI);
      auto decodedTuple = std::get<0>(decodedData);
      auto decodedVector = std::get<0>(decodedTuple);
      REQUIRE(std::get<0>(decodedVector[0]) == uint256_t(81236712741283));
      REQUIRE(std::get<1>(decodedVector[0]) == "Hello World v1!");
      REQUIRE(std::get<2>(decodedVector[0]) == uint256_t(81273854512));
      REQUIRE(std::get<3>(decodedVector[0]) == "Hello World v2!");
      REQUIRE(std::get<0>(decodedVector[1]) == uint256_t(3841267518723));
      REQUIRE(std::get<1>(decodedVector[1]) == "Hello World v3!");
      REQUIRE(std::get<2>(decodedVector[1]) == uint256_t(5189372576123));
      REQUIRE(std::get<3>(decodedVector[1]) == "Hello World v4!");
      REQUIRE(std::get<1>(decodedTuple) == "Hello World v5!");
      REQUIRE(std::get<2>(decodedTuple) == uint256_t(1298318812));
      auto decodedVector2 = std::get<3>(decodedTuple);
      REQUIRE(std::get<0>(decodedVector2[0]) == uint256_t(81236712741283));
      REQUIRE(std::get<1>(decodedVector2[0]) == "Hello World v1!");
      REQUIRE(std::get<2>(decodedVector2[0]) == uint256_t(81273854512));
      REQUIRE(std::get<3>(decodedVector2[0]) == "Hello World v2!");
      REQUIRE(std::get<0>(decodedVector2[1]) == uint256_t(3841267518723));
      REQUIRE(std::get<1>(decodedVector2[1]) == "Hello World v3!");
      REQUIRE(std::get<2>(decodedVector2[1]) == uint256_t(5189372576123));
      REQUIRE(std::get<3>(decodedVector2[1]) == "Hello World v4!");
    }

    SECTION("Decode std::tuple<std::vector<std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>,std::string,uint256_t,std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>>>>,std::string,std::vector<std::tuple<std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>>,std::string,uint256_t,std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>>>")
    {
      auto ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "0000000000000000000000000000000000000000000000000000000000000c40"
                                    "0000000000000000000000000000000000000000000000000000000000000c80"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000600"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "00000000000000000000000000000000000000000000000000000000000002e0"
                                    "000000000000000000000000000000000000000000000000000000004d62c5dc"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "000000000000000000000000000000000000000000000000000000011011b5fd"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000002509166"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000011011ba36"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000011016d484"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633342100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "0000000000000000000000000000000000000000000000000000000013f61ed8"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000020eca5e"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000321cb90"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000035c4649"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "00000000000000000000000000000000000000000000000000000000000002e0"
                                    "00000000000000000000000000000000000000000000000000000000024c9cef"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000000000049ab62fb"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000000455bbf1"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207637210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207638210000000000000000000000000000000000"
                                    "00000000000000000000000000000000000000000000000000000000155200a4"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000000096109b"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631302100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "00000000000000000000000000000000000000000000000000000339d188cffe"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000024a2037"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000099c5bdcc"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000021d86fb"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631342100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000d"
                                    "6262626262626262626262626200000000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000600"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "00000000000000000000000000000000000000000000000000000001104376fb"
                                    "0000000000000000000000000000000000000000000000000000000000000360"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "0000000000000000000000000000000000000000000000000000298b76fc8c04"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000000010e7ad169"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631352100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631362100000000000000000000000000000000"
                                    "00000000000000000000000000000000000000000000000000000000000c0c3c"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000000000361eb7b"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631372100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631382100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000000000000084a0d"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000036aa35f31bc"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631392100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632302100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000e5e11e9267"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000005f177be8e64"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "000000000000000000000000000000000000000000000000000000000053359c"
                                    "0000000000000000000000000000000000000000000000000000000000000360"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "000000000000000000000000000000000000000000000000000043d1af405ba5"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000002016e5a4d17a5"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632342100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000396725fc52"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000051bb61e4e478"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632352100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632362100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000002ce4915b71fee"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000c320e0d726e7"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632372100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632382100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000003319b32675595"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000002ecb56662e1"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632392100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633302100000000000000000000000000000000");
      // Expected = {
      //              {
      //                {
      //                  {
      //                    {4564563453, "Hello World v1!", 38834534, "Hello World v2!"},
      //                    {4564564534, "Hello World v3!", 4564898948 , "Hello World v4!"}
      //                  },
      //                  "Hello World v34!",
      //                  1298318812,
      //                  {
      //                    {334896856, {"Hello World v1!", 34523742}, "Hello World v2!"},
      //                    {52546448, {"Hello World v3!", 56378953}, "Hello World v4!"}
      //                  }
      //                },
      //                {
      //                  {
      //                    {1235968763, "Hello World v7!", 72727537, "Hello World v8!"},
      //                    {357695652, "Hello World v9!", 9834651, "Hello World v10!"}
      //                  },
      //                  "Hello World v33!",
      //                  38575343,
      //                  {
      //                    {3546863423486, {"Hello World v11!", 38412343}, "Hello World v12!"},
      //                    {2579873228, {"Hello World v13!", 35489531}, "Hello World v14!"}
      //                  }
      //                }
      //              },
      //              "bbbbbbbbbbbbb",
      //            {
      //              {
      //                {
      //                  {45678973455364, {"Hello World v15!", 4537897321}, "Hello World v16!"},
      //                  {789564, {"Hello World v17!", 56748923}, "Hello World v18!"}
      //                },
      //                "Hello World v32!",
      //                4567824123,
      //                {
      //                  {543245, "Hello World v19!", 3756542341564 , "Hello World v20!"},
      //                  {987324387943, "Hello World v21!", 6534654234212, "Hello World v22!"}
      //                }
      //              },
      //              {
      //                {
      //                  {74567867456421, {"Hello World v23!", 564523426453413}, "Hello World v24!"},
      //                  {246543678546, {"Hello World v25!", 89865243124856}, "Hello World v26!"}
      //                },
      //                "Hello World v31!",
      //                5453212,
      //                {
      //                  {789763245678574, "Hello World v27!", 214545978566375, "Hello World v28!"},
      //                  {898967565456789, "Hello World v29!", 3215678923489, "Hello World v30!"}
      //                }
      //              }
      //            }
      //
    auto decodedData = ABI::Decoder::decodeData<std::tuple<
                                         std::vector<
                                           std::tuple<
                                             std::vector<
                                               std::tuple<uint256_t, std::string, uint256_t, std::string>
                                             >,
                                             std::string,
                                             uint256_t,
                                             std::vector<
                                               std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                             >
                                           >
                                         >,
                                         std::string,
                                         std::vector<
                                           std::tuple<
                                             std::vector<
                                               std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                             >,
                                             std::string,
                                             uint256_t,
                                             std::vector<
                                               std::tuple<uint256_t, std::string, uint256_t, std::string>
                                             >
                                           >
                                         >
                                        >>(ABI);

      auto decodedTuple = std::get<0>(decodedData);
      auto firstVector = std::get<0>(decodedTuple);
      auto middleString = std::get<1>(decodedTuple);
      auto secondVector = std::get<2>(decodedTuple);
      REQUIRE(middleString == "bbbbbbbbbbbbb");

      REQUIRE(firstVector.size() == 2);
      REQUIRE(secondVector.size() == 2);

      std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>> firstVectorIndexZeroFirstVector = std::get<0>(firstVector[0]);
      auto firstVectorIndexZeroMiddleString = std::get<1>(firstVector[0]);
      auto firstVectorIndexZeroMiddleUint = std::get<2>(firstVector[0]);
      std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>> firstVectorIndexZeroLastVector = std::get<3>(firstVector[0]);
      REQUIRE(firstVectorIndexZeroFirstVector.size() == 2);
      REQUIRE(firstVectorIndexZeroLastVector.size() == 2);

      std::tuple<uint256_t, std::string, uint256_t, std::string> firstVectorFirstVectorFirstTuple = firstVectorIndexZeroFirstVector[0];
      std::tuple<uint256_t, std::string, uint256_t, std::string> firstVectorFirstVectorSecondTuple = firstVectorIndexZeroFirstVector[1];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> firstVectorLastVectorFirstTuple = firstVectorIndexZeroLastVector[0];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> firstVectorLastVectorSecondTuple = firstVectorIndexZeroLastVector[1];
      REQUIRE(std::get<0>(firstVectorFirstVectorFirstTuple) == uint256_t(4564563453));
      REQUIRE(std::get<1>(firstVectorFirstVectorFirstTuple) == "Hello World v1!");
      REQUIRE(std::get<2>(firstVectorFirstVectorFirstTuple) == uint256_t(38834534));
      REQUIRE(std::get<3>(firstVectorFirstVectorFirstTuple) == "Hello World v2!");
      REQUIRE(std::get<0>(firstVectorFirstVectorSecondTuple) == uint256_t(4564564534));
      REQUIRE(std::get<1>(firstVectorFirstVectorSecondTuple) == "Hello World v3!");
      REQUIRE(std::get<2>(firstVectorFirstVectorSecondTuple) == uint256_t(4564898948));
      REQUIRE(std::get<3>(firstVectorFirstVectorSecondTuple) == "Hello World v4!");
      REQUIRE(firstVectorIndexZeroMiddleString == "Hello World v34!");
      REQUIRE(firstVectorIndexZeroMiddleUint == uint256_t(1298318812));
      REQUIRE(std::get<0>(firstVectorLastVectorFirstTuple) == uint256_t(334896856));
      REQUIRE(std::get<0>(std::get<1>(firstVectorLastVectorFirstTuple)) == "Hello World v1!");
      REQUIRE(std::get<1>(std::get<1>(firstVectorLastVectorFirstTuple)) == uint256_t(34523742));
      REQUIRE(std::get<2>(firstVectorLastVectorFirstTuple) == "Hello World v2!");
      REQUIRE(std::get<0>(firstVectorLastVectorSecondTuple) == uint256_t(52546448));
      REQUIRE(std::get<0>(std::get<1>(firstVectorLastVectorSecondTuple)) == "Hello World v3!");
      REQUIRE(std::get<1>(std::get<1>(firstVectorLastVectorSecondTuple)) == uint256_t(56378953));
      REQUIRE(std::get<2>(firstVectorLastVectorSecondTuple) == "Hello World v4!");

      std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>> firstVectorIndexOneFirstVector = std::get<0>(firstVector[1]);
      auto firstVectorIndexOneMiddleString = std::get<1>(firstVector[1]);
      auto firstVectorIndexOneMiddleUint = std::get<2>(firstVector[1]);
      std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>> firstVectorIndexOneLastVector = std::get<3>(firstVector[1]);
      REQUIRE(firstVectorIndexOneFirstVector.size() == 2);
      REQUIRE(firstVectorIndexOneLastVector.size() == 2);

      std::tuple<uint256_t, std::string, uint256_t, std::string> firstVectorIndexOneFirstVectorFirstTuple = firstVectorIndexOneFirstVector[0];
      std::tuple<uint256_t, std::string, uint256_t, std::string> firstVectorIndexOneFirstVectorSecondTuple = firstVectorIndexOneFirstVector[1];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> firstVectorIndexOneLastVectorFirstTuple = firstVectorIndexOneLastVector[0];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> firstVectorIndexOneLastVectorSecondTuple = firstVectorIndexOneLastVector[1];
      REQUIRE(std::get<0>(firstVectorIndexOneFirstVectorFirstTuple) == uint256_t(1235968763));
      REQUIRE(std::get<1>(firstVectorIndexOneFirstVectorFirstTuple) == "Hello World v7!");
      REQUIRE(std::get<2>(firstVectorIndexOneFirstVectorFirstTuple) == uint256_t(72727537));
      REQUIRE(std::get<3>(firstVectorIndexOneFirstVectorFirstTuple) == "Hello World v8!");
      REQUIRE(std::get<0>(firstVectorIndexOneFirstVectorSecondTuple) == uint256_t(357695652));
      REQUIRE(std::get<1>(firstVectorIndexOneFirstVectorSecondTuple) == "Hello World v9!");
      REQUIRE(std::get<2>(firstVectorIndexOneFirstVectorSecondTuple) == uint256_t(9834651));
      REQUIRE(std::get<3>(firstVectorIndexOneFirstVectorSecondTuple) == "Hello World v10!");
      REQUIRE(firstVectorIndexOneMiddleString == "Hello World v33!");
      REQUIRE(firstVectorIndexOneMiddleUint == uint256_t(38575343));
      REQUIRE(std::get<0>(firstVectorIndexOneLastVectorFirstTuple) == uint256_t(3546863423486));
      REQUIRE(std::get<0>(std::get<1>(firstVectorIndexOneLastVectorFirstTuple)) == "Hello World v11!");
      REQUIRE(std::get<1>(std::get<1>(firstVectorIndexOneLastVectorFirstTuple)) == uint256_t(38412343));
      REQUIRE(std::get<2>(firstVectorIndexOneLastVectorFirstTuple) == "Hello World v12!");
      REQUIRE(std::get<0>(firstVectorIndexOneLastVectorSecondTuple) == uint256_t(2579873228));
      REQUIRE(std::get<0>(std::get<1>(firstVectorIndexOneLastVectorSecondTuple)) == "Hello World v13!");
      REQUIRE(std::get<1>(std::get<1>(firstVectorIndexOneLastVectorSecondTuple)) == uint256_t(35489531));
      REQUIRE(std::get<2>(firstVectorIndexOneLastVectorSecondTuple) == "Hello World v14!");

      std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>> secondVectorIndexZeroFirstVector = std::get<0>(secondVector[0]);
      auto secondVectorIndexZeroMiddleString = std::get<1>(secondVector[0]);
      auto secondVectorIndexZeroMiddleUint = std::get<2>(secondVector[0]);
      std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>> secondVectorIndexZeroLastVector = std::get<3>(secondVector[0]);
      REQUIRE(secondVectorIndexZeroFirstVector.size() == 2);
      REQUIRE(secondVectorIndexZeroLastVector.size() == 2);

      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> secondVectorIndexZeroFirstVectorFirstTuple = secondVectorIndexZeroFirstVector[0];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> secondVectorIndexZeroFirstVectorSecondTuple = secondVectorIndexZeroFirstVector[1];
      std::tuple<uint256_t, std::string, uint256_t, std::string> secondVectorIndexZeroLastVectorFirstTuple = secondVectorIndexZeroLastVector[0];
      std::tuple<uint256_t, std::string, uint256_t, std::string> secondVectorIndexZeroLastVectorSecondTuple = secondVectorIndexZeroLastVector[1];
      REQUIRE(std::get<0>(secondVectorIndexZeroFirstVectorFirstTuple) == uint256_t(45678973455364));
      REQUIRE(std::get<0>(std::get<1>(secondVectorIndexZeroFirstVectorFirstTuple)) == "Hello World v15!");
      REQUIRE(std::get<1>(std::get<1>(secondVectorIndexZeroFirstVectorFirstTuple)) == uint256_t(4537897321));
      REQUIRE(std::get<2>(secondVectorIndexZeroFirstVectorFirstTuple) == "Hello World v16!");
      REQUIRE(std::get<0>(secondVectorIndexZeroFirstVectorSecondTuple) == uint256_t(789564));
      REQUIRE(std::get<0>(std::get<1>(secondVectorIndexZeroFirstVectorSecondTuple)) == "Hello World v17!");
      REQUIRE(std::get<1>(std::get<1>(secondVectorIndexZeroFirstVectorSecondTuple)) == uint256_t(56748923));
      REQUIRE(std::get<2>(secondVectorIndexZeroFirstVectorSecondTuple) == "Hello World v18!");
      REQUIRE(secondVectorIndexZeroMiddleString == "Hello World v32!");
      REQUIRE(secondVectorIndexZeroMiddleUint == uint256_t(4567824123));
      REQUIRE(std::get<0>(secondVectorIndexZeroLastVectorFirstTuple) == uint256_t(543245));
      REQUIRE(std::get<1>(secondVectorIndexZeroLastVectorFirstTuple) == "Hello World v19!");
      REQUIRE(std::get<2>(secondVectorIndexZeroLastVectorFirstTuple) == uint256_t(3756542341564));
      REQUIRE(std::get<3>(secondVectorIndexZeroLastVectorFirstTuple) == "Hello World v20!");
      REQUIRE(std::get<0>(secondVectorIndexZeroLastVectorSecondTuple) == uint256_t(987324387943));
      REQUIRE(std::get<1>(secondVectorIndexZeroLastVectorSecondTuple) == "Hello World v21!");
      REQUIRE(std::get<2>(secondVectorIndexZeroLastVectorSecondTuple) == uint256_t(6534654234212));
      REQUIRE(std::get<3>(secondVectorIndexZeroLastVectorSecondTuple) == "Hello World v22!");

      std::vector<std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>> secondVectorIndexOneFirstVector = std::get<0>(secondVector[1]);
      auto secondVectorIndexOneMiddleString = std::get<1>(secondVector[1]);
      auto secondVectorIndexOneMiddleUint = std::get<2>(secondVector[1]);
      std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>> secondVectorIndexOneLastVector = std::get<3>(secondVector[1]);
      REQUIRE(secondVectorIndexOneFirstVector.size() == 2);
      REQUIRE(secondVectorIndexOneLastVector.size() == 2);

      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> secondVectorIndexOneFirstVectorFirstTuple = secondVectorIndexOneFirstVector[0];
      std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string> secondVectorIndexOneFirstVectorSecondTuple = secondVectorIndexOneFirstVector[1];
      std::tuple<uint256_t, std::string, uint256_t, std::string> secondVectorIndexOneLastVectorFirstTuple = secondVectorIndexOneLastVector[0];
      std::tuple<uint256_t, std::string, uint256_t, std::string> secondVectorIndexOneLastVectorSecondTuple = secondVectorIndexOneLastVector[1];
      REQUIRE(std::get<0>(secondVectorIndexOneFirstVectorFirstTuple) == uint256_t(74567867456421));
      REQUIRE(std::get<0>(std::get<1>(secondVectorIndexOneFirstVectorFirstTuple)) == "Hello World v23!");
      REQUIRE(std::get<1>(std::get<1>(secondVectorIndexOneFirstVectorFirstTuple)) == uint256_t(564523426453413));
      REQUIRE(std::get<2>(secondVectorIndexOneFirstVectorFirstTuple) == "Hello World v24!");
      REQUIRE(std::get<0>(secondVectorIndexOneFirstVectorSecondTuple) == uint256_t(246543678546));
      REQUIRE(std::get<0>(std::get<1>(secondVectorIndexOneFirstVectorSecondTuple)) == "Hello World v25!");
      REQUIRE(std::get<1>(std::get<1>(secondVectorIndexOneFirstVectorSecondTuple)) == uint256_t(89865243124856));
      REQUIRE(std::get<2>(secondVectorIndexOneFirstVectorSecondTuple) == "Hello World v26!");
      REQUIRE(secondVectorIndexOneMiddleString == "Hello World v31!");
      REQUIRE(secondVectorIndexOneMiddleUint == uint256_t(5453212));
      REQUIRE(std::get<0>(secondVectorIndexOneLastVectorFirstTuple) == uint256_t(789763245678574));
      REQUIRE(std::get<1>(secondVectorIndexOneLastVectorFirstTuple) == "Hello World v27!");
      REQUIRE(std::get<2>(secondVectorIndexOneLastVectorFirstTuple) == uint256_t(214545978566375));
      REQUIRE(std::get<3>(secondVectorIndexOneLastVectorFirstTuple) == "Hello World v28!");
      REQUIRE(std::get<0>(secondVectorIndexOneLastVectorSecondTuple) == uint256_t(898967565456789));
      REQUIRE(std::get<1>(secondVectorIndexOneLastVectorSecondTuple) == "Hello World v29!");
      REQUIRE(std::get<2>(secondVectorIndexOneLastVectorSecondTuple) == uint256_t(3215678923489));
      REQUIRE(std::get<3>(secondVectorIndexOneLastVectorSecondTuple) == "Hello World v30!");
    }

    SECTION("Decode std::tuple<std::vector<std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>>, std::string, uint256_t, std::vector<std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>>>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000000000000001a0"
                                     "0000000000000000000000000000000000000000000000001118e61e9ca26003"
                                     "00000000000000000000000000000000000000000000000000000000000001e0"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000d17a5eb60"
                                     "000000000000000000000000000000000000000000000000000000b019b66262"
                                     "000000000000000000000000000000000000000000000000000000af2b45b47c"
                                     "0000000000000000000000000000000000000000000000000000051d4fe13f6b"
                                     "00000000000000000000000000000000000000000000000000000000048cef94"
                                     "0000000000000000000000000000000000000000000000000000009636cac286"
                                     "000000000000000000000000000000000000000000000000000006f5f55cb10e"
                                     "00000000000000000000000000000000000000000000000000000083762d8c7f"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000000000040"
                                     "0000000000000000000000000000000000000000000000000000000000000140"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000001dffbac9c68b"
                                     "00000000000000000000000000000000000000000000000000004b7964a5f333"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "0000000000000000000000000000000000000000000000000000b00cba5e323a"
                                     "00000000000000000000000000000000000000000000000000000001335d3307"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207634210000000000000000000000000000000000");
      // Expected = {
      //              {
      //                {56231324512, 756345627234, 752345265276, 5623452352363},
      //                {76345236, 645164352134, 7653453246734, 564623412351}
      //              },
      //              "Hello World v9!",
      //              1231987517237125123,
      //              {
      //                    {"Hello World v1!",{ 32984187651723, 82984751723315}, "Hello World v2!"},
      //                    {"Hello World v3!",{ 193568712831546, 5156713223 }, "Hello World v4!"}
      //              }
      //            }
      auto decodedData = ABI::Decoder::decodeData<std::tuple<
                                         std::vector<
                                           std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>
                                         >,
                                         std::string,
                                         uint256_t,
                                         std::vector<
                                           std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>
                                         >
                                        >>(ABI);

      auto decodedTuple = std::get<0>(decodedData);
      auto firstVector = std::get<0>(decodedTuple);
      auto middleString = std::get<1>(decodedTuple);
      auto middleUint = std::get<2>(decodedTuple);
      auto secondVector = std::get<3>(decodedTuple);

      REQUIRE(middleString == "Hello World v9!");
      REQUIRE(middleUint == uint256_t(1231987517237125123));
      REQUIRE(firstVector.size() == 2);
      REQUIRE(secondVector.size() == 2);
      REQUIRE(std::get<0>(firstVector[0]) == uint256_t(56231324512));
      REQUIRE(std::get<1>(firstVector[0]) == uint256_t(756345627234));
      REQUIRE(std::get<2>(firstVector[0]) == uint256_t(752345265276));
      REQUIRE(std::get<3>(firstVector[0]) == uint256_t(5623452352363));
      REQUIRE(std::get<0>(firstVector[1]) == uint256_t(76345236));
      REQUIRE(std::get<1>(firstVector[1]) == uint256_t(645164352134));
      REQUIRE(std::get<2>(firstVector[1]) == uint256_t(7653453246734));
      REQUIRE(std::get<3>(firstVector[1]) == uint256_t(564623412351));
      REQUIRE(std::get<0>(secondVector[0]) == "Hello World v1!");
      REQUIRE(std::get<0>(std::get<1>(secondVector[0])) == uint256_t(32984187651723));
      REQUIRE(std::get<1>(std::get<1>(secondVector[0])) == uint256_t(82984751723315));
      REQUIRE(std::get<2>(secondVector[0]) == "Hello World v2!");
      REQUIRE(std::get<0>(secondVector[1]) == "Hello World v3!");
      REQUIRE(std::get<0>(std::get<1>(secondVector[1])) == uint256_t(193568712831546));
      REQUIRE(std::get<1>(std::get<1>(secondVector[1])) == uint256_t(5156713223));
      REQUIRE(std::get<2>(secondVector[1]) == "Hello World v4!");
    }

    SECTION("Decode std::vector<std::vector<std::tuple<uint256_t,uint256_t,uint256_t>>>") {
      const Bytes ABI = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000060"
                                     "00000000000000000000000000000000000000000000000000000000000001a0"
                                     "00000000000000000000000000000000000000000000000000000000000002e0"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000001"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000004"
                                     "0000000000000000000000000000000000000000000000000000000000000005"
                                     "0000000000000000000000000000000000000000000000000000000000000006"
                                     "0000000000000000000000000000000000000000000000000000000000000007"
                                     "0000000000000000000000000000000000000000000000000000000000000008"
                                     "0000000000000000000000000000000000000000000000000000000000000009"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "000000000000000000000000000000000000000000000000000000000000000a"
                                     "000000000000000000000000000000000000000000000000000000000000000b"
                                     "000000000000000000000000000000000000000000000000000000000000000c"
                                     "000000000000000000000000000000000000000000000000000000000000000d"
                                     "000000000000000000000000000000000000000000000000000000000000000e"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "0000000000000000000000000000000000000000000000000000000000000010"
                                     "0000000000000000000000000000000000000000000000000000000000000011"
                                     "0000000000000000000000000000000000000000000000000000000000000012"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000013"
                                     "0000000000000000000000000000000000000000000000000000000000000014"
                                     "0000000000000000000000000000000000000000000000000000000000000015"
                                     "0000000000000000000000000000000000000000000000000000000000000016"
                                     "0000000000000000000000000000000000000000000000000000000000000017"
                                     "0000000000000000000000000000000000000000000000000000000000000018"
                                     "0000000000000000000000000000000000000000000000000000000000000019"
                                     "000000000000000000000000000000000000000000000000000000000000001a"
                                     "000000000000000000000000000000000000000000000000000000000000001b");

      // Expected = {
      //              {
      //                {1,2,3},
      //                {4,5,6},
      //                {7,8,9}
      //              },
      //              {
      //                {10,11,12},
      //                {13,14,15},
      //                {16,17,18},
      //                {19,20,21}
      //              }
      //            }
      auto decodedDataTpl = ABI::Decoder::decodeData<std::vector<std::vector<std::tuple<uint256_t,uint256_t,uint256_t>>>>(ABI);
      auto decodedData = std::get<0>(decodedDataTpl);
      std::vector<std::tuple<uint256_t,uint256_t,uint256_t>> vector1 = {{1,2,3},{4,5,6},{7,8,9}};
      std::vector<std::tuple<uint256_t,uint256_t,uint256_t>> vector2 = {{10,11,12},{13,14,15},{16,17,18}};
      std::vector<std::tuple<uint256_t,uint256_t,uint256_t>> vector3 = {{19,20,21},{22,23,24},{25,26,27}};
      REQUIRE(decodedData.size() == 3);
      REQUIRE(decodedData[0] == vector1);
      REQUIRE(decodedData[1] == vector2);
      REQUIRE(decodedData[2] == vector3);
    }
  };
TEST_CASE("ABI decoder accepts independent nested tuple and vector literals", "[unit][contract][abi-decoder]") {
  const Bytes nested = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  const auto decoded = std::get<0>(ABI::Decoder::decodeData<std::tuple<std::vector<std::string>, uint256_t>>(nested));
  REQUIRE(std::get<0>(decoded) == std::vector<std::string>{"A", "BC"});
  REQUIRE(std::get<1>(decoded) == uint256_t(7));

  const Bytes staticNested = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000003");
  const auto staticValue = std::get<0>(ABI::Decoder::decodeData<std::tuple<uint256_t, std::tuple<uint256_t, uint256_t>>>(staticNested));
  REQUIRE(std::get<0>(staticValue) == uint256_t(1));
  REQUIRE(std::get<0>(std::get<1>(staticValue)) == uint256_t(2));
  REQUIRE(std::get<1>(std::get<1>(staticValue)) == uint256_t(3));

}

TEST_CASE("ABI decoder rejects full-width structural words", "[unit][contract][abi-decoder]") {
  const Bytes nested = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  for (const size_t word : {size_t(0), size_t(1), size_t(3), size_t(4), size_t(6)}) {
    DYNAMIC_SECTION("nested structural word " << word) {
      Bytes malformed = nested;
      malformed[word * 32] = 1;
      REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::tuple<std::vector<std::string>, uint256_t>>(malformed)), std::length_error);
    }
  }

  const Bytes dynamicValue = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000");
  for (const size_t word : {size_t(0), size_t(1)}) {
    DYNAMIC_SECTION("bytes and string structural word " << word) {
      Bytes malformed = dynamicValue;
      malformed[word * 32] = 1;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Bytes>(malformed), std::length_error);
      REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::string>(malformed), std::length_error);
    }
  }
  const Bytes vectorValue = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "0000000000000000000000000000000000000000000000000000000000000007");
  for (const size_t word : {size_t(0), size_t(1)}) {
    DYNAMIC_SECTION("vector structural word " << word) {
      Bytes malformed = vectorValue;
      malformed[word * 32] = 1;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<uint256_t>>(malformed), std::length_error);
    }
  }
}

TEST_CASE("ABI decoder preserves shared-tail aliases and checks public cursor", "[unit][contract][abi-decoder]") {
  const Bytes alias = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000");
  const auto aliasResult = ABI::Decoder::decodeData<std::vector<std::string>>(alias);
  REQUIRE(std::get<0>(aliasResult) == std::vector<std::string>{"A", "A"});
  const Bytes one = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000001");
  REQUIRE_THROWS_AS(ABI::Decoder::decodeData<uint256_t>(one, UINT64_MAX), std::length_error);
}

TEST_CASE("ABI decoder rejects bounded malformed active frames", "[unit][contract][abi-decoder]") {
  const Bytes stringValue = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000");
  SECTION("truncated string payload") {
    Bytes malformed = stringValue;
    malformed[63] = 2;
    malformed.resize(65);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::string>(malformed), std::length_error);
  }
  SECTION("offset at end of frame") {
    Bytes malformed = stringValue;
    malformed[31] = 96;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::string>(malformed), std::length_error);
  }
  SECTION("declared length past frame") {
    Bytes malformed = stringValue;
    malformed[63] = 33;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Bytes>(malformed), std::length_error);
  }
  const Bytes vectorValue = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "0000000000000000000000000000000000000000000000000000000000000007");
  SECTION("vector count exceeds available head") {
    Bytes malformed = vectorValue;
    malformed[63] = 2;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<uint256_t>>(malformed), std::length_error);
  }
  SECTION("vector head product overflows") {
    Bytes malformed = vectorValue;
    for (size_t i = 56; i < 64; ++i) malformed[i] = 0xff;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<uint256_t>>(malformed), std::length_error);
  }
}

TEST_CASE("ABI decoding checks nested dynamic frame bases and full-width words", "[unit][contract][abi-decoder-edge]") {
  // Independent ABI layout for vector<(string,uint256)>: the vector offsets are
  // relative to its post-length element frame; each string offset is relative
  // to its own tuple frame. These words are literal wire data, not encoder output.
  const Bytes valid = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "00000000000000000000000000000000000000000000000000000000000000c0"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000011"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000022"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  using Element = std::tuple<std::string, uint256_t>;
  const std::vector<Element> expected{{"A", uint256_t(17)}, {"BC", uint256_t(34)}};
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::vector<Element>>(valid)) == expected);

  SECTION("shared tuple tail remains valid") {
    Bytes alias = valid;
    alias[3 * 32 + 31] = 0x40;
    const std::vector<Element> repeated{{"A", uint256_t(17)}, {"A", uint256_t(17)}};
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::vector<Element>>(alias)) == repeated);
  }
  SECTION("each reachable structural word uses all 256 bits") {
    for (const size_t word : {size_t(1), size_t(2), size_t(3), size_t(4), size_t(6), size_t(8), size_t(10)}) {
      DYNAMIC_SECTION("word " << word) {
        Bytes malformed = valid;
        malformed[word * 32 + 23] = 1; // Add 2^64 without changing low 64 bits.
        REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(malformed), std::length_error);
      }
    }
  }
  SECTION("truncated nested payload rejects cleanly") {
    Bytes truncated = valid;
    truncated.resize(11 * 32 + 1);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<Element>>(truncated), std::length_error);
  }
}

TEST_CASE("ABI decoding checks the cursor of an empty public decode", "[unit][contract][abi-decoder-edge]") {
  const Bytes empty;
  REQUIRE(ABI::Decoder::decodeData<>(empty, 0) == std::tuple<>{});
  REQUIRE_THROWS_AS(ABI::Decoder::decodeData<>(empty, UINT64_MAX), std::length_error);
}

namespace {
void appendBudgetWord(Bytes& data, size_t value) {
  const size_t start = data.size();
  data.resize(start + 32, 0);
  for (size_t i = 0; i < sizeof(value); ++i) {
    data[start + 31 - i] = static_cast<uint8_t>(value & 0xff);
    value >>= 8;
  }
}

// Each offset is relative to the element frame of its containing dynamic vector.
// The two vector levels share a single Bytes tail, so the wire size grows with
// outer + inner while decoded copies grow with outer * inner * payload size.
Bytes repeatedBudgetTail(size_t outer, size_t inner, size_t payloadSize) {
  Bytes data;
  appendBudgetWord(data, 32);
  appendBudgetWord(data, outer);
  for (size_t i = 0; i < outer; ++i) appendBudgetWord(data, outer * 32);
  appendBudgetWord(data, inner);
  for (size_t i = 0; i < inner; ++i) appendBudgetWord(data, inner * 32);
  appendBudgetWord(data, payloadSize);
  data.insert(data.end(), payloadSize, 0x41);
  data.resize((data.size() + 31) / 32 * 32, 0);
  return data;
}

template <typename Probe> void requireBudgetRejectionWithinWatchdog(Probe probe) {
  const auto begin = std::chrono::steady_clock::now();
  const pid_t child = fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    try {
      probe();
      _exit(42); // Completed an amplified decode: a behavioral failure.
    } catch (const std::length_error&) {
      _exit(0);
    } catch (...) {
      _exit(43); // An unrelated exception does not establish budget rejection.
    }
  }
  int status = 0;
  struct rusage usage {};
  bool timedOut = false;
  int waitError = 0;
  for (;;) {
    const pid_t waited = wait4(child, &status, WNOHANG, &usage);
    if (waited == child) break;
    if (waited < 0) {
      if (errno == EINTR) continue;
      waitError = errno;
      kill(child, SIGKILL);
      while (wait4(child, &status, 0, &usage) < 0 && errno == EINTR) {}
      break;
    }
    if (std::chrono::steady_clock::now() - begin >= std::chrono::seconds(8)) {
      timedOut = true;
      kill(child, SIGKILL);
      pid_t reaped;
      do { reaped = wait4(child, &status, 0, &usage); }
      while (reaped < 0 && errno == EINTR);
      if (reaped < 0) waitError = errno;
      break;
    }
    usleep(10000);
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - begin).count();
  INFO("child elapsed_ms=" << elapsed << " peak_rss_kib=" << usage.ru_maxrss
       << " status=" << status << " wait_error=" << waitError);
  REQUIRE(waitError == 0);
  REQUIRE_FALSE(timedOut);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
}
} // namespace

TEST_CASE("ABI cumulative budget retains small shared and independent tails", "[unit][contract][abi-budget-edge]") {
  using Nested = std::vector<std::vector<Bytes>>;
  const Bytes shared = repeatedBudgetTail(2, 2, 2);
  const auto sharedResult = std::get<0>(ABI::Decoder::decodeData<Nested>(shared));
  REQUIRE(sharedResult == Nested(2, std::vector<Bytes>(2, Bytes{0x41, 0x41})));

  // Two independent vector tails, each with its own Bytes payload. The second
  // outer offset accounts for all words in the first vector tail.
  Bytes distinct;
  appendBudgetWord(distinct, 32);
  appendBudgetWord(distinct, 2);
  appendBudgetWord(distinct, 64);
  appendBudgetWord(distinct, 192);
  for (const uint8_t value : {uint8_t(0x41), uint8_t(0x42)}) {
    appendBudgetWord(distinct, 1);
    appendBudgetWord(distinct, 32);
    appendBudgetWord(distinct, 1);
    distinct.push_back(value);
    distinct.resize((distinct.size() + 31) / 32 * 32, 0);
  }
  const auto distinctResult = std::get<0>(ABI::Decoder::decodeData<Nested>(distinct));
  REQUIRE(distinctResult == Nested{{Bytes{0x41}}, {Bytes{0x42}}});
}

TEST_CASE("ABI cumulative budget rejects repeated nested tail amplification", "[unit][contract][abi-budget-edge]") {
  using Nested = std::vector<std::vector<Bytes>>;
  const Bytes input = repeatedBudgetTail(64, 64, 512); // < 5 KiB wire, 2 MiB copied output.
  REQUIRE(input.size() < 5 * 1024);
  requireBudgetRejectionWithinWatchdog([&] { (void)ABI::Decoder::decodeData<Nested>(input); });
}

TEST_CASE("ABI cumulative budget rejects zero-width element visits", "[unit][contract][abi-budget-edge]") {
  Bytes input;
  appendBudgetWord(input, 32);
  appendBudgetWord(input, 1000000); // No element head or tail bytes follow this count.
  REQUIRE(input.size() == 64);
  requireBudgetRejectionWithinWatchdog([&] {
    (void)ABI::Decoder::decodeData<std::vector<std::tuple<>>>(input);
  });
}
TEST_CASE("ABI fixed array current encoder wire and selector", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Strings value{"A", "BC"};
  const Bytes encoded = ABI::Encoder::encodeData(value);

  // Independent wire oracle: count, two offsets relative to the element head,
  // then each string's length and padded content. There is no top-level pointer.
  const Bytes inlineWire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  const Bytes vectorWire = ABI::Encoder::encodeData(std::vector<std::string>{"A", "BC"});

  REQUIRE(encoded == inlineWire);
  REQUIRE(encoded.size() == 7 * 32);
  REQUIRE(vectorWire.size() == 8 * 32);
  REQUIRE(Bytes(vectorWire.begin() + 32, vectorWire.end()) == inlineWire);
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Strings>() == "string[]");
  REQUIRE(ABI::FunctorEncoder::encode<Strings>("arrayCase").value ==
          ABI::FunctorEncoder::encode<std::vector<std::string>>("arrayCase").value);

  const std::array<uint256_t, 2> staticValue{7, 9};
  const Bytes staticWire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009");
  REQUIRE(ABI::Encoder::encodeData(staticValue) == staticWire);
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<decltype(staticValue)>() == "uint256[]");

  // This array is classified as dynamic by isTupleOfDynamicTypes even though
  // isArrayV is false, so its current top-level representation has a pointer.
  using Nested = std::array<std::tuple<std::string, uint256_t>, 2>;
  const Nested nested{{{"A", 7}, {"BC", 9}}};
  const Bytes nestedWire = ABI::Encoder::encodeData(nested);
  const Bytes nestedVectorWire = ABI::Encoder::encodeData(
    std::vector<std::tuple<std::string, uint256_t>>{{"A", 7}, {"BC", 9}});
  REQUIRE(ABI::isDynamic<Nested>());
  REQUIRE(nestedWire.size() == 12 * 32);
  REQUIRE(nestedWire[31] == 0x20);
  REQUIRE(nestedWire == nestedVectorWire);
  REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Nested>() == "(string,uint256)[]");
}

TEST_CASE("ABI fixed array same-layout decoder oracle", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Strings value{"A", "BC"};
  const Bytes wire = ABI::Encoder::encodeData(value);
  INFO("isArrayV=" << ABI::isArrayV<Strings> << ", bytes=" << wire.size()
       << ", selector=" << ABI::FunctorEncoder::encode<Strings>("arrayCase").value);
  REQUIRE(wire == ABI::Encoder::encodeData(value));

  SECTION("current encoder roundtrip") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Strings>(wire)) == value);
  }
  SECTION("malformed count rejects") {
    Bytes malformed = wire;
    malformed[31] = 3;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
  SECTION("malformed high offset rejects") {
    Bytes malformed = wire;
    malformed[32] = 1;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
  SECTION("static element array roundtrip") {
    using Numbers = std::array<uint256_t, 2>;
    const Numbers numbers{7, 9};
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Numbers>(ABI::Encoder::encodeData(numbers))) == numbers);
  }
}

TEST_CASE("ABI fixed array followed by dynamic argument", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Strings value{"A", "BC"};
  const Bytes wire = ABI::Encoder::encodeData(value, std::string("Z"));

  SECTION("current mixed layout") {
    // The array is classified static but emits seven inline words before the
    // next head word. The encoder now counts all seven, so the
    // string offset is 0x100 (historically 0x40, inside the array body).
    REQUIRE(wire.size() == 10 * 32);
    REQUIRE(Bytes(wire.begin(), wire.begin() + 7 * 32) == ABI::Encoder::encodeData(value));
    REQUIRE(wire[7 * 32 + 30] == 0x01);
    REQUIRE(wire[7 * 32 + 31] == 0x00);
  }
  SECTION("overlapping dynamic sibling rejects") {
    // The historical wire differs only in that offset word (0x40).
    Bytes historical = wire;
    historical[7 * 32 + 30] = 0x00;
    historical[7 * 32 + 31] = 0x40;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Strings, std::string>(historical)), std::length_error);
  }
}



TEST_CASE("ABI fixed array rejects malformed source layout", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Bytes valid = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(valid.size() == 7 * 32);
  for (const size_t word : {size_t(0), size_t(1), size_t(2), size_t(3), size_t(5)}) {
    DYNAMIC_SECTION("high structural word " << word) {
      Bytes malformed = valid;
      malformed[word * 32 + 23] = 1;
      REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
    }
  }
  SECTION("unaligned element offset") {
    Bytes malformed = valid;
    malformed[1 * 32 + 31] = 0x41;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
  SECTION("element offset overlaps array head") {
    Bytes malformed = valid;
    malformed[1 * 32 + 31] = 0x20;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
  SECTION("truncated array tail") {
    Bytes malformed = valid;
    malformed.resize(6 * 32 + 1);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
  SECTION("wrong extent") {
    Bytes malformed = valid;
    malformed[31] = 1;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(malformed), std::length_error);
  }
}

TEST_CASE("ABI fixed array nested and zero extent source layouts", "[unit][contract][abi-array]") {
  using Numbers = std::array<uint256_t, 2>;
  using Nested = std::vector<Numbers>;
  const Bytes nested = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "000000000000000000000000000000000000000000000000000000000000000b"
    "000000000000000000000000000000000000000000000000000000000000000d");
  REQUIRE(ABI::Encoder::encodeData(Nested{{7, 9}, {11, 13}}) == nested);
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<Nested>(nested)) == Nested{{7, 9}, {11, 13}});
  const Bytes zero = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(std::array<uint256_t, 0>{}) == zero);
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::array<uint256_t, 0>>(zero)).empty());
}

TEST_CASE("ABI fixed array advances past inline body for static sibling", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Strings expected{"A", "BC"};
  const Bytes wire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000007");
  REQUIRE(ABI::Encoder::encodeData(expected, uint256_t(7)) == wire);
  const auto decoded = ABI::Decoder::decodeData<Strings, uint256_t>(wire);
  REQUIRE(std::get<0>(decoded) == expected);
  REQUIRE(std::get<1>(decoded) == uint256_t(7));
}

TEST_CASE("ABI fixed array dynamic tuple exception retains nested wire", "[unit][contract][abi-array]") {
  using Elements = std::array<std::tuple<std::string, uint256_t>, 2>;
  const Elements expected{{{"A", uint256_t(7)}, {"BC", uint256_t(9)}}};
  const Bytes wire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "00000000000000000000000000000000000000000000000000000000000000c0"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000009"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(expected) == wire);
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<Elements>(wire)) == expected);
}

TEST_CASE("ABI fixed array charges repeated nested aliased tails", "[unit][contract][abi-array]") {
  Bytes input;
  appendBudgetWord(input, 64);
  for (size_t i = 0; i < 64; ++i) appendBudgetWord(input, 64 * 32);
  appendBudgetWord(input, 64);
  for (size_t i = 0; i < 64; ++i) appendBudgetWord(input, 64 * 32);
  appendBudgetWord(input, 512);
  input.insert(input.end(), 512, 0x41);
  REQUIRE(input.size() < 5 * 1024);
  requireBudgetRejectionWithinWatchdog([&] {
    (void)ABI::Decoder::decodeData<std::array<std::vector<Bytes>, 64>>(input);
  });
}

TEST_CASE("ABI fixed array mixed sibling offsets reject in every position", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  const Strings array{"A", "BC"};
  const Bytes first = ABI::Encoder::encodeData(array, std::string("Z"));
  const Bytes last = ABI::Encoder::encodeData(std::string("Z"), array);
  const Bytes middle = ABI::Encoder::encodeData(std::string("Q"), array, std::string("Z"));
  // Each expected stream is assembled from literal words, independently of
  // the encoder under test. The expected* streams are the historical encoder
  // wire: its head counted the seven-word inline array as
  // one word, so the nominal pointers address words in arrayBody. The current
  // encoder emits the corrected* streams, whose pointers follow the actual head.
  const Bytes arrayBody = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  const auto appendCharWord = [](Bytes& bytes, uint8_t c) {
    bytes.push_back(c);
    bytes.resize(bytes.size() + 31, 0);
  };
  Bytes expectedFirst = arrayBody;
  appendBudgetWord(expectedFirst, 64);
  appendBudgetWord(expectedFirst, 1);
  appendCharWord(expectedFirst, 'Z');
  Bytes expectedLast;
  appendBudgetWord(expectedLast, 64);
  expectedLast.insert(expectedLast.end(), arrayBody.begin(), arrayBody.end());
  appendBudgetWord(expectedLast, 1);
  appendCharWord(expectedLast, 'Z');
  Bytes expectedMiddle;
  appendBudgetWord(expectedMiddle, 96);
  expectedMiddle.insert(expectedMiddle.end(), arrayBody.begin(), arrayBody.end());
  appendBudgetWord(expectedMiddle, 160);
  appendBudgetWord(expectedMiddle, 1);
  appendCharWord(expectedMiddle, 'Q');
  appendBudgetWord(expectedMiddle, 1);
  appendCharWord(expectedMiddle, 'Z');
  Bytes correctedFirst = arrayBody;
  appendBudgetWord(correctedFirst, 256);
  appendBudgetWord(correctedFirst, 1);
  appendCharWord(correctedFirst, 'Z');
  Bytes correctedLast;
  appendBudgetWord(correctedLast, 256);
  correctedLast.insert(correctedLast.end(), arrayBody.begin(), arrayBody.end());
  appendBudgetWord(correctedLast, 1);
  appendCharWord(correctedLast, 'Z');
  Bytes correctedMiddle;
  appendBudgetWord(correctedMiddle, 288);
  correctedMiddle.insert(correctedMiddle.end(), arrayBody.begin(), arrayBody.end());
  appendBudgetWord(correctedMiddle, 352);
  appendBudgetWord(correctedMiddle, 1);
  appendCharWord(correctedMiddle, 'Q');
  appendBudgetWord(correctedMiddle, 1);
  appendCharWord(correctedMiddle, 'Z');
  REQUIRE(first == correctedFirst);
  REQUIRE(last == correctedLast);
  REQUIRE(middle == correctedMiddle);
  REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Strings, std::string>(expectedFirst)), std::length_error);
  REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::string, Strings>(expectedLast)), std::length_error);
  REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::string, Strings, std::string>(expectedMiddle)), std::length_error);
}

TEST_CASE("ABI array decoding retains inline scalar words and rejects sibling overlap", "[unit][contract][abi-array-edge]") {
  using Pair = std::array<uint256_t, 2>;
  const Pair values{uint256_t(7), uint256_t(9)};
  const Bytes standalone = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009");
  REQUIRE(ABI::Encoder::encodeData(values) == standalone);
  SECTION("standalone scalar values") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Pair>(standalone)) == values);
  }
  SECTION("full-width count") {
    Bytes highCount = standalone;
    highCount[23] = 1; // 2^64 + 2, with the original low word untouched.
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Pair>(highCount), std::length_error);
  }

  // The historical encoder appended a 0x40 sibling pointer
  // after all three inline array words. That pointer addresses the array's
  // value 9, not the Z tail. The pointer is now 0x80, the actual head end.
  const Bytes corrected = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "5a00000000000000000000000000000000000000000000000000000000000000");
  const Bytes mixed = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "5a00000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(values, std::string("Z")) == corrected);
  SECTION("dynamic sibling points into inline array") {
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Pair, std::string>(mixed)), std::length_error);
  }
}

TEST_CASE("ABI array decoding charges aliased dynamic elements and full-width offsets", "[unit][contract][abi-array-edge]") {
  using Pair = std::array<std::string, 2>;
  const Pair values{"A", "A"};
  const Bytes emitted = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(values) == emitted);
  SECTION("distinct emitted tails") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Pair>(emitted)) == values);
  }
  SECTION("shared bounded tail") {
    Bytes sharedTail = emitted;
    sharedTail[2 * 32 + 31] = 0x40; // Both element offsets select the same bounded tail.
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Pair>(sharedTail)) == values);
  }
  SECTION("full-width element offset") {
    Bytes highOffset = emitted;
    highOffset[2 * 32 + 23] = 1; // High bits in a used offset may not be truncated.
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Pair>(highOffset), std::length_error);
  }
}

TEST_CASE("ABI array rejects the historical vector wire instead of reinterpreting it", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  // Independent literal for the historical vector<string> wire: a 0x20 body
  // pointer, the count, two element offsets and both padded tails. These bytes
  // may not be silently reinterpreted as the current inline array layout.
  const Bytes historical = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000020"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(std::vector<std::string>{"A", "BC"}) == historical);
  REQUIRE(historical.size() == 8 * 32);

  SECTION("historical vector pointer is not an array count") {
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Strings>(historical), std::length_error);
  }

  const Strings value{"A", "BC"};
  const Bytes inlineWire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000");
  SECTION("current array wire stays inline and decodes") {
    REQUIRE(ABI::Encoder::encodeData(value) == inlineWire);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Strings>(inlineWire)) == value);
  }
}

TEST_CASE("ABI nested static arrays decode inline bodies and reject extent damage", "[unit][contract][abi-array]") {
  using Inner = std::array<uint256_t, 2>;
  using Outer = std::array<Inner, 2>;
  const Outer values{Inner{uint256_t(7), uint256_t(9)}, Inner{uint256_t(11), uint256_t(13)}};
  // Outer count, then two inline inner bodies of count + two values each.
  const Bytes wire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000007"
    "0000000000000000000000000000000000000000000000000000000000000009"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "000000000000000000000000000000000000000000000000000000000000000b"
    "000000000000000000000000000000000000000000000000000000000000000d");
  REQUIRE(ABI::Encoder::encodeData(values) == wire);
  SECTION("nested inline bodies") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Outer>(wire)) == values);
  }
  SECTION("malformed inner extent rejects") {
    Bytes damaged = wire;
    damaged[32 + 31] = 3; // Inner count no longer matches the fixed extent.
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Outer>(damaged), std::length_error);
  }
  SECTION("truncated inner body rejects") {
    const Bytes truncated(wire.begin(), wire.begin() + 6 * 32 + 1);
    REQUIRE_THROWS(ABI::Decoder::decodeData<Outer>(truncated));
  }
}

TEST_CASE("ABI array accepts a non-overlapping dynamic sibling tail", "[unit][contract][abi-array]") {
  using Strings = std::array<std::string, 2>;
  // The seven-word array body is inline at words 0..6. Word 7 is the sibling
  // string head, which must point past the body to the tail at word 8.
  const Bytes wire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000002"
    "4243000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000100"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "5a00000000000000000000000000000000000000000000000000000000000000");
  SECTION("tail strictly after the inline body decodes") {
    const auto decoded = ABI::Decoder::decodeData<Strings, std::string>(wire);
    REQUIRE(std::get<0>(decoded) == Strings{"A", "BC"});
    REQUIRE(std::get<1>(decoded) == "Z");
  }
  SECTION("sibling pointer into the inline body rejects") {
    Bytes overlapping = wire;
    overlapping[7 * 32 + 31] = 0x40;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Strings, std::string>(overlapping)), std::length_error);
  }
}

TEST_CASE("ABI array cumulative budget survives aliased repeated tails", "[unit][contract][abi-array]") {
  using Frame = std::array<std::vector<Bytes>, 2>;
  const auto build = [](size_t tailLength) {
    Bytes frame;
    appendBudgetWord(frame, 2);    // Fixed outer array length.
    appendBudgetWord(frame, 64);   // Both outer elements share one inner vector.
    appendBudgetWord(frame, 64);
    appendBudgetWord(frame, 64);   // Inner vector length.
    for (size_t i = 0; i < 64; ++i) appendBudgetWord(frame, 2048); // Every element aliases one tail.
    appendBudgetWord(frame, tailLength);
    frame.insert(frame.end(), tailLength, 0x41);
    frame.resize((frame.size() + 31) / 32 * 32, 0);
    return frame;
  };

  SECTION("small shared tail stays within the per-root budget") {
    const Bytes frame = build(1);
    const auto decoded = std::get<0>(ABI::Decoder::decodeData<Frame>(frame));
    REQUIRE(decoded.size() == 2u);
    REQUIRE(decoded[0].size() == 64u);
    REQUIRE(decoded[1].size() == 64u);
    REQUIRE(decoded[0].front() == Bytes{0x41});
    REQUIRE(decoded[1].back() == Bytes{0x41});
  }

  SECTION("amplified shared tail exhausts the cumulative byte budget") {
    const Bytes frame = build(1024);
    bool rejected = false;
    try {
      (void)ABI::Decoder::decodeData<Frame>(frame);
    } catch (const std::exception& error) {
      rejected = true;
      REQUIRE(std::string(error.what()).find("cumulative decode budget") != std::string::npos);
    }
    REQUIRE(rejected);
  }
}

TEST_CASE("ABI zero-extent dynamic array stays empty", "[unit][contract][abi-array]") {
  using Empty = std::array<std::string, 0>;
  const Bytes wire = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  SECTION("zero count decodes to an empty array") {
    const auto decoded = std::get<0>(ABI::Decoder::decodeData<Empty>(wire));
    REQUIRE(decoded.empty());
  }
  SECTION("non-zero count rejects") {
    Bytes damaged = wire;
    damaged[31] = 1;
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Empty>(damaged), std::length_error);
  }
}

TEST_CASE("ABI recursive static tuple head sizes", "[unit][contract][abi-recursive-head]") {
  using Inner = std::tuple<uint256_t, uint256_t>;
  using S = std::tuple<Inner, uint256_t>;
  // Independent big-endian word construction; the oracle must not reuse the
  // encoder that it is validating.
  const auto word = [](uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  // Dynamic bytes are right-padded inside their final data word.
  const auto tailWord = [](uint8_t value) {
    Bytes out(32, 0);
    out[0] = value;
    return out;
  };
  const auto concat = [](std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) Utils::appendBytes(out, part);
    return out;
  };
  const S value{Inner{uint256_t(1), uint256_t(2)}, uint256_t(3)};
  const Bytes tail{0x61};
  const Bytes body = concat({
    word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3)),
    word(static_cast<uint64_t>(0x80)), word(static_cast<uint64_t>(1)), tailWord(0x61)});

  SECTION("top-level static tuple and adjacent dynamic value") {
    const Bytes encoded = ABI::Encoder::encodeData(value, tail);
    REQUIRE(encoded == body);
    const auto decoded = ABI::Decoder::decodeData<S, Bytes>(encoded);
    REQUIRE(std::get<0>(decoded) == value);
    REQUIRE(std::get<1>(decoded) == tail);
  }

  SECTION("dynamic tuple body retains local offset base") {
    using Outer = std::tuple<S, Bytes>;
    const Outer outer{value, tail};
    const Bytes expected = concat({word(static_cast<uint64_t>(0x20)), body});
    REQUIRE(ABI::Encoder::encodeData(outer) == expected);
  }

  SECTION("vector element body retains local offset base") {
    using Element = std::tuple<S, Bytes>;
    const std::vector<Element> elements{{value, tail}};
    const Bytes expected = concat({
      word(static_cast<uint64_t>(0x20)), word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(0x20)), body});
    REQUIRE(ABI::Encoder::encodeData(elements) == expected);
  }

  SECTION("wholly static vector and flat tuple keep prior wire") {
    const std::vector<S> values{value, value};
    const Bytes staticVector = concat({
      word(static_cast<uint64_t>(0x20)), word(static_cast<uint64_t>(2)),
      word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3)),
      word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3))});
    REQUIRE(ABI::Encoder::encodeData(values) == staticVector);

    const std::tuple<uint256_t, uint256_t, Bytes> flat{uint256_t(1), uint256_t(2), tail};
    const Bytes flatWire = concat({
      word(static_cast<uint64_t>(0x20)), word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)),
      word(static_cast<uint64_t>(0x60)), word(static_cast<uint64_t>(1)), tailWord(0x61)});
    REQUIRE(ABI::Encoder::encodeData(flat) == flatWire);
  }
}

// Regression oracles for the FixedBytes cursor. Every literal below is
// hand-assembled from the ABI schema; the BDK encoder is not used to produce
// the inputs that the decoder is being validated against.
TEST_CASE("ABI FixedBytes scalar advances the shared cursor by one word",
          "[unit][contract][abi-fixedbytes-cursor]") {
  const auto word = [](uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };

  SECTION("N=1..32 at a nonzero prefix index") {
    const auto checkScalar = [&word](auto nConstant) {
      constexpr size_t N = decltype(nConstant)::value;
      Bytes payload(32, 0);
      for (size_t i = 0; i < N; ++i) payload[i] = static_cast<uint8_t>(0x40 + i);
      Bytes wire(32, 0);
      Utils::appendBytes(wire, payload);
      Utils::appendBytes(wire, word(7));
      const View<Bytes> view = Utils::create_view_span(wire);
      ABI::Decoder::DecodeContext context(view);
      uint64_t cursor = 32;
      const FixedBytes<N> decoded = ABI::Decoder::decodeValue<FixedBytes<N>>(view, cursor, context);
      REQUIRE(cursor == 64);
      REQUIRE(decoded.asBytes() == Bytes(payload.begin(), payload.begin() + N));
      const uint256_t following = ABI::Decoder::decodeValue<uint256_t>(view, cursor, context);
      REQUIRE(following == uint256_t(7));
      REQUIRE(cursor == 96);
    };
    // Every supported bytesN scalar N=1..32, not a hand-picked subset.
    [&checkScalar]<size_t... I>(std::index_sequence<I...>) {
      (checkScalar(std::integral_constant<size_t, I + 1>{}), ...);
    }(std::make_index_sequence<32>{});
  }

  SECTION("a short final word rejects and leaves the cursor untouched") {
    Bytes shortWire(31, 0xaa);
    const View<Bytes> view = Utils::create_view_span(shortWire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 0;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeValue<Bytes1>(view, cursor, context)), std::length_error);
    REQUIRE(cursor == 0);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeValue<Bytes32>(view, cursor, context)), std::length_error);
    REQUIRE(cursor == 0);
  }

  SECTION("a nonzero start with a partial remainder rejects and preserves the cursor") {
    Bytes wire(32, 0);
    const View<Bytes> view = Utils::create_view_span(wire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 1;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeValue<Bytes4>(view, cursor, context)), std::length_error);
    REQUIRE(cursor == 1);
  }

  SECTION("a full word at the exact end of the wire is accepted") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000");
    const View<Bytes> view = Utils::create_view_span(wire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 0;
    const Bytes32 decoded = ABI::Decoder::decodeValue<Bytes32>(view, cursor, context);
    REQUIRE(decoded.asBytes() == wire);
    REQUIRE(cursor == 32);
  }

  SECTION("out-of-range and overflowing starts reject and preserve the cursor") {
    Bytes wire(64, 0x11);
    const View<Bytes> view = Utils::create_view_span(wire);
    ABI::Decoder::DecodeContext context(view);
    for (const uint64_t start : {uint64_t(64), uint64_t(33), UINT64_MAX - 31, UINT64_MAX}) {
      uint64_t cursor = start;
      REQUIRE_THROWS_AS((ABI::Decoder::decodeValue<Bytes4>(view, cursor, context)), std::length_error);
      REQUIRE(cursor == start);
    }
  }
}

TEST_CASE("ABI FixedBytes keeps following argument words distinct",
          "[unit][contract][abi-fixedbytes-cursor]") {
  SECTION("TWO-ARGS direct shared cursor") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const View<Bytes> view = Utils::create_view_span(wire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 0;
    const Bytes4 first = ABI::Decoder::decodeValue<Bytes4>(view, cursor, context);
    REQUIRE(cursor == 32);
    const uint256_t second = ABI::Decoder::decodeValue<uint256_t>(view, cursor, context);
    REQUIRE(first.asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(second == uint256_t(7));
    REQUIRE(cursor == 64);
  }

  SECTION("TWO-ARGS decodeData") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const auto decoded = ABI::Decoder::decodeData<Bytes4, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }

  SECTION("REPEATED-SCALARS") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000009");
    const auto decoded = ABI::Decoder::decodeData<Bytes4, Bytes4, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(decoded).asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(std::get<2>(decoded) == uint256_t(9));
  }

  SECTION("ADJACENT-NONZERO") {
    // A nonzero prefix word precedes both adjacent FixedBytes values, so the
    // shared cursor must move 32 -> 64 -> 96 -> 128 without reusing the prefix.
    const Bytes wire = Hex::toBytes(
      "0xdeadbeef00000000000000000000000000000000000000000000000000000000"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const View<Bytes> view = Utils::create_view_span(wire);
    ABI::Decoder::DecodeContext context(view);
    uint64_t cursor = 32;
    const Bytes4 first = ABI::Decoder::decodeValue<Bytes4>(view, cursor, context);
    REQUIRE(cursor == 64);
    const Bytes4 second = ABI::Decoder::decodeValue<Bytes4>(view, cursor, context);
    REQUIRE(cursor == 96);
    const uint256_t tail = ABI::Decoder::decodeValue<uint256_t>(view, cursor, context);
    REQUIRE(cursor == 128);
    REQUIRE(first.asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(second.asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(first.asBytes() != second.asBytes());
    REQUIRE(tail == uint256_t(7));
  }

  SECTION("STATIC-NESTED") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007"
      "0000000000000000000000000000000000000000000000000000000000000009");
    const auto decoded =
      ABI::Decoder::decodeData<std::tuple<Bytes4, uint256_t>, uint256_t>(wire);
    REQUIRE(std::get<0>(std::get<0>(decoded)).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(std::get<0>(decoded)) == uint256_t(7));
    REQUIRE(std::get<1>(decoded) == uint256_t(9));
  }

  SECTION("DYNAMIC-SIBLING") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0102000000000000000000000000000000000000000000000000000000000000");
    const auto decoded = ABI::Decoder::decodeData<Bytes4, Bytes>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(decoded) == Hex::toBytes("0x0102"));
  }

  SECTION("DYNAMIC-TUPLE") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000009"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000");
    const auto decoded =
      ABI::Decoder::decodeData<std::tuple<Bytes4, std::string>, uint256_t>(wire);
    const auto& inner = std::get<0>(decoded);
    REQUIRE(std::get<0>(inner).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(inner) == std::string("A"));
    REQUIRE(std::get<1>(decoded) == uint256_t(9));
  }
}

TEST_CASE("ABI FixedBytes container element cursors advance",
          "[unit][contract][abi-fixedbytes-cursor]") {
  SECTION("VECTOR") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000");
    const auto decoded = std::get<0>(ABI::Decoder::decodeData<std::vector<Bytes4>>(wire));
    REQUIRE(decoded.size() == 2);
    REQUIRE(decoded[0].asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(decoded[1].asBytes() == Hex::toBytes("0xaabbccdd"));
  }

  SECTION("VECTOR-OUTER-SIBLING") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000009"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000");
    const auto decoded = ABI::Decoder::decodeData<std::vector<Bytes4>, uint256_t>(wire);
    const auto& elements = std::get<0>(decoded);
    REQUIRE(elements.size() == 2);
    REQUIRE(elements[0].asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(elements[1].asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(std::get<1>(decoded) == uint256_t(9));
  }

  SECTION("CURRENT-STDARRAY inline body keeps distinct elements") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000002"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000");
    const auto decoded = std::get<0>(ABI::Decoder::decodeData<std::array<Bytes4, 2>>(wire));
    REQUIRE(decoded[0].asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(decoded[1].asBytes() == Hex::toBytes("0xaabbccdd"));
  }

  SECTION("std::array cardinality mismatch still rejects") {
    Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000003"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000");
    REQUIRE_THROWS_AS(
      (ABI::Decoder::decodeData<std::array<Bytes4, 2>>(wire)), std::length_error);
  }

  SECTION("VECTOR-STATIC-TUPLE") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007"
      "aabbccdd00000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000009");
    const auto decoded =
      std::get<0>(ABI::Decoder::decodeData<std::vector<std::tuple<Bytes4, uint256_t>>>(wire));
    REQUIRE(decoded.size() == 2);
    REQUIRE(std::get<0>(decoded[0]).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(decoded[0]) == uint256_t(7));
    REQUIRE(std::get<0>(decoded[1]).asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(std::get<1>(decoded[1]) == uint256_t(9));
  }
}

TEST_CASE("ABI FixedBytes control types keep their own cursor semantics",
          "[unit][contract][abi-fixedbytes-cursor]") {
  SECTION("Hash followed by uint256") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const auto decoded = ABI::Decoder::decodeData<Hash, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() ==
      Hex::toBytes("0x1122334400000000000000000000000000000000000000000000000000000000"));
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }

  SECTION("PrivKey followed by uint256") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const auto decoded = ABI::Decoder::decodeData<PrivKey, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() ==
      Hex::toBytes("0x1122334400000000000000000000000000000000000000000000000000000000"));
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }

  SECTION("raw Bytes32 follows the FixedBytes path") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007");
    const auto decoded = ABI::Decoder::decodeData<Bytes32, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() ==
      Hex::toBytes("0x1122334400000000000000000000000000000000000000000000000000000000"));
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }

  SECTION("single Bytes4 value is unchanged") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000");
    const auto decoded = ABI::Decoder::decodeData<Bytes4>(wire);
    REQUIRE(std::get<0>(decoded).asBytes() == Hex::toBytes("0x11223344"));
  }
}
// Typed composite returndata for the same defect: every FixedBytes element of a
// tuple or vector must keep its own word. All blobs are hand-assembled.
TEST_CASE("ABI FixedBytes composite returndata keeps every element distinct",
          "[unit][contract][abi-fixedbytes-cursor]") {
  SECTION("typed tuple returndata") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000007"
      "aabbccdd00000000000000000000000000000000000000000000000000000000");
    const auto decoded = std::get<0>(
      ABI::Decoder::decodeData<std::tuple<Bytes4, uint256_t, Bytes4>>(wire));
    REQUIRE(std::get<0>(decoded).asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
    REQUIRE(std::get<2>(decoded).asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(std::get<0>(decoded).asBytes() != std::get<2>(decoded).asBytes());
  }

  SECTION("vector returndata keeps three distinct elements") {
    const Bytes wire = Hex::toBytes(
      "0x0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000003"
      "1122334400000000000000000000000000000000000000000000000000000000"
      "aabbccdd00000000000000000000000000000000000000000000000000000000"
      "0102030400000000000000000000000000000000000000000000000000000000");
    const auto decoded =
      std::get<0>(ABI::Decoder::decodeData<std::vector<Bytes4>>(wire));
    REQUIRE(decoded.size() == 3);
    REQUIRE(decoded[0].asBytes() == Hex::toBytes("0x11223344"));
    REQUIRE(decoded[1].asBytes() == Hex::toBytes("0xaabbccdd"));
    REQUIRE(decoded[2].asBytes() == Hex::toBytes("0x01020304"));
  }

  SECTION("single Bytes4 returndata control is unchanged") {
    const Bytes wire = Hex::toBytes(
      "0x1122334400000000000000000000000000000000000000000000000000000000");
    const auto decoded = std::get<0>(ABI::Decoder::decodeData<Bytes4>(wire));
    REQUIRE(decoded.asBytes() == Hex::toBytes("0x11223344"));
  }
}

// Enum domain: an enum argument's ABI wire type is uint8, so a
// canonical word must have zero high 248 bits before any static_cast or
// native member invocation. These words are independently authored literals,
// not encoder output; EnumDomainProbe is declared at file scope so the
// identical oracle also compiles against the unpatched decoder.

TEST_CASE("ABI enum decoder rejects nonzero high 248 bits", "[abi-enum-domain]") {
  const Bytes zero = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  const Bytes one = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001");
  const Bytes two = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002");
  const Bytes word0100 = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000100");
  const Bytes highByte = Hex::toBytes(
    "8000000000000000000000000000000000000000000000000000000000000000");
  const Bytes highAndLow = Hex::toBytes(
    "0100000000000000000000000000000000000000000000000000000000000002");

  SECTION("canonical zero-padded words retain the prior enum values") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(zero)) ==
      EnumDomainProbe::First);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(one)) ==
      EnumDomainProbe::Second);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(two)) ==
      EnumDomainProbe::Third);
  }
  SECTION("nonzero high 248 bits reject before static_cast") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<EnumDomainProbe>(word0100); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<EnumDomainProbe>(highByte); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<EnumDomainProbe>(highAndLow); });
  }
}

TEST_CASE("ABI enum decoder rejects undeclared domain values",
          "[abi-enum-domain][abi-enum-domain-probe]") {
  const Bytes zero = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  const Bytes one = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001");
  const Bytes two = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002");
  const Bytes three = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000003");
  const Bytes word0100 = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000100");

  SECTION("declared values keep their exact prior values") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(zero)) ==
      EnumDomainProbe::First);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(one)) ==
      EnumDomainProbe::Second);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<EnumDomainProbe>(two)) ==
      EnumDomainProbe::Third);
  }
  SECTION("undeclared domain value rejects before static_cast") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<EnumDomainProbe>(three); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<EnumDomainProbe>(word0100); });
  }
}

#ifdef BDK_ABI_ENUM_DOMAIN_V1
// SnailTracer::Material is reached through the Sphere and Triangle tuple
// argument paths. Value 3 is undeclared, so it must reject in the decoder
// before any tuple/member code observes it, while 0/1/2 keep their exact
// pre-patch values. The unpatched tree declares Material private, so this
// block is guarded by the fail-closed decoder feature marker to keep the
// oracle byte-identical for the old and the current code.
TEST_CASE("ABI SnailTracer Material enum domain rejects undeclared value",
          "[abi-enum-domain]") {
  static_assert(ABI::Decoder::EnumDomain<SnailTracer::Material>::registered,
                "Material must be a registered enum domain");
  static_assert(ABI::Decoder::EnumDomain<SnailTracer::Material>::maxValue == 2,
                "Material declares Diffuse, Specular and Refractive");
  const Bytes diffuse = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  const Bytes specular = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001");
  const Bytes refractive = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002");
  const Bytes undeclared = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000003");
  const Bytes word0100 = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000100");

  SECTION("canonical Material words keep their exact prior values") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<SnailTracer::Material>(diffuse)) ==
      SnailTracer::Material::Diffuse);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<SnailTracer::Material>(specular)) ==
      SnailTracer::Material::Specular);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<SnailTracer::Material>(refractive)) ==
      SnailTracer::Material::Refractive);
  }
  SECTION("undeclared Material value rejects before member code") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<SnailTracer::Material>(undeclared); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<SnailTracer::Material>(word0100); });
  }
}

// SnailTracer::Primitive is returned by traceray and selects the geometric
// branch. Values 0 (PSphere) and 1 (PTriangle) must keep their exact prior
// values, while 2 and 0x0100 are undeclared and must reject in the decoder
// before any member code observes them. Guarded by the feature marker for the
// same reason as the Material block above.
TEST_CASE("ABI SnailTracer Primitive enum domain rejects undeclared value",
          "[abi-enum-domain]") {
  static_assert(ABI::Decoder::EnumDomain<SnailTracer::Primitive>::registered,
                "Primitive must be a registered enum domain");
  static_assert(ABI::Decoder::EnumDomain<SnailTracer::Primitive>::maxValue == 1,
                "Primitive declares PSphere and PTriangle");
  const Bytes psphere = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000000");
  const Bytes ptriangle = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001");
  const Bytes undeclared = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002");
  const Bytes word0100 = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000100");

  SECTION("canonical Primitive words keep their exact prior values") {
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<SnailTracer::Primitive>(psphere)) ==
      SnailTracer::PSphere);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<SnailTracer::Primitive>(ptriangle)) ==
      SnailTracer::PTriangle);
  }
  SECTION("undeclared Primitive value rejects before member code") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<SnailTracer::Primitive>(undeclared); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<SnailTracer::Primitive>(word0100); });
  }
}

// SnailTracer::Material is reached through the Sphere and Triangle tuple
// argument paths. These calldata blobs are raw literals: an independent
// 4-byte selector followed by the inline tuple words (no encoder is used),
// decoded from index 4 exactly as the dynamic-call path does after stripping
// the selector. The unpatched tree declares Material private and has no
// domain hook, so this block is guarded by the feature marker to keep the
// oracle byte-identical for the old and the current code; the ungated probe test above
// carries the regression check for the domain rule itself.
TEST_CASE("ABI SnailTracer Sphere tuple rejects undeclared Material",
          "[abi-enum-domain]") {
  using TestVector = std::tuple<int256_t, int256_t, int256_t>;
  using TestSphere = std::tuple<int256_t, TestVector, TestVector, TestVector,
                                SnailTracer::Material>;
  const Bytes canonical = Hex::toBytes(
    "0x0badf00d"
    "0000000000000000000000000000000000000000000000000000000000000001" // radius
    "0000000000000000000000000000000000000000000000000000000000000002" // position.x
    "0000000000000000000000000000000000000000000000000000000000000003" // position.y
    "0000000000000000000000000000000000000000000000000000000000000004" // position.z
    "0000000000000000000000000000000000000000000000000000000000000005" // emission.x
    "0000000000000000000000000000000000000000000000000000000000000006" // emission.y
    "0000000000000000000000000000000000000000000000000000000000000007" // emission.z
    "0000000000000000000000000000000000000000000000000000000000000008" // color.x
    "0000000000000000000000000000000000000000000000000000000000000009" // color.y
    "000000000000000000000000000000000000000000000000000000000000000a" // color.z
    "0000000000000000000000000000000000000000000000000000000000000002"); // Material::Refractive
  Bytes undeclared = canonical;
  undeclared[undeclared.size() - 1] = 0x03;
  Bytes word0100 = canonical;
  word0100[word0100.size() - 2] = 0x01;
  word0100[word0100.size() - 1] = 0x00;
  Bytes highBit = canonical;
  highBit[highBit.size() - 32] = 0x80;

  SECTION("canonical Sphere tuple keeps its exact prior values") {
    const auto decoded =
      std::get<0>(ABI::Decoder::decodeData<TestSphere>(canonical, 4));
    REQUIRE(std::get<0>(decoded) == int256_t(1));
    REQUIRE(std::get<1>(std::get<1>(decoded)) == int256_t(3));
    REQUIRE(std::get<4>(decoded) == SnailTracer::Material::Refractive);
  }
  SECTION("undeclared Material rejects inside the Sphere tuple") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<TestSphere>(undeclared, 4); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<TestSphere>(word0100, 4); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<TestSphere>(highBit, 4); });
  }
}

TEST_CASE("ABI SnailTracer Triangle tuple rejects undeclared Material",
          "[abi-enum-domain]") {
  using TestVector = std::tuple<int256_t, int256_t, int256_t>;
  using TestTriangle = std::tuple<TestVector, TestVector, TestVector,
                                  TestVector, TestVector, TestVector,
                                  SnailTracer::Material>;
  const Bytes canonical = Hex::toBytes(
    "0x0badf00d"
    "0000000000000000000000000000000000000000000000000000000000000001" // a.x
    "0000000000000000000000000000000000000000000000000000000000000002" // a.y
    "0000000000000000000000000000000000000000000000000000000000000003" // a.z
    "0000000000000000000000000000000000000000000000000000000000000004" // b.x
    "0000000000000000000000000000000000000000000000000000000000000005" // b.y
    "0000000000000000000000000000000000000000000000000000000000000006" // b.z
    "0000000000000000000000000000000000000000000000000000000000000007" // c.x
    "0000000000000000000000000000000000000000000000000000000000000008" // c.y
    "0000000000000000000000000000000000000000000000000000000000000009" // c.z
    "000000000000000000000000000000000000000000000000000000000000000a" // normal.x
    "000000000000000000000000000000000000000000000000000000000000000b" // normal.y
    "000000000000000000000000000000000000000000000000000000000000000c" // normal.z
    "000000000000000000000000000000000000000000000000000000000000000d" // emission.x
    "000000000000000000000000000000000000000000000000000000000000000e" // emission.y
    "000000000000000000000000000000000000000000000000000000000000000f" // emission.z
    "0000000000000000000000000000000000000000000000000000000000000010" // color.x
    "0000000000000000000000000000000000000000000000000000000000000011" // color.y
    "0000000000000000000000000000000000000000000000000000000000000012" // color.z
    "0000000000000000000000000000000000000000000000000000000000000001"); // Material::Specular
  Bytes undeclared = canonical;
  undeclared[undeclared.size() - 1] = 0x03;
  Bytes highBit = canonical;
  highBit[highBit.size() - 32] = 0x80;

  SECTION("canonical Triangle tuple keeps its exact prior values") {
    const auto decoded =
      std::get<0>(ABI::Decoder::decodeData<TestTriangle>(canonical, 4));
    REQUIRE(std::get<0>(std::get<0>(decoded)) == int256_t(1));
    REQUIRE(std::get<2>(std::get<5>(decoded)) == int256_t(18));
    REQUIRE(std::get<6>(decoded) == SnailTracer::Material::Specular);
  }
  SECTION("undeclared Material rejects inside the Triangle tuple") {
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<TestTriangle>(undeclared, 4); });
    requireNoncanonical([&] { (void)ABI::Decoder::decodeData<TestTriangle>(highBit, 4); });
  }
}
#endif

// Independent literal-wire oracle for empty dynamic ABI tails. Expected bytes
// are assembled here, not produced by the encoder or validated by a decoder
// round trip; the single historical-decode section intentionally pins the
// unchanged decoder's compatibility with already persisted overlong tails.
TEST_CASE("ABI empty dynamic payloads emit minimal tails and event preimages",
          "[abi-empty-dynamic-padding][abi-empty-dynamic-padding-unit]") {
  const auto word = [](uint64_t value) {
    Bytes out(32);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  const auto rightPad = [](const Bytes& value) {
    Bytes out = value;
    while (out.size() % 32 != 0) out.push_back(0);
    return out;
  };
  const auto concat = [](std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
  };

  SECTION("empty ordinary payloads have no data word") {
    REQUIRE(ABI::Encoder::TypeEncoder<Bytes>::encode(Bytes{}) == word(0));
    REQUIRE(ABI::Encoder::TypeEncoder<std::string>::encode(std::string()) == word(0));
    REQUIRE(ABI::Encoder::TypeEncoder<std::string_view>::encode(std::string_view()) == word(0));
    REQUIRE(ABI::Encoder::encodeData(Bytes{}) == concat({word(0x20), word(0)}));
    REQUIRE(ABI::Encoder::encodeData(std::string()) == concat({word(0x20), word(0)}));
    REQUIRE(ABI::Encoder::encodeData(std::string_view()) == concat({word(0x20), word(0)}));
  }

  SECTION("non-empty payloads keep canonical word padding") {
    const size_t lens[] = {1, 31, 32, 33};
    for (size_t n : lens) {
      const Bytes payload(n, 0x61);
      const Bytes expected = concat({word(n), rightPad(payload)});
      REQUIRE(ABI::Encoder::TypeEncoder<Bytes>::encode(payload) == expected);
      const std::string text(n, 'a');
      REQUIRE(ABI::Encoder::TypeEncoder<std::string>::encode(text) == expected);
      const std::string_view view(text);
      REQUIRE(ABI::Encoder::TypeEncoder<std::string_view>::encode(view) == expected);
    }
  }

  SECTION("a following dynamic offset skips only the empty length word") {
    using Pair = std::tuple<Bytes, std::string>;
    REQUIRE(ABI::Encoder::encodeData(Pair{Bytes{}, std::string("A")}) ==
      concat({word(0x20), word(0x40), word(0x60), word(0), word(1),
        rightPad(Bytes{0x41})}));
  }

  SECTION("empty event members contribute no preimage bytes") {
    REQUIRE(ABI::EventEncoder::TypeEncoder<Bytes>::encode(Bytes{}) == Bytes{});
    REQUIRE(ABI::EventEncoder::TypeEncoder<std::string>::encode(std::string()) == Bytes{});
  }

  SECTION("indexed composite empty member hashes only the remaining word") {
    using Indexed = std::tuple<std::string, uint256_t>;
    const Indexed emptyMember{std::string(), uint256_t(7)};
    REQUIRE(ABI::EventEncoder::TypeEncoder<Indexed>::encode(emptyMember) == word(7));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(emptyMember) == Utils::sha3(word(7)));
    const Indexed oneMember{std::string("A"), uint256_t(7)};
    REQUIRE(ABI::EventEncoder::TypeEncoder<Indexed>::encode(oneMember) ==
      concat({rightPad(Bytes{0x41}), word(7)}));
    // The non-empty composite member must hash the padded member bytes
    // plus the remaining word, never the empty-member preimage.
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(oneMember) ==
      Utils::sha3(concat({rightPad(Bytes{0x41}), word(7)})));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(oneMember) !=
      ABI::EventEncoder::encodeTopicSignature(emptyMember));
  }

  SECTION("top-level indexed empty values hash the frozen empty-content digest") {
    // Frozen Keccak-256 of zero bytes: c5d2460186f7233c927e7db2dcc703c0e5
    // 00b653ca82273b7bfad8045d85a470. The literal digest, not the encoder
    // input, is the oracle.
    const Hash emptyContentTopic(Hex::toBytes(
      "0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
    const std::string emptyString;
    const Bytes emptyBytes;
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(emptyString) == emptyContentTopic);
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(emptyBytes) == emptyContentTopic);
  }

  SECTION("top-level indexed non-empty values hash raw content, not padded words") {
    // Frozen Keccak-256 of the two raw bytes "p1" is 260e065801cb
    // a6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf. An implementation
    // that hashed the padded 32-byte ABI word would produce a different topic.
    const Hash p1Topic(Hex::toBytes(
      "0x260e065801cba6ca065f28640c3d94ef235f67db5431448aae1a51af7214efaf"));
    const std::string text("p1");
    const Bytes bytes{0x70, 0x31};
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(text) == p1Topic);
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(bytes) == p1Topic);
    // Padded-preimage negative control: the 32-byte right-padded word and the
    // length-prefixed word are both wrong preimages for top-level indexed data.
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(bytes) != Utils::sha3(rightPad(bytes)));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(bytes) !=
      Utils::sha3(concat({word(2), rightPad(bytes)})));
  }

  SECTION("nonindexed empty dynamic event data is offset plus one length word") {
    const std::string empty;
    const EventParam<std::string, false> param(empty);
    const std::tuple<EventParam<std::string, false>> params{param};
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == concat({word(0x20), word(0)}));
  }

  SECTION("indexed composite Bytes member hashes only the remaining word") {
    using IndexedBytes = std::tuple<Bytes, uint256_t>;
    const IndexedBytes emptyMember{Bytes{}, uint256_t(7)};
    REQUIRE(ABI::EventEncoder::TypeEncoder<IndexedBytes>::encode(emptyMember) == word(7));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(emptyMember) == Utils::sha3(word(7)));
    const IndexedBytes oneByteMember{Bytes{0x41}, uint256_t(7)};
    REQUIRE(ABI::EventEncoder::TypeEncoder<IndexedBytes>::encode(oneByteMember) ==
      concat({rightPad(Bytes{0x41}), word(7)}));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(oneByteMember) ==
      Utils::sha3(concat({rightPad(Bytes{0x41}), word(7)})));
  }

  SECTION("indexed members do not widen the nonindexed dynamic head") {
    // Only the nonindexed Bytes contributes a head slot,
    // so the tail offset stays 0x20 instead of counting the indexed uint.
    using Mixed = std::tuple<EventParam<uint256_t, true>, EventParam<Bytes, false>>;
    // EventParam stores a const reference, so the referenced values must
    // outlive the wrapper instead of binding to temporaries.
    const uint256_t mixedIndexedValue(9);
    const Bytes mixedEmptyValue;
    const Mixed mixed{EventParam<uint256_t, true>(mixedIndexedValue),
      EventParam<Bytes, false>(mixedEmptyValue)};
    REQUIRE(ABI::EventEncoder::encodeEventData(mixed) == concat({word(0x20), word(0)}));
    const Bytes onlyEmptyValue;
    const std::tuple<EventParam<Bytes, false>> onlyBytes{
      EventParam<Bytes, false>(onlyEmptyValue)};
    REQUIRE(ABI::EventEncoder::encodeEventData(onlyBytes) ==
      concat({word(0x20), word(0)}));
  }

  SECTION("non-empty event payload controls keep their data word") {
    // Control: the rule for empty tails must not drop
    // the length word or padding of a non-empty dynamic payload.
    const std::string oneText("A");
    const std::tuple<EventParam<std::string, false>> one{
      EventParam<std::string, false>(oneText)};
    REQUIRE(ABI::EventEncoder::encodeEventData(one) ==
      concat({word(0x20), word(1), rightPad(Bytes{0x41})}));
    const Bytes oneByteValue{0x41};
    const std::tuple<EventParam<Bytes, false>> oneByte{
      EventParam<Bytes, false>(oneByteValue)};
    REQUIRE(ABI::EventEncoder::encodeEventData(oneByte) ==
      concat({word(0x20), word(1), rightPad(Bytes{0x41})}));
    const uint256_t fixedValue(7);
    const std::tuple<EventParam<uint256_t, false>> fixed{
      EventParam<uint256_t, false>(fixedValue)};
    REQUIRE(ABI::EventEncoder::encodeEventData(fixed) == word(7));
  }

  SECTION("empty-tail decode still rejects offsets past the frame") {
    // Negative control: tolerating legacy trailing padding must not
    // turn into accepting a tail whose declared offset lies outside the frame.
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::string>(word(0x20)),
      std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<Bytes>(word(0x40)),
      std::length_error);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::string>(Bytes{}),
      std::length_error);
  }

  SECTION("historical overlong empty tail still decodes") {
    const Bytes wire = concat({word(0x20), word(0), word(0)});
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::string>(wire)).empty());
  }
}

// Vector tail inside the head: literal-wire oracle for dynamic vector element
// offsets. The frames below are hand-assembled words, not encoder output. Each
// offset is relative to the element frame after the vector length word, so a
// tail that lands inside the arrayLength*32 element head reinterprets a head
// word as a payload length. The unpatched decoder accepts that reinterpretation
// (the malformed sections fail behaviorally against it); the current decoder
// must reject every such tail before decoding or copying any element.
TEST_CASE("ABI vector dynamic element offsets cannot point inside the element head",
          "[abi-vector-tail-in-head]") {
  const auto word = [](uint64_t value) {
    Bytes out(32);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  const auto payloadWord = [](std::initializer_list<uint8_t> payload) {
    Bytes out(32);
    size_t i = 0;
    for (const uint8_t value : payload) out[i++] = value;
    return out;
  };
  const auto concat = [](std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
  };
  using BytesVector = std::vector<Bytes>;

  SECTION("literal head-tail overlap frame is rejected") {
    const Bytes malformed =
      concat({word(0x20), word(2), word(0x20), word(0x40), word(0x20), word(0)});
    // Unpatched: the first offset 32 lands on its own head word and is read as
    // a 32-byte payload length, so this decodes instead of throwing.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("second offset inside the head is rejected before any element") {
    const Bytes malformed =
      concat({word(0x20), word(2), word(0x40), word(0x20), word(0x20), word(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("unaligned tail beyond the head is rejected") {
    const Bytes malformed =
      concat({word(0x20), word(2), word(0x50), word(0x60), word(0), word(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("tail at the end of the element frame is rejected") {
    const Bytes malformed = concat({word(0x20), word(1), word(0x80), word(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("truncated head-tail frame is rejected") {
    Bytes malformed =
      concat({word(0x20), word(2), word(0x20), word(0x40), word(0x20), word(0)});
    malformed.resize(5 * 32);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("full-width tail words are rejected") {
    Bytes malformed =
      concat({word(0x20), word(2), word(0x40), word(0x40), word(0x20), word(0)});
    malformed[2 * 32 + 23] = 1; // Add 2^64 without changing the low 64 bits.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<BytesVector>(malformed)), std::length_error);
  }

  SECTION("literal alias control decodes two zero-filled payloads") {
    const Bytes alias =
      concat({word(0x20), word(2), word(0x40), word(0x40), word(0x20), word(0)});
    const BytesVector decoded = std::get<0>(ABI::Decoder::decodeData<BytesVector>(alias));
    REQUIRE(decoded.size() == 2);
    REQUIRE(decoded[0] == Bytes(32, 0x00));
    REQUIRE(decoded[1] == Bytes(32, 0x00));
    REQUIRE(decoded[0] == decoded[1]);
  }

  SECTION("empty and single-element boundaries keep decoding") {
    const Bytes empty = concat({word(0x20), word(0)});
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<BytesVector>(empty)).empty());

    const Bytes one = concat({word(0x20), word(1), word(0x20), word(0)});
    const BytesVector oneDecoded = std::get<0>(ABI::Decoder::decodeData<BytesVector>(one));
    REQUIRE(oneDecoded == BytesVector{Bytes{}});
  }

  SECTION("distinct permuted tails decode independently") {
    const BytesVector expected{Bytes{0x42, 0x43}, Bytes{0x41}};
    // Encoder control: the canonical head for this value is [0x40, 0x80]
    // relative to the element frame, so 0x40 and 0x80 are the only valid
    // element offsets. The frame below swaps those two head words, which must
    // make each element read from its own offset word instead of word 0.
    const Bytes canonical = concat({word(0x20), word(2), word(0x40), word(0x80),
      word(2), payloadWord({0x42, 0x43}), word(1), payloadWord({0x41})});
    REQUIRE(ABI::Encoder::encodeData(expected) == canonical);
    const Bytes distinct = concat({word(0x20), word(2), word(0x80), word(0x40),
      word(1), payloadWord({0x41}), word(2), payloadWord({0x42, 0x43})});
    const BytesVector decoded = std::get<0>(ABI::Decoder::decodeData<BytesVector>(distinct));
    REQUIRE(decoded == expected);
  }

  SECTION("bounded shared tail remains valid") {
    const Bytes shared = concat({word(0x20), word(2), word(0x40), word(0x40),
      word(1), payloadWord({0x41})});
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<BytesVector>(shared)) ==
      BytesVector{Bytes{0x41}, Bytes{0x41}});
  }

  SECTION("encoder wire and decode round trip are unchanged") {
    const BytesVector input{Bytes{0x41}, Bytes{0x42}};
    const Bytes expected = concat({word(0x20), word(2), word(0x40), word(0x80),
      word(1), payloadWord({0x41}), word(1), payloadWord({0x42})});
    REQUIRE(ABI::Encoder::encodeData(input) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<BytesVector>(expected)) == input);
  }

  SECTION("nested vector of vectors keeps a valid literal counterpart") {
    using Nested = std::vector<BytesVector>;
    const Bytes valid = concat({word(0x20), word(1), word(0x20), word(2),
      word(0x40), word(0x40), word(1), payloadWord({0x41})});
    const Nested decoded = std::get<0>(ABI::Decoder::decodeData<Nested>(valid));
    REQUIRE(decoded == Nested{BytesVector{Bytes{0x41}, Bytes{0x41}}});
  }

  SECTION("nested inner head-tail overlap is rejected") {
    using Nested = std::vector<BytesVector>;
    const Bytes malformed = concat({word(0x20), word(1), word(0x20), word(2),
      word(0x20), word(0x40), word(0x20), word(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Nested>(malformed)), std::length_error);
  }
}

// Edge-case oracle: for three dynamic elements, the element frame begins after
// the count word and its complete head occupies offsets [0, 0x60). These wire
// words are constructed independently of the encoder and the decoder.
TEST_CASE("ABI vector decoding preserves reordered tails and rejects a late head alias",
          "[abi-vector-tail-edge]") {
  const auto W = [](uint64_t value) {
    Bytes bytes(32, 0);
    for (size_t i = 0; i < 8; ++i) bytes[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return bytes;
  };
  const auto D = [](std::initializer_list<uint8_t> values) {
    Bytes bytes(32, 0);
    size_t at = 0;
    for (uint8_t value : values) bytes[at++] = value;
    return bytes;
  };
  const auto frame = [](std::initializer_list<Bytes> words) {
    Bytes bytes;
    for (const Bytes& word : words) bytes.insert(bytes.end(), word.begin(), word.end());
    return bytes;
  };
  using V = std::vector<Bytes>;

  SECTION("third element pointing into its own head rejects even when its forged payload fits") {
    // Offset 0x40 selects the third head word itself (also 0x40), which an
    // unchecked Bytes reader mistakes for a 64-byte length. Two full zero
    // words make that forged body fit in the frame; this is behavioral red.
    const Bytes wire = frame({W(0x20), W(3), W(0x60), W(0x60), W(0x40),
                              W(0), W(0), W(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<V>(wire)), std::length_error);
  }

  SECTION("three heads may alias and permute two later tails") {
    // Element head is 0x60 bytes. At 0x60: one-byte Z tail; at 0xa0:
    // two-byte XY tail. The first head selects XY; the other two share Z.
    const Bytes wire = frame({W(0x20), W(3), W(0xa0), W(0x60), W(0x60),
                              W(1), D({0x5a}), W(2), D({0x58, 0x59})});
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<V>(wire)) ==
            V{Bytes{0x58, 0x59}, Bytes{0x5a}, Bytes{0x5a}});
  }

  SECTION("high bits in the last offset cannot alias a valid low word") {
    Bytes wire = frame({W(0x20), W(3), W(0x60), W(0x60), W(0x60), W(0)});
    wire[4 * 32 + 23] = 1; // 2^64 in the third offset, low bits still 0x60.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<V>(wire)), std::length_error);
  }

  SECTION("count product cannot wrap or allocate from a tiny frame") {
    const Bytes wire = frame({W(0x20), W(UINT64_MAX), W(0x20), W(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<V>(wire)), std::length_error);
  }

  SECTION("nested second inner vector rejects its own head overlap") {
    using Nested = std::vector<V>;
    // Outer heads at offsets 0x00 and 0x20; two inner vectors start at 0x40
    // and 0xa0. The second inner count is 2; its first element offset 0x20
    // lies in the 0x40-byte inner head, while the following words make the
    // forged Bytes body fit. The first inner vector is valid and empty.
    const Bytes wire = frame({W(0x20), W(2), W(0x40), W(0xa0),
                              W(0), W(0), W(0), W(2), W(0x20), W(0x40),
                              W(0x20), W(0)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Nested>(wire)), std::length_error);
  }
}

TEST_CASE("Legacy std::array empty dynamic padding follows the historical wire",
          "[unit][contract][abi-legacy-array-padding]") {
  const auto word = [](uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i)
      out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  const auto dataWord = [](std::initializer_list<uint8_t> values) {
    Bytes out(32, 0);
    size_t at = 0;
    for (uint8_t value : values) out[at++] = value;
    return out;
  };
  const auto frame = [](std::initializer_list<Bytes> words) {
    Bytes out;
    for (const Bytes& item : words)
      out.insert(out.end(), item.begin(), item.end());
    return out;
  };

  using Strings = std::array<std::string, 2>;
  const Strings lastEmpty{"A", ""};
  const Bytes historicalLast = frame({word(2), word(0x40), word(0x80),
                                      word(1), dataWord({0x41}), word(0), word(0)});
  const Bytes minimalLast = frame({word(2), word(0x40), word(0x80),
                                   word(1), dataWord({0x41}), word(0)});
  const Bytes historicalFirst = frame({word(2), word(0x40), word(0x80),
                                       word(0), word(0), word(1), dataWord({0x42})});

  SECTION("legacy final empty string emits its historical data word") {
    REQUIRE(ABI::Encoder::encodeData(lastEmpty) == historicalLast);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Strings>(historicalLast)) == lastEmpty);
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Strings>() == "string[]");
  }

  SECTION("legacy first empty string advances the second element offset") {
    const Strings firstEmpty{"", "B"};
    REQUIRE(ABI::Encoder::encodeData(firstEmpty) == historicalFirst);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Strings>(historicalFirst)) == firstEmpty);
  }

  SECTION("legacy empty Bytes uses the same padded element shape") {
    const std::array<Bytes, 2> value{Bytes{}, Bytes{0x42}};
    REQUIRE(ABI::Encoder::encodeData(value) == historicalFirst);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::remove_cvref_t<decltype(value)>>(historicalFirst)) == value);
  }

  SECTION("historical padded array followed by scalar seven keeps its cursor") {
    Bytes wire = historicalLast;
    const Bytes seven = word(7);
    wire.insert(wire.end(), seven.begin(), seven.end());
    const auto decoded = ABI::Decoder::decodeData<Strings, uint256_t>(wire);
    REQUIRE(std::get<0>(decoded) == lastEmpty);
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }

  SECTION("ambiguous minimal array followed by scalar cannot silently become seven") {
    Bytes wire = minimalLast;
    const Bytes seven = word(7);
    wire.insert(wire.end(), seven.begin(), seven.end());
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Strings, uint256_t>(wire)), std::length_error);
  }

  SECTION("ordinary empty string and Bytes keep their minimal dynamic wire") {
    const Bytes ordinary = frame({word(0x20), word(0)});
    REQUIRE(ABI::Encoder::encodeData(std::string{}) == ordinary);
    REQUIRE(ABI::Encoder::encodeData(Bytes{}) == ordinary);
    REQUIRE(ABI::Encoder::TypeEncoder<std::string>::encode("") == word(0));
    REQUIRE(ABI::Encoder::TypeEncoder<Bytes>::encode(Bytes{}) == word(0));
  }

  SECTION("nested legacy arrays retain padding inside both extents") {
    const std::array<Strings, 1> nested{lastEmpty};
    const Bytes expected = frame({word(1), historicalLast});
    REQUIRE(ABI::Encoder::encodeData(nested) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::remove_cvref_t<decltype(nested)>>(expected)) == nested);
  }

  SECTION("legacy array of tuples keeps an empty member padded") {
    using Tuple = std::tuple<std::string, uint256_t>;
    const std::array<Tuple, 1> value{Tuple{"", uint256_t(7)}};
    const Bytes expected = frame({word(0x20), word(1), word(0x20),
                                  word(0x40), word(7), word(0), word(0)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::remove_cvref_t<decltype(value)>>(expected)) == value);
  }

  SECTION("legacy array of pairs keeps its reference tuple offset and padding") {
    using Pair = std::pair<std::string, uint256_t>;
    const std::array<Pair, 1> empty{Pair{"", uint256_t(7)}};
    const Bytes emptyExpected = frame({word(1), word(0x40), word(7), word(0), word(0)});
    REQUIRE(ABI::Encoder::encodeData(empty) == emptyExpected);

    const std::array<Pair, 1> nonempty{Pair{"A", uint256_t(7)}};
    const Bytes nonemptyExpected = frame({word(1), word(0x40), word(7),
                                          word(1), dataWord({0x41})});
    REQUIRE(ABI::Encoder::encodeData(nonempty) == nonemptyExpected);
  }

  SECTION("legacy array of dynamic vectors carries padding through each element") {
    const std::array<std::vector<std::string>, 1> nested{{std::vector<std::string>{"", "B"}}};
    const Bytes expected = frame({word(1), word(0x20), word(2), word(0x40), word(0x80),
                                  word(0), word(0), word(1), dataWord({0x42})});
    REQUIRE(ABI::Encoder::encodeData(nested) == expected);
  }

  SECTION("zero extent and one empty element have distinct legacy words") {
    REQUIRE(ABI::Encoder::encodeData(std::array<std::string, 0>{}) == word(0));
    const std::array<std::string, 1> one{std::string{}};
    const Bytes expected = frame({word(1), word(0x20), word(0), word(0)});
    REQUIRE(ABI::Encoder::encodeData(one) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::remove_cvref_t<decltype(one)>>(expected)) == one);
  }

  SECTION("legacy indexed array preimage and event data keep the empty word") {
    const std::array<std::string, 1> one{std::string{}};
    REQUIRE(ABI::EventEncoder::TypeEncoder<std::remove_cvref_t<decltype(one)>>::encode(one) == word(0));
    const std::tuple<EventParam<std::remove_cvref_t<decltype(one)>, false>> params{
      EventParam<std::remove_cvref_t<decltype(one)>, false>(one)};
    REQUIRE(ABI::EventEncoder::encodeEventData(params) ==
            frame({word(1), word(0x20), word(0), word(0)}));
    const std::string ordinaryEmpty;
    const std::tuple<EventParam<std::string, false>> ordinary{
      EventParam<std::string, false>(ordinaryEmpty)};
    REQUIRE(ABI::EventEncoder::encodeEventData(ordinary) ==
            frame({word(0x20), word(0)}));
  }
}

TEST_CASE("Literal legacy array nested and cursor cases",
          "[unit][contract][abi-legacy-array-padding-edge]") {
  const auto word = [](uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  const auto data = [](uint8_t value) {
    Bytes out(32, 0);
    out[0] = value;
    return out;
  };
  const auto frame = [](std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
  };

  SECTION("Bytes last empty emits historical padding and decodes") {
    const std::array<Bytes, 2> value{Bytes{0x42}, Bytes{}};
    const Bytes expected = frame({word(2), word(0x40), word(0x80),
                                  word(1), data(0x42), word(0), word(0)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::array<Bytes, 2>>(expected)) == value);
  }

  SECTION("legacy array inside tuple keeps padded tail before scalar sibling") {
    using Inner = std::tuple<std::array<std::string, 1>, uint256_t>;
    const Inner value{std::array<std::string, 1>{std::string{}}, uint256_t(7)};
    // The historical std::array trait leaves the tuple inline. Its count,
    // element offset, empty length and padded data word precede scalar seven.
    const Bytes expected = frame({word(1), word(0x20), word(0), word(0), word(7)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Inner>(expected)) == value);
    const Bytes minimal = frame({word(1), word(0x20), word(0), word(7)});
    REQUIRE(ABI::Encoder::encodeData(value) != minimal);
  }

  SECTION("nonzero candidate padding cannot consume one scalar and expose another") {
    using Strings = std::array<std::string, 2>;
    // Six-word minimal array: count, two offsets, A length/data, empty
    // length. Two trailing scalar words make the byte count look sufficient
    // for a historical empty data word followed by a sibling scalar.
    // The first trailing seven is not zero padding and must be rejected.
    const Bytes malformed = frame({word(2), word(0x40), word(0x80),
                                   word(1), data(0x41), word(0), word(7), word(7)});
    REQUIRE_THROWS((ABI::Decoder::decodeData<Strings, uint256_t>(malformed)));
  }

  SECTION("array of pairs preserves second pair position after empty padding") {
    using Pair = std::pair<uint256_t, std::string>;
    const std::array<Pair, 2> value{Pair{uint256_t(7), std::string{}},
                                    Pair{uint256_t(8), std::string{"B"}}};
    // Legacy pair bodies are inline inside the array. Each pair has two
    // local head words; the first empty tail includes its historical zero
    // data word before the second pair begins.
    const Bytes expected = frame({word(2), word(7), word(0x40), word(0), word(0),
                                  word(8), word(0x40), word(1), data(0x42)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
  }

  SECTION("ordinary dynamic vector remains minimal outside legacy array") {
    const std::vector<std::string> ordinary{std::string{}};
    const Bytes expected = frame({word(0x20), word(1), word(0x20), word(0)});
    REQUIRE(ABI::Encoder::encodeData(ordinary) == expected);
  }
}

TEST_CASE("Explicit fixed ABI arrays have distinct literal wire and preserve legacy arrays",
          "[unit][contract][abi-fixedarray]") {
  const auto word = [](uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return out;
  };
  const auto data = [](uint8_t value) {
    Bytes out(32, 0);
    out[0] = value;
    return out;
  };
  const auto frame = [](std::initializer_list<Bytes> words) {
    Bytes out;
    for (const Bytes& item : words) out.insert(out.end(), item.begin(), item.end());
    return out;
  };

  SECTION("historical std::array T[] retains its selector and padded empty tail") {
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<std::array<uint256_t, 2>>() == "uint256[]");
    REQUIRE(ABI::Encoder::encodeData(std::array<uint256_t, 2>{uint256_t(1), uint256_t(2)}) ==
            frame({word(2), word(1), word(2)}));
    const std::array<std::string, 2> legacy{"A", ""};
    REQUIRE(ABI::Encoder::encodeData(legacy) ==
            frame({word(2), word(0x40), word(0x80), word(1), data(0x41), word(0), word(0)}));
  }

  SECTION("available array representation must emit explicit T[2] words and name") {
#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
    using AvailableArray = ABI::FixedArray<uint256_t, 2>;
#else
    // The integrated base exposes only the historical std::array mapping.
    // Its actual count-prefixed T[] wire is the regression check.
    using AvailableArray = std::array<uint256_t, 2>;
#endif
    const AvailableArray value{uint256_t(1), uint256_t(2)};
    REQUIRE(ABI::Encoder::encodeData(value) == frame({word(1), word(2)}));
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<AvailableArray>() == "uint256[2]");
  }

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  SECTION("static T[2] omits the legacy count and has a distinct selector") {
    using Fixed = ABI::FixedArray<uint256_t, 2>;
    const Fixed value{uint256_t(1), uint256_t(2)};
    const Bytes expected = frame({word(1), word(2)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Fixed>() == "uint256[2]");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Fixed>(expected)) == value);
  }

  SECTION("nested static T[2][2] occupies four inline words") {
    using Inner = ABI::FixedArray<uint256_t, 2>;
    using Outer = ABI::FixedArray<Inner, 2>;
    const Outer value{Inner{uint256_t(1), uint256_t(2)},
                      Inner{uint256_t(3), uint256_t(4)}};
    const Bytes expected = frame({word(1), word(2), word(3), word(4)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Outer>(expected)) == value);
  }

  SECTION("dynamic string[2] uses local offsets and a minimal final empty tail") {
    using Fixed = ABI::FixedArray<std::string, 2>;
    const Fixed value{"A", ""};
    const Bytes expected = frame({word(0x20), word(0x40), word(0x80),
                                  word(1), data(0x41), word(0)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Fixed>() == "string[2]");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Fixed>(expected)) == value);
  }
#endif
}

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
TEST_CASE("ABI explicit fixed array T[N] wire and legacy std::array T[]", "[abi-fixed-array-type]") {
  using ABI::FixedArray;

  SECTION("type names and selectors are explicit and additive") {
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<FixedArray<uint256_t, 2>>() == "uint256[2]");
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<FixedArray<std::string, 2>>() == "string[2]");
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<FixedArray<FixedArray<uint256_t, 2>, 2>>() ==
            "uint256[2][2]");
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<FixedArray<std::tuple<uint256_t, uint256_t>, 2>>() ==
            "(uint256,uint256)[2]");
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<std::array<uint256_t, 2>>() == "uint256[]");
    REQUIRE(ABI::FunctorEncoder::encode<FixedArray<uint256_t, 2>>("fixedCase").value !=
            ABI::FunctorEncoder::encode<std::array<uint256_t, 2>>("fixedCase").value);
    REQUIRE(ABI::FunctorEncoder::encode<std::array<uint256_t, 2>>("fixedCase").value ==
            ABI::FunctorEncoder::encode<std::vector<uint256_t>>("fixedCase").value);
    REQUIRE(ABI::isDynamic<FixedArray<uint256_t, 2>>() == false);
    REQUIRE(ABI::isDynamic<FixedArray<std::string, 2>>() == true);
    REQUIRE(ABI::isDynamic<FixedArray<uint256_t, 0>>() == false);
  }

  SECTION("static fixed array is inline without a length word") {
    const FixedArray<uint256_t, 2> value{1, 2};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(expected.size() == 2 * 32);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<uint256_t, 2>>(expected)) == value);

    // The historical std::array mapping is byte-identical to the dynamic T[]
    // wire: a length word followed by the inline elements.
    const std::array<uint256_t, 2> legacy{1, 2};
    const Bytes legacyExpected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002");
    REQUIRE(ABI::Encoder::encodeData(legacy) == legacyExpected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::array<uint256_t, 2>>(legacyExpected)) == legacy);
  }

  SECTION("dynamic elements use N relative offsets without a length word") {
    const FixedArray<std::string, 2> value{"A", "BC"};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000080"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "4243000000000000000000000000000000000000000000000000000000000000");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(expected.size() == 7 * 32);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::string, 2>>(expected)) == value);

    const std::array<std::string, 2> legacy{"A", "BC"};
    Bytes legacyExpected = expected;
    legacyExpected[31] = 0x02; // The legacy top-level count word replaces the pointer.
    REQUIRE(ABI::Encoder::encodeData(legacy) == legacyExpected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::array<std::string, 2>>(legacyExpected)) == legacy);
  }

  SECTION("nested static fixed arrays are fully inline") {
    const FixedArray<uint256_t, 2> first{1, 2};
    const FixedArray<uint256_t, 2> second{3, 4};
    const FixedArray<FixedArray<uint256_t, 2>, 2> value{first, second};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000003"
      "0000000000000000000000000000000000000000000000000000000000000004");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(expected.size() == 4 * 32);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<FixedArray<uint256_t, 2>, 2>>(expected)) == value);
  }

  SECTION("static fixed array followed by a dynamic sibling") {
    const FixedArray<uint256_t, 2> value{1, 2};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000060"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "5a00000000000000000000000000000000000000000000000000000000000000");
    REQUIRE(ABI::Encoder::encodeData(value, std::string("Z")) == expected);
    const auto decoded = ABI::Decoder::decodeData<FixedArray<uint256_t, 2>, std::string>(expected);
    REQUIRE(std::get<0>(decoded) == value);
    REQUIRE(std::get<1>(decoded) == "Z");
  }

  SECTION("nested static fixed array followed by a dynamic sibling") {
    const FixedArray<uint256_t, 2> first{1, 2};
    const FixedArray<uint256_t, 2> second{3, 4};
    const FixedArray<FixedArray<uint256_t, 2>, 2> value{first, second};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000003"
      "0000000000000000000000000000000000000000000000000000000000000004"
      "00000000000000000000000000000000000000000000000000000000000000a0"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "5a00000000000000000000000000000000000000000000000000000000000000");
    REQUIRE(ABI::Encoder::encodeData(value, std::string("Z")) == expected);
    const auto decoded = ABI::Decoder::decodeData<FixedArray<FixedArray<uint256_t, 2>, 2>, std::string>(expected);
    REQUIRE(std::get<0>(decoded) == value);
    REQUIRE(std::get<1>(decoded) == "Z");
  }

  SECTION("tuple elements are inline when the tuple is static") {
    const std::tuple<uint256_t, uint256_t> first{uint256_t(1), uint256_t(2)};
    const std::tuple<uint256_t, uint256_t> second{uint256_t(3), uint256_t(4)};
    const FixedArray<std::tuple<uint256_t, uint256_t>, 2> value{first, second};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000003"
      "0000000000000000000000000000000000000000000000000000000000000004");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::tuple<uint256_t, uint256_t>, 2>>(expected)) ==
            value);
  }

  SECTION("tuple containing a static fixed array keeps the inline head") {
    const auto value = std::make_tuple(FixedArray<uint256_t, 2>(1, 2), uint256_t(7));
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000007");
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::tuple<FixedArray<uint256_t, 2>, uint256_t>>(expected)) ==
            value);
  }

  SECTION("dynamic fixed array rejects malformed offsets and truncation") {
    const Bytes valid = ABI::Encoder::encodeData(FixedArray<std::string, 2>{"A", "BC"});
    REQUIRE(valid.size() == 7 * 32);
    {
      Bytes malformed = valid;
      malformed[31] = 0x1f; // Unaligned top-level body pointer.
      REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    }
    {
      Bytes malformed = valid;
      malformed[32 + 31] = 0x20; // First element offset overlaps the offset head.
      REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    }
    {
      Bytes malformed = valid;
      malformed[32 + 31] = 0x41; // Unaligned first element offset.
      REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    }
    {
      Bytes malformed = valid;
      malformed.resize(5 * 32 + 1); // Truncated dynamic tail.
      REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    }
  }

  SECTION("event signature uses the fixed-array spelling") {
    const Hash fixedSignature = ABI::EventEncoder::encodeSignature<FixedArray<uint256_t, 2>>("Fixed");
    const Hash legacySignature = ABI::EventEncoder::encodeSignature<std::array<uint256_t, 2>>("Fixed");
    const Hash literalSignature = Utils::sha3(Utils::create_view_span(std::string("Fixed(uint256[2])")));
    REQUIRE(fixedSignature.asBytes() == literalSignature.asBytes());
    REQUIRE(fixedSignature.asBytes() != legacySignature.asBytes());
  }

  SECTION("indexed dynamic fixed array hashes the in-place preimage") {
    const FixedArray<std::string, 2> value{"A", "BC"};
    // Solidity indexed encoding concatenates each element's in-place encoding.
    // There are no relative offsets and no array-length word.
    const Bytes inPlace = Hex::toBytes(
      "4100000000000000000000000000000000000000000000000000000000000000"
      "4243000000000000000000000000000000000000000000000000000000000000");
    REQUIRE(inPlace.size() == 2 * 32);
    const Hash topic = ABI::EventEncoder::encodeTopicSignature(value);
    REQUIRE(topic.asBytes() == Utils::sha3(Utils::create_view_span(inPlace)).asBytes());
    // The general ABI encoder instead emits the outer offset, two head offsets
    // and two tails.
    const Bytes general = ABI::Encoder::encodeData(value);
    REQUIRE(general.size() == 7 * 32);
    REQUIRE(general != inPlace);
    REQUIRE(topic.asBytes() != Utils::sha3(Utils::create_view_span(general)).asBytes());
  }

  SECTION("indexed static fixed array hashes its inline words") {
    const FixedArray<uint256_t, 2> value{1, 2};
    const Bytes inPlace = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002");
    const Hash topic = ABI::EventEncoder::encodeTopicSignature(value);
    REQUIRE(topic.asBytes() == Utils::sha3(Utils::create_view_span(inPlace)).asBytes());
  }

  SECTION("nonindexed dynamic fixed array keeps offsets relative to its head") {
    const FixedArray<std::string, 2> value{"A", "BC"};
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000020"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000080"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "4243000000000000000000000000000000000000000000000000000000000000");
    const auto params = std::make_tuple(EventParam<FixedArray<std::string, 2>, false>(value));
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == expected);
    REQUIRE(ABI::EventEncoder::encodeEventData(params) == ABI::Encoder::encodeData(value));
  }

  SECTION("packed-call functor and body encode fixed arrays") {
    const FixedArray<uint256_t, 2> staticValue{1, 2};
    const FixedArray<std::string, 2> dynamicValue{"A", "BC"};
    const auto functor =
      ABI::FunctorEncoder::encode<FixedArray<uint256_t, 2>, FixedArray<std::string, 2>>("packedCase");
    const Hash signature =
      Utils::sha3(Utils::create_view_span(std::string("packedCase(uint256[2],string[2])")));
    REQUIRE(functor.value == UintConv::bytesToUint32(signature.view(0, 4)));
    // Mirrors concepts::PackedMessage -> messageInputEncoded: functor followed
    // by ABI::Encoder::encodeData for the decoded argument list.
    const Bytes body = ABI::Encoder::encodeData(staticValue, dynamicValue);
    const Bytes expected = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000060"
      "0000000000000000000000000000000000000000000000000000000000000040"
      "0000000000000000000000000000000000000000000000000000000000000080"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "4243000000000000000000000000000000000000000000000000000000000000");
    REQUIRE(body == expected);
    const auto decoded =
      ABI::Decoder::decodeData<FixedArray<uint256_t, 2>, FixedArray<std::string, 2>>(body);
    REQUIRE(std::get<0>(decoded) == staticValue);
    REQUIRE(std::get<1>(decoded) == dynamicValue);
  }

  SECTION("return frame decodes fixed arrays and rejects malformed frames") {
    const FixedArray<uint256_t, 2> expectedStatic{1, 2};
    const FixedArray<std::string, 2> expectedDynamic{"A", "BC"};
    // The EVM return path calls ABI::Decoder::decodeData on returndata; a fixed
    // array nested in a return tuple must keep the same pointer base.
    const Bytes valid = Hex::toBytes(
      "0000000000000000000000000000000000000000000000000000000000000001"
      "0000000000000000000000000000000000000000000000000000000000000002"
      "0000000000000000000000000000000000000000000000000000000000000060"
      "0000000000000000000000000000000000000000000000000000000000000001"
      "4100000000000000000000000000000000000000000000000000000000000000");
    const auto decoded = ABI::Decoder::decodeData<FixedArray<uint256_t, 2>, std::string>(valid);
    REQUIRE(std::get<0>(decoded) == expectedStatic);
    REQUIRE(std::get<1>(decoded) == "A");
    {
      Bytes malformed = valid;
      malformed[2 * 32 + 31] = 0x41; // Unaligned pointer to the return string tail.
      REQUIRE_THROWS_AS(
        (ABI::Decoder::decodeData<FixedArray<uint256_t, 2>, std::string>(malformed)),
        std::length_error);
    }
    const Bytes nested = ABI::Encoder::encodeData(expectedDynamic);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::string, 2>>(nested)) ==
            expectedDynamic);
    {
      Bytes malformed = nested;
      malformed.resize(5 * 32 + 1); // Truncated dynamic fixed-array return tail.
      REQUIRE_THROWS_AS(
        (ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    }
  }
}
#else
TEST_CASE("ABI explicit fixed array T[N] wire and legacy std::array T[]", "[abi-fixed-array-type]") {
  FAIL("ABI::FixedArray T[N] support is absent in this baseline");
}
#endif

TEST_CASE("ABI explicit fixed array T[N] JSON mapping", "[abi-fixed-array-type]") {
  SECTION("array and tuple detection recognises fixed-size suffixes") {
    REQUIRE(JsonAbi::isArray("uint256[2]") == true);
    REQUIRE(JsonAbi::isArray("uint256[]") == true);
    REQUIRE(JsonAbi::isArray("uint256[x]") == false);
    REQUIRE(JsonAbi::isArray("uint256") == false);
    REQUIRE(JsonAbi::isTuple("(uint256,address)[2]") == true);
    REQUIRE(JsonAbi::isTuple("(uint256,address)[]") == true);
    REQUIRE(JsonAbi::isTuple("(uint256,address)[][2]") == true);
    REQUIRE(JsonAbi::isTuple("(uint256,address)") == true);
    REQUIRE(JsonAbi::isTuple("uint256[2]") == false);
  }

  SECTION("tuple array suffix counting includes explicit extents") {
    REQUIRE(JsonAbi::countTupleArrays("(uint256,address)[]") == 1);
    REQUIRE(JsonAbi::countTupleArrays("(uint256,address)[][2]") == 2);
    REQUIRE(JsonAbi::countTupleArrays("(uint256,address)[2][]") == 2);
    REQUIRE(JsonAbi::countTupleArrays("(uint256,address)") == 0);
  }

  SECTION("method output maps tuple[N] to tuple[N] with components") {
    const auto fixed = JsonAbi::parseMethodOutput({"(bytes,string)[2]"});
    REQUIRE(fixed.size() == 1);
    REQUIRE(fixed[0]["type"] == "tuple[2]");
    REQUIRE(fixed[0]["internalType"] == "(bytes,string)[2]");
    REQUIRE(fixed[0]["components"].size() == 2);
    REQUIRE(fixed[0]["components"][0]["type"] == "bytes");
    REQUIRE(fixed[0]["components"][1]["type"] == "string");

    const auto nested = JsonAbi::parseMethodOutput({"(uint256,address)[][2]"});
    REQUIRE(nested[0]["type"] == "tuple[][2]");
    REQUIRE(nested[0]["components"].size() == 2);
    REQUIRE(nested[0]["components"][0]["type"] == "uint256");
    REQUIRE(nested[0]["components"][1]["type"] == "address");

    const auto inner = JsonAbi::parseMethodOutput({"(uint256,(bool,address)[2])"});
    REQUIRE(inner[0]["type"] == "tuple");
    REQUIRE(inner[0]["components"].size() == 2);
    REQUIRE(inner[0]["components"][1]["type"] == "tuple[2]");
    REQUIRE(inner[0]["components"][1]["components"].size() == 2);
    REQUIRE(inner[0]["components"][1]["components"][0]["type"] == "bool");
  }

  SECTION("method input and event args map tuple[N]") {
    const auto inputs = JsonAbi::parseMethodInput({{"(uint256,address)[2]", "pairs"}});
    REQUIRE(inputs[0]["name"] == "pairs");
    REQUIRE(inputs[0]["type"] == "tuple[2]");
    REQUIRE(inputs[0]["components"].size() == 2);

    const auto args = JsonAbi::parseEventArgs({{"(uint256,bool)[2]", "flags", true}});
    REQUIRE(args[0]["name"] == "flags");
    REQUIRE(args[0]["indexed"] == true);
    REQUIRE(args[0]["type"] == "tuple[2]");
    REQUIRE(args[0]["components"].size() == 2);
    REQUIRE(args[0]["components"][1]["type"] == "bool");
  }

  SECTION("plain fixed-size and dynamic arrays are unchanged") {
    const auto fixed = JsonAbi::parseMethodOutput({"uint256[2]"});
    REQUIRE(fixed[0]["type"] == "uint256[2]");
    REQUIRE(fixed[0]["internalType"] == "uint256[2]");
    REQUIRE(fixed[0].count("components") == 0);

    const auto dynamic = JsonAbi::parseMethodOutput({"uint256[]"});
    REQUIRE(dynamic[0]["type"] == "uint256[]");
    REQUIRE(dynamic[0]["internalType"] == "uint256[]");
    REQUIRE(dynamic[0].count("components") == 0);
  }
}

TEST_CASE("Independent fixed-array nested frames and boundary cases", "[abi-fixed-array-type-edge]") {
  // Hand-derived ABI words: these helpers never invoke an ABI encoder to
  // construct the expected frame or a malformed decoder input.
  const auto word = [](uint8_t value) {
    Bytes out(32, 0);
    out[31] = value;
    return out;
  };
  const auto concat = [](std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
  };
  const Bytes a = Hex::toBytes("4100000000000000000000000000000000000000000000000000000000000000");
  const Bytes bc = Hex::toBytes("4243000000000000000000000000000000000000000000000000000000000000");

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  using ABI::FixedArray;

  SECTION("dynamic tuple element offsets have three distinct frame bases") {
    using Pair = std::tuple<uint256_t, std::string>;
    const FixedArray<Pair, 2> value{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "BC"}};
    // Root -> array at 0x20. Array -> tuples at 0x40/0xc0.
    // Each tuple -> its string length at 0x40 within that tuple.
    const Bytes expected = concat({word(0x20), word(0x40), word(0xc0),
      word(7), word(0x40), word(1), a, word(8), word(0x40), word(2), bc});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<Pair, 2>>(expected)) == value);
  }

  SECTION("vector elements retain the full static fixed-array width") {
    const std::vector<FixedArray<uint256_t, 2>> value{
      FixedArray<uint256_t, 2>{1, 2}, FixedArray<uint256_t, 2>{3, 4}};
    const Bytes expected = concat({word(0x20), word(2), word(1), word(2), word(3), word(4)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::vector<FixedArray<uint256_t, 2>>>(expected)) == value);
    Bytes truncated = expected;
    truncated.resize(5 * 32);
    REQUIRE_THROWS_AS(
      (ABI::Decoder::decodeData<std::vector<FixedArray<uint256_t, 2>>>(truncated)), std::length_error);
  }

  SECTION("fixed array vector tails use the fixed body rather than the root base") {
    const FixedArray<std::vector<uint256_t>, 2> value{
      std::vector<uint256_t>{1, 2}, std::vector<uint256_t>{3}};
    const Bytes expected = concat({word(0x20), word(0x40), word(0xa0),
      word(2), word(1), word(2), word(1), word(3)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::vector<uint256_t>, 2>>(expected)) == value);
  }

  SECTION("nested fixed arrays preserve minimal empty-string tails") {
    using Strings = FixedArray<std::string, 2>;
    const FixedArray<Strings, 2> value{Strings{"", "A"}, Strings{"BC", ""}};
    // Each inner body has two heads and three tail words, hence 0xa0 bytes.
    const Bytes expected = concat({word(0x20), word(0x40), word(0xe0),
      word(0x40), word(0x60), word(0), word(1), a,
      word(0x40), word(0x80), word(2), bc, word(0)});
    REQUIRE(ABI::Encoder::encodeData(value) == expected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<Strings, 2>>(expected)) == value);
  }

  SECTION("full-width and past-frame offsets are rejected without allocating tails") {
    const Bytes valid = concat({word(0x20), word(0x40), word(0x80), word(1), a, word(2), bc});
    Bytes malformed = valid;
    malformed[0] = 1; // A structural value above the 64-bit host range.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    malformed = valid;
    malformed[32] = 1; // The first element offset also needs full-word checks.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    malformed = valid;
    malformed[2 * 32 + 31] = 0xc0; // Exactly at the end of the fixed body: no length word remains.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
    malformed = valid;
    malformed[2 * 32 + 31] = 0xe0; // Aligned but beyond the body.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<FixedArray<std::string, 2>>(malformed)), std::length_error);
  }

  SECTION("nonsequential and aliased valid tails remain bounded and use their own heads") {
    // The decoder deliberately supports nonsequential tails; decode offsets,
    // rather than consuming tails in the order in which they are stored.
    const Bytes reversed = concat({word(0x20), word(0x80), word(0x40), word(1), a, word(2), bc});
    const FixedArray<std::string, 2> reversedValue{"BC", "A"};
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::string, 2>>(reversed)) == reversedValue);
    const Bytes aliased = concat({word(0x20), word(0x40), word(0x40), word(1), a});
    const FixedArray<std::string, 2> aliasedValue{"A", "A"};
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<FixedArray<std::string, 2>>(aliased)) == aliasedValue);
  }

  SECTION("indexed nested fixed tuples omit empty-member words and all offset heads") {
    using Pair = std::tuple<std::string, uint256_t>;
    const FixedArray<Pair, 2> value{Pair{"", uint256_t(7)}, Pair{"A", uint256_t(8)}};
    const Bytes inPlace = concat({word(7), a, word(8)});
    REQUIRE(ABI::EventEncoder::TypeEncoder<FixedArray<Pair, 2>>::encode(value) == inPlace);
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(value) == Utils::sha3(inPlace));
    REQUIRE(ABI::EventEncoder::encodeTopicSignature(value) !=
      Utils::sha3(concat({word(0), word(7), a, word(8)})));
  }
#else
  FAIL("This test requires the additive ABI::FixedArray capability");
#endif
}

TEST_CASE("Independent legacy final empty string padding case", "[abi-fixed-array-type-edge]") {
  // The legacy layout keeps the historical empty data word on the default std::array path.
  const std::array<std::string, 2> value{"A", ""};
  const Bytes historical = Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"
    "0000000000000000000000000000000000000000000000000000000000000040"
    "0000000000000000000000000000000000000000000000000000000000000080"
    "0000000000000000000000000000000000000000000000000000000000000001"
    "4100000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000");
  REQUIRE(ABI::Encoder::encodeData(value) == historical);
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::array<std::string, 2>>(historical)) == value);
  Bytes paddedAndSibling = historical;
  paddedAndSibling.insert(paddedAndSibling.end(), 31, uint8_t{0});
  paddedAndSibling.push_back(7);
  const auto decoded = ABI::Decoder::decodeData<std::array<std::string, 2>, uint256_t>(paddedAndSibling);
  REQUIRE(std::get<0>(decoded) == value);
  REQUIRE(std::get<1>(decoded) == uint256_t(7));
  Bytes minimalAndTwoSiblings(historical.begin(), historical.end() - 32);
  minimalAndTwoSiblings.insert(minimalAndTwoSiblings.end(), 31, uint8_t{0});
  minimalAndTwoSiblings.push_back(7);
  minimalAndTwoSiblings.insert(minimalAndTwoSiblings.end(), 31, uint8_t{0});
  minimalAndTwoSiblings.push_back(7);
  REQUIRE_THROWS((ABI::Decoder::decodeData<std::array<std::string, 2>, uint256_t>(minimalAndTwoSiblings)));
}

TEST_CASE("Independent fixed-array mixed JSON dimension case", "[abi-fixed-array-type-edge]") {
  const auto output = JsonAbi::parseMethodOutput({"((uint256,string)[2][],bytes32)[3][]"});
  REQUIRE(output.size() == 1);
  REQUIRE(output[0]["type"] == "tuple[3][]");
  REQUIRE(output[0]["components"].size() == 2);
  REQUIRE(output[0]["components"][0]["type"] == "tuple[2][]");
  REQUIRE(output[0]["components"][0]["components"].size() == 2);
  REQUIRE(output[0]["components"][0]["components"][0]["type"] == "uint256");
  REQUIRE(output[0]["components"][0]["components"][1]["type"] == "string");
  REQUIRE(output[0]["components"][1]["type"] == "bytes32");
}


namespace TFixedArrayCanonicalComposition {
  // Independent structural words: no ABI encoder/decoder constructs fixtures.
  Bytes word(uint64_t value) {
    Bytes result(32, 0);
    for (size_t i = 0; i < 8; ++i)
      result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return result;
  }
  Bytes concat(std::initializer_list<Bytes> words) {
    Bytes result;
    for (const Bytes& part : words) result.insert(result.end(), part.begin(), part.end());
    return result;
  }
  Bytes zWord() {
    return Hex::toBytes("5a00000000000000000000000000000000000000000000000000000000000000");
  }
}

TEST_CASE("Explicit fixed arrays compose canonical legacy dynamic elements",
          "[abi-fixed-array-type][abi-fixed-array-mixed-legacy]") {
  using namespace TFixedArrayCanonicalComposition;
  using Legacy = std::array<uint256_t, 2>;
  const Legacy first{uint256_t(1), uint256_t(2)};
  const Legacy second{uint256_t(3), uint256_t(4)};
  // These top-level historical bytes stay unchanged on both source trees.
  REQUIRE(ABI::Encoder::encodeData(first) == concat({word(2), word(1), word(2)}));
  REQUIRE(ABI::Encoder::encodeData(second) == concat({word(2), word(3), word(4)}));
#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  using Mixed = ABI::FixedArray<Legacy, 2>;
  const Mixed value{first, second};
  const Bytes expected = concat({
    word(0x40), word(0x140), // Root heads: fixed body and string tail.
    word(0x40), word(0xa0), // The two T[] elements are dynamic inside T[][2].
    word(2), word(1), word(2), word(2), word(3), word(4),
    word(1), zWord()});

  SECTION("mixed fixed and legacy arrays use canonical heads before a dynamic sibling") {
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Mixed>() == "uint256[][2]");
    REQUIRE(ABI::isDynamic<Mixed>());
    REQUIRE(ABI::calculateOffsetForType<Mixed>() == 32);
    REQUIRE(ABI::Encoder::encodeData(value, std::string("Z")) == expected);
    const auto decoded = ABI::Decoder::decodeData<Mixed, std::string>(expected);
    REQUIRE(std::get<0>(decoded) == value);
    REQUIRE(std::get<1>(decoded) == "Z");
  }

  SECTION("tuple and vector parents preserve normalized fixed-array element frames") {
    using Tuple = std::tuple<Mixed, std::string>;
    const Tuple tuple{value, std::string("Z")};
    Bytes tupleExpected = word(0x20);
    tupleExpected.insert(tupleExpected.end(), expected.begin(), expected.end());
    REQUIRE(ABI::Encoder::encodeData(tuple) == tupleExpected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Tuple>(tupleExpected)) == tuple);

    const std::vector<Mixed> vector{value};
    const Bytes vectorExpected = concat({word(0x20), word(1), word(0x20),
      word(0x40), word(0xa0), word(2), word(1), word(2), word(2), word(3), word(4)});
    REQUIRE(ABI::Encoder::encodeData(vector) == vectorExpected);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::vector<Mixed>>(vectorExpected)) == vector);
  }

  SECTION("legacy arrays inside fixed tuple elements retain dynamic T[] identity") {
    using Tuple = std::tuple<Legacy, uint256_t>;
    using Value = ABI::FixedArray<Tuple, 1>;
    const Value tupleValue{Tuple{first, uint256_t(7)}};
    const Bytes literal = concat({word(0x40), word(0x100), word(0x20),
      word(0x40), word(7), word(2), word(1), word(2), word(1), zWord()});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Value>() == "(uint256[],uint256)[1]");
    REQUIRE(ABI::Encoder::encodeData(tupleValue, std::string("Z")) == literal);
    const auto decoded = ABI::Decoder::decodeData<Value, std::string>(literal);
    REQUIRE(std::get<0>(decoded) == tupleValue);
    REQUIRE(std::get<1>(decoded) == "Z");
  }

  SECTION("legacy arrays inside fixed vector elements retain nested count and offset bases") {
    using Value = ABI::FixedArray<std::vector<Legacy>, 1>;
    const Value vectorValue{std::vector<Legacy>{first, second}};
    const Bytes literal = concat({word(0x20), word(0x20), word(2),
      word(0x40), word(0xa0), word(2), word(1), word(2), word(2), word(3), word(4)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Value>() == "uint256[][][1]");
    REQUIRE(ABI::Encoder::encodeData(vectorValue) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Value>(literal)) == vectorValue);
  }

  SECTION("uint8 legacy arrays stay word arrays rather than the Bytes alias") {
    using LegacyBytes = std::array<uint8_t, 2>;
    using Value = ABI::FixedArray<LegacyBytes, 1>;
    const Value bytesValue{LegacyBytes{1, 2}};
    const Bytes literal = concat({word(0x20), word(0x20), word(2), word(1), word(2)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Value>() == "uint8[][1]");
    REQUIRE(ABI::Encoder::encodeData(bytesValue) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Value>(literal)) == bytesValue);
    REQUIRE(ABI::Encoder::encodeData(LegacyBytes{1, 2}) == concat({word(2), word(1), word(2)}));
  }

  SECTION("mixed element extents offsets and structural words remain checked") {
    Bytes malformed = expected;
    malformed[4 * 32 + 31] = 1; // First legacy array's runtime count must still be two.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Mixed, std::string>(malformed)), std::length_error);
    malformed = expected;
    malformed[2 * 32 + 31] = 0x20; // Element tail overlaps the fixed offset head.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Mixed, std::string>(malformed)), std::length_error);
    malformed = expected;
    malformed[2 * 32] = 1; // Nonzero high structural byte cannot truncate to a machine offset.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Mixed, std::string>(malformed)), std::length_error);
    malformed = expected;
    malformed[31] = 0x20; // Fixed array body may not overlap the two root heads.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Mixed, std::string>(malformed)), std::length_error);
    malformed = concat({word(0x20), word(0x40), word(0xa0),
      word(2), word(1), word(2), word(2), word(3), word(4)});
    malformed.pop_back(); // Last inner array word is truly truncated.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Mixed>(malformed)), std::length_error);
  }
#else
  FAIL("Canonical mixed fixed-array composition requires the additive ABI::FixedArray capability");
#endif
}

TEST_CASE("Zero-extent fixed arrays preserve dynamic heads and empty-tail boundaries",
          "[abi-fixed-array-type][abi-fixed-array-zero-extent]") {
#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  using namespace TFixedArrayCanonicalComposition;
  using Empty = ABI::FixedArray<std::string, 0>;
  using StaticEmpty = ABI::FixedArray<uint256_t, 0>;
  const Empty empty;

  SECTION("a zero-extent dynamic array emits and consumes an offset-only root") {
    const Bytes literal = word(0x20);
    REQUIRE(ABI::isDynamic<Empty>());
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Empty>() == "string[0]");
    REQUIRE(ABI::Encoder::encodeData(empty) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Empty>(literal)) == empty);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Empty>(Bytes{})), std::length_error);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Empty>(word(0x40))), std::length_error);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Empty>(word(0))), std::length_error);
  }

  SECTION("static zero extents remain zero-width before dynamic siblings") {
    const StaticEmpty staticEmpty;
    REQUIRE_FALSE(ABI::isDynamic<StaticEmpty>());
    REQUIRE(ABI::Encoder::encodeData(staticEmpty).empty());
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<StaticEmpty>(Bytes{})) == staticEmpty);
    const Bytes literal = concat({word(0x20), word(1), zWord()});
    REQUIRE(ABI::Encoder::encodeData(staticEmpty, std::string("Z")) == literal);
    const auto decoded = ABI::Decoder::decodeData<StaticEmpty, std::string>(literal);
    REQUIRE(std::get<0>(decoded) == staticEmpty);
    REQUIRE(std::get<1>(decoded) == "Z");
  }

  SECTION("empty dynamic tail leaves static and tuple sibling head positions intact") {
    const Bytes literal = concat({word(0x40), word(7)});
    REQUIRE(ABI::Encoder::encodeData(empty, uint256_t(7)) == literal);
    const auto decoded = ABI::Decoder::decodeData<Empty, uint256_t>(literal);
    REQUIRE(std::get<0>(decoded) == empty);
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
    using Tuple = std::tuple<Empty, uint256_t>;
    const Tuple tuple{empty, uint256_t(7)};
    const Bytes tupleLiteral = concat({word(0x20), word(0x40), word(7)});
    REQUIRE(ABI::Encoder::encodeData(tuple) == tupleLiteral);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Tuple>(tupleLiteral)) == tuple);
  }

  SECTION("zero-byte tails may share a dynamic sibling boundary but not its root head") {
    const Bytes literal = concat({word(0x40), word(0x40), word(1), zWord()});
    REQUIRE(ABI::Encoder::encodeData(empty, std::string("Z")) == literal);
    const auto decoded = ABI::Decoder::decodeData<Empty, std::string>(literal);
    REQUIRE(std::get<0>(decoded) == empty);
    REQUIRE(std::get<1>(decoded) == "Z");
    const Bytes reversed = concat({word(0x40), word(0x80), word(1), zWord()});
    REQUIRE(ABI::Encoder::encodeData(std::string("Z"), empty) == reversed);
    const auto decodedReversed = ABI::Decoder::decodeData<std::string, Empty>(reversed);
    REQUIRE(std::get<0>(decodedReversed) == "Z");
    REQUIRE(std::get<1>(decodedReversed) == empty);
    Bytes overlap = literal;
    overlap[31] = 0x20;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<Empty, std::string>(overlap)), std::length_error);
  }

  SECTION("nested fixed and vector elements may point to their shared empty frame end") {
    using Nested = ABI::FixedArray<Empty, 2>;
    const Nested nested{empty, empty};
    const Bytes literal = concat({word(0x20), word(0x40), word(0x40)});
    REQUIRE(ABI::Encoder::encodeData(nested) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<Nested>(literal)) == nested);
    const std::vector<Empty> vector{empty, empty};
    const Bytes vectorLiteral = concat({word(0x20), word(2), word(0x40), word(0x40)});
    REQUIRE(ABI::Encoder::encodeData(vector) == vectorLiteral);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::vector<Empty>>(vectorLiteral)) == vector);
    const Bytes pairLiteral = concat({word(0x40), word(0x40)});
    REQUIRE(ABI::Encoder::encodeData(empty, empty) == pairLiteral);
    const auto pair = ABI::Decoder::decodeData<Empty, Empty>(pairLiteral);
    REQUIRE(std::get<0>(pair) == empty);
    REQUIRE(std::get<1>(pair) == empty);
    const Bytes headOverlap = concat({word(0x20), word(2), word(0x20), word(0x40)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Empty>>(headOverlap)), std::length_error);
    const Bytes unaligned = concat({word(0x20), word(2), word(0x41), word(0x40)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Empty>>(unaligned)), std::length_error);
    const Bytes pastFrame = concat({word(0x20), word(2), word(0x60), word(0x40)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Empty>>(pastFrame)), std::length_error);
    const Bytes shortBytesTail = concat({word(0x20), word(1), word(0x20)});
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Bytes>>(shortBytesTail)), std::length_error);
    using NestedVector = ABI::FixedArray<std::vector<Empty>, 1>;
    const NestedVector nestedVector{vector};
    const Bytes nestedVectorLiteral = concat({word(0x20), word(0x20), word(2), word(0x40), word(0x40)});
    REQUIRE(ABI::Encoder::encodeData(nestedVector) == nestedVectorLiteral);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<NestedVector>(nestedVectorLiteral)) == nestedVector);
  }
#else
  FAIL("Zero-extent fixed-array semantics require the additive ABI::FixedArray capability");
#endif
}

TEST_CASE("Nested legacy empty string keeps its padding inside explicit fixed arrays",
          "[abi-legacy-inner-padding-edge]") {
  using namespace TFixedArrayCanonicalComposition;
  using Legacy = std::array<std::string, 2>;
  const Legacy legacy{"A", ""};
  Bytes aWord(32, 0);
  aWord[0] = 0x41;
  const Bytes historical = concat({word(2), word(0x40), word(0x80),
                                   word(1), aWord, word(0), word(0)});
  REQUIRE(ABI::Encoder::encodeData(legacy) == historical);
  REQUIRE(std::get<0>(ABI::Decoder::decodeData<Legacy>(historical)) == legacy);

#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  // Only the outer array is the new type. The inner std::array codec remains
  // historical, including the empty string's extra padded data word.
  using Mixed = ABI::FixedArray<Legacy, 1>;
  const Mixed mixed{legacy};
  const Bytes nestedHistorical = concat({word(0x40), word(7), word(0x20),
                                         word(2), word(0x40), word(0x80),
                                         word(1), aWord, word(0), word(0)});
  SECTION("inner legacy encoder retains the historical padded empty word") {
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<Mixed>() == "string[][1]");
    REQUIRE(ABI::Encoder::encodeData(mixed, uint256_t(7)) == nestedHistorical);
  }
  SECTION("inner legacy decoder preserves the historical frame and sibling") {
    const auto decoded = ABI::Decoder::decodeData<Mixed, uint256_t>(nestedHistorical);
    REQUIRE(std::get<0>(decoded) == mixed);
    REQUIRE(std::get<1>(decoded) == uint256_t(7));
  }
  SECTION("inner legacy decoder rejects a missing final empty data word") {
    Bytes truncated = nestedHistorical;
    truncated.resize(truncated.size() - 32);
    REQUIRE_THROWS((ABI::Decoder::decodeData<Mixed, uint256_t>(truncated)));
  }

  // An explicitly fixed inner array is the distinct canonical API: no inner
  // length word and no historical padding after the final empty string.
  using ExplicitInner = ABI::FixedArray<std::string, 2>;
  using ExplicitBoth = ABI::FixedArray<ExplicitInner, 1>;
  const ExplicitBoth explicitBoth{ExplicitInner{"A", ""}};
  const Bytes canonical = concat({word(0x40), word(7), word(0x20),
                                  word(0x40), word(0x80), word(1), aWord, word(0)});
  SECTION("fully explicit nesting uses canonical minimal empty data") {
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<ExplicitBoth>() == "string[2][1]");
    REQUIRE(ABI::Encoder::encodeData(explicitBoth, uint256_t(7)) == canonical);
    const auto decodedCanonical = ABI::Decoder::decodeData<ExplicitBoth, uint256_t>(canonical);
    REQUIRE(std::get<0>(decodedCanonical) == explicitBoth);
    REQUIRE(std::get<1>(decodedCanonical) == uint256_t(7));
  }
  SECTION("legacy outer array preserves an explicitly canonical inner array") {
    using LegacyOuter = std::array<ExplicitInner, 1>;
    const LegacyOuter value{ExplicitInner{"A", ""}};
    const Bytes literal = concat({word(1), word(0x20), word(0x40),
                                  word(0x80), word(1), aWord, word(0)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<LegacyOuter>() == "string[2][]");
    REQUIRE(ABI::Encoder::encodeData(value) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<LegacyOuter>(literal)) == value);
  }
  SECTION("legacy outer array accepts an explicitly canonical empty bytes tail") {
    using ExplicitBytes = ABI::FixedArray<Bytes, 2>;
    using LegacyOuter = std::array<ExplicitBytes, 1>;
    const LegacyOuter value{ExplicitBytes{Bytes{'A'}, Bytes{}}};
    const Bytes literal = concat({word(1), word(0x20), word(0x40),
                                  word(0x80), word(1), aWord, word(0)});
    REQUIRE(ABI::FunctorEncoder::listArgumentTypes<LegacyOuter>() == "bytes[2][]");
    REQUIRE(ABI::Encoder::encodeData(value) == literal);
    REQUIRE(std::get<0>(ABI::Decoder::decodeData<LegacyOuter>(literal)) == value);
  }
#else
  FAIL("Explicit fixed-array capability is required for the nested legacy case");
#endif
}

TEST_CASE("Legacy outer explicit inner preserves following scalar cursor",
          "[abi-inverse-sibling-edge]") {
#if defined(BDK_ABI_HAS_EXPLICIT_FIXED_ARRAY)
  using namespace TFixedArrayCanonicalComposition;
  using ExplicitInner = ABI::FixedArray<std::string, 2>;
  using LegacyOuter = std::array<ExplicitInner, 1>;
  const LegacyOuter value{ExplicitInner{"A", ""}};
  Bytes aWord(32, 0);
  aWord[0] = 0x41;
  // The outer std::array retains its historical inline body, followed by the
  // scalar word. Only the explicit inner FixedArray uses canonical tails.
  const Bytes literal = concat({word(1), word(0x20), word(0x40), word(0x80),
                                word(1), aWord, word(0), word(7)});
  REQUIRE(ABI::Encoder::encodeData(value, uint256_t(7)) == literal);
  const auto decoded = ABI::Decoder::decodeData<LegacyOuter, uint256_t>(literal);
  REQUIRE(std::get<0>(decoded) == value);
  REQUIRE(std::get<1>(decoded) == uint256_t(7));
  Bytes missingFinalLength = literal;
  missingFinalLength.erase(missingFinalLength.end() - 64,
                           missingFinalLength.end() - 32);
  REQUIRE_THROWS((ABI::Decoder::decodeData<LegacyOuter, uint256_t>(missingFinalLength)));
#else
  FAIL("Explicit fixed-array capability is required for this inverse nesting case");
#endif
}

TEST_CASE("Independently framed recursive ABI vector rejects malformed structural words",
          "[unit][contract][abi-recursive]") {
  using Element = std::tuple<uint256_t, Bytes>;
  const std::vector<Element> values{{uint256_t(1), Bytes{0xaa, 0xbb}},
                                    {uint256_t(2), Bytes{0xcc}}};
  const auto word = [](uint64_t value) {
    Bytes result(32, 0);
    for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    return result;
  };
  const auto padded = [](std::initializer_list<uint8_t> bytes) {
    Bytes result(32, 0);
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
  };
  Bytes literal;
  // The top-level tuple owns a two-word head. Vector element offsets are
  // relative to the element-head start, while each tuple's bytes offset is
  // relative to that tuple. These thirteen words are hand-assembled from the
  // ABI layout, independently of BDK's encoder.
  for (const Bytes& part : {word(64), word(9), word(2), word(64), word(192),
                            word(1), word(64), word(2), padded({0xaa, 0xbb}),
                            word(2), word(64), word(1), padded({0xcc})}) {
    Utils::appendBytes(literal, part);
  }
  REQUIRE(ABI::Encoder::encodeData(values, uint256_t(9)) == literal);
  const auto decoded = ABI::Decoder::decodeData<std::vector<Element>, uint256_t>(literal);
  REQUIRE(std::get<0>(decoded) == values);
  REQUIRE(std::get<1>(decoded) == uint256_t(9));

  const auto rejects = [&](size_t wordIndex, size_t byteIndex, uint8_t replacement) {
    Bytes malformed = literal;
    malformed.at(wordIndex * 32 + byteIndex) = replacement;
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Element>, uint256_t>(malformed)),
                      std::length_error);
  };
  SECTION("full-width vector length and offset reject before allocation") {
    rejects(2, 0, 1);  // 2^248 + 2 elements.
    rejects(3, 0, 1);  // 2^248 + 64 first-element offset.
  }
  SECTION("head overlap and unaligned element offset reject") {
    rejects(3, 31, 32); // First element points inside the two-element head.
    rejects(3, 31, 65); // First element starts between ABI words.
  }
  SECTION("full-width nested bytes length and truncated tail reject") {
    rejects(7, 0, 1);  // 2^248 + 2 byte length in the first tuple.
    Bytes truncated = literal;
    truncated.resize(truncated.size() - 17);
    REQUIRE_THROWS_AS((ABI::Decoder::decodeData<std::vector<Element>, uint256_t>(truncated)),
                      std::length_error);
  }
}

} // namespace TABI
