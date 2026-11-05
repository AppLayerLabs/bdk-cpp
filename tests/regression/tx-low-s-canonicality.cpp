/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the low-S rule of transaction signatures.
//
// A type-2 transaction whose `s` scalar lies in the upper half of the secp256k1
// group order is the malleated twin of a canonical low-S transaction: with
// s' = n - s and v' = v xor 1 it recovers exactly the same sender. EIP-2
// applies the low-S rule to transactions only, so every path that can accept or
// replay a transaction (direct parse, CheckTx and recheck, proposal
// build/PrepareProposal, proposal validation/ProcessProposal, finalization and
// cached/replay reconstruction - all of which funnel through the TxBlock
// constructors, including the verifySig=false mode) must reject the high-S
// encoding, while the generic recovery primitive behind ECRECOVER must keep
// accepting it.
//
// This file needs no network, so it uses no
// sockets, HTTP, P2P or CometBFT facilities. The Blockchain objects below are
// constructed directly (without start()) exactly as the other core regression
// tests do, so CheckTx, block-proposal and tx-cache behaviour is driven through
// the real product code paths while no node, listener or peer endpoint runs.
// The finalization and block-query replay cases drive the real
// FinalizedBlock::fromCometBlock() and FinalizedBlock::fromRPC() product paths
// (the same constructors that Blockchain::cacheBlock() uses), both of which
// deserialize transactions with verifySig=false.
//
// Every scalar, RLP envelope and address below is an independent literal. `n`,
// `n/2`, `r`, `s_low` and `s_high` are written as hexadecimal strings and
// decoded by the test-local helper below, so a broken Secp256k1 constant or a
// broken hex utility in the implementation under test cannot make the oracle
// agree with the defect. The decoded high-S scalar is intentionally not derived
// from n - s_low, so the complement identity is a real cross-check.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "contract/precompiles/precompiles.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "evmone/evmone.h"
#include "utils/dynamicexception.h"
#include "libs/base64.hpp"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/tx.h"
#include "utils/uintconv.h"

#include <algorithm>
#include <exception>
#include <memory>

namespace {

// Minimal, test-local hexadecimal decoder for 256-bit scalars. It is
// deliberately independent of Hex/UintConv so that the literal vectors do not
// pass through the code under test.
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

// secp256k1 group order and its floor half (the EIP-2 boundary), as literals.
const uint256_t& curveN() {
  static const uint256_t n =
    hexToUint256("fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141");
  return n;
}

const uint256_t& halfN() {
  static const uint256_t h =
    hexToUint256("7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20a0");
  return h;
}

// Signature scalars of the canonical low-S fixture below.
const uint256_t& txR() {
  static const uint256_t r =
    hexToUint256("763458eaffb9745026fc6360443e7ff8d171824d0410d48fdf06c08c7d4a8306");
  return r;
}

const uint256_t& txSLow() {
  static const uint256_t s =
    hexToUint256("31b3d8f1753acc4239ffe0584536f12095651f72a61c684ef221aaa97a315328");
  return s;
}

const uint256_t& txSHigh() {
  static const uint256_t s =
    hexToUint256("ce4c270e8ac533bdc6001fa7bac90ede2549bd74092c37eccdb0b3e35604ee19");
  return s;
}

// Canonical low-S type-2 transaction used by the existing parser fixtures.
const Bytes& lowTxBytes() {
  static const Bytes bytes = Hex::toBytes(
    "02f87501826e5c8402faf0808510b3a67cc282520894eb38eab2a8d5f448d7d47005b64697e159aa284e"
    "88078cbf1fc56d4f1080c080a0763458eaffb9745026fc6360443e7ff8d171824d0410d48fdf06c08c7d4a8306"
    "a031b3d8f1753acc4239ffe0584536f12095651f72a61c684ef221aaa97a315328");
  return bytes;
}

// The same transaction malleated to the high-S form: v 0 -> 1 and s -> n - s.
// Every other byte, and therefore the signing preimage, is unchanged; only the
// raw transaction hash differs.
const Bytes& highTxBytes() {
  static const Bytes bytes = Hex::toBytes(
    "02f87501826e5c8402faf0808510b3a67cc282520894eb38eab2a8d5f448d7d47005b64697e159aa284e"
    "88078cbf1fc56d4f1080c001a0763458eaffb9745026fc6360443e7ff8d171824d0410d48fdf06c08c7d4a8306"
    "a0ce4c270e8ac533bdc6001fa7bac90ede2549bd74092c37eccdb0b3e35604ee19");
  return bytes;
}

// EIP-1559 signing preimage of the transaction above (signature fields omitted).
const Bytes& signingPreimage() {
  static const Bytes bytes = Hex::toBytes(
    "02f201826e5c8402faf0808510b3a67cc282520894eb38eab2a8d5f448d7d47005b64697e159aa284e"
    "88078cbf1fc56d4f1080c0");
  return bytes;
}

const char* kSenderHex = "27899fface558bde9f284ba5c8c91ec79ee60fd6";
const char* kLowTxHashHex = "06339421e7fb585e21c52e5c0a1ba1a55ac8691f6c085d344f444791dfec976c";

// Build the 128-byte ECRECOVER input window: hash | v | r | s.
Bytes ecrecoverInput(const Hash& msg, const Signature& sig, uint8_t vByte) {
  Bytes input;
  input.insert(input.end(), msg.data(), msg.data() + 32);
  Bytes vWord(32, 0);
  vWord[31] = vByte;
  input.insert(input.end(), vWord.begin(), vWord.end());
  input.insert(input.end(), sig.data(), sig.data() + 32);
  input.insert(input.end(), sig.data() + 32, sig.data() + 64);
  return input;
}

// Turn a canonical low-S type-2 envelope into its malleated high-S twin by
// flipping the recovery id and replacing the trailing 32-byte s scalar with
// n - s. This is a test-local byte transform: it does not call the product's
// transaction parser or serializer, so the resulting vector is independent.
Bytes highSVariant(const Bytes& raw) {
  if (raw.size() <= 67) {
    throw DynamicException("test fixture too short for a type-2 signature");
  }
  Bytes out = raw;
  uint8_t& vByte = out[out.size() - 67];
  if (vByte == 0x80) {
    vByte = 0x01;
  } else if (vByte == 0x01) {
    vByte = 0x80;
  } else {
    throw DynamicException("test fixture has an unexpected recovery id encoding");
  }
  uint256_t s = 0;
  for (size_t i = out.size() - 32; i < out.size(); ++i) {
    s = s * uint256_t(256) + uint256_t(out[i]);
  }
  const uint256_t sHigh = curveN() - s;
  const auto sBytes = UintConv::uint256ToBytes(sHigh);
  std::copy(sBytes.begin(), sBytes.end(), out.end() - 32);
  return out;
}

// Decode the trailing 32-byte s scalar of a type-2 envelope.
uint256_t trailingS(const Bytes& raw) {
  if (raw.size() < 32) {
    throw DynamicException("test fixture too short for an s scalar");
  }
  uint256_t s = 0;
  for (size_t i = raw.size() - 32; i < raw.size(); ++i) {
    s = s * uint256_t(256) + uint256_t(raw[i]);
  }
  return s;
}

// Build a minimal CometBFT `/block` JSON-RPC response containing one real
// transaction. CometBFT's data.txs is base64 and FinalizedBlock::fromRPC()
// treats index 0 as a placeholder and the final entry as the 32-byte block
// randomness, so the transaction sits at index 1. Only the fields consumed by
// fromRPC() are populated. The envelope bytes are supplied literally by the
// caller; nothing here is derived from the parser under test.
json rpcBlockWithTx(const Bytes& txBytes) {
  const Bytes placeholder{0x00};
  const Bytes randomness(32, 0x42);
  json ret;
  ret["result"]["block_id"]["hash"] = std::string(64, 'a');
  ret["result"]["block"]["header"]["height"] = std::string("9");
  ret["result"]["block"]["header"]["time"] = std::string("2025-01-15T16:46:34.326703208Z");
  ret["result"]["block"]["header"]["proposer_address"] = std::string(40, 'b');
  ret["result"]["block"]["header"]["last_block_id"]["hash"] = std::string();
  ret["result"]["block"]["data"]["txs"] = json::array();
  ret["result"]["block"]["data"]["txs"].push_back(
    base64::encode_into<std::string>(placeholder.begin(), placeholder.end()));
  ret["result"]["block"]["data"]["txs"].push_back(
    base64::encode_into<std::string>(txBytes.begin(), txBytes.end()));
  ret["result"]["block"]["data"]["txs"].push_back(
    base64::encode_into<std::string>(randomness.begin(), randomness.end()));
  return ret;
}

// Test-only view of the protected tx-cache seams used by incomingBlock().
class TxCacheProbe : public Blockchain {
 public:
  using Blockchain::Blockchain;

  std::shared_ptr<const FinalizedBlock> cacheBlockForTest(const json& block) {
    return this->cacheBlock(block);
  }

  void putTxForTest(const Hash& tx, const uint64_t blockHeight, const uint64_t blockIndex) {
    this->putTx(tx, TxCacheValueType{blockHeight, blockIndex});
  }

  // Read-only observation of the same tx-index cache that getTx() consults.
  bool hasCachedTxForTest(const Hash& tx) const {
    return this->txCache_.get(tx).has_value();
  }
};

// A fresh account controlled by private key 1, with a funded balance, plus a
// nonce-0 canonical transaction signed by that key. The transaction is created
// through the product's signing constructor, which always emits low-S.
struct FreshTxFixture {
  PrivKey priv;
  Address sender;
  Address to;
  uint64_t chainId;
  Bytes low;
  Bytes high;
  Hash lowHash;
  Hash highHash;
};

FreshTxFixture makeFreshTx(const uint64_t chainId) {
  FreshTxFixture fixture;
  fixture.priv = Hash(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001"));
  fixture.sender = Secp256k1::toAddress(Secp256k1::toUPub(fixture.priv));
  fixture.to = Address(Hex::toBytes("1234567890123456789012345678901234567890"));
  fixture.chainId = chainId;
  TxBlock tx(
    fixture.to, fixture.sender, Bytes{}, chainId, uint256_t(0), uint256_t(0),
    uint256_t(1000000000000ULL), uint256_t(1000000000000ULL), uint256_t(21000), fixture.priv);
  fixture.low = tx.rlpSerialize();
  fixture.high = highSVariant(fixture.low);
  fixture.lowHash = Utils::sha3(fixture.low);
  fixture.highHash = Utils::sha3(fixture.high);
  return fixture;
}

// Blockchain construction provides Storage without start(), so the fixture
// below drives the real ContractHost/EVM path without launching Comet or ABCI.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

// EVM forwarder that copies the full calldata to memory, STATICCALLs the
// ECRECOVER precompile at address 0x01, and returns the precompile returndata.
// A failed inner call reverts the outer frame. This mirrors what a contract
// invoking ECRECOVER does, so the precompile dispatch (not just a direct C++
// call to precompiles::ecrecover) is what the oracle exercises.
Bytes ecrecoverForwarder() {
  Bytes code;
  // CALLDATACOPY(destOffset=0, offset=0, size=CALLDATASIZE).
  code.insert(code.end(), {0x36, 0x60, 0x00, 0x60, 0x00, 0x37});
  // retSize=0, retOffset=0, argsSize=CALLDATASIZE, argsOffset=0.
  code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0x36, 0x60, 0x00});
  code.push_back(0x73); // PUSH20 <precompile address 0x01>
  Bytes target(20, 0);
  target[19] = 0x01;
  code.insert(code.end(), target.begin(), target.end());
  code.push_back(0x5a); // GAS
  code.push_back(0xfa); // STATICCALL
  code.push_back(0x15); // ISZERO of the success flag
  code.push_back(0x60); // PUSH1 <failure jumpdest>
  const std::size_t jumpDestOperand = code.size();
  code.push_back(0x00);
  code.push_back(0x57); // JUMPI
  // Success: RETURNDATACOPY(0, 0, RETURNDATASIZE); RETURN(0, RETURNDATASIZE).
  code.insert(code.end(), {0x3d, 0x60, 0x00, 0x60, 0x00, 0x3e});
  code.insert(code.end(), {0x3d, 0x60, 0x00, 0xf3});
  const std::size_t jumpDest = code.size();
  code.push_back(0x5b); // JUMPDEST
  code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd}); // REVERT(0, 0)
  code[jumpDestOperand] = static_cast<uint8_t>(jumpDest);
  return code;
}

struct ContractCallOutcome {
  bool succeeded = false;
  Bytes output;
};

// Executes ECRECOVER through ContractHost -> EVM -> precompile 0x01, with the
// fixture wrapper contract as the outer frame.
struct EcrecoverCallFixture {
  explicit EcrecoverCallFixture(const std::string& root)
    : options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, "tx-low-s-canonicality-ecrecover-contract"),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    sender = Address(Hex::toBytes(kSenderHex));
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    wrapper = Address(Hex::toBytes("00000000000000000000000000000000000000aa"));
    auto shared = std::make_shared<Bytes>(ecrecoverForwarder());
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    accounts.emplace(wrapper, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  ContractCallOutcome call(const Bytes& input) {
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    Gas gas(3'000'000);
    ContractCallOutcome result;
    {
      ContractHost host(vm.get(), chain.storage(), Hash{}, context);
      try {
        EncodedStaticCallMessage msg(sender, wrapper, gas, View<Bytes>(input));
        result.output = host.execute(msg);
        result.succeeded = true;
      } catch (const std::exception&) {
        // ContractHost rolls the failed frame back; report the failure.
      }
    }
    return result;
  }

  const Options options;
  OfflineChain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  Address sender;
  Address wrapper;
};

} // namespace

TEST_CASE("High-S type-2 transaction is rejected while low-S is preserved",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality]") {
  Bytes low = lowTxBytes();
  Bytes high = highTxBytes();
  const Hash msgHash = Utils::sha3(signingPreimage());
  const Address sender(Hex::toBytes(kSenderHex));

  // The two literal envelopes must be complementary: same r, s_high = n - s_low
  // and only the recovery id changes. This validates the vectors themselves.
  REQUIRE(txSHigh() + txSLow() == curveN());
  REQUIRE(txSLow() <= halfN());
  REQUIRE(txSHigh() > halfN());
  REQUIRE(txR() > uint256_t(0));
  REQUIRE(txR() < curveN());
  REQUIRE(low.size() == high.size());
  REQUIRE_FALSE(low == high);
  REQUIRE_FALSE(Utils::sha3(low) == Utils::sha3(high));

  // Signature-level predicate: low-S accepted, high-S rejected for either
  // recovery id.
  REQUIRE(Secp256k1::verifySig(txR(), txSLow(), 0));
  REQUIRE(Secp256k1::verifySig(txR(), txSLow(), 1));
  REQUIRE_FALSE(Secp256k1::verifySig(txR(), txSHigh(), 0));
  REQUIRE_FALSE(Secp256k1::verifySig(txR(), txSHigh(), 1));

  // Both encodings still recover the same sender through the generic recovery
  // primitive that ECRECOVER is built on.
  const Signature lowSig = Secp256k1::makeSig(txR(), txSLow(), 0);
  const Signature highSig = Secp256k1::makeSig(txR(), txSHigh(), 1);
  REQUIRE(Secp256k1::toAddress(Secp256k1::recover(lowSig, msgHash)) == sender);
  REQUIRE(Secp256k1::toAddress(Secp256k1::recover(highSig, msgHash)) == sender);

  // Low-S parses in both modes and keeps its exact bytes, hash and sender.
  // tx.hash() must be the sha3 of the untouched input envelope, and parsing
  // must not mutate the caller's buffer.
  for (bool verify : {false, true}) {
    const TxBlock tx(low, 1, verify);
    REQUIRE(tx.getFrom() == sender);
    REQUIRE(tx.hash() == Hash(Hex::toBytes(kLowTxHashHex)));
    REQUIRE(tx.hash() == Utils::sha3(low));
    REQUIRE(tx.rlpSerialize() == low);
  }
  REQUIRE(low == lowTxBytes());

  // The raw-bytes constructor verifies unconditionally: the high-S twin must
  // throw in BOTH modes. verifySig=false is the mode used by proposal,
  // finalization, cached and replayed transactions.
  REQUIRE_THROWS_AS(TxBlock(high, 1, true), DynamicException);
  REQUIRE_THROWS_AS(TxBlock(high, 1, false), DynamicException);
  REQUIRE(high == highTxBytes());
}

TEST_CASE("Transaction signature scalar boundaries",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality]"
          "[tx-low-s-canonicality-scalars]") {
  const uint256_t n = curveN();
  const uint256_t half = halfN();
  REQUIRE(half == n / uint256_t(2));
  REQUIRE(half + uint256_t(1) < n);

  // Recovery id must be exactly 0 or 1.
  REQUIRE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 0));
  REQUIRE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 1));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 2));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 27));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 28));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 255));

  // r must be in the open interval (0, n).
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(0), half, 0));
  REQUIRE(Secp256k1::verifySig(uint256_t(1), half, 0));
  REQUIRE(Secp256k1::verifySig(n - uint256_t(1), half, 0));
  REQUIRE_FALSE(Secp256k1::verifySig(n, half, 0));

  // s must be in the closed interval [1, n/2].
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), uint256_t(0), 0));
  REQUIRE(Secp256k1::verifySig(uint256_t(1), uint256_t(1), 0));
  REQUIRE(Secp256k1::verifySig(uint256_t(1), half, 0));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), half + uint256_t(1), 0));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), n - uint256_t(1), 0));
  REQUIRE_FALSE(Secp256k1::verifySig(uint256_t(1), n, 0));
}

TEST_CASE("Manual construction still emits canonical low-S",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality]") {
  const PrivKey priv = Hash(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001"));
  const Address from = Secp256k1::toAddress(Secp256k1::toUPub(priv));
  const Address to(Hex::toBytes("1234567890123456789012345678901234567890"));

  TxBlock tx(to, from, Bytes{}, 1, 7, 0, 0, 0, 21000, priv);
  Bytes raw = tx.rlpSerialize();
  REQUIRE(tx.getFrom() == from);

  // The serialized transaction round-trips through the strict constructor.
  const TxBlock reparsed(raw, 1, true);
  REQUIRE(reparsed.getFrom() == from);
  REQUIRE(reparsed.hash() == tx.hash());
  REQUIRE(reparsed.rlpSerialize() == raw);
}

TEST_CASE("ECRECOVER precompile keeps accepting high-S recovery",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality]") {
  const Hash msgHash = Utils::sha3(signingPreimage());
  const Signature lowSig = Secp256k1::makeSig(txR(), txSLow(), 0);
  const Signature highSig = Secp256k1::makeSig(txR(), txSHigh(), 1);

  const Bytes senderBytes = Hex::toBytes(kSenderHex);
  Bytes expected(32, 0);
  std::copy(senderBytes.begin(), senderBytes.end(), expected.begin() + 12);

  // ECRECOVER is the generic recovery precompile; unlike the transaction
  // parser it must keep accepting high-S signatures. This View<Bytes> overload
  // is the byte-oriented precompile entry that a contract call dispatches to.
  //
  // ECRECOVER maps the v byte to the recovery id (27 -> 0, 28 -> 1), so only
  // the canonical pairings recover the sender: (r, s_low, 27) and its
  // complementary malleation (r, n - s_low, 28). The crossed pairings
  // (r, s_low, 28) and (r, n - s_low, 27) recover the same unrelated key,
  // which is pinned here as an independent literal.
  const Bytes otherBytes = Hex::toBytes("271e683127adf92bf5967b06b4fdba898d496ded");
  Bytes otherExpected(32, 0);
  std::copy(otherBytes.begin(), otherBytes.end(), otherExpected.begin() + 12);

  // The canonical low-S encoding recovers the sender.
  {
    Bytes input = ecrecoverInput(msgHash, lowSig, 27);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == expected);
  }
  // Its high-S malleated twin (recovery id flipped) still recovers the sender.
  {
    Bytes input = ecrecoverInput(msgHash, highSig, 28);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == expected);
  }
  // The crossed pairings must not recover the sender; both recover the same
  // unrelated key. A precompile that rejected high-S outright would return
  // empty output for (highSig, 27), so the non-empty other-key assertion also
  // proves full high-S recovery is still performed.
  {
    Bytes input = ecrecoverInput(msgHash, lowSig, 28);
    Gas gas(1'000'000);
    const Bytes out = precompiles::ecrecover(View<Bytes>(input), gas);
    REQUIRE(out == otherExpected);
    REQUIRE(out != expected);
  }
  {
    Bytes input = ecrecoverInput(msgHash, highSig, 27);
    Gas gas(1'000'000);
    const Bytes out = precompiles::ecrecover(View<Bytes>(input), gas);
    REQUIRE(out == otherExpected);
    REQUIRE(out != expected);
  }

  // Invalid recovery ids and out-of-range scalars return empty output.
  {
    Bytes input = ecrecoverInput(msgHash, lowSig, 26);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
  {
    Bytes input = ecrecoverInput(msgHash, lowSig, 29);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
  {
    const Signature zeroR = Secp256k1::makeSig(uint256_t(0), txSLow(), 0);
    Bytes input = ecrecoverInput(msgHash, zeroR, 27);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
  {
    const Signature nR = Secp256k1::makeSig(curveN(), txSLow(), 0);
    Bytes input = ecrecoverInput(msgHash, nR, 27);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
  {
    const Signature zeroS = Secp256k1::makeSig(txR(), uint256_t(0), 0);
    Bytes input = ecrecoverInput(msgHash, zeroS, 27);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
  {
    const Signature nS = Secp256k1::makeSig(txR(), curveN(), 0);
    Bytes input = ecrecoverInput(msgHash, nS, 27);
    Gas gas(1'000'000);
    REQUIRE(precompiles::ecrecover(View<Bytes>(input), gas) == Bytes{});
  }
}

TEST_CASE("ECRECOVER keeps accepting high-S through a contract call",
          "[tx-low-s-canonicality][tx-low-s-canonicality-ecrecover-contract]") {
  const std::string root =
    SDKTestSuite::createTestDumpPath("lowSEcrecoverContract");
  EcrecoverCallFixture fixture(root);

  const Hash msgHash = Utils::sha3(signingPreimage());
  const Signature lowSig = Secp256k1::makeSig(txR(), txSLow(), 0);
  const Signature highSig = Secp256k1::makeSig(txR(), txSHigh(), 1);

  const Bytes senderBytes = Hex::toBytes(kSenderHex);
  Bytes expected(32, 0);
  std::copy(senderBytes.begin(), senderBytes.end(), expected.begin() + 12);

  // The canonical pairing (lowSig, 27) and its complementary high-S malleation
  // (highSig, 28) recover the sender through the EVM STATICCALL -> precompile
  // 0x01 dispatch. The crossed pairings (lowSig, 28) and (highSig, 27) recover
  // the same unrelated key. A transaction-only low-S rule that leaked into
  // ECRECOVER would make the high-S contract call return empty output instead
  // of the other key, so the non-empty other-key assertion exercises real
  // high-S recovery through the contract path.
  const Bytes otherBytes = Hex::toBytes("271e683127adf92bf5967b06b4fdba898d496ded");
  Bytes otherExpected(32, 0);
  std::copy(otherBytes.begin(), otherBytes.end(), otherExpected.begin() + 12);

  {
    const ContractCallOutcome outcome = fixture.call(ecrecoverInput(msgHash, lowSig, 27));
    REQUIRE(outcome.succeeded);
    REQUIRE(outcome.output == expected);
  }
  {
    const ContractCallOutcome outcome = fixture.call(ecrecoverInput(msgHash, highSig, 28));
    REQUIRE(outcome.succeeded);
    REQUIRE(outcome.output == expected);
  }
  {
    const ContractCallOutcome outcome = fixture.call(ecrecoverInput(msgHash, lowSig, 28));
    REQUIRE(outcome.succeeded);
    REQUIRE(outcome.output == otherExpected);
    REQUIRE(outcome.output != expected);
  }
  {
    const ContractCallOutcome outcome = fixture.call(ecrecoverInput(msgHash, highSig, 27));
    REQUIRE(outcome.succeeded);
    REQUIRE(outcome.output == otherExpected);
    REQUIRE(outcome.output != expected);
  }

  // Invalid recovery ids return empty returndata through the same contract
  // route (a successful precompile call with zero-length output).
  for (const uint8_t vByte : {uint8_t(26), uint8_t(29)}) {
    const Bytes input = ecrecoverInput(msgHash, highSig, vByte);
    const ContractCallOutcome outcome = fixture.call(input);
    REQUIRE(outcome.succeeded);
    REQUIRE(outcome.output.empty());
  }
}

TEST_CASE("CheckTx and recheck reject the high-S twin without state changes",
          "[tx-low-s-canonicality][tx-low-s-canonicality-checktx]") {
  const std::string path = SDKTestSuite::createTestDumpPath("lowSCheckTx");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const FreshTxFixture fixture = makeFreshTx(options.getChainID());
  state.setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(fixture.sender);
  const uint64_t nonceBefore = state.getNativeNonce(fixture.sender);
  const uint64_t heightBefore = state.getHeight();
  const Bytes lowSnapshot = fixture.low;
  const Bytes highSnapshot = fixture.high;

  // The derived twin really is the high-S malleation of the same preimage.
  REQUIRE(fixture.high != fixture.low);
  REQUIRE(fixture.high.size() == fixture.low.size());
  REQUIRE(fixture.high[fixture.high.size() - 67] != fixture.low[fixture.low.size() - 67]);
  REQUIRE(trailingS(fixture.high) > halfN());
  REQUIRE(trailingS(fixture.low) <= halfN());
  REQUIRE(trailingS(fixture.high) == curveN() - trailingS(fixture.low));
  REQUIRE_THROWS_AS(TxBlock(fixture.high, fixture.chainId, false), DynamicException);

  int64_t gasWanted = 0;
  bool accept = false;

  // CheckTx accepts the canonical low-S transaction and records it.
  blockchain.checkTx(fixture.low, false, gasWanted, accept);
  REQUIRE(accept);
  REQUIRE(blockchain.getUnconfirmedTx(fixture.lowHash) != nullptr);
  REQUIRE(blockchain.getUnconfirmedTx(fixture.highHash) == nullptr);
  REQUIRE(state.getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(state.getNativeNonce(fixture.sender) == nonceBefore);

  // CheckTx rejects the high-S twin outright (it cannot even be parsed).
  accept = true;
  blockchain.checkTx(fixture.high, false, gasWanted, accept);
  REQUIRE_FALSE(accept);
  REQUIRE(blockchain.getUnconfirmedTx(fixture.highHash) == nullptr);
  REQUIRE(state.getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(state.getNativeNonce(fixture.sender) == nonceBefore);

  // Recheck of the canonical transaction still succeeds...
  accept = false;
  blockchain.checkTx(fixture.low, true, gasWanted, accept);
  REQUIRE(accept);
  REQUIRE(blockchain.getUnconfirmedTx(fixture.lowHash) != nullptr);

  // ...while recheck of the high-S twin is rejected. A recheck of an unknown
  // hash falls back to parsing with verifySig=false, which must still reject.
  accept = true;
  blockchain.checkTx(fixture.high, true, gasWanted, accept);
  REQUIRE_FALSE(accept);
  REQUIRE(blockchain.getUnconfirmedTx(fixture.highHash) == nullptr);
  REQUIRE(state.getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(state.getNativeNonce(fixture.sender) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
  // The rejected envelope must not have been mutated in place by the parser.
  REQUIRE(fixture.low == lowSnapshot);
  REQUIRE(fixture.high == highSnapshot);

  // A control chain with the same funded account and no transaction at all
  // has exactly the same account state: rejecting the high-S twin left the
  // account untouched.
  const std::string controlPath = SDKTestSuite::createTestDumpPath("lowSCheckTxControl");
  const Options controlOptions = SDKTestSuite::getOptionsForTest(controlPath);
  Blockchain control(controlOptions, controlPath);
  control.state().setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
  REQUIRE(control.state().getNativeBalance(fixture.sender) == state.getNativeBalance(fixture.sender));
  REQUIRE(control.state().getNativeNonce(fixture.sender) == state.getNativeNonce(fixture.sender));
  REQUIRE(control.state().getHeight() == state.getHeight());
  REQUIRE(control.getUnconfirmedTx(fixture.highHash) == nullptr);
  REQUIRE(control.getUnconfirmedTx(fixture.lowHash) == nullptr);
}

TEST_CASE("Block proposal build and validation reject the high-S twin",
          "[tx-low-s-canonicality][tx-low-s-canonicality-proposal]") {
  const std::string path = SDKTestSuite::createTestDumpPath("lowSProposal");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain blockchain(options, path);
  State& state = blockchain.state();

  const FreshTxFixture fixture = makeFreshTx(options.getChainID());
  state.setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
  const uint256_t balanceBefore = state.getNativeBalance(fixture.sender);
  const uint64_t nonceBefore = state.getNativeNonce(fixture.sender);
  const uint64_t heightBefore = state.getHeight();
  const Bytes lowSnapshot = fixture.low;
  const Bytes highSnapshot = fixture.high;
  const Bytes randomness(32, 0x42);

  CometBlock block;
  block.height = 10;
  block.timeNanos = 1700000000000000000ULL;
  block.hash = Bytes(32, 0x11);
  block.txs = {fixture.low, randomness};

  // PrepareProposal: the canonical transaction is selected, the high-S twin is
  // dropped because it cannot be parsed at all (verifySig=false).
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  blockchain.buildBlockProposal(1000000, block, noChange, txIds, injectTxs);
  REQUIRE_FALSE(noChange);
  REQUIRE(txIds == std::vector<size_t>{0});
  REQUIRE(injectTxs.size() == 1);
  REQUIRE(injectTxs.front().size() == 32);

  CometBlock highBlock = block;
  highBlock.txs[0] = fixture.high;
  bool highNoChange = true;
  std::vector<size_t> highTxIds;
  std::vector<Bytes> highInjectTxs;
  blockchain.buildBlockProposal(1000000, highBlock, highNoChange, highTxIds, highInjectTxs);
  REQUIRE(highTxIds.empty());
  REQUIRE(highInjectTxs.size() == 1);
  REQUIRE(highInjectTxs.front().size() == 32);

  // ProcessProposal: the low-S proposal is accepted, the high-S one is not.
  bool accept = false;
  blockchain.validateBlockProposal(block, accept);
  REQUIRE(accept);

  accept = true;
  blockchain.validateBlockProposal(highBlock, accept);
  REQUIRE_FALSE(accept);
  REQUIRE(state.getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(state.getNativeNonce(fixture.sender) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
  REQUIRE(fixture.low == lowSnapshot);
  REQUIRE(fixture.high == highSnapshot);

  // No-transaction control: the same funded account on a chain that never saw
  // any proposal keeps the identical account and chain state.
  const std::string controlPath = SDKTestSuite::createTestDumpPath("lowSProposalControl");
  const Options controlOptions = SDKTestSuite::getOptionsForTest(controlPath);
  Blockchain control(controlOptions, controlPath);
  control.state().setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
  REQUIRE(control.state().getNativeBalance(fixture.sender) == state.getNativeBalance(fixture.sender));
  REQUIRE(control.state().getNativeNonce(fixture.sender) == state.getNativeNonce(fixture.sender));
  REQUIRE(control.state().getHeight() == state.getHeight());
}

TEST_CASE("Cached block and getTx replay reject the high-S twin",
          "[tx-low-s-canonicality][tx-low-s-canonicality-cache]") {
  const std::string path = SDKTestSuite::createTestDumpPath("lowSCache");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  TxCacheProbe probe(options, path);

  const Bytes low = lowTxBytes();
  const Bytes high = highTxBytes();
  const Address sender(Hex::toBytes(kSenderHex));
  const Hash lowHash = Utils::sha3(low);

  // Simulate incomingBlock(): map the tx hash to (height, index), then cache
  // the finalized block built from the CometBFT RPC JSON.
  probe.putTxForTest(lowHash, 9, 0);
  const std::shared_ptr<const FinalizedBlock> cached = probe.cacheBlockForTest(rpcBlockWithTx(low));
  REQUIRE(cached != nullptr);
  REQUIRE(cached->getNHeight() == 9);
  REQUIRE(cached->getTxs().size() == 1);
  REQUIRE(cached->getTxs().front() != nullptr);
  REQUIRE(cached->getTxs().front()->getFrom() == sender);
  REQUIRE(cached->getTxs().front()->rlpSerialize() == low);

  // getTx() must reconstruct the very same canonical transaction from cache.
  const Blockchain::GetTxResultType result = probe.getTx(lowHash);
  REQUIRE(result.txBlockPtr != nullptr);
  REQUIRE(result.blockHeight == 9);
  REQUIRE(result.blockIndex == 0);
  REQUIRE(result.txBlockPtr->hash() == lowHash);
  REQUIRE(result.txBlockPtr->getFrom() == sender);
  REQUIRE(result.txBlockPtr->rlpSerialize() == low);

  // Caching a block whose transaction is the high-S twin must fail, and the
  // already-cached canonical block must remain intact.
  REQUIRE_THROWS_AS(probe.cacheBlockForTest(rpcBlockWithTx(high)), DynamicException);
  const Blockchain::GetTxResultType afterReject = probe.getTx(lowHash);
  REQUIRE(afterReject.txBlockPtr != nullptr);
  REQUIRE(afterReject.blockHeight == 9);
  REQUIRE(afterReject.txBlockPtr->rlpSerialize() == low);
  // The rejected replay must not mutate the caller's envelopes, must not create
  // an unconfirmed/relayed entry, and must not move the chain height.
  REQUIRE(high == highTxBytes());
  REQUIRE(low == lowTxBytes());
  REQUIRE(probe.getUnconfirmedTx(lowHash) == nullptr);
  REQUIRE(probe.getUnconfirmedTx(Utils::sha3(high)) == nullptr);
  REQUIRE(probe.state().getHeight() == 0);
}

TEST_CASE("Finalization replay rejects high-S and preserves low-S bytes",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality-replay]") {
  const Bytes low = lowTxBytes();
  const Bytes high = highTxBytes();
  const Address sender(Hex::toBytes(kSenderHex));
  const Bytes randomness(32, 0x42);

  // FinalizedBlock::fromCometBlock() is the FinalizeBlock path: it deserializes
  // every transaction with verifySig=false because the block is already final.
  CometBlock lowBlock;
  lowBlock.height = 9;
  lowBlock.timeNanos = 1700000000000000000ULL;
  lowBlock.hash = Bytes(32, 0x11);
  lowBlock.txs = {low, randomness};

  const FinalizedBlock lowFinalized = FinalizedBlock::fromCometBlock(lowBlock);
  REQUIRE(lowFinalized.getTxs().size() == 1);
  const auto& lowTx = lowFinalized.getTxs().front();
  REQUIRE(lowTx != nullptr);
  REQUIRE(lowTx->getFrom() == sender);
  REQUIRE(lowTx->hash() == Hash(Hex::toBytes(kLowTxHashHex)));
  REQUIRE(lowTx->rlpSerialize() == low);

  // The high-S twin must be rejected before the block is accepted, in the same
  // verifySig=false mode, and without needing a mempool entry.
  CometBlock highBlock = lowBlock;
  highBlock.txs[0] = high;
  REQUIRE_THROWS_AS(FinalizedBlock::fromCometBlock(highBlock), DynamicException);
  // Rejection leaves the caller's envelopes byte-identical and the low-S block
  // itself still parseable (the failed high-S replay has no side effects).
  REQUIRE(low == lowTxBytes());
  REQUIRE(high == highTxBytes());
  REQUIRE(highBlock.txs[0] == high);
  const FinalizedBlock lowAgain = FinalizedBlock::fromCometBlock(lowBlock);
  REQUIRE(lowAgain.getTxs().size() == 1);
  REQUIRE(lowAgain.getTxs().front()->rlpSerialize() == low);
}

TEST_CASE("RPC block replay rejects high-S and preserves low-S bytes",
          "[tx-low-s-canonicality][regression-tx-low-s-canonicality-replay]") {
  const Bytes low = lowTxBytes();
  const Bytes high = highTxBytes();
  const Address sender(Hex::toBytes(kSenderHex));

  // FinalizedBlock::fromRPC() is the block-query replay path used by
  // Blockchain::cacheBlock(); it also deserializes with verifySig=false.
  const FinalizedBlock lowFinalized = FinalizedBlock::fromRPC(rpcBlockWithTx(low));
  REQUIRE(lowFinalized.getTxs().size() == 1);
  const auto& lowTx = lowFinalized.getTxs().front();
  REQUIRE(lowTx != nullptr);
  REQUIRE(lowTx->getFrom() == sender);
  REQUIRE(lowTx->hash() == Hash(Hex::toBytes(kLowTxHashHex)));
  REQUIRE(lowTx->rlpSerialize() == low);

  REQUIRE_THROWS_AS(FinalizedBlock::fromRPC(rpcBlockWithTx(high)), DynamicException);
  // The rejected RPC replay neither mutates the envelopes nor corrupts the
  // low-S block that was already decoded successfully above.
  REQUIRE(low == lowTxBytes());
  REQUIRE(high == highTxBytes());
  const FinalizedBlock lowAgain = FinalizedBlock::fromRPC(rpcBlockWithTx(low));
  REQUIRE(lowAgain.getTxs().size() == 1);
  REQUIRE(lowAgain.getTxs().front()->rlpSerialize() == low);
}

// ---------------------------------------------------------------------------
// Rejecting the high-S twin must leave no observable
// trace. The first case compares the full live surface (nonce, balance, gas/fee
// and receipt records, logs, transaction index, mempool relay and the state
// root reported by getCurrentState) against an independent no-transaction
// control chain. The second case persists a snapshot, restarts from it and
// repeats the same comparison against a no-transaction control snapshot.
// Both drive only socket-free product entry points (CheckTx/recheck, proposal
// build/validation, finalization replay, block-cache replay, Storage, EventsDB
// and State snapshot save/load).
// ---------------------------------------------------------------------------

TEST_CASE("High-S rejection leaves gas, fee, receipt, log, index and state equal to a no-transaction control",
          "[tx-low-s-canonicality][low-s-state]") {
  const std::string path = SDKTestSuite::createTestDumpPath("lowSState");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  TxCacheProbe chain(options, path);
  State& state = chain.state();

  const FreshTxFixture fixture = makeFreshTx(options.getChainID());
  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  state.initChain(9, 1700000000, {{validatorPub, 10}});
  state.setBalance(fixture.sender, uint256_t(1000000000000000000ULL));

  const uint256_t balanceBefore = state.getNativeBalance(fixture.sender);
  const uint64_t nonceBefore = state.getNativeNonce(fixture.sender);
  const uint64_t heightBefore = state.getHeight();
  const uint64_t timeBefore = state.getTimeMicros();
  const Bytes lowSnapshot = fixture.low;
  const Bytes highSnapshot = fixture.high;

  // Drive every acceptance/replay entry point that can observe the high-S twin.
  int64_t gasWanted = 0;
  bool accept = true;
  chain.checkTx(fixture.high, false, gasWanted, accept);
  REQUIRE_FALSE(accept);
  accept = true;
  chain.checkTx(fixture.high, true, gasWanted, accept);
  REQUIRE_FALSE(accept);

  CometBlock highBlock;
  highBlock.height = 10;
  highBlock.timeNanos = 1700000000000000000ULL;
  highBlock.hash = Bytes(32, 0x33);
  highBlock.txs = {fixture.high, Bytes(32, 0x42)};
  bool noChange = true;
  std::vector<size_t> txIds;
  std::vector<Bytes> injectTxs;
  chain.buildBlockProposal(1000000, highBlock, noChange, txIds, injectTxs);
  REQUIRE(txIds.empty());
  bool acceptProposal = true;
  chain.validateBlockProposal(highBlock, acceptProposal);
  REQUIRE_FALSE(acceptProposal);
  REQUIRE_THROWS_AS(FinalizedBlock::fromCometBlock(highBlock), DynamicException);
  REQUIRE_THROWS_AS(chain.cacheBlockForTest(rpcBlockWithTx(fixture.high)), DynamicException);

  // No gas/fee or receipt record, no tx index, no relayed tx and no state move.
  REQUIRE_FALSE(chain.storage().getTxAdditionalData(fixture.highHash).has_value());
  REQUIRE_FALSE(chain.hasCachedTxForTest(fixture.highHash));
  REQUIRE(chain.getUnconfirmedTx(fixture.highHash) == nullptr);
  REQUIRE(state.getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(state.getNativeNonce(fixture.sender) == nonceBefore);
  REQUIRE(state.getHeight() == heightBefore);
  REQUIRE(state.getTimeMicros() == timeBefore);
  REQUIRE(fixture.low == lowSnapshot);
  REQUIRE(fixture.high == highSnapshot);

  // Independent no-transaction control with the same genesis and funding.
  const std::string controlPath = SDKTestSuite::createTestDumpPath("lowSStateControl");
  const Options controlOptions = SDKTestSuite::getOptionsForTest(controlPath);
  Blockchain control(controlOptions, controlPath);
  control.state().initChain(9, 1700000000, {{validatorPub, 10}});
  control.state().setBalance(fixture.sender, uint256_t(1000000000000000000ULL));

  REQUIRE(control.state().getNativeBalance(fixture.sender) == state.getNativeBalance(fixture.sender));
  REQUIRE(control.state().getNativeNonce(fixture.sender) == state.getNativeNonce(fixture.sender));
  REQUIRE(control.state().getHeight() == state.getHeight());
  REQUIRE(control.state().getTimeMicros() == state.getTimeMicros());
  REQUIRE_FALSE(control.storage().getTxAdditionalData(fixture.highHash).has_value());
  REQUIRE(control.getUnconfirmedTx(fixture.highHash) == nullptr);

  // State root: the tested chain reports exactly the control's height/appHash.
  uint64_t heightA = 0, versionA = 0, heightC = 0, versionC = 0;
  Bytes appHashA, appHashC;
  std::string semverA, semverC;
  chain.getCurrentState(heightA, appHashA, semverA, versionA);
  control.getCurrentState(heightC, appHashC, semverC, versionC);
  REQUIRE(heightA == heightC);
  REQUIRE(appHashA == appHashC);
  REQUIRE(semverA == semverC);
  REQUIRE(versionA == versionC);
  REQUIRE(heightA == heightBefore);

  // Logs: the would-be block hash has no log rows on either chain.
  auto emptyLogs = [](Blockchain& node) {
    json filter;
    filter["blockHash"] = "0x" + std::string(64, '1');
    json request;
    request["method"] = "eth_getLogs";
    request["params"] = json::array({filter});
    return node.eth_getLogs(request);
  };
  const json logsA = emptyLogs(chain);
  const json logsC = emptyLogs(control);
  REQUIRE(logsA.is_array());
  REQUIRE(logsA.empty());
  REQUIRE(logsC == logsA);

  // Non-vacuous controls: the same seams do report a canonical low-S record.
  chain.storage().putTxAdditionalData(
    TxAdditionalData{fixture.lowHash, 21000, true, fixture.sender});
  const std::optional<TxAdditionalData> lowRecord =
    chain.storage().getTxAdditionalData(fixture.lowHash);
  REQUIRE(lowRecord.has_value());
  REQUIRE(lowRecord->gasUsed == 21000);
  REQUIRE(lowRecord->hash == fixture.lowHash);
  REQUIRE_FALSE(chain.storage().getTxAdditionalData(fixture.highHash).has_value());

  chain.putTxForTest(fixture.lowHash, 9, 0);
  REQUIRE(chain.hasCachedTxForTest(fixture.lowHash));
  REQUIRE_FALSE(chain.hasCachedTxForTest(fixture.highHash));

  accept = false;
  chain.checkTx(fixture.low, false, gasWanted, accept);
  REQUIRE(accept);
  REQUIRE(chain.getUnconfirmedTx(fixture.lowHash) != nullptr);
  REQUIRE(chain.getUnconfirmedTx(fixture.highHash) == nullptr);
}

TEST_CASE("Persisted snapshot after high-S rejection equals a no-transaction control on reopen",
          "[tx-low-s-canonicality][low-s-durable]") {
  const Bytes validatorPub = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();

  const std::string path = SDKTestSuite::createTestDumpPath("lowSDurable");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  const FreshTxFixture fixture = makeFreshTx(options.getChainID());
  const std::string snapshotPath = path + "/rejected-snapshot";

  uint256_t balanceBefore = 0;
  uint64_t nonceBefore = 0;
  uint64_t heightBefore = 0;
  uint64_t timeBefore = 0;
  {
    TxCacheProbe chain(options, path);
    chain.state().initChain(9, 1700000000, {{validatorPub, 10}});
    chain.state().setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
    balanceBefore = chain.state().getNativeBalance(fixture.sender);
    nonceBefore = chain.state().getNativeNonce(fixture.sender);
    heightBefore = chain.state().getHeight();
    timeBefore = chain.state().getTimeMicros();
    REQUIRE(balanceBefore == uint256_t(1000000000000000000ULL));
    REQUIRE(heightBefore == 9);

    int64_t gasWanted = 0;
    bool accept = true;
    chain.checkTx(fixture.high, false, gasWanted, accept);
    REQUIRE_FALSE(accept);

    CometBlock highBlock;
    highBlock.height = 10;
    highBlock.timeNanos = 1700000000000000000ULL;
    highBlock.hash = Bytes(32, 0x44);
    highBlock.txs = {fixture.high, Bytes(32, 0x42)};
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injectTxs;
    chain.buildBlockProposal(1000000, highBlock, noChange, txIds, injectTxs);
    REQUIRE(txIds.empty());
    bool acceptProposal = true;
    chain.validateBlockProposal(highBlock, acceptProposal);
    REQUIRE_FALSE(acceptProposal);

    REQUIRE_FALSE(chain.storage().getTxAdditionalData(fixture.highHash).has_value());
    REQUIRE_FALSE(chain.hasCachedTxForTest(fixture.highHash));
    REQUIRE(chain.state().getNativeBalance(fixture.sender) == balanceBefore);
    REQUIRE(chain.state().getNativeNonce(fixture.sender) == nonceBefore);
    REQUIRE(chain.state().getHeight() == heightBefore);

    chain.state().saveSnapshot(snapshotPath);
  }

  // Control: same genesis/funding, no transaction at all, same snapshot step.
  const std::string controlPath = SDKTestSuite::createTestDumpPath("lowSDurableControl");
  const Options controlOptions = SDKTestSuite::getOptionsForTest(controlPath);
  const std::string controlSnapshotPath = controlPath + "/control-snapshot";
  {
    Blockchain control(controlOptions, controlPath);
    control.state().initChain(9, 1700000000, {{validatorPub, 10}});
    control.state().setBalance(fixture.sender, uint256_t(1000000000000000000ULL));
    control.state().saveSnapshot(controlSnapshotPath);
  }

  // Restart: reload the persisted snapshots into fresh Blockchain objects.
  const std::string reloadPath = SDKTestSuite::createTestDumpPath("lowSDurableReload");
  const Options reloadOptions = SDKTestSuite::getOptionsForTest(reloadPath);
  TxCacheProbe reloaded(reloadOptions, reloadPath);
  reloaded.state().initChain(9, 1700000000, {{validatorPub, 10}});
  reloaded.state().loadSnapshot(snapshotPath, false);

  const std::string controlReloadPath = SDKTestSuite::createTestDumpPath("lowSDurableControlReload");
  const Options controlReloadOptions = SDKTestSuite::getOptionsForTest(controlReloadPath);
  Blockchain controlReloaded(controlReloadOptions, controlReloadPath);
  controlReloaded.state().initChain(9, 1700000000, {{validatorPub, 10}});
  controlReloaded.state().loadSnapshot(controlSnapshotPath, false);

  REQUIRE(reloaded.state().getHeight() == controlReloaded.state().getHeight());
  REQUIRE(reloaded.state().getTimeMicros() == controlReloaded.state().getTimeMicros());
  REQUIRE(reloaded.state().getNativeBalance(fixture.sender) ==
          controlReloaded.state().getNativeBalance(fixture.sender));
  REQUIRE(reloaded.state().getNativeNonce(fixture.sender) ==
          controlReloaded.state().getNativeNonce(fixture.sender));

  // The reloaded account really is the funded pre-rejection account.
  REQUIRE(reloaded.state().getNativeBalance(fixture.sender) == balanceBefore);
  REQUIRE(reloaded.state().getNativeNonce(fixture.sender) == nonceBefore);
  REQUIRE(reloaded.state().getHeight() == heightBefore);
  REQUIRE(reloaded.state().getTimeMicros() == timeBefore);
  REQUIRE_FALSE(reloaded.storage().getTxAdditionalData(fixture.highHash).has_value());
  REQUIRE_FALSE(reloaded.hasCachedTxForTest(fixture.highHash));
  REQUIRE(reloaded.getUnconfirmedTx(fixture.highHash) == nullptr);

  uint64_t heightA = 0, versionA = 0, heightC = 0, versionC = 0;
  Bytes appHashA, appHashC;
  std::string semverA, semverC;
  reloaded.getCurrentState(heightA, appHashA, semverA, versionA);
  controlReloaded.getCurrentState(heightC, appHashC, semverC, versionC);
  REQUIRE(heightA == heightC);
  REQUIRE(appHashA == appHashC);
  REQUIRE(semverA == semverC);
  REQUIRE(versionA == versionC);
}
