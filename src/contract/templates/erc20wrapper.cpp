/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "erc20wrapper.h"

ERC20Wrapper::ERC20Wrapper(const Address& contractAddress, const DB& db
) : DynamicContract(contractAddress, db), tokensAndBalances_(this)
{
  for (const auto& dbEntry : db.getBatch(this->getNewPrefix("tokensAndBalances_"))) {
    View<Bytes> valueView(dbEntry.value);
    const Address token(dbEntry.key);
    const Address user(valueView.subspan(0, 20));
    // Build the complete per-token map locally and write it back through the
    // journaled outer map instead of mutating the nested map in place.
    const auto claims = this->tokensAndBalances_.get();
    boost::unordered_flat_map<Address, uint256_t, SafeHash> userClaims;
    if (auto it = claims.find(token); it != claims.end()) userClaims = it->second;
    userClaims.insert_or_assign(user, Utils::fromBigEndian<uint256_t>(valueView.subspan(20)));
    this->tokensAndBalances_.insert_or_assign(token, std::move(userClaims));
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
  const auto claims = this->tokensAndBalances_.get();
  boost::unordered_flat_map<Address, uint256_t, SafeHash> userClaims;
  if (auto it = claims.find(token); it != claims.end()) userClaims = it->second;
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
  this->callContractFunctionChecked(token, &ERC20::transfer, caller, value);
  const uint256_t reserveAfter = this->getContractBalance(token);
  if (reserveAfter != reserveBefore - value)
    throw DynamicException("ERC20Wrapper: Reserve movement does not match withdraw amount");
  const uint256_t recipientAfter = this->callContractViewFunction(token, &ERC20::balanceOf, caller);
  if (recipientAfter < recipientBefore || recipientAfter - recipientBefore != value)
    throw DynamicException("ERC20Wrapper: Recipient movement does not match withdraw amount");
  this->setUserBalance(token, caller, userBalance - value);
}

void ERC20Wrapper::transferTo(const Address& token, const Address& to, const uint256_t& value) {
  const Address caller = this->getCaller();
  const uint256_t userBalance = this->getUserBalance(token, caller);
  if (userBalance < value) throw DynamicException("ERC20Wrapper: Not enough balance");
  const uint256_t reserveBefore = this->getContractBalance(token);
  if (reserveBefore < value) throw DynamicException("ERC20Wrapper: Not enough reserve");
  const uint256_t recipientBefore = this->callContractViewFunction(token, &ERC20::balanceOf, to);
  this->callContractFunctionChecked(token, &ERC20::transfer, to, value);
  const uint256_t reserveAfter = this->getContractBalance(token);
  if (reserveAfter != reserveBefore - value)
    throw DynamicException("ERC20Wrapper: Reserve movement does not match transfer amount");
  const uint256_t recipientAfter = this->callContractViewFunction(token, &ERC20::balanceOf, to);
  if (recipientAfter < recipientBefore || recipientAfter - recipientBefore != value)
    throw DynamicException("ERC20Wrapper: Recipient movement does not match transfer amount");
  this->setUserBalance(token, caller, userBalance - value);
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
  for (auto i = tokensAndBalances_.cbegin(); i != tokensAndBalances_.cend(); ++i) {
    for (auto j = i->second.cbegin(); j != i->second.cend(); ++j) {
      const auto& key = i->first;
      Bytes value = j->first.asBytes();
      Utils::appendBytes(value, Utils::uintToBytes(j->second));
      dbBatch.push_back(key, value, this->getNewPrefix("tokensAndBalances_"));
    }
  }
  return dbBatch;
}
