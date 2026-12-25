/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "systemcontract.h"

#include "../../utils/strconv.h"
#include "../costs.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  // Canonical, versioned encoding of the delegations_ nested relation.
  // A record key is "v1_" + delegator (20) + validator (33); a record value is
  // the fixed-width 8-byte big-endian vote count. One manifest row carries the
  // record count (8-byte big-endian) followed by the digest of every sorted
  // record. The composite key keeps distinct (delegator, validator) pairs from
  // collapsing into a single row on disk.
  constexpr std::string_view RELATION_MANIFEST_KEY = "v1_manifest_";
  constexpr size_t RELATION_RECORD_KEY_WIDTH = 56;  // 3 + 20 + 33
  constexpr size_t RELATION_RECORD_VALUE_WIDTH = 8;
  constexpr size_t RELATION_MANIFEST_VALUE_WIDTH = 40;  // 8 + 32

  bool isManifestRelationKey(const Bytes& key) {
    return key.size() == RELATION_MANIFEST_KEY.size()
      && std::equal(key.cbegin(), key.cend(), RELATION_MANIFEST_KEY.cbegin());
  }

  Hash relationDigest(std::vector<std::pair<Bytes, Bytes>> records) {
    std::sort(records.begin(), records.end(),
      [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    Bytes buffer;
    for (const auto& record : records) {
      buffer.insert(buffer.end(), record.first.cbegin(), record.first.cend());
      buffer.insert(buffer.end(), record.second.cbegin(), record.second.cend());
    }
    return Utils::sha3(View<Bytes>(buffer));
  }

  Bytes relationManifestValue(const std::vector<std::pair<Bytes, Bytes>>& records) {
    Bytes value;
    Utils::appendBytes(value, UintConv::uint64ToBytes(static_cast<uint64_t>(records.size())));
    Utils::appendBytes(value, relationDigest(records).asBytes());
    return value;
  }
}

// REVIEW: Should we make a PubKey an actual ABI type instead? (that is, a
// type that can be used as a parameter type for registerd CPP contract methods)
PubKey SystemContract::pubKeyFromString(const std::string& pubKeyStr) {
  Bytes pubKeyBytes = Hex::toBytes(pubKeyStr);
  if (pubKeyBytes.size() != 33) {
    throw DynamicException("Invalid PubKey");
  }
  return PubKey(pubKeyBytes);
}

// Tie-breaks validators with the exact same number of votes by their public key bytes
struct ValidatorVotes {
  PubKey    validator;
  uint64_t  votes;
  bool operator<(const ValidatorVotes& other) const {
    if (votes != other.votes) {
      return votes > other.votes; // Must actually sort biggest votes first
    }
    for (size_t i = 0; i < 33; ++i) { // 33 = PubKey byte size
      if (validator[i] != other.validator[i]) {
        return validator[i] < other.validator[i];
      }
    }
    return false;
  }
};

void SystemContract::recordDelegationDelta(const PubKey& validator, const uint64_t& delta, const bool& positive) {
  // check that the current validator votes + the current delegation delta + the new delta won't
  // end outside of uint64_t range. if OK, save as intermediary int256_t at delegationDeltas_.
  int256_t checker = 0;
  // Read-only access: the mutable operator[] would copy every scanned entry
  // into the rollback journal.
  const auto& candidates = std::as_const(validators_);
  for (uint64_t i = 0; i < candidates.size(); ++i) {
    // if validator not found, current delegated amount is 0, meaning no base value
    // to consider in overflow calculation (checker == 0).
    if (candidates[i] == validator) {
      checker = std::as_const(validatorVotes_)[i];
      break;
    }
  }
  // consider the vote deltas we have already accumulated in previous delegate/undelegate
  // txs processed before in this current block
  auto dit = std::as_const(delegationDeltas_).find(validator);
  if (dit != delegationDeltas_.cend()) {
    checker += dit->second;
  }
  // consider the present vote delta being applied by the caller
  if (positive) {
    checker += delta;
  } else {
    checker -= delta;
  }
  // the resulting new ranking value for the validator must fit in
  // **int64_t** (signed) because CometBFT uses int64_t for voting power.
  if (checker > std::numeric_limits<int64_t>::max() || checker < 0) {
    throw DynamicException("Delegation amount limit exceeded");
  }
  [[maybe_unused]] uint64_t targetVotes = checker.convert_to<uint64_t>();
  // All OK, so record it
  if (positive) {
    delegationDeltas_[validator] += delta;
  } else {
    delegationDeltas_[validator] -= delta;
  }
}

SystemContract::SystemContract(
  const Address& address, const DB& db
) : DynamicContract(address, db)
{
  LOGTRACE("Loading SystemContract...");

  this->numSlots_ = Utils::fromBigEndian<uint64_t>(db.get(std::string("numSlots_"), this->getDBPrefix()));
  this->numSlots_.commit();
  this->maxSlots_ = Utils::fromBigEndian<uint64_t>(db.get(std::string("maxSlots_"), this->getDBPrefix()));
  this->maxSlots_.commit();
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("targetSlots_"))) {
    this->targetSlots_[PubKey(dbEntry.key)] = Utils::fromBigEndian<uint64_t>(dbEntry.value);
  }
  this->targetSlots_.commit();
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("stakes_"))) {
    this->stakes_[Address(dbEntry.key)] = Utils::fromBigEndian<uint64_t>(dbEntry.value);
  }
  this->stakes_.commit();
  const Bytes relationPrefix = this->getNewPrefix("delegations_");
  std::vector<std::pair<Bytes, Bytes>> relationRecords;
  std::set<Bytes> seenRelationKeys;
  bool hasManifest = false;
  Bytes manifestValue;
  for (const auto& dbEntry : db.getBatch(relationPrefix)) {
    const Bytes key(dbEntry.key.cbegin(), dbEntry.key.cend());
    const Bytes value(dbEntry.value.cbegin(), dbEntry.value.cend());
    if (isManifestRelationKey(key)) {
      if (hasManifest) throw DynamicException("SystemContract: Duplicate delegations_ manifest");
      hasManifest = true;
      manifestValue = value;
      continue;
    }
    if (key.size() >= 3 && key[0] == 'v' && key[1] >= '0' && key[1] <= '9' && key[2] == '_') {
      if (key[1] != '1') throw DynamicException("SystemContract: Unsupported delegations_ record version");
      if (key.size() != RELATION_RECORD_KEY_WIDTH)
        throw DynamicException("SystemContract: Malformed delegations_ record key width");
      if (value.size() != RELATION_RECORD_VALUE_WIDTH)
        throw DynamicException("SystemContract: Malformed delegations_ record value width");
      if (!seenRelationKeys.insert(key).second)
        throw DynamicException("SystemContract: Duplicate delegations_ record");
      relationRecords.emplace_back(key, value);
      continue;
    }
    throw DynamicException("SystemContract: Legacy or malformed delegations_ record");
  }
  if (!hasManifest) throw DynamicException("SystemContract: Missing delegations_ manifest");
  if (manifestValue.size() != RELATION_MANIFEST_VALUE_WIDTH)
    throw DynamicException("SystemContract: Malformed delegations_ manifest width");
  const uint64_t recordCount = Utils::fromBigEndian<uint64_t>(View<Bytes>(manifestValue).subspan(0, 8));
  if (recordCount != static_cast<uint64_t>(relationRecords.size()))
    throw DynamicException("SystemContract: delegations_ manifest count mismatch");
  const Bytes digest = relationDigest(relationRecords).asBytes();
  if (!std::equal(digest.cbegin(), digest.cend(), manifestValue.cbegin() + 8))
    throw DynamicException("SystemContract: delegations_ manifest digest mismatch");

  // Collect every record in one local map and store each delegator once. get()
  // copies the whole nested map, so calling it per record made loading quadratic.
  decltype(this->delegations_.get()) loadedDelegations;
  for (const auto& record : relationRecords) {
    const View<Bytes> recordKey(record.first);
    const Address delegator(recordKey.subspan(3, 20));
    const PubKey validator(recordKey.subspan(23, 33));
    const uint64_t votes = Utils::fromBigEndian<uint64_t>(View<Bytes>(record.second));
    loadedDelegations[delegator].insert_or_assign(validator, votes);
  }
  for (const auto& [delegator, validatorVotes] : loadedDelegations) {
    this->delegations_.insert_or_assign(delegator, validatorVotes);
  }
  this->delegations_.commit();
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("validators_"))) {
    this->validators_.push_back(PubKey(dbEntry.value));
  }
  this->validators_.commit();
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("validatorVotes_"))) {
    this->validatorVotes_.push_back(Utils::fromBigEndian<uint64_t>(dbEntry.value));
  }
  this->validatorVotes_.commit();
  delegationDeltas_.clear();
  delegationDeltas_.commit();
  zeroMarkerRetirements_.clear();
  zeroMarkerRetirements_.commit();
  doRegister();
  rememberLegacyAccountingBoundary();
}

SystemContract::SystemContract(
  const std::vector<std::string>& initialValidatorPubKeys,
  const uint64_t& initialNumSlots, const uint64_t& maxSlots,
  const Address& address, const Address& creator, const uint64_t& chainId
) : DynamicContract("SystemContract", address, creator, chainId)
{
  LOGTRACE("Creating SystemContract...");

  std::vector<PubKey> initialValidators;
  for (const auto& pubKeyStr : initialValidatorPubKeys) {
    initialValidators.push_back(pubKeyFromString(pubKeyStr));
  }
  // numSlots cannot be less than the size of the initial validator set.
  uint64_t effectiveNumSlots = std::min(initialNumSlots, initialValidators.size());
  if (effectiveNumSlots > maxSlots) {
    throw DynamicException("FATAL: effective validator numSlots exceeds provided maxSlots");
  }
  this->numSlots_ = effectiveNumSlots;
  this->numSlots_.commit();
  this->maxSlots_ = maxSlots;
  this->maxSlots_.commit();
  // The contract creator votes with 0 tokens on each initial validator key.
  // This is the only instance where a delegation of 0 is allowed; it is needed here so that
  //  when a default (genesis) validator is unvoted, that will cause the reimbursement of
  //  0 tokens to the creator.
  // The validatorVotes_ are set to 0. This can cause the validator set to choose randomly
  //  which validators from the initial set are used to fill the remaining slots every time
  //  the validator set is reevaluated. This is fine, since the initial validators are
  //  supposed to be replaced as soon as possible anyway, or at least receive actual votes.
  for (const auto& validatorPubKey : initialValidators) {
    this->delegations_[creator][validatorPubKey] = 0;
    this->validators_.push_back(validatorPubKey);
    this->validatorVotes_.push_back(0);
  }
  this->delegations_.commit();
  this->validators_.commit();
  this->validatorVotes_.commit();

  doRegister();
  rememberLegacyAccountingBoundary();
}

void SystemContract::doRegister() {
  SystemContract::registerContractFunctions();
  constexpr int64_t firstHeight = ContractActivation::lastLegacyHeight + 1;
  const auto bindScalar = [this](SafeBase& variable) {
    variable.bindOwnerForActivation(this);
    variable.enableRegisterFromHeight(ContractActivation::lastLegacyHeight + 1, true);
  };
  bindScalar(numSlots_);
  bindScalar(maxSlots_);
  bindScalar(targetSlotsModified_);
  bindScalar(validators_);
  bindScalar(validatorVotes_);
  targetSlots_.bindOwnerForActivation(this, firstHeight);
  stakes_.bindOwnerForActivation(this, firstHeight);
  delegations_.bindOwnerForActivation(this, firstHeight);
  delegationDeltas_.bindOwnerForActivation(this, firstHeight);
  zeroMarkerRetirements_.bindOwnerForActivation(this, firstHeight);
}

void SystemContract::checkpointVariables() {
  forEachStateVariable([](SafeBase& variable) {
    SafeAliasRegistry::forget(variable);
    variable.commit();
  });
}

void SystemContract::rememberLegacyAccountingBoundary() {
  legacyStakesAtBoundary_ = stakes_.get();
  legacyDelegationsAtBoundary_ = delegations_.get();
  legacyTargetSlotsAtBoundary_ = targetSlots_.get();
}

void SystemContract::registerContractFunctions() {
  SystemContract::registerContract();
  this->registerMemberFunctions(
    std::make_tuple("stake", &SystemContract::stake, FunctionTypes::Payable, this),
    std::make_tuple("unstake", &SystemContract::unstake, FunctionTypes::NonPayable, this),
    std::make_tuple("delegate", &SystemContract::delegate, FunctionTypes::NonPayable, this),
    std::make_tuple("undelegate", &SystemContract::undelegate, FunctionTypes::NonPayable, this),
    std::make_tuple("voteSlots", &SystemContract::voteSlots, FunctionTypes::NonPayable, this)
  );
}

namespace {
  /// Checked addition for the cumulative 64-bit system-contract ledgers.
  /// The stored width remains uint64_t; a claim that would exceed it is rejected
  /// deterministically instead of silently wrapping (the message checkpoint then
  /// discards the value transfer and any native mutations for the rejected frame).
  uint64_t checkedCumulativeAdd(const uint64_t& current, const uint64_t& delta) {
    if (current > std::numeric_limits<uint64_t>::max() - delta) {
      throw DynamicException("System contract cumulative amount limit exceeded");
    }
    return current + delta;
  }
}

void SystemContract::activateAccountingRollback() {
  const auto* host = getHost();
  if (host == nullptr || host->context().getBlockNumber() <= ContractActivation::lastLegacyHeight)
    return;
  constexpr int64_t firstHeight = ContractActivation::lastLegacyHeight + 1;
  stakes_.bindOwnerForActivation(this, firstHeight);
  delegations_.bindOwnerForActivation(this, firstHeight);
  delegationDeltas_.bindOwnerForActivation(this, firstHeight);
  zeroMarkerRetirements_.bindOwnerForActivation(this, firstHeight);
}

void SystemContract::prepareAccountingActivationBlock() {
  if (legacyStakesAtBoundary_ && legacyDelegationsAtBoundary_) {
    stakes_.restoreCommittedBlockValuesAtActivation(*legacyStakesAtBoundary_);
    delegations_.restoreCommittedBlockValuesAtActivation(*legacyDelegationsAtBoundary_);
  }
  // Slot votes left by a discarded legacy simulation exist on that node only.
  // finishBlock() always ends with the modified flag cleared, so a set flag at
  // this point is residue as well.
  if (legacyTargetSlotsAtBoundary_) {
    targetSlots_.restoreCommittedBlockValuesAtActivation(*legacyTargetSlotsAtBoundary_);
    targetSlotsModified_ = false;
    targetSlotsModified_.commit();
  }
  delegationDeltas_.clearForBlockFinalizer();
  zeroMarkerRetirements_.clearForBlockFinalizer();
  forgetLegacyAccountingBoundary();
}

void SystemContract::forgetLegacyAccountingBoundary() {
  legacyStakesAtBoundary_.reset();
  legacyDelegationsAtBoundary_.reset();
  legacyTargetSlotsAtBoundary_.reset();
}

void SystemContract::stake() {
  activateAccountingRollback();
  // Tx native token value transferred is the staking amount, and tx sender is the depositor.
  uint64_t amount = encodeAmount(this->getValue());
  if (amount == 0) {
    throw DynamicException("cannot deposit dust or zero");
  }
  const Address& caller = this->getCaller();
  // Validate the cumulative liquid-stake claim before mutating the ledger: an
  // over-width deposit is rejected deterministically and leaves the stored
  // uint64_t claim untouched. The message checkpoint still discards the value
  // transfer that the dispatcher performed before this call.
  uint64_t currentStake = 0;
  auto stakeIt = std::as_const(stakes_).find(caller);
  if (stakeIt != stakes_.cend()) {
    currentStake = stakeIt->second;
  }
  stakes_[caller] = checkedCumulativeAdd(currentStake, amount);
}

void SystemContract::unstake(const uint256_t& amount) {
  activateAccountingRollback();
  // tx sender (caller) is withdrawing amount native token value
  const Address& caller = this->getCaller();
  if (std::as_const(stakes_).find(caller) == stakes_.cend()) {
    throw DynamicException("No stake");
  }
  const uint64_t amount64 = encodeAmount(amount);
  if (amount64 == 0) {
    throw DynamicException("Cannot unstake zero tokens");
  }
  if (stakes_[caller] < amount64) {
    throw DynamicException("Insufficient balance");
  }
  const uint256_t amount256 = decodeAmount(amount64);
  // Checks/effects/interactions: debit the stake ledger before the external
  // native delivery. The delivery is synchronous and an EVM-contract caller can
  // reenter unstake from its value-receiving fallback, so the debit must already
  // be applied: a nested frame can then only spend the remaining stake, it
  // cannot erase the key this frame has debited, and this frame never touches
  // the map again after the external call (no operator[] re-insert/underflow).
  // The delivery is still measured: a rejecting or out-of-gas receiver throws
  // out of sendTokens, and a receiver that accepts the call but forwards or
  // swallows the value leaves the measured balance short and throws here.
  // Either way the enclosing frame reverts the stake debit together with every
  // other effect of the transaction, and the prior balance check above
  // still bounds the amount.
  const uint256_t balanceBefore = this->getBalance(caller);
  stakes_[caller] -= amount64;
  if (stakes_[caller] == 0) {
    stakes_.erase(caller);
  }
  this->sendTokens(caller, amount256);
  const uint256_t balanceAfter = this->getBalance(caller);
  if (balanceAfter < balanceBefore || balanceAfter - balanceBefore != amount256) {
    throw DynamicException("SystemContract::unstake: SHORT_PAYOUT");
  }
}

void SystemContract::delegate(const std::string& validatorPubKey, const uint256_t& amount) {
  // Per-candidate gas for the validators_ scan in
  // recordDelegationDelta, after the last legacy height, before any state change.
  this->chargeNativeWork(this->validators_.size(), SYSTEM_VALIDATOR_SCAN_ITEM_COST);
  activateAccountingRollback();
  PubKey validator = pubKeyFromString(validatorPubKey);
  const Address& caller = this->getCaller();
  if (std::as_const(stakes_).find(caller) == stakes_.cend()) {
    throw DynamicException("No stake");
  }
  uint64_t amount64 = encodeAmount(amount);
  if (amount64 == 0) {
    throw DynamicException("Cannot delegate zero tokens");
  }
  if (stakes_[caller] < amount64) {
    throw DynamicException("Insufficient balance");
  }
  Address vAddr = Secp256k1::toAddress(validator); // Generate validator's eth address from validator pub key
  const auto& delegations = std::as_const(delegations_);
  auto validatorDelegations = delegations.find(vAddr);
  if (
    validatorDelegations == delegations.cend()
    || validatorDelegations->second.find(validator) == validatorDelegations->second.cend()
  ) {
    // It is only possible to delegate to a validator key if that validator key has a delegation to itself already.
    // Since the validator does not currently have a delegation to itself, this delegation must be from self, that is, caller must be vAddr.
    // After the last legacy height the contract creator decides who can become a
    // validator: a delegation from the creator approves the key,
    // and only then can the validator delegate to itself. The zero marker of a
    // genesis validator is such a delegation.
    const Address& creator = this->getContractCreator();
    if (this->isPostLegacyNativeFrame() && caller == creator) {
      // No account belongs to a key that is not a point of the curve, so only the
      // creator could delegate to one. Such a validator can never sign.
      if (Secp256k1::toUPub(validator) == UPubKey()) {
        throw DynamicException("Invalid PubKey");
      }
    } else if (vAddr != caller) {
      throw DynamicException("Unregistered validator");
    } else if (this->isPostLegacyNativeFrame()) {
      const auto approvals = delegations.find(creator);
      if (approvals == delegations.cend() || approvals->second.find(validator) == approvals->second.cend()) {
        throw DynamicException("Validator not approved by the contract creator");
      }
    }
  }
  // Validate the cumulative per-user delegation claim and the aggregate vote delta
  // before mutating any ledger. A claim that would exceed the stored uint64_t width is
  // rejected deterministically and leaves the stake, delegation and vote ledgers
  // untouched. Mutating first would erase the nested per-user delegation entry before
  // the checked add throws, and that nested-map erase is not reliably restored by the
  // message checkpoint.
  uint64_t currentClaim = 0;
  auto callerDelegations = delegations.find(caller);
  if (callerDelegations != delegations.cend()) {
    auto claim = callerDelegations->second.find(validator);
    if (claim != callerDelegations->second.cend()) {
      currentClaim = claim->second;
    }
  }
  uint64_t newClaim = checkedCumulativeAdd(currentClaim, amount64);
  recordDelegationDelta(validator, amount64, true);
  stakes_[caller] -= amount64;
  if (stakes_[caller] == 0) {
    stakes_.erase(caller);
  }
  delegations_[caller][validator] = newClaim;
}

void SystemContract::undelegate(const std::string& validatorPubKey, const uint256_t& amount) {
  // Per-candidate gas for the validators_ scan in
  // recordDelegationDelta, after the last legacy height, before any state change.
  this->chargeNativeWork(this->validators_.size(), SYSTEM_VALIDATOR_SCAN_ITEM_COST);
  activateAccountingRollback();
  PubKey validator = pubKeyFromString(validatorPubKey);
  const Address& caller = this->getCaller();
  const auto& delegations = std::as_const(delegations_);
  auto callerDelegations = delegations.find(caller);
  if (callerDelegations == delegations.cend()) {
    throw DynamicException("No delegations");
  }
  if (callerDelegations->second.find(validator) == callerDelegations->second.cend()) {
    throw DynamicException("No delegation to validator");
  }
  uint64_t amount64 = encodeAmount(amount);
  // To undelegate initial validators (with total delegation amount == 0), the contract
  // creator can undelegate any positive amount so this check will pass.
  // (It is also possible to remove an initial validator by delegating to it and
  // undelegating again. The validator's own account must be the first to delegate;
  // after the last legacy height the contract creator can also be the first).
  if (amount64 == 0) {
    throw DynamicException("Cannot undelegate zero tokens");
  }
  // If the undelegate amount is too large, then just undelegate everything
  // (excess-undelegation clamp). The clamped effective amount is the
  // single source of truth for the claim debit, the liquid stake credit and the
  // aggregate vote delta; subtracting the raw requested amount would wrap the
  // per-user delegation and record an inconsistent validator delta.
  uint64_t currentClaim = callerDelegations->second.find(validator)->second;
  uint64_t effectiveAmount = std::min(currentClaim, amount64);
  // Validate the cumulative liquid-stake credit and the aggregate vote delta before
  // mutating any ledger. A wrap here would otherwise have to be rolled back after the
  // nested per-user delegation entry (and possibly the outer caller entry) had already
  // been erased, which the message checkpoint does not reliably restore.
  uint64_t currentStake = 0;
  auto stakeIt = std::as_const(stakes_).find(caller);
  if (stakeIt != stakes_.cend()) {
    currentStake = stakeIt->second;
  }
  uint64_t newStake = checkedCumulativeAdd(currentStake, effectiveAmount);
  recordDelegationDelta(validator, effectiveAmount, false);
  if (effectiveAmount == 0) {
    // A zero-valued claim can only be the genesis self-delegation marker. The
    // marker row is removed and no stake is credited (the marker carries no
    // value), but a previously elected zero-power validator must still be
    // retired from consensus at the end of the block. Remember the actual
    // marker removal so finishBlock() does not have to guess from a 0->0 vote
    // comparison (which another delegator's net-zero claim change can also
    // produce). Journaled with the rest of the block state so a discarded
    // simulation cannot leave a retirement behind.
    zeroMarkerRetirements_[validator] = 1;
  }
  delegations_[caller][validator] -= effectiveAmount;
  if (delegations_[caller][validator] == 0) {
    delegations_[caller].erase(validator);
    if (delegations_[caller].empty()) {
      delegations_.erase(caller);
    }
  }
  if (effectiveAmount > 0) {
    stakes_[caller] = newStake;
  }
}

void SystemContract::voteSlots(const std::string& validatorPubKey, const uint64_t& slots) {
  // Validate numslots choice
  if (slots < 1 || slots > maxSlots_.get()) {
    throw DynamicException("Proposed slot count is invalid");
  }
  // Authorize caller
  PubKey validator = pubKeyFromString(validatorPubKey);
  Address vAddr = Secp256k1::toAddress(validator); // Generate validator's eth address from validator pub key
  if (vAddr != this->getCaller()) {
    throw DynamicException("Caller is not the validator");
  }
  // Find elected validator. There can be fewer candidates than slots, so the
  // search must also stop at the end of the list. Read-only access keeps the
  // list out of the rollback journal.
  bool found = false;
  const auto& candidates = std::as_const(validators_);
  const uint64_t electedCount = std::min<uint64_t>(numSlots_.get(), candidates.size());
  for (uint64_t i = 0; i < electedCount; ++i) {
    if (candidates[i] == validator) {
      found = true;
      break;
    }
  }
  if (!found) {
    throw DynamicException("Validator not elected");
  }
  // Save numslots choice
  targetSlots_[validator] = slots;
  targetSlotsModified_ = true;
}

void SystemContract::finishBlock(std::vector<std::pair<PubKey, uint64_t>>& validatorDeltas) {
  const bool postLegacy = ContractGlobals::getBlockHeight() > ContractActivation::lastLegacyHeight;
  // A contract loaded from a snapshot above the activation height never runs the
  // activation block, so release its copy of the claims here.
  if (postLegacy) forgetLegacyAccountingBoundary();

  // if no delegation deltas and no numslots-change votes,
  // then it is guraanteed that there's nothing to do
  bool changedDelegations = !delegationDeltas_.empty();
  if (!changedDelegations && !targetSlotsModified_) {
    if (ContractGlobals::getBlockHeight() <= ContractActivation::lastLegacyHeight)
      rememberLegacyAccountingBoundary();
    return;
  }

  // stores a copy of the validators_ & validatorVotes_ vector
  std::vector<ValidatorVotes> old;

  // complete working map of all voted validators and their vote totals
  std::map<PubKey, int256_t> votedValidators;

  // This iterates over ALL validators that have votes (delegations).
  // (including 0 votes, which is the special case for genesis validators).
  for (int i = 0; i < validators_.size(); ++i) {

    // Working backup of validators_ and validatorVotes_
    // `old` is used as basis to compute the validator update list that is sent to cometbft
    const auto& validator = validators_[i];
    ValidatorVotes vv;
    vv.validator = validator;
    vv.votes = validatorVotes_[i];
    old.push_back(vv);

    // intialize the global vote map with all validators that already had votes
    votedValidators[validator] = validatorVotes_[i];
  }

  // Apply all the vote deltas for this block on top of the voting totals that were already in effect.
  // If a validator did not have any votes, a new key will be inserted in votedValidators.
  auto dit = delegationDeltas_.cbegin();
  while (dit != delegationDeltas_.cend()) {
    votedValidators[dit->first] += dit->second;
    ++dit;
  }

  // After the last legacy height a candidate leaves the list when it loses its last
  // votes. If it had a slot, its removal is reported below. Keeping it would let it
  // take a slot again later, and CometBFT stops the chain when it is told to remove
  // a validator it does not have.
  // An entry that already had no votes stays. It is normally a genesis validator with
  // its zero marker, which CometBFT still has with its genesis power.
  // Known limit: a genesis validator that loses its marker or its last votes while
  // it has no slot leaves the list without a report, so CometBFT keeps it with its
  // genesis power. To remove it, the contract creator must delegate enough to it to
  // get it a slot, and undelegate in a later block.
  if (postLegacy && changedDelegations) {
    std::map<PubKey, uint64_t> oldVotes;
    for (const auto& vv : old) oldVotes.emplace(vv.validator, vv.votes);
    const auto& deltas = std::as_const(delegationDeltas_);
    for (auto delta = deltas.cbegin(); delta != deltas.cend(); ++delta) {
      const auto voted = votedValidators.find(delta->first);
      if (voted == votedValidators.end() || voted->second != 0) continue;
      const auto before = oldVotes.find(delta->first);
      const bool hadNoVotes = before != oldVotes.end() && before->second == 0;
      const bool markerRetired =
        std::as_const(zeroMarkerRetirements_).find(delta->first) != zeroMarkerRetirements_.cend();
      if (!hadNoVotes || markerRetired) votedValidators.erase(voted);
    }
  }

  // Use votedValidators to build the `sorted` set, which will sort the
  // validators based on voting power with a total order, breaking ties
  // on the validator public key content.
  std::set<ValidatorVotes> sorted;
  for (const auto& [validator, votes] : votedValidators) {
    sorted.insert(
      ValidatorVotes{
        validator,
        static_cast<uint64_t>(votes)
      }
    );
  }

  // Snapshot the zero-marker retirements recorded for this block before the
  // journaled side set is cleared below. These validators lost their zero-valued
  // genesis self-delegation marker during this block; their vote total remains
  // zero, so the plain new-vote/old-vote comparison further down cannot detect
  // the retirement on its own.
  std::set<PubKey> retiredZeroMarkers;

  // If delegations are unchanged, no need to fix validators_ & validatorVotes_
  if (changedDelegations) {

    // done using delegation deltas, so clear them for the next block
    if (ContractGlobals::getBlockHeight() > ContractActivation::lastLegacyHeight)
      delegationDeltas_.clearForBlockFinalizer();
    else
      delegationDeltas_.clear();

    const auto& pendingZeroMarkerRetirements = std::as_const(zeroMarkerRetirements_);
    auto zit = pendingZeroMarkerRetirements.cbegin();
    while (zit != pendingZeroMarkerRetirements.cend()) {
      retiredZeroMarkers.insert(zit->first);
      ++zit;
    }
    if (ContractGlobals::getBlockHeight() > ContractActivation::lastLegacyHeight)
      zeroMarkerRetirements_.clearForBlockFinalizer();
    else
      zeroMarkerRetirements_.clear();

    // rebuild validators_ & validatorVotes_
    // computes an ancillary `elected` set for targetSlots_ recalculation
    validators_.clear();
    validatorVotes_.clear();
    std::set<PubKey> elected;
    int i = 0;
    for (const auto& vv : sorted) {
      validators_.push_back(vv.validator);
      validatorVotes_.push_back(vv.votes);
      if (i < numSlots_.get()) {
        elected.insert(vv.validator);
      }
      ++i;
    }

    // clear irrelevant targetSlots_ entries created by unelected validators.
    // NOTE: it = erase(it) is not compiling, so we do a deferred erase-by-key loop.
    // NOTE: deleting targetSlots_ entries does not need to set targetSlotsModified_ = true, since you can't cause
    //       a numSlots_ change by removing targetSlots_ entries.
    // FIXME: targetSlots_.begin() (vs. cbegin()) causes a crash here, but it should work the same; must investigate.
    //        NOTE: SafeUnorderedMap::iterator should be custom; should not expose the internal impl iterator.
    std::vector<PubKey> keysToErase;
    auto it = targetSlots_.cbegin();
    while (it != targetSlots_.cend()) {
      if (!elected.contains(it->first)) {
        keysToErase.push_back(it->first);
      }
      ++it;
    }
    for (const auto& key : keysToErase) {
      targetSlots_.erase(key);
    }
  }

  bool changedSlots = false;
  uint64_t oldNumSlots = numSlots_.get(); // Save oldNumSlots since numSlots_ may change
  if (targetSlotsModified_) {
    targetSlotsModified_ = false;
    targetSlotsModified_.commit(); // This is not a contract/machine call (not in a transaction context) so we need to force the change.

    // Reevaluate targetSlots_ to see if numSlots_ changes.
    std::multiset<int64_t> incVoteSet;
    std::multiset<int64_t> decVoteSet;
    int vIdx = 0;
    auto sit = sorted.begin();
    uint64_t electedValidatorCount = 0;
    while (sit != sorted.end() && vIdx < numSlots_.get()) {
      ++electedValidatorCount;
      auto tit = std::as_const(targetSlots_).find(sit->validator);
      if (tit != targetSlots_.cend()) {
        int64_t slotsVote = static_cast<int64_t>(tit->second); // cast is OK since slotsVote < maxSlots_
        if (slotsVote > numSlots_.get()) {
          slotsVote = std::min(slotsVote, static_cast<int64_t>(maxSlots_.get())); // ensure whatever maxSlots_ is cannot be exceeded
          incVoteSet.insert(slotsVote);
        } else if (slotsVote < numSlots_.get()) {
          decVoteSet.insert(slotsVote);
        }
      }
      ++sit;
      ++vIdx;
    }
    uint64_t quorum = ((electedValidatorCount * 2) / 3) + 1;
    if (incVoteSet.size() >= quorum) {
      auto qit = incVoteSet.rbegin(); //smallest number to increase to is prioritized
      for (int i = 1; i < quorum; ++i) {
        ++qit;
        if (qit == incVoteSet.rend()) {
          throw DynamicException("SystemContract fatal error while calculating new validator slot count");
        }
      }
      numSlots_ = static_cast<uint64_t>(*qit);
      changedSlots = true;
    } else if (decVoteSet.size() >= quorum) {
      auto qit = decVoteSet.begin(); //largest number to decrease to is prioritized
      for (int i = 1; i < quorum; ++i) {
        ++qit;
        if (qit == decVoteSet.end()) {
          throw DynamicException("SystemContract fatal error while calculating new validator slot count");
        }
      }
      numSlots_ = static_cast<uint64_t>(*qit);
      changedSlots = true;
    }

    if (changedSlots) {
      // Remove all slots votes that were precisely satisfied
      std::set<PubKey> keysToRemove;
      auto tit = targetSlots_.cbegin();
      while (tit != targetSlots_.cend()) {
        if (tit->second == numSlots_.get()) {
          keysToRemove.insert(tit->first);
        }
        ++tit;
      }
      for (const auto& key : keysToRemove) {
        targetSlots_.erase(key);
      }
    }
  }

  // Finally, compute the CometBFT validator updates if any.
  // If neither delegations nor slots changed, then no validator set changes are possible.
  if (changedSlots || changedDelegations) {

    // For each validator that was elected previously, we may generate an update
    for (int i = 0; i < old.size() && i < oldNumSlots; ++i) {
      const auto& oldvv = old[i];

      // For each old elected validator, figure out its *effective* new voting power
      uint64_t newVote = 0; // (the effective new voting power is zero if the validator is sorted past the numSlots_ limit).
      int j = 0;
      auto it = sorted.begin();
      while (it != sorted.end() && j < numSlots_.get()) {
        // also note that if a validator candidate is fully undelegated (receives 0 votes)
        // it disappears from validators_ / validatorVotes_ / sorted / etc. after the last
        // legacy height (before it, the candidate stays with 0 votes). Either way
        // newVote == 0, and
        // if that's different than the voting power it had before, it will generate a
        // validatorDeltas update below with a voting power of 0 (power 0 update is
        // interpreted by CometBFT as "remove this validator from consensus").
        if (it->validator == oldvv.validator) {
          newVote = it->votes;
          break;
        }
        ++it;
        ++j;
      }

      // If the new effective voting power for the validator changes, generate an update
      if (newVote != oldvv.votes) {
        validatorDeltas.push_back({oldvv.validator, newVote});
      } else if (
        newVote == 0 && oldvv.votes == 0
        && retiredZeroMarkers.contains(oldvv.validator)
      ) {
        // A zero-valued genesis self-delegation marker for this previously
        // elected validator was removed during this block. Its voting power was
        // already zero and stays zero, so the comparison above sees no change,
        // yet CometBFT still needs the explicit power-0 update to retire the
        // validator from consensus. The journaled retirement set guarantees
        // this branch only fires for an actual marker removal and never for an
        // unrelated net-zero vote change on a real genesis validator.
        validatorDeltas.push_back({oldvv.validator, 0});
      }
    }

    // Generate updates for fresh elected validators (validators that were not elected
    //  before this block was processed, but are now elected for whatever reason).
    int k = 0;
    for (const auto& vv : sorted) {
      // ensure vv is an elected validator
      if (k >= numSlots_.get()) {
        // exceeded numSlots_, reached the voted but unelected validator range
        break;
      }
      ++k;

      // ensure vv, which at this point we know is elected presently, was not elected before in old
      bool wasAlreadyElected = false;
      int l = 0;
      for (const auto& oldvv : old) {
        if (l >= oldNumSlots) {
          // exceeded oldNumSlots, reached the voted but unelected validator range of old
          break;
        }
        ++l;
        if (oldvv.validator == vv.validator) {
          wasAlreadyElected = true;
          break;
        }
      }
      // A candidate that enters a slot without votes gets no update after the last
      // legacy height. Power 0 means "remove": CometBFT refuses it for a validator it
      // does not have, and a genesis validator that returns must keep its power.
      if (!wasAlreadyElected && (!postLegacy || vv.votes > 0)) {
        // vv.validator is elected now, but was not elected before
        // remember that CometBFT validator updates with positive power mean
        // that we do include the validator in the active validator set.
        validatorDeltas.push_back({vv.validator, vv.votes});
      }
    }
  }
  if (ContractGlobals::getBlockHeight() <= ContractActivation::lastLegacyHeight)
    rememberLegacyAccountingBoundary();
  else
    checkpointVariables();
}

DBBatch SystemContract::dump() const {
  LOGTRACE("Saving SystemContract...");

  DBBatch batch = BaseContract::dump();
  batch.push_back(StrConv::stringToBytes("numSlots_"), UintConv::uint64ToBytes(this->numSlots_.get()), this->getDBPrefix());
  batch.push_back(StrConv::stringToBytes("maxSlots_"), UintConv::uint64ToBytes(this->maxSlots_.get()), this->getDBPrefix());
  for (auto it = this->targetSlots_.cbegin(); it != this->targetSlots_.cend(); ++it) {
    batch.push_back(it->first.asBytes(), UintConv::uint64ToBytes(it->second), this->getNewPrefix("targetSlots_"));
  }
  for (auto it = this->stakes_.cbegin(); it != this->stakes_.cend(); ++it) {
    batch.push_back(it->first.asBytes(), UintConv::uint64ToBytes(it->second), this->getNewPrefix("stakes_"));
  }
  const Bytes relationPrefix = this->getNewPrefix("delegations_");
  std::vector<std::pair<Bytes, Bytes>> relationRecords;
  for (auto it = this->delegations_.cbegin(); it != this->delegations_.cend(); ++it) {
    for (auto it2 = it->second.cbegin(); it2 != it->second.cend(); ++it2) {
      Bytes key;
      key.reserve(RELATION_RECORD_KEY_WIDTH);
      Utils::appendBytes(key, Bytes{'v', '1', '_'});
      Utils::appendBytes(key, it->first.asBytes());  // Address (delegator) = 20 bytes
      Utils::appendBytes(key, it2->first.asBytes()); // PubKey (validator) = 33 bytes
      Bytes value;
      Utils::appendBytes(value, UintConv::uint64ToBytes(it2->second)); // uint64_t (votes) = 8 bytes
      batch.push_back(key, value, relationPrefix);
      relationRecords.emplace_back(std::move(key), std::move(value));
    }
  }
  batch.push_back(Bytes(RELATION_MANIFEST_KEY.cbegin(), RELATION_MANIFEST_KEY.cend()),
    relationManifestValue(relationRecords), relationPrefix);
  for (uint32_t i = 0; i < this->validators_.size(); ++i) {
    batch.push_back(UintConv::uint32ToBytes(i), this->validators_[i].asBytes(), this->getNewPrefix("validators_"));
  }
  for (uint32_t i = 0; i < this->validatorVotes_.size(); ++i) {
    batch.push_back(UintConv::uint32ToBytes(i), UintConv::uint64ToBytes(this->validatorVotes_[i]), this->getNewPrefix("validatorVotes_"));
  }
  if (!delegationDeltas_.empty()) {
    // delegationDeltas_ *must* be empty both at the start and at the end of block processing.
    // There is *never* a valid reason to save an inconsistent state snapshot in the middle of block processing.
    throw DynamicException("System contract is in an inconsistent state during snapshotting (delegationDeltas_ is not empty).");
  }
  return batch;
}
