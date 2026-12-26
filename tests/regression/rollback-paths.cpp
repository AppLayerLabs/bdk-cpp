// SPDX-License-Identifier: MIT
//
// Rollback
// paths of the native map journals that had no test of their own.
//
//   [rollback-map]               whole-map operations (clear, assignment, node
//                                insert, mutable find/begin) before a failed
//                                nested frame; a failed grandchild inside a
//                                committed child; a committed grandchild inside
//                                a failed child; the same from an EVM root
//   [rollback-native]            ERC20 throw after a new key was inserted,
//                                DEXV2Factory createPair and SystemContract
//                                delegations_ under nested failure
//   [rollback-width]             ERC20Wrapper: per-frame undo of one claim is
//                                one entry whatever the number of holders, and
//                                a created outer entry is erased, not left empty
//
// A failed native child poisons its whole transaction, so the parent observes
// the state between the child's rollback and the root's.  Expected values are
// written out by hand; heights L (last legacy) and L + 1 must agree wherever
// the legacy height had nested rollback at all.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/standards/erc20.h"
#include "contract/templates/systemcontract.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "utils/db.h"
#include "utils/ecdsa.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rollback_paths {

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kChain = 1;
constexpr uint64_t kStakeUnit = 1'000'000'000; // One unit of the 64-bit stake ledger, in wei.

// Test-only access to private production state.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
using ClaimMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, uint256_t, SafeHash>>;
using PairMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, Address, SafeHash>>;
struct TokenBalances { friend auto memberOf(TokenBalances); };
template struct Steal<TokenBalances, &ERC20::balances_>;
struct WrapperClaims { friend auto memberOf(WrapperClaims); };
template struct Steal<WrapperClaims, &ERC20Wrapper::tokensAndBalances_>;
struct ClaimScoped { friend auto memberOf(ClaimScoped); };
template struct Steal<ClaimScoped, &ClaimMap::scoped_>;
struct FactoryPairs { friend auto memberOf(FactoryPairs); };
template struct Steal<FactoryPairs, &DEXV2Factory::getPair_>;
struct SystemStakes { friend auto memberOf(SystemStakes); };
template struct Steal<SystemStakes, &SystemContract::stakes_>;
struct SystemDelegations { friend auto memberOf(SystemDelegations); };
template struct Steal<SystemDelegations, &SystemContract::delegations_>;
struct SystemDeltas { friend auto memberOf(SystemDeltas); };
template struct Steal<SystemDeltas, &SystemContract::delegationDeltas_>;
struct HostStack { friend auto memberOf(HostStack); };
template struct Steal<HostStack, &ContractHost::stack_>;
struct FrameLog { friend auto memberOf(FrameLog); };
template struct Steal<FrameLog, &ContractStack::frameLog_>;

Address at(uint64_t n) {
  Bytes raw(20, 0);
  for (int i = 0; i < 8; ++i) raw[19 - i] = static_cast<uint8_t>(n >> (8 * i));
  return Address(raw);
}

const Address kSender = at(0xe601);
const Address kOwner = at(0xe602);
const Address kSink = at(0xe603);
const Address kProbe = at(0xe611);
const Address kTokenA = at(0xe612); // Supply held by the probe.
const Address kTokenB = at(0xe613); // Supply held by the probe.
const Address kForeign = at(0xe614); // Supply held by kOwner; the probe has no entry.
const Address kWrapper = at(0xe615);
const Address kFactory = at(0xe616);
const Address kForward = at(0xe621);
const Address kTwice = at(0xe622);
const Address kSystem = ProtocolContractAddresses.at("SystemContract");
const PubKey kValidator = Secp256k1::toPub(PrivKey(Hash(uint256_t(0x5041))));
const Address kValidatorOwner = Secp256k1::toAddress(kValidator);
const uint256_t kSupply("1000000000000000000000");

Address holderAt(uint64_t i) { return at(0x800000000ULL + i); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

using Values = boost::unordered_flat_map<uint64_t, uint64_t, SafeHash>;
const Values kInitial{{1, 10}, {2, 20}, {3, 30}};
const std::string kInitialText = "1=10;2=20;3=30;";

std::string render(const Values& values) {
  std::map<uint64_t, uint64_t> sorted(values.begin(), values.end());
  std::string out;
  for (const auto& [key, value] : sorted) out += std::to_string(key) + "=" + std::to_string(value) + ";";
  return out;
}

// A value that counts its copies, so the width of an undo record is measured.
struct Counted {
  uint64_t value = 0;
  static inline uint64_t copies = 0;
  Counted() = default;
  explicit Counted(uint64_t initial) : value(initial) {}
  Counted(const Counted& other) : value(other.value) { ++copies; }
  Counted(Counted&&) = default;
  Counted& operator=(const Counted& other) { value = other.value; ++copies; return *this; }
  Counted& operator=(Counted&&) = default;
  bool operator==(const Counted&) const = default;
};
using CountedInner = boost::unordered_flat_map<uint64_t, Counted, SafeHash>;

// Operations of the generic scenarios. Children receive the operation number.
enum Op : uint64_t {
  Clear = 1, Assign, NodeInsert, MutableFind, MutableBegin, // whole-map operations
  ParentThenFailedChild = 100,   // + whole-map operation in the child
  CommittedChildFailedGrandchild = 200,
  FailedChildCommittedGrandchild = 300,
  CommitAll = 400,               // parent, child and grandchild all succeed
  ChildCommitted = 500, ChildFailed = 600, Grandchild = 700, GrandchildFailed = 800,
  ChildAllCommitted = 900
};

class ChildFailureProbe final : public DynamicContract {
  public:
    SafeUnorderedMap<uint64_t, uint64_t> values;
    SafeUnorderedMap<uint64_t, CountedInner> wide;
    std::string childSaw;
    std::string observed;
    uint64_t logged = 0;
    uint64_t innerCopies = 0;
    ERC20* foreign = nullptr;
    ERC20Wrapper* wrapper = nullptr;
    DEXV2Factory* factory = nullptr;
    SystemContract* system = nullptr;

    ChildFailureProbe(const Address& self, const Address& creator, uint64_t chain, uint64_t wideSize)
      : DynamicContract("RollbackPathProbe", self, creator, chain), values(this, kInitial), wide(this) {
      CountedInner inner;
      for (uint64_t i = 0; i < wideSize; ++i) inner.try_emplace(i, i);
      wide.insert_or_assign(uint64_t(1), inner);
      values.commit();
      wide.commit();
      values.enableRegister();
      wide.enableRegister();
      registerMemberFunctions(
        std::make_tuple("run", &ChildFailureProbe::run, FunctionTypes::NonPayable, this),
        std::make_tuple("native", &ChildFailureProbe::native, FunctionTypes::NonPayable, this),
        std::make_tuple("fund", &ChildFailureProbe::fund, FunctionTypes::Payable, this),
        std::make_tuple("width", &ChildFailureProbe::width, FunctionTypes::NonPayable, this));
    }

    void fund() {}

    // --- SafeUnorderedMap scenarios ----------------------------------------
    void run(const uint64_t& op) {
      const uint64_t shape = op / 100 * 100;
      const uint64_t whole = op % 100;
      switch (shape) {
        case ParentThenFailedChild:
          parentWrites();
          child(ChildFailed + whole);
          observed = render(values.get());
          return;
        case CommittedChildFailedGrandchild:
          parentWrites();
          child(ChildCommitted + whole);
          observed = render(values.get());
          return;
        case FailedChildCommittedGrandchild:
          parentWrites();
          child(ChildFailed + 50 + whole);
          observed = render(values.get());
          return;
        case CommitAll:
          parentWrites();
          callContractFunction(getContractAddress(), &ChildFailureProbe::run, uint64_t(ChildAllCommitted + whole));
          observed = render(values.get());
          return;
        case ChildFailed:
          if (whole >= 50) {
            values.insert_or_assign(uint64_t(1), uint64_t(12));
            callContractFunction(getContractAddress(), &ChildFailureProbe::run, uint64_t(Grandchild + whole - 50));
            childSaw = render(values.get());
          } else {
            wholeMap(whole);
            childSaw = render(values.get());
          }
          throw DynamicException("rollback path child failure");
        case ChildCommitted:
          values.insert_or_assign(uint64_t(1), uint64_t(12));
          values.insert_or_assign(uint64_t(6), uint64_t(60));
          child(GrandchildFailed + whole);
          childSaw = render(values.get());
          return;
        case ChildAllCommitted:
          values.insert_or_assign(uint64_t(6), uint64_t(60));
          callContractFunction(getContractAddress(), &ChildFailureProbe::run, uint64_t(Grandchild + whole));
          return;
        case Grandchild:
        case GrandchildFailed:
          values.insert_or_assign(uint64_t(1), uint64_t(13));
          values.erase(uint64_t(2));
          values.try_emplace(uint64_t(7), uint64_t(70));
          if (whole != 0) wholeMap(whole);
          if (shape == GrandchildFailed) throw DynamicException("rollback path grandchild failure");
          return;
        default:
          throw DynamicException("unknown rollback path operation");
      }
    }

    // --- Production contracts ----------------------------------------------
    void native(const uint64_t& op) {
      const Address self = getContractAddress();
      switch (op) {
        case 1: // transfer from an account without a balance entry: the entry is created, then the debit throws.
          childNative(101);
          observed = std::string(std::as_const(foreign->*memberOf(TokenBalances{})).contains(self) ? "present" : "absent");
          return;
        case 101:
          (void)callContractFunction(kForeign, &ERC20::transfer, kSink, uint256_t(1));
          return;
        case 2: // createPair by a committed grandchild inside a failed child; the parent made another pair.
          (void)callContractFunction(kFactory, &DEXV2Factory::createPair, kTokenA, kTokenB);
          childNative(102);
          observed = pairs();
          return;
        case 102:
          callContractFunction(self, &ChildFailureProbe::native, uint64_t(103));
          childSaw = pairs();
          throw DynamicException("rollback path pair child failure");
        case 103:
          (void)callContractFunction(kFactory, &DEXV2Factory::createPair, kTokenA, kForeign);
          return;
        case 3: // createPair by a failed grandchild inside a committed child.
          childNative(104);
          observed = pairs();
          return;
        case 104:
          (void)callContractFunction(kFactory, &DEXV2Factory::createPair, kTokenA, kTokenB);
          childNative(105);
          childSaw = pairs();
          return;
        case 105:
          (void)callContractFunction(kFactory, &DEXV2Factory::createPair, kTokenA, kForeign);
          throw DynamicException("rollback path pair grandchild failure");
        case 4: // stake 5 and delegate 2, then a failed child delegates and undelegates everything.
          stakeAndDelegate();
          childNative(106);
          observed = systemState();
          return;
        case 106:
          callContractFunction(kSystem, &SystemContract::delegate, kValidator.hex().get(), units(1));
          callContractFunction(self, &ChildFailureProbe::native, uint64_t(107)); // commits inside this failed child
          childSaw = systemState();
          throw DynamicException("rollback path delegation child failure");
        case 107:
          callContractFunction(kSystem, &SystemContract::undelegate, kValidator.hex().get(), units(3));
          return;
        case 5: // the first delegation of this account is made by the failed child: outer entry created.
          callContractFunction(units(5), kSystem, &SystemContract::stake);
          childNative(108);
          observed = systemState();
          return;
        case 108:
          callContractFunction(kSystem, &SystemContract::delegate, kValidator.hex().get(), units(2));
          childSaw = systemState();
          throw DynamicException("rollback path first delegation failure");
        case 6: // committed: stake 5, delegate 2, a child undelegates 1.
          stakeAndDelegate();
          callContractFunction(self, &ChildFailureProbe::native, uint64_t(109));
          observed = systemState();
          return;
        case 109:
          callContractFunction(kSystem, &SystemContract::undelegate, kValidator.hex().get(), units(1));
          return;
        default:
          throw DynamicException("unknown rollback path native operation");
      }
    }

    // --- Wrapper width ------------------------------------------------------
    // 0: setup. 1: runs 11 as a nested frame, so its log stays open while measured.
    // 2: a failed child makes the first deposit of token B.
    // 3: runs 13: one nested-map entry write with counted values.
    void width(const uint64_t& op) {
      const Address self = getContractAddress();
      switch (op) {
        case 0:
          (void)callContractFunction(kTokenA, &ERC20::approve, kWrapper, kSupply);
          (void)callContractFunction(kTokenB, &ERC20::approve, kWrapper, kSupply);
          return;
        case 1:
          callContractFunction(self, &ChildFailureProbe::width, uint64_t(11));
          return;
        case 11: {
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(100));
          const auto before = frameLogSize();
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenA, uint256_t(0));
          logged = frameLogSize() - before;
          const auto& scoped = wrapper->*memberOf(WrapperClaims{}).*memberOf(ClaimScoped{});
          observed = scoped == nullptr ? "none"
            : "single=" + std::to_string(scoped->nested.contains(kTokenA) ? scoped->nested.at(kTokenA).size() : 0) +
              " whole=" + std::to_string(scoped->frameLogged.size()) + "/" + std::to_string(scoped->wholeLoggedEpoch);
          return;
        }
        case 2:
          childWidth(12);
          observed = std::string(claimEntry(kTokenB) ? "present" : "absent");
          return;
        case 12:
          callContractFunction(kWrapper, &ERC20Wrapper::deposit, kTokenB, uint256_t(4));
          childSaw = std::string(claimEntry(kTokenB) ? "present" : "absent");
          throw DynamicException("rollback path first deposit failure");
        case 3:
          childWidth(13);
          observed = std::to_string(std::as_const(wide).at(1).at(0).value);
          return;
        case 13: {
          Counted::copies = 0;
          const auto before = frameLogSize();
          wide.assignNested(uint64_t(1), uint64_t(0), Counted(99));
          innerCopies = Counted::copies;
          logged = frameLogSize() - before;
          childSaw = std::to_string(std::as_const(wide).at(1).at(0).value);
          throw DynamicException("rollback path wide child failure");
        }
        default:
          throw DynamicException("unknown rollback path width operation");
      }
    }

  private:
    static uint256_t units(uint64_t n) { return uint256_t(n) * kStakeUnit; }

    void parentWrites() {
      values.insert_or_assign(uint64_t(1), uint64_t(11));
      values.erase(uint64_t(3));
      values.insert_or_assign(uint64_t(4), uint64_t(40));
    }

    void wholeMap(uint64_t which) {
      switch (which) {
        case Clear:
          values.clear();
          values.insert_or_assign(uint64_t(9), uint64_t(90));
          return;
        case Assign: {
          SafeUnorderedMap<uint64_t, uint64_t> other(Values{{2, 200}, {9, 91}});
          values = other;
          return;
        }
        case NodeInsert: {
          auto inserted = values.insert(std::pair<uint64_t, uint64_t>(9, 92));
          inserted.first->second = 93; // through the returned mutable iterator
          for (auto it = inserted.first; it != values.end(); ++it) it->second += 1000;
          return;
        }
        case MutableFind: {
          auto it = values.find(uint64_t(2));
          if (it != values.end()) it->second = 201;
          return;
        }
        case MutableBegin:
          for (auto it = values.begin(); it != values.end(); ++it) it->second += 1000;
          return;
        default:
          throw DynamicException("unknown rollback path whole-map operation");
      }
    }

    // A failed native child poisons the root; the body still observes state.
    void child(uint64_t op) {
      try { callContractFunction(getContractAddress(), &ChildFailureProbe::run, op); } catch (const std::exception&) {}
    }
    void childNative(uint64_t op) {
      try { callContractFunction(getContractAddress(), &ChildFailureProbe::native, op); } catch (const std::exception&) {}
    }
    void childWidth(uint64_t op) {
      try { callContractFunction(getContractAddress(), &ChildFailureProbe::width, op); } catch (const std::exception&) {}
    }

    void stakeAndDelegate() {
      callContractFunction(units(5), kSystem, &SystemContract::stake);
      callContractFunction(kSystem, &SystemContract::delegate, kValidator.hex().get(), units(2));
    }

    std::size_t frameLogSize() const {
      return (getHost()->*memberOf(HostStack{}).*memberOf(FrameLog{})).size();
    }

    bool claimEntry(const Address& token) const {
      return std::as_const(wrapper->*memberOf(WrapperClaims{})).contains(token);
    }

    std::string pairs() const {
      const auto& map = std::as_const(factory->*memberOf(FactoryPairs{}));
      const auto text = [&](const Address& a, const Address& b) {
        const auto outer = map.find(a);
        if (outer == map.cend()) return std::string("no-entry");
        return std::string(outer->second.contains(b) ? "pair" : "none");
      };
      return text(kTokenA, kTokenB) + "," + text(kTokenB, kTokenA) + "," + text(kTokenA, kForeign) + "," +
             text(kForeign, kTokenA) + ",all=" + std::to_string(factory->allPairsLength());
    }

  public:
    std::string systemState() const {
      const Address self = getContractAddress();
      const auto& stakes = std::as_const(system->*memberOf(SystemStakes{}));
      const auto& delegations = std::as_const(system->*memberOf(SystemDelegations{}));
      const auto& deltas = std::as_const(system->*memberOf(SystemDeltas{}));
      const auto stake = stakes.find(self);
      const auto outer = delegations.find(self);
      std::string claim = "no-entry";
      if (outer != delegations.cend()) {
        const auto inner = outer->second.find(kValidator);
        claim = inner == outer->second.cend() ? "none" : std::to_string(inner->second);
      }
      const auto delta = deltas.find(kValidator);
      return "stake=" + (stake == stakes.cend() ? std::string("none") : std::to_string(stake->second)) +
             " delegated=" + claim + " delta=" + (delta == deltas.cend() ? std::string("none") : delta->second.str());
    }
};

// Runtime: CALL(gas, word 0, 0, calldata[32:]); return or revert its output.
const Bytes kForwardCode = Hex::toBytes("602036038060205f375f5f825f5f5f355af13d5f5f3e3d5f82601d57fd5bf3");
// Runtime: two calls of 36 input bytes each to word 0; both results ignored.
const Bytes kTwiceCode = Hex::toBytes("604860205f375f5f60245f5f5f355af1505f5f602460245f5f355af15000");

const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("rollbackStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "rollback-paths-storage");
  return chain.storage();
}

uint64_t nextWorld() {
  static uint64_t sequence = 0;
  return ++sequence;
}

struct World {
  std::string root;
  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  CreateContractFuncsType createFuncs;
  int64_t height;
  uint64_t randomness = 1;
  ChildFailureProbe* probe = nullptr;
  uint64_t gasLeft = 0;

  explicit World(int64_t worldHeight, uint64_t holders = 2)
    : root(SDKTestSuite::createTestDumpPath("rollbackPaths" + std::to_string(nextWorld()))), height(worldHeight) {
    accounts.emplace(kSender, NonNullUniquePtr<Account>(kSupply, uint64_t(0)));
    ERC20::registerContract();
    ERC20Wrapper::registerContract();
    DEXV2Factory::registerContract();
    DEXV2Pair::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<ERC20, DEXV2Pair>>(createFuncs);
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()));
    probe = &deploy(kProbe, std::make_unique<ChildFailureProbe>(kProbe, kSender, kChain, holders));
    deploy(kTokenA, std::make_unique<ERC20>("TKA", "TKA", uint8_t(18), kSupply, kTokenA, kProbe, kChain));
    deploy(kTokenB, std::make_unique<ERC20>("TKB", "TKB", uint8_t(18), kSupply, kTokenB, kProbe, kChain));
    probe->foreign = &deploy(kForeign, std::make_unique<ERC20>("TKF", "TKF", uint8_t(18), kSupply, kForeign, kOwner, kChain));
    probe->factory = &deploy(kFactory, std::make_unique<DEXV2Factory>(kOwner, kFactory, kOwner, kChain));
    probe->wrapper = &loadWrapper(holders);
    probe->system = &deploy(kSystem, std::make_unique<SystemContract>(
      std::vector<std::string>{kValidator.hex().get()}, uint64_t(1), uint64_t(4), kSystem, kValidatorOwner, kChain));
    evm(kForward, kForwardCode);
    evm(kTwice, kTwiceCode);
    REQUIRE_FALSE(run(kProbe, call("fund()"), uint256_t(100) * kStakeUnit).has_value());
    REQUIRE_FALSE(run(kProbe, call("width(uint64)", uint64_t(0))).has_value());
  }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    T& ref = *contract;
    contracts.emplace(address, std::move(contract));
    return ref;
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

  // Rows as ERC20Wrapper::dump writes them: `holders` claims of 1 on token A.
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
    batch.push_back(StrConv::stringToBytes("v1_manifest_"), manifest, prefix);
    DB db(root + "/wrapper");
    REQUIRE(db.putBatch(batch));
    return deploy(kWrapper, std::make_unique<ERC20Wrapper>(kWrapper, db));
  }

  std::optional<std::string> run(const Address& to, const Bytes& input, const uint256_t& value = 0) {
    auto ctx = ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(50'000'000).txIndex(0).blockCoinbase(Address{})
      .txOrigin(kSender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
    ContractHost host(vm.get(), sharedStorage(), Hash(uint256_t(++randomness)), ctx);
    Gas gas(10'000'000);
    std::optional<std::string> error;
    try {
      host.stage(EncodedCallMessage(kSender, to, gas, value, input));
    } catch (const std::exception& failure) {
      error = std::string(failure.what());
    }
    gasLeft = static_cast<uint64_t>(gas);
    host.finalize(error ? ContractHost::Outcome::Failure : ContractHost::Outcome::Success);
    return error;
  }

  // The same call directly or through the EVM forwarder.
  std::optional<std::string> run(bool throughEvm, const Bytes& input) {
    if (!throughEvm) return run(kProbe, input);
    Bytes data = ABI::Encoder::encodeData(kProbe);
    Utils::appendBytes(data, input);
    return run(kForward, data);
  }

  std::string values() const { return render(probe->values.get()); }

  // Every persisted row of every contract, ordered by address.
  std::map<Address, std::map<Bytes, Bytes>> rows() const {
    std::map<Address, std::map<Bytes, Bytes>> out;
    for (const auto& [address, contract] : contracts) {
      for (const auto& put : contract->dump().getPuts()) out[address].insert_or_assign(put.key, put.value);
    }
    return out;
  }
};

const char* name(uint64_t whole) {
  static const char* names[] = {"entries only", "clear", "assignment", "node insert", "mutable find", "mutable begin"};
  return names[whole];
}

} // namespace rollback_paths

TEST_CASE("A failed nested frame undoes whole-map operations exactly",
          "[regression][rollback][rollback-map]") {
  using namespace rollback_paths;
  const int64_t height = GENERATE(kLegacy, kActive);
  const bool throughEvm = GENERATE(false, true);
  const std::vector<std::string> childSees{
    "", "9=90;", "2=200;9=91;", "", "1=11;2=201;4=40;", "1=1011;2=1020;4=1040;"};
  for (uint64_t whole = Clear; whole <= MutableBegin; ++whole) {
    CAPTURE(height, throughEvm, name(whole));
    World world(height);
    const auto before = world.rows();
    const auto error = world.run(throughEvm, call("run(uint64)", uint64_t(ParentThenFailedChild + whole)));
    CHECK(error.has_value()); // the failed native child poisons the transaction
    if (whole == NodeInsert) {
      // How far the returned iterator reaches depends on the hash order.
      CHECK(world.probe->childSaw.find("9=1093;") != std::string::npos);
    } else {
      CHECK(world.probe->childSaw == childSees[whole]);
    }
    CHECK(world.probe->observed == "1=11;2=20;4=40;"); // the parent's writes only
    CHECK(world.values() == kInitialText);             // the root's undo
    CHECK(static_cast<bool>(world.rows() == before));
  }
}

TEST_CASE("Grandchildren: failed inside a committed child, committed inside a failed child",
          "[regression][rollback][rollback-map]") {
  using namespace rollback_paths;
  const int64_t height = GENERATE(kLegacy, kActive);
  const bool throughEvm = GENERATE(false, true);
  for (uint64_t whole = 0; whole <= MutableBegin; ++whole) {
    CAPTURE(height, throughEvm, name(whole));
    {
      INFO("failed grandchild inside a child that returns normally");
      World world(height);
      CHECK(world.run(throughEvm, call("run(uint64)", uint64_t(CommittedChildFailedGrandchild + whole))).has_value());
      // After the grandchild's undo the child sees its own writes.
      CHECK(world.probe->childSaw == "1=12;2=20;4=40;6=60;");
      // The child itself cannot commit (the native failure poisons every
      // enclosing frame), so the parent sees only its own writes.
      CHECK(world.probe->observed == "1=11;2=20;4=40;");
      CHECK(world.values() == kInitialText);
    }
    {
      INFO("committed grandchild inside a failed child");
      World world(height);
      CHECK(world.run(throughEvm, call("run(uint64)", uint64_t(FailedChildCommittedGrandchild + whole))).has_value());
      if (whole == 0) CHECK(world.probe->childSaw == "1=13;4=40;7=70;");
      if (whole == Clear) CHECK(world.probe->childSaw == "9=90;");
      CHECK(world.probe->observed == "1=11;2=20;4=40;");
      CHECK(world.values() == kInitialText);
    }
  }
  World world(height);
  const auto error = world.run(throughEvm, call("run(uint64)", uint64_t(CommitAll)));
  INFO("body error: " << error.value_or(std::string()));
  CHECK_FALSE(error.has_value());
  CHECK(world.values() == "1=13;4=40;6=60;7=70;");
  // The committed state is the next transaction's baseline.
  CHECK(world.run(throughEvm, call("run(uint64)", uint64_t(ParentThenFailedChild + Clear))).has_value());
  CHECK(world.values() == "1=13;4=40;6=60;7=70;");
}

TEST_CASE("An EVM root that catches a failed native call commits nothing of either native call",
          "[regression][rollback][rollback-map]") {
  using namespace rollback_paths;
  const int64_t height = GENERATE(kLegacy, kActive);
  CAPTURE(height);
  World world(height);
  const auto before = world.rows();
  const auto twice = [&](uint64_t first, uint64_t second) {
    Bytes data = ABI::Encoder::encodeData(kProbe);
    Utils::appendBytes(data, call("run(uint64)", first));
    Utils::appendBytes(data, call("run(uint64)", second));
    return world.run(kTwice, data);
  };
  CHECK(twice(CommitAll, ChildFailed + Clear).has_value());
  CHECK(world.probe->childSaw == "9=90;"); // the second call did run
  CHECK(world.values() == kInitialText);
  CHECK(twice(ChildFailed + Assign, CommitAll).has_value());
  CHECK(world.values() == kInitialText);
  CHECK(static_cast<bool>(world.rows() == before));
  const auto error = twice(CommitAll, Grandchild + MutableBegin);
  INFO("body error: " << error.value_or(std::string()));
  CHECK_FALSE(error.has_value());
  CHECK(world.values() == "1=1013;4=1040;6=1060;7=1070;");
}

TEST_CASE("Production maps under nested failure at the last legacy and the first post-legacy height",
          "[regression][rollback][rollback-native]") {
  using namespace rollback_paths;
  const int64_t height = GENERATE(kLegacy, kActive);
  const bool throughEvm = GENERATE(false, true);
  CAPTURE(height, throughEvm);
  World world(height);
  const auto before = world.rows();
  const auto contracts = world.contracts.size();
  const auto native = [&](uint64_t op) { return world.run(throughEvm, call("native(uint64)", op)); };

  SECTION("ERC20 debit of an account without an entry: the created entry is removed") {
    CHECK(native(1).has_value());
    CHECK(world.probe->observed == "absent");
  }
  SECTION("createPair by a committed grandchild inside a failed child") {
    CHECK(native(2).has_value());
    CHECK(world.probe->childSaw == "pair,pair,pair,pair,all=2");
    CHECK(world.probe->observed.starts_with("pair,pair,none,no-entry"));
  }
  SECTION("createPair by a failed grandchild inside a child") {
    CHECK(native(3).has_value());
    CHECK(world.probe->childSaw.starts_with("pair,pair,none,no-entry"));
    CHECK(world.probe->observed.starts_with("no-entry,no-entry,no-entry,no-entry"));
  }
  SECTION("SystemContract delegations_ (rollback starts after the last legacy height)") {
    if (height == kLegacy) return;
    CHECK(native(4).has_value());
    CHECK(world.probe->childSaw == "stake=5 delegated=no-entry delta=0");
    CHECK(world.probe->observed == "stake=3 delegated=2 delta=2");
    CHECK(static_cast<bool>(world.rows() == before));
    CHECK(native(5).has_value());
    CHECK(world.probe->childSaw == "stake=3 delegated=2 delta=2");
    CHECK(world.probe->observed == "stake=5 delegated=no-entry delta=none");
    CHECK(static_cast<bool>(world.rows() == before));
    const auto error = native(6);
    INFO("body error: " << error.value_or(std::string()));
    CHECK_FALSE(error.has_value());
    CHECK(world.probe->observed == "stake=4 delegated=1 delta=1");
    // The commit is kept. (The system contract has no dump before the end of the
    // block has applied the open delegation changes.)
    CHECK(world.probe->systemState() == "stake=4 delegated=1 delta=1");
    return;
  }
  CHECK(world.contracts.size() == contracts);
  CHECK(static_cast<bool>(world.rows() == before));
}

TEST_CASE("One ERC20Wrapper claim write logs one entry per frame whatever the number of holders",
          "[regression][rollback][rollback-width]") {
  using namespace rollback_paths;
  const auto width = [](World& world, uint64_t op) { return world.run(kProbe, call("width(uint64)", op)); };
  std::vector<uint64_t> logged, copies;
  for (const uint64_t holders : {uint64_t(1), uint64_t(1'000)}) {
    CAPTURE(holders);
    World world(kActive, holders);
    const auto error = width(world, 1);
    INFO("body error: " << error.value_or(std::string()));
    REQUIRE_FALSE(error.has_value());
    // The claim map holds one single-entry record and no whole inner map.
    CHECK(world.probe->observed == "single=1 whole=0/0");
    logged.push_back(world.probe->logged);
    std::cout << "Rollback width holders=" << holders << " frame-log entries of one deposit=" << logged.back() << std::endl;

    // The undo record of such a write copies one inner value, not all of them,
    // and restores it when the frame fails.
    CHECK(width(world, 3).has_value());
    CHECK(world.probe->childSaw == "99");
    CHECK(world.probe->observed == "0");
    CHECK(world.probe->logged == 1);
    copies.push_back(world.probe->innerCopies);
    std::cout << "Rollback width holders=" << holders << " inner value copies of one write=" << copies.back() << std::endl;
  }
  CHECK(logged[0] == logged[1]);
  CHECK(copies[0] == copies[1]);
  CHECK(copies[1] < 16);

  // The first deposit of a token in a failed frame: the token's entry is
  // erased again, not left behind with an empty claim map.
  for (const int64_t height : {kLegacy, kActive}) {
    CAPTURE(height);
    World world(height, 2);
    const auto before = world.rows();
    CHECK(width(world, 2).has_value());
    CHECK(world.probe->childSaw == "present");
    CHECK(world.probe->observed == "absent");
    CHECK(static_cast<bool>(world.rows() == before));
  }
}
