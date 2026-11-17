#include "libs/catch2/catch_amalgamated.hpp"
#include "utils/jsonabi.h"
#include "utils/db.h"
#include "bytes/hex.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "../sdktestsuite.hpp"
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <type_traits>

namespace TABIParity {
// Explicit instantiation may name private members. These test-only accessors
// inspect the real tables without macros, alternate class definitions, layout
// assumptions, or a production introspection API.
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) { return Pointer; }
};
using SelectorSet = boost::unordered_flat_set<Functor, SafeHash>;
struct Dispatch {
  using Member = boost::unordered_flat_map<Functor, std::function<Bytes(const evmc_message&)>, SafeHash> DynamicContract::*;
  friend Member inspect(Dispatch);
};
struct ViewSet { using Member = SelectorSet DynamicContract::*; friend Member inspect(ViewSet); };
struct PayableSet { using Member = SelectorSet DynamicContract::*; friend Member inspect(PayableSet); };
struct OrdinarySet { using Member = SelectorSet DynamicContract::*; friend Member inspect(OrdinarySet); };
template struct Inspect<Dispatch, &DynamicContract::evmFunctions_>;
template struct Inspect<ViewSet, &DynamicContract::viewFunctions_>;
template struct Inspect<PayableSet, &DynamicContract::payableFunctions_>;
template struct Inspect<OrdinarySet, &DynamicContract::nonpayableFunctions_>;
using Surface = std::map<uint32_t, std::string>;
Address address(uint8_t value) { Bytes bytes(20, 0); bytes.back() = value; return Address(bytes); }
std::string type(const json& item) {
  const auto name = item.at("type").get<std::string>();
  if (!name.starts_with("tuple")) return name;
  std::string result = "(";
  for (const auto& part : item.at("components")) {
    if (result != "(") result += ",";
    result += type(part);
  }
  return result + ")" + name.substr(5);
}
std::string signature(const json& entry) {
  std::string result = entry.at("name").get<std::string>() + "(";
  bool first = true;
  for (const auto& input : entry.at("inputs")) {
    if (!first) result += ",";
    first = false; result += type(input);
  }
  return result + ")";
}
Surface runtime(const DynamicContract& contract) {
  Surface result;
  const auto add = [&](const auto& values, const std::string& mutability) {
    for (const auto& selector : values) CHECK(result.emplace(selector.value, mutability).second);
  };
  add(contract.*inspect(ViewSet{}), "view");
  add(contract.*inspect(PayableSet{}), "payable");
  add(contract.*inspect(OrdinarySet{}), "nonpayable");
  const auto& dispatch = contract.*inspect(Dispatch{});
  CHECK(result.size() == dispatch.size());
  for (const auto& [selector, function] : dispatch) {
    CHECK(result.contains(selector.value)); CHECK(bool(function));
  }
  return result;
}
Surface generated(const json& entries) {
  Surface result;
  std::set<std::string> signatures, events;
  for (const auto& entry : entries) {
    const auto canonical = signature(entry);
    CAPTURE(canonical);
    if (entry.at("type") == "event") {
      CHECK(events.insert(canonical).second);
      CHECK_FALSE(entry.at("anonymous").get<bool>());
      for (const auto& input : entry.at("inputs")) CHECK(input.at("indexed").is_boolean());
    } else {
      CHECK(signatures.insert(canonical).second);
      CHECK(result.emplace(Utils::makeFunctor(canonical).value,
                           entry.at("stateMutability").get<std::string>()).second);
      CHECK(entry.at("outputs").is_array());
    }
  }
  return result;
}
template<class T, size_t Index> T argument() {
  if constexpr (std::is_same_v<T, Address>) return address(uint8_t(0xc0 + Index));
  else if constexpr (std::is_same_v<T, std::string>) return "ABI parity";
  else if constexpr (std::is_same_v<T, uint8_t>) return 18;
  else if constexpr (std::is_same_v<T, std::tuple<std::string, uint256_t>>) return {"tuple", uint256_t(7)};
  else return T(4); // positive bounded widths, heights, supplies and counts
}
template<class Contract, size_t... Index>
auto create(std::index_sequence<Index...>) {
  using Args = typename Contract::ConstructorArguments;
  return std::make_unique<Contract>(argument<std::remove_cvref_t<std::tuple_element_t<Index, Args>>, Index>()...,
                                    address(0xa4), address(0xa1), uint64_t(8080));
}
template<class Contract> void qualify() {
  const auto name = Utils::getRealTypeName<Contract>();
  CAPTURE(name);
  auto fresh = create<Contract>(std::make_index_sequence<std::tuple_size_v<typename Contract::ConstructorArguments>>{});
  JsonAbi::writeContractToJson<Contract>();
  std::ifstream file("ABI/" + name + ".json"); REQUIRE(file.good());
  const json entries = json::parse(file);
  const auto surface = generated(entries);
  REQUIRE_FALSE(surface.empty());
  CHECK(surface == runtime(*fresh));
  CHECK(surface.at(0x01ffc9a7) == "view"); // supportsInterface(bytes4)
  const auto path = Utils::getTestDumpPath() + "/ABIParity/" + name;
  std::filesystem::remove_all(path);
  {
    DB db(path); REQUIRE(db.putBatch(fresh->dump())); fresh.reset();
    Contract loaded(address(0xa4), db);
    CHECK(surface == runtime(loaded));
    json reloaded = json::array(); JsonAbi::registerContractAndGetData<Contract>(reloaded);
    CHECK(reloaded == entries);
  }
  std::filesystem::remove_all(path);
}
// Only deprecated Pebble and the intentionally unconstructible TestThrowVars
// have no ordinary new/load lifecycle. Keep every other actual profile member.
template<class... C> auto supported(std::tuple<C...>*) -> decltype(std::tuple_cat(
  std::declval<std::conditional_t<std::is_same_v<C, Pebble> || std::is_same_v<C, TestThrowVars>,
                                std::tuple<>, std::tuple<C>>>()...));
using Supported = decltype(supported(static_cast<ContractTypes*>(nullptr)));
}

TEMPLATE_LIST_TEST_CASE("Generated ABI equals complete new and DB-loaded runtime dispatch",
                        "[regression][native-abi-parity]", TABIParity::Supported) {
  TABIParity::qualify<TestType>();
}

TEST_CASE("ABI parity accounts for deliberately failing construction without inventing a persisted instance",
          "[regression][native-abi-parity]") {
  using namespace TABIParity;
  CHECK_THROWS_AS(create<TestThrowVars>(std::make_index_sequence<3>{}), DynamicException);
  json entries = json::array(); JsonAbi::registerContractAndGetData<TestThrowVars>(entries);
  const Surface expected{{0x01ffc9a7, "view"}};
  CHECK(generated(entries) == expected);
}

TEST_CASE("Shared URI and owner ABIs retain literal selectors overloads and event topics",
          "[regression][native-abi-parity]") {
  using namespace TABIParity;
  qualify<ERC721URIStorage>(); // shared standard is supported even outside the normal tuple
  qualify<Ownable>();
  json entries = json::array(); JsonAbi::registerContractAndGetData<ERC721URIStorage>(entries);
  const auto surface = generated(entries);
  CHECK(surface.at(0xc87b56dd) == "view"); // tokenURI(uint256)
  CHECK(surface.at(0x42842e0e) == "nonpayable"); // safeTransferFrom(address,address,uint256)
  CHECK(surface.at(0xb88d4fde) == "nonpayable"); // safeTransferFrom(address,address,uint256,bytes)
  for (const auto& entry : entries) {
    const auto canonical = signature(entry);
    CHECK(canonical != "tokenOfOwnerByIndex(uint256)");
    if (canonical == "tokenURI(uint256)") {
      REQUIRE(entry.at("outputs").size() == 1);
      CHECK(entry.at("outputs").at(0).at("type") == "string");
    }
    if (canonical == "Transfer(address,address,uint256)") {
      CHECK(Utils::sha3(canonical).hex().get() == "ddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef");
      for (const auto& input : entry.at("inputs")) CHECK(input.at("indexed") == true);
    }
  }
  Ownable::registerContract();
  CHECK(ContractReflectionInterface::getFunctionName(&Ownable::onlyOwner) == "onlyOwner");
  CHECK(ContractReflectionInterface::getFunctionName(&ERC721URIStorage::tokenURI) == "tokenURI");
}

TEST_CASE("URI pointer and encoded selectors reach a discriminating real EVM callee",
          "[regression][native-abi-parity]") {
  using namespace TABIParity;
  ERC721URIStorage::registerContract();
  const auto root = SDKTestSuite::createTestDumpPath("ABIPackedURI");
  Blockchain chain(SDKTestSuite::getOptionsForTest(root), root);
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm);
  const Address owner = address(0xa1), target = address(0xa2);
  // Return ABI string "uri" only for literal tokenURI selector. Every other
  // selector REVERTs. This code is independent of descriptor/ABI encoders.
  Bytes code = Hex::toBytes("60003560e01c63c87b56dd1460145760006000fd5b602060005260036020527f");
  Bytes stringWord(32, 0); stringWord[0] = 'u'; stringWord[1] = 'r'; stringWord[2] = 'i';
  Utils::appendBytes(code, stringWord);
  Utils::appendBytes(code, Hex::toBytes("60405260606000f3"));
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(100), uint64_t(1)));
  auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
  account->contractType = ContractType::EVM; account->code = std::make_shared<Bytes>(code);
  account->codeHash = Utils::sha3(code);
  evmContracts.emplace(account->codeHash, account->code);
  accounts.emplace(target, std::move(account));
  BaseContract caller("ABIPointerCaller", address(0xa3), owner, 8080);
  uint64_t sequence = 1;
  const auto execute = [&](auto action) {
    auto context = ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(sequence)
      .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(Hash(uint256_t(sequence++)))
      .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    action(host);
  };
  const uint256_t tokenId(7);
  execute([&](ContractHost& host) {
    Gas gas(500'000);
    PackedStaticCallMessage<decltype(&ERC721URIStorage::tokenURI), const uint256_t&> message(
      owner, target, gas, caller, &ERC721URIStorage::tokenURI, tokenId);
    const auto input = messageInputEncoded(message);
    REQUIRE(input.size() == 36);
    CHECK(Bytes(input.begin(), input.begin()+4) == Hex::toBytes("c87b56dd"));
    CHECK(host.execute(message) == "uri");
  });
  for (bool correct : {true, false}) execute([&](ContractHost& host) {
    Gas gas(500'000);
    Bytes input = Hex::toBytes(correct ? "c87b56dd" : "4245f3da");
    input.resize(36, 0); input.back() = 7;
    EncodedStaticCallMessage message(owner, target, gas, input);
    if (correct) {
      Bytes expected(96, 0); expected[31] = 32; expected[63] = 3;
      expected[64] = 'u'; expected[65] = 'r'; expected[66] = 'i';
      CHECK(host.execute(message) == expected);
    } else CHECK_THROWS(host.execute(message));
  });
  CHECK(accounts.at(owner)->balance == 100);
  CHECK(accounts.at(target)->balance == 0);
  CHECK(slots.empty());
}
