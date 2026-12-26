/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "contractmanager.h"
#include "activation.h"
#include "costs.h"
#include "contractfactory.h"
#include "customcontracts.h"

#include <algorithm>
#include <limits>

namespace {
  // Public total order for contract enumeration: ascending lexicographic raw
  // 20-byte address. Kept independent of unordered-map traversal order,
  // insertion/rehash history, contract names and pointer values. Addresses are
  // unique map keys, so no tie-break is required.
  bool rawAddressLess(const Address& lhs, const Address& rhs) {
    return std::lexicographical_compare(
      lhs.cbegin(), lhs.cend(), rhs.cbegin(), rhs.cend()
    );
  }

  // Advertised read-only manager selectors. These are the only selectors that
  // evmEthCall may route to ethCallView; every other selector keeps the
  // pre-existing creation-only dispatch and its rejection policy.
  // 0xaa9a068f == uint32_t(2862220943) == getDeployedContracts()
  constexpr uint32_t getDeployedContractsSelector = 2862220943u;
  // 0x73474f5a == uint32_t(1934053210) == getDeployedContractsForCreator(address)
  constexpr uint32_t getDeployedContractsForCreatorSelector = 1934053210u;

  bool isManagerViewSelector(const Functor& functor) {
    return functor.value == getDeployedContractsSelector ||
           functor.value == getDeployedContractsForCreatorSelector;
  }

  // The public ABI of getDeployedContractsForCreator(address) is exactly one
  // left-padded address word after the selector.
  constexpr size_t getDeployedContractsForCreatorInputSize = 4 + 32;

  /// A persisted field with one fixed width.
  auto fixedWidth(const std::size_t width) {
    return [width](const Bytes& field) { return field.size() == width; };
  }

  /// A uint64_t as Utils::uintToBytes() stores it: big endian without leading
  /// zero bytes, so zero is the empty field. Any other form would alias the
  /// row of the same number.
  bool isShortestUint64(const Bytes& field) {
    return field.empty() || (field.size() <= sizeof(uint64_t) && field.front() != 0);
  }

  /// Validate every row of one persisted nested relation before native
  /// construction. The form of keys and values is part of the on-disk layout;
  /// a wrong one must be rejected here, because the native reader would
  /// otherwise throw std::invalid_argument or silently alias a row.
  void requireNestedRows(
    const DB& db, const Bytes& prefix, const std::string& relation,
    const auto& validKey, const auto& validValue
  ) {
    for (const auto& dbEntry : db.getBatch(prefix)) {
      if (!validKey(dbEntry.key) || !validValue(dbEntry.value)) {
        throw DynamicException(
          "Read corrupt snapshot; malformed " + relation + " row"
        );
      }
    }
  }
}

void ContractManager::validatePersistedNestedRows(
  const std::string& realTypeName, const Address& contractAddress, const DB& db
) {
  // ERC721 and its persisted derivatives share the same four native-relation
  // maps. Only those layouts are versioned here; an unsupported nested layout
  // is never reinterpreted through a different width.
  if (realTypeName != "ERC721" && realTypeName != "ERC721Test" &&
      realTypeName != "ERC721URIStorage" && realTypeName != "Pebble") {
    return;
  }

  Bytes prefix = DBPrefix::contracts;
  prefix.reserve(prefix.size() + contractAddress.size());
  prefix.insert(prefix.end(), contractAddress.cbegin(), contractAddress.cend());

  auto relationPrefix = [&prefix](const std::string& name) {
    Bytes p = prefix;
    p.insert(p.end(), name.cbegin(), name.cend());
    return p;
  };

  // owners_: uint64_t token id => 20-byte owner address.
  requireNestedRows(db, relationPrefix("owners_"), "ERC721 owners_", isShortestUint64, fixedWidth(20));
  // balances_: 20-byte owner address => uint64_t balance.
  requireNestedRows(db, relationPrefix("balances_"), "ERC721 balances_", fixedWidth(20), isShortestUint64);
  // tokenApprovals_: uint64_t token id => 20-byte approved address.
  requireNestedRows(
    db, relationPrefix("tokenApprovals_"), "ERC721 tokenApprovals_", isShortestUint64, fixedWidth(20)
  );
  // operatorAddressApprovals_: 20-byte owner + 20-byte operator => one bool byte.
  requireNestedRows(
    db, relationPrefix("operatorAddressApprovals_"),
    "ERC721 operatorAddressApprovals_", fixedWidth(40), fixedWidth(1)
  );
}

ContractManager::ContractManager(
  ContractsContainerType& contracts,
  CreateContractFuncsType& createContractFuncs,
  const Options& options,
  const CreateContractFuncsType* legacyCreateContractFuncs
) : BaseContract(
      "ContractManager",
      ProtocolContractAddresses.at("ContractManager"),
      options.getChainOwner(), // contract manager creator is the chain owner address
      options.getChainID()
    ),
    contracts_(contracts),
    createContractFuncs_(createContractFuncs),
    legacyCreateContractFuncs_(legacyCreateContractFuncs)
{
  // NOTE: Keep this ctor body empty.
  //       ContractManager is now a stateless class; it just keeps references
  //       to data kept at a State instance.
}

ContractManager::~ContractManager() {}

const CreateContractFuncsType& ContractManager::creationFuncs(const ExecutionContext& context) const noexcept {
  if (legacyCreateContractFuncs_ && context.getBlockNumber() <= ContractActivation::lastLegacyHeight) {
    return *legacyCreateContractFuncs_;
  }
  return createContractFuncs_;
}

bool ContractManager::creationDestinationCollides(
  View<Bytes> input, View<Address> creator, const ExecutionContext& context
) const {
  if (input.size() < 4) return false;
  const Functor functor{UintConv::bytesToUint32(View<Bytes>(input.data(), 4))};
  if (!creationFuncs(context).contains(functor)) return false;

  // Use the same creator nonce and registered selector as ethCall. Do not
  // retain the facts: an enclosing journal frame may change the destination
  // before the next creation attempt.
  const Address destination = generateContractAddress(context.getAccount(creator).getNonce(), creator);
  return context.inspectCreationDestination(destination).collision();
}

DBBatch ContractManager::dump() const {
  DBBatch contractsBatch;
  for (const auto& [address, contract] : this->contracts_) {
    if (typeid(*contract) == typeid(ContractManager)) continue;
    contractsBatch.push_back(
      Bytes(address.asBytes()),
      StrConv::stringToBytes(contract->getContractName()),
      DBPrefix::contractManager
    );
  }
  return contractsBatch;
}

std::vector<std::tuple<std::string, Address>> ContractManager::getDeployedContracts() const {
  // Per-entry gas after the last legacy height, charged before the copy and sort.
  this->chargeNativeWork(this->contracts_.size(), CONTRACT_LIST_ITEM_COST);
  std::vector<std::tuple<std::string, Address>> contracts;
  for (const auto& [address, contract] : this->contracts_) {
    std::tuple contractTuple(contract->getContractName(), address);
    contracts.push_back(contractTuple);
  }
  std::sort(contracts.begin(), contracts.end(), [](const auto& lhs, const auto& rhs) {
    return rawAddressLess(std::get<1>(lhs), std::get<1>(rhs));
  });
  return contracts;
}

std::vector<std::tuple<std::string, Address>> ContractManager::getDeployedContractsForCreator(const Address& creator) const {
  // After the last legacy height pay one word per scanned entry, then (after a
  // paid counting pass) the remaining words of each match, before the copy.
  if (this->isPostLegacyNativeFrame()) {
    this->chargeNativeWork(this->contracts_.size(), CONTRACT_LIST_SCAN_ITEM_COST);
    uint64_t matches = 0;
    for (const auto& [address, contract] : this->contracts_) {
      if (contract->getContractCreator() == creator) ++matches;
    }
    this->chargeNativeWork(matches, CONTRACT_LIST_ITEM_COST - CONTRACT_LIST_SCAN_ITEM_COST);
  }
  std::vector<std::tuple<std::string, Address>> contracts;
  for (const auto& [address, contract] : this->contracts_) {
    if (contract->getContractCreator() == creator) {
      std::tuple contractTuple(contract->getContractName(), address);
      contracts.push_back(contractTuple);
    }
  }
  // Filtering happens before sorting; the manager is included when the
  // requested creator equals its chain-owner creator, matching the earlier
  // membership rule.
  std::sort(contracts.begin(), contracts.end(), [](const auto& lhs, const auto& rhs) {
    return rawAddressLess(std::get<1>(lhs), std::get<1>(rhs));
  });
  return contracts;
}

void ContractManager::ethCall(const evmc_message& callInfo, ContractHost* host) {
  this->host_ = host;
  PointerNullifier nullifier(this->host_, this->nullifiable_);
  const Address caller(callInfo.sender);
  const Functor functor = EVMCConv::getFunctor(callInfo);
  auto& context = host_->context();
  const auto& callbacks = creationFuncs(context);
  const auto it = callbacks.find(functor);
  if (it == callbacks.end()) {
    throw DynamicException("ContractManager: Invalid function call");
  }
  if ((callInfo.flags & EVMC_STATIC) != 0 || host_->context().isReadOnly()) {
    throw DynamicException("ContractManager: Static calls trying to create a contract?!");
  }
  // The attached
  // value was already moved here and the new contract never receives it. After
  // the last legacy height the call fails, which returns it to the sender.
  if (context.getBlockNumber() > ContractActivation::lastLegacyHeight &&
      (EVMCConv::evmcUint256ToUint256(callInfo.value) != 0 || this->getValue() != 0)) {
    throw DynamicException("ContractManager: Value transfer to contract creation is not allowed");
  }
  if (callInfo.input_size > CPP_CONTRACT_CREATION_FREE_BYTES) {
    this->chargeNativeWork(callInfo.input_size - CPP_CONTRACT_CREATION_FREE_BYTES,
                           CPP_CONTRACT_CREATION_BYTE_COST);
  }
  const auto creator = context.getAccount(caller);
  const uint64_t nonce = creator.getNonce();
  // State owns the top-level EOA envelope nonce. Both internal native creation
  // adapters reach this operation, which owns contract-creator increments.
  // An EVM contract that still runs its constructor has no contract type yet.
  // After the last legacy height every creator except the transaction's sender
  // counts, or its next creation would get the same address again.
  const bool internalCreator = creator.getContractType() != ContractType::NOT_A_CONTRACT ||
    (context.getBlockNumber() > ContractActivation::lastLegacyHeight &&
     caller != Address(context.getTxOrigin()));
  if (internalCreator && nonce == std::numeric_limits<uint64_t>::max()) {
    throw DynamicException("ContractManager: creator nonce exhausted");
  }
  it->second(callInfo,
             generateContractAddress(nonce, caller),
             this->contracts_,
             this->getContractChainId(),
             this->host_);
  // The dispatcher's frame journal covers both publication and this update;
  // allocation failure, an enclosing revert or simulation undoes them together.
  if (internalCreator) context.createAccount(caller).setNonce(nonce + 1);
}

Bytes ContractManager::evmEthCall(const evmc_message& callInfo, ContractHost* host) {
  const Functor functor = EVMCConv::getFunctor(callInfo);
  if (!isManagerViewSelector(functor)) {
    // Creation selectors and every unrecognized selector retain the existing
    // creation dispatch and its explicit rejection behavior.
    this->ethCall(callInfo, host);
    return Bytes();
  }

  // An advertised view is read-only. Reject a value-bearing ordinary CALL
  // before it can survive the frame: check both the EVMC message value and the
  // contract value bound by the encoded executor so no caller can smuggle
  // value through either representation.
  if (EVMCConv::evmcUint256ToUint256(callInfo.value) != 0 || this->getValue() != 0) {
    throw DynamicException("ContractManager: Value transfer to view function is not allowed");
  }

  // ethCallView is const and reads through this->host_. Bind the active host
  // for the duration of the call and restore the previous binding on every
  // path, including a thrown malformed-calldata rejection.
  ContractHost* const previousHost = this->host_;
  this->host_ = host;
  try {
    Bytes result = this->ethCallView(callInfo, host);
    this->host_ = previousHost;
    return result;
  } catch (...) {
    this->host_ = previousHost;
    throw;
  }
}

Bytes ContractManager::ethCallView(const evmc_message& callInfo, ContractHost* host) const {
  // This hash is equivalent to "function getDeployedContracts() public view returns (Contract[] memory) {}"
  // 0xaa9a068f == uint32_t(2862220943);
  auto functor = EVMCConv::getFunctor(callInfo);
  if (functor.value == getDeployedContractsSelector) {
    if (callInfo.input_size != 4) {
      throw DynamicException("ContractManager: Malformed calldata for getDeployedContracts");
    }
    return ABI::Encoder::encodeData(this->getDeployedContracts());
  }
  // This hash is equivalent to "function getDeployedContractsForCreator(address creator) public view returns (Contract[] memory) {}"
  // 0x73474f5a == uint32_t(1934053210)
  if (functor.value == getDeployedContractsForCreatorSelector) {
    if (callInfo.input_size != getDeployedContractsForCreatorInputSize) {
      throw DynamicException("ContractManager: Malformed calldata for getDeployedContractsForCreator");
    }
    auto args = EVMCConv::getFunctionArgs(callInfo);
    auto [addr] = ABI::Decoder::decodeData<Address>(args);
    return ABI::Encoder::encodeData(this->getDeployedContractsForCreator(addr));
  }
  throw DynamicException("Invalid function call");
}

