/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the validation of the transaction chain ID.
//
// A canonical type-2 transaction carries the chain ID it was signed for. Every
// product path that parses transaction bytes - the direct TxBlock constructor,
// FinalizeBlock replay via FinalizedBlock::fromCometBlock(), historical
// block-query replay via FinalizedBlock::fromRPC(), and the mirror-mempool reuse
// path - must reject an envelope whose parsed chain ID differs from the domain
// it is being admitted into, while leaving a matching-domain transaction
// byte-for-byte intact (sender, hash, serialization and signing preimage).
//
// This file uses no network: no sockets, HTTP,
// P2P or CometBFT facilities are used. The CometBlock and JSON-RPC fixtures are
// built by hand and fed to the real product constructors. Every private key,
// chain ID, destination and RPC field below is an independent literal, and the
// sender is recovered from the private key by the test, so a broken parser
// cannot make the oracle agree with the defect.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/comet.h"
#include "libs/base64.hpp"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/tx.h"
#include "utils/uintconv.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint64_t kChainIdA = 1337;
constexpr uint64_t kChainIdB = 1338;

struct SignedFixture {
  PrivKey priv;
  Address sender;
  Address to;
  Bytes raw;
};

// Builds a canonical type-2 envelope through the product's signing constructor.
// The private key, chain ID and destination are independent literals; the sender
// is derived from the private key so the oracle does not trust the parser.
SignedFixture makeSignedTx(const uint64_t chainId) {
  SignedFixture fixture;
  fixture.priv = Hash(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000001"));
  fixture.sender = Secp256k1::toAddress(Secp256k1::toUPub(fixture.priv));
  fixture.to = Address(Hex::toBytes("1234567890123456789012345678901234567890"));
  TxBlock tx(
    fixture.to, fixture.sender, Bytes{}, chainId, uint256_t(0), uint256_t(0),
    uint256_t(1000000000000ULL), uint256_t(1000000000000ULL), uint256_t(21000), fixture.priv);
  fixture.raw = tx.rlpSerialize();
  return fixture;
}

// CometBFT block with the given real transactions plus the trailing 32-byte
// block randomness entry that both replay constructors expect.
CometBlock makeCometBlock(const std::vector<Bytes>& txs) {
  CometBlock block;
  block.height = 9;
  block.timeNanos = 1700000000000000000ULL;
  block.proposerAddr = Bytes(20, 0x0b);
  block.hash = Bytes(32, 0x0a);
  block.txs = txs;
  block.txs.push_back(Bytes(32, 0x42));
  return block;
}

// CometBFT `/block` JSON-RPC response. The real transactions occupy the leading
// entries and the trailing entry is the 32-byte block randomness, matching the
// layout that both the baseline and fixed fromRPC() loops consume.
json makeRpcBlock(const std::vector<Bytes>& txs) {
  json ret;
  ret["result"]["block_id"]["hash"] = std::string(64, 'a');
  ret["result"]["block"]["header"]["height"] = std::string("9");
  ret["result"]["block"]["header"]["time"] = std::string("2025-01-15T16:46:34.326703208Z");
  ret["result"]["block"]["header"]["proposer_address"] = std::string(40, 'b');
  ret["result"]["block"]["header"]["last_block_id"]["hash"] = std::string();
  ret["result"]["block"]["data"]["txs"] = json::array();
  for (const auto& tx : txs) {
    ret["result"]["block"]["data"]["txs"].push_back(
      base64::encode_into<std::string>(tx.begin(), tx.end()));
  }
  const Bytes randomness(32, 0x42);
  ret["result"]["block"]["data"]["txs"].push_back(
    base64::encode_into<std::string>(randomness.begin(), randomness.end()));
  return ret;
}

} // namespace

TEST_CASE("Type-2 chain domain is enforced on every transaction parse and replay path",
          "[tx-chain-domain-validation]") {
  const SignedFixture a = makeSignedTx(kChainIdA);
  const SignedFixture b = makeSignedTx(kChainIdB);

  SECTION("matching domain preserves sender, hash, serialization and preimage") {
    for (const bool verifySig : {false, true}) {
      const TxBlock parsed(a.raw, kChainIdA, verifySig);
      REQUIRE(parsed.getChainId() == kChainIdA);
      REQUIRE(parsed.getFrom() == a.sender);
      REQUIRE(parsed.getTo() == a.to);
      REQUIRE(parsed.hash() == Utils::sha3(a.raw));
      REQUIRE(parsed.rlpSerialize() == a.raw);
      // Independent preimage oracle: recover the sender from the signature using
      // only the unsigned serialization the parser exposes as the message hash.
      const Signature sig = Secp256k1::makeSig(parsed.getR(), parsed.getS(), parsed.getV());
      const Hash preimage = Utils::sha3(parsed.rlpSerializeUnsigned());
      REQUIRE(Secp256k1::toAddress(Secp256k1::recover(sig, preimage)) == a.sender);
    }
  }

  SECTION("wrong domain is rejected in both verifySig modes") {
    REQUIRE_THROWS_AS(TxBlock(a.raw, kChainIdB, false), DynamicException);
    REQUIRE_THROWS_AS(TxBlock(a.raw, kChainIdB, true), DynamicException);
  }

  SECTION("FinalizeBlock replay rejects a mixed-domain block") {
    const CometBlock block = makeCometBlock({a.raw, b.raw});
    REQUIRE_THROWS_AS(FinalizedBlock::fromCometBlock(block), DynamicException);
  }

  SECTION("historical RPC replay rejects a mixed-domain block") {
    REQUIRE_THROWS_AS(FinalizedBlock::fromRPC(makeRpcBlock({a.raw, b.raw})), DynamicException);
  }

  SECTION("matching domain is accepted by both replay paths") {
    const FinalizedBlock fromComet = FinalizedBlock::fromCometBlock(makeCometBlock({a.raw}));
    REQUIRE(fromComet.getTxs().size() == 1u);
    REQUIRE(fromComet.getTxs()[0]->getChainId() == kChainIdA);
    REQUIRE(fromComet.getTxs()[0]->getFrom() == a.sender);

    const FinalizedBlock fromRpc = FinalizedBlock::fromRPC(makeRpcBlock({a.raw}));
    REQUIRE(fromRpc.getTxs().size() == 1u);
    REQUIRE(fromRpc.getTxs()[0]->getChainId() == kChainIdA);
    REQUIRE(fromRpc.getTxs()[0]->getFrom() == a.sender);
  }

  SECTION("reused mirror objects are validated and no partial publication occurs") {
    std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash> mempool;
    auto blockA = std::make_shared<TxBlock>(a.raw, kChainIdA, false);
    auto blockB = std::make_shared<TxBlock>(b.raw, kChainIdB, false);
    mempool.emplace(blockA->hash(), blockA);
    mempool.emplace(blockB->hash(), blockB);

    const CometBlock block = makeCometBlock({a.raw, b.raw});
    REQUIRE_THROWS_AS(FinalizedBlock::fromCometBlock(block, &mempool), DynamicException);

    // Neither entry may be drained: a failed finalization must not publish a
    // partially consumed mirror mempool.
    REQUIRE(mempool.size() == 2u);
    REQUIRE(mempool.count(blockA->hash()) == 1u);
    REQUIRE(mempool.count(blockB->hash()) == 1u);
  }
}
