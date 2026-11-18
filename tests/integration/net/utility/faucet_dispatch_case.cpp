#include "bins/faucet-api/src/httpparser.h"
#include "libs/catch2/catch_amalgamated.hpp"
#include "net/http/httpclient.h"
#include "loopback_spy.h"

#include <limits>
#include <vector>

namespace {

constexpr auto recipientHex = "0x0000000000000000000000000000000000000001";

json requestWithRecipient(const json& id) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"method", "dripToAddress"}, {"params", json::array({recipientHex})}};
}

} // namespace

TEST_CASE("Faucet dispatch preserves the validated identifier and queues once", "[faucet-dispatch-validation]") {
  const auto id = GENERATE(json(nullptr), json("fixture"), json(0), json(std::numeric_limits<uint64_t>::max()));
  std::vector<Address> queued;
  const auto response = json::parse(Faucet::parseJsonRpcRequest(requestWithRecipient(id).dump(),
    [&](const Address& recipient) {
      queued.push_back(recipient);
      return true;
    }));
  CHECK(response.at("id") == id);
  CHECK(response.at("result") == "0x1");
  CHECK(queued == std::vector<Address>{Address(Hex::toBytes(recipientHex))});
}

TEST_CASE("Faucet dispatch returns errors without calling its queue", "[faucet-dispatch-validation]") {
  const auto params = GENERATE(json::array(), json::object(), json::array({17}),
                               json::array({"not-an-address"}), json::array({recipientHex, recipientHex}));
  auto request = requestWithRecipient(9);
  request["params"] = params;
  size_t calls = 0;
  const auto dispatch = [&](const std::string& body) {
    return json::parse(Faucet::parseJsonRpcRequest(body, [&](const Address&) {
      ++calls;
      return true;
    }));
  };
  const auto badParams = dispatch(request.dump());
  CHECK(badParams.at("error").at("code") == -32602);
  CHECK(badParams.at("id") == 9);

  request = requestWithRecipient(9);
  request.erase("id");
  const auto badEnvelope = dispatch(request.dump());
  CHECK(badEnvelope.at("error").at("code") == -32600);
  CHECK(badEnvelope.at("id").is_null());
  CHECK(calls == 0);
}

TEST_CASE("A valid loopback HTTP request reaches the faucet queue boundary once", "[faucet-dispatch-validation]") {
  std::vector<Address> queued;
  utility_test::LoopbackSpy spy([&](const auto& request) {
    return Faucet::parseJsonRpcRequest(request.body(), [&](const Address& recipient) {
      queued.push_back(recipient);
      return true;
    });
  });
  const auto request = requestWithRecipient("loopback");
  json response;
  {
    HTTPSyncClient client("127.0.0.1", std::to_string(spy.port()));
    response = json::parse(client.makeHTTPRequest(request.dump()));
  }
  CHECK(json::parse(spy.request().body()) == request);
  CHECK(response.at("id") == "loopback");
  CHECK(response.at("result") == "0x1");
  CHECK(queued == std::vector<Address>{Address(Hex::toBytes(recipientHex))});
}
