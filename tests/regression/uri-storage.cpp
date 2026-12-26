// SPDX-License-Identifier: MIT
//
// ERC721URIStorage.
//
// tokenURI has a per-word gas charge that no earlier test had
// executed above the last legacy height. From the first height after it a call
// pays 2100 gas for every started 32-byte word of the returned URI, at least
// one word, on top of the flat entry; one gas less runs out. Checked directly,
// from a native caller and from an EVM caller.
//
// After a load from the database the undo journal of the URI map said
// "absent" for every loaded URI, so the first failed or simulated transaction
// at a legacy height erased them. The loaded values are now the baseline. A
// contract that was never reloaded keeps its earlier results, pinned below.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/templates/standards/erc721uristorage.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace uri_storage {

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
// Written out from the protocol, not read from production helpers.
constexpr uint64_t kBase = 21'000;
constexpr uint64_t kNativeCall = 1'000;
constexpr uint64_t kWord = 2'100;
constexpr uint64_t kGas = 10'000'000;

Address at(uint8_t last) {
  Bytes raw(20, 0);
  raw[18] = 0xe5;
  raw[19] = last;
  return Address(raw);
}

const Address kSender = at(1);
const Address kNft = at(2);
const Address kCaller = at(3);
const Address kEvmCall = at(4);
const Address kEvmStatic = at(5);
const Address kBasedNft = at(6);

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

uint64_t wordsOf(std::size_t length) { return length == 0 ? 1 : (length + 31) / 32; }

// ERC721URIStorage has no public setter; this one adds only setters.
class StoredUri final : public ERC721URIStorage {
  public:
    std::string base;

    StoredUri(const std::string& baseUri, const Address& address, const Address& owner, uint64_t chainId)
      : DynamicContract("StoredUri", address, owner, chainId),
        ERC721("StoredUri", "Test", "TST", address, owner, chainId),
        ERC721URIStorage("StoredUri", "Test", "TST", address, owner, chainId), base(baseUri) { registerSetters(); }

    StoredUri(const Address& address, const DB& db)
      : DynamicContract(address, db), ERC721(address, db), ERC721URIStorage(address, db) { registerSetters(); }

    void createToken(const uint256_t& id) { (void)ERC721::update_(getCaller(), id, Address{}); }
    void setURI(const uint256_t& id, const std::string& uri) { setTokenURI_(id, uri); }
    void noop() {}

  protected:
    std::string baseURI_() const override { return base; }

  private:
    void registerSetters() {
      registerMemberFunctions(
        std::make_tuple("createToken", &StoredUri::createToken, FunctionTypes::NonPayable, this),
        std::make_tuple("setURI", &StoredUri::setURI, FunctionTypes::NonPayable, this),
        std::make_tuple("noop", &StoredUri::noop, FunctionTypes::NonPayable, this));
    }
};

class StoredUriCaller final : public DynamicContract {
  public:
    StoredUriCaller(const Address& address, const Address& owner, uint64_t chainId)
      : DynamicContract("StoredUriCaller", address, owner, chainId) {
      registerMemberFunctions(std::make_tuple("read", &StoredUriCaller::read, FunctionTypes::View, this));
    }
    std::string read(const Address& nft, const uint256_t& id) const {
      return callContractViewFunction(nft, &ERC721::tokenURI, id);
    }
};

// calldata: target word, child gas word, child input. Forwards the input with
// CALL / STATICCALL and returns (or reverts with) the child's output.
const Bytes kCallProxy = Hex::toBytes("604036038060405f375f5f825f5f5f35602035f13d5f5f3e3d5f82601f57fd5bf3");
const Bytes kStaticProxy = Hex::toBytes("604036038060405f375f5f825f5f35602035fa3d5f5f3e3d5f82601e57fd5bf3");

struct Result {
  std::optional<std::string> error;
  uint64_t used = 0;
  Bytes output;
};

uint64_t nextWorld() {
  static uint64_t sequence = 0;
  return ++sequence;
}

struct World {
  const std::string path;
  const Options options;
  Blockchain chain;
  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  int64_t height = kLegacy;
  int reloads = 0;

  explicit World(const std::string& name)
    : path(SDKTestSuite::createTestDumpPath(name + std::to_string(nextWorld()))),
      options(SDKTestSuite::getOptionsForTest(path)), chain(options, path) {
    accounts.emplace(kSender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    native(kNft, std::make_unique<StoredUri>("", kNft, kSender, options.getChainID()));
    native(kBasedNft, std::make_unique<StoredUri>("ipfs://collection/", kBasedNft, kSender, options.getChainID()));
    native(kCaller, std::make_unique<StoredUriCaller>(kCaller, kSender, options.getChainID()));
    evm(kEvmCall, kCallProxy);
    evm(kEvmStatic, kStaticProxy);
  }

  void native(const Address& where, std::unique_ptr<BaseContract> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(where, std::move(account));
    contracts.emplace(where, std::move(contract));
  }

  void evm(const Address& where, const Bytes& runtime) {
    auto shared = std::make_shared<Bytes>(runtime);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    account->contractType = ContractType::EVM;
    accounts.emplace(where, std::move(account));
    code.emplace(Utils::sha3(*shared), shared);
  }

  // One message. A body error always finalizes as Failure.
  Result run(const Address& to, const Bytes& input,
             ContractHost::Outcome outcome = ContractHost::Outcome::Success, uint64_t budget = kGas) {
    auto ctx = ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(kSender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    const bool simulation = outcome == ContractHost::Outcome::DiscardSimulation;
    ContractHost host(vm.get(), chain.storage(), Hash{}, ctx,
                      simulation ? ContractHost::ExecutionMode::Simulation
                                 : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(budget);
    Result result;
    try {
      result.output = host.stage(EncodedCallMessage(kSender, to, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      result.error = std::string(failure.what());
    }
    result.used = budget - static_cast<uint64_t>(gas);
    host.finalize(result.error && !simulation ? ContractHost::Outcome::Failure : outcome);
    return result;
  }

  Result ok(const Address& to, const Bytes& input) {
    auto result = run(to, input);
    INFO("body error: " << result.error.value_or(std::string()));
    REQUIRE_FALSE(result.error.has_value());
    return result;
  }

  void mint(const Address& nft, uint64_t id) { ok(nft, call("createToken(uint256)", uint256_t(id))); }
  void set(const Address& nft, uint64_t id, const std::string& uri) {
    ok(nft, call("setURI(uint256,string)", uint256_t(id), uri));
  }

  StoredUri& nft(const Address& where = kNft) { return dynamic_cast<StoredUri&>(*contracts.at(where)); }
  // Outside any transaction: a plain read of the committed value.
  std::string uri(uint64_t id) { return nft().tokenURI(uint256_t(id)); }

  std::map<Bytes, Bytes> rows() {
    std::map<Bytes, Bytes> out;
    for (const auto& put : nft().dump().getPuts()) out.insert_or_assign(put.key, put.value);
    return out;
  }

  void reload() {
    DB db(path + "/nft-" + std::to_string(++reloads));
    REQUIRE(db.putBatch(nft().dump()));
    contracts.at(kNft) = std::make_unique<StoredUri>(kNft, db);
  }
};

std::string decoded(const Bytes& output) { return std::get<0>(ABI::Decoder::decodeData<std::string>(output)); }

Bytes viaEvm(const Address& target, uint64_t childGas, const Bytes& input) {
  Bytes data = ABI::Encoder::encodeData(target, uint256_t(childGas));
  Utils::appendBytes(data, input);
  return data;
}

} // namespace uri_storage

TEST_CASE("tokenURI pays exactly one word charge per started word from the first post-legacy height",
          "[regression][uri][uri-gas]") {
  using namespace uri_storage;
  World world("uriGas");
  const Bytes read = call("tokenURI(uint256)", uint256_t(7));
  const Bytes readBy = call("read(address,uint256)", kNft, uint256_t(7));
  world.mint(kNft, 7);
  for (const std::size_t length : {std::size_t(0), std::size_t(1), std::size_t(31), std::size_t(32), std::size_t(33),
                                   std::size_t(64), std::size_t(1'000), std::size_t(40'000)}) {
    CAPTURE(length);
    const std::string uri(length, 'u');
    const uint64_t charge = wordsOf(length) * kWord;
    const uint64_t child = kNativeCall + charge;
    world.height = kLegacy;
    world.set(kNft, 7, uri);

    // Last legacy height: flat entry, whatever the length.
    const auto flat = world.ok(kNft, read);
    CHECK(flat.used == kBase + kNativeCall);
    CHECK(decoded(flat.output) == uri);
    CHECK(world.ok(kCaller, readBy).used == kBase + 2 * kNativeCall);
    const auto evmFlat = world.ok(kEvmCall, viaEvm(kNft, kNativeCall, read));
    const auto staticFlat = world.ok(kEvmStatic, viaEvm(kNft, kNativeCall, read));

    world.height = kActive;
    SECTION("direct, length " + std::to_string(length)) {
      const auto paid = world.ok(kNft, read);
      CHECK(paid.used == kBase + kNativeCall + charge);
      CHECK(paid.output == flat.output);
      const auto exact = world.run(kNft, read, ContractHost::Outcome::Success, kBase + child);
      CHECK_FALSE(exact.error.has_value());
      CHECK(exact.used == kBase + child);
      const auto under = world.run(kNft, read, ContractHost::Outcome::Success, kBase + child - 1);
      CHECK(under.error.has_value());
      CHECK(under.used == kBase + child - 1);
      CHECK(under.output.empty());
    }
    SECTION("from a native contract, length " + std::to_string(length)) {
      const auto paid = world.ok(kCaller, readBy);
      CHECK(paid.used == kBase + kNativeCall + child);
      CHECK(decoded(paid.output) == uri);
      const auto exact = world.run(kCaller, readBy, ContractHost::Outcome::Success, kBase + kNativeCall + child);
      CHECK_FALSE(exact.error.has_value());
      const auto under = world.run(kCaller, readBy, ContractHost::Outcome::Success, kBase + kNativeCall + child - 1);
      CHECK(under.error.has_value());
      CHECK(under.used == kBase + kNativeCall + child - 1);
    }
    SECTION("from an EVM contract, length " + std::to_string(length)) {
      for (const auto& [proxy, legacy] : {std::pair{kEvmCall, evmFlat}, std::pair{kEvmStatic, staticFlat}}) {
        CAPTURE(proxy.hex().get());
        const auto paid = world.ok(proxy, viaEvm(kNft, child, read));
        // The child gas word can cost other calldata, but nothing else differs:
        // stage() charges no calldata intrinsic. Above the last legacy height the
        // first CALL/STATICCALL to kNft is also cold (EIP-2929): 2,600 - 100.
        constexpr uint64_t coldTarget = 2'600 - 100;
        CHECK(paid.used == legacy.used + charge + coldTarget);
        CHECK(paid.output == legacy.output);
        CHECK(decoded(paid.output) == uri);
        // One gas less in the child frame: the whole transaction body fails.
        const auto under = world.run(proxy, viaEvm(kNft, child - 1, read));
        CHECK(under.error.has_value());
      }
    }
    CHECK(world.uri(7) == uri);
  }
}

TEST_CASE("tokenURI with a base URI pays for the joined string once",
          "[regression][uri][uri-gas]") {
  using namespace uri_storage;
  World world("uriBase");
  const std::string base = "ipfs://collection/"; // 18 bytes
  world.mint(kBasedNft, 7);
  world.mint(kBasedNft, 8);
  world.set(kBasedNft, 7, std::string(47, 'm')); // 65 bytes joined: 3 words
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    world.height = height;
    const uint64_t flat = kBase + kNativeCall;
    const auto joined = world.ok(kBasedNft, call("tokenURI(uint256)", uint256_t(7)));
    CHECK(decoded(joined.output) == base + std::string(47, 'm'));
    CHECK(joined.used == flat + (height == kActive ? 3 * kWord : 0));
    // No stored URI: base + token id, paid once by the ERC721 fallback.
    const auto fallback = world.ok(kBasedNft, call("tokenURI(uint256)", uint256_t(8)));
    CHECK(decoded(fallback.output) == base + "8");
    CHECK(fallback.used == flat + (height == kActive ? 1 * kWord : 0));
  }
  // A token that does not exist fails before any word is paid.
  const auto missing = world.run(kBasedNft, call("tokenURI(uint256)", uint256_t(9)));
  CHECK(missing.error.has_value());
  CHECK(missing.used == kBase + kNativeCall);
}

TEST_CASE("A URI loaded from the database survives the first discarded transaction at a legacy height",
          "[regression][uri][uri-load]") {
  using namespace uri_storage;
  const int64_t height = GENERATE(kLegacy - 1, kLegacy, kActive);
  CAPTURE(height);
  World world("uriLoad");
  world.height = std::min(height, kLegacy);
  world.mint(kNft, 7);
  world.mint(kNft, 8);
  world.set(kNft, 7, "uri:seven");
  world.set(kNft, 8, "uri:eight");
  const auto persisted = world.rows();
  world.reload();
  world.height = height;
  REQUIRE(world.uri(7) == "uri:seven");
  REQUIRE(world.uri(8) == "uri:eight");

  const Bytes write = call("setURI(uint256,string)", uint256_t(7), std::string("uri:discarded"));
  SECTION("failed transaction that writes the URI") { (void)world.run(kNft, write, ContractHost::Outcome::Failure); }
  SECTION("failed transaction that touches no URI") {
    (void)world.run(kNft, call("noop()"), ContractHost::Outcome::Failure);
  }
  SECTION("failed transaction of another contract") {
    (void)world.run(kBasedNft, call("noop()"), ContractHost::Outcome::Failure);
  }
  SECTION("simulation, as in eth_call") {
    (void)world.run(kNft, call("noop()"), ContractHost::Outcome::DiscardSimulation);
  }
  SECTION("two discarded transactions") {
    (void)world.run(kNft, write, ContractHost::Outcome::DiscardSimulation);
    (void)world.run(kNft, write, ContractHost::Outcome::Failure);
  }
  CHECK(world.uri(7) == "uri:seven");
  CHECK(world.uri(8) == "uri:eight");
  CHECK(static_cast<bool>(world.rows() == persisted));

  // The loaded contract still commits and rolls back normally afterwards.
  world.set(kNft, 7, "uri:new");
  (void)world.run(kNft, write, ContractHost::Outcome::Failure);
  CHECK(world.uri(7) == "uri:new");
  CHECK(world.uri(8) == "uri:eight");
}

// Not affected by the change to loaded URIs: it never loads from the
// database, and the change is only in the database constructor.
TEST_CASE("A URI contract that was never reloaded keeps its earlier legacy results",
          "[regression][uri][uri-never-restarted]") {
  using namespace uri_storage;
  World world("uriLive");
  const Bytes write = call("setURI(uint256,string)", uint256_t(7), std::string("uri:discarded"));
  world.mint(kNft, 7);
  world.set(kNft, 7, "uri:seven");
  SECTION("a successful transaction before the discarded one") {
    world.ok(kNft, call("noop()"));
    (void)world.run(kNft, write, ContractHost::Outcome::Failure);
    CHECK(world.uri(7) == "uri:seven");
  }
  SECTION("the discarded transaction directly after the first write") {
    // Existing legacy behaviour, not changed here: the first write itself left
    // the "absent" record, so the next discarded transaction erases the URI.
    (void)world.run(kNft, write, ContractHost::Outcome::Failure);
    std::cout << "URI storage never-restarted, discard directly after first write: uri='" << world.uri(7) << "'" << std::endl;
    CHECK(world.uri(7) == "");
  }
  SECTION("the same at the first post-legacy height") {
    world.height = kActive;
    (void)world.run(kNft, write, ContractHost::Outcome::Failure);
    CHECK(world.uri(7) == "uri:seven");
  }
}
