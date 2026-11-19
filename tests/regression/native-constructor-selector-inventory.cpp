#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "utils/jsonabi.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"
#include <fstream>
#include <iostream>
#include <map>
#include <type_traits>

namespace TNativeInventory {
using Normal = std::tuple<ERC20, ERC20Wrapper, NativeWrapper, SimpleContract, DEXV2Pair,
 DEXV2Factory, DEXV2Router02, ERC721, ThrowTestA, ThrowTestB, ThrowTestC, ERC721Test,
 TestThrowVars, RandomnessTest, SnailTracer, SnailTracerOptimized, Pebble, OrderBook, ERC20Mintable>;
using Testnet = std::tuple<ERC20, NativeWrapper, DEXV2Pair, DEXV2Factory, DEXV2Router02,
 ERC721, ERC721URIStorage, Ownable, Pebble, ERC20Mintable>;
using Release = std::tuple<ERC20, ERC20Wrapper, NativeWrapper, DEXV2Pair, DEXV2Factory,
 DEXV2Router02, ERC721, Pebble, OrderBook, ERC20Mintable>;
#if defined(BDK_NATIVE_RELEASE_V1)
static_assert(std::is_same_v<ContractTypes, Release>);
#elif defined(BUILD_TESTNET)
static_assert(std::is_same_v<ContractTypes, Testnet>);
#else
static_assert(std::is_same_v<ContractTypes, Normal>);
#endif
// The aliases pin source-selected membership independently of the production tuples.
using Callback = CreateContractFuncsType::mapped_type;

template<class T>
void check(const char* name, const char* args, uint32_t golden, const char* profiles,
           CreateContractFuncsType& normal, CreateContractFuncsType& testnet) {
  CAPTURE(name, profiles);
  const std::string actual = Utils::getRealTypeName<T>();
  REQUIRE(actual == name); // loader identity and ABI filename source
  REQUIRE(ContractReflectionInterface::getConstructorArgumentTypesString<T>() == args);
  const std::string literal = "createNew" + std::string(name) + "Contract(" + args + ")";
  REQUIRE(UintConv::bytesToUint32(Utils::sha3(Utils::create_view_span(literal)).view(0,4)) == golden);
  T::registerContract();
  const auto constructor = JsonAbi::getConstructorABI<T>();
  REQUIRE(constructor["name"] == "createNew" + std::string(name) + "Contract");
  REQUIRE(constructor["stateMutability"] == "nonpayable");
  REQUIRE(constructor["type"] == "function");
  JsonAbi::writeContractToJson<T>();
  const std::string filename = "ABI/" + std::string(name) + ".json";
  std::ifstream input(filename);
  REQUIRE(input.good());
  nlohmann::ordered_json written;
  REQUIRE_NOTHROW(input >> written);
  REQUIRE(written.is_array());
  REQUIRE_FALSE(written.empty());
  // Unique callbacks are tested without constructing workload contracts or
  // altering State's registry. Every literal selector must reach its own row.
  unsigned calls = 0;
  Callback callback = [&](const auto&, const auto&, auto&, const auto&, auto*) { ++calls; };
  for (auto* map : {&normal, &testnet}) {
    const bool included = (map == &normal ? std::string(profiles).find('P') : std::string(profiles).find('T')) != std::string::npos;
    if (!included) continue;
    const size_t before = map->size();
    ContractFactory::addContractFuncs<T>(callback, *map);
    REQUIRE(map->size() == before + 1);
    REQUIRE(map->contains(Functor(golden)));
    ExecutionContext::Contracts dummy;
    map->at(Functor(golden))(evmc_message{}, Address{}, dummy, 1, nullptr);
    REQUIRE(calls > 0);
    // Captures are used synchronously; leave no dangling test closure behind.
    map->at(Functor(golden)) = [](const auto&, const auto&, auto&, const auto&, auto*) {};
  }
  std::cout << "NATIVE_IDENTITY " << nlohmann::ordered_json{
    {"type",actual},{"signature",literal},{"selector",Functor(golden).hex().get()},
    {"profiles",profiles},{"snapshot_type",actual},{"abi_artifact",filename}}.dump() << '\n';
}

class FunctionReplacement final : public DynamicContract {
public:
  FunctionReplacement() : DynamicContract("FunctionReplacementCase", Address{}, Address{}, 1) {}
  uint256_t read() const { return 11; }
  uint256_t pay() { return 22; }
  void view() { registerMemberFunctions(std::make_tuple("overlap", &FunctionReplacement::read, FunctionTypes::View, this)); }
  void payable() { registerMemberFunctions(std::make_tuple("overlap", &FunctionReplacement::pay, FunctionTypes::Payable, this)); }
};
}

TEST_CASE("Literal native constructor inventory matches factory reflection and ABI artifacts",
          "[regression][native-selector-inventory]") {
  using namespace TNativeInventory;
  CreateContractFuncsType normal, testnet;
  check<ERC20>("ERC20", "string,string,uint8,uint256", 0xb74e5ed5U, "PT", normal, testnet);
  check<ERC20Wrapper>("ERC20Wrapper", "", 0x97aa51a3U, "P", normal, testnet);
  check<NativeWrapper>("NativeWrapper", "string,string,uint8", 0xb296fad4U, "PT", normal, testnet);
  check<SimpleContract>("SimpleContract", "string,uint256,(string,uint256)", 0x90f6732bU, "P", normal, testnet);
  check<DEXV2Pair>("DEXV2Pair", "", 0x7209b759U, "PT", normal, testnet);
  check<DEXV2Factory>("DEXV2Factory", "address", 0xf02da5d2U, "PT", normal, testnet);
  check<DEXV2Router02>("DEXV2Router02", "address,address", 0x5d0ba0d6U, "PT", normal, testnet);
  check<ERC721>("ERC721", "string,string", 0x8447dceaU, "PT", normal, testnet);
  check<ThrowTestA>("ThrowTestA", "", 0x6a025712U, "P", normal, testnet);
  check<ThrowTestB>("ThrowTestB", "", 0xd0f59623U, "P", normal, testnet);
  check<ThrowTestC>("ThrowTestC", "", 0x022367afU, "P", normal, testnet);
  check<ERC721Test>("ERC721Test", "string,string,uint64", 0x66ea4aa7U, "P", normal, testnet);
  check<TestThrowVars>("TestThrowVars", "string,string,string", 0x6d805898U, "P", normal, testnet);
  check<RandomnessTest>("RandomnessTest", "", 0x7376a749U, "P", normal, testnet);
  check<SnailTracer>("SnailTracer", "int256,int256", 0x83f9f76fU, "P", normal, testnet);
  check<SnailTracerOptimized>("SnailTracerOptimized", "int136,int136", 0xe18ad754U, "P", normal, testnet);
  check<OrderBook>("OrderBook", "address,string,uint8,address,string,uint8", 0x6c7ce254U, "P", normal, testnet);
  check<ERC20Mintable>("ERC20Mintable", "string,string,uint8", 0x4f861ed5U, "PT", normal, testnet);
  check<Ownable>("Ownable", "address", 0x89a3e487U, "T", normal, testnet);
  check<ERC721URIStorage>("ERC721URIStorage", "string,string", 0x49af68d2U, "T", normal, testnet);
  CHECK(normal.size() == 18);
  CHECK(testnet.size() == 9);
}

TEST_CASE("Controlled constructor registration distinguishes replacement from rejection",
          "[regression][native-selector-inventory][native-selector-current-replacement]") {
  using namespace TNativeInventory;
  CreateContractFuncsType map;
  int selected = 0;
  const Callback first = [&](const auto&, const auto&, auto&, const auto&, auto*) { selected = 1; };
  const Callback second = [&](const auto&, const auto&, auto&, const auto&, auto*) { selected = 2; };
  ContractFactory::addContractFuncs<ERC20>(first, map);
  ContractFactory::addContractFuncs<ERC20Wrapper>(first, map); // distinct control
  REQUIRE(map.size() == 2);
  bool rejected = false;
  try { ContractFactory::addContractFuncs<ERC20>(second, map); }
  catch (const DynamicException&) { rejected = true; }
  ExecutionContext::Contracts dummy;
  map.at(Functor(0xb74e5ed5U))(evmc_message{}, Address{}, dummy, 1, nullptr);
  CHECK(map.size() == 2);
  // The original callback stays selected and a replacement is rejected.
  CHECK(rejected);
  CHECK(selected == 1);
  selected = 0;
  map.at(Functor(0x97aa51a3U))(evmc_message{}, Address{}, dummy, 1, nullptr);
  CHECK(selected == 1);
}

TEST_CASE("Same-instance function replacement removes stale mutability membership",
          "[regression][native-selector-inventory]") {
  using namespace TNativeInventory;
  const auto root = SDKTestSuite::createTestDumpPath("functionRegistry");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto context = ExecutionContext::Builder()
    .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
    .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  ContractHost host(vm.get(), chain.storage(), Hash{}, context);
  FunctionReplacement probe;
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>("overlap").value);
  evmc_message message{};
  message.input_data = selector.data(); message.input_size = selector.size(); message.gas = 1'000'000;
  probe.view(); probe.payable();
  message.flags = EVMC_STATIC;
  CHECK_THROWS(probe.evmEthCall(message, &host));
  message.flags = 0; message.value.bytes[31] = 1;
  CHECK(probe.evmEthCall(message, &host) == ABI::Encoder::encodeData(uint256_t(22)));
  probe.view();
  CHECK_THROWS(probe.evmEthCall(message, &host)); // stale Payable membership cleared
  message.value = {}; message.flags = EVMC_STATIC;
  CHECK(probe.evmEthCall(message, &host) == ABI::Encoder::encodeData(uint256_t(11)));
}
