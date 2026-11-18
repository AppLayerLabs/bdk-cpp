#include "bins/faucet-api/src/jsonrpc/encoding.h"
#include "bins/network-sim/src/httpclient.h"
#include "libs/catch2/catch_amalgamated.hpp"
#include "loopback_spy.h"

TEST_CASE("Guarded utility libraries exchange a loopback HTTP request", "[utility-smoke]") {
  utility_test::LoopbackSpy spy([](const auto&) { return Faucet::JsonRPC::Encoding::dripToAddress().dump(); });
  const json payload = {
    {"jsonrpc", "2.0"},
    {"id", 1},
    {"method", "dripToAddress"},
    {"params", json::array({"0x0000000000000000000000000000000000000001"})}
  };
  json response;
  {
    HTTPSyncClient client("127.0.0.1", std::to_string(spy.port()));
    response = json::parse(client.makeHTTPRequest(payload.dump()));
  }

  const auto received = spy.request();
  CHECK(received.method() == http::verb::post);
  CHECK(received.target() == "/");
  CHECK(received[http::field::host] == "127.0.0.1");
  CHECK(received[http::field::content_type] == "application/json");
  CHECK(json::parse(received.body()) == payload);
  CHECK(response.at("result") == "0x1");
}
