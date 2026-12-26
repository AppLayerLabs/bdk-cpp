#include "executioncontext.h"
#include "utils/tx.h"

#include <new>
#include <limits>
#include <stdexcept>

ExecutionContext::StorageOccupancy ExecutionContext::buildStorageOccupancy(const Storage& storage) {
  StorageOccupancy result;
  for (const auto& [key, value] : storage) {
    if (value == Hash{}) {
      result.zeroRows.insert(key);
      continue;
    }
    auto [it, inserted] = result.nonzero.try_emplace(key.first, 0);
    if (it->second == std::numeric_limits<size_t>::max()) {
      throw std::overflow_error("persistent storage occupancy overflow");
    }
    ++it->second;
  }
  return result;
}

void ExecutionContext::addEvent(Event event) {
  requireMutable();
  transactional::AnyTransactional emplaceTransaction(transactional::emplaceBack(events_, std::move(event)));
  transactions_.push(std::move(emplaceTransaction));
}

void ExecutionContext::addEvent(View<Address> address, View<Bytes> data, std::vector<Hash> topics) {
  // An EVM log without topics has no signature topic, which is what anonymous means.
  const bool anonymous = topics.empty();
  this->addEvent(Event(events_.size(), txHash_, txIndex_, blockHash_, blockNumber_, Address(address), Bytes(data), std::move(topics), anonymous));
}


ExecutionContext::AccountView ExecutionContext::getAccount(View<Address> accountAddress) const {
  const auto it = accounts_.find(accountAddress);
  return AccountView(it == accounts_.end() ? nullptr : it->second.get());
}

ExecutionContext::AccountPointer ExecutionContext::createAccount(View<Address> accountAddress) {
  requireMutable();
  if (consumePublicationFault(PublicationFaultPoint::MissingAccount)) {
    throw std::bad_alloc();
  }
  const Address address(accountAddress);
  const auto [it, inserted] = accounts_.try_emplace(address);
  if (inserted) {
    // Typed account-insertion journal: remember the exact account object this
    // operation installed. Rollback must remove that object only, never a
    // later occupant of the same address.
    Account* const insertedAccount = &*it->second;
    try {
      // Field undo records are pushed afterwards, so rollback restores fields
      // before removing a newly created account.
      auto undo = transactional::BasicTransactional(accounts_, [address = Address(address), insertedAccount](auto& accounts) noexcept {
        const auto current = accounts.find(address);
        if (current != accounts.end() && &*current->second == insertedAccount) {
          accounts.erase(current);
        }
      });
      transactions_.push(transactional::AnyTransactional(std::move(undo)));
    } catch (...) {
      // Constructing or pushing the undo record can allocate. Its temporary
      // may already have erased the entry; erase only this insertion.
      const auto current = accounts_.find(address);
      if (current != accounts_.end() && &*current->second == insertedAccount) {
        accounts_.erase(current);
      }
      throw;
    }
  }
  return AccountPointer(*it->second, *this);
}

BaseContract& ExecutionContext::getContract(View<Address> contractAddress) {
  const auto it = contracts_.find(contractAddress);

  if (it == contracts_.end()) {
    throw DynamicException("contract not found");
  }

  if (it->second == nullptr) {
    throw DynamicException("not a C++ contract");
  }

  it->second->bindExecutionCapability(capability_);
  return *it->second;
}

const BaseContract& ExecutionContext::getContract(View<Address> contractAddress) const {
  const auto it = contracts_.find(contractAddress);

  if (it == contracts_.end()) {
    throw DynamicException("contract not found");
  }

  if (it->second == nullptr) {
    throw DynamicException("not a C++ contract");
  }

  it->second->bindExecutionCapability(capability_);
  return *it->second;
}

std::shared_ptr<Bytes> ExecutionContext::checkEVMContract(const Hash& codeHash, View<Bytes> code) {
  requireMutable();
  const auto itContract = evmContracts_.find(codeHash);
  if (itContract == evmContracts_.end()) {
    auto itInsert = this->evmContracts_.emplace(codeHash, std::make_shared<Bytes>(code));
    // Typed code-cache insertion journal: remember the exact cached object so
    // rollback cannot erase a later entry installed for the same hash.
    Bytes* const insertedCode = itInsert.first->second.get();
    // As it is the first contract with this code hash, we need
    // to add a transaction to delete it from the map in case of revert
    transactions_.push(transactional::AnyTransactional(transactional::BasicTransactional(evmContracts_, [codeHash = Hash(codeHash), insertedCode] (auto& evmContracts) noexcept {
      const auto current = evmContracts.find(codeHash);
      if (current != evmContracts.end() && current->second.get() == insertedCode) {
        evmContracts.erase(current);
      }
    })));
    return itInsert.first->second;
  }
  return itContract->second;
}

bool ExecutionContext::accountExists(View<Address> accountAddress) const {
  return accounts_.contains(accountAddress);
}

ExecutionContext::CreationDestinationFacts ExecutionContext::inspectCreationDestination(
    View<Address> accountAddress) const {
  CreationDestinationFacts facts;
  const auto account = accounts_.find(accountAddress);
  if (account != accounts_.end()) {
    const Account& current = *account->second;
    facts.present = true;
    facts.nonce = current.nonce;
    facts.codePresent = current.code != nullptr && !current.code->empty();
    facts.contractType = current.contractType;
  }
  facts.nativeObjectPresent = contracts_.contains(accountAddress);

  const Address address(accountAddress);
  if (storageOccupancy_ != nullptr) {
    // Expected O(1) unordered lookup, with collision-dependent worst case.
    const auto& nonzero = storageOccupancy_->nonzero;
    const auto it = nonzero.find(address);
    facts.storageOccupied = it != nonzero.end() && it->second != 0;
  } else {
    // Explicit exact O(global rows) fallback for standalone map callers.
    for (const auto& [key, value] : storage_) {
      ++creationStorageRowsExamined_;
      if (key.first == address && value != Hash{}) {
        facts.storageOccupied = true;
        break;
      }
    }
  }
  return facts;
}

void ExecutionContext::registerDestruction(View<Address> accountAddress) {
  requireMutable();
  const Address address(accountAddress);
  const auto iterator = destructedAccounts_.find(address);
  const bool existed = iterator != destructedAccounts_.end();
  const uint64_t previous = existed ? iterator->second : 0;
  const uint64_t token = ++destructionToken_;

  // Install the identity-scoped undo record before mutating. A later
  // registration of the same address carries a different token, so rolling
  // back this earlier registration leaves that later registration in place.
  auto undo = transactional::BasicTransactional(destructedAccounts_,
    [address = Address(address), existed, previous, token](DestructedAccounts& destructed) noexcept {
      const auto current = destructed.find(address);
      if (current == destructed.end() || current->second != token) return;
      if (existed) {
        current->second = previous;
      } else {
        destructed.erase(current);
      }
    });
  transactions_.push(transactional::AnyTransactional(std::move(undo)));

  try {
    destructedAccounts_.insert_or_assign(address, token);
  } catch (...) {
    // The registration did not land; discard the now-unused record so a later
    // checkpoint cannot revert an unrelated registration.
    transactions_.pop();
    throw;
  }
}

bool ExecutionContext::isDestructed(View<Address> accountAddress) const {
  return destructedAccounts_.contains(accountAddress);
}

void ExecutionContext::registerEvmCreation(View<Address> address) {
  if (!usesEip6780()) return;
  requireMutable();
  const auto account = accounts_.find(address);
  if (account == accounts_.end()) throw std::logic_error("EVM creation has no prepared account");
  auto [undo, inserted] = transactional::emplace(createdEvmAccounts_, Address(address), account->second.get());
  if (!inserted) throw std::logic_error("EVM creation is already registered");
  transactions_.push(transactional::AnyTransactional(std::move(undo)));
}

bool ExecutionContext::selfdestructEvmAccount(View<Address> source, View<Address> beneficiary) {
  if (!usesEip6780()) return false;
  requireMutable();
  const auto account = accounts_.find(source);
  if (account == accounts_.end() || account->second->contractType == ContractType::CPP || contracts_.contains(source)) {
    return false;
  }
  const auto creation = createdEvmAccounts_.find(source);
  const bool createdHere = creation != createdEvmAccounts_.end() && creation->second == account->second.get();
  if (!createdHere && account->second->contractType != ContractType::EVM) return false;

  auto checkpoint = this->checkpoint();
  const bool firstRegistration = createdHere && !isDestructed(source);
  if (firstRegistration) registerDestruction(source);
  const uint256_t balance = account->second->balance;
  if (source == beneficiary) {
    if (createdHere && balance != 0) AccountPointer(*account->second, *this).setBalance(0);
  } else {
    if (balance > std::numeric_limits<uint256_t>::max() - getAccount(beneficiary).getBalance()) {
      throw std::overflow_error("SELFDESTRUCT beneficiary balance overflow");
    }
    transferBalance(source, beneficiary, balance);
  }
  checkpoint.commit();
  return firstRegistration;
}

template<typename Set, typename Key>
bool ExecutionContext::warm(Set& set, const Key& key) {
  if (!set.insert(key).second) return false;
  // If the journal push throws, the undo record itself removes the entry.
  auto undo = transactional::BasicTransactional(set,
    [key = Key(key)](Set& accessed) noexcept { accessed.erase(key); });
  transactions_.push(transactional::AnyTransactional(std::move(undo)));
  return true;
}

bool ExecutionContext::warmAccount(View<Address> address) {
  if (!usesAccessSets() || address == txOrigin_ || address == blockCoinbase_) return false;
  return warm(accessedAccounts_, Address(address));
}

bool ExecutionContext::warmStorage(View<Address> address, View<Hash> slot) {
  if (!usesAccessSets()) return false;
  return warm(accessedStorage_, StorageKey(address, slot));
}

void ExecutionContext::warmAccessList() {
  if (!usesAccessSets() || accessList_ == nullptr) return;
  for (const auto& entry : *accessList_) {
    warmAccount(entry.address);
    for (const auto& key : entry.storageKeys) warmStorage(entry.address, Hash(key));
  }
}

void ExecutionContext::finalizeDestructions() noexcept {
  if (destructedAccounts_.empty() || createdEvmAccounts_.empty()) return;

  // Creation admission excludes existing nonzero words. The touched-slot map
  // covers transaction writes, while the zero-row index covers any untouched
  // materialized zeros that existed before this account was created.
  const auto eligible = [this](const Address& address) {
    const auto created = createdEvmAccounts_.find(address);
    const auto account = accounts_.find(address);
    return created != createdEvmAccounts_.end() && account != accounts_.end() &&
           created->second == account->second.get() && account->second->contractType != ContractType::CPP &&
           !contracts_.contains(address);
  };
  if (storageOccupancy_ != nullptr) {
    for (const auto& [key, original] : originalStorage_) {
      if (destructedAccounts_.contains(key.first) && eligible(key.first)) storage_.erase(key);
    }
  } else {
    // Standalone contexts have no paired index. Sweep once for all eligible
    // identities so their physical cleanup matches State's indexed path.
    for (auto it = storage_.begin(); it != storage_.end();) {
      const auto& address = it->first.first;
      if (destructedAccounts_.contains(address) && eligible(address)) {
        storage_.erase(it++);
      } else {
        ++it;
      }
    }
  }
  for (const auto& [address, token] : destructedAccounts_) {
    if (!eligible(address)) continue;
    const auto account = accounts_.find(address);
    const bool hasCode = account->second->code != nullptr;
    const Hash codeHash = account->second->codeHash;
    accounts_.erase(account);
    if (storageOccupancy_ != nullptr) {
      auto& zeroRows = storageOccupancy_->zeroRows;
      auto row = zeroRows.lower_bound(StorageKey(address, Hash{}));
      while (row != zeroRows.end() && row->first == address) {
        storage_.erase(*row);
        row = zeroRows.erase(row);
      }
      storageOccupancy_->nonzero.erase(address);
    }
    if (hasCode) {
      const auto code = evmContracts_.find(codeHash);
      if (code != evmContracts_.end() && code->second.use_count() == 1) evmContracts_.erase(code);
    }
  }
}

void ExecutionContext::addContract(View<Address> address, std::unique_ptr<BaseContract> contract) {
  requireMutable();
  auto checkpoint = this->checkpoint();
  if (contract == nullptr) {
    throw DynamicException("attempt to insert null contract");
  }
  warmAccount(address); // EIP-2929: a created address is warm.

  const auto [iterator, inserted] = contracts_.emplace(address, std::move(contract));

  if (!inserted) {
    throw DynamicException("contract already exists");
  }

  // Typed native-object insertion journal: remember the exact object this
  // publication installed so no fallback path can erase a later occupant.
  BaseContract* const insertedContract = iterator->second.get();

  // Queue the self-cleaning erase record immediately after publication, before
  // capability binding, account lookup or any field-journal allocation. The
  // record is identity-scoped, so it never destroys a later occupant.
  try {
    notifyNewContract(iterator->first, insertedContract);
  } catch (...) {
    // The record is either fully queued or already rolled itself back; this
    // fallback covers an installation failure before any record is live.
    const auto it = contracts_.find(address);
    if (it != contracts_.end() && it->second.get() == insertedContract) {
      contracts_.erase(it);
    }
    throw;
  }

  iterator->second->bindExecutionCapability(capability_);

  auto account = createAccount(address);
  // Admission allows an empty prefunded account with stale empty-code
  // metadata. A published native identity must have no EVM code binding.
  account.setCode(nullptr, Hash{});
  account.setNonce(1);
  account.setContractType(ContractType::CPP);
  checkpoint.commit();
}

void ExecutionContext::notifyNewContract(View<Address> address, BaseContract* contract) {
  requireMutable();
  if (consumePublicationFault(PublicationFaultPoint::EraseRecord)) {
    throw std::bad_alloc();
  }

  const Address contractAddress(address);
  auto undo = transactional::BasicTransactional(contracts_, [contractAddress = Address(contractAddress), contract] (auto& contracts) noexcept {
    const auto it = contracts.find(contractAddress);
    // Erase only the object this record was installed for. A later occupant of
    // the same address must survive the rollback of the earlier publication.
    if (it != contracts.end() && it->second.get() == contract) {
      contracts.erase(it);
    }
  });
  transactions_.push(transactional::AnyTransactional(std::move(undo)));
}

void ExecutionContext::transferBalance(View<Address> fromAddress, View<Address> toAddress, const uint256_t& amount) {
  if (amount != 0) requireMutable();
  // The caller may pass a reference to an account's balance. Preserve the
  // requested value before changing that balance or constructing a recipient.
  const uint256_t value = amount;
  const uint256_t senderBalance = getAccount(fromAddress).getBalance();

  if (senderBalance < value) {
    throw DynamicException("ExecutionContext::transferBalance(): insufficient funds");
  }

  if (value == 0 || fromAddress == toAddress) {
    return;
  }

  auto sender = createAccount(fromAddress);
  auto recipient = createAccount(toAddress);
  sender.setBalance(senderBalance - value);
  recipient.setBalance(recipient.getBalance() + value);
}

namespace {
ExecutionContext::StorageStatus classifyStorageStatus(const Hash& original, const Hash& current, const Hash& value) {
  using Status = ExecutionContext::StorageStatus;
  if (current == value) {
    // Unchanged and already-dirty no-op writes carry no gas or journal effect.
    return Status::Assigned;
  }
  if (original == current) {
    if (original == Hash()) return Status::Added;
    if (value == Hash()) return Status::Deleted;
    return Status::Modified;
  }
  if (original == Hash()) {
    return (value == Hash()) ? Status::AddedDeleted : Status::Assigned;
  }
  if (current == Hash()) {
    return (value == original) ? Status::DeletedRestored : Status::DeletedAdded;
  }
  if (value == Hash()) return Status::ModifiedDeleted;
  if (value == original) return Status::ModifiedRestored;
  return Status::Assigned;
}
}

void ExecutionContext::store(View<Address> addr, View<Hash> slot, View<Hash> data) {
  requireMutable();
  const StorageKey key(addr, slot);
  originalStorage_.try_emplace(key, retrieve(addr, slot));
  writePersistentStorage(key, Hash(data), false);
}

void ExecutionContext::writePersistentStorage(const StorageKey& key, const Hash& value, bool evmFault) {
  const auto previousIt = storage_.find(key);
  const bool existed = previousIt != storage_.end();
  const Hash previous = existed ? previousIt->second : Hash{};
  // Native writes historically materialize an absent zero row, which snapshot
  // output retains. SSTORE's same-value path returns before this helper.
  if (previous == value && (existed || evmFault)) return;

  size_t previousCount = 0;
  const bool transition = (previous == Hash{}) != (value == Hash{});
  if (storageOccupancy_ != nullptr && (transition || !existed)) {
    if (consumeStorageFault(StorageFaultPoint::IndexInsert)) {
      throw std::bad_alloc();
    }
    if (transition) {
      auto [it, inserted] = storageOccupancy_->nonzero.try_emplace(key.first, 0);
      previousCount = it->second;
      if (previous == Hash{} && previousCount == std::numeric_limits<size_t>::max()) {
        throw std::overflow_error("persistent storage occupancy overflow");
      }
      if (value == Hash{} && previousCount == 0) {
        throw std::logic_error("persistent storage occupancy underflow");
      }
    }
    // Keep a possibly stale zero-row entry until root cleanup. A nested undo
    // can then restore a zero value without allocating in the index.
    if (value == Hash{}) {
      storageOccupancy_->zeroRows.insert(key);
    }
  }

  // Undo is installed before either mutation. Its temporary may be destroyed
  // if journal allocation fails; restoring the same previous value/count is
  // harmless. Existing words are restored by assignment, new rows by erase.
  auto undo = transactional::BasicTransactional(storage_,
    [this, key = StorageKey(key), existed, previous = Hash(previous), transition, previousCount](Storage& storage) noexcept {
      if (existed) {
        const auto it = storage.find(key);
        if (it != storage.end()) it->second = previous;
      } else {
        storage.erase(key);
      }
      if (storageOccupancy_ != nullptr && transition) {
        auto& nonzero = storageOccupancy_->nonzero;
        const auto it = nonzero.find(key.first);
        if (it != nonzero.end()) it->second = previousCount;
      }
    });
  if (!evmFault && consumeStorageFault(StorageFaultPoint::NativeJournalPush)) {
    throw std::bad_alloc();
  }
  transactions_.push(transactional::AnyTransactional(std::move(undo)));

  try {
    if (evmFault && consumeStorageFault(StorageFaultPoint::MapAssign)) {
      throw std::bad_alloc();
    }
    storage_.insert_or_assign(key, value);
    if (storageOccupancy_ != nullptr && transition) {
      const auto it = storageOccupancy_->nonzero.find(key.first);
      it->second = value == Hash{} ? previousCount - 1 : previousCount + 1;
    }
  } catch (...) {
    transactions_.pop();
    throw;
  }
}

void ExecutionContext::pruneStorageOccupancy() noexcept {
  if (storageOccupancy_ == nullptr) return;
  auto& [nonzero, zeroRows] = *storageOccupancy_;
  for (const auto& [key, original] : originalStorage_) {
    const auto count = nonzero.find(key.first);
    if (count != nonzero.end() && count->second == 0) {
      nonzero.erase(count);
    }
    if (!zeroRows.empty()) {
      const auto slot = storage_.find(key);
      if (slot == storage_.end() || slot->second != Hash{}) zeroRows.erase(key);
    }
  }
}

ExecutionContext::StorageStatus ExecutionContext::storeStorage(View<Address> addr, View<Hash> slot, View<Hash> data) {
  requireMutable();
  const StorageKey key(addr, slot);
  const Hash value(data);
  const Hash current = retrieve(addr, slot);

  // Capture the canonical original before any mutation. A failed allocation
  // leaves both storage and the original map untouched.
  if (consumeStorageFault(StorageFaultPoint::OriginalMap)) {
    throw std::bad_alloc();
  }
  originalStorage_.try_emplace(key, current);
  const auto originalIterator = originalStorage_.find(key);
  const StorageStatus status = classifyStorageStatus(originalIterator->second, current, value);

  // No physical or journal mutation for a write that cannot change state.
  if (current == value) return status;

  if (consumeStorageFault(StorageFaultPoint::JournalPush)) {
    throw std::bad_alloc();
  }

  writePersistentStorage(key, value, true);
  return status;
}

Hash ExecutionContext::retrieve(View<Address> addr, View<Hash> slot) const {
  const auto iterator = storage_.find(StorageKeyView(addr, slot));
  return (iterator == storage_.end()) ? Hash() : iterator->second;
}

void ExecutionContext::storeTransient(View<Address> addr, View<Hash> slot, View<Hash> data) {
  requireMutable();
  const StorageKey key(addr, slot);
  const Hash value(data);

  // Test-only deterministic fault: fail before the journal record is created,
  // leaving the map exactly as it was.
  if (consumeTransientFault(TransientFaultPoint::JournalPush)) {
    throw std::bad_alloc();
  }

  const auto iterator = transientStorage_.find(key);
  const bool existed = iterator != transientStorage_.end();
  const Hash previous = existed ? iterator->second : Hash();

  // Install the undo record before mutating. If either the journal entry or
  // the map assignment throws, the map is still at its previous value and no
  // partial successful write can be observed or reported by the EVMC layer.
  auto undo = transactional::BasicTransactional(transientStorage_,
    [key = StorageKey(key), existed, previous = Hash(previous)](TransientStorage& transient) noexcept {
      if (existed) {
        const auto current = transient.find(key);
        if (current != transient.end()) current->second = previous;
      } else {
        transient.erase(key);
      }
    });
  transactions_.push(transactional::AnyTransactional(std::move(undo)));

  try {
    // Test-only deterministic fault: the undo record is already installed, so
    // the catch below discards it and the previous word remains observable.
    if (consumeTransientFault(TransientFaultPoint::MapAssign)) {
      throw std::bad_alloc();
    }
    transientStorage_.insert_or_assign(key, value);
  } catch (...) {
    // The write did not land; discard the now-unused undo record so a later
    // checkpoint cannot roll back an unrelated successful write.
    transactions_.pop();
    throw;
  }
}

Hash ExecutionContext::retrieveTransient(View<Address> addr, View<Hash> slot) const {
  if (consumeTransientFault(TransientFaultPoint::Retrieve)) {
    throw std::bad_alloc();
  }
  const auto iterator = transientStorage_.find(StorageKeyView(addr, slot));
  return (iterator == transientStorage_.end()) ? Hash() : iterator->second;
}

void ExecutionContext::commit() {
  requireMutable();
  applyCommit();
}

void ExecutionContext::applyCommit() noexcept {
  while (!transactions_.empty()) {
    transactions_.top().commit();
    transactions_.pop();
  }
  finalizeDestructions();
  pruneStorageOccupancy();
  events_.clear();
  // Root finalization: transient words must not survive into another
  // transaction or a reused execution context.
  transientStorage_.clear();
  transientFault_.store(false, std::memory_order_relaxed);
  clearTransientFaultInjection();
  // Transaction-original SSTORE metadata must not leak into the next
  // transaction or a reused execution context.
  originalStorage_.clear();
  storageFault_.store(false, std::memory_order_relaxed);
  clearStorageFaultInjection();
  // Destructions are transaction-scoped: root finalization drops both the
  // registry and its token sequence so nothing survives into a later
  // transaction or a reused context.
  destructedAccounts_.clear();
  createdEvmAccounts_.clear();
  accessedAccounts_.clear();
  accessedStorage_.clear();
  destructionToken_ = 0;
}

void ExecutionContext::revert() {
  requireMutable();
  abort();
}

void ExecutionContext::abort() noexcept {
  while (!transactions_.empty()) {
    transactions_.pop(); // transactions revert on destructor (by default)
  }
  pruneStorageOccupancy();
  events_.clear();
  // Even if a journal record was missing or the map was populated outside the
  // journal, a failed root finalization leaves no transient state behind.
  transientStorage_.clear();
  transientFault_.store(false, std::memory_order_relaxed);
  clearTransientFaultInjection();
  originalStorage_.clear();
  storageFault_.store(false, std::memory_order_relaxed);
  clearStorageFaultInjection();
  // A poisoned root abort must not leave a destruction registration behind.
  destructedAccounts_.clear();
  createdEvmAccounts_.clear();
  accessedAccounts_.clear();
  accessedStorage_.clear();
  destructionToken_ = 0;
}

ExecutionContext::Checkpoint ExecutionContext::checkpoint() {
  return ExecutionContext::Checkpoint(transactions_);
}

const Account& ExecutionContext::AccountView::account() const {
  static const Account empty;
  return account_ == nullptr ? empty : *account_;
}

const uint256_t& ExecutionContext::AccountView::getBalance() const {
  return account().balance;
}

uint64_t ExecutionContext::AccountView::getNonce() const {
  return account().nonce;
}

View<Hash> ExecutionContext::AccountView::getCodeHash() const {
  return account().codeHash;
}

View<Bytes> ExecutionContext::AccountView::getCode() const {
  const auto& code = account().code;
  return code == nullptr ? ExecutionContext::emptyBytes : *code;
}

ContractType ExecutionContext::AccountView::getContractType() const {
  return account().contractType;
}

ExecutionContext::AccountPointer::AccountPointer(Account& account, ExecutionContext& context)
  : account_(account), context_(context) {}

const uint256_t& ExecutionContext::AccountPointer::getBalance() const{
  return account_.balance;
}

uint64_t ExecutionContext::AccountPointer::getNonce() const {
  return account_.nonce;
}

View<Hash> ExecutionContext::AccountPointer::getCodeHash() const {
  return account_.codeHash;
}

View<Bytes> ExecutionContext::AccountPointer::getCode() const {
  if (this->account_.code == nullptr) {
    return ExecutionContext::emptyBytes;
  }
  return *account_.code;
}

ContractType ExecutionContext::AccountPointer::getContractType() const {
  return account_.contractType;
}

void ExecutionContext::AccountPointer::setBalance(const uint256_t& amount) {
  context_.requireMutable();
  if (context_.txFeeReservation_ != 0) {
    const auto origin = context_.accounts_.find(context_.txOrigin_);
    if (origin != context_.accounts_.end() && origin->second.get() == &account_ &&
        amount > std::numeric_limits<uint256_t>::max() - context_.txFeeReservation_) {
      throw std::overflow_error("Origin balance exceeds range including reserved transaction fee");
    }
  }
  context_.transactions_.push(transactional::AnyTransactional(transactional::copy(account_.balance)));
  account_.balance = amount;
}

void ExecutionContext::AccountPointer::setNonce(uint64_t nonce) {
  context_.requireMutable();
  if (context_.consumePublicationFault(ExecutionContext::PublicationFaultPoint::NonceJournal)) {
    throw std::bad_alloc();
  }
  context_.transactions_.push(transactional::AnyTransactional(transactional::copy(account_.nonce)));
  account_.nonce = nonce;
}

void ExecutionContext::AccountPointer::setCode(std::shared_ptr<Bytes> code, const Hash& codeHash) {
  context_.requireMutable();
  context_.transactions_.push(transactional::AnyTransactional(transactional::copy(account_.codeHash)));
  context_.transactions_.push(transactional::AnyTransactional(transactional::copy(account_.code)));
  account_.codeHash = codeHash;
  account_.code = std::move(code);
}

void ExecutionContext::AccountPointer::setContractType(ContractType type) {
  context_.requireMutable();
  if (context_.consumePublicationFault(ExecutionContext::PublicationFaultPoint::ContractTypeJournal)) {
    throw std::bad_alloc();
  }
  context_.transactions_.push(transactional::AnyTransactional(transactional::copy(account_.contractType)));
  account_.contractType = type;
}

ExecutionContext::Checkpoint::Checkpoint(std::stack<transactional::AnyTransactional>& transactions)
  : transactions_(&transactions), checkpoint_(transactions.size()) {}

void ExecutionContext::Checkpoint::commit() noexcept {
  transactions_ = nullptr;
}

void ExecutionContext::Checkpoint::revert() noexcept {
  if (transactions_ == nullptr)
    return;
  
  while (transactions_->size() > checkpoint_)
    transactions_->pop();

  transactions_ = nullptr;
}

void ExecutionContext::BlockHashHistory::validate(uint64_t height) const {
  if (height > uint64_t(std::numeric_limits<int64_t>::max()) || baseHeight > height ||
      blocks.size() != std::min<uint64_t>(height - baseHeight, 257)) {
    throw DynamicException("Incomplete BLOCKHASH history");
  }
  uint64_t expected = height - blocks.size();
  for (const auto& [number, hash] : blocks) {
    if (number == 0 || number != ++expected) {
      throw DynamicException("Invalid or discontinuous BLOCKHASH history");
    }
  }
}

Hash ExecutionContext::BlockHashHistory::ancestor(int64_t current, int64_t requested) const noexcept {
  if (requested <= 0 || current <= requested || current - requested > 256 ||
      uint64_t(requested) <= baseHeight || blocks.empty()) return Hash{};
  const uint64_t number = uint64_t(requested);
  if (number < blocks.front().first || number > blocks.back().first) return Hash{};
  return blocks[size_t(number - blocks.front().first)].second;
}
