// SPDX-License-Identifier: MIT
//
// The
// validator list of the SystemContract after the last legacy height.
//
//   [validator-removal]  no update removes a validator CometBFT does not have
//   [validator-slots]    more slots than candidates do not stop the chain
//   [slot-vote]          a slot vote reads only real candidates and changes nothing else
//   [slot-boundary]      slot votes of a discarded simulation do not survive the activation
//   [validator-load]     a long list is loaded completely and in order
//   [validator-price]    the price of the candidate scan stays payable
//   [validator-approval] only the contract creator lets a new validator in
//
// CometBFT stops the chain when it cannot apply the validator updates of a block.
// The first test gives every update list to a small model of these rules.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/costs.h"
#include "contract/templates/systemcontract.h"
#include "contract/variables/safevector.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/tx.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace validator_list {

// Test-only access to the rollback journal of the candidate list.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
struct CandidateJournal { friend auto memberOf(CandidateJournal); };
template struct Steal<CandidateJournal, &SafeVector<PubKey>::undo_>;

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kVote = 1'000'000'000; // One vote in wei.
constexpr uint64_t kGenesisPower = 10;
constexpr uint64_t kMaxSlots = 8;
constexpr uint64_t kFlatGas = CONTRACT_EXECUTION_COST + CPP_CONTRACT_CALL_COST;

const Address kSystem = ProtocolContractAddresses.at("SystemContract");
const Address kCreator(Hex::toBytes("0x00000000000000000000000000000000000c1c1c"));

using Updates = std::vector<std::pair<PubKey, uint64_t>>;
using Rows = std::map<Bytes, Bytes>;

struct Person {
  PrivKey secret;
  PubKey key;
  Address address;
  std::string hex;
};

Person personOf(uint64_t number) {
  const auto secret = PrivKey(uint256_t(number));
  const PubKey key = Secp256k1::toPub(secret);
  return Person{secret, key, Secp256k1::toAddress(key), Hex::fromBytes(key.asBytes()).get()};
}

// Eight validators sorted by key, the order the contract uses for equal votes.
const std::vector<Person>& people() {
  static const std::vector<Person> sorted = [] {
    std::vector<Person> out;
    for (uint64_t i = 1; i <= 8; ++i) out.push_back(personOf(0x0c1000 + i));
    std::sort(out.begin(), out.end(), [](const Person& a, const Person& b) { return a.key < b.key; });
    return out;
  }();
  return sorted;
}

std::vector<Person> pick(const std::vector<size_t>& indexes) {
  std::vector<Person> out;
  for (const size_t index : indexes) out.push_back(people().at(index));
  return out;
}

std::vector<std::string> hexKeys(const std::vector<Person>& persons) {
  std::vector<std::string> out;
  for (const auto& person : persons) out.push_back(person.hex);
  return out;
}

Updates only(const Person& who, uint64_t power) {
  Updates out;
  out.emplace_back(who.key, power);
  return out;
}

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

Bytes delegateCall(const std::string& hex, uint64_t votes) {
  return call("delegate(string,uint256)", hex, uint256_t(votes) * kVote);
}

Bytes undelegateCall(const std::string& hex, uint64_t votes) {
  return call("undelegate(string,uint256)", hex, uint256_t(votes) * kVote);
}

Bytes slotsCall(const std::string& hex, uint64_t slots) {
  return call("voteSlots(string,uint64)", hex, slots);
}

Storage& sharedStorage() {
  static const auto path = SDKTestSuite::createTestDumpPath("validatorStorage");
  static const auto options = SDKTestSuite::getOptionsForTest(path);
  static Blockchain chain(options, "validator-list");
  return chain.storage();
}

// The real contract behind the real contract host, without a node.
struct Contract {
  struct Result {
    std::string error; // Empty when the call succeeded.
    uint64_t gas = 0;
  };

  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  Contract(const std::vector<std::string>& genesis, uint64_t numSlots, const Address& creator = kCreator) {
    REQUIRE(vm != nullptr);
    contracts.emplace(kSystem, std::make_unique<SystemContract>(
      genesis, numSlots, kMaxSlots, kSystem, creator, uint64_t(1)));
    auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    native->contractType = ContractType::CPP;
    accounts.emplace(kSystem, std::move(native));
    const uint256_t balance("1000000000000000000000000");
    accounts.emplace(kCreator, NonNullUniquePtr<Account>(balance, uint64_t(0)));
    for (const auto& person : people()) {
      accounts.emplace(person.address, NonNullUniquePtr<Account>(balance, uint64_t(0)));
    }
  }

  explicit Contract(const std::vector<Person>& genesis) : Contract(hexKeys(genesis), genesis.size()) {}

  SystemContract& system() { return static_cast<SystemContract&>(*contracts.at(kSystem)); }

  Result send(const Address& from, const Bytes& data, int64_t height, const uint256_t& value = 0,
              uint64_t limit = 1'000'000, bool discard = false) {
    auto context = ExecutionContext::Builder()
      .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
      .evmContracts(evmContracts).blockNumber(height).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).blockGasLimit(30'000'000).build();
    ContractHost host(vm.get(), sharedStorage(), Hash{}, context);
    Gas gas(limit);
    EncodedCallMessage message(from, kSystem, gas, value, View<Bytes>(data));
    Result result;
    try {
      if (discard) host.simulate(message);
      else host.stage(message);
    } catch (const std::exception& failure) {
      result.error = std::string("error: ") + failure.what();
    }
    if (discard) host.finalize(ContractHost::Outcome::DiscardSimulation);
    else host.finalize(result.error.empty() ? ContractHost::Outcome::Success : ContractHost::Outcome::Failure);
    result.gas = limit - static_cast<uint64_t>(gas);
    return result;
  }

  void ok(const Address& from, const Bytes& data, int64_t height, const uint256_t& value = 0) {
    const auto result = send(from, data, height, value);
    INFO(result.error);
    REQUIRE(result.error.empty());
  }

  // Stakes the votes and gives them to the key. Returns why the contract refuses it.
  std::string vote(const Address& from, const std::string& hex, uint64_t votes, int64_t height) {
    ok(from, call("stake()"), height, uint256_t(votes) * kVote);
    return send(from, delegateCall(hex, votes), height).error;
  }

  // What the node does after the transactions of a block.
  Updates finish(int64_t height) {
    Updates updates;
    ContractGlobals::Scope block(Address{}, Hash{}, static_cast<uint64_t>(height), 0);
    system().finishBlock(updates);
    return updates;
  }
};

// The rules by which CometBFT takes a list of validator updates.
struct CometSet {
  std::map<PubKey, uint64_t> power;
  std::set<PubKey> updated; // Validators that had at least one update.

  // Returns why CometBFT refuses the list, or an empty string.
  std::string apply(const Updates& updates) {
    auto next = power;
    std::set<PubKey> seen;
    for (const auto& [key, votes] : updates) {
      const std::string hex = Hex::fromBytes(key.asBytes()).get();
      if (!seen.insert(key).second) return "two updates for validator " + hex;
      if (votes > 0) next[key] = votes;
      else if (next.erase(key) == 0) return "removal of the unknown validator " + hex;
    }
    if (next.empty()) return "the validator set would be empty";
    power = std::move(next);
    updated.insert(seen.begin(), seen.end());
    return {};
  }
};

// The contract together with the CometBFT set that its updates produce.
struct Network {
  std::vector<Person> genesis;
  Contract contract;
  CometSet comet;
  int64_t height = kActive;
  Updates last; // Of the last block.

  explicit Network(const std::vector<size_t>& indexes) : genesis(pick(indexes)), contract(genesis) {
    for (const auto& person : genesis) comet.power.emplace(person.key, kGenesisPower);
  }

  // A newcomer needs the vote of the contract creator first. The creator takes it
  // back in the same block, so only the votes of the validator itself remain.
  void vote(const Person& who, uint64_t votes) {
    const std::string refusal = contract.vote(who.address, who.hex, votes, height);
    if (refusal.empty()) return;
    INFO(refusal);
    REQUIRE(refusal.find("Validator not approved by the contract creator") != std::string::npos);
    REQUIRE(contract.vote(kCreator, who.hex, 1, height).empty());
    contract.ok(who.address, delegateCall(who.hex, votes), height);
    contract.ok(kCreator, undelegateCall(who.hex, 1), height);
  }

  void unvote(const Person& who, uint64_t votes) {
    contract.ok(who.address, undelegateCall(who.hex, votes), height);
  }

  void voteSlots(const Person& who, uint64_t slots) {
    contract.ok(who.address, slotsCall(who.hex, slots), height);
  }

  // The creator removes the zero vote that every genesis validator starts with.
  void removeMarker(const Person& who) { contract.ok(kCreator, undelegateCall(who.hex, 1), height); }

  std::vector<PubKey> elected() {
    const auto& keys = contract.system().getValidators().get();
    const size_t count = std::min<size_t>(contract.system().getNumSlots(), keys.size());
    return std::vector<PubKey>(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(count));
  }

  // Ends the block. The chain goes on only if CometBFT takes the updates.
  void block() {
    last = contract.finish(height);
    const std::string refusal = comet.apply(last);
    INFO("height " << height << ", CometBFT: " << refusal);
    REQUIRE(refusal.empty());
    // CometBFT has the elected validators with their votes, and the genesis
    // validators that never had an update with their genesis power.
    const auto keys = elected();
    const auto& votes = contract.system().getValidatorVotes().get();
    REQUIRE(votes.size() == contract.system().getValidators().size());
    std::map<PubKey, uint64_t> expected;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (votes[i] > 0) expected.emplace(keys[i], votes[i]);
    }
    for (const auto& person : genesis) {
      if (!comet.updated.contains(person.key)) expected.emplace(person.key, kGenesisPower);
    }
    CHECK(comet.power == expected);
    ++height;
  }
};

constexpr uint64_t kEpochSeconds = 1'700'000'000;

// A real node without network: genesis with one validator, blocks from the test.
struct Node {
  const Person validator;
  const std::string root;
  const Options options;
  Blockchain chain;
  std::map<Address, uint64_t> nonces;
  std::vector<CometValidatorUpdate> updates; // Of the last block.

  Node(const std::string& name, const Person& genesisValidator)
    : validator(genesisValidator), root(SDKTestSuite::createTestDumpPath(name)),
      options(SDKTestSuite::getOptionsForTest(root)), chain(options, root) {
    state().initChain(0, kEpochSeconds, {{validator.key.asBytes(), 10}});
  }

  State& state() { return chain.state(); }

  Bytes sign(const Person& who, const Bytes& data, const uint256_t& value = 0) {
    auto& nonce = nonces.try_emplace(who.address, state().getNativeNonce(who.address)).first->second;
    return TxBlock(kSystem, who.address, data, options.getChainID(), nonce++, value, 0,
                   2'500'000'000ULL, 1'000'000, who.secret, {}).rlpSerialize();
  }

  // Returns why the block or one of its transactions failed, or an empty string.
  std::string block(std::vector<Bytes> txs = {}) {
    const uint64_t height = state().getHeight() + 1;
    const size_t count = txs.size();
    txs.emplace_back(32, 0); // The last entry is the random number of the block.
    const CometBlock body{
      .height = height,
      .timeNanos = kEpochSeconds * 1'000'000'000 + height * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator.key.asBytes()),
      .txs = std::move(txs),
      .hash = Hash(uint256_t(height)).asBytes(),
      .prevHash = Hash(uint256_t(height - 1)).asBytes(),
    };
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    updates.clear();
    try {
      chain.incomingBlock(std::make_unique<CometBlock>(body), appHash, results, updates);
    } catch (const std::exception& failure) {
      return std::string("the node refuses the block: ") + failure.what();
    }
    if (results.size() < count) return "results are missing";
    for (size_t i = 0; i < count; ++i) {
      if (results[i].code != 0) return "transaction " + std::to_string(i) + " failed";
    }
    return {};
  }

  // The validator set that is active at the current height.
  std::map<Bytes, int64_t> activeSet() {
    std::vector<CometValidatorUpdate> validators;
    uint64_t height = 0;
    state().getValidatorSet(validators, height);
    std::map<Bytes, int64_t> out;
    for (const auto& entry : validators) out.emplace(entry.publicKey, entry.power);
    return out;
  }
};

Bytes bigEndian(uint64_t value, size_t width) {
  Bytes out(width, 0);
  for (size_t i = 0; i < width && i < 8; ++i) out[width - 1 - i] = static_cast<uint8_t>(value >> (8 * i));
  return out;
}

// A 33-byte key that differs per number. It is no point of the curve, which is
// enough where no address is made from it.
Bytes numberedKey(uint64_t number) {
  Bytes key = bigEndian(number, 33);
  key[0] = 0x05;
  return key;
}

Bytes joined(Bytes first, const Bytes& second) {
  first.insert(first.end(), second.begin(), second.end());
  return first;
}

Rows rowsOf(const DB& db) {
  Rows out;
  for (const auto& row : db.getBatch(DBPrefix::contracts)) out.emplace(row.key, row.value);
  return out;
}

} // namespace validator_list

TEST_CASE("No block removes a validator that CometBFT does not have",
          "[validator-removal]") {
  using namespace validator_list;
  const auto& all = people();

  SECTION("a free slot is not given back to a validator that lost its votes") {
    Network net({0, 1, 2, 3});
    for (size_t i = 0; i < 4; ++i) net.vote(all[i], 10);
    net.block();
    CHECK(net.last.size() == 4);
    net.unvote(all[3], 10);
    net.block();
    CHECK(net.last == only(all[3], 0));
    net.vote(all[4], 1);
    net.block();
    CHECK(net.last == only(all[4], 1));
    // The newcomer leaves again. Validator 3 is long gone and must not be removed twice.
    net.unvote(all[4], 1);
    net.block();
    CHECK(net.last == only(all[4], 0));
    CHECK(net.contract.system().getValidators().size() == 3);
  }

  SECTION("a candidate that comes and goes in one block gets no update") {
    // Its key sorts first, so without votes it would take a slot from a genesis validator.
    Network net({1, 2, 3, 4});
    net.vote(all[0], 5);
    net.unvote(all[0], 5);
    net.block();
    CHECK(net.last.empty());
    CHECK(net.contract.system().getValidators().size() == 4);
    CHECK(net.comet.power.size() == 4);
  }

  SECTION("a genesis validator without votes keeps its power when a newcomer leaves") {
    Network net({0, 1, 2, 3});
    const auto genesisPower = net.comet.power;
    net.vote(all[4], 5); // Takes the slot of validator 3.
    net.block();
    CHECK(net.last == only(all[4], 5));
    CHECK(net.comet.power.contains(all[3].key));
    net.unvote(all[4], 5); // Validator 3 gets its slot back.
    net.block();
    CHECK(net.last == only(all[4], 0));
    CHECK(net.comet.power == genesisPower);
  }

  SECTION("the zero marker of a genesis validator removes it at most once") {
    Network net({0, 1, 2, 3});
    net.vote(all[3], 5);
    net.block();
    CHECK(net.last == only(all[3], 5));
    net.unvote(all[3], 5);
    net.block();
    CHECK(net.last == only(all[3], 0));
    net.removeMarker(all[3]); // Validator 3 is already out.
    net.block();
    CHECK(net.last.empty());
    net.removeMarker(all[2]); // Validator 2 is still in.
    net.block();
    CHECK(net.last == only(all[2], 0));
    CHECK(net.comet.power.size() == 2);
  }

  SECTION("a new slot is not given to a validator that lost its votes") {
    Network net({0, 1, 2, 3});
    for (size_t i = 0; i < 4; ++i) net.vote(all[i], 10);
    net.block();
    net.unvote(all[3], 10);
    net.block();
    CHECK(net.last == only(all[3], 0));
    for (const uint64_t slots : {uint64_t(3), uint64_t(4)}) {
      for (size_t i = 0; i < 3; ++i) net.voteSlots(all[i], slots);
      net.block();
      CHECK(net.last.empty());
      CHECK(net.contract.system().getNumSlots() == slots);
    }
    CHECK(net.comet.power.size() == 3);
  }

  SECTION("a long mix of votes, votes of the creator, slot numbers and removed markers") {
    size_t removedMarkers = 0;
    for (const uint64_t start : {uint64_t(1), uint64_t(10), uint64_t(13)}) {
    CAPTURE(start);
    Network net({0, 2, 4, 6});
    // Validator 0 keeps many votes, so the set is never empty.
    net.vote(all[0], 1'000);
    net.block();
    std::map<size_t, uint64_t> claims;
    std::map<size_t, uint64_t> creatorClaims;
    std::set<size_t> markers{2, 4, 6}; // Zero votes of the creator from the genesis.
    uint64_t seed = start;
    const auto random = [&seed](uint64_t limit) {
      seed = seed * 6'364'136'223'846'793'005ULL + 1'442'695'040'888'963'407ULL;
      return (seed >> 33) % limit;
    };
    for (int step = 0; step < 250; ++step) {
      const uint64_t operations = 1 + random(3);
      for (uint64_t n = 0; n < operations; ++n) {
        const size_t who = 1 + random(7);
        const uint64_t kind = random(16);
        if (kind < 5) {
          const uint64_t votes = 1 + random(4);
          net.vote(all[who], votes);
          claims[who] += votes;
        } else if (kind < 9) {
          if (claims[who] > 0) net.unvote(all[who], claims[who]);
          claims[who] = 0;
        } else if (kind < 11) {
          const uint64_t slots = 1 + random(kMaxSlots);
          for (const auto& key : net.elected()) {
            const auto person = std::find_if(all.begin(), all.end(), [&](const Person& p) { return p.key == key; });
            REQUIRE(person != all.end());
            net.voteSlots(*person, slots);
          }
        } else if (kind == 11) {
          if (markers.erase(who) != 0) {
            net.removeMarker(all[who]);
            ++removedMarkers;
          }
        } else if (kind < 14) {
          // The creator votes for a stranger, a validator or a zero marker.
          const uint64_t votes = 1 + random(4);
          REQUIRE(net.contract.vote(kCreator, all[who].hex, votes, net.height).empty());
          creatorClaims[who] += votes;
          markers.erase(who);
        } else {
          if (creatorClaims[who] > 0) net.contract.ok(kCreator, undelegateCall(all[who].hex, creatorClaims[who]), net.height);
          creatorClaims[who] = 0;
        }
      }
      net.block();
    }
    }
    CHECK(removedMarkers > 0); // Otherwise the mix does not test the removal.
  }

  SECTION("up to the last legacy height the updates are unchanged") {
    Contract contract(pick({1, 2, 3, 4}));
    contract.ok(all[0].address, call("stake()"), kLegacy, uint256_t(5) * kVote);
    contract.ok(all[0].address, delegateCall(all[0].hex, 5), kLegacy);
    contract.ok(all[0].address, undelegateCall(all[0].hex, 5), kLegacy);
    CHECK(contract.finish(kLegacy) == only(all[0], 0));
  }
}

TEST_CASE("The chain goes on when the validators vote for more slots than there are candidates",
          "[validator-slots]") {
  using namespace validator_list;
  const Person first = personOf(0x0c2001);
  const Person second = personOf(0x0c2002);
  const TestAccount ownerAccount = SDKTestSuite::chainOwnerAccount();
  const Person owner{ownerAccount.privKey, Secp256k1::toPub(ownerAccount.privKey), ownerAccount.address, {}};
  Node node("validatorSlots", first);
  for (const auto& person : {first, second, owner}) {
    node.state().setBalance(person.address, uint256_t("1000000000000000000000"));
  }
  const auto accepted = [&node](std::vector<Bytes> txs) {
    const std::string error = node.block(std::move(txs));
    INFO("height " << node.state().getHeight() << ": " << error);
    REQUIRE(error.empty());
  };
  while (node.state().getHeight() < static_cast<uint64_t>(kLegacy)) accepted({});

  // One candidate, three slots.
  accepted({node.sign(first, slotsCall(first.hex, 3))});
  REQUIRE(node.state().getSystemContract()->getNumSlots() == 3);
  CHECK(node.updates.empty());

  // The next change of votes makes the node build the new validator set.
  accepted({node.sign(first, call("stake()"), uint256_t(5) * kVote), node.sign(first, delegateCall(first.hex, 5))});
  REQUIRE(node.updates.size() == 1);
  CHECK(node.updates[0].publicKey == first.key.asBytes());
  CHECK(node.updates[0].power == 5);

  // A second candidate takes one of the two free slots. The chain owner approves it with one vote.
  accepted({node.sign(owner, call("stake()"), kVote), node.sign(owner, delegateCall(second.hex, 1)),
            node.sign(second, call("stake()"), uint256_t(6) * kVote), node.sign(second, delegateCall(second.hex, 6))});
  REQUIRE(node.updates.size() == 1);
  CHECK(node.updates[0].publicKey == second.key.asBytes());
  CHECK(node.updates[0].power == 7);

  // A new set becomes active two blocks later. It has the two real validators only.
  for (int i = 0; i < 4; ++i) accepted({});
  const std::map<Bytes, int64_t> expected{{first.key.asBytes(), 5}, {second.key.asBytes(), 7}};
  CHECK(node.activeSet() == expected);
}

TEST_CASE("A slot vote reads only the elected candidates and changes nothing else",
          "[slot-vote]") {
  using namespace validator_list;
  const auto& all = people();
  const auto refused = Catch::Matchers::ContainsSubstring("Validator not elected");

  SECTION("a free slot gives nobody a vote") {
    Contract contract(pick({0, 1, 2}));
    for (size_t i = 0; i < 3; ++i) contract.ok(all[i].address, slotsCall(all[i].hex, 4), kActive);
    CHECK(contract.finish(kActive).empty());
    REQUIRE(contract.system().getNumSlots() == 4);
    REQUIRE(contract.system().getValidators().size() == 3);
    // Leave the key of a stranger in the memory behind the last candidate. A loop
    // over four slots reads it there (inside the reserved memory, so no crash).
    auto& candidates = contract.system().getValidators();
    candidates.reserve(8);
    candidates.push_back(all[5].key);
    candidates.pop_back();
    candidates.commit();
    CHECK_THAT(contract.send(all[5].address, slotsCall(all[5].hex, 2), kActive + 1).error, refused);
    CHECK_THAT(contract.send(all[6].address, slotsCall(all[6].hex, 2), kActive + 1).error, refused);
    // The last real candidate still votes.
    CHECK(contract.send(all[2].address, slotsCall(all[2].hex, 2), kActive + 1).error.empty());
  }

  SECTION("a candidate behind the last slot cannot vote") {
    Network net({0, 1, 2});
    net.vote(all[3], 1); // Takes the slot of validator 2.
    net.block();
    REQUIRE(net.contract.system().getValidators().size() == 4);
    CHECK_THAT(net.contract.send(all[2].address, slotsCall(all[2].hex, 2), net.height).error, refused);
    CHECK(net.contract.send(all[3].address, slotsCall(all[3].hex, 2), net.height).error.empty());
  }

  SECTION("looking for a candidate writes nothing to the rollback journal") {
    // Called without a host, so that nothing clears the journal before the check.
    Contract contract(pick({0, 1, 2}));
    auto& system = contract.system();
    const auto untouched = [&system]() {
      return system.getValidators().*memberOf(CandidateJournal{}) == nullptr;
    };
    REQUIRE(untouched());
    {
      BaseContract::NativeExecutionFrame frame(system, nullptr, all[2].address, uint256_t(0));
      system.voteSlots(all[2].hex, 2);
    }
    CHECK(untouched());
    system.getValidators().commit();
    {
      BaseContract::NativeExecutionFrame frame(system, nullptr, all[2].address, uint256_t(3) * kVote);
      system.stake();
      system.delegate(all[2].hex, uint256_t(3) * kVote);
    }
    CHECK(untouched());
  }
}

TEST_CASE("Slot votes of a discarded simulation do not survive the activation",
          "[slot-boundary]") {
  using namespace validator_list;
  const auto& all = people();
  // Four validators: a new number of slots needs three votes.
  Contract contract(pick({0, 1, 2, 3}));
  contract.ok(all[0].address, slotsCall(all[0].hex, 5), kLegacy);
  contract.finish(kLegacy);
  REQUIRE(contract.system().getNumSlots() == 4);

  // Someone asks this node for a gas estimate (or an eth_call) of two more votes.
  for (const size_t i : {size_t(1), size_t(2)}) {
    const auto simulated = contract.send(all[i].address, slotsCall(all[i].hex, 5), kLegacy, 0, 1'000'000, true);
    REQUIRE(simulated.error.empty());
  }

  // The first block after the last legacy height is empty. A node that counts the
  // simulated votes has another number of slots than the other nodes.
  {
    ContractGlobals::Scope block(Address{}, Hash{}, static_cast<uint64_t>(kActive), 0);
    contract.system().prepareAccountingActivationBlock();
  }
  CHECK(contract.finish(kActive).empty());
  CHECK(contract.system().getNumSlots() == 4);

  // The real vote from before the activation still counts.
  contract.ok(all[1].address, slotsCall(all[1].hex, 5), kActive + 1);
  contract.finish(kActive + 1);
  CHECK(contract.system().getNumSlots() == 4);
  contract.ok(all[2].address, slotsCall(all[2].hex, 5), kActive + 2);
  contract.finish(kActive + 2);
  CHECK(contract.system().getNumSlots() == 5);
}

TEST_CASE("A long validator list with many delegations is loaded completely and in order",
          "[validator-load]") {
  using namespace validator_list;
  constexpr uint64_t candidates = 300; // More than 255, so the row number needs two bytes.
  constexpr uint64_t delegators = 200;
  const Bytes prefix = joined(DBPrefix::contracts, kSystem.asBytes());
  const auto named = [&prefix](const std::string& name) { return joined(prefix, StrConv::stringToBytes(name)); };

  // The rows are written here by hand, not by the contract.
  DBBatch batch;
  batch.push_back(StrConv::stringToBytes("contractName_"), StrConv::stringToBytes("SystemContract"), prefix);
  batch.push_back(StrConv::stringToBytes("contractAddress_"), kSystem.asBytes(), prefix);
  batch.push_back(StrConv::stringToBytes("contractCreator_"), kCreator.asBytes(), prefix);
  batch.push_back(StrConv::stringToBytes("contractChainId_"), bigEndian(1, 8), prefix);
  batch.push_back(StrConv::stringToBytes("numSlots_"), bigEndian(3, 8), prefix);
  batch.push_back(StrConv::stringToBytes("maxSlots_"), bigEndian(kMaxSlots, 8), prefix);
  std::vector<PubKey> keys;
  std::vector<uint64_t> votes;
  for (uint64_t i = 0; i < candidates; ++i) {
    // Most votes first; the key numbers do not follow that order.
    const Bytes key = numberedKey((i * 7) % candidates);
    keys.emplace_back(key);
    votes.push_back(1'000'000 - i);
    batch.push_back(bigEndian(i, 4), key, named("validators_"));
    batch.push_back(bigEndian(i, 4), bigEndian(votes.back(), 8), named("validatorVotes_"));
    if (i < 3) batch.push_back(key, bigEndian(4 + i, 8), named("targetSlots_"));
  }
  Rows delegations;
  for (uint64_t i = 0; i < delegators; ++i) {
    const Bytes delegator = bigEndian(0xd000 + i, 20);
    batch.push_back(delegator, bigEndian(50 + i, 8), named("stakes_"));
    for (uint64_t k = 0; k < 3; ++k) {
      const Bytes key = joined(joined(Bytes{'v', '1', '_'}, delegator), numberedKey((i + k * 41) % candidates));
      delegations.emplace(key, bigEndian(1 + i * 3 + k, 8));
    }
  }
  REQUIRE(delegations.size() == delegators * 3);
  Bytes content;
  for (const auto& [key, value] : delegations) {
    batch.push_back(key, value, named("delegations_"));
    content = joined(joined(std::move(content), key), value);
  }
  batch.push_back(StrConv::stringToBytes("v1_manifest_"),
                  joined(bigEndian(delegations.size(), 8), Utils::sha3(content).asBytes()), named("delegations_"));

  const auto root = SDKTestSuite::createTestDumpPath("validatorLoad");
  DB saved(root + "/saved");
  REQUIRE(saved.putBatch(batch));
  SystemContract system(kSystem, saved);
  CHECK(system.getNumSlots() == 3);
  CHECK(system.getValidators().get() == keys);
  CHECK(system.getValidatorVotes().get() == votes);

  DB again(root + "/again");
  REQUIRE(again.putBatch(system.dump()));
  CHECK(rowsOf(again) == rowsOf(saved));
}

TEST_CASE("Thousands of candidates without votes do not make delegations unpayable",
          "[validator-price]") {
  using namespace validator_list;
  const Person& voter = people()[0];
  const auto candidates = [&voter](uint64_t count) {
    std::vector<std::string> keys{voter.hex};
    for (uint64_t i = 1; i < count; ++i) keys.push_back(Hex::fromBytes(numberedKey(i)).get());
    return keys;
  };

  SECTION("the price per candidate is the constant in costs.h, and nothing up to the last legacy height") {
    for (const uint64_t count : {uint64_t(1), uint64_t(9)}) {
      for (const int64_t height : {kLegacy, kActive}) {
        CAPTURE(count, height);
        Contract contract(candidates(count), 1);
        contract.ok(voter.address, call("stake()"), height, uint256_t(7) * kVote);
        const auto delegated = contract.send(voter.address, delegateCall(voter.hex, 3), height);
        const auto undelegated = contract.send(voter.address, undelegateCall(voter.hex, 1), height);
        CHECK(delegated.error.empty());
        CHECK(undelegated.error.empty());
        const uint64_t scan = height > kLegacy ? count * SYSTEM_VALIDATOR_SCAN_ITEM_COST : 0;
        CHECK(delegated.gas == kFlatGas + scan);
        CHECK(undelegated.gas == kFlatGas + scan);
      }
    }
  }

  SECTION("4,000 candidates: users can still delegate and take their votes back") {
    // A transaction cannot have more gas than this limit.
    constexpr uint64_t limit = TxGas::osakaGasLimit;
    Contract contract(candidates(4'000), 1);
    REQUIRE(contract.system().getValidators().size() == 4'000);
    contract.ok(voter.address, call("stake()"), kActive, uint256_t(7) * kVote);
    const auto delegated = contract.send(voter.address, delegateCall(voter.hex, 3), kActive, 0, limit);
    INFO("delegate, gas " << delegated.gas << " " << delegated.error);
    CHECK(delegated.error.empty());
    const auto undelegated = contract.send(voter.address, undelegateCall(voter.hex, 3), kActive, 0, limit);
    INFO("undelegate, gas " << undelegated.gas << " " << undelegated.error);
    CHECK(undelegated.error.empty());
  }
}

TEST_CASE("Only the contract creator lets a new validator in after the last legacy height",
          "[validator-approval]") {
  using namespace validator_list;
  const auto& all = people();
  const Person& newcomer = all[5];
  const Person& user = all[6];
  const auto notApproved = Catch::Matchers::ContainsSubstring("Validator not approved by the contract creator");
  const auto notRegistered = Catch::Matchers::ContainsSubstring("Unregistered validator");
  const std::string accepted;
  // Three genesis validators and four slots would be cut to three slots, so vote for the fourth.
  Contract contract(pick({0, 1, 2}));
  for (size_t i = 0; i < 3; ++i) contract.ok(all[i].address, slotsCall(all[i].hex, 4), kActive);
  CHECK(contract.finish(kActive).empty());
  REQUIRE(contract.system().getNumSlots() == 4);
  constexpr int64_t height = kActive + 1;

  SECTION("a stranger is refused and changes nothing") {
    CHECK_THAT(contract.vote(newcomer.address, newcomer.hex, 100, height), notApproved);
    CHECK_THAT(contract.vote(user.address, newcomer.hex, 100, height), notRegistered);
    CHECK(contract.finish(height).empty());
    CHECK(contract.system().getValidators().size() == 3);
    // The stake is still there and can go to a validator that is registered.
    CHECK(contract.vote(all[0].address, all[0].hex, 1, height) == accepted);
    CHECK(contract.send(newcomer.address, delegateCall(all[0].hex, 100), height).error == accepted);
    CHECK(contract.finish(height) == only(all[0], 101));
  }

  SECTION("a vote of the creator approves the key") {
    CHECK(contract.vote(kCreator, newcomer.hex, 1, height) == accepted);
    // Other users wait until the validator has delegated to itself.
    CHECK_THAT(contract.vote(user.address, newcomer.hex, 3, height), notRegistered);
    CHECK(contract.vote(newcomer.address, newcomer.hex, 5, height) == accepted);
    CHECK(contract.send(user.address, delegateCall(newcomer.hex, 3), height).error == accepted);
    CHECK(contract.finish(height) == only(newcomer, 9));
  }

  SECTION("the approval alone gives the key a free slot") {
    CHECK(contract.vote(kCreator, newcomer.hex, 1, height) == accepted);
    CHECK(contract.finish(height) == only(newcomer, 1));
    contract.ok(kCreator, undelegateCall(newcomer.hex, 1), height + 1);
    CHECK(contract.finish(height + 1) == only(newcomer, 0));
    CHECK(contract.system().getValidators().size() == 3);
  }

  SECTION("without the vote of the creator the approval is gone") {
    CHECK(contract.vote(kCreator, newcomer.hex, 1, height) == accepted);
    contract.ok(kCreator, undelegateCall(newcomer.hex, 1), height);
    CHECK_THAT(contract.vote(newcomer.address, newcomer.hex, 5, height), notApproved);
    // A validator that has votes of its own does not need the approval any more.
    CHECK(contract.send(kCreator, delegateCall(newcomer.hex, 1), height).error == accepted);
    CHECK(contract.send(newcomer.address, delegateCall(newcomer.hex, 2), height).error == accepted);
    contract.ok(kCreator, undelegateCall(newcomer.hex, 1), height);
    CHECK(contract.send(newcomer.address, delegateCall(newcomer.hex, 3), height).error == accepted);
    CHECK(contract.vote(user.address, newcomer.hex, 4, height) == accepted);
    CHECK(contract.finish(height) == only(newcomer, 9));
    // After it took all its votes back it is a stranger again.
    contract.ok(newcomer.address, undelegateCall(newcomer.hex, 5), height + 1);
    CHECK_THAT(contract.send(newcomer.address, delegateCall(newcomer.hex, 5), height + 1).error, notApproved);
    CHECK_THAT(contract.vote(user.address, newcomer.hex, 1, height + 1), notRegistered);
  }

  SECTION("a genesis validator is approved until the creator removes its marker") {
    CHECK(contract.vote(all[0].address, all[0].hex, 5, height) == accepted);
    contract.ok(kCreator, undelegateCall(all[1].hex, 1), height);
    CHECK_THAT(contract.vote(all[1].address, all[1].hex, 5, height), notApproved);
    CHECK(contract.vote(kCreator, all[2].hex, 2, height) == accepted);
    CHECK(contract.vote(all[2].address, all[2].hex, 5, height) == accepted);
    Updates expected{{all[0].key, 5}, {all[1].key, 0}, {all[2].key, 7}};
    CHECK(contract.finish(height) == expected);
  }

  SECTION("the creator can be a validator itself") {
    Contract own(hexKeys(pick({0})), 1, all[4].address);
    CHECK(own.vote(all[4].address, all[4].hex, 5, height) == accepted);
    CHECK_THAT(own.vote(all[3].address, all[3].hex, 5, height), notApproved);
    CHECK(own.finish(height) == only(all[4], 5));
  }

  SECTION("the creator cannot vote for a key that nobody can have") {
    const std::string noPoint = Hex::fromBytes(numberedKey(1)).get();
    CHECK_THAT(contract.vote(kCreator, noPoint, 1, height), Catch::Matchers::ContainsSubstring("Invalid PubKey"));
    CHECK(contract.finish(height).empty());
  }

  SECTION("a simulated approval is not an approval") {
    contract.ok(kCreator, call("stake()"), height, uint256_t(kVote));
    REQUIRE(contract.send(kCreator, delegateCall(newcomer.hex, 1), height, 0, 1'000'000, true).error == accepted);
    CHECK_THAT(contract.vote(newcomer.address, newcomer.hex, 5, height), notApproved);
    CHECK(contract.finish(height).empty());
  }

  SECTION("the approval is still there after a restart") {
    CHECK(contract.vote(kCreator, newcomer.hex, 1, height) == accepted);
    contract.finish(height);
    DB saved(SDKTestSuite::createTestDumpPath("validatorApproval"));
    REQUIRE(saved.putBatch(contract.system().dump()));
    contract.contracts.at(kSystem) = std::make_unique<SystemContract>(kSystem, saved);
    CHECK_THAT(contract.vote(user.address, user.hex, 5, height + 1), notApproved);
    CHECK(contract.vote(newcomer.address, newcomer.hex, 5, height + 1) == accepted);
    CHECK(contract.finish(height + 1) == only(newcomer, 6));
  }

  SECTION("up to the last legacy height nothing changes") {
    Contract old(pick({0, 1, 2}));
    CHECK_THAT(old.vote(kCreator, newcomer.hex, 1, kLegacy), notRegistered);
    CHECK(old.vote(newcomer.address, newcomer.hex, 5, kLegacy) == accepted);
    old.finish(kLegacy);
    // A validator from that time stays registered.
    {
      ContractGlobals::Scope block(Address{}, Hash{}, static_cast<uint64_t>(kActive), 0);
      old.system().prepareAccountingActivationBlock();
    }
    CHECK(old.vote(newcomer.address, newcomer.hex, 2, kActive) == accepted);
    CHECK_THAT(old.vote(user.address, user.hex, 2, kActive), notApproved);
  }
}
