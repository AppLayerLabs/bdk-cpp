/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "erc20.h"

#include "../../../utils/uintconv.h"
#include "../../../utils/strconv.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <set>
#include <tuple>
#include <vector>

namespace {
  /**
   * Change one map entry
   * through the map API, so the transaction keeps no mutable alias of it and
   * a later nested frame copies nothing for it. The entry is created first,
   * value-initialized as operator[] creates it, so a checked-arithmetic
   * failure in `change` leaves the same entries as the legacy
   * `map[key] op= value` form. Used only after the last legacy height.
   */
  template <typename Map, typename Key, typename Change>
  void changeEntryWithoutAlias(Map& map, const Key& key, Change change) {
    auto next = map.try_emplace(key).first->second;
    change(next);
    map.insert_or_assign(key, next);
  }
}

namespace {
  /// Canonical auxiliary snapshot key tags. The prefix itself is contract-scoped.
  constexpr uint8_t AUX_TAG_MARKER = 0x4D;  ///< 'M': presence/version/count marker.
  constexpr uint8_t AUX_TAG_ADDRESS = 0x41; ///< 'A': ordered address record.
  constexpr uint8_t AUX_TAG_VALUE = 0x56;   ///< 'V': sparse relation record.

  /**
   * Marker payload: 4-byte magic, 1-byte version, 1-byte provenance, then three
   * 8-byte big-endian counts (counter, address count, value count).
   */
  constexpr std::size_t AUX_MARKER_SIZE = 4 + 1 + 1 + 8 + 8 + 8;
  constexpr uint8_t AUX_VERSION = 2;
  const Bytes AUX_MAGIC{0x42, 0x44, 0x4B, 0x32}; // "BDK2"

  /// Provenance of a loaded snapshot. A legacy snapshot is structurally empty,
  /// so it must never be confused with a faithful, complete empty snapshot.
  constexpr uint8_t AUX_PROVENANCE_COMPLETE = 0;
  constexpr uint8_t AUX_PROVENANCE_LEGACY = 1;

  /// Bounded slice helper; rejects any out-of-range read before it happens.
  Bytes auxSlice(const Bytes& bytes, std::size_t offset, std::size_t length) {
    if (offset > bytes.size() || length > bytes.size() - offset) {
      throw DynamicException("ERC20 auxiliary snapshot contains a truncated field");
    }
    return Bytes(bytes.begin() + offset, bytes.begin() + offset + length);
  }

  /// Fixed-width canonical unsigned big-endian encoders.
  Bytes auxBe64(uint64_t value) {
    const BytesArr<8> encoded = UintConv::uint64ToBytes(value);
    return Bytes(encoded.begin(), encoded.end());
  }
  Bytes auxBe256(const uint256_t& value) {
    const BytesArr<32> encoded = UintConv::uint256ToBytes(value);
    return Bytes(encoded.begin(), encoded.end());
  }

  uint64_t auxReadBe64(const Bytes& bytes, std::size_t offset) {
    return Utils::fromBigEndian<uint64_t>(auxSlice(bytes, offset, 8));
  }

  uint256_t auxReadBe256(const Bytes& bytes, std::size_t offset) {
    return Utils::fromBigEndian<uint256_t>(auxSlice(bytes, offset, 32));
  }

  /// Fully validated, not-yet-published auxiliary snapshot state.
  struct AuxiliarySnapshot {
    uint8_t provenance;
    uint64_t counter;
    std::vector<Address> addresses;
    std::vector<std::tuple<uint256_t, Address, uint256_t>> values;
  };

  /**
   * Validate an explicit auxiliary record sequence (keys relative to the aux
   * prefix) and decode it. Every structural check happens here, before the
   * caller publishes any member, so a rejected sequence cannot leave partial
   * object state behind. RocksDB keys are unique; an explicit sequence also
   * lets the duplicate-index rules be exercised directly.
   */
  AuxiliarySnapshot decodeAuxiliaryRecords(const std::vector<DBEntry>& entries) {
    bool haveMarker = false;
    uint8_t snapshotProvenance = AUX_PROVENANCE_COMPLETE;
    uint64_t snapshotCounter = 0;
    uint64_t snapshotAddressCount = 0;
    uint64_t snapshotValueCount = 0;
    std::vector<DBEntry> addressEntries;
    std::vector<DBEntry> valueEntries;

    // First pass: classify records and reject unknown tags or malformed lengths.
    for (const auto& entry : entries) {
      if (entry.key.empty()) throw DynamicException("ERC20 auxiliary snapshot has an empty key");
      const uint8_t tag = entry.key[0];
      if (tag == AUX_TAG_MARKER) {
        if (haveMarker) throw DynamicException("ERC20 auxiliary snapshot has a duplicate marker");
        if (entry.key.size() != 1) throw DynamicException("ERC20 auxiliary snapshot marker key has an invalid length");
        if (entry.value.size() != AUX_MARKER_SIZE) throw DynamicException("ERC20 auxiliary snapshot marker has an invalid length");
        if (auxSlice(entry.value, 0, 4) != AUX_MAGIC) throw DynamicException("ERC20 auxiliary snapshot marker has invalid magic");
        if (entry.value[4] != AUX_VERSION) throw DynamicException("ERC20 auxiliary snapshot has an unsupported version");
        const uint8_t provenance = entry.value[5];
        if (provenance != AUX_PROVENANCE_COMPLETE && provenance != AUX_PROVENANCE_LEGACY) {
          throw DynamicException("ERC20 auxiliary snapshot has an invalid provenance");
        }
        snapshotProvenance = provenance;
        snapshotCounter = auxReadBe64(entry.value, 6);
        snapshotAddressCount = auxReadBe64(entry.value, 14);
        snapshotValueCount = auxReadBe64(entry.value, 22);
        haveMarker = true;
      } else if (tag == AUX_TAG_ADDRESS) {
        if (entry.key.size() != 9) throw DynamicException("ERC20 auxiliary address key has an invalid length");
        if (entry.value.size() != 20) throw DynamicException("ERC20 auxiliary address has an invalid length");
        addressEntries.push_back(entry);
      } else if (tag == AUX_TAG_VALUE) {
        if (entry.key.size() != 53) throw DynamicException("ERC20 auxiliary value key has an invalid length");
        if (entry.value.size() != 32) throw DynamicException("ERC20 auxiliary value has an invalid length");
        valueEntries.push_back(entry);
      } else {
        throw DynamicException("ERC20 auxiliary snapshot has an unknown key tag");
      }
    }

    // A present prefix without a marker is a partial/corrupt new snapshot,
    // never a legacy snapshot: legacy snapshots have no entries under it.
    if (!haveMarker) throw DynamicException("ERC20 auxiliary snapshot is partial: marker missing");
    if (snapshotCounter > snapshotAddressCount) throw DynamicException("ERC20 auxiliary snapshot has an impossible counter/vector relation");
    if (static_cast<uint64_t>(addressEntries.size()) != snapshotAddressCount) throw DynamicException("ERC20 auxiliary snapshot address count mismatch");
    if (static_cast<uint64_t>(valueEntries.size()) != snapshotValueCount) throw DynamicException("ERC20 auxiliary snapshot value count mismatch");

    // Allocation is bounded by the already-materialized records: the counts
    // must match the record count before any vector is sized from them.
    AuxiliarySnapshot snapshot{snapshotProvenance, snapshotCounter, {}, {}};
    snapshot.addresses.resize(static_cast<std::size_t>(snapshotAddressCount));
    std::vector<bool> seenAddresses(static_cast<std::size_t>(snapshotAddressCount), false);
    for (const auto& entry : addressEntries) {
      const uint64_t index = auxReadBe64(entry.key, 1);
      if (index >= snapshotAddressCount) throw DynamicException("ERC20 auxiliary snapshot address index is out of range");
      if (seenAddresses[static_cast<std::size_t>(index)]) throw DynamicException("ERC20 auxiliary snapshot has a duplicate address index");
      seenAddresses[static_cast<std::size_t>(index)] = true;
      snapshot.addresses[static_cast<std::size_t>(index)] = Address(entry.value);
    }
    for (bool seen : seenAddresses) {
      if (!seen) throw DynamicException("ERC20 auxiliary snapshot has a missing address index");
    }

    std::set<Bytes> seenValueKeys;
    snapshot.values.reserve(static_cast<std::size_t>(snapshotValueCount));
    for (const auto& entry : valueEntries) {
      if (!seenValueKeys.insert(entry.key).second) throw DynamicException("ERC20 auxiliary snapshot has a duplicate value index");
      const uint256_t outer = auxReadBe256(entry.key, 1);
      if (outer > static_cast<uint256_t>(snapshotAddressCount)) throw DynamicException("ERC20 auxiliary snapshot value index is out of range");
      const Bytes addressBytes(entry.key.begin() + 33, entry.key.end());
      snapshot.values.emplace_back(outer, Address(addressBytes), auxReadBe256(entry.value, 0));
    }
    return snapshot;
  }
}

ERC20::ERC20(const Address& address, const DB& db)
: DynamicContract(address, db), name_(this), symbol_(this), decimals_(this),
  totalSupply_(this), balances_(this), allowed_(this)
  #ifndef BUILD_TESTNET
   ,counter_(this), values_(this), addresses_(this)
  #endif
{
  this->name_ = StrConv::bytesToString(db.get(std::string("name_"), this->getDBPrefix()));
  this->symbol_ = StrConv::bytesToString(db.get(std::string("symbol_"), this->getDBPrefix()));
  this->decimals_ = UintConv::bytesToUint8(db.get(std::string("decimals_"), this->getDBPrefix()));
  this->totalSupply_ = UintConv::bytesToUint256(db.get(std::string("totalSupply_"), this->getDBPrefix()));
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("balances_"))) {
    this->balances_[Address(dbEntry.key)] = Utils::fromBigEndian<uint256_t>(dbEntry.value);
  }
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("allowed_"))) {
    View<Bytes> key(dbEntry.key);
    Address owner(key.subspan(0,20));
    Address spender(key.subspan(20));
    this->allowed_[owner][spender] = UintConv::bytesToUint256(dbEntry.value);
  }
  #ifndef BUILD_TESTNET
    // A missing auxiliary prefix is the historical snapshot shape. A present
    // prefix must be a complete, validated, versioned snapshot.
    this->loadAuxiliarySnapshot_(db);
  #endif

  this->name_.commit();
  this->symbol_.commit();
  this->decimals_.commit();
  this->totalSupply_.commit();
  this->balances_.commit();
  this->allowed_.commit();
  #ifndef BUILD_TESTNET
    this->counter_.commit();
    this->values_.commit();
    this->addresses_.commit();
  #endif

  this->registerContractFunctions();

  this->name_.enableRegister();
  this->symbol_.enableRegister();
  this->decimals_.enableRegister();
  this->totalSupply_.enableRegister();
  this->balances_.enableRegister();
  this->allowed_.enableRegister();
  #ifndef BUILD_TESTNET
    this->counter_.enableRegister();
    this->values_.enableRegister();
    this->addresses_.enableRegister();
  #endif
}

ERC20::ERC20(
  const std::string& erc20name_, const std::string& erc20symbol_,
  const uint8_t& erc20decimals_, const uint256_t& mintValue,
  const Address& address, const Address& creator, const uint64_t& chainId
) : DynamicContract("ERC20", address, creator, chainId),
  name_(this), symbol_(this), decimals_(this), totalSupply_(this), balances_(this), allowed_(this)
  #ifndef BUILD_TESTNET
    , counter_(this), values_(this), addresses_(this)
  #endif
{
  this->name_ = erc20name_;
  this->symbol_ = erc20symbol_;
  this->decimals_ = erc20decimals_;
  this->mintValue_(creator, mintValue);

  this->name_.commit();
  this->symbol_.commit();
  this->decimals_.commit();
  this->totalSupply_.commit();
  this->balances_.commit();
  this->allowed_.commit();
  #ifndef BUILD_TESTNET
    this->counter_.commit();
    this->values_.commit();
    this->addresses_.commit();
  #endif

  this->registerContractFunctions();

  this->name_.enableRegister();
  this->symbol_.enableRegister();
  this->decimals_.enableRegister();
  this->totalSupply_.enableRegister();
  this->balances_.enableRegister();
  this->allowed_.enableRegister();
  #ifndef BUILD_TESTNET
    this->counter_.enableRegister();
    this->values_.enableRegister();
    this->addresses_.enableRegister();
  #endif
}

ERC20::ERC20(
  const std::string &derivedTypeName, const std::string& erc20name_, const std::string& erc20symbol_,
  const uint8_t& erc20decimals_, const uint256_t& mintValue,
  const Address& address, const Address& creator, const uint64_t& chainId
) : DynamicContract(derivedTypeName, address, creator, chainId),
    name_(this), symbol_(this), decimals_(this), totalSupply_(this), balances_(this), allowed_(this)
  #ifndef BUILD_TESTNET
    , counter_(this), values_(this), addresses_(this)
  #endif
{
  this->name_ = erc20name_;
  this->symbol_ = erc20symbol_;
  this->decimals_ = erc20decimals_;
  this->mintValue_(creator, mintValue);

  this->name_.commit();
  this->symbol_.commit();
  this->decimals_.commit();
  this->totalSupply_.commit();
  this->balances_.commit();
  this->allowed_.commit();
  #ifndef BUILD_TESTNET
    this->counter_.commit();
    this->values_.commit();
    this->addresses_.commit();
  #endif

  this->registerContractFunctions();

  this->name_.enableRegister();
  this->symbol_.enableRegister();
  this->decimals_.enableRegister();
  this->totalSupply_.enableRegister();
  this->balances_.enableRegister();
  this->allowed_.enableRegister();
  #ifndef BUILD_TESTNET
    this->counter_.enableRegister();
    this->values_.enableRegister();
    this->addresses_.enableRegister();
  #endif
}

#ifndef BUILD_TESTNET

void ERC20::loadAuxiliarySnapshot_(const DB& db) {
  const Bytes prefix = this->getNewPrefix("erc20_aux_");
  const std::vector<DBEntry> entries = db.getBatch(prefix);
  if (entries.empty()) {
    // Legacy snapshot: auxiliary fields were never written. Record that the
    // empty auxiliary state is a restoration, not a faithful complete snapshot.
    this->auxiliaryProvenance_ = AUX_PROVENANCE_LEGACY;
    return;
  }

  const AuxiliarySnapshot snapshot = decodeAuxiliaryRecords(entries);

  // Publish only after the complete snapshot has validated.
  this->auxiliaryProvenance_ = snapshot.provenance;
  this->counter_ = snapshot.counter;
  this->addresses_.reserve(snapshot.addresses.size());
  for (const auto& address : snapshot.addresses) this->addresses_.push_back(address);
  for (const auto& [outer, address, value] : snapshot.values) this->values_[outer][address] = value;
}

void ERC20::validateAuxiliaryRecordsForTest(const std::vector<DBEntry>& entries) {
  (void)decodeAuxiliaryRecords(entries);
}

#endif

void ERC20::registerContractFunctions() {
  registerContract();
  // We need to register the member functions separately
  // because ERC20 derives from multiple standard interfaces
  // IERC20Metadata
  this->registerMemberFunctions(
    std::make_tuple("name", &ERC20::name, FunctionTypes::View, this),
    std::make_tuple("symbol", &ERC20::symbol, FunctionTypes::View, this),
    std::make_tuple("decimals", &ERC20::decimals, FunctionTypes::View, this)
  );
  // IERC20
  this->registerMemberFunctions(
    std::make_tuple("totalSupply", &ERC20::totalSupply, FunctionTypes::View, this),
    std::make_tuple("balanceOf", &ERC20::balanceOf, FunctionTypes::View, this),
    std::make_tuple("allowance", &ERC20::allowance, FunctionTypes::View, this),
    std::make_tuple("transfer", &ERC20::transfer, FunctionTypes::NonPayable, this),
    std::make_tuple("approve", &ERC20::approve, FunctionTypes::NonPayable, this),
    std::make_tuple("transferFrom", &ERC20::transferFrom, FunctionTypes::NonPayable, this)
  );
  #ifndef BUILD_TESTNET
    this->registerMemberFunctions(
      std::make_tuple("generate", &ERC20::generate, FunctionTypes::NonPayable, this),
      std::make_tuple("addall", &ERC20::addall, FunctionTypes::NonPayable, this)
    );
  #endif
}

#ifndef BUILD_TESTNET

void ERC20::generate(const std::vector<Address> &addresses) {
  // Disabled after the last legacy height, before any state change.
  if (this->isPostLegacyNativeFrame()) throw DynamicException("ERC20::generate: disabled after the last legacy height");
  this->counter_ = addresses.size();
  for (const auto& address : addresses) {
    this->values_[this->counter_.get()][address] = 0;
    this->addresses_.push_back(address);
  }
  return;
}

void ERC20::addall() {
  // Disabled after the last legacy height, before any state change.
  if (this->isPostLegacyNativeFrame()) throw DynamicException("ERC20::addall: disabled after the last legacy height");
  for (uint64_t i = 0; i < this->counter_.get(); i++) {
    // Use this->address_.at() CONST, we need to enforce constness
    this->values_[i][std::as_const(this->addresses_).at(i)] += 1;
  }
  return;
}

#endif

void ERC20::mintValue_(const Address& address, const uint256_t& value) {
  if (this->isPostLegacyNativeFrame()) {
    changeEntryWithoutAlias(balances_, address, [&value](uint256_t& balance) { balance += value; });
  } else {
    balances_[address] += value;
  }
  totalSupply_ += value;
  // TODO: Allow contract events during constructor, mintValue_ is called during constructor.
  // this->Transfer(Address(), address, value);
}

void ERC20::mint_(const Address& address, const uint256_t& value) {
  if (this->isPostLegacyNativeFrame()) {
    changeEntryWithoutAlias(balances_, address, [&value](uint256_t& balance) { balance += value; });
  } else {
    balances_[address] += value;
  }
  totalSupply_ += value;
  this->Transfer(Address(), address, value);
}

void ERC20::burnValue_(const Address& address, const uint256_t& value) {
  if (this->isPostLegacyNativeFrame()) {
    changeEntryWithoutAlias(balances_, address, [&value](uint256_t& balance) { balance -= value; });
  } else {
    balances_[address] -= value;
  }
  totalSupply_ -= value;
  this->Transfer(address, Address(), value);
}

// Creator-sized strings pay per returned word after the last legacy height,
// before the copy (inherited by ERC20Mintable, NativeWrapper and DEXV2Pair).
std::string ERC20::name() const {
  this->chargeReturnedBytes(this->name_.size());
  return this->name_.get();
}

std::string ERC20::symbol() const {
  this->chargeReturnedBytes(this->symbol_.size());
  return this->symbol_.get();
}

uint8_t ERC20::decimals() const { return this->decimals_.get(); }

uint256_t ERC20::totalSupply() const { return this->totalSupply_.get(); }

uint256_t ERC20::balanceOf(const Address& owner) const {
  const auto& it = std::as_const(this->balances_).find(owner);
  return (it == this->balances_.cend()) ? 0 : it->second;
}

bool ERC20::transfer(const Address &to, const uint256_t &value) {
  if (this->isPostLegacyNativeFrame()) {
    // Same entries, values and order as below, without aliases.
    changeEntryWithoutAlias(this->balances_, this->getCaller(), [&value](uint256_t& balance) { balance -= value; });
    changeEntryWithoutAlias(this->balances_, to, [&value](uint256_t& balance) { balance += value; });
  } else {
    this->balances_[this->getCaller()] -= value;
    this->balances_[to] += value;
  }
  this->Transfer(this->getCaller(), to, value);
  return true;
}

bool ERC20::approve(const Address &spender, const uint256_t &value) {
  if (this->isPostLegacyNativeFrame()) {
    // Journal only this allowance entry, not the owner's whole map.
    this->allowed_.assignNested(this->getCaller(), spender, value);
  } else {
    this->allowed_[this->getCaller()][spender] = value;
  }
  this->Approval(this->getCaller(), spender, value);
  return true;
}

uint256_t ERC20::allowance(const Address& owner, const Address& spender) const {
  uint256_t ret = 0;
  if (const auto& it = std::as_const(this->allowed_).find(owner); it != this->allowed_.cend()) {
    if (const auto& it2 = it->second.find(spender); it2 != it->second.cend()) ret = it2->second;
  }
  return ret;
}

bool ERC20::transferFrom(
  const Address &from, const Address &to, const uint256_t &value
) {
  if (this->isPostLegacyNativeFrame()) {
    // Same checked subtraction and resulting entry as below, but
    // only this allowance entry is journaled. An insufficient allowance
    // throws before any write; the legacy form's provisional entries were
    // always discarded by the failed native frame.
    uint256_t remaining = 0;
    if (const auto it = std::as_const(this->allowed_).find(from); it != this->allowed_.cend()) {
      if (const auto it2 = it->second.find(this->getCaller()); it2 != it->second.cend()) remaining = it2->second;
    }
    remaining -= value;
    this->allowed_.assignNested(from, this->getCaller(), remaining);
  } else {
    this->allowed_[from][this->getCaller()] -= value;
  }
  if (this->isPostLegacyNativeFrame()) {
    // Same entries, values and order as below, without aliases.
    changeEntryWithoutAlias(this->balances_, from, [&value](uint256_t& balance) { balance -= value; });
    changeEntryWithoutAlias(this->balances_, to, [&value](uint256_t& balance) { balance += value; });
  } else {
    this->balances_[from] -= value;
    this->balances_[to] += value;
  }
  this->Transfer(from, to, value);
  return true;
}

DBBatch ERC20::dump() const
{
  DBBatch dbBatch = BaseContract::dump();

  // Name, Symbol, Decimals, Total Supply
  dbBatch.push_back(StrConv::stringToBytes("name_"), StrConv::stringToBytes(name_.get()), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("symbol_"), StrConv::stringToBytes(symbol_.get()), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("decimals_"), UintConv::uint8ToBytes(decimals_.get()), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("totalSupply_"), UintConv::uint256ToBytes(totalSupply_.get()), this->getDBPrefix());
  // Balances
  for (auto it = balances_.cbegin(); it != balances_.cend(); ++it) {
    const auto& key = it->first;
    Bytes value = Utils::uintToBytes(it->second);
    dbBatch.push_back(key, value, this->getNewPrefix("balances_"));
  }
  // Allowed
  for (auto i = allowed_.cbegin(); i != allowed_.cend(); ++i) {
    for (auto j = i->second.cbegin(); j != i->second.cend(); ++j) {
      // Key = Address + Address, Value = uint256_t
      auto key = i->first.asBytes();
      Utils::appendBytes(key, j->first.asBytes());
      dbBatch.push_back(key, UintConv::uint256ToBytes(j->second), this->getNewPrefix("allowed_"));
    }
  }
  #ifndef BUILD_TESTNET
    // Auxiliary snapshot: a single noncolliding, versioned, presence-marked
    // prefix with fixed-width canonical big-endian keys. Explicit zero-valued
    // relation entries are iterated and persisted; relation records are sorted
    // by canonical key so hash iteration order never defines the logical digest.
    const Bytes auxPrefix = this->getNewPrefix("erc20_aux_");
    const uint64_t addressCount = static_cast<uint64_t>(std::distance(addresses_.cbegin(), addresses_.cend()));
    uint64_t valueCount = 0;
    for (auto outerIt = values_.cbegin(); outerIt != values_.cend(); ++outerIt) {
      const uint64_t entryCount = static_cast<uint64_t>(outerIt->second.size());
      if (valueCount > std::numeric_limits<uint64_t>::max() - entryCount) throw DynamicException("ERC20 auxiliary snapshot value count overflow");
      valueCount += entryCount;
    }
    const std::size_t addressableValueCount = static_cast<std::size_t>(valueCount);
    if (static_cast<uint64_t>(addressableValueCount) != valueCount) throw DynamicException("ERC20 auxiliary snapshot value count is not addressable");

    Bytes markerValue;
    markerValue.reserve(AUX_MARKER_SIZE);
    markerValue.insert(markerValue.end(), AUX_MAGIC.begin(), AUX_MAGIC.end());
    markerValue.push_back(AUX_VERSION);
    markerValue.push_back(auxiliaryProvenance_);
    Utils::appendBytes(markerValue, auxBe64(counter_.get()));
    Utils::appendBytes(markerValue, auxBe64(addressCount));
    Utils::appendBytes(markerValue, auxBe64(valueCount));
    const Bytes markerKey{AUX_TAG_MARKER};
    dbBatch.push_back(markerKey, markerValue, auxPrefix);

    uint64_t addressIndex = 0;
    for (auto it = addresses_.cbegin(); it != addresses_.cend(); ++it, ++addressIndex) {
      Bytes key;
      key.reserve(9);
      key.push_back(AUX_TAG_ADDRESS);
      Utils::appendBytes(key, auxBe64(addressIndex));
      const Bytes value = it->asBytes();
      if (value.size() != 20) throw DynamicException("ERC20 auxiliary address has an invalid length");
      dbBatch.push_back(key, value, auxPrefix);
    }

    struct AuxiliaryValueRecord {
      Bytes key;
      Bytes value;
    };
    std::vector<AuxiliaryValueRecord> records;
    records.reserve(addressableValueCount);
    for (auto outerIt = values_.cbegin(); outerIt != values_.cend(); ++outerIt) {
      const Bytes outerKey = auxBe256(outerIt->first);
      for (auto innerIt = outerIt->second.cbegin(); innerIt != outerIt->second.cend(); ++innerIt) {
        Bytes key;
        key.reserve(53);
        key.push_back(AUX_TAG_VALUE);
        Utils::appendBytes(key, outerKey);
        const Bytes addressBytes = innerIt->first.asBytes();
        if (addressBytes.size() != 20) throw DynamicException("ERC20 auxiliary value address has an invalid length");
        Utils::appendBytes(key, addressBytes);
        records.push_back(AuxiliaryValueRecord{std::move(key), auxBe256(innerIt->second)});
      }
    }
    std::sort(records.begin(), records.end(), [](const AuxiliaryValueRecord& a, const AuxiliaryValueRecord& b) {
      return a.key < b.key;
    });
    for (const auto& record : records) dbBatch.push_back(record.key, record.value, auxPrefix);
  #endif
  return dbBatch;
}

