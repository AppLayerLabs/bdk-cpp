/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "utils/hex.h"

// Behavioral check for the tests/regression/ auto-registration convention:
// this translation unit is picked up by the CMake glob without an explicit
// entry in tests/CMakeLists.txt. The assertion round-trips a fixed byte string
// through the existing Hex utility, so a passing case proves the globbed source
// really compiled, linked and executed rather than merely being listed.
TEST_CASE("Regression test sources are auto-registered", "[regression-autoregister]") {
  const Bytes bytes{0xde, 0xad, 0xbe, 0xef};

  const Hex encoded = Hex::fromBytes(bytes, true, false);
  REQUIRE(encoded.get() == "0xdeadbeef");

  const Bytes decoded = Hex::toBytes("0xdeadbeef");
  REQUIRE(decoded == bytes);

  const Bytes roundTrip = Hex::toBytes(encoded.get());
  REQUIRE(roundTrip == bytes);
  REQUIRE(Hex::fromBytes(roundTrip, true, false).get() == encoded.get());
}
