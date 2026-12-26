#ifndef BDK_EXECUTIONCONTEXT_H
#define BDK_EXECUTIONCONTEXT_H

#include <atomic>
#include <boost/unordered/unordered_flat_set.hpp>
#include <set>
#include <stack>
#include "utils/dynamicexception.h"
#include "utils/hash.h"
#include "utils/address.h"
#include "utils/utils.h"
#include "utils/transactional.h"
#include "utils/safehash.h"
#include "contract/contract.h"
#include "contract/event.h"
#include "contract/activation.h"

// Feature marker for the transaction-scoped destruction journal. A shared
// regression source can keep its new-feature oracles compiled only on trees
// that provide the primitive, while the same bytes still build against the
// unpatched baseline that predates it.
#define BDK_EXECUTIONCONTEXT_DESTRUCTION_JOURNAL 1
#define BDK_EXECUTIONCONTEXT_OCCUPANCY_INDEX 1
#define BDK_EXECUTIONCONTEXT_BLOCKHASH_HISTORY 1

struct AccessListEntry; // utils/tx.h

class ExecutionContext {
public:
  // Captured before VM entry. Contains only executed Comet block_id values,
  // including the tip for latest-state simulation. Height zero is not a block.
  // baseHeight is the explicit genesis starting height, not a missing-history
  // fallback. A chain whose initial Comet height is 10 has no blocks 1..9.
  struct BlockHashHistory {
    uint64_t baseHeight = 0;
    std::vector<std::pair<uint64_t, Hash>> blocks;
    uint64_t tip() const noexcept { return blocks.empty() ? baseHeight : blocks.back().first; }
    void validate(uint64_t height) const;
    Hash ancestor(int64_t current, int64_t requested) const noexcept;
  };
  using Storage = boost::unordered_flat_map<StorageKey, Hash, SafeHash, SafeCompare>;
  struct StorageOccupancy {
    // Zero counts can stay until root completion so journal undo needs no allocation.
    boost::unordered_flat_map<Address, size_t, SafeHash, SafeCompare> nonzero;
    // Ordered by address, then slot. Tracks materialized zero rows separately
    // from the nonzero count used to decide whether creation can proceed.
    std::set<StorageKey> zeroRows;

    void clear() noexcept {
      nonzero.clear();
      zeroRows.clear();
    }
    void swap(StorageOccupancy& other) noexcept {
      nonzero.swap(other.nonzero);
      zeroRows.swap(other.zeroRows);
    }
  };
  static StorageOccupancy buildStorageOccupancy(const Storage& storage);
  // EIP-1153 words are transaction-scoped: they live only in this context and
  // are never handed to State/Storage persistence. Mutations share the same
  // checkpoint journal as persistent storage so nested frames roll back in
  // order, and the whole map is cleared on root commit and root abort.
  using TransientStorage = boost::unordered_flat_map<StorageKey, Hash, SafeHash, SafeCompare>;
  // Transaction-scoped canonical values captured lazily at the first SSTORE
  // touch of each slot. The values mirror EVMC's original/current/new status
  // classification and never escape into State, snapshots or Storage.
  using OriginalStorage = boost::unordered_flat_map<StorageKey, Hash, SafeHash, SafeCompare>;
  using Accounts = boost::unordered_flat_map<Address, NonNullUniquePtr<Account>, SafeHash, SafeCompare>;
  // Transaction-scoped destruction registrations. A registration is reversible
  // under the enclosing frame journal and is deliberately distinct from the
  // native contracts_ membership: destroying an EVM identity must not depend on
  // a C++ object being present. The token makes a later registration of the
  // same address survive rollback of an earlier registration.
  using DestructedAccounts = boost::unordered_flat_map<Address, uint64_t, SafeHash, SafeCompare>;

  // Numeric values match evmc_storage_status exactly; the executor maps them
  // one-to-one and asserts the correspondence at compile time.
  enum class StorageStatus : int {
    Assigned = 0,
    Added = 1,
    Deleted = 2,
    Modified = 3,
    DeletedAdded = 4,
    ModifiedDeleted = 5,
    DeletedRestored = 6,
    AddedDeleted = 7,
    ModifiedRestored = 8
  };
  using Contracts = boost::unordered_flat_map<Address, std::unique_ptr<BaseContract>, SafeHash, SafeCompare>;

  class Checkpoint;

  static constexpr int32_t kMessageFrameLimit = 1024;

  bool messageFrameLimitReached() const noexcept {
    return messageFrameDepth_ >= kMessageFrameLimit;
  }

  // Zero identifies execution outside the activated dispatcher.
  int32_t messageFrameDepth() const noexcept { return messageFrameDepth_; }

  // The dispatcher constructs this only after admitting the message. Every
  // logical message counts once, including a native call or precompile that
  // does not enter evmone. Keep the first active frame at EVMC depth one.
  class MessageFrame {
  public:
    explicit MessageFrame(ExecutionContext& context) noexcept
      : context_(context), counted_(context.getBlockNumber() > ContractActivation::lastLegacyHeight) {
      if (counted_) ++context_.messageFrameDepth_;
    }

    MessageFrame(const MessageFrame&) = delete;
    MessageFrame& operator=(const MessageFrame&) = delete;

    ~MessageFrame() {
      if (counted_) --context_.messageFrameDepth_;
    }

  private:
    ExecutionContext& context_;
    bool counted_;
  };

  // A call frame may add read-only authority restrictions, never remove them.
  // The previous capability is restored when the frame leaves, including on
  // exceptions, so a failed static child cannot constrain a mutable sibling.
  class ReadOnlyFrame {
  public:
    ReadOnlyFrame(ExecutionContext& context, bool requested) noexcept
      : context_(context), previous_(context.isReadOnly()) {
      context_.capability_->readOnly.store(previous_ || requested, std::memory_order_relaxed);
    }
    ReadOnlyFrame(const ReadOnlyFrame&) = delete;
    ReadOnlyFrame& operator=(const ReadOnlyFrame&) = delete;
    ~ReadOnlyFrame() { context_.capability_->readOnly.store(previous_, std::memory_order_relaxed); }
  private:
    ExecutionContext& context_;
    bool previous_;
  };

  class Builder;

  class AccountPointer;

  class AccountView;

  using EVMContracts = boost::unordered_flat_map<Hash, std::shared_ptr<Bytes>, SafeHash, SafeCompare>;

  static constexpr Bytes emptyBytes = {};

  ExecutionContext(
    Accounts& accounts, Storage& storage, Contracts& contracts, EVMContracts& evmContracts,
    int64_t blockGasLimit,  int64_t blockNumber, int64_t blockTimestamp, int64_t txIndex,
    View<Address> blockCoinbase, View<Address> txOrigin, View<Hash> blockHash, View<Hash> txHash,
    const uint256_t& chainId, const uint256_t& txGasPrice,
    StorageOccupancy* storageOccupancy = nullptr,
    std::shared_ptr<const BlockHashHistory> blockHashHistory = nullptr) :
    accounts_(accounts), storage_(storage), contracts_(contracts), evmContracts_(evmContracts),
    storageOccupancy_(storageOccupancy),
    blockGasLimit_(blockGasLimit), blockNumber_(blockNumber), blockTimestamp_(blockTimestamp), txIndex_(txIndex),
    blockCoinbase_(blockCoinbase), txOrigin_(txOrigin), blockHash_(blockHash), txHash_(txHash),
    chainId_(chainId), txGasPrice_(txGasPrice), blockHashHistory_(std::move(blockHashHistory)) {}

  ~ExecutionContext() noexcept { abort(); }

  ExecutionContext(const ExecutionContext&) = delete;

  ExecutionContext(ExecutionContext&&) = delete;

  ExecutionContext& operator=(const ExecutionContext&) = delete;

  ExecutionContext& operator=(ExecutionContext&&) = delete;

#if defined(BUILD_TESTS)
  size_t debugCreationStorageRowsExamined() const noexcept { return creationStorageRowsExamined_; }
#endif

  View<Hash> getBlockHash() const { return blockHash_; }

  Hash getAncestorBlockHash(int64_t number) const noexcept {
    return blockHashHistory_ ? blockHashHistory_->ancestor(blockNumber_, number) : Hash{};
  }

  View<Hash> getTxHash() const { return txHash_; }

  View<Address> getTxOrigin() const { return txOrigin_; }

  View<Address> getBlockCoinbase() const { return blockCoinbase_; }

  int64_t getBlockGasLimit() const { return blockGasLimit_; }

  int64_t getBlockNumber() const { return blockNumber_; }

  // Returns the native block timestamp in microseconds, the unit EVM TIMESTAMP exposes.
  int64_t getBlockTimestamp() const { return blockTimestamp_; }

  int64_t getTxIndex() const { return txIndex_; }

  const uint256_t& getTxGasPrice() const { return txGasPrice_; }

  // Preserve room for the origin's locked fee when applying body credits.
  void setTxFeeReservation(const uint256_t& amount) { txFeeReservation_ = amount; }

  const uint256_t& getChainId() const { return chainId_; }

  // The transaction's EIP-2930 access list, null when the caller supplied none.
  // Not owned: the list must outlive this context.
  void setAccessList(const std::vector<AccessListEntry>& accessList) noexcept { accessList_ = &accessList; }
  void setAccessList(std::vector<AccessListEntry>&&) = delete;
  const std::vector<AccessListEntry>* getAccessList() const noexcept { return accessList_; }

  void addEvent(Event event);

  void addEvent(std::string_view name, View<Address> address, const auto& args, bool anonymous) {
    requireMutable();
    Event event(std::string(name), events_.size(), Hash(this->getTxHash()), this->getTxIndex(), Hash(this->getBlockHash()),
      this->getBlockNumber(), Address(address), args, anonymous);

    this->addEvent(std::move(event));
  }

  void addEvent(View<Address> address, View<Bytes> data, std::vector<Hash> topics);

  bool accountExists(View<Address> accountAddress) const;

  AccountView getAccount(View<Address> accountAddress) const;

  AccountPointer createAccount(View<Address> accountAddress);

  // Reversible destruction registration distinct from native membership. The
  // record belongs to the current frame journal and is removed again by frame
  // rollback, while root finalization clears the transaction-scoped registry.
  void registerDestruction(View<Address> accountAddress);

  bool isDestructed(View<Address> accountAddress) const;

  // EIP-6780 applies after the last legacy height. The execution height is shared
  // by block processing, replay and simulation.
  bool usesEip6780() const noexcept { return blockNumber_ > ContractActivation::lastLegacyHeight; }

  void registerEvmCreation(View<Address> address);
  bool selfdestructEvmAccount(View<Address> source, View<Address> beneficiary);

  // EIP-2929 warm sets, from the first height after activation. Both calls add
  // the entry to the transaction's set and return true when it was cold. The
  // entry belongs to the current frame: a reverted frame makes it cold again.
  // The origin and the coinbase (EIP-3651) are always warm. Reads of the chain
  // state do not change, so this also works inside a static frame. An allocation
  // failure throws and leaves the set unchanged.
  bool usesAccessSets() const noexcept { return blockNumber_ > ContractActivation::lastLegacyHeight; }
  bool warmAccount(View<Address> address);
  bool warmStorage(View<Address> address, View<Hash> slot);
  void warmAccessList(); // EIP-2930: the addresses and slots the transaction lists.

  BaseContract& getContract(View<Address> contractAddress);

  const BaseContract& getContract(View<Address> contractAddress) const;

  std::shared_ptr<Bytes> checkEVMContract(const Hash& codeHash, View<Bytes> code);

  const auto& getEvents() const { return events_; }

  bool isReadOnly() const noexcept { return capability_->readOnly.load(std::memory_order_relaxed); }

  // A transient journal/retrieval failure is a native execution fault, not an
  // EVM-level revert: it must poison the whole body instead of being
  // observable as a successful TSTORE/TLOAD. The flag lives on the context so
  // every executor view sharing this transaction observes it.
  void latchTransientFault() const noexcept { transientFault_.store(true, std::memory_order_relaxed); }

  bool hasTransientFault() const noexcept { return transientFault_.load(std::memory_order_relaxed); }

  // SSTORE journal/allocation failures use the same nonthrowing whole-body
  // poison contract as transient storage. They must never cross the EVMC C ABI
  // as an ordinary EVM revert that an enclosing frame could catch.
  void latchStorageFault() const noexcept { storageFault_.store(true, std::memory_order_relaxed); }

  bool hasStorageFault() const noexcept { return storageFault_.load(std::memory_order_relaxed); }

  enum class StorageFaultPoint {
    // These deterministic seams throw before the named operation. They prove
    // pre-operation cleanup, not allocator failure inside a container or journal.
    None = 0, OriginalMap = 1, JournalPush = 2, MapAssign = 3,
    IndexInsert = 4, NativeJournalPush = 5
  };

  void armStorageFault(StorageFaultPoint point) const noexcept {
    storageFaultPoint_.store(static_cast<int>(point), std::memory_order_relaxed);
  }

  void clearStorageFaultInjection() const noexcept {
    storageFaultPoint_.store(0, std::memory_order_relaxed);
  }

  // Deterministic, test-only fault injection points. They are inert unless
  // armed and are consumed by the next matching transient operation, so a
  // regression can prove the no-partial-write and nonthrowing EVMC paths.
  enum class TransientFaultPoint { None = 0, JournalPush = 1, MapAssign = 2, Retrieve = 3 };

  void armTransientFault(TransientFaultPoint point) const noexcept {
    transientFaultPoint_.store(static_cast<int>(point), std::memory_order_relaxed);
  }

  void clearTransientFaultInjection() const noexcept {
    transientFaultPoint_.store(0, std::memory_order_relaxed);
  }

  // Native publication allocation/journal failures use the same deterministic
  // seam. Each armed point is consumed by the next matching step, so one
  // bounded regression can prove addContract's strong exception guarantee.
  enum class PublicationFaultPoint {
    None = 0, EraseRecord = 1, MissingAccount = 2, NonceJournal = 3, ContractTypeJournal = 4
  };

  void armPublicationFault(PublicationFaultPoint point) const noexcept {
    publicationFaultPoint_.store(static_cast<int>(point), std::memory_order_relaxed);
  }

  void clearPublicationFaultInjection() const noexcept {
    publicationFaultPoint_.store(0, std::memory_order_relaxed);
  }

  void requireMutable() const {
    capability_->requireMutable();
  }

  void addContract(View<Address> address, std::unique_ptr<BaseContract> contract);

  // A read-only admission view. Account membership is reported independently
  // of occupancy: a prefunded empty destination is creatable.
  struct CreationDestinationFacts {
    bool present = false;
    uint64_t nonce = 0;
    bool codePresent = false;
    ContractType contractType = ContractType::NOT_A_CONTRACT;
    bool nativeObjectPresent = false;
    bool storageOccupied = false;

    bool collision() const {
      return nonce != 0 || codePresent || contractType == ContractType::CPP ||
             nativeObjectPresent || storageOccupied;
    }
  };

  CreationDestinationFacts inspectCreationDestination(View<Address> accountAddress) const;

  void notifyNewContract(View<Address> address, BaseContract* contract);

  void transferBalance(View<Address> fromAddress, View<Address> toAddress, const uint256_t& amount);

  void store(View<Address> addr, View<Hash> slot, View<Hash> data);

  // Transaction-original SSTORE. Captures the canonical value at the first
  // touch of a slot, classifies the transition before mutation, elides writes
  // whose value is unchanged and journals every real change under the current
  // MessageDispatcher checkpoint.
  StorageStatus storeStorage(View<Address> addr, View<Hash> slot, View<Hash> data);

  Hash retrieve(View<Address> addr, View<Hash> slot) const;

  // Overwrite-capable transient write. The previous existence/value is
  // captured before mutation and the undo record is installed before the map
  // changes, so an allocation or journal failure cannot leave a partial,
  // unjournaled word behind.
  void storeTransient(View<Address> addr, View<Hash> slot, View<Hash> data);

  Hash retrieveTransient(View<Address> addr, View<Hash> slot) const;

  void commit();

  void revert();

  Checkpoint checkpoint();

private:
  friend class ContractHost;
  friend class SafeAliasRegistry;
  void applyCommit() noexcept;
  void abort() noexcept;
  template<typename Set, typename Key> bool warm(Set& set, const Key& key);

  Accounts& accounts_;
  Storage& storage_;
  Contracts& contracts_;
  EVMContracts& evmContracts_;
  // Null is the explicitly selected exact full-map fallback for standalone
  // callers. State always supplies its paired index.
  StorageOccupancy* storageOccupancy_;
  // Keep the production and test class layout identical: bdk_lib is linked
  // into the BUILD_TESTS executable but is compiled without that definition.
  mutable size_t creationStorageRowsExamined_ = 0;
  void writePersistentStorage(const StorageKey& key, const Hash& value, bool evmFault);
  void pruneStorageOccupancy() noexcept;
  void finalizeDestructions() noexcept;
  int64_t blockGasLimit_;
  int64_t blockNumber_;
  int32_t messageFrameDepth_ = 0;
  // Native BDK block time in microseconds since the Unix epoch (the same unit
  // as FinalizedBlock). EVM TIMESTAMP exposes it unchanged.
  int64_t blockTimestamp_;
  int64_t txIndex_;
  Address blockCoinbase_;
  Address txOrigin_;
  Hash blockHash_;
  Hash txHash_;
  uint256_t chainId_;
  uint256_t txGasPrice_;
  std::shared_ptr<const BlockHashHistory> blockHashHistory_;
  uint256_t txFeeReservation_ = 0;
  const std::vector<AccessListEntry>* accessList_ = nullptr;
  std::vector<Event> events_;
  TransientStorage transientStorage_;
  boost::unordered_flat_map<Address, Account*, SafeHash, SafeCompare> createdEvmAccounts_;
  DestructedAccounts destructedAccounts_;
  uint64_t destructionToken_ = 0;
  boost::unordered_flat_set<Address, SafeHash, SafeCompare> accessedAccounts_;
  boost::unordered_flat_set<StorageKey, SafeHash, SafeCompare> accessedStorage_;
  mutable std::atomic<bool> transientFault_{false};
  mutable std::atomic<int> transientFaultPoint_{0};
  OriginalStorage originalStorage_;
  mutable std::atomic<bool> storageFault_{false};
  mutable std::atomic<int> storageFaultPoint_{0};
  mutable std::atomic<int> publicationFaultPoint_{0};

  bool consumeStorageFault(StorageFaultPoint point) const noexcept {
    int expected = static_cast<int>(point);
    return storageFaultPoint_.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
  }

  bool consumeTransientFault(TransientFaultPoint point) const noexcept {
    int expected = static_cast<int>(point);
    return transientFaultPoint_.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
  }

  bool consumePublicationFault(PublicationFaultPoint point) const noexcept {
    int expected = static_cast<int>(point);
    return publicationFaultPoint_.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
  }

  std::stack<transactional::AnyTransactional> transactions_;
  std::shared_ptr<ExecutionCapabilityState> capability_ = std::make_shared<ExecutionCapabilityState>();
};

class ExecutionContext::AccountView {
public:
  explicit AccountView(const Account* account) : account_(account) {}

  const uint256_t& getBalance() const;

  uint64_t getNonce() const;

  View<Hash> getCodeHash() const;

  View<Bytes> getCode() const;

  ContractType getContractType() const;

private:
  const Account& account() const;

  const Account* account_;
};

class ExecutionContext::AccountPointer {
public:
  AccountPointer(Account& account, ExecutionContext& context);

  const uint256_t& getBalance() const;

  uint64_t getNonce() const;

  View<Hash> getCodeHash() const;

  View<Bytes> getCode() const;

  ContractType getContractType() const;

  void setBalance(const uint256_t& amount);

  void setNonce(uint64_t nonce);

  void setCode(std::shared_ptr<Bytes> code, const Hash& codeHash);

  void setContractType(ContractType type);

private:
  Account& account_;
  ExecutionContext& context_;
};

class ExecutionContext::Checkpoint {
public:
  explicit Checkpoint(std::stack<transactional::AnyTransactional>& transactions);

  Checkpoint(const Checkpoint&) = delete;
  Checkpoint(Checkpoint&&) noexcept = delete;
  Checkpoint& operator=(const Checkpoint&) = delete;
  Checkpoint& operator=(Checkpoint&&) noexcept = delete;

  ~Checkpoint() noexcept { revert(); }

  void commit() noexcept;

  void revert() noexcept;

private:
  std::stack<transactional::AnyTransactional>* transactions_;
  size_t checkpoint_;
};

class ExecutionContext::Builder {
public:

  Builder() {}

  Builder& storage(ExecutionContext::Storage& storage) { storage_ = &storage; hasStorage_ = true; return *this; }

  Builder& storageOccupancy(ExecutionContext::StorageOccupancy& occupancy) { storageOccupancy_ = &occupancy; return *this; }

  Builder& accounts(ExecutionContext::Accounts& accounts) { accounts_ = &accounts; hasAccounts_ = true; return *this; }

  Builder& contracts(ExecutionContext::Contracts& contracts) { contracts_ = &contracts; hasContracts_ = true; return *this; }

  Builder& evmContracts(ExecutionContext::EVMContracts& evmContracts) { evmContracts_ = &evmContracts; hasEVMContracts_ = true; return *this; }

  Builder& blockHash(View<Hash> blockHash) { blockHash_ = Hash(blockHash); hasBlockHash_ = true; return *this; }

  Builder& blockHashHistory(std::shared_ptr<const BlockHashHistory> history) {
    blockHashHistory_ = std::move(history); return *this;
  }

  Builder& txHash(View<Hash> txHash) { txHash_ = Hash(txHash); hasTxHash_ = true; return *this; }

  Builder& txOrigin(View<Address> txOrigin) { txOrigin_ = Address(txOrigin); hasTxOrigin_ = true; return *this; }

  Builder& blockCoinbase(View<Address> blockCoinbase) { blockCoinbase_ = Address(blockCoinbase); hasBlockCoinbase_ = true; return *this; }

  Builder& txIndex(int64_t txIndex) { txIndex_ = txIndex; hasTxIndex_ = true; return *this; }

  Builder& blockNumber(int64_t blockNumber) { blockNumber_ = blockNumber; hasBlockNumber_ = true; return *this; }

  Builder& blockTimestamp(int64_t blockTimestamp) { blockTimestamp_ = blockTimestamp; hasBlockTimestamp_ = true; return *this; }

  Builder& blockGasLimit(int64_t blockGasLimit) { blockGasLimit_ = blockGasLimit; hasBlockGasLimit_ = true; return *this; }

  Builder& txGasPrice(const uint256_t& txGasPrice) { txGasPrice_ = txGasPrice; hasTxGasPrice_ = true; return *this; }

  Builder& chainId(const uint256_t& chainId) { chainId_ = chainId; hasChainId_ = true; return *this; }

  ExecutionContext build() {
    validate();
    return ExecutionContext(
      *accounts_, *storage_, *contracts_, *evmContracts_, blockGasLimit_, blockNumber_, blockTimestamp_, txIndex_,
      blockCoinbase_, txOrigin_, blockHash_, txHash_, chainId_, txGasPrice_, storageOccupancy_, blockHashHistory_);
  }

  std::unique_ptr<ExecutionContext> buildPtr() {
    validate();
    return std::make_unique<ExecutionContext>(
      *accounts_, *storage_, *contracts_, *evmContracts_, blockGasLimit_, blockNumber_, blockTimestamp_, txIndex_,
      blockCoinbase_, txOrigin_, blockHash_, txHash_, chainId_, txGasPrice_, storageOccupancy_, blockHashHistory_);
  }

private:
  // Presence is tracked independently of value so an explicitly supplied zero
  // (or default-constructed address/hash/container) is accepted. Validation is
  // the single deterministic gate shared by build() and buildPtr() and runs
  // before any dereference, allocation, journaling or mutation.
  void validate() const {
    requirePresent(hasAccounts_, "accounts");
    requirePresent(hasStorage_, "storage");
    requirePresent(hasContracts_, "contracts");
    requirePresent(hasEVMContracts_, "evmContracts");
    requirePresent(hasBlockGasLimit_, "blockGasLimit");
    requirePresent(hasBlockNumber_, "blockNumber");
    requirePresent(hasBlockTimestamp_, "blockTimestamp");
    requirePresent(hasTxIndex_, "txIndex");
    requirePresent(hasBlockCoinbase_, "blockCoinbase");
    requirePresent(hasTxOrigin_, "txOrigin");
    requirePresent(hasBlockHash_, "blockHash");
    requirePresent(hasTxHash_, "txHash");
    requirePresent(hasChainId_, "chainId");
    requirePresent(hasTxGasPrice_, "txGasPrice");
    if (blockHashHistory_) {
      const auto tip = blockHashHistory_->tip();
      blockHashHistory_->validate(tip);
      if (blockNumber_ < 0 || (uint64_t(blockNumber_) != tip && uint64_t(blockNumber_) != tip + 1)) {
        throw DynamicException("ExecutionContext::Builder: BLOCKHASH history does not match execution height");
      }
    }
  }

  static void requirePresent(bool present, const char* field) {
    if (!present) {
      throw DynamicException("ExecutionContext::Builder: missing required field '", field, "'");
    }
  }

  ExecutionContext::Accounts* accounts_ = nullptr;
  ExecutionContext::Storage* storage_ = nullptr;
  ExecutionContext::StorageOccupancy* storageOccupancy_ = nullptr;
  ExecutionContext::Contracts* contracts_ = nullptr;
  ExecutionContext::EVMContracts* evmContracts_ = nullptr;
  int64_t blockGasLimit_ = 0;
  int64_t blockNumber_ = 0;
  int64_t blockTimestamp_ = 0;
  int64_t txIndex_ = 0;
  Address blockCoinbase_;
  Address txOrigin_;
  Hash blockHash_;
  Hash txHash_;
  uint256_t chainId_;
  uint256_t txGasPrice_;
  std::shared_ptr<const BlockHashHistory> blockHashHistory_;
  bool hasAccounts_ = false;
  bool hasStorage_ = false;
  bool hasContracts_ = false;
  bool hasEVMContracts_ = false;
  bool hasBlockGasLimit_ = false;
  bool hasBlockNumber_ = false;
  bool hasBlockTimestamp_ = false;
  bool hasTxIndex_ = false;
  bool hasBlockCoinbase_ = false;
  bool hasTxOrigin_ = false;
  bool hasBlockHash_ = false;
  bool hasTxHash_ = false;
  bool hasChainId_ = false;
  bool hasTxGasPrice_ = false;
};

#endif // BDK_EXECUTIONCONTEXT_H
