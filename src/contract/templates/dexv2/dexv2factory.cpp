/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "dexv2factory.h"
#include "dexv2pair.h"

#include "../../../utils/uintconv.h"
#include "../../../utils/strconv.h"
#include "../../costs.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  // Canonical, versioned encoding of the getPair_ nested relation.
  // A record key is "v1_" + tokenA (20) + tokenB (20); a record value is the
  // fixed-width 20-byte pair address. One manifest row carries the record count
  // (8-byte big-endian) followed by the digest of every sorted record. Both
  // directions of a pair are stored, so each direction keeps its own row.
  constexpr std::string_view RELATION_MANIFEST_KEY = "v1_manifest_";
  constexpr size_t RELATION_RECORD_KEY_WIDTH = 43;  // 3 + 20 + 20
  constexpr size_t RELATION_RECORD_VALUE_WIDTH = 20;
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

DEXV2Factory::DEXV2Factory(const Address &address, const DB& db
) : DynamicContract(address, db), feeTo_(this), feeToSetter_(this),
  allPairs_(this), getPair_(this)
{
  this->feeTo_ = Address(db.get(std::string("feeTo_"), this->getDBPrefix()));
  this->feeToSetter_ = Address(db.get(std::string("feeToSetter_"), this->getDBPrefix()));
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("allPairs_"))) {
    this->allPairs_.push_back(Address(dbEntry.value));
  }
  const Bytes relationPrefix = this->getNewPrefix("getPair_");
  std::vector<std::pair<Bytes, Bytes>> relationRecords;
  std::set<Bytes> seenRelationKeys;
  bool hasManifest = false;
  Bytes manifestValue;
  for (const auto& dbEntry : db.getBatch(relationPrefix)) {
    const Bytes key(dbEntry.key.cbegin(), dbEntry.key.cend());
    const Bytes value(dbEntry.value.cbegin(), dbEntry.value.cend());
    if (isManifestRelationKey(key)) {
      if (hasManifest) throw DynamicException("DEXV2Factory: Duplicate getPair_ manifest");
      hasManifest = true;
      manifestValue = value;
      continue;
    }
    if (key.size() >= 3 && key[0] == 'v' && key[1] >= '0' && key[1] <= '9' && key[2] == '_') {
      if (key[1] != '1') throw DynamicException("DEXV2Factory: Unsupported getPair_ record version");
      if (key.size() != RELATION_RECORD_KEY_WIDTH)
        throw DynamicException("DEXV2Factory: Malformed getPair_ record key width");
      if (value.size() != RELATION_RECORD_VALUE_WIDTH)
        throw DynamicException("DEXV2Factory: Malformed getPair_ record value width");
      if (!seenRelationKeys.insert(key).second)
        throw DynamicException("DEXV2Factory: Duplicate getPair_ record");
      relationRecords.emplace_back(key, value);
      continue;
    }
    throw DynamicException("DEXV2Factory: Legacy or malformed getPair_ record");
  }
  if (!hasManifest) throw DynamicException("DEXV2Factory: Missing getPair_ manifest");
  if (manifestValue.size() != RELATION_MANIFEST_VALUE_WIDTH)
    throw DynamicException("DEXV2Factory: Malformed getPair_ manifest width");
  const uint64_t recordCount = Utils::fromBigEndian<uint64_t>(View<Bytes>(manifestValue).subspan(0, 8));
  if (recordCount != static_cast<uint64_t>(relationRecords.size()))
    throw DynamicException("DEXV2Factory: getPair_ manifest count mismatch");
  const Bytes digest = relationDigest(relationRecords).asBytes();
  if (!std::equal(digest.cbegin(), digest.cend(), manifestValue.cbegin() + 8))
    throw DynamicException("DEXV2Factory: getPair_ manifest digest mismatch");

  for (const auto& record : relationRecords) {
    const View<Bytes> recordKey(record.first);
    const Address tokenA(recordKey.subspan(3, 20));
    const Address tokenB(recordKey.subspan(23, 20));
    const Address pair(View<Bytes>(record.second));
    // Build the complete per-token map locally and write it back through the
    // journaled outer map instead of mutating the nested map in place.
    const auto pairs = this->getPair_.get();
    boost::unordered_flat_map<Address, Address, SafeHash> tokenPairs;
    if (auto it = pairs.find(tokenA); it != pairs.end()) tokenPairs = it->second;
    tokenPairs.insert_or_assign(tokenB, pair);
    this->getPair_.insert_or_assign(tokenA, std::move(tokenPairs));
  }

  this->feeTo_.commit();
  this->feeToSetter_.commit();
  this->allPairs_.commit();
  this->getPair_.commit();

  this->registerContractFunctions();

  this->feeTo_.enableRegister();
  this->feeToSetter_.enableRegister();
  this->allPairs_.enableRegister();
  this->getPair_.enableRegister();
}

DEXV2Factory::DEXV2Factory(
  const Address& feeToSetter,
  const Address &address, const Address &creator, const uint64_t &chainId
) : DynamicContract("DEXV2Factory", address, creator, chainId),
  feeTo_(this), feeToSetter_(this), allPairs_(this), getPair_(this)
{
  this->feeToSetter_ = feeToSetter;

  this->feeTo_.commit();
  this->feeToSetter_.commit();
  this->allPairs_.commit();
  this->getPair_.commit();

  this->registerContractFunctions();

  this->feeTo_.enableRegister();
  this->feeToSetter_.enableRegister();
  this->allPairs_.enableRegister();
  this->getPair_.enableRegister();
}

DEXV2Factory::~DEXV2Factory() {};

void DEXV2Factory::registerContractFunctions() {
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("feeTo", &DEXV2Factory::feeTo, FunctionTypes::View, this),
    std::make_tuple("feeToSetter", &DEXV2Factory::feeToSetter, FunctionTypes::View, this),
    std::make_tuple("allPairs", &DEXV2Factory::allPairs, FunctionTypes::View, this),
    std::make_tuple("allPairsLength", &DEXV2Factory::allPairsLength, FunctionTypes::View, this),
    std::make_tuple("getPair", &DEXV2Factory::getPair, FunctionTypes::View, this),
    std::make_tuple("getPairByIndex", &DEXV2Factory::getPairByIndex, FunctionTypes::View, this),
    std::make_tuple("createPair", &DEXV2Factory::createPair, FunctionTypes::NonPayable, this),
    std::make_tuple("setFeeTo", &DEXV2Factory::setFeeTo, FunctionTypes::NonPayable, this),
    std::make_tuple("setFeeToSetter", &DEXV2Factory::setFeeToSetter, FunctionTypes::NonPayable, this)
  );
}

Address DEXV2Factory::feeTo() const { return this->feeTo_.get(); }

Address DEXV2Factory::feeToSetter() const { return this->feeToSetter_.get(); }

std::vector<Address> DEXV2Factory::allPairs() const {
  // Per-pair gas from height 11, charged before the copy.
  this->chargeNativeWork(this->allPairs_.size(), DEXV2_PAIR_ITEM_COST);
  return this->allPairs_.get();
}

uint64_t DEXV2Factory::allPairsLength() const { return this->allPairs_.size(); }

Address DEXV2Factory::getPair(const Address& tokenA, const Address& tokenB) const {
  if (auto it = this->getPair_.find(tokenA); it != this->getPair_.cend()) {
    if (auto itt = it->second.find(tokenB); itt != it->second.cend()) return itt->second;
  }
  return Address();
}

Address DEXV2Factory::getPairByIndex(const uint64_t& index) const {
  if (index >= this->allPairs_.size()) return Address();
  return this->allPairs_[index];
}

Address DEXV2Factory::createPair(const Address& tokenA, const Address& tokenB) {
  if (tokenA == tokenB) throw DynamicException("DEXV2Factory::createPair: IDENTICAL_ADDRESSES");
  auto& token0 = (tokenA < tokenB) ? tokenA : tokenB;
  auto& token1 = (tokenA < tokenB) ? tokenB : tokenA;
  if (token0 == Address()) throw DynamicException("DEXV2Factory::createPair: ZERO_ADDRESS");
  if (this->getPair(token0, token1) != Address()) throw DynamicException("DEXV2Factory::createPair: PAIR_EXISTS");
  auto pair = this->callCreateContract<DEXV2Pair>();
  this->callContractFunction(pair, &DEXV2Pair::initialize, token0, token1);
  if (this->isPostLegacyNativeFrame()) {
    // Journal only these two inner entries, so no later frame of
    // the transaction copies either token's whole inner map.
    getPair_.assignNested(token0, token1, pair);
    getPair_.assignNested(token1, token0, pair);
  } else {
    getPair_[token0][token1] = pair;
    getPair_[token1][token0] = pair;
  }
  allPairs_.push_back(pair);
  return pair;
}

void DEXV2Factory::setFeeTo(const Address& feeTo) {
  // The stored feeToSetter is the only authorized caller. The comparison runs
  // before the assignment so a rejected call publishes no state change.
  if (this->feeToSetter_.get() != this->getCaller()) {
    throw DynamicException("DEXV2Factory::setFeeTo: FORBIDDEN");
  }
  this->feeTo_ = feeTo;
}

void DEXV2Factory::setFeeToSetter(const Address& feeToSetter) {
  // The role is transferable: whoever currently occupies feeToSetter_ (as read
  // from storage at call time) may hand it to another address. Unauthorized
  // callers are rejected before the mutation.
  if (this->feeToSetter_.get() != this->getCaller()) {
    throw DynamicException("DEXV2Factory::setFeeToSetter: FORBIDDEN");
  }
  this->feeToSetter_ = feeToSetter;
}

DBBatch DEXV2Factory::dump() const {
  DBBatch dbBatch = BaseContract::dump();
  uint32_t i = 0;

  dbBatch.push_back(StrConv::stringToBytes("feeTo_"), this->feeTo_.get().view(), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("feeToSetter_"), this->feeToSetter_.get().view(), this->getDBPrefix());

  for (const auto& address : this->allPairs_.get()) {
    dbBatch.push_back(UintConv::uint32ToBytes(i), address.view(), this->getNewPrefix("allPairs_"));
    i++;
  }

  const Bytes relationPrefix = this->getNewPrefix("getPair_");
  std::vector<std::pair<Bytes, Bytes>> relationRecords;
  for (auto tokenA = this->getPair_.cbegin(); tokenA != this->getPair_.cend(); tokenA++) {
    for (auto tokenB = tokenA->second.cbegin(); tokenB != tokenA->second.cend(); tokenB++) {
      Bytes key;
      key.reserve(RELATION_RECORD_KEY_WIDTH);
      Utils::appendBytes(key, Bytes{'v', '1', '_'});
      Utils::appendBytes(key, tokenA->first.asBytes());
      Utils::appendBytes(key, tokenB->first.asBytes());
      Bytes value = tokenB->second.asBytes();
      dbBatch.push_back(key, value, relationPrefix);
      relationRecords.emplace_back(std::move(key), std::move(value));
    }
  }
  dbBatch.push_back(Bytes(RELATION_MANIFEST_KEY.cbegin(), RELATION_MANIFEST_KEY.cend()),
    relationManifestValue(relationRecords), relationPrefix);

  return dbBatch;
}

