// SPDX-License-Identifier: MIT
//
// Single-entry claim writes, from height 11.
// ERC20Wrapper deposit, withdraw and transferTo update a
// claim through setUserBalance. Up to height 10 that copied the touched token's
// whole inner claim map into a local map and wrote it back with
// insert_or_assign, which journals the old inner map (copy_, once per
// transaction) and logs it again in every nested frame: about 2 x H entry
// copies per call for H holders of the token, at flat gas. From height 11 the
// claim is written as the single (token, user) entry (assignNested).
//
// This file checks:
//   * bounded work at height 11: with H = 1,000 holders of one token, the
//     transaction journal holds none of the token's inner entries after a
//     deposit, withdraw or transferTo (H + 1 before the fix);
//   * exactness: heights 10 (legacy path) and 11 give identical errors, gas,
//     events, observed claims and persisted rows for committed, failed-child,
//     failed-root, insufficient-balance and discarded transactions, including
//     zero-value deposits that leave a zero claim, and a height 10 -> 11
//     crossover.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/standards/erc20.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace wrapper_writes {

// Test-only access to the production claim map and its journals.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
using ClaimMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, uint256_t, SafeHash>>;
struct WrapperClaims { friend auto memberOf(WrapperClaims); };
template struct Steal<WrapperClaims, &ERC20Wrapper::tokensAndBalances_>;
struct ClaimJournal { friend auto memberOf(ClaimJournal); };
template struct Steal<ClaimJournal, &ClaimMap::copy_>;
struct ClaimScoped { friend auto memberOf(ClaimScoped); };
template struct Steal<ClaimScoped, &ClaimMap::scoped_>;

constexpr uint64_t kChain = 1;

Address at(uint64_t n) {
  Bytes raw(20, 0);
  for (int i = 0; i < 8; ++i) raw[19 - i] = static_cast<uint8_t>(n >> (8 * i));
  return Address(raw);
}

const Address kSender = at(0xf01);
const Address kSink = at(0xf03);
const Address kProbe = at(0xf11);
const Address kWrapper = at(0xf12);
const Address kTokenA = at(0xf13);
const Address kTokenB = at(0xf14);

Address holderAt(uint64_t i) { return at(0x700000000ULL + i); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

const uint256_t kSupply("1000000000000000000000");

// Inner entries of `token` held whole by the transaction journal (copy_) of
// the claim map: the legacy write journals the token's whole old inner map.
uint64_t wholeInnerJournaled(const ERC20Wrapper& wrapper, const Address& token) {
  const auto& journal = wrapper.*memberOf(WrapperClaims{}).*memberOf(ClaimJournal{});
  const auto it = journal.find(token);
  return (it == journal.end() || !it->second) ? 0 : it->second->size();
}

// Single (token, user) entries held by the nested journal.
uint64_t singleEntriesJournaled(const ERC20Wrapper& wrapper, const Address& token) {
  const auto& scoped = wrapper.*memberOf(WrapperClaims{}).*memberOf(ClaimScoped{});
  if (!scoped) return 0;
  const auto it = scoped->nested.find(token);
  return it == scoped->nested.end() ? 0 : it->second.size();
}

std::string claimOf(const ERC20Wrapper& wrapper, const Address& token, const Address& user) {
  const auto& claims = std::as_const(wrapper.*memberOf(WrapperClaims{}));
  const auto outer = claims.find(token);
  if (outer == claims.cend()) return "none";
  const auto inner = outer->second.find(user);
  return inner == outer->second.cend() ? "none" : inner->second.str();
}

// ---------------------------------------------------------------------------
// Test-only native contract driving the production ERC20Wrapper through
// nested native frames.
class WrapperWriteProbe final : public DynamicContract {
  public:
    ERC20Wrapper* wrapper = nullptr;
    uint64_t wholeJournaled = 0;
    uint64_t singleJournaled = 0;
    std::string observed;

    WrapperWriteProbe(const Address& self, const Address& creator, uint64_t chain)
      : DynamicContract("WrapperWritesProbe", self, creator, chain) {
      registerContractFunctions();
    }

    void setup() {
      (void)callContractFunction(kTokenA, &ERC20::approve, kWrapper, kSupply);
      (void)callContractFunction(kTokenB, &ERC20::approve, kWrapper, kSupply);
    }

    // One wrapper operation on token A, then the journal widths for token A.
    void measure(const uint64_t& operation) {
      if (operation == 1) callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(100));
      if (operation == 2) callContractFunction(kWrapper, &ERC20Wrapper::withdraw, kTokenA, uint256_t(10));
      if (operation == 3) callContractFunction(kWrapper, &ERC20Wrapper::transferTo, kTokenA, kSink, uint256_t(10));
      if (operation == 4) callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(0));
      wholeJournaled = wholeInnerJournaled(*wrapper, kTokenA);
      singleJournaled = singleEntriesJournaled(*wrapper, kTokenA);
    }

    // Exactness scenarios; children (100 + n) fail after their writes.
    void scenario(const uint64_t& operation) {
      switch (operation) {
        case 1: // Parent claims, failed child, observe directly.
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(100));
          callContractFunction(kWrapper, &ERC20Wrapper::withdraw, kTokenA, uint256_t(30));
          tryChild(101);
          observed = claims();
          return;
        case 101:
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(5));
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenB, uint256_t(0));
          callContractFunction(kWrapper, &ERC20Wrapper::transferTo, kTokenA, kSink, uint256_t(50));
          throw DynamicException("wrapper writes child failure");
        case 2: // Root failure after claims, including a zero claim.
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(100));
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenB, uint256_t(0));
          throw DynamicException("wrapper writes root failure");
        case 3: // Committed: deposits (one zero-value on a new token), withdraw, transferTo.
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(100));
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenB, uint256_t(0));
          callContractFunction(kWrapper, &ERC20Wrapper::withdraw, kTokenA, uint256_t(30));
          callContractFunction(kWrapper, &ERC20Wrapper::transferTo, kTokenA, kSink, uint256_t(20));
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(0));
          observed = claims();
          return;
        case 4: // A withdraw above the claim fails in a child.
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(7));
          tryChild(104);
          observed = claims();
          return;
        case 104:
          callContractFunction(kWrapper, &ERC20Wrapper::withdraw, kTokenA, uint256_t(8));
          return;
        default:
          throw DynamicException("unknown wrapper writes operation");
      }
    }

  private:
    void tryChild(uint64_t operation) {
      try {
        callContractFunction(getContractAddress(), &WrapperWriteProbe::scenario, operation);
      } catch (const std::exception&) {
        // The native failure poisons the root; the body observes state directly.
      }
    }

    std::string claims() const {
      const Address self = getContractAddress();
      return claimOf(*wrapper, kTokenA, self) + ";" + claimOf(*wrapper, kTokenB, self) + ";" +
             claimOf(*wrapper, kTokenA, kSink) + ";" + claimOf(*wrapper, kTokenA, holderAt(0)) + ";";
    }

    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("setup", &WrapperWriteProbe::setup, FunctionTypes::NonPayable, this),
        std::make_tuple("measure", &WrapperWriteProbe::measure, FunctionTypes::NonPayable, this),
        std::make_tuple("scenario", &WrapperWriteProbe::scenario, FunctionTypes::NonPayable, this));
    }
};

// ---------------------------------------------------------------------------
const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("wrapperWritesStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "wrapper-writes-storage");
  return chain.storage();
}

enum class Mode { Commit, Discard };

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

std::string digest(const std::string& text) {
  return Utils::sha3(StrConv::stringToBytes(text)).hex().get();
}

// Directly deployed native contracts driven through ContractHost: ERC20 A and
// B (supply held by the probe) and an ERC20Wrapper loaded from persisted rows
// (production DB constructor) in which `holders` addresses hold a claim of 1
// on token A.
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
  WrapperWriteProbe* probe = nullptr;
  ERC20Wrapper* wrapper = nullptr;

  World(const std::string& name, int64_t worldHeight, uint64_t holders)
    : root(SDKTestSuite::createTestDumpPath(name + std::to_string(nextWorld()))), height(worldHeight) {
    accounts.emplace(kSender, NonNullUniquePtr<Account>(uint256_t("1000000000000000000000"), uint64_t(0)));
    ERC20::registerContract();
    ERC20Wrapper::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<ERC20>>(createFuncs);
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()));
    probe = &deploy(kProbe, std::make_unique<WrapperWriteProbe>(kProbe, kSender, kChain));
    deploy(kTokenA, std::make_unique<ERC20>("WrapperWritesA", "TK9A", uint8_t(18), kSupply, kTokenA, kProbe, kChain));
    deploy(kTokenB, std::make_unique<ERC20>("WrapperWritesB", "TK9B", uint8_t(18), kSupply, kTokenB, kProbe, kChain));
    wrapper = &loadWrapper(holders);
    probe->wrapper = wrapper;
    commit(call("setup()"));
  }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    T& ref = *contract;
    contracts.emplace(address, std::move(contract));
    return ref;
  }

  // Persisted rows exactly as ERC20Wrapper::dump writes them (records plus
  // the manifest), loaded through the DB constructor.
  ERC20Wrapper& loadWrapper(uint64_t holders) {
    ERC20Wrapper seed(kWrapper, kSender, kChain);
    DBBatch batch = seed.dump();
    const Bytes prefix = seed.getNewPrefix("tokensAndBalances_");
    std::vector<std::pair<Bytes, Bytes>> records;
    for (uint64_t i = 0; i < holders; ++i) {
      Bytes key{'v', '1', '_'};
      Utils::appendBytes(key, kTokenA.asBytes());
      Utils::appendBytes(key, holderAt(i).asBytes());
      Bytes value;
      Utils::appendBytes(value, UintConv::uint256ToBytes(uint256_t(1)));
      batch.push_back(key, value, prefix);
      records.emplace_back(std::move(key), std::move(value));
    }
    std::sort(records.begin(), records.end());
    Bytes joined;
    for (const auto& [key, value] : records) {
      Utils::appendBytes(joined, key);
      Utils::appendBytes(joined, value);
    }
    Bytes manifest;
    Utils::appendBytes(manifest, UintConv::uint64ToBytes(static_cast<uint64_t>(records.size())));
    Utils::appendBytes(manifest, Utils::sha3(joined).asBytes());
    // Replaces the seed's empty manifest row (a later put of the same key wins).
    batch.push_back(StrConv::stringToBytes("v1_manifest_"), manifest, prefix);
    DB db(root + "/wrapper");
    REQUIRE(db.putBatch(batch));
    return deploy(kWrapper, std::make_unique<ERC20Wrapper>(kWrapper, db));
  }

  ExecutionContext context(const Address& origin) {
    return ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(50'000'000).txIndex(0).blockCoinbase(Address{})
      .txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
  }

  Outcome run(const Bytes& input, Mode mode) {
    ++randomness;
    Outcome out;
    auto ctx = context(kSender);
    ContractHost host(nullptr, sharedStorage(), Hash(uint256_t(randomness)), ctx,
                      mode == Mode::Discard ? ContractHost::ExecutionMode::Simulation
                                            : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(10'000'000);
    try {
      host.stage(EncodedCallMessage(kSender, kProbe, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      out.error = std::string(failure.what());
    }
    out.gasLeft = static_cast<uint256_t>(gas);
    out.events = renderEvents(ctx.getEvents());
    if (mode == Mode::Discard) {
      host.finalize(ContractHost::Outcome::DiscardSimulation);
    } else if (!out.error.has_value()) {
      host.finalize(ContractHost::Outcome::Success);
    } else {
      host.finalize(ContractHost::Outcome::Failure);
    }
    return out;
  }

  void commit(const Bytes& input) {
    const auto out = run(input, Mode::Commit);
    INFO("body error: " << out.error.value_or(std::string()));
    REQUIRE_FALSE(out.error.has_value());
  }

  // Every persisted row of every contract, ordered by contract address.
  std::string rows() const {
    std::map<Address, std::vector<std::string>> byContract;
    for (const auto& [address, contract] : contracts) {
      auto& lines = byContract[address];
      for (const auto& put : contract->dump().getPuts()) {
        lines.push_back(Hex::fromBytes(put.key).get() + "=" + Hex::fromBytes(put.value).get());
      }
      std::sort(lines.begin(), lines.end());
    }
    std::string out;
    for (const auto& [address, lines] : byContract) {
      out += address.hex().get() + "{";
      for (const auto& line : lines) out += line + ";";
      out += "}";
    }
    return out;
  }
};

struct Observation {
  Outcome outcome;
  std::string observed;
  std::string rows;
};

Observation observe(int64_t height, const Bytes& input, Mode mode) {
  World world("wrapperWritesExact", height, 2);
  Observation result;
  result.outcome = world.run(input, mode);
  result.observed = world.probe->observed;
  result.rows = world.rows();
  return result;
}

void fingerprint(const std::string& scenario, int64_t height, const Observation& seen) {
  std::cout << "Wrapper writes fingerprint " << scenario << " h" << height << " error=" << seen.outcome.error.value_or("-")
            << " gasLeft=" << seen.outcome.gasLeft.str() << " events=" << digest(seen.outcome.events)
            << " observed=" << seen.observed << " rows=" << digest(seen.rows) << std::endl;
}

// Height 10 runs the unchanged legacy code path; height 11 must give the
// same answer, gas included.
void requireSameAtBothHeights(const Observation& legacy, const Observation& activated) {
  CHECK(legacy.outcome.error.value_or("-") == activated.outcome.error.value_or("-"));
  CHECK(legacy.outcome.gasLeft == activated.outcome.gasLeft);
  CHECK(legacy.outcome.events == activated.outcome.events);
  CHECK(legacy.observed == activated.observed);
  CHECK(legacy.rows == activated.rows);
}

} // namespace wrapper_writes

TEST_CASE("ERC20Wrapper claim writes journal no copy of the token's holders from height 11",
          "[regression][wrapper][bounded]") {
  using namespace wrapper_writes;
  constexpr uint64_t kHolders = 1'000;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    World world("wrapperWritesBounded", height, kHolders);
    REQUIRE(std::as_const(*world.wrapper.*memberOf(WrapperClaims{})).at(kTokenA).size() == kHolders);
    struct Case { std::string name; uint64_t operation; };
    const std::vector<Case> cases{{"deposit", 1}, {"withdraw", 2}, {"transferTo", 3}, {"zero deposit", 4}};
    for (const auto& entry : cases) {
      world.commit(call("measure(uint64)", entry.operation));
      const uint64_t whole = world.probe->wholeJournaled;
      const uint64_t single = world.probe->singleJournaled;
      std::cout << "Wrapper writes journal h" << height << " " << entry.name << " holders=" << kHolders
                << " wholeInner=" << whole << " single=" << single << std::endl;
      INFO("height " << height << ", " << entry.name << " with " << kHolders
           << " holders: inner entries of the token journaled whole " << whole << ", single entries " << single);
      if (height == 10) {
        // Legacy pin: the token's whole old inner map is journaled.
        CHECK(whole >= kHolders);
      } else {
        // Bounded: only the written (token, user) entry is journaled.
        CHECK(whole == 0);
        CHECK(single <= 1);
      }
    }
    CHECK(claimOf(*world.wrapper, kTokenA, kProbe) == "80");
    CHECK(claimOf(*world.wrapper, kTokenA, holderAt(kHolders - 1)) == "1");
    CHECK(std::as_const(*world.wrapper.*memberOf(WrapperClaims{})).at(kTokenA).size() == kHolders + 1);
  }
}

TEST_CASE("ERC20Wrapper rollback stays exact: heights 10 and 11 give identical results",
          "[regression][wrapper][exact]") {
  using namespace wrapper_writes;
  const auto both = [](uint64_t operation, Mode mode) {
    const Bytes input = call("scenario(uint64)", operation);
    auto result = std::make_pair(observe(10, input, mode), observe(11, input, mode));
    const std::string name = "scenario-" + std::to_string(operation) + "-mode-" + std::to_string(int(mode));
    fingerprint(name, 10, result.first);
    fingerprint(name, 11, result.second);
    requireSameAtBothHeights(result.first, result.second);
    return result.second;
  };
  SECTION("claims, failed child") {
    const auto seen = both(1, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.observed == "70;none;none;1;");
  }
  SECTION("root failure after claims and a zero claim") {
    const auto seen = both(2, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
  }
  SECTION("committed and discarded, zero claims kept") {
    const auto committed = both(3, Mode::Commit);
    INFO("body error: " << committed.outcome.error.value_or(std::string()));
    CHECK_FALSE(committed.outcome.error.has_value());
    CHECK(committed.observed == "50;0;none;1;");
    const auto discarded = both(3, Mode::Discard);
    CHECK(discarded.observed == committed.observed);
    CHECK(discarded.rows != committed.rows);
  }
  SECTION("withdraw above the claim in a child") {
    const auto seen = both(4, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.observed == "7;none;none;1;");
  }
}

TEST_CASE("ERC20Wrapper claims written at height 10 behave the same in height-11 transactions",
          "[regression][wrapper][crossover]") {
  using namespace wrapper_writes;
  World world("wrapperWritesCrossover", 10, 2);
  world.commit(call("scenario(uint64)", uint64_t(3)));
  const std::string before = world.rows();
  world.height = 11;
  const auto failed = world.run(call("scenario(uint64)", uint64_t(1)), Mode::Commit);
  CHECK(failed.error.has_value());
  CHECK(world.probe->observed == "120;0;none;1;");
  CHECK(world.rows() == before);
  const auto rootFailure = world.run(call("scenario(uint64)", uint64_t(2)), Mode::Commit);
  CHECK(rootFailure.error.has_value());
  CHECK(world.rows() == before);
  world.commit(call("measure(uint64)", uint64_t(1)));
  CHECK(world.probe->wholeJournaled == 0);
  world.commit(call("scenario(uint64)", uint64_t(3)));
  CHECK(world.probe->observed == "200;0;none;1;");
  CHECK(world.rows() != before);
}
