// SPDX-License-Identifier: MIT
//
// Field-specific SafeVariable
// lifecycle matrix for every active native contract field.
//
// Each row names one field of one class. A small world of native contracts is
// deployed directly at height 11, then for the created instance (phase 0) and
// for an instance restored from its persisted rows (phase 1) the row:
//   1. mutates the field through a registered contract method dispatched by the
//      real ContractHost (the production API where one exists, otherwise a
//      test-only probe method on a subclass that writes the production field);
//   2. aborts late: the body completes, the transaction is then finalized as a
//      Failure (authoritative undo), and separately as a discarded simulation;
//      the field and every persisted row of every contract must equal the
//      pre-transaction values (block-scoped SystemContract fields are also
//      checked after the block finalizer);
//   3. commits the same mutation and runs the block finalizer;
//   4. reloads all contracts from their dumped rows and checks the field value
//      and every persisted row again (fresh persisted load).
// Fields are read through pointers to the production members obtained with the
// standard explicit-instantiation access rule, so every row observes the exact
// field it names. SnailTracer, SnailTracerOptimized and Pebble are not covered here.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/erc721test.h"
#include "contract/templates/mintableerc20.h"
#include "contract/templates/nativewrapper.h"
#include "contract/templates/orderbook/orderbook.h"
#include "contract/templates/ownable.h"
#include "contract/templates/randomnesstest.h"
#include "contract/templates/simplecontract.h"
#include "contract/templates/standards/erc20.h"
#include "contract/templates/standards/erc721uristorage.h"
#include "contract/templates/systemcontract.h"
#include "contract/templates/testThrowVars.h"
#include "contract/templates/throwtestA.h"
#include "contract/templates/throwtestB.h"
#include "contract/templates/throwtestC.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace field_lifecycle {

// ---------------------------------------------------------------------------
// Access to the production members. [temp.spec] waives access checking for the
// names used in an explicit instantiation, so the friend returns the member
// pointer of the real (private or protected) field.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};

#define PRIVATE_FIELD(TAG, CLASS, MEMBER) \
  struct TAG { friend auto memberOf(TAG); }; \
  template struct Steal<TAG, &CLASS::MEMBER>

PRIVATE_FIELD(SysNumSlots, SystemContract, numSlots_);
PRIVATE_FIELD(SysMaxSlots, SystemContract, maxSlots_);
PRIVATE_FIELD(SysTargetSlots, SystemContract, targetSlots_);
PRIVATE_FIELD(SysTargetModified, SystemContract, targetSlotsModified_);
PRIVATE_FIELD(SysStakes, SystemContract, stakes_);
PRIVATE_FIELD(SysDelegations, SystemContract, delegations_);
PRIVATE_FIELD(SysValidators, SystemContract, validators_);
PRIVATE_FIELD(SysVotes, SystemContract, validatorVotes_);
PRIVATE_FIELD(SysDeltas, SystemContract, delegationDeltas_);
PRIVATE_FIELD(SysRetirements, SystemContract, zeroMarkerRetirements_);

PRIVATE_FIELD(E20Name, ERC20, name_);
PRIVATE_FIELD(E20Symbol, ERC20, symbol_);
PRIVATE_FIELD(E20Decimals, ERC20, decimals_);
PRIVATE_FIELD(E20Supply, ERC20, totalSupply_);
PRIVATE_FIELD(E20Balances, ERC20, balances_);
PRIVATE_FIELD(E20Allowed, ERC20, allowed_);
#ifndef BUILD_TESTNET
PRIVATE_FIELD(E20Values, ERC20, values_);
PRIVATE_FIELD(E20Addresses, ERC20, addresses_);
PRIVATE_FIELD(E20Counter, ERC20, counter_);
#endif
PRIVATE_FIELD(WrapTokens, ERC20Wrapper, tokensAndBalances_);
PRIVATE_FIELD(OwnOwner, Ownable, owner_);

PRIVATE_FIELD(PairFactory, DEXV2Pair, factory_);
PRIVATE_FIELD(PairToken0, DEXV2Pair, token0_);
PRIVATE_FIELD(PairToken1, DEXV2Pair, token1_);
PRIVATE_FIELD(PairReserve0, DEXV2Pair, reserve0_);
PRIVATE_FIELD(PairReserve1, DEXV2Pair, reserve1_);
PRIVATE_FIELD(PairTimestamp, DEXV2Pair, blockTimestampLast_);
PRIVATE_FIELD(PairPrice0, DEXV2Pair, price0CumulativeLast_);
PRIVATE_FIELD(PairPrice1, DEXV2Pair, price1CumulativeLast_);
PRIVATE_FIELD(PairKLast, DEXV2Pair, kLast_);
PRIVATE_FIELD(FacFeeTo, DEXV2Factory, feeTo_);
PRIVATE_FIELD(FacFeeToSetter, DEXV2Factory, feeToSetter_);
PRIVATE_FIELD(FacAllPairs, DEXV2Factory, allPairs_);
PRIVATE_FIELD(FacGetPair, DEXV2Factory, getPair_);
PRIVATE_FIELD(RouterFactory, DEXV2Router02, factory_);
PRIVATE_FIELD(RouterWrapped, DEXV2Router02, wrappedNative_);

PRIVATE_FIELD(N721Name, ERC721, name_);
PRIVATE_FIELD(N721Symbol, ERC721, symbol_);
PRIVATE_FIELD(N721Owners, ERC721, owners_);
PRIVATE_FIELD(N721Balances, ERC721, balances_);
PRIVATE_FIELD(N721Approvals, ERC721, tokenApprovals_);
PRIVATE_FIELD(N721Operators, ERC721, operatorAddressApprovals_);
PRIVATE_FIELD(UriTokens, ERC721URIStorage, _tokenURIs);
PRIVATE_FIELD(NTestCounter, ERC721Test, tokenIdCounter_);
PRIVATE_FIELD(NTestMax, ERC721Test, maxTokens_);
PRIVATE_FIELD(NTestSupply, ERC721Test, totalSupply_);

PRIVATE_FIELD(OBNext, OrderBook, nextOrderID_);
PRIVATE_FIELD(OBAssetA, OrderBook, addressAssetA_);
PRIVATE_FIELD(OBAssetB, OrderBook, addressAssetB_);
PRIVATE_FIELD(OBTickerA, OrderBook, tickerAssetA_);
PRIVATE_FIELD(OBTickerB, OrderBook, tickerAssetB_);
PRIVATE_FIELD(OBSpread, OrderBook, spread_);
PRIVATE_FIELD(OBTick, OrderBook, tickSize_);
PRIVATE_FIELD(OBLot, OrderBook, lotSize_);
PRIVATE_FIELD(OBLast, OrderBook, lastPrice_);
PRIVATE_FIELD(OBBids, OrderBook, bids_);
PRIVATE_FIELD(OBAsks, OrderBook, asks_);
PRIVATE_FIELD(OBStops, OrderBook, stops_);

PRIVATE_FIELD(SimpleName, SimpleContract, name_);
PRIVATE_FIELD(SimpleNumber, SimpleContract, number_);
PRIVATE_FIELD(SimpleTuple, SimpleContract, tuple_);
PRIVATE_FIELD(ThrowANum, ThrowTestA, num_);
PRIVATE_FIELD(ThrowBNum, ThrowTestB, num_);
PRIVATE_FIELD(ThrowCNum, ThrowTestC, num_);
PRIVATE_FIELD(TTVVar1, TestThrowVars, var1_);
PRIVATE_FIELD(TTVVar2, TestThrowVars, var2_);
PRIVATE_FIELD(TTVVar3, TestThrowVars, var3_);
PRIVATE_FIELD(RandomValue, RandomnessTest, randomValue_);

#undef PRIVATE_FIELD

template <typename Tag, typename Object> decltype(auto) fieldOf(Object& object) {
  return (object.*memberOf(Tag{}));
}

// ---------------------------------------------------------------------------
// Canonical text rendering of field values (unordered containers are sorted).
template <typename T> concept HasHex = requires(const T& value) { value.hex().get(); };
template <typename T> concept TupleLike = requires { std::tuple_size<T>::value; };
template <typename T> concept RangeLike = requires(const T& value) { value.begin(); value.end(); };
template <typename T> concept Hashed = requires { typename T::hasher; };

template <typename T> std::string show(const T& value) {
  std::ostringstream out;
  if constexpr (std::is_same_v<T, std::string>) {
    out << '"' << value << '"';
  } else if constexpr (std::is_same_v<T, bool>) {
    out << (value ? "true" : "false");
  } else if constexpr (std::is_enum_v<T>) {
    out << static_cast<long long>(value);
  } else if constexpr (std::is_integral_v<T>) {
    out << +value;
  } else if constexpr (HasHex<T>) {
    out << value.hex().get();
  } else if constexpr (TupleLike<T>) {
    out << '(';
    std::apply([&out](const auto&... item) { ((out << show(item) << ','), ...); }, value);
    out << ')';
  } else if constexpr (RangeLike<T>) {
    std::vector<std::string> items;
    for (const auto& item : value) items.push_back(show(item));
    if constexpr (Hashed<T>) std::sort(items.begin(), items.end());
    out << '[';
    for (const auto& item : items) out << item << ';';
    out << ']';
  } else {
    out << value;
  }
  return out.str();
}

template <typename> struct IsSafeMultiSet : std::false_type {};
template <typename K, typename C> struct IsSafeMultiSet<SafeMultiSet<K, C>> : std::true_type {};

template <typename S> std::string snap(const S& variable) {
  if constexpr (IsSafeMultiSet<S>::value) {
    std::string out = "{";
    for (auto it = variable.cbegin(); it != variable.cend(); ++it) out += show(*it) + ";";
    return out + "}";
  } else if constexpr (requires { variable.raw(); }) {
    return show(variable.raw());
  } else {
    return show(variable.get());
  }
}

std::string hexOf(const Bytes& bytes) { return Hex::fromBytes(bytes).get(); }

using Rows = std::map<Bytes, Bytes>;

std::string rowsDiff(const Rows& expected, const Rows& actual) {
  std::ostringstream out;
  int shown = 0;
  for (const auto& entry : expected) {
    const auto it = actual.find(entry.first);
    if (it == actual.end()) {
      if (shown++ < 8) out << "missing " << hexOf(entry.first) << "; ";
    } else if (it->second != entry.second) {
      if (shown++ < 8) out << "changed " << hexOf(entry.first) << "; ";
    }
  }
  for (const auto& entry : actual) {
    if (!expected.contains(entry.first) && shown++ < 8) out << "extra " << hexOf(entry.first) << "; ";
  }
  if (shown > 8) out << "(" << shown << " differences)";
  return out.str();
}

// ---------------------------------------------------------------------------
// Addresses, keys and call encoding.
constexpr uint64_t kChain = 1;
constexpr uint64_t kStakeUnit = 1'000'000'000;

Address at(uint64_t n) {
  Bytes raw(20, 0);
  for (int i = 0; i < 8; ++i) raw[19 - i] = static_cast<uint8_t>(n >> (8 * i));
  return Address(raw);
}

const Address kSender = at(0xa01);
const Address kOther = at(0xa02);
const Address kThird = at(0xa03);

const PubKey kV1 = Secp256k1::toPub(PrivKey(Hash(uint256_t(34))));
const PubKey kV1b = Secp256k1::toPub(PrivKey(Hash(uint256_t(36))));
const PubKey kV2 = Secp256k1::toPub(PrivKey(Hash(uint256_t(37))));
const PubKey kV3 = Secp256k1::toPub(PrivKey(Hash(uint256_t(38))));
const Address kSysSender = Secp256k1::toAddress(kV1);
const Address kSysA2 = Secp256k1::toAddress(kV2);
const Address kSysA3 = Secp256k1::toAddress(kV3);
const Address kSystem = ProtocolContractAddresses.at("SystemContract");

std::string pubHex(const PubKey& key) { return key.hex().get(); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

const uint256_t kBig = uint256_t(1) << 120;

struct Msg {
  Address from;
  Address to;
  Bytes input;
  uint256_t value = 0;
};

const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("fieldLifecycleStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "safevar-field-storage");
  return chain.storage();
}

enum class Mode { Commit, Fail, Discard };

// ---------------------------------------------------------------------------
// A world of directly deployed native contracts driven through ContractHost.
struct World {
  using Loader = std::function<std::unique_ptr<BaseContract>(const Address&, const DB&)>;

  std::string root;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  std::vector<std::pair<Address, Loader>> loaders;
  CreateContractFuncsType createFuncs;
  std::function<void(World&)> finalizer;
  std::string lastUpdates = "[]";
  int64_t height = 11;
  int64_t timestamp = 50'000'000;
  uint64_t randomness = 1;
  int reloads = 0;

  explicit World(const std::string& name) : root(SDKTestSuite::createTestDumpPath(name)) {}

  void fund(const Address& who) {
    accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t(kBig * 1000), uint64_t(0)));
  }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract, Loader loader) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    T& ref = *contract;
    contracts.emplace(address, std::move(contract));
    loaders.emplace_back(address, std::move(loader));
    return ref;
  }

  // Native contract creation (DEXV2Factory::createPair) is dispatched through
  // the ContractManager protocol contract, as in State.
  void addContractManager() {
    DEXV2Pair::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<DEXV2Pair>>(createFuncs);
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()),
           [this](const Address&, const DB&) -> std::unique_ptr<BaseContract> {
             return std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions());
           });
  }

  ExecutionContext context(const Address& origin) {
    return ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(timestamp).txIndex(0).blockCoinbase(Address{})
      .txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
  }

  // Stages one message and finalizes it with the requested outcome. Returns the
  // body failure, if any. `afterBody` observes the state between body and finalization.
  std::optional<std::string> run(const Msg& message, Mode mode, const std::function<void()>& afterBody = nullptr) {
    ++randomness;
    auto ctx = context(message.from);
    ContractHost host(nullptr, sharedStorage(), Hash(uint256_t(randomness)), ctx,
                      mode == Mode::Discard ? ContractHost::ExecutionMode::Simulation
                                            : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(10'000'000);
    std::optional<std::string> error;
    try {
      host.stage(EncodedCallMessage(message.from, message.to, gas, message.value, message.input));
    } catch (const std::exception& failure) {
      error = std::string(failure.what());
    }
    if (afterBody) afterBody();
    if (mode == Mode::Discard) {
      host.finalize(ContractHost::Outcome::DiscardSimulation);
    } else if (mode == Mode::Commit && !error.has_value()) {
      host.finalize(ContractHost::Outcome::Success);
    } else {
      host.finalize(ContractHost::Outcome::Failure);
    }
    return error;
  }

  void commit(const Msg& message) {
    const auto error = run(message, Mode::Commit);
    INFO("setup body error: " << error.value_or(std::string()));
    REQUIRE_FALSE(error.has_value());
  }

  template <typename T> T& as(const Address& address) {
    auto it = contracts.find(address);
    REQUIRE(it != contracts.end());
    T* typed = dynamic_cast<T*>(it->second.get());
    REQUIRE(typed != nullptr);
    return *typed;
  }

  void endBlock() { if (finalizer) finalizer(*this); }

  Rows rows() const {
    Rows out;
    for (const auto& entry : contracts) {
      for (const auto& put : entry.second->dump().getPuts()) out.insert_or_assign(put.key, put.value);
    }
    return out;
  }

  Loader loaderFor(const Address& address, const BaseContract& contract) const {
    for (const auto& entry : loaders) {
      if (entry.first == address) return entry.second;
    }
    if (dynamic_cast<const DEXV2Pair*>(&contract) != nullptr) {
      return [](const Address& where, const DB& db) -> std::unique_ptr<BaseContract> {
        return std::make_unique<DEXV2Pair>(where, db);
      };
    }
    FAIL("no loader for contract " << address.hex().get());
    return {};
  }

  // Dumps every contract into a fresh database and replaces it with an
  // instance restored from that database.
  void reload() {
    const Rows before = rows();
    const std::string path = root + "/reload-" + std::to_string(++reloads);
    {
      DB db(path);
      for (const auto& entry : contracts) REQUIRE(db.putBatch(entry.second->dump()));
      for (auto& entry : contracts) {
        const Loader loader = loaderFor(entry.first, *entry.second);
        entry.second = loader(entry.first, db);
      }
    }
    CHECK(rowsDiff(before, rows()) == "");
  }
};

template <typename T> World::Loader loaderFor() {
  return [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
    return std::make_unique<T>(address, db);
  };
}

// ---------------------------------------------------------------------------
// Test-only probes: subclasses of the production contracts whose registered
// methods write a production field that has no mutating API. The fields, their
// owner binding and registration come from the production constructors.
class W2ERC20Probe : public ERC20 {
  public:
    W2ERC20Probe(const Address& address, const Address& creator, uint64_t chainId)
      : DynamicContract("W2ERC20Probe", address, creator, chainId),
        ERC20("W2ERC20Probe", "Probe", "PRB", uint8_t(18), uint256_t(1000), address, creator, chainId) { registerProbe(); }
    W2ERC20Probe(const Address& address, const DB& db) : DynamicContract(address, db), ERC20(address, db) { registerProbe(); }
    void probeName(const std::string& value) { this->name_ = value; }
    void probeSymbol(const std::string& value) { this->symbol_ = value; }
    void probeDecimals(const uint8_t& value) { this->decimals_ = value; }
    void probeMint(const Address& to, const uint256_t& value) { this->mint_(to, value); }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeName", &W2ERC20Probe::probeName, FunctionTypes::NonPayable, this),
        std::make_tuple("probeSymbol", &W2ERC20Probe::probeSymbol, FunctionTypes::NonPayable, this),
        std::make_tuple("probeDecimals", &W2ERC20Probe::probeDecimals, FunctionTypes::NonPayable, this),
        std::make_tuple("probeMint", &W2ERC20Probe::probeMint, FunctionTypes::NonPayable, this));
    }
};

class W2PairProbe : public DEXV2Pair {
  public:
    W2PairProbe(const Address& address, const Address& creator, uint64_t chainId)
      : DynamicContract("DEXV2Pair", address, creator, chainId), DEXV2Pair(address, creator, chainId) { registerProbe(); }
    W2PairProbe(const Address& address, const DB& db) : DynamicContract(address, db), DEXV2Pair(address, db) { registerProbe(); }
    void probeFactory(const Address& value) { this->factory_ = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeFactory", &W2PairProbe::probeFactory, FunctionTypes::NonPayable, this));
    }
};

class W2RouterProbe : public DEXV2Router02 {
  public:
    W2RouterProbe(const Address& factory, const Address& wrapped, const Address& address,
                  const Address& creator, uint64_t chainId)
      : DEXV2Router02(factory, wrapped, address, creator, chainId) { registerProbe(); }
    W2RouterProbe(const Address& address, const DB& db) : DEXV2Router02(address, db) { registerProbe(); }
    void probeFactory(const Address& value) { fieldOf<RouterFactory>(*this) = value; }
    void probeWrapped(const Address& value) { fieldOf<RouterWrapped>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeFactory", &W2RouterProbe::probeFactory, FunctionTypes::NonPayable, this),
        std::make_tuple("probeWrapped", &W2RouterProbe::probeWrapped, FunctionTypes::NonPayable, this));
    }
};

class W2NftProbe : public ERC721Test {
  public:
    W2NftProbe(const Address& address, const Address& creator, uint64_t chainId)
      : DynamicContract("ERC721Test", address, creator, chainId),
        ERC721Test("W2Nft", "WNFT", uint64_t(100), address, creator, chainId) { registerProbe(); }
    W2NftProbe(const Address& address, const DB& db) : DynamicContract(address, db), ERC721Test(address, db) { registerProbe(); }
    void probeName(const std::string& value) { this->name_ = value; }
    void probeSymbol(const std::string& value) { this->symbol_ = value; }
    void probeMaxTokens(const uint64_t& value) { fieldOf<NTestMax>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeName", &W2NftProbe::probeName, FunctionTypes::NonPayable, this),
        std::make_tuple("probeSymbol", &W2NftProbe::probeSymbol, FunctionTypes::NonPayable, this),
        std::make_tuple("probeMaxTokens", &W2NftProbe::probeMaxTokens, FunctionTypes::NonPayable, this));
    }
};

class W2UriProbe : public ERC721URIStorage {
  public:
    W2UriProbe(const Address& address, const Address& creator, uint64_t chainId)
      : DynamicContract("W2UriProbe", address, creator, chainId),
        ERC721("W2UriProbe", "UriProbe", "URI", address, creator, chainId),
        ERC721URIStorage("W2UriProbe", "UriProbe", "URI", address, creator, chainId) { registerProbe(); }
    W2UriProbe(const Address& address, const DB& db)
      : DynamicContract(address, db), ERC721(address, db), ERC721URIStorage(address, db) { registerProbe(); }
    void createToken(const uint256_t& id) { (void)ERC721::update_(getCaller(), id, Address{}); }
    void setURI(const uint256_t& id, const std::string& uri) { setTokenURI_(id, uri); }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("createToken", &W2UriProbe::createToken, FunctionTypes::NonPayable, this),
        std::make_tuple("setURI", &W2UriProbe::setURI, FunctionTypes::NonPayable, this));
    }
};

class W2BookProbe : public OrderBook {
  public:
    W2BookProbe(const Address& assetA, const Address& assetB, const Address& address,
                const Address& creator, uint64_t chainId)
      : OrderBook(assetA, "AAA", uint8_t(18), assetB, "BBB", uint8_t(18), address, creator, chainId) { registerProbe(); }
    W2BookProbe(const Address& address, const DB& db) : OrderBook(address, db) { registerProbe(); }
    void probeAssetA(const Address& value) { fieldOf<OBAssetA>(*this) = value; }
    void probeAssetB(const Address& value) { fieldOf<OBAssetB>(*this) = value; }
    void probeTickerA(const std::string& value) { fieldOf<OBTickerA>(*this) = value; }
    void probeTickerB(const std::string& value) { fieldOf<OBTickerB>(*this) = value; }
    void probeTickSize(const uint256_t& value) { fieldOf<OBTick>(*this) = value; }
    void probeLotSize(const uint256_t& value) { fieldOf<OBLot>(*this) = value; }
    // Adds a stop order the way an order entry point would: it takes the next
    // order id, so the persisted record passes the restore validation.
    void probeStop(const uint256_t& stopLimit) {
      auto& next = fieldOf<OBNext>(*this);
      const uint256_t id = next.get();
      fieldOf<OBStops>(*this).insert(StopOrder(id, ContractGlobals::getBlockTimestamp(), getCaller(),
        uint256_t(1), uint256_t(100), stopLimit, OrderSide::BID, OrderType::STOPLIMIT));
      ++next;
    }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeAssetA", &W2BookProbe::probeAssetA, FunctionTypes::NonPayable, this),
        std::make_tuple("probeAssetB", &W2BookProbe::probeAssetB, FunctionTypes::NonPayable, this),
        std::make_tuple("probeTickerA", &W2BookProbe::probeTickerA, FunctionTypes::NonPayable, this),
        std::make_tuple("probeTickerB", &W2BookProbe::probeTickerB, FunctionTypes::NonPayable, this),
        std::make_tuple("probeTickSize", &W2BookProbe::probeTickSize, FunctionTypes::NonPayable, this),
        std::make_tuple("probeLotSize", &W2BookProbe::probeLotSize, FunctionTypes::NonPayable, this),
        std::make_tuple("probeStop", &W2BookProbe::probeStop, FunctionTypes::NonPayable, this));
    }
};

class W2SystemProbe : public SystemContract {
  public:
    W2SystemProbe(const std::vector<std::string>& validators, const uint64_t& numSlots, const uint64_t& maxSlots,
                  const Address& address, const Address& creator, const uint64_t& chainId)
      : SystemContract(validators, numSlots, maxSlots, address, creator, chainId) { registerProbe(); }
    W2SystemProbe(const Address& address, const DB& db) : SystemContract(address, db) { registerProbe(); }
    void probeMaxSlots(const uint64_t& value) { fieldOf<SysMaxSlots>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeMaxSlots", &W2SystemProbe::probeMaxSlots, FunctionTypes::NonPayable, this));
    }
};

class W2ThrowAProbe : public ThrowTestA {
  public:
    W2ThrowAProbe(const Address& address, const Address& creator, const uint64_t& chainId)
      : ThrowTestA(address, creator, chainId) { registerProbe(); }
    W2ThrowAProbe(const Address& address, const DB& db) : ThrowTestA(address, db) { registerProbe(); }
    void probeNum(const uint8_t& value) { fieldOf<ThrowANum>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeNum", &W2ThrowAProbe::probeNum, FunctionTypes::NonPayable, this));
    }
};

class W2ThrowBProbe : public ThrowTestB {
  public:
    W2ThrowBProbe(const Address& address, const Address& creator, const uint64_t& chainId)
      : ThrowTestB(address, creator, chainId) { registerProbe(); }
    W2ThrowBProbe(const Address& address, const DB& db) : ThrowTestB(address, db) { registerProbe(); }
    void probeNum(const uint8_t& value) { fieldOf<ThrowBNum>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeNum", &W2ThrowBProbe::probeNum, FunctionTypes::NonPayable, this));
    }
};

// TestThrowVars cannot be created (its constructor always throws) and has no
// mutating method; a loaded instance is the only reachable object.
class W2ThrowVarsProbe : public TestThrowVars {
  public:
    W2ThrowVarsProbe(const Address& address, const DB& db) : TestThrowVars(address, db) { registerProbe(); }
    void probeVar1(const std::string& value) { fieldOf<TTVVar1>(*this) = value; }
    void probeVar2(const std::string& value) { fieldOf<TTVVar2>(*this) = value; }
    void probeVar3(const std::string& value) { fieldOf<TTVVar3>(*this) = value; }
  private:
    void registerProbe() {
      this->registerMemberFunctions(
        std::make_tuple("probeVar1", &W2ThrowVarsProbe::probeVar1, FunctionTypes::NonPayable, this),
        std::make_tuple("probeVar2", &W2ThrowVarsProbe::probeVar2, FunctionTypes::NonPayable, this),
        std::make_tuple("probeVar3", &W2ThrowVarsProbe::probeVar3, FunctionTypes::NonPayable, this));
    }
};

// ---------------------------------------------------------------------------
// Rows and the lifecycle runner.
enum class Kind {
  Direct,       ///< The body changes the field; commit keeps it.
  Finalized,    ///< The field changes only in the block finalizer after a committed body.
  BlockScoped,  ///< The body changes the field; the block finalizer consumes it (effect checked).
  AbortOnly     ///< The production API always fails after mutating; only the abort path exists.
};

using Reader = std::function<std::string(World&)>;
using Mutator = std::function<Msg(World&, int)>;
using Step = std::function<void(World&, int)>;

struct Row {
  std::string label;
  Kind kind;
  std::function<void(World&)> setup;
  Reader read;
  Mutator mutate;
  Step prepare = nullptr;
  Reader effect = nullptr;
  std::string expectError = {};
};

template <typename Tag, typename Owner> Reader field(const Address& address) {
  return [address](World& w) { return snap(fieldOf<Tag>(std::as_const(w.as<Owner>(address)))); };
}

int nextWorldId() {
  static int id = 0;
  return ++id;
}

void lifecycle(const Row& row) {
  World w("fieldLifecycleRow" + std::to_string(nextWorldId()));
  row.setup(w);
  w.endBlock();
  for (int phase = 0; phase < 2; ++phase) {
    INFO("phase " << phase << (phase == 0 ? " (created instance)" : " (restored instance)"));
    if (phase == 1) w.reload();
    w.timestamp = int64_t(phase + 1) * 100'000'000;
    if (row.prepare) {
      row.prepare(w, phase);
      w.endBlock();
    }
    const std::string before = row.read(w);
    const Rows beforeRows = w.rows();
    std::string effectAfterAbort;
    for (const Mode mode : {Mode::Fail, Mode::Discard}) {
      INFO((mode == Mode::Fail ? "late abort: Failure outcome" : "late abort: discarded simulation"));
      std::string staged;
      const auto error = w.run(row.mutate(w, phase), mode, [&] { staged = row.read(w); });
      if (row.kind == Kind::AbortOnly) {
        REQUIRE(error.has_value());
        CHECK_THAT(*error, Catch::Matchers::ContainsSubstring(row.expectError));
      } else {
        INFO("body error: " << error.value_or(std::string()));
        REQUIRE_FALSE(error.has_value());
        if (row.kind != Kind::Finalized) CHECK(staged != before);
      }
      CHECK(row.read(w) == before);
      w.endBlock();
      CHECK(row.read(w) == before);
      CHECK(rowsDiff(beforeRows, w.rows()) == "");
      if (row.effect) effectAfterAbort = row.effect(w);
    }
    if (row.kind == Kind::AbortOnly) continue;
    INFO("commit");
    std::string staged;
    const auto error = w.run(row.mutate(w, phase), Mode::Commit, [&] { staged = row.read(w); });
    INFO("body error: " << error.value_or(std::string()));
    REQUIRE_FALSE(error.has_value());
    const std::string committed = row.read(w);
    if (row.kind != Kind::Finalized) {
      CHECK(staged != before);
      CHECK(committed == staged);
    }
    w.endBlock();
    const std::string finalized = row.read(w);
    if (row.kind == Kind::Direct) CHECK(finalized == committed);
    if (row.kind == Kind::Finalized) CHECK(finalized != before);
    if (row.kind == Kind::BlockScoped) CHECK(finalized == before);
    if (row.effect) CHECK(row.effect(w) != effectAfterAbort);
    CHECK(rowsDiff(beforeRows, w.rows()) != "");
  }
  INFO("fresh persisted load");
  const Rows finalRows = w.rows();
  const std::string finalValue = row.read(w);
  w.reload();
  CHECK(row.read(w) == finalValue);
  CHECK(rowsDiff(finalRows, w.rows()) == "");
}

void runRows(const std::vector<Row>& rows) {
  for (const auto& row : rows) {
    DYNAMIC_SECTION(row.label) { lifecycle(row); }
  }
}

// ---------------------------------------------------------------------------
// SystemContract.
Msg stakeMsg(const Address& who, uint64_t units) {
  return Msg{who, kSystem, call("stake()"), uint256_t(uint256_t(units) * kStakeUnit)};
}
Msg delegateMsg(const Address& who, const PubKey& validator, uint64_t units) {
  return Msg{who, kSystem, call("delegate(string,uint256)", pubHex(validator), uint256_t(uint256_t(units) * kStakeUnit))};
}
Msg undelegateMsg(const Address& who, const PubKey& validator, uint64_t units) {
  return Msg{who, kSystem, call("undelegate(string,uint256)", pubHex(validator), uint256_t(uint256_t(units) * kStakeUnit))};
}
Msg voteMsg(const Address& who, const PubKey& validator, uint64_t slots) {
  return Msg{who, kSystem, call("voteSlots(string,uint64)", pubHex(validator), slots)};
}

void systemSetup(World& w, const std::vector<std::string>& validators, uint64_t numSlots, bool probe) {
  for (const Address& who : {kSysSender, kSysA2, kSysA3}) w.fund(who);
  if (probe) {
    w.deploy(kSystem, std::make_unique<W2SystemProbe>(validators, numSlots, uint64_t(4), kSystem, kSysSender, kChain),
             loaderFor<W2SystemProbe>());
  } else {
    w.deploy(kSystem, std::make_unique<SystemContract>(validators, numSlots, uint64_t(4), kSystem, kSysSender, kChain),
             loaderFor<SystemContract>());
  }
  w.finalizer = [](World& world) {
    std::vector<std::pair<PubKey, uint64_t>> updates;
    {
      ContractGlobals::Scope block(Address{}, Hash{}, uint64_t(world.height), uint64_t(world.timestamp));
      world.as<SystemContract>(kSystem).finishBlock(updates);
    }
    world.lastUpdates = show(updates);
  };
}

std::vector<Row> systemRows() {
  const auto single = [](World& w) { systemSetup(w, {pubHex(kV1)}, 1, false); };
  const auto twoGenesis = [](World& w) { systemSetup(w, {pubHex(kV1), pubHex(kV1b)}, 2, false); };
  const Step senderStake = [](World& w, int) { w.commit(stakeMsg(kSysSender, 5)); };
  const Mutator senderDelegate = [](World&, int phase) { return delegateMsg(kSysSender, kV1, phase == 0 ? 2 : 1); };
  return {
    {.label = "SystemContract.stakes_ via stake [PARTIAL direct]", .kind = Kind::Direct, .setup = single,
     .read = field<SysStakes, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return stakeMsg(kSysSender, phase == 0 ? 7 : 3); }},
    {.label = "SystemContract.delegations_ via delegate", .kind = Kind::Direct, .setup = single,
     .read = field<SysDelegations, SystemContract>(kSystem), .mutate = senderDelegate, .prepare = senderStake},
    {.label = "SystemContract.delegationDeltas_ via delegate, consumed by finishBlock", .kind = Kind::BlockScoped,
     .setup = single, .read = field<SysDeltas, SystemContract>(kSystem), .mutate = senderDelegate,
     .prepare = senderStake, .effect = field<SysVotes, SystemContract>(kSystem)},
    // Only the contract creator can bring in a new validator after the last legacy height.
    {.label = "SystemContract.validators_ via creator delegation to a new validator and finishBlock",
     .kind = Kind::Finalized, .setup = single, .read = field<SysValidators, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return delegateMsg(kSysSender, phase == 0 ? kV2 : kV3, 1); },
     .prepare = senderStake},
    {.label = "SystemContract.validatorVotes_ via delegate and finishBlock", .kind = Kind::Finalized, .setup = single,
     .read = field<SysVotes, SystemContract>(kSystem),
     .mutate = [](World&, int) { return delegateMsg(kSysSender, kV1, 1); }, .prepare = senderStake},
    {.label = "SystemContract.zeroMarkerRetirements_ via genesis marker undelegate, consumed by finishBlock",
     .kind = Kind::BlockScoped, .setup = twoGenesis, .read = field<SysRetirements, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return undelegateMsg(kSysSender, phase == 0 ? kV1 : kV1b, 1); },
     .effect = [](World& w) { return w.lastUpdates; }},
    {.label = "SystemContract.numSlots_ via voteSlots and finishBlock [PARTIAL direct]", .kind = Kind::Finalized,
     .setup = single, .read = field<SysNumSlots, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return voteMsg(kSysSender, kV1, phase == 0 ? 2 : 1); }},
    {.label = "SystemContract.maxSlots_ via probe setter (no mutating API) [PARTIAL direct]", .kind = Kind::Direct,
     .setup = [](World& w) { systemSetup(w, {pubHex(kV1)}, 1, true); },
     .read = field<SysMaxSlots, SystemContract>(kSystem),
     .mutate = [](World&, int phase) {
       return Msg{kSysSender, kSystem, call("probeMaxSlots(uint64)", uint64_t(phase == 0 ? 5 : 6))}; }},
    {.label = "SystemContract.targetSlots_ via voteSlots below quorum [INDIRECT_ONLY]", .kind = Kind::Direct,
     .setup = twoGenesis, .read = field<SysTargetSlots, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return voteMsg(kSysSender, kV1, phase == 0 ? 3 : 4); }},
    {.label = "SystemContract.targetSlotsModified_ via voteSlots, consumed by finishBlock [INDIRECT_ONLY]",
     .kind = Kind::BlockScoped, .setup = single, .read = field<SysTargetModified, SystemContract>(kSystem),
     .mutate = [](World&, int phase) { return voteMsg(kSysSender, kV1, phase == 0 ? 2 : 1); },
     .effect = field<SysNumSlots, SystemContract>(kSystem)},
  };
}

// ---------------------------------------------------------------------------
// ERC20 family: ERC20, ERC20Wrapper, Ownable and the NativeWrapper and
// ERC20Mintable inherited paths.
const Address kTok = at(0xb01);
const Address kTokProbe = at(0xb02);
const Address kWrapper = at(0xb03);
const Address kNative = at(0xb04);
const Address kMintable = at(0xb05);
const Address kOwnable = at(0xb06);

void erc20Setup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  w.deploy(kTok, std::make_unique<ERC20>("Token", "TOK", uint8_t(18), kBig, kTok, kSender, kChain), loaderFor<ERC20>());
  w.deploy(kTokProbe, std::make_unique<W2ERC20Probe>(kTokProbe, kSender, kChain), loaderFor<W2ERC20Probe>());
  w.deploy(kWrapper, std::make_unique<ERC20Wrapper>(kWrapper, kSender, kChain), loaderFor<ERC20Wrapper>());
  w.deploy(kNative, std::make_unique<NativeWrapper>("Wrapped", "WNT", uint8_t(18), kNative, kSender, kChain),
           loaderFor<NativeWrapper>());
  w.deploy(kMintable, std::make_unique<ERC20Mintable>("Mint", "MNT", uint8_t(18), kMintable, kSender, kChain),
           loaderFor<ERC20Mintable>());
  w.deploy(kOwnable, std::make_unique<Ownable>(kSender, kOwnable, kSender, kChain), loaderFor<Ownable>());
  w.commit(Msg{kSender, kTok, call("approve(address,uint256)", kWrapper, kBig)});
}

Mutator ownershipTransfer(const Address& target) {
  return [target](World&, int phase) {
    return Msg{phase == 0 ? kSender : kOther, target, call("transferOwnership(address)", phase == 0 ? kOther : kThird)};
  };
}

std::vector<Row> erc20Rows() {
  const Mutator nativeDeposit = [](World&, int phase) {
    return Msg{kSender, kNative, call("deposit()"), uint256_t(uint256_t(phase + 1) * 100)};
  };
  const Mutator mintableMint = [](World&, int phase) {
    return Msg{kSender, kMintable, call("mint(address,uint256)", kOther, uint256_t(uint256_t(phase + 1) * 10))};
  };
  std::vector<Row> rows = {
    {.label = "ERC20.name_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Name, ERC20>(kTokProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTokProbe, call("probeName(string)", std::string(phase == 0 ? "name-0" : "name-1"))}; }},
    {.label = "ERC20.symbol_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Symbol, ERC20>(kTokProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTokProbe, call("probeSymbol(string)", std::string(phase == 0 ? "SY0" : "SY1"))}; }},
    {.label = "ERC20.decimals_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Decimals, ERC20>(kTokProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTokProbe, call("probeDecimals(uint8)", uint8_t(phase == 0 ? 7 : 9))}; }},
    {.label = "ERC20.totalSupply_ via internal mint_", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Supply, ERC20>(kTokProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTokProbe, call("probeMint(address,uint256)", kOther, uint256_t(uint256_t(phase + 1) * 1000))}; }},
    {.label = "ERC20.balances_ via transfer", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Balances, ERC20>(kTok),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTok, call("transfer(address,uint256)", kOther, uint256_t(uint256_t(phase + 1) * 10))}; }},
    {.label = "ERC20.allowed_ via approve", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<E20Allowed, ERC20>(kTok),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kTok, call("approve(address,uint256)", kOther, uint256_t(uint256_t(phase + 1) * 5))}; }},
    {.label = "ERC20Wrapper.tokensAndBalances_ via deposit (nested ERC20 transferFrom)", .kind = Kind::Direct,
     .setup = erc20Setup, .read = field<WrapTokens, ERC20Wrapper>(kWrapper),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kWrapper, call("deposit(address,uint256)", kTok, uint256_t(uint256_t(phase + 1) * 10))}; }},
    {.label = "Ownable.owner_ via transferOwnership", .kind = Kind::Direct, .setup = erc20Setup,
     .read = field<OwnOwner, Ownable>(kOwnable), .mutate = ownershipTransfer(kOwnable)},
    {.label = "ERC20.balances_ via NativeWrapper deposit [inherited NativeWrapper->ERC20]", .kind = Kind::Direct,
     .setup = erc20Setup, .read = field<E20Balances, ERC20>(kNative), .mutate = nativeDeposit},
    {.label = "ERC20.totalSupply_ via NativeWrapper deposit [inherited NativeWrapper->ERC20]", .kind = Kind::Direct,
     .setup = erc20Setup, .read = field<E20Supply, ERC20>(kNative), .mutate = nativeDeposit},
    {.label = "ERC20.totalSupply_ via ERC20Mintable mint [inherited ERC20Mintable->ERC20]", .kind = Kind::Direct,
     .setup = erc20Setup, .read = field<E20Supply, ERC20>(kMintable), .mutate = mintableMint},
    {.label = "ERC20.balances_ via ERC20Mintable mint [inherited ERC20Mintable->ERC20]", .kind = Kind::Direct,
     .setup = erc20Setup, .read = field<E20Balances, ERC20>(kMintable), .mutate = mintableMint},
    {.label = "Ownable.owner_ via ERC20Mintable transferOwnership [inherited ERC20Mintable->Ownable]",
     .kind = Kind::Direct, .setup = erc20Setup, .read = field<OwnOwner, Ownable>(kMintable),
     .mutate = ownershipTransfer(kMintable)},
  };
#ifndef BUILD_TESTNET
  const Mutator generate = [](World&, int phase) {
    const std::vector<Address> addresses = phase == 0 ? std::vector<Address>{kOther, kThird} : std::vector<Address>{kSender};
    return Msg{kSender, kTok, call("generate(address[])", addresses)};
  };
  // Generate is refused from height 11 before any
  // write, so at this world's height 11 only the abort path exists and every
  // field and persisted row must stay unchanged.
  rows.push_back({.label = "ERC20.values_ via generate (refused from height 11, no write)", .kind = Kind::AbortOnly,
                  .setup = erc20Setup, .read = field<E20Values, ERC20>(kTok), .mutate = generate,
                  .expectError = "disabled after the last legacy height"});
  rows.push_back({.label = "ERC20.addresses_ via generate (refused from height 11, no write)", .kind = Kind::AbortOnly,
                  .setup = erc20Setup, .read = field<E20Addresses, ERC20>(kTok), .mutate = generate,
                  .expectError = "disabled after the last legacy height"});
  rows.push_back({.label = "ERC20.counter_ via generate (refused from height 11, no write)", .kind = Kind::AbortOnly,
                  .setup = erc20Setup, .read = field<E20Counter, ERC20>(kTok), .mutate = generate,
                  .expectError = "disabled after the last legacy height"});
#endif
  return rows;
}

// ---------------------------------------------------------------------------
// DEXV2: factory, pairs (created by the factory and directly deployed), router.
const Address kDexA = at(0xc01);
const Address kDexB = at(0xc02);
const Address kDexC = at(0xc03);
const Address kDexWrapped = at(0xc04);
const Address kFactory = at(0xc05);
const Address kRouter = at(0xc06);
const Address kDirectPair = at(0xc07);
const Address kPairProbe = at(0xc08);
const Address kRouterProbe = at(0xc09);
const Address kFeeSink = at(0xc0f);

Address mainPair(World& w) { return w.as<DEXV2Factory>(kFactory).getPair(kDexA, kDexB); }

void dexSetup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  w.addContractManager();
  for (const Address& token : {kDexA, kDexB, kDexC}) {
    w.deploy(token, std::make_unique<ERC20>("Dex", "DEX", uint8_t(18), kBig, token, kSender, kChain), loaderFor<ERC20>());
  }
  w.deploy(kDexWrapped, std::make_unique<NativeWrapper>("Wrapped", "WNT", uint8_t(18), kDexWrapped, kSender, kChain),
           loaderFor<NativeWrapper>());
  w.deploy(kFactory, std::make_unique<DEXV2Factory>(kSender, kFactory, kSender, kChain), loaderFor<DEXV2Factory>());
  w.deploy(kRouter, std::make_unique<DEXV2Router02>(kFactory, kDexWrapped, kRouter, kSender, kChain),
           loaderFor<DEXV2Router02>());
  w.deploy(kDirectPair, std::make_unique<DEXV2Pair>(kDirectPair, kSender, kChain), loaderFor<DEXV2Pair>());
  w.deploy(kPairProbe, std::make_unique<W2PairProbe>(kPairProbe, kFactory, kChain), loaderFor<W2PairProbe>());
  w.deploy(kRouterProbe, std::make_unique<W2RouterProbe>(kFactory, kDexWrapped, kRouterProbe, kSender, kChain),
           loaderFor<W2RouterProbe>());
  w.commit(Msg{kSender, kFactory, call("createPair(address,address)", kDexA, kDexB)});
  w.commit(Msg{kSender, kFactory, call("setFeeTo(address)", kFeeSink)});
  const Address pair = mainPair(w);
  REQUIRE(pair != Address());
  const uint256_t seed = uint256_t(uint256_t(1'000'000'000'000'000'000ULL) * 1000);
  w.commit(Msg{kSender, kDexA, call("transfer(address,uint256)", pair, seed)});
  w.commit(Msg{kSender, kDexB, call("transfer(address,uint256)", pair, seed)});
  w.commit(Msg{kSender, pair, call("mint(address)", kSender)});
  w.commit(Msg{kSender, kDexA, call("approve(address,uint256)", kRouter, kBig)});
  w.commit(Msg{kSender, kDexB, call("approve(address,uint256)", kRouter, kBig)});
}

Step fundPair(bool token0, bool token1) {
  return [token0, token1](World& w, int phase) {
    const Address pair = mainPair(w);
    const uint256_t amount = uint256_t(uint256_t(1'000'000'000'000'000'000ULL) * (phase + 1));
    if (token0) w.commit(Msg{kSender, w.as<DEXV2Pair>(pair).token0(), call("transfer(address,uint256)", pair, amount)});
    if (token1) w.commit(Msg{kSender, w.as<DEXV2Pair>(pair).token1(), call("transfer(address,uint256)", pair, amount)});
  };
}

template <typename Tag> Reader mainPairField() {
  return [](World& w) { return snap(fieldOf<Tag>(std::as_const(w.as<DEXV2Pair>(mainPair(w))))); };
}
template <typename Tag> Reader mainPairERC20Field() {
  return [](World& w) { return snap(fieldOf<Tag>(std::as_const(w.as<ERC20>(mainPair(w))))); };
}

std::vector<Row> dexRows() {
  const Mutator sync = [](World& w, int) { return Msg{kSender, mainPair(w), call("sync()")}; };
  const Mutator mintTo = [](World& w, int) { return Msg{kSender, mainPair(w), call("mint(address)", kOther)}; };
  const Mutator createPair = [](World&, int phase) {
    return Msg{kSender, kFactory, call("createPair(address,address)", phase == 0 ? kDexA : kDexB, kDexC)};
  };
  return {
    {.label = "DEXV2Factory.feeTo_ via setFeeTo", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<FacFeeTo, DEXV2Factory>(kFactory),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kFactory, call("setFeeTo(address)", phase == 0 ? at(0xc10) : at(0xc11))}; }},
    {.label = "DEXV2Factory.feeToSetter_ via setFeeToSetter", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<FacFeeToSetter, DEXV2Factory>(kFactory),
     .mutate = [](World&, int phase) {
       return Msg{phase == 0 ? kSender : kOther, kFactory, call("setFeeToSetter(address)", phase == 0 ? kOther : kThird)}; }},
    {.label = "DEXV2Factory.allPairs_ via createPair (new pair contract)", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<FacAllPairs, DEXV2Factory>(kFactory), .mutate = createPair},
    {.label = "DEXV2Factory.getPair_ via createPair (new pair contract)", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<FacGetPair, DEXV2Factory>(kFactory), .mutate = createPair},
    {.label = "DEXV2Pair.factory_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<PairFactory, DEXV2Pair>(kPairProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kPairProbe, call("probeFactory(address)", phase == 0 ? at(0xc20) : at(0xc21))}; }},
    {.label = "DEXV2Pair.token0_ via initialize", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<PairToken0, DEXV2Pair>(kDirectPair),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kDirectPair, call("initialize(address,address)", phase == 0 ? kDexA : kDexC, kDexB)}; }},
    {.label = "DEXV2Pair.token1_ via initialize", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<PairToken1, DEXV2Pair>(kDirectPair),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kDirectPair, call("initialize(address,address)", kDexA, phase == 0 ? kDexB : kDexC)}; }},
    {.label = "DEXV2Pair.reserve0_ via sync after a token0 deposit", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairReserve0>(), .mutate = sync, .prepare = fundPair(true, false)},
    {.label = "DEXV2Pair.reserve1_ via sync after a token1 deposit", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairReserve1>(), .mutate = sync, .prepare = fundPair(false, true)},
    {.label = "DEXV2Pair.blockTimestampLast_ via sync", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairTimestamp>(), .mutate = sync},
    {.label = "DEXV2Pair.price0CumulativeLast_ via sync", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairPrice0>(), .mutate = sync},
    {.label = "DEXV2Pair.price1CumulativeLast_ via sync", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairPrice1>(), .mutate = sync},
    {.label = "DEXV2Pair.kLast_ via mint with the fee on", .kind = Kind::Direct, .setup = dexSetup,
     .read = mainPairField<PairKLast>(), .mutate = mintTo, .prepare = fundPair(true, true)},
    {.label = "DEXV2Router02.factory_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<RouterFactory, DEXV2Router02>(kRouterProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kRouterProbe, call("probeFactory(address)", phase == 0 ? at(0xc30) : at(0xc31))}; }},
    {.label = "DEXV2Router02.wrappedNative_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = dexSetup,
     .read = field<RouterWrapped, DEXV2Router02>(kRouterProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kRouterProbe, call("probeWrapped(address)", phase == 0 ? at(0xc32) : at(0xc33))}; }},
    {.label = "DEXV2Pair.reserve0_ via DEXV2Router02 addLiquidity (nested native calls)", .kind = Kind::Direct,
     .setup = dexSetup, .read = mainPairField<PairReserve0>(),
     .mutate = [](World&, int phase) {
       const uint256_t amount = uint256_t(uint256_t(1'000'000'000'000'000'000ULL) * (phase + 1));
       return Msg{kSender, kRouter,
         call("addLiquidity(address,address,uint256,uint256,uint256,uint256,address,uint256)",
              kDexA, kDexB, amount, amount, uint256_t(0), uint256_t(0), kSender, kBig)}; }},
    {.label = "ERC20.balances_ via DEXV2Pair mint [inherited DEXV2Pair->ERC20]", .kind = Kind::Direct,
     .setup = dexSetup, .read = mainPairERC20Field<E20Balances>(), .mutate = mintTo, .prepare = fundPair(true, true)},
    {.label = "ERC20.totalSupply_ via DEXV2Pair mint [inherited DEXV2Pair->ERC20]", .kind = Kind::Direct,
     .setup = dexSetup, .read = mainPairERC20Field<E20Supply>(), .mutate = mintTo, .prepare = fundPair(true, true)},
    {.label = "ERC20.allowed_ via DEXV2Pair approve [inherited DEXV2Pair->ERC20]", .kind = Kind::Direct,
     .setup = dexSetup, .read = mainPairERC20Field<E20Allowed>(),
     .mutate = [](World& w, int phase) {
       return Msg{kSender, mainPair(w), call("approve(address,uint256)", kOther, uint256_t(uint256_t(phase + 1) * 5))}; }},
  };
}

// ---------------------------------------------------------------------------
// ERC721 family: ERC721 (through ERC721Test), ERC721Test, ERC721URIStorage.
const Address kNft = at(0xd01);
const Address kNftProbe = at(0xd02);
const Address kUri = at(0xd03);

void erc721Setup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  w.deploy(kNft, std::make_unique<ERC721Test>("W2Nft", "WNFT", uint64_t(100), kNft, kSender, kChain),
           loaderFor<ERC721Test>());
  w.deploy(kNftProbe, std::make_unique<W2NftProbe>(kNftProbe, kSender, kChain), loaderFor<W2NftProbe>());
  w.deploy(kUri, std::make_unique<W2UriProbe>(kUri, kSender, kChain), loaderFor<W2UriProbe>());
  w.commit(Msg{kSender, kNft, call("mint(address)", kSender)});
  w.commit(Msg{kSender, kNft, call("mint(address)", kSender)});
  w.commit(Msg{kSender, kUri, call("createToken(uint256)", uint256_t(7))});
}

std::vector<Row> erc721Rows() {
  const Mutator createUriToken = [](World&, int phase) {
    return Msg{kSender, kUri, call("createToken(uint256)", uint256_t(phase == 0 ? 8 : 9))};
  };
  return {
    {.label = "ERC721.name_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<N721Name, ERC721>(kNftProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNftProbe, call("probeName(string)", std::string(phase == 0 ? "nft-0" : "nft-1"))}; }},
    {.label = "ERC721.symbol_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<N721Symbol, ERC721>(kNftProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNftProbe, call("probeSymbol(string)", std::string(phase == 0 ? "N0" : "N1"))}; }},
    {.label = "ERC721.owners_ via transferFrom [inherited ERC721Test->ERC721]", .kind = Kind::Direct,
     .setup = erc721Setup, .read = field<N721Owners, ERC721>(kNft),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNft, call("transferFrom(address,address,uint256)", kSender, kOther, uint256_t(phase))}; }},
    {.label = "ERC721.balances_ via mint [inherited ERC721Test->ERC721]", .kind = Kind::Direct,
     .setup = erc721Setup, .read = field<N721Balances, ERC721>(kNft),
     .mutate = [](World&, int) { return Msg{kSender, kNft, call("mint(address)", kOther)}; }},
    {.label = "ERC721.tokenApprovals_ via approve [inherited ERC721Test->ERC721]", .kind = Kind::Direct,
     .setup = erc721Setup, .read = field<N721Approvals, ERC721>(kNft),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNft, call("approve(address,uint256)", phase == 0 ? kOther : kThird, uint256_t(phase))}; }},
    {.label = "ERC721.operatorAddressApprovals_ via setApprovalForAll [inherited ERC721Test->ERC721]",
     .kind = Kind::Direct, .setup = erc721Setup, .read = field<N721Operators, ERC721>(kNft),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNft, call("setApprovalForAll(address,bool)", kOther, phase == 0)}; }},
    {.label = "ERC721URIStorage._tokenURIs via setTokenURI_", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<UriTokens, ERC721URIStorage>(kUri),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kUri, call("setURI(uint256,string)", uint256_t(7), std::string(phase == 0 ? "uri:0" : "uri:1"))}; }},
    {.label = "ERC721Test.tokenIdCounter_ via mint", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<NTestCounter, ERC721Test>(kNft),
     .mutate = [](World&, int) { return Msg{kSender, kNft, call("mint(address)", kSender)}; }},
    {.label = "ERC721Test.maxTokens_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<NTestMax, ERC721Test>(kNftProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kNftProbe, call("probeMaxTokens(uint64)", uint64_t(phase == 0 ? 50 : 60))}; }},
    {.label = "ERC721Test.totalSupply_ via burn", .kind = Kind::Direct, .setup = erc721Setup,
     .read = field<NTestSupply, ERC721Test>(kNft),
     .mutate = [](World&, int phase) { return Msg{kSender, kNft, call("burn(uint256)", uint256_t(phase))}; }},
    {.label = "ERC721.owners_ via ERC721URIStorage token creation [inherited ERC721URIStorage->ERC721]",
     .kind = Kind::Direct, .setup = erc721Setup, .read = field<N721Owners, ERC721>(kUri), .mutate = createUriToken},
    {.label = "ERC721.balances_ via ERC721URIStorage token creation [inherited ERC721URIStorage->ERC721]",
     .kind = Kind::Direct, .setup = erc721Setup, .read = field<N721Balances, ERC721>(kUri), .mutate = createUriToken},
  };
}

// ---------------------------------------------------------------------------
// OrderBook.
const Address kBookA = at(0xe01);
const Address kBookB = at(0xe02);
const Address kBook = at(0xe03);
const Address kBookProbe = at(0xe04);

void bookSetup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  w.deploy(kBookA, std::make_unique<ERC20>("Asset A", "AAA", uint8_t(18), kBig, kBookA, kSender, kChain), loaderFor<ERC20>());
  w.deploy(kBookB, std::make_unique<ERC20>("Asset B", "BBB", uint8_t(18), kBig, kBookB, kSender, kChain), loaderFor<ERC20>());
  w.deploy(kBook, std::make_unique<OrderBook>(kBookA, "AAA", uint8_t(18), kBookB, "BBB", uint8_t(18), kBook, kSender, kChain),
           loaderFor<OrderBook>());
  w.deploy(kBookProbe, std::make_unique<W2BookProbe>(kBookA, kBookB, kBookProbe, kSender, kChain), loaderFor<W2BookProbe>());
  w.commit(Msg{kSender, kBookB, call("transfer(address,uint256)", kOther, uint256_t(kBig / 2))});
  w.commit(Msg{kSender, kBookA, call("approve(address,uint256)", kBook, kBig)});
  w.commit(Msg{kSender, kBookB, call("approve(address,uint256)", kBook, kBig)});
  w.commit(Msg{kOther, kBookB, call("approve(address,uint256)", kBook, kBig)});
}

Msg askMsg(uint64_t amount, uint64_t price) {
  return Msg{kSender, kBook, call("addAskLimitOrder(uint256,uint256)", uint256_t(amount), uint256_t(price))};
}
Msg bidMsg(uint64_t amount, uint64_t price) {
  return Msg{kOther, kBook, call("addBidLimitOrder(uint256,uint256)", uint256_t(amount), uint256_t(price))};
}

Mutator bookProbeAddress(const std::string& signature, uint64_t first) {
  return [signature, first](World&, int phase) { return Msg{kSender, kBookProbe, call(signature, at(first + phase))}; };
}
Mutator bookProbeString(const std::string& signature) {
  return [signature](World&, int phase) {
    return Msg{kSender, kBookProbe, call(signature, std::string(phase == 0 ? "T0" : "T1"))};
  };
}
Mutator bookProbeUint(const std::string& signature) {
  return [signature](World&, int phase) {
    return Msg{kSender, kBookProbe, call(signature, uint256_t(uint256_t(phase + 2) * 1'000'000'000'000ULL))};
  };
}

std::vector<Row> orderbookRows() {
  return {
    {.label = "OrderBook.nextOrderID_ via addAskLimitOrder", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBNext, OrderBook>(kBook), .mutate = [](World&, int) { return askMsg(10, 100); }},
    {.label = "OrderBook.asks_ via addAskLimitOrder (escrow transferFrom)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBAsks, OrderBook>(kBook),
     .mutate = [](World&, int phase) { return askMsg(10, phase == 0 ? 100 : 110); }},
    {.label = "OrderBook.bids_ via addBidLimitOrder (escrow transferFrom)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBBids, OrderBook>(kBook),
     .mutate = [](World&, int phase) { return bidMsg(5, phase == 0 ? 90 : 80); }},
    {.label = "OrderBook.lastPrice_ via a filled bid (nested token settlement)", .kind = Kind::Direct,
     .setup = [](World& w) { bookSetup(w); w.commit(askMsg(1, 100)); w.commit(askMsg(1, 120)); },
     .read = field<OBLast, OrderBook>(kBook),
     .mutate = [](World&, int phase) { return bidMsg(1, phase == 0 ? 100 : 120); }},
    {.label = "OrderBook.spread_ via a resting bid", .kind = Kind::Direct,
     .setup = [](World& w) { bookSetup(w); w.commit(askMsg(10, 100)); },
     .read = field<OBSpread, OrderBook>(kBook),
     .mutate = [](World&, int phase) { return bidMsg(1, phase == 0 ? 90 : 95); }},
    {.label = "OrderBook.addressAssetA_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBAssetA, OrderBook>(kBookProbe), .mutate = bookProbeAddress("probeAssetA(address)", 0xe10)},
    {.label = "OrderBook.addressAssetB_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBAssetB, OrderBook>(kBookProbe), .mutate = bookProbeAddress("probeAssetB(address)", 0xe20)},
    {.label = "OrderBook.tickerAssetA_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBTickerA, OrderBook>(kBookProbe), .mutate = bookProbeString("probeTickerA(string)")},
    {.label = "OrderBook.tickerAssetB_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBTickerB, OrderBook>(kBookProbe), .mutate = bookProbeString("probeTickerB(string)")},
    {.label = "OrderBook.tickSize_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBTick, OrderBook>(kBookProbe), .mutate = bookProbeUint("probeTickSize(uint256)")},
    {.label = "OrderBook.lotSize_ via probe setter (no mutating API)", .kind = Kind::Direct, .setup = bookSetup,
     .read = field<OBLot, OrderBook>(kBookProbe), .mutate = bookProbeUint("probeLotSize(uint256)")},
    {.label = "OrderBook.stops_ via probe stop-order entry (no registered stop API)", .kind = Kind::Direct,
     .setup = bookSetup, .read = field<OBStops, OrderBook>(kBookProbe),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kBookProbe, call("probeStop(uint256)", uint256_t(phase == 0 ? 150 : 200))}; }},
  };
}

// ---------------------------------------------------------------------------
// Other native contracts.
const Address kSimple = at(0xf01);
const Address kThrowA = at(0xf02);
const Address kThrowB = at(0xf03);
const Address kThrowC = at(0xf04);
const Address kThrowAProbe = at(0xf05);
const Address kThrowBProbe = at(0xf06);
const Address kRandom = at(0xf07);
const Address kThrowVars = at(0xf08);

void otherSetup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  w.deploy(kSimple, std::make_unique<SimpleContract>("initial", uint256_t(1),
             std::make_tuple(std::string("tuple"), uint256_t(2)), kSimple, kSender, kChain),
           loaderFor<SimpleContract>());
  w.deploy(kThrowA, std::make_unique<ThrowTestA>(kThrowA, kSender, kChain), loaderFor<ThrowTestA>());
  w.deploy(kThrowB, std::make_unique<ThrowTestB>(kThrowB, kSender, kChain), loaderFor<ThrowTestB>());
  w.deploy(kThrowC, std::make_unique<ThrowTestC>(kThrowC, kSender, kChain), loaderFor<ThrowTestC>());
  w.deploy(kThrowAProbe, std::make_unique<W2ThrowAProbe>(kThrowAProbe, kSender, kChain), loaderFor<W2ThrowAProbe>());
  w.deploy(kThrowBProbe, std::make_unique<W2ThrowBProbe>(kThrowBProbe, kSender, kChain), loaderFor<W2ThrowBProbe>());
  w.deploy(kRandom, std::make_unique<RandomnessTest>(kRandom, kSender, kChain), loaderFor<RandomnessTest>());
}

std::vector<Row> otherRows() {
  return {
    {.label = "SimpleContract.name_ via setName", .kind = Kind::Direct, .setup = otherSetup,
     .read = field<SimpleName, SimpleContract>(kSimple),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kSimple, call("setName(string)", std::string(phase == 0 ? "name-0" : "name-1"))}; }},
    {.label = "SimpleContract.number_ via setNumber", .kind = Kind::Direct, .setup = otherSetup,
     .read = field<SimpleNumber, SimpleContract>(kSimple),
     .mutate = [](World&, int phase) { return Msg{kSender, kSimple, call("setNumber(uint256)", uint256_t(phase + 5))}; }},
    {.label = "SimpleContract.tuple_ via setTuple", .kind = Kind::Direct, .setup = otherSetup,
     .read = field<SimpleTuple, SimpleContract>(kSimple),
     .mutate = [](World&, int phase) {
       return Msg{kSender, kSimple, call("setTuple((string,uint256))",
         std::make_tuple(std::string(phase == 0 ? "t0" : "t1"), uint256_t(phase + 10)))}; }},
    {.label = "ThrowTestA.num_ via setNumA, whose nested ThrowTestB call always throws (abort path)",
     .kind = Kind::AbortOnly, .setup = otherSetup, .read = field<ThrowANum, ThrowTestA>(kThrowA),
     .mutate = [](World&, int) {
       return Msg{kSender, kThrowA, call("setNumA(uint8,address,uint8,address,uint8)",
         uint8_t(1), kThrowB, uint8_t(2), kThrowC, uint8_t(3))}; },
     .expectError = "Intended throw in ThrowTestB"},
    {.label = "ThrowTestA.num_ via probe setter (commit path; no succeeding API)", .kind = Kind::Direct,
     .setup = otherSetup, .read = field<ThrowANum, ThrowTestA>(kThrowAProbe),
     .mutate = [](World&, int phase) { return Msg{kSender, kThrowAProbe, call("probeNum(uint8)", uint8_t(phase + 7))}; }},
    {.label = "ThrowTestB.num_ via setNumB, which always throws after the write (abort path)",
     .kind = Kind::AbortOnly, .setup = otherSetup, .read = field<ThrowBNum, ThrowTestB>(kThrowB),
     .mutate = [](World&, int) {
       return Msg{kSender, kThrowB, call("setNumB(uint8,address,uint8)", uint8_t(2), kThrowC, uint8_t(3))}; },
     .expectError = "Intended throw in ThrowTestB"},
    {.label = "ThrowTestB.num_ via probe setter (commit path; no succeeding API)", .kind = Kind::Direct,
     .setup = otherSetup, .read = field<ThrowBNum, ThrowTestB>(kThrowBProbe),
     .mutate = [](World&, int phase) { return Msg{kSender, kThrowBProbe, call("probeNum(uint8)", uint8_t(phase + 7))}; }},
    {.label = "ThrowTestC.num_ via setNumC", .kind = Kind::Direct, .setup = otherSetup,
     .read = field<ThrowCNum, ThrowTestC>(kThrowC),
     .mutate = [](World&, int phase) { return Msg{kSender, kThrowC, call("setNumC(uint8)", uint8_t(phase + 7))}; }},
    {.label = "RandomnessTest.randomValue_ via setRandom", .kind = Kind::Direct, .setup = otherSetup,
     .read = field<RandomValue, RandomnessTest>(kRandom),
     .mutate = [](World&, int) { return Msg{kSender, kRandom, call("setRandom()")}; }},
  };
}

// TestThrowVars: the creation constructor always throws, so no instance can be
// deployed; a restored instance never enables registration, so at height 11 a
// write to any of its fields is rejected before it happens (fails closed).
void throwVarsSetup(World& w) {
  for (const Address& who : {kSender, kOther, kThird}) w.fund(who);
  const std::string path = w.root + "/throw-vars-seed";
  DB db(path);
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, kThrowVars.asBytes());
  DBBatch batch;
  batch.push_back(StrConv::stringToBytes("contractName_"), StrConv::stringToBytes("TestThrowVars"), prefix);
  batch.push_back(StrConv::stringToBytes("contractAddress_"), kThrowVars, prefix);
  batch.push_back(StrConv::stringToBytes("contractCreator_"), kSender, prefix);
  batch.push_back(StrConv::stringToBytes("contractChainId_"), UintConv::uint64ToBytes(kChain), prefix);
  REQUIRE(db.putBatch(batch));
  w.deploy(kThrowVars, std::make_unique<W2ThrowVarsProbe>(kThrowVars, db), loaderFor<W2ThrowVarsProbe>());
}

std::vector<Row> throwVarsRows() {
  const auto probe = [](const std::string& signature) -> Mutator {
    return [signature](World&, int) { return Msg{kSender, kThrowVars, call(signature, std::string("x"))}; };
  };
  return {
    {.label = "TestThrowVars.var1_ via loaded probe setter (unregistered field fails closed)", .kind = Kind::AbortOnly,
     .setup = throwVarsSetup, .read = field<TTVVar1, TestThrowVars>(kThrowVars), .mutate = probe("probeVar1(string)"),
     .expectError = "requires registration"},
    {.label = "TestThrowVars.var2_ via loaded probe setter (unregistered field fails closed)", .kind = Kind::AbortOnly,
     .setup = throwVarsSetup, .read = field<TTVVar2, TestThrowVars>(kThrowVars), .mutate = probe("probeVar2(string)"),
     .expectError = "requires registration"},
    {.label = "TestThrowVars.var3_ via loaded probe setter (unregistered field fails closed)", .kind = Kind::AbortOnly,
     .setup = throwVarsSetup, .read = field<TTVVar3, TestThrowVars>(kThrowVars), .mutate = probe("probeVar3(string)"),
     .expectError = "requires registration"},
  };
}

} // namespace field_lifecycle

using namespace field_lifecycle;

TEST_CASE("SystemContract field lifecycle", "[lifecycle][system]") {
  runRows(systemRows());
}

TEST_CASE("ERC20 family field lifecycle", "[lifecycle][erc20]") {
  runRows(erc20Rows());
}

TEST_CASE("DEXV2 field lifecycle", "[lifecycle][dexv2]") {
  runRows(dexRows());
}

TEST_CASE("ERC721 family field lifecycle", "[lifecycle][erc721]") {
  runRows(erc721Rows());
}

TEST_CASE("OrderBook field lifecycle", "[lifecycle][orderbook]") {
  runRows(orderbookRows());
}

TEST_CASE("Other native field lifecycle", "[lifecycle][other]") {
  runRows(otherRows());
}

TEST_CASE("TestThrowVars fields are unreachable and fail closed", "[lifecycle][other]") {
  CHECK_THROWS_WITH(TestThrowVars("a", "b", "c", kThrowVars, kSender, kChain),
                    Catch::Matchers::ContainsSubstring("Throw from create ctor"));
  runRows(throwVarsRows());
}

TEST_CASE("Inventory maps every active field and inherited path to a row",
          "[lifecycle][inventory]") {
  std::vector<std::string> labels;
  for (const auto& rows : {systemRows(), erc20Rows(), dexRows(), erc721Rows(), orderbookRows(), otherRows(), throwVarsRows()}) {
    for (const auto& row : rows) labels.push_back(row.label);
  }
  const std::vector<std::string> fields = {
    "SystemContract.delegations_", "SystemContract.validators_", "SystemContract.validatorVotes_",
    "SystemContract.delegationDeltas_", "SystemContract.zeroMarkerRetirements_",
    "SystemContract.numSlots_", "SystemContract.maxSlots_", "SystemContract.stakes_",
    "SystemContract.targetSlots_", "SystemContract.targetSlotsModified_",
    "ERC20.name_", "ERC20.symbol_", "ERC20.decimals_", "ERC20.totalSupply_", "ERC20.balances_", "ERC20.allowed_",
#ifndef BUILD_TESTNET
    "ERC20.values_", "ERC20.addresses_", "ERC20.counter_",
#endif
    "ERC20Wrapper.tokensAndBalances_", "Ownable.owner_",
    "DEXV2Pair.factory_", "DEXV2Pair.token0_", "DEXV2Pair.token1_", "DEXV2Pair.reserve0_", "DEXV2Pair.reserve1_",
    "DEXV2Pair.blockTimestampLast_", "DEXV2Pair.price0CumulativeLast_", "DEXV2Pair.price1CumulativeLast_",
    "DEXV2Pair.kLast_", "DEXV2Factory.feeTo_", "DEXV2Factory.feeToSetter_", "DEXV2Factory.allPairs_",
    "DEXV2Factory.getPair_", "DEXV2Router02.factory_", "DEXV2Router02.wrappedNative_",
    "ERC721.name_", "ERC721.symbol_", "ERC721.owners_", "ERC721.balances_", "ERC721.tokenApprovals_",
    "ERC721.operatorAddressApprovals_", "ERC721URIStorage._tokenURIs", "ERC721Test.tokenIdCounter_",
    "ERC721Test.maxTokens_", "ERC721Test.totalSupply_",
    "OrderBook.nextOrderID_", "OrderBook.addressAssetA_", "OrderBook.addressAssetB_", "OrderBook.tickerAssetA_",
    "OrderBook.tickerAssetB_", "OrderBook.spread_", "OrderBook.tickSize_", "OrderBook.lotSize_",
    "OrderBook.lastPrice_", "OrderBook.bids_", "OrderBook.asks_", "OrderBook.stops_",
    "SimpleContract.name_", "SimpleContract.number_", "SimpleContract.tuple_",
    "ThrowTestA.num_", "ThrowTestB.num_", "ThrowTestC.num_",
    "TestThrowVars.var1_", "TestThrowVars.var2_", "TestThrowVars.var3_", "RandomnessTest.randomValue_",
  };
#ifndef BUILD_TESTNET
  CHECK(fields.size() == 68);
#endif
  for (const auto& name : fields) {
    INFO(name);
    CHECK(std::any_of(labels.begin(), labels.end(),
                      [&name](const std::string& label) { return label.starts_with(name + " "); }));
  }
  for (const std::string path : {"[inherited NativeWrapper->ERC20]", "[inherited DEXV2Pair->ERC20]",
                                 "[inherited ERC20Mintable->ERC20]", "[inherited ERC20Mintable->Ownable]",
                                 "[inherited ERC721URIStorage->ERC721]", "[inherited ERC721Test->ERC721]"}) {
    INFO(path);
    CHECK(std::any_of(labels.begin(), labels.end(),
                      [&path](const std::string& label) { return label.find(path) != std::string::npos; }));
  }
}
