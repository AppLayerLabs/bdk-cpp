/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "decoding.h"

#include <algorithm>

namespace Faucet {
namespace JsonRPC::Decoding {

  bool checkJsonRPCSpec(const json& request) {
    if (!request.is_object()) return false;
    const auto version = request.find("jsonrpc");
    if (version == request.end() || *version != "2.0") return false;
    const auto method = request.find("method");
    if (method == request.end() || !method->is_string()) return false;
    const auto id = request.find("id");
    if (id == request.end()) return false;
    const bool validId = id->is_null() || id->is_string() || id->is_number_unsigned() ||
      (id->is_number_integer() && id->get<int64_t>() >= 0);
    const auto params = request.find("params");
    return validId && (params == request.end() || params->is_array() || params->is_object());
  }

  Methods getMethod(const json& request) {
    const auto& method = request.at("method").get_ref<const std::string&>();
    const auto it = methodsLookupTable.find(method);
    return it == methodsLookupTable.end() ? Methods::invalid : it->second;
  }

  std::optional<Address> decodeDripAddress(const json& request) {
    const auto params = request.find("params");
    if (params == request.end() || !params->is_array() || params->size() != 1 || !params->front().is_string()) {
      return std::nullopt;
    }
    const auto& address = params->front().get_ref<const std::string&>();
    if (address.size() != 42 || !address.starts_with("0x")) return std::nullopt;
    const auto isHexDigit = [](char digit) {
      return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f') || (digit >= 'A' && digit <= 'F');
    };
    if (!std::all_of(address.begin() + 2, address.end(), isHexDigit)) return std::nullopt;
    return Address(Hex::toBytes(address));
  }
}
}
