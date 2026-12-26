/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Inherited native methods and the tokenURI name in static ABI
// metadata, qualified per method for NativeWrapper, DEXV2Pair, ERC20Mintable,
// ERC721URIStorage and ERC721Test, on new and DB-loaded instances, and run
// unchanged in the WorkloadV1 (default), TestnetV1 (BUILD_TESTNET) and
// ReleaseV1 (BDK_NATIVE_RELEASE_V1) registry builds.
//
// [native-abi-matrix]: for every public method row (all overloads),
//   the literal canonical signature and its keccak selector (computed outside
//   BDK and written here as hex) must agree with
//     - ContractReflectionInterface::getFunctionName(member pointer),
//     - the selector BDK encodes for a packed call through that pointer
//       (messageInputEncoded, the production packed-call path),
//     - the runtime dispatch table and its mutability set,
//     - the generated JSON ABI entry (name, outputs, stateMutability),
//     - packed-call admission (view / nonpayable / payable rules),
//   and the rows must cover the runtime and generated surfaces exactly.
// [native-abi-effects]: literal-selector encoded calls through the
//   ContractHost dispatcher produce literal outputs, balances and event logs
//   (emitter, topic0 = keccak of the literal event signature, indexed topics,
//   data) on a new instance, and identical results when the instance is
//   dumped and reloaded through its production (address, DB) constructor at
//   any of the scenario checkpoints.
// [native-abi-registry]: registry membership of the five types and
//   the ContractManager creation ABI per registry variant.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/packedmessages.h"
#include "contract/templates/standards/erc721uristorage.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/jsonabi.h"
#include "bytes/hex.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace TNativeAbiMatrix {

// Test-only access to private dispatch tables and protected seeding helpers.
// Explicit instantiation may name inaccessible members; nothing in production
// is changed or exposed.
template<class Tag, typename Tag::Member Pointer> struct Grant {
  friend typename Tag::Member reveal(Tag) { return Pointer; }
};
using SelectorSet = boost::unordered_flat_set<Functor, SafeHash>;
struct DispatchTag {
  using Member = boost::unordered_flat_map<Functor, std::function<Bytes(const evmc_message&)>, SafeHash> DynamicContract::*;
  friend Member reveal(DispatchTag);
};
struct ViewTag { using Member = SelectorSet DynamicContract::*; friend Member reveal(ViewTag); };
struct PayableTag { using Member = SelectorSet DynamicContract::*; friend Member reveal(PayableTag); };
struct NonpayableTag { using Member = SelectorSet DynamicContract::*; friend Member reveal(NonpayableTag); };
struct MintTag { using Member = void (ERC721::*)(const Address&, const uint256_t&); friend Member reveal(MintTag); };
struct URITag { using Member = void (ERC721URIStorage::*)(const uint256_t&, const std::string&); friend Member reveal(URITag); };
template struct Grant<DispatchTag, &DynamicContract::evmFunctions_>;
template struct Grant<ViewTag, &DynamicContract::viewFunctions_>;
template struct Grant<PayableTag, &DynamicContract::payableFunctions_>;
template struct Grant<NonpayableTag, &DynamicContract::nonpayableFunctions_>;
template struct Grant<MintTag, &ERC721::mint_>;
template struct Grant<URITag, &ERC721URIStorage::setTokenURI_>;

Address addr(uint8_t value) { Bytes bytes(20, 0); bytes.back() = value; return Address(bytes); }

const Address creator = addr(0xa1), owner = addr(0xa1), spender = addr(0xa2),
              recipient = addr(0xa3), operatorAddress = addr(0xa5);

// ---------------------------------------------------------------------------
// Literal ABI words, independent of BDK's ABI encoder.
Bytes u(const uint256_t& value) { return Utils::makeBytes(UintConv::uint256ToBytes(value)); }
Bytes a(const Address& address) { Bytes word(12, 0); Utils::appendBytes(word, address.asBytes()); return word; }
Bytes b(bool value) { return u(value ? 1 : 0); }
Bytes str(const std::string& text) {
  Bytes out = u(32);
  Utils::appendBytes(out, u(text.size()));
  Bytes data(text.begin(), text.end());
  data.resize(((text.size() + 31) / 32) * 32, 0);
  Utils::appendBytes(out, data);
  return out;
}
Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto& part : parts) Utils::appendBytes(out, part);
  return out;
}
Bytes in(const char* selector, std::initializer_list<Bytes> words = {}) {
  Bytes input = Hex::toBytes(selector);
  REQUIRE(input.size() == 4);
  for (const auto& word : words) Utils::appendBytes(input, word);
  return input;
}

// Event topic0 values: keccak-256 of the literal signatures.
constexpr const char* transferTopic = "ddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef";
constexpr const char* approvalTopic = "8c5be1e5ebec7d5bd14f71427d1e84f3dd0314c0f7b2291e5b200ac8c7c3b925";
constexpr const char* approvalForAllTopic = "17307eab39ab6107e8899845ad3d59bd9653f200f220920489ca2b5937696c31";
constexpr const char* ownershipTopic = "7699c77f2404f9b6bbd003861bb4af8ae70b205e19e73d7ec7fe4590db59a6b7";

struct Log {
  Address emitter;
  std::vector<Hash> topics;
  Bytes data;
  bool operator==(const Log&) const = default;
};
Log logOf(const Address& emitter, const char* topic0, std::initializer_list<Bytes> indexed, const Bytes& data = {}) {
  Log result{emitter, {Hash(Hex::toBytes(topic0))}, data};
  for (const auto& topic : indexed) result.topics.emplace_back(topic);
  return result;
}
// ERC-20 shape: Transfer/Approval(address indexed, address indexed, uint256).
Log erc20(const Address& emitter, const char* topic0, const Address& x, const Address& y, const uint256_t& value) {
  return logOf(emitter, topic0, {a(x), a(y)}, u(value));
}
// ERC-721 shape: Transfer/Approval(address indexed, address indexed, uint256 indexed).
Log erc721(const Address& emitter, const char* topic0, const Address& x, const Address& y, const uint256_t& id) {
  return logOf(emitter, topic0, {a(x), a(y), u(id)});
}
std::string show(const std::vector<Log>& logs) {
  std::ostringstream out;
  for (const auto& entry : logs) {
    out << entry.emitter.hex().get() << " [";
    for (const auto& topic : entry.topics) out << topic.hex().get() << " ";
    out << "] " << Hex::fromBytes(entry.data).get() << "\n";
  }
  return out.str();
}

// ---------------------------------------------------------------------------
// Method matrix.
using Surface = std::map<uint32_t, std::string>;

Surface runtimeSurface(const DynamicContract& contract) {
  Surface result;
  const auto add = [&](const SelectorSet& values, const std::string& mutability) {
    for (const auto& selector : values) CHECK(result.emplace(selector.value, mutability).second);
  };
  add(contract.*reveal(ViewTag{}), "view");
  add(contract.*reveal(PayableTag{}), "payable");
  add(contract.*reveal(NonpayableTag{}), "nonpayable");
  const auto& dispatch = contract.*reveal(DispatchTag{});
  CHECK(result.size() == dispatch.size());
  for (const auto& [selector, function] : dispatch) {
    CHECK(result.contains(selector.value));
    CHECK(bool(function));
  }
  return result;
}

std::string abiType(const json& item) {
  const auto name = item.at("type").get<std::string>();
  if (!name.starts_with("tuple")) return name;
  std::string result = "(";
  for (const auto& part : item.at("components")) {
    if (result != "(") result += ",";
    result += abiType(part);
  }
  return result + ")" + name.substr(5);
}
std::string canonical(const json& entry) {
  std::string result = entry.at("name").get<std::string>() + "(";
  bool first = true;
  for (const auto& input : entry.at("inputs")) {
    if (!first) result += ",";
    first = false;
    result += abiType(input);
  }
  return result + ")";
}
std::string outputsOf(const json& entry) {
  std::string result;
  for (const auto& output : entry.at("outputs")) {
    if (!result.empty()) result += ",";
    result += abiType(output);
  }
  return result;
}

template<class T> T sample() {
  if constexpr (std::is_same_v<T, Address>) return addr(0xd1);
  else if constexpr (std::is_same_v<T, bool>) return true;
  else if constexpr (std::is_same_v<T, Bytes>) return Bytes{0x01, 0x02};
  else if constexpr (std::is_same_v<T, std::vector<Address>>) return {addr(0xd2), addr(0xd3)};
  else if constexpr (std::is_same_v<T, std::string>) return "sample";
  else return T(5);
}

template<class> struct Parameters;
template<class R, class C, class... A> struct Parameters<R(C::*)(A...)> { using type = std::tuple<A...>; };
template<class R, class C, class... A> struct Parameters<R(C::*)(A...) const> { using type = std::tuple<A...>; };

// Calldata BDK produces for a packed call through this member pointer.
template<class Pointer, class... A>
Bytes packedInput(const DynamicContract& contract, Pointer pointer, std::tuple<A...>*) {
  std::tuple<std::remove_cvref_t<A>...> values{sample<std::remove_cvref_t<A>>()...};
  // Message address fields are views: they must refer to lvalues.
  const Address from = addr(0xe1), to = addr(0xe2);
  return std::apply([&](auto&... value) {
    Gas gas(1'000'000);
    PackedCallMessage<Pointer, A...> message(from, to, gas, uint256_t(0), contract, pointer,
                                             std::forward<A>(value)...);
    return messageInputEncoded(message);
  }, values);
}

struct Matrix {
  const DynamicContract& contract;
  const Surface& runtime;
  const json& entries;
  std::set<uint32_t> covered;

  template<class Pointer>
  void row(Pointer pointer, const char* name, const char* signature, const char* selectorHex,
           const char* outputs, const std::string& mutability, bool alias = false) {
    CAPTURE(signature);
    const Bytes selectorBytes = Hex::toBytes(selectorHex);
    const uint32_t selector = UintConv::bytesToUint32(selectorBytes);
    if (alias) CHECK(covered.contains(selector));
    else CHECK(covered.insert(selector).second);
    CHECK(Utils::makeFunctor(signature).value == selector);
    CHECK(ContractReflectionInterface::getFunctionName(pointer) == name);
    const Bytes input = packedInput(contract, pointer, static_cast<typename Parameters<Pointer>::type*>(nullptr));
    REQUIRE(input.size() >= 4);
    CHECK(Bytes(input.begin(), input.begin() + 4) == selectorBytes);
    REQUIRE(runtime.contains(selector));
    CHECK(runtime.at(selector) == mutability);
    const json* found = nullptr;
    for (const auto& entry : entries) {
      if (entry.at("type") == "function" && canonical(entry) == signature) {
        CHECK(found == nullptr);
        found = &entry;
      }
    }
    REQUIRE(found != nullptr);
    CHECK(found->at("name").get<std::string>() == name);
    CHECK(found->at("stateMutability").get<std::string>() == mutability);
    CHECK(outputsOf(*found) == outputs);
    if (mutability == "view") {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(pointer, uint256_t(0), true));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(pointer, uint256_t(0), false));
      CHECK_THROWS_AS(contract.requirePackedCallAdmission(pointer, uint256_t(1), false), DynamicException);
    } else if (mutability == "nonpayable") {
      CHECK_NOTHROW(contract.requirePackedCallAdmission(pointer, uint256_t(0), false));
      CHECK_THROWS_AS(contract.requirePackedCallAdmission(pointer, uint256_t(0), true), DynamicException);
      CHECK_THROWS_AS(contract.requirePackedCallAdmission(pointer, uint256_t(1), false), DynamicException);
    } else {
      REQUIRE(mutability == "payable");
      CHECK_NOTHROW(contract.requirePackedCallAdmission(pointer, uint256_t(1), false));
      CHECK_NOTHROW(contract.requirePackedCallAdmission(pointer, uint256_t(0), false));
      CHECK_THROWS_AS(contract.requirePackedCallAdmission(pointer, uint256_t(0), true), DynamicException);
    }
  }
};

void erc20Rows(Matrix& m) {
  m.row(&ERC20::name, "name", "name()", "06fdde03", "string", "view");
  m.row(&ERC20::symbol, "symbol", "symbol()", "95d89b41", "string", "view");
  m.row(&ERC20::decimals, "decimals", "decimals()", "313ce567", "uint8", "view");
  m.row(&ERC20::totalSupply, "totalSupply", "totalSupply()", "18160ddd", "uint256", "view");
  m.row(&ERC20::balanceOf, "balanceOf", "balanceOf(address)", "70a08231", "uint256", "view");
  m.row(&ERC20::allowance, "allowance", "allowance(address,address)", "dd62ed3e", "uint256", "view");
  m.row(&ERC20::transfer, "transfer", "transfer(address,uint256)", "a9059cbb", "bool", "nonpayable");
  m.row(&ERC20::approve, "approve", "approve(address,uint256)", "095ea7b3", "bool", "nonpayable");
  m.row(&ERC20::transferFrom, "transferFrom", "transferFrom(address,address,uint256)", "23b872dd", "bool", "nonpayable");
#ifndef BUILD_TESTNET
  m.row(&ERC20::generate, "generate", "generate(address[])", "7c0dc417", "", "nonpayable");
  m.row(&ERC20::addall, "addall", "addall()", "7045ef03", "", "nonpayable");
#endif
}

void erc721Rows(Matrix& m) {
  using Safe3 = void (ERC721::*)(const Address&, const Address&, const uint256_t&);
  using Safe4 = void (ERC721::*)(const Address&, const Address&, const uint256_t&, const Bytes&);
  m.row(&ERC721::name, "name", "name()", "06fdde03", "string", "view");
  m.row(&ERC721::symbol, "symbol", "symbol()", "95d89b41", "string", "view");
  m.row(&ERC721::balanceOf, "balanceOf", "balanceOf(address)", "70a08231", "uint256", "view");
  m.row(&ERC721::ownerOf, "ownerOf", "ownerOf(uint256)", "6352211e", "address", "view");
  m.row(&ERC721::tokenURI, "tokenURI", "tokenURI(uint256)", "c87b56dd", "string", "view");
  m.row(&ERC721::getApproved, "getApproved", "getApproved(uint256)", "081812fc", "address", "view");
  m.row(&ERC721::isApprovedForAll, "isApprovedForAll", "isApprovedForAll(address,address)", "e985e9c5", "bool", "view");
  m.row(&ERC721::approve, "approve", "approve(address,uint256)", "095ea7b3", "", "nonpayable");
  m.row(&ERC721::setApprovalForAll, "setApprovalForAll", "setApprovalForAll(address,bool)", "a22cb465", "", "nonpayable");
  m.row(&ERC721::transferFrom, "transferFrom", "transferFrom(address,address,uint256)", "23b872dd", "", "nonpayable");
  m.row(static_cast<Safe3>(&ERC721::safeTransferFrom), "safeTransferFrom",
        "safeTransferFrom(address,address,uint256)", "42842e0e", "", "nonpayable");
  m.row(static_cast<Safe4>(&ERC721::safeTransferFrom), "safeTransferFrom",
        "safeTransferFrom(address,address,uint256,bytes)", "b88d4fde", "", "nonpayable");
}

template<class Contract> void rows(Matrix& m) {
  if constexpr (std::is_base_of_v<ERC20, Contract>) erc20Rows(m);
  if constexpr (std::is_base_of_v<ERC721, Contract>) erc721Rows(m);
  if constexpr (std::is_same_v<Contract, NativeWrapper>) {
    m.row(&NativeWrapper::deposit, "deposit", "deposit()", "d0e30db0", "", "payable");
    m.row(&NativeWrapper::withdraw, "withdraw", "withdraw(uint256)", "2e1a7d4d", "", "payable");
  }
  if constexpr (std::is_same_v<Contract, ERC20Mintable>) {
    m.row(&ERC20Mintable::mint, "mint", "mint(address,uint256)", "40c10f19", "", "nonpayable");
    m.row(&ERC20Mintable::burn, "burn", "burn(uint256)", "42966c68", "", "nonpayable");
    m.row(&Ownable::onlyOwner, "onlyOwner", "onlyOwner()", "1036e0a8", "", "nonpayable");
    m.row(&Ownable::owner, "owner", "owner()", "8da5cb5b", "address", "view");
    m.row(&Ownable::renounceOwnership, "renounceOwnership", "renounceOwnership()", "715018a6", "", "nonpayable");
    m.row(&Ownable::transferOwnership, "transferOwnership", "transferOwnership(address)", "f2fde38b", "", "nonpayable");
  }
  if constexpr (std::is_same_v<Contract, DEXV2Pair>) {
    m.row(&DEXV2Pair::initialize, "initialize", "initialize(address,address)", "485cc955", "", "nonpayable");
    m.row(&DEXV2Pair::getReserves, "getReserves", "getReserves()", "0902f1ac", "(uint256,uint256,uint256)", "view");
    m.row(&DEXV2Pair::factory, "factory", "factory()", "c45a0155", "address", "view");
    m.row(&DEXV2Pair::token0, "token0", "token0()", "0dfe1681", "address", "view");
    m.row(&DEXV2Pair::token1, "token1", "token1()", "d21220a7", "address", "view");
    m.row(&DEXV2Pair::price0CumulativeLast, "price0CumulativeLast", "price0CumulativeLast()", "5909c0d5", "uint256", "view");
    m.row(&DEXV2Pair::price1CumulativeLast, "price1CumulativeLast", "price1CumulativeLast()", "5a3d5493", "uint256", "view");
    m.row(&DEXV2Pair::kLast, "kLast", "kLast()", "7464fc3d", "uint256", "view");
    m.row(&DEXV2Pair::mint, "mint", "mint(address)", "6a627842", "uint256", "nonpayable");
    m.row(&DEXV2Pair::burn, "burn", "burn(address)", "89afcb44", "(uint256,uint256)", "nonpayable");
    m.row(&DEXV2Pair::swap, "swap", "swap(uint256,uint256,address)", "6d9a640a", "", "nonpayable");
    m.row(&DEXV2Pair::skim, "skim", "skim(address)", "bc25cf77", "", "nonpayable");
    m.row(&DEXV2Pair::sync, "sync", "sync()", "fff6cae9", "", "nonpayable");
  }
  if constexpr (std::is_same_v<Contract, ERC721Test>) {
    m.row(&ERC721Test::mint, "mint", "mint(address)", "6a627842", "", "nonpayable");
    m.row(&ERC721Test::burn, "burn", "burn(uint256)", "42966c68", "", "nonpayable");
    m.row(&ERC721Test::tokenIdCounter, "tokenIdCounter", "tokenIdCounter()", "98bdf6f5", "uint64", "view");
    m.row(&ERC721Test::maxTokens, "maxTokens", "maxTokens()", "e8315742", "uint64", "view");
    m.row(&ERC721Test::totalSupply, "totalSupply", "totalSupply()", "18160ddd", "uint64", "view");
  }
}

// Generated event descriptors: canonical signature -> indexed flags. Each
// expected event is emitted at runtime with topic0 = keccak(signature) (see
// the effects scenarios, which pin the same literal topics).
using EventRows = std::map<std::string, std::string>;
template<class Contract> EventRows expectedEvents() {
  EventRows rows;
  if constexpr (std::is_base_of_v<ERC20, Contract>) {
    rows.emplace("Transfer(address,address,uint256)", "110");
    rows.emplace("Approval(address,address,uint256)", "110");
  }
  if constexpr (std::is_base_of_v<Ownable, Contract>) rows.emplace("ownershipTransferred(address,address)", "11");
  if constexpr (std::is_base_of_v<ERC721, Contract>) {
    rows.emplace("Transfer(address,address,uint256)", "111");
    rows.emplace("Approval(address,address,uint256)", "111");
    rows.emplace("ApprovalForAll(address,address,bool)", "110");
  }
  return rows;
}
EventRows generatedEvents(const json& entries) {
  EventRows rows;
  for (const auto& entry : entries) {
    if (entry.at("type") != "event") continue;
    CHECK_FALSE(entry.at("anonymous").get<bool>());
    std::string flags;
    for (const auto& input : entry.at("inputs")) flags += input.at("indexed").get<bool>() ? "1" : "0";
    CHECK(rows.emplace(canonical(entry), flags).second);
  }
  return rows;
}
std::string topicOf(const std::string& signature) {
  return Utils::sha3(Bytes(signature.begin(), signature.end())).hex().get();
}

template<class Contract> void qualifyMatrix(const DynamicContract& contract, const json& entries, Surface& surface) {
  surface = runtimeSurface(contract);
  Matrix m{contract, surface, entries, {}};
  rows<Contract>(m);
  CHECK(surface.at(0x01ffc9a7) == "view"); // supportsInterface(bytes4), injected for every native contract
  m.covered.insert(0x01ffc9a7);
  std::set<uint32_t> runtimeKeys, generatedKeys;
  for (const auto& [selector, mutability] : surface) runtimeKeys.insert(selector);
  size_t functions = 0;
  for (const auto& entry : entries) {
    if (entry.at("type") == "event") continue;
    REQUIRE(entry.at("type") == "function");
    ++functions;
    CHECK(generatedKeys.insert(Utils::makeFunctor(canonical(entry)).value).second);
  }
  CHECK(m.covered == runtimeKeys);
  CHECK(m.covered == generatedKeys);
  CHECK(functions == m.covered.size());
  CHECK(generatedEvents(entries) == expectedEvents<Contract>());
  CHECK(topicOf("Transfer(address,address,uint256)") == transferTopic);
  CHECK(topicOf("Approval(address,address,uint256)") == approvalTopic);
  CHECK(topicOf("ApprovalForAll(address,address,bool)") == approvalForAllTopic);
  CHECK(topicOf("ownershipTransferred(address,address)") == ownershipTopic);
  if constexpr (std::is_same_v<Contract, ERC721URIStorage>) {
    // The override and the inherited virtual both resolve to the literal name
    // and both are admitted as View; the descriptor owner is the override.
    m.row(&ERC721URIStorage::tokenURI, "tokenURI", "tokenURI(uint256)", "c87b56dd", "string", "view", true);
  }
}

template<class Contract> std::unique_ptr<Contract> fresh(const Address& at) {
  if constexpr (std::is_same_v<Contract, NativeWrapper> || std::is_same_v<Contract, ERC20Mintable>)
    return std::make_unique<Contract>("Matrix", "MTX", uint8_t(18), at, creator, uint64_t(8080));
  else if constexpr (std::is_same_v<Contract, DEXV2Pair>)
    return std::make_unique<Contract>(at, creator, uint64_t(8080));
  else if constexpr (std::is_same_v<Contract, ERC721Test>)
    return std::make_unique<Contract>("Matrix", "MTX", uint64_t(3), at, creator, uint64_t(8080));
  else
    return std::make_unique<Contract>("Matrix", "MTX", at, creator, uint64_t(8080));
}

template<class Contract> void matrixFor(const char* label) {
  CAPTURE(label);
  const Address at = addr(0xc0);
  auto contract = fresh<Contract>(at);
  json entries = json::array();
  JsonAbi::registerContractAndGetData<Contract>(entries);
  Surface freshSurface, loadedSurface;
  {
    INFO("new instance");
    qualifyMatrix<Contract>(*contract, entries, freshSurface);
  }
  const auto path = SDKTestSuite::createTestDumpPath(std::string("abiMatrix") + label);
  {
    DB db(path + "/contract");
    REQUIRE(db.putBatch(static_cast<const BaseContract&>(*contract).dump()));
    contract.reset();
    Contract loaded(at, db);
    INFO("DB-loaded instance");
    qualifyMatrix<Contract>(loaded, entries, loadedSurface);
    json again = json::array();
    JsonAbi::registerContractAndGetData<Contract>(again);
    CHECK(again == entries);
  }
  CHECK(freshSurface == loadedSurface);
}

// ---------------------------------------------------------------------------
// Encoded dispatch effects, new versus DB-restored.
Options indexedOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}

constexpr uint64_t startBalance = 1'000'000;

struct Fixture {
  explicit Fixture(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), chain(indexedOptions(root), root),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm);
    for (const auto& at : {owner, spender, recipient, operatorAddress}) {
      accounts.emplace(at, NonNullUniquePtr<Account>(uint256_t(startBalance), uint64_t(1)));
    }
  }

  template<class Contract> Contract& install(std::unique_ptr<Contract> contract) {
    const Address at = contract->getContractAddress();
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(at, std::move(account));
    Contract& result = *contract;
    contracts.emplace(at, std::move(contract));
    return result;
  }

  template<class F> decltype(auto) invoke(const Address& from, F&& call) {
    auto context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(sequence)
      .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash(uint256_t(++sequence)))
      .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    return call(host);
  }

  std::string root;
  Blockchain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  uint64_t sequence = 0;
};

using Loader = std::function<std::unique_ptr<BaseContract>(const Address&, const DB&)>;
template<class Contract> Loader loader() {
  return [](const Address& at, const DB& db) -> std::unique_ptr<BaseContract> {
    return std::make_unique<Contract>(at, db);
  };
}

struct Transcript {
  std::vector<std::string> steps;
  std::vector<Log> logs;
  bool operator==(const Transcript&) const = default;
};

// Runs one scenario. At checkpoint number `reloadAt` the subject is dumped and
// replaced by an instance built by its production (address, DB) constructor.
struct Runner {
  Fixture fx;
  int reloadAt;
  int checkpoints = 0;
  Address subject;
  Loader load;
  Transcript transcript;

  Runner(const std::string& label, int reloadAt, Loader load)
    : fx(label + std::to_string(reloadAt + 1)), reloadAt(reloadAt), load(std::move(load)) {}

  void checkpoint() {
    if (checkpoints++ != reloadAt) return;
    const std::string path = fx.root + "/subject";
    DB db(path);
    REQUIRE(db.putBatch(fx.contracts.at(subject)->dump()));
    fx.contracts.erase(subject);
    fx.contracts.emplace(subject, load(subject, db));
  }

  Bytes ok(const Address& from, const Address& to, const Bytes& input, const uint256_t& value = 0) {
    Bytes out;
    REQUIRE_NOTHROW(out = fx.invoke(from, [&](ContractHost& host) {
      Gas gas(5'000'000);
      return host.execute(EncodedCallMessage(from, to, gas, value, input));
    }));
    transcript.steps.push_back("call " + Hex::fromBytes(out).get());
    return out;
  }

  Bytes view(const Address& from, const Address& to, const Bytes& input) {
    Bytes out;
    REQUIRE_NOTHROW(out = fx.invoke(from, [&](ContractHost& host) {
      Gas gas(5'000'000);
      return host.execute(EncodedStaticCallMessage(from, to, gas, input));
    }));
    transcript.steps.push_back("view " + Hex::fromBytes(out).get());
    return out;
  }

  void fails(const Address& from, const Address& to, const Bytes& input, const uint256_t& value = 0, bool isStatic = false) {
    CHECK_THROWS(fx.invoke(from, [&](ContractHost& host) {
      Gas gas(5'000'000);
      if (isStatic) return host.execute(EncodedStaticCallMessage(from, to, gas, input));
      return host.execute(EncodedCallMessage(from, to, gas, value, input));
    }));
    transcript.steps.push_back("fail");
  }

  // Protected-helper seeding committed together with one ordinary call.
  Bytes seeded(const Address& from, const Address& to, const Bytes& input, const std::function<void(ContractHost&)>& seed) {
    Bytes out;
    REQUIRE_NOTHROW(out = fx.invoke(from, [&](ContractHost& host) {
      seed(host);
      Gas gas(5'000'000);
      return host.execute(EncodedCallMessage(from, to, gas, uint256_t(0), input));
    }));
    transcript.steps.push_back("seeded " + Hex::fromBytes(out).get());
    return out;
  }

  Transcript finish(const std::vector<Log>& expected) {
    auto events = fx.chain.storage().events().getEvents({}, 200);
    std::stable_sort(events.begin(), events.end(), [](const Event& x, const Event& y) {
      return std::make_pair(x.getTxIndex(), x.getLogIndex()) < std::make_pair(y.getTxIndex(), y.getLogIndex());
    });
    for (const auto& event : events) transcript.logs.push_back({event.getAddress(), event.getTopics(), event.getData()});
    INFO("emitted:\n" << show(transcript.logs) << "expected:\n" << show(expected));
    CHECK(static_cast<bool>(transcript.logs == expected));
    return transcript;
  }
};

Transcript nativeWrapperScenario(int reloadAt) {
  const Address at = addr(0xc1);
  Runner r("abiNativeWrapper", reloadAt, loader<NativeWrapper>());
  r.fx.install(std::make_unique<NativeWrapper>("Wrapped", "WN", uint8_t(18), at, creator, uint64_t(8080)));
  r.subject = at;
  r.checkpoint();
  CHECK(r.ok(owner, at, in("d0e30db0"), 10).empty());                                   // deposit()
  CHECK(r.ok(owner, at, in("095ea7b3", {a(spender), u(7)})) == b(true));                 // approve
  r.checkpoint();
  CHECK(r.ok(spender, at, in("23b872dd", {a(owner), a(recipient), u(4)})) == b(true));   // transferFrom
  CHECK(r.ok(owner, at, in("2e1a7d4d", {u(3)})).empty());                                // withdraw(3)
  r.checkpoint();
  r.fails(owner, at, in("2e1a7d4d", {u(100)}));                                          // over-withdraw
  r.fails(owner, at, in("d0e30db0"), 0, true);                                           // payable in static frame
  r.fails(owner, at, in("095ea7b3", {a(spender), u(1)}), 5);                             // value to nonpayable
  CHECK(r.view(owner, at, in("70a08231", {a(owner)})) == u(3));
  CHECK(r.view(owner, at, in("70a08231", {a(recipient)})) == u(4));
  CHECK(r.view(owner, at, in("dd62ed3e", {a(owner), a(spender)})) == u(3));
  CHECK(r.view(owner, at, in("18160ddd")) == u(7));
  CHECK(r.view(owner, at, in("313ce567")) == u(18));
  CHECK(r.view(owner, at, in("06fdde03")) == str("Wrapped"));
  CHECK(r.view(owner, at, in("95d89b41")) == str("WN"));
  CHECK(r.fx.accounts.at(owner)->balance == startBalance - 10 + 3);
  CHECK(r.fx.accounts.at(at)->balance == 7);
  return r.finish({
    erc20(at, transferTopic, Address(), owner, 10),
    erc20(at, approvalTopic, owner, spender, 7),
    erc20(at, transferTopic, owner, recipient, 4),
    erc20(at, transferTopic, owner, Address(), 3),
  });
}

Transcript mintableScenario(int reloadAt) {
  const Address at = addr(0xc2);
  Runner r("abiMintable", reloadAt, loader<ERC20Mintable>());
  r.fx.install(std::make_unique<ERC20Mintable>("Mintable", "MNT", uint8_t(6), at, creator, uint64_t(8080)));
  r.subject = at;
  r.checkpoint();
  CHECK(r.view(owner, at, in("8da5cb5b")) == a(owner));                                  // owner()
  CHECK(r.ok(owner, at, in("40c10f19", {a(owner), u(1000)})).empty());                   // mint
  r.fails(spender, at, in("40c10f19", {a(spender), u(1)}));                              // mint by non-owner
  CHECK(r.ok(owner, at, in("095ea7b3", {a(spender), u(300)})) == b(true));
  r.checkpoint();
  CHECK(r.ok(spender, at, in("23b872dd", {a(owner), a(recipient), u(200)})) == b(true));
  CHECK(r.view(owner, at, in("dd62ed3e", {a(owner), a(spender)})) == u(100));
  CHECK(r.ok(recipient, at, in("42966c68", {u(50)})).empty());                           // burn(50)
  r.fails(recipient, at, in("42966c68", {u(1000)}));
  CHECK(r.ok(owner, at, in("a9059cbb", {a(spender), u(10)})) == b(true));
  r.checkpoint();
  CHECK(r.ok(owner, at, in("1036e0a8")).empty());                                        // onlyOwner()
  CHECK(r.ok(owner, at, in("f2fde38b", {a(spender)})).empty());                          // transferOwnership
  CHECK(r.view(owner, at, in("8da5cb5b")) == a(spender));
  r.fails(owner, at, in("1036e0a8"));
  CHECK(r.ok(spender, at, in("40c10f19", {a(recipient), u(5)})).empty());
#ifndef BUILD_TESTNET
  CHECK(r.ok(owner, at, in("7045ef03")).empty());                                        // addall()
#else
  r.fails(owner, at, in("7045ef03"));                                                    // not registered in TestnetV1
#endif
  CHECK(r.view(owner, at, in("18160ddd")) == u(955));
  CHECK(r.view(owner, at, in("70a08231", {a(owner)})) == u(790));
  CHECK(r.view(owner, at, in("70a08231", {a(recipient)})) == u(155));
  CHECK(r.view(owner, at, in("70a08231", {a(spender)})) == u(10));
  CHECK(r.view(owner, at, in("313ce567")) == u(6));
  CHECK(r.view(owner, at, in("06fdde03")) == str("Mintable"));
  CHECK(r.view(owner, at, in("95d89b41")) == str("MNT"));
  CHECK(r.ok(spender, at, in("715018a6")).empty());                                      // renounceOwnership
  CHECK(r.view(owner, at, in("8da5cb5b")) == a(Address()));
  return r.finish({
    erc20(at, transferTopic, Address(), owner, 1000),
    erc20(at, approvalTopic, owner, spender, 300),
    erc20(at, transferTopic, owner, recipient, 200),
    erc20(at, transferTopic, recipient, Address(), 50),
    erc20(at, transferTopic, owner, spender, 10),
    logOf(at, ownershipTopic, {a(owner), a(spender)}),
    erc20(at, transferTopic, Address(), recipient, 5),
    logOf(at, ownershipTopic, {a(spender), a(Address())}),
  });
}

Transcript pairScenario(int reloadAt) {
  const Address tokenA = addr(0xb1), tokenB = addr(0xb2), factory = addr(0xb3);
  Runner r("abiPair", reloadAt, loader<DEXV2Pair>());
  r.fx.install(std::make_unique<ERC20>("TokenA", "TKA", uint8_t(18), uint256_t(startBalance), tokenA, owner, uint64_t(8080)));
  r.fx.install(std::make_unique<ERC20>("TokenB", "TKB", uint8_t(18), uint256_t(startBalance), tokenB, owner, uint64_t(8080)));
  r.fx.install(std::make_unique<DEXV2Factory>(owner, factory, owner, uint64_t(8080)));
  // Native creation goes through the ContractManager protocol contract, which
  // this direct harness does not install. The pair is built exactly as the
  // factory would build it (creator = factory) and initialized by the factory
  // address through ordinary encoded dispatch.
  const Address pair = addr(0xb4);
  r.fx.install(std::make_unique<DEXV2Pair>(pair, factory, uint64_t(8080)));
  r.subject = pair;
  r.fails(owner, pair, in("485cc955", {a(tokenA), a(tokenB)}));                           // initialize: not factory
  CHECK(r.ok(factory, pair, in("485cc955", {a(tokenA), a(tokenB)})).empty());             // initialize
  r.checkpoint();
  CHECK(r.view(owner, pair, in("c45a0155")) == a(factory));
  CHECK(r.view(owner, pair, in("0dfe1681")) == a(tokenA));
  CHECK(r.view(owner, pair, in("d21220a7")) == a(tokenB));
  r.fails(owner, pair, in("485cc955", {a(tokenA), a(tokenB)}));                           // still not factory
  CHECK(r.ok(owner, tokenA, in("a9059cbb", {a(pair), u(10000)})) == b(true));
  CHECK(r.ok(owner, tokenB, in("a9059cbb", {a(pair), u(40000)})) == b(true));
  CHECK(r.ok(owner, pair, in("6a627842", {a(owner)})) == u(19000));                       // mint(address)
  CHECK(r.view(owner, pair, in("0902f1ac")) == cat({u(10000), u(40000), u(0)}));
  r.checkpoint();
  CHECK(r.ok(owner, pair, in("a9059cbb", {a(pair), u(5000)})) == b(true));                // inherited transfer
  CHECK(r.ok(owner, pair, in("89afcb44", {a(owner)})) == cat({u(2500), u(10000)}));       // burn(address)
  r.checkpoint();
  CHECK(r.ok(owner, tokenA, in("a9059cbb", {a(pair), u(1000)})) == b(true));
  r.fails(owner, pair, in("6d9a640a", {u(0), u(3521), a(recipient)}));                     // K
  r.fails(owner, pair, in("6d9a640a", {u(0), u(0), a(recipient)}));
  CHECK(r.ok(owner, pair, in("6d9a640a", {u(0), u(3520), a(recipient)})).empty());        // swap
  CHECK(r.view(owner, pair, in("0902f1ac")) == cat({u(8500), u(26480), u(0)}));
  CHECK(r.ok(owner, tokenB, in("a9059cbb", {a(pair), u(20)})) == b(true));
  CHECK(r.ok(owner, pair, in("bc25cf77", {a(recipient)})).empty());                       // skim
  CHECK(r.ok(owner, pair, in("fff6cae9")).empty());                                       // sync
  CHECK(r.view(owner, pair, in("0902f1ac")) == cat({u(8500), u(26480), u(0)}));
  CHECK(r.ok(owner, pair, in("095ea7b3", {a(spender), u(9)})) == b(true));                // inherited approve
  CHECK(r.view(owner, pair, in("dd62ed3e", {a(owner), a(spender)})) == u(9));
  CHECK(r.view(owner, pair, in("18160ddd")) == u(15000));
  CHECK(r.view(owner, pair, in("70a08231", {a(owner)})) == u(14000));
  CHECK(r.view(owner, pair, in("70a08231", {a(Address())})) == u(1000));
  CHECK(r.view(owner, pair, in("70a08231", {a(pair)})) == u(0));
  CHECK(r.view(owner, pair, in("06fdde03")) == str("DEX V2"));
  CHECK(r.view(owner, pair, in("95d89b41")) == str("DEX-V2"));
  CHECK(r.view(owner, pair, in("313ce567")) == u(18));
  CHECK(r.view(owner, pair, in("7464fc3d")) == u(0));
  CHECK(r.view(owner, pair, in("5909c0d5")) == u(0));
  CHECK(r.view(owner, pair, in("5a3d5493")) == u(0));
  CHECK(r.view(owner, tokenB, in("70a08231", {a(recipient)})) == u(3540));
  CHECK(r.view(owner, tokenA, in("70a08231", {a(pair)})) == u(8500));
  CHECK(r.view(owner, tokenB, in("70a08231", {a(pair)})) == u(26480));
  return r.finish({
    erc20(tokenA, transferTopic, owner, pair, 10000),
    erc20(tokenB, transferTopic, owner, pair, 40000),
    erc20(pair, transferTopic, owner, pair, 5000),
    erc20(pair, transferTopic, pair, Address(), 5000),
    erc20(tokenA, transferTopic, pair, owner, 2500),
    erc20(tokenB, transferTopic, pair, owner, 10000),
    erc20(tokenA, transferTopic, owner, pair, 1000),
    erc20(tokenB, transferTopic, pair, recipient, 3520),
    erc20(tokenB, transferTopic, owner, pair, 20),
    erc20(tokenB, transferTopic, pair, recipient, 20),
    erc20(pair, approvalTopic, owner, spender, 9),
  });
}

Bytes safeTransferWithData(const Address& from, const Address& to, const uint256_t& id) {
  Bytes data(32, 0);
  data[0] = 0x01;
  return in("b88d4fde", {a(from), a(to), u(id), u(0x80), u(1), data});
}

Transcript erc721TestScenario(int reloadAt) {
  const Address at = addr(0xc4);
  Runner r("abiERC721Test", reloadAt, loader<ERC721Test>());
  r.fx.install(std::make_unique<ERC721Test>("Test", "TST", uint64_t(3), at, creator, uint64_t(8080)));
  r.subject = at;
  r.checkpoint();
  for (int i = 0; i < 3; ++i) CHECK(r.ok(spender, at, in("6a627842", {a(owner)})).empty()); // mint(address)
  r.fails(spender, at, in("6a627842", {a(owner)}));                                          // max tokens
  r.checkpoint();
  CHECK(r.ok(owner, at, in("095ea7b3", {a(spender), u(0)})).empty());
  CHECK(r.ok(owner, at, in("a22cb465", {a(operatorAddress), b(true)})).empty());
  CHECK(r.ok(spender, at, in("23b872dd", {a(owner), a(recipient), u(0)})).empty());
  CHECK(r.view(owner, at, in("081812fc", {u(0)})) == a(Address()));
  r.checkpoint();
  CHECK(r.ok(operatorAddress, at, in("42842e0e", {a(owner), a(recipient), u(1)})).empty());
  CHECK(r.ok(owner, at, safeTransferWithData(owner, recipient, 2)).empty());
  r.fails(spender, at, in("23b872dd", {a(recipient), a(spender), u(0)}));
  CHECK(r.ok(recipient, at, in("42966c68", {u(2)})).empty());                               // burn(2)
  r.fails(operatorAddress, at, in("42966c68", {u(0)}));
  CHECK(r.view(owner, at, in("70a08231", {a(recipient)})) == u(2));
  CHECK(r.view(owner, at, in("70a08231", {a(owner)})) == u(0));
  CHECK(r.view(owner, at, in("6352211e", {u(0)})) == a(recipient));
  CHECK(r.view(owner, at, in("6352211e", {u(1)})) == a(recipient));
  CHECK(r.view(owner, at, in("98bdf6f5")) == u(3));
  CHECK(r.view(owner, at, in("18160ddd")) == u(2));
  CHECK(r.view(owner, at, in("e8315742")) == u(3));
  CHECK(r.view(owner, at, in("c87b56dd", {u(1)})) == str("1"));
  CHECK(r.view(owner, at, in("e985e9c5", {a(owner), a(operatorAddress)})) == b(true));
  CHECK(r.view(owner, at, in("e985e9c5", {a(recipient), a(operatorAddress)})) == b(false));
  CHECK(r.view(owner, at, in("06fdde03")) == str("Test"));
  CHECK(r.view(owner, at, in("95d89b41")) == str("TST"));
  return r.finish({
    erc721(at, transferTopic, Address(), owner, 0),
    erc721(at, transferTopic, Address(), owner, 1),
    erc721(at, transferTopic, Address(), owner, 2),
    erc721(at, approvalTopic, owner, spender, 0),
    logOf(at, approvalForAllTopic, {a(owner), a(operatorAddress)}, b(true)),
    erc721(at, transferTopic, owner, recipient, 0),
    erc721(at, transferTopic, owner, recipient, 1),
    erc721(at, transferTopic, owner, recipient, 2),
    erc721(at, transferTopic, recipient, Address(), 2),
  });
}

Transcript uriStorageScenario(int reloadAt) {
  const Address at = addr(0xc5);
  Runner r("abiURIStorage", reloadAt, loader<ERC721URIStorage>());
  r.fx.install(std::make_unique<ERC721URIStorage>("URI", "URI5", at, creator, uint64_t(8080)));
  r.subject = at;
  r.checkpoint();
  r.fails(owner, at, in("c87b56dd", {u(0)}), 0, true);                                       // not minted
  CHECK(r.view(owner, at, cat({Hex::toBytes("01ffc9a7"), Hex::toBytes("49064906"), Bytes(28, 0)})) == b(true));
  // No public mint exists: seed through the genuine type's protected mint_ and
  // setTokenURI_, committed with an ordinary name() call.
  CHECK(r.seeded(owner, at, in("06fdde03"), [&](ContractHost& host) {
    auto& token = dynamic_cast<ERC721URIStorage&>(*r.fx.contracts.at(at));
    token.withHost(&host, [&]() {
      (token.*reveal(MintTag{}))(owner, uint256_t(0));
      (token.*reveal(MintTag{}))(owner, uint256_t(1));
      (token.*reveal(URITag{}))(uint256_t(1), "ipfs://one");
    });
  }) == str("URI"));
  r.checkpoint();
  CHECK(r.view(owner, at, in("c87b56dd", {u(0)})) == str(""));
  CHECK(r.view(owner, at, in("c87b56dd", {u(1)})) == str("ipfs://one"));
  CHECK(r.ok(owner, at, in("095ea7b3", {a(spender), u(1)})).empty());
  CHECK(r.ok(spender, at, in("23b872dd", {a(owner), a(recipient), u(1)})).empty());
  r.checkpoint();
  CHECK(r.view(owner, at, in("c87b56dd", {u(1)})) == str("ipfs://one"));
  CHECK(r.ok(recipient, at, in("a22cb465", {a(operatorAddress), b(true)})).empty());
  CHECK(r.ok(operatorAddress, at, in("42842e0e", {a(recipient), a(owner), u(1)})).empty());
  CHECK(r.view(owner, at, in("6352211e", {u(1)})) == a(owner));
  CHECK(r.view(owner, at, in("70a08231", {a(owner)})) == u(2));
  CHECK(r.view(owner, at, in("70a08231", {a(recipient)})) == u(0));
  CHECK(r.view(owner, at, in("e985e9c5", {a(recipient), a(operatorAddress)})) == b(true));
  CHECK(r.view(owner, at, in("081812fc", {u(1)})) == a(Address()));
  CHECK(r.view(owner, at, in("95d89b41")) == str("URI5"));
  return r.finish({
    erc721(at, transferTopic, Address(), owner, 0),
    erc721(at, transferTopic, Address(), owner, 1),
    erc721(at, approvalTopic, owner, spender, 1),
    erc721(at, transferTopic, owner, recipient, 1),
    logOf(at, approvalForAllTopic, {a(recipient), a(operatorAddress)}, b(true)),
    erc721(at, transferTopic, recipient, owner, 1),
  });
}

void compareRuns(const char* label, Transcript (*scenario)(int)) {
  CAPTURE(label);
  const Transcript reference = scenario(-1);                 // never reloaded
  for (int reloadAt = 0; reloadAt < 3; ++reloadAt) {
    CAPTURE(reloadAt);
    const Transcript restored = scenario(reloadAt);
    CHECK(restored.steps == reference.steps);
    CHECK(static_cast<bool>(restored.logs == reference.logs));
  }
}

template<class T, class Tuple> struct InTuple;
template<class T, class... C> struct InTuple<T, std::tuple<C...>> : std::bool_constant<(std::is_same_v<T, C> || ...)> {};

} // namespace TNativeAbiMatrix

TEST_CASE("Every inherited and own method row agrees across name, encoded selector, member pointer, runtime dispatch and generated ABI on new and DB-loaded instances",
          "[regression][native-abi-matrix]") {
  using namespace TNativeAbiMatrix;
  matrixFor<NativeWrapper>("NativeWrapper");
  matrixFor<DEXV2Pair>("DEXV2Pair");
  matrixFor<ERC20Mintable>("ERC20Mintable");
  matrixFor<ERC721URIStorage>("ERC721URIStorage");
  matrixFor<ERC721Test>("ERC721Test");
}

TEST_CASE("Encoded inherited dispatch has literal effects and event topics on new and DB-restored instances",
          "[regression][native-abi-effects]") {
  using namespace TNativeAbiMatrix;
  compareRuns("NativeWrapper", nativeWrapperScenario);
  compareRuns("ERC20Mintable", mintableScenario);
  compareRuns("DEXV2Pair", pairScenario);
  compareRuns("ERC721Test", erc721TestScenario);
  compareRuns("ERC721URIStorage", uriStorageScenario);
}

TEST_CASE("Registry variant membership and creation ABI of the five native types tested here",
          "[regression][native-abi-registry]") {
  using namespace TNativeAbiMatrix;
  // Order: NativeWrapper, DEXV2Pair, ERC20Mintable, ERC721Test, ERC721URIStorage.
#if defined(BDK_NATIVE_RELEASE_V1)
  const std::string variant = "ReleaseV1";
  const std::array<bool, 5> creation{true, true, true, false, false};
  const std::array<bool, 5> persisted{true, true, true, true, false};
#elif defined(BUILD_TESTNET)
  const std::string variant = "TestnetV1";
  const std::array<bool, 5> creation{true, true, true, false, true};
  const std::array<bool, 5> persisted{true, true, true, false, true};
#else
  const std::string variant = "WorkloadV1";
  const std::array<bool, 5> creation{true, true, true, true, false};
  const std::array<bool, 5> persisted{true, true, true, true, false};
#endif
  CAPTURE(variant);
  const std::array<bool, 5> actualCreation{
    InTuple<NativeWrapper, ContractTypes>::value, InTuple<DEXV2Pair, ContractTypes>::value,
    InTuple<ERC20Mintable, ContractTypes>::value, InTuple<ERC721Test, ContractTypes>::value,
    InTuple<ERC721URIStorage, ContractTypes>::value};
  const std::array<bool, 5> actualPersisted{
    InTuple<NativeWrapper, PersistedContractTypes>::value, InTuple<DEXV2Pair, PersistedContractTypes>::value,
    InTuple<ERC20Mintable, PersistedContractTypes>::value, InTuple<ERC721Test, PersistedContractTypes>::value,
    InTuple<ERC721URIStorage, PersistedContractTypes>::value};
  CHECK(actualCreation == creation);
  CHECK(actualPersisted == persisted);

  JsonAbi::registerContracts<ContractTypes>();
  json constructors = json::array();
  JsonAbi::getConstructorsABI<ContractTypes, 0>(constructors);
  const std::array<std::pair<const char*, const char*>, 5> expected{{
    {"createNewNativeWrapperContract", "string,string,uint8"},
    {"createNewDEXV2PairContract", ""},
    {"createNewERC20MintableContract", "string,string,uint8"},
    {"createNewERC721TestContract", "string,string,uint64"},
    {"createNewERC721URIStorageContract", "string,string"},
  }};
  for (size_t i = 0; i < expected.size(); ++i) {
    CAPTURE(expected[i].first);
    size_t found = 0;
    for (const auto& entry : constructors) {
      if (entry.at("name") != expected[i].first) continue;
      ++found;
      std::string inputs;
      for (const auto& input : entry.at("inputs")) { if (!inputs.empty()) inputs += ","; inputs += abiType(input); }
      CHECK(inputs == expected[i].second);
      CHECK(entry.at("stateMutability") == "nonpayable");
      CHECK(entry.at("outputs").empty());
    }
    CHECK(found == (creation[i] ? 1u : 0u));
  }
}
