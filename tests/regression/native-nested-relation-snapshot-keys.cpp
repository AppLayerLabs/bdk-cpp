/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the snapshot keys of native nested relations.
//
// Three native contracts persist a *nested* relation as a flat key/value range:
//
//   ERC20Wrapper::tokensAndBalances_  token  -> user  -> uint256 claim
//   SystemContract::delegations_      delegator -> validator -> uint64 votes
//   DEXV2Factory::getPair_            tokenA -> tokenB -> Address pair
//
// The unfixed serializers write the *outer* key as the DB key and pack the
// inner key plus the value into the DB value. Two different inner entries under
// the same outer key therefore collide on one DB row (last write wins), and a
// multi-entry relation cannot be round-tripped at all.
//
// This oracle drives the real product paths only: the DB-load constructors
// (ERC20Wrapper(address, db), SystemContract(address, db),
// DEXV2Factory(address, db)), the public getters and dump(). Every fixture byte
// string is derived here from literal addresses/values, never from the product
// serializer, so a defective serializer cannot make the oracle agree with the
// defect. The expected on-disk layout is the canonical versioned composite key
// ("v1_" + outer + inner, fixed-width value) plus a manifest row carrying the
// record count and a digest over the sorted records.
//
// Baseline behaviour: the old loader feeds the composite key straight into
// Address()/PubKey(), whose BytesInterface range constructor rejects any width
// other than 20/33 bytes, so every positive case below throws on the unfixed
// tree (and, where it does not throw, the decoded inner entry is wrong). The
// negative cases pin the reject/replay/rebuild policy: a non-canonical layout
// must be refused and must leave no residual state behind.
//
// The file uses no network: no sockets, HTTP,
// P2P or CometBFT facilities are used.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contract.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/standards/erc20.h"
#include "contract/templates/systemcontract.h"
#include "utils/db.h"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/intconv.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"
#include "utils/utils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
  using Row = std::pair<Bytes, Bytes>;

  constexpr size_t WRAPPER_KEY_WIDTH = 43;      // "v1_" + token(20) + user(20)
  constexpr size_t WRAPPER_VALUE_WIDTH = 32;    // uint256 claim
  constexpr size_t SYSTEM_KEY_WIDTH = 56;       // "v1_" + delegator(20) + pubkey(33)
  constexpr size_t SYSTEM_VALUE_WIDTH = 8;      // uint64 votes
  constexpr size_t DEX_KEY_WIDTH = 43;          // "v1_" + tokenA(20) + tokenB(20)
  constexpr size_t DEX_VALUE_WIDTH = 20;        // Address pair
  constexpr size_t MANIFEST_VALUE_WIDTH = 40;   // count(8) + digest(32)

  std::filesystem::path uniqueTempPath() {
    static uint64_t counter = 0;
    ++counter;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path()
      / ("bdk-native-nested-relation-" + std::to_string(stamp) + "-" + std::to_string(counter));
  }

  struct TempDir {
    std::filesystem::path path;
    TempDir() : path(uniqueTempPath()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
    ~TempDir() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
  };

  Bytes withSuffix(const Bytes& prefix, std::string_view suffix) {
    Bytes out = prefix;
    for (char c : suffix) out.push_back(static_cast<Byte>(c));
    return out;
  }

  Bytes contractPrefix(const Address& address) {
    Bytes prefix = DBPrefix::contracts;
    prefix.insert(prefix.end(), address.cbegin(), address.cend());
    return prefix;
  }

  Bytes uint64BE(uint64_t value) {
    Bytes out(8, 0);
    for (size_t i = 0; i < 8; ++i) out[7 - i] = static_cast<Byte>((value >> (8 * i)) & 0xFF);
    return out;
  }

  Bytes uint256BE(uint64_t value) {
    Bytes out(32, 0);
    for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<Byte>((value >> (8 * i)) & 0xFF);
    return out;
  }

  uint64_t readUint64BE(const Bytes& bytes, size_t offset) {
    uint64_t out = 0;
    for (size_t i = 0; i < 8; ++i) out = (out << 8) | static_cast<uint64_t>(bytes[offset + i]);
    return out;
  }

  Bytes compositeKey(const Bytes& outer, const Bytes& inner) {
    Bytes key{'v', '1', '_'};
    key.insert(key.end(), outer.cbegin(), outer.cend());
    key.insert(key.end(), inner.cbegin(), inner.cend());
    return key;
  }

  Bytes manifestKey() { return DB::keyFromStr("v1_manifest_"); }

  // Canonical manifest: big-endian record count followed by the Keccak digest
  // over every record (relative key || value) in sorted-key order. Computed
  // here from the fixture rows, independently of the product serializer.
  Bytes manifestValue(const std::vector<Row>& records) {
    std::vector<Row> sorted = records;
    std::sort(sorted.begin(), sorted.end(),
      [](const Row& lhs, const Row& rhs) { return lhs.first < rhs.first; });
    Bytes buffer;
    for (const auto& record : sorted) {
      buffer.insert(buffer.end(), record.first.cbegin(), record.first.cend());
      buffer.insert(buffer.end(), record.second.cbegin(), record.second.cend());
    }
    const Bytes digest = Utils::sha3(View<Bytes>(buffer)).asBytes();
    Bytes out = uint64BE(static_cast<uint64_t>(records.size()));
    out.insert(out.end(), digest.cbegin(), digest.cend());
    return out;
  }

  void addBaseRows(DBBatch& batch, const Address& address, const Address& creator, const std::string& name) {
    const Bytes prefix = contractPrefix(address);
    batch.push_back(DB::keyFromStr("contractName_"), StrConv::stringToBytes(name), prefix);
    batch.push_back(DB::keyFromStr("contractAddress_"), address.asBytes(), prefix);
    batch.push_back(DB::keyFromStr("contractCreator_"), creator.asBytes(), prefix);
    Bytes chainId(8, 0);
    chainId[7] = static_cast<Byte>(1);
    batch.push_back(DB::keyFromStr("contractChainId_"), chainId, prefix);
  }

  // Relation rows emitted by a dump(), restricted to one relation prefix and
  // keyed by the prefix-relative key.
  std::vector<Row> relationRows(const DBBatch& batch, const Bytes& prefix) {
    std::vector<Row> rows;
    for (const auto& entry : batch.getPuts()) {
      if (entry.key.size() < prefix.size()) continue;
      if (!std::equal(prefix.cbegin(), prefix.cend(), entry.key.cbegin())) continue;
      const auto offset = static_cast<std::ptrdiff_t>(prefix.size());
      rows.emplace_back(Bytes(entry.key.cbegin() + offset, entry.key.cend()), entry.value);
    }
    std::sort(rows.begin(), rows.end(),
      [](const Row& lhs, const Row& rhs) { return lhs.first < rhs.first; });
    return rows;
  }

  const Row* findRow(const std::vector<Row>& rows, const Bytes& key) {
    for (const auto& row : rows) if (row.first == key) return &row;
    return nullptr;
  }

  // Lowercase hex encoding of a fixture byte string (66 hex chars for a PubKey),
  // matching the string form the native delegate/undelegate entry points accept.
  std::string hexOf(const Bytes& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (Byte b : bytes) {
      out.push_back(digits[(b >> 4) & 0x0F]);
      out.push_back(digits[b & 0x0F]);
    }
    return out;
  }

  // Every row of a dump(), including base rows, sorted by full key so two
  // snapshots can be compared byte-for-byte regardless of map iteration order.
  std::vector<Row> allRows(const DBBatch& batch) {
    std::vector<Row> rows;
    for (const auto& entry : batch.getPuts()) rows.emplace_back(entry.key, entry.value);
    std::sort(rows.begin(), rows.end(),
      [](const Row& lhs, const Row& rhs) { return lhs.first < rhs.first; });
    return rows;
  }

  std::map<PubKey, uint64_t> deltaMap(const std::vector<std::pair<PubKey, uint64_t>>& deltas) {
    std::map<PubKey, uint64_t> out;
    for (const auto& delta : deltas) out[delta.first] = delta.second;
    return out;
  }

  std::map<PubKey, uint64_t> votesMap(SystemContract& system) {
    const auto& validators = system.getValidators();
    const auto& votes = system.getValidatorVotes();
    REQUIRE(validators.size() == votes.size());
    std::map<PubKey, uint64_t> out;
    for (size_t i = 0; i < validators.size(); ++i) out[validators[i]] = votes[i];
    return out;
  }

  void requireCanonicalLayout(
    const std::vector<Row>& rows, const std::vector<Row>& fixture,
    size_t keyWidth, size_t valueWidth, const Bytes& expectedManifest
  ) {
    REQUIRE(rows.size() == fixture.size() + 1);
    size_t records = 0;
    for (const auto& row : rows) {
      if (row.first == manifestKey()) continue;
      ++records;
      CHECK(row.first.size() == keyWidth);
      CHECK(row.second.size() == valueWidth);
      CHECK(row.first[0] == 'v');
      CHECK(row.first[1] == '1');
      CHECK(row.first[2] == '_');
      CHECK(row.first.size() != 20);
    }
    CHECK(records == fixture.size());
    // One unique full key per logical relation: no row may be shared between
    // two (outer, inner) entries.
    std::set<Bytes> uniqueKeys;
    for (const auto& row : rows) uniqueKeys.insert(row.first);
    CHECK(uniqueKeys.size() == rows.size());
    const Row* manifest = findRow(rows, manifestKey());
    REQUIRE(manifest != nullptr);
    CHECK(manifest->second.size() == MANIFEST_VALUE_WIDTH);
    CHECK(readUint64BE(manifest->second, 0) == fixture.size());
    CHECK(manifest->second == expectedManifest);
  }

  struct WrapperFixture {
    Address contractAddress = Address(Bytes(20, 0xAA));
    Address creator = Address(Bytes(20, 0xBB));
    Address tokenA = Address(Bytes(20, 0x11));
    Address tokenB = Address(Bytes(20, 0x22));
    Address userA = Address(Bytes(20, 0x33));
    Address userB = Address(Bytes(20, 0x44));
    uint64_t amountA1 = 1111;
    uint64_t amountA2 = 2222;
    uint64_t amountB1 = 3333;
    uint64_t amountB2 = 4444;
  };

  std::vector<Row> wrapperRecords(const WrapperFixture& f) {
    // Two outer keys, two inner entries each, deliberately out of canonical order.
    return {
      {compositeKey(f.tokenB.asBytes(), f.userB.asBytes()), uint256BE(f.amountB2)},
      {compositeKey(f.tokenA.asBytes(), f.userB.asBytes()), uint256BE(f.amountA2)},
      {compositeKey(f.tokenB.asBytes(), f.userA.asBytes()), uint256BE(f.amountB1)},
      {compositeKey(f.tokenA.asBytes(), f.userA.asBytes()), uint256BE(f.amountA1)},
    };
  }

  void seedWrapper(DB& db, const WrapperFixture& f, const std::vector<Row>& records,
    const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const Bytes relationPrefix = withSuffix(basePrefix, "tokensAndBalances_");
    DBBatch batch;
    addBaseRows(batch, f.contractAddress, f.creator, "ERC20Wrapper");
    for (const auto& row : records) batch.push_back(row.first, row.second, relationPrefix);
    for (const auto& row : extras) batch.push_back(row.first, row.second, relationPrefix);
    if (includeManifest) batch.push_back(manifestKey(), manifest, relationPrefix);
    db.putBatch(batch);
  }

  struct SystemFixture {
    Address contractAddress = Address(Bytes(20, 0xCC));
    Address creator = Address(Bytes(20, 0xDD));
    Address delegatorA = Address(Bytes(20, 0x55));
    Address delegatorB = Address(Bytes(20, 0x66));
    PubKey validatorA = PubKey(Bytes(33, 0x21));
    PubKey validatorB = PubKey(Bytes(33, 0x31));
    uint64_t votesA1 = 500;
    uint64_t votesA2 = 700;
    uint64_t votesB1 = 900;
    uint64_t votesB2 = 1100;
  };

  std::vector<Row> systemRecords(const SystemFixture& f) {
    return {
      {compositeKey(f.delegatorB.asBytes(), f.validatorB.asBytes()), uint64BE(f.votesB2)},
      {compositeKey(f.delegatorA.asBytes(), f.validatorB.asBytes()), uint64BE(f.votesA2)},
      {compositeKey(f.delegatorB.asBytes(), f.validatorA.asBytes()), uint64BE(f.votesB1)},
      {compositeKey(f.delegatorA.asBytes(), f.validatorA.asBytes()), uint64BE(f.votesA1)},
    };
  }

  void seedSystem(DB& db, const SystemFixture& f, const std::vector<Row>& records,
    const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    DBBatch batch;
    addBaseRows(batch, f.contractAddress, f.creator, "SystemContract");
    batch.push_back(DB::keyFromStr("numSlots_"), uint64BE(2), basePrefix);
    batch.push_back(DB::keyFromStr("maxSlots_"), uint64BE(4), basePrefix);
    const Bytes validatorsPrefix = withSuffix(basePrefix, "validators_");
    const Bytes votesPrefix = withSuffix(basePrefix, "validatorVotes_");
    batch.push_back(Bytes{0, 0, 0, 0}, f.validatorA.asBytes(), validatorsPrefix);
    batch.push_back(Bytes{0, 0, 0, 1}, f.validatorB.asBytes(), validatorsPrefix);
    batch.push_back(Bytes{0, 0, 0, 0}, uint64BE(1200), votesPrefix);
    batch.push_back(Bytes{0, 0, 0, 1}, uint64BE(800), votesPrefix);
    const Bytes relationPrefix = withSuffix(basePrefix, "delegations_");
    for (const auto& row : records) batch.push_back(row.first, row.second, relationPrefix);
    for (const auto& row : extras) batch.push_back(row.first, row.second, relationPrefix);
    if (includeManifest) batch.push_back(manifestKey(), manifest, relationPrefix);
    db.putBatch(batch);
  }

  // Fixture for the host-free delegation entry points. The delegator must be the
  // address derived from the validator public key it self-delegates to, and the
  // validator keys must be real curve points because delegate()/undelegate()
  // derive the validator address with Secp256k1::toAddress().
  struct SystemOpsFixture {
    Address contractAddress = Address(Bytes(20, 0xC1));
    Address creator = Address(Bytes(20, 0xD1));
    Address otherDelegator = Address(Bytes(20, 0x56));
    PrivKey keyA = PrivKey(Bytes(32, 0x11));
    PrivKey keyB = PrivKey(Bytes(32, 0x12));
    PubKey validatorA = Secp256k1::toPub(keyA);
    PubKey validatorB = Secp256k1::toPub(keyB);
    uint64_t claimSelfA = 500;
    uint64_t claimSelfB = 700;
    uint64_t claimOtherA = 900;
    // Genesis-style zero self-delegation marker for validatorB. The product
    // delegate() guard only permits a third party to delegate to a validator key
    // that already has a (delegation, possibly zero-valued) entry addressed from
    // that validator's own address; without this marker the "delegate to
    // validatorB from validatorA's address" next operation is rejected as an
    // unregistered validator before any snapshot/reload equivalence is observed.
    uint64_t claimValidatorBSelf = 0;
    uint64_t stake = 1000;
    uint64_t delegateA = 100;
    uint64_t delegateB = 250;
    uint64_t undelegateA = 40;

    Address selfAddress() const { return Secp256k1::toAddress(validatorA); }
    Address selfBAddress() const { return Secp256k1::toAddress(validatorB); }
  };

  std::vector<Row> systemOpsRecords(const SystemOpsFixture& f) {
    const Address self = f.selfAddress();
    return {
      {compositeKey(f.otherDelegator.asBytes(), f.validatorA.asBytes()), uint64BE(f.claimOtherA)},
      {compositeKey(f.selfBAddress().asBytes(), f.validatorB.asBytes()), uint64BE(f.claimValidatorBSelf)},
      {compositeKey(self.asBytes(), f.validatorB.asBytes()), uint64BE(f.claimSelfB)},
      {compositeKey(self.asBytes(), f.validatorA.asBytes()), uint64BE(f.claimSelfA)},
    };
  }

  void seedSystemOps(DB& db, const SystemOpsFixture& f) {
    const std::vector<Row> records = systemOpsRecords(f);
    SystemFixture base;
    base.contractAddress = f.contractAddress;
    base.creator = f.creator;
    base.validatorA = f.validatorA;
    base.validatorB = f.validatorB;
    seedSystem(db, base, records, {}, manifestValue(records), true);
    DBBatch stakes;
    stakes.push_back(f.selfAddress().asBytes(), uint64BE(f.stake),
      withSuffix(contractPrefix(f.contractAddress), "stakes_"));
    db.putBatch(stakes);
  }

  // Applies the same delegate/undelegate/finishBlock sequence through the real
  // public entry points, without a host, and returns the emitted validator deltas.
  // delegate()/undelegate() take wei and store amount / 1e9, so the fixture
  // amounts (expressed in stored units) are scaled by 1e9 before being passed in.
  std::vector<std::pair<PubKey, uint64_t>> applySystemOps(SystemContract& system, const SystemOpsFixture& f) {
    const Address self = f.selfAddress();
    {
      BaseContract::NativeExecutionFrame frame(system, nullptr, self, uint256_t(0));
      system.delegate(hexOf(f.validatorA.asBytes()), uint256_t(f.delegateA * 1000000000ULL));
      system.delegate(hexOf(f.validatorB.asBytes()), uint256_t(f.delegateB * 1000000000ULL));
      system.undelegate(hexOf(f.validatorA.asBytes()), uint256_t(f.undelegateA * 1000000000ULL));
    }
    std::vector<std::pair<PubKey, uint64_t>> deltas;
    system.finishBlock(deltas);
    return deltas;
  }

  struct DexFixture {
    Address contractAddress = Address(Bytes(20, 0xEE));
    Address creator = Address(Bytes(20, 0x01));
    Address feeToSetter = Address(Bytes(20, 0x02));
    Address tokenA = Address(Bytes(20, 0x71));
    Address tokenB = Address(Bytes(20, 0x72));
    Address tokenC = Address(Bytes(20, 0x73));
    Address tokenD = Address(Bytes(20, 0x74));
    Address pairOne = Address(Bytes(20, 0x81));
    Address pairTwo = Address(Bytes(20, 0x82));
  };

  std::vector<Row> dexRecords(const DexFixture& f) {
    // Both directions of both pairs, deliberately out of canonical order.
    return {
      {compositeKey(f.tokenD.asBytes(), f.tokenC.asBytes()), f.pairTwo.asBytes()},
      {compositeKey(f.tokenB.asBytes(), f.tokenA.asBytes()), f.pairOne.asBytes()},
      {compositeKey(f.tokenC.asBytes(), f.tokenD.asBytes()), f.pairTwo.asBytes()},
      {compositeKey(f.tokenA.asBytes(), f.tokenB.asBytes()), f.pairOne.asBytes()},
    };
  }

  void seedDex(DB& db, const DexFixture& f, const std::vector<Row>& records,
    const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    DBBatch batch;
    addBaseRows(batch, f.contractAddress, f.creator, "DEXV2Factory");
    batch.push_back(DB::keyFromStr("feeTo_"), Address().asBytes(), basePrefix);
    batch.push_back(DB::keyFromStr("feeToSetter_"), f.feeToSetter.asBytes(), basePrefix);
    const Bytes pairsPrefix = withSuffix(basePrefix, "allPairs_");
    batch.push_back(Bytes{0, 0, 0, 0}, f.pairOne.asBytes(), pairsPrefix);
    batch.push_back(Bytes{0, 0, 0, 1}, f.pairTwo.asBytes(), pairsPrefix);
    const Bytes relationPrefix = withSuffix(basePrefix, "getPair_");
    for (const auto& row : records) batch.push_back(row.first, row.second, relationPrefix);
    for (const auto& row : extras) batch.push_back(row.first, row.second, relationPrefix);
    if (includeManifest) batch.push_back(manifestKey(), manifest, relationPrefix);
    db.putBatch(batch);
  }
}

TEST_CASE("native nested relation snapshot keys round-trip canonical composite rows",
  "[native-nested-relation-snapshot-keys]") {
  TempDir dir;

  SECTION("ERC20Wrapper loads every (token, user) claim and dumps canonical rows") {
    WrapperFixture f;
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "tokensAndBalances_");
    const std::vector<Row> records = wrapperRecords(f);
    const Bytes manifest = manifestValue(records);

    {
      DB db(dir.path / "wrapper-seed");
      seedWrapper(db, f, records, {}, manifest, true);
    }
    {
      DB db(dir.path / "wrapper-seed");
      ERC20Wrapper wrapper(f.contractAddress, db);
      CHECK(wrapper.getUserBalance(f.tokenA, f.userA) == uint256_t(f.amountA1));
      CHECK(wrapper.getUserBalance(f.tokenA, f.userB) == uint256_t(f.amountA2));
      CHECK(wrapper.getUserBalance(f.tokenB, f.userA) == uint256_t(f.amountB1));
      CHECK(wrapper.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));
      CHECK(wrapper.getUserBalance(f.tokenA, Address(Bytes(20, 0x99))) == uint256_t(0));
      CHECK(wrapper.getUserBalance(Address(Bytes(20, 0x98)), f.userA) == uint256_t(0));

      const DBBatch dumped = wrapper.dump();
      requireCanonicalLayout(relationRows(dumped, relationPrefix), records,
        WRAPPER_KEY_WIDTH, WRAPPER_VALUE_WIDTH, manifest);

      // Snapshot -> reload -> replay must reproduce the identical relation rows.
      DB reloadDb(dir.path / "wrapper-reload");
      reloadDb.putBatch(dumped);
      ERC20Wrapper reloaded(f.contractAddress, reloadDb);
      CHECK(relationRows(reloaded.dump(), relationPrefix) == relationRows(dumped, relationPrefix));
      CHECK(reloaded.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));
    }
  }

  SECTION("SystemContract loads every (delegator, validator) delegation and dumps canonical rows") {
    SystemFixture f;
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "delegations_");
    const std::vector<Row> records = systemRecords(f);
    const Bytes manifest = manifestValue(records);

    {
      DB db(dir.path / "system-seed");
      seedSystem(db, f, records, {}, manifest, true);
    }
    {
      DB db(dir.path / "system-seed");
      SystemContract system(f.contractAddress, db);
      CHECK(system.getNumSlots() == 2);
      CHECK(system.getValidators().size() == 2);
      CHECK(system.getValidatorVotes().size() == 2);

      const DBBatch dumped = system.dump();
      requireCanonicalLayout(relationRows(dumped, relationPrefix), records,
        SYSTEM_KEY_WIDTH, SYSTEM_VALUE_WIDTH, manifest);

      DB reloadDb(dir.path / "system-reload");
      reloadDb.putBatch(dumped);
      SystemContract reloaded(f.contractAddress, reloadDb);
      CHECK(relationRows(reloaded.dump(), relationPrefix) == relationRows(dumped, relationPrefix));
      CHECK(reloaded.getNumSlots() == 2);
    }
  }

  SECTION("DEXV2Factory loads every (tokenA, tokenB) pair and dumps canonical rows") {
    DexFixture f;
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "getPair_");
    const std::vector<Row> records = dexRecords(f);
    const Bytes manifest = manifestValue(records);

    {
      DB db(dir.path / "dex-seed");
      seedDex(db, f, records, {}, manifest, true);
    }
    {
      DB db(dir.path / "dex-seed");
      DEXV2Factory factory(f.contractAddress, db);
      CHECK(factory.getPair(f.tokenA, f.tokenB) == f.pairOne);
      CHECK(factory.getPair(f.tokenB, f.tokenA) == f.pairOne);
      CHECK(factory.getPair(f.tokenC, f.tokenD) == f.pairTwo);
      CHECK(factory.getPair(f.tokenD, f.tokenC) == f.pairTwo);
      CHECK(factory.getPair(f.tokenA, f.tokenC) == Address());
      CHECK(factory.getPairByIndex(0) == f.pairOne);
      CHECK(factory.getPairByIndex(1) == f.pairTwo);
      CHECK(factory.getPairByIndex(2) == Address());
      CHECK(factory.allPairsLength() == 2);
      CHECK(factory.feeToSetter() == f.feeToSetter);

      const DBBatch dumped = factory.dump();
      requireCanonicalLayout(relationRows(dumped, relationPrefix), records,
        DEX_KEY_WIDTH, DEX_VALUE_WIDTH, manifest);

      DB reloadDb(dir.path / "dex-reload");
      reloadDb.putBatch(dumped);
      DEXV2Factory reloaded(f.contractAddress, reloadDb);
      CHECK(relationRows(reloaded.dump(), relationPrefix) == relationRows(dumped, relationPrefix));
      CHECK(reloaded.getPair(f.tokenA, f.tokenB) == f.pairOne);
    }
  }

  SECTION("ERC20 allowance composite keys are preserved by load, dump and reload") {
    // ERC20/ERC20Mintable keep their pre-existing (owner, spender) relation:
    // a 40-byte concatenation of two 20-byte addresses with a 32-byte
    // big-endian value. This fix must not disturb that layout.
    const Address contractAddress = Address(Bytes(20, 0xE1));
    const Address creator = Address(Bytes(20, 0xE2));
    const Address ownerA = Address(Bytes(20, 0xE3));
    const Address ownerB = Address(Bytes(20, 0xE4));
    const Address spenderA = Address(Bytes(20, 0xE5));
    const Address spenderB = Address(Bytes(20, 0xE6));
    const Address holder = Address(Bytes(20, 0xE7));
    const Bytes basePrefix = contractPrefix(contractAddress);
    const Bytes allowedPrefix = withSuffix(basePrefix, "allowed_");

    auto allowanceKey = [](const Address& owner, const Address& spender) {
      Bytes key = owner.asBytes();
      const Bytes spenderBytes = spender.asBytes();
      key.insert(key.end(), spenderBytes.cbegin(), spenderBytes.cend());
      return key;
    };

    // Three (owner, spender) records: two under ownerA, one under ownerB, in
    // canonical key order so the sorted dump can be compared directly.
    const std::vector<Row> allowances{
      {allowanceKey(ownerA, spenderA), uint256BE(9)},
      {allowanceKey(ownerA, spenderB), uint256BE(7)},
      {allowanceKey(ownerB, spenderA), uint256BE(8)},
    };

    {
      DB db(dir.path / "erc20-allowance-seed");
      DBBatch batch;
      addBaseRows(batch, contractAddress, creator, "ERC20");
      batch.push_back(DB::keyFromStr("name_"), StrConv::stringToBytes("Allowance Token"), basePrefix);
      batch.push_back(DB::keyFromStr("symbol_"), StrConv::stringToBytes("ALW"), basePrefix);
      batch.push_back(DB::keyFromStr("decimals_"), Bytes(1, 18), basePrefix);
      batch.push_back(DB::keyFromStr("totalSupply_"), uint256BE(0), basePrefix);
      batch.push_back(holder.asBytes(), uint256BE(1000), withSuffix(basePrefix, "balances_"));
      for (const auto& row : allowances) batch.push_back(row.first, row.second, allowedPrefix);
      db.putBatch(batch);
    }
    {
      DB db(dir.path / "erc20-allowance-seed");
      ERC20 token(contractAddress, db);
      CHECK(token.balanceOf(holder) == uint256_t(1000));
      CHECK(token.allowance(ownerA, spenderA) == uint256_t(9));
      CHECK(token.allowance(ownerA, spenderB) == uint256_t(7));
      CHECK(token.allowance(ownerB, spenderA) == uint256_t(8));
      CHECK(token.allowance(ownerB, spenderB) == uint256_t(0));
      CHECK(token.allowance(spenderA, ownerA) == uint256_t(0));

      const std::vector<Row> dumped = relationRows(token.dump(), allowedPrefix);
      CHECK(dumped == allowances);
      std::set<Bytes> uniqueKeys;
      for (const auto& row : dumped) {
        uniqueKeys.insert(row.first);
        CHECK(row.first.size() == 40);
        CHECK(row.second.size() == 32);
        CHECK(row.first == allowanceKey(
          Address(Bytes(row.first.cbegin(), row.first.cbegin() + 20)),
          Address(Bytes(row.first.cbegin() + 20, row.first.cend()))));
      }
      CHECK(uniqueKeys.size() == allowances.size());

      // Snapshot -> reload keeps the same allowance keys and values.
      DB reloadDb(dir.path / "erc20-allowance-reload");
      reloadDb.putBatch(token.dump());
      ERC20 reloaded(contractAddress, reloadDb);
      CHECK(relationRows(reloaded.dump(), allowedPrefix) == dumped);
      CHECK(reloaded.allowance(ownerA, spenderA) == uint256_t(9));
      CHECK(reloaded.allowance(ownerA, spenderB) == uint256_t(7));
      CHECK(reloaded.allowance(ownerB, spenderA) == uint256_t(8));
      CHECK(reloaded.balanceOf(holder) == uint256_t(1000));
    }
  }
}

TEST_CASE("native nested relation snapshot keys reject non-canonical layouts",
  "[native-nested-relation-snapshot-keys]") {
  TempDir dir;

  SECTION("ERC20Wrapper rejects legacy, mixed, malformed, mismatched and unversioned rows") {
    WrapperFixture f;
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const std::vector<Row> good = wrapperRecords(f);
    const Bytes goodManifest = manifestValue(good);
    const Bytes legacyKey = f.tokenA.asBytes();
    const Bytes legacyValue(52, 0x01);

    auto expectReject = [&](const std::string& name, const std::vector<Row>& records,
      const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
      TempDir local;
      DB db(local.path / name);
      seedWrapper(db, f, records, extras, manifest, includeManifest);
      const std::vector<Bytes> before = db.getKeys(basePrefix);
      REQUIRE_THROWS_AS(ERC20Wrapper(f.contractAddress, db), DynamicException);
      // A refused load must not publish anything: the DB key set is untouched.
      CHECK(db.getKeys(basePrefix) == before);
    };

    expectReject("legacy", {}, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("mixed", good, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("short-key",
      {{Bytes(good.front().first.cbegin(), good.front().first.cend() - 1), good.front().second}},
      {}, manifestValue({}), true);
    expectReject("short-value",
      {{good.front().first, Bytes(WRAPPER_VALUE_WIDTH - 1, 0x02)}}, {}, manifestValue({}), true);
    expectReject("unsupported-version",
      {{Bytes{'v', '2', '_'}, Bytes(WRAPPER_VALUE_WIDTH, 0x03)}}, {}, manifestValue({}), true);
    expectReject("missing-manifest", good, {}, Bytes(), false);
    expectReject("count-mismatch", good, {},
      manifestValue(std::vector<Row>(good.cbegin(), good.cend() - 1)), true);
    Bytes badDigest = goodManifest;
    badDigest[MANIFEST_VALUE_WIDTH - 1] =
      static_cast<Byte>(badDigest[MANIFEST_VALUE_WIDTH - 1] ^ 0xFF);
    expectReject("digest-mismatch", good, {}, badDigest, true);
    expectReject("manifest-width", good, {}, Bytes(8, 0x04), true);
  }

  SECTION("ERC20Wrapper rejects a legacy row, then accepts a rebuilt canonical layout") {
    WrapperFixture f;
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const Bytes relationPrefix = withSuffix(basePrefix, "tokensAndBalances_");
    const std::vector<Row> good = wrapperRecords(f);
    const Bytes goodManifest = manifestValue(good);

    TempDir local;
    DB db(local.path / "rebuild");
    seedWrapper(db, f, {}, {{f.tokenA.asBytes(), Bytes(52, 0x01)}}, manifestValue(std::vector<Row>()), true);
    REQUIRE_THROWS_AS(ERC20Wrapper(f.contractAddress, db), DynamicException);

    DBBatch rebuild;
    rebuild.delete_key(f.tokenA.asBytes(), relationPrefix);
    rebuild.delete_key(manifestKey(), relationPrefix);
    for (const auto& row : good) rebuild.push_back(row.first, row.second, relationPrefix);
    rebuild.push_back(manifestKey(), goodManifest, relationPrefix);
    db.putBatch(rebuild);

    ERC20Wrapper rebuilt(f.contractAddress, db);
    CHECK(rebuilt.getUserBalance(f.tokenA, f.userA) == uint256_t(f.amountA1));
    CHECK(rebuilt.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));
    requireCanonicalLayout(relationRows(rebuilt.dump(), relationPrefix), good,
      WRAPPER_KEY_WIDTH, WRAPPER_VALUE_WIDTH, goodManifest);
  }

  SECTION("SystemContract rejects legacy, mixed, malformed, mismatched and unversioned rows") {
    SystemFixture f;
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const std::vector<Row> good = systemRecords(f);
    const Bytes goodManifest = manifestValue(good);
    const Bytes legacyKey = f.delegatorA.asBytes();
    Bytes legacyValue = f.validatorA.asBytes();
    const Bytes legacyVotes = uint64BE(f.votesA1);
    legacyValue.insert(legacyValue.end(), legacyVotes.cbegin(), legacyVotes.cend());

    auto expectReject = [&](const std::string& name, const std::vector<Row>& records,
      const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
      TempDir local;
      DB db(local.path / name);
      seedSystem(db, f, records, extras, manifest, includeManifest);
      const std::vector<Bytes> before = db.getKeys(basePrefix);
      REQUIRE_THROWS_AS(SystemContract(f.contractAddress, db), DynamicException);
      CHECK(db.getKeys(basePrefix) == before);
    };

    expectReject("legacy", {}, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("mixed", good, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("short-key",
      {{Bytes(good.front().first.cbegin(), good.front().first.cend() - 1), good.front().second}},
      {}, manifestValue({}), true);
    expectReject("short-value",
      {{good.front().first, Bytes(SYSTEM_VALUE_WIDTH - 1, 0x05)}}, {}, manifestValue({}), true);
    expectReject("unsupported-version",
      {{Bytes{'v', '3', '_'}, Bytes(SYSTEM_VALUE_WIDTH, 0x06)}}, {}, manifestValue({}), true);
    expectReject("missing-manifest", good, {}, Bytes(), false);
    expectReject("count-mismatch", good, {},
      manifestValue(std::vector<Row>(good.cbegin(), good.cend() - 1)), true);
    Bytes badDigest = goodManifest;
    badDigest[0] = static_cast<Byte>(badDigest[0] ^ 0xFF);
    expectReject("digest-mismatch", good, {}, badDigest, true);
  }

  SECTION("DEXV2Factory rejects legacy, mixed, malformed, mismatched and unversioned rows") {
    DexFixture f;
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const std::vector<Row> good = dexRecords(f);
    const Bytes goodManifest = manifestValue(good);
    const Bytes legacyKey = f.tokenA.asBytes();
    Bytes legacyValue = f.tokenB.asBytes();
    const Bytes legacyPair = f.pairOne.asBytes();
    legacyValue.insert(legacyValue.end(), legacyPair.cbegin(), legacyPair.cend());

    auto expectReject = [&](const std::string& name, const std::vector<Row>& records,
      const std::vector<Row>& extras, const Bytes& manifest, bool includeManifest) {
      TempDir local;
      DB db(local.path / name);
      seedDex(db, f, records, extras, manifest, includeManifest);
      const std::vector<Bytes> before = db.getKeys(basePrefix);
      REQUIRE_THROWS_AS(DEXV2Factory(f.contractAddress, db), DynamicException);
      CHECK(db.getKeys(basePrefix) == before);
    };

    expectReject("legacy", {}, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("mixed", good, {{legacyKey, legacyValue}}, goodManifest, true);
    expectReject("short-key",
      {{Bytes(good.front().first.cbegin(), good.front().first.cend() - 1), good.front().second}},
      {}, manifestValue({}), true);
    expectReject("short-value",
      {{good.front().first, Bytes(DEX_VALUE_WIDTH - 1, 0x07)}}, {}, manifestValue({}), true);
    expectReject("unsupported-version",
      {{Bytes{'v', '9', '_'}, Bytes(DEX_VALUE_WIDTH, 0x08)}}, {}, manifestValue({}), true);
    expectReject("missing-manifest", good, {}, Bytes(), false);
    expectReject("count-mismatch", good, {},
      manifestValue(std::vector<Row>(good.cbegin(), good.cend() - 1)), true);
    Bytes badDigest = goodManifest;
    badDigest[MANIFEST_VALUE_WIDTH - 1] =
      static_cast<Byte>(badDigest[MANIFEST_VALUE_WIDTH - 1] ^ 0xFF);
    expectReject("digest-mismatch", good, {}, badDigest, true);
  }
}

TEST_CASE("native nested relation snapshot keys preserve next-operation behaviour",
  "[native-nested-relation-snapshot-keys]") {
  TempDir dir;

  SECTION("DEXV2Factory createPair still rejects an existing pair after a reload") {
    DexFixture f;
    const std::vector<Row> records = dexRecords(f);
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "getPair_");
    {
      DB db(dir.path / "dex-ops");
      seedDex(db, f, records, {}, manifestValue(records), true);
    }
    DB db(dir.path / "dex-ops");
    DEXV2Factory factory(f.contractAddress, db);
    const std::vector<Row> before = allRows(factory.dump());
    CHECK(relationRows(factory.dump(), relationPrefix).size() == records.size() + 1);

    // The duplicate guard reads the loaded relation, before any host interaction.
    // Every rejected createPair must leave the whole dumped state byte-identical,
    // including both directions of every stored pair.
    REQUIRE_THROWS_AS(factory.createPair(f.tokenA, f.tokenB), DynamicException);
    CHECK(allRows(factory.dump()) == before);
    REQUIRE_THROWS_AS(factory.createPair(f.tokenB, f.tokenA), DynamicException);
    CHECK(allRows(factory.dump()) == before);
    REQUIRE_THROWS_AS(factory.createPair(f.tokenC, f.tokenD), DynamicException);
    CHECK(allRows(factory.dump()) == before);
    REQUIRE_THROWS_AS(factory.createPair(f.tokenA, f.tokenA), DynamicException);
    CHECK(allRows(factory.dump()) == before);
    CHECK(factory.allPairsLength() == 2);
    CHECK(factory.getPair(f.tokenA, f.tokenB) == f.pairOne);
    CHECK(factory.getPair(f.tokenB, f.tokenA) == f.pairOne);

    // The same guards and the same dumped bytes hold on the reloaded snapshot.
    DB reloadDb(dir.path / "dex-ops-reload");
    reloadDb.putBatch(factory.dump());
    DEXV2Factory reloaded(f.contractAddress, reloadDb);
    CHECK(allRows(reloaded.dump()) == before);
    REQUIRE_THROWS_AS(reloaded.createPair(f.tokenB, f.tokenA), DynamicException);
    REQUIRE_THROWS_AS(reloaded.createPair(f.tokenC, f.tokenD), DynamicException);
    CHECK(allRows(reloaded.dump()) == before);

    // A second snapshot -> reload -> replay of the same bytes must keep both
    // directions of every pair routable and must keep rejecting duplicates:
    // the composite key has to survive repeated persistence without collapsing.
    DB replayDb(dir.path / "dex-ops-replay");
    replayDb.putBatch(reloaded.dump());
    DEXV2Factory replayed(f.contractAddress, replayDb);
    CHECK(allRows(replayed.dump()) == before);
    CHECK(replayed.getPair(f.tokenA, f.tokenB) == f.pairOne);
    CHECK(replayed.getPair(f.tokenB, f.tokenA) == f.pairOne);
    CHECK(replayed.getPair(f.tokenC, f.tokenD) == f.pairTwo);
    CHECK(replayed.getPair(f.tokenD, f.tokenC) == f.pairTwo);
    CHECK(replayed.allPairsLength() == 2);
    REQUIRE_THROWS_AS(replayed.createPair(f.tokenB, f.tokenA), DynamicException);
    REQUIRE_THROWS_AS(replayed.createPair(f.tokenC, f.tokenD), DynamicException);
    CHECK(allRows(replayed.dump()) == before);
  }

  SECTION("wrapper and system loaded state stays stable across a repeated dump") {
    WrapperFixture wf;
    SystemFixture sf;
    const std::vector<Row> wrapperRecs = wrapperRecords(wf);
    const std::vector<Row> systemRecs = systemRecords(sf);
    {
      DB db(dir.path / "stable-seed");
      seedWrapper(db, wf, wrapperRecs, {}, manifestValue(wrapperRecs), true);
      seedSystem(db, sf, systemRecs, {}, manifestValue(systemRecs), true);
    }
    DB db(dir.path / "stable-seed");
    ERC20Wrapper wrapper(wf.contractAddress, db);
    SystemContract system(sf.contractAddress, db);
    const Bytes wrapperPrefix = withSuffix(contractPrefix(wf.contractAddress), "tokensAndBalances_");
    const Bytes systemPrefix = withSuffix(contractPrefix(sf.contractAddress), "delegations_");
    // Repeated dumps of the loaded state are byte-identical (replay stability).
    CHECK(relationRows(wrapper.dump(), wrapperPrefix) == relationRows(wrapper.dump(), wrapperPrefix));
    CHECK(relationRows(system.dump(), systemPrefix) == relationRows(system.dump(), systemPrefix));
    CHECK(wrapper.getUserBalance(wf.tokenA, wf.userA) == uint256_t(wf.amountA1));
    CHECK(wrapper.getUserBalance(wf.tokenA, wf.userB) == uint256_t(wf.amountA2));
    CHECK(system.getValidators().size() == 2);
  }

  SECTION("ERC20Wrapper next-operation guards are host-free and leave state byte-identical") {
    WrapperFixture f;
    const std::vector<Row> records = wrapperRecords(f);
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "tokensAndBalances_");
    {
      DB db(dir.path / "wrapper-ops");
      seedWrapper(db, f, records, {}, manifestValue(records), true);
    }
    DB db(dir.path / "wrapper-ops");
    ERC20Wrapper wrapper(f.contractAddress, db);
    const std::vector<Row> before = allRows(wrapper.dump());
    CHECK(relationRows(wrapper.dump(), relationPrefix).size() == records.size() + 1);

    {
      BaseContract::NativeExecutionFrame frame(wrapper, nullptr, f.userA, uint256_t(0));
      // The per-(token, user) claim guard runs before any host interaction.
      bool balanceRejected = false;
      try {
        wrapper.withdraw(f.tokenA, uint256_t(f.amountA1) + 1);
      } catch (const DynamicException& e) {
        balanceRejected = true;
        CHECK(std::string(e.what()).find("Not enough balance") != std::string::npos);
      }
      CHECK(balanceRejected);
      // A deposit without a host must fail closed through the host guard, not
      // mutate the ledger.
      bool hostRejected = false;
      try {
        wrapper.deposit(f.tokenA, uint256_t(1));
      } catch (const DynamicException&) {
        hostRejected = true;
      }
      CHECK(hostRejected);
    }

    // Rejected operations must not change any dumped byte or any claim.
    CHECK(allRows(wrapper.dump()) == before);
    CHECK(wrapper.getUserBalance(f.tokenA, f.userA) == uint256_t(f.amountA1));
    CHECK(wrapper.getUserBalance(f.tokenA, f.userB) == uint256_t(f.amountA2));
    CHECK(wrapper.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));

    // Snapshot -> reload preserves the same claim guards and the same bytes.
    DB reloadDb(dir.path / "wrapper-ops-reload");
    reloadDb.putBatch(wrapper.dump());
    ERC20Wrapper reloaded(f.contractAddress, reloadDb);
    CHECK(allRows(reloaded.dump()) == before);
    {
      BaseContract::NativeExecutionFrame frame(reloaded, nullptr, f.userA, uint256_t(0));
      REQUIRE_THROWS_AS(reloaded.withdraw(f.tokenA, uint256_t(f.amountA1) + 1), DynamicException);
      REQUIRE_THROWS_AS(reloaded.deposit(f.tokenA, uint256_t(1)), DynamicException);
    }
    CHECK(allRows(reloaded.dump()) == before);
    CHECK(reloaded.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));

    // A second snapshot -> reload -> replay must keep every claim under every
    // token and must still refuse the same over-withdraw and hostless deposit.
    DB replayDb(dir.path / "wrapper-ops-replay");
    replayDb.putBatch(reloaded.dump());
    ERC20Wrapper replayed(f.contractAddress, replayDb);
    CHECK(allRows(replayed.dump()) == before);
    CHECK(replayed.getUserBalance(f.tokenA, f.userA) == uint256_t(f.amountA1));
    CHECK(replayed.getUserBalance(f.tokenA, f.userB) == uint256_t(f.amountA2));
    CHECK(replayed.getUserBalance(f.tokenB, f.userA) == uint256_t(f.amountB1));
    CHECK(replayed.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));
    {
      BaseContract::NativeExecutionFrame frame(replayed, nullptr, f.userA, uint256_t(0));
      REQUIRE_THROWS_AS(replayed.withdraw(f.tokenA, uint256_t(f.amountA1) + 1), DynamicException);
      REQUIRE_THROWS_AS(replayed.deposit(f.tokenA, uint256_t(1)), DynamicException);
    }
    CHECK(allRows(replayed.dump()) == before);
    CHECK(replayed.getUserBalance(f.tokenB, f.userB) == uint256_t(f.amountB2));
  }

  SECTION("SystemContract delegation deltas and aggregate votes survive a snapshot reload") {
    SystemOpsFixture f;
    const std::vector<Row> records = systemOpsRecords(f);
    const Address self = f.selfAddress();
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    const Bytes relationPrefix = withSuffix(basePrefix, "delegations_");
    const Bytes stakesPrefix = withSuffix(basePrefix, "stakes_");
    {
      DB db(dir.path / "sys-ops-seed");
      seedSystemOps(db, f);
    }

    DB db(dir.path / "sys-ops-seed");
    SystemContract uninterrupted(f.contractAddress, db);
    // Snapshot the loaded state, reload it, and drive both instances through the
    // identical operation sequence. The reloaded instance must behave identically.
    // Keep the persisted pre-operation dump so the replay instance is rebuilt from
    // the same bytes rather than from an already-mutated state.
    const DBBatch preOpsDump = uninterrupted.dump();
    DB reloadDb(dir.path / "sys-ops-reload");
    reloadDb.putBatch(preOpsDump);
    SystemContract reloaded(f.contractAddress, reloadDb);

    CHECK(votesMap(uninterrupted) == votesMap(reloaded));
    // The persisted relation range is the seeded records plus the manifest row
    // that dump() re-emits under the same prefix, in sorted-key order.
    std::vector<Row> seededExpected = records;
    seededExpected.emplace_back(manifestKey(), manifestValue(records));
    std::sort(seededExpected.begin(), seededExpected.end(),
      [](const Row& lhs, const Row& rhs) { return lhs.first < rhs.first; });
    CHECK(relationRows(preOpsDump, relationPrefix) == seededExpected);

    const auto deltasUninterrupted = applySystemOps(uninterrupted, f);
    const auto deltasReloaded = applySystemOps(reloaded, f);

    // Next-block validator deltas are equivalent across the reload.
    CHECK(deltaMap(deltasUninterrupted) == deltaMap(deltasReloaded));
    CHECK(deltasUninterrupted.size() == 2);
    // finishBlock() emits the *absolute* new voting power of every changed
    // old-elected validator (not a relative delta), so these equal the aggregate
    // vote totals below.
    const std::map<PubKey, uint64_t> expectedDeltas{
      {f.validatorA, 1200 + f.delegateA - f.undelegateA},
      {f.validatorB, 800 + f.delegateB},
    };
    CHECK(deltaMap(deltasUninterrupted) == expectedDeltas);

    // Aggregate votes are the previous totals plus the delegation deltas.
    const std::map<PubKey, uint64_t> expectedVotes{
      {f.validatorA, 1200 + f.delegateA - f.undelegateA},
      {f.validatorB, 800 + f.delegateB},
    };
    CHECK(votesMap(uninterrupted) == expectedVotes);
    CHECK(votesMap(reloaded) == expectedVotes);
    CHECK(votesMap(uninterrupted) == votesMap(reloaded));

    // The nested relation itself reflects the arithmetic and matches after reload.
    const std::vector<Row> rowsUninterrupted = relationRows(uninterrupted.dump(), relationPrefix);
    const std::vector<Row> rowsReloaded = relationRows(reloaded.dump(), relationPrefix);
    CHECK(rowsUninterrupted == rowsReloaded);
    const Row* selfA = findRow(rowsUninterrupted, compositeKey(self.asBytes(), f.validatorA.asBytes()));
    const Row* selfB = findRow(rowsUninterrupted, compositeKey(self.asBytes(), f.validatorB.asBytes()));
    const Row* otherA = findRow(rowsUninterrupted, compositeKey(f.otherDelegator.asBytes(), f.validatorA.asBytes()));
    REQUIRE(selfA != nullptr);
    REQUIRE(selfB != nullptr);
    REQUIRE(otherA != nullptr);
    CHECK(selfA->second == uint64BE(f.claimSelfA + f.delegateA - f.undelegateA));
    CHECK(selfB->second == uint64BE(f.claimSelfB + f.delegateB));
    CHECK(otherA->second == uint64BE(f.claimOtherA));
    // The zero-valued genesis self-delegation marker for validatorB is a real
    // logical relation, not an absent entry: it must survive the reload unchanged
    // and must not collide with the distinct (self, validatorB) claim row.
    const Row* markerB = findRow(rowsUninterrupted,
      compositeKey(f.selfBAddress().asBytes(), f.validatorB.asBytes()));
    REQUIRE(markerB != nullptr);
    CHECK(markerB->second == uint64BE(f.claimValidatorBSelf));
    const Row* reloadedMarkerB = findRow(rowsReloaded,
      compositeKey(f.selfBAddress().asBytes(), f.validatorB.asBytes()));
    REQUIRE(reloadedMarkerB != nullptr);
    CHECK(reloadedMarkerB->second == uint64BE(f.claimValidatorBSelf));
    CHECK(rowsUninterrupted.size() == records.size() + 1);

    // The liquid stake debit is identical after reload too.
    const std::vector<Row> stakesUninterrupted = relationRows(uninterrupted.dump(), stakesPrefix);
    CHECK(stakesUninterrupted == relationRows(reloaded.dump(), stakesPrefix));
    const Row* stakeRow = findRow(stakesUninterrupted, self.asBytes());
    REQUIRE(stakeRow != nullptr);
    CHECK(stakeRow->second == uint64BE(f.stake - f.delegateA - f.delegateB + f.undelegateA));
    CHECK(allRows(uninterrupted.dump()) == allRows(reloaded.dump()));

    // A third instance rebuilt by replaying the persisted *pre-operation* dump
    // must reproduce the same relation rows and aggregate votes, and its
    // next-block validator deltas must match the uninterrupted instance.
    DB replayDb(dir.path / "sys-ops-replay");
    replayDb.putBatch(preOpsDump);
    SystemContract replayed(f.contractAddress, replayDb);
    CHECK(allRows(replayed.dump()) == allRows(preOpsDump));
    const auto deltasReplayed = applySystemOps(replayed, f);
    CHECK(deltaMap(deltasReplayed) == expectedDeltas);
    CHECK(deltaMap(deltasReplayed) == deltaMap(deltasUninterrupted));
    CHECK(votesMap(replayed) == expectedVotes);
    CHECK(relationRows(replayed.dump(), relationPrefix) == rowsUninterrupted);
    CHECK(allRows(replayed.dump()) == allRows(uninterrupted.dump()));
  }
}
