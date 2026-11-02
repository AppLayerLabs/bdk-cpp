/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "net/http/jsonrpc/parser.h"
#include "utils/hex.h"

#include <cstdint>
#include <string>

namespace {
  /// True when the RPC DATA parser rejects the raw JSON string value.
  bool parseBytesThrows(const std::string& raw) {
    try {
      (void)jsonrpc::parse<Bytes>(json(raw));
    } catch (const jsonrpc::Error&) {
      return true;
    }
    return false;
  }

  /// Error code reported for a rejected RPC DATA value, or 0 when accepted.
  int parseBytesErrorCode(const std::string& raw) {
    try {
      (void)jsonrpc::parse<Bytes>(json(raw));
    } catch (const jsonrpc::Error& e) {
      return e.code();
    }
    return 0;
  }
}

TEST_CASE("RPC DATA parser enforces whole-byte hex payloads", "[regression-rpc-odd-data-hex]") {
  SECTION("even-length DATA decodes byte-exactly") {
    REQUIRE(jsonrpc::parse<Bytes>(json("0x")) == Bytes{});
    REQUIRE(jsonrpc::parse<Bytes>(json("0x00")) == Bytes{0x00});
    REQUIRE(jsonrpc::parse<Bytes>(json("0x0abc")) == Bytes{0x0a, 0xbc});
    REQUIRE(jsonrpc::parse<Bytes>(json("0xabc0")) == Bytes{0xab, 0xc0});
    REQUIRE(jsonrpc::parse<Bytes>(json("0xDEADBEEF")) == Bytes{0xde, 0xad, 0xbe, 0xef});
    REQUIRE(jsonrpc::parse<Bytes>(json("0X0A")) == Bytes{0x0a});
  }

  SECTION("odd-length DATA is rejected at the RPC boundary") {
    for (const std::string raw : {"0xabc", "0x0", "0x123", "0x000", "0x00001"}) {
      INFO("input: " << raw);
      REQUIRE(parseBytesThrows(raw));
      REQUIRE(parseBytesErrorCode(raw) == -32601);
    }
  }

  SECTION("malformed DATA is still rejected") {
    for (const std::string raw : {"0xzz", "0x0g", "0x abc", "abc", "0x0x"}) {
      INFO("input: " << raw);
      REQUIRE(parseBytesThrows(raw));
    }
  }

  SECTION("non-string DATA is rejected as a type error") {
    REQUIRE_THROWS_AS(jsonrpc::parse<Bytes>(json(nullptr)), jsonrpc::Error);
    REQUIRE_THROWS_AS(jsonrpc::parse<Bytes>(json(1)), jsonrpc::Error);
  }

  SECTION("generic Hex odd-nibble behavior is preserved") {
    REQUIRE(Hex::isValid("0xabc", true));
    REQUIRE(Hex::toBytes("0xabc") == Bytes{0x0a, 0xbc});
  }

  SECTION("Quantity parsing is unchanged") {
    REQUIRE(jsonrpc::parse<uint64_t>(json("0xabc")) == 2748);
    REQUIRE(jsonrpc::parse<uint256_t>(json("0xabc")) == uint256_t(2748));
  }
}
