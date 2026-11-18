#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "contract/contractfactory.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/jsonabi.h"

#include "../sdktestsuite.hpp"

#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>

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
  "createNewERC721Contract", "createNewOrderBookContract", "createNewERC20MintableContract"
};

const std::set<std::string> workloadNames{
  "createNewERC20Contract", "createNewERC20WrapperContract", "createNewNativeWrapperContract",
  "createNewDEXV2PairContract", "createNewDEXV2FactoryContract", "createNewDEXV2Router02Contract",
  "createNewERC721Contract", "createNewOrderBookContract", "createNewERC20MintableContract",
  "createNewSimpleContractContract", "createNewThrowTestAContract", "createNewThrowTestBContract",
  "createNewThrowTestCContract", "createNewERC721TestContract", "createNewTestThrowVarsContract",
  "createNewRandomnessTestContract", "createNewSnailTracerContract", "createNewSnailTracerOptimizedContract"
};

const std::set<std::string> testnetNames{
  "createNewERC20Contract", "createNewNativeWrapperContract", "createNewDEXV2PairContract",
  "createNewDEXV2FactoryContract", "createNewDEXV2Router02Contract", "createNewERC721Contract",
  "createNewERC721URIStorageContract", "createNewOwnableContract", "createNewERC20MintableContract"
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
    if (name == "createNewPebbleContract") continue;
    CHECK(abiNames.insert(name).second);
  }
  CHECK(abiNames == expected);

  std::set<std::string> factoryNames;
  for (const auto& [selector, callback] : callbacks) {
    const auto* registered = callback.template target<ContractFactory::RegisteredCreationCallback>();
    REQUIRE(registered != nullptr);
    const auto name = registered->signature.substr(0, registered->signature.find('('));
    if (name == "createNewPebbleContract") continue;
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
