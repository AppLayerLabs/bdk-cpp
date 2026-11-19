#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "contract/contractfactory.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/jsonabi.h"
#include "utils/tx.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace NativeRegistry {
struct ReleaseV1;
struct TestnetV1;
struct WorkloadV1;
}

namespace {

// The pre-profile tree has a single creation inventory for the given build.
template<class Profile, class = void>
struct Inventory {
  using Creation = ContractTypes;
  using Historical = ContractTypes;
};

template<class Profile>
struct Inventory<Profile, std::void_t<typename Profile::Creation>> {
  using Creation = typename Profile::Creation;
  using Historical = typename Profile::Historical;
};

struct HistoricalLoader {
  using Member = bool (ContractManager::*)(const DBEntry&, const Address&, const DB&);
  friend Member getLoader(HistoricalLoader);
};

template<HistoricalLoader::Member Load>
struct TestLoaderAccess {
  friend HistoricalLoader::Member getLoader(HistoricalLoader) { return Load; }
};

using ReleaseHistory = Inventory<NativeRegistry::ReleaseV1>::Historical;
template struct TestLoaderAccess<&ContractManager::loadFromDB<ReleaseHistory, DBEntry>>;

const std::set<std::string> releaseNames{
  "createNewERC20Contract", "createNewERC20WrapperContract", "createNewNativeWrapperContract",
  "createNewDEXV2PairContract", "createNewDEXV2FactoryContract", "createNewDEXV2Router02Contract",
  "createNewERC721Contract", "createNewOrderBookContract", "createNewERC20MintableContract",
  "createNewPebbleContract"
};

const std::set<std::string> workloadNames{
  "createNewERC20Contract", "createNewERC20WrapperContract", "createNewNativeWrapperContract",
  "createNewDEXV2PairContract", "createNewDEXV2FactoryContract", "createNewDEXV2Router02Contract",
  "createNewERC721Contract", "createNewOrderBookContract", "createNewERC20MintableContract",
  "createNewSimpleContractContract", "createNewThrowTestAContract", "createNewThrowTestBContract",
  "createNewThrowTestCContract", "createNewERC721TestContract", "createNewTestThrowVarsContract",
  "createNewRandomnessTestContract", "createNewSnailTracerContract", "createNewSnailTracerOptimizedContract",
  "createNewPebbleContract"
};

const std::set<std::string> testnetNames{
  "createNewERC20Contract", "createNewNativeWrapperContract", "createNewDEXV2PairContract",
  "createNewDEXV2FactoryContract", "createNewDEXV2Router02Contract", "createNewERC721Contract",
  "createNewERC721URIStorageContract", "createNewOwnableContract", "createNewERC20MintableContract",
  "createNewPebbleContract"
};

template<class Tuple>
void checkInventory(const std::set<std::string>& expected) {
  ContractFactory::registerContracts<Tuple>();
  CreateContractFuncsType callbacks;
  ContractFactory::addAllContractFuncs<Tuple>(callbacks);
  json constructors = json::array();
  JsonAbi::getConstructorsABI<Tuple, 0>(constructors);

  std::set<std::string> abiNames;
  for (const auto& entry : constructors) {
    const auto name = entry.at("name").template get<std::string>();
    CHECK(abiNames.insert(name).second);
  }
  CHECK(abiNames == expected);

  std::set<std::string> factoryNames;
  for (const auto& [selector, callback] : callbacks) {
    const auto* registered = callback.template target<ContractFactory::RegisteredCreationCallback>();
    REQUIRE(registered != nullptr);
    const auto name = registered->signature.substr(0, registered->signature.find('('));
    CAPTURE(registered->signature);
    const auto hash = Utils::sha3(StrConv::stringToBytes(registered->signature));
    const auto selectorBytes = View<Bytes>(hash.data(), 4);
    CHECK(selector == Functor(UintConv::bytesToUint32(selectorBytes)));
    CHECK(factoryNames.insert(name).second);
  }
  CHECK(factoryNames == expected);
}

class OfflineChain final : public Blockchain {
public:
  using Blockchain::Blockchain;
  Storage& testStorage() { return storage_; }
};

Bytes input(const std::string& signature, const Bytes& arguments) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes result(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(result, arguments);
  return result;
}

} // namespace

TEST_CASE("Native creation factories and generated ABI use the named registry inventory",
          "[regression][production-native-registry]") {
  SECTION("release") {
    checkInventory<Inventory<NativeRegistry::ReleaseV1>::Creation>(releaseNames);
  }
  SECTION("workload") {
    checkInventory<Inventory<NativeRegistry::WorkloadV1>::Creation>(workloadNames);
  }
  SECTION("testnet") {
    checkInventory<Inventory<NativeRegistry::TestnetV1>::Creation>(testnetNames);
  }
  SECTION("the active build uses its selected registry") {
#if defined(BDK_NATIVE_RELEASE_V1)
    checkInventory<ContractTypes>(releaseNames);
#elif defined(BUILD_TESTNET)
    checkInventory<ContractTypes>(testnetNames);
#else
    checkInventory<ContractTypes>(workloadNames);
#endif
  }
}

TEST_CASE("The release registry rejects demo creation while admitting a normal native token",
          "[regression][production-native-registry]") {
  using Release = Inventory<NativeRegistry::ReleaseV1>::Creation;
  const auto path = SDKTestSuite::createTestDumpPath("nativeReleaseRegistry");
  const auto options = SDKTestSuite::getOptionsForTest(path);
  OfflineChain chain(options, path);
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address sender(Hex::toBytes("0x000000000000000000000000000000000000a901"));
  const auto& manager = ProtocolContractAddresses.at("ContractManager");
  const auto destination = generateContractAddress(uint64_t(0), sender);
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType callbacks;
  ContractFactory::registerContracts<Release>();
  ContractFactory::addAllContractFuncs<Release>(callbacks);
  auto context = ExecutionContext::Builder().storage(slots).accounts(accounts)
    .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
    .blockNumber(1).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
    .txOrigin(sender).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(options.getChainID()))
    .txGasPrice(uint256_t(2'500'000'000)).build();
  context.createAccount(sender).setBalance(1);
  context.addContract(manager, std::make_unique<ContractManager>(contracts, callbacks, options));
  context.commit();
  const auto execute = [&](const Bytes& data) {
    ContractHost host(vm.get(), chain.testStorage(), Hash{}, context);
    Gas gas(200'000);
    return host.execute(EncodedCallMessage(sender, manager, gas, uint256_t(0), data));
  };

  const auto demo = input("createNewSimpleContractContract(string,uint256,(string,uint256))",
    ABI::Encoder::encodeData(std::string("Demo"), uint256_t(3), std::make_tuple(std::string("Item"), uint256_t(4))));
  CHECK_THROWS_WITH(execute(demo), Catch::Matchers::ContainsSubstring("Invalid function call"));
  REQUIRE_FALSE(contracts.contains(destination));

  const auto token = input("createNewERC20Contract(string,string,uint8,uint256)",
    ABI::Encoder::encodeData(std::string("Test token"), std::string("TST"), uint8_t(18), uint256_t(12)));
  REQUIRE_NOTHROW(execute(token));
  REQUIRE(contracts.contains(destination));
  const auto* created = dynamic_cast<const ERC20*>(contracts.at(destination).get());
  REQUIRE(created != nullptr);
  CHECK(created->name() == "Test token");
  CHECK(created->balanceOf(sender) == 12);
}

TEST_CASE("The release history factory restores a legacy demo contract",
          "[regression][production-native-registry]") {
  const Address creator(Hex::toBytes("0x000000000000000000000000000000000000a901"));
  const Address address(Hex::toBytes("0x000000000000000000000000000000000000a902"));
  const auto state = std::make_tuple(std::string("historical"), uint256_t(9));
  const auto path = SDKTestSuite::createTestDumpPath("nativeReleaseHistory");
  const auto options = SDKTestSuite::getOptionsForTest(path);
  const SimpleContract original("Demo", uint256_t(17), state, address, creator, options.getChainID());
  DB db(path + "/fixture");
  db.putBatch(original.dump());

  ExecutionContext::Contracts contracts;
  CreateContractFuncsType callbacks;
  ContractManager manager(contracts, callbacks, options);
  const DBEntry entry(address.asBytes(), StrConv::stringToBytes("SimpleContract"));
  REQUIRE((manager.*getLoader(HistoricalLoader{}))(entry, address, db));
  REQUIRE(contracts.contains(address));
  const auto* restored = dynamic_cast<const SimpleContract*>(contracts.at(address).get());
  REQUIRE(restored != nullptr);
  CHECK(restored->getContractCreator() == creator);
  CHECK(restored->getName() == "Demo");
  CHECK(restored->getNumber() == 17);
  CHECK(restored->getTuple() == state);
}

#if defined(BUILD_TESTNET)
TEST_CASE("Testnet ERC20 retains its ABI and legacy snapshot format",
          "[erc20-aux-snapshot-roundtrip]") {
  json abi = json::array();
  JsonAbi::registerContractAndGetData<ERC20>(abi);
  std::set<std::string> functions;
  for (const auto& entry : abi) {
    if (entry.at("type") == "function") functions.insert(entry.at("name").get<std::string>());
  }
  CHECK(functions.contains("balanceOf"));
  CHECK(functions.contains("transfer"));
  CHECK_FALSE(functions.contains("generate"));
  CHECK_FALSE(functions.contains("addall"));

  const Address creator(Hex::toBytes("0x000000000000000000000000000000000000a901"));
  const Address address(Hex::toBytes("0x000000000000000000000000000000000000a902"));
  const ERC20 original("Testnet token", "TST", 18, uint256_t(12), address, creator, 8080);
  DB db(SDKTestSuite::createTestDumpPath("testnetERC20Snapshot") + "/snapshot");
  REQUIRE(db.putBatch(original.dump()));
  CHECK(db.getBatch(original.getNewPrefix("erc20_aux_")).empty());
  const ERC20 restored(address, db);
  CHECK(restored.name() == "Testnet token");
  CHECK(restored.balanceOf(creator) == 12);
}
#endif

#if defined(BDK_NATIVE_RELEASE_V1)
namespace {

const json releaseGenesis{{"bdk_native_registry", "release-v1"}};
const PrivKey activationKey(Hex::toBytes(
  "0000000000000000000000000000000000000000000000000000000000000004"));
const Address activationSigner = Secp256k1::toAddress(Secp256k1::toUPub(activationKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hex::toBytes(
  "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
const Address proposer(Comet::getCometAddressFromPubKey(validator));
const uint256_t startingBalance("1000000000000000000000");

Options genesisOptions(const std::string& root, bool fromGenesis) {
  const json overrides = fromGenesis
    ? json{{"genesis.json", {{"app_state", releaseGenesis}}}}
    : json{};
  return SDKTestSuite::getOptionsForTest(root, false, "", 26656, 26657, 0, 1,
    {}, 0, 1000, "1s", "0s", 8545, {}, "", "", overrides);
}

Bytes genesisBytes() {
  const auto encoded = releaseGenesis.dump();
  return Bytes(encoded.begin(), encoded.end());
}

const std::vector<Bytes> historicalCreationCalls{
  input("createNewSimpleContractContract(string,uint256,(string,uint256))",
        ABI::Encoder::encodeData(std::string("Legacy"), uint256_t(3),
                                 std::make_tuple(std::string("Item"), uint256_t(4)))),
  input("createNewThrowTestAContract()", {}),
  input("createNewThrowTestBContract()", {}),
  input("createNewThrowTestCContract()", {}),
  input("createNewERC721TestContract(string,string,uint64)",
        ABI::Encoder::encodeData(std::string("Legacy NFT"), std::string("NFT"), uint64_t(7))),
  input("createNewTestThrowVarsContract(string,string,string)",
        ABI::Encoder::encodeData(std::string("a"), std::string("b"), std::string("c"))),
  input("createNewRandomnessTestContract()", {}),
  input("createNewSnailTracerContract(int256,int256)", ABI::Encoder::encodeData(int256_t(2), int256_t(2))),
  input("createNewSnailTracerOptimizedContract(int136,int136)", ABI::Encoder::encodeData(int136_t(2), int136_t(2))),
};

const Bytes createToken = input("createNewERC20Contract(string,string,uint8,uint256)",
  ABI::Encoder::encodeData(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t(12)));

void initializeRegistryChain(Blockchain& chain, const Options& options, uint64_t firstHeight,
                             const Bytes& appState) {
  Bytes appHash;
  chain.initChain(1'700'000'000, std::to_string(options.getChainID()),
    appState, firstHeight, {{validator, 10}}, appHash);
  chain.state().setBalance(activationSigner, startingBalance);
}

FinalizedBlock creationBlock(const Options& options, uint64_t height, uint64_t nonce,
                             const std::vector<Bytes>& calls) {
  const auto& managerAddress = ProtocolContractAddresses.at("ContractManager");
  std::vector<std::shared_ptr<TxBlock>> txs;
  for (const auto& data : calls) {
    const TxBlock signedTx(managerAddress, activationSigner, data, options.getChainID(),
                           nonce++, uint256_t(0), uint256_t(0), uint256_t(2'500'000'000),
                           1'000'000, activationKey, {});
    txs.push_back(std::make_shared<TxBlock>(signedTx.rlpSerialize(), options.getChainID()));
  }
  return FinalizedBlock(Address(proposer), Hash{}, Hash{}, 1'700'000'000'000'000ULL + height, height,
                       std::move(txs), Hash(uint256_t(height)), Hash{});
}

std::vector<bool> applyCreations(Blockchain& chain, const FinalizedBlock& block) {
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  std::vector<CometValidatorUpdate> updates;
  chain.state().processBlock(block, succeeded, gas, updates);
  REQUIRE(gas.size() == block.getTxs().size());
  return succeeded;
}

} // namespace

TEST_CASE("A release binary replays workload creation at height 10 and switches at height 11",
          "[native-registry-activation]") {
  const auto root = SDKTestSuite::createTestDumpPath("nativeRegistryActivation");
  const auto options = genesisOptions(root, false);
  Blockchain live(options, "native-registry-activation");
  initializeRegistryChain(live, options, 10, {});
  const auto prior = root + "/prior";
  live.state().saveSnapshot(prior);

  const auto historical = creationBlock(options, 10, 0, historicalCreationCalls);
  const std::vector<bool> historicalStatuses{
    true, true, true, true, true, false, true, true, true
  }; // TestThrowVars throws from its own constructor.
  REQUIRE(applyCreations(live, historical) == historicalStatuses);
  const auto heightTen = root + "/height-10";
  live.state().saveSnapshot(heightTen);

  auto activatedCalls = historicalCreationCalls;
  activatedCalls.push_back(createToken);
  const auto activated = creationBlock(options, 11, historicalCreationCalls.size(), activatedCalls);
  std::vector<bool> activatedStatuses(activatedCalls.size(), false);
  activatedStatuses.back() = true;
  REQUIRE(applyCreations(live, activated) == activatedStatuses);

  const auto restoreRoot = SDKTestSuite::createTestDumpPath("nativeRegistryRestore");
  const auto restoreOptions = genesisOptions(restoreRoot, false);
  Blockchain restored(restoreOptions, "native-registry-restore");
  restored.state().loadSnapshot(heightTen, false);
  REQUIRE(applyCreations(restored, activated) == activatedStatuses);

  const auto replayRoot = SDKTestSuite::createTestDumpPath("nativeRegistryReplay");
  const auto replayOptions = genesisOptions(replayRoot, false);
  Blockchain replay(replayOptions, "native-registry-replay");
  replay.state().loadSnapshot(prior, false);
  REQUIRE(applyCreations(replay, historical) == historicalStatuses);
  REQUIRE(applyCreations(replay, activated) == activatedStatuses);

  const auto demo = generateContractAddress(uint64_t(0), activationSigner);
  const auto query = input("getName()", {});
  const auto finalImage = root + "/height-11";
  live.state().saveSnapshot(finalImage);
  const auto expectedRows = DB(finalImage).getBatch(Bytes{});
  for (auto* chain : {&live, &restored, &replay}) {
    Gas gas(1'000'000);
    EncodedStaticCallMessage call(activationSigner, demo, gas, query);
    CHECK(chain->state().ethCall(call) == ABI::Encoder::encodeData(std::string("Legacy")));
    const auto image = chain->opt().getRootPath() + "/current";
    chain->state().saveSnapshot(image);
    const auto actualRows = DB(image).getBatch(Bytes{});
    CHECK(std::equal(expectedRows.begin(), expectedRows.end(), actualRows.begin(), actualRows.end(),
      [](const auto& a, const auto& b) { return a.key == b.key && a.value == b.value; }));
  }
}

TEST_CASE("A new release genesis applies release-v1 before height 11",
          "[native-registry-activation]") {
  const auto root = SDKTestSuite::createTestDumpPath("nativeRegistryNewGenesis");
  const auto options = genesisOptions(root, true);
  Blockchain chain(options, "native-registry-genesis");
  SECTION("configured genesis agrees with InitChain") {
    initializeRegistryChain(chain, options, 1, genesisBytes());
    const auto block = creationBlock(options, 1, 0, {historicalCreationCalls.front(), createToken});
    const std::vector<bool> expected{false, true};
    CHECK(applyCreations(chain, block) == expected);
  }
  SECTION("configured genesis cannot override InitChain") {
    CHECK_THROWS(initializeRegistryChain(chain, options, 1, {}));
  }
}

TEST_CASE("Pebble construction aligns its native base subobjects",
          "[native-registry-history]") {
  const auto pebble = std::make_unique<Pebble>(
    uint256_t(100), Address{}, activationSigner, uint64_t(8080));
  const auto checkAlignment = []<typename Base>(const Base& base) {
    const auto address = reinterpret_cast<std::uintptr_t>(std::addressof(base));
    CHECK(address % alignof(Base) == 0);
  };
  checkAlignment(static_cast<const ERC721URIStorage&>(*pebble));
  checkAlignment(static_cast<const ERC721&>(*pebble));
  checkAlignment(static_cast<const Ownable&>(*pebble));
  checkAlignment(static_cast<const DynamicContract&>(*pebble));
}

TEST_CASE("A release binary restores every deployable workload-v1 native type",
          "[native-registry-history]") {
  const auto root = SDKTestSuite::createTestDumpPath("nativeRegistryHistory");
  const auto options = genesisOptions(root, false);
  Blockchain historical(options, "native-registry-history");
  initializeRegistryChain(historical, options, 10, {});

  const auto token = generateContractAddress(historicalCreationCalls.size(), activationSigner);
  const auto wrapper = generateContractAddress(historicalCreationCalls.size() + 2, activationSigner);
  const auto factory = generateContractAddress(historicalCreationCalls.size() + 4, activationSigner);
  std::vector<Bytes> calls = historicalCreationCalls;
  const std::vector<Bytes> productionCalls{
    createToken,
    input("createNewERC20WrapperContract()", {}),
    input("createNewNativeWrapperContract(string,string,uint8)",
      ABI::Encoder::encodeData(std::string("Wrapped native"), std::string("WN"), uint8_t(18))),
    input("createNewDEXV2PairContract()", {}),
    input("createNewDEXV2FactoryContract(address)", ABI::Encoder::encodeData(activationSigner)),
    input("createNewDEXV2Router02Contract(address,address)", ABI::Encoder::encodeData(factory, wrapper)),
    input("createNewERC721Contract(string,string)",
      ABI::Encoder::encodeData(std::string("Collectible"), std::string("COL"))),
    input("createNewPebbleContract(uint256)", ABI::Encoder::encodeData(uint256_t(100))),
    input("createNewOrderBookContract(address,string,uint8,address,string,uint8)",
      ABI::Encoder::encodeData(token, std::string("TKN"), uint8_t(18),
                               wrapper, std::string("WN"), uint8_t(18))),
    input("createNewERC20MintableContract(string,string,uint8)",
      ABI::Encoder::encodeData(std::string("Mintable"), std::string("MNT"), uint8_t(18)))
  };
  calls.insert(calls.end(), productionCalls.begin(), productionCalls.end());
  const auto statuses = applyCreations(historical, creationBlock(options, 10, 0, calls));
  std::vector<bool> expectedStatuses(calls.size(), true);
  expectedStatuses[5] = false; // TestThrowVars has always thrown during creation.
  REQUIRE(statuses == expectedStatuses);

  std::set<std::string> actualNames;
  for (const auto& [name, address] : historical.state().getCppContracts()) {
    (void)address;
    if (name != "ContractManager" && name != "SystemContract")
      CHECK(actualNames.insert("createNew" + name + "Contract").second);
  }
  auto expectedNames = workloadNames;
  expectedNames.erase("createNewTestThrowVarsContract");
  CHECK(actualNames == expectedNames);

  const auto image = root + "/height-10";
  historical.state().saveSnapshot(image);
  const auto restoreRoot = SDKTestSuite::createTestDumpPath("nativeRegistryHistoryRestore");
  Blockchain restored(genesisOptions(restoreRoot, false), "native-registry-history-restore");
  REQUIRE_NOTHROW(restored.state().loadSnapshot(image, false));
  CHECK(restored.state().getCppContracts() == historical.state().getCppContracts());

  const auto restoredImage = restoreRoot + "/height-10";
  restored.state().saveSnapshot(restoredImage);
  const auto expectedRows = DB(image).getBatch(Bytes{});
  const auto actualRows = DB(restoredImage).getBatch(Bytes{});
  CHECK(std::equal(expectedRows.begin(), expectedRows.end(), actualRows.begin(), actualRows.end(),
    [](const auto& a, const auto& b) { return a.key == b.key && a.value == b.value; }));
}

TEST_CASE("A release recovery snapshot binds the genesis native registry",
          "[native-registry-restart]") {
  const bool fromGenesis = GENERATE(false, true);
  CAPTURE(fromGenesis);
  const auto root = SDKTestSuite::createTestDumpPath("nativeRegistryRestart");
  const auto options = genesisOptions(root, fromGenesis);
  Blockchain live(options, "native-registry-live");
  initializeRegistryChain(live, options, 1, fromGenesis ? genesisBytes() : Bytes{});
  REQUIRE(applyCreations(live, creationBlock(options, 1, 0, {createToken})) == std::vector<bool>{true});
  const auto image = root + "/height-1";
  live.state().saveSnapshot(image);

  const auto changedRoot = SDKTestSuite::createTestDumpPath("nativeRegistryChanged");
  Blockchain changed(genesisOptions(changedRoot, !fromGenesis), "native-registry-changed");
  CHECK_THROWS_WITH(changed.state().loadSnapshot(image, false),
    Catch::Matchers::ContainsSubstring("native registry"));
  CHECK(changed.state().getHeight() == 0);

  const auto sameRoot = SDKTestSuite::createTestDumpPath("nativeRegistrySame");
  const auto sameOptions = genesisOptions(sameRoot, fromGenesis);
  Blockchain same(sameOptions, "native-registry-same");
  REQUIRE_NOTHROW(same.state().loadSnapshot(image, false));
  CHECK(same.state().getHeight() == 1);
  CHECK(applyCreations(same, creationBlock(sameOptions, 2, 1, {historicalCreationCalls.front()}))
    == std::vector<bool>{!fromGenesis});
}
#endif
