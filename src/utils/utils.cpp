/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "utils.h"

#include "dynamicexception.h"
#include "uintconv.h"

#include <openssl/sha.h>

#include <ctime>
#include <limits>

std::mutex log_lock;
std::mutex debug_mutex;

void fail(const std::string& cl, std::string&& func, boost::beast::error_code ec, const char* what) {
  Logger::logToDebug(LogType::ERROR, cl, std::move(func), std::string("HTTP Fail ") + what + " : " + ec.message());
}

std::string Utils::getTestDumpPath() { return std::string("testdump"); }

void Utils::logToFile(std::string_view str) {
  // Lock to prevent multiple memory writes
  std::lock_guard lock(log_lock);
  std::ofstream log("log.txt", std::ios::app);
  log << str << std::endl;
  log.close();
}

Functor Utils::makeFunctor(std::string_view functionSignature) {
  Functor ret;
  // Create the hash
  Hash hash = Utils::sha3(View<Bytes>(reinterpret_cast<const uint8_t*>(functionSignature.data()), functionSignature.size()));
  // Copy the first 4 bytes of the hash to the value
  ret.value = UintConv::bytesToUint32(hash.view(0,4));
  return ret;
}

void Utils::safePrint(std::string_view str) {
  Log::safePrint(str);
}

void Utils::safePrintTest(std::string_view str) {
  Log::safePrintTest(str);
}

Hash Utils::sha3(const View<Bytes> input) {
  ethash_hash256 h = ethash_keccak256(input.data(), input.size());
  Hash ret;
  std::copy(reinterpret_cast<const Byte*>(h.bytes), reinterpret_cast<const Byte*>(h.bytes + 32), ret.begin());
  return ret;
}

Account::Account(const View<Bytes>& bytes) {
  if (bytes.size() < 73) throw DynamicException(std::string(__func__) + ": Invalid bytes size");
  this->balance = UintConv::bytesToUint256(bytes.subspan(0,32));
  this->nonce = UintConv::bytesToUint64(bytes.subspan(32,8));
  this->codeHash = Hash(bytes.subspan(40,32));
  if (bytes[72] > 2) throw DynamicException(std::string(__func__) + ": Invalid contract type");
  this->contractType = ContractType(bytes[72]);
}

Bytes Account::serialize() const {
  return Utils::makeBytes(bytes::join(
    UintConv::uint256ToBytes(this->balance),
    UintConv::uint64ToBytes(this->nonce),
    this->codeHash,
    UintConv::uint8ToBytes(char(this->contractType))
  ));
}

Bytes Utils::randBytes(const int& size) {
  if (size < 0) throw DynamicException("Utils::randBytes: size must be nonnegative");
  if (size == 0) return {};
  Bytes bytes(size, 0x00);
  if (RAND_bytes(bytes.data(), size) != 1) {
    throw DynamicException("Utils::randBytes: RAND_bytes failed");
  }
  return bytes;
}

json Utils::readConfigFile() {
  if (!std::filesystem::exists("config.json")) {
    SLOGINFO("No config file found, generating default");
    json config;
    config["rpcport"] = 8080;
    config["p2pport"] = 8081;
    config["seedNodes"] = {
      "127.0.0.1:8086", "127.0.0.1:8087", "127.0.0.1:8088", "127.0.0.1:8089"
    };
    std::ofstream configFile("config.json");
    configFile << config.dump(2);
    configFile.close();
  }
  std::ifstream configFile("config.json");
  json config = json::parse(configFile);
  return config;
}

void Utils::sha256(const Bytes& input, Hash& output) {
  SHA256(input.data(), input.size(), output.data());
}

Hash Utils::sha256(const Bytes& input) {
  Hash hash;
  SHA256(input.data(), input.size(), hash.data());
  return hash;
}

std::string Utils::getSignalName(int signum) {
  std::string n;
  if (signum == SIGINT) n = "SIGINT";
  else if (signum == SIGHUP) n = "SIGHUP";
  else if (signum == SIGTERM) n = "SIGTERM";
  else n = "Unknown signal";
  n += " (" + std::to_string(signum) + ")";
  return n;
}

View<Bytes> Utils::create_view_span(const Bytes& vec) {
  return View<Bytes>(vec.data(), vec.size());
}

View<Bytes> Utils::create_view_span(const Bytes& vec, size_t start, size_t size) {
  if (start + size > vec.size()) throw DynamicException("Invalid range for span");
  return View<Bytes>(vec.data() + start, size);
}

View<Bytes> Utils::create_view_span(const std::string_view str) {
  return View<Bytes>(reinterpret_cast<const uint8_t*>(str.data()), str.size());
}

View<Bytes> Utils::create_view_span(const std::string_view str, size_t start, size_t size) {
  if (start + size > str.size()) throw DynamicException("Invalid range for span");
  return View<Bytes>(reinterpret_cast<const uint8_t*>(str.data()) + start, size);
}

namespace {
  [[noreturn]] void throwTimestampParseError(const std::string& timestamp, const char* reason) {
    throw DynamicException("Invalid timestamp \"" + timestamp + "\": " + reason);
  }

  /// Parse exactly `count` ASCII decimal digits at `pos`.
  int parseTimestampDigits(const std::string& value, size_t pos, size_t count, const std::string& timestamp) {
    int result = 0;
    for (size_t i = 0; i < count; ++i) {
      const char c = value[pos + i];
      if (c < '0' || c > '9') throwTimestampParseError(timestamp, "non-digit in numeric field");
      result = result * 10 + (c - '0');
    }
    return result;
  }

  bool isLeapYear(int year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
  }

  int daysInMonth(int year, int month) {
    static constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && isLeapYear(year)) return 29;
    return days[month - 1];
  }
}

uint64_t Utils::stringToNanos(const std::string& timestamp) {
  // Parse the exact RFC 3339 / CometBFT timestamp shape accepted here:
  //   YYYY-MM-DDTHH:MM:SS[.fraction][Z]
  // Everything must be consumed: trailing garbage, partial fields, calendar
  // normalization, pre-epoch dates, more than 9 fractional digits and values
  // above the uint64 nanosecond range are rejected instead of being silently
  // truncated, normalized or wrapped.
  std::string timeStr = timestamp;
  if (!timeStr.empty() && timeStr.back() == 'Z') {
    timeStr.pop_back(); // Remove the optional trailing 'Z'
  }
  if (timeStr.size() < 19) throwTimestampParseError(timestamp, "timestamp too short");
  if (timeStr[4] != '-' || timeStr[7] != '-' || timeStr[10] != 'T'
      || timeStr[13] != ':' || timeStr[16] != ':') {
    throwTimestampParseError(timestamp, "invalid date/time separators");
  }

  const int year = parseTimestampDigits(timeStr, 0, 4, timestamp);
  const int month = parseTimestampDigits(timeStr, 5, 2, timestamp);
  const int day = parseTimestampDigits(timeStr, 8, 2, timestamp);
  const int hour = parseTimestampDigits(timeStr, 11, 2, timestamp);
  const int minute = parseTimestampDigits(timeStr, 14, 2, timestamp);
  const int second = parseTimestampDigits(timeStr, 17, 2, timestamp);

  if (month < 1 || month > 12) throwTimestampParseError(timestamp, "month out of range");
  if (day < 1 || day > daysInMonth(year, month)) throwTimestampParseError(timestamp, "day out of range");
  if (hour > 23) throwTimestampParseError(timestamp, "hour out of range");
  if (minute > 59) throwTimestampParseError(timestamp, "minute out of range");
  if (second > 59) throwTimestampParseError(timestamp, "second out of range");

  uint64_t fractionNanos = 0;
  if (timeStr.size() > 19) {
    if (timeStr[19] != '.') throwTimestampParseError(timestamp, "trailing garbage after seconds");
    const size_t fractionSize = timeStr.size() - 20;
    if (fractionSize == 0 || fractionSize > 9) {
      throwTimestampParseError(timestamp, "fraction must contain 1 to 9 digits");
    }
    for (size_t i = 0; i < fractionSize; ++i) {
      const char c = timeStr[20 + i];
      if (c < '0' || c > '9') throwTimestampParseError(timestamp, "non-digit in fractional part");
      fractionNanos = fractionNanos * 10 + static_cast<uint64_t>(c - '0');
    }
    for (size_t i = fractionSize; i < 9; ++i) fractionNanos *= 10; // Pad to nanoseconds
  }

  // Reject pre-epoch dates before converting the signed time_t to unsigned.
  if (year < 1970) throwTimestampParseError(timestamp, "pre-epoch timestamp");

  std::tm tm = {};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = day;
  tm.tm_hour = hour;
  tm.tm_min = minute;
  tm.tm_sec = second;
  const std::time_t seconds = timegm(&tm); // timegm interprets tm as UTC
  if (seconds < 0) throwTimestampParseError(timestamp, "timestamp before Unix epoch");
  const uint64_t secondsSinceEpoch = static_cast<uint64_t>(seconds);

  const uint64_t maxUint64 = std::numeric_limits<uint64_t>::max();
  if (secondsSinceEpoch > (maxUint64 - fractionNanos) / 1000000000ULL) {
    throwTimestampParseError(timestamp, "timestamp overflows uint64 nanoseconds");
  }
  return secondsSinceEpoch * 1000000000ULL + fractionNanos;
}

std::string Utils::nanosToString(uint64_t nanosecondsSinceEpoch) {
  // Converts nanoseconds since epoch to an ISO 8601 timestamp string
  // with nanosecond precision.
  // Extract whole seconds and the remaining nanoseconds.
  std::time_t seconds = nanosecondsSinceEpoch / 1000000000ULL;
  uint64_t ns = nanosecondsSinceEpoch % 1000000000ULL;
  // Convert seconds to UTC time.
  std::tm* utc_tm = std::gmtime(&seconds);
  if (!utc_tm) {
    throw DynamicException("gmtime failed");
  }
  // Format the date and time.
  std::ostringstream oss;
  oss << std::put_time(utc_tm, "%Y-%m-%dT%H:%M:%S");
  // Append the fractional part with 9 digits.
  oss << "." << std::setw(9) << std::setfill('0') << ns << "Z";
  return oss.str();
}

json Utils::readJson(const std::string& jsonFile) {
  if (!std::filesystem::exists(jsonFile)) {
    throw DynamicException("Cannot read JSON file (not found): " + jsonFile);
  }
  std::ifstream i(jsonFile);
  json jsonObj;
  i >> jsonObj;
  i.close();
  return jsonObj;
}
