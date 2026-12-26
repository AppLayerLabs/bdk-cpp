/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the conservation of undelegations in SystemContract.
//
// A genesis validator starts with a *zero-valued* self-delegation marker owned by
// the contract creator (the SystemContract constructor writes
// delegations_[creator][validator] = 0 and validatorVotes_[i] = 0). Removing that
// marker is a positive undelegate request whose effective amount is zero: it
// transfers no value and subtracts nobody's votes, yet the validator must still be
// retired from consensus.
//
// The defect: undelegate() records delegationDeltas_[validator] = 0 and erases the
// marker row, but finishBlock() only emits a validator update when the *new* vote
// total differs from the old one. For a zero-power validator both totals are 0, so
// no {validator, 0} update is produced and CometBFT never learns that the validator
// left consensus. The fix journals the actual marker removal in a block-scoped
// side set and emits the power-0 removal exactly once for it, without turning the
// 0 -> 0 comparison into a blanket rule that would also fire for an unrelated
// net-zero vote change on a real genesis validator.
//
// Every oracle below drives the real product code paths (the DB-load constructor,
// undelegate(), finishBlock() and dump()) with real secp256k1 validator keys. The
// expected DB rows and manifest are derived here from the fixture values, never
// from the product serializer.
//
// Baseline behaviour: the first and third cases fail because finishBlock() emits no
// validator delta for the retired zero-power validator. The second case is the
// positive-claim control and passes before and after.
//
// Networkless: no sockets, HTTP, P2P or CometBFT facilities are used.
//
// The blocks run at the last legacy height, where a candidate without votes stays in
// the list. validator-list.cpp covers the rule after that height.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contract.h"
#include "contract/templates/systemcontract.h"
#include "utils/db.h"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/strconv.h"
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

  constexpr size_t SYSTEM_KEY_WIDTH = 56;     // "v1_" + delegator(20) + pubkey(33)
  constexpr size_t SYSTEM_VALUE_WIDTH = 8;    // uint64 votes
  constexpr size_t MANIFEST_VALUE_WIDTH = 40; // count(8) + digest(32)

  std::filesystem::path uniqueTempPath() {
    static uint64_t counter = 0;
    ++counter;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path()
      / ("bdk-system-undelegation-conservation-" + std::to_string(stamp) + "-" + std::to_string(counter));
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

  // Canonical manifest: big-endian record count followed by the Keccak digest over
  // every record (relative key || value) in sorted-key order. Computed here from the
  // fixture rows, independently of the product serializer.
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

  // Rows emitted by a dump(), restricted to one relation prefix and keyed by the
  // prefix-relative key.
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
  // matching the string form the native undelegate entry point accepts.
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

  // Fixture with one elected zero-power genesis validator (validatorZero, whose only
  // claim row is the creator's zero-valued self-delegation marker) and one elected
  // validator with a real positive claim from a third party (validatorReal).
  struct SystemMarkerFixture {
    Address contractAddress = Address(Bytes(20, 0xC2));
    Address creator = Address(Bytes(20, 0xD2));
    Address delegatorReal = Address(Bytes(20, 0x72));
    PrivKey keyZero = PrivKey(Bytes(32, 0x21));
    PrivKey keyReal = PrivKey(Bytes(32, 0x22));
    PubKey validatorZero = Secp256k1::toPub(keyZero);
    PubKey validatorReal = Secp256k1::toPub(keyReal);
    uint64_t zeroMarkerClaim = 0;
    uint64_t realClaim = 1000;
    // A positive undelegate request against the zero-valued marker; it is encoded
    // as stored units and scaled by 1e9 before being passed to the product API.
    uint64_t requestedAmount = 1;
  };

  std::vector<Row> markerRecords(const SystemMarkerFixture& f) {
    return {
      {compositeKey(f.delegatorReal.asBytes(), f.validatorReal.asBytes()), uint64BE(f.realClaim)},
      {compositeKey(f.creator.asBytes(), f.validatorZero.asBytes()), uint64BE(f.zeroMarkerClaim)},
    };
  }

  void seedMarkerSystem(DB& db, const SystemMarkerFixture& f) {
    const std::vector<Row> records = markerRecords(f);
    const Bytes basePrefix = contractPrefix(f.contractAddress);
    DBBatch batch;
    addBaseRows(batch, f.contractAddress, f.creator, "SystemContract");
    batch.push_back(DB::keyFromStr("numSlots_"), uint64BE(2), basePrefix);
    batch.push_back(DB::keyFromStr("maxSlots_"), uint64BE(2), basePrefix);
    const Bytes validatorsPrefix = withSuffix(basePrefix, "validators_");
    const Bytes votesPrefix = withSuffix(basePrefix, "validatorVotes_");
    batch.push_back(Bytes{0, 0, 0, 0}, f.validatorZero.asBytes(), validatorsPrefix);
    batch.push_back(Bytes{0, 0, 0, 1}, f.validatorReal.asBytes(), validatorsPrefix);
    batch.push_back(Bytes{0, 0, 0, 0}, uint64BE(0), votesPrefix);
    batch.push_back(Bytes{0, 0, 0, 1}, uint64BE(f.realClaim), votesPrefix);
    const Bytes relationPrefix = withSuffix(basePrefix, "delegations_");
    for (const auto& row : records) batch.push_back(row.first, row.second, relationPrefix);
    batch.push_back(manifestKey(), manifestValue(records), relationPrefix);
    db.putBatch(batch);
  }

  // One host-free undelegate dispatch through the real entry point. The product
  // stores amount / 1e9, so the fixture amount is scaled by 1e9 here.
  void undelegateStored(
    SystemContract& system, const Address& caller, const PubKey& validator, uint64_t storedAmount
  ) {
    BaseContract::NativeExecutionFrame frame(system, nullptr, caller, uint256_t(0));
    system.undelegate(hexOf(validator.asBytes()), uint256_t(storedAmount * 1000000000ULL));
  }
}

TEST_CASE("zero-marker undelegation retires the zero-power genesis validator once",
  "[system-undelegation-conservation]") {
  TempDir dir;
  SystemMarkerFixture f;

  {
    DB db(dir.path / "seed");
    seedMarkerSystem(db, f);
  }
  {
    DB db(dir.path / "seed");
    SystemContract system(f.contractAddress, db);

    // Precondition: the genesis validator is elected with zero power and the
    // creator's zero-valued self-delegation marker is its only claim row.
    const std::map<PubKey, uint64_t> votesBefore = votesMap(system);
    REQUIRE(votesBefore.count(f.validatorZero) == 1);
    REQUIRE(votesBefore.at(f.validatorZero) == f.zeroMarkerClaim);
    REQUIRE(votesBefore.count(f.validatorReal) == 1);
    REQUIRE(votesBefore.at(f.validatorReal) == f.realClaim);
    REQUIRE(system.getNumSlots() == 2);

    // The creator removes the zero marker with a positive request: the effective
    // amount is zero, so no value moves and no other delegator's votes change.
    undelegateStored(system, f.creator, f.validatorZero, f.requestedAmount);

    // The marker row really was erased from the caller's claim ledger.
    auto removeMarkerAgain = [&]() {
      undelegateStored(system, f.creator, f.validatorZero, f.requestedAmount);
    };
    REQUIRE_THROWS_AS(removeMarkerAgain(), DynamicException);

    std::vector<std::pair<PubKey, uint64_t>> deltas;
    ContractGlobals::Scope block(Address{}, Hash{}, uint64_t(ContractActivation::lastLegacyHeight), 0);
    system.finishBlock(deltas);

    // The block must emit exactly one power-0 removal for the retired zero-power
    // validator. In the old code the 0 -> 0 vote comparison emits nothing, so
    // CometBFT never learns that the validator left consensus.
    const std::map<PubKey, uint64_t> emitted = deltaMap(deltas);
    REQUIRE(emitted.size() == 1);
    REQUIRE(emitted.count(f.validatorZero) == 1);
    CHECK(emitted.at(f.validatorZero) == 0);
    CHECK(emitted.count(f.validatorReal) == 0);

    // Aggregate voting power is conserved: the marker carried no votes and the
    // positive claim of the other validator is untouched.
    const std::map<PubKey, uint64_t> votesAfter = votesMap(system);
    REQUIRE(votesAfter.count(f.validatorZero) == 1);
    CHECK(votesAfter.at(f.validatorZero) == 0);
    CHECK(votesAfter.at(f.validatorReal) == f.realClaim);
    CHECK(system.getValidators().size() == 2);
    CHECK(system.getValidatorVotes().size() == 2);

    // Persisted state: the marker record is gone, the positive claim is intact and
    // the manifest count agrees with the remaining record set.
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "delegations_");
    const std::vector<Row> rows = relationRows(system.dump(), relationPrefix);
    REQUIRE(rows.size() == 2); // one claim record + manifest
    const Row* manifest = findRow(rows, manifestKey());
    REQUIRE(manifest != nullptr);
    CHECK(manifest->second.size() == MANIFEST_VALUE_WIDTH);
    CHECK(readUint64BE(manifest->second, 0) == 1);
    CHECK(findRow(rows, compositeKey(f.creator.asBytes(), f.validatorZero.asBytes())) == nullptr);
    const Row* realRow = findRow(rows, compositeKey(f.delegatorReal.asBytes(), f.validatorReal.asBytes()));
    REQUIRE(realRow != nullptr);
    CHECK(realRow->first.size() == SYSTEM_KEY_WIDTH);
    CHECK(realRow->second.size() == SYSTEM_VALUE_WIDTH);
    CHECK(readUint64BE(realRow->second, 0) == f.realClaim);
  }
}

TEST_CASE("positive-claim retirement leaves an untouched zero-power genesis validator alone",
  "[system-voteslots-retirement]") {
  TempDir dir;
  SystemMarkerFixture f;

  {
    DB db(dir.path / "seed");
    seedMarkerSystem(db, f);
  }
  {
    DB db(dir.path / "seed");
    SystemContract system(f.contractAddress, db);

    // A third party fully undelegates its positive claim: the effective new power
    // of validatorReal is zero, which the existing new-vs-old comparison retires.
    undelegateStored(system, f.delegatorReal, f.validatorReal, f.realClaim);

    std::vector<std::pair<PubKey, uint64_t>> deltas;
    ContractGlobals::Scope block(Address{}, Hash{}, uint64_t(ContractActivation::lastLegacyHeight), 0);
    system.finishBlock(deltas);

    const std::map<PubKey, uint64_t> emitted = deltaMap(deltas);
    REQUIRE(emitted.size() == 1);
    REQUIRE(emitted.count(f.validatorReal) == 1);
    CHECK(emitted.at(f.validatorReal) == 0);
    // The zero-power genesis validator had no marker removed in this block, so a
    // bare 0 -> 0 vote comparison must not retire it.
    CHECK(emitted.count(f.validatorZero) == 0);

    const std::map<PubKey, uint64_t> votesAfter = votesMap(system);
    REQUIRE(votesAfter.count(f.validatorZero) == 1);
    CHECK(votesAfter.at(f.validatorZero) == 0);
    CHECK(votesAfter.at(f.validatorReal) == 0);

    // The creator's zero marker is untouched and still persisted with a zero value.
    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "delegations_");
    const std::vector<Row> rows = relationRows(system.dump(), relationPrefix);
    const Row* markerRow = findRow(rows, compositeKey(f.creator.asBytes(), f.validatorZero.asBytes()));
    REQUIRE(markerRow != nullptr);
    CHECK(readUint64BE(markerRow->second, 0) == f.zeroMarkerClaim);
    const Row* manifest = findRow(rows, manifestKey());
    REQUIRE(manifest != nullptr);
    CHECK(readUint64BE(manifest->second, 0) == 1);
  }
}

TEST_CASE("a discarded zero-marker undelegation does not leak a retirement into persisted state",
  "[system-simulation-discard]") {
  TempDir dir;
  SystemMarkerFixture f;

  {
    DB db(dir.path / "seed");
    seedMarkerSystem(db, f);
  }

  // Simulated block that is discarded: the marker removal only exists in the
  // in-memory contract instance, which is dropped without finishBlock() and without
  // persisting a snapshot.
  {
    DB db(dir.path / "seed");
    SystemContract simulated(f.contractAddress, db);
    undelegateStored(simulated, f.creator, f.validatorZero, f.requestedAmount);

    // The discarded instance really did remove the marker from its own ledger...
    auto removeMarkerAgain = [&]() {
      undelegateStored(simulated, f.creator, f.validatorZero, f.requestedAmount);
    };
    REQUIRE_THROWS_AS(removeMarkerAgain(), DynamicException);
  }

  // ...but the last persisted snapshot must not observe it, and the zero-marker
  // retirement must still be emitted exactly once from the reloaded state.
  {
    DB db(dir.path / "seed");
    SystemContract reloaded(f.contractAddress, db);
    CHECK_NOTHROW(undelegateStored(reloaded, f.creator, f.validatorZero, f.requestedAmount));

    std::vector<std::pair<PubKey, uint64_t>> deltas;
    ContractGlobals::Scope block(Address{}, Hash{}, uint64_t(ContractActivation::lastLegacyHeight), 0);
    reloaded.finishBlock(deltas);
    const std::map<PubKey, uint64_t> emitted = deltaMap(deltas);
    REQUIRE(emitted.size() == 1);
    REQUIRE(emitted.count(f.validatorZero) == 1);
    CHECK(emitted.at(f.validatorZero) == 0);

    const std::map<PubKey, uint64_t> votesAfter = votesMap(reloaded);
    REQUIRE(votesAfter.count(f.validatorReal) == 1);
    CHECK(votesAfter.at(f.validatorReal) == f.realClaim);

    const Bytes relationPrefix = withSuffix(contractPrefix(f.contractAddress), "delegations_");
    const std::vector<Row> rows = relationRows(reloaded.dump(), relationPrefix);
    CHECK(findRow(rows, compositeKey(f.creator.asBytes(), f.validatorZero.asBytes())) == nullptr);
    const Row* manifest = findRow(rows, manifestKey());
    REQUIRE(manifest != nullptr);
    CHECK(readUint64BE(manifest->second, 0) == 1);
  }
}
