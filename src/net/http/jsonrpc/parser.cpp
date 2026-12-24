/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "parser.h"

#include <algorithm>
#include <regex>

static inline const std::regex hashFormat{"^0x[0-9a-f]{64}$"};
static inline const std::regex addressFormat{"^0x[0-9a-fA-F]{40}$"};

/// Check for "0x0" or "0x" and hex digits without a leading zero. A regex would
/// need quadratic time and one stack frame per character on a long string.
static bool isHexQuantity(const std::string& value) {
  if (value.size() < 3 || value[0] != '0' || value[1] != 'x') return false;
  if (value[2] == '0') return value.size() == 3;
  return std::all_of(value.begin() + 2, value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  });
}

namespace jsonrpc {
  Hash Parser<Hash>::operator()(const json& data) const {
    if (!data.is_string()) throw Error::invalidType("string", data.type_name());
    std::string rawData = data.get<std::string>();
    if (!std::regex_match(rawData, hashFormat)) throw Error::invalidFormat(rawData);
    return Hash(Hex::toBytes(rawData));
  }

  Address Parser<Address>::operator()(const json& data) const {
    if (!data.is_string()) throw Error::invalidType("string", data.type_name());
    std::string rawData = data.get<std::string>();
    if (!std::regex_match(rawData, addressFormat)) throw Error::invalidFormat(rawData);
    return Address(Hex::toBytes(rawData));
  }

  Bytes Parser<Bytes>::operator()(const json& data) const {
    if (!data.is_string()) throw Error::invalidType("string", data.type_name());
    std::string rawData = data.get<std::string>();
    if (!Hex::isValid(rawData, true)) throw Error::invalidFormat(rawData);
    // EIP-1474 DATA is a whole number of bytes, so the payload after the "0x"
    // prefix must have an even number of hex digits. Generic Hex parsing keeps
    // left-padding a lone leading nibble for historical non-RPC callers; at the
    // RPC Data boundary that would silently change the requested bytes.
    if (((rawData.size() - 2) % 2) != 0) throw Error::invalidFormat(rawData);
    return Hex::toBytes(rawData);
  }

  bool Parser<bool>::operator()(const json& data) const {
    if (!data.is_boolean()) throw Error::invalidType("boolean", data.type_name());
    return data.get<bool>();
  }

  float Parser<float>::operator()(const json& data) const {
    if (!data.is_number()) throw Error::invalidType("number", data.type_name());
    return data.get<float>();
  }

  uint64_t Parser<uint64_t>::operator()(const json& data) const {
    if (data.is_number_unsigned()) return data.get<uint64_t>();
    if (!data.is_string()) throw Error::invalidType("string", data.type_name());
    auto value = data.get<std::string>();
    if (isHexQuantity(value)) {
      // The hex quantity check has no length bound; an oversized quantity must
      // surface as a declared parser error instead of an internal exception.
      try {
        return uint64_t(Hex(value).getUint());
      } catch (const std::overflow_error&) {
        throw Error(-32602, "Parsing error: hexadecimal quantity exceeds uint64");
      } catch (const std::length_error&) {
        throw Error(-32602, "Parsing error: hexadecimal quantity exceeds uint64");
      }
    }
    // Check if the string is a valid decimal number. Compare bytes directly so
    // every value is classified without the signed-char ctype precondition.
    if (value.empty()) throw Error::invalidFormat("empty string");
    for (const auto& c : value) {
      if (c < '0' || c > '9') throw Error::invalidFormat(value);
    }
    try {
      return std::stoull(value);
    } catch (const std::out_of_range&) {
      throw Error::invalidFormat(value);
    }
  }

  uint256_t Parser<uint256_t>::operator()(const json& data) const {
    // Numeric JSON values are not an accepted uint256 wire form. Reject them
    // through the declared parser error instead of requesting a string from a
    // number, which surfaced as a generic internal error.
    if (!data.is_string())
      throw Error::invalidType("string", data.type_name());

    auto value = data.get<std::string>();

    if (!isHexQuantity(value))
      throw Error::invalidFormat(value);

    try {
      return Hex(value).getUint();
    } catch (const std::length_error&) {
      throw Error::invalidFormat(value);
    }
  }
  
} // namespace jsonrpc

