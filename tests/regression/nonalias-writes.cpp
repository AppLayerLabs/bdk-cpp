// SPDX-License-Identifier: MIT
//
// ERC20, ERC721 and DEXV2Factory map writes that hand out
// no mutable alias. From height 11 a nested native frame copies the
// map entries that operator[]/at handed out earlier in its transaction. ERC20
// balance writes (transfer, transferFrom, mint, burn) and DEXV2Factory
// createPair used operator[], so a transaction looping over fresh recipients
// made every later frame copy every entry written so far, and one createPair
// on a hub token made every later frame copy the hub's whole inner getPair_
// map. ERC721 transfer/mint/burn/approve had the same one-line pattern.
//
// From height 11 these writes go through the map API (one journaled entry,
// no alias); createPair uses the single inner-entry write (assignNested).
//
// This file checks:
//   * bounded work at height 11: after N transfers / transferFroms / mints /
//     burns / NFT mint-approve-transfer-burn rounds, or one createPair on a
//     hub token with P pairs, a nested frame started in the same transaction
//     would copy no entry of those maps (the frame-start capture set is read
//     directly from the production maps);
//   * exactness: heights 10 (legacy code path) and 11 give identical errors,
//     gas, events, observed intermediate state and persisted rows for
//     committed, failed-child, failed-root, underflow and discarded
//     transactions over ERC20, ERC20Mintable, ERC721Test and the DEX
//     createPair / mint / burn flow, plus a height 10 -> 11 crossover.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/erc721test.h"
#include "contract/templates/mintableerc20.h"
#include "contract/templates/standards/erc20.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace non_alias {

// Test-only access to the production maps and their transaction state.
template <typename Tag, auto Member> struct Steal {
  friend auto memberOf(Tag) { return Member; }
};
using BalanceMap = SafeUnorderedMap<Address, uint256_t>;
using CountMap = SafeUnorderedMap<Address, uint64_t>;
using TokenMap = SafeUnorderedMap<uint64_t, Address>;
using PairMap = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, Address, SafeHash>>;
struct E20Balances { friend auto memberOf(E20Balances); };
template struct Steal<E20Balances, &ERC20::balances_>;
struct N721Balances { friend auto memberOf(N721Balances); };
template struct Steal<N721Balances, &ERC721::balances_>;
struct N721Owners { friend auto memberOf(N721Owners); };
template struct Steal<N721Owners, &ERC721::owners_>;
struct N721Approvals { friend auto memberOf(N721Approvals); };
template struct Steal<N721Approvals, &ERC721::tokenApprovals_>;
struct FactoryPairs { friend auto memberOf(FactoryPairs); };
template struct Steal<FactoryPairs, &DEXV2Factory::getPair_>;
struct BalanceScoped { friend auto memberOf(BalanceScoped); };
template struct Steal<BalanceScoped, &BalanceMap::scoped_>;
struct CountScoped { friend auto memberOf(CountScoped); };
template struct Steal<CountScoped, &CountMap::scoped_>;
struct TokenScoped { friend auto memberOf(TokenScoped); };
template struct Steal<TokenScoped, &TokenMap::scoped_>;
struct PairScoped { friend auto memberOf(PairScoped); };
template struct Steal<PairScoped, &PairMap::scoped_>;

// Map entries the frame-start capture (captureScopedAliases) copies when a
// nested frame starts now: one per aliased key, plus the whole inner map for
// a nested map; a mutable-iterator alias copies the whole map.
template <typename ScopedTag, typename Map> uint64_t frameCaptureEntries(const Map& map) {
  const auto& scoped = map.*memberOf(ScopedTag{});
  if (!scoped) return 0;
  if (scoped->iteratorAliased) return std::numeric_limits<uint32_t>::max();
  uint64_t entries = 0;
  for (const auto& key : scoped->aliasedKeys) {
    entries += 1;
    if constexpr (std::is_same_v<Map, PairMap>) {
      if (const auto it = std::as_const(map).find(key); it != map.cend()) entries += it->second.size();
    }
  }
  return entries;
}

constexpr uint64_t kChain = 1;

Address at(uint64_t n) {
  Bytes raw(20, 0);
  for (int i = 0; i < 8; ++i) raw[19 - i] = static_cast<uint8_t>(n >> (8 * i));
  return Address(raw);
}

const Address kSender = at(0xd01);
const Address kOwner = at(0xd02);
const Address kSink = at(0xd03);
const Address kProbe = at(0xe01);
const Address kTokenA = at(0xe02);
const Address kTokenB = at(0xe03);
const Address kTokenC = at(0xe04);
const Address kMintable = at(0xe05);
const Address kNft = at(0xe06);
const Address kFactory = at(0xe07);
const Address kHub = at(0xe08);

Address freshAt(uint64_t i) { return at(0x400000000ULL + i); }
Address hubPeerAt(uint64_t i) { return at(0x500000000ULL + i); }
Address hubPairAt(uint64_t i) { return at(0x600000000ULL + i); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

const uint256_t kSupply("1000000000000000000000");

// ---------------------------------------------------------------------------
// Test-only native contract driving the production contracts through nested
// native frames.
class EntryWriteProbe final : public DynamicContract {
  public:
    ERC20* tokenA = nullptr;
    ERC20* tokenB = nullptr;
    ERC20Mintable* mintable = nullptr;
    ERC721Test* nft = nullptr;
    DEXV2Factory* factory = nullptr;
    uint64_t captured = 0;
    std::string observed;

    EntryWriteProbe(const Address& self, const Address& creator, uint64_t chain)
      : DynamicContract("NonAliasProbe", self, creator, chain) {
      registerContractFunctions();
    }

    uint64_t peek() const { return 0; }

    // Entries a nested frame started now would copy, over every production
    // map the methods below write.
    uint64_t pendingCapture() const {
      uint64_t entries = 0;
      for (const ERC20* token : {static_cast<const ERC20*>(tokenA), static_cast<const ERC20*>(tokenB),
                                 static_cast<const ERC20*>(mintable)}) {
        if (token != nullptr) entries += frameCaptureEntries<BalanceScoped>(token->*memberOf(E20Balances{}));
      }
      if (nft != nullptr) {
        entries += frameCaptureEntries<CountScoped>(nft->*memberOf(N721Balances{}));
        entries += frameCaptureEntries<TokenScoped>(nft->*memberOf(N721Owners{}));
        entries += frameCaptureEntries<TokenScoped>(nft->*memberOf(N721Approvals{}));
      }
      if (factory != nullptr) entries += frameCaptureEntries<PairScoped>(factory->*memberOf(FactoryPairs{}));
      return entries;
    }

    // Record the capture set, then start nested frames that would copy it.
    void settle(uint64_t frames) {
      captured = pendingCapture();
      for (uint64_t i = 0; i < frames; ++i) (void)callContractViewFunction(getContractAddress(), &EntryWriteProbe::peek);
    }

    void transferN(const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        (void)callContractFunction(kTokenA, &ERC20::transfer, freshAt(i), uint256_t(0));
      }
      settle(4);
    }

    void transferFromN(const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        (void)callContractFunction(kTokenA, &ERC20::transferFrom, kOwner, freshAt(i), uint256_t(0));
      }
      settle(4);
    }

    void mintBurnN(const uint64_t& count) {
      for (uint64_t i = 0; i < count; ++i) {
        callContractFunction(kMintable, &ERC20Mintable::mint, freshAt(i), uint256_t(1));
      }
      callContractFunction(kMintable, &ERC20Mintable::mint, getContractAddress(), uint256_t(count));
      for (uint64_t i = 0; i < count; ++i) callContractFunction(kMintable, &ERC20Mintable::burn, uint256_t(1));
      settle(4);
    }

    void nftN(const uint64_t& count) {
      const Address self = getContractAddress();
      for (uint64_t i = 0; i < count; ++i) {
        const uint256_t id(nft->tokenIdCounter());
        callContractFunction(kNft, &ERC721Test::mint, self);
        callContractFunction(kNft, &ERC721::approve, kSink, id);
        callContractFunction(kNft, &ERC721::transferFrom, self, freshAt(i), id);
        callContractFunction(kNft, &ERC721Test::mint, self);
        callContractFunction(kNft, &ERC721Test::burn, id + 1);
      }
      settle(4);
    }

    void pairThenFrames(const Address& peer, const uint64_t& frames) {
      (void)callContractFunction(kFactory, &DEXV2Factory::createPair, kHub, peer);
      settle(frames);
    }

    // Exactness scenarios; children (100 + n) fail after their writes.
    void scenario(const uint64_t& operation) {
      const Address self = getContractAddress();
      switch (operation) {
        case 1: // ERC20: parent transfers, failed child, observe directly.
          (void)callContractFunction(kTokenA, &ERC20::transfer, kSink, uint256_t(5));
          (void)callContractFunction(kTokenA, &ERC20::transfer, freshAt(0), uint256_t(0));
          (void)callContractFunction(kTokenA, &ERC20::transfer, self, uint256_t(3));
          (void)callContractFunction(kTokenA, &ERC20::approve, self, uint256_t(50));
          tryChild(101);
          observed = balances(*tokenA, {self, kSink, freshAt(0), freshAt(1)});
          return;
        case 101:
          (void)callContractFunction(kTokenA, &ERC20::transfer, kSink, uint256_t(1));
          (void)callContractFunction(kTokenA, &ERC20::transfer, freshAt(1), uint256_t(0));
          (void)callContractFunction(kTokenA, &ERC20::transferFrom, self, freshAt(0), uint256_t(2));
          throw DynamicException("non-alias writes ERC20 child failure");
        case 2: // ERC20: root failure after transfers.
          (void)callContractFunction(kTokenA, &ERC20::transfer, kSink, uint256_t(5));
          (void)callContractFunction(kTokenA, &ERC20::approve, self, uint256_t(10));
          (void)callContractFunction(kTokenA, &ERC20::transferFrom, self, freshAt(2), uint256_t(4));
          throw DynamicException("non-alias writes ERC20 root failure");
        case 3: // ERC20: committed transfers, transferFrom, self transfer.
          (void)callContractFunction(kTokenA, &ERC20::transfer, kSink, uint256_t(5));
          (void)callContractFunction(kTokenA, &ERC20::transfer, freshAt(0), uint256_t(0));
          (void)callContractFunction(kTokenA, &ERC20::transfer, self, uint256_t(3));
          (void)callContractFunction(kTokenA, &ERC20::approve, self, uint256_t(10));
          (void)callContractFunction(kTokenA, &ERC20::transferFrom, self, freshAt(2), uint256_t(4));
          (void)callContractFunction(kTokenA, &ERC20::transferFrom, self, self, uint256_t(1));
          observed = balances(*tokenA, {self, kSink, freshAt(0), freshAt(2)});
          return;
        case 4: // ERC20: balance underflow in a child (the probe holds 0 mintable tokens).
          tryChild(104);
          observed = std::string(present(*mintable, self) ? "present" : "absent") + "," +
                     (present(*mintable, freshAt(3)) ? "present" : "absent");
          return;
        case 104:
          (void)callContractFunction(kMintable, &ERC20::transfer, freshAt(3), uint256_t(1));
          return;
        case 5: // Mint and burn, then a failed child that mints and burns.
          callContractFunction(kMintable, &ERC20Mintable::mint, freshAt(0), uint256_t(10));
          callContractFunction(kMintable, &ERC20Mintable::mint, self, uint256_t(7));
          callContractFunction(kMintable, &ERC20Mintable::burn, uint256_t(2));
          tryChild(105);
          observed = balances(*mintable, {self, freshAt(0), freshAt(1)}) + "supply=" +
                     mintable->totalSupply().str();
          return;
        case 105:
          callContractFunction(kMintable, &ERC20Mintable::mint, freshAt(1), uint256_t(1));
          callContractFunction(kMintable, &ERC20Mintable::burn, uint256_t(5));
          throw DynamicException("non-alias writes mint child failure");
        case 6: // Committed mint and burn.
          callContractFunction(kMintable, &ERC20Mintable::mint, freshAt(0), uint256_t(10));
          callContractFunction(kMintable, &ERC20Mintable::mint, self, uint256_t(7));
          callContractFunction(kMintable, &ERC20Mintable::burn, uint256_t(2));
          callContractFunction(kMintable, &ERC20Mintable::burn, uint256_t(5));
          return;
        case 7: { // NFT: mint/approve/transfer, failed child, observe directly.
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721::approve, kSink, uint256_t(0));
          callContractFunction(kNft, &ERC721::transferFrom, self, freshAt(0), uint256_t(0));
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721::approve, kSink, uint256_t(1));
          tryChild(107);
          observed = nftState();
          return;
        }
        case 107:
          callContractFunction(kNft, &ERC721::approve, freshAt(1), uint256_t(1));
          callContractFunction(kNft, &ERC721::transferFrom, self, freshAt(1), uint256_t(1));
          callContractFunction(kNft, &ERC721Test::mint, freshAt(2));
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721Test::burn, uint256_t(3));
          throw DynamicException("non-alias writes NFT child failure");
        case 8: // Committed NFT mint/approve/transfer/burn.
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721::approve, kSink, uint256_t(0));
          callContractFunction(kNft, &ERC721::transferFrom, self, freshAt(0), uint256_t(0));
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721::approve, kSink, uint256_t(1));
          callContractFunction(kNft, &ERC721Test::mint, self);
          callContractFunction(kNft, &ERC721Test::burn, uint256_t(2));
          observed = nftState();
          return;
        case 9: // DEX: createPair, add liquidity, remove part of it, committed.
          dexFlow(kTokenA, kTokenB);
          observed = pairsOf(kTokenA, kTokenB) + pairsOf(kTokenA, kTokenC);
          return;
        case 10: // DEX: flow, then a failed child creating another pair.
          dexFlow(kTokenA, kTokenB);
          tryChild(110);
          observed = pairsOf(kTokenA, kTokenB) + pairsOf(kTokenA, kTokenC) +
                     balances(*tokenA, {self}) + balances(*tokenB, {self});
          return;
        case 110:
          dexFlow(kTokenA, kTokenC);
          throw DynamicException("non-alias writes DEX child failure");
        case 11: // DEX: root failure after the flow.
          dexFlow(kTokenA, kTokenB);
          throw DynamicException("non-alias writes DEX root failure");
        default:
          throw DynamicException("unknown non-alias writes operation");
      }
    }

  private:
    void tryChild(uint64_t operation) {
      try {
        callContractFunction(getContractAddress(), &EntryWriteProbe::scenario, operation);
      } catch (const std::exception&) {
        // The native failure poisons the root; the body observes state directly.
      }
    }

    void dexFlow(const Address& first, const Address& second) {
      const Address self = getContractAddress();
      const Address pair = callContractFunction(kFactory, &DEXV2Factory::createPair, first, second);
      (void)callContractFunction(first, &ERC20::transfer, pair, uint256_t(1'000'000));
      (void)callContractFunction(second, &ERC20::transfer, pair, uint256_t(4'000'000));
      (void)callContractFunction(pair, &DEXV2Pair::mint, self);
      (void)callContractFunction(pair, &ERC20::transfer, pair, uint256_t(500'000));
      (void)callContractFunction(pair, &DEXV2Pair::burn, self);
    }

    static bool present(const ERC20& token, const Address& holder) {
      return std::as_const(token.*memberOf(E20Balances{})).contains(holder);
    }

    static std::string balances(const ERC20& token, std::initializer_list<Address> holders) {
      const auto& map = token.*memberOf(E20Balances{});
      std::string out;
      for (const auto& holder : holders) {
        const auto it = std::as_const(map).find(holder);
        out += (it == map.cend() ? std::string("none") : it->second.str()) + ";";
      }
      return out;
    }

    std::string nftState() const {
      std::string out;
      const auto& owners = nft->*memberOf(N721Owners{});
      const auto& approvals = nft->*memberOf(N721Approvals{});
      const auto& counts = nft->*memberOf(N721Balances{});
      for (uint64_t id = 0; id < 4; ++id) {
        const auto owner = std::as_const(owners).find(id);
        const auto approved = std::as_const(approvals).find(id);
        out += "o" + std::to_string(id) + "=" + (owner == owners.cend() ? "none" : owner->second.hex().get()) +
               " a" + std::to_string(id) + "=" + (approved == approvals.cend() ? "none" : approved->second.hex().get()) + ";";
      }
      for (const auto& holder : {getContractAddress(), freshAt(0), freshAt(1), freshAt(2)}) {
        const auto count = std::as_const(counts).find(holder);
        out += (count == counts.cend() ? std::string("none") : std::to_string(count->second)) + ";";
      }
      return out;
    }

    std::string pairsOf(const Address& first, const Address& second) const {
      return factory->getPair(first, second).hex().get() + "/" + factory->getPair(second, first).hex().get() + ";";
    }

    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("peek", &EntryWriteProbe::peek, FunctionTypes::View, this),
        std::make_tuple("transferN", &EntryWriteProbe::transferN, FunctionTypes::NonPayable, this),
        std::make_tuple("transferFromN", &EntryWriteProbe::transferFromN, FunctionTypes::NonPayable, this),
        std::make_tuple("mintBurnN", &EntryWriteProbe::mintBurnN, FunctionTypes::NonPayable, this),
        std::make_tuple("nftN", &EntryWriteProbe::nftN, FunctionTypes::NonPayable, this),
        std::make_tuple("pairThenFrames", &EntryWriteProbe::pairThenFrames, FunctionTypes::NonPayable, this),
        std::make_tuple("scenario", &EntryWriteProbe::scenario, FunctionTypes::NonPayable, this));
    }
};

// ---------------------------------------------------------------------------
const Options& sharedOptions() {
  static const auto path = SDKTestSuite::createTestDumpPath("nonAliasStorage");
  static const Options options = SDKTestSuite::getOptionsForTest(path);
  return options;
}

Storage& sharedStorage() {
  static Blockchain chain(sharedOptions(), "non-alias-writes-storage");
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

// Directly deployed native contracts driven through ContractHost: ERC20 A, B
// and C (supply held by the probe), an ERC20Mintable and an ERC721Test owned
// by the probe, and a DEXV2Factory whose hub token has `hubPairs` pairs
// (loaded from persisted rows through the production DB constructor).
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
  EntryWriteProbe* probe = nullptr;

  World(const std::string& name, int64_t worldHeight, uint64_t hubPairs)
    : root(SDKTestSuite::createTestDumpPath(name + std::to_string(nextWorld()))), height(worldHeight) {
    for (const auto& who : {kSender, kOwner, kSink}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t("1000000000000000000000"), uint64_t(0)));
    }
    ERC20::registerContract();
    ERC20Mintable::registerContract();
    ERC721Test::registerContract();
    DEXV2Factory::registerContract();
    DEXV2Pair::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<ERC20, DEXV2Pair>>(createFuncs);
    deploy(ProtocolContractAddresses.at("ContractManager"),
           std::make_unique<ContractManager>(contracts, createFuncs, sharedOptions()));
    probe = &deploy(kProbe, std::make_unique<EntryWriteProbe>(kProbe, kSender, kChain));
    probe->tokenA = &deploy(kTokenA, std::make_unique<ERC20>("NonAliasA", "TK7A", uint8_t(18), kSupply,
                                                             kTokenA, kProbe, kChain));
    probe->tokenB = &deploy(kTokenB, std::make_unique<ERC20>("NonAliasB", "TK7B", uint8_t(18), kSupply,
                                                             kTokenB, kProbe, kChain));
    deploy(kTokenC, std::make_unique<ERC20>("NonAliasC", "TK7C", uint8_t(18), kSupply, kTokenC, kProbe, kChain));
    probe->mintable = &deploy(kMintable, std::make_unique<ERC20Mintable>("NonAliasM", "TK7M", uint8_t(18),
                                                                         kMintable, kProbe, kChain));
    probe->nft = &deploy(kNft, std::make_unique<ERC721Test>("NonAliasNft", "TK7N", uint64_t(100'000),
                                                            kNft, kProbe, kChain));
    probe->factory = &loadFactory(hubPairs);
  }

  template <typename T> T& deploy(const Address& address, std::unique_ptr<T> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
    T& ref = *contract;
    contracts.emplace(address, std::move(contract));
    return ref;
  }

  // Persisted rows exactly as DEXV2Factory::dump writes them (both directions
  // of every pair plus the manifest), loaded through the DB constructor.
  DEXV2Factory& loadFactory(uint64_t hubPairs) {
    DEXV2Factory seed(Address(), kFactory, kOwner, kChain);
    DBBatch batch = seed.dump();
    const Bytes prefix = seed.getNewPrefix("getPair_");
    std::vector<std::pair<Bytes, Bytes>> records;
    const auto record = [&](const Address& first, const Address& second, const Address& pair) {
      Bytes key{'v', '1', '_'};
      Utils::appendBytes(key, first.asBytes());
      Utils::appendBytes(key, second.asBytes());
      batch.push_back(key, pair.asBytes(), prefix);
      records.emplace_back(std::move(key), pair.asBytes());
    };
    for (uint64_t i = 0; i < hubPairs; ++i) {
      record(kHub, hubPeerAt(i), hubPairAt(i));
      record(hubPeerAt(i), kHub, hubPairAt(i));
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
    DB db(root + "/factory");
    REQUIRE(db.putBatch(batch));
    return deploy(kFactory, std::make_unique<DEXV2Factory>(kFactory, db));
  }

  ExecutionContext context(const Address& origin) {
    return ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(50'000'000).txIndex(0).blockCoinbase(Address{})
      .txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(kChain)).txGasPrice(uint256_t(0)).build();
  }

  Outcome run(const Bytes& input, Mode mode, const Address& from = kSender) {
    ++randomness;
    Outcome out;
    auto ctx = context(from);
    ContractHost host(nullptr, sharedStorage(), Hash(uint256_t(randomness)), ctx,
                      mode == Mode::Discard ? ContractHost::ExecutionMode::Simulation
                                            : ContractHost::ExecutionMode::IncludedTransaction);
    Gas gas(10'000'000);
    try {
      host.stage(EncodedCallMessage(from, kProbe, gas, uint256_t(0), input));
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
  size_t contracts = 0;
};

Observation observe(int64_t height, const Bytes& input, Mode mode) {
  World world("nonAliasExact", height, 2);
  const size_t before = world.contracts.size();
  Observation result;
  result.outcome = world.run(input, mode);
  result.observed = world.probe->observed;
  result.rows = world.rows();
  result.contracts = world.contracts.size() - before;
  return result;
}

void fingerprint(const std::string& scenario, int64_t height, const Observation& seen) {
  std::cout << "Non-alias writes fingerprint " << scenario << " h" << height << " error=" << seen.outcome.error.value_or("-")
            << " gasLeft=" << seen.outcome.gasLeft.str() << " events=" << digest(seen.outcome.events)
            << " observed=" << seen.observed << " rows=" << digest(seen.rows) << " contracts=" << seen.contracts
            << std::endl;
}

// Height 10 runs the unchanged legacy code path; height 11 must give the
// same answer, gas included.
void requireSameAtBothHeights(const Observation& legacy, const Observation& activated) {
  CHECK(legacy.outcome.error.value_or("-") == activated.outcome.error.value_or("-"));
  CHECK(legacy.outcome.gasLeft == activated.outcome.gasLeft);
  CHECK(legacy.outcome.events == activated.outcome.events);
  CHECK(legacy.observed == activated.observed);
  CHECK(legacy.rows == activated.rows);
  CHECK(legacy.contracts == activated.contracts);
}

} // namespace non_alias

TEST_CASE("ERC20 balance writes leave no entry for later frames to copy from height 11",
          "[regression][nonalias][bounded]") {
  using namespace non_alias;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    World world("nonAliasErc20", height, 0);
    for (const uint64_t count : {uint64_t(16), uint64_t(256)}) {
      struct Case { std::string name; Bytes input; };
      const std::vector<Case> cases{
        {"transfer", call("transferN(uint64)", count)},
        {"transferFrom", call("transferFromN(uint64)", count)},
        {"mint and burn", call("mintBurnN(uint64)", count)},
      };
      for (const auto& entry : cases) {
        world.commit(entry.input);
        const uint64_t captured = world.probe->captured;
        std::cout << "Non-alias writes capture h" << height << " " << entry.name << " n=" << count
                  << " entries=" << captured << std::endl;
        INFO("height " << height << ", " << count << " x " << entry.name
             << ": entries the next nested frame copies " << captured);
        // Up to height 10 there is no transaction-scoped capture (the legacy
        // frames copy whole maps); from height 11 the writes alias nothing.
        CHECK(captured == 0);
      }
    }
    CHECK(world.probe->tokenA->balanceOf(freshAt(255)) == 0);
    CHECK(world.probe->mintable->balanceOf(freshAt(255)) == 1);
    CHECK(world.probe->mintable->balanceOf(kProbe) == 0);
  }
}

TEST_CASE("ERC721 mint, approve, transfer and burn leave no entry for later frames to copy from height 11",
          "[regression][nonalias][bounded]") {
  using namespace non_alias;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    World world("nonAliasNft", height, 0);
    for (const uint64_t count : {uint64_t(16), uint64_t(128)}) {
      world.commit(call("nftN(uint64)", count));
      const uint64_t captured = world.probe->captured;
      std::cout << "Non-alias writes capture h" << height << " nft n=" << count << " entries=" << captured << std::endl;
      INFO("height " << height << ", " << count << " NFT rounds: entries the next nested frame copies " << captured);
      CHECK(captured == 0);
    }
    CHECK(world.probe->nft->ownerOf(uint256_t(0)) == freshAt(0));
    CHECK(world.probe->nft->balanceOf(freshAt(0)) == 2);
    CHECK(world.probe->nft->balanceOf(freshAt(127)) == 1);
    CHECK(world.probe->nft->balanceOf(kProbe) == 0);
  }
}

TEST_CASE("createPair on a hub token leaves no inner map for later frames to copy from height 11",
          "[regression][nonalias][bounded]") {
  using namespace non_alias;
  constexpr uint64_t kHubPairs = 1'000;
  for (const int64_t height : {int64_t(10), int64_t(11)}) {
    World world("nonAliasHub", height, kHubPairs);
    REQUIRE(std::as_const(world.probe->factory->*memberOf(FactoryPairs{})).at(kHub).size() == kHubPairs);
    for (const uint64_t peer : {uint64_t(0), uint64_t(1)}) {
      world.commit(call("pairThenFrames(address,uint64)", freshAt(peer), uint64_t(16)));
      const uint64_t captured = world.probe->captured;
      std::cout << "Non-alias writes capture h" << height << " createPair hub=" << kHubPairs << " peer=" << peer
                << " entries=" << captured << std::endl;
      INFO("height " << height << ": entries the next nested frame copies after createPair(hub, fresh) "
           << captured << " (hub inner map " << kHubPairs << ")");
      CHECK(captured == 0);
      const Address pair = world.probe->factory->getPair(kHub, freshAt(peer));
      CHECK(pair != Address());
      CHECK(world.probe->factory->getPair(freshAt(peer), kHub) == pair);
    }
    CHECK(std::as_const(world.probe->factory->*memberOf(FactoryPairs{})).at(kHub).size() == kHubPairs + 2);
  }
}

TEST_CASE("Non-alias write rollback stays exact: heights 10 and 11 give identical results",
          "[regression][nonalias][exact]") {
  using namespace non_alias;
  const auto both = [](uint64_t operation, Mode mode) {
    const Bytes input = call("scenario(uint64)", operation);
    auto result = std::make_pair(observe(10, input, mode), observe(11, input, mode));
    const std::string name = "scenario-" + std::to_string(operation) + "-mode-" + std::to_string(int(mode));
    fingerprint(name, 10, result.first);
    fingerprint(name, 11, result.second);
    requireSameAtBothHeights(result.first, result.second);
    return result.second;
  };
  SECTION("ERC20 transfers, failed child") {
    const auto seen = both(1, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.observed == "999999999999999999995;5;0;none;");
  }
  SECTION("ERC20 root failure") {
    const auto seen = both(2, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
  }
  SECTION("ERC20 committed and discarded") {
    const auto committed = both(3, Mode::Commit);
    INFO("body error: " << committed.outcome.error.value_or(std::string()));
    CHECK_FALSE(committed.outcome.error.has_value());
    const auto discarded = both(3, Mode::Discard);
    CHECK(discarded.observed == committed.observed);
    CHECK(discarded.rows != committed.rows);
  }
  SECTION("ERC20 balance underflow in a child") {
    const auto seen = both(4, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.observed == "present,absent");
  }
  SECTION("mint and burn, failed child") {
    const auto seen = both(5, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    // Balances are back at their values before the child. The scalar
    // totalSupply_ still shows the child's mint and burn (15 + 1 - 5): a
    // failed child restores maps, scalars wait for the root, which the
    // native failure poisons. Identical at both heights.
    CHECK(seen.observed == "5;10;none;supply=11");
  }
  SECTION("mint and burn committed and discarded") {
    const auto committed = both(6, Mode::Commit);
    INFO("body error: " << committed.outcome.error.value_or(std::string()));
    CHECK_FALSE(committed.outcome.error.has_value());
    const auto discarded = both(6, Mode::Discard);
    CHECK(discarded.rows != committed.rows);
  }
  SECTION("NFT mint, approve, transfer, failed child") {
    const auto seen = both(7, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
  }
  SECTION("NFT committed and discarded") {
    const auto committed = both(8, Mode::Commit);
    INFO("body error: " << committed.outcome.error.value_or(std::string()));
    CHECK_FALSE(committed.outcome.error.has_value());
    const auto discarded = both(8, Mode::Discard);
    CHECK(discarded.observed == committed.observed);
    CHECK(discarded.rows != committed.rows);
  }
  SECTION("DEX createPair, mint and burn committed and discarded") {
    const auto committed = both(9, Mode::Commit);
    INFO("body error: " << committed.outcome.error.value_or(std::string()));
    CHECK_FALSE(committed.outcome.error.has_value());
    CHECK(committed.contracts == 1);
    const auto discarded = both(9, Mode::Discard);
    CHECK(discarded.contracts == 0);
    CHECK(discarded.observed == committed.observed);
  }
  SECTION("DEX flow, failed child creating another pair") {
    const auto seen = both(10, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.contracts == 0);
  }
  SECTION("DEX root failure") {
    const auto seen = both(11, Mode::Commit);
    CHECK(seen.outcome.error.has_value());
    CHECK(seen.contracts == 0);
  }
}

TEST_CASE("Balances written at height 10 behave the same in height-11 transactions",
          "[regression][nonalias][crossover]") {
  using namespace non_alias;
  World world("nonAliasCrossover", 10, 2);
  // Height 10: legacy writes leave persistent alias registrations.
  world.commit(call("scenario(uint64)", uint64_t(3)));
  world.commit(call("scenario(uint64)", uint64_t(8)));
  world.commit(call("transferN(uint64)", uint64_t(8)));
  const std::string before = world.rows();
  world.height = 11;
  const auto failed = world.run(call("scenario(uint64)", uint64_t(1)), Mode::Commit);
  CHECK(failed.error.has_value());
  CHECK(world.probe->observed == "999999999999999999986;10;0;0;");
  CHECK(world.rows() == before);
  const auto rootFailure = world.run(call("scenario(uint64)", uint64_t(2)), Mode::Commit);
  CHECK(rootFailure.error.has_value());
  CHECK(world.rows() == before);
  world.commit(call("transferN(uint64)", uint64_t(64)));
  CHECK(world.probe->captured == 0);
  world.commit(call("scenario(uint64)", uint64_t(3)));
  CHECK(world.probe->observed == "999999999999999999982;10;0;8;");
  CHECK(world.rows() != before);
}
