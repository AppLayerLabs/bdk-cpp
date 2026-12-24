/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "simplecontract.h"

#include "../../utils/uintconv.h"
#include "../../utils/strconv.h"
#include "../../utils/utils.h"
#include "../costs.h"

#include <limits>

SimpleContract::SimpleContract(
  const std::string& name,
  const uint256_t& number,
  const std::tuple<std::string, uint256_t>& tuple,
  const Address& address,
  const Address& creator,
  const uint64_t& chainId
) : DynamicContract("SimpleContract", address, creator, chainId),
  name_(this), number_(this), tuple_(this)
{
  this->name_ = name;
  this->number_ = number;
  this->tuple_ = tuple;

  this->name_.commit();
  this->number_.commit();
  this->tuple_.commit();

  registerContractFunctions();

  this->name_.enableRegister();
  this->number_.enableRegister();
  this->tuple_.enableRegister();
}

SimpleContract::SimpleContract(
  const Address& address,
  const DB& db
) : DynamicContract(address, db), name_(this), number_(this), tuple_(this) {
  this->name_ = StrConv::bytesToString(db.get(std::string("name_"), this->getDBPrefix()));
  this->number_ = UintConv::bytesToUint256(db.get(std::string("number_"), this->getDBPrefix()));
  this->tuple_ = std::make_tuple(
    StrConv::bytesToString(db.get(std::string("tuple_name"), this->getDBPrefix())),
    UintConv::bytesToUint256(db.get(std::string("tuple_number"), this->getDBPrefix()))
  );

  this->name_.commit();
  this->number_.commit();
  this->tuple_.commit();

  registerContractFunctions();

  this->name_.enableRegister();
  this->number_.enableRegister();
  this->tuple_.enableRegister();
}

SimpleContract::~SimpleContract() {};

void SimpleContract::setName(const std::string& argName) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->name_ = argName;
  this->nameChanged(this->name_.get());
}

void SimpleContract::setNames(const std::vector<std::string>& argName) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->name_ = "";
  for (const auto& name : argName) this->name_ += name;
  this->nameChanged(this->name_.get());
}

void SimpleContract::setNumber(const uint256_t& argNumber) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->number_ = argNumber;
  this->numberChanged(this->number_.get());
}

void SimpleContract::setNumbers(const std::vector<uint256_t>& argNumber) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->number_ = 0;
  for (const auto& number : argNumber) this->number_ += number;
  this->numberChanged(this->number_.get());
}

void SimpleContract::setNamesAndNumbers(
  const std::vector<std::string>& argName, const std::vector<uint256_t>& argNumber
) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->name_ = "";
  this->number_ = 0;
  for (const auto& name : argName) this->name_ += name;
  for (const auto& number : argNumber) this->number_ += number;
  this->nameAndNumberChanged(this->name_.get(), this->number_.get());
}

void SimpleContract::setNamesAndNumbersInTuple(
  const std::vector<std::tuple<std::string, uint256_t>>& argNameAndNumber
) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->name_ = "";
  this->number_ = 0;
  for (const auto& [name, number] : argNameAndNumber) { this->name_ += name; this->number_ += number; }
  this->nameAndNumberTupleChanged(std::make_tuple(this->name_.get(), this->number_.get()));
}

void SimpleContract::setNamesAndNumbersInArrayOfArrays(
  const std::vector<std::vector<std::tuple<std::string, uint256_t>>> &argNameAndNumber
) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->name_ = "";
  this->number_ = 0;
  for (const auto& nameAndNumber : argNameAndNumber) {
    for (const auto& [name, number] : nameAndNumber) { this->name_ += name; this->number_ += number; }
  }
  this->nameAndNumberChanged(this->name_.get(), this->number_.get());
}

void SimpleContract::setTuple(const std::tuple<std::string, uint256_t>& argTuple) {
  if (this->getCaller() != this->getContractCreator()) {
    throw DynamicException("Only contract creator can call this function.");
  }
  this->tuple_ = argTuple;
  this->tupleChanged(std::make_tuple(get<0>(this->tuple_), get<1>(this->tuple_)));
}

// The stored name (set by the creator through setName) pays per
// returned word after the last legacy height, before the copy.
std::string SimpleContract::getName() const {
  this->chargeReturnedBytes(this->name_.size());
  return this->name_.get();
}

namespace {
  // ABI words of one returned copy of a string of `size` bytes held
  // in a dynamic array (element offset + length word + data words).
  uint64_t stringItemWords(std::size_t size) { return 2 + (static_cast<uint64_t>(size) + 31) / 32; }

  // i * i, saturated so a product beyond 256 bits still runs out of gas.
  uint256_t squaredItems(const uint256_t& i) {
    if (i > uint256_t(std::numeric_limits<uint64_t>::max())) return std::numeric_limits<uint256_t>::max();
    return i * i;
  }
}

std::string SimpleContract::getNameNonView() {
  this->chargeReturnedBytes(this->name_.size());
  return this->name_.get();
}

std::vector<std::string> SimpleContract::getNames(const uint256_t& i) const {
  // Per-item gas on the unpaid count i after the last legacy height, before the loop.
  this->chargeNativeWork(i, stringItemWords(this->name_.get().size()) * NATIVE_WORK_WORD_COST);
  std::vector<std::string> names;
  for (uint256_t j = 0; j < i; j++) {
    names.emplace_back(this->name_.get());
  }
  return names;
}

uint256_t SimpleContract::getNumber() const { return this->number_.get(); }

uint256_t SimpleContract::getNumber(const uint256_t& i) const { return this->number_.get() + i; }

std::vector<uint256_t> SimpleContract::getNumbers(const uint256_t& i) const {
  // One word per item after the last legacy height, before the loop.
  this->chargeNativeWork(i, NATIVE_WORK_WORD_COST);
  std::vector<uint256_t> numbers;
  for (uint256_t j = 0; j < i; j++) numbers.emplace_back(this->number_.get());
  return numbers;
}

std::tuple<std::string, uint256_t> SimpleContract::getNameAndNumber() const {
  this->chargeReturnedBytes(this->name_.size());
  return std::make_tuple(this->name_.get(), this->number_.get());
}

std::tuple<std::vector<std::string>, std::vector<uint256_t>>
SimpleContract::getNamesAndNumbers(const uint256_t& i) const {
  // One string item plus one number word per item after the last legacy height.
  this->chargeNativeWork(i, (stringItemWords(this->name_.get().size()) + 1) * NATIVE_WORK_WORD_COST);
  std::vector<std::string> names;
  std::vector<uint256_t> numbers;
  for (uint256_t j = 0; j < i; j++) {
    names.emplace_back(this->name_.get());
    numbers.emplace_back(this->number_.get());
  }
  return std::make_tuple(names, numbers);
}

std::vector<std::tuple<std::string, uint256_t>>
SimpleContract::getNamesAndNumbersInTuple(const uint256_t& i) const {
  // A (string, uint256) tuple element = element offset + string
  // offset + number + string item words, per item after the last legacy height.
  this->chargeNativeWork(i, (stringItemWords(this->name_.get().size()) + 2) * NATIVE_WORK_WORD_COST);
  std::vector<std::tuple<std::string, uint256_t>> namesAndNumbers;
  for (uint256_t j = 0; j < i; j++) {
    namesAndNumbers.emplace_back(this->name_.get(), this->number_.get());
  }
  return namesAndNumbers;
}

std::vector<std::vector<std::tuple<std::string, uint256_t>>>
SimpleContract::getNamesAndNumbersInArrayOfArrays(const uint256_t& i) const {
  // i inner arrays (offset + length words) and i * i tuple elements,
  // charged after the last legacy height before the nested loops.
  this->chargeNativeWork(i, 2 * NATIVE_WORK_WORD_COST);
  this->chargeNativeWork(squaredItems(i), (stringItemWords(this->name_.get().size()) + 2) * NATIVE_WORK_WORD_COST);
  std::vector<std::vector<std::tuple<std::string, uint256_t>>> namesAndNumbers;
  for (uint256_t j = 0; j < i; j++) {
    std::vector<std::tuple<std::string, uint256_t>> nameAndNumbersInternal;
    for (uint256_t k = 0; k < i; k++) {
      nameAndNumbersInternal.emplace_back(this->name_.get(), this->number_.get());
    }
    namesAndNumbers.emplace_back(nameAndNumbersInternal);
  }
  return namesAndNumbers;
}

std::tuple<std::string, uint256_t> SimpleContract::getTuple() const {
  this->chargeReturnedBytes(get<0>(this->tuple_).size());
  return std::make_tuple(get<0>(this->tuple_), get<1>(this->tuple_));
}

void SimpleContract::registerContractFunctions() {
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("setName", &SimpleContract::setName, FunctionTypes::NonPayable, this),
    std::make_tuple("setNames", &SimpleContract::setNames, FunctionTypes::NonPayable, this),
    std::make_tuple("setNumber", &SimpleContract::setNumber, FunctionTypes::NonPayable, this),
    std::make_tuple("setNumbers", &SimpleContract::setNumbers, FunctionTypes::NonPayable, this),
    std::make_tuple("setNamesAndNumbers", &SimpleContract::setNamesAndNumbers, FunctionTypes::NonPayable, this),
    std::make_tuple("setNamesAndNumbersInTuple", &SimpleContract::setNamesAndNumbersInTuple, FunctionTypes::NonPayable, this),
    std::make_tuple("setNamesAndNumbersInArrayOfArrays", &SimpleContract::setNamesAndNumbersInArrayOfArrays, FunctionTypes::NonPayable, this),
    std::make_tuple("setTuple", &SimpleContract::setTuple, FunctionTypes::NonPayable, this),
    std::make_tuple("getName", &SimpleContract::getName, FunctionTypes::View, this),
    std::make_tuple("getNameNonView", &SimpleContract::getNameNonView, FunctionTypes::NonPayable, this),
    std::make_tuple("getNames", &SimpleContract::getNames, FunctionTypes::View, this),
    std::make_tuple("getNumber", static_cast<uint256_t(SimpleContract::*)() const>(&SimpleContract::getNumber), FunctionTypes::View, this),
    std::make_tuple("getNumber", static_cast<uint256_t(SimpleContract::*)(const uint256_t&) const>(&SimpleContract::getNumber), FunctionTypes::View, this),
    std::make_tuple("getNumbers", &SimpleContract::getNumbers, FunctionTypes::View, this),
    std::make_tuple("getNameAndNumber", &SimpleContract::getNameAndNumber, FunctionTypes::View, this),
    std::make_tuple("getNamesAndNumbers", &SimpleContract::getNamesAndNumbers, FunctionTypes::View, this),
    std::make_tuple("getNamesAndNumbersInTuple", &SimpleContract::getNamesAndNumbersInTuple, FunctionTypes::View, this),
    std::make_tuple("getNamesAndNumbersInArrayOfArrays", &SimpleContract::getNamesAndNumbersInArrayOfArrays, FunctionTypes::View, this),
    std::make_tuple("getTuple", &SimpleContract::getTuple, FunctionTypes::View, this)
  );
}

DBBatch SimpleContract::dump() const {
  DBBatch dbBatch = BaseContract::dump();
  dbBatch.push_back(StrConv::stringToBytes("name_"), StrConv::stringToBytes(this->name_.get()), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("number_"), UintConv::uint256ToBytes(this->number_.get()), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("tuple_name"), StrConv::stringToBytes(get<0>(this->tuple_)), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("tuple_number"), UintConv::uint256ToBytes(get<1>(this->tuple_)), this->getDBPrefix());
  return dbBatch;
}

