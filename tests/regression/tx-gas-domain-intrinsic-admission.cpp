/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the gas range and intrinsic gas admission of transactions.
//
// A type-2 transaction must be checked against two independent admission rules
// before any nonce, balance, mempool, code-cache or durable mutation:
//
//   1. the EVMC gas domain (`evmc_message::gas` is `int64_t`), so a gas limit
//      above INT64_MAX must be rejected before the narrowing conversion, and
//   2. the type-2 intrinsic gas (21000 base, 4 per zero calldata byte, 16 per
//      nonzero byte, 2400 per access-list address, 1900 per storage key and,
//      for top-level CREATE only, 2 per 32-byte initcode word) plus the
//      EIP-3860 top-level initcode byte limit.
//
// Every vector below is built through the real product constructors, serialized
// with `rlpSerialize()` and re-parsed, so the checks flow through the same code
// paths as an RPC/CheckTx/proposal transaction. The expected intrinsic numbers
// are written as independent literals instead of being read back from the
// implementation, so a defective or missing rule cannot make the oracle agree
// with the defect. This file deliberately does not reference the new `TxGas`
// helpers: it is byte-identical for the old code and must
// fail there because the baseline admits under-intrinsic transactions and
// silently truncates unrepresentable gas limits.
//
// This file uses no network: the `Blockchain` objects
// are constructed directly (without `start()`), so CheckTx and proposal
// validation are driven through the real product code while no socket, HTTP,
// P2P or CometBFT endpoint runs.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "core/blockchain.h"
#include "core/comet.h"
#include "net/http/jsonrpc/error.h"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/hex.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "utils/uintconv.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace {

constexpr uint64_t fixedPrice = 2'500'000'000ULL;

// Test-local hexadecimal decoder, independent of Hex/UintConv so that the
// numeric boundary literals do not pass through the code under test.
uint256_t hexToUint256(const char* hex) {
  uint256_t value = 0;
  for (const char* p = hex; *p != '\0'; ++p) {
    const char c = *p;
    uint8_t nibble;
    if (c >= '0' && c <= '9') {
      nibble = static_cast<uint8_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      nibble = static_cast<uint8_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      nibble = static_cast<uint8_t>(c - 'A' + 10);
    } else {
      continue;
    }
    value = value * 16 + nibble;
  }
  return value;
}

const uint256_t& int64Max() {
  static const uint256_t value = hexToUint256("7fffffffffffffff");
  return value;
}

const uint256_t& int64MaxPlusOne() {
  static const uint256_t value = hexToUint256("8000000000000000");
  return value;
}

const uint256_t& uint64Max() {
  static const uint256_t value = hexToUint256("ffffffffffffffff");
  return value;
}

const uint256_t& nineByteMax() {
  static const uint256_t value = hexToUint256("ffffffffffffffffff");
  return value;
}

const uint256_t& highWordBit() {
  static const uint256_t value =
    hexToUint256("8000000000000000000000000000000000000000000000000000000000000000");
  return value;
}

const uint256_t& uint256Max() {
  static const uint256_t value =
    hexToUint256("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  return value;
}

struct TestSigner {
  PrivKey priv;
  Address address;
};

TestSigner accountFor(uint8_t index) {
  Bytes keyBytes(32, 0);
  keyBytes[31] = index;
  PrivKey priv = Hash(keyBytes);
  return TestSigner{priv, Secp256k1::toAddress(Secp256k1::toUPub(priv))};
}

const Address& recipient() {
  static const Address address(
    Hex::toBytes("1234567890123456789012345678901234567890"));
  return address;
}

// Build a signed type-2 envelope through the product's manual constructor and
// return its canonical RLP bytes. `to` empty means top-level CREATE.
Bytes makeRaw(
  const TestSigner& from, const std::optional<Address>& to, const Bytes& data,
  const uint64_t chainId, const uint256_t& gasLimit,
  const std::vector<AccessListEntry>& accessList = {},
  const uint256_t& maxFeePerGas = uint256_t(fixedPrice)
) {
  TxBlock tx(
    to, from.address, data, chainId, uint256_t(0), uint256_t(0),
    uint256_t(0), maxFeePerGas, gasLimit, from.priv, accessList);
  return tx.rlpSerialize();
}

// Same envelope as `makeRaw`, but with an explicit account nonce so the
// mempool-model probe can build a nonce-1 transaction behind a retained
// nonce-0 entry.
Bytes makeRawNonce(
  const TestSigner& from, const std::optional<Address>& to, const Bytes& data,
  const uint64_t chainId, const uint256_t& nonce, const uint256_t& gasLimit,
  const std::vector<AccessListEntry>& accessList = {},
  const uint256_t& maxFeePerGas = uint256_t(fixedPrice)
) {
  TxBlock tx(
    to, from.address, data, chainId, nonce, uint256_t(0),
    uint256_t(0), maxFeePerGas, gasLimit, from.priv, accessList);
  return tx.rlpSerialize();
}

TxBlock parseRaw(const Bytes& raw, const uint64_t chainId) {
  return TxBlock(raw, chainId);
}

AccessListEntry makeEntry(const Bytes& addressBytes, const std::vector<Bytes>& keys) {
  AccessListEntry entry;
  entry.address = Address(addressBytes);
  entry.storageKeys = keys;
  return entry;
}

struct AdmissionResult {
  bool admitted = false;
  bool modelEmpty = true;
  uint256_t balance = 0;
  uint64_t nonce = 0;
};

AdmissionResult admit(State& state, const TxBlock& tx, const Address& sender) {
  MempoolModel model;
  AdmissionResult result;
  result.admitted = state.validateTransaction(tx, true, &model);
  result.modelEmpty = model.empty();
  result.balance = state.getNativeBalance(sender);
  result.nonce = state.getNativeNonce(sender);
  return result;
}

// Require that a rejected transaction left the account and mempool model
// untouched, and that an admitted one actually populated the model.
void checkRejected(const AdmissionResult& result, const uint256_t& balanceBefore,
                   const uint64_t nonceBefore) {
  REQUIRE_FALSE(result.admitted);
  REQUIRE(result.modelEmpty);
  REQUIRE(result.balance == balanceBefore);
  REQUIRE(result.nonce == nonceBefore);
}

// The product `Blockchain` keeps `txCache_` and `mempool_` protected; this
// test-local subclass only exposes read-only probes so the JSON-RPC ingress
// case can prove that a rejected transaction left both untouched. It adds no
// behavior and is constructed through the inherited product constructor.
class AdmissionProbeBlockchain final : public Blockchain {
  public:
    using Blockchain::Blockchain;

    bool hasCachedTransaction(const Hash& hash) const {
      return txCache_.get(hash).has_value();
    }

    size_t pendingTransactionCount() {
      std::shared_lock lock(mempoolMutex_);
      return mempool_.size();
    }
};

// Capture the JSON-RPC error message produced by an ingress call. Returning the
// message (instead of only "did it throw") lets the oracle distinguish the
// checked-preflight rejection from unrelated parse/relay failures.
template <typename Callable>
std::string captureRpcError(Callable&& call) {
  try {
    call();
  } catch (const jsonrpc::Error& error) {
    return std::string(error.message());
  }
  return std::string();
}

} // namespace

TEST_CASE("Type-2 intrinsic base gas boundary is enforced",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasBase");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(1);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  // Empty calldata: exactly 21000 intrinsic gas.
  {
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), {},
                              options.getChainID(), uint256_t(21000));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE(parsed.getGasLimit() == uint256_t(21000));
    const AdmissionResult result = admit(state, parsed, sender.address);
    REQUIRE(result.admitted);
    REQUIRE_FALSE(result.modelEmpty);
    REQUIRE(result.balance == balanceBefore);
    REQUIRE(result.nonce == nonceBefore);
  }

  // One gas below the base cost must be rejected before any mutation.
  {
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), {},
                              options.getChainID(), uint256_t(20999));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE(parsed.getGasLimit() == uint256_t(20999));
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }

  // A rejected transaction must not be visible to CheckTx either.
  {
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), {},
                              options.getChainID(), uint256_t(20999));
    int64_t gasWanted = 0;
    bool accept = true;
    blockchain.checkTx(raw, false, gasWanted, accept);
    REQUIRE_FALSE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(raw)) == nullptr);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
    REQUIRE(state.getHeight() == 0);
  }
}

TEST_CASE("Type-2 calldata zero and nonzero byte costs are enforced",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasCalldata");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(2);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  struct CalldataCase {
    const char* label;
    Bytes data;
    uint256_t intrinsic;
  };
  const std::vector<CalldataCase> cases{
    {"one zero byte", Bytes{0x00}, uint256_t(21004)},
    {"one nonzero byte", Bytes{0x01}, uint256_t(21016)},
    {"zero then nonzero", Bytes{0x00, 0x01}, uint256_t(21020)},
  };

  for (const CalldataCase& item : cases) {
    INFO(item.label);
    const uint256_t atLimit = item.intrinsic;
    const uint256_t belowLimit = item.intrinsic - uint256_t(1);

    // At the exact intrinsic boundary the transaction is admitted.
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()),
                                item.data, options.getChainID(), atLimit);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      REQUIRE(parsed.getData() == item.data);
      REQUIRE(parsed.getGasLimit() == atLimit);
      const AdmissionResult result = admit(state, parsed, sender.address);
      REQUIRE(result.admitted);
      REQUIRE_FALSE(result.modelEmpty);
    }
    // One below is rejected.
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()),
                                item.data, options.getChainID(), belowLimit);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      REQUIRE(parsed.getGasLimit() == belowLimit);
      checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
    }
  }

  // Nonzero calldata cannot ride on the bare 21000 base cost.
  {
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()),
                              Bytes{0x01}, options.getChainID(), uint256_t(21000));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }

  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == 0);
}

TEST_CASE("Top-level CREATE initcode length and word cost are enforced",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasInitcode");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(3);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  // 32 zero initcode bytes: 21000 + 32*4 + 1 word*2 = 21130.
  {
    const Bytes initcode(32, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(), initcode,
                              options.getChainID(), uint256_t(21130));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE_FALSE(parsed.hasTo());
    REQUIRE(parsed.getData() == initcode);
    const AdmissionResult result = admit(state, parsed, sender.address);
    REQUIRE(result.admitted);
    REQUIRE_FALSE(result.modelEmpty);
  }
  {
    const Bytes initcode(32, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(), initcode,
                              options.getChainID(), uint256_t(21129));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }

  // Maximum EIP-3860 initcode: 49152 bytes, 1536 words.
  // 21000 + 49152*4 + 1536*2 = 220680.
  {
    const Bytes initcode(49152, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(), initcode,
                              options.getChainID(), uint256_t(220680));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE_FALSE(parsed.hasTo());
    REQUIRE(parsed.getData().size() == 49152);
    const AdmissionResult result = admit(state, parsed, sender.address);
    REQUIRE(result.admitted);
    REQUIRE_FALSE(result.modelEmpty);
  }
  // One gas below the maximum-initcode intrinsic cost is rejected.
  {
    const Bytes initcode(49152, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(), initcode,
                              options.getChainID(), uint256_t(220679));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }

  // Maximum + 1 initcode bytes must be rejected even when the declared gas
  // would cover the bytes and word cost. 49153 bytes intrinsic would be
  // 220686, so 221000 isolates the byte-length rule.
  {
    const Bytes initcode(49153, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(), initcode,
                              options.getChainID(), uint256_t(221000));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE_FALSE(parsed.hasTo());
    REQUIRE(parsed.getData().size() == 49153);
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }
  // The same oversized payload as CALL calldata is not initcode: only the
  // calldata cost applies (21000 + 49153*4 = 217612), so 221000 is admitted.
  {
    const Bytes data(49153, 0x00);
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), data,
                              options.getChainID(), uint256_t(221000));
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE(parsed.hasTo());
    REQUIRE(parsed.getData().size() == 49153);
    const AdmissionResult result = admit(state, parsed, sender.address);
    REQUIRE(result.admitted);
    REQUIRE_FALSE(result.modelEmpty);
  }

  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == 0);
}

TEST_CASE("Type-2 access-list address and storage-key costs are enforced",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasAccessList");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(4);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  // One address and one key plus four nonzero calldata bytes:
  // 21000 + 2400 + 1900 + 4*16 = 25364.
  {
    const std::vector<AccessListEntry> list{
      makeEntry(Hex::toBytes("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
                {Bytes(32, 0x01)})
    };
    const Bytes data{0x01, 0x02, 0x03, 0x04};
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), data,
                                options.getChainID(), uint256_t(25364), list);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      REQUIRE(parsed.getAccessList().size() == 1);
      REQUIRE(parsed.getAccessList().front().storageKeys.size() == 1);
      const AdmissionResult result = admit(state, parsed, sender.address);
      REQUIRE(result.admitted);
      REQUIRE_FALSE(result.modelEmpty);
    }
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), data,
                                options.getChainID(), uint256_t(25363), list);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
    }
  }

  // Two addresses and three keys plus one nonzero calldata byte:
  // 21000 + 2*2400 + 3*1900 + 16 = 31516.
  {
    const std::vector<AccessListEntry> list{
      makeEntry(Hex::toBytes("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"),
                {Bytes(32, 0x02), Bytes(32, 0x03)}),
      makeEntry(Hex::toBytes("cccccccccccccccccccccccccccccccccccccccc"),
                {Bytes(32, 0x04)})
    };
    const Bytes data{0x05};
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), data,
                                options.getChainID(), uint256_t(31516), list);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      REQUIRE(parsed.getAccessList().size() == 2);
      REQUIRE(parsed.getAccessList().front().storageKeys.size() == 2);
      REQUIRE(parsed.getAccessList().back().storageKeys.size() == 1);
      const AdmissionResult result = admit(state, parsed, sender.address);
      REQUIRE(result.admitted);
      REQUIRE_FALSE(result.modelEmpty);
    }
    {
      const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), data,
                                options.getChainID(), uint256_t(31515), list);
      const TxBlock parsed = parseRaw(raw, options.getChainID());
      checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
    }
  }

  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == 0);
}

TEST_CASE("Serialized numeric gas vectors cross the int64 domain safely",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasNumeric");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(5);
  state.setBalance(sender.address, uint256_t(1) << 200);
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);

  // INT64_MAX is representable: it round-trips, converts without truncation and
  // is admitted because it covers the empty-calldata intrinsic cost.
  {
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), {},
                              options.getChainID(), int64Max());
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE(parsed.getGasLimit() == int64Max());
    const evmc_message message = parsed.txToMessage();
    REQUIRE(message.gas == std::numeric_limits<int64_t>::max());
    const AdmissionResult result = admit(state, parsed, sender.address);
    REQUIRE(result.admitted);
    REQUIRE_FALSE(result.modelEmpty);
  }

  // 8-byte, 9-byte, high-word and UINT256_MAX vectors. Each must round-trip
  // through RLP and then be rejected at conversion (no silent narrowing) and
  // at admission (no mempool or account mutation).
  struct NumericCase {
    const char* label;
    uint256_t gasLimit;
  };
  const std::vector<NumericCase> cases{
    {"INT64_MAX plus one (8-byte high bit)", int64MaxPlusOne()},
    {"UINT64_MAX (8-byte all ones)", uint64Max()},
    {"nine-byte 0xff..ff", nineByteMax()},
    {"high-word bit 2^255", highWordBit()},
    {"UINT256_MAX", uint256Max()},
  };

  for (const NumericCase& item : cases) {
    INFO(item.label);
    const Bytes raw = makeRaw(sender, std::optional<Address>(recipient()), {},
                              options.getChainID(), item.gasLimit);
    REQUIRE(raw.front() == 0x02);
    const TxBlock parsed = parseRaw(raw, options.getChainID());
    REQUIRE(parsed.getGasLimit() == item.gasLimit);
    REQUIRE(parsed.rlpSerialize() == raw);
    REQUIRE_THROWS_AS(parsed.txToMessage(), DynamicException);
    checkRejected(admit(state, parsed, sender.address), balanceBefore, nonceBefore);
  }

  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == 0);
}

TEST_CASE("CheckTx rejects under-intrinsic transactions without mutation",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasCheckTx");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(6);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes data{0x01};
  const uint256_t maxFee = uint256_t(1'000'000'000'000ULL);

  // One gas below the 21016 nonzero-calldata intrinsic cost.
  const Bytes underRaw = makeRaw(
    sender, std::optional<Address>(recipient()), data, options.getChainID(),
    uint256_t(21015), {}, maxFee);
  const Hash underHash = Utils::sha3(underRaw);
  {
    int64_t gasWanted = 0;
    bool accept = true;
    blockchain.checkTx(underRaw, false, gasWanted, accept);
    REQUIRE_FALSE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(underHash) == nullptr);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
    REQUIRE(state.getHeight() == heightBefore);
  }

  // A recheck of the same rejected hash must also reject.
  {
    int64_t gasWanted = 0;
    bool accept = true;
    blockchain.checkTx(underRaw, true, gasWanted, accept);
    REQUIRE_FALSE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(underHash) == nullptr);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  }

  // Non-vacuous control: the exact intrinsic boundary is admitted and recorded.
  const Bytes validRaw = makeRaw(
    sender, std::optional<Address>(recipient()), data, options.getChainID(),
    uint256_t(21016), {}, maxFee);
  {
    int64_t gasWanted = 0;
    bool accept = false;
    blockchain.checkTx(validRaw, false, gasWanted, accept);
    REQUIRE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(validRaw)) != nullptr);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  }
}

TEST_CASE("Configured live admission rejects a foreign signed domain without mutation",
          "[domain]") {
  const std::string path = SDKTestSuite::createTestDumpPath("foreignDomainAdmission");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  AdmissionProbeBlockchain blockchain(options, path);
  State& state = blockchain.state();
  const TestSigner sender = accountFor(26);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();
  const size_t pendingBefore = blockchain.pendingTransactionCount();
  const Bytes foreign = makeRaw(sender, std::optional<Address>(recipient()), {},
                                options.getChainID() + 1, uint256_t(21000));
  const Hash foreignHash = Utils::sha3(foreign);

  for (const bool recheck : {false, true}) {
    int64_t gasWanted = -1;
    bool accept = true;
    blockchain.checkTx(foreign, recheck, gasWanted, accept);
    REQUIRE_FALSE(accept);
    CHECK(gasWanted == -1);
    CHECK(blockchain.getUnconfirmedTx(foreignHash) == nullptr);
    CHECK(blockchain.pendingTransactionCount() == pendingBefore);
    CHECK_FALSE(blockchain.hasCachedTransaction(foreignHash));
    CHECK(state.getNativeBalance(sender.address) == balanceBefore);
    CHECK(state.getNativeNonce(sender.address) == nonceBefore);
    CHECK(state.getHeight() == heightBefore);
  }

  CometBlock proposed;
  proposed.height = 10;
  proposed.timeNanos = 1700000000000000000ULL;
  proposed.hash = Bytes(32, 0x11);
  proposed.txs = {foreign, Bytes(32, 0x42)};
  bool proposalAccepted = true;
  blockchain.validateBlockProposal(proposed, proposalAccepted);
  REQUIRE_FALSE(proposalAccepted);
  CHECK(blockchain.getUnconfirmedTx(foreignHash) == nullptr);
  CHECK(blockchain.pendingTransactionCount() == pendingBefore);
  CHECK_FALSE(blockchain.hasCachedTransaction(foreignHash));
  CHECK(state.getNativeBalance(sender.address) == balanceBefore);
  CHECK(state.getNativeNonce(sender.address) == nonceBefore);
  CHECK(state.getHeight() == heightBefore);

  // A separate configured node must accept the same signed body when only
  // the signing domain changes. This distinguishes domain rejection from an
  // unrelated proposal preflight failure in the foreign case above.
  const std::string positivePath = SDKTestSuite::createTestDumpPath("matchingDomainProposal");
  const Options positiveOptions = SDKTestSuite::getOptionsForTest(positivePath);
  REQUIRE(positiveOptions.getChainID() == options.getChainID());
  Blockchain positive(positiveOptions, positivePath);
  positive.state().setBalance(sender.address, balanceBefore);
  CometBlock matchingProposal = proposed;
  matchingProposal.txs.front() = makeRaw(sender, std::optional<Address>(recipient()), {},
                                         positiveOptions.getChainID(), uint256_t(21000));
  bool matchingProposalAccepted = false;
  positive.validateBlockProposal(matchingProposal, matchingProposalAccepted);
  REQUIRE(matchingProposalAccepted);
  CHECK(positive.state().getNativeBalance(sender.address) == balanceBefore);
  CHECK(positive.state().getNativeNonce(sender.address) == nonceBefore);
  CHECK(positive.state().getHeight() == heightBefore);

  const json foreignParam = Hex::fromBytes(foreign, true).get();
  REQUIRE_THROWS_AS(blockchain.eth_sendRawTransaction(
    json{{"params", json::array({foreignParam})}}), DynamicException);
  CHECK(blockchain.getUnconfirmedTx(foreignHash) == nullptr);
  CHECK(blockchain.pendingTransactionCount() == pendingBefore);
  CHECK_FALSE(blockchain.hasCachedTransaction(foreignHash));
  CHECK(state.getNativeBalance(sender.address) == balanceBefore);
  CHECK(state.getNativeNonce(sender.address) == nonceBefore);
  CHECK(state.getHeight() == heightBefore);

  const Bytes matching = makeRaw(sender, std::optional<Address>(recipient()), {},
                                 options.getChainID(), uint256_t(21000));
  int64_t gasWanted = 0;
  bool matchingAccepted = false;
  blockchain.checkTx(matching, false, gasWanted, matchingAccepted);
  REQUIRE(matchingAccepted);
  CHECK(gasWanted == 21000);
  CHECK(blockchain.getUnconfirmedTx(Utils::sha3(matching)) != nullptr);
  const size_t pendingAfterMatch = blockchain.pendingTransactionCount();
  REQUIRE(pendingAfterMatch == pendingBefore + 1);
  CHECK(state.getNativeBalance(sender.address) == balanceBefore);
  CHECK(state.getNativeNonce(sender.address) == nonceBefore);

  CometBlock prepare;
  prepare.height = 10;
  prepare.timeNanos = proposed.timeNanos;
  prepare.hash = Bytes(32, 0x33);
  prepare.txs = {foreign, matching};
  bool noChange = true;
  std::vector<size_t> selectedIds;
  std::vector<Bytes> injected;
  blockchain.buildBlockProposal(1'000'000, prepare, noChange, selectedIds, injected);
  REQUIRE_FALSE(noChange);
  CHECK(std::find(selectedIds.begin(), selectedIds.end(), size_t(0)) == selectedIds.end());
  CHECK(std::find(selectedIds.begin(), selectedIds.end(), size_t(1)) != selectedIds.end());
  CHECK(blockchain.getUnconfirmedTx(foreignHash) == nullptr);
  CHECK(blockchain.getUnconfirmedTx(Utils::sha3(matching)) != nullptr);
  CHECK(blockchain.pendingTransactionCount() == pendingAfterMatch);
  CHECK(state.getNativeBalance(sender.address) == balanceBefore);
  CHECK(state.getNativeNonce(sender.address) == nonceBefore);
  CHECK(state.getHeight() == heightBefore);
}

TEST_CASE("ProcessProposal rejects under-intrinsic transactions without mutation",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasProposal");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(7);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();

  const Bytes data{0x01};
  const uint256_t maxFee = uint256_t(1'000'000'000'000ULL);
  const Bytes randomness(32, 0x42);

  // Under-intrinsic proposal: 21015 gas for one nonzero calldata byte.
  {
    const Bytes underRaw = makeRaw(
      sender, std::optional<Address>(recipient()), data, options.getChainID(),
      uint256_t(21015), {}, maxFee);
    CometBlock block;
    block.height = 10;
    block.timeNanos = 1700000000000000000ULL;
    block.hash = Bytes(32, 0x11);
    block.txs = {underRaw, randomness};
    bool accept = true;
    blockchain.validateBlockProposal(block, accept);
    REQUIRE_FALSE(accept);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
    REQUIRE(state.getHeight() == heightBefore);
    REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(underRaw)) == nullptr);
  }

  // Non-vacuous control: the exact intrinsic boundary is a valid proposal.
  {
    const Bytes validRaw = makeRaw(
      sender, std::optional<Address>(recipient()), data, options.getChainID(),
      uint256_t(21016), {}, maxFee);
    CometBlock block;
    block.height = 10;
    block.timeNanos = 1700000000000000000ULL;
    block.hash = Bytes(32, 0x22);
    block.txs = {validRaw, randomness};
    bool accept = false;
    blockchain.validateBlockProposal(block, accept);
    REQUIRE(accept);
    REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
    REQUIRE(state.getHeight() == heightBefore);
  }
}

// Activation gate: the EIP-3860 top-level initcode rules and the full type-2
// intrinsic floor are revision-scoped. Pre-activation bodies must remain valid;
// the selected (Prague) ruleset must activate them; the EVMC int64 host domain
// is an invariant under every ruleset.
#ifdef BDK_TX_GAS_RULESET_GATE
TEST_CASE("Ruleset gate keeps pre-activation bodies valid and activates EIP-3860",
          "[tx-gas-domain-intrinsic-admission]") {
  const Bytes oversizedInitcode(49153, 0x00);
  const uint256_t gasLimit = uint256_t(10'000'000);

  const TxGas::Admission preActivation = TxGas::checkAdmission(
    gasLimit, oversizedInitcode, true, {}, TxGas::Ruleset::PrePrague);
  REQUIRE(preActivation.representable);
  REQUIRE_FALSE(preActivation.initcodeTooLarge);
  REQUIRE(preActivation.sufficient);
  REQUIRE(preActivation.intrinsicGas == 0);

  const TxGas::Admission activated = TxGas::checkAdmission(
    gasLimit, oversizedInitcode, true, {}, TxGas::Ruleset::Prague);
  REQUIRE(activated.representable);
  REQUIRE(activated.initcodeTooLarge);

  const TxGas::Admission preActivationUnrepresentable = TxGas::checkAdmission(
    int64MaxPlusOne(), Bytes{}, false, {}, TxGas::Ruleset::PrePrague);
  REQUIRE_FALSE(preActivationUnrepresentable.representable);

  const TxGas::Admission activatedUnrepresentable = TxGas::checkAdmission(
    int64MaxPlusOne(), Bytes{}, false, {}, TxGas::Ruleset::Prague);
  REQUIRE_FALSE(activatedUnrepresentable.representable);
}
#endif

// JSON-RPC ingress: eth_sendRawTransaction must run the same checked preflight
// and leave no balance, nonce, height, mempool or cache mutation.
TEST_CASE("JSON-RPC eth_sendRawTransaction rejects under-intrinsic without mutation",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasRpc");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  AdmissionProbeBlockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner sender = accountFor(8);
  state.setBalance(sender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();
  const size_t pendingBefore = blockchain.pendingTransactionCount();

  const uint256_t maxFee = uint256_t(1'000'000'000'000ULL);
  const Bytes underRaw = makeRaw(
    sender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(21015), {}, maxFee);
  // Raw transaction bytes are opaque data, not an Ethereum quantity: encode the
  // full byte string (including any leading zero byte of the type-2 envelope).
  // `forRPC()` would strip leading zeroes and produce an odd-length/truncated
  // payload that the parser rejects before the gas preflight ever runs.
  const json underParam = Hex::fromBytes(underRaw, true).get();
  // The rejection must come from the checked gas preflight, not from an RLP or
  // parameter parse failure: the product surfaces exactly this message.
  REQUIRE(captureRpcError([&] {
    blockchain.eth_sendRawTransaction(json{{"params", json::array({underParam})}});
  }) == "Invalid transaction");
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(underRaw)) == nullptr);
  REQUIRE_FALSE(blockchain.hasCachedTransaction(Utils::sha3(underRaw)));
  REQUIRE(blockchain.pendingTransactionCount() == pendingBefore);
  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);

  // Non-vacuous control: the exact intrinsic boundary passes the checked
  // preflight and reaches the CometBFT relay. This test without network never calls
  // `start()`, so `sendTransaction` returns 0 and the relay error is surfaced;
  // reaching that branch (rather than "Invalid transaction") proves the
  // boundary transaction was admitted by the gas preflight.
  const Bytes validRaw = makeRaw(
    sender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(21016), {}, maxFee);
  REQUIRE(captureRpcError([&] {
    blockchain.eth_sendRawTransaction(json{{
      "params", json::array({Hex::fromBytes(validRaw, true).get()})}});
  }) == "Error relaying transaction via CometBFT");
}

// PrepareProposal ingress: buildBlockProposal must exclude a transaction that
// fails the checked preflight while keeping a valid one from another account.
TEST_CASE("PrepareProposal excludes under-intrinsic transactions from the proposal",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasPrepare");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const TestSigner underSender = accountFor(9);
  const TestSigner validSender = accountFor(10);
  state.setBalance(underSender.address, uint256_t(1'000'000'000'000'000'000ULL));
  state.setBalance(validSender.address, uint256_t(1'000'000'000'000'000'000ULL));
  const uint256_t underBalanceBefore = state.getNativeBalance(underSender.address);
  const uint256_t validBalanceBefore = state.getNativeBalance(validSender.address);
  const uint64_t underNonceBefore = state.getNativeNonce(underSender.address);
  const uint64_t validNonceBefore = state.getNativeNonce(validSender.address);
  const uint64_t heightBefore = state.getHeight();

  const uint256_t maxFee = uint256_t(1'000'000'000'000ULL);
  const Bytes underRaw = makeRaw(
    underSender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(21015), {}, maxFee);
  const Bytes validRaw = makeRaw(
    validSender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(21016), {}, maxFee);

  CometBlock block;
  block.height = 10;
  block.timeNanos = 1700000000000000000ULL;
  block.hash = Bytes(32, 0x33);
  block.txs = {underRaw, validRaw};
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  blockchain.buildBlockProposal(1'000'000, block, noChange, txIds, injectTxs);
  REQUIRE_FALSE(noChange);
  REQUIRE(std::find(txIds.begin(), txIds.end(), size_t(0)) == txIds.end());
  REQUIRE(std::find(txIds.begin(), txIds.end(), size_t(1)) != txIds.end());
  REQUIRE(state.getNativeBalance(underSender.address) == underBalanceBefore);
  REQUIRE(state.getNativeBalance(validSender.address) == validBalanceBefore);
  REQUIRE(state.getNativeNonce(underSender.address) == underNonceBefore);
  REQUIRE(state.getNativeNonce(validSender.address) == validNonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
  REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(underRaw)) == nullptr);
}

// FinalizeBlock/replay: State::processBlock must reject the whole finalized
// body deterministically before mutating any account, contract, event, trace or
// durable metadata, even when a valid transaction precedes the poisoned one.
TEST_CASE("FinalizeBlock and replay deterministically reject a poisoned body without mutation",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasFinalize");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});

  const TestSigner validSender = accountFor(11);
  const TestSigner badSender = accountFor(12);
  const uint256_t initialBalance = uint256_t(1'000'000'000'000'000'000ULL);
  state.setBalance(validSender.address, initialBalance);
  state.setBalance(badSender.address, initialBalance);
  const uint256_t validBalanceBefore = state.getNativeBalance(validSender.address);
  const uint256_t badBalanceBefore = state.getNativeBalance(badSender.address);
  const uint64_t validNonceBefore = state.getNativeNonce(validSender.address);
  const uint64_t badNonceBefore = state.getNativeNonce(badSender.address);
  const size_t evmContractsBefore = state.getEvmContracts().size();

  const uint256_t maxFee = uint256_t(3'000'000'000ULL);
  const Bytes validRaw = makeRaw(
    validSender, std::optional<Address>(recipient()), Bytes{}, options.getChainID(),
    uint256_t(21000), {}, maxFee);
  const Bytes badRaw = makeRaw(
    badSender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(21015), {}, maxFee);
  const Hash validHash = Utils::sha3(validRaw);
  const Hash badHash = Utils::sha3(badRaw);

  auto makeBlock = [&]() {
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(validRaw, options.getChainID()));
    txs.push_back(std::make_shared<TxBlock>(badRaw, options.getChainID()));
    return FinalizedBlock(
      Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash(), Hash(), 1'700'000'000'000'001ULL, 10, std::move(txs), Hash(), Hash());
  };

  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_THROWS_AS(
    state.processBlock(makeBlock(), succeeded, gasUsed, validatorUpdates), DynamicException);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  // Deterministic replay: the same body is rejected again, never applied.
  succeeded.clear();
  gasUsed.clear();
  REQUIRE_THROWS_AS(
    state.processBlock(makeBlock(), succeeded, gasUsed, validatorUpdates), DynamicException);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  REQUIRE(state.getNativeBalance(validSender.address) == validBalanceBefore);
  REQUIRE(state.getNativeBalance(badSender.address) == badBalanceBefore);
  REQUIRE(state.getNativeNonce(validSender.address) == validNonceBefore);
  REQUIRE(state.getNativeNonce(badSender.address) == badNonceBefore);
  REQUIRE(state.getHeight() == 9);
  REQUIRE(state.getEvmContracts().size() == evmContractsBefore);
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(validHash).has_value());
  REQUIRE_FALSE(blockchain.storage().getTxAdditionalData(badHash).has_value());
  REQUIRE_FALSE(blockchain.storage().getCallTrace(validHash).has_value());
  REQUIRE_FALSE(blockchain.storage().getCallTrace(badHash).has_value());
  REQUIRE(blockchain.storage().events().getEvents({.fromBlock = 10, .toBlock = 10}, 100).empty());
}

// Exact-once settlement: a valid included transaction advances the nonce once
// and charges gasUsed * fixedPrice once, with matching durable metadata.
TEST_CASE("FinalizeBlock charges a valid transaction exactly once",
          "[tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasChargeOnce");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});

  const TestSigner sender = accountFor(13);
  const uint256_t initialBalance = uint256_t(1'000'000'000'000'000'000ULL);
  state.setBalance(sender.address, initialBalance);
  const uint256_t maxFee = uint256_t(3'000'000'000ULL);
  const Bytes raw = makeRaw(
    sender, std::optional<Address>(recipient()), Bytes{}, options.getChainID(),
    uint256_t(21000), {}, maxFee);
  const Hash txHash = Utils::sha3(raw);

  std::vector<std::shared_ptr<TxBlock>> txs;
  txs.push_back(std::make_shared<TxBlock>(raw, options.getChainID()));
  FinalizedBlock block(
    Address(Comet::getCometAddressFromPubKey(validatorPub)),
    Hash(), Hash(), 1'700'000'000'000'001ULL, 10, std::move(txs), Hash(), Hash());
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  state.processBlock(block, succeeded, gasUsed, validatorUpdates);

  REQUIRE(succeeded.size() == 1);
  REQUIRE(gasUsed.size() == 1);
  REQUIRE(succeeded[0]);
  REQUIRE(gasUsed[0] > 0);
  REQUIRE(state.getNativeNonce(sender.address) == uint64_t(1));
  REQUIRE(state.getNativeBalance(sender.address)
          == initialBalance - uint256_t(gasUsed[0]) * fixedPrice);
  const auto metadata = blockchain.storage().getTxAdditionalData(txHash);
  REQUIRE(metadata.has_value());
  REQUIRE(metadata->gasUsed == gasUsed[0]);
}

// FinalizeBlock/mempool-model nonmutation: a rejected finalized body must not
// evict the admitted transactions it contains from either the mirror mempool or
// the State's nonce-sequencing model. The retained nonce-0 entry must still fill
// the gap for a later nonce-1 CheckTx.
TEST_CASE("FinalizeBlock rejection preserves the mempool model and mirror mempool",
          "[finalizeblock-mempool-nonmutation][tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasMempoolModel");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  AdmissionProbeBlockchain blockchain(options, path);
  State& state = blockchain.state();

  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});

  const TestSigner sender = accountFor(14);
  const uint256_t initialBalance = uint256_t(1'000'000'000'000'000'000ULL);
  state.setBalance(sender.address, initialBalance);
  const uint256_t maxFee = uint256_t(3'000'000'000ULL);

  // Admit nonce 0 through the real CheckTx ingress: this populates both the
  // mirror mempool and State::mempoolModel_.
  const Bytes validRaw = makeRawNonce(
    sender, std::optional<Address>(recipient()), Bytes{}, options.getChainID(),
    uint256_t(0), uint256_t(21000), {}, maxFee);
  const Hash validHash = Utils::sha3(validRaw);
  {
    int64_t gasWanted = 0;
    bool accept = false;
    blockchain.checkTx(validRaw, false, gasWanted, accept);
    REQUIRE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(validHash) != nullptr);
  }
  const uint256_t balanceBefore = state.getNativeBalance(sender.address);
  const uint64_t nonceBefore = state.getNativeNonce(sender.address);
  const uint64_t heightBefore = state.getHeight();
  const size_t pendingBefore = blockchain.pendingTransactionCount();
  REQUIRE(pendingBefore == 1);

  // Poisoned body: the valid nonce-0 transaction followed by an under-intrinsic
  // transaction. The whole body must be rejected before the valid transaction
  // is applied or evicted.
  const Bytes badRaw = makeRawNonce(
    sender, std::optional<Address>(recipient()), Bytes{0x01}, options.getChainID(),
    uint256_t(0), uint256_t(21015), {}, maxFee);

  auto makePoisonedBlock = [&]() {
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(validRaw, options.getChainID()));
    txs.push_back(std::make_shared<TxBlock>(badRaw, options.getChainID()));
    return FinalizedBlock(
      Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash(), Hash(), 1'700'000'000'000'001ULL, 10, std::move(txs), Hash(), Hash());
  };

  // The actual ABCI FinalizeBlock ingress is Blockchain::incomingBlock(); it is
  // the path that moves included transactions out of the mirror mempool. Build a
  // real CometBlock (the last raw tx is the mandatory 32-byte randomness marker)
  // so the mirror-mempool nonmutation assertion is exercised on the real ingress
  // and not merely on the State-level replay path.
  auto makePoisonedCometBlock = [&]() {
    auto comet = std::make_unique<CometBlock>();
    comet->height = 10;
    comet->timeNanos = 1'700'000'000'000'001ULL * 1000;
    comet->txs.push_back(validRaw);
    comet->txs.push_back(badRaw);
    comet->txs.push_back(Bytes(32, 0x00));
    return comet;
  };

  {
    Bytes appHash;
    std::vector<CometExecTxResult> txResults;
    std::vector<CometValidatorUpdate> cometValidatorUpdates;
    REQUIRE_THROWS_AS(
      blockchain.incomingBlock(
        makePoisonedCometBlock(), appHash, txResults, cometValidatorUpdates
      ), DynamicException);
    REQUIRE(txResults.empty());
    // The checked preflight must reject before FinalizedBlock::fromCometBlock()
    // can evict the admitted nonce-0 transaction from the mirror mempool.
    REQUIRE(blockchain.getUnconfirmedTx(validHash) != nullptr);
    REQUIRE(blockchain.pendingTransactionCount() == pendingBefore);
  }

  // The State-level replay/defensive path rejects the same body identically and
  // retains its own nonce-sequencing model.
  std::vector<bool> succeeded;
  std::vector<uint64_t> gasUsed;
  std::vector<CometValidatorUpdate> validatorUpdates;
  REQUIRE_THROWS_AS(
    state.processBlock(makePoisonedBlock(), succeeded, gasUsed, validatorUpdates), DynamicException);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());

  // The mirror mempool and the State model both retained the admitted nonce-0
  // transaction, and a nonce-1 CheckTx is accepted because its nonce gap is
  // still filled by that retained model entry.
  REQUIRE(blockchain.getUnconfirmedTx(validHash) != nullptr);
  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
  REQUIRE(blockchain.pendingTransactionCount() == pendingBefore);

  const Bytes nextRaw = makeRawNonce(
    sender, std::optional<Address>(recipient()), Bytes{}, options.getChainID(),
    uint256_t(1), uint256_t(21000), {}, maxFee);
  {
    int64_t gasWanted = 0;
    bool accept = false;
    blockchain.checkTx(nextRaw, false, gasWanted, accept);
    REQUIRE(accept);
    REQUIRE(blockchain.getUnconfirmedTx(Utils::sha3(nextRaw)) != nullptr);
  }
  REQUIRE(state.getNativeBalance(sender.address) == balanceBefore);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);

  // Deterministic replay through both ingresses: the same poisoned body is
  // rejected again and the retained entries still fill the nonce gap.
  {
    Bytes appHash;
    std::vector<CometExecTxResult> txResults;
    std::vector<CometValidatorUpdate> cometValidatorUpdates;
    REQUIRE_THROWS_AS(
      blockchain.incomingBlock(
        makePoisonedCometBlock(), appHash, txResults, cometValidatorUpdates
      ), DynamicException);
    REQUIRE(txResults.empty());
  }
  succeeded.clear();
  gasUsed.clear();
  REQUIRE_THROWS_AS(
    state.processBlock(makePoisonedBlock(), succeeded, gasUsed, validatorUpdates), DynamicException);
  REQUIRE(succeeded.empty());
  REQUIRE(gasUsed.empty());
  REQUIRE(blockchain.getUnconfirmedTx(validHash) != nullptr);
  REQUIRE(blockchain.pendingTransactionCount() == pendingBefore + 1);
  REQUIRE(state.getNativeNonce(sender.address) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
}

// Exact intrinsic composition: each type-2 component (base, nonzero calldata
// byte, access-list address plus storage key and empty initcode word cost) is
// admitted at exactly its composed intrinsic value and charged exactly once by
// the execution path, never by the admission floor twice. One gas below each
// composed value is rejected by the whole-body preflight without mutation.
TEST_CASE("FinalizeBlock charges the exact type-2 intrinsic composition once",
          "[intrinsic-composition-charging][tx-gas-domain-intrinsic-admission]") {
  const std::string path = SDKTestSuite::createTestDumpPath("txGasComposition");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});

  const TestSigner sender = accountFor(15);
  const uint256_t initialBalance = uint256_t(1'000'000'000'000'000'000ULL);
  state.setBalance(sender.address, initialBalance);
  const uint256_t maxFee = uint256_t(3'000'000'000ULL);

  const AccessListEntry accessEntry = makeEntry(Bytes(20, 0xAA), {Bytes(32, 0xBB)});

  struct ChargeCase {
    const char* label;
    std::optional<Address> to;
    Bytes data;
    std::vector<AccessListEntry> accessList;
    uint256_t gasLimit;
    uint256_t intrinsic;
    uint64_t expectedGasUsed;
    bool expectedSucceeded;
  };

  // The no-code call fix makes all three code-less CALLs succeed. The
  // intrinsic floor is checked for admission. Case i executes at height 10 + i:
  // height 10 keeps the legacy 21,000 charge, and from height 11
  // the full type-2 intrinsic is charged exactly once. The one-byte call also
  // meets the EIP-7623 floor there: 21,000 + 40 is above
  // its 21,016 intrinsic, so 21,040 is its smallest admissible limit.
  const std::vector<ChargeCase> cases{
    {"empty call", std::optional<Address>(recipient()), Bytes{}, {},
     uint256_t(21000), uint256_t(21000), 21000, true},
    {"one nonzero byte call", std::optional<Address>(recipient()), Bytes{0x01}, {},
     uint256_t(21040), uint256_t(21040), 21040, true},
    {"access-list call", std::optional<Address>(recipient()),
     Bytes{0x01, 0x02, 0x03, 0x04}, {accessEntry},
     uint256_t(25364), uint256_t(25364), 25364, true},
    {"empty initcode create", std::nullopt, Bytes{}, {},
     uint256_t(121000), uint256_t(21000), 121000, true},
  };

  uint256_t runningBalance = initialBalance;
  for (size_t i = 0; i < cases.size(); ++i) {
    const ChargeCase& item = cases[i];
    const uint64_t nonce = static_cast<uint64_t>(i);
    const uint64_t height = 10 + nonce;
    const Bytes raw = makeRawNonce(
      sender, item.to, item.data, options.getChainID(), uint256_t(nonce),
      item.gasLimit, item.accessList, maxFee);
    const Hash txHash = Utils::sha3(raw);

    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(raw, options.getChainID()));
    FinalizedBlock block(
      Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash(), Hash(), 1'700'000'000'000'001ULL + height, height, std::move(txs), Hash(), Hash());
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);

    INFO(item.label);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    REQUIRE(succeeded[0] == item.expectedSucceeded);
    REQUIRE(gasUsed[0] == item.expectedGasUsed);
    REQUIRE(state.getNativeNonce(sender.address) == nonce + 1);
    REQUIRE(state.getNativeBalance(sender.address)
            == runningBalance - uint256_t(item.expectedGasUsed) * fixedPrice);
    const auto metadata = blockchain.storage().getTxAdditionalData(txHash);
    REQUIRE(metadata.has_value());
    REQUIRE(metadata->gasUsed == item.expectedGasUsed);
    REQUIRE(metadata->succeeded == item.expectedSucceeded);
    runningBalance = state.getNativeBalance(sender.address);
  }

  // Each composition's boundary is exact: one gas below it is rejected by the
  // same preflight with no nonce, balance or height mutation. The empty and
  // nonzero CALL and access-list cases above were admitted at exactly their
  // composed intrinsic values; the CREATE case covers the 21000 intrinsic plus
  // the 100000 creation execution cost.
  const uint256_t balanceBeforeReject = state.getNativeBalance(sender.address);
  const uint64_t nonceBeforeReject = state.getNativeNonce(sender.address);
  const uint64_t heightBeforeReject = state.getHeight();
  const uint64_t nextHeight = heightBeforeReject + 1;

  for (const ChargeCase& item : cases) {
    const Bytes underRaw = makeRawNonce(
      sender, item.to, item.data, options.getChainID(), uint256_t(nonceBeforeReject),
      item.intrinsic - uint256_t(1), item.accessList, maxFee);
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(underRaw, options.getChainID()));
    FinalizedBlock block(
      Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash(), Hash(), 1'700'000'000'000'001ULL + nextHeight, nextHeight,
      std::move(txs), Hash(), Hash());
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    INFO(item.label);
    REQUIRE_THROWS_AS(
      state.processBlock(block, succeeded, gasUsed, validatorUpdates), DynamicException);
    REQUIRE(succeeded.empty());
    REQUIRE(gasUsed.empty());
    REQUIRE(state.getNativeBalance(sender.address) == balanceBeforeReject);
    REQUIRE(state.getNativeNonce(sender.address) == nonceBeforeReject);
    REQUIRE(state.getHeight() == heightBeforeReject);
  }
}

// Test-integrity leaf parity: every regression leaf in this file must be
// registered exactly once under the file's tag, and the activation-gate leaf must
// be compiled only when the fixed product exposes the revision gate. On the
// unpatched baseline the gate macro is absent, so the fixed leaf set is
// incomplete and this oracle fails before the fix.
TEST_CASE("Regression leaves are registered exactly once with the file's tag",
          "[regression-leaf-parity][tx-gas-domain-intrinsic-admission]") {
#ifndef BDK_TX_GAS_RULESET_GATE
  FAIL("BDK_TX_GAS_RULESET_GATE is not defined: the fixed revision gate leaf is absent");
#endif

  std::vector<std::string> registered;
  for (const Catch::TestCaseInfo* info :
       Catch::getRegistryHub().getTestCaseRegistry().getAllInfos()) {
    if (info->tagsAsString().find("[tx-gas-domain-intrinsic-admission]") != std::string::npos) {
      registered.push_back(info->name);
    }
  }
  std::sort(registered.begin(), registered.end());

  std::vector<std::string> expected{
    "CheckTx rejects under-intrinsic transactions without mutation",
    "FinalizeBlock and replay deterministically reject a poisoned body without mutation",
    "FinalizeBlock charges a valid transaction exactly once",
    "FinalizeBlock charges the exact type-2 intrinsic composition once",
    "FinalizeBlock rejection preserves the mempool model and mirror mempool",
    "JSON-RPC eth_sendRawTransaction rejects under-intrinsic without mutation",
    "PrepareProposal excludes under-intrinsic transactions from the proposal",
    "ProcessProposal rejects under-intrinsic transactions without mutation",
    "Regression leaves are registered exactly once with the file's tag",
    "Ruleset gate keeps pre-activation bodies valid and activates EIP-3860",
    "Serialized numeric gas vectors cross the int64 domain safely",
    "Top-level CREATE initcode length and word cost are enforced",
    "Type-2 access-list address and storage-key costs are enforced",
    "Type-2 calldata zero and nonzero byte costs are enforced",
    "Type-2 intrinsic base gas boundary is enforced",
  };
  std::sort(expected.begin(), expected.end());
  REQUIRE(registered == expected);
}
