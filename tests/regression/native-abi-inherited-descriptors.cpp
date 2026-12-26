#include "libs/catch2/catch_amalgamated.hpp"
#include "utils/jsonabi.h"
#include "utils/db.h"
#include "bytes/hex.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"
#include <map>
#include <memory>
#include <type_traits>

namespace TInheritedABI {
using Manifest = std::map<std::string, std::string>;
std::string type(const json& entry) {
  const auto name = entry.at("type").get<std::string>();
  if (!name.starts_with("tuple")) return name;
  std::string result = "(";
  for (const auto& component : entry.at("components")) {
    if (result != "(") result += ",";
    result += type(component);
  }
  return result + ")" + name.substr(5);
}
std::string types(const json& entries) {
  std::string result;
  for (const auto& entry : entries) {
    if (!result.empty()) result += ",";
    result += type(entry);
  }
  return result;
}
template<typename Contract> Manifest manifest() {
  json entries = json::array();
  JsonAbi::registerContractAndGetData<Contract>(entries);
  Manifest result;
  for (const auto& entry : entries) {
    const bool event = entry.at("type") == "event";
    const std::string signature = entry.at("name").get<std::string>() + "(" + types(entry.at("inputs")) + ")";
    std::string schema;
    if (event) {
      for (const auto& input : entry.at("inputs")) schema += input.at("indexed").get<bool>() ? "1" : "0";
      schema += entry.at("anonymous").get<bool>() ? "@anonymous" : "@named";
    } else schema = types(entry.at("outputs")) + "@" + entry.at("stateMutability").get<std::string>();
    CAPTURE(signature, schema);
    CHECK(result.emplace((event ? "E:" : "F:") + signature, schema).second);
  }
  return result;
}
Manifest erc20() {
  Manifest result{
    {"F:supportsInterface(bytes4)", "bool@view"}, {"F:name()", "string@view"},
    {"F:symbol()", "string@view"}, {"F:decimals()", "uint8@view"},
    {"F:totalSupply()", "uint256@view"}, {"F:balanceOf(address)", "uint256@view"},
    {"F:transfer(address,uint256)", "bool@nonpayable"}, {"F:approve(address,uint256)", "bool@nonpayable"},
    {"F:allowance(address,address)", "uint256@view"}, {"F:transferFrom(address,address,uint256)", "bool@nonpayable"},
    {"E:Transfer(address,address,uint256)", "110@named"}, {"E:Approval(address,address,uint256)", "110@named"}};
#ifndef BUILD_TESTNET
  result.emplace("F:generate(address[])", "@nonpayable"); result.emplace("F:addall()", "@nonpayable");
#endif
  return result;
}
Manifest erc721() {
  return {{"F:supportsInterface(bytes4)", "bool@view"}, {"F:name()", "string@view"},
    {"F:symbol()", "string@view"}, {"F:balanceOf(address)", "uint256@view"},
    {"F:ownerOf(uint256)", "address@view"}, {"F:tokenURI(uint256)", "string@view"},
    {"F:approve(address,uint256)", "@nonpayable"}, {"F:getApproved(uint256)", "address@view"},
    {"F:setApprovalForAll(address,bool)", "@nonpayable"}, {"F:isApprovedForAll(address,address)", "bool@view"},
    {"F:transferFrom(address,address,uint256)", "@nonpayable"},
    {"F:safeTransferFrom(address,address,uint256)", "@nonpayable"},
    {"F:safeTransferFrom(address,address,uint256,bytes)", "@nonpayable"},
    {"E:Transfer(address,address,uint256)", "111@named"}, {"E:Approval(address,address,uint256)", "111@named"},
    {"E:ApprovalForAll(address,address,bool)", "110@named"}};
}
template<typename Contract, typename CheckRuntime>
void persisted(std::unique_ptr<Contract> contract, const Manifest& expected, CheckRuntime check) {
  CAPTURE(Utils::getRealTypeName<Contract>());
  CHECK(manifest<Contract>() == expected);
  check(*contract);
  const auto path = Utils::getTestDumpPath() + "/inheritedABI/" + Utils::getRealTypeName<Contract>();
  std::filesystem::remove_all(path);
  {
    DB db(path);
    const auto address = contract->getContractAddress();
    const auto originalDump = contract->dump();
    REQUIRE(db.putBatch(originalDump));
    contract.reset();
    Contract loaded(address, db);
    check(loaded);
    CHECK(manifest<Contract>() == expected);
    const auto after = loaded.dump();
    REQUIRE(after.getPuts().size() == originalDump.getPuts().size());
    for (size_t i = 0; i < after.getPuts().size(); ++i) {
      CHECK(after.getPuts()[i].key == originalDump.getPuts()[i].key);
      CHECK(after.getPuts()[i].value == originalDump.getPuts()[i].value);
    }
  }
  std::filesystem::remove_all(path);
}
Address address(uint8_t value) { Bytes bytes(20, 0); bytes.back() = value; return Address(bytes); }
struct Unregistered {
  uint256_t change(const uint256_t& value) { return value; }
  uint256_t read(const uint256_t& value) const { return value + 1; }
};
struct Base {
  void overloaded(const uint256_t&) {}
  void overloaded(const Address&) {}
  void changed(const EventParam<Address, true>&) {}
  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<Base>({},
      std::make_tuple("overloaded", static_cast<void(Base::*)(const uint256_t&)>(&Base::overloaded), FunctionTypes::NonPayable, std::vector<std::string>{"value"}),
      std::make_tuple("overloaded", static_cast<void(Base::*)(const Address&)>(&Base::overloaded), FunctionTypes::NonPayable, std::vector<std::string>{"value"}));
    ContractReflectionInterface::registerContractEvents<Base>(std::make_tuple("changed", false, &Base::changed, std::vector<std::string>{"who"}));
  }
};
struct Derived : Base {
  using DescriptorOwner = Derived;
  using InheritedContracts = std::tuple<Base>;
  void overloaded(const uint256_t&) {}
  static void registerContract() {
    Base::registerContract();
    ContractReflectionInterface::registerContractMethods<Derived>({},
      std::make_tuple("overloaded", &Derived::overloaded, FunctionTypes::NonPayable, std::vector<std::string>{"value"}));
  }
};
struct Conflict : Base {
  using DescriptorOwner = Conflict;
  using InheritedContracts = std::tuple<Base>;
  bool overloaded(const uint256_t&) { return false; }
  void changed(const EventParam<Address, false>&) {}
  static void registerContract() {
    Base::registerContract();
    ContractReflectionInterface::registerContractMethods<Conflict>({},
      std::make_tuple("overloaded", &Conflict::overloaded, FunctionTypes::NonPayable, std::vector<std::string>{"value"}));
    ContractReflectionInterface::registerContractEvents<Conflict>(std::make_tuple("changed", false, &Conflict::changed, std::vector<std::string>{"who"}));
  }
};
struct EventOnly {
  void ping(const EventParam<Address, true>&) {}
};
}

TEST_CASE("Inherited ABI descriptors equal independent schemas on new and loaded native contracts",
          "[regression][native-abi-inherited]") {
  using namespace TInheritedABI;
  const auto owner = address(1), at = address(2);
  auto wrapper = erc20(); wrapper.emplace("F:deposit()", "@payable"); wrapper.emplace("F:withdraw(uint256)", "@payable");
  persisted(std::make_unique<NativeWrapper>("Native", "N", uint8_t(18), at, owner, uint64_t(8080)), wrapper,
    [](const NativeWrapper& contract) {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC20::balanceOf, uint256_t(0), true));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC20::transfer, uint256_t(0), false));
      CHECK(contract.isPayableFunction(Utils::makeFunctor("deposit()")));
      CHECK(contract.isPayableFunction(Utils::makeFunctor("withdraw(uint256)")));
      CHECK(contract.balanceOf(address(1)) == 0);
    });
  auto mintable = erc20();
  mintable.insert({{"F:mint(address,uint256)", "@nonpayable"}, {"F:burn(uint256)", "@nonpayable"},
    {"F:onlyOwner()", "@nonpayable"}, {"F:owner()", "address@view"},
    {"F:renounceOwnership()", "@nonpayable"}, {"F:transferOwnership(address)", "@nonpayable"},
    {"E:ownershipTransferred(address,address)", "11@named"}});
  persisted(std::make_unique<ERC20Mintable>("Mintable", "M", uint8_t(18), at, owner, uint64_t(8080)), mintable,
    [&](const ERC20Mintable& contract) {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC20::transfer, uint256_t(0), false));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&Ownable::onlyOwner, uint256_t(0), false));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC20Mintable::mint, uint256_t(0), false));
      CHECK(contract.owner() == owner);
    });
  auto pair = erc20();
  pair.insert({{"F:initialize(address,address)", "@nonpayable"}, {"F:getReserves()", "(uint256,uint256,uint256)@view"},
    {"F:factory()", "address@view"}, {"F:token0()", "address@view"}, {"F:token1()", "address@view"},
    {"F:price0CumulativeLast()", "uint256@view"}, {"F:price1CumulativeLast()", "uint256@view"},
    {"F:kLast()", "uint256@view"}, {"F:mint(address)", "uint256@nonpayable"},
    {"F:burn(address)", "(uint256,uint256)@nonpayable"}, {"F:swap(uint256,uint256,address)", "@nonpayable"},
    {"F:skim(address)", "@nonpayable"}, {"F:sync()", "@nonpayable"}});
  persisted(std::make_unique<DEXV2Pair>(at, owner, uint64_t(8080)), pair, [](const DEXV2Pair& contract) {
    CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC20::balanceOf, uint256_t(0), true));
    CHECK_NOTHROW(contract.requirePackedCallAdmission(&DEXV2Pair::getReserves, uint256_t(0), true));
  });
  persisted(std::make_unique<ERC721URIStorage>("URI", "U", at, owner, uint64_t(8080)), erc721(),
    [](const ERC721URIStorage& contract) {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC721::ownerOf, uint256_t(0), true));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC721URIStorage::tokenURI, uint256_t(0), true));
    });
  auto nft = erc721();
  nft.insert({{"F:mint(address)", "@nonpayable"}, {"F:burn(uint256)", "@nonpayable"},
    {"F:tokenIdCounter()", "uint64@view"}, {"F:maxTokens()", "uint64@view"}, {"F:totalSupply()", "uint64@view"}});
  persisted(std::make_unique<ERC721Test>("NFT", "T", uint64_t(10), at, owner, uint64_t(8080)), nft,
    [](const ERC721Test& contract) {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(&ERC721::ownerOf, uint256_t(0), true));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(static_cast<void(ERC721::*)(const Address&, const Address&, const uint256_t&)>(&ERC721::safeTransferFrom), uint256_t(0), false));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(static_cast<void(ERC721::*)(const Address&, const Address&, const uint256_t&, const Bytes&)>(&ERC721::safeTransferFrom), uint256_t(0), false));
    });
}

TEST_CASE("Descriptor composition preserves overloads rejects schema conflicts and accepts event-only types",
          "[regression][native-abi-inherited]") {
  using namespace TInheritedABI;
  using namespace ContractReflectionInterface;
  const Manifest expected{{"F:overloaded(uint256)", "@nonpayable"}, {"F:overloaded(address)", "@nonpayable"},
                          {"E:changed(address)", "1@named"}};
  CHECK(manifest<Derived>() == expected);
  Conflict::registerContract();
  CHECK_THROWS_AS(getFunctionsDataStructure<Conflict>(), DynamicException);
  CHECK_THROWS_AS(getEventsDataStructure<Conflict>(), DynamicException);
  registerContractEvents<EventOnly>(std::make_tuple("ping", false, &EventOnly::ping, std::vector<std::string>{"who"}));
  CHECK(getEventsDataStructure<EventOnly>().size() == 1);
}

TEST_CASE("Const-reference pointer lookup misses never insert registry entries",
          "[regression][native-abi-inherited]") {
  using namespace TInheritedABI;
  using namespace ContractReflectionInterface;
  const auto size = pointerNamesMap.size();
  for (unsigned i = 0; i < 2; ++i) {
    CHECK_THROWS_AS(getFunctionName(&Unregistered::change), DynamicException);
    CHECK_THROWS_AS(getFunctionName(&Unregistered::read), DynamicException);
    CHECK(pointerNamesMap.size() == size);
  }
}

TEST_CASE("Generated inherited mint surface preserves owner authority and encoded runtime on reload",
          "[regression][native-abi-inherited]") {
  using namespace TInheritedABI;
  const auto root = SDKTestSuite::createTestDumpPath("nativeABIMint");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm);
  const Address owner = address(0xa1), outsider = address(0xa3), token = address(0xa4), wrapper = address(0xa5);
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  for (const Address& at : {owner, outsider, token, wrapper})
    accounts.emplace(at, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(1)));
  accounts.at(token)->contractType = accounts.at(wrapper)->contractType = ContractType::CPP;
  contracts.emplace(token, std::make_unique<ERC20Mintable>("Mintable", "M", uint8_t(18), token, owner, uint64_t(8080)));
  contracts.emplace(wrapper, std::make_unique<NativeWrapper>("Native", "N", uint8_t(18), wrapper, owner, uint64_t(8080)));
  uint64_t sequence = 1;
  const auto execute = [&](const Address& from, const Address& to, const Bytes& input) -> std::optional<Bytes> {
    auto context = ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(sequence)
      .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash(uint256_t(sequence++)))
      .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
    Gas gas(500'000);
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    try { return host.execute(EncodedCallMessage(from, to, gas, uint256_t(0), input)); }
    catch (const std::exception&) { return std::nullopt; }
  };
  const auto input = [&](const std::string& selector, const Address& recipient, std::optional<uint64_t> amount) {
    Bytes result = Hex::toBytes(selector), argument(32, 0);
    std::copy(recipient.begin(), recipient.end(), argument.begin()+12);
    Utils::appendBytes(result, argument);
    if (amount) { Bytes number(32, 0); number.back() = uint8_t(*amount); Utils::appendBytes(result, number); }
    return result;
  };
  const auto check = [&]() {
    auto* mintable = dynamic_cast<ERC20Mintable*>(contracts.at(token).get()); REQUIRE(mintable);
    const auto before = mintable->balanceOf(owner);
    const auto mint = input("40c10f19", owner, 100); // mint(address,uint256)
    CHECK_FALSE(execute(outsider, token, mint).has_value());
    CHECK(mintable->balanceOf(owner) == before);
    CHECK(execute(owner, token, mint).has_value());
    CHECK(mintable->balanceOf(owner) == before+100);
    const auto balance = execute(owner, wrapper, input("70a08231", owner, std::nullopt));
    REQUIRE(balance); CHECK(*balance == Bytes(32, 0)); // balanceOf(address)
    const auto transfer = execute(owner, wrapper, input("a9059cbb", outsider, 0));
    REQUIRE(transfer); Bytes yes(32, 0); yes.back() = 1; CHECK(*transfer == yes);
    const auto generated = manifest<ERC20Mintable>();
    CHECK(generated.contains("F:mint(address,uint256)"));
    CHECK(generated.contains("F:onlyOwner()"));
    CHECK(generated.contains("F:balanceOf(address)"));
  };
  check();
  DB db(root+"/native-reload");
  REQUIRE(db.putBatch(contracts.at(token)->dump())); REQUIRE(db.putBatch(contracts.at(wrapper)->dump()));
  contracts.clear();
  contracts.emplace(token, std::make_unique<ERC20Mintable>(token, db));
  contracts.emplace(wrapper, std::make_unique<NativeWrapper>(wrapper, db));
  check();
}
