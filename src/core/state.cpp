/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include <evmone/evmone.h>
#include "feeprofile.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <set>

#include "state.h"
#include "blockchain.h"
#include "snapshotpublication.h"

#include "../contract/contracthost.h" // contractmanager.h
#include "../contract/activation.h"
#include "../contract/evmcontractexecutor.h"
#include "../contract/contractfactory.h" // ContractFactory
#include "../contract/customcontracts.h" // ContractTypes

#include "../utils/uintconv.h"
#include "../utils/dynamicexception.h"
#include "bytes/random.h"
#include "libs/base64.hpp" // To decode the base64-encoded key strings

#if defined(BUILD_TESTS)
// Test-target-only native contract fixture registry.
//
// The dedicated fixture translation unit linked only into the test executable
// defines bdk_static_capability_probe_install(). Production daemon binaries do
// not define it, so the weak reference below stays null and this registry stays
// empty: no production type, selector, wire or storage surface is acquired.
// Installed fixtures are reconstructed on snapshot load by matching their exact
// persisted type name, alongside (not instead of) the fixed
// PersistedContractTypes tuple.
namespace {
std::vector<NativeContractFixture>& nativeContractFixtures() {
  static std::vector<NativeContractFixture> fixtures;
  return fixtures;
}

// Test-target-only snapshot reconstruction for an installed fixture.
//
// Production contract types are reconstructed by ContractManager::loadFromDB
// over the fixed PersistedContractTypes tuple. A fixture installed through
// State::installNativeContractFixture is deliberately absent from that tuple,
// so its persisted type name is matched against the fixture registry here.
// Returns false when no installed fixture owns the persisted type name, which
// leaves the caller's corrupt-snapshot rejection in force.
bool loadInstalledNativeContractFixture(
  const DBEntry& contract, const Address& address, const DB& db,
  std::unique_ptr<BaseContract>& loaded
) {
  const std::string typeName = StrConv::bytesToString(contract.value);
  for (const auto& fixture : nativeContractFixtures()) {
    if (fixture.name != typeName || !fixture.load) continue;
    loaded = fixture.load(address, db);
    return loaded != nullptr;
  }
  return false;
}
}

extern "C" void bdk_static_capability_probe_install() __attribute__((weak));

void State::installNativeContractFixture(NativeContractFixture fixture) {
  auto& fixtures = nativeContractFixtures();
  for (const auto& existing : fixtures) {
    if (existing.name == fixture.name) return; // Idempotent install.
  }
  fixtures.push_back(std::move(fixture));
}

void State::clearNativeContractFixtures() {
  nativeContractFixtures().clear();
}
#endif // BUILD_TESTS

// Only need to register contract templates once
std::once_flag State::stateRegisterContractsFlag;
void State::registerContracts() {
  ContractFactory::registerContracts<ActiveNativeRegistry::Historical>();
  ContractFactory::registerContracts<InterfaceTypes>();
#if defined(BUILD_TESTS)
  for (auto& fixture : nativeContractFixtures()) {
    if (fixture.registerContract) fixture.registerContract();
  }
#endif
}

State::State(Blockchain& blockchain) : blockchain_(blockchain), vm_(nullptr) {
#if defined(BUILD_TESTS)
  // The weak hook has a definition only in the dedicated fixture test target.
  if (bdk_static_capability_probe_install) bdk_static_capability_probe_install();
#endif

  // Register all contract templates in this binary at the ContractFactory
  std::call_once(stateRegisterContractsFlag, &State::registerContracts);

  ContractFactory::addAllContractFuncs<ContractTypes>(this->createContractFuncs_);
  if constexpr (std::is_same_v<ActiveNativeRegistry, NativeRegistry::ReleaseV1>) {
    if (!blockchain_.opt().usesReleaseNativeRegistryAtGenesis()) {
      ContractFactory::addAllContractFuncs<NativeRegistry::WorkloadV1::Creation>(legacyCreateContractFuncs_);
    }
  }
#if defined(BUILD_TESTS)
  for (auto& fixture : nativeContractFixtures()) {
    if (!fixture.addCreateFuncs) continue;
    fixture.addCreateFuncs(createContractFuncs_);
    if (!legacyCreateContractFuncs_.empty()) fixture.addCreateFuncs(legacyCreateContractFuncs_);
  }
#endif

  // Set the machine state to an UNDEFINED state.
  // To set this State instance to a block height, must call either State::initChain()
  //   (genesis initialization) or State::loadSnapshot() (init from state snapshot).
  // This state is however read by the ABCI Info callback, since that is called before
  //   ABCI InitChain. Info will get height==0 from this resetState(), which seems to
  //   be correct (that will just trigger the following ABCI InitChain callback, which
  //   ultimately results in State::initChain() being called to set this State instance
  //   to the actual genesis state).
  resetState();
  vm_ = evmc_create_evmone();
}

State::~State() { evmc_destroy(this->vm_); }

std::unique_ptr<ContractManager> State::makeContractManager() {
  const auto* legacy = legacyCreateContractFuncs_.empty() ? nullptr : &legacyCreateContractFuncs_;
  return std::make_unique<ContractManager>(contracts_, createContractFuncs_, blockchain_.opt(), legacy);
}

namespace {
void validateExecutionIdentity(const Address& address, const Account& account, bool nativePresent) {
  bool valid = false;
  switch (account.contractType) {
    case ContractType::CPP:
      valid = nativePresent && account.code == nullptr && account.codeHash == Hash{};
      break;
    case ContractType::EVM:
      valid = !nativePresent && account.code != nullptr && !account.code->empty();
      break;
    case ContractType::NOT_A_CONTRACT:
      // Successful empty-runtime creation deliberately uses this representation
      // with nonce 1. It has neither an executable route nor a code-cache row.
      valid = !nativePresent && account.code == nullptr && account.codeHash == Hash{};
      break;
    default:
      break;
  }
  if (!valid) {
    throw DynamicException("Read corrupt snapshot; incoherent execution identity at " + address.hex().get());
  }
}

template<typename Accounts, typename Code, typename Contracts>
void validateSnapshotIdentities(const Accounts& accounts, const Code& code, const Contracts& contracts) {
  for (const auto& [hash, bytes] : code) {
    // Validate even unreferenced cache rows: they can become bindings later.
    if (bytes == nullptr || Utils::sha3(*bytes) != hash) {
      throw DynamicException("Read corrupt snapshot; EVM code does not match its hash.");
    }
  }
  const auto& manager = ProtocolContractAddresses.at("ContractManager");
  for (const auto& [address, account] : accounts) {
    // The protocol manager is implicit in the persisted native-object list and
    // is preserved/materialized separately by each loader's commit transition.
    validateExecutionIdentity(address, *account, address == manager || contracts.contains(address));
    if (account->contractType == ContractType::EVM) {
      // Each cache row was hashed once above. Shared runtimes need only a
      // binding lookup per account, rather than repeated full-bytecode hashes.
      const auto it = code.find(account->codeHash);
      if (it == code.end() || it->second != account->code) {
        throw DynamicException("Read corrupt snapshot; missing EVM code binding at " + address.hex().get());
      }
    }
  }
  for (const auto& [address, contract] : contracts) {
    if (address == manager) {
      throw DynamicException("Read corrupt snapshot; ContractManager must be implicit, not a persisted native object.");
    }
    const auto it = accounts.find(address);
    if (contract == nullptr || it == accounts.end() || it->second->contractType != ContractType::CPP) {
      throw DynamicException("Read corrupt snapshot; native object has no matching C++ account at " + address.hex().get());
    }
  }
}
}

#if defined(BUILD_TESTS)
bool State::debugStorageOccupancyMatchesMap() const {
  std::shared_lock lock(stateMutex_);
  ExecutionContext::StorageOccupancy full;
  for (const auto& [key, value] : vmStorage_) {
    if (value == Hash{}) {
      full.zeroRows.insert(key);
    } else {
      ++full.nonzero[key.first];
    }
  }
  return vmStorageOccupancy_.nonzero == full.nonzero && vmStorageOccupancy_.zeroRows == full.zeroRows;
}

size_t State::debugStorageOccupancyCount(const Address& address) const {
  std::shared_lock lock(stateMutex_);
  const auto it = vmStorageOccupancy_.nonzero.find(address);
  return it == vmStorageOccupancy_.nonzero.end() ? 0 : it->second;
}
#endif

void State::initChain(
  uint64_t initialHeight, uint64_t initialTimeEpochSeconds,
  const std::vector<CometValidatorUpdate>& initialValidators,
  std::string genesisSnapshot
) {
  LOGTRACE("State::initChain(): Height (BDK, -1) = " + std::to_string(initialHeight));

  // Guard the seconds -> microseconds conversion. Callers are expected to have
  // validated the signed ABCI timestamp already, but State::initChain is public
  // and this multiply must not wrap into a bogus genesis time.
  if (initialTimeEpochSeconds > std::numeric_limits<uint64_t>::max() / 1'000'000ULL) {
    throw DynamicException("State::initChain: genesis time seconds overflow uint64 microseconds: " + std::to_string(initialTimeEpochSeconds));
  }
  const uint64_t initialTimeMicros = initialTimeEpochSeconds * 1'000'000;

  // Reset the State (accounts, vmstorage, contracts) and set the genesis
  // starting height and timeMicros (time-in-microseconds) for this State.
  if (!loadedOldSnapshot_) {
    resetState(initialHeight, initialTimeMicros);
  } else {
    // Old-chain migration: loadOldSnapshot() already populated accounts_,
    // vmStorage_ and contracts_. Only install the caller-supplied height/time
    // pair here; resetting would discard the migrated containers.
    std::unique_lock lock(stateMutex_);
    auto history = std::make_shared<ExecutionContext::BlockHashHistory>();
    history->baseHeight = initialHeight;
    history->validate(initialHeight);
    height_ = initialHeight;
    timeMicros_ = initialTimeMicros;
    blockHashHistory_ = std::move(history);
    executionContext_ = BlockExecutionContext{initialHeight, initialTimeMicros, Address{}, Hash{}};
  }
  // If the genesis snapshot file param is set, load it.
  if (genesisSnapshot != "") {
    // Genesis snapshots can be V1 snapshots without height_ and timeMicros_.
    // The caller pair is threaded explicitly so that a metadata-absent legacy
    // snapshot restores exactly that pair; present metadata always wins.
    loadSnapshot(genesisSnapshot, true, initialHeight, initialTimeMicros);
  }

  // If set in options, give the chain owner its initial balance
  uint256_t chainOwnerBalance = this->blockchain_.opt().getChainOwnerInitialBalance();
  if (chainOwnerBalance > 0) this->setBalance(this->blockchain_.opt().getChainOwner(), chainOwnerBalance);

  // Initial system contract params (ctor params)
  std::vector<std::string> initialValidatorPubKeys;
  for (const auto& validator : initialValidators) {
    // SystemContract takes public keys as hex strings instead of PubKey, unfortunately.
    std::string validatorPubKeyStr = Hex::fromBytes(validator.publicKey).get();
    initialValidatorPubKeys.push_back(validatorPubKeyStr);
  }

  uint64_t initialNumSlots = initialValidatorPubKeys.size(); // initial numSlots will simply be the number of validators provided at genesis
  uint64_t maxSlots = 1'000; // Set this to the global maximum numslots for BDK chains

  LOGTRACE("Deploying SystemContract...");

  // Create SystemContract account
  auto& systemContractAcc = *this->accounts_[ProtocolContractAddresses.at("SystemContract")];
  systemContractAcc.nonce = 1;
  systemContractAcc.contractType = ContractType::CPP;

  // Create SystemContract contract
  // We can only construct the SystemContract on initChain() because we need to know the genesis parameters.
  this->contracts_[ProtocolContractAddresses.at("SystemContract")] =
    std::make_unique<SystemContract>(
      initialValidatorPubKeys, initialNumSlots, maxSlots,
      ProtocolContractAddresses.at("SystemContract"), blockchain_.opt().getChainOwner(), blockchain_.opt().getChainID()
    );

  // Set the initial validator set.
  // NOTE: The SystemContract has its own idea of what the validator set is (it stores it
  // in a pair of SafeVector, which is not as useful as the this->validators_ map). However,
  // both Blockchain and SystemContract should see the same validator set, as the SystemContract
  // will seed itself from Options::getCometBFT() (which must match &initialValidators).
  setValidators(initialValidators);
  // Genesis is context-ready only after initialization. A raw reset is an
  // undefined machine state and must not silently become an RPC context.
  if (!executionContext_ && blockHashHistory_->blocks.empty()) {
    executionContext_ = BlockExecutionContext{height_, timeMicros_, Address{}, Hash{}};
  }
}

void State::setValidators(const std::vector<CometValidatorUpdate>& newValidatorSet,
                          std::optional<uint64_t> processedHeight) {
  // NOTE: stateMutex_ should already be locked by caller, if necessary

  // Normally, a validator set that is chosen in block H becomes active in H+2.
  // However, if we have no validator sets, that means we are getting the genesis validator set
  //   which is automatically active at the current State height.
  uint64_t activationHeight = processedHeight.value_or(height_);
  if (currentValidatorSet_ >= 0) {
    // The set we are pushing at the front will be the currentValidatorSet two blocks from now.
    activationHeight += 2;
    // Since we pushed a new element, the current set is deeper in the deque now.
    ++currentValidatorSet_;
  } else {
    // Point to the genesis set we are creating.
    currentValidatorSet_ = 0;
  }
  validatorSets_.emplace_front(
    ValidatorSet(
      activationHeight,
      newValidatorSet
    )
  );
}

Address State::validatorCometAddressToEthAddress(Address validatorCometAddress) {
  std::shared_lock<std::shared_mutex> lock(stateMutex_);
  if (currentValidatorSet_ < 0) {
    throw DynamicException("No validator set: " + std::to_string(validatorSets_.size()));
  }
  return validatorSets_[currentValidatorSet_].validatorCometAddressToEthAddress(validatorCometAddress);
}

// Returns the currently active validator set and the height in which it became active
void State::getValidatorSet(std::vector<CometValidatorUpdate>& validatorSet, uint64_t& height) {
  std::shared_lock<std::shared_mutex> lock(stateMutex_);
  if (currentValidatorSet_ < 0) {
    throw DynamicException("No validator set: " + std::to_string(validatorSets_.size()));
  }
  validatorSet = validatorSets_[currentValidatorSet_].getValidators();
  height = validatorSets_[currentValidatorSet_].getHeight();
}

std::string State::getLogicalLocation() const { return blockchain_.getLogicalLocation(); }

void State::contractSanityCheck(const Address& addr, const Account& acc) {
  const auto it = contracts_.find(addr);
  validateExecutionIdentity(addr, acc, it != contracts_.end() && it->second != nullptr);
  if (acc.contractType == ContractType::EVM) {
    const auto code = evmContracts_.find(acc.codeHash);
    if (code == evmContracts_.end() || code->second != acc.code) {
      throw DynamicException("Missing EVM code binding at " + addr.hex().get());
    }
  }
}

size_t State::getUserContractsSize() {
  std::shared_lock lock(this->stateMutex_);
  size_t count = contracts_.size();
  // Subtract each protocol contract that we find from the user-deployed contracts count.
  for (const auto& pca : ProtocolContractAddresses) {
    const Address& protocolContractAddress = pca.second;
    if (this->contracts_.find(protocolContractAddress) != this->contracts_.end()) {
      --count;
    }
  }
  return count;
}

SystemContract* State::getSystemContract() {
  std::shared_lock<std::shared_mutex> lock(stateMutex_);
  return getSystemContractInternal();
}

SystemContract* State::getSystemContractInternal() {
  if (this->contracts_.find(ProtocolContractAddresses.at("SystemContract")) == this->contracts_.end()) {
    throw DynamicException("SystemContract not found");
  }
  const auto& uniquePtr = this->contracts_[ProtocolContractAddresses.at("SystemContract")];
  if (uniquePtr.get() == nullptr) {
    throw DynamicException("SystemContract not found (null)");
  }
  // dynamic_cast is not needed here; we know this is a SystemContract
  return static_cast<SystemContract*>(uniquePtr.get());
}

void State::resetState(uint64_t height, uint64_t timeMicros) {
  std::unique_lock<std::shared_mutex> lock(stateMutex_);
  auto history = std::make_shared<ExecutionContext::BlockHashHistory>();
  history->baseHeight = height;
  history->validate(height);
  LOGTRACE("State::resetState(): Height (BDK, -1) = " + std::to_string(height));

  // Init state metadata
  height_ = height;
  timeMicros_ = timeMicros;
  blockHashHistory_ = std::move(history);
  executionContext_.reset();

  // Ensure all machine state is wiped out
  this->contracts_.clear();
  this->evmContracts_.clear();
  this->vmStorage_.clear();
  this->vmStorageOccupancy_.clear();
  this->accounts_.clear();
  // Mempool admission state is derived from the canonical accounts; a lifetime reset
  // must not leave stale per-sender nonce, cost or eject entries behind.
  this->mempoolModel_.clear();

  // Wipe the validator set schedule
  validatorSets_.clear();
  currentValidatorSet_ = -1;

  // Create ContractManager account
  auto& contractManagerAcc = *this->accounts_[ProtocolContractAddresses.at("ContractManager")];
  contractManagerAcc.nonce = 1;
  contractManagerAcc.contractType = ContractType::CPP;

  // Create ContractManager contract
  this->contracts_[ProtocolContractAddresses.at("ContractManager")] = makeContractManager();

  // Reset the ContractGlobals to some default values (these are set
  //  before the ContractHost runs anything, so these values are only
  //  ever accessed erroneously)
  ContractGlobals::coinbase_ = Address();
  ContractGlobals::blockHash_ = Hash();
  ContractGlobals::blockHeight_ = 0;
  ContractGlobals::blockTimestamp_ = 0;
}

namespace {

/// Publication schema/provenance written by this checked writer.
const char* const kSnapshotSchema = "bdk-snapshot-v2";
const char* const kSnapshotActivation = "native-snapshot-v2";
const std::string kBlockHashHistoryKey = "blockHashHistory_v1_";
const std::string kBlockExecutionContextKey = "blockExecutionContext_v1_";
const std::string kNativeRegistryGenesisKey = "nativeRegistryGenesis_v1_";
const std::string kReleaseRegistry = "release-v1";

Bytes blockContextPrefix() {
  return Utils::makeBytes(bytes::join(DBPrefix::snapshotMetadata, StrConv::stringToBytes(kBlockExecutionContextKey)));
}

const Bytes& nativeRegistryGenesisPrefix() {
  static const Bytes prefix =
    Utils::makeBytes(bytes::join(DBPrefix::snapshotMetadata, StrConv::stringToBytes(kNativeRegistryGenesisKey)));
  return prefix;
}

bool releaseRegistryAtGenesis(const Options& options) {
  return std::is_same_v<ActiveNativeRegistry, NativeRegistry::ReleaseV1>
    && options.usesReleaseNativeRegistryAtGenesis();
}

bool snapshotMatchesRegistry(const DB& snapshot, bool releaseGenesis) {
  if (!snapshot.has(kNativeRegistryGenesisKey, DBPrefix::snapshotMetadata)) return !releaseGenesis;
  return releaseGenesis
    && snapshot.get(kNativeRegistryGenesisKey, DBPrefix::snapshotMetadata) == StrConv::stringToBytes(kReleaseRegistry);
}

bool mayOmitSnapshotCount(const Bytes& prefix) {
  return prefix == blockContextPrefix() || prefix == nativeRegistryGenesisPrefix();
}

/// Core relational prefixes whose rows the loader can reconstruct independently.
///
/// `DBPrefix::contracts` covers the per-contract nested relation dumps, which
/// is where native ERC721 `operatorAddressApprovals_` rows are persisted. They
/// therefore take part in the completed-generation counts/digest instead of
/// being written unverified alongside the certified rows.
const std::vector<Bytes>& snapshotCertifiedPrefixes() {
  static const std::vector<Bytes> prefixes = {
    DBPrefix::validatorSets,
    DBPrefix::nativeAccounts,
    DBPrefix::evmContracts,
    DBPrefix::vmStorage,
    DBPrefix::contractManager,
    DBPrefix::contracts,
    Utils::makeBytes(bytes::join(DBPrefix::snapshotMetadata, StrConv::stringToBytes(kBlockHashHistoryKey))),
    blockContextPrefix(),
    nativeRegistryGenesisPrefix()
  };
  return prefixes;
}

/// Order-independent logical digest over the certified core rows.
Bytes snapshotDigestOf(const std::map<Bytes, Bytes>& rows) {
  uint64_t h1 = 1469598103934665603ULL;
  uint64_t h2 = 1099511628211ULL;
  auto mix = [&](const Bytes& bytes) {
    for (uint8_t byte : bytes) {
      h1 = (h1 ^ byte) * 1099511628211ULL;
      h2 = (h2 + byte + 0x9eU) * 0x100000001b3ULL;
      h2 ^= (h2 >> 29);
    }
    h1 ^= 0xffU;
    h2 += 0x9e3779b97f4a7c15ULL;
  };
  for (const auto& [key, value] : rows) {
    mix(key);
    mix(value);
  }
  Bytes out;
  out.reserve(16);
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>((h1 >> (8 * i)) & 0xffU));
  }
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>((h2 >> (8 * i)) & 0xffU));
  }
  return out;
}

/// Metadata key holding the logical row count for one prefix.
std::string snapshotPrefixCountKey(const Bytes& prefix) {
  static const char* hexDigits = "0123456789abcdef";
  std::string suffix;
  for (uint8_t byte : prefix) {
    suffix.push_back(hexDigits[byte >> 4]);
    suffix.push_back(hexDigits[byte & 0x0f]);
  }
  return "count." + suffix;
}

/// Unique, nonnumeric suffix for staging and evidence directories.
///
/// A directory whose name is not a plain decimal number is never treated as a
/// published snapshot by height-based discovery, so an unpublished or quarantined
/// generation cannot be picked up as if it were complete.
std::string snapshotUniqueNonce() {
  static std::atomic<uint64_t> counter{0};
  const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
  return std::to_string(static_cast<long long>(::getpid())) + "-" + std::to_string(n) + "-"
    + std::to_string(static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count()
      ));
}

/// True when `dir` holds a complete checked generation written at `expectedHeight`.
///
/// This re-derives the logical row set from RocksDB and compares it with the
/// generation's own completeness metadata, i.e. it uses the same certification
/// rule as the loader instead of trusting the presence of a directory name.
bool snapshotGenerationComplete(const std::filesystem::path& dir, uint64_t expectedHeight, bool releaseGenesis) {
  try {
    DB in(dir, DB::OpenMode::OpenExisting);
    if (!snapshotMatchesRegistry(in, releaseGenesis)) return false;
    if (!in.has(std::string("__END__"), DBPrefix::snapshotMetadata)) return false;
    if (!in.has(std::string("schema_"), DBPrefix::snapshotMetadata)) return false;
    if (StrConv::bytesToString(in.get(std::string("schema_"), DBPrefix::snapshotMetadata)) != kSnapshotSchema) {
      return false;
    }
    if (!in.has(std::string("activation_"), DBPrefix::snapshotMetadata)) return false;
    if (StrConv::bytesToString(in.get(std::string("activation_"), DBPrefix::snapshotMetadata)) != kSnapshotActivation) {
      return false;
    }
    if (!in.has(std::string("height_"), DBPrefix::snapshotMetadata)) return false;
    if (UintConv::bytesToUint64(in.get(std::string("height_"), DBPrefix::snapshotMetadata)) != expectedHeight) {
      return false;
    }
    if (!in.has(std::string("rows_"), DBPrefix::snapshotMetadata)
        || !in.has(std::string("digest_"), DBPrefix::snapshotMetadata)) {
      return false;
    }
    std::map<Bytes, Bytes> rows;
    uint64_t actualRows = 0;
    for (const Bytes& prefix : snapshotCertifiedPrefixes()) {
      const auto prefixRows = in.getBatch(prefix);
      actualRows += static_cast<uint64_t>(prefixRows.size());
      for (const DBEntry& entry : prefixRows) {
        Bytes full(prefix.begin(), prefix.end());
        full.insert(full.end(), entry.key.begin(), entry.key.end());
        rows.emplace(std::move(full), entry.value);
      }
      const std::string countKey = snapshotPrefixCountKey(prefix);
      if (!in.has(countKey, DBPrefix::snapshotMetadata)) {
        if (prefixRows.empty() && mayOmitSnapshotCount(prefix)) continue;
        return false;
      }
      if (UintConv::bytesToUint64(in.get(countKey, DBPrefix::snapshotMetadata))
          != static_cast<uint64_t>(prefixRows.size())) {
        return false;
      }
    }
    if (UintConv::bytesToUint64(in.get(std::string("rows_"), DBPrefix::snapshotMetadata)) != actualRows) {
      return false;
    }
    if (in.get(std::string("digest_"), DBPrefix::snapshotMetadata) != snapshotDigestOf(rows)) {
      return false;
    }
    return true;
  } catch (...) {
    return false;
  }
}

/// fsync a directory so that a rename performed inside it survives a crash.
void snapshotFsyncDirectory(const std::filesystem::path& dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    throw DynamicException(
      "Snapshot write failed; could not open parent directory for fsync: "
      + std::string(std::strerror(errno))
    );
  }
  const int rc = ::fsync(fd);
  const int savedErrno = errno;
  ::close(fd);
  if (rc != 0) {
    throw DynamicException(
      "Snapshot write failed; parent directory fsync did not complete: "
      + std::string(std::strerror(savedErrno))
    );
  }
}

// ---------------------------------------------------------------------------
// Snapshot publication certificate. Node-local storage with no
// activation height; the selection rule is documented in snapshotpublication.h.
// ---------------------------------------------------------------------------
constexpr const char* kPublicationCertificate = ".publication-certified-v1";
constexpr const char* kPublicationAttemptPrefix = ".publication-attempt-v1-";

std::string publicationText(uint64_t height) {
  return "v1:" + std::to_string(height) + "\n";
}

std::string publicationAttemptName(uint64_t height) {
  return std::string(kPublicationAttemptPrefix) + std::to_string(height);
}

enum class PublicationFile { Absent, Exact, Other };
enum class PublicationState { Legacy, Certified, Uncertified };

/// Read one small publication evidence file. Only ENOENT means absent; any
/// other open or read failure is reported, so every caller fails closed.
PublicationFile readPublicationFile(const std::filesystem::path& path, const std::string& expected) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ENOENT) return PublicationFile::Absent;
    throw DynamicException("Snapshot publication evidence could not be opened: " + path.string()
      + ": " + std::string(std::strerror(errno)));
  }
  std::string text;
  char buffer[64];
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      const int savedErrno = errno;
      ::close(fd);
      throw DynamicException("Snapshot publication evidence could not be read: " + path.string()
        + ": " + std::string(std::strerror(savedErrno)));
    }
    if (n == 0) break;
    text.append(buffer, static_cast<size_t>(n));
    if (text.size() > expected.size()) break; // longer evidence cannot match
  }
  ::close(fd);
  return text == expected ? PublicationFile::Exact : PublicationFile::Other;
}

/// Create `path` exclusively, write `text`, fsync and close it; every failure is reported.
void writeSyncedPublicationFile(const std::filesystem::path& path, const std::string& text) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
  if (fd < 0) {
    throw DynamicException("Snapshot publication file create failed: " + std::string(std::strerror(errno)));
  }
  size_t written = 0;
  while (written < text.size()) {
    const ssize_t n = ::write(fd, text.data() + written, text.size() - written);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      const int savedErrno = (n < 0) ? errno : EIO;
      ::close(fd);
      throw DynamicException("Snapshot publication file write failed: " + std::string(std::strerror(savedErrno)));
    }
    written += static_cast<size_t>(n);
  }
  if (::fsync(fd) != 0) {
    const int savedErrno = errno;
    ::close(fd);
    throw DynamicException("Snapshot publication file fsync failed: " + std::string(std::strerror(savedErrno)));
  }
  if (::close(fd) != 0) {
    throw DynamicException("Snapshot publication file close failed: " + std::string(std::strerror(errno)));
  }
}

/// Install `dir/name` holding `text` and make it durable: a synced staged file
/// is atomically renamed over any previous entry, then `dir` is fsynced. Every
/// attempt installs and syncs a fresh entry, so a retry after an unconfirmed
/// earlier sync never relies on that earlier entry being durable.
void installPublicationFile(
  const std::filesystem::path& dir, const std::string& name, const std::string& text,
  const char* syncedMilestone, const char* renamedMilestone,
  const std::function<void(const char*)>& milestone
) {
  const std::filesystem::path staged = dir / (name + ".staging." + snapshotUniqueNonce());
  try {
    writeSyncedPublicationFile(staged, text);
    milestone(syncedMilestone);
    std::error_code renameEc;
    std::filesystem::rename(staged, dir / name, renameEc);
    if (renameEc) {
      throw DynamicException("Snapshot publication file rename failed: " + renameEc.message());
    }
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(staged, ignored);
    throw;
  }
  milestone(renamedMilestone);
  snapshotFsyncDirectory(dir);
}

/// Classify numeric generation `height` under `snapshotsRoot`:
///  - no attempt marker for this height: a pre-upgrade generation (Legacy);
///  - an exact marker and an exact certificate inside the generation: Certified;
///  - anything else (missing/foreign certificate, malformed marker): Uncertified.
/// Throws when evidence cannot be read.
PublicationState publicationStateOf(const std::filesystem::path& snapshotsRoot, uint64_t height) {
  const std::string expected = publicationText(height);
  switch (readPublicationFile(snapshotsRoot / publicationAttemptName(height), expected)) {
    case PublicationFile::Absent: return PublicationState::Legacy;
    case PublicationFile::Other: return PublicationState::Uncertified;
    case PublicationFile::Exact: break;
  }
  const auto certificate = snapshotsRoot / std::to_string(height) / kPublicationCertificate;
  return readPublicationFile(certificate, expected) == PublicationFile::Exact
    ? PublicationState::Certified : PublicationState::Uncertified;
}

/// Best-effort removal of a failed upgraded publication from discovery. The
/// generation is unselectable even if this fails: its attempt marker is durable
/// and its certificate only exists after every prerequisite succeeded. The
/// certificate goes first; the numeric name is then kept as nonnumeric evidence.
void unpublishFailedGeneration(
  const std::filesystem::path& target, const std::filesystem::path& root,
  const std::function<void(const char*)>& milestone
) noexcept {
  try {
    milestone("unpublish");
    std::error_code ec;
    std::filesystem::remove(target / kPublicationCertificate, ec);
    if (ec) SLOGERROR("Snapshot unpublish could not remove the certificate: " + ec.message());
    // Make the removal durable before the rename, so that a certificate that
    // already reached the disk cannot come back after a crash. A failure here
    // is logged only: the rename below still takes the generation out of use.
    try {
      snapshotFsyncDirectory(target);
    } catch (const std::exception& ex) {
      SLOGERROR("Snapshot unpublish could not sync the certificate removal: " + std::string(ex.what()));
    }
    const std::filesystem::path evidence =
      root / (target.filename().string() + ".incomplete." + snapshotUniqueNonce());
    std::filesystem::rename(target, evidence, ec);
    if (ec) {
      SLOGERROR("Snapshot unpublish could not preserve the failed generation as evidence: " + ec.message());
      return;
    }
    snapshotFsyncDirectory(root);
  } catch (const std::exception& ex) {
    SLOGERROR("Snapshot unpublish did not complete: " + std::string(ex.what()));
  } catch (...) {
    SLOGERROR("Snapshot unpublish did not complete");
  }
}

} // namespace

bool SnapshotPublication::isSelectable(const std::filesystem::path& snapshotsRoot, uint64_t height) {
  return publicationStateOf(snapshotsRoot, height) != PublicationState::Uncertified;
}

#if defined(BUILD_TESTS)
void State::setSnapshotWriteFaultPredicateForTest(SnapshotWriteFaultPredicate predicate) {
  snapshotWriteFaultPredicate_ = predicate;
}

void State::clearSnapshotWriteFaultPredicateForTest() {
  snapshotWriteFaultPredicate_ = nullptr;
}

void State::setSnapshotPublicationMilestoneHookForTest(SnapshotPublicationMilestoneHook hook) {
  snapshotPublicationMilestoneHook_ = hook;
}

void State::clearSnapshotPublicationMilestoneHookForTest() {
  snapshotPublicationMilestoneHook_ = nullptr;
}

void State::setSnapshotWriterStatusFaultForTest(const char* operation) {
  snapshotWriterStatusFaultOperation_ = operation;
}

void State::clearSnapshotWriterStatusFaultForTest() {
  snapshotWriterStatusFaultOperation_ = nullptr;
}
#endif

void State::saveSnapshot(const std::string& where) {
  LOGINFO("Saving snapshot to: " + where);
  // Capture the height and the immutable State image under the same boundary.
  std::shared_lock<std::shared_mutex> lock(stateMutex_);
  writeSnapshotLocked(where);
}

uint64_t State::saveSnapshotForCurrentHeight(
  const std::function<std::string(uint64_t)>& pathForHeight
) {
  // Capture the height and the immutable State image under the same boundary, so
  // the numeric directory name can never describe a different height than the rows
  // it is about to contain.
  std::shared_lock<std::shared_mutex> lock(stateMutex_);
  if (blockApplicationFailed_) {
    throw DynamicException("Cannot snapshot State after failed block application; reconstruct and recover State");
  }
  if (height_ == 0) {
    return 0; // genesis state, nothing to save
  }
  writeSnapshotLocked(pathForHeight(height_));
  return height_;
}

void State::writeSnapshotLocked(const std::string& where) {
  if (blockApplicationFailed_) {
    throw DynamicException("Cannot snapshot State after failed block application; reconstruct and recover State");
  }
  blockHashHistory_->validate(height_);
  const bool releaseGenesis = releaseRegistryAtGenesis(blockchain_.opt());
  // Publish through a unique, nonnumeric staging directory in the same parent as
  // the final numeric snapshot directory. The final name therefore only ever
  // appears via one atomic rename after every batch has been written, synced and
  // the database handle has been closed cleanly.
  const std::filesystem::path targetPath(where);
  const std::filesystem::path parentPath =
    targetPath.has_parent_path() ? targetPath.parent_path() : std::filesystem::path(".");
  const std::filesystem::path stagingPath =
    parentPath / ("." + targetPath.filename().string() + ".staging." + snapshotUniqueNonce());

  // Create DB directory for output
  DB out(stagingPath);
  std::unique_ptr<DB::StatusInjection> writerStatusFault;
  const bool failSecondDataBatch = snapshotWriterStatusFaultOperation_ != nullptr
    && std::strcmp(snapshotWriterStatusFaultOperation_, "second data batch write") == 0;
  const bool failTerminalBatch = snapshotWriterStatusFaultOperation_ != nullptr
    && std::strcmp(snapshotWriterStatusFaultOperation_, "terminal metadata batch write") == 0;
  const auto armBatchWriteFault = [&] {
    writerStatusFault = std::make_unique<DB::StatusInjection>(
      out, "batch write", rocksdb::Status::IOError("injected staged snapshot writer status"));
  };
  if (snapshotWriterStatusFaultOperation_ != nullptr
      && !failSecondDataBatch && !failTerminalBatch) {
    writerStatusFault = std::make_unique<DB::StatusInjection>(
      out, snapshotWriterStatusFaultOperation_,
      rocksdb::Status::IOError("injected staged snapshot writer status"));
  }

  std::vector<std::unique_ptr<DBBatch>> dataBatches;
  // Certify the complete bounded history with the same row digest and counts
  // as the rest of the generation; metadata is not exempt from corruption checks.
  Bytes historyData = Utils::makeBytes(UintConv::uint64ToBytes(blockHashHistory_->baseHeight));
  for (const auto& [height, hash] : blockHashHistory_->blocks) {
    Utils::appendBytes(historyData, UintConv::uint64ToBytes(height));
    Utils::appendBytes(historyData, hash);
  }
  auto historyBatch = std::make_unique<DBBatch>();
  historyBatch->push_back(StrConv::stringToBytes(kBlockHashHistoryKey), historyData, DBPrefix::snapshotMetadata);
  if (releaseGenesis) {
    historyBatch->push_back(StrConv::stringToBytes(kNativeRegistryGenesisKey),
                            StrConv::stringToBytes(kReleaseRegistry), DBPrefix::snapshotMetadata);
  }
  dataBatches.push_back(std::move(historyBatch));
  if (executionContext_) {
    const auto& context = *executionContext_;
    if (context.height != height_ || context.timeMicros != timeMicros_) {
      throw DynamicException("Cannot snapshot incoherent block execution context");
    }
    Bytes data = Utils::makeBytes(UintConv::uint64ToBytes(context.height));
    Utils::appendBytes(data, UintConv::uint64ToBytes(context.timeMicros));
    Utils::appendBytes(data, context.coinbase);
    Utils::appendBytes(data, context.blockHash);
    auto batch = std::make_unique<DBBatch>();
    batch->push_back(StrConv::stringToBytes(kBlockExecutionContextKey), data, DBPrefix::snapshotMetadata);
    dataBatches.push_back(std::move(batch));
  }
  std::map<Bytes, uint64_t> prefixCounts;
  std::map<Bytes, Bytes> digestRows;

  // Write the validator set schedule (all validator sets that State is keeping track of).
  // We need this when restoring a machine state because the SystemContract only keeps
  // the latest elected validator set (in other words, State does not delegate this
  // responsibility to the governance contract; the governance contract can be changed
  // to handle chain governance differently with a reduced risk of affecting the machine
  // plus consensus engine environment in an unintended way).
  std::unique_ptr<DBBatch> validatorBatch = std::make_unique<DBBatch>();
  for (int i = 0; i < validatorSets_.size(); ++i) {
    const std::vector<CometValidatorUpdate>& validators = validatorSets_[i].getValidators();
    const uint64_t& height = validatorSets_[i].getHeight();
    Bytes serializedValidatorSet;
    for (int j = 0; j < validators.size(); ++j) {
      Utils::appendBytes(serializedValidatorSet, validators[j].publicKey);
      Utils::appendBytes(serializedValidatorSet, IntConv::int64ToBytes(validators[j].power));
    }
    validatorBatch->push_back(
      UintConv::uint64ToBytes(height),
      serializedValidatorSet,
      DBPrefix::validatorSets
    );
  }
  dataBatches.push_back(std::move(validatorBatch));

  size_t count;

  // Write accounts_ in batches of 1,000; uses a bit more memory but should be faster
  // than just a loop of db.put(k,v).
  count = 0;
  std::unique_ptr<DBBatch> accBatch = std::make_unique<DBBatch>();
  for (const auto& [address, account] : this->accounts_) {
    accBatch->push_back(address, account->serialize(), DBPrefix::nativeAccounts);
    if (++count >= 1'000) {
      count = 0;
      dataBatches.push_back(std::move(accBatch));
      accBatch = std::make_unique<DBBatch>();
    }
  }
  dataBatches.push_back(std::move(accBatch));

  std::unique_ptr<DBBatch> contractBatch = std::make_unique<DBBatch>();
  for (const auto& [codeHash, code] : this->evmContracts_) {
    contractBatch->push_back(codeHash, *code, DBPrefix::evmContracts);
  }
  dataBatches.push_back(std::move(contractBatch));

  // Write vmStorage_ in batches of 1,000; uses a bit more memory but should be faster
  // than just a loop of db.put(k,v).
  count = 0;
  std::unique_ptr<DBBatch> vmBatch = std::make_unique<DBBatch>();
  for (const auto& [storageKey, storageValue] : this->vmStorage_) {
    vmBatch->push_back(
      Utils::makeBytes(bytes::join(storageKey.first, storageKey.second)),
      storageValue,
      DBPrefix::vmStorage
    );
    if (++count >= 1'000) {
      count = 0;
      dataBatches.push_back(std::move(vmBatch));
      vmBatch = std::make_unique<DBBatch>();
    }
  }
  dataBatches.push_back(std::move(vmBatch));

  // Write contracts_ (including any nested relations a contract persists in dump()).
  for (const auto& [address, baseContractPtr] : this->contracts_) {
    // REVIEW: Snapshotting should be done by a dedicated snapshotter node, and it may
    // make sense to add parallelization here (if the snapshotter will be using a dedicated
    // machine, for example). In that case, the number of snapshotter threads should be
    // a command-line, process-wide option e.g. --snapshot_threads <N>.
    dataBatches.push_back(std::make_unique<DBBatch>(baseContractPtr->dump()));
  }

  // Derive the completeness metadata from the exact core rows being written.
  //
  // The count and the digest are both derived from one full-key map, so a row that
  // appears twice (for example the same ERC721 operator approval emitted by two
  // contract dumps) is counted exactly once, matching the deduplicated row set the
  // loader reconstructs from RocksDB. Two different values for the same full key
  // cannot be published: the loader could only observe one of them, so the declared
  // digest would not describe the stored row set.
  std::map<Bytes, Bytes> certifiedRows;
  for (const auto& batch : dataBatches) {
    for (const DBEntry& entry : batch->getPuts()) {
      for (const Bytes& prefix : snapshotCertifiedPrefixes()) {
        if (entry.key.size() >= prefix.size()
            && Bytes(entry.key.begin(), entry.key.begin() + static_cast<std::ptrdiff_t>(prefix.size())) == prefix) {
          auto [it, inserted] = certifiedRows.emplace(entry.key, entry.value);
          if (!inserted && it->second != entry.value) {
            throw DynamicException(
              "Snapshot write failed; conflicting duplicate value for one full key."
            );
          }
          break;
        }
      }
    }
  }
  for (const auto& [key, value] : certifiedRows) {
    for (const Bytes& prefix : snapshotCertifiedPrefixes()) {
      if (key.size() >= prefix.size()
          && Bytes(key.begin(), key.begin() + static_cast<std::ptrdiff_t>(prefix.size())) == prefix) {
        ++prefixCounts[prefix];
        break;
      }
    }
  }
  digestRows = certifiedRows;
  uint64_t totalCertifiedRows = 0;
  for (const auto& [prefix, prefixCount] : prefixCounts) {
    totalCertifiedRows += prefixCount;
  }

  // Completeness metadata and the terminal marker are built as the last batch so that
  // they can only become visible after every data batch has been committed.
  std::unique_ptr<DBBatch> metaBatch = std::make_unique<DBBatch>();
  metaBatch->push_back(
    StrConv::stringToBytes("height_"),
    UintConv::uint64ToBytes(height_),
    DBPrefix::snapshotMetadata
  );
  metaBatch->push_back(
    StrConv::stringToBytes("timeMicros_"),
    UintConv::uint64ToBytes(timeMicros_),
    DBPrefix::snapshotMetadata
  );
  metaBatch->push_back(
    StrConv::stringToBytes("schema_"),
    StrConv::stringToBytes(kSnapshotSchema),
    DBPrefix::snapshotMetadata
  );
  metaBatch->push_back(
    StrConv::stringToBytes("activation_"),
    StrConv::stringToBytes(kSnapshotActivation),
    DBPrefix::snapshotMetadata
  );
  metaBatch->push_back(
    StrConv::stringToBytes("rows_"),
    UintConv::uint64ToBytes(totalCertifiedRows),
    DBPrefix::snapshotMetadata
  );
  metaBatch->push_back(
    StrConv::stringToBytes("digest_"),
    snapshotDigestOf(digestRows),
    DBPrefix::snapshotMetadata
  );
  for (const Bytes& prefix : snapshotCertifiedPrefixes()) {
    // Preserve the historical row set for snapshots of unmarked genesis.
    if (!releaseGenesis && prefix == nativeRegistryGenesisPrefix()) continue;
    metaBatch->push_back(
      StrConv::stringToBytes(snapshotPrefixCountKey(prefix)),
      UintConv::uint64ToBytes(prefixCounts[prefix]),
      DBPrefix::snapshotMetadata
    );
  }
  metaBatch->push_back(
    StrConv::stringToBytes("__END__"),
    Bytes(),
    DBPrefix::snapshotMetadata
  );

  // Phase one: evaluate every pending put of every batch, including the completeness
  // and terminal metadata, before committing anything. A fault in a later data batch
  // therefore cannot leave an earlier terminal marker over an incomplete generation.
  for (const auto& batch : dataBatches) {
    for (const DBEntry& entry : batch->getPuts()) {
      if (snapshotWriteFaultPredicate_ != nullptr
          && snapshotWriteFaultPredicate_(entry.key, entry.value)) {
        throw DynamicException(
          "Snapshot write failed; injected write fault prevented publication."
        );
      }
    }
  }
  for (const DBEntry& entry : metaBatch->getPuts()) {
    if (snapshotWriteFaultPredicate_ != nullptr
        && snapshotWriteFaultPredicate_(entry.key, entry.value)) {
      throw DynamicException(
        "Snapshot write failed; injected write fault prevented publication."
      );
    }
  }

  // Phase two: commit data batches first and the completeness/terminal batch last.
  // putBatch reports a RocksDB failure by throwing, so a silently ignored return
  // value is not possible here.
  bool firstDataBatchWritten = false;
  if (failSecondDataBatch && dataBatches.size() < 2)
    throw DynamicException("Snapshot test fault requires a second data batch");
  for (size_t i = 0; i < dataBatches.size(); ++i) {
    if (failSecondDataBatch && i == 1) armBatchWriteFault();
    out.putBatch(*dataBatches[i]);
    if (!firstDataBatchWritten) {
      firstDataBatchWritten = true;
      if (snapshotPublicationMilestoneHook_ != nullptr) {
        snapshotPublicationMilestoneHook_("postwrite");
      }
    }
  }
  if (failTerminalBatch) armBatchWriteFault();
  out.putBatch(*metaBatch);
  if (snapshotPublicationMilestoneHook_ != nullptr) {
    snapshotPublicationMilestoneHook_("postterminal");
  }

  // Durability: force the generation (including the terminal marker) to disk and
  // close the handle before publication. A close failure leaves the staging
  // directory unpublished and therefore non-discoverable.
  out.flush(true);
  if (snapshotPublicationMilestoneHook_ != nullptr) {
    snapshotPublicationMilestoneHook_("postflush");
  }
  if (!out.close()) {
    throw DynamicException(
      "Snapshot write failed; database close did not complete for the staged generation."
    );
  }
  if (snapshotPublicationMilestoneHook_ != nullptr) {
    snapshotPublicationMilestoneHook_("postclose");
  }

  // Upgraded canonical generations <snapshots>/<height> carry a publication
  // certificate (node-local storage, no activation height).
  const bool canonicalGeneration = parentPath.filename() == "snapshots"
    && targetPath.filename() == std::to_string(height_);
  const std::function<void(const char*)> milestone = [](const char* name) {
    if (snapshotPublicationMilestoneHook_ != nullptr) snapshotPublicationMilestoneHook_(name);
  };

  // Same-height retry: if the final name already exists, either it is a complete
  // generation at exactly this height (idempotent no-op) or it is incomplete and is
  // preserved as nonnumeric evidence before the new generation is published. A
  // canonical generation is reused only when it is trusted legacy or certified;
  // an uncertified upgraded generation is replaced exactly like an incomplete one.
  std::error_code existsEc;
  if (std::filesystem::exists(targetPath, existsEc) && !existsEc
      && snapshotGenerationComplete(targetPath, height_, releaseGenesis)) {
    const PublicationState publication = canonicalGeneration
      ? publicationStateOf(parentPath, height_) : PublicationState::Legacy;
    if (publication != PublicationState::Uncertified) {
      if (publication == PublicationState::Certified) {
        // An earlier attempt may have failed after its certificate rename but
        // before that rename was confirmed durable: install it again.
        installPublicationFile(targetPath, kPublicationCertificate, publicationText(height_),
                               "postcertfile", "postcertrename", milestone);
        milestone("postcertfsync");
      }
      std::error_code removeEc;
      std::filesystem::remove_all(stagingPath, removeEc);
      return;
    }
  }

  // The attempt marker is durable before the numeric name can change on every
  // attempt, so a generation exposed by this writer is never taken for legacy.
  if (canonicalGeneration) {
    installPublicationFile(parentPath, publicationAttemptName(height_), publicationText(height_),
                           "postmarkerfile", "postmarkerrename", milestone);
    milestone("postmarker");
  }

  if (std::filesystem::exists(targetPath, existsEc) && !existsEc) {
    const std::filesystem::path evidencePath =
      parentPath / (targetPath.filename().string() + ".incomplete." + snapshotUniqueNonce());
    std::error_code renameEc;
    std::filesystem::rename(targetPath, evidencePath, renameEc);
    if (renameEc) {
      throw DynamicException(
        "Snapshot write failed; could not preserve incomplete existing generation: "
        + renameEc.message()
      );
    }
  }

  // Publish atomically: a numeric snapshot directory is either absent or holds a
  // fully written, synced, closed generation.
  std::error_code publishEc;
  std::filesystem::rename(stagingPath, targetPath, publishEc);
  if (publishEc) {
    throw DynamicException(
      "Snapshot write failed; atomic publication rename did not complete: "
      + publishEc.message()
    );
  }

  if (!canonicalGeneration) {
    milestone("postrename");
    // Make the rename itself durable in the parent directory.
    snapshotFsyncDirectory(parentPath);
    milestone("postfsync");
    return;
  }

  // Certify only after the staged DB, the numeric rename and the parent
  // directory fsync have all succeeded. Any failure before the certificate is
  // durable leaves the generation unselectable and unpublishes it where possible.
  try {
    milestone("postrename");
    snapshotFsyncDirectory(parentPath);
    milestone("postfsync");
    installPublicationFile(targetPath, kPublicationCertificate, publicationText(height_),
                           "postcertfile", "postcertrename", milestone);
  } catch (...) {
    unpublishFailedGeneration(targetPath, parentPath, milestone);
    throw;
  }
  milestone("postcertfsync");
}

size_t State::loadOldSnapshot(const std::string& where) {
  LOGDEBUG("Found old snapshots directory, attempting to load genesis state from it: " + where);
  // Open existing data only: a missing or empty directory is refused, not
  // created and accepted as an old chain without accounts. A log file that ends
  // in the middle of a record is refused too: the last accounts would be missing.
  DB snapshotDb(where, DB::OpenMode::OpenComplete);
  // Legacy input has no modern completeness certificate. Decode and validate
  // all identity partitions locally before changing any live container.
  decltype(accounts_) stagedAccounts;
  for (const auto& entry : snapshotDb.getBatch(DBPrefix::nativeAccounts)) {
    if (entry.key.size() != ADDRESS_SIZE) {
      throw DynamicException("Read corrupt old snapshot; an account key has the wrong width.");
    }
    stagedAccounts.emplace(Address(entry.key), entry.value);
  }
  const size_t accountsRead = stagedAccounts.size();
  decltype(evmContracts_) stagedEvmContracts;
  for (const auto& entry : snapshotDb.getBatch(DBPrefix::evmContracts)) {
    if (entry.key.size() != 32) {
      throw DynamicException("Read corrupt old snapshot; an EVM code hash has the wrong width.");
    }
    stagedEvmContracts.emplace(Hash(entry.key), std::make_shared<Bytes>(entry.value));
  }
  for (auto& [address, account] : stagedAccounts) {
    if (account->contractType != ContractType::EVM) continue;
    const auto it = stagedEvmContracts.find(account->codeHash);
    if (it == stagedEvmContracts.end()) {
      throw DynamicException("Read corrupt old snapshot; missing EVM code binding at " + address.hex().get());
    }
    account->code = it->second;
  }
  decltype(vmStorage_) stagedVmStorage;
  for (const auto& entry : snapshotDb.getBatch(DBPrefix::vmStorage)) {
    if (entry.key.size() != ADDRESS_SIZE + 32) {
      throw DynamicException("Read corrupt old snapshot; a storage key has the wrong width.");
    }
    Address address(entry.key | std::views::take(ADDRESS_SIZE));
    Hash slot(entry.key | std::views::drop(ADDRESS_SIZE));
    stagedVmStorage.emplace(StorageKeyView(address, slot), entry.value);
  }
  auto stagedVmStorageOccupancy = ExecutionContext::buildStorageOccupancy(stagedVmStorage);
  ContractsContainerType stagedContracts;
  CreateContractFuncsType stagedCreateFuncs;
  ContractManager stagingManager(stagedContracts, stagedCreateFuncs, blockchain_.opt());
  for (const auto& entry : snapshotDb.getBatch(DBPrefix::contractManager)) {
    if (entry.key.size() != ADDRESS_SIZE) {
      throw DynamicException("Read corrupt old snapshot; a contract address has the wrong width.");
    }
    const Address address(entry.key);
    if (!stagingManager.loadFromDB<PersistedContractTypes>(entry, address, snapshotDb)) {
      bool fixtureLoaded = false;
#if defined(BUILD_TESTS)
      std::unique_ptr<BaseContract> fixture;
      fixtureLoaded = loadInstalledNativeContractFixture(entry, address, snapshotDb, fixture);
      if (fixtureLoaded) stagedContracts.emplace(address, std::move(fixture));
#endif
      if (!fixtureLoaded) {
        throw DynamicException("Read corrupt old snapshot; unknown contract: " + StrConv::bytesToString(entry.value));
      }
    }
  }
  const auto& manager = ProtocolContractAddresses.at("ContractManager");
  if (!stagedAccounts.contains(manager)) {
    auto [it, inserted] = stagedAccounts.emplace(manager, NonNullUniquePtr<Account>());
    it->second->nonce = 1;
    it->second->contractType = ContractType::CPP;
  }
  validateSnapshotIdentities(stagedAccounts, stagedEvmContracts, stagedContracts);
  stagedContracts.reserve(stagedContracts.size() + 1);
  stagedContracts.erase(manager);
  std::unique_lock lock(stateMutex_);
  const auto liveManager = contracts_.find(manager);
  if (liveManager != contracts_.end() && liveManager->second != nullptr) {
    stagedContracts.emplace(manager, std::unique_ptr<BaseContract>());
  } else {
    stagedContracts.emplace(manager, makeContractManager());
  }
  // Mirror the current loader's no-allocation publication. The preserved
  // manager keeps references to this State's canonical containers/functions.
  contracts_.swap(stagedContracts);
  const auto oldManager = stagedContracts.find(manager);
  if (oldManager != stagedContracts.end() && oldManager->second != nullptr) {
    contracts_.find(manager)->second.swap(oldManager->second);
  }
  accounts_.swap(stagedAccounts);
  evmContracts_.swap(stagedEvmContracts);
  vmStorage_.swap(stagedVmStorage);
  vmStorageOccupancy_.swap(stagedVmStorageOccupancy);
  mempoolModel_.clear();
  loadedOldSnapshot_ = true;
  return accountsRead;
}

void State::loadSnapshot(
  const std::string& where, bool genesisSnapshot,
  uint64_t fallbackHeight, uint64_t fallbackTimeMicros
) {
  // NOTE: This method is called in a loop that tries the most recent snapshot first and catches exceptions,
  // then tries the second most recent one and so on, so it's fine to just throw on error.

  LOGINFO("Loading snapshot from: " + where);

  // DB directory & instance (uncompressed). Open existing data only: a
  // missing or empty directory is refused, never created.
  DB in(where, DB::OpenMode::OpenExisting);

  // Read and validate the height/time metadata pair *before* wiping the state, so that a
  // corrupt snapshot cannot leave this State half-reset. height_ and timeMicros_ are a
  // single all-or-nothing pair: either both keys are present and decoded, or both are
  // absent in a legacy genesis snapshot and the explicit caller pair is restored.
  if (!in.has(std::string("__END__"), DBPrefix::snapshotMetadata)) {
    throw DynamicException("Read corrupt snapshot; missing __END__ field (snapshot is likely truncated).");
  }
  // InitChain has already verified the agreed marker when loading an embedded
  // genesis seed. A recovery snapshot must carry that proof itself, since
  // CometBFT can resume at a nonzero app height without calling InitChain.
  if ((!genesisSnapshot || in.has(kNativeRegistryGenesisKey, DBPrefix::snapshotMetadata))
      && !snapshotMatchesRegistry(in, releaseRegistryAtGenesis(blockchain_.opt()))) {
    throw DynamicException("Read snapshot with a different genesis native registry");
  }
  const bool hasHeight = in.has(std::string("height_"), DBPrefix::snapshotMetadata);
  const bool hasTimeMicros = in.has(std::string("timeMicros_"), DBPrefix::snapshotMetadata);
  if (hasHeight != hasTimeMicros) {
    throw DynamicException(
      "Read corrupt snapshot; height_ and timeMicros_ metadata must be present together."
    );
  }
  uint64_t snapshotHeight = 0;
  uint64_t snapshotTimeMicros = 0;
  if (hasHeight) {
    snapshotHeight = UintConv::bytesToUint64(in.get(std::string("height_"), DBPrefix::snapshotMetadata));
    snapshotTimeMicros = UintConv::bytesToUint64(in.get(std::string("timeMicros_"), DBPrefix::snapshotMetadata));
  } else {
    if (!genesisSnapshot) {
      throw DynamicException("Read corrupt snapshot; missing height_ and timeMicros_ fields.");
    }
    LOGWARNING(
      "Genesis snapshot has no height_/timeMicros_ metadata; restoring caller-supplied height " +
      std::to_string(fallbackHeight) + " and timeMicros " + std::to_string(fallbackTimeMicros)
    );
    snapshotHeight = fallbackHeight;
    snapshotTimeMicros = fallbackTimeMicros;
  }

  // A numeric snapshot directory name must match the height embedded in the
  // generation, so a directory cannot silently claim a height it does not hold.
  if (hasHeight) {
    const std::string dirName = std::filesystem::path(where).filename().string();
    const bool numericName = !dirName.empty()
      && std::all_of(dirName.begin(), dirName.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    if (numericName && dirName != std::to_string(snapshotHeight)) {
      throw DynamicException(
        "Refusing to certify snapshot; directory name does not match embedded snapshot height."
      );
    }
  }

  // Verify the versioned completeness metadata against the rows actually present
  // *before* any structural decoding. A pre-fix generation that merely carries an
  // __END__ marker is not certifiable: it must also carry publication
  // schema/activation provenance plus independent logical row counts and a digest
  // of the exact core row set. Checking provenance first is what makes an
  // ambiguous __END__-only generation fail with a publication-provenance error
  // instead of an incidental decode error from whatever rows it happens to hold.
  if (!genesisSnapshot) {
    if (!in.has(std::string("schema_"), DBPrefix::snapshotMetadata)) {
      throw DynamicException(
        "Refusing to certify snapshot; missing publication schema metadata "
        "(ambiguous pre-fix generation)."
      );
    }
    if (StrConv::bytesToString(in.get(std::string("schema_"), DBPrefix::snapshotMetadata)) != kSnapshotSchema) {
      throw DynamicException("Refusing to certify snapshot; unsupported publication schema.");
    }
    if (!in.has(std::string("activation_"), DBPrefix::snapshotMetadata)) {
      throw DynamicException("Refusing to certify snapshot; missing publication activation provenance.");
    }
    if (StrConv::bytesToString(in.get(std::string("activation_"), DBPrefix::snapshotMetadata)) != kSnapshotActivation) {
      throw DynamicException("Refusing to certify snapshot; unsupported publication activation.");
    }
    if (!in.has(std::string("rows_"), DBPrefix::snapshotMetadata)
        || !in.has(std::string("digest_"), DBPrefix::snapshotMetadata)) {
      throw DynamicException("Refusing to certify snapshot; missing logical completeness metadata.");
    }
    std::map<Bytes, uint64_t> actualCounts;
    std::map<Bytes, Bytes> actualDigestRows;
    for (const Bytes& prefix : snapshotCertifiedPrefixes()) {
      auto rows = in.getBatch(prefix);
      actualCounts[prefix] = static_cast<uint64_t>(rows.size());
      for (const DBEntry& entry : rows) {
        Bytes full(prefix.begin(), prefix.end());
        full.insert(full.end(), entry.key.begin(), entry.key.end());
        actualDigestRows.emplace(std::move(full), entry.value);
      }
      const std::string countKey = snapshotPrefixCountKey(prefix);
      if (!in.has(countKey, DBPrefix::snapshotMetadata)) {
        if (rows.empty() && mayOmitSnapshotCount(prefix)) continue;
        throw DynamicException("Refusing to certify snapshot; missing per-relation row count.");
      }
      const uint64_t declared = UintConv::bytesToUint64(in.get(countKey, DBPrefix::snapshotMetadata));
      if (declared != static_cast<uint64_t>(rows.size())) {
        throw DynamicException("Refusing to certify snapshot; logical row count mismatch (collided row set).");
      }
    }
    uint64_t actualRows = 0;
    for (const auto& [prefix, prefixCount] : actualCounts) {
      actualRows += prefixCount;
    }
    const uint64_t declaredRows = UintConv::bytesToUint64(
      in.get(std::string("rows_"), DBPrefix::snapshotMetadata)
    );
    if (declaredRows != actualRows) {
      throw DynamicException("Refusing to certify snapshot; total logical row count mismatch.");
    }
    if (snapshotDigestOf(actualDigestRows) != in.get(std::string("digest_"), DBPrefix::snapshotMetadata)) {
      throw DynamicException("Refusing to certify snapshot; logical row digest mismatch.");
    }
  }

  auto stagedHistory = std::make_shared<ExecutionContext::BlockHashHistory>();
  if (in.has(kBlockHashHistoryKey, DBPrefix::snapshotMetadata)) {
    const Bytes data = in.get(kBlockHashHistoryKey, DBPrefix::snapshotMetadata);
    if (data.size() < 8 || data.size() > 8 + 257 * 40 || (data.size() - 8) % 40 != 0) {
      throw DynamicException("Read corrupt snapshot; malformed BLOCKHASH history");
    }
    stagedHistory->baseHeight = UintConv::bytesToUint64(Bytes(data.begin(), data.begin() + 8));
    for (size_t offset = 8; offset < data.size(); offset += 40) {
      stagedHistory->blocks.emplace_back(
        UintConv::bytesToUint64(Bytes(data.begin() + offset, data.begin() + offset + 8)),
        Hash(Bytes(data.begin() + offset + 8, data.begin() + offset + 40)));
    }
  } else if (genesisSnapshot) {
    // An explicit genesis import starts a new Comet history at the caller's
    // genesis height. A recovery snapshot cannot make this assertion.
    stagedHistory->baseHeight = snapshotHeight;
  } else {
    throw DynamicException("Read legacy snapshot; missing BLOCKHASH history, replay from genesis required");
  }
  stagedHistory->validate(snapshotHeight);
  std::optional<BlockExecutionContext> stagedContext;
  if (in.has(kBlockExecutionContextKey, DBPrefix::snapshotMetadata)) {
    const Bytes data = in.get(kBlockExecutionContextKey, DBPrefix::snapshotMetadata);
    if (data.size() != 68) throw DynamicException("Read corrupt snapshot; malformed block execution context");
    stagedContext = BlockExecutionContext{
      UintConv::bytesToUint64(Bytes(data.begin(), data.begin()+8)),
      UintConv::bytesToUint64(Bytes(data.begin()+8, data.begin()+16)),
      Address(Bytes(data.begin()+16, data.begin()+36)), Hash(Bytes(data.begin()+36, data.end()))};
    const Hash expectedHash = stagedHistory->blocks.empty() ? Hash{} : stagedHistory->blocks.back().second;
    if (stagedContext->height != snapshotHeight || stagedContext->timeMicros != snapshotTimeMicros ||
        stagedContext->blockHash != expectedHash) {
      throw DynamicException("Read corrupt snapshot; inconsistent block execution context");
    }
  } else if (stagedHistory->blocks.empty()) {
    stagedContext = BlockExecutionContext{snapshotHeight, snapshotTimeMicros, Address{}, Hash{}};
  }

  // Decode the entire snapshot into candidate containers first. Nothing below this
  // point mutates live State members: a malformed or truncated snapshot throws with
  // the live state (accounts, code, storage, contracts, validator schedule, height,
  // time and block globals) fully intact.
  std::deque<ValidatorSet> stagedValidatorSets;
  int stagedCurrentValidatorSet = -1;

  // Load the validator set schedule
  uint64_t vsetCount = 0;
  auto vsetsFromDB = in.getBatch(DBPrefix::validatorSets);
  stagedCurrentValidatorSet = static_cast<int>(vsetsFromDB.size());
  for (const auto& dbEntry : vsetsFromDB) {
    if (dbEntry.key.size() != sizeof(uint64_t)) {
      throw DynamicException("Read corrupt snapshot; a validator set height has the wrong width.");
    }
    uint64_t height = UintConv::bytesToUint64(dbEntry.key);
    const Bytes& validatorSetBytes = dbEntry.value;
    // A serialized Secp256k1 PubKey is 33 bytes + 8 bytes int64_t voting power = 41
    if (validatorSetBytes.size() % 41 != 0) {
      throw DynamicException("Read corrupt snapshot; a serialized validator set is truncated.");
    }
    int validatorCount = validatorSetBytes.size() / 41;
    std::vector<CometValidatorUpdate> validators;
    std::set<Bytes> seenValidatorPubKeys;
    for (int i = 0; i < validatorCount; ++i) {
      int offset = 41 * i;
      Bytes validator(validatorSetBytes.begin() + offset, validatorSetBytes.begin() + offset + 33);
      Bytes votesBytes(validatorSetBytes.begin() + offset + 33, validatorSetBytes.begin() + offset + 41);
      int64_t votes = IntConv::bytesToInt64(votesBytes);
      // A validator identity must be unique within one set: duplicate public keys would
      // silently overwrite each other in ValidatorSet's address map, so reject the record
      // instead of sorting or deduplicating it.
      if (!seenValidatorPubKeys.insert(validator).second) {
        throw DynamicException("Read corrupt snapshot; a validator set contains a duplicate validator identity.");
      }
      validators.push_back(
        CometValidatorUpdate{
          validator,
          votes
        }
      );
    }
    stagedValidatorSets.push_front(ValidatorSet(height, validators)); // DB is a sorted container, so push oldest height first
    if (height <= snapshotHeight) {
      // This validator set is not yet one that is in the future, so it is the next candidate.
      --stagedCurrentValidatorSet;
    }
    ++vsetCount;
  }
  if (stagedCurrentValidatorSet == static_cast<int>(vsetsFromDB.size())) {
    throw DynamicException("Read corrupt snapshot: no validator set is current");
  }
  LOGXTRACE("Validator sets size: " + std::to_string(vsetCount));

  // Load accounts_
  decltype(this->accounts_) stagedAccounts;
  uint64_t accCount = 0;
  auto accountsFromDB = in.getBatch(DBPrefix::nativeAccounts);
  for (const auto& dbEntry : accountsFromDB) {
    if (dbEntry.key.size() != ADDRESS_SIZE) {
      throw DynamicException("Read corrupt snapshot; an account key has the wrong width.");
    }
    stagedAccounts.emplace(Address(dbEntry.key), dbEntry.value);
    ++accCount;
  }
  LOGXTRACE("Snapshot accounts size: " + std::to_string(accCount));

  // Load all EVM contracts from the DB into a fresh candidate map (replace, not accumulate).
  decltype(this->evmContracts_) stagedEvmContracts;
  for (const auto& dbEntry : in.getBatch(DBPrefix::evmContracts)) {
    if (dbEntry.key.size() != 32) {
      throw DynamicException("Read corrupt snapshot; an EVM code hash has the wrong width.");
    }
    Hash codeHash(dbEntry.key);
    stagedEvmContracts[codeHash] = std::make_shared<Bytes>(dbEntry.value);
  }

  for (auto& [address, account] : stagedAccounts) {
    if (account->contractType == ContractType::EVM) {
      auto it = stagedEvmContracts.find(account->codeHash);
      if (it != stagedEvmContracts.end()) {
        account->code = it->second;
      } else {
        LOGERROR("Account " + address.hex().get() + " is marked as EVM contract but code hash " + account->codeHash.hex().get() + " not found in DB");
        throw DynamicException("Account " + address.hex().get() + " is marked as EVM contract but code hash " + account->codeHash.hex().get() + " not found in DB");
      }
    }
  }

  // Load vmStorage_
  decltype(this->vmStorage_) stagedVmStorage;
  uint64_t vmCount = 0;
  for (const auto& dbEntry : in.getBatch(DBPrefix::vmStorage)) {
    if (dbEntry.key.size() != ADDRESS_SIZE + 32) {
      throw DynamicException("Read corrupt snapshot; a storage key has the wrong width.");
    }
    Address addr(dbEntry.key | std::views::take(ADDRESS_SIZE));
    Hash hash(dbEntry.key | std::views::drop(ADDRESS_SIZE));
    stagedVmStorage.emplace(StorageKeyView(addr, hash), dbEntry.value);
    ++vmCount;
  }
  LOGXTRACE("Snapshot vmStorage size: " + std::to_string(vmCount));
  auto stagedVmStorageOccupancy = ExecutionContext::buildStorageOccupancy(stagedVmStorage);

  // Load contracts_ into candidate containers through a candidate ContractManager.
  // The candidate manager references only the local containers below; the live
  // ContractManager instance is never replaced or reconstructed.
  ContractsContainerType stagedContracts;
  CreateContractFuncsType stagedCreateFuncs;
  ContractManager stagingContractManager(stagedContracts, stagedCreateFuncs, blockchain_.opt());
  uint64_t ctCount = 0;
  for (const DBEntry& contract : in.getBatch(DBPrefix::contractManager)) {
    if (contract.key.size() != ADDRESS_SIZE) {
      throw DynamicException("Read corrupt snapshot; a contract address has the wrong width.");
    }
    Address address(contract.key);
    if (!stagingContractManager.loadFromDB<PersistedContractTypes>(contract, address, in)) {
      bool fixtureLoaded = false;
#if defined(BUILD_TESTS)
      std::unique_ptr<BaseContract> fixtureContract;
      fixtureLoaded = loadInstalledNativeContractFixture(
        contract, address, in, fixtureContract
      );
      if (fixtureLoaded) {
        stagedContracts.insert(std::make_pair(address, std::move(fixtureContract)));
      }
#endif
      if (!fixtureLoaded) {
        throw DynamicException("Read corrupt snapshot; unknown contract: " + StrConv::bytesToString(contract.value));
      }
    }
    ++ctCount;
  }
  LOGXTRACE("Snapshot contracts size: " + std::to_string(ctCount));

  const Address& contractManagerAddress = ProtocolContractAddresses.at("ContractManager");

  // Both directions matter: a native object with an EVM/EOA account is as
  // incoherent as a CPP account lacking an object. Check cache hashes too.
  validateSnapshotIdentities(stagedAccounts, stagedEvmContracts, stagedContracts);

  // SystemContract must be present in non-genesis snapshots.
  // SystemContract must not be present in genesis snapshots.
  bool hasSystemContract = (
    stagedContracts.find(ProtocolContractAddresses.at("SystemContract")) != stagedContracts.end()
    && stagedAccounts.find(ProtocolContractAddresses.at("SystemContract")) != stagedAccounts.end()
  );
  if (genesisSnapshot && hasSystemContract) {
    // REVIEW: We could also just explicitly ignore (skip) the SystemContract when loading a genesis snapshot,
    //         instead of considering the whole snapshot invalid.
    throw DynamicException("Invalid genesis snapshot (has SystemContract).");
  }
  if (!genesisSnapshot) {
    if (!hasSystemContract) {
      throw DynamicException("Invalid snapshot (missing SystemContract).");
    }
    // Make sure it actually loaded
    if (stagedContracts[ProtocolContractAddresses.at("SystemContract")].get() == nullptr) {
      throw DynamicException("Invalid snapshot (missing SystemContract: nullptr).");
    }
  }

  // Older snapshots may not persist the ContractManager native account. Materialize
  // it in the *candidate* container so the publish transition performs no allocation.
  if (stagedAccounts.find(contractManagerAddress) == stagedAccounts.end()) {
    // accounts_ stores NonNullUniquePtr<Account>; construct the account in place
    // through the wrapper's forwarding constructor (a shared_ptr is not convertible).
    auto [cmAccountIt, inserted] = stagedAccounts.emplace(
      contractManagerAddress, NonNullUniquePtr<Account>()
    );
    cmAccountIt->second->nonce = 1;
    cmAccountIt->second->contractType = ContractType::CPP;
  }

  // Everything decoded and validated: perform a single no-fail ownership transition
  // under the state lock. The live ContractManager instance is preserved so all
  // references into contracts_/createContractFuncs_ remain valid.
  //
  // The candidate map is pre-sized for the preserved ContractManager so that no
  // allocation can occur after the live containers start changing. The transition is
  // a sequence of container swaps plus one unique_ptr swap: no element is constructed
  // or destroyed while the live container is observable in a partial state, and a
  // rejected candidate cannot reach this point at all.
  stagedContracts.reserve(stagedContracts.size() + 1);
  stagedContracts.erase(contractManagerAddress);

  std::unique_lock<std::shared_mutex> lock(stateMutex_);

  auto liveCmIt = this->contracts_.find(contractManagerAddress);
  if (liveCmIt != this->contracts_.end() && liveCmIt->second != nullptr) {
    // Reserve a null slot; the live ContractManager ownership is moved into it by the
    // noexcept pointer swap that follows the container swap.
    stagedContracts.emplace(contractManagerAddress, std::unique_ptr<BaseContract>());
  } else {
    stagedContracts.emplace(contractManagerAddress, makeContractManager());
  }

  this->contracts_.swap(stagedContracts);
  auto oldCmIt = stagedContracts.find(contractManagerAddress);
  if (oldCmIt != stagedContracts.end() && oldCmIt->second != nullptr) {
    this->contracts_.find(contractManagerAddress)->second.swap(oldCmIt->second);
  }

  this->accounts_.swap(stagedAccounts);
  // The canonical accounts were replaced at the commit point; admission state derived
  // from the previous lifetime is no longer meaningful and must be rebuilt from scratch.
  this->mempoolModel_.clear();
  this->evmContracts_.swap(stagedEvmContracts);
  this->vmStorage_.swap(stagedVmStorage);
  this->vmStorageOccupancy_.swap(stagedVmStorageOccupancy);
  this->validatorSets_.swap(stagedValidatorSets);
  this->currentValidatorSet_ = stagedCurrentValidatorSet;
  this->height_ = snapshotHeight;
  this->timeMicros_ = snapshotTimeMicros;
  this->blockHashHistory_ = std::move(stagedHistory);
  this->executionContext_ = std::move(stagedContext);

  // The block context globals are part of the same metadata pair. Restoring them
  // here keeps EVM replay on the loaded height/timestamp instead of the reset zeros.
  ContractGlobals::coinbase_ = Address();
  ContractGlobals::blockHash_ = Hash();
  ContractGlobals::blockHeight_ = snapshotHeight;
  ContractGlobals::blockTimestamp_ = snapshotTimeMicros;

  LOGXTRACE("Snapshot height: " + std::to_string(this->height_));
  LOGXTRACE("Snapshot timeMicros: " + std::to_string(this->timeMicros_));
}

void State::setBalance(const Address& addr, const uint256_t& balance) {
  std::unique_lock lock(this->stateMutex_);
  this->accounts_[addr]->balance = balance;
}

void State::requireHealthyState() const {
  if (blockApplicationFailed_) {
    throw DynamicException("State requires recovery after failed execution");
  }
}

BlockExecutionContext State::requireExecutionContext(const std::optional<uint64_t>& requestedBlock) const {
  if (blockApplicationFailed_) {
    throw VMExecutionError(-32603, "Block execution context not ready after failed block application; reconstruct and recover State", Bytes{});
  }
  if (!executionContext_ || executionContext_->height != height_ || executionContext_->timeMicros != timeMicros_) {
    throw VMExecutionError(-32603, "Block execution context not ready", Bytes{});
  }
  if (requestedBlock && *requestedBlock != executionContext_->height) {
    throw VMExecutionError(-32602, "Only latest or current State height is supported", Bytes{});
  }
  return *executionContext_;
}

namespace {

// EVMC carries gas in a signed 64-bit field (evmc_message::gas). Reject an
// unrepresentable RPC request before a host is built or a message dispatched.
void requireRepresentableGas(const EncodedMessageVariant& msg) {
  std::visit([](const auto& requested) {
    if (static_cast<uint256_t>(requested.gas()) > uint256_t(TxGas::maxRepresentableGasLimit)) {
      throw VMExecutionError(-32602, "Gas limit exceeds signed execution domain", Bytes());
    }
  }, msg);
}

uint64_t nextAdmissionHeight(uint64_t committedHeight) {
  return committedHeight == std::numeric_limits<uint64_t>::max() ? committedHeight : committedHeight + 1;
}

} // namespace

Bytes State::ethCall(EncodedStaticCallMessage& msg) {
  return ethCall(msg, std::nullopt);
}

Bytes State::ethCall(EncodedStaticCallMessage& msg, const std::optional<uint64_t>& requestedBlock) {
  EncodedCallMessage call(msg.from(), msg.to(), msg.gas(), uint256_t(0), msg.input());
  return ethCall(call, requestedBlock);
}

Bytes State::ethCall(EncodedMessageVariant msg, const std::optional<uint64_t>& requestedBlock,
                     const std::vector<AccessListEntry>& accessList) {
  // Ordinary execution temporarily writes into the journal under the unique
  // State lock. The Simulation host always reverts before releasing this lock.
  std::unique_lock lock(this->stateMutex_);
  blockHashHistory_->validate(height_);
  const auto blockContext = requireExecutionContext(requestedBlock);
  requireRepresentableGas(msg);
  try {
    if (!std::holds_alternative<EncodedCallMessage>(msg) &&
        !std::holds_alternative<EncodedCreateMessage>(msg)) {
      throw DynamicException("Invalid message type for RPC simulation");
    }
    const Address origin = std::visit([](const auto& message) { return Address(message.from()); }, msg);
    ExecutionContext context = ExecutionContext::Builder{}
      .storage(this->vmStorage_)
      .storageOccupancy(this->vmStorageOccupancy_)
      .accounts(this->accounts_)
      .contracts(this->contracts_)
      .evmContracts(this->evmContracts_)
      .blockHash(blockContext.blockHash)
      .blockHashHistory(blockHashHistory_)
      .txHash(Hash())
      .txOrigin(origin)
      .blockCoinbase(blockContext.coinbase)
      .txIndex(0)
      .blockNumber(static_cast<int64_t>(blockContext.height))
      .blockTimestamp(static_cast<int64_t>(blockContext.timeMicros))
      .blockGasLimit(COMETBFT_BLOCK_PARAM_MAX_GAS)
      .txGasPrice(FeeProfile::price)
      .chainId(blockchain_.opt().getChainID())
      .build();
    const Hash randomSeed = bytes::random();
    ContractHost host(this->vm_, this->blockchain_.storage(), randomSeed, context,
                      ContractHost::ExecutionMode::Simulation, &blockApplicationFailed_);
    context.setAccessList(accessList);
    Bytes output;
    if (auto* create = std::get_if<EncodedCreateMessage>(&msg)) {
      const Address created = host.simulate(*create);
      // Materialize the temporary runtime code before removing the account.
      output = Bytes(context.getAccount(created).getCode());
    } else {
      output = host.simulate(std::get<EncodedCallMessage>(msg));
    }
    host.finalize(ContractHost::Outcome::DiscardSimulation);
    return output;
  } catch (VMExecutionError& e) {
    throw;
  } catch (std::exception& e) {
    throw VMExecutionError(-32603, std::string("Internal error: ") + e.what(), Bytes());
  }
}

int64_t State::estimateGas(EncodedMessageVariant msg) {
  return estimateGas(std::move(msg), std::nullopt);
}

int64_t State::estimateGas(EncodedMessageVariant msg, const std::optional<uint64_t>& requestedBlock,
                           const std::vector<AccessListEntry>& accessList) {
  std::unique_lock lock(this->stateMutex_);
  blockHashHistory_->validate(height_);
  const auto blockContext = requireExecutionContext(requestedBlock);
  requireRepresentableGas(msg);
  try {
    if (!std::holds_alternative<EncodedCallMessage>(msg) &&
        !std::holds_alternative<EncodedCreateMessage>(msg)) {
      throw DynamicException("Invalid message type for gas estimation");
    }
    // The transaction can only enter the next block. Once that block is past the
    // legacy heights, simulate with its rules. Only at the last legacy height do
    // they differ from the latest block's rules, so only there the simulation
    // runs at the next height. Everywhere else the contract sees the latest
    // applied block, as in eth_call. Estimates for legacy inclusion heights are
    // unchanged.
    const uint64_t inclusionHeight = nextAdmissionHeight(blockContext.height);
    const bool activated = inclusionHeight > static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
    const uint64_t executionHeight = activated
      ? std::max(blockContext.height, static_cast<uint64_t>(ContractActivation::lastLegacyHeight) + 1)
      : blockContext.height;
    const Address origin = std::visit([](const auto& requested) { return Address(requested.from()); }, msg);
    const Hash randomSeed = bytes::random();

    // Runs the message on `budget`, always from the committed State, and returns
    // the gas it consumed there. Every change is discarded.
    const auto simulate = [&](Gas& budget) -> int64_t {
      ExecutionContext context = ExecutionContext::Builder{}
        .storage(this->vmStorage_)
        .storageOccupancy(this->vmStorageOccupancy_)
        .accounts(this->accounts_)
        .contracts(this->contracts_)
        .evmContracts(this->evmContracts_)
        .blockHash(blockContext.blockHash)
        .blockHashHistory(blockHashHistory_)
        .txHash(Hash())
        .txOrigin(origin)
        .blockCoinbase(blockContext.coinbase)
        .txIndex(0)
        .blockNumber(static_cast<int64_t>(executionHeight))
        .blockTimestamp(static_cast<int64_t>(blockContext.timeMicros))
        .blockGasLimit(COMETBFT_BLOCK_PARAM_MAX_GAS)
        .txGasPrice(FeeProfile::price)
        .chainId(blockchain_.opt().getChainID())
        .build();
      ContractHost host(
        this->vm_,
        this->blockchain_.storage(),
        randomSeed,
        context,
        ContractHost::ExecutionMode::Simulation,
        &blockApplicationFailed_
      );
      context.setAccessList(accessList);
      const uint256_t initial(budget);
      std::visit([&host, &budget](const auto& requested) {
        using Message = std::remove_cvref_t<decltype(requested)>;
        if constexpr (std::same_as<Message, EncodedCreateMessage>) {
          EncodedCreateMessage message(requested.from(), budget, requested.value(), requested.code());
          host.simulate(message);
        } else if constexpr (std::same_as<Message, EncodedCallMessage>) {
          EncodedCallMessage message(requested.from(), requested.to(), budget, requested.value(), requested.input());
          host.simulate(message);
        }
      }, msg);
      const uint256_t remaining(budget);
      if (remaining > initial) {
        throw VMExecutionError(-32603, "Gas meter increased during estimation", Bytes());
      }
      host.finalize(ContractHost::Outcome::DiscardSimulation);
      return static_cast<int64_t>(initial - remaining);
    };
    // Margin on the used gas, truncated: the historical 1.15 bit for bit for a
    // legacy inclusion height, 1.05 once the next block is past the legacy
    // heights (the sender pays the whole declared gas, so the
    // margin is never returned). Converting a double at or above 2^63 to int64_t
    // is undefined, so saturate those estimates instead.
    const double margin = activated ? 1.05 : 1.15;
    const auto withMargin = [margin](int64_t used) -> int64_t {
      const double scaled = static_cast<double>(used) * margin;
      if (!(scaled < 9223372036854775808.0)) return std::numeric_limits<int64_t>::max();
      return static_cast<int64_t>(scaled);
    };

    int64_t estimate = 0;
    if (!activated) {
      estimate = withMargin(simulate(std::visit([](auto& requested) -> Gas& { return requested.gas(); }, msg)));
    } else {
      // Same order as processTransaction: the gas limit is capped (EIP-7825) and
      // must cover the intrinsic gas and the EIP-7623 floor; then the intrinsic
      // is charged once. The host charges its 21000 base, so take the rest here.
      const uint256_t limit = std::min(
        std::visit([](const auto& requested) { return static_cast<uint256_t>(requested.gas()); }, msg),
        uint256_t(TxGas::osakaGasLimit));
      const TxGas::Admission admission = std::visit([&](const auto& requested) {
        using Message = std::remove_cvref_t<decltype(requested)>;
        Bytes payload;
        if constexpr (std::same_as<Message, EncodedCreateMessage>) {
          payload = Bytes(requested.code());
        } else if constexpr (std::same_as<Message, EncodedCallMessage>) {
          payload = Bytes(requested.input());
        }
        return TxGas::checkAdmission(limit, payload, std::same_as<Message, EncodedCreateMessage>,
                                     accessList, TxGas::rulesetAt(inclusionHeight));
      }, msg);
      if (admission.initcodeTooLarge) {
        throw VMExecutionError(-32000, "Initcode exceeds the maximum size", Bytes());
      }
      if (!admission.sufficient) {
        throw VMExecutionError(-32000, "Gas required exceeds allowance (" + limit.str() + ")", Bytes());
      }
      const uint256_t remainder = admission.intrinsicGas - uint256_t(CONTRACT_EXECUTION_COST);
      Gas budget(limit - remainder);
      const int64_t used = simulate(budget) + static_cast<int64_t>(remainder);
      // The floor is exact, so it is a lower bound and takes no margin.
      estimate = std::min(
        std::max(withMargin(used), static_cast<int64_t>(admission.floorGas)),
        static_cast<int64_t>(TxGas::osakaGasLimit));

      // A call only gets 63/64 of the remaining gas, and a contract can ask how much
      // is left, so work in deep calls may need a larger limit than it uses. Try the
      // estimate, and raise it until the message succeeds. `limit` is known to work.
      const auto succeedsWith = [&](int64_t gasLimit) -> bool {
        try {
          Gas attempt(uint256_t(gasLimit) - remainder);
          simulate(attempt);
          return true;
        } catch (const std::bad_alloc&) {
          throw;
        } catch (const std::exception&) {
          if (blockApplicationFailed_) throw;
          return false;
        }
      };
      // All attempts after the first use at most about this much gas together, because
      // a block waits for this call. `enough` is a valid answer at any time.
      int64_t searchGas = 2 * static_cast<int64_t>(TxGas::osakaGasLimit) - estimate;
      if (estimate < static_cast<int64_t>(limit) && !succeedsWith(estimate)) {
        int64_t tooLow = estimate;
        int64_t enough = static_cast<int64_t>(limit);
        // The sender pays the whole limit, so stop within 1/64 of the lowest one.
        // Most contracts need little more, so do not start in the middle.
        while (enough - tooLow > enough / 64) {
          const int64_t next = std::min(tooLow + (enough - tooLow) / 2, tooLow + tooLow / 4);
          if ((searchGas -= next) < 0) break;
          if (succeedsWith(next)) enough = next;
          else tooLow = next;
        }
        estimate = enough;
      }
    }
    return estimate;
  } catch (VMExecutionError& e) {
    throw;
  } catch (std::exception& e) {
    throw VMExecutionError(-32603, std::string("Internal error: ") + e.what(), Bytes());
  }
}

std::vector<std::pair<std::string, Address>> State::getCppContracts() const {
  std::shared_lock lock(this->stateMutex_);
  requireHealthyState();
  std::vector<std::pair<std::string, Address>> contracts;
  for (const auto& [address, contract] : this->contracts_) {
    contracts.emplace_back(contract->getContractName(), address);
  }
  std::sort(contracts.begin(), contracts.end(), [](const auto& lhs, const auto& rhs) {
    return std::lexicographical_compare(
      lhs.second.cbegin(), lhs.second.cend(), rhs.second.cbegin(), rhs.second.cend()
    );
  });
  return contracts;
}

std::vector<Address> State::getEvmContracts() const {
  std::shared_lock lock(this->stateMutex_);
  requireHealthyState();
  std::vector<Address> contracts;
  for (const auto& [addr, acc] : this->accounts_) {
    if (acc->contractType == ContractType::EVM) contracts.emplace_back(addr);
  }
  std::sort(contracts.begin(), contracts.end(), [](const Address& lhs, const Address& rhs) {
    return std::lexicographical_compare(
      lhs.cbegin(), lhs.cend(), rhs.cbegin(), rhs.cend()
    );
  });
  return contracts;
}

Bytes State::getContractCode(const Address &addr) const {
  std::shared_lock lock(this->stateMutex_);
  requireHealthyState();
  auto it = this->accounts_.find(addr);
  if (it == this->accounts_.end()) {
    return {};
  }
  const BaseContract* native = nullptr;
  if (it->second->contractType == ContractType::CPP) {
    auto contractIt = this->contracts_.find(addr);
    if (contractIt == this->contracts_.end() || contractIt->second == nullptr) {
      return {};
    }
    native = contractIt->second.get();
  }
  return AccountCodeIdentity(ExecutionContext::AccountView(it->second.get()), true, native).bytes();
}

bool State::validateTransaction(const TxBlock& tx, bool affectsMempool, MempoolModel *mm,
                                std::optional<uint64_t> blockHeight) {
  std::unique_lock lock(this->stateMutex_);
  if (blockApplicationFailed_) return false;
  return validateTransactionInternal(tx, affectsMempool, mm,
                                     blockHeight.value_or(nextAdmissionHeight(height_)));
}

void State::removeTxFromMempoolModel(const TxBlock& tx) {
  // ALWAYS operates on mempoolModel_, irrespective of whether validateTransactionInternal()
  // is called with a custom/temporary mempool model.
  auto fromIt = mempoolModel_.find(tx.getFrom());
  if (fromIt == mempoolModel_.end()) {
    return;
  }
  uint64_t nonce64 = static_cast<uint64_t>(tx.getNonce());
  auto& nonceMap = fromIt->second;
  auto nonceIt = nonceMap.find(nonce64);
  if (nonceIt == nonceMap.end()) {
    return;
  }
  auto& hashMap = nonceIt->second;
  auto hashIt = hashMap.find(tx.hash());
  if (hashIt != hashMap.end()) {
    hashMap.erase(hashIt);
  }
  if (hashMap.empty()) {
    nonceMap.erase(nonceIt);
  }
  if (nonceMap.empty()) {
    mempoolModel_.erase(fromIt);
  }
}

void State::removeTxFromMempoolModel(const TxBlock& tx, MempoolModelIt& fromIt, MempoolModelNonceIt& nonceIt, MempoolModelHashIt& hashIt) {
  // ALWAYS operates on mempoolModel_, irrespective of whether validateTransactionInternal()
  // is called with a custom/temporary mempool model.
  auto& nonceMap = fromIt->second;
  auto& hashMap = nonceIt->second;
  hashMap.erase(hashIt);
  if (hashMap.empty()) {
    nonceMap.erase(nonceIt);
  }
  if (nonceMap.empty()) {
    mempoolModel_.erase(fromIt);
  }
}

void State::removeUsedNoncesFromMempoolModel(const Address& from) {
  const auto fromIt = mempoolModel_.find(from);
  const auto accountIt = accounts_.find(from);
  if (fromIt == mempoolModel_.end() || accountIt == accounts_.end()) return;
  auto& nonceMap = fromIt->second;
  nonceMap.erase(nonceMap.begin(), nonceMap.lower_bound(accountIt->second->nonce));
  if (nonceMap.empty()) mempoolModel_.erase(fromIt);
}

void State::forgetUnrelayedTransaction(const TxBlock& tx) {
  std::unique_lock lock(this->stateMutex_);
  removeTxFromMempoolModel(tx);
}

std::optional<Hash> State::getAppliedBlockHash(uint64_t height) const {
  std::shared_lock lock(this->stateMutex_);
  const auto& blocks = blockHashHistory_->blocks;
  if (blocks.empty() || blocks.back().first != height) return std::nullopt;
  return blocks.back().second;
}

bool State::validateTransactionInternal(const TxBlock& tx, bool affectsMempool, MempoolModel *mm,
                                        uint64_t blockHeight) {
  // NOTE: Caller must have stateMutex_ locked.
  // NOTE: Signature of the originating account and other constraints are checked in TxBlock().
  const auto fee = FeeProfile::checkAdmission(tx);
  if (!fee) return false;

  // Set mm to &mempoolModel_ if mm == nullptr, so the code can use mm below.
  // All mempool model operations will be using the mm pointer, except for removeTxFromMempoolModel()
  //  and ejectTxFromMempoolModel() which *always* operate on mempoolModel_ and not the given temporary.
  bool customMM = true;
  if (mm == nullptr) {
    customMM = false;
    mm = &mempoolModel_;
  }

  // Pending nonces are keyed by uint64_t. Boost's checked conversion of a
  // larger parsed nonce throws, so reject it before any canonical-model lookup.
  const uint256_t txNonce = tx.getNonce();
  if (txNonce > uint256_t(std::numeric_limits<uint64_t>::max())) {
    return false;
  }
  // A transaction at the maximum representable nonce can never be executed without
  // wrapping the account nonce back to zero, so reject it here, before any canonical
  // or temporary mempool model lookup/mutation (CheckTx, recheck, RPC, PrepareProposal).
  if (txNonce == uint256_t(std::numeric_limits<uint64_t>::max())) {
    return false;
  }

  // Iterators specific for looking up the tx into the state's mempoolModel_
  // (and NOT the custom MM, if any)
  MempoolModelIt stateFromIt = mempoolModel_.find(tx.getFrom());
  MempoolModelNonceIt stateNonceIt;
  MempoolModelHashIt stateHashIt;
  bool* txEjectFlagPtr = nullptr;

  // Verify if transaction already exists within the mempoolModel_.
  // If in mempoolModel_ and flagged as ejected (verified before and flagged as failed) then
  //   we have to fail it going forward. A tx flagged as "ejected" will return false on the
  //   next validateTransaction() that is called by the CheckTx ABCI callback, which will
  //   cause it to be removed from the actual mempool in the CometBFT process. That means
  //   it's dead; it will not be included in a block regardless, not until we can purge it
  //   from the CometBFT mempool, at which point we remove the tx entry (and thus the
  //   eject flag==true for the tx) from the mempoolModel_, at which point it can be resent
  //   in the future, get an actual validity check that isn't aborted due to the eject flag.
  // Tx ejection is always checked against mempoolModel_, because ejection doesn't make sense
  //   when applied to a temporary mempool. The temp mempool is for checking what happens when
  //   the State is presented transactions in a given sequence; it doesn't know which transactions
  //   have already been killed in the State's mempoolModel_ and will thus fail validation when
  //   it is time to actually process a proposed block for example.
  bool alreadyInMempool = false; // Flag to indicate if we found the tx in mempool and it's valid
  if (stateFromIt != mempoolModel_.end()) {
    uint64_t nonce64 = static_cast<uint64_t>(tx.getNonce());
    stateNonceIt = stateFromIt->second.find(nonce64);
    if (stateNonceIt != stateFromIt->second.end()) {
      auto& hashMap = stateNonceIt->second;
      stateHashIt = hashMap.find(tx.hash());
      if (stateHashIt != hashMap.end()) {
        // Found an entry for (from, nonce, txHash)
        std::pair<uint256_t, bool>& txEntry = stateHashIt->second;
        if (txEntry.second) {
          // Tx is marked as ejected
          // LOGXTRACE(
          //   "Transaction: " + tx.hash().hex().get() +
          //   " is already in mempool but marked ejected. Failing immediately."
          // );
          // If rejecting the transaction will affect the mempool, then we can
          // update our internal mempool model to exclude it.
          if (affectsMempool) {
            removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
          }
          return false;
        }
        // Tx not ejected, so just keep going to re-check tx validity
        // LOGXTRACE(
        //   "Transaction: " + tx.hash().hex().get() +
        //   " is already in mempool and not ejected."
        // );
        alreadyInMempool = true;
        txEjectFlagPtr = &(txEntry.second);
      }
    }
  }

  // NOTE that if !alreadInMempool, then we don't ever need to create an entry with
  //   the ejected flag set to true for it, because if it isn't in mempoolModel_ at
  //   all then it means that finding it invalid in a temporary mempoolModel (mm)
  //   generates no need at all to let the State's mempoolModel_ know in advance
  //   that the tx in question is invalid, since if it isn't in the mempoolModel_
  //   then it means we never got CheckTx for it from the ABCI, meaning CometBFT
  //   doesn't know about it in the first place.
  // This could only ever be a false prerequisite if CometBFT somehow persisted
  //   its mempool on disk and the BDK node process didn't. But it doesn't, so
  //   if it isn't in mempoolModel_, then CometBFT must not have it in its mempool.

  // Deterministic pre-admission gas preflight shared with every ingress path.
  // It runs before nonce, balance, mempool, code-cache or durable mutation and
  // combines the EVMC int64 gas domain with the type-2 intrinsic rules (base,
  // calldata, access list, EIP-3860 initcode length and word cost).
  {
    const TxGas::Admission admission = TxGas::checkAdmission(
      tx.getGasLimit(), tx.getData(), !tx.hasTo(), tx.getAccessList(),
      TxGas::rulesetAt(blockHeight)
    );
    if (!TxGas::allowsType2GasLimit(tx.getGasLimit(), blockHeight)
        || !admission.representable || admission.initcodeTooLarge || !admission.sufficient) {
      if (alreadyInMempool) {
        if (affectsMempool) {
          removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
        } else {
          *txEjectFlagPtr = true;
        }
      }
      return false;
    }
  }

  // The transaction is invalid if the originator account simply doesn't exist.
  auto accountIt = this->accounts_.find(tx.getFrom());
  if (accountIt == this->accounts_.end()) {
    // LOGXTRACE("Account doesn't exist (0 balance and 0 nonce)");
    if (affectsMempool) {
       if (alreadyInMempool) {
        removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
      }
    } else {
      if (alreadyInMempool) {
        *txEjectFlagPtr = true;
      }
    }
    return false;
  }
  const uint256_t accBalance = accountIt->second->balance;
  const uint256_t accNonce = accountIt->second->nonce;

  const uint64_t txNonceUint64 = static_cast<uint64_t>(txNonce);

  // If a block has multiple transactions for the same account within it, then
  //   transactions for nonces [account_nonce], [account_nonce+1], [account_nonce+2], etc.
  //   should all be considered individually valid.
  //   In other words, when checking if a *block* is valid, each transaction that is validated
  //   in sequence will create a speculative nonce cache that is specific to the block validation
  //   loop, which affects the result of checking whether a transaction is valid or not.
  // And finally, when preparing a block proposal (PrepareProposal), transactions should be
  //   reordered so that (a) [account_nonce], [account_nonce+1], [account_nonce+2] is respected
  //   and (b) if a nonce is skipped in a sequence, e.g. [account_nonce], [account_nonce+2], the
  //   proposal will exclude the transactions that have no way of being valid in that block (in
  //   that case, [account_nonce+2].

  // The transaction is invalid if the tx nonce is in the past.
  if (txNonce < accNonce) {
    // LOGXTRACE(
    //   "Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() +
    //   " is in the past; current: " + accNonce.str()
    // );
    if (affectsMempool) {
       if (alreadyInMempool) {
        removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
      }
    } else {
      if (alreadyInMempool) {
        *txEjectFlagPtr = true;
      }
    }
    return false;
  }

  // If the transaction is in the future, we need to find intermediary nonces already in
  // the RAM-based mempool model, otherwise we just reject them (client must just [re]send
  // the transactions with the missing nonces first).
  // Also, we need the sum of the costs of all these transactions that needs to be added to
  // the cost of *this* transaction to see if it can be afforded.
  uint256_t costOfAllPreviousTxs = 0;
  if (txNonce > accNonce) {
    auto fromIt = mm->find(tx.getFrom()); // Check sequencing in mm (may be a custom mm)
    if (fromIt == mm->end()) {
      // LOGXTRACE(
      //   "Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() +
      //   " is in the future but no mempool entries exist for that account; current: " + accNonce.str()
      // );
      if (affectsMempool) {
        if (alreadyInMempool) {
          removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
        }
      } else {
        if (alreadyInMempool) {
          *txEjectFlagPtr = true;
        }
      }
      return false;
    }

    // For each intermediary nonce, collect the maximum cost among all non-ejected txs
    const uint64_t accNonceUint64 = static_cast<uint64_t>(accNonce);
    for (uint64_t inonce = accNonceUint64; inonce < txNonceUint64; ++inonce) {
      // LOGXTRACE(
      //   "Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() +
      //  " checking inonce " + std::to_string(inonce)
      // );
      auto nonceIt = fromIt->second.find(inonce);
      // Shouldn't need to check for empty map if we are doing maintenance correctly at removeTxFromMempoolModel()
      if (nonceIt == fromIt->second.end() /*|| nonceIt->second.size() == 0*/) {
        // No transaction for this nonce => can't fill the gap
        // LOGXTRACE(
        //   "Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() +
        //   " is missing intermediate nonce " + std::to_string(inonce)
        // );
        if (affectsMempool) {
          if (alreadyInMempool) {
            removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
          }
        } else {
          if (alreadyInMempool) {
            *txEjectFlagPtr = true;
          }
        }
        return false;
      } else {
        //LOGXTRACE("Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() + " found entries for inonce " + std::to_string(inonce));
      }

      const auto& hashMap = nonceIt->second;
      //LOGXTRACE("inonce entries size: " + std::to_string(hashMap.size())); // should never be 0
      bool foundValidTx = false;
      uint256_t maxCostForNonce = 0;

      // Among all txs for this (from, inonce), pick the max cost of any non-ejected one
      // This is a worst-case estimation: we assume the tx that will be picked will be
      // the worst in terms of cost.
      // REVIEW: instead, we could try to guess which one has the largest fee and thus
      // would be the actually prioritized one, and then use the cost (which includes
      // transfer value) when estimating the total cost of all txs within a nonce sequence.
      for (const auto& [hash, costEjectPair] : hashMap) {
        const auto& [cost, isEjected] = costEjectPair;
        if (!isEjected) {
          foundValidTx = true;
          if (cost > maxCostForNonce) {
            maxCostForNonce = cost;
          }
        }
      }

      if (!foundValidTx) {
        // All transactions for that nonce are ejected => no valid coverage for the gap
        // LOGXTRACE(
        //   "Transaction: " + tx.hash().hex().get() + " nonce " + txNonce.str() +
        //   " cannot be validated because nonce " + std::to_string(inonce) +
        //   " is present, but all are ejected."
        // );
        if (affectsMempool) {
          if (alreadyInMempool) {
            removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
          }
        } else {
          if (alreadyInMempool) {
            *txEjectFlagPtr = true;
          }
        }
        return false;
      }

      if (maxCostForNonce > accBalance - costOfAllPreviousTxs) {
        if (alreadyInMempool) {
          if (affectsMempool) {
            removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
          } else {
            *txEjectFlagPtr = true;
          }
        }
        return false;
      }
      costOfAllPreviousTxs += maxCostForNonce;
    }
  }

  // The transaction is invalid if the originator account cannot pay for the transaction
  // and all earlier transactions with earlier nonces for the same from account, if any.
  // (considering the worst case total cost at each nonce: value transferred + max fee).
  const uint256_t txWithFees = fee->totalCost;
  if (txWithFees > accBalance - costOfAllPreviousTxs) {
    // LOGXTRACE(
    //   "Transaction sender: " + tx.getFrom().hex().get() +
    //   " doesn't have enough balance to send transaction. Required: " +
    //   (txWithFees + costOfAllPreviousTxs).str() + ", has: " + accBalance.str()
    // );
    if (affectsMempool) {
       if (alreadyInMempool) {
        removeTxFromMempoolModel(tx, stateFromIt, stateNonceIt, stateHashIt);
      }
    } else {
      if (alreadyInMempool) {
        *txEjectFlagPtr = true;
      }
    }
    return false;
  }

  // We are going to accept it, so make sure it is added to the mempool model.
  // If custoMM == true, we need to ensure it is inserted in the custom mm-> since
  //   alreadyInMempool is tracking only membership in the State's mempoolModel_
  if (!alreadyInMempool || customMM) {
    auto& nonceMap = (*mm)[tx.getFrom()];
    auto& hashMap = nonceMap[txNonceUint64];
    hashMap[tx.hash()] = std::make_pair(txWithFees, false);
    // LOGXTRACE(
    //   "Transaction: " + tx.hash().hex().get() +
    //   " added to mempool model (custom = " + std::to_string(customMM) + "; from=" + tx.getFrom().hex().get() +
    //   ", nonce=" + txNonce.str() +
    //   ", cost=" + txWithFees.str() + ")."
    // );
  }
  // else {
  //  LOGXTRACE(
  //    "Transaction: " + tx.hash().hex().get() +
  //    " already in mempool is valid (custom = " + std::to_string(customMM) + "; from=" + tx.getFrom().hex().get() +
  //     ", nonce=" + txNonce.str() +
  //     ", cost=" + txWithFees.str() + ")."
  //   );
  // }

  // If the originating account can pay for it and the nonce is valid, then it is valid (that is,
  // it can be included in a block because it does not invalidate it).
  return true;
}

bool State::validateProposalTransaction(
  const TxBlock& tx, ProposalModel& model, std::optional<uint64_t> blockHeight
) {
  // NOTE: This is the ProcessProposal path. It is a deterministic read of the canonical
  // accounts plus the caller-owned proposal model: it never looks up, removes from, or
  // ejects from the real mempoolModel_, so PrepareProposal/RPC preflight and local
  // replacement/ejection policy cannot poison a later consensus decision.
  std::shared_lock<std::shared_mutex> lock(this->stateMutex_);
  if (blockApplicationFailed_) return false;
  const uint64_t inclusionHeight = blockHeight.value_or(nextAdmissionHeight(height_));
  if (!TxGas::allowsType2GasLimit(tx.getGasLimit(), inclusionHeight)) {
    return false;
  }
  const auto fee = FeeProfile::checkAdmission(tx);
  if (!fee) return false;

  // Pending proposal nonces are keyed by uint64_t, mirroring CheckTx. Reject an
  // unrepresentable nonce before consulting or mutating the proposal model.
  const uint256_t txNonce = tx.getNonce();
  if (txNonce > uint256_t(std::numeric_limits<uint64_t>::max())) {
    return false;
  }
  // Reject the maximum nonce before touching the proposal model: accepting it would
  // store `nextNonce = UINT64_MAX + 1`, which wraps to zero in uint64_t arithmetic.
  if (txNonce == uint256_t(std::numeric_limits<uint64_t>::max())) {
    return false;
  }
  const uint64_t txNonceUint64 = static_cast<uint64_t>(txNonce);

  // Deterministic pre-admission gas/intrinsic preflight shared with every ingress and
  // execution path. Pure computation; it touches no mempool state.
  {
    const TxGas::Admission admission = TxGas::checkAdmission(
      tx.getGasLimit(), tx.getData(), !tx.hasTo(), tx.getAccessList(),
      TxGas::rulesetAt(inclusionHeight)
    );
    if (!admission.representable || admission.initcodeTooLarge || !admission.sufficient) {
      return false;
    }
  }

  // The proposal can only spend from accounts that exist in canonical State.
  auto accountIt = this->accounts_.find(tx.getFrom());
  if (accountIt == this->accounts_.end()) {
    return false;
  }
  const uint256_t accBalance = accountIt->second->balance;
  const uint256_t accNonce = accountIt->second->nonce;

  // ProcessProposal has no mempool from which to fill nonce gaps, so the proposal must
  // occupy a contiguous sequence starting at the canonical account nonce.
  if (txNonce < accNonce) {
    return false;
  }

  auto senderIt = model.senders.find(tx.getFrom());
  const uint64_t expectedNonce = (senderIt == model.senders.end())
    ? static_cast<uint64_t>(accNonce) // accNonce <= txNonce <= uint64_t max here
    : senderIt->second.nextNonce;
  // Rejects gaps, past nonces, an exact-byte duplicate and a distinct replacement that
  // would occupy a nonce already used in this proposal: all of them fail this single
  // next-expected-nonce comparison.
  if (txNonceUint64 != expectedNonce) {
    return false;
  }

  if (senderIt != model.senders.end() && senderIt->second.admittedHashes.find(tx.hash()) != senderIt->second.admittedHashes.end()) {
    return false;
  }

  const uint256_t txWithFees = fee->totalCost;
  const uint256_t priorCost = senderIt == model.senders.end() ? uint256_t(0) : senderIt->second.reservedCost;
  if (priorCost > accBalance || txWithFees > accBalance - priorCost) {
    return false;
  }
  const uint256_t newReservedCost = priorCost + txWithFees;

  // Accept: record the admission only after every check passed, so a rejected
  // transaction leaves both the canonical State and the proposal model untouched.
  if (senderIt == model.senders.end()) {
    senderIt = model.senders.try_emplace(tx.getFrom()).first;
    senderIt->second.nextNonce = static_cast<uint64_t>(accNonce);
  }
  senderIt->second.nextNonce = txNonceUint64 + 1;
  senderIt->second.reservedCost = newReservedCost;
  senderIt->second.admittedHashes.emplace(tx.hash(), true);
  return true;
}

void State::processBlock(
  const FinalizedBlock& block, std::vector<bool>& succeeded, std::vector<uint64_t>& gasUsed,
  std::vector<CometValidatorUpdate>& validatorUpdates
) {
  // NOTE: validatorCometAddressToEthAddress() locks the stateMutex_, so call it before we lock it again below.
  //       (easier than creating a xxxInternal() version of it...)
  // The coinbase address that gets all the block fees, etc. is the block proposer.
  // Address derivation schemes (from the same Secp256k1 public key) differ between CometBFT and Eth.
  // So we need to map CometBFT Address to CometValidatorUpdate (a validator public key)
  //   and then use the validator public key to compute the correct Eth Address.
  Address proposerEthAddr = blockchain_.state().validatorCometAddressToEthAddress(block.getProposerAddr());

  std::unique_lock lock(this->stateMutex_);
  if (blockApplicationFailed_) {
    throw DynamicException("Cannot process another block after failed block application; reconstruct and recover State");
  }

  // NOTE: Block should already have been validated by the caller.

  // Although block validation should have already been done, ensure
  // that the block height is the expected one.
  if (block.getNHeight() != height_ + 1) {
    throw DynamicException(
      "State::processBlock(): current height is " +
      std::to_string(height_) + " and block height is " +
      std::to_string(block.getNHeight())
    );
  }
  blockHashHistory_->validate(height_);
  if (!blockHashHistory_->blocks.empty() && block.getPrevBlockHash() != Hash{} &&
      block.getPrevBlockHash() != blockHashHistory_->blocks.back().second) {
    throw DynamicException("State::processBlock(): BLOCKHASH parent identity mismatch");
  }
  // Allocate and validate the next window before touching execution state.
  // Publish it with height/time only after all block work has completed.
  auto nextHistory = std::make_shared<ExecutionContext::BlockHashHistory>(*blockHashHistory_);
  nextHistory->blocks.emplace_back(block.getNHeight(), block.getHash());
  if (nextHistory->blocks.size() > 257) nextHistory->blocks.erase(nextHistory->blocks.begin());
  nextHistory->validate(block.getNHeight());

  // Deterministic FinalizeBlock/replay preflight: every transaction in the
  // finalized body must pass the same checked gas-domain/intrinsic gate before
  // any contract global, account, event, trace, cache or durable mutation.
  // Running the whole-body preflight up front makes rejection deterministic
  // (a plain exception, never a fatal abort) and guarantees that a poisoned
  // body leaves the state completely unmutated instead of failing midway.
  uint64_t totalBlockGas = 0;
  for (const auto& txPtr : block.getTxs()) {
    if (!TxGas::allowsType2GasLimit(txPtr->getGasLimit(), block.getNHeight())) {
      throw DynamicException("Block transaction exceeds the Osaka transaction gas limit");
    }
    if (!FeeProfile::checkAdmission(*txPtr)) {
      throw DynamicException("Block transaction fails fixed-price fee preflight");
    }
    // Defensive nonce-domain preflight: the canonical account nonce is a uint64_t, so a
    // finalized transaction at (or above) UINT64_MAX can never be executed without
    // wrapping it to zero. Reject the whole body before any mutation or height advance.
    if (txPtr->getNonce() >= uint256_t(std::numeric_limits<uint64_t>::max())) {
      throw DynamicException("Block transaction nonce exceeds the canonical range");
    }
    const TxGas::Admission admission = TxGas::checkAdmission(
      txPtr->getGasLimit(), txPtr->getData(), !txPtr->hasTo(), txPtr->getAccessList(),
      TxGas::rulesetAt(block.getNHeight())
    );
    if (!admission.representable || admission.initcodeTooLarge || !admission.sufficient) {
      throw DynamicException("Block transaction fails gas-domain/intrinsic preflight");
    }
    // Independently recompute the cumulative admitted gas of the decided body against the
    // activation-bound block budget. This covers both FinalizeBlock and replay, and runs before
    // any contract global, account, event, trace, cache or durable mutation (and before the
    // height advance below).
    if (!blockGasWithinBudget(COMETBFT_BLOCK_PARAM_MAX_GAS, totalBlockGas, txPtr->getGasLimit())) {
      throw DynamicException("Block exceeds activation-bound block gas budget");
    }
  }

  const Hash randomHash = block.getRandomness();
  const Hash blockHash = block.getHash();
  const uint64_t blockHeight = block.getNHeight();

  // Update contract globals based on (now) latest block
  const BlockExecutionContext blockContext{blockHeight, block.getTimestamp(), proposerEthAddr, blockHash};
  ContractGlobals::Scope blockScope(proposerEthAddr, blockHash, blockHeight, block.getTimestamp());
  // LOGTRACE("Coinbase set to: " + proposerEthAddr.hex().get() + " (CometBFT Addr: " + block.getProposerAddr().hex().get() + ")");

  // Any escaping exception from here can leave settled transactions or indexes.
  // Keep refusal latched unless this whole mutation/publication phase completes.
  blockApplicationFailed_ = true;
  if (blockHeight == ContractActivation::lastLegacyHeight + 1) {
    // An RPC simulation at the last legacy height can leave ownerless SystemContract block
    // accumulators behind. Clear them once at the canonical block boundary,
    // before any later transaction can snapshot or restore that residue.
    getSystemContractInternal()->prepareAccountingActivationBlock();
  }
  std::optional<EventsDB::BlockWriter> blockEvents;
  const auto indexingMode = blockchain_.storage().getIndexingMode();
  if (indexingMode != IndexingMode::DISABLED) {
    blockEvents.emplace(blockchain_.storage().events(), static_cast<int64_t>(blockHeight));
  }
  auto* eventWriter = blockEvents ? &*blockEvents : nullptr;

  // Stage the outputs so a later transaction or index failure cannot publish
  // a successful prefix of this block through the caller's result vectors.
  std::vector<bool> blockSucceeded;
  std::vector<uint64_t> blockGasUsed;
  std::vector<CometValidatorUpdate> blockValidatorUpdates;
  blockSucceeded.reserve(block.getTxs().size());
  blockGasUsed.reserve(block.getTxs().size());
  uint64_t txIndex = 0;
  for (const auto& tx : block.getTxs()) {
    bool txSucceeded;
    uint64_t txGasUsed;
    processTransaction(*tx, txIndex, blockContext, randomHash, eventWriter, txSucceeded, txGasUsed);
    blockSucceeded.push_back(txSucceeded);
    blockGasUsed.push_back(txGasUsed);
    ++txIndex;
  }

  // Check if SystemContract has validator set updates for this block
  std::vector<std::pair<PubKey, uint64_t>> validatorDeltas;
  SystemContract* systemContractPtr = getSystemContractInternal();
  systemContractPtr->finishBlock(validatorDeltas); // Collect any validator changes accumulated in the singleton system contract...
  if (!validatorDeltas.empty()) {
    // Apply validator set deltas
    Bytes validatorDbLog;
    for (const auto& validatorDelta : validatorDeltas) {
      CometValidatorUpdate validatorUpdate;
      validatorUpdate.publicKey = validatorDelta.first.asBytes();
      validatorUpdate.power = static_cast<int64_t>(validatorDelta.second);
      blockValidatorUpdates.push_back(validatorUpdate);
      Utils::appendBytes(validatorDbLog, validatorUpdate.publicKey);
      Utils::appendBytes(validatorDbLog, IntConv::int64ToBytes(validatorUpdate.power));
    }
    blockchain_.storage().putValidatorUpdates(blockHeight, validatorDbLog); // ...store all validator set changes into the local DB...

    // Update Blockchain's validator set view to match exactly whatever the SystemContract has
    // NOTE: Blockchain::setValidators() gets the given newValidatorSet below, and it understands that it is
    //       receiving that new validator set at the current state_.height_; and it also understands that
    //       the newValidatorSet will only become active in state_.height_ + 2. So it will actually queue this
    //       newValidatorSet for future use.
    //       This contrasts with the SystemContract's tracking of validator sets: it is only concerned about which
    //       validators are currently *elected*, as the SystemContract is a governance mechanism.
    SafeVector<PubKey>& scValidators = systemContractPtr->getValidators();
    SafeVector<uint64_t>& scValidatorVotes = systemContractPtr->getValidatorVotes();
    uint64_t scNumSlots = systemContractPtr->getNumSlots();
    // The validators can vote for more slots than there are candidates. Free slots
    // are normal after the last legacy height, not a reason to refuse the block.
    if (blockHeight > ContractActivation::lastLegacyHeight) {
      scNumSlots = std::min<uint64_t>(scNumSlots, scValidators.size());
    }
    if (scValidators.size() != scValidatorVotes.size() || scValidators.size() < scNumSlots) {
      throw DynamicException("SystemContract has inconsistent validator set data");
    }
    std::vector<CometValidatorUpdate> newValidatorSet;
    for (int i = 0; i < scNumSlots; ++i) {
      newValidatorSet.emplace_back(
        CometValidatorUpdate{
          scValidators[i].asBytes(),
          static_cast<int64_t>(scValidatorVotes[i]) // nobody is getting > 9.2 billion native token votes
        }
      );
    }
    setValidators(newValidatorSet, blockHeight);
  }

  // Since we have advanced the simulation height, we may need to prune validatorSets_
  // Reverse search for the first validator set that is pending, and for each iteration,
  //   add 1 to the count of old validatorSets_ entries to prune.
  // Example: if no pending validator sets exist (all are active), will prune all but the front.
  // Example: [pending pending active active active] should prune the last 2.
  int pruneCount = -1; // Start at -1 so the last active is preserved.
  for (auto it = validatorSets_.rbegin(); it != validatorSets_.rend(); ++it) {
    if (it->getHeight() > blockHeight) {
      break; // found first pending validator set, so stop
    }
    ++pruneCount;
  }
  while (pruneCount > 0) {
    validatorSets_.pop_back();
    --pruneCount;
  }

  // After pruning validatorSets_, the currentValidatorSet_ is simply the last one.
  currentValidatorSet_ = validatorSets_.size() - 1;
  succeeded.reserve(succeeded.size() + blockSucceeded.size());
  gasUsed.reserve(gasUsed.size() + blockGasUsed.size());
  validatorUpdates.reserve(validatorUpdates.size() + blockValidatorUpdates.size());
  if (blockEvents) blockEvents->commit(indexingMode == IndexingMode::RPC_TRACE ? &blockHash : nullptr);
  succeeded.insert(succeeded.end(), blockSucceeded.begin(), blockSucceeded.end());
  gasUsed.insert(gasUsed.end(), blockGasUsed.begin(), blockGasUsed.end());
  validatorUpdates.insert(validatorUpdates.end(),
    std::make_move_iterator(blockValidatorUpdates.begin()),
    std::make_move_iterator(blockValidatorUpdates.end()));

  // A throwing storage update leaves the block unpublished and recovery latched.
  blockHashHistory_ = std::move(nextHistory);
  height_ = blockHeight;
  timeMicros_ = block.getTimestamp();
  executionContext_ = blockContext;
  blockScope.publish();
  blockApplicationFailed_ = false;
}

void State::processTransaction(
  const TxBlock& tx, const uint64_t& txIndex, const BlockExecutionContext& blockContext, const Hash& randomnessHash,
  EventsDB::BlockWriter* blockEvents, bool& succeeded, uint64_t& gasUsed
) {
  const Hash& blockHash = blockContext.blockHash;
  const auto fee = FeeProfile::checkAdmission(tx);
  if (!fee) throw DynamicException("Transaction fails fixed-price fee preflight");
  // Defensive FinalizeBlock/replay preflight: the same checked domain and
  // intrinsic rules must hold for a transaction taken from a finalized body
  // before any nonce, balance, contract, event, cache or durable mutation.
  const TxGas::Admission admission = TxGas::checkAdmission(
    tx.getGasLimit(), tx.getData(), !tx.hasTo(), tx.getAccessList(),
    TxGas::rulesetAt(blockContext.height)
  );
  if (!admission.representable || admission.initcodeTooLarge || !admission.sufficient) {
    throw DynamicException("Transaction fails gas-domain/intrinsic preflight");
  }
  // Defensive execution guard: a direct caller (or a replay fixture that bypassed the
  // processBlock preflight) must never execute a transaction whose nonce would overflow
  // the uint64_t account nonce when incremented below. Throwing here keeps the failure
  // outside the caught execution body, so no nonce, balance, receipt or event mutates.
  if (tx.getNonce() >= uint256_t(std::numeric_limits<uint64_t>::max())) {
    throw DynamicException("Transaction nonce exceeds the canonical range");
  }

  const auto accountIt = this->accounts_.find(tx.getFrom());
  if (accountIt == this->accounts_.end()) {
    throw DynamicException("Transaction sender account not found");
  }
  Account& accountFrom = *accountIt->second;
  auto& fromNonce = accountFrom.nonce;
  auto& fromBalance = accountFrom.balance;
  if (fromBalance < fee->totalCost) {
    LOGERROR("Transaction sender: " + tx.getFrom().hex().get() + " doesn't have balance to send transaction");
    throw DynamicException("Transaction sender doesn't have balance to send transaction");
    return;
  }
  if (fromNonce != tx.getNonce()) {
    LOGERROR("Transaction: " + tx.hash().hex().get() + " nonce mismatch, expected: "
      + std::to_string(fromNonce) + " got: " + tx.getNonce().str()
    );
    throw DynamicException("Transaction nonce mismatch");
    return;
  }

  Gas gas(uint64_t(tx.getGasLimit()));
  // Standard gas after the last legacy height: the full type-2
  // intrinsic (base, calldata, access list, top-level initcode words) is
  // charged exactly once. ContractHost::stage() charges the 21000 base, so only
  // the remainder is taken here. The preflight above guarantees gasLimit covers
  // the whole intrinsic, so this charge cannot run out of gas. Earlier heights
  // keep the historical flat 21000 charge unchanged.
  const bool chargesDeclaredGas =
    blockContext.height > static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
  if (chargesDeclaredGas) {
    gas.use(admission.intrinsicGas - uint256_t(CONTRACT_EXECUTION_COST));
  }
  TxAdditionalData txData{.hash = tx.hash()};
  // The body can spend only the unreserved balance. The reservation lives
  // outside the body's journal, so failure restores body effects but not fees.
  fromBalance -= fee->reservation;

  const Hash randomSeed(UintConv::uint256ToBytes((static_cast<uint256_t>(randomnessHash) + txIndex)));

  ExecutionContext context = ExecutionContext::Builder{}
    .storage(this->vmStorage_)
    .storageOccupancy(this->vmStorageOccupancy_)
    .accounts(this->accounts_)
    .contracts(this->contracts_)
    .evmContracts(this->evmContracts_)
    .blockHash(blockHash)
    .blockHashHistory(blockHashHistory_)
    .txHash(tx.hash())
    .txOrigin(tx.getFrom())
    .blockCoinbase(blockContext.coinbase)
    .txIndex(txIndex)
    .blockNumber(blockContext.height)
    .blockTimestamp(blockContext.timeMicros)
    .blockGasLimit(COMETBFT_BLOCK_PARAM_MAX_GAS)
    .txGasPrice(FeeProfile::price)
    .chainId(blockchain_.opt().getChainID())
    .build();

  // Only the legacy settlement returns part of the reservation to the origin.
  // After activation the reservation is the final fee: nothing comes back, so
  // no credit to the origin may be refused on behalf of such a return.
  if (!chargesDeclaredGas) context.setTxFeeReservation(fee->reservation);
  context.setAccessList(tx.getAccessList());
  ContractHost host(
    this->vm_,
    blockchain_.storage(),
    randomSeed,
    context,
    ContractHost::ExecutionMode::IncludedTransaction,
    &blockApplicationFailed_);

  auto outcome = ContractHost::Outcome::Success;
  try {
    std::visit([&] (auto&& msg) {
      if constexpr (concepts::CreateMessage<decltype(msg)>) {
        txData.contractAddress = host.stage(std::forward<decltype(msg)>(msg));
      } else {
        host.stage(std::forward<decltype(msg)>(msg));
      }
    }, tx.toMessage(gas));
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const std::exception& e) {
    outcome = ContractHost::Outcome::Failure;
    LOGERRORP("Transaction: " + tx.hash().hex().get() + " failed to process, reason: " + e.what());
  }

  host.finalize(outcome, blockEvents);
  txData.succeeded = outcome == ContractHost::Outcome::Success;
  if (!txData.succeeded) txData.contractAddress = Address{};

  ++fromNonce;
  // BDK never refunds gas: refund counters reduce neither the
  // gross gas nor any fee. txData.gasUsed is always the charged gas, and that one
  // quantity feeds metadata/receipts, FinalizeBlock and burned fees on replay.
  const uint64_t grossGasUsed = uint64_t(tx.getGasLimit() - uint256_t(gas));
  if (chargesDeclaredGas) {
    // The sender pays for the whole declared gas limit,
    // successful or not. The reservation taken above is burned as it stands.
    // The really used gas is kept beside it for the receipt, with the EIP-7623
    // floor applied.
    txData.gasUsed = uint64_t(tx.getGasLimit());
    txData.executionGasUsed = std::max(grossGasUsed, uint64_t(admission.floorGas));
  } else {
    txData.gasUsed = grossGasUsed;
    // Return unused gas once; no EVMC refund counter participates. Incoming
    // credits were bounded by ExecutionContext to retain room for this return.
    fromBalance += fee->reservation - uint256_t(grossGasUsed) * FeeProfile::price;
  }

  if (blockchain_.storage().getIndexingMode() != IndexingMode::DISABLED) {
    blockchain_.storage().putTxAdditionalData(txData);
  }

  // Since we processed a transaction (that is in a finalized block, naturally), that means
  // this transaction is now gone from the mempool. Update the mempool model.
  removeTxFromMempoolModel(tx);
  removeUsedNoncesFromMempoolModel(tx.getFrom());
  succeeded = txData.succeeded;
  gasUsed = txData.gasUsed;
}

uint256_t State::getNativeBalance(const Address &addr) const {
  std::shared_lock lock(this->stateMutex_);
  requireHealthyState();
  auto it = this->accounts_.find(addr);
  if (it == this->accounts_.end()) return 0;
  return it->second->balance;
}

uint64_t State::getNativeNonce(const Address& addr) const {
  std::shared_lock lock(this->stateMutex_);
  requireHealthyState();
  auto it = this->accounts_.find(addr);
  if (it == this->accounts_.end()) return 0;
  return it->second->nonce;
}

#if defined(BUILD_TESTS) && defined(BUILD_BENCHMARK_TESTS)
// Adapted from State::processTransaction() as the process is the same
void State::benchCall(const TxBlock& tx) {
  std::unique_lock lock(this->stateMutex_);
  const auto blockContext = requireExecutionContext(std::nullopt);

  ExecutionContext context = ExecutionContext::Builder{}
    .storage(this->vmStorage_)
    .storageOccupancy(this->vmStorageOccupancy_)
    .accounts(this->accounts_)
    .contracts(this->contracts_)
    .evmContracts(this->evmContracts_)
    .blockHash(blockContext.blockHash)
    .blockHashHistory(blockHashHistory_)
    .txHash(tx.hash())
    .txOrigin(tx.getFrom())
    .blockCoinbase(blockContext.coinbase)
    .txIndex(0)
    .blockNumber(blockContext.height)
    .blockTimestamp(blockContext.timeMicros)
    .blockGasLimit(COMETBFT_BLOCK_PARAM_MAX_GAS)
    .txGasPrice(FeeProfile::price)
    .chainId(blockchain_.opt().getChainID())
    .build();

  ContractHost host(this->vm_, blockchain_.storage(), Hash(), context);

  Gas gas(uint64_t(tx.getGasLimit()));

  std::visit([&] (auto&& msg) {
    host.execute(std::forward<decltype(msg)>(msg));
  }, tx.toMessage(gas));
};
#endif

