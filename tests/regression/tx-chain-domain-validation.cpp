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
// The replay cases below go through the *configured-domain* overloads, i.e. the
// ones production uses:
//
//   src/core/blockchain.cpp:322  FinalizedBlock::fromRPC(block, options_.getChainID())
//   src/core/blockchain.cpp:733  FinalizedBlock::fromCometBlock(*block, options_.getChainID(), &mempool_)
//
// The defective tree has no configured-domain parameter at all (it hard-codes
// `uint64_t requiredChainId = 0; // FIXME` and reuses mirror objects without
// validating them), so a translation unit that called the configured overloads
// unconditionally could not be compiled against both trees. The detection traits
// below are templated on the type of the chain-ID argument and instantiate that
// parameter, which keeps the overload probe a dependent expression: on the
// defective tree, where the second parameter is the mirror-mempool pointer, the
// probe is a substitution failure instead of a hard error. The `Replay`
// dispatcher then selects the configured overload whenever it exists and only
// falls back to the legacy derive-from-first-transaction call on the defective
// tree. On the current code every replay therefore runs through the same
// entry point production uses; an implementation that ignored, dropped or
// mis-threaded `requiredChainId` would accept the foreign blocks below and fail
// these assertions, and one that rejected the configured domain would fail the
// matching-domain assertions.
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
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

/// Chain ID configured on the node under test (Options::getChainID()).
constexpr uint64_t kChainIdA = 1337;
/// Foreign chain ID that must never be admitted into a 1337-configured node.
constexpr uint64_t kChainIdB = 1338;

using MirrorMempool = std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>;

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

// --- Configured-domain replay dispatch -------------------------------------
// `HasConfiguredCometReplay` / `HasConfiguredRpcReplay` detect whether the
// configured-domain overloads exist (they do on the current code, they do not
// on the defective one). The probe is templated on the chain-ID argument type
// and that parameter is instantiated, so the expression stays dependent and a
// missing overload is a substitution failure rather than a hard error at this
// translation unit's definition point. `Replay<true>` forwards to the
// configured overloads; `Replay<false>` is the compilation fallback for the
// defective tree and is never instantiated on the current code.

template <typename, typename = void>
struct HasConfiguredCometReplay : std::false_type {};

template <typename T>
struct HasConfiguredCometReplay<T, std::void_t<decltype(
  FinalizedBlock::fromCometBlock(
    std::declval<const CometBlock&>(), std::declval<const T&>())
)>> : std::true_type {};

template <typename, typename = void>
struct HasConfiguredRpcReplay : std::false_type {};

template <typename T>
struct HasConfiguredRpcReplay<T, std::void_t<decltype(
  FinalizedBlock::fromRPC(
    std::declval<const json&>(), std::declval<const T&>())
)>> : std::true_type {};

constexpr bool kConfiguredReplay =
  HasConfiguredCometReplay<uint64_t>::value && HasConfiguredRpcReplay<uint64_t>::value;

template <bool Configured>
struct Replay;

template <>
struct Replay<true> {
  template <typename BlockT, typename MempoolT>
  static FinalizedBlock comet(BlockT&& block, uint64_t chainId, MempoolT* mempool) {
    return FinalizedBlock::fromCometBlock(std::forward<BlockT>(block), chainId, mempool);
  }
  template <typename JsonT>
  static FinalizedBlock rpc(JsonT&& ret, uint64_t chainId) {
    return FinalizedBlock::fromRPC(std::forward<JsonT>(ret), chainId);
  }
};

template <>
struct Replay<false> {
  template <typename BlockT, typename MempoolT>
  static FinalizedBlock comet(BlockT&& block, uint64_t, MempoolT* mempool) {
    return FinalizedBlock::fromCometBlock(std::forward<BlockT>(block), mempool);
  }
  template <typename JsonT>
  static FinalizedBlock rpc(JsonT&& ret, uint64_t) {
    return FinalizedBlock::fromRPC(std::forward<JsonT>(ret));
  }
};

using ConfiguredReplay = Replay<kConfiguredReplay>;

// Replays through the configured-domain overloads production calls, passing the
// node's configured chain ID (kChainIdA) as the required domain.
FinalizedBlock replayComet(
  const CometBlock& block, const uint64_t nodeChainId, MirrorMempool* mempool = nullptr
) {
  return ConfiguredReplay::comet(block, nodeChainId, mempool);
}

FinalizedBlock replayRpc(const json& ret, const uint64_t nodeChainId) {
  return ConfiguredReplay::rpc(ret, nodeChainId);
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

  SECTION("configured FinalizeBlock replay rejects a fully-foreign block") {
    // Every real transaction in this block is signed for 1338; the node is
    // configured for 1337, so finalization must reject the block instead of
    // adopting the block's own domain.
    const CometBlock foreign = makeCometBlock({b.raw});
    REQUIRE_THROWS_AS(replayComet(foreign, kChainIdA), DynamicException);
  }

  SECTION("configured historical RPC replay rejects a fully-foreign block") {
    REQUIRE_THROWS_AS(replayRpc(makeRpcBlock({b.raw}), kChainIdA), DynamicException);
  }

  SECTION("configured replay rejects a mixed-domain block") {
    const CometBlock mixed = makeCometBlock({a.raw, b.raw});
    REQUIRE_THROWS_AS(replayComet(mixed, kChainIdA), DynamicException);
    REQUIRE_THROWS_AS(replayRpc(makeRpcBlock({a.raw, b.raw}), kChainIdA), DynamicException);
  }

  SECTION("configured replay accepts the matching domain and preserves transaction identity") {
    const FinalizedBlock fromComet = replayComet(makeCometBlock({a.raw}), kChainIdA);
    REQUIRE(fromComet.getTxs().size() == 1u);
    REQUIRE(fromComet.getTxs()[0]->getChainId() == kChainIdA);
    REQUIRE(fromComet.getTxs()[0]->getFrom() == a.sender);
    REQUIRE(fromComet.getTxs()[0]->hash() == Utils::sha3(a.raw));
    REQUIRE(fromComet.getTxs()[0]->rlpSerialize() == a.raw);

    const FinalizedBlock fromRpc = replayRpc(makeRpcBlock({a.raw}), kChainIdA);
    REQUIRE(fromRpc.getTxs().size() == 1u);
    REQUIRE(fromRpc.getTxs()[0]->getChainId() == kChainIdA);
    REQUIRE(fromRpc.getTxs()[0]->getFrom() == a.sender);
    REQUIRE(fromRpc.getTxs()[0]->hash() == Utils::sha3(a.raw));
    REQUIRE(fromRpc.getTxs()[0]->rlpSerialize() == a.raw);
  }

  SECTION("configured replay reuses a matching mirror object and drains only that tx") {
    MirrorMempool mempool;
    auto blockA = std::make_shared<TxBlock>(a.raw, kChainIdA, false);
    mempool.emplace(blockA->hash(), blockA);

    const FinalizedBlock fromComet = replayComet(makeCometBlock({a.raw}), kChainIdA, &mempool);
    REQUIRE(fromComet.getTxs().size() == 1u);
    // The already-parsed mirror object is reused, not rebuilt from bytes.
    REQUIRE(fromComet.getTxs()[0].get() == blockA.get());
    REQUIRE(fromComet.getTxs()[0]->getChainId() == kChainIdA);
    REQUIRE(mempool.empty());
  }

  SECTION("configured replay rejects foreign mirror objects and publishes nothing") {
    MirrorMempool mempool;
    auto blockA = std::make_shared<TxBlock>(a.raw, kChainIdA, false);
    auto blockB = std::make_shared<TxBlock>(b.raw, kChainIdB, false);
    mempool.emplace(blockA->hash(), blockA);
    mempool.emplace(blockB->hash(), blockB);

    const CometBlock foreign = makeCometBlock({b.raw});
    REQUIRE_THROWS_AS(replayComet(foreign, kChainIdA, &mempool), DynamicException);

    // Neither entry may be drained: a failed finalization must not publish a
    // partially consumed mirror mempool, and the foreign reused object must be
    // rejected rather than trusted because it was already parsed.
    REQUIRE(mempool.size() == 2u);
    REQUIRE(mempool.count(blockA->hash()) == 1u);
    REQUIRE(mempool.count(blockB->hash()) == 1u);
  }
}
