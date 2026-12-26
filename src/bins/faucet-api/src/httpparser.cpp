/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httpparser.h"
#include "faucetmanager.h"

namespace Faucet {
  namespace {
    std::string rpcError(int code, const char* message, const json& id = nullptr) {
      return json{{"id", id}, {"jsonrpc", 2.0}, {"error", {{"code", code}, {"message", message}}}}.dump();
    }
  }

  std::string parseJsonRpcRequest(const std::string& body, Manager& faucet) {
    return parseJsonRpcRequest(body, [&faucet](const Address& address) { return faucet.dripToAddress(address); });
  }

  std::string parseJsonRpcRequest(const std::string& body, const std::function<bool(const Address&)>& enqueueDrip) {
    const auto request = json::parse(body, nullptr, false);
    if (request.is_discarded()) return rpcError(-32700, "Parse error");
    if (!JsonRPC::Decoding::checkJsonRPCSpec(request)) return rpcError(-32600, "Invalid request");

    const auto& id = request.at("id");
    if (JsonRPC::Decoding::getMethod(request) != JsonRPC::Methods::dripToAddress) {
      return rpcError(-32601, "Method not found", id);
    }
    const auto recipient = JsonRPC::Decoding::decodeDripAddress(request);
    if (!recipient) return rpcError(-32602, "Invalid recipient parameters", id);

    auto response = JsonRPC::Encoding::dripToAddress();
    response["id"] = id;
    auto encodedResponse = response.dump();
    bool admitted;
    try {
      admitted = enqueueDrip(*recipient);
    } catch (const std::exception& error) {
      SLOGERROR(std::string("Error while queuing faucet request: ") + error.what());
      return rpcError(-32603, "Internal error", id);
    }
    if (!admitted) return rpcError(-32000, "Faucet queue is full", id);
    return encodedResponse;
  }
}

