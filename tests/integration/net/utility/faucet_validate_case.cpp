#include "bins/faucet-api/src/jsonrpc/decoding.h"
#include "libs/catch2/catch_amalgamated.hpp"

#include <limits>

namespace {

json requestWithId(const json& id) {
  return {
    {"jsonrpc", "2.0"},
    {"id", id},
    {"method", "dripToAddress"},
    {"params", json::array({"0x0000000000000000000000000000000000000001"})}
  };
}

} // namespace

TEST_CASE("Faucet envelope accepts its supported identifier forms", "[faucet-id-validation]") {
  using Faucet::JsonRPC::Decoding::checkJsonRPCSpec;
  CHECK(checkJsonRPCSpec(requestWithId(nullptr)));
  CHECK(checkJsonRPCSpec(requestWithId("fixture")));
  CHECK(checkJsonRPCSpec(requestWithId(0)));
  CHECK(checkJsonRPCSpec(requestWithId(std::numeric_limits<uint64_t>::max())));
}

TEST_CASE("Faucet envelope rejects invalid types before dispatch", "[faucet-id-validation]") {
  using Faucet::JsonRPC::Decoding::checkJsonRPCSpec;
  auto request = requestWithId(1);
  request.erase("id");
  CHECK_FALSE(checkJsonRPCSpec(request));
  CHECK_FALSE(checkJsonRPCSpec(requestWithId(json::object())));
  CHECK_FALSE(checkJsonRPCSpec(requestWithId(json::array())));
  CHECK_FALSE(checkJsonRPCSpec(requestWithId(true)));
  CHECK_FALSE(checkJsonRPCSpec(requestWithId(-1)));
  CHECK_FALSE(checkJsonRPCSpec(requestWithId(1.5)));

  request = requestWithId(1);
  request["method"] = json::object();
  CHECK_FALSE(checkJsonRPCSpec(request));
  request = requestWithId(1);
  request["jsonrpc"] = 2.0;
  CHECK_FALSE(checkJsonRPCSpec(request));
}
