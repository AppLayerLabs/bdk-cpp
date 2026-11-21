#include "libs/catch2/catch_amalgamated.hpp"

#include "core/blockchain.h"
#include "net/http/jsonrpc/call.h"
#include "net/http/jsonrpc/parser.h"
#include "../sdktestsuite.hpp"

#include <cstdint>
#include <limits>
#include <string>

TEST_CASE("Oversized hexadecimal block quantities return a parameter error through RPC",
          "[regression][rpc-hex-uint64-error-mapping]") {
  const auto root = SDKTestSuite::createTestDumpPath("rpcHexUint64ErrorMapping");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);

  for (const std::string method : {"eth_getBlockByNumber", "eth_getBlockTransactionCountByNumber"}) {
    const json request{{"jsonrpc", "2.0"}, {"id", 135}, {"method", method},
                       {"params", json::array({"0x10000000000000000", false})}};
    const auto response = jsonrpc::call(request, chain);
    INFO("method: " << method << ", response: " << response.dump());
    REQUIRE(response.at("jsonrpc") == "2.0");
    REQUIRE(response.at("id") == 135);
    REQUIRE_FALSE(response.contains("result"));
    REQUIRE(response.at("error").at("code") == -32602);
    REQUIRE(response.at("error").at("message").get<std::string>().find("Parsing error") != std::string::npos);
  }

  // The accepted boundary is unchanged by the error mapping.
  REQUIRE(jsonrpc::parse<uint64_t>(json("0xffffffffffffffff")) == std::numeric_limits<uint64_t>::max());
  REQUIRE(jsonrpc::parse<uint64_t>(json("0x0")) == 0);
}
