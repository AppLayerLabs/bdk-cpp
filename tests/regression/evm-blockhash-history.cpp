#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <limits>

namespace TBlockhash {
const uint256_t price = 2'500'000'000ULL;
const PrivKey key(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000004"));
const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
  "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
// BLOCKHASH(calldata[0]); require(result == calldata[32]); return result.
// The expected word is external input, never derived from the callback under test.
const Bytes runtime = Hex::toBytes("600035408060203514600f575f5ffd5b5f5260205ff3");
const Address target = generateContractAddress(uint64_t(0), signer);
Hash oracle(uint64_t height) {
  // Fixture Comet block_id bytes deliberately differ from bytes32(height).
  return Utils::sha3(StrConv::stringToBytes("comet-block-id-fixture/" + std::to_string(height)));
}
Bytes input(uint64_t number, const Hash& expected) {
  Bytes data = Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(number)));
  Utils::appendBytes(data, expected);
  return data;
}
struct Chain : Blockchain {
  using Blockchain::Blockchain;
  void cache(const std::shared_ptr<const FinalizedBlock>& block) { fbCache_.insert(block); }
};
struct Fixture {
  const std::string root;
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Chain chain{options, root};
  explicit Fixture(const std::string& name) : root(SDKTestSuite::createTestDumpPath(name)) {
    chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  }
  std::shared_ptr<FinalizedBlock> block(uint64_t height) const {
    Bytes data;
    std::optional<Address> to;
    if (height == 1) {
      data = {0x60, uint8_t(runtime.size()), 0x60, 0x0a, 0x5f, 0x39,
              0x60, uint8_t(runtime.size()), 0x5f, 0xf3};
      Utils::appendBytes(data, runtime);
    } else {
      to = target;
      data = input(height - 1, oracle(height - 1));
    }
    const TxBlock transaction(to, signer, data, options.getChainID(), height - 1,
                              uint256_t(0), uint256_t(0), price, 500'000, key, {});
    CometBlock comet;
    comet.height = height;
    comet.timeNanos = (1'700'000'000'000'000ULL + height) * 1000;
    comet.proposerAddr = Comet::getCometAddressFromPubKey(validator);
    comet.hash = Utils::makeBytes(oracle(height));
    if (height > 1) comet.prevHash = Utils::makeBytes(oracle(height - 1));
    comet.txs = {transaction.rlpSerialize(), Bytes(32, 0x42)};
    auto result = std::make_shared<FinalizedBlock>(FinalizedBlock::fromCometBlock(comet, options.getChainID()));
    REQUIRE(result->getHash() == Hash(comet.hash));
    REQUIRE(result->getHash() == oracle(height));
    return result;
  }
  static void apply(Chain& chain, const std::shared_ptr<FinalizedBlock>& block) {
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(*block, success, gas, updates);
    REQUIRE(success.size() == 1);
    CHECK(success.front());
    chain.cache(block);
    CHECK(chain.getBlockHash(block->getNHeight()) == oracle(block->getNHeight()));
  }
  static void query(Chain& chain, uint64_t current, uint64_t number) {
    const Hash expected = number > 0 && number < current && current - number <= 256
      ? oracle(number) : Hash{};
    const Bytes data = input(number, expected);
    Gas callGas(100'000);
    EncodedStaticCallMessage message(signer, target, callGas, data);
    Bytes output;
    REQUIRE_NOTHROW(output = chain.state().ethCall(message));
    CHECK(output == Utils::makeBytes(expected));
    Gas estimateGas(100'000);
    CHECK(chain.state().estimateGas(EncodedCallMessage(signer, target, estimateGas, uint256_t(0), data)) > 0);
  }
};
}

TEST_CASE("BLOCKHASH opcode survives full-window finalization snapshot restart and replay",
          "[regression][blockhash-history]") {
  using namespace TBlockhash;
  Fixture uninterrupted("hashContinuous"), replay("hashReplay"), restarted("hashRestart");
  for (uint64_t height = 1; height <= 258; ++height) {
    CAPTURE(height);
    const auto block = uninterrupted.block(height);
    Fixture::apply(uninterrupted.chain, block);
    Fixture::apply(replay.chain, block);
    if (height == 255) {
      const auto snapshot = uninterrupted.root + "/at255";
      uninterrupted.chain.state().saveSnapshot(snapshot);
      restarted.chain.state().loadSnapshot(snapshot, false);
    } else if (height > 255) {
      Fixture::apply(restarted.chain, block);
    }
    if (height >= 256) {
      for (auto* chain : {&uninterrupted.chain, &replay.chain, &restarted.chain}) {
        // Every eligible ancestor plus both ends and an unsigned negative word.
        const uint64_t oldest = height > 256 ? height - 256 : 1;
        for (uint64_t number = oldest; number < height; ++number)
          Fixture::query(*chain, height, number);
        for (uint64_t number : {uint64_t(0), height, height + 1,
                               std::numeric_limits<uint64_t>::max()})
          Fixture::query(*chain, height, number);
        if (height > 256) Fixture::query(*chain, height, height - 257);
      }
    }
  }
  // A wrong expected hash must actually execute and revert in estimation.
  const Bytes bad = input(257, Hash{});
  Gas gas(100'000);
  CHECK_THROWS(uninterrupted.chain.state().estimateGas(
    EncodedCallMessage(signer, target, gas, uint256_t(0), bad)));
}

TEST_CASE("BLOCKHASH snapshot rejects missing malformed and incomplete history without mutation",
          "[regression][blockhash-history]") {
  using namespace TBlockhash;
  Fixture source("hashSource"), destination("hashDestination");
  for (uint64_t height = 1; height <= 3; ++height) Fixture::apply(source.chain, source.block(height));
  for (int fault = 0; fault < 4; ++fault) {
    DYNAMIC_SECTION("fault=" << fault) {
      const auto path = source.root + "/damaged" + std::to_string(fault);
      source.chain.state().saveSnapshot(path);
      {
        DB image(path);
        const std::string field = "blockHashHistory_v1_";
        if (fault == 0) REQUIRE(image.del(field, DBPrefix::snapshotMetadata));
        else {
          Bytes data = image.get(field, DBPrefix::snapshotMetadata);
          if (fault == 1) data = Bytes(7, 0);
          if (fault == 2 && data.size() >= 48) data.resize(data.size() - 40);
          if (fault == 3 && !data.empty()) data.back() ^= 0x80;
          REQUIRE(image.put(field, data, DBPrefix::snapshotMetadata));
        }
      }
      CHECK_THROWS(destination.chain.state().loadSnapshot(path, false));
      CHECK(destination.chain.state().getHeight() == 0);
      CHECK(destination.chain.state().getNativeNonce(signer) == 0);
    }
  }
}
