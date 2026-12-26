// SPDX-License-Identifier: MIT
//
// The live testnet has a Pebble contract
// saved by commit ddf8cf31, so Pebble must keep loading and working.
//
// This file checks, in the default build and in the BUILD_TESTNET build:
//   * persistence: rows written out literally in the ddf8cf31 format load, all
//     getters report them, dump() gives the same rows back, and minting plus a
//     reload continue from them;
//   * behaviour from the first height after ContractActivation::lastLegacyHeight:
//     a zero rarity seed is refused (and a stored one can be repaired), an
//     undeclared rarity value reverts, map writes hand out no alias, and
//     tokenURI pays per returned word. The previous results stay pinned at
//     lastLegacyHeight (except the seed, whose old result was a crash);
//   * token ids at or above 2^64 revert at every height;
//   * rollback of every Pebble write (failed and discarded transactions,
//     failed child calls) for created and loaded instances;
//   * minting effects and who may mint, including the BUILD_TESTNET rule that
//     minting is open up to block 2200 only;
//   * the generated ABI equals the runtime dispatch table;
//   * every base class subobject of Pebble is aligned as its type requires
//     (before, GCC16 builds had destructor failures and UBSan alignment errors.
//     The misalignment came from bases at 8 modulo 16).

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/pebble.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "utils/jsonabi.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

namespace pebble_contract {

// Test-only access to production members ([temp.spec] waives access checks).
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
using RarityMap = SafeUnorderedMap<uint64_t, Pebble::Rarity>;
using MinterMap = SafeUnorderedMap<Address, bool>;
struct PebbleRarities { friend auto memberOf(PebbleRarities); };
template struct Steal<PebbleRarities, &Pebble::tokenRarity_>;
struct PebbleMinters { friend auto memberOf(PebbleMinters); };
template struct Steal<PebbleMinters, &Pebble::minters_>;
struct RarityScoped { friend auto memberOf(RarityScoped); };
template struct Steal<RarityScoped, &RarityMap::scoped_>;
struct MinterScoped { friend auto memberOf(MinterScoped); };
template struct Steal<MinterScoped, &MinterMap::scoped_>;
struct Dispatch { friend auto memberOf(Dispatch); };
template struct Steal<Dispatch, &DynamicContract::evmFunctions_>;

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kChain = 1;

const std::string kPebbleHex  = "00000000000000000000000000000000000be001";
const std::string kCreatorHex = "c2f2ba5051975004171e6d4781eeda927e884024"; // the only creator BUILD_TESTNET accepts
const std::string kOwnerHex   = "00000000000000000000000000000000000be002";
const std::string kAuthHex    = "00000000000000000000000000000000000be003";
const std::string kMinterHex  = "00000000000000000000000000000000000be004";
const std::string kExMinterHex = "00000000000000000000000000000000000be005";
const std::string kAliceHex   = "00000000000000000000000000000000000be006";
const std::string kBobHex     = "00000000000000000000000000000000000be007";
const std::string kCarolHex   = "00000000000000000000000000000000000be008";
const std::string kDaveHex    = "00000000000000000000000000000000000be009";
const std::string kZeroHex    = "0000000000000000000000000000000000000000";

// BUILD_TESTNET lets anyone mint up to block 2200.
constexpr bool publicMint([[maybe_unused]] int64_t height) {
#ifdef BUILD_TESTNET
  return height <= 2200;
#else
  return false;
#endif
}

Address addr(const std::string& hex) { return Address(Hex::toBytes(hex)); }

const Address kPebble = addr(kPebbleHex);
const Address kCreator = addr(kCreatorHex);
const Address kOwner = addr(kOwnerHex);
const Address kAuth = addr(kAuthHex);
const Address kMinter = addr(kMinterHex);
const Address kExMinter = addr(kExMinterHex);
const Address kAlice = addr(kAliceHex);
const Address kBob = addr(kBobHex);
const Address kCarol = addr(kCarolHex);
const Address kDave = addr(kDaveHex);
const Address kStranger = addr("00000000000000000000000000000000000be00a");
const Address kProbe = addr("00000000000000000000000000000000000be00b");

const std::string kUriBase = "https://s3.amazonaws.com/com.applayer.pebble/";

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

template <typename T> T decode(const Bytes& output) {
  return std::get<0>(ABI::Decoder::decodeData<T>(output));
}

using Rows = std::map<std::string, std::string>; // hex key -> hex value

std::string word(const std::string& tail) { return std::string(64 - tail.size(), '0') + tail; }

// The rows Pebble::dump() of ddf8cf31 writes, transcribed from its source and
// not produced by any BDK encoder: contract prefix 0x0006 || address || field
// name || map key. ERC721 maps use minimal big-endian integers (token 0 has an
// empty key and a zero balance an empty value); tokenRarity_ keys are 32 bytes.
// ddf8cf31 computed operator approval rows but never added them to the batch,
// so its snapshots contain none.
//
// Token 0 Normal (Alice), 1 Gold (Dave -> Bob), 2 Diamond (Bob),
// 3 Normal (Dave -> Carol), 4 Gold (Alice, Carol approved).
Rows savedByUpstream() {
  const auto text = [](const std::string& value) { return Hex::fromBytes(StrConv::stringToBytes(value)).get(); };
  const std::string prefix = "0006" + kPebbleHex;
  Rows rows;
  const auto put = [&](const std::string& field, const std::string& key, const std::string& value) {
    rows.emplace(prefix + text(field) + key, value);
  };
  put("contractName_", "", "506562626c65");
  put("contractAddress_", "", kPebbleHex);
  put("contractCreator_", "", kCreatorHex);
  put("contractChainId_", "", "0000000000000001");
  put("name_", "", "506562626c65");
  put("symbol_", "", "50424c");
  put("owners_", "", kAliceHex);
  put("owners_", "01", kBobHex);
  put("owners_", "02", kBobHex);
  put("owners_", "03", kCarolHex);
  put("owners_", "04", kAliceHex);
  put("balances_", kAliceHex, "02");
  put("balances_", kBobHex, "02");
  put("balances_", kCarolHex, "01");
  put("balances_", kDaveHex, "");
  put("tokenApprovals_", "01", kZeroHex);
  put("tokenApprovals_", "03", kZeroHex);
  put("tokenApprovals_", "04", kCarolHex);
  put("owner_", "", kOwnerHex);
  put("maxSupply_", "", word("0186a0"));
  put("tokenIds_", "", word("05"));
  put("totalNormal_", "", "0000000000000002");
  put("totalGold_", "", "0000000000000002");
  put("totalDiamond_", "", "0000000000000001");
  put("raritySeed_", "", word("0f4240"));
  put("diamondRarity_", "", word("01"));
  put("goldRarity_", "", word("0a"));
  put("tokenRarity_", word("00"), "00");
  put("tokenRarity_", word("01"), "01");
  put("tokenRarity_", word("02"), "02");
  put("tokenRarity_", word("03"), "00");
  put("tokenRarity_", word("04"), "01");
  put("minters_", kMinterHex, "01");
  put("minters_", kExMinterHex, "00");
  put("authorizer_", "", kAuthHex);
  return rows;
}

std::string rowKey(const std::string& field) {
  return "0006" + kPebbleHex + Hex::fromBytes(StrConv::stringToBytes(field)).get();
}

Rows rowsOf(const Pebble& pebble) {
  Rows rows;
  for (const auto& put : pebble.dump().getPuts()) {
    rows[Hex::fromBytes(put.key).get()] = Hex::fromBytes(put.value).get();
  }
  return rows;
}

// ---------------------------------------------------------------------------
// Test-only native contract that drives Pebble through nested native frames.
class FailedChildProbe final : public DynamicContract {
  public:
    std::string observed;

    FailedChildProbe(const Address& self, const Address& creator, uint64_t chain)
      : DynamicContract("PebbleProbe", self, creator, chain) { registerContractFunctions(); }

    void scenario() {
      callContractFunction(kPebble, &Pebble::mintNFT, kDave, uint64_t(1));
      callContractFunction(kPebble, &Pebble::addMinter, kDave);
      const std::string before = view();
      try {
        callContractFunction(getContractAddress(), &FailedChildProbe::child);
      } catch (const std::exception&) {
        // The native failure poisons the root; the body observes state directly.
        // Map entries are restored here; scalars (supply, seed, authorizer)
        // are restored when the root, which can only fail now, is undone.
      }
      observed = (view() == before ? "restored:" : "CHANGED:") + view();
    }

    void child() {
      callContractFunction(kPebble, &Pebble::mintNFT, kDave, uint64_t(2));
      callContractFunction(kPebble, &Pebble::removeMinter, kDave);
      callContractFunction(kPebble, &Pebble::addMinter, kCarol);
      callContractFunction(kPebble, &Pebble::changeAuthorizer, kCarol);
      callContractFunction(kPebble, &Pebble::setRaritySeed, uint256_t(5));
      throw DynamicException("pebble child failure");
    }

  private:
    std::string view() const {
      const auto may = [&](const Address& who) {
        const auto& minters = std::as_const(pebble().*memberOf(PebbleMinters{}));
        const auto it = minters.find(who);
        return std::string(it == minters.cend() ? "-" : (it->second ? "yes" : "no"));
      };
      return pebble().getTokenRarity(uint256_t(0)) + ";" + pebble().getTokenRarity(uint256_t(1)) + ";" +
             may(kDave) + ";" + may(kCarol);
    }

    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("scenario", &FailedChildProbe::scenario, FunctionTypes::NonPayable, this),
        std::make_tuple("child", &FailedChildProbe::child, FunctionTypes::NonPayable, this));
    }

  public:
    const Pebble* target = nullptr;
    const Pebble& pebble() const { return *target; }
};

// ---------------------------------------------------------------------------
const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("pebbleStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "pebble-storage");
  return chain.storage();
}

// Fail: the body completes and the transaction is then finalized as a failure.
enum class Mode { Commit, Fail, Discard };

struct Outcome {
  std::optional<std::string> error;
  Bytes output;
  uint64_t gasUsed = 0;
  std::vector<Event> events;
};

uint64_t nextId() {
  static uint64_t sequence = 0;
  return ++sequence;
}

struct World {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType createFuncs;
  int64_t height;
  uint64_t randomness = 1;
  Pebble* pebble = nullptr;
  std::function<void()> beforeFinalize;

  explicit World(int64_t worldHeight) : height(worldHeight) {
    for (const auto& who : {kCreator, kOwner, kAuth, kMinter, kExMinter, kAlice, kBob, kCarol, kDave, kStranger}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t("1000000000000000000000"), uint64_t(0)));
    }
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()));
  }

  World(int64_t worldHeight, const Rows& rows) : World(worldHeight) { load(rows); }

  // A contract created by this code and given the same roles as the saved one.
  World(int64_t worldHeight, const Address& authorizer) : World(worldHeight) {
    pebble = &deploy(kPebble, std::make_unique<Pebble>(uint256_t(100000), kPebble, kCreator, kChain));
    commit(kCreator, call("transferOwnership(address)", kOwner));
    commit(kOwner, call("changeAuthorizer(address)", authorizer));
    commit(authorizer, call("addMinter(address)", kMinter));
    commit(authorizer, call("addMinter(address)", kExMinter));
    commit(authorizer, call("removeMinter(address)", kExMinter));
  }

  // The manager keeps references into this object, so it must never move.
  World(const World&) = delete;
  World& operator=(const World&) = delete;

  static World loaded(int64_t height, const Rows& rows) { return World(height, rows); }
  static World created(int64_t height, const Address& authorizer = kAuth) { return World(height, authorizer); }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.insert_or_assign(address, std::move(account));
    T& ref = *contract;
    contracts.insert_or_assign(address, std::move(contract));
    return ref;
  }

  void load(const Rows& rows) {
    const auto root = SDKTestSuite::createTestDumpPath("pebbleRows" + std::to_string(nextId()));
    DBBatch batch;
    for (const auto& [key, value] : rows) batch.push_back(Hex::toBytes(key), Hex::toBytes(value), Bytes());
    {
      DB db(root);
      REQUIRE(db.putBatch(batch));
      pebble = &deploy(kPebble, std::make_unique<Pebble>(kPebble, db));
    }
    std::filesystem::remove_all(root);
  }

  Outcome run(const Address& from, const Bytes& input, Mode mode, const Address& to = kPebble) {
    ++randomness;
    Outcome out;
    auto context = ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(50'000'000).txIndex(0).blockCoinbase(Address{})
      .txOrigin(from).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
    ContractHost host(nullptr, sharedStorage(), Hash(uint256_t(randomness)), context,
                      mode == Mode::Discard ? ContractHost::ExecutionMode::Simulation
                                            : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(10'000'000);
    try {
      out.output = host.stage(EncodedCallMessage(from, to, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      out.error = std::string(failure.what());
    }
    out.gasUsed = 10'000'000 - static_cast<uint64_t>(static_cast<uint256_t>(gas));
    out.events = context.getEvents();
    if (beforeFinalize) beforeFinalize();
    if (mode == Mode::Discard) {
      host.finalize(ContractHost::Outcome::DiscardSimulation);
    } else if (mode == Mode::Commit && !out.error) {
      host.finalize(ContractHost::Outcome::Success);
    } else {
      host.finalize(ContractHost::Outcome::Failure);
    }
    return out;
  }

  Outcome commit(const Address& from, const Bytes& input) {
    auto out = run(from, input, Mode::Commit);
    INFO("body error: " << out.error.value_or(std::string()));
    REQUIRE_FALSE(out.error.has_value());
    return out;
  }

  // An expected failure of a normal transaction; returns the error text.
  std::string refused(const Address& from, const Bytes& input) {
    const Rows before = rowsOf(*pebble);
    const auto out = run(from, input, Mode::Commit);
    REQUIRE(out.error.has_value());
    CHECK(rowsOf(*pebble) == before);
    return *out.error;
  }

  template <typename T, typename... Args> T view(const std::string& signature, const Args&... args) {
    const auto out = run(kStranger, call(signature, args...), Mode::Discard);
    INFO(signature << " error: " << out.error.value_or(std::string()));
    REQUIRE_FALSE(out.error.has_value());
    return decode<T>(out.output);
  }

  std::string rarity(const uint256_t& id) { return view<std::string>("getTokenRarity(uint256)", id); }
  std::string uri(const uint256_t& id) { return view<std::string>("tokenURI(uint256)", id); }
  Address ownerOf(const uint256_t& id) { return view<Address>("ownerOf(uint256)", id); }
  uint256_t balance(const Address& who) { return view<uint256_t>("balanceOf(address)", who); }
  uint64_t total(const std::string& name) { return view<uint64_t>(name + "()"); }
  bool canMint(const Address& who) {
    return !run(kStranger, call("canMint(address)", who), Mode::Discard).error.has_value();
  }
};

size_t countEvents(const Outcome& out, const std::string& signature) {
  const Hash topic = Utils::sha3(StrConv::stringToBytes(signature));
  return std::count_if(out.events.begin(), out.events.end(), [&](const Event& event) {
    return !event.getTopics().empty() && event.getTopics()[0] == topic;
  });
}

// Whether the process outlives the body, which may throw. A division by zero is
// a processor fault that no exception handler sees, so the body runs in a
// forked child and the other checks of this file still report their results.
// The body must only simulate: the child shares the parent's open databases.
bool processSurvives(const std::function<void()>& body) {
  (void)sharedStorage(); // opened before the fork
  int status = 0;
  // A child that stalls (a lock another thread held during the fork) is retried;
  // a crash is not.
  for (int attempt = 0; attempt < 3; ++attempt) {
    const pid_t child = ::fork();
    if (child == 0) {
      ::signal(SIGFPE, SIG_DFL);
      ::signal(SIGALRM, SIG_DFL);
      ::alarm(10);
      try { body(); } catch (...) {}
      ::_exit(0);
    }
    REQUIRE(child > 0);
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM)) break;
  }
  if (WIFSIGNALED(status)) WARN("child stopped by signal " << WTERMSIG(status));
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#ifndef BUILD_TESTNET
// A real, never started Blockchain: blocks go through State::processBlock and
// calls through the eth_call and eth_estimateGas methods the RPC server uses.
// (BUILD_TESTNET lets only one fixed account, whose key is not here, create a
// Pebble; the RPC code itself does not depend on that switch.)
struct RpcChain {
  struct Node : Blockchain {
    using Blockchain::Blockchain;
  };
  const PrivKey key{Hash(uint256_t(4))};
  const Address owner = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
  const Options options = SDKTestSuite::getOptionsForTest(SDKTestSuite::createTestDumpPath("pebbleRpc"));
  Node node{options, "pebble-rpc"};
  uint64_t nonce = 0, height = 0;
  Hash parent;
  Address pebble;

  RpcChain() {
    node.state().initChain(0, 1'700'000'000, {{validator, 10}});
    node.state().setBalance(owner, uint256_t("1000000000000000000000"));
    REQUIRE(apply(ProtocolContractAddresses.at("ContractManager"),
                  call("createNewPebbleContract(uint256)", uint256_t(1000))));
    for (const auto& [name, address] : node.state().getCppContracts()) if (name == "Pebble") pebble = address;
    REQUIRE(pebble != Address());
    REQUIRE(apply(pebble, call("changeAuthorizer(address)", owner)));
    REQUIRE(apply(pebble, call("addMinter(address)", owner)));
  }

  // One block with one transaction of the owner; returns its receipt status.
  bool apply(const Address& to, const Bytes& data) {
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(
      to, owner, data, options.getChainID(), uint256_t(nonce++), uint256_t(0),
      FeeProfile::price, FeeProfile::price, uint256_t(2'000'000), key)};
    ++height;
    const Hash hash(uint256_t(height + 100));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash(parent), Hash{},
                         1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(hash), Hash{});
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(block, success, gas, updates);
    parent = hash;
    REQUIRE(success.size() == 1);
    return success.front();
  }

  json request(const Bytes& data) const {
    return json{{"params", json::array({json{{"from", owner.hex(true).get()}, {"to", pebble.hex(true).get()},
      {"gas", "0x1e8480"}, {"data", Hex::fromBytes(data, true).get()}}, "latest"})}};
  }
  std::string ethCall(const Bytes& data) { return node.eth_call(request(data)).get<std::string>(); }
  std::string estimate(const Bytes& data) { return node.eth_estimateGas(request(data)).get<std::string>(); }

  // Error text and revert data of a refused request, or "accepted".
  static std::string refusal(const std::function<void()>& body) {
    try {
      body();
    } catch (const VMExecutionError& error) {
      return std::string(error.what()) + "|" + StrConv::bytesToString(error.data());
    } catch (const std::exception& error) {
      return error.what();
    }
    return "accepted";
  }
};
#endif

// Every getter of the saved contract, checked against literal values.
void requireSavedState(World& world) {
  CHECK(world.view<std::string>("name()") == "Pebble");
  CHECK(world.view<std::string>("symbol()") == "PBL");
  CHECK(world.view<Address>("owner()") == kOwner);
  CHECK(world.view<Address>("getAuthorizer()") == kAuth);
  CHECK(world.view<uint256_t>("maxSupply()") == 100000);
  CHECK(world.view<uint256_t>("totalSupply()") == 5);
  CHECK(world.total("totalNormal") == 2);
  CHECK(world.total("totalGold") == 2);
  CHECK(world.total("totalDiamond") == 1);
  CHECK(world.view<uint256_t>("raritySeed()") == 1000000);
  CHECK(world.view<uint256_t>("goldRarity()") == 10);
  CHECK(world.view<uint256_t>("diamondRarity()") == 1);
  const std::vector<std::pair<Address, std::string>> tokens{
    {kAlice, "Normal"}, {kBob, "Gold"}, {kBob, "Diamond"}, {kCarol, "Normal"}, {kAlice, "Gold"}};
  for (uint64_t id = 0; id < tokens.size(); ++id) {
    CAPTURE(id);
    CHECK(world.ownerOf(id) == tokens[id].first);
    CHECK(world.rarity(id) == tokens[id].second);
    CHECK(world.uri(id) == kUriBase + tokens[id].second + ".json");
    CHECK(world.view<Address>("getApproved(uint256)", uint256_t(id)) == (id == 4 ? kCarol : Address()));
  }
  CHECK(world.rarity(5) == "Unknown");
  CHECK(world.uri(5).empty());
  CHECK(world.balance(kAlice) == 2);
  CHECK(world.balance(kBob) == 2);
  CHECK(world.balance(kCarol) == 1);
  CHECK(world.balance(kDave) == 0);
  CHECK(world.canMint(kMinter));
  CHECK_FALSE(world.canMint(kExMinter));
  CHECK_FALSE(world.canMint(kStranger));
}

} // namespace pebble_contract

TEST_CASE("Pebble rows saved by ddf8cf31 load completely and stay usable",
          "[regression][pebble-contract][persistence][regression-pebble]") {
  using namespace pebble_contract;
  const Rows saved = savedByUpstream();
  for (const int64_t height : {kLegacy, kActive, int64_t(5'000'000)}) {
    CAPTURE(height);
    World world = World::loaded(height, saved);
    // The rows survive a load and save without any change of key or value.
    CHECK(rowsOf(*world.pebble) == saved);
    requireSavedState(world);

    // Holders and approved accounts keep their rights.
    world.commit(kCarol, call("transferFrom(address,address,uint256)", kAlice, kDave, uint256_t(4)));
    CHECK(world.ownerOf(4) == kDave);
    CHECK(world.rarity(4) == "Gold");

    // Ids continue after the last saved one, for the saved minter only. A
    // chance limit equal to the seed makes the drawn rarity certain.
    if (!publicMint(height)) {
      CHECK(world.refused(kExMinter, call("mintNFT(address,uint64)", kDave, uint64_t(1)))
              .find("Minter not allowed") != std::string::npos);
    }
    world.commit(kOwner, call("setDiamondRarity(uint256)", uint256_t(1000000)));
    world.commit(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(2)));
    CHECK(world.view<uint256_t>("totalSupply()") == 7);
    CHECK(world.total("totalDiamond") == 3);
    CHECK(world.rarity(5) == "Diamond");
    CHECK(world.rarity(6) == "Diamond");
    CHECK(world.ownerOf(6) == kDave);
    CHECK(world.balance(kDave) == 3);
    world.commit(kAuth, call("removeMinter(address)", kMinter));
    world.commit(kAuth, call("addMinter(address)", kExMinter));

    // Save and load once more: nothing is lost or changed.
    const Rows again = rowsOf(*world.pebble);
    World reloaded = World::loaded(height, again);
    CHECK(rowsOf(*reloaded.pebble) == again);
    CHECK(reloaded.view<uint256_t>("totalSupply()") == 7);
    CHECK(reloaded.total("totalNormal") == 2);
    CHECK(reloaded.total("totalGold") == 2);
    CHECK(reloaded.total("totalDiamond") == 3);
    CHECK(reloaded.rarity(1) == "Gold");
    CHECK(reloaded.rarity(6) == "Diamond");
    CHECK(reloaded.ownerOf(4) == kDave);
    CHECK_FALSE(reloaded.canMint(kMinter));
    CHECK(reloaded.canMint(kExMinter));
    reloaded.commit(kExMinter, call("mintNFT(address,uint64)", kAlice, uint64_t(1)));
    CHECK(reloaded.ownerOf(7) == kAlice);
  }
}

TEST_CASE("Pebble operator approvals survive a save and reload",
          "[regression][pebble-contract][persistence][operators]") {
  using namespace pebble_contract;
  const auto approved = [](World& world, const Address& holder, const Address& who) {
    return world.view<bool>("isApprovedForAll(address,address)", holder, who);
  };
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    // A ddf8cf31 snapshot holds no operator rows, so holders approve again.
    World world = World::loaded(height, savedByUpstream());
    CHECK_FALSE(approved(world, kAlice, kDave));
    world.commit(kAlice, call("setApprovalForAll(address,bool)", kDave, true));
    world.commit(kBob, call("setApprovalForAll(address,bool)", kDave, true));
    world.commit(kBob, call("setApprovalForAll(address,bool)", kCarol, true));
    world.commit(kBob, call("setApprovalForAll(address,bool)", kDave, false));

    // One row per pair (holder || operator), on top of the untouched old rows.
    Rows expected = savedByUpstream();
    const std::string field = rowKey("operatorAddressApprovals_");
    expected[field + kAliceHex + kDaveHex] = "01";
    expected[field + kBobHex + kDaveHex] = "00";
    expected[field + kBobHex + kCarolHex] = "01";
    CHECK(rowsOf(*world.pebble) == expected);

    World reloaded = World::loaded(height, rowsOf(*world.pebble));
    CHECK(rowsOf(*reloaded.pebble) == expected);
    CHECK(approved(reloaded, kAlice, kDave));
    CHECK_FALSE(approved(reloaded, kBob, kDave));
    CHECK(approved(reloaded, kBob, kCarol));
    CHECK_FALSE(approved(reloaded, kAlice, kCarol));
    // The reloaded approvals decide who may move a token.
    reloaded.commit(kDave, call("transferFrom(address,address,uint256)", kAlice, kDave, uint256_t(0)));
    CHECK(reloaded.ownerOf(0) == kDave);
    (void)reloaded.refused(kDave, call("transferFrom(address,address,uint256)", kBob, kDave, uint256_t(1)));
    CHECK(reloaded.ownerOf(1) == kBob);
  }
}

TEST_CASE("Pebble with ids wider than one byte reloads every token",
          "[regression][pebble-contract][persistence]") {
  using namespace pebble_contract;
  World world = World::created(kActive);
  // Three groups of 100 tokens, each with a certain rarity.
  const auto mint100 = [&](const Address& to) {
    for (int i = 0; i < 4; ++i) world.commit(kMinter, call("mintNFT(address,uint64)", to, uint64_t(25)));
  };
  world.commit(kOwner, call("setRaritySeed(uint256)", uint256_t(1)));     // every draw is 0
  mint100(kAlice);                                                         // 0 <= diamond limit
  const uint64_t diamonds = world.total("totalDiamond");
  CHECK(diamonds == 100);
  world.commit(kOwner, call("setRaritySeed(uint256)", uint256_t("1000000000000000000000000000000")));
  mint100(kBob);                                                           // draws far above both limits
  world.commit(kOwner, call("setGoldRarity(uint256)", uint256_t("1000000000000000000000000000000")));
  mint100(kCarol);                                                         // all below the gold limit
  CHECK(world.total("totalNormal") == 100);
  CHECK(world.total("totalGold") == 100);
  World reloaded = World::loaded(kActive, rowsOf(*world.pebble));
  CHECK(rowsOf(*reloaded.pebble) == rowsOf(*world.pebble));
  for (const uint64_t id : {uint64_t(0), uint64_t(99), uint64_t(100), uint64_t(199), uint64_t(200),
                            uint64_t(255), uint64_t(256), uint64_t(299)}) {
    CAPTURE(id);
    CHECK(reloaded.rarity(id) == (id < 100 ? "Diamond" : id < 200 ? "Normal" : "Gold"));
    CHECK(reloaded.ownerOf(id) == (id < 100 ? kAlice : id < 200 ? kBob : kCarol));
  }
  CHECK(reloaded.rarity(300) == "Unknown");
}

TEST_CASE("Pebble refuses a zero rarity seed and recovers from a stored one",
          "[regression][pebble-contract][zero-seed]") {
  using namespace pebble_contract;
  SECTION("setter") {
    World legacy = World::loaded(kLegacy, savedByUpstream());
    legacy.commit(kOwner, call("setRaritySeed(uint256)", uint256_t(0)));
    CHECK(legacy.view<uint256_t>("raritySeed()") == 0);
    // The next draw at this height stops the whole process, so it is not run.

    World active = World::loaded(kActive, savedByUpstream());
    const auto error = active.run(kOwner, call("setRaritySeed(uint256)", uint256_t(0)), Mode::Commit).error;
    CHECK(error.value_or("accepted").find("Pebble: rarity seed cannot be zero") != std::string::npos);
    CHECK(active.view<uint256_t>("raritySeed()") == 1000000);
    // Only the owner learns about the value rule; others fail on ownership.
    CHECK(active.refused(kStranger, call("setRaritySeed(uint256)", uint256_t(0)))
            .find("caller is not the owner") != std::string::npos);
    active.commit(kOwner, call("setRaritySeed(uint256)", uint256_t(1)));
    CHECK(active.view<uint256_t>("raritySeed()") == 1);
  }
  SECTION("stored zero") {
    Rows rows = savedByUpstream();
    rows.at(rowKey("raritySeed_")) = word("00");
    World world = World::loaded(kActive, rows);
    CHECK(world.view<uint256_t>("raritySeed()") == 0);
    // A transaction and a read-only call both used to stop the node (SIGFPE).
    const Bytes mint = call("mintNFT(address,uint64)", kDave, uint64_t(3));
    const Bytes draw = call("determineRarity(uint256)", uint256_t(7));
    const bool mintSurvives = processSurvives([&] { (void)world.run(kMinter, mint, Mode::Discard); });
    const bool drawSurvives = processSurvives([&] { (void)world.run(kStranger, draw, Mode::Discard); });
    CHECK(mintSurvives);
    CHECK(drawSurvives);
    REQUIRE((mintSurvives && drawSurvives)); // otherwise the lines below would stop the test run
    // The rest of the contract keeps working, a draw reverts cleanly.
    CHECK(world.rarity(2) == "Diamond");
    world.commit(kBob, call("transferFrom(address,address,uint256)", kBob, kDave, uint256_t(2)));
    CHECK(world.refused(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(3)))
            .find("Pebble: rarity seed is zero") != std::string::npos);
    CHECK(world.refused(kStranger, call("determineRarity(uint256)", uint256_t(7)))
            .find("Pebble: rarity seed is zero") != std::string::npos);
    CHECK(world.view<uint256_t>("totalSupply()") == 5);
    world.commit(kOwner, call("setRaritySeed(uint256)", uint256_t(1000000)));
    world.commit(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(3)));
    CHECK(world.view<uint256_t>("totalSupply()") == 8);
  }
}

#ifndef BUILD_TESTNET
TEST_CASE("A stored zero rarity seed cannot stop a node through RPC simulation or a block",
          "[regression][pebble-contract][zero-seed][zero-seed-rpc]") {
  using namespace pebble_contract;
  RpcChain chain;
  REQUIRE(static_cast<int64_t>(chain.height) < kLegacy);
  REQUIRE(chain.apply(chain.pebble, call("setRaritySeed(uint256)", uint256_t(0)))); // still accepted here
  while (static_cast<int64_t>(chain.height) < kActive) {
    REQUIRE(chain.apply(chain.pebble, call("setGoldRarity(uint256)", uint256_t(10))));
  }
  const Bytes draw = call("determineRarity(uint256)", uint256_t(7));
  const Bytes mint = call("mintNFT(address,uint64)", kDave, uint64_t(2));
  const std::vector<std::pair<std::string, std::function<void()>>> requests{
    {"eth_call determineRarity", [&] { chain.ethCall(draw); }},
    {"eth_estimateGas determineRarity", [&] { chain.estimate(draw); }},
    {"eth_call mintNFT", [&] { chain.ethCall(mint); }},
    {"eth_estimateGas mintNFT", [&] { chain.estimate(mint); }}};
  bool survived = true;
  for (const auto& [name, body] : requests) {
    INFO(name);
    const bool one = processSurvives(body);
    CHECK(one);
    survived = survived && one;
  }
  REQUIRE(survived); // otherwise the lines below would stop the test run

  for (const auto& [name, body] : requests) {
    INFO(name);
    CHECK(RpcChain::refusal(body).find("Pebble: rarity seed is zero") != std::string::npos);
  }
  // A block with such a mint is applied with a failed transaction, and a new
  // zero is refused, so the stored one can only be replaced by a valid seed.
  CHECK_FALSE(chain.apply(chain.pebble, mint));
  CHECK_FALSE(chain.apply(chain.pebble, call("setRaritySeed(uint256)", uint256_t(0))));
  CHECK(chain.apply(chain.pebble, call("setRaritySeed(uint256)", uint256_t(1000000))));
  CHECK(decode<uint256_t>(Hex::toBytes(chain.ethCall(call("raritySeed()")))) == 1000000);
  CHECK(decode<uint8_t>(Hex::toBytes(chain.ethCall(draw))) == 1); // 7 is inside the Gold limit of 10
  CHECK(chain.estimate(draw) != "0x0");
  CHECK(chain.apply(chain.pebble, mint));
  CHECK(decode<uint256_t>(Hex::toBytes(chain.ethCall(call("totalSupply()")))) == 2);
}
#endif

TEST_CASE("Pebble token ids at or above 2^64 never report the token of their low 64 bits",
          "[regression][pebble-contract][wide-id]") {
  using namespace pebble_contract;
  // Rarity keys hold 64 bits. The checked integer type refuses to narrow a
  // wider id, so the call reverts at every height; this pins that behaviour.
  const uint256_t wide = (uint256_t(1) << 64) + 2;
  const uint256_t highest = (std::numeric_limits<uint256_t>::max() >> 64 << 64) + 1;
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    World world = World::loaded(height, savedByUpstream());
    for (const auto& id : {wide, highest, uint256_t(uint256_t(1) << 64)}) {
      CHECK(world.run(kStranger, call("getTokenRarity(uint256)", id), Mode::Discard).error.has_value());
      CHECK(world.run(kStranger, call("tokenURI(uint256)", id), Mode::Discard).error.has_value());
    }
    CHECK(world.rarity(2) == "Diamond");
    CHECK(world.rarity(std::numeric_limits<uint64_t>::max()) == "Unknown");
  }
}

TEST_CASE("Pebble rarityToString rejects values that are not a rarity",
          "[regression][pebble-contract][enum]") {
  using namespace pebble_contract;
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    World world = World::loaded(height, savedByUpstream());
    const char* names[] = {"Normal", "Gold", "Diamond"};
    for (uint8_t value = 0; value < 3; ++value) {
      CHECK(world.view<std::string>("rarityToString(uint8)", value) == names[value]);
    }
    for (const uint8_t value : {uint8_t(3), uint8_t(255)}) {
      const auto out = world.run(kStranger, call("rarityToString(uint8)", value), Mode::Discard);
      CHECK(out.error.has_value() == (height == kActive));
      if (!out.error) CHECK(decode<std::string>(out.output).empty());
    }
  }
}

TEST_CASE("Pebble writes hand out no map alias and tokenURI pays per word after activation",
          "[regression][pebble-contract][work]") {
  using namespace pebble_contract;
  SECTION("aliases") {
    World world = World::loaded(kActive, savedByUpstream());
    size_t rarities = 0, minters = 0;
    world.beforeFinalize = [&] {
      const auto aliased = [](const auto& scoped) -> size_t {
        if (!scoped) return 0;
        return scoped->aliasedKeys.size() + (scoped->iteratorAliased ? 1'000'000 : 0);
      };
      rarities = aliased(world.pebble->*memberOf(PebbleRarities{}).*memberOf(RarityScoped{}));
      minters = aliased(world.pebble->*memberOf(PebbleMinters{}).*memberOf(MinterScoped{}));
    };
    world.commit(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(25)));
    CHECK(rarities == 0);
    CHECK(minters == 0);
    world.commit(kAuth, call("addMinter(address)", kDave));
    CHECK(minters == 0);
    world.commit(kAuth, call("removeMinter(address)", kDave));
    CHECK(minters == 0);
  }
  SECTION("gas") {
    // getTokenRarity is the control: it has no per-word charge at any height.
    const auto gas = [](int64_t height, const std::string& signature, uint64_t id) {
      World world = World::loaded(height, savedByUpstream());
      const auto out = world.run(kStranger, call(signature, uint256_t(id)), Mode::Discard);
      REQUIRE_FALSE(out.error.has_value());
      return static_cast<int64_t>(out.gasUsed);
    };
    const auto added = [&](const std::string& signature, uint64_t id) {
      return gas(kActive, signature, id) - gas(kLegacy, signature, id);
    };
    CHECK(added("tokenURI(uint256)", 2) - added("getTokenRarity(uint256)", 2) == 2 * 2100); // 57 bytes
    CHECK(added("tokenURI(uint256)", 9) - added("getTokenRarity(uint256)", 9) == 2100);     // empty: one word
  }
}

TEST_CASE("Every Pebble write rolls back for created and loaded contracts",
          "[regression][pebble-contract][rollback]") {
  using namespace pebble_contract;
  struct Write { std::string name; Address from; Bytes input; };
  const std::vector<Write> writes{
    {"setRaritySeed", kOwner, call("setRaritySeed(uint256)", uint256_t(777))},
    {"setGoldRarity", kOwner, call("setGoldRarity(uint256)", uint256_t(11))},
    {"setDiamondRarity", kOwner, call("setDiamondRarity(uint256)", uint256_t(2))},
    {"mintNFT", kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(3))},
    {"addMinter new", kAuth, call("addMinter(address)", kDave)},
    {"addMinter false to true", kAuth, call("addMinter(address)", kExMinter)},
    {"removeMinter", kAuth, call("removeMinter(address)", kMinter)},
    {"removeMinter unknown", kAuth, call("removeMinter(address)", kStranger)},
    {"transferFrom", kAlice, call("transferFrom(address,address,uint256)", kAlice, kDave, uint256_t(4))},
    {"approve", kAlice, call("approve(address,uint256)", kBob, uint256_t(0))},
    {"setApprovalForAll", kAlice, call("setApprovalForAll(address,bool)", kBob, true)},
    {"changeAuthorizer", kOwner, call("changeAuthorizer(address)", kDave)},
    {"transferOwnership", kOwner, call("transferOwnership(address)", kDave)},
  };
  for (const bool fromRows : {false, true}) {
    for (const int64_t height : {kLegacy, kActive}) {
      World world = fromRows ? World::loaded(height, savedByUpstream()) : World::created(height);
      if (!fromRows) world.commit(kMinter, call("mintNFT(address,uint64)", kAlice, uint64_t(5)));
      for (const auto& write : writes) {
        INFO((fromRows ? "loaded " : "created ") << write.name << " at height " << height);
        const Rows before = rowsOf(*world.pebble);
        for (const Mode mode : {Mode::Fail, Mode::Discard}) {
          const auto out = world.run(write.from, write.input, mode);
          INFO("body error: " << out.error.value_or(std::string()));
          CHECK_FALSE(out.error.has_value());
          CHECK(rowsOf(*world.pebble) == before);
        }
        world.commit(write.from, write.input);
        CHECK(rowsOf(*world.pebble) != before);
      }
    }
  }
}

// No test tried it as somebody else.
TEST_CASE("Only the owner can transfer or renounce the ownership",
          "[regression][ownership]") {
  using namespace pebble_contract;
  for (const bool fromRows : {false, true}) {
    for (const int64_t height : {kLegacy, kActive}) {
      CAPTURE(fromRows, height);
      World world = fromRows ? World::loaded(height, savedByUpstream()) : World::created(height);
      for (const auto& who : {kStranger, kCreator, kAuth, kMinter}) {
        for (const Bytes& input : {call("transferOwnership(address)", who), call("renounceOwnership()")}) {
          CHECK_THAT(world.refused(who, input), Catch::Matchers::ContainsSubstring("caller is not the owner"));
        }
      }
      CHECK(world.view<Address>("owner()") == kOwner);
      CHECK_THAT(world.refused(kOwner, call("transferOwnership(address)", Address())),
                 Catch::Matchers::ContainsSubstring("new owner is the zero address"));
      world.commit(kOwner, call("transferOwnership(address)", kDave));
      CHECK(world.view<Address>("owner()") == kDave);
      CHECK_THAT(world.refused(kOwner, call("transferOwnership(address)", kOwner)),
                 Catch::Matchers::ContainsSubstring("caller is not the owner"));
    }
  }
}

TEST_CASE("A failed child call leaves no Pebble change behind",
          "[regression][pebble-contract][rollback]") {
  using namespace pebble_contract;
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    World world = World::created(height, kCreator);
    auto& probe = world.deploy(kProbe, std::make_unique<FailedChildProbe>(kProbe, kCreator, kChain));
    probe.target = world.pebble;
    world.commit(kCreator, call("addMinter(address)", kProbe));
    world.commit(kOwner, call("setDiamondRarity(uint256)", uint256_t(1000000)));
    world.commit(kOwner, call("changeAuthorizer(address)", kProbe));
    world.commit(kOwner, call("transferOwnership(address)", kProbe));
    const Rows before = rowsOf(*world.pebble);
    const auto out = world.run(kStranger, call("scenario()"), Mode::Commit, kProbe);
    CHECK(out.error.has_value());
    CHECK(probe.observed == "restored:Diamond;Unknown;yes;-");
    CHECK(rowsOf(*world.pebble) == before);
  }
}

TEST_CASE("A Pebble mint moves each token once and respects its limits",
          "[regression][pebble-contract][mint]") {
  using namespace pebble_contract;
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    World world = World::loaded(height, savedByUpstream());
    const auto minted = world.commit(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(25)));
    CHECK(countEvents(minted, "Transfer(address,address,uint256)") == 25);
    CHECK(countEvents(minted, "MintedNFT(address,uint256,uint8)") == 25);
    CHECK(minted.events.size() == 50);
    CHECK(world.balance(kDave) == 25);
    CHECK(world.total("totalNormal") + world.total("totalGold") + world.total("totalDiamond") == 30);
    const auto moved = world.commit(kDave, call("transferFrom(address,address,uint256)", kDave, kBob, uint256_t(29)));
    CHECK(moved.events.size() == 1);
    CHECK(world.balance(kDave) == 24);
    CHECK(world.balance(kBob) == 3);
    CHECK(world.refused(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(26)))
            .find("25 tokens") != std::string::npos);
    CHECK(world.refused(kMinter, call("mintNFT(address,uint64)", Address(), uint64_t(1)))
            .find("zero address") != std::string::npos);

    Rows almostFull = savedByUpstream();
    almostFull.at(rowKey("maxSupply_")) = word("06");
    World full = World::loaded(height, almostFull);
    // The second token does not fit, so the whole transaction is undone.
    CHECK(full.refused(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(2)))
            .find("Max supply reached") != std::string::npos);
    full.commit(kMinter, call("mintNFT(address,uint64)", kDave, uint64_t(1)));
    CHECK(full.view<uint256_t>("totalSupply()") == 6);
  }
}

TEST_CASE("Only listed minters mint on an imported chain",
          "[regression][pebble-contract][mint]") {
  using namespace pebble_contract;
  const auto strangerMay = [](int64_t height) {
    World world = World::loaded(height, savedByUpstream());
    return !world.run(kStranger, call("mintNFT(address,uint64)", kStranger, uint64_t(1)), Mode::Discard)
              .error.has_value();
  };
  CHECK(strangerMay(2200) == publicMint(2200)); // last block of the original public mint window
  for (const int64_t height : {int64_t(2201), int64_t(5'000'000), int64_t(1'000'000'000)}) {
    CAPTURE(height);
    CHECK_FALSE(strangerMay(height));
  }
}

TEST_CASE("The generated Pebble ABI is the complete runtime surface",
          "[regression][pebble-contract][abi]") {
  using namespace pebble_contract;
  const auto pebble = std::make_unique<Pebble>(uint256_t(10), kPebble, kCreator, kChain);
  json entries = json::array();
  JsonAbi::registerContractAndGetData<Pebble>(entries);
  std::set<uint32_t> generated, runtime;
  std::set<std::string> events;
  for (const auto& entry : entries) {
    std::string signature = entry.at("name").get<std::string>() + "(";
    for (size_t i = 0; i < entry.at("inputs").size(); ++i) {
      signature += (i ? "," : "") + entry.at("inputs").at(i).at("type").get<std::string>();
    }
    signature += ")";
    if (entry.at("type") == "event") {
      events.insert(signature);
      continue;
    }
    generated.insert(Utils::makeFunctor(signature).value);
    if (signature == "mintNFT(address,uint64)") {
      CHECK(entry.at("inputs").at(0).at("name") == "to");
      CHECK(entry.at("inputs").at(1).at("name") == "num");
    }
  }
  for (const auto& [selector, function] : (*pebble).*memberOf(Dispatch{})) runtime.insert(selector.value);
  CHECK(generated == runtime);
  CHECK(runtime.contains(0x23b872dd)); // transferFrom(address,address,uint256)
  CHECK(runtime.contains(0x8da5cb5b)); // owner()
  CHECK(events == std::set<std::string>{
    "Approval(address,address,uint256)", "ApprovalForAll(address,address,bool)",
    "MintedNFT(address,uint256,uint8)", "Transfer(address,address,uint256)",
    "ownershipTransferred(address,address)"});
}

TEST_CASE("Every Pebble base subobject has the alignment of its type",
          "[regression][pebble-contract][layout]") {
  using namespace pebble_contract;
  const auto pebble = std::make_unique<Pebble>(uint256_t(10), kPebble, kCreator, kChain);
  const auto misaligned = [](const volatile void* base, size_t alignment) {
    volatile std::uintptr_t position = reinterpret_cast<std::uintptr_t>(base);
    return position % alignment;
  };
  CHECK(misaligned(pebble.get(), alignof(Pebble)) == 0);
  CHECK(misaligned(static_cast<ERC721URIStorage*>(pebble.get()), alignof(ERC721URIStorage)) == 0);
  CHECK(misaligned(static_cast<ERC721*>(pebble.get()), alignof(ERC721)) == 0);
  CHECK(misaligned(static_cast<Ownable*>(pebble.get()), alignof(Ownable)) == 0);
  CHECK(misaligned(static_cast<DynamicContract*>(pebble.get()), alignof(DynamicContract)) == 0);
}
