/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "blockchain.h"
#include "feeprofile.h"
#include "snapshotpublication.h"

#include "../utils/logger.h"
#include "../utils/evmcconv.h"

// FIXME: move parsing code out of net/...
#include "../net/http/jsonrpc/variadicparser.h"
#include "../net/http/jsonrpc/blocktag.h"
using namespace jsonrpc;

#include "../libs/base64.hpp"

#include "../contract/templates/systemcontract.h"
#include <array>
#include <cmath>
#include <limits>

//#define NODE_DATABASE_DIRECTORY_SUFFIX "/db/"

// ------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------

/// Number of FinalizedBlock objects to cache at any time
#define FINALIZEDBLOCK_CACHE_SIZE 100

/// Default size of the transaction cache
#define TX_CACHE_SIZE 10'000'000

// Size of block height to block hash cache
#define BLOCK_HASH_CACHE_SIZE 10'000

static std::string fixedPriceForRPC() {
  return Hex::fromBytes(Utils::uintToBytes(FeeProfile::price), true).forRPC();
}

namespace {

using LogsBloom = std::array<uint8_t, 256>;

void addBloomValue(LogsBloom& bloom, const View<Bytes> value) {
  const auto hash = Utils::sha3(value);
  for (size_t i = 0; i < 6; i += 2) {
    const auto bit = ((static_cast<unsigned>(hash[i]) << 8) | hash[i + 1]) & 2047;
    bloom[bloom.size() - 1 - bit / 8] |= 1U << (bit % 8);
  }
}

void addEventToBloom(LogsBloom& bloom, const Event& event) {
  addBloomValue(bloom, event.getAddress());
  for (const auto& topic : event.getTopics()) addBloomValue(bloom, topic);
}

TxAdditionalData accountTransactionGas(
  const Storage& storage, const TxBlock& tx, uint64_t blockHeight, uint64_t& cumulativeGas
) {
  const auto& hash = tx.hash();
  const auto data = storage.getTxAdditionalData(hash);
  if (!data) throw DynamicException("Block transaction gas accounting is missing");
  if (data->hash != hash) throw DynamicException("Block transaction gas accounting hash does not match");
  if (uint256_t(data->gasUsed) > tx.getGasLimit() ||
      (data->executionGasUsed && *data->executionGasUsed > data->gasUsed)) {
    throw DynamicException("Block transaction gas accounting exceeds its gas limit");
  }
  // Blocks up to the last legacy height had no gas limit, so a real one can be above it.
  const auto budget = blockHeight > static_cast<uint64_t>(ContractActivation::lastLegacyHeight)
    ? static_cast<uint64_t>(COMETBFT_BLOCK_PARAM_MAX_GAS)
    : std::numeric_limits<uint64_t>::max();
  if (data->gasUsed > budget - cumulativeGas) {
    throw DynamicException("Block gas accounting exceeds the block budget");
  }
  cumulativeGas += data->gasUsed;
  return *data;
}

uint64_t checkedBlockGasUsed(const Storage& storage, const FinalizedBlock& block) {
  uint64_t used = 0;
  if (storage.getIndexingMode() == IndexingMode::DISABLED) {
    // This mode stores no gas rows. After the last legacy height a transaction pays
    // its whole declared gas, so the declared sum is the exact value. For an older
    // block it is the upper limit of what the block used.
    for (const auto& tx : block.getTxs()) {
      const uint256_t gas = tx->getGasLimit();
      if (gas > std::numeric_limits<uint64_t>::max() - used) {
        throw DynamicException("Declared block gas exceeds uint64");
      }
      used += static_cast<uint64_t>(gas);
    }
    return used;
  }
  for (const auto& tx : block.getTxs()) accountTransactionGas(storage, *tx, block.getNHeight(), used);
  return used;
}

uint64_t feeHistoryQuantity(const json& parameter) {
  if (parameter.is_string()) {
    const auto& value = parameter.get_ref<const std::string&>();
    const size_t maxLength = value.starts_with("0x") ? 18 : 20;
    if (value.size() > maxLength) throw Error(-32602, "Fee history quantity exceeds uint64");
  }
  try {
    return parse<uint64_t>(parameter);
  } catch (const Error&) {
    throw Error(-32602, "Fee history expects a block quantity or the latest selector");
  }
}

void checkEventIdentity(const FinalizedBlock& block, const Event& event) {
  const auto& txs = block.getTxs();
  const auto index = event.getTxIndex();
  if (event.getBlockIndex() != block.getNHeight() || index >= txs.size() ||
      event.getTxHash() != txs[index]->hash()) {
    throw DynamicException("Event does not identify a transaction in its finalized block");
  }
}

} // namespace

// ------------------------------------------------------------------
// FinalizedBlockCache
// ------------------------------------------------------------------

Blockchain::FinalizedBlockCache::FinalizedBlockCache(size_t capacity)
  : capacity_(capacity),
    ring_(capacity),
    nextInsertPos_(0)
{
}

void Blockchain::FinalizedBlockCache::insert(std::shared_ptr<const FinalizedBlock> block) {
  if (!block) {
    return;
  }
  std::unique_lock<std::shared_mutex> lock(mutex_);
  auto& ringBlock = ring_[nextInsertPos_];
  if (ringBlock) {
    // Remove the height and hash indices that are currently pointing to the shared_ptr
    // that's going to be overwritten by `block`.
    byHeight_.erase(ringBlock->getNHeight());
    byHash_.erase(ringBlock->getHash());
  }
  ringBlock = block;
  byHeight_[block->getNHeight()] = block;
  byHash_[block->getHash()] = block;
  nextInsertPos_ = (nextInsertPos_ + 1) % capacity_;
}

std::shared_ptr<const FinalizedBlock> Blockchain::FinalizedBlockCache::getByHeight(uint64_t height) {
  std::shared_lock<std::shared_mutex> lock_(mutex_);
  auto it = byHeight_.find(height);
  if (it != byHeight_.end()) {
    return it->second;
  }
  return nullptr;
}

std::shared_ptr<const FinalizedBlock> Blockchain::FinalizedBlockCache::getByHash(const Hash& hash) {
  std::shared_lock<std::shared_mutex> lock_(mutex_);
  auto it = byHash_.find(hash);
  if (it != byHash_.end()) {
    return it->second;
  }
  return nullptr;
}

void Blockchain::FinalizedBlockCache::clear() {
  std::unique_lock<std::shared_mutex> lock_(mutex_);
  nextInsertPos_ = 0;
  ring_.clear();
  ring_.resize(capacity_);
  byHeight_.clear();
  byHash_.clear();
}

// ------------------------------------------------------------------
// Blockchain
// ------------------------------------------------------------------

Blockchain::Blockchain(
  const Options& options, std::string instanceId, bool forceSeedMode,
  std::function<bool()> httpStartForTest
)
  : instanceId_(instanceId),
    options_(options),
    comet_(
      this, instanceId, options_,
      forceSeedMode ?
        json::parse(std::string(R"({"p2p": {"seed_mode": true}})")) // force seed_mode setting to true
        : static_cast<json>(nullptr) // no CometBFT parameters to override
    ),
    state_(*this),
    storage_(*this),
    http_(options_.getHttpPort(), *this),
    httpStartForTest_(httpStartForTest),
    txCache_(TX_CACHE_SIZE),
    fbCache_(FINALIZEDBLOCK_CACHE_SIZE),
    blockHeightToHashCache_(BLOCK_HASH_CACHE_SIZE)
{
}

Blockchain::Blockchain(
  const std::string& blockchainPath, std::string instanceId, bool forceSeedMode,
  std::function<bool()> httpStartForTest
)
  : Blockchain(Options::fromFile(blockchainPath), instanceId, forceSeedMode, httpStartForTest)
{
}

void Blockchain::lockBlockProcessing() {
  std::scoped_lock lock(incomingBlockLockMutex_);
  incomingBlockLock_ = true;
}

void Blockchain::unlockBlockProcessing() {
  incomingBlockLock_ = false;
}

int Blockchain::getNumUnconfirmedTxs() {
  json ret;
  if (comet_.rpcSyncCall("num_unconfirmed_txs", {}, ret)) {
    if (ret.contains("result") && ret["result"].contains("n_txs")) {
      return std::stoi(ret["result"]["n_txs"].get<std::string>());
    }
  }
  return -1;
}

bool Blockchain::getBlockRPC(const Hash& blockHash, json& ret) {
  // Test-only seam: drive the cache-miss path without a network round trip.
  if (this->getBlockRpcByHashForTest_) {
    return this->getBlockRpcByHashForTest_(blockHash, ret);
  }
  Bytes hx = Hex::toBytes(blockHash.hex());
  std::string encodedHexBytes = base64::encode_into<std::string>(hx.begin(), hx.end());
  json params = { {"hash", encodedHexBytes} };
  return comet_.rpcSyncCall("block_by_hash", params, ret);
}

bool Blockchain::getBlockRPC(const uint64_t blockHeight, json& ret) {
  // Test-only seam: drive the cache-miss path without a network round trip.
  if (this->getBlockRpcByHeightForTest_) {
    return this->getBlockRpcByHeightForTest_(blockHeight, ret);
  }
  json params = { {"height", std::to_string(blockHeight)} };
  return comet_.rpcSyncCall("block", params, ret);
}

bool Blockchain::getTxRPC(const Hash& txHash, json& ret) {
  // (sha3->sha256 translation no longer needed as cometbft-bdk uses sha3)
  Bytes hx = Hex::toBytes(txHash.hex());
  std::string encodedHexBytes = base64::encode_into<std::string>(hx.begin(), hx.end());
  json params = { {"hash", encodedHexBytes} };
  return comet_.rpcSyncCall("tx", params, ret);
}

void Blockchain::putTx(const Hash& tx, const TxCacheValueType& val) {
  txCache_.put(tx, val);
}

void Blockchain::setGetTxCacheSize(const uint64_t cacheSize) {
  txCache_.resize(cacheSize);
}

uint64_t Blockchain::saveSnapshot() {
  // NOTE/IMPORTANT: Validator nodes should never be used to save snapshots.
  // Must always use a dedicated snapshotter node.
  // Setting stateDumpTrigger > 0 in Options for a validator node is probably an user error or a documentation fail.
  try {
    // Ensure we can find or create the snapshots root; skip if we can't
    std::filesystem::path snapshotsRoot = options_.getRootPath() + std::string("/snapshots/");
    if (!std::filesystem::exists(snapshotsRoot) || !std::filesystem::is_directory(snapshotsRoot)) {
      if (!std::filesystem::create_directory(snapshotsRoot)) {
        throw DynamicException("Failed to create snapshots directory " + snapshotsRoot.string());
      }
    }
    // Snapshot (DB) dir will be <bdk-root-dir>/snapshots/<heightnum>/. The height is
    // observed and the generation is written under the same State lock boundary, so
    // the directory name can never describe a different height than the rows it
    // contains. An already-complete same-height generation is an idempotent no-op;
    // an incomplete one is preserved as nonnumeric evidence before republication.
    const uint64_t publishedHeight = state_.saveSnapshotForCurrentHeight(
      [&snapshotsRoot](uint64_t height) {
        return (snapshotsRoot / std::to_string(height)).string();
      }
    );
    if (publishedHeight > lastSnapshotHeight_) {
      lastSnapshotHeight_ = publishedHeight;
    }
    return publishedHeight;
  } catch (std::exception& ex) {
    throw DynamicException("Cannot save snapshot: " + std::string(ex.what()));
  }
}

void Blockchain::cleanup() {
  persistStateSkipCount_ = 0;
  latest_.store(nullptr);
  txCache_.clear();
  blockHeightToHashCache_.clear();
  fbCache_.clear();
  mempool_.clear();
  state_.resetState(); // Invalidate app state; it becomes valid after initChain() or loadSnapshot().
}

void Blockchain::start() {
  start(std::stop_token{});
}

void Blockchain::start(std::stop_token cancellation) {
  // Simple state transition checker
  if (started_) {
    LOGWARNINGP("Blockchain::start(): BDK node is already started.");
    return;
  }
  started_ = true;
  LOGINFOP("Starting BDK node...");

  const auto requireStartup = [&] {
    if (cancellation.stop_requested()) throw DynamicException("Blockchain startup interrupted");
  };
  try {
    requireStartup();
    // Blockchain state should already be reset, but ensure
    cleanup();

    // Test-only seam: exercise the production HTTP-start failure path without
    // requiring a live CometBFT instance.
    if (this->httpStartForTest_) {
      if (!this->httpStartForTest_()) {
        throw DynamicException("Failed to start the HTTP server");
      }
      return;
    }

    // Wait for Comet to be in RUNNING state, since that is required
    // for e.g. Comet::sendTransaction() to succeed.
    this->comet_.setPauseState(CometState::RUNNING);
    this->comet_.start();
    // Register after Comet initializes its stop state. Registration also
    // handles a shutdown request already received during that initialization.
    std::stop_callback interruptOnStop(cancellation, [this] { this->comet_.interrupt(); });
    // NOTE: We must wait forever (0) since we don't know how long it takes to load
    //       snapshots, for example.
    //       That also means the driver must throw an error if CometBFT fails or
    //       any other failure happens before the RUNNING state is reached, since
    //       an error condition raised by the driver will interrupt waitPauseState(0).
    std::string cometErr = this->comet_.waitPauseState(0);
    requireStartup();
    if (cometErr != "") {
      throw DynamicException("Error while waiting for CometBFT: " + cometErr);
    }
    this->comet_.setPauseState();
    requireStartup();

    // Start RPC. A listener that cannot open/option/bind/listen/accept must
    // abort startup instead of leaving the node half-started.
    if (!this->http_.start()) {
      throw DynamicException("Failed to start the HTTP server");
    }
    requireStartup();
  } catch (...) {
    // Roll the start()/stop() cycle back so the caller can retry or exit cleanly.
    this->http_.stop();
    this->comet_.stop();
    this->started_ = false;
    throw;
  }
}

void Blockchain::stop() {
  // Simple state transition checker
  if (!started_) {
    LOGWARNINGP("Blockchain::stop(): BDK node is already stopped.");
    return;
  }
  started_ = false;
  LOGINFOP("Stopping BDK node...");

  // A test or caller can leave block processing locked while an ABCI
  // FinalizeBlock handler is waiting in incomingBlock(). Release it before
  // Comet joins its handler pool, including after an exception in the caller.
  unlockBlockProcessing();

  // Stop
  this->http_.stop();
  this->comet_.stop();

  // Clean up state (frees resources)
  cleanup();
}

void Blockchain::interrupt() {
  // If setsid is not available for the Comet driver, this helps, because
  // without setsid, CTRL+C (SIGINT) from a terminal gets propagated to
  // the cometbft child process (could also be prevented by changing
  // the process group of the child process, but that requires using
  // posix_spawn() directly instead of relying on Boost::Process).
  // By notifying the Comet driver that it is stopping, it will know to
  // not error out just because cometbft is terminating itself unexpectedly.
  // Also note that if you do "kill -SIGINT <pid>" for this process, that
  // will never cause cometbft to receive SIGINT as well. That only happens
  // with CTRL+C to the terminal, since that sends SIGINT to the entire
  // foreground process group, which includes child processes by default.
  // Finally, note that cometbft being terminated via CTRL+C or the Comet
  // driver exiting with errors is harmless, but looks bad and is confusing.
  comet_.interrupt();
}

Blockchain::~Blockchain() {
  if (started_) {
    stop();
  }
}

std::shared_ptr<const FinalizedBlock> Blockchain::latest() const {
  return latest_.load();
}

uint64_t Blockchain::getLatestHeight() const {
  auto latestPtr = latest_.load();
  if (!latestPtr) { return 0; }
  return latestPtr->getNHeight();
}

std::shared_ptr<const FinalizedBlock> Blockchain::cacheBlock(const json& block) {
  // If the JSON response is invalid, fromRPC() will throw.
  std::shared_ptr<const FinalizedBlock> bp = std::make_shared<const FinalizedBlock>(FinalizedBlock::fromRPC(block, options_.getChainID()));
  fbCache_.insert(bp);
  blockHeightToHashCache_.put(bp->getNHeight(), bp->getHash());
  return bp;
}

std::shared_ptr<const FinalizedBlock> Blockchain::getBlock(const Hash& hash, json* retPtr) {
  std::shared_ptr<const FinalizedBlock> bp = fbCache_.getByHash(hash);
  // If there's a cached entry, return it.
  // (Unless retPtr is set, in which case a RPC request is forced)
  if (bp && !retPtr) {
    return bp;
  }
  // Not cached, or bypassing cache; retrieve via cometbft RPC
  json blockJson;
  json* blockJsonPtr = &blockJson;
  if (retPtr) {
    blockJsonPtr = retPtr;
  }
  if (!getBlockRPC(hash, *blockJsonPtr)) {
    return {};
  }
  if (bp) {
    // Don't need to cacheBlock() if it was already in the fbCache_.
    return bp;
  }
  // Did not have a FinalizedBlock, so create one from the JSON, cache it, and return it here.
  return cacheBlock(*blockJsonPtr);
}

std::shared_ptr<const FinalizedBlock> Blockchain::getBlock(uint64_t height, json* retPtr) {
  std::shared_ptr<const FinalizedBlock> bp = fbCache_.getByHeight(height);
  // If there's a cached entry, return it.
  // (Unless retPtr is set, in which case a RPC request is forced)
  if (bp && !retPtr) {
    return bp;
  }
  // Not cached, or bypassing cache; retrieve via cometbft RPC
  json blockJson;
  json* blockJsonPtr = &blockJson;
  if (retPtr) {
    blockJsonPtr = retPtr;
  }
  if (!getBlockRPC(height, *blockJsonPtr)) {
    return {};
  }
  if (bp) {
    // Don't need to cacheBlock() if it was already in the fbCache_.
    return bp;
  }
  // Did not have a FinalizedBlock, so create one from the JSON, cache it, and return it here.
  return cacheBlock(*blockJsonPtr);
}

Hash Blockchain::getBlockHash(const uint64_t height, bool forceRPC) {
  if (!forceRPC) {
    std::shared_ptr<const FinalizedBlock> bp = fbCache_.getByHeight(height);
    if (bp) {
      return bp->getHash();
    }

    // We don't want to load the entire block on the fbCache_ just to figure out the
    // block hash for the block height.
    // First, check in the block height --> block hash cache.
    std::optional<Hash> hashOpt = blockHeightToHashCache_.get(height);
    if (hashOpt) {
      return *hashOpt;
    }
  }

  // Query the "blockchain" RPC endpoint, which does not give us the full block, but
  // rather just block headers. Crucially, the "blockchain" endpoint actually gives
  // us the block_id (the actual block hash for the block height).
  json params = json::array();
  std::string heightStr = std::to_string(height);
  params[0] = heightStr;
  params[1] = heightStr;
  json ret;
  if (comet_.rpcSyncCall("blockchain", params, ret)) {
    if (ret.is_object() && ret.contains("result") && ret["result"].is_object()) {
      const auto& result = ret["result"];
      if (result.contains("block_metas") && result["block_metas"].is_array()) {
        const auto& block_metas = result["block_metas"];
        if (block_metas.size() > 1) {
          // This would only happen if our request params are badly formatted, as
          // CometBFT seems to return a whole page of latest block headers when it can't understand the
          // minheight and maxheight params.
          LOGERROR("getBlockHash() blockchain headers RPC response size is not 1: " + std::to_string(block_metas.size()));
        } else if (block_metas.size() == 1) {
          if (block_metas[0].contains("block_id") && block_metas[0]["block_id"].is_object()) {
            // Double-check that block_metas[0].header.height matches the height we want
            try {
              std::string returnedHeightStr = block_metas[0]["header"]["height"].get<std::string>();
              if (returnedHeightStr != heightStr) {
                LOGERROR("getBlockHash() blockchain headers RPC response for height " + heightStr + " returned wrong height: " + returnedHeightStr);
                return Hash();
              }
            } catch (const std::exception& ex) {
              LOGERROR("getBlockHash(): Error parsing block header height: " + std::string(ex.what()));
              return Hash();
            }
            // Finally, try to get the block_id.hash and return it
            const auto& block_id = block_metas[0]["block_id"];
            if (block_id.contains("hash") && block_id["hash"].is_string()) {
              try {
                Hash blockHash = Hash(Hex(block_id["hash"].get<std::string>()).bytes());
                blockHeightToHashCache_.put(height, blockHash); // Feed the block height to block hash cache
                return blockHash;
              } catch (const std::exception& ex) {
                LOGERROR("getBlockHash(): Error parsing block hash: " + std::string(ex.what()));
              }
            }
          }
        } else {
          // block_metas is empty; probably asked for a nonexistent height in the block store.
          LOGTRACE("getBlockHash(): no block header found for height: " + heightStr);
        }
      }
    }
  } else {
    LOGERROR("getBlockHash(): blockchain headers RPC request failed.");
  }

  // Just return an empty hash if we can't figure it out.
  return Hash();
}

Blockchain::GetTxResultType Blockchain::getTx(const Hash& tx) {
  // First thing we would do is check a TxBlock object cached in RAM (or the
  //  TxBlock plus all the other elements in the tuple that we are fetching).
  //
  // We NEED this RAM cache because the transaction indexer at the cometbft
  //  end lags a bit -- the transaction simply isn't there for a while AFTER the
  //  block is delivered, so we need to cache this on our end in RAM anyway
  //  (we proactively cache the tx the moment we know it exists, via putTx()).
  // CometBFT RPC retrieval will work fine for older data that has been flushed
  //  from this RAM cache already.

  // Translate the transaction hash to (block height, block index).
  // If a mapping is found, we just transform this query into a
  //   GetTxByBlockNumberAndIndex() and we're done.
  std::optional<TxCacheValueType> valOpt = txCache_.get(tx);
  if (valOpt) {
    TxCacheValueType& val = *valOpt;
    LOGTRACE("Storage::getTx(" + tx.hex().get() + "): cache hit");
    return getTxByBlockNumberAndIndex(val.blockHeight, val.blockIndex);
  }
  LOGTRACE("Storage::getTx(" + tx.hex().get() + "): cache miss");

  // The txCache_ doesn't know about this transaction hash, meaning it's likely
  // (if the txCache_ is large enough) that we don't have a FinalizedBlock that
  // has the TxBlock we want. So we have to send an individual-transaction-by-hash
  // query to cometbft, use it to build a TxBlock and return the result tuple here.
  json ret;
  if (getTxRPC(tx, ret)) {
    if (ret.is_object() && ret.contains("result") && ret["result"].is_object()) {
      // Validate returned JSON
      const auto& result = ret["result"];
      if (
          result.contains("tx") && result["tx"].is_string() &&
          result.contains("height") && result["height"].is_string() &&
          result.contains("index") && result["index"].is_number_integer()
        )
      {
        // Base64-decode the tx string data into a Bytes
        Bytes txBytes = base64::decode_into<Bytes>(result["tx"].get<std::string>());

        // CometBFT also indexes the 32-byte random item at the end of each block.
        // It is not a transaction.
        if (txBytes.size() == Hash{}.size()) return {};

        // Decode Bytes into a TxBlock
        uint64_t chainId = options_.getChainID();
        std::shared_ptr<TxBlock> txBlock = std::make_shared<TxBlock>(txBytes, chainId, false); // verifySig=false

        // Block height and index of tx within block
        uint64_t blockHeight = std::stoull(result["height"].get<std::string>());
        uint64_t blockIndex = result["index"].get<int>();

        LOGTRACE(
          "getTx(" + tx.hex().get() + "): blockIndex=" +
          std::to_string(blockIndex) + " blockHeight=" +
          std::to_string(blockHeight)
        );

        // Assemble return value
        return { txBlock, blockIndex, blockHeight };
      } else {
        LOGTRACE("getTx(): bad tx call result: " + result.dump());
      }
    } else {
      LOGTRACE("getTx(): bad rpcSyncCall result: " + ret.dump());
    }
  } else {
    LOGTRACE("getTx(): rpcSyncCall('tx') failed");
  }
  LOGTRACE("getTx(" + tx.hex().get() + ") FAIL!");
  return {};
}

Blockchain::GetTxResultType Blockchain::getTxByBlockHashAndIndex(const Hash& blockHash, const uint64_t blockIndex) {
  std::shared_ptr<const FinalizedBlock> bp = fbCache_.getByHash(blockHash);
  if (!bp) {
    // If FinalizedBlock cache miss, retrieve the block from RPC then feed the cache
    json ret;
    if (!getBlockRPC(blockHash, ret)) {
      return {};
    }
    // Retain the pointer cacheBlock() returns: the local was null on this path,
    // so the freshly reconstructed block must be adopted here.
    bp = cacheBlock(ret);
  }
  // Validate before indexing: an out-of-range index must yield the documented
  // null result instead of out-of-bounds vector access, and must not mutate the
  // cache (cacheBlock() above only runs for a legitimate cache miss).
  if (bp == nullptr || blockIndex >= bp->getTxs().size()) {
    return {};
  }
  return {
    bp->getTxs()[blockIndex],
    blockIndex,
    bp->getNHeight()
  };
}

Blockchain::GetTxResultType Blockchain::getTxByBlockNumberAndIndex(uint64_t blockHeight, uint64_t blockIndex) {
  std::shared_ptr<const FinalizedBlock> bp = fbCache_.getByHeight(blockHeight);
  if (!bp) {
    // If FinalizedBlock cache miss, retrieve the block from RPC then feed the cache
    json ret;
    if (!getBlockRPC(blockHeight, ret)) {
      return {};
    }
    // Retain the pointer cacheBlock() returns: the local was null on this path,
    // so the freshly reconstructed block must be adopted here.
    bp = cacheBlock(ret);
  }
  // Validate before indexing: an out-of-range index must yield the documented
  // null result instead of out-of-bounds vector access, and must not mutate the
  // cache (cacheBlock() above only runs for a legitimate cache miss).
  if (bp == nullptr || blockIndex >= bp->getTxs().size()) {
    return {};
  }
  return {
    bp->getTxs()[blockIndex],
    blockIndex,
    bp->getNHeight() // == blockHeight
  };
}

std::shared_ptr<TxBlock> Blockchain::getUnconfirmedTx(const Hash& txHash) {
  std::shared_lock<std::shared_mutex> lock(mempoolMutex_);
  auto it = mempool_.find(txHash);
  if (it != mempool_.end()) {
    return it->second;
  }
  return std::shared_ptr<TxBlock>{}; // nullptr
}

// ------------------------------------------------------------------
// CometListener
// ------------------------------------------------------------------

void Blockchain::initChain(
  const uint64_t genesisTime, const std::string& chainId, const Bytes& initialAppState, const uint64_t initialHeight,
  const std::vector<CometValidatorUpdate>& initialValidators, Bytes& appHash
) {
  try {
    // Ensure Init chain ID matches Options chain ID
    uint64_t providedChainId = std::stoull(chainId);
    if (providedChainId != this->options_.getChainID()) {
      throw DynamicException(
        "initChain(): Chain ID " + std::to_string(providedChainId) +
        " does not match Options chain ID " + std::to_string(this->options_.getChainID())
      );
    }
  } catch (const std::exception& e) {
    throw DynamicException("initChain(): Invalid chain ID: " + std::string(e.what()));
  }

  // Initialize the machine state on InitChain.
  // NOTE: State height counting is skewed +1 in ABCI Init for some reason.
  //   The genesis.json "initial height" value of 0 is invalid; 1 is the minimum.
  //   This seemingly only applies to ABCI Init; height behaves as expected
  //   elsewhere (0 == chain/state after 0 blocks, 1 == chain/state after 1 block, etc.)
  // Restore genesis accounts from /snapshots/0. The release binary uses the
  // separate genesis app_state marker to select the native creation registry.
#if defined(BDK_NATIVE_RELEASE_V1)
  options_.verifyNativeRegistryGenesis(initialAppState);
#endif
  std::string genesisSnapshot = "";
  std::filesystem::path snapshot0 = options_.getRootPath() + std::string("/snapshots/0");
  if (std::filesystem::exists(snapshot0) && std::filesystem::is_directory(snapshot0)) {
    // A /snapshots/0 left by the upgraded writer is embedded only
    // once certified. One without an attempt marker predates the upgrade and
    // stays trusted. There is no older generation to fall back to here, so an
    // uncertified one is refused instead of silently starting from another genesis.
    if (!SnapshotPublication::isSelectable(snapshot0.parent_path(), 0)) {
      throw DynamicException(
        "Genesis snapshot " + snapshot0.string() + " is an uncertified upgraded publication; refusing to embed it"
      );
    }
    genesisSnapshot = snapshot0.string();
    LOGINFO("Found genesis snapshot: " + genesisSnapshot);
  }
  state_.initChain(initialHeight - 1, genesisTime, initialValidators, genesisSnapshot);

  // Bind the embedded/baseline recovery identity. An embedded /snapshots/0
  // genesis snapshot and the empty-genesis replay path are both verified
  // selections, so no later fallback can reinterpret them.
  snapshotSelection_.source = genesisSnapshot.empty()
    ? SnapshotSelection::Source::REPLAY_BASELINE
    : SnapshotSelection::Source::EMBEDDED;
  snapshotSelection_.height = state_.getHeight();
  snapshotSelection_.selected = true;
}

void Blockchain::checkTx(const Bytes& tx, const bool recheck, int64_t& gasWanted, bool& accept) {
  // State::validateTransaction() has an internal model of the mempool, so it is capable
  // of knowing that transactions from the same account and a sequence of nonces (current nonce,
  // current nonce + 1, current nonce + 2, etc.) are all valid, as long as it looks like the
  // account can pay for all of them.
  // The mempool model is maintained automatically in a transparent fashion by State. It only
  // needs to know if State:: validateTransaction() is being called for CheckTx and is thus
  // determining transaction eviction from the mempool when CheckTx returns `false`.
  try {
    // Get a TxBlock
    std::shared_ptr<TxBlock> parsedTx;
    bool makeNew = false;
    if (recheck) {
      // If it's a recheck, we must already have a TxBlock on our side
      Hash txHash = Utils::sha3(tx);
      parsedTx = getUnconfirmedTx(txHash);
      if (!parsedTx) {
        // should never happen, since we should always find the TxBlock in the mempool during a recheck
        LOGWARNING("Transaction " + txHash.hex().get() + " not found in mirror mempool during a recheck.");
        makeNew = true;
      }
    } else {
      // Not a recheck, so must parse tx Bytes into a TxBlock
      makeNew = true;
    }
    if (makeNew) {
      // Verify signature only if it's not a recheck.
      parsedTx = std::make_shared<TxBlock>(tx, options_.getChainID(), !recheck);
    }

    // Validate the TxBlock
    accept = state_.validateTransaction(*parsedTx, true);

    // Populate gas_wanted for every accepted transaction with a checked signed conversion.
    // State::validateTransaction() already enforces the EVMC int64 gas domain (Admission::
    // representable) and the intrinsic floor, so an accepted transaction always has a positive
    // gas limit that fits int64. Re-check defensively so CheckTx can never advertise zero,
    // negative or truncated gas_wanted.
    if (accept) {
      const uint256_t& gasLimit = parsedTx->getGasLimit();
      if (gasLimit == 0 || gasLimit > uint256_t(TxGas::maxRepresentableGasLimit)) {
        accept = false;
      } else {
        gasWanted = static_cast<int64_t>(gasLimit);
      }
    }

    // Do mirror mempool maintenance
    if (accept) {
       if (!recheck) {
        // Add to our mirror mempool if the tx is accepted (is valid) and it is not a recheck.
        // NOTE: Txs that have already been included in a finalized block necessarily need to
        // fail validateTransaction(), since they would e.g. contain a dead account nonce, and
        // thus wouldn't be re-included in either the CometBFT mempool or our mempool_ model.
        std::unique_lock<std::shared_mutex> lock(mempoolMutex_);
        mempool_[parsedTx->hash()] = parsedTx;
       }
    } else {
      if (recheck) {
        // Remove from our mirror mempool if the tx is rejected (is invalid) and it is a recheck.
        // (If it is not a recheck, the transaction never entered the mempool, so no need to erase).4
        std::unique_lock<std::shared_mutex> lock(mempoolMutex_);
        mempool_.erase(parsedTx->hash());
      }
    }
  } catch (const std::exception& ex) {
    LOGDEBUG("ERROR: Blockchain::checkTx(): " + std::string(ex.what()));
    accept = false;
  }
}

void Blockchain::incomingBlock(
  std::unique_ptr<CometBlock> block, Bytes& appHash,
  std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
) {
  std::scoped_lock lock(incomingBlockLockMutex_);
  while (incomingBlockLock_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  try {
    // The factory method should construct a FinalizedBlock which is then automatically moved
    //  into the shared_ptr, as it is a temporary.
    // NOTE: We pass in a pointer to our mempool_, which allows FinalizedBlock::fromCometBlock()
    //  to (i) build the FinalizedBlock instance by reusing the TxBlock objects in the mempool_
    //  instead of parsing bytes again and (ii) doing maintenace to mempool_ for us by removing
    //  the txs from mempool_ that are included in the block (since they are no longer unconfirmed,
    //  they *must* be removed from mempool_).
    // Deterministic FinalizeBlock/replay preflight: reject a poisoned finalized
    // body BEFORE FinalizedBlock::fromCometBlock() can move included transactions
    // out of the mirror mempool. Parsing the raw body here is read-only, so a
    // deterministic rejection leaves the mirror mempool and the State model
    // untouched as well as latest_/fbCache_/state/event/trace/cache/durable
    // storage. The same checked gate is used by RPC submission, CheckTx/recheck,
    // PrepareProposal and ProcessProposal.
    //
    // The last raw tx is the block randomness (not an Ethereum transaction), so
    // it is skipped. If the body is too short or the randomness marker is
    // malformed, fromCometBlock() below performs its own canonical validation
    // and throws before it touches the mempool.
    if (!block->txs.empty() && block->txs.back().size() == 32) {
      uint64_t totalBlockGas = 0;
      for (size_t i = 0; i + 1 < block->txs.size(); ++i) {
        const TxBlock preflightTx(block->txs[i], options_.getChainID(), false);
        if (!TxGas::allowsType2GasLimit(preflightTx.getGasLimit(), block->height)) {
          throw DynamicException("Incoming block transaction exceeds the Osaka transaction gas limit");
        }
        const TxGas::Admission admission = TxGas::checkAdmission(
          preflightTx.getGasLimit(), preflightTx.getData(), !preflightTx.hasTo(),
          preflightTx.getAccessList(), TxGas::rulesetAt(block->height)
        );
        if (!admission.representable || admission.initcodeTooLarge || !admission.sufficient) {
          throw DynamicException("Incoming block transaction fails gas-domain/intrinsic preflight");
        }
        // Fee-invalid bodies must fail before the factory evicts mirror entries
        // or latest_/fbCache_ publish a block that State will reject.
        if (!FeeProfile::checkAdmission(preflightTx)) {
          throw DynamicException("Incoming block transaction fails fixed-price fee preflight");
        }
        // Independently recompute the cumulative admitted gas of the decided body and reject
        // an impossible over-budget block before any mutation/publication below.
        if (!blockGasWithinBudget(
          COMETBFT_BLOCK_PARAM_MAX_GAS, totalBlockGas, preflightTx.getGasLimit()
        )) {
          throw DynamicException("Incoming block exceeds activation-bound block gas budget");
        }
      }
    }

    // The first block replayed after a snapshot arrives without its parent hash,
    // because the driver only knows the hashes of the blocks it has delivered.
    if (block->prevHash.empty() && block->height > 1) {
      if (const auto parent = state_.getAppliedBlockHash(block->height - 1)) block->prevHash = parent->asBytes();
    }

    // Decode without draining the mirror mempool: State can still reject the
    // block's height or history identity after this read-only preparation.
    auto fbPtr = std::make_shared<const FinalizedBlock>(
      FinalizedBlock::fromCometBlock(*block, options_.getChainID())
    );

    // Advance machine state (does ++state_.height_)
    // Block processing will also generate the validator set updates, since both the
    //   SystemContract and the validator set schedule (pending and active validator
    //   sets) are tracked by the State.
    // NOTE: State::processBlock() knows that it has to remove the transactions that
    // are processed into the state from its internal mempool model.
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::unique_lock publicationLock(simulationPublicationMutex_);
    state_.processBlock(*fbPtr, succeeded, gasUsed, validatorUpdates);

    // Application succeeded: publish the finalized identity and then retire
    // included mirror entries. A rejected State application changes neither.
    fbCache_.insert(fbPtr);
    latest_.store(fbPtr);
    {
      std::unique_lock lock(mempoolMutex_);
      for (const auto& tx : fbPtr->getTxs()) mempool_.erase(tx->hash());
    }

    // The last raw tx in the block is not an actual transaction, so it doesn't get an
    // actual tx result generated by processBlock() (which operates on TxBlock objs only).
    // fbTxs.size() must already be exactly the raw tx count - 1, otherwise this block
    // would have not been validated (and thus finalized).
    const auto& fbTxs = fbPtr->getTxs();
    size_t txBlockCount = fbTxs.size();
    for (uint32_t i = 0; i < txBlockCount; ++i) {
      const TxBlock& txBlock = *fbTxs[i];

      // Fill in the txResults that get sent to cometbft for storage
      CometExecTxResult txRes;
      txRes.code = succeeded[i] ? 0 : 1;
      txRes.gasUsed = gasUsed[i];
      // The body preflight above guarantees the declared limit fits int64 and is positive.
      txRes.gasWanted = static_cast<int64_t>(txBlock.getGasLimit());
      txResults.emplace_back(txRes);

      // Add a txhash->(blockheight,blockindex) entry to the txCache_ so
      // queries by txhash can find the FinalizedBlock object and thus the
      // TxBlock object.
      putTx(txBlock.hash(), TxCacheValueType{block->height, i});
    }

    // All raw transactions must generate a txResult entry, so append a fake result for
    //  the obligatory last raw tx, which is the randomness hash and not an actual Eth tx.
    txResults.emplace_back(CometExecTxResult{}); // code==0, gasWanted==0, gasUsed==0

  } catch (const std::exception& ex) {
    // Propagate preflight/application failures. Head/cache publication above
    // starts only after State::processBlock has returned successfully.
    LOGERROR("ERROR: Blockchain::incomingBlock(): " + std::string(ex.what()));
    throw DynamicException(
      "Blockchain::incomingBlock(): deterministic rejection: " + std::string(ex.what())
    );
  }
}

void Blockchain::buildBlockProposal(
  const uint64_t maxTxBytes, const CometBlock& block, bool& noChange, std::vector<size_t>& txIds,
  std::vector<Bytes>& injectTxs
) {
  // Validator generates a random number that user transactions can directly access from
  // the block that they are included in; this will always be at the last raw transaction index.
  // This basic randomness source is secure for an use case if (i) the proposer can be trusted,
  // and (ii) there are enough validators available to honestly vote for the block (or at least
  // not behave in a faulty manner on purpose to reject an otherwise good proposed block with
  // its proposed simple randomness source and included txs).
  if (maxTxBytes < 32) {
    throw DynamicException("Cannot buildBlockProposal: maxTxBytes must be at least 32");
  }
  uint64_t effectiveMaxTxBytes = maxTxBytes - 32; // randomHash uses block tx space
  uint64_t admissionHeight = block.height;
  if (admissionHeight == 0) {
    const auto committedHeight = state_.getHeight();
    admissionHeight = committedHeight + (committedHeight != std::numeric_limits<uint64_t>::max());
  }
  // Entropy failure must propagate before any caller-owned proposal output changes.
  Bytes randomness = Utils::randBytes(32);
  injectTxs.emplace_back(std::move(randomness));
  noChange = false;

  // We need to build TxBlock objects from the raw transactions to parse from, nonce, etc.
  std::vector<std::optional<TxBlock>> parsedTxs;
  parsedTxs.reserve(block.txs.size());
  for (const auto& rawTx : block.txs) {
    try {
      parsedTxs.emplace_back(TxBlock(rawTx, options_.getChainID(), false)); // verifySig=false
    } catch (const std::exception& ex) {
      parsedTxs.emplace_back(std::nullopt);
    }
  }

  // Transaction map considering (from account, nonce, tx cost)
  std::map<
    Address, // from account address -->
    std::map<
      uint256_t, // nonce -->
      std::vector< // transactions (all with the same nonce)
        std::pair<
          size_t, // index into block.txs and parsedTxs
          uint256_t // transaction max fee (we want to pick the one that pays the most)
        >
      >
    >
  > accountToNonces;

  // Build the accountToNonces mapping for all parsedTxs
  for (size_t i = 0; i < parsedTxs.size(); ++i) {
    if (!parsedTxs[i].has_value()) {
      continue;
    }
    const TxBlock& txBlock = *parsedTxs[i];
    // Exclude an oversized candidate before ranking replacements for the same nonce.
    if (!TxGas::allowsType2GasLimit(txBlock.getGasLimit(), admissionHeight)) continue;
    // Likewise from activation a candidate below its intrinsic or EIP-7623 floor
    // must not displace an admissible transaction with the same nonce.
    if (const auto ruleset = TxGas::rulesetAt(admissionHeight); ruleset == TxGas::Ruleset::Osaka &&
        !TxGas::checkAdmission(txBlock.getGasLimit(), txBlock.getData(), !txBlock.hasTo(),
                               txBlock.getAccessList(), ruleset).sufficient) continue;
    const Address& fromAddr = txBlock.getFrom();
    const uint256_t& nonce = txBlock.getNonce();
    // We will compare how much transactions with the same nonce pay, ignoring the value transferred.
    // (the value transferred is checked by validateTransactionInternal())
    const auto fee = FeeProfile::checkAdmission(txBlock);
    if (!fee) continue;
    const uint256_t maxFee = fee->reservation;
    auto& nonceVec = accountToNonces[fromAddr][nonce];
    nonceVec.emplace_back(i, maxFee);
  }

  // Add transactions to the block proposal outparam (txIds)
  MempoolModel mm; // Blank mempool model (see comment in Blockchain::validateBlockProposal() below)
  txIds.clear();
  size_t totalBytes = 0;
  uint64_t totalGas = 0;
  for (const auto& [account, nonceMap] : accountToNonces) {
    // Iterate over all nonces mentioned in txs with same from account, in ascending order.
    for (const auto& [nonce, txVec] : nonceMap) {
      // Should never happen, but let's ensure.
      if (txVec.empty()) {
        break;
      }
      // For all txs with the same nonce, pick the most expensive (generates largest fee
      // and is probably the tx that the end user wants to override others w/ same nonce with).
      size_t bestTxIndex = txVec[0].first;
      uint256_t bestFee = txVec[0].second;
      for (size_t i = 1; i < txVec.size(); ++i) {
        if (txVec[i].second > bestFee) {
          bestTxIndex = txVec[i].first;
          bestFee = txVec[i].second;
        }
      }
      // Retrieve the corresponding parsed TxBlock object
      // (has_value() is true because it passed earlier filtering, but let's ensure)
      if (!parsedTxs[bestTxIndex].has_value()) {
        break;
      }
      const TxBlock& parsedTx = *parsedTxs[bestTxIndex];
      // This validity check will catch anything we haven't checked here.
      // We already know about the nonce sequence here, and we could do a nonce sequence check,
      //   and we could potentially use the information that we are validating txs from the same
      //   account in ascending nonce order to make the check of gas costs faster, as
      //   validateTransaction will scan every nonce in the sequence and add up the tx costs
      //   for each nonce we supply to it, while we could do this check with O(1) here by
      //   accumulating the gas cost in the loop. However, we'd probably just end up duplicating
      //   the entire validity check here, including eviction logic, so it's cleaner to just call
      //   validateTransaction() here.
      //   A potential mitigation would be to institute a limit in the number of txs this node
      //   implementation is willing to include, from the same sender account, in the same block.
      // Any failed transactions here will be flagged as "ejected" from State::mempoolModel_
      //   and NOT from the given temporary mm, as validateTransaction() always removes/ejects
      //   txs from the real mempool model, never from the custom temporary mm (as it would
      //   make zero sense to do maintenance in a throwaway, temporary mempool model anyways).
      if (!state_.validateTransaction(parsedTx, false, &mm, admissionHeight)) {
        // LOGXTRACE("tx " + parsedTx.hash().hex().get() + " for account is invalid, continuing to next nonce");
        // Skip txs that are invalid for whatever reason.
        // We need to continue; here instead of break; mostly because testing becomes a pain otherwise.
        // We could also break; and skip whatever the entire account is attempting on this block.
        continue;
      }
      // Check cumulative tx size limit
      const size_t thisTxSize = block.txs[bestTxIndex].size();
      if (totalBytes + thisTxSize > effectiveMaxTxBytes) {
        // Later nonces of this account cannot go in without this one. Smaller
        // transactions of other accounts can.
        break;
      }
      // Check the cumulative activation-bound block gas budget. Counting admitted gas here
      // (PrepareProposal) is independent of ProcessProposal, which recomputes it from scratch.
      if (!blockGasWithinBudget(COMETBFT_BLOCK_PARAM_MAX_GAS, totalGas, parsedTx.getGasLimit())) {
        // Same as above: only this account stops here.
        break;
      }
      // Include this transaction
      txIds.push_back(bestTxIndex);
      totalBytes += thisTxSize;
    }
  }
}

void Blockchain::validateBlockProposal(const CometBlock& block, bool& accept) {
  // NOTE: the last block.txs is not a real transaction, it is just a random number.
  // All we have to do is (i) ensure it is there, and (ii) ensure it is exactly 32 bytes long.
  if (block.txs.empty()) {
    LOGDEBUG("ERROR: Blockchain::validateBlockProposal(): txs is empty (missing randomHash).");
    accept = false;
    return;
  }
  if (block.txs[block.txs.size()-1].size() != 32) {
    LOGDEBUG("ERROR: Blockchain::validateBlockProposal(): txs[txs.size()-1].size() != 32 (broken randomHash).");
    accept = false;
    return;
  }

  // ProcessProposal is a deterministic read of canonical State plus an explicit,
  // call-local proposal model. The model tracks each sender's next expected nonce and
  // cumulative reserved cost, so gaps, exact-byte duplicates and distinct replacements
  // at an already-used proposal nonce are rejected, while one valid replacement and a
  // contiguous nonce sequence are accepted. It is deliberately NOT the real
  // State::mempoolModel_: PrepareProposal, RPC preflight and local CheckTx
  // replacement/ejection policy must not mutate or poison a later consensus decision.
  ProposalModel proposalModel;
  uint64_t totalGas = 0;
  for (int i = 0; i < block.txs.size()-1; ++i) { // last block.txs is not a real tx, so skip it (size()-1)
    const Bytes& tx = block.txs[i];
    try {
      // The canonical parser consumes the configured-domain predicate (chain ID) before
      // any field, sender, hash or cache state is produced, so a wrong-domain proposal is
      // rejected identically regardless of the local mempool cache/eject history.
      TxBlock parsedTx(tx, options_.getChainID(), false); // verifySig=false
      // Independently recompute the cumulative gas budget from the decided body instead of
      // trusting the proposer's order or any prior CheckTx state. A body whose admitted gas
      // exceeds the activation-bound budget is rejected as a whole.
      if (!blockGasWithinBudget(COMETBFT_BLOCK_PARAM_MAX_GAS, totalGas, parsedTx.getGasLimit())) {
        LOGDEBUG("ERROR: Blockchain::validateBlockProposal(): block exceeds activation-bound block gas budget.");
        accept = false;
        return;
      }
      if (!state_.validateProposalTransaction(parsedTx, proposalModel,
          block.height == 0 ? std::nullopt : std::optional{block.height})) {
        accept = false;
        return;
      }
    } catch (const std::exception& ex) {
      LOGDEBUG("ERROR: Blockchain::validateBlockProposal(): " + std::string(ex.what()));
      accept = false;
      return;
    }
  }
  accept = true;
}

void Blockchain::getCurrentState(uint64_t& height, Bytes& appHash, std::string& appSemVer, uint64_t& appVersion) {
  // NOTE: genesis height is 0 here
  //       all heights for the Comet driver user are based at 0==genesis
  height = state_.getHeight();

  // NOTE: This value should not change if the state doesn't change, because a new appHash generates
  //   extra activity in CometBFT. However, an active blockchain would change the apphash in every
  //   block height in any case.
  //
  //appHash = Hash().asBytes(); // 32-byte zeroed out apphash
  // IMPORTANT:
  //   One way to flag "we don't have appHashes" is leaving it at "" (like it is in the default
  //   genesis.json: app_hash: ""). The other is having a 32-byte "0000000000..." hash.
  //   Should not matter which one we pick (we can pick any value to be the app hash that
  //   never changes since we aren't using it) as long as it is the same, otherwise we'll get
  //   errors like "0000...0000" != "" when doing restarts and replays.
  //
  appHash.clear(); // using "" empty 0-byte apphash

  // TODO/REVIEW: Not sure if we should set the BDK version here, since behavior might not change
  // If this is for display and doesn't trigger some cometbft behavior, then this can be the BDK version
  appSemVer = "1.0.0";

  // TODO: This for sure just changes (is incremented) when we change the behavior in a new BDK release
  //       This should be taken from some constant, not hardcoded to 0 here.
  appVersion = 0;
}

void Blockchain::persistState(uint64_t& height) {
  // Set the retain-block-height outparam
  // TODO: block history pruning based on a BDK option
  height = 0;

  // Automatic snapshot cadence. There are exactly two explicit Commit classes and
  // only one of them counts, which keeps the behaviour compatible with the pinned
  // custom Comet:
  //
  //  * Replay/catch-up Commit: the committed block is already in CometBFT's block
  //    store, i.e. state height <= the block-store tip observed at startup through
  //    currentCometBFTHeight(). Such a Commit never snapshots and never advances the
  //    live counter. A generation written here would be at or below the block-store
  //    tip (currentCometBFTHeight() only accepts snapshotHeight < tip) and would
  //    therefore be unusable on recovery, while also risking a collision with a
  //    valid or incomplete generation retained at the same height.
  //  * Live Commit: the committed block is beyond the block-store tip. These advance
  //    the counter and publish an automatic snapshot every `stateDumpTrigger` live
  //    Commits.
  //
  // `stateDumpTrigger == 0` disables automatic snapshot generation entirely: the
  // counter is not touched, so enabling a trigger later starts a fresh cadence.
  const uint64_t trigger = options_.getStateDumpTrigger();
  if (trigger == 0) {
    return;
  }

  const uint64_t committedHeight = state_.getHeight();
  if (committedHeight <= blockStoreTipHeight_) {
    // Replay/catch-up of an already-stored block; never part of the live cadence.
    return;
  }

  // Keep automatic publication monotone for this process: never re-request a height
  // that this process already published, so a cadence can never disturb a valid or
  // incomplete generation retained at that height. saveSnapshot() itself preserves
  // an incomplete generation as nonnumeric evidence before any republication.
  if (committedHeight <= lastSnapshotHeight_) {
    return;
  }

  // If the dump trigger is satisfied and we don't have a snapshot save already active (future is invalid) then start one.
  if (++persistStateSkipCount_ >= trigger) {
    LOGXTRACE("Saving snapshot for height: " + std::to_string(state_.getHeight()));

    // This can take an arbitrary amount of time, and cause CometBFT to lose connections, etc.
    // That is OK, since this should be happening in a dedicated snapshotter node.
    const uint64_t publishedHeight = saveSnapshot();

    LOGXTRACE("Saved snapshot for height: " + std::to_string(publishedHeight));

    // Reset the dump trigger skip counter.
    persistStateSkipCount_ = 0;

    // Maybe we return in time, if the snapshot is small.
    // Probably we don't return in time, in which case CometBFT should somehow recover
    //   from timeouts, disconnections, etc. (by attempting to reconnect) etc. or crash.
    //   If it crashes (it shouldn't) then the Comet driver should transparently restart it.
    // Re: disconnections, a snapshotter should have a single unconditional or persistent
    //   peer connection to a sentry node, so it should be free to e.g. time out at Commit.
    // REIVEW: We may need to crash the cometbft process on purpose here, or after Commit.
    //   But let's not do this unless it's actually necessary (it shouldn't).
  }
}

namespace {
  /**
   * Accept only an exact canonical nonoverflowing decimal generation name.
   * Signs, whitespace, leading zeros, numeric prefixes/suffixes and values
   * outside uint64_t are rejected. Nothing is created or normalized here.
   */
  bool parseCanonicalSnapshotHeight(const std::string& name, uint64_t& out) {
    if (name.empty()) return false;
    for (const char c : name) {
      if (c < '0' || c > '9') return false;
    }
    if (name.size() > 1 && name.front() == '0') return false;
    try {
      std::size_t consumed = 0;
      const unsigned long long value = std::stoull(name, &consumed, 10);
      if (consumed != name.size()) return false;
      out = static_cast<uint64_t>(value);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }
}

void Blockchain::currentCometBFTHeight(const uint64_t height, const json& lastBlock) {
  LOGINFO("Blockchain::currentCometBFTHeight(): " + std::to_string(height));

  // Remember CometBFT's block-store tip. persistState() uses it to tell a replayed
  // (<= tip) Commit from a live (> tip) Commit for the automatic snapshot cadence.
  blockStoreTipHeight_ = height;

  // NOTE: We will use this one-time Comet driver callback, which runs *before* we run CometBFT
  // as a node (it takes the `height` param from cometbft inspect) to prepare the State at the
  // optimal height from a snapshot, so when CometBFT starts and connects to the app via ABCI,
  // the application is already at the best available height.
  //
  // Here, we must ensure that our state_.height_ CANNOT be greater than the given height param,
  //   which is the block height of the last block in cometbft's block store.
  // state_.height_ must either be exactly height, or if < height, cometbft will replay blocks.
  //
  // A fresh discovery pass starts with no selection; every successful branch
  // below binds an explicit recovery identity before block lookup/ABCI/RPC.
  //
  // An EMBEDDED selection bound by initChain() from /snapshots/0 is already a
  // verified recovery identity. Capture it so this pass cannot relabel the same
  // "0" directory as CANONICAL, replace it with the REPLAY_BASELINE fallback or
  // reinterpret it through the old-chain migration path.
  const SnapshotSelection embeddedSelection = snapshotSelection_;
  const bool hasEmbeddedSelection = (
    snapshotSelection_.selected
    && snapshotSelection_.source == SnapshotSelection::Source::EMBEDDED
  );

  snapshotSelection_ = SnapshotSelection{};
  try {
    std::filesystem::path snapshotsRoot = options_.getRootPath() + std::string("/snapshots/");
    if (std::filesystem::exists(snapshotsRoot) && std::filesystem::is_directory(snapshotsRoot)) {
      // List all available snapshot directories
      std::vector<uint64_t> availableHeights;
      for (const auto& entry : std::filesystem::directory_iterator(snapshotsRoot)) {
        if (entry.is_directory()) {
          const std::string dirname = entry.path().filename().string();
          uint64_t snapshotHeight = 0;
          // Only an exact canonical decimal directory name is a generation.
          // Numeric-prefix artifacts (e.g. "123junk", "007", "+9", " 12", "9x")
          // must never be reinterpreted as the path of another generation.
          if (!parseCanonicalSnapshotHeight(dirname, snapshotHeight)) continue;
          // A generation exposed by the upgraded writer is
          // selectable only with its publication certificate. A numeric
          // generation without an attempt marker predates the upgrade and stays
          // trusted. Unreadable publication evidence fails closed.
          try {
            if (!SnapshotPublication::isSelectable(snapshotsRoot, snapshotHeight)) {
              LOGERROR("Skipping uncertified snapshot generation " + dirname);
              continue;
            }
          } catch (const std::exception& ex) {
            LOGERROR("Skipping snapshot generation " + dirname + " with unreadable publication evidence: "
              + std::string(ex.what()));
            continue;
          }
          // app state cannot be ahead cometbft's block store, otherwise cometbft panics.
          // ALSO, it cannot be == to height (so <, not <= below), since CometBFT may attempt
          // to replay the block that produces "height" due to how it works internally, in which
          // case loading app state exactly at "height" would cause it to panic since it would
          // be in the "future" then (considering the -1 height rollback CometBFT may do).
          if (snapshotHeight < height) {
            availableHeights.push_back(snapshotHeight);
          }
        }
      }
      // Try to load a snapshot from the list, most recent first
      if (!availableHeights.empty()) {
        // Sort the heights in descending order to prioritize the most recent snapshots
        // that are eligible (by being "snapshotHeight < height"; see above)
        std::sort(availableHeights.begin(), availableHeights.end(), std::greater<uint64_t>());
        for (const auto& snapshotHeight : availableHeights) {
          std::filesystem::path snapshotDir = snapshotsRoot / std::to_string(snapshotHeight);
          try {
            LOGINFO("Loading snapshot for height " + std::to_string(snapshotHeight));
            state_.loadSnapshot(snapshotDir);
            if (hasEmbeddedSelection && snapshotHeight == 0) {
              // /snapshots/0 is the embedded genesis snapshot already bound by
              // initChain(). Reloading the same directory must not relabel its
              // verified EMBEDDED identity as a canonical generation.
              snapshotSelection_ = embeddedSelection;
            } else {
              // Bind the canonical-height directory selection explicitly. This is
              // the identity reported to callers before block lookup/ABCI/RPC.
              snapshotSelection_.source = SnapshotSelection::Source::CANONICAL;
              snapshotSelection_.height = state_.getHeight();
              snapshotSelection_.selected = true;
            }
            LOGINFO("Successfully loaded snapshot for height " + std::to_string(snapshotHeight));
            break;
          } catch (const std::exception& ex) {
            LOGERROR(
              "Failed to load snapshot for height " + std::to_string(snapshotHeight) +
              ": " + std::string(ex.what())
            );
          }
        }
      } else {
        LOGINFO("No snapshots available in the snapshots directory with height <= " + std::to_string(height) + ".");
      }
    } else {
      LOGINFO("Snapshots root directory does not exist. No snapshots to load.");
    }
  } catch (const std::exception& ex) {
    LOGERROR("Error searching & loading an initial snapshot: " + std::string(ex.what()));
  }

  // Discovery that selected nothing must not discard the verified EMBEDDED
  // selection bound by initChain(): the /snapshots/0 genesis snapshot is still
  // loaded in the State, so the REPLAY_BASELINE fallback below must not replace
  // it and the old-chain migration path must not reinterpret it.
  if (!snapshotSelection_.selected && hasEmbeddedSelection) {
    snapshotSelection_ = embeddedSelection;
  }

  // Bind the explicit recovery identity before any block lookup, ABCI Info or
  // RPC publication. A directory/genesis candidate already recorded its
  // selection above. If every candidate failed, only the deterministic genesis
  // height is a verified replay baseline; any nonzero unselected height is not
  // verifiable and must fail here instead of being published.
  if (!snapshotSelection_.selected) {
    if (state_.getHeight() != 0) {
      throw DynamicException(
        "No snapshot candidate was selected and the State is not at a verified genesis baseline"
      );
    }
    snapshotSelection_.source = SnapshotSelection::Source::REPLAY_BASELINE;
    snapshotSelection_.height = 0;
    snapshotSelection_.selected = true;
  }

  // Initialize Blockchain::latest_ with the full block data of to the last processed block
  // (the block whose height matches the current machine state height, not necessarily the latest block
  // available in the CometBFT block store, which may be ahead of that).
  if (state_.getHeight() > 0) {
    std::string stateHeightStr = std::to_string(state_.getHeight());
    if (state_.getHeight() == height) {
      // If at this point the State height exactly matches the last CometBFT height for some lucky
      // reason, then we can just use lastBlock, which should not be empty since height > 0.
      LOGTRACE("Last CometBFT block matches state height: " + stateHeightStr);
      cacheBlock(lastBlock);
      latest_ = getBlock(height);
    } else {
      // State is not a genesis and "height" was useless, so we need to fetch a different block.
      LOGTRACE("Retrieving CometBFT block for state height: " + stateHeightStr);
      json blockRes;
      latest_ = getBlock(state_.getHeight(), &blockRes);
      if (latest_.load() == nullptr) {
        throw DynamicException("ERROR: cometbft RPC block call failed: " + blockRes.dump());
      }
    }
  } else if (!hasEmbeddedSelection) {
    // An EMBEDDED genesis selection is already a verified recovery identity;
    // the old-chain migration path must not relabel it as DIRECTORY.
    LOGTRACE("State height is 0 (genesis), no latest block to load. Looking for old snapshots if possible.");
    LOGTRACE("Real State Height: " + std::to_string(state_.getHeight()));
    const std::filesystem::path oldChainSnapshot = options_.getRootPath() + std::string("/old_chain_snapshot");
    // symlink_status() also sees a link whose target is missing.
    if (std::filesystem::exists(std::filesystem::symlink_status(oldChainSnapshot))) {
      try {
        LOGINFO("Loading old chain snapshot from: " + oldChainSnapshot.string());
        const size_t accounts = state_.loadOldSnapshot(oldChainSnapshot);
        if (accounts == 0) throw DynamicException("it has no accounts");
        // The old-chain migration source is a directory, not a canonical
        // CometBFT generation directory. Record it explicitly.
        snapshotSelection_.source = SnapshotSelection::Source::DIRECTORY;
        snapshotSelection_.height = state_.getHeight();
        snapshotSelection_.selected = true;
        LOGINFO("Successfully loaded old chain snapshot with " + std::to_string(accounts) + " accounts.");
      } catch (const std::exception& ex) {
        // Do not start. Without the old balances this
        // node would build a different chain than the other nodes.
        const std::string error = "Refusing to start: cannot load the old chain snapshot in " +
          oldChainSnapshot.string() + ": " + ex.what() +
          ". Copy the complete folder again, or remove it to start without the old balances.";
        LOGERROR(std::string(error));
        throw DynamicException(error);
      }
    }
  }
}

void Blockchain::sendTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash, const Bytes& tx) {
  if (success) return;
  // CometBFT refused the transaction before asking the application (for example
  // because its mempool is full), so no CheckTx will ever take it out of the model.
  // A transaction that is already in its mempool is refused as well, but stays valid.
  try {
    const auto error = response.find("error");
    // CometBFT looks for a full mempool before it looks in its cache, so that answer
    // does not say whether it has the transaction. The next recheck corrects the model.
    const std::string reason = error != response.end() ? error->dump() : std::string();
    if (reason.find("tx already exists in cache") != std::string::npos) return;
    state_.forgetUnrelayedTransaction(TxBlock(tx, options_.getChainID(), false)); // verifySig=false
  } catch (const std::exception& ex) {
    LOGDEBUG("ERROR: Blockchain::sendTransactionResult(): " + std::string(ex.what()));
  }
}

void Blockchain::checkTransactionResult(const uint64_t tId, const bool success, const json& response, const std::string& txHash) {
}

void Blockchain::rpcAsyncCallResult(const uint64_t tId, const bool success, const json& response, const std::string& method, const json& params) {
}

void Blockchain::cometStateTransition(const CometState newState, const CometState oldState) {
  if (newState != CometState::TERMINATED) return;
  std::scoped_lock lock(consensusFailureMutex_);
  if (consensusFailureHandler_) consensusFailureHandler_();
}

void Blockchain::setConsensusFailureHandler(std::function<void()> handler) {
  std::scoped_lock lock(consensusFailureMutex_);
  consensusFailureHandler_ = std::move(handler);
  if (consensusFailureHandler_ && comet_.getState() == CometState::TERMINATED) consensusFailureHandler_();
}

// ------------------------------------------------------------------
// NodeRPCInterface
// ------------------------------------------------------------------

static inline void forbidParams(const json& request) {
  if (request.contains("params") && !request["params"].empty())
    throw DynamicException("\"params\" are not required for method");
}

std::tuple<Address, std::optional<Address>, Gas, uint256_t, Bytes> Blockchain::parseMessage(
  const json& request, std::optional<uint64_t>* requestedBlock) {
  std::tuple<Address, std::optional<Address>, Gas, uint256_t, Bytes> result;

  auto& [from, to, gas, value, data] = result;

  if (!request.contains("params") || !request["params"].is_array() ||
      request["params"].empty() || request["params"].size() > 2) {
    throw Error(-32602, "Expected a transaction object and optional latest/current block selector");
  }

  const auto [txJson, optionalBlockNumber] = parseAllParams<json, std::optional<BlockTagOrNumber>>(request);
  if (!txJson.is_object()) throw Error(-32602, "Expected a transaction object");
  const auto number = optionalBlockNumber ? optionalBlockNumber->simulationNumber() : std::nullopt;
  if (requestedBlock) *requestedBlock = number;

  from = parseIfExists<Address>(txJson, "from").value_or(Address{});

  // Presence is distinct from the explicit all-zero address.
  to = parseIfExists<Address>(txJson, "to");

  // A simulation runs under the State lock, so nobody may ask for more gas than a
  // block has: an endless loop would keep blocks out. Like other nodes, lower the
  // value without an error. A value outside the gas domain is still refused later.
  uint64_t requestedGas = parseIfExists<uint64_t>(txJson, "gas").value_or(10'000'000);
  if (requestedGas <= TxGas::maxRepresentableGasLimit) {
    requestedGas = std::min<uint64_t>(requestedGas, COMETBFT_BLOCK_PARAM_MAX_GAS);
  }
  gas = Gas(requestedGas);

  value = parseIfExists<uint256_t>(txJson, "value").value_or(0);

  // "input" is the current name of the field and "data" the old one. Clients may
  // send either, or both with the same content.
  const auto input = parseIfExists<Bytes>(txJson, "input");
  const auto oldInput = parseIfExists<Bytes>(txJson, "data");
  if (input && oldInput && *input != *oldInput) {
    throw Error(-32602, "The fields input and data are both present and differ");
  }
  data = input ? *input : oldInput.value_or(Bytes{});

  return result;
}

template<typename T, std::ranges::input_range R>
requires std::convertible_to<std::ranges::range_value_t<R>, T>
static std::vector<T> makeVector(R&& range) {
  std::vector<T> res(std::ranges::size(range));
  std::ranges::copy(std::forward<R>(range), res.begin());
  return res;
}

json Blockchain::getEIP1559TransactionJson(const TxBlock& transaction, const Hash* const blockHash, const uint64_t* const blockNumber, const uint64_t* const txIndex) {
  json ret;
  // Signed 1559 Transaction
  if (blockHash) {
    ret["blockHash"] = blockHash->hex(true);
  } else {
    ret["blockHash"] = json::value_t::null;
  }
  if (blockNumber) {
    ret["blockNumber"] = Hex::fromBytes(Utils::uintToBytes(*blockNumber), true).forRPC();
  } else {
    ret["blockNumber"] = json::value_t::null;
  }
  ret["from"] = transaction.getFrom().hex(true);
  ret["hash"] = transaction.hash().hex(true);
  if (txIndex) {
    ret["transactionIndex"] = Hex::fromBytes(Utils::uintToBytes(*txIndex), true).forRPC();
  } else {
    ret["transactionIndex"] = json::value_t::null;
  }
  ret["type"] = "0x2"; // Only EIP-1559 transaction types are supported.
  ret["nonce"] = Hex::fromBytes(Utils::uintToBytes(transaction.getNonce()), true).forRPC();
  // If the transaction created a EVM contract, the "to" field is null.
  if (transaction.hasTo()) {
    ret["to"] = transaction.getTo().hex(true);
  } else {
    ret["to"] = json::value_t::null; // If the transaction is a contract creation, the "to" field is null.
  }
  ret["gas"] = Hex::fromBytes(Utils::uintToBytes(transaction.getGasLimit()), true).forRPC();
  ret["value"] = Hex::fromBytes(Utils::uintToBytes(transaction.getValue()), true).forRPC();
  ret["input"] = Hex::fromBytes(transaction.getData(), true);
  ret["maxPriorityFeePerGas"] = Hex::fromBytes(Utils::uintToBytes(transaction.getMaxPriorityFeePerGas()), true).forRPC();
  ret["maxFeePerGas"] = Hex::fromBytes(Utils::uintToBytes(transaction.getMaxFeePerGas()), true).forRPC();
  ret["gasPrice"] = fixedPriceForRPC();
  // Emit the canonical access list that was parsed from the signed payload.
  // Entries are reported in payload order; storage keys are 32-byte values.
  json accessListJson = json::array();
  for (const auto& entry : transaction.getAccessList()) {
    json entryJson = json::object();
    entryJson["address"] = entry.address.hex(true);
    json keysJson = json::array();
    for (const auto& key : entry.storageKeys) {
      // Storage keys are 32-byte DATA, not quantities: emit the full canonical
      // width instead of the leading-zero trimming performed by forRPC().
      keysJson.push_back(Hex::fromBytes(key, true).get());
    }
    entryJson["storageKeys"] = keysJson;
    accessListJson.push_back(entryJson);
  }
  ret["accessList"] = accessListJson;
  ret["chainId"] = Hex::fromBytes(Utils::uintToBytes(transaction.getChainId()), true).forRPC();
  ret["yParity"] = Hex::fromBytes(Utils::uintToBytes(transaction.getV()), true).forRPC();
  ret["v"] = Hex::fromBytes(Utils::uintToBytes(transaction.getV()), true).forRPC(); // Technically deprecated but still used.
  ret["r"] = Hex::fromBytes(Utils::uintToBytes(transaction.getR()), true).forRPC();
  ret["s"] = Hex::fromBytes(Utils::uintToBytes(transaction.getS()), true).forRPC();
  return ret;
}


json Blockchain::getBlockJson(const FinalizedBlock* block, bool includeTransactions) {
  json ret;
  if (block == nullptr) { ret = json::value_t::null; return ret; }
  // https://ethereum.github.io/execution-apis/docs/reference/eth_getblockbyhash
  ret["hash"] = block->getHash().hex(true);
  ret["parentHash"] = block->getPrevBlockHash().hex(true);
  ret["sha3Uncles"] = Hash().hex(true); // Uncles do not exist.
  ret["miner"] = this->state_.validatorCometAddressToEthAddress(block->getProposerAddr()).hex(true);
  ret["stateRoot"] = Hash().hex(true); // No State root.
  ret["transactionsRoot"] = block->getTxMerkleRoot().hex(true);
  ret["receiptsRoot"] = Hash().hex(true); // No receiptsRoot.
  ret["difficulty"] = "0x1";
  ret["number"] = Hex::fromBytes(Utils::uintToBytes(block->getNHeight()),true).forRPC();
  ret["gasLimit"] = Hex::fromBytes(Utils::uintToBytes(static_cast<uint64_t>(COMETBFT_BLOCK_PARAM_MAX_GAS)),true).forRPC();
  // The block gas-used value is the checked sum of the gas charged for every transaction
  // actually included in this block (the declared gas limit after activation, the gross
  // execution gas before it). The per-transaction value is the same gasUsed reported
  // through ABCI tx results and stored in TxAdditionalData; it is never a
  // hardcoded sentinel and, for an admitted block, can never exceed the same budget
  // used by proposal admission and the EVMC execution context. Missing or impossible
  // accounting must fail the request: skipping or clamping would publish a false sum.
  const auto blockGasUsed = checkedBlockGasUsed(storage_, *block);
  ret["gasUsed"] = Hex::fromBytes(Utils::uintToBytes(blockGasUsed), true).forRPC();
  LogsBloom bloom{};
  if (storage_.getIndexingMode() != IndexingMode::DISABLED) {
    storage_.events().visitBlockEvents(block->getHash(), std::nullopt, [&](const Event& event) {
      checkEventIdentity(*block, event);
      addEventToBloom(bloom, event);
    });
  }
  ret["logsBloom"] = Hex::fromBytes(bloom, true).get();
  ret["timestamp"] = Hex::fromBytes(Utils::uintToBytes((block->getTimestamp()/1000000)),true).forRPC(); // Block tim
  ret["extraData"] = "0x0000000000000000000000000000000000000000000000000000000000000000";
  ret["mixHash"] = Hash().hex(true); // No mixHash.
  ret["nonce"] = "0x0000000000000000";
  ret["totalDifficulty"] = "0x1";
  ret["baseFeePerGas"] = fixedPriceForRPC();
  ret["withdrawRoot"] = Hash().hex(true); // No withdrawRoot.
  ret["blobGasUsed"] = "0x0"; // No blobGasUsed.
  ret["excessBlobGas"] = "0x0"; // No excessBlobGas. there is no blobs in BDK (for the moment)
  // TODO: Properly return block size
  ret["size"] = Hex::fromBytes(Utils::uintToBytes(uint8_t(0)),true).forRPC();
  ret["transactions"] = json::array();
  uint64_t txIndex = 0;
  for (const auto& tx : block->getTxs()) {
    if (!includeTransactions) { // Only include the transaction hashes.
      ret["transactions"].push_back(tx->hash().hex(true));
    } else { // Include the transactions as a whole.
      ret["transactions"].emplace_back(std::move(getEIP1559TransactionJson(*tx, &block->getHash(), &block->getNHeight(), &txIndex)));
      ++txIndex;
    }
  }
  ret["withdrawls"] = json::array();
  ret["uncles"] = json::array();
  return ret;
}

static inline void requiresIndexing(const Storage& storage, std::string_view method) {
  if (storage.getIndexingMode() == IndexingMode::DISABLED) {
    throw Error::methodNotAvailable(method);
  }
}

static inline void requiresDebugIndexing(const Storage& storage, std::string_view method) {
  if (storage.getIndexingMode() != IndexingMode::RPC_TRACE) {
    throw Error::methodNotAvailable(method);
  }
}

// --------------------------------------------------------------------------

json Blockchain::web3_clientVersion(const json& request) {
  forbidParams(request);
  return options_.getWeb3ClientVersion();
}

json Blockchain::web3_sha3(const json& request) {
  const auto [data] = parseAllParams<Bytes>(request);
  return Utils::sha3(data).hex(true);
}

json Blockchain::net_version(const json& request) {
  forbidParams(request);
  return std::to_string(options_.getChainID());
}

json Blockchain::net_listening(const json& request) {
  forbidParams(request);
  return true;
}

json Blockchain::eth_protocolVersion(const json& request) {
  forbidParams(request);
  json ret;
  return options_.getSDKVersion();
}

json Blockchain::net_peerCount(const json& request) {
  forbidParams(request);
  json ret;
  uint64_t peerCount = 0;
  if (comet_.rpcSyncCall("net_info", json::object(), ret)) {
    if (ret.is_object() && ret.contains("result") && ret["result"].is_object()) {
      const auto& result = ret["result"];
      if (result.contains("n_peers") && result["n_peers"].is_string()) {
        try {
          peerCount = static_cast<uint64_t>(std::stoull(result["n_peers"].get<std::string>()));
        } catch (const std::exception& ex) {
          LOGDEBUG("ERROR: net_peerCount(): " + std::string(ex.what()));
        }
      }
    }
  }
  return Hex::fromBytes(Utils::uintToBytes(peerCount), true).forRPC();
}

json Blockchain::eth_getBlockByHash(const json& request) {
  const auto [blockHash, optionalIncludeTxs] = parseAllParams<Hash, std::optional<bool>>(request);
  const bool includeTxs = optionalIncludeTxs.value_or(false);
  const auto block = getBlock(blockHash);
  // Comet can store a block before the application publishes it.
  std::shared_lock publicationLock(simulationPublicationMutex_);
  if (!block || block->getNHeight() > state_.getHeight()) return json::value_t::null;
  return getBlockJson(block.get(), includeTxs);
}

json Blockchain::eth_getBlockByNumber(const json& request) {
  const auto [blockNumberOrTag, optionalIncludeTxs] = parseAllParams<BlockTagOrNumber, std::optional<bool>>(request);
  const uint64_t blockNumber = blockNumberOrTag.number(getLatestHeight());
  const bool includeTxs = optionalIncludeTxs.value_or(false);
  const auto block = getBlock(blockNumber);
  std::shared_lock publicationLock(simulationPublicationMutex_);
  if (!block || block->getNHeight() > state_.getHeight()) return json::value_t::null;
  return getBlockJson(block.get(), includeTxs);
}

json Blockchain::eth_getBlockTransactionCountByHash(const json& request) {
  const auto [blockHash] = parseAllParams<Hash>(request);
  const auto block = getBlock(blockHash);
  if (block && block->getNHeight() <= state_.getHeight())
    return Hex::fromBytes(Utils::uintToBytes(block->getTxs().size()), true).forRPC();
  else
    return json::value_t::null;
}

json Blockchain::eth_getBlockTransactionCountByNumber(const json& request) {
  const auto [blockTagOrNumber] = parseAllParams<BlockTagOrNumber>(request);
  const uint64_t blockNumber = blockTagOrNumber.number(getLatestHeight());
  const auto block = getBlock(blockNumber);
  if (block && block->getNHeight() <= state_.getHeight())
    return Hex::fromBytes(Utils::uintToBytes(block->getTxs().size()), true).forRPC();
  else
    return json::value_t::null;
}

json Blockchain::eth_chainId(const json& request) {
  forbidParams(request);
  return Hex::fromBytes(Utils::uintToBytes(options_.getChainID()), true).forRPC();
}

json Blockchain::eth_syncing(const json& request) {
  forbidParams(request);
  json ret;
  bool syncing = false;
  if (comet_.rpcSyncCall("status", json::object(), ret) &&
      ret.is_object() && ret.contains("result") && ret["result"].is_object())
  {
    const auto& result = ret["result"];
    if (result.contains("sync_info") && result["sync_info"].is_object()) {
      const auto& syncInfo = result["sync_info"];
      if (syncInfo.contains("catching_up") && syncInfo["catching_up"].is_boolean()) {
        syncing = syncInfo["catching_up"].get<bool>();
      }
    }
  }
  return syncing;
}

json Blockchain::eth_coinbase(const json& request) {
  forbidParams(request);
  Address coinbaseAddress;
  Bytes validatorPubKeyBytes = comet_.getValidatorPubKey();
  // PubKey may be empty in the Comet driver if configuration step hasn't completed yet.
  if (!validatorPubKeyBytes.empty()) {
    PubKey pubKey(validatorPubKeyBytes); // Compressed key (33 bytes)
    coinbaseAddress = Secp256k1::toAddress(pubKey); // Generate Eth address from validator pub key
  }
  return coinbaseAddress.hex(true);
}

json Blockchain::eth_blockNumber(const json& request) {
  forbidParams(request);
  uint64_t blockNumber = getLatestHeight();
  return Hex::fromBytes(Utils::uintToBytes(blockNumber), true).forRPC();
}

// Parse a value of an access list. Every mistake in the list gives -32602.
template <typename T>
static T parseAccessListValue(const json& value) {
  try {
    return parse<T>(value);
  } catch (const Error& error) {
    throw Error(-32602, "Invalid access list: " + std::string(error.message()));
  }
}

// EIP-2930 access list of an RPC transaction object. Absent or null means empty.
static std::vector<AccessListEntry> parseAccessList(const json& request) {
  std::vector<AccessListEntry> result;
  const json& txJson = request["params"][0];
  const auto field = txJson.find("accessList");
  if (field == txJson.end() || field->is_null()) return result;
  if (!field->is_array()) throw Error(-32602, "Expected an access list array");
  result.reserve(field->size());
  for (const json& item : *field) {
    if (!item.is_object() || !item.contains("address")) {
      throw Error(-32602, "Expected an access list entry with an address");
    }
    AccessListEntry entry{parseAccessListValue<Address>(item["address"]), {}};
    if (const auto keys = item.find("storageKeys"); keys != item.end() && !keys->is_null()) {
      if (!keys->is_array()) throw Error(-32602, "Expected an array of access list storage keys");
      entry.storageKeys.reserve(keys->size());
      for (const json& key : *keys) entry.storageKeys.push_back(parseAccessListValue<Hash>(key).asBytes());
    }
    result.push_back(std::move(entry));
  }
  return result;
}

json Blockchain::eth_call(const json& request) {
  std::optional<uint64_t> requestedBlock;
  auto [from, to, gas, value, data] = parseMessage(request, &requestedBlock);
  const auto accessList = parseAccessList(request);
  std::shared_lock publicationLock(simulationPublicationMutex_);
  if (!to) {
    EncodedCreateMessage msg(from, gas, value, data);
    return Hex::fromBytes(state().ethCall(msg, requestedBlock, accessList), true);
  }
  EncodedCallMessage msg(from, *to, gas, value, data);
  return Hex::fromBytes(state().ethCall(msg, requestedBlock, accessList), true);
}

json Blockchain::eth_estimateGas(const json& request) {
  std::optional<uint64_t> requestedBlock;
  auto [from, to, gas, value, data] = parseMessage(request, &requestedBlock);
  const auto accessList = parseAccessList(request);
  std::shared_lock publicationLock(simulationPublicationMutex_);

  uint64_t gasUsed;

  if (!to) {
    EncodedCreateMessage msg(from, gas, value, data);
    gasUsed = state().estimateGas(msg, requestedBlock, accessList);
  } else {
    EncodedCallMessage msg(from, *to, gas, value, data);
    gasUsed = state().estimateGas(msg, requestedBlock, accessList);
  }

  return Hex::fromBytes(Utils::uintToBytes(static_cast<uint64_t>(gasUsed)), true).forRPC();
}

json Blockchain::eth_gasPrice(const json& request) {
  forbidParams(request);
  return fixedPriceForRPC();
}

json Blockchain::eth_feeHistory(const json& request) {
  // Bound block fetches, gas metadata reads, and response dimensions before
  // looking up any historical block.
  constexpr uint64_t maxBlocks = 16;
  constexpr size_t maxPercentiles = 100;
  requiresIndexing(storage_, "eth_feeHistory");
  const auto params = request.find("params");
  if (params == request.end() || !params->is_array() || params->size() < 2 || params->size() > 3) {
    throw Error(-32602, "Fee history expects block count, newest block, and optional reward percentiles");
  }
  const auto count = feeHistoryQuantity(params->at(0));
  if (count == 0 || count > maxBlocks) {
    throw Error(-32602, "Fee history block count must be between 1 and 16");
  }
  const auto& newestParam = params->at(1);
  const auto newestHeight = newestParam == "latest"
    ? std::optional<uint64_t>{}
    : std::optional<uint64_t>{feeHistoryQuantity(newestParam)};

  size_t rewards = 0;
  if (params->size() == 3) {
    const auto& percentiles = params->at(2);
    if (!percentiles.is_array() || percentiles.size() > maxPercentiles) {
      throw Error(-32602, "Fee history accepts an array of up to 100 reward percentiles");
    }
    double previous = 0.0;
    for (const auto& entry : percentiles) {
      if (!entry.is_number()) throw Error(-32602, "Fee history reward percentiles must be numbers");
      const auto value = entry.get<double>();
      if (!std::isfinite(value) || value < previous || value > 100.0) {
        throw Error(-32602, "Fee history reward percentiles must be ordered from 0 to 100");
      }
      previous = value;
    }
    rewards = percentiles.size();
  }

  const auto appliedHeight = state_.getHeight();
  const auto newest = newestHeight.value_or(appliedHeight);
  if (newest > appliedHeight || newest < count) {
    throw Error(-32000, "Fee history range is outside applied blocks");
  }
  const auto oldest = newest - count + 1;
  std::vector<double> ratios;
  ratios.reserve(count);
  for (uint64_t offset = 0; offset < count; ++offset) {
    const auto height = oldest + offset;
    auto block = fbCache_.getByHeight(height);
    if (!block) {
      // Read one cold block at a time without replacing the live block cache.
      // Comet calls must finish before taking the application publication lock.
      json reply;
      if (!getBlockRPC(height, reply) || !reply.contains("result") || !reply["result"].is_object()) {
        throw Error(-32000, "Fee history block is unavailable at height " + std::to_string(height));
      }
      block = std::make_shared<const FinalizedBlock>(FinalizedBlock::fromRPC(reply, options_.getChainID()));
    }
    std::shared_lock publicationLock(simulationPublicationMutex_);
    if (block->getNHeight() != height || height > state_.getHeight()) {
      throw Error(-32000, "Fee history block is unavailable at height " + std::to_string(height));
    }
    try {
      const auto gasUsed = checkedBlockGasUsed(storage_, *block);
      ratios.push_back(static_cast<double>(gasUsed) / COMETBFT_BLOCK_PARAM_MAX_GAS);
    } catch (const DynamicException&) {
      throw Error(-32000, "Fee history gas accounting is unavailable at height " + std::to_string(height));
    }
  }

  json result{
    {"oldestBlock", Hex::fromBytes(Utils::uintToBytes(oldest), true).forRPC()},
    {"baseFeePerGas", std::vector<std::string>(count + 1, fixedPriceForRPC())},
    {"gasUsedRatio", std::move(ratios)},
  };
  if (rewards != 0) {
    result["reward"] = std::vector<json>(count, json(std::vector<std::string>(rewards, "0x0")));
  }
  return result;
}

json Blockchain::eth_getLogs(const json& request) {
  EventsDB::Filters filters;

  const auto [params] = parseAllParams<json>(request);

  filters.blockHash = parseIfExists<Hash>(params, "blockHash");

  auto latestHeight = getLatestHeight();

  filters.fromBlock = parseIfExists<BlockTagOrNumber>(params, "fromBlock")
    .transform([&latestHeight](const BlockTagOrNumber& b) { return b.number(latestHeight); });

  filters.toBlock = parseIfExists<BlockTagOrNumber>(params, "toBlock")
    .transform([&latestHeight](const BlockTagOrNumber& b) { return b.number(latestHeight); });

  filters.address = parseIfExists<Address>(params, "address");

  const auto topics = parseArrayIfExists<json>(params, "topics");

  if (topics.has_value()) {
    for (const json& topic : topics.value()) {
      if (topic.is_null()) {
        filters.topics.emplace_back(std::vector<Hash>{});
      } else if (topic.is_array()) {
        filters.topics.emplace_back(makeVector<Hash>(parseArray<Hash>(topic)));
      } else {
        filters.topics.emplace_back(std::vector<Hash>{parse<Hash>(topic)});
      }
    }
  }

  const uint64_t fromBlock = filters.fromBlock.value_or(0);
  const uint64_t toBlock = filters.toBlock.value_or(latestHeight);

  // Inclusive span guard. The number of blocks in
  // [fromBlock, toBlock] is (toBlock - fromBlock) + 1. Forming that expression first
  // underflows for inverted endpoints, and the "+ 1" wraps to zero for the
  // 0..UINT64_MAX range, which previously let an unbounded range reach EventsDB.
  // Reject inverted endpoints explicitly, then compare the span without ever
  // forming it: for fromBlock <= toBlock,
  //   (toBlock - fromBlock) + 1 > cap  <=>  toBlock - fromBlock >= cap
  // holds for every uint64_t endpoint and cap, including zero and UINT64_MAX.
  // blockHash queries keep their existing special handling.
  if (!filters.blockHash.has_value()) {
    const uint64_t blockCap = options_.getEventBlockCap();
    if (fromBlock > toBlock) {
      throw Error(-32000, "invalid block range, requested from: " + std::to_string(fromBlock) +
        " to: " + std::to_string(toBlock));
    }
    if (toBlock - fromBlock >= blockCap) {
      throw Error(-32000, "too many blocks, requested from: " + std::to_string(fromBlock) +
        " to: " + std::to_string(toBlock) + " max: " + std::to_string(blockCap));
    }
  }

  json result = json::array();

  this->eventsQueryCount_.fetch_add(1, std::memory_order_relaxed);
  // The event rows of a block are committed while its publication lock is held,
  // and the commit fails when a query still reads the database.
  std::shared_lock publicationLock(simulationPublicationMutex_);
  for (const auto& event : storage_.events().getEvents(filters, options_.getEventLogCap())) {
    result.push_back(event.serializeForRPC());
  }

  return result;
}

json Blockchain::eth_getBalance(const json& request) {
  const auto [address, block] = parseAllParams<Address, BlockTagOrNumber>(request);

  // Same reasoning as on parseEvmcMessage (Metamask not keeping up)
  // if (!block.isLatest(getLatestHeight()))
  //   throw DynamicException("Only the latest block is supported");

  return Hex::fromBytes(Utils::uintToBytes(state_.getNativeBalance(address)), true).forRPC();
}

json Blockchain::eth_getTransactionCount(const json& request) {
  const auto [address, block] = parseAllParams<Address, BlockTagOrNumber>(request);

  // Same reasoning as on parseEvmcMessage (Metamask not keeping up)
  // if (!block.isLatest(getLatestHeight()))
  //   throw DynamicException("Only the latest block is supported");

  return Hex::fromBytes(Utils::uintToBytes(state_.getNativeNonce(address)), true).forRPC();
}

json Blockchain::eth_getCode(const json& request) {
  const auto [address, block] = parseAllParams<Address, BlockTagOrNumber>(request);

  // Same reasoning as on parseEvmcMessage (Metamask not keeping up)
  // if (!block.isLatest(getLatestHeight()))
  //   throw DynamicException("Only the latest block is supported");

  return Hex::fromBytes(state_.getContractCode(address), true);
}

json Blockchain::eth_sendRawTransaction(const json& request) {
  const auto [txBytes] = parseAllParams<Bytes>(request);
  const TxBlock txBlock(txBytes, options_.getChainID());

  // The transaction is verified before it is sent to CometBFT.
  // CometBFT will call us back via ABCI to verify it again (CheckTx),
  //   and we can either have the txHash cached and save some time, or
  //   just check it again (depends on what we will do in our CheckTx).
  if (state_.validateTransaction(txBlock, false)) {
    uint64_t ticketId = comet_.sendTransaction(txBytes);
    if (ticketId == 0) {
      state_.forgetUnrelayedTransaction(txBlock);
      throw Error(-32000, "Error relaying transaction via CometBFT");
    }
  } else {
    throw Error(-32000, "Invalid transaction");
  }

  // Return value is the transaction sha3()
  return txBlock.hash().hex(true);
}

json Blockchain::eth_getTransactionByHash(const json& request) {
  requiresIndexing(storage_, "eth_getTransactionByHash");

  const auto [txHash] = parseAllParams<Hash>(request);
  json ret;

  // First, check if tx is in the mempool (so it exists but is necessarily unconfirmed)
  std::shared_ptr<TxBlock> txOnMempool = getUnconfirmedTx(txHash);
  if (txOnMempool) {
    return getEIP1559TransactionJson(*txOnMempool, nullptr, nullptr, nullptr);
  }

  // Second, check if tx is in a block
  // (Comet can store a block before the application publishes it.)
  GetTxResultType txResult = getTx(txHash);
  if (txResult.txBlockPtr != nullptr && txResult.blockHeight <= state_.getHeight()) {
    Hash blockHash = getBlockHash(txResult.blockHeight);
    return getEIP1559TransactionJson(
      *txResult.txBlockPtr,
      &blockHash,
      &txResult.blockHeight,
      &txResult.blockIndex
    );
  }

  // Tx is not known
  return json::value_t::null;
}

json Blockchain::eth_getTransactionByBlockHashAndIndex(const json& request) {
  const auto [blockHash, blockIndex] = parseAllParams<Hash, uint64_t>(request);

  GetTxResultType txResult = getTxByBlockHashAndIndex(blockHash, blockIndex);

  if (txResult.txBlockPtr != nullptr && txResult.blockHeight <= state_.getHeight()) {
    TxBlock& tx = *txResult.txBlockPtr;
    return getEIP1559TransactionJson(
      tx,
      &blockHash,
      &txResult.blockHeight,
      &txResult.blockIndex
    );
  }

  return json::value_t::null;
}

json Blockchain::eth_getTransactionByBlockNumberAndIndex(const json& request) {
  const auto [blockNumber, blockIndex] = parseAllParams<uint64_t, uint64_t>(request);

  GetTxResultType txResult = getTxByBlockNumberAndIndex(blockNumber, blockIndex);

  if (txResult.txBlockPtr != nullptr && txResult.blockHeight <= state_.getHeight()) {
    TxBlock& tx = *txResult.txBlockPtr;
    Hash blockHash = getBlockHash(blockNumber);
    return getEIP1559TransactionJson(
      tx,
      &blockHash,
      &txResult.blockHeight,
      &txResult.blockIndex
    );
  }
  return json::value_t::null;
}

json Blockchain::eth_getTransactionReceipt(const json& request) {
  requiresIndexing(storage_, "eth_getTransactionReceipt");

  // NOTE: this is a workaround for MetaMask on Firefox, for some reason it
  // sends the "params" field enclosed in an extra array, which fails parsing,
  // thus never returning the receipt and in turn never updating the tx status
  // (which probably does go through in the background)
  json req = request;
  if (req["params"][0].is_array()) {
    req["params"][0] = req["params"][0][0].get<std::string>();
  }

  const auto [txHash] = parseAllParams<Hash>(req);
  const auto txInfo = getTx(txHash);
  if (!txInfo.txBlockPtr || txInfo.blockHeight == 0) return json::value_t::null;

  // Resolve the immutable block before taking the publication lock. This
  // lookup can call Comet, which also needs to deliver blocks to the writer.
  const auto block = getBlock(txInfo.blockHeight);
  if (!block || txInfo.blockIndex >= block->getTxs().size()) return json::value_t::null;
  const auto& tx = block->getTxs()[txInfo.blockIndex];
  if (tx->hash() != txHash) return json::value_t::null;

  std::shared_lock publicationLock(simulationPublicationMutex_);
  if (block->getNHeight() > state_.getHeight()) return json::value_t::null;

  const Hash& blockHash = block->getHash();
  const uint64_t txIndex = txInfo.blockIndex;
  uint64_t cumulativeGas = 0;
  for (size_t i = 0; i < txIndex; ++i) {
    accountTransactionGas(storage_, *block->getTxs()[i], block->getNHeight(), cumulativeGas);
  }
  const auto txAddData = accountTransactionGas(storage_, *tx, block->getNHeight(), cumulativeGas);

  // https://ethereum.github.io/execution-apis/docs/reference/eth_getTransactionReceipt
  json ret;
  ret["type"] = "0x2";
  ret["transactionHash"] = txHash.hex(true);
  ret["transactionIndex"] = Hex::fromBytes(Utils::uintToBytes(txIndex), true).forRPC();
  ret["blockHash"] = blockHash.hex(true);
  ret["blockNumber"] = Hex::fromBytes(Utils::uintToBytes(block->getNHeight()), true).forRPC();
  ret["from"] = tx->getFrom().hex(true);
  if (tx->hasTo()) {
    ret["to"] = tx->getTo().hex(true);
  } else {
    ret["to"] = json::value_t::null;
  }
  ret["cumulativeGasUsed"] = Hex::fromBytes(Utils::uintToBytes(cumulativeGas), true).forRPC();
  ret["gasUsed"] = Hex::fromBytes(Utils::uintToBytes(txAddData.gasUsed), true).forRPC();
  // BDK extension: gasUsed is the charged gas, this is what execution really used.
  if (txAddData.executionGasUsed) {
    ret["executionGasUsed"] = Hex::fromBytes(Utils::uintToBytes(*txAddData.executionGasUsed), true).forRPC();
  }
  if (txAddData.contractAddress) {
    ret["contractAddress"] = txAddData.contractAddress.hex(true);
  } else {
    ret["contractAddress"] = json::value_t::null;
  }
  ret["logs"] = json::array();
  LogsBloom bloom{};
  storage_.events().visitBlockEvents(blockHash, static_cast<int64_t>(txIndex), [&](const Event& event) {
    checkEventIdentity(*block, event);
    addEventToBloom(bloom, event);
    ret["logs"].push_back(event.serializeForRPC());
  });
  ret["logsBloom"] = Hex::fromBytes(bloom, true).get();
  ret["status"] = txAddData.succeeded ? "0x1" : "0x0";
  ret["effectiveGasPrice"] = fixedPriceForRPC();
  return ret;
}

json Blockchain::eth_getUncleByBlockHashAndIndex(const json& request) {
  return json::value_t::null;
}

json Blockchain::eth_maxPriorityFeePerGas(const json &request) {
  // No priority payment; envelope priority metadata never changes the price.
  forbidParams(request);
  return "0x0";
}

json Blockchain::debug_traceBlockByNumber(const json& request) {
  requiresDebugIndexing(storage_, "debug_traceBlockByNumber");

  json res = json::array();
  auto [blockNumber, traceJson] = parseAllParams<uint64_t, json>(request);

  if (!traceJson.contains("tracer"))
    throw Error(-32000, "trace type missing");

  if (traceJson["tracer"] != "callTracer")
    throw Error(-32000, std::string("trace mode \"") + traceJson["tracer"].get<std::string>() + "\" not supported");

  const auto block = getBlock(blockNumber);

  if (!block)
    throw Error(-32000, std::string("block ") + std::to_string(blockNumber) + " not found");

  std::shared_lock publicationLock(simulationPublicationMutex_);
  const auto appliedHeight = state_.getHeight();
  for (const auto& tx : block->getTxs()) {
    json txTrace;

    auto callTrace = storage_.getCallTrace(tx->hash(), appliedHeight);

    if (!callTrace)
      continue;

    txTrace["txHash"] = tx->hash().hex(true);
    txTrace["result"] = callTrace->toJson();

    res.push_back(std::move(txTrace));
  }

  return res;
}

json Blockchain::debug_traceTransaction(const json& request) {
  requiresDebugIndexing(storage_, "debug_traceTransaction");

  // Preserve the shared parser's established -32601 diagnostics for missing,
  // short and one-key object envelopes while rejecting ignored extras and an
  // object that tries to encode both positional arguments as numeric keys.
  if (request.contains("params")) {
    const auto& params = request["params"];
    if ((params.is_array() && params.size() > 2) ||
        (params.is_object() && params.contains("0") && params.contains("1")))
      throw Error(-32602, "debug_traceTransaction requires two positional parameters");
  }

  json res;
  auto [txHash, traceJson] = parseAllParams<Hash, json>(request);

  if (!traceJson.is_object())
    throw Error(-32602, "trace options must be an object");
  if (!traceJson.contains("tracer"))
    throw Error(-32000, "trace mode missing");

  if (!traceJson["tracer"].is_string())
    throw Error(-32602, "tracer must be a string");
  if (traceJson["tracer"] != "callTracer")
    throw Error(-32000, std::string("trace mode \"") + traceJson["tracer"].get<std::string>() + "\" not supported");

  std::shared_lock publicationLock(simulationPublicationMutex_);
  std::optional<trace::Call> callTrace = storage_.getCallTrace(txHash, state_.getHeight());

  if (!callTrace)
    return json::value_t::null;

  res = callTrace->toJson();

  return res;
}

json Blockchain::txpool_content(const json& request) {
  forbidParams(request);
  json result;

  json& queued = result["queued"];
  queued = json::array();

  json& pending = result["pending"];
  pending = json::array();

  std::shared_lock<std::shared_mutex> lock(mempoolMutex_);
  for (const auto& [hash, txPtr] : mempool_) {
    TxBlock& tx = *txPtr;
    json accountJson;
    accountJson[tx.getFrom().hex(true)][tx.getNonce().str()] = getEIP1559TransactionJson(tx, nullptr, nullptr, nullptr);

    // If the tx nonce is greater than the tx from account's nonce, it is a queued tx
    // and should be returned in "queued". Otherwise, the tx nonce should be equal
    // to the tx from account's nonce (can't be less than, otherwise wouldn't be in
    // the mempool) and thus it goes in the "pending" result array.
    if (static_cast<uint64_t>(tx.getNonce()) > state_.getNativeNonce(tx.getFrom())) {
      queued.push_back(std::move(accountJson));
    } else {
      pending.push_back(std::move(accountJson));
    }
  }
  return result;
}
