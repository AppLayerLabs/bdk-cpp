// SPDX-License-Identifier: MIT
//
// From height 11 the
// native map rollback work is bounded by the entries a transaction touches.
//
// Up to height 10 every nested native frame copied every registered
// SafeUnorderedMap whose owner was live, and every root copied every map that
// had ever exposed a mutable alias (ERC20 transfers and the DB-load
// constructors do). ERC20 approve/transferFrom and ERC721 setApprovalForAll
// also journaled the owner's whole inner map. From height 11 a host keeps map
// rollback state for its own transaction only: a nested frame captures the
// entries aliased earlier in the transaction plus a first-touch undo log, and
// the allowance/operator writes journal a single inner entry.
//
// This file checks:
//   * bounded work at height 11: a deterministic copy count on a 200,000-entry
//     map, and timings of nested native calls, approve, transferFrom and
//     setApprovalForAll on worlds with 200,000 holders and 100,000-entry inner
//     maps against the same calls on a one-entry world;
//   * the height 10 -> 11 crossover with registrations left by legacy heights;
//   * exactness pins: child failure after a parent write through an alias,
//     an alias that outlives its frame, root failure, discarded simulation,
//     allowance and operator rollback, and maps whose owner is created (and
//     destroyed) inside the transaction. Each pin holds at height 10 (legacy
//     code path) and at height 11 with identical errors, gas, events and state.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/erc721test.h"
#include "contract/templates/standards/erc20.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace alias_journal {

// Test-only access to the production allowance and operator maps.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
struct E20Allowed { friend auto memberOf(E20Allowed); };
template struct Steal<E20Allowed, &ERC20::allowed_>;
struct N721Operators { friend auto memberOf(N721Operators); };
template struct Steal<N721Operators, &ERC721::operatorAddressApprovals_>;
// The transaction journal of those maps (first values of changed outer entries).
using AllowedMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, uint256_t, SafeHash>>;
using OperatorMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, bool, SafeHash>>;
struct AllowedJournal { friend auto memberOf(AllowedJournal); };
template struct Steal<AllowedJournal, &AllowedMap::copy_>;
struct OperatorJournal { friend auto memberOf(OperatorJournal); };
template struct Steal<OperatorJournal, &OperatorMap::copy_>;

constexpr uint64_t kChain = 1;

Address at(uint64_t n) {
  Bytes raw(20, 0);
  for (int i = 0; i < 8; ++i) raw[19 - i] = static_cast<uint8_t>(n >> (8 * i));
  return Address(raw);
}

const Address kSender = at(0xb01);
const Address kOwner = at(0xb02);
const Address kSink = at(0xb03);
const Address kProbe = at(0xc01);
const Address kToken = at(0xc02);
const Address kNft = at(0xc03);

Address holderAt(uint64_t i) { return at(0x100000000ULL + i); }
Address spenderAt(uint64_t i) { return at(0x200000000ULL + i); }
Address operatorAt(uint64_t i) { return at(0x300000000ULL + i); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

// A map value that counts its copies, so map-copy work is observed exactly.
struct Counted {
  uint64_t value = 0;
  static inline uint64_t copies = 0;
  Counted() = default;
  explicit Counted(uint64_t initial) : value(initial) {}
  Counted(const Counted& other) : value(other.value) { ++copies; }
  Counted(Counted&&) = default;
  Counted& operator=(const Counted&) = default;
  Counted& operator=(Counted&&) = default;
  bool operator==(const Counted&) const = default;
};

using Values = boost::unordered_flat_map<uint64_t, uint64_t, SafeHash>;
using CountedRaw = boost::unordered_flat_map<uint64_t, Counted, SafeHash>;

CountedRaw makeCounted(uint64_t size) {
  CountedRaw raw;
  raw.reserve(size);
  for (uint64_t key = 0; key < size; ++key) raw.try_emplace(key, key);
  return raw;
}

std::string render(const Values& values) {
  std::map<uint64_t, uint64_t> sorted(values.begin(), values.end());
  std::ostringstream out;
  for (const auto& [key, value] : sorted) out << key << '=' << value << ';';
  return out.str();
}

const Values kInitialValues{{1, 7}, {2, 20}, {3, 30}};

// ---------------------------------------------------------------------------
// Test-only native contract. Its methods reproduce the alias and frame shapes
// of the earlier map alias tests and drive the production ERC20/ERC721 methods
// through nested native frames.
class AliasJournalProbe final : public DynamicContract {
  public:
    SafeUnorderedMap<uint64_t, uint64_t> values;
    SafeUnorderedMap<uint64_t, Counted> big;
    uint64_t* cached = nullptr; // Deliberately transient alias, used within one transaction.
    std::string observed;
    uint64_t frameCopies = 0;
    Address spawned;
    ERC20* tokenObject = nullptr;
    ERC721* nftObject = nullptr;

    AliasJournalProbe(const Address& self, const Address& creator, uint64_t chain, uint64_t bigSize)
      : DynamicContract("AliasJournalProbe", self, creator, chain),
        values(this, kInitialValues), big(this, makeCounted(bigSize)) {
      values.commit();
      big.commit();
      values.enableRegister();
      big.enableRegister();
      registerContractFunctions();
    }

    uint64_t peek() const { return 0; }

    void act(const uint64_t& operation) {
      const Address self = getContractAddress();
      switch (operation) {
        case 1: // Parent writes through an alias, child fails, parent observes.
          cached = &values.at(1);
          *cached = 8;
          values.insert_or_assign(uint64_t(2), uint64_t(21));
          try {
            callContractFunction(self, &AliasJournalProbe::act, uint64_t(2));
          } catch (const std::exception&) {
            // The native failure poisons the root; the body may still observe.
          }
          observed = render(values.get());
          *cached = 10;
          return;
        case 2: // Child of 1: raw write through the parent's alias plus API changes.
          *cached = 9;
          values.erase(uint64_t(3));
          values.insert_or_assign(uint64_t(4), uint64_t(40));
          values[uint64_t(2)] = 22;
          {
            uint64_t& five = values[uint64_t(5)];
            five = 50;
          }
          throw DynamicException("alias journal child failure");
        case 3: // Root failure after alias and API changes.
          cached = &values.at(1);
          *cached = 14;
          values.erase(uint64_t(2));
          values[uint64_t(6)] = 60;
          throw DynamicException("alias journal root failure");
        case 4: // Successful parent and child writing through one alias.
          cached = &values.at(1);
          *cached = 11;
          callContractFunction(self, &AliasJournalProbe::act, uint64_t(5));
          *cached = 13;
          observed = render(values.get());
          return;
        case 5:
          *cached = 12;
          values.insert_or_assign(uint64_t(7), uint64_t(70));
          values.erase(uint64_t(2));
          return;
        case 6: // An alias handed out by a successful child outlives its frame.
          callContractFunction(self, &AliasJournalProbe::act, uint64_t(7));
          try {
            callContractFunction(self, &AliasJournalProbe::act, uint64_t(8));
          } catch (const std::exception&) {
            // Observe the failed sibling's rollback below.
          }
          observed = render(values.get());
          *cached = 33;
          return;
        case 7:
          cached = &values.at(3);
          *cached = 31;
          return;
        case 8:
          *cached = 32;
          values[uint64_t(8)] = 80;
          throw DynamicException("alias journal sibling failure");
        case 10: // Expose a mutable alias of the large map.
          (void)big[uint64_t(0)];
          return;
        case 11: // Four nested frames; count map value copies made by them.
          Counted::copies = 0;
          for (int i = 0; i < 4; ++i) (void)callContractViewFunction(self, &AliasJournalProbe::peek);
          frameCopies = Counted::copies;
          return;
        case 12: // Same, after aliasing one entry in this transaction.
          big[uint64_t(0)].value += 1;
          Counted::copies = 0;
          for (int i = 0; i < 4; ++i) (void)callContractViewFunction(self, &AliasJournalProbe::peek);
          frameCopies = Counted::copies;
          return;
        default:
          throw DynamicException("unknown alias journal operation");
      }
    }

    void poke(const Address& token, const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) (void)callContractViewFunction(token, &ERC20::balanceOf, kSink);
    }

    void approveN(const Address& token, const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        (void)callContractFunction(token, &ERC20::approve, spenderAt(i), uint256_t(i + 1));
      }
    }

    void pullN(const Address& token, const Address& owner, const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        (void)callContractFunction(token, &ERC20::transferFrom, owner, kSink, uint256_t(1));
      }
    }

    void operatorN(const Address& nft, const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(i), true);
      }
    }

    void allowanceCase(const Address& token, const uint64_t& operation) {
      const Address self = getContractAddress();
      if (operation == 1) {
        (void)callContractFunction(token, &ERC20::approve, spenderAt(0), uint256_t(5));
        try {
          callContractFunction(self, &AliasJournalProbe::allowanceChild, token);
        } catch (const std::exception&) {
          // Observe the failed child's rollback below.
        }
        // Read directly: a host call would refuse after the poisoning failure.
        const uint256_t first = tokenObject->allowance(self, spenderAt(0));
        const uint256_t second = tokenObject->allowance(self, spenderAt(1));
        observed = first.str() + "," + second.str();
        return;
      }
      if (operation == 2) {
        // kSink never approved this probe: the subtraction underflows.
        try {
          (void)callContractFunction(token, &ERC20::transferFrom, kSink, kOwner, uint256_t(1));
        } catch (const std::exception&) {
          // Observe that no provisional allowance entry survived.
        }
        const auto& allowed = std::as_const(tokenObject->*memberOf(E20Allowed{}));
        observed = allowed.contains(kSink) ? "created" : "absent";
        return;
      }
      if (operation == 3) {
        (void)callContractFunction(token, &ERC20::approve, spenderAt(0), uint256_t(5));
        (void)callContractFunction(token, &ERC20::approve, spenderAt(2), uint256_t(9));
        return;
      }
      throw DynamicException("unknown alias journal allowance operation");
    }

    void allowanceChild(const Address& token) {
      (void)callContractFunction(token, &ERC20::approve, spenderAt(0), uint256_t(6));
      (void)callContractFunction(token, &ERC20::approve, spenderAt(1), uint256_t(7));
      throw DynamicException("alias journal allowance child failure");
    }

    void operatorCase(const Address& nft, const uint64_t& operation) {
      const Address self = getContractAddress();
      if (operation == 1) {
        callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(0), true);
        try {
          callContractFunction(self, &AliasJournalProbe::operatorChild, nft);
        } catch (const std::exception&) {
          // Observe the failed child's rollback below.
        }
        // Read directly: a host call would refuse after the poisoning failure.
        const bool first = nftObject->isApprovedForAll(self, operatorAt(0));
        const bool second = nftObject->isApprovedForAll(self, operatorAt(1));
        observed = std::string(first ? "1" : "0") + "," + (second ? "1" : "0");
        return;
      }
      if (operation == 2) {
        callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(0), false);
        callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(2), true);
        return;
      }
      throw DynamicException("unknown alias journal operator operation");
    }

    void operatorChild(const Address& nft) {
      callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(0), false);
      callContractFunction(nft, &ERC721::setApprovalForAll, operatorAt(1), true);
      throw DynamicException("alias journal operator child failure");
    }

    void spawn(const uint64_t& mode) {
      if (mode == 3) {
        try {
          callContractFunction(getContractAddress(), &AliasJournalProbe::spawnChild);
        } catch (const std::exception&) {
          // The created owner and its maps are discarded with the child.
        }
        values.insert_or_assign(uint64_t(9), uint64_t(90));
        observed = render(values.get());
        return;
      }
      spawned = callCreateContract<ERC20>(std::string("Spawned"), std::string("SPW"), uint8_t(18), uint256_t(1000));
      (void)callContractFunction(spawned, &ERC20::transfer, kSink, uint256_t(10));
      (void)callContractFunction(spawned, &ERC20::approve, kOwner, uint256_t(4));
      if (mode == 1) throw DynamicException("alias journal spawn root failure");
    }

    void spawnChild() {
      spawned = callCreateContract<ERC20>(std::string("Spawned"), std::string("SPW"), uint8_t(18), uint256_t(1000));
      (void)callContractFunction(spawned, &ERC20::transfer, kSink, uint256_t(10));
      values[uint64_t(1)] = 99;
      throw DynamicException("alias journal spawn child failure");
    }

  private:
    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("act", &AliasJournalProbe::act, FunctionTypes::NonPayable, this),
        std::make_tuple("peek", &AliasJournalProbe::peek, FunctionTypes::View, this),
        std::make_tuple("poke", &AliasJournalProbe::poke, FunctionTypes::NonPayable, this),
        std::make_tuple("approveN", &AliasJournalProbe::approveN, FunctionTypes::NonPayable, this),
        std::make_tuple("pullN", &AliasJournalProbe::pullN, FunctionTypes::NonPayable, this),
        std::make_tuple("operatorN", &AliasJournalProbe::operatorN, FunctionTypes::NonPayable, this),
        std::make_tuple("allowanceCase", &AliasJournalProbe::allowanceCase, FunctionTypes::NonPayable, this),
        std::make_tuple("allowanceChild", &AliasJournalProbe::allowanceChild, FunctionTypes::NonPayable, this),
        std::make_tuple("operatorCase", &AliasJournalProbe::operatorCase, FunctionTypes::NonPayable, this),
        std::make_tuple("operatorChild", &AliasJournalProbe::operatorChild, FunctionTypes::NonPayable, this),
        std::make_tuple("spawn", &AliasJournalProbe::spawn, FunctionTypes::NonPayable, this),
        std::make_tuple("spawnChild", &AliasJournalProbe::spawnChild, FunctionTypes::NonPayable, this));
    }
};

// ---------------------------------------------------------------------------
const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("aliasJournalStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "alias-journal-storage");
  return chain.storage();
}

enum class Mode { Commit, Fail, Discard };

struct Outcome {
  std::optional<std::string> error;
  uint256_t gasLeft = 0;
  std::string events;
};

std::string renderEvents(const std::vector<Event>& events) {
  std::ostringstream out;
  for (const auto& event : events) {
    out << event.getAddress().hex().get() << ':';
    for (const auto& topic : event.getTopics()) out << topic.hex().get() << ',';
    out << Hex::fromBytes(event.getData()).get() << ';';
  }
  return out.str();
}

uint64_t nextWorld() {
  static uint64_t sequence = 0;
  return ++sequence;
}

// A world of directly deployed native contracts driven through ContractHost.
struct World {
  std::string root;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType createFuncs;
  int64_t height;
  uint64_t randomness = 1;

  World(const std::string& name, int64_t worldHeight)
    : root(SDKTestSuite::createTestDumpPath(name + std::to_string(nextWorld()))), height(worldHeight) {
    for (const auto& who : {kSender, kOwner, kSink}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t("1000000000000000000000"), uint64_t(0)));
    }
  }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    T& ref = *contract;
    contracts.emplace(address, std::move(contract));
    return ref;
  }

  void addContractManager() {
    ERC20::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<ERC20>>(createFuncs);
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()));
  }

  ExecutionContext context(const Address& origin) {
    return ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(50'000'000).txIndex(0).blockCoinbase(Address{})
      .txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
  }

  Outcome run(const Address& from, const Address& to, const Bytes& input, Mode mode,
              const std::function<void()>& afterBody = nullptr) {
    ++randomness;
    Outcome out;
    auto ctx = context(from);
    ContractHost host(nullptr, sharedStorage(), Hash(uint256_t(randomness)), ctx,
                      mode == Mode::Discard ? ContractHost::ExecutionMode::Simulation
                                            : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(10'000'000);
    try {
      host.stage(EncodedCallMessage(from, to, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      out.error = std::string(failure.what());
    }
    out.gasLeft = static_cast<uint256_t>(gas);
    out.events = renderEvents(ctx.getEvents());
    if (afterBody) afterBody();
    if (mode == Mode::Discard) {
      host.finalize(ContractHost::Outcome::DiscardSimulation);
    } else if (mode == Mode::Commit && !out.error.has_value()) {
      host.finalize(ContractHost::Outcome::Success);
    } else {
      host.finalize(ContractHost::Outcome::Failure);
    }
    return out;
  }

  void commit(const Address& from, const Address& to, const Bytes& input) {
    const auto out = run(from, to, input, Mode::Commit);
    INFO("setup body error: " << out.error.value_or(std::string()));
    REQUIRE_FALSE(out.error.has_value());
  }
};

// Persisted rows exactly as ERC20::dump writes them, loaded through the
// production DB constructor (the node-restart path).
ERC20& loadToken(World& world, uint64_t holders, uint64_t spenders) {
  ERC20 seed("AliasJournal", "TK6", uint8_t(18), uint256_t("1000000000000000000000"), kToken, kOwner, kChain);
  DBBatch batch = seed.dump();
  const Bytes balances = seed.getNewPrefix("balances_");
  for (uint64_t i = 0; i < holders; ++i) batch.push_back(holderAt(i), Utils::uintToBytes(uint256_t(1)), balances);
  const Bytes allowed = seed.getNewPrefix("allowed_");
  const auto allowance = [&](const Address& owner, const Address& spender, const uint256_t& value) {
    Bytes key = owner.asBytes();
    Utils::appendBytes(key, spender.asBytes());
    batch.push_back(key, UintConv::uint256ToBytes(value), allowed);
  };
  for (uint64_t i = 0; i < spenders; ++i) {
    allowance(kProbe, spenderAt(i), uint256_t(1));
    allowance(kOwner, spenderAt(i), uint256_t(1));
  }
  allowance(kOwner, kProbe, uint256_t(1'000'000));
  allowance(kOwner, kSender, uint256_t(1'000'000));
  DB db(world.root + "/token");
  REQUIRE(db.putBatch(batch));
  return world.deploy(kToken, std::make_unique<ERC20>(kToken, db));
}

ERC721Test& loadNft(World& world, uint64_t operators) {
  ERC721Test seed("AliasJournalNft", "TK6N", uint64_t(100), kNft, kOwner, kChain);
  DBBatch batch = seed.dump();
  const Bytes prefix = seed.getNewPrefix("operatorAddressApprovals_");
  for (uint64_t i = 0; i < operators; ++i) {
    for (const auto& owner : {kProbe, kOwner}) {
      Bytes key = owner.asBytes();
      Utils::appendBytes(key, operatorAt(i).asBytes());
      batch.push_back(key, Bytes{1}, prefix);
    }
  }
  DB db(world.root + "/nft");
  REQUIRE(db.putBatch(batch));
  return world.deploy(kNft, std::make_unique<ERC721Test>(kNft, db));
}

struct TokenWorld {
  World world;
  AliasJournalProbe& probe;
  ERC20& token;
  ERC721Test& nft;
  TokenWorld(const std::string& name, int64_t height, uint64_t holders, uint64_t inner)
    : world(name, height),
      probe(world.deploy(kProbe, std::make_unique<AliasJournalProbe>(kProbe, kSender, kChain, 0))),
      token(loadToken(world, holders, inner)),
      nft(loadNft(world, inner)) {
    ERC20::registerContract();
    ERC721Test::registerContract();
    probe.tokenObject = &token;
    probe.nftObject = &nft;
  }
};

double fastest(World& world, const Address& from, const Address& to, const Bytes& input) {
  double best = 1e9;
  for (int round = 0; round < 3; ++round) {
    const auto start = std::chrono::steady_clock::now();
    const auto out = world.run(from, to, input, Mode::Commit);
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    INFO("timed body error: " << out.error.value_or(std::string()));
    REQUIRE_FALSE(out.error.has_value());
    best = std::min(best, elapsed.count());
  }
  return best;
}

std::string allowanceOf(ERC20& token, const Address& owner, const Address& spender) {
  const auto& allowed = std::as_const(token.*memberOf(E20Allowed{}));
  const auto outer = allowed.find(owner);
  if (outer == allowed.cend()) return "none";
  const auto inner = outer->second.find(spender);
  return inner == outer->second.cend() ? "none" : inner->second.str();
}

std::string operatorOf(ERC721Test& nft, const Address& owner, const Address& operatorAddress) {
  const auto& operators = std::as_const(nft.*memberOf(N721Operators{}));
  const auto outer = operators.find(owner);
  if (outer == operators.cend()) return "none";
  const auto inner = outer->second.find(operatorAddress);
  return inner == outer->second.cend() ? "none" : (inner->second ? "1" : "0");
}

// One exactness scenario in a fresh small world at `height`.
struct Observation {
  Outcome outcome;
  std::string observed;
  std::string values;
  std::string allowances;
  std::string operators;
  size_t contracts = 0;
  std::string spawnedRows;
};

Observation observe(int64_t height, const Bytes& input, Mode mode, bool withManager = false) {
  TokenWorld fixture("aliasJournalExact", height, 1, 1);
  if (withManager) fixture.world.addContractManager();
  const size_t before = fixture.world.contracts.size();
  Observation result;
  result.outcome = fixture.world.run(kSender, kProbe, input, mode);
  result.observed = fixture.probe.observed;
  result.values = render(fixture.probe.values.get());
  for (const auto& owner : {kProbe, kOwner, kSink}) {
    for (const auto& spender : {spenderAt(0), spenderAt(1), spenderAt(2), kProbe}) {
      result.allowances += allowanceOf(fixture.token, owner, spender) + ";";
    }
    for (const auto& op : {operatorAt(0), operatorAt(1), operatorAt(2)}) {
      result.operators += operatorOf(fixture.nft, owner, op) + ";";
    }
  }
  result.contracts = fixture.world.contracts.size() - before;
  if (result.contracts != 0 && fixture.world.contracts.contains(fixture.probe.spawned)) {
    for (const auto& put : fixture.world.contracts.at(fixture.probe.spawned)->dump().getPuts()) {
      result.spawnedRows += Hex::fromBytes(put.key).get() + "=" + Hex::fromBytes(put.value).get() + ";";
    }
  }
  return result;
}

// One line per scenario and height with every observable, including gas left
// (gas is not compared across heights: other rules price height 11
// differently). The tests-only baseline and the implementation print these
// lines from the same test source, so that the two outputs can be compared.
void fingerprint(const std::string& scenario, int64_t height, const Observation& seen) {
  std::cout << "Alias journal fingerprint " << scenario << " h" << height << " error=" << seen.outcome.error.value_or("-")
       << " gasLeft=" << seen.outcome.gasLeft.str() << " events=" << seen.outcome.events
       << " observed=" << seen.observed << " values=" << seen.values << " allowances=" << seen.allowances
       << " operators=" << seen.operators << " contracts=" << seen.contracts << " spawned=" << seen.spawnedRows
            << std::endl;
}

// Height 10 runs the unchanged legacy path; height 11 must give the same answer.
void requireSameAtBothHeights(const Observation& legacy, const Observation& activated) {
  CHECK(legacy.outcome.error.has_value() == activated.outcome.error.has_value());
  CHECK(legacy.outcome.error.value_or("") == activated.outcome.error.value_or(""));
  CHECK(legacy.outcome.events == activated.outcome.events);
  CHECK(legacy.observed == activated.observed);
  CHECK(legacy.values == activated.values);
  CHECK(legacy.allowances == activated.allowances);
  CHECK(legacy.operators == activated.operators);
  CHECK(legacy.contracts == activated.contracts);
}

constexpr uint64_t kLarge = 200'000;

} // namespace alias_journal

TEST_CASE("A nested frame copies only map entries aliased in its own transaction from height 11",
          "[regression][alias-journal][bounded]") {
  using namespace alias_journal;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    DYNAMIC_SECTION("height " << height) {
      World world("aliasJournalCopies", height);
      auto& probe = world.deploy(kProbe, std::make_unique<AliasJournalProbe>(kProbe, kSender, kChain, kLarge));
      world.commit(kSender, kProbe, call("act(uint64)", uint64_t(10)));
      world.commit(kSender, kProbe, call("act(uint64)", uint64_t(11)));
      const uint64_t unrelated = probe.frameCopies;
      world.commit(kSender, kProbe, call("act(uint64)", uint64_t(12)));
      const uint64_t aliased = probe.frameCopies;
      INFO("copies by four nested frames: after an earlier alias " << unrelated
           << ", after an alias in the same transaction " << aliased);
      CHECK(std::as_const(probe.big).at(0).value == 1);
      if (height == 10) {
        // Legacy pin: every nested frame still copies the whole map.
        CHECK(unrelated >= 4 * kLarge);
        CHECK(aliased >= 4 * kLarge);
      } else {
        // Bounded: nothing aliased in this transaction, then one entry per frame.
        CHECK(unrelated == 0);
        CHECK(aliased <= 16);
      }
    }
  }
}

TEST_CASE("Registrations left by heights up to 10 are inert at height 11",
          "[regression][alias-journal][crossover]") {
  using namespace alias_journal;
  World world("aliasJournalCrossover", 10);
  auto& probe = world.deploy(kProbe, std::make_unique<AliasJournalProbe>(kProbe, kSender, kChain, kLarge));
  // Height 10: a persistent legacy alias registration, then legacy frame copies.
  world.commit(kSender, kProbe, call("act(uint64)", uint64_t(10)));
  world.commit(kSender, kProbe, call("act(uint64)", uint64_t(11)));
  CHECK(probe.frameCopies >= 4 * kLarge);
  const auto legacyFailure = world.run(kSender, kProbe, call("act(uint64)", uint64_t(3)), Mode::Commit);
  CHECK(legacyFailure.error.has_value());
  CHECK(render(probe.values.get()) == render(kInitialValues));

  world.height = 11;
  SECTION("the first height-11 transaction copies nothing of the legacy-registered map") {
    world.commit(kSender, kProbe, call("act(uint64)", uint64_t(11)));
    CHECK(probe.frameCopies == 0);
    world.commit(kSender, kProbe, call("act(uint64)", uint64_t(11)));
    CHECK(probe.frameCopies == 0);
  }
  SECTION("the first height-11 transaction rolls back exactly") {
    const auto failure = world.run(kSender, kProbe, call("act(uint64)", uint64_t(3)), Mode::Commit);
    CHECK(failure.error.has_value());
    CHECK(failure.error == legacyFailure.error);
    std::cout << "Alias journal fingerprint crossover root failure h10 gasLeft=" << legacyFailure.gasLeft.str()
              << " h11 gasLeft=" << failure.gasLeft.str() << std::endl;
    CHECK(render(probe.values.get()) == render(kInitialValues));
    const auto child = world.run(kSender, kProbe, call("act(uint64)", uint64_t(1)), Mode::Commit);
    CHECK(child.error.has_value());
    CHECK(probe.observed == "1=8;2=21;3=30;");
    CHECK(render(probe.values.get()) == render(kInitialValues));
    world.commit(kSender, kProbe, call("act(uint64)", uint64_t(4)));
    CHECK(render(probe.values.get()) == "1=13;3=30;7=70;");
  }
}

TEST_CASE("Nested native calls and allowance writes do not grow with map size at height 11",
          "[regression][alias-journal][bounded]") {
  using namespace alias_journal;
  TokenWorld small("aliasJournalSmall", 11, 1, 1);
  TokenWorld large("aliasJournalLarge", 11, kLarge, kLarge / 2);
  REQUIRE(std::as_const(large.token.*memberOf(E20Allowed{})).at(kOwner).size() == kLarge / 2 + 2);
  REQUIRE(std::as_const(large.nft.*memberOf(N721Operators{})).at(kProbe).size() == kLarge / 2);

  struct Case { std::string name; Address from; Address to; Bytes input; };
  const std::vector<Case> cases{
    {"8 nested balanceOf calls", kSender, kProbe, call("poke(address,uint64)", kToken, uint64_t(8))},
    {"8 nested approve calls", kSender, kProbe, call("approveN(address,uint64)", kToken, uint64_t(8))},
    {"8 nested transferFrom calls", kSender, kProbe,
     call("pullN(address,address,uint64)", kToken, kOwner, uint64_t(8))},
    {"8 nested setApprovalForAll calls", kSender, kProbe, call("operatorN(address,uint64)", kNft, uint64_t(8))},
    {"direct approve", kOwner, kToken, call("approve(address,uint256)", kSink, uint256_t(3))},
    {"direct transferFrom", kSender, kToken,
     call("transferFrom(address,address,uint256)", kOwner, kSink, uint256_t(1))},
    {"direct setApprovalForAll", kOwner, kNft, call("setApprovalForAll(address,bool)", kSink, true)},
  };
  for (const auto& entry : cases) {
    const double one = fastest(small.world, entry.from, entry.to, entry.input);
    const double many = fastest(large.world, entry.from, entry.to, entry.input);
    INFO(entry.name << ": fastest of 3 with one entry " << one << " s, with "
         << kLarge << " holders and " << kLarge / 2 << "-entry inner maps " << many << " s");
    std::cout << "Alias journal timing " << entry.name << " one=" << one << " large=" << many << std::endl;
    // Same work on both worlds from height 11. The legacy code copies every
    // registered map at the root and in each frame (tens of milliseconds
    // here); the margin is wide enough for ASan/UBSan and slower hosts.
    CHECK(many < one * 10 + 0.001);
  }
  // Same resulting entries in both worlds.
  CHECK(allowanceOf(small.token, kProbe, spenderAt(7)) == allowanceOf(large.token, kProbe, spenderAt(7)));
  CHECK(allowanceOf(small.token, kOwner, kSink) == allowanceOf(large.token, kOwner, kSink));
  CHECK(allowanceOf(small.token, kOwner, kProbe) == allowanceOf(large.token, kOwner, kProbe));
  CHECK(allowanceOf(small.token, kOwner, kSender) == allowanceOf(large.token, kOwner, kSender));
  CHECK(operatorOf(small.nft, kProbe, operatorAt(7)) == operatorOf(large.nft, kProbe, operatorAt(7)));
  CHECK(operatorOf(small.nft, kOwner, kSink) == operatorOf(large.nft, kOwner, kSink));
  CHECK(small.token.balanceOf(kSink) == large.token.balanceOf(kSink));
}

TEST_CASE("Approve, transferFrom and setApprovalForAll journal one inner entry from height 11",
          "[regression][alias-journal][bounded]") {
  using namespace alias_journal;
  constexpr uint64_t kInner = 20'000;
  struct Case { std::string name; Address from; Address to; Bytes input; Address owner; bool operators; };
  const std::vector<Case> cases{
    {"approve", kOwner, kToken, call("approve(address,uint256)", kSink, uint256_t(3)), kOwner, false},
    {"transferFrom", kSender, kToken, call("transferFrom(address,address,uint256)", kOwner, kSink, uint256_t(1)),
     kOwner, false},
    {"setApprovalForAll", kOwner, kNft, call("setApprovalForAll(address,bool)", kSink, true), kOwner, true},
    {"nested approve", kSender, kProbe, call("approveN(address,uint64)", kToken, uint64_t(2)), kProbe, false},
    {"nested setApprovalForAll", kSender, kProbe, call("operatorN(address,uint64)", kNft, uint64_t(2)), kProbe, true},
  };
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    TokenWorld fixture("aliasJournalInner", height, 1, kInner);
    for (const auto& entry : cases) {
      // Inner entries held by the transaction journal for the owner's outer
      // entry, observed after the body and before the host finalizes.
      size_t journaled = 0;
      bool sawOuter = false;
      const auto out = fixture.world.run(entry.from, entry.to, entry.input, Mode::Commit, [&] {
        if (entry.operators) {
          const auto& journal = (fixture.nft.*memberOf(N721Operators{})).*memberOf(OperatorJournal{});
          if (const auto it = journal.find(entry.owner); it != journal.end() && it->second) {
            sawOuter = true;
            journaled = it->second->size();
          }
        } else {
          const auto& journal = (fixture.token.*memberOf(E20Allowed{})).*memberOf(AllowedJournal{});
          if (const auto it = journal.find(entry.owner); it != journal.end() && it->second) {
            sawOuter = true;
            journaled = it->second->size();
          }
        }
      });
      INFO("height " << height << " " << entry.name << ": journaled inner entries " << journaled
           << " of " << kInner << "; body error " << out.error.value_or(std::string()));
      std::cout << "Alias journal entries h" << height << " " << entry.name << " outer=" << sawOuter
                << " inner=" << journaled << std::endl;
      REQUIRE_FALSE(out.error.has_value());
      if (height == 10) {
        CHECK(sawOuter);              // Legacy pin: the owner's whole inner map is journaled.
        CHECK(journaled >= kInner);
      } else {
        CHECK(journaled <= 1);        // Bounded: at most the written entry.
      }
    }
  }
}

TEST_CASE("Alias journal rollback stays exact: heights 10 and 11 give identical results",
          "[regression][alias-journal][exact]") {
  using namespace alias_journal;
  const auto act = [](uint64_t operation) { return call("act(uint64)", operation); };
  const auto both = [](const Bytes& input, Mode mode, bool withManager = false) {
    auto result = std::make_pair(observe(10, input, mode, withManager), observe(11, input, mode, withManager));
    const std::string name = "mode-" + std::to_string(int(mode)) + "-input-" + Hex::fromBytes(input).get();
    fingerprint(name, 10, result.first);
    fingerprint(name, 11, result.second);
    return result;
  };

  SECTION("child failure after a parent write through an alias") {
    const auto [legacy, activated] = both(act(1), Mode::Commit);
    requireSameAtBothHeights(legacy, activated);
    CHECK(activated.outcome.error.has_value());
    CHECK(activated.observed == "1=8;2=21;3=30;");
    CHECK(activated.values == render(kInitialValues));
  }
  SECTION("the same in a discarded simulation") {
    const auto [legacy, activated] = both(act(1), Mode::Discard);
    requireSameAtBothHeights(legacy, activated);
    CHECK(activated.observed == "1=8;2=21;3=30;");
    CHECK(activated.values == render(kInitialValues));
  }
  SECTION("root failure after alias and API writes") {
    const auto [legacy, activated] = both(act(3), Mode::Commit);
    requireSameAtBothHeights(legacy, activated);
    CHECK(activated.outcome.error.has_value());
    CHECK(activated.values == render(kInitialValues));
  }
  SECTION("successful parent and child through one alias commit") {
    const auto [legacy, activated] = both(act(4), Mode::Commit);
    requireSameAtBothHeights(legacy, activated);
    CHECK_FALSE(activated.outcome.error.has_value());
    CHECK(activated.observed == "1=13;3=30;7=70;");
    CHECK(activated.values == "1=13;3=30;7=70;");
  }
  SECTION("successful body discarded as a simulation or failed late") {
    for (const auto mode : {Mode::Discard, Mode::Fail}) {
      const auto [legacy, activated] = both(act(4), mode);
      requireSameAtBothHeights(legacy, activated);
      CHECK_FALSE(activated.outcome.error.has_value());
      CHECK(activated.observed == "1=13;3=30;7=70;");
      CHECK(activated.values == render(kInitialValues));
    }
  }
  SECTION("an alias that outlives its frame is restored at a failed sibling") {
    const auto [legacy, activated] = both(act(6), Mode::Commit);
    requireSameAtBothHeights(legacy, activated);
    CHECK(activated.outcome.error.has_value());
    CHECK(activated.observed == "1=7;2=20;3=31;");
    CHECK(activated.values == render(kInitialValues));
  }
  SECTION("allowance entries after a failed child, an underflow and a commit") {
    const auto failed = both(call("allowanceCase(address,uint64)", kToken, uint64_t(1)), Mode::Commit);
    requireSameAtBothHeights(failed.first, failed.second);
    CHECK(failed.second.outcome.error.has_value());
    CHECK(failed.second.observed == "5,0");
    const auto underflow = both(call("allowanceCase(address,uint64)", kToken, uint64_t(2)), Mode::Commit);
    requireSameAtBothHeights(underflow.first, underflow.second);
    CHECK(underflow.second.observed == "absent");
    const auto committed = both(call("allowanceCase(address,uint64)", kToken, uint64_t(3)), Mode::Commit);
    requireSameAtBothHeights(committed.first, committed.second);
    CHECK_FALSE(committed.second.outcome.error.has_value());
    const auto discarded = both(call("allowanceCase(address,uint64)", kToken, uint64_t(3)), Mode::Discard);
    requireSameAtBothHeights(discarded.first, discarded.second);
    CHECK(failed.second.allowances == discarded.second.allowances);
    CHECK(committed.second.allowances != discarded.second.allowances);
  }
  SECTION("operator entries after a failed child and a commit") {
    const auto failed = both(call("operatorCase(address,uint64)", kNft, uint64_t(1)), Mode::Commit);
    requireSameAtBothHeights(failed.first, failed.second);
    CHECK(failed.second.outcome.error.has_value());
    CHECK(failed.second.observed == "1,0");
    const auto committed = both(call("operatorCase(address,uint64)", kNft, uint64_t(2)), Mode::Commit);
    requireSameAtBothHeights(committed.first, committed.second);
    CHECK_FALSE(committed.second.outcome.error.has_value());
    CHECK(committed.second.operators != failed.second.operators);
  }
  SECTION("maps whose owner is created inside the transaction") {
    const auto rootFailure = both(call("spawn(uint64)", uint64_t(1)), Mode::Commit, true);
    requireSameAtBothHeights(rootFailure.first, rootFailure.second);
    CHECK(rootFailure.second.outcome.error.has_value());
    CHECK(rootFailure.second.contracts == 0);
    const auto created = both(call("spawn(uint64)", uint64_t(2)), Mode::Commit, true);
    requireSameAtBothHeights(created.first, created.second);
    INFO("spawn body error: " << created.second.outcome.error.value_or(std::string()));
    CHECK_FALSE(created.second.outcome.error.has_value());
    CHECK(created.second.contracts == 1);
    CHECK_FALSE(created.second.spawnedRows.empty());
    const auto childFailure = both(call("spawn(uint64)", uint64_t(3)), Mode::Commit, true);
    requireSameAtBothHeights(childFailure.first, childFailure.second);
    CHECK(childFailure.second.outcome.error.has_value());
    CHECK(childFailure.second.observed == "1=7;2=20;3=30;9=90;");
    CHECK(childFailure.second.contracts == 0);
    CHECK(childFailure.second.values == render(kInitialValues));
  }
}
