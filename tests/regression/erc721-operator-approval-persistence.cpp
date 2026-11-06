/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/erc721test.h"
#include "contract/templates/standards/erc721.h"
#include "contract/templates/standards/erc721uristorage.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/dynamicexception.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr const char* OPERATOR_PREFIX = "operatorAddressApprovals_";

/// RAII owner for one isolated RocksDB directory.
class ScopedDbDir {
  public:
    explicit ScopedDbDir(const std::string& name)
      : path_(std::filesystem::current_path() / ("bdk-erc721-operator-" + name)) {
      std::error_code removeEc;
      std::filesystem::remove_all(path_, removeEc);
      if (removeEc) throw std::runtime_error("failed to clear isolated DB fixture directory: " + removeEc.message());
      std::error_code createEc;
      std::filesystem::create_directories(path_, createEc);
      if (createEc) throw std::runtime_error("failed to create isolated DB fixture directory: " + createEc.message());
      std::error_code statEc;
      if (!std::filesystem::is_directory(path_, statEc) || statEc) {
        throw std::runtime_error("isolated DB fixture path is not a usable directory: " + statEc.message());
      }
    }

    ~ScopedDbDir() {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }

    ScopedDbDir(const ScopedDbDir&) = delete;
    ScopedDbDir& operator=(const ScopedDbDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

  private:
    std::filesystem::path path_;
};

/// Deterministic, distinct 20-byte test addresses.
Address makeAddress(uint8_t seed) {
  Bytes raw(20, 0x00);
  raw[0] = seed;
  raw[19] = static_cast<uint8_t>(seed ^ 0x5A);
  return Address(raw);
}

std::string freshRoot(const std::string& name) {
  const std::string root = Utils::getTestDumpPath() + "/" + name;
  std::filesystem::remove_all(root);
  return root;
}

/// A Blockchain that never starts CometBFT or any RPC/network listener.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

/// Minimal, socket-free execution host. It owns the chain storage and the
/// execution containers, but deliberately never calls Blockchain::start().
/// ContractHost is used only to bind a host for direct C++ member calls; no
/// EVM message or network path is exercised.
struct HostHarness {
  OfflineChain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context;
  ContractHost host;

  explicit HostHarness(const std::string& name)
    : chain(SDKTestSuite::getOptionsForTest(freshRoot(name)), name),
      vm(evmc_create_evmone(), evmc_destroy),
      context(ExecutionContext::Builder()
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(Address{}).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build()),
      host(vm.get(), chain.storage(), Hash{}, context) {
    if (vm == nullptr) throw std::runtime_error("failed to create the offline evmone VM");
  }
};

/// Test-only probe over the production ERC721Test load/dump path. Exposes the
/// protected authorization helper and caller/prefix accessors so the persisted
/// operator map is observable through product code, without changing any
/// production API.
class ERC721Probe : public ERC721Test {
  public:
    // ERC721Probe is the most-derived class, so it must initialize the virtual
    // DynamicContract base itself; inherited constructors are implicitly
    // deleted because that base has no default constructor.
    ERC721Probe(const Address& address, const DB& db)
      : DynamicContract(address, db), ERC721Test(address, db) {}

    ERC721Probe(
      const std::string& erc721name, const std::string& erc721symbol, const uint64_t& maxTokens,
      const Address& address, const Address& creator, const uint64_t& chainId
    ) : DynamicContract("ERC721Test", address, creator, chainId),
        ERC721Test(erc721name, erc721symbol, maxTokens, address, creator, chainId) {}

    void setCaller(const Address& caller) { this->caller_ = caller; }

    Bytes operatorPrefix() const { return this->getNewPrefix(OPERATOR_PREFIX); }

    bool authorized(const Address& owner, const Address& spender, const uint256_t& tokenId) const {
      return this->isAuthorized_(owner, spender, tokenId);
    }
};

/// Test-only probe over the production ERC721URIStorage load/dump path. This is
/// the other supported production ERC721-derived inheritance path: its dump()
/// override delegates to ERC721::dump(), so the persisted operator-approval rows
/// must also survive an ERC721URIStorage dump/reload cycle.
class URIStorageProbe : public ERC721URIStorage {
  public:
    // URIStorageProbe is the most-derived class, so it must initialize the
    // virtual DynamicContract base itself; the ERC721URIStorage constructors'
    // own DynamicContract initializer is ignored for a virtual base.
    URIStorageProbe(const Address& address, const DB& db)
      : DynamicContract(address, db), ERC721(address, db), ERC721URIStorage(address, db) {}

    URIStorageProbe(
      const std::string& erc721name, const std::string& erc721symbol,
      const Address& address, const Address& creator, const uint64_t& chainId
    ) : DynamicContract("ERC721URIStorage", address, creator, chainId),
        ERC721("ERC721URIStorage", erc721name, erc721symbol, address, creator, chainId),
        ERC721URIStorage(erc721name, erc721symbol, address, creator, chainId) {}

    Bytes operatorPrefix() const { return this->getNewPrefix(OPERATOR_PREFIX); }

    Bytes tokenURIPrefix() const { return this->getNewPrefix("tokenURIs_"); }

    // Exercise the same protected production setter that setApprovalForAll()
    // calls, without requiring a bound caller for every seeded owner.
    void seedOperator(const Address& owner, const Address& operatorAddress, bool approved) {
      this->setApprovalForAll_(owner, operatorAddress, approved);
    }

    void seedTokenURI(const uint256_t& tokenId, const std::string& uri) {
      this->_tokenURIs[tokenId] = uri;
    }

    bool authorized(const Address& owner, const Address& spender, const uint256_t& tokenId) const {
      return this->isAuthorized_(owner, spender, tokenId);
    }
};

Bytes concat(Bytes head, const Bytes& tail) {
  head.insert(head.end(), tail.begin(), tail.end());
  return head;
}

/// owner[20] || operator[20], the exact key shape persisted by ERC721::dump().
Bytes operatorKey(const Address& owner, const Address& operatorAddress) {
  return concat(owner.asBytes(), operatorAddress.asBytes());
}

std::vector<std::pair<Bytes, Bytes>> sortedPairs(std::vector<std::pair<Bytes, Bytes>> rows) {
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    return a.first < b.first;
  });
  return rows;
}

/// Every record of a dump batch, sorted by absolute key.
std::vector<std::pair<Bytes, Bytes>> canonical(const DBBatch& batch) {
  std::vector<std::pair<Bytes, Bytes>> rows;
  for (const auto& entry : batch.getPuts()) rows.emplace_back(entry.key, entry.value);
  return sortedPairs(std::move(rows));
}

/// Records of a dump batch that live under one prefix, keys made relative.
std::vector<std::pair<Bytes, Bytes>> relativeRows(const DBBatch& batch, const Bytes& prefix) {
  std::vector<std::pair<Bytes, Bytes>> rows;
  for (const auto& entry : batch.getPuts()) {
    if (entry.key.size() < prefix.size()) continue;
    if (!std::equal(prefix.begin(), prefix.end(), entry.key.begin())) continue;
    rows.emplace_back(Bytes(entry.key.begin() + prefix.size(), entry.key.end()), entry.value);
  }
  return sortedPairs(std::move(rows));
}

/// Records read back from the DB under one prefix (keys are already relative).
std::vector<std::pair<Bytes, Bytes>> storedRows(const std::vector<DBEntry>& entries) {
  std::vector<std::pair<Bytes, Bytes>> rows;
  for (const auto& entry : entries) rows.emplace_back(entry.key, entry.value);
  return sortedPairs(std::move(rows));
}

std::vector<std::pair<Bytes, Bytes>> expectedOperatorRows(
  const Address& ownerA, const Address& ownerB, const Address& operatorX,
  const Address& operatorY, uint8_t ownerAOperatorX, uint8_t ownerAOperatorY,
  uint8_t ownerBOperatorX
) {
  return sortedPairs({
    {operatorKey(ownerA, operatorX), Bytes{ownerAOperatorX}},
    {operatorKey(ownerA, operatorY), Bytes{ownerAOperatorY}},
    {operatorKey(ownerB, operatorX), Bytes{ownerBOperatorX}}
  });
}

} // namespace

TEST_CASE("ERC721 dump persists every operator approval row", "[erc721-operator-approval-persistence]") {
  ERC721Test::registerContract();

  const Address address = makeAddress(0x11);
  const Address creator = makeAddress(0x12);
  const Address ownerA = makeAddress(0xA1);
  const Address ownerB = makeAddress(0xB1);
  const Address operatorX = makeAddress(0xE1);
  const Address operatorY = makeAddress(0xE2);
  const Address tokenApproved = makeAddress(0xCA);
  const Address unrelated = makeAddress(0xEE);

  ScopedDbDir dir("persist");
  DB db{dir.path()};

  ERC721Probe live("PersistNFT", "PNFT", 100, address, creator, 8080);
  HostHarness harness("persist-host");
  DBBatch snapshot;
  live.withHost(&harness.host, [&]() {
    live.mint(ownerA);
    live.mint(ownerB);
    live.setCaller(ownerA);
    live.setApprovalForAll(operatorX, true);
    live.setApprovalForAll(operatorY, false); // explicit false must be retained
    live.setCaller(ownerB);
    live.setApprovalForAll(operatorX, true);
    live.setCaller(ownerA);
    live.approve(tokenApproved, 0);
    snapshot = live.dump();
  });
  REQUIRE(db.putBatch(snapshot));

  const Bytes prefix = live.operatorPrefix();
  const std::vector<std::pair<Bytes, Bytes>> expected =
    expectedOperatorRows(ownerA, ownerB, operatorX, operatorY, 1, 0, 1);

  // The live dump itself must contain every represented row, exactly once,
  // with a 40-byte key and a single 0/1 value byte.
  const std::vector<std::pair<Bytes, Bytes>> dumped = relativeRows(snapshot, prefix);
  REQUIRE(dumped.size() == 3);
  for (const auto& row : dumped) {
    REQUIRE(row.first.size() == 40);
    REQUIRE(row.second.size() == 1);
    REQUIRE(row.second[0] <= 1);
  }
  REQUIRE(dumped == expected);

  // The persisted snapshot must contain the same rows and cardinality.
  const std::vector<DBEntry> stored = db.getBatch(prefix);
  REQUIRE(stored.size() == 3);
  for (const auto& entry : stored) {
    REQUIRE(entry.key.size() == 40);
    REQUIRE(entry.value.size() == 1);
  }
  REQUIRE(storedRows(stored) == expected);

  // Reloading through the production ERC721Test(address, DB) constructor must
  // republish the same logical state, including both boolean values.
  ERC721Probe restored(address, db);
  REQUIRE(relativeRows(restored.dump(), prefix) == expected);
  REQUIRE(canonical(restored.dump()) == canonical(snapshot));

  REQUIRE(restored.isApprovedForAll(ownerA, operatorX));
  REQUIRE_FALSE(restored.isApprovedForAll(ownerA, operatorY));
  REQUIRE(restored.isApprovedForAll(ownerB, operatorX));
  REQUIRE_FALSE(restored.isApprovedForAll(ownerA, unrelated));

  // True operator remains authorized after reload; revoked and unrelated
  // operators are rejected.
  REQUIRE(restored.authorized(ownerA, operatorX, 0));
  REQUIRE_FALSE(restored.authorized(ownerA, operatorY, 0));
  REQUIRE_FALSE(restored.authorized(ownerA, unrelated, 0));
  REQUIRE(restored.authorized(ownerB, operatorX, 1));

  // Owner, balance and token-specific approval behavior is preserved.
  REQUIRE(restored.name() == "PersistNFT");
  REQUIRE(restored.symbol() == "PNFT");
  REQUIRE(restored.maxTokens() == 100);
  REQUIRE(restored.tokenIdCounter() == 2);
  REQUIRE(restored.totalSupply() == 2);
  REQUIRE(restored.ownerOf(0) == ownerA);
  REQUIRE(restored.ownerOf(1) == ownerB);
  REQUIRE(restored.balanceOf(ownerA) == 1);
  REQUIRE(restored.balanceOf(ownerB) == 1);
  REQUIRE(restored.getApproved(0) == tokenApproved);
  REQUIRE(restored.getApproved(1) == Address{});
}

TEST_CASE("ERC721URIStorage dump persists operator approvals and token URIs", "[erc721-operator-approval-persistence]") {
  ERC721URIStorage::registerContract();

  const Address address = makeAddress(0x61);
  const Address creator = makeAddress(0x62);
  const Address ownerA = makeAddress(0x63);
  const Address ownerB = makeAddress(0x64);
  const Address operatorX = makeAddress(0x65);
  const Address operatorY = makeAddress(0x66);
  const Address unrelated = makeAddress(0x67);

  ScopedDbDir dir("uristorage");
  DB db{dir.path()};

  URIStorageProbe live("URIStorageNFT", "USNFT", address, creator, 8080);
  const Bytes prefix = live.operatorPrefix();

  // ERC721URIStorage::dump() delegates to ERC721::dump(); both the inherited
  // operator-approval rows and the URIStorage-specific tokenURIs_ rows must be
  // represented by the derived dump.
  HostHarness harness("uristorage-host");
  DBBatch snapshot;
  live.withHost(&harness.host, [&]() {
    live.seedOperator(ownerA, operatorX, true);
    live.seedOperator(ownerA, operatorY, false); // explicit false must be retained
    live.seedOperator(ownerB, operatorX, true);
    live.seedTokenURI(uint256_t(0), "ipfs://token-0");
    snapshot = live.dump();
  });

  const std::vector<std::pair<Bytes, Bytes>> expected =
    expectedOperatorRows(ownerA, ownerB, operatorX, operatorY, 1, 0, 1);

  const std::vector<std::pair<Bytes, Bytes>> dumped = relativeRows(snapshot, prefix);
  REQUIRE(dumped.size() == 3);
  for (const auto& row : dumped) {
    REQUIRE(row.first.size() == 40);
    REQUIRE(row.second.size() == 1);
    REQUIRE(row.second[0] <= 1);
  }
  REQUIRE(dumped == expected);
  REQUIRE(relativeRows(snapshot, live.tokenURIPrefix()).size() == 1);

  REQUIRE(db.putBatch(snapshot));

  // Reloading through the production ERC721URIStorage(address, DB) constructor
  // must validate and republish the same inherited operator rows and the
  // URIStorage-specific state.
  URIStorageProbe restored(address, db);
  REQUIRE(relativeRows(restored.dump(), prefix) == expected);
  REQUIRE(canonical(restored.dump()) == canonical(snapshot));

  REQUIRE(restored.isApprovedForAll(ownerA, operatorX));
  REQUIRE_FALSE(restored.isApprovedForAll(ownerA, operatorY));
  REQUIRE(restored.isApprovedForAll(ownerB, operatorX));
  REQUIRE_FALSE(restored.isApprovedForAll(ownerA, unrelated));

  REQUIRE(restored.authorized(ownerA, operatorX, 0));
  REQUIRE_FALSE(restored.authorized(ownerA, operatorY, 0));
  REQUIRE_FALSE(restored.authorized(ownerA, unrelated, 0));
  REQUIRE(restored.authorized(ownerB, operatorX, 1));
}

TEST_CASE("ERC721 rejects malformed operator approval rows", "[erc721-operator-approval-persistence]") {
  ERC721Test::registerContract();

  const Address address = makeAddress(0x21);
  const Address creator = makeAddress(0x22);
  const Address owner = makeAddress(0x23);
  const Address operatorAddress = makeAddress(0x24);

  ERC721Probe seed("MalformedNFT", "MNFT", 10, address, creator, 8080);
  const Bytes prefix = seed.operatorPrefix();
  const Bytes validKey = operatorKey(owner, operatorAddress);

  struct MalformedRow {
    Bytes key;
    Bytes value;
    const char* message;
  };

  const std::vector<MalformedRow> cases{
    {Bytes(39, 0x01), Bytes{1}, "ERC721: invalid operator approval key length"},
    {concat(validKey, Bytes{0x00}), Bytes{1}, "ERC721: invalid operator approval key length"},
    {validKey, Bytes{}, "ERC721: invalid operator approval value length"},
    {validKey, Bytes{1, 0}, "ERC721: invalid operator approval value length"},
    {validKey, Bytes{2}, "ERC721: invalid operator approval boolean value"}
  };

  for (std::size_t i = 0; i < cases.size(); ++i) {
    ScopedDbDir dir("malformed-" + std::to_string(i));
    DB db{dir.path()};
    DBBatch base = seed.dump();
    REQUIRE(db.putBatch(base));
    DBBatch bad;
    bad.push_back(cases[i].key, cases[i].value, prefix);
    REQUIRE(db.putBatch(bad));

    auto load = [&]() {
      ERC721Probe loaded(address, db);
      (void)loaded;
    };
    // Deterministic rejection with the exact validation message.
    REQUIRE_THROWS_WITH(load(), cases[i].message);
    // The same malformed generation is rejected again: nothing residual was
    // published and the persisted rows were left untouched.
    REQUIRE_THROWS_WITH(load(), cases[i].message);
    REQUIRE(db.getBatch(prefix).size() == 1);
  }

  // A valid row followed by an invalid row must also be rejected
  // deterministically: the throwing constructor publishes no contract state
  // and leaves the persisted generation untouched.
  {
    ScopedDbDir dir("mixed-valid-invalid");
    DB db{dir.path()};
    REQUIRE(db.putBatch(seed.dump()));
    DBBatch mixed;
    mixed.push_back(validKey, Bytes{1}, prefix);
    mixed.push_back(Bytes(39, 0x02), Bytes{0}, prefix);
    REQUIRE(db.putBatch(mixed));

    auto loadMixed = [&]() {
      ERC721Probe loaded(address, db);
      (void)loaded;
    };
    REQUIRE_THROWS_WITH(loadMixed(), "ERC721: invalid operator approval key length");
    REQUIRE(db.getBatch(prefix).size() == 2);
  }

  // A repaired generation (only the valid row) loads and exposes the approval.
  ScopedDbDir repairedDir("repaired");
  DB repairedDb{repairedDir.path()};
  DBBatch repairedBase = seed.dump();
  REQUIRE(repairedDb.putBatch(repairedBase));
  DBBatch good;
  good.push_back(validKey, Bytes{1}, prefix);
  REQUIRE(repairedDb.putBatch(good));
  ERC721Probe repaired(address, repairedDb);
  REQUIRE(repaired.isApprovedForAll(owner, operatorAddress));
  REQUIRE(repaired.authorized(owner, operatorAddress, 0));
}

TEST_CASE("ERC721 snapshot plus replay equals uninterrupted execution", "[erc721-operator-approval-persistence]") {
  ERC721Test::registerContract();

  const Address address = makeAddress(0x31);
  const Address creator = makeAddress(0x32);
  const Address ownerA = makeAddress(0x41);
  const Address ownerB = makeAddress(0x42);
  const Address ownerC = makeAddress(0x43);
  const Address ownerD = makeAddress(0x44);
  const Address operatorX = makeAddress(0x51);
  const Address operatorY = makeAddress(0x52);
  const Address unrelated = makeAddress(0x53);

  ScopedDbDir dir("replay");
  DB db{dir.path()};

  ERC721Probe live("ReplayNFT", "RNFT", 100, address, creator, 8080);
  HostHarness liveHost("replay-live");

  // Later operator transfer, explicit revocation, and subsequent failed and
  // successful operations. The caller must be bound to a real ContractHost.
  auto replayOps = [&](ERC721Probe& contract) {
    contract.setCaller(operatorX);
    contract.transferFrom(ownerA, ownerC, 0); // authorized by operator approval
    contract.setCaller(ownerA);
    contract.setApprovalForAll(operatorX, false); // explicit revocation
    contract.setCaller(operatorX);
    REQUIRE_THROWS_AS(contract.transferFrom(ownerC, ownerD, 0), DynamicException);
    contract.setCaller(unrelated);
    REQUIRE_THROWS_AS(contract.transferFrom(ownerB, ownerD, 1), DynamicException);
    contract.setCaller(operatorX);
    contract.transferFrom(ownerB, ownerD, 1); // still authorized for ownerB
  };

  DBBatch liveDump;
  live.withHost(&liveHost.host, [&]() {
    live.mint(ownerA);
    live.mint(ownerB);
    live.setCaller(ownerA);
    live.setApprovalForAll(operatorX, true);
    live.setApprovalForAll(operatorY, false);
    live.setCaller(ownerB);
    live.setApprovalForAll(operatorX, true);

    // Snapshot after seeding, then snapshot-plus-replay through a fresh
    // contract loaded from the persisted rows.
    DBBatch snapshot = live.dump();
    REQUIRE(db.putBatch(snapshot));

    ERC721Probe restored(address, db);
    HostHarness restoredHost("replay-restored");
    DBBatch restoredDump;
    restored.withHost(&restoredHost.host, [&]() {
      replayOps(restored);
      restoredDump = restored.dump();
    });

    // Uninterrupted execution continues on the very instance that produced the
    // snapshot.
    replayOps(live);
    liveDump = live.dump();

    // Complete logical NFT state after replay is identical.
    REQUIRE(canonical(liveDump) == canonical(restoredDump));

    const Bytes prefix = live.operatorPrefix();
    const std::vector<std::pair<Bytes, Bytes>> expected =
      expectedOperatorRows(ownerA, ownerB, operatorX, operatorY, 0, 0, 1);
    REQUIRE(relativeRows(liveDump, prefix) == expected);
    REQUIRE(relativeRows(restoredDump, prefix) == expected);

    REQUIRE_FALSE(live.isApprovedForAll(ownerA, operatorX));
    REQUIRE(live.isApprovedForAll(ownerB, operatorX));
    REQUIRE_FALSE(live.authorized(ownerA, operatorX, 0));
    REQUIRE_FALSE(live.authorized(ownerA, unrelated, 0));

    REQUIRE(live.ownerOf(0) == ownerC);
    REQUIRE(live.ownerOf(1) == ownerD);
    REQUIRE(live.balanceOf(ownerA) == 0);
    REQUIRE(live.balanceOf(ownerB) == 0);
    REQUIRE(live.balanceOf(ownerC) == 1);
    REQUIRE(live.balanceOf(ownerD) == 1);
    REQUIRE(live.tokenIdCounter() == 2);
    REQUIRE(live.totalSupply() == 2);
  });
}

// An old snapshot that predates the operator-approval
// persistence fix contains no operatorAddressApprovals_ rows. Such a generation
// is ambiguous - it cannot be distinguished from one that never held any
// approval - so the code change must never claim to reconstruct the missing
// rows. Recovery is by replaying the authoritative approval operations; the
// ambiguous snapshot itself must load without inventing any operator relation.
TEST_CASE("ERC721 pre-activation snapshots recover only by replay, never invented rows", "[erc721-operator-approval-persistence]") {
  ERC721Test::registerContract();

  const Address address = makeAddress(0x71);
  const Address creator = makeAddress(0x72);
  const Address ownerA = makeAddress(0x73);
  const Address ownerB = makeAddress(0x74);
  const Address operatorX = makeAddress(0x75);
  const Address operatorY = makeAddress(0x76);
  const Address unrelated = makeAddress(0x77);

  struct ApprovalOp {
    Address owner;
    Address operatorAddress;
    bool approved;
  };

  // Authoritative operation log for the same logical history. A pre-fix
  // generation executed these approvals but failed to persist them.
  const std::vector<ApprovalOp> authoritativeLog{
    {ownerA, operatorX, true},
    {ownerA, operatorY, false},
    {ownerB, operatorX, true}
  };

  ScopedDbDir dir("pre-activation");
  DB db{dir.path()};

  ERC721Probe live("PreActivationNFT", "PANFT", 50, address, creator, 8080);
  HostHarness liveHost("pre-activation-live");
  DBBatch liveDump;
  live.withHost(&liveHost.host, [&]() {
    live.mint(ownerA);
    live.mint(ownerB);
    for (const auto& op : authoritativeLog) {
      live.setCaller(op.owner);
      live.setApprovalForAll(op.operatorAddress, op.approved);
    }
    liveDump = live.dump();
  });

  const Bytes prefix = live.operatorPrefix();
  const std::vector<std::pair<Bytes, Bytes>> expected =
    expectedOperatorRows(ownerA, ownerB, operatorX, operatorY, 1, 0, 1);

  // The fixed dump must represent the full operator-approval history; this
  // row persistence is exactly what the pre-fix code lacked.
  REQUIRE(relativeRows(liveDump, prefix) == expected);

  // Simulate an old snapshot of the same logical history: it contains no
  // operator-approval rows because the pre-fix code never wrote them.
  DBBatch preActivation;
  for (const auto& entry : liveDump.getPuts()) {
    const bool isOperatorRow =
      entry.key.size() >= prefix.size() &&
      std::equal(prefix.begin(), prefix.end(), entry.key.begin());
    if (isOperatorRow) continue;
    preActivation.push_back(entry);
  }
  REQUIRE(relativeRows(preActivation, prefix).empty());
  REQUIRE(db.putBatch(preActivation));

  // Loading the ambiguous generation must invent nothing: the operator
  // relations are absent rather than fabricated.
  ERC721Probe loadedOnly(address, db);
  REQUIRE(relativeRows(loadedOnly.dump(), prefix).empty());
  REQUIRE_FALSE(loadedOnly.isApprovedForAll(ownerA, operatorX));
  REQUIRE_FALSE(loadedOnly.isApprovedForAll(ownerA, operatorY));
  REQUIRE_FALSE(loadedOnly.isApprovedForAll(ownerB, operatorX));
  REQUIRE_FALSE(loadedOnly.authorized(ownerA, operatorX, 0));
  REQUIRE_FALSE(loadedOnly.authorized(ownerB, operatorX, 1));

  // Rebuild/replay: re-execute the authoritative approval log through the
  // production setApprovalForAll path. The recovered contract must match
  // uninterrupted execution in complete logical state.
  ERC721Probe rebuilt(address, db);
  HostHarness rebuiltHost("pre-activation-rebuilt");
  DBBatch rebuiltDump;
  rebuilt.withHost(&rebuiltHost.host, [&]() {
    for (const auto& op : authoritativeLog) {
      rebuilt.setCaller(op.owner);
      rebuilt.setApprovalForAll(op.operatorAddress, op.approved);
    }
    rebuiltDump = rebuilt.dump();
  });

  REQUIRE(canonical(rebuiltDump) == canonical(liveDump));
  REQUIRE(relativeRows(rebuiltDump, prefix) == expected);

  REQUIRE(rebuilt.isApprovedForAll(ownerA, operatorX));
  REQUIRE_FALSE(rebuilt.isApprovedForAll(ownerA, operatorY));
  REQUIRE(rebuilt.isApprovedForAll(ownerB, operatorX));
  REQUIRE_FALSE(rebuilt.isApprovedForAll(ownerA, unrelated));

  REQUIRE(rebuilt.authorized(ownerA, operatorX, 0));
  REQUIRE_FALSE(rebuilt.authorized(ownerA, operatorY, 0));
  REQUIRE_FALSE(rebuilt.authorized(ownerA, unrelated, 0));
  REQUIRE(rebuilt.authorized(ownerB, operatorX, 1));

  REQUIRE(rebuilt.ownerOf(0) == ownerA);
  REQUIRE(rebuilt.ownerOf(1) == ownerB);
  REQUIRE(rebuilt.balanceOf(ownerA) == 1);
  REQUIRE(rebuilt.balanceOf(ownerB) == 1);
  REQUIRE(rebuilt.tokenIdCounter() == 2);
  REQUIRE(rebuilt.totalSupply() == 2);
}
