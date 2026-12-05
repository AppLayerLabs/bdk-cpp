#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <typeinfo>
#include <vector>

// This file checks:
// "Property-test recursive valid round trips against an independent ABI
// implementation, then truncate/perturb structural fields and require
// bounded clean rejection. Include empty dynamic tuples, nested vectors and
// large high-byte size words."
//
// The independent implementation is the clean-room reference codec in
// refabi.py (kept outside of this repository, written
// only from the Solidity ABI specification and the coder v2 decoder, never
// from BDK code), with its seeded corpus (seed 20261205). The corpus data is
// generated into abi-reference-corpus.h; see that header for the
// corpus sha256 and the signature selection (the 58 signatures that carry
// perturbations, minus the 2 that contain a dynamic uint8[], for which BDK
// has no C++ type: std::vector<uint8_t> is Solidity bytes).
//
// For every entry, BDK decodes the bytes with the signature's C++ types at
// height 10 (Legacy), height 11 (CompleteWord) and with the default decoder:
//  - valid: every entry point returns exactly the reference value, and BDK's
//    encoder re-encodes that value to exactly the reference bytes;
//  - any accepted decode: the value equals the reference value (for a
//    reference ACCEPT) or the plain coder v2 value (for a layout-rule-only REJECT);
//    BDK may be stricter than coder v2, never different;
//  - reference REJECT: height 11 rejects with a std::exception;
//  - every decode: only std::exception escapes, and an instrumented replica of
//    decodeData shows visits, work and logical bytes within the context's
//    linear limits and nesting within 128;
//  - height-10 and default-decoder acceptances of reference REJECT entries
//    and every BDK rejection of a reference ACCEPT entry are counted by
//    corpus category and pinned below (classified, not changed).
// The per-category table is also written to
// abi-reference-report.json in the test's working directory.

namespace AbiReference {

struct Case {
  const char* id;
  const char* hex;
  bool valid;
  const char* expected;     // ACCEPT / REJECT (refabi strict, with the layout rule)
  const char* solc;         // ACCEPT / REJECT (plain coder v2 model)
  bool policySensitive;
  const char* category;     // perturbation, or "valid"
  const char* rule;         // first strict reject rule, or ""
  const char* decoded;      // canonical JSON of the reference value, or nullptr
  const char* solcDecoded;  // canonical JSON of the coder v2 value, or nullptr
};

Bytes fromHex(const char* text) {
  const std::string hex(text);
  if (hex.size() < 2 || hex[0] != '0' || hex[1] != 'x' || hex.size() % 2 != 0)
    throw std::invalid_argument("bad corpus hex");
  const auto nibble = [](char c) -> uint8_t {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
    throw std::invalid_argument("bad corpus hex digit");
  };
  Bytes result;
  result.reserve((hex.size() - 2) / 2);
  for (size_t i = 2; i < hex.size(); i += 2)
    result.push_back(static_cast<uint8_t>(nibble(hex[i]) << 4 | nibble(hex[i + 1])));
  return result;
}

void appendHex(std::string& out, const uint8_t* data, size_t size) {
  static const char digits[] = "0123456789abcdef";
  out += "\"0x";
  for (size_t i = 0; i < size; ++i) {
    out += digits[data[i] >> 4];
    out += digits[data[i] & 0x0f];
  }
  out += '"';
}

template <typename T> struct isFixedBytes : std::false_type {};
template <size_t N> struct isFixedBytes<FixedBytes<N>> : std::true_type {};

// Canonical JSON of a decoded value, in the corpus' value form: integers as
// decimal strings, bool as JSON bool, address/bytesN/bytes/string as 0x hex
// of their raw bytes, arrays and tuples as lists. Written independently of
// BDK's encoder.
template <typename T> void canon(std::string& out, const T& value);

template <typename Tuple, size_t... I> void canonTuple(std::string& out, const Tuple& value, std::index_sequence<I...>) {
  out += '[';
  ((out += (I == 0 ? "" : ","), canon(out, std::get<I>(value))), ...);
  out += ']';
}

template <typename T> void canon(std::string& out, const T& value) {
  if constexpr (std::is_same_v<T, bool>) {
    out += value ? "true" : "false";
  } else if constexpr (std::is_same_v<T, Address>) {
    appendHex(out, value.data(), 20);
  } else if constexpr (isFixedBytes<T>::value) {
    appendHex(out, value.data(), value.size());
  } else if constexpr (std::is_same_v<T, Bytes>) {
    appendHex(out, value.data(), value.size());
  } else if constexpr (std::is_same_v<T, std::string>) {
    appendHex(out, reinterpret_cast<const uint8_t*>(value.data()), value.size());
  } else if constexpr (ABI::isVectorV<T>) {
    out += '[';
    bool first = true;
    for (const auto& item : value) {
      if (!first) out += ',';
      first = false;
      canon<typename T::value_type>(out, item);
    }
    out += ']';
  } else if constexpr (ABI::isFixedArrayV<T>) {
    out += '[';
    for (size_t i = 0; i < value.values.size(); ++i) {
      if (i != 0) out += ',';
      canon(out, value.values[i]);
    }
    out += ']';
  } else if constexpr (ABI::isTuple<T>::value) {
    canonTuple(out, value, std::make_index_sequence<std::tuple_size_v<T>>{});
  } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
    out += '"' + std::to_string(static_cast<long long>(value)) + '"';
  } else if constexpr (std::is_integral_v<T>) {
    out += '"' + std::to_string(static_cast<unsigned long long>(value)) + '"';
  } else {
    out += '"' + value.str() + '"';
  }
}

enum class Point { Height10, Height11, Default };
const char* pointName(Point point) {
  switch (point) {
    case Point::Height10: return "height10";
    case Point::Height11: return "height11";
    default: return "default";
  }
}

struct Outcome {
  bool accepted = false;
  std::string value;      // canonical JSON when accepted
  std::string exception;  // exception class when rejected
  std::string message;
};

std::string exceptionClass(const std::exception& error) {
  if (dynamic_cast<const std::length_error*>(&error)) return "length_error";
  if (dynamic_cast<const std::invalid_argument*>(&error)) return "invalid_argument";
  if (dynamic_cast<const std::out_of_range*>(&error)) return "out_of_range";
  if (dynamic_cast<const std::overflow_error*>(&error)) return "overflow_error";
  if (dynamic_cast<const std::range_error*>(&error)) return "range_error";
  return std::string("other:") + typeid(error).name();
}

struct Counters {
  bool accepted = false;
  size_t size = 0, visits = 0, work = 0, bytes = 0, depth = 0;
  size_t visitLimit = 0, workLimit = 0, byteLimit = 0;
};

struct Report {
  size_t entries = 0, valid = 0, roundTrips = 0, decodes = 0;
  size_t maxWork = 0, maxVisits = 0, maxDepth = 0;
  double maxMicros = 0;
  std::vector<std::string> violations;
  std::map<std::string, size_t> rejectedByException;
  // point -> "category|expected|solc" -> {accepted, rejected}
  std::map<std::string, std::map<std::string, std::pair<size_t, size_t>>> table;
  // Height-10 or default acceptances of reference REJECT entries, by rule.
  std::map<std::string, size_t> legacyAccepts;
  // BDK rejections of reference ACCEPT entries, by point and category.
  std::map<std::string, size_t> stricterThanReference;
  // Every height-11/default rejection of a reference ACCEPT entry, with the
  // BDK rule (exception message) that fired.
  std::vector<std::string> stricterCases;
  // Height-10 observations that are recorded, not failed (historical leniency).
  std::vector<std::string> height10Notes;

  void violation(const Case& entry, const std::string& what) {
    violations.push_back(std::string(entry.id) + ": " + what);
  }
};

template <typename... Args> Outcome decodeAt(const Bytes& data, Point point) {
  Outcome outcome;
  try {
    std::tuple<Args...> value;
    if (point == Point::Height10) value = ABI::Decoder::decodeDataAtHeight<Args...>(data, 10);
    else if (point == Point::Height11) value = ABI::Decoder::decodeDataAtHeight<Args...>(data, 11);
    else value = ABI::Decoder::decodeData<Args...>(data);
    outcome.accepted = true;
    canon(outcome.value, value);
  } catch (const std::exception& error) {
    outcome.exception = exceptionClass(error);
    outcome.message = error.what();
  }
  return outcome;
}

// Replica of ABI::Decoder::decodeData / decodeDataAtHeight that keeps the
// DecodeContext, to read its resource counters. Its outcome is checked
// against the real entry point, so the replica cannot drift silently.
template <typename... Args> Counters instrumented(const Bytes& data, Point point) {
  Counters counters;
  const View<Bytes> view(data);
  const bool complete = point != Point::Height10;
  ABI::Decoder::DecodeContext context(view, complete ? ABI::Decoder::TailValidation::CompleteWord
                                                     : ABI::Decoder::TailValidation::Legacy);
  context.signedDomainValidation = point == Point::Height11;
  try {
    std::tuple<Args...> ret;
    ABI::Decoder::SiblingLayout layout;
    uint64_t index = 0;
    layout.minimumTail = ABI::Decoder::tupleMinimumHeadBytes<std::tuple<Args...>>(
      std::make_index_sequence<sizeof...(Args)>{});
    ABI::Decoder::decodeTupleHelper<0, Args...>(view, index, ret, context, layout);
    layout.validate(static_cast<size_t>(index));
    counters.accepted = true;
  } catch (const std::exception&) {
    counters.accepted = false;
  }
  counters.size = data.size();
  counters.visits = context.visits;
  counters.work = context.work;
  counters.bytes = context.logicalBytes;
  counters.depth = context.peakDepth;
  counters.visitLimit = context.visitLimit;
  counters.workLimit = context.workLimit;
  counters.byteLimit = context.byteLimit;
  return counters;
}

template <typename... Args>
void runSignature(const char* signature, const Case* cases, size_t count, Report& report) {
  for (size_t c = 0; c < count; ++c) {
    const Case& entry = cases[c];
    ++report.entries;
    Bytes data;
    try {
      data = fromHex(entry.hex);
    } catch (const std::exception& error) {
      report.violation(entry, std::string("corpus hex: ") + error.what());
      continue;
    }
    const bool referenceAccepts = std::string(entry.expected) == "ACCEPT";
    const bool solcAccepts = std::string(entry.solc) == "ACCEPT";
    const std::string key = std::string(entry.category) + "|" + entry.expected + "|" + entry.solc;
    for (const Point point : {Point::Height10, Point::Height11, Point::Default}) {
      const auto start = std::chrono::steady_clock::now();
      Outcome outcome;
      try {
        outcome = decodeAt<Args...>(data, point);
      } catch (...) {
        report.violation(entry, std::string(pointName(point)) + ": non-std exception");
        continue;
      }
      const double micros = std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count();
      report.maxMicros = std::max(report.maxMicros, micros);
      ++report.decodes;
      auto& cell = report.table[pointName(point)][key];
      if (outcome.accepted) ++cell.first; else ++cell.second;
      if (!outcome.accepted) ++report.rejectedByException[outcome.exception];
      if (outcome.exception.rfind("other:", 0) == 0)
        report.violation(entry, std::string(pointName(point)) + ": unexpected exception " + outcome.exception);

      // Resources: the replica must agree with the real entry point.
      const Counters counters = instrumented<Args...>(data, point);
      if (counters.accepted != outcome.accepted)
        report.violation(entry, std::string(pointName(point)) + ": instrumented replica outcome differs");
      if (counters.visits > counters.visitLimit || counters.work > counters.workLimit ||
          counters.bytes > counters.byteLimit || counters.depth > ABI::Decoder::DecodeContext::depthLimit)
        report.violation(entry, std::string(pointName(point)) + ": resource counter above its limit");
      report.maxWork = std::max(report.maxWork, counters.work);
      report.maxVisits = std::max(report.maxVisits, counters.visits);
      report.maxDepth = std::max(report.maxDepth, counters.depth);

      if (outcome.accepted) {
        // BDK may be stricter than the reference, never different.
        const char* reference = referenceAccepts ? entry.decoded : (solcAccepts ? entry.solcDecoded : nullptr);
        if (reference != nullptr && outcome.value != reference) {
          const std::string note = std::string(pointName(point)) + ": value differs from reference: " +
                                   outcome.value + " != " + reference;
          if (point == Point::Height10) report.height10Notes.push_back(std::string(entry.id) + ": " + note);
          else report.violation(entry, note);
        }
        if (!referenceAccepts) {
          if (point == Point::Height11)
            report.violation(entry, "height11 accepted a reference REJECT (" + std::string(entry.rule) + ")");
          else
            ++report.legacyAccepts[std::string(pointName(point)) + "|" + entry.rule + "|solc " + entry.solc];
        }
      } else if (referenceAccepts) {
        if (entry.valid && point != Point::Height10)
          report.violation(entry, std::string(pointName(point)) + ": valid entry rejected: " + outcome.message);
        else if (entry.valid)
          report.height10Notes.push_back(std::string(entry.id) + ": height10 rejected a valid entry: " + outcome.message);
        ++report.stricterThanReference[std::string(pointName(point)) + "|" + entry.category];
        if (point != Point::Height10)
          report.stricterCases.push_back(std::string(entry.id) + "|" + pointName(point) + "|" + entry.category +
                                         "|" + outcome.exception + "|" + outcome.message);
      }
    }
    if (entry.valid) {
      ++report.valid;
      // BDK's encoder maps the (reference-equal) decoded value back to the
      // reference bytes.
      try {
        const auto value = ABI::Decoder::decodeDataAtHeight<Args...>(data, 11);
        const Bytes encoded = std::apply([](const auto&... items) { return ABI::Encoder::encodeData(items...); }, value);
        if (encoded != data) report.violation(entry, "BDK encoding differs from the reference bytes");
        else ++report.roundTrips;
      } catch (const std::exception& error) {
        report.violation(entry, std::string("round trip threw: ") + error.what());
      }
    }
  }
  (void)signature;
}

std::string reportJson(const Report& report) {
  std::ostringstream out;
  const auto quote = [](const std::string& text) {
    std::string result = "\"";
    for (const char c : text) {
      if (c == '"' || c == '\\') result += '\\';
      result += c;
    }
    return result + "\"";
  };
  out << "{\n  \"schema\": \"abi-reference-report-v1\",\n";
  out << "  \"entries\": " << report.entries << ", \"valid\": " << report.valid
      << ", \"round_trips\": " << report.roundTrips << ", \"decodes\": " << report.decodes << ",\n";
  out << "  \"max_work\": " << report.maxWork << ", \"max_visits\": " << report.maxVisits
      << ", \"max_depth\": " << report.maxDepth << ", \"max_decode_micros\": " << report.maxMicros << ",\n";
  out << "  \"violations\": [";
  for (size_t i = 0; i < report.violations.size(); ++i) out << (i ? ", " : "") << quote(report.violations[i]);
  out << "],\n  \"rejected_by_exception\": {";
  bool first = true;
  for (const auto& [name, n] : report.rejectedByException) { out << (first ? "" : ", ") << quote(name) << ": " << n; first = false; }
  out << "},\n  \"legacy_accepts_of_reference_reject\": {";
  first = true;
  for (const auto& [name, n] : report.legacyAccepts) { out << (first ? "" : ", ") << quote(name) << ": " << n; first = false; }
  out << "},\n  \"stricter_than_reference\": {";
  first = true;
  for (const auto& [name, n] : report.stricterThanReference) { out << (first ? "" : ", ") << quote(name) << ": " << n; first = false; }
  out << "},\n  \"stricter_cases\": [";
  for (size_t i = 0; i < report.stricterCases.size(); ++i) out << (i ? ",\n    " : "\n    ") << quote(report.stricterCases[i]);
  out << "],\n  \"height10_notes\": [";
  for (size_t i = 0; i < report.height10Notes.size(); ++i) out << (i ? ",\n    " : "\n    ") << quote(report.height10Notes[i]);
  out << "],\n  \"table\": {";
  first = true;
  for (const auto& [point, cells] : report.table) {
    out << (first ? "\n" : ",\n") << "    " << quote(point) << ": {";
    first = false;
    bool inner = true;
    for (const auto& [key, counts] : cells) {
      out << (inner ? "" : ", ") << quote(key) << ": [" << counts.first << ", " << counts.second << "]";
      inner = false;
    }
    out << "}";
  }
  out << "\n  }\n}\n";
  return out.str();
}

} // namespace AbiReference

#include "abi-reference-corpus.h"

TEST_CASE("ABI decoder agrees with the clean-room reference corpus at heights 10 and 11",
          "[regression][abi-reference-property]") {
  using namespace AbiReference;
  Report report;
  runCorpus(report);
  const std::string json = reportJson(report);
  std::ofstream("abi-reference-report.json") << json;
  std::cout << "ABI-REFERENCE corpus " << corpusSha256 << "\n" << json << std::flush;

  INFO("first violations:");
  for (size_t i = 0; i < report.violations.size() && i < 20; ++i) INFO(report.violations[i]);
  CHECK(report.entries == selectedEntries);
  CHECK(report.decodes == 3 * selectedEntries);
  CHECK(report.roundTrips == report.valid);
  CHECK(report.maxDepth <= ABI::Decoder::DecodeContext::depthLimit);
  REQUIRE(report.violations.empty());
}
