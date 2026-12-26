#include "libs/catch2/catch_amalgamated.hpp"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <array>
#include <format>
#include <initializer_list>
#include <optional>

namespace {

const PrivKey receiptKey(Hash(uint256_t(1)));
const Address receiptSender(Secp256k1::toAddress(Secp256k1::toUPub(receiptKey)));
const Bytes receiptValidator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address firstLogger(Hex::toBytes("0xf2e246bb76df876cef8b38ae84130f4f55de395b"));
const Address secondLogger(Hex::toBytes("0x2946259e0334f33a064106302415ad3391bed384"));
const Address reverterAddress(Hex::toBytes("0xde09e74d4888bc4e65f589e8c13bce9f71ddf4c7"));

Options receiptOptions(const std::string& root, IndexingMode mode) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    1, base.getStateDumpTrigger(), mode, base.getCometBFT());
}

std::string bloom(std::initializer_list<unsigned> setBits) {
  Bytes result(256, 0);
  for (const auto bit : setBits) result.at(255 - bit / 8) |= 1U << (bit % 8);
  return Hex::fromBytes(result, true).get();
}

std::string quantity(uint64_t value) {
  return std::format("0x{:x}", value);
}

Bytes deployReceiptRuntime(const Bytes& runtime) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 10, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

struct ReceiptChain final : Blockchain {
  using Blockchain::Blockchain;

  std::shared_ptr<const FinalizedBlock> apply(std::vector<std::shared_ptr<TxBlock>> txs,
      const std::vector<bool>& expected, const std::optional<std::vector<uint64_t>>& grossGas = std::nullopt) {
    auto block = nextBlock(std::move(txs));
    execute(block, expected, grossGas);
    return block;
  }

  std::shared_ptr<const FinalizedBlock> nextBlock(std::vector<std::shared_ptr<TxBlock>> txs) {
    const auto height = state().getHeight() + 1;
    const auto parent = latest();
    return std::make_shared<const FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(receiptValidator)),
      parent ? Hash(parent->getHash()) : Hash{}, Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  void cacheStoredBlock(const std::shared_ptr<const FinalizedBlock>& block) {
    fbCache_.insert(block);
  }

  void execute(const std::shared_ptr<const FinalizedBlock>& block, const std::vector<bool>& expected,
               const std::optional<std::vector<uint64_t>>& grossGas) {
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(*block, success, gas, updates);
    REQUIRE(success == expected);
    if (grossGas) REQUIRE(gas == *grossGas);
    cacheStoredBlock(block);
    const auto height = block->getNHeight();
    blockHeightToHashCache_.put(height, Hash(block->getHash()));
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{height, i});
    }
    latest_.store(block);
  }

  void rememberPending(const std::shared_ptr<TxBlock>& tx) {
    std::unique_lock lock(mempoolMutex_);
    mempool_.emplace(tx->hash(), tx);
  }

  std::shared_ptr<TxBlock> sign(std::optional<Address> target, const Bytes& data, uint64_t nonce) {
    const auto chainId = opt().getChainID();
    const TxBlock tx(target, receiptSender, data, chainId, nonce, 0, 0,
                      FeeProfile::price, 1'000'000, receiptKey, {});
    return std::make_shared<TxBlock>(tx.rlpSerialize(), chainId);
  }

  json receipt(const Hash& hash) {
    return eth_getTransactionReceipt(json{{"params", json::array({hash.hex(true).get()})}});
  }
};

} // namespace

TEST_CASE("Finalized receipts report complete ordered logs, gross gas, and 2048-bit blooms",
          "[regression][receipt-bloom]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE, IndexingMode::DISABLED);
  DYNAMIC_SECTION("indexing mode " << mode.toString()) {
    const auto root = SDKTestSuite::createTestDumpPath("receiptPublication" + std::string(mode.toString()));
    ReceiptChain chain(receiptOptions(root, mode), root);
    chain.setGetTxCacheSize(64);
    chain.state().initChain(0, 1'700'000'000ULL, {{receiptValidator, 10}});
    chain.state().setBalance(receiptSender, uint256_t("1000000000000000000000"));

    // Both contracts emit two standard one-byte logs from distinct addresses.
    const auto logger = deployReceiptRuntime(Bytes{
      0x60, 0x09, 0x5f, 0x53,             // MSTORE8(0, 9)
      0x60, 42, 0x60, 1, 0x5f, 0xa1,     // LOG1(0, 1, 42)
      0x60, 43, 0x60, 1, 0x5f, 0xa1,     // LOG1(0, 1, 43)
      0x00,
    });
    const auto reverter = deployReceiptRuntime(Bytes{0x5f, 0x5f, 0xfd});
    chain.apply({chain.sign(std::nullopt, logger, 0), chain.sign(std::nullopt, logger, 1),
      chain.sign(std::nullopt, reverter, 2)}, {true, true, true});
    REQUIRE_FALSE(chain.state().getContractCode(firstLogger).empty());
    REQUIRE_FALSE(chain.state().getContractCode(secondLogger).empty());
    const auto snapshot = root + "/before-receipts";
    chain.state().saveSnapshot(snapshot);

    // 21000 intrinsic, 1543 additional for two LOG1 operations and memory,
    // or 4 additional for the two PUSH0 instructions before REVERT.
    const std::vector<uint64_t> gas{21'000, 22'543, 22'543, 21'004};
    const Address eoa(Hex::toBytes("0x8000000000000000000000000000000000000000"));
    const auto block = chain.apply({chain.sign(eoa, {}, 3), chain.sign(firstLogger, {}, 4),
      chain.sign(secondLogger, {}, 5), chain.sign(reverterAddress, {}, 6)},
      {true, true, true, false}, gas);
    const auto hashes = block->getTxs();
    if (mode == IndexingMode::DISABLED) {
      CHECK_THROWS(chain.receipt(hashes.at(1)->hash()));
      return;
    }

    const auto blockHash = block->getHash().hex(true).get();
    const auto capped = chain.eth_getLogs(json{{"params", json::array({json{{"blockHash", blockHash}}})}});
    CHECK(capped.size() == 1);
    // Literal bit positions generated with OpenSSL Keccak-256 from the two
    // 20-byte emitter addresses and each 32-byte big-endian topic.
    const std::array expectedBloom{
      bloom({}), bloom({836, 55, 1662, 1742, 149, 260, 452, 1608, 1463}),
      bloom({836, 1499, 1883, 1742, 149, 260, 452, 1608, 1463}), bloom({}),
    };
    const std::array<uint64_t, 4> cumulative{21'000, 43'543, 66'086, 87'090};
    for (size_t i = 0; i < hashes.size(); ++i) {
      CAPTURE(i);
      const auto receipt = chain.receipt(hashes.at(i)->hash());
      REQUIRE(receipt.is_object());
      CHECK(receipt.at("gasUsed") == quantity(gas.at(i)));
      CHECK(receipt.at("cumulativeGasUsed") == quantity(cumulative.at(i)));
      CHECK(receipt.at("status") == (i == 3 ? "0x0" : "0x1"));
      CHECK(receipt.at("logsBloom") == expectedBloom.at(i));
      const auto& logs = receipt.at("logs");
      if (i == 0 || i == 3) {
        CHECK(logs.empty());
        continue;
      }
      CHECK(logs.size() == 2);
      const auto emitter = (i == 1) ? firstLogger : secondLogger;
      for (size_t j = 0; j < logs.size(); ++j) {
        Bytes topic(32, 0);
        topic.back() = 42 + j;
        CHECK(logs.at(j).at("address") == Address::checksum(emitter));
        CHECK(logs.at(j).at("blockHash") == blockHash);
        CHECK(logs.at(j).at("transactionHash") == hashes.at(i)->hash().hex(true).get());
        CHECK(logs.at(j).at("transactionIndex") == quantity(i));
        CHECK(logs.at(j).at("logIndex") == quantity((i - 1) * 2 + j));
        CHECK(logs.at(j).at("topics") == json::array({Hex::fromBytes(topic, true).get()}));
        CHECK(logs.at(j).at("data") == "0x09");
      }
    }

    const auto rpcBlock = chain.eth_getBlockByHash(json{{"params", json::array({blockHash, false})}});
    CHECK(rpcBlock.at("gasUsed") == quantity(cumulative.back()));
    CHECK(rpcBlock.at("logsBloom") == bloom({836, 55, 1662, 1499, 1883, 1742, 149, 260, 452, 1608, 1463}));
    const auto emptyBlock = chain.apply({}, {});
    const auto empty = chain.eth_getBlockByHash(json{{"params", json::array({emptyBlock->getHash().hex(true).get()})}});
    CHECK(empty.at("gasUsed") == "0x0");
    CHECK(empty.at("logsBloom") == bloom({}));

    const auto pending = chain.sign(eoa, {}, 7);
    chain.rememberPending(pending);
    CHECK(chain.receipt(pending->hash()).is_null());

    // Rebuild auxiliary indexes from a pre-block snapshot in a fresh root.
    const auto replayRoot = SDKTestSuite::createTestDumpPath("receiptReplay" + std::string(mode.toString()));
    ReceiptChain replay(receiptOptions(replayRoot, mode), replayRoot);
    replay.setGetTxCacheSize(64);
    replay.state().loadSnapshot(snapshot, false);
    replay.execute(block, {true, true, true, false}, gas);
    for (const auto& tx : hashes) {
      CHECK(replay.receipt(tx->hash()).dump() == chain.receipt(tx->hash()).dump());
    }
    const auto replayBlock = replay.eth_getBlockByHash(json{{"params", json::array({blockHash, false})}});
    CHECK(replayBlock.dump() == rpcBlock.dump());
  }
}

TEST_CASE("Finalized RPC visibility follows applied blocks and receipts outrank the mirror",
          "[regression][receipt-bloom][receipt-publication]") {
  const auto empty = GENERATE(false, true);
  DYNAMIC_SECTION("empty block " << empty) {
    const auto root = SDKTestSuite::createTestDumpPath(empty ? "emptyPublished" : "transferPublished");
    ReceiptChain chain(receiptOptions(root, IndexingMode::RPC), root);
    chain.setGetTxCacheSize(64);
    chain.state().initChain(0, 1'700'000'000ULL, {{receiptValidator, 10}});
    chain.state().setBalance(receiptSender, uint256_t("1000000000000000000000"));
    std::vector<std::shared_ptr<TxBlock>> txs;
    const auto eoa = Address(Hex::toBytes("0x8000000000000000000000000000000000000000"));
    if (!empty) txs.push_back(chain.sign(eoa, {}, 0));
    const auto block = chain.nextBlock(txs);
    chain.cacheStoredBlock(block);

    const auto hash = block->getHash().hex(true).get();
    const json byHash{{"params", json::array({hash})}};
    const json byHeight{{"params", json::array({"0x1"})}};
    auto earlyByHash = json::object();
    auto earlyByHeight = json::object();
    CHECK_NOTHROW(earlyByHash = chain.eth_getBlockByHash(byHash));
    CHECK_NOTHROW(earlyByHeight = chain.eth_getBlockByNumber(byHeight));
    CHECK(earlyByHash.is_null());
    CHECK(earlyByHeight.is_null());

    if (empty) {
      chain.execute(block, {}, std::vector<uint64_t>{});
    } else {
      chain.execute(block, {true}, std::vector<uint64_t>{21'000});
    }
    const auto report = chain.eth_getBlockByHash(byHash);
    REQUIRE(report.is_object());
    CHECK(report.at("hash") == hash);
    CHECK(report.at("gasUsed") == (empty ? "0x0" : "0x5208"));
    CHECK(chain.eth_getBlockByNumber(byHeight) == report);
    if (!empty) {
      const auto& tx = txs.front();
      const auto expected = chain.receipt(tx->hash());
      REQUIRE(expected.is_object());
      chain.rememberPending(tx);
      CHECK(chain.receipt(tx->hash()) == expected);
    }
  }
}
