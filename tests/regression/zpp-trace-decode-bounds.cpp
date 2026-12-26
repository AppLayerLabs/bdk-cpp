/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

// Storage does not expose blocksDb_ publicly, and this exact source has to
// compile against both the unpatched baseline and the current code. Relaxing
// only the access specifiers of Storage does not change layout, mangling or
// runtime behaviour. Dependencies of core/storage.h are included normally
// first so that only Storage itself is affected.
#include "utils/db.h"
#include "utils/randomgen.h"
#include "utils/safehash.h"
#include "utils/options.h"
#include "utils/eventsdb.h"
#include "contract/calltracer.h"
#include "contract/event.h"
#define private public
#include "core/storage.h"
#undef private
#include "core/blockchain.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"

#include "contract/trace/call.h"

#include "bytes/hex.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../sdktestsuite.hpp"

// Regression oracle for the bounds of the call trace decoder.
//
// The oracle is split into several independent TEST_CASEs that share the same
// Catch2 tag. The unpatched baseline aborts a single monolithic TEST_CASE at
// the first malformed record, which would hide the remaining categories; with
// one TEST_CASE per category every regression check is executed. Each
// record is writer-produced first and then mutated only in the requested
// field, so no zpp field offset is ever hardcoded: offsets are located
// differentially by comparing two writer outputs that differ in one field.
namespace zpp_trace_decode_bounds {

struct OfflineChain : Blockchain {
  explicit OfflineChain(const std::string& path)
    : Blockchain(SDKTestSuite::getOptionsForTest(path),
                 "zpp-trace-decode-bounds") {}
  Storage& testStorage() { return this->storage(); }
  void cacheBlockForTest(std::shared_ptr<const FinalizedBlock> block) {
    this->fbCache_.insert(std::move(block));
  }
};

// Deliberately small, fully deterministic writer-produced record. Only the
// requested field is varied between two variants so that the first differing
// byte is exactly the start of that field's zpp length/count prefix.
trace::Call makeTrace(
  const Address& from,
  std::size_t inputSize,
  std::size_t outputSize,
  std::size_t childCount,
  trace::CallType type = trace::CallType::CALL,
  trace::CallStatus status = trace::CallStatus::SUCCEEDED) {
  trace::Call call{};
  call.type = type;
  call.status = status;
  call.from = from;
  call.to = from;
  call.gas = 21000;
  call.gasUsed = 20000;
  call.input = Bytes(inputSize);
  call.output = Bytes(outputSize);

  for (std::size_t i = 0; i < childCount; ++i) {
    trace::Call child{};
    child.type = trace::CallType::STATICCALL;
    child.status = trace::CallStatus::EXECUTION_REVERTED;
    child.from = from;
    child.to = from;
    child.gas = 5000;
    child.gasUsed = 4000;
    child.input = Bytes(1024);
    call.calls.push_back(std::move(child));
  }
  return call;
}

Bytes serializeTrace(const trace::Call& call) {
  Bytes blob;
  zpp::bits::out out(blob);
  out(call).or_throw();
  return blob;
}

// First index at which two same-shaped writer outputs differ. For two records
// that differ only in one field, this is the first byte of that field's zpp
// size/count prefix (zpp's default size type is a 4-byte std::uint32_t).
std::size_t firstDifference(const Bytes& a, const Bytes& b) {
  const std::size_t common = a.size() < b.size() ? a.size() : b.size();
  for (std::size_t i = 0; i < common; ++i) {
    if (a[i] != b[i]) return i;
  }
  return common;
}

void writeU32Le(Bytes& blob, std::size_t offset, std::uint32_t value) {
  REQUIRE(offset + 4 <= blob.size());
  for (std::size_t i = 0; i < 4; ++i) {
    blob[offset + i] =
      static_cast<Bytes::value_type>((value >> (8 * i)) & 0xFFu);
  }
}

void writeFF32(Bytes& blob, std::size_t offset) {
  writeU32Le(blob, offset, 0xFFFFFFFFu);
}

// Deterministic 32-byte hash whose last byte is the supplied marker. The
// construction mirrors the proven Hash(Hex::toBytes(std::string)) form.
Hash hashFromByte(std::uint8_t marker) {
  static const char* digits = "0123456789abcdef";
  std::string text = "0x";
  text.append(62, '0');
  text.push_back(digits[(marker >> 4) & 0x0Fu]);
  text.push_back(digits[marker & 0x0Fu]);
  return Hash(Hex::toBytes(text));
}

void putTrace(Storage& storage, const Hash& hash, const Bytes& blob) {
  storage.blocksDb_.put(hash, blob, DBPrefix::txToCallTrace);
}

// REQUIRE_NOTHROW keeps a baseline throw a Catch2 failure instead of an
// uncaught exception that would abort the whole binary, so every TEST_CASE
// records its own regression check.
std::optional<trace::Call> readTrace(Storage& storage, const Hash& hash) {
  std::optional<trace::Call> decoded;
  REQUIRE_NOTHROW([&] { decoded = storage.getCallTrace(hash); }());
  return decoded;
}

} // namespace zpp_trace_decode_bounds

// Positive control: a valid writer-produced record, every valid enum value,
// and a near-ceiling nested record must all decode unchanged on both the
// baseline and the current code. Re-encoding the decoded value must reproduce
// the exact writer bytes, proving valid enum bytes and nested output survive.
TEST_CASE("Valid persisted call traces round-trip unchanged",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsValid");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  {
    const trace::Call control = makeTrace(sender, 8192, 4096, 1);
    const Bytes full = serializeTrace(control);
    const Hash hash = hashFromByte(0xc1);
    putTrace(storage, hash, full);

    const auto decoded = readTrace(storage, hash);
    REQUIRE(decoded.has_value());
    CHECK(decoded->type == trace::CallType::CALL);
    CHECK(decoded->status == trace::CallStatus::SUCCEEDED);
    CHECK(decoded->from == sender);
    CHECK(decoded->to == sender);
    CHECK(decoded->input.size() == 8192);
    CHECK(decoded->output.size() == 4096);
    REQUIRE(decoded->calls.size() == 1);
    CHECK(decoded->calls.front().type == trace::CallType::STATICCALL);
    CHECK(decoded->calls.front().status == trace::CallStatus::EXECUTION_REVERTED);
    CHECK(decoded->calls.front().input.size() == 1024);

    Bytes reencoded;
    zpp::bits::out out(reencoded);
    out(*decoded).or_throw();
    CHECK(reencoded == full);
  }

  const std::vector<trace::CallType> types = {
    trace::CallType::CALL,
    trace::CallType::STATICCALL,
    trace::CallType::DELEGATECALL,
    trace::CallType::CREATE,
    trace::CallType::CREATE2,
  };
  for (std::size_t i = 0; i < types.size(); ++i) {
    const trace::Call call = makeTrace(
      sender, 16, 8, 1, types[i], trace::CallStatus::SUCCEEDED);
    const Bytes blob = serializeTrace(call);
    const Hash hash = hashFromByte(static_cast<std::uint8_t>(0x10 + i));
    putTrace(storage, hash, blob);

    const auto decoded = readTrace(storage, hash);
    REQUIRE(decoded.has_value());
    CHECK(decoded->type == types[i]);

    Bytes reencoded;
    zpp::bits::out out(reencoded);
    out(*decoded).or_throw();
    CHECK(reencoded == blob);
  }

  const std::vector<trace::CallStatus> statuses = {
    trace::CallStatus::SUCCEEDED,
    trace::CallStatus::EXECUTION_REVERTED,
    trace::CallStatus::OUT_OF_GAS,
  };
  for (std::size_t i = 0; i < statuses.size(); ++i) {
    const trace::Call call = makeTrace(
      sender, 16, 8, 1, trace::CallType::CALL, statuses[i]);
    const Bytes blob = serializeTrace(call);
    const Hash hash = hashFromByte(static_cast<std::uint8_t>(0x20 + i));
    putTrace(storage, hash, blob);

    const auto decoded = readTrace(storage, hash);
    REQUIRE(decoded.has_value());
    CHECK(decoded->status == statuses[i]);

    Bytes reencoded;
    zpp::bits::out out(reencoded);
    out(*decoded).or_throw();
    CHECK(reencoded == blob);
  }

  // Near-ceiling valid nesting: 2047 calls total means 2046 nested call
  // containers, one short of the 2048 depth ceiling. This must still decode
  // and preserve the whole chain.
  {
    trace::Call nested = makeTrace(sender, 0, 0, 0);
    for (std::size_t i = 1; i < 2047; ++i) {
      trace::Call parent = makeTrace(sender, 0, 0, 0);
      parent.calls.push_back(std::move(nested));
      nested = std::move(parent);
    }
    const Bytes blob = serializeTrace(nested);
    const Hash hash = hashFromByte(0x30);
    putTrace(storage, hash, blob);

    const auto decoded = readTrace(storage, hash);
    REQUIRE(decoded.has_value());
    const trace::Call* cur = &decoded.value();
    std::size_t depth = 0;
    while (!cur->calls.empty()) {
      cur = &cur->calls.front();
      ++depth;
    }
    CHECK(depth == 2046);
    CHECK(cur->calls.empty());
  }
}

// Missing keys stay "no trace"; a short payload whose declared lengths exceed
// the remaining bytes must be contained. Baseline resizes then throws
// std::system_error from or_throw(); the fixed reader returns nullopt.
TEST_CASE("Missing and truncated persisted call traces are contained",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsShort");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  CHECK_FALSE(readTrace(storage, hashFromByte(0xc0)).has_value());

  const trace::Call control = makeTrace(sender, 8192, 4096, 1);
  Bytes truncated = serializeTrace(control);
  REQUIRE(truncated.size() > 2048 + 256);
  truncated.resize(truncated.size() - 2048);
  const Hash hash = hashFromByte(0xc2);
  putTrace(storage, hash, truncated);
  CHECK_FALSE(readTrace(storage, hash).has_value());
}

// Declared input/output lengths just over the 32 MiB per-container ceiling:
// baseline resizes to the declared length before noticing the short payload and
// throws; the fixed reader rejects before growth.
TEST_CASE("Oversized declared input and output lengths are rejected",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsSizes");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  const Bytes inSmall = serializeTrace(makeTrace(sender, 100, 50, 1));
  const Bytes inLarge = serializeTrace(makeTrace(sender, 200, 50, 1));
  const Bytes outSmall = serializeTrace(makeTrace(sender, 100, 50, 1));
  const Bytes outLarge = serializeTrace(makeTrace(sender, 100, 80, 1));

  const std::size_t inputPrefix = firstDifference(inSmall, inLarge);
  const std::size_t outputPrefix = firstDifference(outSmall, outLarge);
  REQUIRE(inputPrefix + 4 <= inSmall.size());
  REQUIRE(outputPrefix + 4 <= outSmall.size());

  {
    Bytes mutated = inSmall;
    writeU32Le(mutated, inputPrefix, 33u * 1024u * 1024u + 1u);
    const Hash hash = hashFromByte(0xc4);
    putTrace(storage, hash, mutated);
    CHECK_FALSE(readTrace(storage, hash).has_value());
  }
  {
    Bytes mutated = outSmall;
    writeU32Le(mutated, outputPrefix, 33u * 1024u * 1024u + 1u);
    const Hash hash = hashFromByte(0xc5);
    putTrace(storage, hash, mutated);
    CHECK_FALSE(readTrace(storage, hash).has_value());
  }
}

// Declared child count just over the cumulative element ceiling (100'000):
// baseline grows a 100'001-element stable_vector and then throws on the missing
// elements; the fixed reader rejects before container growth.
TEST_CASE("Oversized declared child counts are rejected",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsCalls");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  const Bytes oneChild = serializeTrace(makeTrace(sender, 100, 50, 1));
  const Bytes twoChildren = serializeTrace(makeTrace(sender, 100, 50, 2));
  const std::size_t callsPrefix = firstDifference(oneChild, twoChildren);
  REQUIRE(callsPrefix + 4 <= oneChild.size());

  Bytes mutated = oneChild;
  writeU32Le(mutated, callsPrefix, 100001u);
  const Hash hash = hashFromByte(0xc6);
  putTrace(storage, hash, mutated);
  CHECK_FALSE(readTrace(storage, hash).has_value());
}

// 2200 nested calls exceed the 2048 recursion ceiling. Baseline decodes the
// chain and returns a value (so CHECK_FALSE fails); the fixed decoder
// rejects at the depth bound before descending further.
TEST_CASE("Excessively deep nested persisted traces are rejected",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsDeep");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  trace::Call deep = makeTrace(sender, 0, 0, 0);
  for (std::size_t i = 1; i < 2200; ++i) {
    trace::Call parent = makeTrace(sender, 0, 0, 0);
    parent.calls.push_back(std::move(deep));
    deep = std::move(parent);
  }
  const Bytes blob = serializeTrace(deep);
  const Hash hash = hashFromByte(0xc7);
  putTrace(storage, hash, blob);
  CHECK_FALSE(readTrace(storage, hash).has_value());
}

// Unknown CallType and CallStatus. The byte offset is found differentially, so
// no field offset is hardcoded. Baseline decodes the out-of-domain enum; the
// fixed reader rejects it before JSON conversion.
TEST_CASE("Unknown persisted call type and status are rejected",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsEnum");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const Address sender =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000aa"));

  {
    const Bytes typeBase = serializeTrace(makeTrace(
      sender, 100, 50, 1, trace::CallType::CALL));
    const Bytes typeOther = serializeTrace(makeTrace(
      sender, 100, 50, 1, trace::CallType::STATICCALL));
    const std::size_t typeOffset = firstDifference(typeBase, typeOther);
    REQUIRE(typeOffset + 4 <= typeBase.size());

    Bytes mutatedType = typeBase;
    writeFF32(mutatedType, typeOffset);
    const Hash typeHash = hashFromByte(0xc8);
    putTrace(storage, typeHash, mutatedType);
    CHECK_FALSE(readTrace(storage, typeHash).has_value());
  }
  {
    const Bytes statusBase = serializeTrace(makeTrace(
      sender, 100, 50, 1, trace::CallType::CALL,
      trace::CallStatus::SUCCEEDED));
    const Bytes statusOther = serializeTrace(makeTrace(
      sender, 100, 50, 1, trace::CallType::CALL,
      trace::CallStatus::OUT_OF_GAS));
    const std::size_t statusOffset = firstDifference(statusBase, statusOther);
    REQUIRE(statusOffset + 4 <= statusBase.size());

    Bytes mutatedStatus = statusBase;
    writeFF32(mutatedStatus, statusOffset);
    const Hash statusHash = hashFromByte(0xc9);
    putTrace(storage, statusHash, mutatedStatus);
    CHECK_FALSE(readTrace(storage, statusHash).has_value());
  }
}

// Exercise the real debug_traceBlockByNumber RPC handler with RPC_TRACE on a
// block holding a valid, a missing and a malformed trace. Baseline lets the
// malformed decode escape as std::system_error; the fixed handler skips it
// and returns only the valid entry. The canonical trace rows and chain height
// must be unchanged by the read-only query.
TEST_CASE("debug_traceBlockByNumber contains malformed traces",
          "[zpp-trace-decode-bounds]") {
  using namespace zpp_trace_decode_bounds;

  const std::string root =
    SDKTestSuite::createTestDumpPath("TraceDecodeBoundsRpc");
  OfflineChain chain(root);
  Storage& storage = chain.testStorage();
  REQUIRE(storage.getIndexingMode() == IndexingMode::RPC_TRACE);

  const TestAccount account(PrivKey(Hex::toBytes(
    "0xe89ef6409c467285bcae9f80ab1cfeb3487cfe61ab28fb7d36443e1daa0c2867")));
  const Address from = account.address;
  const Address to =
    Address(Hex::toBytes("0x00000000000000000000000000000000000000bb"));

  const auto makeTx = [&](const uint256_t& nonce) {
    return std::make_shared<TxBlock>(
      to, from, Bytes{}, uint64_t(1), nonce, uint256_t(0), uint256_t(0),
      uint256_t(0), uint256_t(21000), account.privKey);
  };
  const auto validTx = makeTx(uint256_t(0));
  const auto missingTx = makeTx(uint256_t(1));
  const auto malformedTx = makeTx(uint256_t(2));

  const trace::Call validCall = makeTrace(from, 8192, 4096, 1);
  const Bytes validBlob = serializeTrace(validCall);
  putTrace(storage, validTx->hash(), validBlob);

  Bytes malformedBlob = validBlob;
  REQUIRE(malformedBlob.size() > 2048 + 256);
  malformedBlob.resize(malformedBlob.size() - 2048);
  putTrace(storage, malformedTx->hash(), malformedBlob);

  std::vector<std::shared_ptr<TxBlock>> txs;
  txs.push_back(validTx);
  txs.push_back(missingTx);
  txs.push_back(malformedTx);
  chain.cacheBlockForTest(std::make_shared<FinalizedBlock>(
    Address{}, Hash{}, Hash{}, uint64_t(1), uint64_t(1), std::move(txs),
    Hash{}, Hash{}));

  const Bytes beforeValid =
    storage.blocksDb_.get(validTx->hash(), DBPrefix::txToCallTrace);
  const Bytes beforeMalformed =
    storage.blocksDb_.get(malformedTx->hash(), DBPrefix::txToCallTrace);
  const uint64_t heightBefore = chain.getLatestHeight();

  const json request =
    json::parse(R"({"params":[1,{"tracer":"callTracer"}]})");
  json result = json::array();
  REQUIRE_NOTHROW(result = chain.debug_traceBlockByNumber(request));

  REQUIRE(result.is_array());
  REQUIRE(result.size() == 1);
  CHECK(result[0]["txHash"] == validTx->hash().hex(true));
  CHECK(result[0]["result"] == validCall.toJson());

  CHECK(storage.blocksDb_.get(validTx->hash(), DBPrefix::txToCallTrace) ==
        beforeValid);
  CHECK(storage.blocksDb_.get(malformedTx->hash(), DBPrefix::txToCallTrace) ==
        beforeMalformed);
  CHECK(chain.getLatestHeight() == heightBefore);
  CHECK_FALSE(readTrace(storage, malformedTx->hash()).has_value());
  CHECK_FALSE(readTrace(storage, missingTx->hash()).has_value());
}
