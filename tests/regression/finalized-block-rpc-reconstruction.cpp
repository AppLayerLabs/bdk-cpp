/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the reconstruction of finalized blocks from RPC.
//
// Two independent behaviours are exercised here, both through real product
// code (no source inspection, no re-implemented logic in the test):
//
// 1. Reconstruction. A CometBFT `/block` payload carries the block's real
//    transactions followed by a single trailing 32-byte block-randomness item.
//    FinalizedBlock::fromRPC() must keep every real transaction at Comet
//    indices 0..n-1 and exclude only that final randomness entry. The test
//    feeds hand-built payloads with 0, 1, 2 and 5 real transactions through
//    Blockchain::cacheBlock() (the production RPC-reconstruction entry point,
//    which is exactly `FinalizedBlock::fromRPC(block, options_.getChainID())`)
//    and then reads the transactions back out through the indexed lookup API.
//
// 2. Indexed lookup. Blockchain::getTxByBlockNumberAndIndex() and
//    getTxByBlockHashAndIndex() must return the transaction at a valid index
//    and must return the documented null result - not an out-of-bounds vector
//    access - for an index at or beyond the transaction count. On the unfixed
//    tree both functions index `bp->getTxs()[blockIndex]` unconditionally, so
//    the out-of-range cases below read past the end of the transaction vector:
//    for the zero-transaction block that is a null dereference and for the
//    populated blocks it is a heap-buffer-overflow (deterministically caught by
//    the ASan/UBSan profile). After the fix they return an empty result and
//    leave the cache untouched.
//
//    The old code additionally discards cacheBlock()'s return value on an
//    indexed-lookup cache miss, leaving `bp` null and dereferencing it. That
//    branch requires a successful `block_by_hash`/`block` RPC round trip
//    (getBlockRPC() is non-virtual and its only injection seam,
//    httpStartForTest_, is not consulted by getBlockRPC()); driving it here
//    would open a socket and block on the 10 s rpcSyncCall() timeout, so it is
//    deliberately not exercised in this networkless test. The fix adopts the
//    returned pointer; the reachable defect (the missing bounds check) is what
//    this check covers.
//
// Chain-domain validation: cacheBlock() reconstructs with the node's configured
// chain ID, so a block whose transactions are signed for a different domain
// must be rejected before anything is cached or reported. The mismatch case
// below asserts the throw and the unchanged cache, and the matching-domain case
// asserts acceptance, so the rejection cannot be an artefact of the fixture.
//
// This translation unit never constructs a CometBFT node, never starts the
// Blockchain (no HTTP bind, no P2P, no RPC) and never performs network I/O. It
// is auto-registered into bdkd-tests by the tests/regression/*.cpp glob.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/blockchain.h"
#include "core/comet.h"
#include "libs/base64.hpp"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/hex.h"
#include "utils/tx.h"
#include "utils/utils.h"

#include "../sdktestsuite.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {

using TxBytes = std::vector<Bytes>;

/// The single trailing 32-byte block-randomness item CometBFT appends to every
/// block's transaction list. It is never a transaction.
Bytes blockRandomness() { return Bytes(32, 0x42); }

/// CometBFT `/block` JSON-RPC payload. `realTxs` occupy the leading entries and
/// the trailing entry is the block randomness, matching the layout that
/// FinalizedBlock::fromRPC() consumes in production.
json makeRpcBlock(const uint64_t height, const std::string& blockHashHex, const TxBytes& realTxs) {
  json ret;
  ret["result"]["block_id"]["hash"] = blockHashHex;
  ret["result"]["block"]["header"]["height"] = std::to_string(height);
  ret["result"]["block"]["header"]["time"] = std::string("2025-01-15T16:46:34.326703208Z");
  ret["result"]["block"]["header"]["proposer_address"] = std::string(40, 'b');
  ret["result"]["block"]["header"]["last_block_id"]["hash"] = std::string();
  ret["result"]["block"]["data"]["txs"] = json::array();
  for (const auto& tx : realTxs) {
    ret["result"]["block"]["data"]["txs"].push_back(
      base64::encode_into<std::string>(tx.begin(), tx.end()));
  }
  const Bytes randomness = blockRandomness();
  ret["result"]["block"]["data"]["txs"].push_back(
    base64::encode_into<std::string>(randomness.begin(), randomness.end()));
  return ret;
}

struct SignedFixture {
  PrivKey priv;
  Address sender;
  Address to;
  Bytes raw;
};

/// Builds a canonical type-2 envelope for `chainId` through the product's own
/// signing constructor. The sender is recovered from the private key by the
/// product, and `seedHex` (two hex digits appended to a 62-zero key) keeps each
/// fixture's sender, and therefore its serialization and hash, distinct.
SignedFixture makeSignedTx(const uint64_t chainId, const std::string& seedHex) {
  SignedFixture fixture;
  std::string keyHex(62, '0');
  keyHex += seedHex;
  fixture.priv = Hash(Hex::toBytes(keyHex));
  fixture.sender = Secp256k1::toAddress(Secp256k1::toUPub(fixture.priv));
  fixture.to = Address(Hex::toBytes("1234567890123456789012345678901234567890"));
  TxBlock tx(
    fixture.to, fixture.sender, Bytes{}, chainId, uint256_t(0), uint256_t(0),
    uint256_t(1000000000000ULL), uint256_t(1000000000000ULL), uint256_t(21000), fixture.priv);
  fixture.raw = tx.rlpSerialize();
  return fixture;
}

/// Exposes the protected reconstruction/cache surface so the oracle can drive
/// the same entry points production uses and observe cache state afterwards.
/// No Blockchain::start() is ever called, so no listener is opened.
class FinalizedBlockRpcProbe : public Blockchain {
  public:
    using Blockchain::Blockchain;
    using Blockchain::cacheBlock;

    std::shared_ptr<const FinalizedBlock> cachedAt(const uint64_t height) {
      return this->fbCache_.getByHeight(height);
    }

    std::shared_ptr<const FinalizedBlock> cachedByHash(const Hash& hash) {
      return this->fbCache_.getByHash(hash);
    }
};

struct BlockCase {
  uint64_t height;
  std::string hashHex;
  TxBytes txs;
};

} // namespace

TEST_CASE("Finalized block indexed RPC reconstruction preserves every transaction and bounds every index",
          "[finalized-block-rpc-reconstruction]") {
  const std::string path = SDKTestSuite::createTestDumpPath("finalizedBlockRpcReconstruction");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  FinalizedBlockRpcProbe probe(options, path);
  const uint64_t chainId = options.getChainID();

  const SignedFixture txA = makeSignedTx(chainId, "01");
  const SignedFixture txB = makeSignedTx(chainId, "02");
  const SignedFixture txC = makeSignedTx(chainId, "03");
  const SignedFixture txD = makeSignedTx(chainId, "04");
  const SignedFixture txE = makeSignedTx(chainId, "05");
  const TxBytes fiveTxs{txA.raw, txB.raw, txC.raw, txD.raw, txE.raw};

  SECTION("reconstruction keeps every real transaction and excludes only the trailing randomness") {
    const std::vector<BlockCase> cases{
      {401u, std::string(64, '1'), TxBytes{}},
      {402u, std::string(64, '2'), TxBytes{txA.raw}},
      {403u, std::string(64, '3'), TxBytes{txA.raw, txB.raw}},
      {404u, std::string(64, '4'), fiveTxs},
    };
    for (const BlockCase& c : cases) {
      const json block = makeRpcBlock(c.height, c.hashHex, c.txs);
      const std::shared_ptr<const FinalizedBlock> bp = probe.cacheBlock(block);
      REQUIRE(bp != nullptr);
      REQUIRE(bp->getNHeight() == c.height);
      // Exactly the real transactions, at Comet indices 0..n-1.
      REQUIRE(bp->getTxs().size() == c.txs.size());
      for (std::size_t i = 0; i < c.txs.size(); ++i) {
        REQUIRE(bp->getTxs()[i] != nullptr);
        REQUIRE(bp->getTxs()[i]->hash() == Utils::sha3(c.txs[i]));
        REQUIRE(bp->getTxs()[i]->rlpSerialize() == c.txs[i]);
      }
      // The final randomness item is never reported as a transaction.
      const Hash randomnessHash = Utils::sha3(blockRandomness());
      for (const auto& reported : bp->getTxs()) {
        REQUIRE(reported->hash() != randomnessHash);
      }
    }
  }

  SECTION("indexed lookup by block number returns first, middle and last transactions") {
    const std::vector<TxBytes> blocks{TxBytes{txA.raw}, TxBytes{txA.raw, txB.raw}, fiveTxs};
    uint64_t height = 420;
    char hashChar = 'a';
    for (const TxBytes& txs : blocks) {
      const json block = makeRpcBlock(height, std::string(64, hashChar++), txs);
      REQUIRE(probe.cacheBlock(block) != nullptr);
      for (std::size_t i = 0; i < txs.size(); ++i) {
        const Blockchain::GetTxResultType result =
          probe.getTxByBlockNumberAndIndex(height, static_cast<uint64_t>(i));
        REQUIRE(result.txBlockPtr != nullptr);
        REQUIRE(result.txBlockPtr->hash() == Utils::sha3(txs[i]));
        REQUIRE(result.blockIndex == static_cast<uint64_t>(i));
        REQUIRE(result.blockHeight == height);
      }
      ++height;
    }
  }

  SECTION("indexed lookup by block hash returns first, middle and last transactions") {
    const std::vector<TxBytes> blocks{TxBytes{txA.raw}, TxBytes{txA.raw, txB.raw}, fiveTxs};
    uint64_t height = 430;
    char hashChar = 'a';
    for (const TxBytes& txs : blocks) {
      const json block = makeRpcBlock(height, std::string(64, hashChar++), txs);
      const std::shared_ptr<const FinalizedBlock> bp = probe.cacheBlock(block);
      REQUIRE(bp != nullptr);
      const Hash blockHash = bp->getHash();
      for (std::size_t i = 0; i < txs.size(); ++i) {
        const Blockchain::GetTxResultType result =
          probe.getTxByBlockHashAndIndex(blockHash, static_cast<uint64_t>(i));
        REQUIRE(result.txBlockPtr != nullptr);
        REQUIRE(result.txBlockPtr->hash() == Utils::sha3(txs[i]));
        REQUIRE(result.blockIndex == static_cast<uint64_t>(i));
        REQUIRE(result.blockHeight == height);
      }
      ++height;
    }
  }

  // Regression check. In the old code the first lookup below
  // dereferences `bp->getTxs()[0]` on an empty transaction vector (null pointer)
  // and the later ones index past the end of a populated vector.
  SECTION("out-of-range indices return a null result without crash or cache mutation") {
    // Order matters for the old code: the single-transaction block below has
    // a transaction vector of capacity 1, so index 1 is a guaranteed
    // heap-buffer-overflow under ASan. The empty block's index 0 dereferences a
    // null `data()`. The five-transaction block comes last because index 5 may
    // land inside the vector's spare capacity and is therefore not deterministic
    // on its own; it is still a real out-of-range access and must return null.
    const std::vector<BlockCase> cases{
      {441u, std::string(64, 'f'), TxBytes{txA.raw}},
      {440u, std::string(64, 'e'), TxBytes{}},
      {442u, std::string(64, '0'), fiveTxs},
    };
    for (const BlockCase& c : cases) {
      const json block = makeRpcBlock(c.height, c.hashHex, c.txs);
      const std::shared_ptr<const FinalizedBlock> bp = probe.cacheBlock(block);
      REQUIRE(bp != nullptr);
      const Hash blockHash = bp->getHash();

      const std::vector<uint64_t> outOfRange{
        static_cast<uint64_t>(c.txs.size()),
        static_cast<uint64_t>(c.txs.size()) + 1u,
        std::numeric_limits<uint64_t>::max(),
      };
      for (const uint64_t badIndex : outOfRange) {
        const Blockchain::GetTxResultType byNumber =
          probe.getTxByBlockNumberAndIndex(c.height, badIndex);
        CHECK(byNumber.txBlockPtr == nullptr);

        const Blockchain::GetTxResultType byHash =
          probe.getTxByBlockHashAndIndex(blockHash, badIndex);
        CHECK(byHash.txBlockPtr == nullptr);
      }

      // A rejected index must not evict, replace or grow the cached block.
      REQUIRE(probe.cachedAt(c.height) == bp);
      REQUIRE(probe.cachedByHash(blockHash) == bp);
      REQUIRE(probe.cachedAt(c.height)->getTxs().size() == c.txs.size());
    }
  }

  SECTION("a configured-chain mismatch is rejected before caching or reporting") {
    const SignedFixture foreign = makeSignedTx(chainId + 1, "09");
    const uint64_t height = 460;
    const json block = makeRpcBlock(height, std::string(64, '7'), TxBytes{foreign.raw});
    REQUIRE_THROWS_AS(probe.cacheBlock(block), DynamicException);
    REQUIRE(probe.cachedAt(height) == nullptr);

    // The same shape with the node's own domain is accepted, so the rejection
    // above is caused by the domain and not by the fixture.
    const json accepted = makeRpcBlock(height + 1, std::string(64, '8'), TxBytes{txA.raw});
    const std::shared_ptr<const FinalizedBlock> bp = probe.cacheBlock(accepted);
    REQUIRE(bp != nullptr);
    REQUIRE(bp->getTxs().size() == 1u);
    REQUIRE(bp->getTxs()[0]->getChainId() == chainId);
  }

  SECTION("malformed Comet RPC payloads are rejected without cache mutation") {
    const uint64_t height = 480;
    const std::string hashHex(64, 'c');

    // Header height that cannot be parsed.
    json badHeight = makeRpcBlock(height, hashHex, TxBytes{txA.raw});
    badHeight["result"]["block"]["header"]["height"] = std::string("not-a-number");
    REQUIRE_THROWS(probe.cacheBlock(badHeight));
    REQUIRE(probe.cachedAt(height) == nullptr);

    // Header timestamp that cannot be parsed (the same rejection the
    // rpc-timestamp-finalizedblock-cache oracle exercises).
    json badTime = makeRpcBlock(height, hashHex, TxBytes{txA.raw});
    badTime["result"]["block"]["header"]["time"] = std::string("not-a-timestamp");
    REQUIRE_THROWS(probe.cacheBlock(badTime));
    REQUIRE(probe.cachedAt(height) == nullptr);

    // Transaction bytes that are not valid base64; the trailing randomness entry
    // is left in place so the reconstruction loop actually reaches index 0.
    json badTx = makeRpcBlock(height, hashHex, TxBytes{txA.raw});
    badTx["result"]["block"]["data"]["txs"][0] = std::string("!!!!not-base64!!!!");
    REQUIRE_THROWS(probe.cacheBlock(badTx));
    REQUIRE(probe.cachedAt(height) == nullptr);
  }

  // Regression check for the zero-real-transaction legacy
  // overloads. A block whose transaction list holds only the trailing 32-byte
  // randomness item carries no transaction and therefore no chain domain to
  // derive. The legacy overloads (no configured chain ID) must accept such a
  // well-formed block instead of rejecting it for lacking a type-2 transaction;
  // the configured overloads still enforce the node's domain, as the mismatch
  // section above asserts.
  SECTION("legacy zero-transaction payloads are accepted by both reconstruction entry points") {
    const uint64_t rpcHeight = 500;
    const json rpcBlock = makeRpcBlock(rpcHeight, std::string(64, 'd'), TxBytes{});
    const FinalizedBlock rpcParsed = FinalizedBlock::fromRPC(rpcBlock);
    REQUIRE(rpcParsed.getNHeight() == rpcHeight);
    REQUIRE(rpcParsed.getTxs().empty());
    REQUIRE(rpcParsed.getTimestamp() == 1736959594326703ULL);

    CometBlock cometBlock;
    cometBlock.height = rpcHeight + 1;
    cometBlock.timeNanos = 1736959594326703208ULL;
    cometBlock.proposerAddr = Bytes(20, 0x0b);
    cometBlock.txs.push_back(blockRandomness());
    cometBlock.hash = Bytes(32, 0x0d);
    cometBlock.prevHash = Bytes(32, 0x00);
    const FinalizedBlock cometParsed = FinalizedBlock::fromCometBlock(cometBlock);
    REQUIRE(cometParsed.getNHeight() == rpcHeight + 1);
    REQUIRE(cometParsed.getTxs().empty());
    REQUIRE(cometParsed.getTimestamp() == 1736959594326703ULL);

    // Both entry points agree that the randomness item is not a transaction.
    REQUIRE(cometParsed.getTxMerkleRoot() == rpcParsed.getTxMerkleRoot());
  }
}
