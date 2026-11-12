/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "finalizedblock.h"

#include "../utils/uintconv.h"

#include "../core/comet.h"

#include "../libs/base64.hpp"

FinalizedBlock FinalizedBlock::fromCometBlockImpl(
  const CometBlock& block, const std::optional<uint64_t>& requiredChainId,
  std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr
) {

  // proposerAddr is optional in CometBlock
  Address proposerAddr;
  if (!block.proposerAddr.empty()) {
    proposerAddr = Address(block.proposerAddr);
  }

  // prevBlockHash is optional in CometBlock
  Hash prevBlockHash;
  if (!block.prevHash.empty()) {
    prevBlockHash = Hash(block.prevHash);
  }

  // the last tx is the block randomness (random hash)
  if (block.txs.empty()) {
    throw DynamicException("Invalid CometBlock: empty tx list (no block randomness)");
  }
  size_t lastTxIndex = block.txs.size()-1;
  if (block.txs[lastTxIndex].size() != 32) {
    throw DynamicException("Invalid CometBlock: txs[lastTxIndex].size() != 32 bytes (bad block randomness)");
  }
  Hash randomness = Hash(block.txs[lastTxIndex]);

  // Resolve the expected domain before constructing or publishing anything.
  uint64_t expectedChainId = 0;
  if (requiredChainId.has_value()) {
    expectedChainId = *requiredChainId;
  } else if (lastTxIndex > 0) {
    // Legacy compatibility path only: derive the expected domain from the first
    // real type-2 transaction, then require every transaction to match it.
    // A block whose transaction list holds only the trailing randomness item
    // carries no transaction domain to derive or validate, so the legacy path
    // accepts it with the default domain instead of rejecting a well-formed block.
    bool derived = false;
    for (uint64_t i = 0; i < lastTxIndex; i++) {
      if (block.txs[i].empty() || block.txs[i][0] != 0x02) continue;
      expectedChainId = TxBlock::peekChainId(block.txs[i]);
      derived = true;
      break;
    }
    if (!derived) {
      throw DynamicException("Invalid CometBlock: cannot derive chain ID (no type-2 transaction)");
    }
  }

  // compute txs here txblocks
  std::vector<std::shared_ptr<TxBlock>> txs;
  uint64_t txCount = lastTxIndex; // NOTE: last tx is skipped (block.txs.size()-1) since that is the randomHash
  if (mempoolPtr == nullptr) {
    // Deserializing transactions
    for (uint64_t i = 0; i < txCount; i++) {
      // We can skip signature verification because fromCometBlock() is called from
      // the FinalizedBlock ABCI callback. If the block is finalized, then all transactions
      // have long been all checked for signature validity upstream.
      txs.push_back(std::make_shared<TxBlock>(block.txs[i], expectedChainId, false));
    }
  } else {
    // Moving transactions from the mirror mempool.
    // Pass 1 validates and gathers; the mirror is not mutated until every
    // transaction has been validated so a failure cannot publish a partial mirror.
    std::vector<std::pair<Hash, std::shared_ptr<TxBlock>>> toErase;
    for (uint64_t i = 0; i < txCount; i++) {
      Hash txHash = Utils::sha3(block.txs[i]);
      auto it = mempoolPtr->find(txHash);
      if (it != mempoolPtr->end()) {
        // Found the unconfirmed TxBlock object already built and in the mirror mempool, so reuse it
        std::shared_ptr<TxBlock> reusedTx = it->second;
        if (reusedTx == nullptr) {
          throw DynamicException("Invalid mirror mempool entry: null TxBlock");
        }
        if (reusedTx->hash() != txHash) {
          throw DynamicException("Invalid mirror mempool entry: hash does not match envelope");
        }
        if (reusedTx->getChainId() != expectedChainId) {
          throw DynamicException(
            "FinalizedBlock: mirror mempool tx chainId " + std::to_string(reusedTx->getChainId())
            + " != " + std::to_string(expectedChainId)
          );
        }
        txs.push_back(reusedTx);
        toErase.emplace_back(txHash, reusedTx);
      } else {
        SLOGTRACE("WARNING! Transaction not found in mirror mempool: " + txHash.hex().get());
        // This recomputes txHash, but since we don't really expect this to ever execute (since txs included
        // in a new block should always have been in the mirror mempool first as unconfirmed txs), that's fine.
        txs.push_back(std::make_shared<TxBlock>(block.txs[i], expectedChainId, false));
      }
    }
    // Pass 2 publishes only after all transactions validated successfully.
    for (auto& entry : toErase) {
      auto it = mempoolPtr->find(entry.first);
      if (it != mempoolPtr->end() && it->second == entry.second) mempoolPtr->erase(it);
    }
  }

  auto txMerkleRoot = Merkle(txs).getRoot();

  uint64_t timestamp = block.timeNanos / 1000; // FinalizedBlock uses microseconds, so convert nanos to micros
  uint64_t nHeight = block.height;

  Hash hash(block.hash);

  return {
    std::move(proposerAddr),
    std::move(prevBlockHash),
    std::move(txMerkleRoot),
    timestamp,
    nHeight,
    std::move(txs),
    std::move(hash),
    std::move(randomness)
  };
}

FinalizedBlock FinalizedBlock::fromCometBlock(
  const CometBlock& block, const uint64_t& requiredChainId,
  std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr
) {
  return FinalizedBlock::fromCometBlockImpl(block, std::optional<uint64_t>(requiredChainId), mempoolPtr);
}

FinalizedBlock FinalizedBlock::fromCometBlock(
  const CometBlock& block, std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr
) {
  return FinalizedBlock::fromCometBlockImpl(block, std::nullopt, mempoolPtr);
}

FinalizedBlock FinalizedBlock::fromRPCImpl(const json& ret, const std::optional<uint64_t>& requiredChainId) {
  if (!ret.is_object() || !ret.contains("result") || !ret["result"].is_object()) {
    throw DynamicException("Invalid block data (result)");
  }
  const auto& result = ret["result"];

  if (!result.contains("block_id") || !result["block_id"].is_object()) {
    throw DynamicException("Invalid block data (block_id)");
  }
  const auto& block_id = result["block_id"];

  if (!result.contains("block") || !result["block"].is_object()) {
    throw DynamicException("Invalid block data (block)");
  }
  const auto& block = result["block"];

  if (!block.contains("header") || !block["header"].is_object()) {
    throw DynamicException("Invalid block data (header)");
  }
  const auto& header = block["header"];

  if (!header.contains("last_block_id") || !header["last_block_id"].is_object()) {
    throw DynamicException("Invalid block data (last_block_id)");
  }
  const auto& last_block_id = header["last_block_id"];

  if (!block.contains("data") || !block["data"].is_object()) {
    throw DynamicException("Invalid block data (data)");
  }
  const auto& data = block["data"];

  // Deserializing transactions
  Hash randomness;
  std::vector<std::shared_ptr<TxBlock>> txs;
  if (data.contains("txs") && data["txs"].is_array()) {
    // There is data.txs in the response, so unpack the transactions
    const auto& dataTxs = data["txs"];
    size_t dataTxsSize = dataTxs.size();

    // last Tx is the randomhash
    if (dataTxsSize == 0) {
      throw DynamicException("Invalid RPC block: empty tx list (no block randomness)");
    }
    const auto& randomHashTx = dataTxs[dataTxsSize-1]; // last tx is the randomhash tx
    std::string randomHashBase64 = randomHashTx.get<std::string>();
    Bytes randomHashBytes = base64::decode_into<Bytes>(randomHashBase64);
    if (randomHashBytes.size() != 32) {
      throw DynamicException("Invalid RPC block: last tx is not 32 bytes long (bad block randomness)");
    }
    randomness = Hash(randomHashBytes);

    // Resolve the expected domain before constructing any transaction object.
    uint64_t expectedChainId = 0;
    if (requiredChainId.has_value()) {
      expectedChainId = *requiredChainId;
    } else if (dataTxsSize > 1) {
      // Legacy compatibility path only: derive the expected domain from the
      // first real type-2 transaction, then require every transaction to match.
      // A block whose transaction list holds only the trailing randomness item
      // carries no transaction domain to derive or validate, so the legacy path
      // accepts it with the default domain instead of rejecting a well-formed block.
      bool derived = false;
      for (uint64_t i = 0; i < dataTxsSize-1; ++i) {
        if (!dataTxs[i].is_string()) continue;
        Bytes peekBytes = base64::decode_into<Bytes>(dataTxs[i].get<std::string>());
        if (peekBytes.empty() || peekBytes[0] != 0x02) continue;
        expectedChainId = TxBlock::peekChainId(peekBytes);
        derived = true;
        break;
      }
      if (!derived) {
        throw DynamicException("Invalid RPC block: cannot derive chain ID (no type-2 transaction)");
      }
    }

    // NOTE: skip last tx (-1) since that is not a real tx but the block randomness hash.
    // The first real transaction is at index 0; only the trailing randomness entry is excluded.
    for (uint64_t i = 0; i < dataTxsSize-1; ++i) {
      const auto& tx = dataTxs[i];
      if (tx.is_string()) {
        // Compute tx Bytes from the base64-encoded tx data string
        std::string txBase64 = tx.get<std::string>();
        Bytes txBytes = base64::decode_into<Bytes>(txBase64);
        // Create TxBlock object from tx Bytes
        // We can skip signature verification because this is retrieving a finalized block
        // from CometBFT node storage; signatures for all txs have been validated long ago.
        txs.push_back(std::make_shared<TxBlock>(txBytes, expectedChainId, false));
      } else {
        throw DynamicException("Invalid block data (tx)");
      }
    }
  } else {
    throw DynamicException("Invalid RPC block: no tx list (no block randomness)");
  }

  if (!last_block_id.contains("hash") || !last_block_id["hash"].is_string()) {
    throw DynamicException("Invalid block data (last_block_id hash)");
  }

  std::string lastBlockHashStr = last_block_id["hash"].get<std::string>();
  Hash prevBlockHash;
  if (!lastBlockHashStr.empty()) { // may be "" (for block at height == 1)
    prevBlockHash = Hash(Hex::toBytes(lastBlockHashStr));
  }

  if (!header.contains("proposer_address") || !header["proposer_address"].is_string()) {
    throw DynamicException("Invalid block data (proposer_address)");
  }

  std::string proposerAddrStr = header["proposer_address"].get<std::string>();
  Address proposerAddr(Hex::toBytes(proposerAddrStr));

  if (!header.contains("height") || !header["height"].is_string()) {
    throw DynamicException("Invalid block data (height)");
  }

  uint64_t nHeight = std::stoull(header["height"].get<std::string>());

  if (!header.contains("time") || !header["time"].is_string()) {
    throw DynamicException("Invalid block data (time)");
  }

  uint64_t timestamp = Utils::stringToNanos(header["time"].get<std::string>());
  timestamp /= 1000; // FinalizedBlock uses microseconds, so convert nanos to micros

  if (!block_id.contains("hash") || !block_id["hash"].is_string()) {
    throw DynamicException("Invalid block data (block_id hash)");
  }
  std::string blockIdHashStr = block_id["hash"].get<std::string>();

  Hash hash(Hex::toBytes(blockIdHashStr));

  auto txMerkleRoot = Merkle(txs).getRoot();

  return {
    std::move(proposerAddr),
    std::move(prevBlockHash),
    std::move(txMerkleRoot),
    timestamp,
    nHeight,
    std::move(txs),
    std::move(hash),
    std::move(randomness)
  };
}

FinalizedBlock FinalizedBlock::fromRPC(const json& ret, const uint64_t& requiredChainId) {
  return FinalizedBlock::fromRPCImpl(ret, std::optional<uint64_t>(requiredChainId));
}

FinalizedBlock FinalizedBlock::fromRPC(const json& ret) {
  return FinalizedBlock::fromRPCImpl(ret, std::nullopt);
}
