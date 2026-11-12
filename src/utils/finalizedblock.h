/*
Copyright (c) [2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef FINALIZEDBLOCK_H
#define FINALIZEDBLOCK_H

/**
 * CometBFT integration note:
 *
 * FinalizedBlock is what a block looks like from the cometbft app (i.e. contract machine) side.
 *
 * Every CometBlock instance implies one corresponding (matching) FinalizedBlock instance.
 *
 * Ideally, we should remove as many fields from FinalizedBlock as possible.
 *
 * Use fromCometBlock() to create a FinalizedBlock, not fromBytes(), since now there is no
 * longer a bytes source for a block. We get blocks via the ABCI as disjoint binary transaction lists
 * and metadata scattered in named ABCI parameters (and all other info that cometbft doesn't think the
 * app should care about  like signatures, other header info, etc. can be fetched via the cometbft RPC).
 *
 * NEW: We are going to use this class to store a block query result as well
 * (block data that comes via a cometbft JSON-RPC block query response); in that
 * case we could have more fields available, such as the validator signature (for
 * whatever purpose that would serve). That is done via FinalizedBlock::fromRPC(json&).
 */

#include "merkle.h" // tx.h -> ecdsa.h -> utils.h -> strings.h, (logger.h -> future), bytes/join.h
#include "safehash.h"

#include <optional>

class CometBlock;

/// Abstraction of a finalized block. Members are purposefully const due to the immutable nature of the structure.
class FinalizedBlock {
  private:
    /**
     * Shared implementation for the public fromCometBlock() overloads.
     * @param block The CometBlock object to use as source.
     * @param requiredChainId Configured chain ID to enforce, or std::nullopt to
     * derive it from the first real type-2 transaction (legacy compatibility).
     * @param mempoolPtr If not nullptr, the mirror mempool to reuse and drain.
     */
    static FinalizedBlock fromCometBlockImpl(
      const CometBlock& block, const std::optional<uint64_t>& requiredChainId,
      std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr
    );

    /**
     * Shared implementation for the public fromRPC() overloads.
     * @param ret The CometBFT block query response.
     * @param requiredChainId Configured chain ID to enforce, or std::nullopt to
     * derive it from the first real type-2 transaction (legacy compatibility).
     */
    static FinalizedBlock fromRPCImpl(const json& ret, const std::optional<uint64_t>& requiredChainId);

    // If we want to get a per-block hash that is computed on our side, then that
    // hash can only be the hash computed over the Eth1 block header structure
    // we'd be emulating for each CometBlock.
    const Hash hash_; ///< CometBFT block hash (block_id) of this block.

    const Hash prevBlockHash_; ///< CometBFT block Hash (block_id) of the previous block (optional).

    const Address proposerAddr_; ///< CometBFT Address of the block proposer (NOT the Eth Address)

    const uint64_t timestamp_; ///< Epoch timestamp of the block, in microseconds.

    const uint64_t nHeight_; ///< Height of the block in chain.

    const Hash txMerkleRoot_; ///< Merkle root for block transactions.

    const std::vector<std::shared_ptr<TxBlock>> txs_; ///< List of block transactions.

    const Hash randomness_; ///< Random 256-bit number included in the block.

  public:
    /**
     * Move Constructor.
     * Only the move constructor is declared, simply because there is no reason
     * within BDKD to copy the arguments when creating a new block.
     * @param proposerAddr Proposer address in CometBFT format (NOT Eth Address format).
     * @param prevBlockHash Hash of the previous block.
     * @param txMerkleRoot Merkle root for the block transactions.
     * @param timestamp Epoch timestamp of the block, in microseconds.
     * @param nHeight Height of the block in chain.
     * @param txs List of block transactions.
     * @param hash Cached hash of the block.
     */
    FinalizedBlock(
      Address&& proposerAddr,
      Hash&& prevBlockHash,
      Hash&& txMerkleRoot,
      uint64_t timestamp, // Primitive types like uint64_t can (and should) be passed by value, no &&
      uint64_t nHeight, // Same for nHeight
      std::vector<std::shared_ptr<TxBlock>>&& txs,
      Hash&& hash,
      Hash&& randomness
    ) :
      proposerAddr_(std::move(proposerAddr)),
      prevBlockHash_(std::move(prevBlockHash)),
      txMerkleRoot_(std::move(txMerkleRoot)),
      timestamp_(timestamp),
      nHeight_(nHeight),
      txs_(std::move(txs)),
      hash_(std::move(hash)),
      randomness_(std::move(randomness))
    {
    }

    /**
     * Move constructor.
     * @param block The FinalizedBlock to move.
     */
    FinalizedBlock(FinalizedBlock&& block) :
      proposerAddr_(std::move(block.proposerAddr_)),
      prevBlockHash_(std::move(block.prevBlockHash_)),
      txMerkleRoot_(std::move(block.txMerkleRoot_)),
      timestamp_(block.timestamp_),
      nHeight_(block.nHeight_),
      txs_(std::move(block.txs_)),
      hash_(std::move(block.hash_)),
      randomness_(std::move(block.randomness_))
    {
    }

    /**
     * Copy constructor.
     * @param block The FinalizedBlock to copy.
     */
    FinalizedBlock(const FinalizedBlock& block) :
      proposerAddr_(block.proposerAddr_),
      prevBlockHash_(block.prevBlockHash_),
      txMerkleRoot_(block.txMerkleRoot_),
      timestamp_(block.timestamp_),
      nHeight_(block.nHeight_),
      txs_(block.txs_),
      hash_(block.hash_),
      randomness_(block.randomness_)
    {
    }

    /**
     * Build a FinalizedBlock from a CometBlock, enforcing the configured chain ID.
     * @param block The CometBlock object to use as source.
     * @param requiredChainId The chain ID configured for this node.
     * @param mempoolPtr If not nullptr, pointer to the Blockchain mirror mempool to reuse
     * its parsed TxBlock objects and insert them into FinalizedBlock::txs_, and also remove
     * them from the mirror mempool as these txs are no longer unconfirmed.
     */
    static FinalizedBlock fromCometBlock(
      const CometBlock& block, const uint64_t& requiredChainId,
      std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr = nullptr
    );

    /**
     * Legacy fromCometBlock() overload that derives the expected chain ID from
     * the block's first real type-2 transaction. Production callers must use the
     * configured-chain-ID overload above.
     */
    static FinalizedBlock fromCometBlock(
      const CometBlock& block,
      std::unordered_map<Hash, std::shared_ptr<TxBlock>, SafeHash>* mempoolPtr = nullptr
    );

    /**
     * Build a FinalizedBlock from a CometBFT block query response, enforcing the
     * configured chain ID.
     * To get a shared_ptr for the returned object X, just use make_shared(std::move(X)).
     */
    static FinalizedBlock fromRPC(const json& ret, const uint64_t& requiredChainId);

    /**
     * Legacy fromRPC() overload that derives the expected chain ID from the
     * response's first real type-2 transaction. Production callers must use the
     * configured-chain-ID overload above.
     */
    static FinalizedBlock fromRPC(const json& ret);

    ///@{
    /** Getter. */
    const Address& getProposerAddr() const { return this->proposerAddr_; }
    const Hash& getPrevBlockHash() const { return this->prevBlockHash_; }
    const Hash& getTxMerkleRoot() const { return this->txMerkleRoot_; }
    const uint64_t& getTimestamp() const { return this->timestamp_; }
    const uint64_t& getNHeight() const { return this->nHeight_; }
    const std::vector<std::shared_ptr<TxBlock>>& getTxs() const { return this->txs_; }
    const Hash& getHash() const { return this->hash_; }
    const Hash& getRandomness() const { return this->randomness_; }
    ///@}

    /// Equality operator. Checks the block hash.
    bool operator==(const FinalizedBlock& b) const {
      return ((this->getHash() == b.getHash()));
    }
};

#endif  // FINALIZEDBLOCK_H
