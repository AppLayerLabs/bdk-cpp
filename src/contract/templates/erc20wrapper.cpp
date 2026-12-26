/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "erc20wrapper.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "../../utils/strconv.h"
#include "../../utils/uintconv.h"

namespace {
  // Canonical, versioned encoding of the tokensAndBalances_ nested relation.
  // A record key is "v1_" + token (20) + user (20); a record value is the
  // fixed-width 32-byte big-endian claim. One manifest row carries the record
  // count (8-byte big-endian) followed by the digest of every sorted record.
  constexpr std::string_view RELATION_MANIFEST_KEY = "v1_manifest_";
  constexpr size_t RELATION_RECORD_KEY_WIDTH = 43;  // 3 + 20 + 20
  constexpr size_t RELATION_RECORD_VALUE_WIDTH = 32;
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

ERC20Wrapper::ERC20Wrapper(const Address& contractAddress, const DB& db
) : DynamicContract(contractAddress, db), tokensAndBalances_(this)
{
  const Bytes relationPrefix = this->getNewPrefix("tokensAndBalances_");
  std::vector<std::pair<Bytes, Bytes>> records;
  std::set<Bytes> seenKeys;
  bool hasManifest = false;
  Bytes manifestValue;
  for (const auto& dbEntry : db.getBatch(relationPrefix)) {
    const Bytes key(dbEntry.key.cbegin(), dbEntry.key.cend());
    const Bytes value(dbEntry.value.cbegin(), dbEntry.value.cend());
    if (isManifestRelationKey(key)) {
      if (hasManifest) throw DynamicException("ERC20Wrapper: Duplicate tokensAndBalances_ manifest");
      hasManifest = true;
      manifestValue = value;
      continue;
    }
    if (key.size() >= 3 && key[0] == 'v' && key[1] >= '0' && key[1] <= '9' && key[2] == '_') {
      if (key[1] != '1') throw DynamicException("ERC20Wrapper: Unsupported tokensAndBalances_ record version");
      if (key.size() != RELATION_RECORD_KEY_WIDTH)
        throw DynamicException("ERC20Wrapper: Malformed tokensAndBalances_ record key width");
      if (value.size() != RELATION_RECORD_VALUE_WIDTH)
        throw DynamicException("ERC20Wrapper: Malformed tokensAndBalances_ record value width");
      if (!seenKeys.insert(key).second)
        throw DynamicException("ERC20Wrapper: Duplicate tokensAndBalances_ record");
      records.emplace_back(key, value);
      continue;
    }
    throw DynamicException("ERC20Wrapper: Legacy or malformed tokensAndBalances_ record");
  }
  if (!hasManifest) throw DynamicException("ERC20Wrapper: Missing tokensAndBalances_ manifest");
  if (manifestValue.size() != RELATION_MANIFEST_VALUE_WIDTH)
    throw DynamicException("ERC20Wrapper: Malformed tokensAndBalances_ manifest width");
  const uint64_t recordCount = Utils::fromBigEndian<uint64_t>(View<Bytes>(manifestValue).subspan(0, 8));
  if (recordCount != static_cast<uint64_t>(records.size()))
    throw DynamicException("ERC20Wrapper: tokensAndBalances_ manifest count mismatch");
  const Bytes digest = relationDigest(records).asBytes();
  if (!std::equal(digest.cbegin(), digest.cend(), manifestValue.cbegin() + 8))
    throw DynamicException("ERC20Wrapper: tokensAndBalances_ manifest digest mismatch");

  // Collect every record in one local map and store each token once. get()
  // copies the whole nested map, so calling it per record made loading quadratic.
  decltype(this->tokensAndBalances_.get()) loadedClaims;
  for (const auto& record : records) {
    const View<Bytes> recordKey(record.first);
    const Address token(recordKey.subspan(3, 20));
    const Address user(recordKey.subspan(23, 20));
    const uint256_t claim = Utils::fromBigEndian<uint256_t>(View<Bytes>(record.second));
    loadedClaims[token].insert_or_assign(user, claim);
  }
  for (const auto& [token, userClaims] : loadedClaims) {
    this->tokensAndBalances_.insert_or_assign(token, userClaims);
  }

  this->tokensAndBalances_.commit();

  registerContractFunctions();

  this->tokensAndBalances_.enableRegister();
}

ERC20Wrapper::ERC20Wrapper(const Address& address, const Address& creator, const uint64_t& chainId
) : DynamicContract("ERC20Wrapper", address, creator, chainId), tokensAndBalances_(this)
{
  this->tokensAndBalances_.commit();

  registerContractFunctions();

  this->tokensAndBalances_.enableRegister();
}

ERC20Wrapper::~ERC20Wrapper() {}

uint256_t ERC20Wrapper::getContractBalance(const Address& token) const {
  return this->callContractViewFunction(token, &ERC20::balanceOf, this->getContractAddress());
}

uint256_t ERC20Wrapper::getUserBalance(const Address& token, const Address& user) const {
  auto it = this->tokensAndBalances_.find(token);
  if (it == this->tokensAndBalances_.cend()) return 0;
  auto itUser = it->second.find(user);
  if (itUser == it->second.cend()) return 0;
  return itUser->second;
}

void ERC20Wrapper::setUserBalance(const Address& token, const Address& user, const uint256_t& value) {
  // Materialize the current per-token map before editing it. get() returns by
  // value, so comparing or dereferencing a find() iterator taken from that
  // temporary after the full expression is undefined behavior and can silently
  // drop every other user's claim. Build the complete replacement map locally,
  // then journal it through SafeUnorderedMap::insert_or_assign so rollback
  // restores the prior inner map (no raw nested-map mutation).
  if (this->isPostLegacyNativeFrame()) {
    // After the last legacy height the token's claims are not copied:
    // write the single (token, user) claim with the
    // single-entry journal. The outer entry is created when absent and the
    // claim inserted or replaced (a zero claim included), exactly the map the
    // legacy branch builds, so results and persisted rows are unchanged; no
    // copy of the token's inner map is made, journaled or logged per frame.
    this->tokensAndBalances_.assignNested(token, user, value);
    return;
  }
  boost::unordered_flat_map<Address, uint256_t, SafeHash> userClaims;
  {
    const auto claims = this->tokensAndBalances_.get();
    if (auto it = claims.find(token); it != claims.end()) userClaims = it->second;
  }
  userClaims.insert_or_assign(user, value);
  this->tokensAndBalances_.insert_or_assign(token, std::move(userClaims));
}

void ERC20Wrapper::withdraw(const Address& token, const uint256_t& value) {
  const Address caller = this->getCaller();
  const uint256_t userBalance = this->getUserBalance(token, caller);
  if (userBalance < value) throw DynamicException("ERC20Wrapper: Not enough balance");
  const uint256_t reserveBefore = this->getContractBalance(token);
  if (reserveBefore < value) throw DynamicException("ERC20Wrapper: Not enough reserve");
  const uint256_t recipientBefore = this->callContractViewFunction(token, &ERC20::balanceOf, caller);
  // Reduce the claim before the token call: a token can call its receiver, and
  // the receiver must not be able to spend the same claim again. A failed call
  // reverts this write too. Up to the last legacy height the order is unchanged.
  const bool claimFirst = this->isPostLegacyNativeFrame();
  if (claimFirst) this->setUserBalance(token, caller, userBalance - value);
  this->callContractFunctionChecked(token, &ERC20::transfer, caller, value);
  const uint256_t reserveAfter = this->getContractBalance(token);
  if (reserveAfter != reserveBefore - value)
    throw DynamicException("ERC20Wrapper: Reserve movement does not match withdraw amount");
  const uint256_t recipientAfter = this->callContractViewFunction(token, &ERC20::balanceOf, caller);
  if (recipientAfter < recipientBefore || recipientAfter - recipientBefore != value)
    throw DynamicException("ERC20Wrapper: Recipient movement does not match withdraw amount");
  if (!claimFirst) this->setUserBalance(token, caller, userBalance - value);
}

void ERC20Wrapper::transferTo(const Address& token, const Address& to, const uint256_t& value) {
  const Address caller = this->getCaller();
  const uint256_t userBalance = this->getUserBalance(token, caller);
  if (userBalance < value) throw DynamicException("ERC20Wrapper: Not enough balance");
  const uint256_t reserveBefore = this->getContractBalance(token);
  if (reserveBefore < value) throw DynamicException("ERC20Wrapper: Not enough reserve");
  const uint256_t recipientBefore = this->callContractViewFunction(token, &ERC20::balanceOf, to);
  // Same order as in withdraw().
  const bool claimFirst = this->isPostLegacyNativeFrame();
  if (claimFirst) this->setUserBalance(token, caller, userBalance - value);
  this->callContractFunctionChecked(token, &ERC20::transfer, to, value);
  const uint256_t reserveAfter = this->getContractBalance(token);
  if (reserveAfter != reserveBefore - value)
    throw DynamicException("ERC20Wrapper: Reserve movement does not match transfer amount");
  const uint256_t recipientAfter = this->callContractViewFunction(token, &ERC20::balanceOf, to);
  if (recipientAfter < recipientBefore || recipientAfter - recipientBefore != value)
    throw DynamicException("ERC20Wrapper: Recipient movement does not match transfer amount");
  if (!claimFirst) this->setUserBalance(token, caller, userBalance - value);
}

void ERC20Wrapper::deposit(const Address& token, const uint256_t& value) {
  const Address caller = this->getCaller();
  const uint256_t reserveBefore = this->getContractBalance(token);
  this->callContractFunctionChecked(token, &ERC20::transferFrom, caller, this->getContractAddress(), value);
  const uint256_t reserveAfter = this->getContractBalance(token);
  if (reserveAfter < reserveBefore || reserveAfter - reserveBefore != value)
    throw DynamicException("ERC20Wrapper: Reserve movement does not match deposit amount");
  this->setUserBalance(token, caller, this->getUserBalance(token, caller) + value);
}

void ERC20Wrapper::registerContractFunctions() {
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("getContractBalance", &ERC20Wrapper::getContractBalance, FunctionTypes::View, this),
    std::make_tuple("getUserBalance", &ERC20Wrapper::getUserBalance, FunctionTypes::View, this),
    std::make_tuple("withdraw", &ERC20Wrapper::withdraw, FunctionTypes::NonPayable, this),
    std::make_tuple("transferTo", &ERC20Wrapper::transferTo, FunctionTypes::NonPayable, this),
    std::make_tuple("deposit", &ERC20Wrapper::deposit, FunctionTypes::NonPayable, this)
  );
}

DBBatch ERC20Wrapper::dump() const {
  DBBatch dbBatch = BaseContract::dump();
  const Bytes relationPrefix = this->getNewPrefix("tokensAndBalances_");
  std::vector<std::pair<Bytes, Bytes>> records;
  for (auto i = tokensAndBalances_.cbegin(); i != tokensAndBalances_.cend(); ++i) {
    for (auto j = i->second.cbegin(); j != i->second.cend(); ++j) {
      Bytes key;
      key.reserve(RELATION_RECORD_KEY_WIDTH);
      Utils::appendBytes(key, Bytes{'v', '1', '_'});
      Utils::appendBytes(key, i->first.asBytes());
      Utils::appendBytes(key, j->first.asBytes());
      Bytes value;
      Utils::appendBytes(value, UintConv::uint256ToBytes(j->second));
      dbBatch.push_back(key, value, relationPrefix);
      records.emplace_back(std::move(key), std::move(value));
    }
  }
  dbBatch.push_back(Bytes(RELATION_MANIFEST_KEY.cbegin(), RELATION_MANIFEST_KEY.cend()),
    relationManifestValue(records), relationPrefix);
  return dbBatch;
}
