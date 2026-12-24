/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef STATE_H
#define STATE_H

#include <shared_mutex>
#include <boost/unordered/unordered_flat_map.hpp>

#include "../contract/contract.h"
#include "../contract/executioncontext.h"

#include "../utils/eventsdb.h"
#include "../utils/logger.h"
#include "../utils/safehash.h"

#include "typedefs.h"
#include "comet.h"

class ContractManager;

#if defined(BUILD_TESTS)
/**
 * Test-target-only description of a native contract type that may be registered
 * through State.
 *
 * A fixture can be installed and deployed into a live State, and is also
 * reconstructible from a State snapshot: snapshot loading falls back to this
 * registry when the persisted type name is not part of the fixed
 * PersistedContractTypes tuple. Production daemon binaries never define the
 * install hook, so the registry stays empty and the production native surface
 * is unchanged.
 */
struct NativeContractFixture {
  std::string name; ///< Exact Utils::getRealTypeName<T>() value persisted in ContractManager.
  std::function<void()> registerContract; ///< Registers reflection metadata (idempotent).
  std::function<void(CreateContractFuncsType&)> addCreateFuncs; ///< Registers createNew<T> selector.
  std::function<std::unique_ptr<BaseContract>(const Address&, const DB&)> load; ///< Reconstructs from a snapshot.
};
#endif // BUILD_TESTS

/// Mempool model to help validate multiple txs with same from account and various nonce values.
using MempoolModel =
  std::unordered_map<
    Address, // From Address -->
    std::map<
      uint64_t, // Nonce (of from address) -->
      std::unordered_map<
        Hash, // Transaction hash (for a from address and nonce) -->
        std::pair<
          uint256_t, // Minimum balance (max fee) required by this transaction.
          bool // Eject? `true` if tx should be removed from the mempool on next CheckTx().
        >
      , SafeHash>
    >
  , SafeHash>;

using MempoolModelIt = MempoolModel::iterator;

using MempoolModelNonceIt =
  std::map<
    uint64_t,
    std::unordered_map<
      Hash,
      std::pair<
        uint256_t,
        bool>
      , SafeHash>
  , SafeHash>::iterator;

using MempoolModelHashIt =
  std::unordered_map<
    Hash,
    std::pair<
      uint256_t,
      bool
    >
  , SafeHash>::iterator;

/**
 * Call-local admission model used exclusively by consensus proposal validation.
 *
 * Consensus proposal validation must be a deterministic read of the canonical
 * State: it may not consult, remove from, or flag entries of the State's real
 * mempoolModel_. This model is owned by the caller (one instance per proposal
 * validation) and therefore carries exactly the information needed to validate
 * a block body in order:
 *
 *   - nextNonce: the next nonce that this sender may occupy in the proposal,
 *     starting at the canonical account nonce and advancing by one per admitted
 *     transaction. A gap or a second transaction at an already-occupied nonce
 *     (a distinct replacement) is rejected.
 *   - reservedCost: the cumulative cost (value + max fee) already reserved by
 *     previously admitted transactions of the same sender in this proposal, so
 *     the whole nonce sequence is checked against the canonical balance.
 *   - admittedHashes: the exact transaction hashes admitted so far for this
 *     sender, so an exact-byte duplicate is rejected deterministically instead
 *     of being silently admitted twice.
 *
 * Nothing in this type aliases or mutates State::mempoolModel_; local CheckTx
 * replacement/ejection policy remains confined to CheckTx recheck and proposer
 * selection.
 */
struct ProposalModel {
  struct SenderState {
    uint64_t nextNonce = 0; ///< Next proposal nonce this sender may occupy.
    uint256_t reservedCost = 0; ///< Cumulative value + max fee reserved in this proposal.
    std::unordered_map<Hash, bool, SafeHash> admittedHashes; ///< Exact hashes admitted for this sender.
  };
  std::unordered_map<Address, SenderState, SafeHash> senders; ///< Per-sender proposal admission state.
};

#if defined(BUILD_TESTS) && defined(BUILD_BENCHMARK_TESTS)
// Forward declaration. Used only for benchmarking purposes.
class SDKTestSuite;
#endif
class Blockchain;
class FinalizedBlock;
class SystemContract;

struct BlockExecutionContext {
  uint64_t height = 0;
  uint64_t timeMicros = 0;
  Address coinbase;
  Hash blockHash;
};

/// A CometBFT validator set that becomes active at a given height
class ValidatorSet {
  private:
    uint64_t height_; ///< Height of the first block that this validator set actually votes on (is active, in effect).
    std::vector<CometValidatorUpdate> validators_; ///< A CometBFT validator set.
    std::unordered_map<Address, uint64_t, SafeHash> validatorAddrs_; /// Map of CometBFT validator address to index in validators_.
  public:
    uint64_t& getHeight() { return height_; }
    const std::vector<CometValidatorUpdate>& getValidators() { return validators_; }
    Address validatorCometAddressToEthAddress(const Address& validatorCometAddress) {
      auto it = validatorAddrs_.find(validatorCometAddress);
      if (it == validatorAddrs_.end()) {
        return {};
      }
      const uint64_t& validatorIndex = it->second;
      if (validatorIndex >= validators_.size()) {
        throw DynamicException("Blockchain::validatorCometAddressToEthAddress() returned an index not in validators_.");
      }
      const CometValidatorUpdate& v = validators_[validatorIndex];
      PubKey pubKey(v.publicKey); // Compressed key (33 bytes)
      return Secp256k1::toAddress(pubKey); // Generate Eth address from validator pub key
    }
    ValidatorSet(const uint64_t& height, const std::vector<CometValidatorUpdate>& validators)
      : height_(height), validators_(validators)
    {
      for (int i = 0; i < validators_.size(); ++i) {
        const CometValidatorUpdate& v = validators_[i];
        Bytes cometAddrBytes = Comet::getCometAddressFromPubKey(v.publicKey);
        Address cometAddr(cometAddrBytes);
        validatorAddrs_[cometAddr] = i;
      }
    }
};

/// Abstraction of the blockchain's current state at the current block.
class State : public Log::LogicalLocationProvider {
  private:
    Blockchain& blockchain_; ///< Parent Blockchain object
    MempoolModel mempoolModel_; ///< Mempool model that transparently tracks all transactions seen via validateTransactionInternal().
    static std::once_flag stateRegisterContractsFlag; ///< Ensures contract registration happens only once

    // Binary state (dynamic infrastructure for the machine side that is independent of a blockchain)
    CreateContractFuncsType createContractFuncs_; ///< Functions to create contracts.
    CreateContractFuncsType legacyCreateContractFuncs_; ///< Historical creation on workload genesis.
    std::unique_ptr<ContractManager> makeContractManager();

    // Machine state
    mutable std::shared_mutex stateMutex_; ///< Mutex for managing read/write access to the state object.
    uint64_t height_; ///< This is the simulation timestamp the State machine is at.
    uint64_t timeMicros_; ///< This is the wallclock timestamp the State machine is at, in microseconds since epoch.
    std::optional<BlockExecutionContext> executionContext_;
    // Latched for this State's lifetime after a block escapes during mutation.
    // RAM-only reset/load cannot retract partially written persistent indexes;
    // recover by reconstructing Blockchain/storage and restoring/replaying.
    bool blockApplicationFailed_ = false; ///< Protected by stateMutex_.
    BlockExecutionContext requireExecutionContext(const std::optional<uint64_t>& requestedBlock) const;
    evmc_vm* vm_; ///< Pointer to the EVMC VM.
    ContractsContainerType contracts_; ///< Map with information about blockchain contracts (Address -> Contract).
    boost::unordered_flat_map<Hash, std::shared_ptr<Bytes>, SafeHash, SafeCompare> evmContracts_; ///< Map with EVM contract code (Code Hash -> Code).
    boost::unordered_flat_map<StorageKey, Hash, SafeHash, SafeCompare> vmStorage_; ///< Map with the storage of the EVM.
    ExecutionContext::StorageOccupancy vmStorageOccupancy_; ///< Derived storage indexes, never persisted.
    boost::unordered_flat_map<Address, NonNullUniquePtr<Account>, SafeHash, SafeCompare> accounts_; ///< Map with information about blockchain accounts (Address -> Account).
    std::shared_ptr<const ExecutionContext::BlockHashHistory> blockHashHistory_ =
      std::make_shared<const ExecutionContext::BlockHashHistory>();
    int currentValidatorSet_ = -1; ///< Index in validatorSets_ of the currently active validator set, -1 means none.
    std::deque<ValidatorSet> validatorSets_; ///< More recent set in front, oldest in back.
    bool loadedOldSnapshot_ = false; ///< Whether we have loaded a old blockchain snapshot, used to know if initChain should reset the state or not.

    /**
     * A new validator set is elected in the governance contract, so update the State with it.
     * @param newValidatorSet Validator set that will become active in current height + 2 or, if we are in
     * genesis state, the genesis validator set that becomes the first validator set (instantly active at
     * starting height).
     */
    void setValidators(const std::vector<CometValidatorUpdate>& newValidatorSet,
                       std::optional<uint64_t> processedHeight = std::nullopt);

    /**
     * Helper for static contract registration step.
     */
    static void registerContracts();

    /**
     * Helper that cleans up an entry from mempoolModel_.
     */
    void removeTxFromMempoolModel(const TxBlock& tx);

    /**
     * Helper that cleans up an entry from mempoolModel_ (faster).
     */
    void removeTxFromMempoolModel(const TxBlock& tx, MempoolModelIt& fromIt, MempoolModelNonceIt& nonceIt, MempoolModelHashIt& hashIt);

    /**
     * Helper that removes every entry of an account from mempoolModel_ whose nonce
     * is already used. Only one transaction per nonce is ever included or rechecked
     * by its hash, so its replacements would stay for ever.
     */
    void removeUsedNoncesFromMempoolModel(const Address& from);

    /**
     * Doesn't acquire the state mutex.
     */
    bool validateTransactionInternal(const TxBlock& tx, bool affectsMempool, MempoolModel *mm,
                                     uint64_t blockHeight);

    void requireHealthyState() const; ///< Caller holds stateMutex_.

    /**
     * Process a transaction within a block. Called by processNextBlock().
     * If the process fails, any state change that this transaction would cause has to be reverted.
     * @param tx The transaction to process.
     * @param blockHash The hash of the block being processed.
     * @param txIndex The index of the transaction inside the block that is being processed.
     * @param randomnessHash The hash of the previous block's randomness seed.
     * @param blockEvents The block's event replacement, or null with indexing disabled.
     * @param succeeded `true` if the transaction succeeded. `false` if it reverted.
     * @param gasUsed Gas charged for the transaction (its declared gas limit after activation).
     */
    void processTransaction(
      const TxBlock& tx, const uint64_t& txIndex, const BlockExecutionContext& blockContext, const Hash& randomnessHash,
      EventsDB::BlockWriter* blockEvents, bool& succeeded, uint64_t& gasUsed
    );

    /**
     * Helper function that does a sanity check on all contracts in the accounts_ map.
     * Used exclusively by the constructor.
     * @param addr The address of the contract.
     * @param acc The account tied to the contract.
     * @throw DynamicException if any contract does not have code, or if an
     *        address that isn't a contract has any code.
     */
    void contractSanityCheck(const Address& addr, const Account& acc);

    /**
     * Get the system contract. Does not acquire the stateMutex_.
     * @return Pointer to SystemContract, or nullptr if SystemContract not instantiated (no initChain() or loadSnapshot() yet).
     */
    SystemContract* getSystemContractInternal();

    #if defined(BUILD_TESTS) && defined(BUILD_BENCHMARK_TESTS)
    // Process a transaction directly without having to put it in a block.
    // FOR TESTING PURPOSES ONLY. DO NOT COMPILE FOR PRODUCTION
    void benchCall(const TxBlock& tx);
    friend class SDKTestSuite;  // It's the only class that uses this function
    #endif

  public:
    State(Blockchain& blockchain); ///< Constructor.

    ~State(); ///< Destructor.

#if defined(BUILD_TESTS)
    /**
     * Install a test-target-only native contract fixture.
     *
     * The fixture can be deployed into a live State. Its type is not part of
     * the fixed PersistedContractTypes tuple that State::loadSnapshot() uses
     * for the normal contract types.
     * @param fixture Fixture description to install (idempotent by name).
     */
    static void installNativeContractFixture(NativeContractFixture fixture);

    /// Remove all installed test-target-only native contract fixtures.
    static void clearNativeContractFixtures();
#endif // BUILD_TESTS

    std::string getLogicalLocation() const override; ///< Log helper.

    /**
     * Get the validator set that is currently in effect.
     * @param validatorSet Outparam with the validator set in effect.
     * @param height Outparam with the block height in which this validator set took effect.
     */
    void getValidatorSet(std::vector<CometValidatorUpdate>& validatorSet, uint64_t& height);

    /**
     * Given a CometBFT validator address, which is backed by a secp256k1 validator
     * private key (due to how the Comet driver configures CometBFT to use secp256k1
     * keys), look up the current validator list, find the validator private key given
     * the CometBFT validator address, then generate an Eth validator address from
     * that found private key.
     * @param validatorCometAddress The CometBFT address of one of the active validators.
     * @return The translation of the CometBFT address into the corresponding Eth address.
     */
    Address validatorCometAddressToEthAddress(Address validatorCometAddress);

    /**
     * Get the number of user-deployed contracts.
     * @return Number of user-deployed contracts.
     */
    size_t getUserContractsSize();

    /**
     * Get the system contract.
     * @return Pointer to SystemContract, or nullptr if SystemContract not instantiated (no initChain() or loadSnapshot() yet).
     */
    SystemContract* getSystemContract();

    /**
     * Resets the machine state to its default, bare-minimum state.
     * This wipes accounts_, contracts_, vmStorage_ and then inserts the
     * ContractManager in accounts_ and contracts_.
     * @param height Value to initialize height to (default: 0).
     * @param timeMicros Value to initialize timeMicros to (default: 0).
     */
    void resetState(uint64_t height = 0, uint64_t timeMicros = 0);

#if defined(BUILD_TESTS)
    // Independent full-map oracle for derived occupancy after load and replay.
    bool debugStorageOccupancyMatchesMap() const;
    size_t debugStorageOccupancyCount(const Address& address) const;
#endif

    /**
     * Initializes the state to genesis state.
     * Genesis state is known only after the ABCI InitChain call.
     * @param initialHeight Genesis height (0 is the default start-from-scratch, no-blocks value).
     * @param initialTimeEpochSeconds Genesis timestamp in seconds since epoch.
     * @param initialValidators Validator set at genesis.
     * @param genesisSnapshot Optional snapshot directory location with genesis state to load ("" if none).
     */
    void initChain(
      uint64_t initialHeight, uint64_t initialTimeEpochSeconds,
      const std::vector<CometValidatorUpdate>& initialValidators,
      std::string genesisSnapshot = ""
    );

    /**
     * Deterministic write-fault predicate for the checked-publication writer.
     *
     * Receives the exact full key (prefix already merged) and value of one
     * pending put. Returning `true` makes the writer treat that put as failed.
     * Production builds never install one, so the check is a single null test.
     */
    using SnapshotWriteFaultPredicate = bool (*)(const Bytes& fullKey, const Bytes& value);
    using SnapshotPublicationMilestoneHook = void (*)(const char* milestone);

    /**
     * Write the snapshot's logical rows through the checked-publication path.
     *
     * All pending puts of every data batch *and* of the completeness/terminal
     * metadata batch are evaluated before any batch is committed, so a fault in
     * a later batch can never leave an earlier terminal marker visible. The
     * completeness metadata (row count, row-set digest and per-prefix relation
     * counts) is derived from the exact rows being written, which makes an
     * operator-approval row set part of the certified generation.
     * @param where New DB directory the generation is written to.
     * @throw DynamicException on an injected fault or a database failure.
     */
    void writeSnapshotLocked(const std::string& where);

#if defined(BUILD_TESTS)
    /// Read-only simulation residue witness, including otherwise unobservable
    /// code-cache and absent-account membership. No production entry point.
    auto simulationInventoryForTest() const {
      std::shared_lock lock(stateMutex_);
      return std::tuple{accounts_.size(), contracts_.size(), evmContracts_.size(),
                        vmStorage_.size(), vmStorageOccupancy_.nonzero.size()};
    }
    /// Install a deterministic write-fault predicate (test builds only).
    static void setSnapshotWriteFaultPredicateForTest(SnapshotWriteFaultPredicate predicate);
    /// Remove any installed write-fault predicate (test builds only).
    static void clearSnapshotWriteFaultPredicateForTest();
    /// Observe a completed snapshot operation in test builds. Null by default;
    /// the callback may terminate a crash-worker process at that exact boundary.
    static void setSnapshotPublicationMilestoneHookForTest(SnapshotPublicationMilestoneHook hook);
    static void clearSnapshotPublicationMilestoneHookForTest();
    /// Arm one non-OK RocksDB status at this thread's staged snapshot writer.
    /// "second data batch write" and "terminal metadata batch write" select
    /// later batch boundaries; other operation names match the DB wrapper.
    /// The DB::StatusInjection is bound to that one writer handle.
    static void setSnapshotWriterStatusFaultForTest(const char* operation);
    static void clearSnapshotWriterStatusFaultForTest();
#endif

    /// Installed deterministic write-fault predicate (null in production).
    ///
    /// Defined inline so the unguarded reads in the writer link against a
    /// single definition in every configuration: the production archive is
    /// built without BUILD_TESTS while test objects are built with it.
    inline static SnapshotWriteFaultPredicate snapshotWriteFaultPredicate_ = nullptr;
    inline static SnapshotPublicationMilestoneHook snapshotPublicationMilestoneHook_ = nullptr;
    inline static thread_local const char* snapshotWriterStatusFaultOperation_ = nullptr;

    /**
     * Write the entire consensus machine state held in RAM to persistent storage.
     * May throw on errors.
     * @param where New DB directory name the snapshot will be written to.
     */
    void saveSnapshot(const std::string& where);

    /**
     * Write the snapshot of the current height under the same state lock boundary
     * that observes the height, so the published directory name and the rows it
     * contains can never describe different heights.
     *
     * The generation is staged in a unique nonnumeric directory, synced, closed
     * and then renamed atomically to the numeric path returned by `pathForHeight`.
     * An already-complete generation at that height is an idempotent no-op; an
     * incomplete one is preserved as nonnumeric evidence before republication.
     * @param pathForHeight Maps the locked height to the final snapshot directory.
     * @return The published height, or 0 for genesis (nothing written).
     * @throw DynamicException on an injected fault or a database failure.
     */
    uint64_t saveSnapshotForCurrentHeight(
      const std::function<std::string(uint64_t)>& pathForHeight
    );

    /**
     * Read the entire consensus machine state held in persistent storage to RAM.
     * May throw on errors.
     * @param where Existing DB directory name the snapshot will be read from.
     * @param genesisSnapshot `true` if loading a genesis snapshot, `false` otherwise.
     * @param fallbackHeight Caller-supplied height to restore when a legacy genesis snapshot has no metadata pair.
     * @param fallbackTimeMicros Caller-supplied native-microsecond time to restore when a legacy genesis snapshot has no metadata pair.
     */
    void loadSnapshot(
      const std::string& where, bool genesisSnapshot = false,
      uint64_t fallbackHeight = 0, uint64_t fallbackTimeMicros = 0
    );

    /*
     * Read the entire consensus machine state held in a persistent storage to RAM.
     * This differs from loadSnapshot as it will try to load a snapshot of the OLD non-cometbft blockchain
     * Called by Blockchain when it detects a old snapshot during startup, to attempt to load it instead of starting from scratch.
     * May throw on errors.
     * @param where Existing DB directory name the snapshot will be read from.
     * @return The number of accounts in the snapshot.
     */
    size_t loadOldSnapshot(const std::string& where);

    /**
     * Get the blockchain block height currently reflected by this machine state.
     * @return The current machine logical time (block height); 0 if genesis.
     */
    uint64_t getHeight() const {
      std::shared_lock<std::shared_mutex> lock(stateMutex_);
      return height_;
    }

    /**
     * Get the current wall-clock time associated with the machine state.
     * @return A microseconds timestamp (of the last processed block, or genesis timestamp).
     */
    uint64_t getTimeMicros() const {
      std::shared_lock<std::shared_mutex> lock(stateMutex_);
      return timeMicros_;
    }

    /**
     * Get the native balance of an account in the current state.
     * @param addr The address of the account to check.
     * @return The native account balance of the given address.
     */
    uint256_t getNativeBalance(const Address& addr) const;

    /**
     * Get the native nonce of an account in the current state.
     * @param addr The address of the account to check.
     * @return The native account nonce of the given address.
     */
    uint64_t getNativeNonce(const Address& addr) const;

    /**
     * Set the balance of an account.
     * Unit testing helper only; do NOT expose e.g. via RPC, not even for testing.
     * @param addr The account address that will have its balance modified.
     * @param balance The new balance of the account.
     */
    void setBalance(const Address& addr, const uint256_t& balance);

    /**
     * Apply a block to the current machine state (does NOT validate it first).
     * @param block The block to process.
     * @param succeeded Empty outparam vector of tx execution success status.
     * @param gasUsed Empty outparam vector of tx execution gas used.
     * @param validatorUpdates Empty outparam filled in with (optional) validator updates for CometBFT.
     * @throw DynamicException on any error.
     */
    void processBlock(
      const FinalizedBlock& block, std::vector<bool>& succeeded, std::vector<uint64_t>& gasUsed,
      std::vector<CometValidatorUpdate>& validatorUpdates
    );

    /**
     * Verify if a transaction can be accepted within the current state and mempool model.
     * If it is found to be valid, it will be added to the internal mempool model kept in RAM,
     * which will allow subsequent transactions from the same account but with the next nonces
     * in the account's nonce sequence to be found valid and included in the mempool as well.
     * Invalid transactions will either cause the mempool model to remove them (if affectsMempool)
     * or flag the tx entry in the mempool model as "ejected" (if !affectsMempool).
     * @param tx The transaction to verify.
     * @param affectsMempool If `true`, this is being called from CometBFT's CheckTx, meaning
     * the transaction will be evicted from the mempool if this method returns `false`. If `false`,
     * this means this method is being called internally and won't affect the CometBFT mempool.
     * @param mm Optional in/out param that, if set, causes validateTransaction() to operate
     * with the given MempoolModel instead.
     * @param blockHeight Proposed height, defaulting to the next canonical block.
     * @return `true` if the transaction is valid, `false` otherwise.
     */
    bool validateTransaction(const TxBlock& tx, bool affectsMempool, MempoolModel *mm = nullptr,
                             std::optional<uint64_t> blockHeight = std::nullopt);

    /**
     * Remove a transaction from the internal mempool model because CometBFT did not take it.
     * CometBFT never asks about such a transaction again, so nothing else would remove it.
     * If CometBFT does have it, the next recheck adds it back.
     * @param tx The transaction to forget.
     */
    void forgetUnrelayedTransaction(const TxBlock& tx);

    /**
     * Get the hash of the last applied block.
     * @param height The height the caller expects that block to have.
     * @return The hash, or nothing if the last applied block has another height or is not known.
     */
    std::optional<Hash> getAppliedBlockHash(uint64_t height) const;

    /**
     * Validate one transaction as part of a consensus block proposal against the canonical
     * State plus a caller-owned proposal model.
     *
     * This is a deterministic, read-only view of the canonical accounts: it never reads,
     * removes or ejects anything from the real `mempoolModel_`, so a PrepareProposal or RPC
     * preflight cannot poison a later ProcessProposal decision. Each sender must occupy a
     * contiguous nonce sequence starting at the canonical account nonce, may contribute at
     * most one transaction per nonce (so an exact-byte duplicate or a distinct replacement
     * at an already-used nonce is rejected), and the cumulative reserved cost (value plus
     * maximum fee) of the sender's admitted transactions may not exceed its balance.
     * On success the transaction is recorded in `model`; on failure `model` is unchanged.
     * @param tx The proposed transaction to verify.
     * @param model Call-local proposal admission state (per-sender next nonce, reserved
     * cost and admitted hashes). Mutated only when the transaction is accepted.
     * @param blockHeight Proposed height, defaulting to the next canonical block.
     * @return `true` if the transaction may be included at this point of the proposal.
     */
    bool validateProposalTransaction(
      const TxBlock& tx, ProposalModel& model, std::optional<uint64_t> blockHeight = std::nullopt
    );

    /**
     * Simulate an `eth_call` to a contract.
     * @param callInfo Tuple with info about the call (from, to, gasLimit, gasPrice, value, data).
     * @return The return of the called function as a data string.
     */
    /// Ordinary call/create simulation; all effects are discarded by the host.
    /// The access list only makes its addresses and slots warm, as in a transaction.
    Bytes ethCall(EncodedMessageVariant msg, const std::optional<uint64_t>& requestedBlock = std::nullopt,
                  const std::vector<AccessListEntry>& accessList = {});

    /// Compatibility for existing read callers, with zero supplied value.
    Bytes ethCall(EncodedStaticCallMessage& msg);
    Bytes ethCall(EncodedStaticCallMessage& msg, const std::optional<uint64_t>& requestedBlock);

    /**
     * Estimate the gas limit a transaction needs, for RPC.
     * When the next block is past ContractActivation::lastLegacyHeight the simulation runs
     * with that block's rules, and the result covers the type-2 intrinsic gas
     * (access list included) and the EIP-7623 floor, and never exceeds the EIP-7825 cap.
     * @param msg The call or creation to simulate. Its gas is the simulation budget.
     * @param requestedBlock Optional block selector; only the latest State height is supported.
     * @param accessList The EIP-2930 access list the transaction will carry.
     * @return The estimated gas limit: the used gas times 1.05 when the next block is past
     *         ContractActivation::lastLegacyHeight, times the historical 1.15 before, truncated.
     */
    int64_t estimateGas(EncodedMessageVariant msg);
    int64_t estimateGas(EncodedMessageVariant msg, const std::optional<uint64_t>& requestedBlock,
                        const std::vector<AccessListEntry>& accessList = {});

    /**
     * Get a list of the C++ contract addresses and names.
     * Ordered by ascending lexicographic comparison of all 20 raw address bytes.
     * NOTE: TESTING ONLY, as this iterates over ALL contracts_.
     */
    std::vector<std::pair<std::string, Address>> getCppContracts() const;

    /**
     * Get a list of addresses which are EVM contracts.
     * Ordered by ascending lexicographic comparison of all 20 raw address bytes.
     * NOTE: TESTING ONLY, as this iterates over ALL accounts_.
     */
    std::vector<Address> getEvmContracts() const;

    /**
     * Get the code section of a given contract.
     * @param addr The address of the contract.
     * @return The code section as a raw bytes string.
     */
    Bytes getContractCode(const Address& addr) const;

    friend class Blockchain;
};

#endif // STATE_H
