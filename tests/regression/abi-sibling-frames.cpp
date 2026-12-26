#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

// Sibling dynamic
// element frames inside an explicit ABI::FixedArray, including a historical
// std::array element that FixedArray normalizes to a counted T[] body.
// Every decoder input below is written from literal 32-byte words; no ABI
// encoder constructs a fixture. Height 10 is the last legacy height and its
// historical results and accounting must stay unchanged; height 11 rejects
// two element frames that claim some of the same bytes unless they are the
// same frame (an exact shared-tail alias).

namespace {

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i)
    result[31 - i] = static_cast<uint8_t>(value >> (8 * i));
  return result;
}

// A left-aligned string data word.
Bytes chars(const std::string& value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < value.size(); ++i) result[i] = static_cast<uint8_t>(value[i]);
  return result;
}

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) result.insert(result.end(), part.begin(), part.end());
  return result;
}

std::string text(const Bytes& data) { return std::string(data.begin(), data.end()); }

using Pair = std::tuple<uint256_t, std::string>;
using Pairs = ABI::FixedArray<Pair, 2>;
using Pairs3 = ABI::FixedArray<Pair, 3>;
using Strings = ABI::FixedArray<std::string, 2>;
using Empty = ABI::FixedArray<std::string, 0>;
using Empties = ABI::FixedArray<Empty, 2>;
using Empties3 = ABI::FixedArray<Empty, 3>;
using StaticEmpty = ABI::FixedArray<uint256_t, 0>;
using One = ABI::FixedArray<std::string, 1>;
using Ones = ABI::FixedArray<One, 2>;
using NestedStrings = ABI::FixedArray<Strings, 1>;
using StringsPair = ABI::FixedArray<Strings, 2>;
using LegacyStrings = std::array<std::string, 2>;
using WrappedLegacy = ABI::FixedArray<LegacyStrings, 1>;
using Validation = ABI::Decoder::TailValidation;

template <typename T> T at(const Bytes& data, int64_t height) {
  return std::get<0>(ABI::Decoder::decodeDataAtHeight<T>(data, height));
}

template <typename T> void rejectsFrom11(const Bytes& data) {
  REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<T>(data, 11)), std::length_error);
  REQUIRE_THROWS_AS((ABI::Decoder::decodeData<T>(data)), std::length_error);
}

// FixedArray<(uint256,string),2>. Root word 0 points to the array body at
// byte 32; body-relative offsets select four-word tuple frames
// (scalar, tuple-relative string offset, length, data).
Bytes pairsCanonical() {
  return concat({word(0x20), word(0x40), word(0xc0),
                 word(7), word(0x40), word(1), chars("A"),
                 word(8), word(0x40), word(1), chars("B")});
}

// Overlapping pairs: element 1 starts at root byte 160, inside
// element 0's frame [96,224); element 1's frame is [160,288).
Bytes pairsOverlap() {
  return concat({word(0x20), word(0x40), word(0x80),
                 word(7), word(0x40), word(1), word(0x40),
                 word(8), word(0x40), word(1), chars("B")});
}

Bytes pairsOverlapSwapped() {
  return concat({word(0x20), word(0x80), word(0x40),
                 word(7), word(0x40), word(1), word(0x40),
                 word(8), word(0x40), word(1), chars("B")});
}

Bytes pairsReversed() {
  return concat({word(0x20), word(0xc0), word(0x40),
                 word(7), word(0x40), word(1), chars("A"),
                 word(8), word(0x40), word(1), chars("B")});
}

Bytes pairsAlias() {
  return concat({word(0x20), word(0x40), word(0x40),
                 word(7), word(0x40), word(1), chars("A")});
}

// Three elements: 0 and 2 alias one frame at root 128, element 1 follows it.
Bytes pairs3AliasAndOrder() {
  return concat({word(0x20), word(0x60), word(0xe0), word(0x60),
                 word(7), word(0x40), word(1), chars("A"),
                 word(8), word(0x40), word(1), chars("B")});
}

// FixedArray<string,2> literals. Body starts at root byte 32.
Bytes stringsCanonical() {
  return concat({word(0x20), word(0x40), word(0x80),
                 word(1), chars("A"), word(2), chars("BC")});
}

Bytes stringsReversed() {
  return concat({word(0x20), word(0x80), word(0x40),
                 word(1), chars("A"), word(2), chars("BC")});
}

Bytes stringsAlias() {
  return concat({word(0x20), word(0x40), word(0x40), word(1), chars("A")});
}

// An unused zero word between two disjoint element frames.
Bytes stringsGap() {
  return concat({word(0x20), word(0x40), word(0xa0),
                 word(1), chars("A"), word(0), word(2), chars("BC")});
}

// Element 0 is a 64-byte string at root [96,192). Element 1 starts at root
// 128, inside it, and reads its first data word as a 32-byte length; its frame
// [128,192) shares element 0's end.
Bytes stringsContained() {
  return concat({word(0x20), word(0x40), word(0x60),
                 word(64), word(32), chars("Z")});
}

Bytes stringsContainedSwapped() {
  return concat({word(0x20), word(0x60), word(0x40),
                 word(64), word(32), chars("Z")});
}

std::string containedOuter() { return text(concat({word(32), chars("Z")})); }
std::string containedInner() { return text(chars("Z")); }

} // namespace

TEST_CASE("FixedArray tuple siblings reject partial frame overlap only from height 11",
          "[regression][abi-sibling-frames]") {
  SECTION("canonical, reversed and exactly aliased tuple frames decode at heights 10 and 11") {
    const Pairs canonical{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}};
    const Pairs reversed{Pair{uint256_t(8), "B"}, Pair{uint256_t(7), "A"}};
    const Pairs aliased{Pair{uint256_t(7), "A"}, Pair{uint256_t(7), "A"}};
    const Pairs3 mixed{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}, Pair{uint256_t(7), "A"}};
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<Pairs>(pairsCanonical(), height) == canonical);
      REQUIRE(at<Pairs>(pairsReversed(), height) == reversed);
      REQUIRE(at<Pairs>(pairsAlias(), height) == aliased);
      REQUIRE(at<Pairs3>(pairs3AliasAndOrder(), height) == mixed);
    }
  }
  SECTION("a later element starting inside an earlier tuple frame") {
    const Pairs historical{Pair{uint256_t(7), std::string(1, '\0')},
                           Pair{uint256_t(1), std::string(8, '\0')}};
    REQUIRE(at<Pairs>(pairsOverlap(), 10) == historical);
    rejectsFrom11<Pairs>(pairsOverlap());
  }
  SECTION("an earlier element starting inside a later tuple frame") {
    const Pairs historical{Pair{uint256_t(1), std::string(8, '\0')},
                           Pair{uint256_t(7), std::string(1, '\0')}};
    REQUIRE(at<Pairs>(pairsOverlapSwapped(), 10) == historical);
    rejectsFrom11<Pairs>(pairsOverlapSwapped());
  }
}

TEST_CASE("FixedArray string siblings reject contained frames only from height 11",
          "[regression][abi-sibling-frames]") {
  SECTION("canonical, reversed, aliased and gapped string frames decode at heights 10 and 11") {
    const Strings canonical{"A", "BC"};
    const Strings reversed{"BC", "A"};
    const Strings aliased{"A", "A"};
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<Strings>(stringsCanonical(), height) == canonical);
      REQUIRE(at<Strings>(stringsReversed(), height) == reversed);
      REQUIRE(at<Strings>(stringsAlias(), height) == aliased);
      REQUIRE(at<Strings>(stringsGap(), height) == canonical);
    }
  }
  SECTION("a frame contained in its sibling and sharing its end") {
    const Strings historical{containedOuter(), containedInner()};
    REQUIRE(at<Strings>(stringsContained(), 10) == historical);
    rejectsFrom11<Strings>(stringsContained());
  }
  SECTION("the same containment with the element order reversed") {
    const Strings historical{containedInner(), containedOuter()};
    REQUIRE(at<Strings>(stringsContainedSwapped(), 10) == historical);
    rejectsFrom11<Strings>(stringsContainedSwapped());
  }
}

TEST_CASE("Zero-extent and zero-width FixedArray children stay valid at heights 10 and 11",
          "[regression][abi-sibling-frames]") {
  const Empty empty{};
  const Empties empties{};
  const Empties3 empties3{};
  const StaticEmpty staticEmpty{};
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    // Both zero-byte children point to the frame end.
    REQUIRE(at<Empties>(concat({word(0x20), word(0x40), word(0x40)}), height) == empties);
    // Distinct zero-byte children, one at a following unused word.
    REQUIRE(at<Empties>(concat({word(0x20), word(0x40), word(0x60), word(0)}), height) == empties);
    REQUIRE(at<Empties3>(concat({word(0x20), word(0x60), word(0x60), word(0x60)}), height) == empties3);
    REQUIRE(at<Empty>(word(0x20), height) == empty);
    REQUIRE(at<StaticEmpty>(Bytes{}, height) == staticEmpty);
    // A zero-byte child may still not point into the offset head.
    REQUIRE_THROWS_AS((ABI::Decoder::decodeDataAtHeight<Empties>(
      concat({word(0x20), word(0x20), word(0x40)}), height)), std::length_error);
  }
}

TEST_CASE("Nested FixedArray frames reject overlap at each level from height 11",
          "[regression][abi-sibling-frames]") {
  const Strings abbc{"A", "BC"};
  const Strings deef{"D", "EF"};
  SECTION("nested canonical, reversed and aliased inner arrays decode at heights 10 and 11") {
    // Outer body at 32; inner arrays at body offsets 0x40 and 0x100, each six words.
    const Bytes canonicalWire = concat({word(0x20), word(0x40), word(0x100),
      word(0x40), word(0x80), word(1), chars("A"), word(2), chars("BC"),
      word(0x40), word(0x80), word(1), chars("D"), word(2), chars("EF")});
    const Bytes reversedWire = concat({word(0x20), word(0x100), word(0x40),
      word(0x40), word(0x80), word(1), chars("A"), word(2), chars("BC"),
      word(0x40), word(0x80), word(1), chars("D"), word(2), chars("EF")});
    const Bytes aliasWire = concat({word(0x20), word(0x40), word(0x40),
      word(0x40), word(0x80), word(1), chars("A"), word(2), chars("BC")});
    const StringsPair canonical{abbc, deef};
    const StringsPair reversed{deef, abbc};
    const StringsPair aliased{abbc, abbc};
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<StringsPair>(canonicalWire, height) == canonical);
      REQUIRE(at<StringsPair>(reversedWire, height) == reversed);
      REQUIRE(at<StringsPair>(aliasWire, height) == aliased);
    }
  }
  SECTION("contained string frames inside one nested inner array") {
    const Bytes wire = concat({word(0x20), word(0x20), word(0x40), word(0x60),
                               word(64), word(32), chars("Z")});
    const NestedStrings historical{Strings{containedOuter(), containedInner()}};
    REQUIRE(at<NestedStrings>(wire, 10) == historical);
    rejectsFrom11<NestedStrings>(wire);
  }
  SECTION("an outer inner-array frame contained in its sibling inner-array frame") {
    // Inner array 0 at root 96: offset word, then a 64-byte string at 128.
    // Inner array 1 starts at root 128 and reads that length word as its own
    // offset; its empty string length is the final word. Each inner array is
    // individually valid, but frame [128,224) lies inside [96,224).
    const Bytes wire = concat({word(0x20), word(0x40), word(0x60),
                               word(0x20), word(64), chars("Q"), word(0)});
    const Ones historical{One{text(concat({chars("Q"), word(0)}))}, One{std::string()}};
    REQUIRE(at<Ones>(wire, 10) == historical);
    rejectsFrom11<Ones>(wire);
  }
}

TEST_CASE("Legacy std::array inside FixedArray rejects sibling overlap from height 11",
          "[regression][abi-sibling-frames]") {
  // FixedArray<std::array<string,2>,1>: root -> body at 32, body offset 0x20
  // -> counted T[] at root 64, count 2, element offsets relative to root 96.
  SECTION("canonical, reversed and aliased counted elements decode at heights 10 and 11") {
    const Bytes canonicalWire = concat({word(0x20), word(0x20), word(2), word(0x40), word(0x80),
                                        word(1), chars("A"), word(2), chars("BC")});
    const Bytes reversedWire = concat({word(0x20), word(0x20), word(2), word(0x80), word(0x40),
                                       word(1), chars("A"), word(2), chars("BC")});
    const Bytes aliasWire = concat({word(0x20), word(0x20), word(2), word(0x40), word(0x40),
                                    word(1), chars("A")});
    const WrappedLegacy canonical{LegacyStrings{"A", "BC"}};
    const WrappedLegacy reversed{LegacyStrings{"BC", "A"}};
    const WrappedLegacy aliased{LegacyStrings{"A", "A"}};
    for (const int64_t height : {int64_t(10), int64_t(11)}) {
      INFO("height " << height);
      REQUIRE(at<WrappedLegacy>(canonicalWire, height) == canonical);
      REQUIRE(at<WrappedLegacy>(reversedWire, height) == reversed);
      REQUIRE(at<WrappedLegacy>(aliasWire, height) == aliased);
    }
  }
  SECTION("a counted element frame contained in its sibling") {
    const Bytes wire = concat({word(0x20), word(0x20), word(2), word(0x40), word(0x60),
                               word(64), word(32), chars("Z")});
    const WrappedLegacy historical{LegacyStrings{containedOuter(), containedInner()}};
    REQUIRE(at<WrappedLegacy>(wire, 10) == historical);
    rejectsFrom11<WrappedLegacy>(wire);
  }
}

namespace {

struct Counters {
  size_t work;
  size_t visits;
  size_t bytes;
  size_t peak;
};

// Decode one FixedArray value through the shared decoder entry point with an
// explicit legacy (height 10) or complete-word (height 11) context, and return
// the context's cumulative visit, work and logical-byte charges.
template <typename T>
Counters charges(const Bytes& data, Validation validation, const T& expected) {
  const View<Bytes> view(data);
  ABI::Decoder::DecodeContext context(view, validation);
  uint64_t cursor = 0;
  REQUIRE(ABI::Decoder::decodeValue<T>(view, cursor, context) == expected);
  REQUIRE(cursor == 32);
  REQUIRE(context.depth == 0);
  return Counters{context.work, context.visits, context.logicalBytes, context.peakDepth};
}

void requireCharges(const Counters& actual, size_t work, size_t visits, size_t bytes, size_t peak) {
  CHECK(actual.work == work);
  CHECK(actual.visits == visits);
  CHECK(actual.bytes == bytes);
  CHECK(actual.peak == peak);
}

} // namespace

TEST_CASE("FixedArray decode charges stay identical at heights 10 and 11",
          "[regression][abi-sibling-frames]") {
  // Expected charges follow the decoder's existing rules: each decodeValue
  // visit charges one visit and one work unit; each structural word read one
  // work unit; each scalar one work unit and 32 logical bytes; each string
  // copy one work unit per started data word and its length in bytes; and
  // each offset-addressed FixedArray body charges 32 logical bytes per head.
  // An extra structural read in the FixedArray element loop would add one
  // work unit per element at both heights.
  const Strings strings{"A", "BC"};
  const Pairs pairs{Pair{uint256_t(7), "A"}, Pair{uint256_t(8), "B"}};
  for (const Validation validation : {Validation::Legacy, Validation::CompleteWord}) {
    INFO("complete-word validation " << (validation == Validation::CompleteWord));
    requireCharges(charges<Strings>(stringsCanonical(), validation, strings), 12, 3, 67, 2);
    requireCharges(charges<Pairs>(pairsCanonical(), validation, pairs), 22, 7, 130, 3);
    requireCharges(charges<WrappedLegacy>(
      concat({word(0x20), word(0x20), word(2), word(0x40), word(0x80),
              word(1), chars("A"), word(2), chars("BC")}),
      validation, WrappedLegacy{LegacyStrings{"A", "BC"}}), 16, 4, 99, 3);
  }
  // Historical acceptance of overlapping siblings is charged exactly as before.
  const Pairs historicalPairs{Pair{uint256_t(7), std::string(1, '\0')},
                              Pair{uint256_t(1), std::string(8, '\0')}};
  requireCharges(charges<Pairs>(pairsOverlap(), Validation::Legacy, historicalPairs), 22, 7, 137, 3);
  const Strings historicalStrings{containedOuter(), containedInner()};
  requireCharges(charges<Strings>(stringsContained(), Validation::Legacy, historicalStrings), 13, 3, 160, 2);
}

namespace {

class SiblingFrameProbe final : public DynamicContract {
public:
  SiblingFrameProbe() : DynamicContract("AbiSiblingFrameProbe", Address{}, Address{}, 1) {
    registerMemberFunctions(std::make_tuple(
      "inspect", &SiblingFrameProbe::inspect, FunctionTypes::NonPayable, this));
  }

  uint64_t inspect(const Strings& values) {
    ++invocations;
    lastLength = values.values[0].size() + values.values[1].size();
    return lastLength;
  }

  uint64_t invocations = 0;
  uint64_t lastLength = 0;
};

} // namespace

TEST_CASE("Native FixedArray dispatch keeps height 10 and rejects sibling overlap at 11 before invocation",
          "[regression][abi-sibling-frames]") {
  const BytesArr<4> selector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<Strings>("inspect").value);
  const auto calldata = [&](const Bytes& args) {
    Bytes input(selector.begin(), selector.end());
    input.insert(input.end(), args.begin(), args.end());
    return input;
  };
  const Bytes valid = calldata(stringsCanonical());
  const Bytes aliased = calldata(stringsAlias());
  const Bytes contained = calldata(stringsContained());

  const auto root = SDKTestSuite::createTestDumpPath("abi-sibling-frames");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    INFO("height " << height);
    auto context = ExecutionContext::Builder()
      .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
      .blockGasLimit(1'000'000).blockNumber(height).blockTimestamp(height).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    SiblingFrameProbe probe;
    const auto invoke = [&](const Bytes& input) {
      evmc_message message{};
      message.input_data = input.data();
      message.input_size = input.size();
      message.gas = 1'000'000;
      return probe.evmEthCall(message, &host);
    };
    REQUIRE(invoke(valid) == ABI::Encoder::encodeData(uint64_t(3)));
    REQUIRE(invoke(aliased) == ABI::Encoder::encodeData(uint64_t(2)));
    REQUIRE(probe.invocations == 2);
    if (height == 10) {
      REQUIRE(invoke(contained) == ABI::Encoder::encodeData(uint64_t(96)));
      REQUIRE(probe.invocations == 3);
      REQUIRE(probe.lastLength == 96);
    } else {
      REQUIRE_THROWS_AS(invoke(contained), std::length_error);
      REQUIRE(probe.invocations == 2); // The member function never ran.
      REQUIRE(probe.lastLength == 2);
    }
  }
}
