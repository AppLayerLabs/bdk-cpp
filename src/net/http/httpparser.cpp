/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httpparser.h"

#include "jsonrpc/call.h"

#include "../utils/utils.h"

#include <array>

namespace {

// Limits for one HTTP request. A node request nests about six levels deep. The
// batch limits are the ones of go-ethereum.
constexpr size_t maxJsonDepth = 64;
constexpr size_t maxObjectKeys = 1000;
constexpr size_t maxBatchCalls = 1000;
constexpr size_t maxBatchResponseBytes = 25'000'000;

/// Some bodies must be refused before they become a JSON value. Copying or writing
/// a value uses one stack frame per level. Adding a key to an object compares it
/// with all earlier keys of that object.
/// @return The reason to refuse the body, or `nullptr` if it is within the limits.
const char* reasonToRefuse(const std::string& body) {
  std::array<size_t, maxJsonDepth + 1> keys{}; // Keys of the open object at each level.
  size_t depth = 0;
  bool inString = false;
  for (size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (inString) {
      if (c == '\\') ++i; // Skip the escaped character.
      else if (c == '"') inString = false;
    } else if (c == '"') {
      inString = true;
    } else if (c == '[' || c == '{') {
      if (++depth > maxJsonDepth) return "JSON nests too deep";
      keys[depth] = 0;
    } else if ((c == ']' || c == '}') && depth > 0) {
      --depth;
    } else if (c == ':' && ++keys[depth] > maxObjectKeys) {
      return "JSON object has too many keys";
    }
  }
  return nullptr;
}

/// Error texts can hold bytes from the request or from a contract that are not
/// valid UTF-8. Replace them: the default writer throws.
std::string serialize(const json& value) {
  return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

/// An answer that belongs to no single call, so its id is null.
json makeError(int code, const std::string& message) {
  json ret;
  ret["jsonrpc"] = "2.0";
  ret["id"] = nullptr;
  ret["error"]["code"] = code;
  ret["error"]["message"] = message;
  return ret;
}

std::string answerBatch(const json& batch, NodeRPCInterface& rpc) {
  if (batch.empty()) return serialize(makeError(-32600, "Batch is empty"));
  if (batch.size() > maxBatchCalls) {
    return serialize(makeError(-32600, "Batch has more than " + std::to_string(maxBatchCalls) + " calls"));
  }
  std::string ret = "[";
  for (const auto& request : batch) {
    if (ret.size() > 1) ret += ',';
    if (ret.size() > maxBatchResponseBytes) {
      // Answer the remaining calls without running them.
      json error = makeError(-32003, "Batch response is too large");
      const auto id = request.find("id");
      if (id != request.end() && (id->is_string() || id->is_number())) error["id"] = *id;
      ret += serialize(error);
      continue;
    }
    ret += serialize(jsonrpc::call(request, rpc));
  }
  ret += ']';
  return ret;
}

} // namespace

std::string parseJsonRpcRequest(
  const std::string& body, NodeRPCInterface& rpc
) {
  try {
    if (const char* reason = reasonToRefuse(body)) return serialize(makeError(-32600, reason));
    json request;
    try {
      request = json::parse(body);
    } catch (const json::exception& e) {
      return serialize(makeError(-32700, std::string("Parse error: ") + e.what()));
    }
    if (request.is_array()) return answerBatch(request, rpc);
    return serialize(jsonrpc::call(request, rpc));
  } catch (const std::exception& e) {
    return serialize(makeError(-32603, std::string("Internal error: ") + e.what()));
  }
}

