/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "jsonabi.h"

namespace {
  /**
   * Extract the array suffixes at the end of a type string, left-to-right.
   * Both the historical dynamic "[]" spelling and the explicit fixed "T[N]"
   * spelling are recognised, e.g. "(uint256,address)[][2]" -> {"[]", "[2]"}.
   * An empty result means the type is not an array. A bracketed suffix that is
   * neither empty nor an all-digit run (e.g. "[x]") is not an array suffix.
   */
  std::vector<std::string> trailingArraySuffixes(const std::string& type) {
    std::vector<std::string> suffixes;
    std::size_t end = type.size();
    while (end > 0 && type[end - 1] == ']') {
      const std::size_t open = type.rfind('[', end - 1);
      if (open == std::string::npos || open + 1 > end - 1) break;
      const std::string inner = type.substr(open + 1, end - open - 2);
      if (!inner.empty() && inner.find_first_not_of("0123456789") != std::string::npos) break;
      suffixes.insert(suffixes.begin(), type.substr(open, end - open));
      end = open;
    }
    return suffixes;
  }

  /// Only the new fixed-dimension tuple nodes add internalType metadata.
  bool hasFixedArraySuffix(const std::string& type) {
    for (const auto& suffix : trailingArraySuffixes(type))
      if (suffix.size() > 2) return true;
    return false;
  }

  /// Total length of the trailing array suffixes of a type string.
  std::size_t trailingArraySuffixLength(const std::string& type) {
    std::size_t length = 0;
    for (const auto& suffix : trailingArraySuffixes(type)) length += suffix.size();
    return length;
  }
}

bool JsonAbi::isTuple(const std::string& type) {
  // Tuples are always as "(type1,type2,...)" optionally followed by array
  // suffixes: "(type1,type2,...)[]", "(type1,type2,...)[2]", "(type1,type2,...)[][2]", ...
  const std::size_t suffixLength = trailingArraySuffixLength(type);
  if (type.size() <= suffixLength + 1) return false;
  return type[0] == '(' && type[type.size() - suffixLength - 1] == ')';
}

bool JsonAbi::isArray(const std::string& type) {
  // Arrays are "type...[]" (dynamic) or "type...[N]" (explicit fixed size).
  return !trailingArraySuffixes(type).empty();
}

uint64_t JsonAbi::countTupleArrays(const std::string& type) {
  // Count trailing dimensions while leaving room for the historical minimum
  // two-character tuple body. Short malformed strings such as "][]" stay zero.
  const auto suffixes = trailingArraySuffixes(type);
  std::size_t remaining = type.size();
  uint64_t count = 0;
  for (auto it = suffixes.rbegin(); it != suffixes.rend(); ++it) {
    if (remaining - it->size() < 2) break;
    remaining -= it->size();
    ++count;
  }
  return count;
}

std::vector<std::string> JsonAbi::getTupleTypes(const std::string& type) {
  // Tuples are always as "(type1,type2,...)" - don't forget to remove "(...)" and "[]..." if it's an array.
  // Vector will return "type1", "type2", ...
  std::vector<std::string> types;
  // A zero-field tuple "()" has no components: return an empty vector instead of
  // fabricating a single empty type string.
  if (type.size() < 2) return types;
  std::string tupleString = type.substr(1); // Skip "("
  // If array, delete the trailing array suffixes ("[]", "[N]", "[][2]", ...).
  tupleString = tupleString.substr(0, tupleString.size() - trailingArraySuffixLength(type));
  tupleString = tupleString.substr(0, tupleString.size() - 1); // Remove ")"
  if (tupleString.empty()) return types; // "()" -> zero components.
  std::string tmp;
  uint16_t tupleCounter = 0; // We need to check if we're inside a tuple, so we don't split on "," inside "(...)".
  for (const char& c : tupleString) {
    if (c == '(') ++tupleCounter;
    if (c == ')') --tupleCounter;
    if (c == ',' && !tupleCounter) {
      types.push_back(tmp);
      tmp = "";
    } else {
      if (c != ' ') tmp += c; // Prevent e.g. "(int, double)" second type coming out as " double" with the space in it
    }
  }
  // Push the last type and return.
  types.push_back(tmp);
  return types;
}

json JsonAbi::handleTupleComponents(const std::vector<std::string>& tupleTypes) {
  json obj = json::array();
  for (const auto& type : tupleTypes) {
    json compObj = json::object();
    // Handle any type that is not a tuple.
    if (!JsonAbi::isTuple(type)) {
      compObj["internalType"] = type;
      compObj["type"] = type;
      obj.push_back(compObj);
      continue;
    }
    // Handle the tuple type.
    compObj["components"] = JsonAbi::handleTupleComponents(JsonAbi::getTupleTypes(type));
    if (hasFixedArraySuffix(type)) compObj["internalType"] = type;
    if (!JsonAbi::isArray(type)) {
      // Type is not an array
      compObj["type"] = "tuple";
      obj.push_back(compObj);
      continue;
    }
    // Type is an array - check how many nested arrays we have (tuple[], tuple[][], tuple[][][], etc..)
    std::string arrayType = "tuple";
    for (const auto& suffix : trailingArraySuffixes(type)) arrayType += suffix;
    compObj["type"] = arrayType;
    obj.push_back(compObj);
  }
  return obj;
}

json JsonAbi::parseMethodInput(const std::vector<std::pair<std::string,std::string>>& inputDesc) {
  json obj = json::array();
  for (const auto& input : inputDesc) {
    const auto& [type, name] = input;
    json inObj = json::object();
    // Handle any type that is not a tuple.
    if (!JsonAbi::isTuple(type)) {
      inObj["internalType"] = type;
      inObj["name"] = name;
      inObj["type"] = type;
      obj.push_back(inObj);
      continue;
    }
    // Handle the tuple type.
    inObj["components"] = JsonAbi::handleTupleComponents(JsonAbi::getTupleTypes(type));
    if (hasFixedArraySuffix(type)) inObj["internalType"] = type;
    inObj["name"] = name;
    if (!JsonAbi::isArray(type)) {
      // Type is not an array
      inObj["type"] = "tuple";
      obj.push_back(inObj);
      continue;
    }
    // Type is an array - check how many nested arrays we have (tuple[], tuple[][], tuple[][][], etc..)
    std::string arrayType = "tuple";
    for (const auto& suffix : trailingArraySuffixes(type)) arrayType += suffix;
    inObj["type"] = arrayType;
    obj.push_back(inObj);
  }
  return obj;
}

json JsonAbi::parseMethodOutput(const std::vector<std::string>& outputDesc) {
  json obj = json::array();
  if (outputDesc.size() == 1 && outputDesc[0] == "") return obj;
  for (const auto& output : outputDesc) {
    json outObj = json::object();
    // Handle any type that is not a tuple.
    if (!JsonAbi::isTuple(output)) {
      outObj["internalType"] = output;
      outObj["name"] = "";
      outObj["type"] = output;
      obj.push_back(outObj);
      continue;
    }
    // Handle the tuple type.
    outObj["components"] = JsonAbi::handleTupleComponents(JsonAbi::getTupleTypes(output));
    if (hasFixedArraySuffix(output)) outObj["internalType"] = output;
    if (!JsonAbi::isArray(output)) {
      // Type is not an array
      outObj["type"] = "tuple";
      obj.push_back(outObj);
      continue;
    }
    // Type is an array - check how many nested arrays we have (tuple[], tuple[][], tuple[][][], etc..)
    std::string arrayType = "tuple";
    for (const auto& suffix : trailingArraySuffixes(output)) arrayType += suffix;
    outObj["type"] = arrayType;
    obj.push_back(outObj);
  }
  return obj;
}

json JsonAbi::parseEventArgs(const std::vector<std::tuple<std::string, std::string, bool>>& args) {
  json obj = json::array();
  for (const auto& arg : args) {
    const auto& [type, name, indexed] = arg;
    json inObj = json::object();
    // Handle any type that is not a tuple.
    if (!JsonAbi::isTuple(type)) {
      inObj["indexed"] = indexed;
      inObj["internalType"] = type;
      inObj["name"] = name;
      inObj["type"] = type;
      obj.push_back(inObj);
      continue;
    }
    // Handle the tuple type.
    inObj["components"] = JsonAbi::handleTupleComponents(JsonAbi::getTupleTypes(type));
    inObj["indexed"] = indexed;
    if (hasFixedArraySuffix(type)) inObj["internalType"] = type;
    inObj["name"] = name;
    if (!JsonAbi::isArray(type)) {
      // Type is not an array
      inObj["type"] = "tuple";
      obj.push_back(inObj);
      continue;
    }
    // Type is an array - check how many nested arrays we have (tuple[], tuple[][], tuple[][][], etc..)
    std::string arrayType = "tuple";
    for (const auto& suffix : trailingArraySuffixes(type)) arrayType += suffix;
    inObj["type"] = arrayType;
    obj.push_back(inObj);
  }
  return obj;
}

json JsonAbi::methodToJSON(const ABI::MethodDescription& desc) {
  json obj = json::object();
  obj["inputs"] = JsonAbi::parseMethodInput(desc.inputs);
  obj["name"] = desc.name;
  obj["outputs"] = JsonAbi::parseMethodOutput(desc.outputs);
  switch (desc.stateMutability) {
    case FunctionTypes::View: obj["stateMutability"] = "view"; break;
    case FunctionTypes::NonPayable: obj["stateMutability"] = "nonpayable"; break;
    case FunctionTypes::Payable: obj["stateMutability"] = "payable"; break;
  }
  obj["type"] = desc.type;
  return obj;
}

json JsonAbi::eventToJSON(const ABI::EventDescription& desc) {
  json obj = json::object();
  obj["anonymous"] = desc.anonymous;
  obj["inputs"] = JsonAbi::parseEventArgs(desc.args);
  obj["name"] = desc.name;
  obj["type"] = "event";
  return obj;
}

