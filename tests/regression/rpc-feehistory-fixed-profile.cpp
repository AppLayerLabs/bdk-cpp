#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "libs/base64.hpp"
#include "net/http/jsonrpc/error.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <limits>
#include <optional>

namespace {

const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address recipient(Hex::toBytes("0xa000000000000000000000000000000000000001"));
constexpr uint64_t price = 2'500'000'000;
constexpr uint64_t abovePrice = 3'000'000'000;
constexpr uint64_t blockBudget = 30'000'000;
const uint256_t openingBalance("1000000000000000000000");

json request(json params) {
  return json{{"params", std::move(params)}};
}

Options feeOptions(const std::string& root, IndexingMode mode) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), mode, base.getCometBFT());
}

json storedBlockReply(const FinalizedBlock& block) {
  auto txs = json::array();
  for (const auto& tx : block.getTxs()) {
    const auto raw = tx->rlpSerialize();
    txs.push_back(base64::encode_into<std::string>(raw.begin(), raw.end()));
  }
  const auto& randomness = block.getRandomness();
  txs.push_back(base64::encode_into<std::string>(randomness.begin(), randomness.end()));
  const json header{
    {"height", std::to_string(block.getNHeight())},
    {"time", "2023-11-14T22:13:20.000000000Z"},
    {"proposer_address", block.getProposerAddr().hex().get()},
    {"last_block_id", json{{"hash", block.getPrevBlockHash().hex().get()}}},
  };
  return json{{"result", json{
    {"block_id", json{{"hash", block.getHash().hex().get()}}},
    {"block", json{{"header", header}, {"data", json{{"txs", std::move(txs)}}}}},
  }}};
}

struct FeeHistoryChain final : Blockchain {
  using Blockchain::Blockchain;

  void init(uint64_t baseHeight = 0) {
    setGetTxCacheSize(64);
    state().initChain(baseHeight, 1'700'000'000ULL, {{validator, 10}});
    state().setBalance(sender, openingBalance);
  }

  std::shared_ptr<TxBlock> transaction(std::optional<Address> to, const Bytes& input, uint64_t nonce,
                                       uint64_t cap = price, uint64_t value = 0) {
    const TxBlock tx(to, sender, input, opt().getChainID(), nonce, value, 0, cap, 1'000'000, key, {});
    return std::make_shared<TxBlock>(tx.rlpSerialize(), opt().getChainID());
  }

  std::shared_ptr<const FinalizedBlock> block(std::vector<std::shared_ptr<TxBlock>> txs = {}) {
    const auto height = state().getHeight() + 1;
    return std::make_shared<const FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height == 1 ? Hash{} : Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  void apply(const std::shared_ptr<const FinalizedBlock>& block, const std::vector<bool>& expected,
             const std::optional<std::vector<uint64_t>>& expectedGas = std::nullopt) {
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(*block, success, gas, updates);
    REQUIRE(success == expected);
    if (expectedGas) REQUIRE(gas == *expectedGas);
    const auto height = block->getNHeight();
    fbCache_.insert(block);
    blockHeightToHashCache_.put(height, Hash(block->getHash()));
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{height, i});
    }
    latest_.store(block);
  }

  void observeMissingBlocks(size_t& calls) {
    getBlockRpcByHeightForTest_ = [&](uint64_t, json&) {
      ++calls;
      return false;
    };
  }

  void serveColdHistory(std::vector<std::shared_ptr<const FinalizedBlock>> stored, size_t& calls) {
    fbCache_.clear();
    getBlockRpcByHeightForTest_ = [stored = std::move(stored), &calls](uint64_t height, json& reply) {
      ++calls;
      const auto block = std::ranges::find_if(stored, [height](const auto& entry) {
        return entry->getNHeight() == height;
      });
      if (block == stored.end()) return false;
      reply = storedBlockReply(**block);
      return true;
    };
  }

  bool blockIsCached(uint64_t height) {
    return fbCache_.getByHeight(height) != nullptr;
  }
};

int errorCode(FeeHistoryChain& chain, const json& params) {
  try {
    (void)chain.eth_feeHistory(request(params));
  } catch (const jsonrpc::Error& e) {
    return e.code();
  }
  return 0;
}

} // namespace

TEST_CASE("Fixed fee history agrees with actual block gas, charges, and replay",
          "[regression][fixed-fee-history]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE);
  DYNAMIC_SECTION(mode.toString()) {
    const auto root = SDKTestSuite::createTestDumpPath("fixedFeeHistory" + std::string(mode.toString()));
    FeeHistoryChain chain(feeOptions(root, mode), root);
    chain.init();
    // Constructor returns PUSH0 PUSH0 REVERT. A call with empty calldata uses
    // 21000 intrinsic gas and 4 execution gas.
    const Bytes init{0x60, 3, 0x60, 10, 0x5f, 0x39, 0x60, 3, 0x5f, 0xf3, 0x5f, 0x5f, 0xfd};
    chain.apply(chain.block({chain.transaction(std::nullopt, init, 0)}), {true});
    const auto reverter = generateContractAddress(uint64_t(0), sender);
    const auto snapshot = root + "/before-history";
    chain.state().saveSnapshot(snapshot);
    const auto before = chain.state().getNativeBalance(sender);

    const auto empty = chain.block();
    chain.apply(empty, {}, std::vector<uint64_t>{});
    const auto transfer = chain.transaction(recipient, {}, 1, abovePrice, 7);
    const auto failed = chain.transaction(reverter, {}, 2, abovePrice);
    const auto mixed = chain.block({transfer, failed});
    chain.apply(mixed, {true, false}, std::vector<uint64_t>{21'000, 21'004});
    CHECK(chain.state().getNativeBalance(sender) == before - uint256_t(42'004) * price - 7);
    CHECK(chain.state().getNativeBalance(recipient) == 7);
    CHECK(chain.eth_gasPrice(request(json::array())) == "0x9502f900");
    const auto receipt = chain.eth_getTransactionReceipt(request(json::array({failed->hash().hex(true).get()})));
    CHECK(receipt.at("effectiveGasPrice") == "0x9502f900");
    CHECK(receipt.at("status") == "0x0");
    const auto block = chain.eth_getBlockByNumber(request(json::array({"0x3", true})));
    CHECK(block.at("baseFeePerGas") == "0x9502f900");
    CHECK(block.at("gasUsed") == "0xa414");
    CHECK(block.at("transactions").at(0).at("maxFeePerGas") == "0xb2d05e00");

    const auto params = json::array({"0x2", "latest", json::array({0, 12.5, 100})});
    const auto history = chain.eth_feeHistory(request(params));
    CHECK(history.at("oldestBlock") == "0x2");
    CHECK(history.at("baseFeePerGas") == json::array({"0x9502f900", "0x9502f900", "0x9502f900"}));
    CHECK(history.at("gasUsedRatio") == json::array({0.0, double(42'004) / blockBudget}));
    const auto rewards = json::array({"0x0", "0x0", "0x0"});
    CHECK(history.at("reward") == json::array({rewards, rewards}));
    const auto onlyEmpty = chain.eth_feeHistory(request(json::array({"0x1", "0x2"})));
    CHECK(onlyEmpty.at("gasUsedRatio") == json::array({0.0}));
    CHECK_FALSE(onlyEmpty.contains("reward"));
    const auto emptyPercentiles = chain.eth_feeHistory(request(json::array({"0x1", "0x2", json::array()})));
    CHECK(emptyPercentiles == onlyEmpty);

    const auto replayRoot = SDKTestSuite::createTestDumpPath("fixedFeeHistoryReplay" + std::string(mode.toString()));
    FeeHistoryChain replay(feeOptions(replayRoot, mode), replayRoot);
    replay.state().loadSnapshot(snapshot, false);
    replay.apply(empty, {}, std::vector<uint64_t>{});
    replay.apply(mixed, {true, false}, std::vector<uint64_t>{21'000, 21'004});
    CHECK(replay.eth_feeHistory(request(params)).dump() == history.dump());
    CHECK(replay.state().getNativeBalance(sender) == chain.state().getNativeBalance(sender));

    const auto beforeReject = chain.state().getNativeBalance(sender);
    const auto below = chain.block({chain.transaction(recipient, {}, 3, price - 1)});
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    CHECK_THROWS(chain.state().processBlock(*below, success, gas, updates));
    CHECK(chain.state().getHeight() == 3);
    CHECK(chain.state().getNativeBalance(sender) == beforeReject);
    CHECK(chain.eth_feeHistory(request(params)) == history);

    size_t coldLookups = 0;
    chain.serveColdHistory({empty, mixed}, coldLookups);
    CHECK(chain.eth_feeHistory(request(params)).dump() == history.dump());
    CHECK(coldLookups == 2);
    CHECK_FALSE(chain.blockIsCached(2));
    CHECK_FALSE(chain.blockIsCached(3));
  }
}

TEST_CASE("Fee history rejects invalid and unavailable ranges before backend work",
          "[regression][fixed-fee-history]") {
  const auto root = SDKTestSuite::createTestDumpPath("fixedFeeHistoryBounds");
  FeeHistoryChain chain(feeOptions(root, IndexingMode::RPC), root);
  chain.init(1);
  size_t coldLookups = 0;
  chain.observeMissingBlocks(coldLookups);
  CHECK(errorCode(chain, json::array({"0x1", "latest"})) == -32000);
  CHECK(coldLookups == 1);
  coldLookups = 0;
  for (size_t i = 0; i < 16; ++i) chain.apply(chain.block(), {});
  const auto bounded = chain.eth_feeHistory(request(json::array({"0x10", "latest"})));
  CHECK(bounded.at("oldestBlock") == "0x2");
  CHECK(bounded.at("gasUsedRatio").size() == 16);
  CHECK(bounded.at("baseFeePerGas").size() == 17);
  const auto rewards = chain.eth_feeHistory(request(json::array({"0x1", "latest", std::vector<double>(100, 50)})));
  CHECK(rewards.at("reward") == json::array({std::vector<std::string>(100, "0x0")}));

  const std::vector<json> malformed{
    json::array(), json::object(), json::array({"0x0", "latest"}), json::array({"0x11", "latest"}),
    json::array({"0x01", "pending"}), json::array({"0x10000000000000000", "latest"}),
    json::array({"0x1", "0x10000000000000000"}), json::array({"0x1", "latest", nullptr}),
    json::array({"0x1", "latest", json::array({10, 9})}),
    json::array({"0x1", "latest", json::array({-0.01, 50})}),
    json::array({"0x1", "latest", json::array({100.01})}),
    json::array({"0x1", "latest", json::array({std::numeric_limits<double>::infinity()})}),
    json::array({"0x1", "latest", std::vector<double>(101, 50)}),
    json::array({"0x1", "latest", json::array(), false}),
  };
  for (const auto& params : malformed) {
    CAPTURE(params.dump());
    CHECK(errorCode(chain, params) == -32602);
  }
  CHECK(errorCode(chain, json::array({"0x1", "0x0"})) == -32000);
  CHECK(errorCode(chain, json::array({"0x1", "0x12"})) == -32000);
  CHECK(errorCode(chain, json::array({"0x4", "0x2"})) == -32000);
  CHECK(coldLookups == 0);

  const auto disabledRoot = SDKTestSuite::createTestDumpPath("fixedFeeHistoryDisabled");
  FeeHistoryChain disabled(feeOptions(disabledRoot, IndexingMode::DISABLED), disabledRoot);
  disabled.init();
  disabled.apply(disabled.block(), {});
  CHECK(errorCode(disabled, json::array({"0x1", "latest"})) == -32601);
}

TEST_CASE("Fee history rejects inconsistent persisted gas metadata",
          "[regression][fixed-fee-history][fixed-fee-history-receipt-identity]") {
  const auto root = SDKTestSuite::createTestDumpPath("fixedFeeHistoryReceiptIdentity");
  const auto params = json::array({"0x1", "latest"});
  std::shared_ptr<const FinalizedBlock> block;
  {
    FeeHistoryChain chain(feeOptions(root, IndexingMode::RPC), root);
    chain.init();
    block = chain.block({chain.transaction(recipient, {}, 0)});
    chain.apply(block, {true}, std::vector<uint64_t>{21'000});
    REQUIRE(chain.eth_feeHistory(request(params)).at("gasUsedRatio") == json::array({21'000.0 / blockBudget}));
  }

  const auto txHash = block->getTxs().front()->hash();
  {
    DB db(root + "/blocksDb/");
    const TxAdditionalData mismatched{Hash(uint256_t(1)), 21'001, true, Address{}};
    REQUIRE(mismatched.hash != txHash);
    Bytes serialized;
    zpp::bits::out writer(serialized);
    writer(mismatched).or_throw();
    db.put(txHash, serialized, DBPrefix::txToAdditionalData);
  }

  FeeHistoryChain reopened(feeOptions(root, IndexingMode::RPC), root);
  reopened.init(1);
  size_t coldLookups = 0;
  reopened.serveColdHistory({block}, coldLookups);
  CHECK(errorCode(reopened, params) == -32000);
  CHECK(coldLookups == 1);
  CHECK_FALSE(reopened.blockIsCached(1));
}
