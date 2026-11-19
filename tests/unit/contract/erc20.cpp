/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/standards/erc20.h"
#include "contract/contracthost.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/uintconv.h"

#include "../../sdktestsuite.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace TERC20AUX {
  namespace {
    /// RAII owner for one isolated RocksDB directory.
    class ScopedDbDir {
      public:
        explicit ScopedDbDir(const std::string& name)
          : path_(std::filesystem::current_path() / ("bdk-" + name)) {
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

    constexpr uint8_t AUX_TAG_MARKER = 0x4D;  ///< 'M'
    constexpr uint8_t AUX_TAG_ADDRESS = 0x41; ///< 'A'
    constexpr uint8_t AUX_TAG_VALUE = 0x56;   ///< 'V'
    constexpr uint8_t AUX_VERSION = 2;        ///< Complete snapshot format version.
    constexpr std::size_t AUX_MARKER_SIZE = 4 + 1 + 1 + 8 + 8 + 8;
    constexpr uint8_t PROVENANCE_COMPLETE = 0;
    constexpr uint8_t PROVENANCE_LEGACY = 1;

    /// Fixed-width canonical unsigned big-endian encoders.
    Bytes be64(uint64_t value) {
      const BytesArr<8> encoded = UintConv::uint64ToBytes(value);
      return Bytes(encoded.begin(), encoded.end());
    }
    Bytes be256(const uint256_t& value) {
      const BytesArr<32> encoded = UintConv::uint256ToBytes(value);
      return Bytes(encoded.begin(), encoded.end());
    }
    void append(Bytes& out, const Bytes& part) {
      out.insert(out.end(), part.begin(), part.end());
    }

    /// Marker payload: magic, version, provenance, then three big-endian counts.
    Bytes markerRecord(uint64_t counter, uint64_t addressCount, uint64_t valueCount, uint8_t provenance = PROVENANCE_COMPLETE) {
      Bytes value{0x42, 0x44, 0x4B, 0x32, AUX_VERSION, provenance}; // "BDK2", version 2
      append(value, be64(counter));
      append(value, be64(addressCount));
      append(value, be64(valueCount));
      return value;
    }
    DBEntry markerEntry(uint64_t counter, uint64_t addressCount, uint64_t valueCount, uint8_t provenance = PROVENANCE_COMPLETE) {
      return DBEntry(Bytes{AUX_TAG_MARKER}, markerRecord(counter, addressCount, valueCount, provenance));
    }
    DBEntry addressEntry(uint64_t index, const Address& address) {
      Bytes key{AUX_TAG_ADDRESS};
      append(key, be64(index));
      return DBEntry(std::move(key), address.asBytes());
    }
    DBEntry valueEntry(const uint256_t& outer, const Address& address, const uint256_t& value) {
      Bytes key{AUX_TAG_VALUE};
      append(key, be256(outer));
      append(key, address.asBytes());
      return DBEntry(std::move(key), be256(value));
    }

    /// One complete auxiliary snapshot fixture.
    struct AuxFixture {
      uint64_t counter;
      std::vector<Address> addresses;
      std::vector<std::tuple<uint256_t, Address, uint256_t>> values;
    };

    std::vector<DBEntry> encodeAux(const AuxFixture& fixture, uint8_t provenance = PROVENANCE_COMPLETE) {
      std::vector<DBEntry> records;
      records.push_back(markerEntry(
        fixture.counter,
        static_cast<uint64_t>(fixture.addresses.size()),
        static_cast<uint64_t>(fixture.values.size()),
        provenance
      ));
      for (std::size_t i = 0; i < fixture.addresses.size(); ++i) {
        records.push_back(addressEntry(static_cast<uint64_t>(i), fixture.addresses[i]));
      }
      for (const auto& [outer, address, value] : fixture.values) {
        records.push_back(valueEntry(outer, address, value));
      }
      return records;
    }

    /// Independent model of addall(): for i in [0, counter), increment the
    /// relation entry at outer index i for the ordered address at index i.
    /// This is the exact bounded work a restored object would perform.
    AuxFixture applyAddall(const AuxFixture& input) {
      AuxFixture output = input;
      for (uint64_t i = 0; i < input.counter; ++i) {
        const Address& target = input.addresses.at(static_cast<std::size_t>(i));
        bool found = false;
        for (auto& entry : output.values) {
          if (std::get<0>(entry) == uint256_t(i) && std::get<1>(entry) == target) {
            std::get<2>(entry) += 1;
            found = true;
            break;
          }
        }
        if (!found) output.values.emplace_back(uint256_t(i), target, uint256_t(1));
      }
      return output;
    }

    /// Compile-time detection of the production validator seam. The unpatched
    /// regression checkout has no seam, so its translation unit must still
    /// compile and fail at runtime instead of failing the baseline build.
    template <typename Contract, typename = void>
    struct HasAuxiliaryValidator : std::false_type {};
    template <typename Contract>
    struct HasAuxiliaryValidator<Contract, std::void_t<decltype(
      Contract::validateAuxiliaryRecordsForTest(std::declval<const std::vector<DBEntry>&>()))>> : std::true_type {};

    /// Rejection text from the production validator, or a deliberately
    /// non-matching marker when the seam is absent. Contract stays dependent so
    /// the discarded branch is not looked up in a build without the seam.
    template <typename Contract>
    std::string validatorRejection(const std::vector<DBEntry>& records) {
      if constexpr (HasAuxiliaryValidator<Contract>::value) {
        try {
          Contract::validateAuxiliaryRecordsForTest(records);
        } catch (const std::exception& error) {
          return error.what();
        }
        return std::string();
      } else {
        (void)records;
        return std::string("production validator seam is unavailable in this build");
      }
    }

    /// True only when the production validator accepts the record sequence.
    template <typename Contract>
    bool validatorAccepts(const std::vector<DBEntry>& records) {
      if constexpr (HasAuxiliaryValidator<Contract>::value) {
        try {
          Contract::validateAuxiliaryRecordsForTest(records);
          return true;
        } catch (...) {
          return false;
        }
      } else {
        (void)records;
        return false;
      }
    }

    /// Length-prefixed canonical serialization of one field.
    void appendField(Bytes& out, const Bytes& field) {
      const uint64_t size = static_cast<uint64_t>(field.size());
      for (int i = 7; i >= 0; --i) out.push_back(static_cast<uint8_t>((size >> (i * 8)) & 0xFF));
      out.insert(out.end(), field.begin(), field.end());
    }

    /// Order-independent canonical digest of a set of put records.
    Bytes canonicalEntries(std::vector<DBEntry> entries) {
      std::sort(entries.begin(), entries.end(), [](const DBEntry& a, const DBEntry& b) {
        if (a.key != b.key) return a.key < b.key;
        return a.value < b.value;
      });
      Bytes out;
      for (const auto& entry : entries) {
        appendField(out, entry.key);
        appendField(out, entry.value);
      }
      return out;
    }

    bool hasPrefix(const Bytes& bytes, const Bytes& prefix) {
      return bytes.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), bytes.begin());
    }

    /// Copy every non-auxiliary record from a fresh dump as the base DB fixture.
    DBBatch baseOnlyBatch(const ERC20& seed, const Bytes& auxPrefix) {
      const DBBatch seedBatch = seed.dump();
      DBBatch batch;
      for (const auto& entry : seedBatch.getPuts()) {
        if (!hasPrefix(entry.key, auxPrefix)) batch.push_back(entry);
      }
      return batch;
    }

    /// Extract and canonicalize the auxiliary records from a dump batch.
    Bytes canonicalAux(const DBBatch& batch, const Bytes& auxPrefix) {
      std::vector<DBEntry> records;
      for (const auto& entry : batch.getPuts()) {
        if (!hasPrefix(entry.key, auxPrefix)) continue;
        records.emplace_back(
          Bytes(entry.key.begin() + auxPrefix.size(), entry.key.end()),
          entry.value
        );
      }
      return canonicalEntries(std::move(records));
    }

    /// Persist one complete snapshot and load it in a fresh object.
    void expectRestored(
      const ERC20& seed, const Bytes& auxPrefix, const AuxFixture& fixture,
      const std::string& name, uint8_t provenance = PROVENANCE_COMPLETE
    ) {
      const std::vector<DBEntry> expectedRecords = encodeAux(fixture, provenance);
      ScopedDbDir dir(name);
      DB db{dir.path()};
      DBBatch batch = baseOnlyBatch(seed, auxPrefix);
      for (const auto& entry : expectedRecords) batch.push_back(entry.key, entry.value, auxPrefix);
      REQUIRE(db.putBatch(batch));

      ERC20 restored(seed.getContractAddress(), db);
      REQUIRE(canonicalAux(restored.dump(), auxPrefix) == canonicalEntries(expectedRecords));
    }

    /// Load a deliberately malformed snapshot; it must be rejected before publication.
    void expectRejected(const ERC20& seed, const Bytes& auxPrefix, const std::vector<DBEntry>& aux, const std::string& name) {
      ScopedDbDir dir(name);
      DB db{dir.path()};
      DBBatch batch = baseOnlyBatch(seed, auxPrefix);
      for (const auto& entry : aux) batch.push_back(entry.key, entry.value, auxPrefix);
      REQUIRE(db.putBatch(batch));
      REQUIRE_THROWS(ERC20(seed.getContractAddress(), db));
    }

    /// Decode one fixed-width unsigned big-endian field.
    uint64_t readBe64(const Bytes& bytes, std::size_t offset) {
      uint64_t value = 0;
      for (std::size_t i = 0; i < 8; ++i) value = (value << 8) | bytes[offset + i];
      return value;
    }

    /// Decoded presence/version/provenance/count marker from a dump batch.
    struct AuxMarker {
      uint8_t provenance;
      uint64_t counter;
      uint64_t addressCount;
      uint64_t valueCount;
    };

    AuxMarker readMarker(const DBBatch& batch, const Bytes& auxPrefix) {
      for (const auto& entry : batch.getPuts()) {
        if (!hasPrefix(entry.key, auxPrefix)) continue;
        const Bytes key(entry.key.begin() + auxPrefix.size(), entry.key.end());
        if (key.size() != 1 || key[0] != AUX_TAG_MARKER) continue;
        REQUIRE(entry.value.size() == AUX_MARKER_SIZE);
        REQUIRE(entry.value[4] == AUX_VERSION);
        return AuxMarker{
          entry.value[5],
          readBe64(entry.value, 6),
          readBe64(entry.value, 14),
          readBe64(entry.value, 22)
        };
      }
      FAIL("ERC20 auxiliary snapshot marker is missing from the dump");
      return AuxMarker{0, 0, 0, 0};
    }

    /// Address record with an arbitrary payload, for malformed-length fixtures.
    DBEntry addressEntryRaw(uint64_t index, const Bytes& value) {
      Bytes key{AUX_TAG_ADDRESS};
      append(key, be64(index));
      return DBEntry(std::move(key), value);
    }

    /// Relation record with an arbitrary payload, for malformed-length fixtures.
    DBEntry valueEntryRaw(const uint256_t& outer, const Address& address, const Bytes& value) {
      Bytes key{AUX_TAG_VALUE};
      append(key, be256(outer));
      append(key, address.asBytes());
      return DBEntry(std::move(key), value);
    }

    /// Remove and recreate an isolated chain/DB root for one offline fixture.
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

    /**
     * Minimal, socket-free execution host. It owns the chain storage and the
     * execution containers, but deliberately never calls Blockchain::start().
     * ContractHost is used only to bind a host for direct C++ member calls; no
     * EVM message or network path is exercised.
     */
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

    /**
     * Run a real mutating member (generate/addall) with a bound host, then
     * capture the dump inside the host scope. ContractHost's destructor reverts
     * registered variables, so the snapshot must be copied before it runs.
     */
    template <typename F>
    DBBatch dumpAfter(ERC20& contract, ContractHost& host, F&& work) {
      DBBatch batch;
      contract.withHost(&host, [&]() {
        std::forward<F>(work)();
        batch = contract.dump();
      });
      return batch;
    }

    /// Auxiliary records from a full dump batch, with keys relative to the prefix.
    std::vector<DBEntry> relativeAuxRecords(const DBBatch& batch, const Bytes& auxPrefix) {
      std::vector<DBEntry> records;
      for (const auto& entry : batch.getPuts()) {
        if (!hasPrefix(entry.key, auxPrefix)) continue;
        records.emplace_back(Bytes(entry.key.begin() + auxPrefix.size(), entry.key.end()), entry.value);
      }
      return records;
    }

    /// Relation records (tag 'V') from a dump batch, sorted by relative key.
    std::vector<DBEntry> relationRecords(const DBBatch& batch, const Bytes& auxPrefix) {
      std::vector<DBEntry> records;
      for (auto& entry : relativeAuxRecords(batch, auxPrefix)) {
        if (entry.key.empty() || entry.key[0] != AUX_TAG_VALUE) continue;
        records.push_back(std::move(entry));
      }
      std::sort(records.begin(), records.end(), [](const DBEntry& a, const DBEntry& b) {
        return a.key < b.key;
      });
      return records;
    }

#ifndef BUILD_TESTNET
    /// Observed work of addall(): relation entries whose value changed or that
    /// were newly created. For a fresh restore this equals counter_ iterations.
    uint64_t countChangedRelations(const DBBatch& before, const DBBatch& after, const Bytes& auxPrefix) {
      const std::vector<DBEntry> oldRecords = relationRecords(before, auxPrefix);
      const std::vector<DBEntry> newRecords = relationRecords(after, auxPrefix);
      std::size_t i = 0;
      uint64_t changed = 0;
      for (const auto& record : newRecords) {
        while (i < oldRecords.size() && oldRecords[i].key < record.key) ++i;
        if (i < oldRecords.size() && oldRecords[i].key == record.key) {
          if (oldRecords[i].value != record.value) ++changed;
          ++i;
        } else {
          ++changed;
        }
      }
      return changed;
    }

    /// Restore from an existing DB directory and run the real addall() there.
    /// Used only inside the fresh child process, so it must not use Catch macros.
    struct RestoredRun {
      Bytes afterDigest;
      uint64_t observedWork;
    };

    RestoredRun runRestoredAddall(const Address& address, const std::string& dbPath, const Bytes& auxPrefix) {
      DB db{dbPath};
      ERC20 restored(address, db);
      const DBBatch before = restored.dump();
      HostHarness harness("erc20-aux-fresh-child");
      DBBatch after;
      restored.withHost(&harness.host, [&]() {
        restored.addall();
        after = restored.dump();
      });
      return RestoredRun{
        canonicalAux(after, auxPrefix),
        countChangedRelations(before, after, auxPrefix)
      };
    }

    void writeAll(int fd, const Bytes& bytes) {
      std::size_t offset = 0;
      while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) throw std::runtime_error("failed to write fresh-process result");
        offset += static_cast<std::size_t>(written);
      }
    }

    Bytes readAll(int fd) {
      Bytes out;
      uint8_t buffer[4096];
      for (;;) {
        const ssize_t got = ::read(fd, buffer, sizeof(buffer));
        if (got == 0) break;
        if (got < 0) {
          if (errno == EINTR) continue;
          throw std::runtime_error("failed to read fresh-process result");
        }
        out.insert(out.end(), buffer, buffer + got);
      }
      return out;
    }

    /// Perform the restore and addall in a genuinely separate process that opens
    /// the same persisted DB directory. The child reports only an observed work
    /// count and the auxiliary digest; the parent compares them to the
    /// uninterrupted run.
    RestoredRun freshProcessRestoredRun(
      const std::string& dbPath, const Address& address, const Bytes& auxPrefix
    ) {
      int fds[2];
      REQUIRE(::pipe(fds) == 0);
      const pid_t child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        ::close(fds[0]);
        try {
          const RestoredRun result = runRestoredAddall(address, dbPath, auxPrefix);
          Bytes payload = be64(result.observedWork);
          append(payload, be64(static_cast<uint64_t>(result.afterDigest.size())));
          append(payload, result.afterDigest);
          writeAll(fds[1], payload);
          ::close(fds[1]);
          ::_exit(0);
        } catch (...) {
          ::close(fds[1]);
          ::_exit(1);
        }
      }
      ::close(fds[1]);
      const Bytes payload = readAll(fds[0]);
      ::close(fds[0]);
      int status = 0;
      pid_t waited;
      do { waited = ::waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
      REQUIRE(waited == child);
      REQUIRE(WIFEXITED(status));
      REQUIRE(WEXITSTATUS(status) == 0);
      REQUIRE(payload.size() >= 16);
      const uint64_t work = readBe64(payload, 0);
      const uint64_t digestLength = readBe64(payload, 8);
      REQUIRE(payload.size() == 16 + digestLength);
      return RestoredRun{Bytes(payload.begin() + 16, payload.end()), work};
    }
#endif
  }

  TEST_CASE("ERC20 auxiliary snapshot roundtrip", "[erc20-aux-snapshot-roundtrip]") {
    const Address contractAddress = makeAddress(0xA0);
    const Address creator = makeAddress(0xA1);
    const ERC20 seed("AuxToken", "AUX", 18, uint256_t(1000), contractAddress, creator, uint64_t(1));
    const Bytes auxPrefix = seed.getNewPrefix("erc20_aux_");

    const Address a1 = makeAddress(0x11);
    const Address a2 = makeAddress(0x22);
    const Address a3 = makeAddress(0x33);
    const Address a4 = makeAddress(0x44);
    const Address a5 = makeAddress(0x55);
    const Address b1 = makeAddress(0x61);
    const Address b2 = makeAddress(0x62);
    const Address b3 = makeAddress(0x63);
    const Address b4 = makeAddress(0x64);

#ifndef BUILD_TESTNET
    SECTION("real generate and addall roundtrip matches the uninterrupted digest") {
      // Positive oracle: drive the real generate()/addall() members through a
      // bound offline host, persist the pre-addall dump, reload it, run the real
      // addall() on the restored object, and compare against the uninterrupted
      // object's post-addall auxiliary digest and exact counts.
      ERC20 live("AuxToken", "AUX", 18, uint256_t(1000), contractAddress, creator, uint64_t(1));
      HostHarness liveHarness("erc20-aux-real-live");

      DBBatch beforeAddall = dumpAfter(live, liveHarness.host, [&]() {
        live.generate({a1, a2, a1, a3});
        live.generate({a4, a5});
      });
      const AuxMarker beforeMarker = readMarker(beforeAddall, auxPrefix);
      REQUIRE(beforeMarker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(beforeMarker.counter == 2);
      REQUIRE(beforeMarker.addressCount == 6);
      REQUIRE(beforeMarker.valueCount == 5);

      DBBatch afterAddall = dumpAfter(live, liveHarness.host, [&]() {
        live.addall();
      });
      const AuxMarker afterMarker = readMarker(afterAddall, auxPrefix);
      REQUIRE(afterMarker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(afterMarker.counter == 2);
      REQUIRE(afterMarker.addressCount == 6);
      REQUIRE(afterMarker.valueCount == 7);

      ScopedDbDir dir("erc20-aux-real-restore");
      DB db{dir.path()};
      REQUIRE(db.putBatch(beforeAddall));
      ERC20 restored(contractAddress, db);

      HostHarness restoredHarness("erc20-aux-real-restored");
      DBBatch restoredAfter = dumpAfter(restored, restoredHarness.host, [&]() {
        restored.addall();
      });
      const AuxMarker restoredMarker = readMarker(restoredAfter, auxPrefix);
      REQUIRE(restoredMarker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(restoredMarker.counter == afterMarker.counter);
      REQUIRE(restoredMarker.addressCount == afterMarker.addressCount);
      REQUIRE(restoredMarker.valueCount == afterMarker.valueCount);
      REQUIRE(canonicalAux(restoredAfter, auxPrefix) == canonicalAux(afterAddall, auxPrefix));
    }
#endif

    SECTION("repeated generate restores counter, duplicate addresses and explicit zeros") {
      // Two generate() calls: the first with four addresses (counter 4, outer 4)
      // and the second with two addresses (counter 2, outer 2). The address
      // vector keeps every push in order, including the duplicate a1, while the
      // stale outer-4 relation entries and the new outer-2 entries are explicit
      // zeros. addall() would therefore do exactly counter_ (two) iterations.
      const AuxFixture fixture{
        2,
        {a1, a2, a1, a3, a4, a5},
        {{uint256_t(4), a1, uint256_t(0)},
         {uint256_t(4), a2, uint256_t(0)},
         {uint256_t(4), a3, uint256_t(0)},
         {uint256_t(2), a4, uint256_t(0)},
         {uint256_t(2), a5, uint256_t(0)}}
      };
      expectRestored(seed, auxPrefix, fixture, "erc20-aux-repeated-generate");
    }

    SECTION("relation index equal to the address count is accepted") {
      // A single generate() of four addresses records its explicit zeros at
      // outer index 4, which equals both counter_ and the address count. This
      // is a legitimate snapshot, not an out-of-range relation.
      const AuxFixture fixture{
        4,
        {b1, b2, b3, b4},
        {{uint256_t(4), b1, uint256_t(0)},
         {uint256_t(4), b2, uint256_t(0)},
         {uint256_t(4), b3, uint256_t(0)},
         {uint256_t(4), b4, uint256_t(0)}}
      };
      expectRestored(seed, auxPrefix, fixture, "erc20-aux-boundary-index");
    }

    SECTION("complete empty snapshot is distinct from legacy absence") {
      const AuxFixture empty{0, {}, {}};
      const std::vector<DBEntry> records = encodeAux(empty, PROVENANCE_COMPLETE);
      ScopedDbDir dir("erc20-aux-complete-empty");
      DB db{dir.path()};
      DBBatch batch = baseOnlyBatch(seed, auxPrefix);
      for (const auto& entry : records) batch.push_back(entry.key, entry.value, auxPrefix);
      REQUIRE(db.putBatch(batch));
      ERC20 restored(seed.getContractAddress(), db);
      const DBBatch dumped = restored.dump();
      REQUIRE(canonicalAux(dumped, auxPrefix) == canonicalEntries(records));
      const AuxMarker marker = readMarker(dumped, auxPrefix);
      REQUIRE(marker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(marker.counter == 0);
      REQUIRE(marker.addressCount == 0);
      REQUIRE(marker.valueCount == 0);
    }

    SECTION("legacy-restored provenance survives a complete-format dump") {
      // A complete-format snapshot that records legacy provenance must keep that
      // provenance on reload and re-dump: it can never be silently upgraded to
      // the faithful complete-empty claim.
      expectRestored(seed, auxPrefix, AuxFixture{0, {}, {}}, "erc20-aux-provenance-one", PROVENANCE_LEGACY);
    }

    SECTION("legacy snapshot without auxiliary prefix preserves main state") {
      const Address legacyContract = makeAddress(0xD0);
      const Address legacyCreator = makeAddress(0xD1);
      ERC20 legacySeed("Legacy", "LEG", 6, uint256_t(42), legacyContract, legacyCreator, uint64_t(1));
      const Bytes legacyPrefix = legacySeed.getNewPrefix("erc20_aux_");

      ScopedDbDir dir("erc20-aux-legacy");
      DB db{dir.path()};
      REQUIRE(db.putBatch(baseOnlyBatch(legacySeed, legacyPrefix)));
      ERC20 legacy(legacyContract, db);
      REQUIRE(legacy.name() == "Legacy");
      REQUIRE(legacy.symbol() == "LEG");
      REQUIRE(legacy.decimals() == 6);
      REQUIRE(legacy.totalSupply() == uint256_t(42));
      REQUIRE(legacy.balanceOf(legacyCreator) == uint256_t(42));

      // Legacy absence restores empty auxiliary state but must be marked as a
      // legacy restoration, never as a faithful complete-empty snapshot.
      const DBBatch legacyDump = legacy.dump();
      const AuxMarker legacyMarker = readMarker(legacyDump, legacyPrefix);
      REQUIRE(legacyMarker.provenance == PROVENANCE_LEGACY);
      REQUIRE(legacyMarker.counter == 0);
      REQUIRE(legacyMarker.addressCount == 0);
      REQUIRE(legacyMarker.valueCount == 0);

      // Persisting that dump must preserve the legacy provenance on the next load.
      ScopedDbDir reloadDir("erc20-aux-legacy-reload");
      DB reloadDb{reloadDir.path()};
      REQUIRE(reloadDb.putBatch(const_cast<DBBatch&>(legacyDump)));
      ERC20 legacyAgain(legacyContract, reloadDb);
      const AuxMarker againMarker = readMarker(legacyAgain.dump(), legacyPrefix);
      REQUIRE(againMarker.provenance == PROVENANCE_LEGACY);
      REQUIRE(againMarker.counter == 0);
      REQUIRE(againMarker.addressCount == 0);
      REQUIRE(againMarker.valueCount == 0);
    }

    SECTION("duplicate address index is rejected by the production loader rules") {
      // RocksDB keys are unique, so two address records with index 0 cannot
      // coexist in the database. Exercise the exact validator through an
      // explicit record sequence and distinguish the duplicate branch from the
      // count/missing-index checks with a control sequence.
      const std::vector<DBEntry> duplicate{
        markerEntry(2, 2, 0),
        addressEntry(0, a1),
        addressEntry(0, a2)
      };
      const std::string message = validatorRejection<ERC20>(duplicate);
      REQUIRE(message.find("duplicate address index") != std::string::npos);

      const std::vector<DBEntry> distinct{
        markerEntry(2, 2, 0),
        addressEntry(0, a1),
        addressEntry(1, a2)
      };
      REQUIRE(validatorAccepts<ERC20>(distinct));
    }

    SECTION("duplicate relation index is rejected by the production loader rules") {
      const std::vector<DBEntry> duplicate{
        markerEntry(1, 1, 2),
        addressEntry(0, a1),
        valueEntry(uint256_t(0), a1, uint256_t(0)),
        valueEntry(uint256_t(0), a1, uint256_t(1))
      };
      const std::string message = validatorRejection<ERC20>(duplicate);
      REQUIRE(message.find("duplicate value index") != std::string::npos);

      const std::vector<DBEntry> distinct{
        markerEntry(1, 1, 2),
        addressEntry(0, a1),
        valueEntry(uint256_t(0), a1, uint256_t(0)),
        valueEntry(uint256_t(1), a1, uint256_t(0))
      };
      REQUIRE(validatorAccepts<ERC20>(distinct));
    }

    SECTION("missing address index is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 2, 0),
        addressEntry(0, a1)
      }, "erc20-aux-missing-index");
    }

    SECTION("impossible counter/vector relation is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(5, 1, 0),
        addressEntry(0, a1)
      }, "erc20-aux-counter-relation");
    }

    SECTION("truncated marker is rejected") {
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{AUX_TAG_MARKER}, Bytes{0x42, 0x44, 0x4B, 0x32, AUX_VERSION})
      }, "erc20-aux-truncated-marker");
    }

    SECTION("out-of-range relation index is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 1),
        addressEntry(0, a1),
        valueEntry(uint256_t(9), a2, uint256_t(1))
      }, "erc20-aux-value-range");
    }

    SECTION("address record without marker is rejected as partial") {
      expectRejected(seed, auxPrefix, {
        addressEntry(0, a1)
      }, "erc20-aux-partial");
    }

#ifndef BUILD_TESTNET
    SECTION("fresh-process restore reproduces bounded addall work and digest") {
      // Positive oracle: a live object runs a real generate() (counter 4, ordered
      // addresses a1,a2,a1,a3, explicit outer-4 zeros). Its dump is persisted
      // before addall(). A genuinely separate child process reopens that DB
      // directory, restores the snapshot, and runs the real addall(), reporting
      // only the observed relation work and the auxiliary digest. The parent
      // compares both against the uninterrupted live run.
      ScopedDbDir dir("erc20-aux-fresh-process");
      DBBatch beforeAddall;
      DBBatch afterAddall;
      {
        ERC20 live("AuxToken", "AUX", 18, uint256_t(1000), contractAddress, creator, uint64_t(1));
        HostHarness liveHarness("erc20-aux-fresh-live");
        beforeAddall = dumpAfter(live, liveHarness.host, [&]() {
          live.generate({a1, a2, a1, a3});
        });
        afterAddall = dumpAfter(live, liveHarness.host, [&]() {
          live.addall();
        });
      }

      const AuxMarker beforeMarker = readMarker(beforeAddall, auxPrefix);
      REQUIRE(beforeMarker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(beforeMarker.counter == 4);
      REQUIRE(beforeMarker.addressCount == 4);
      REQUIRE(beforeMarker.valueCount == 3);
      const AuxMarker afterMarker = readMarker(afterAddall, auxPrefix);
      REQUIRE(afterMarker.counter == 4);
      REQUIRE(afterMarker.addressCount == 4);
      REQUIRE(afterMarker.valueCount == 7);

      {
        DB db{dir.path()};
        REQUIRE(db.putBatch(beforeAddall));
      }

      const Bytes uninterrupted = canonicalAux(afterAddall, auxPrefix);
      const RestoredRun observed = freshProcessRestoredRun(dir.path(), contractAddress, auxPrefix);

      // addall() does exactly counter_ (four) iterations; each one changes or
      // creates one relation entry, so the child must observe four changes.
      REQUIRE(observed.observedWork == beforeMarker.counter);
      REQUIRE(observed.observedWork == 4);
      REQUIRE(observed.afterDigest == uninterrupted);
    }
#endif

    SECTION("mixed generate and addall state roundtrips with bounded work") {
      // Two generate() calls followed by addall(): the first records counter 3
      // and outer-3 zeros, addall() increments outer 0..2, and the second
      // generate() replaces counter with two and appends b1/b2 while the earlier
      // outer-2/outer-3 entries remain.
      const AuxFixture mixed{
        2,
        {a1, a2, a3, b1, b2},
        {{uint256_t(0), a1, uint256_t(1)},
         {uint256_t(1), a2, uint256_t(1)},
         {uint256_t(2), a3, uint256_t(1)},
         {uint256_t(2), b1, uint256_t(0)},
         {uint256_t(2), b2, uint256_t(0)},
         {uint256_t(3), a1, uint256_t(0)},
         {uint256_t(3), a2, uint256_t(0)},
         {uint256_t(3), a3, uint256_t(0)}}
      };
      expectRestored(seed, auxPrefix, mixed, "erc20-aux-mixed");

      ScopedDbDir dir("erc20-aux-mixed-restore");
      DB db{dir.path()};
      DBBatch batch = baseOnlyBatch(seed, auxPrefix);
      for (const auto& entry : encodeAux(mixed)) batch.push_back(entry.key, entry.value, auxPrefix);
      REQUIRE(db.putBatch(batch));
      ERC20 restored(seed.getContractAddress(), db);

      const AuxMarker marker = readMarker(restored.dump(), auxPrefix);
      REQUIRE(marker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(marker.counter == 2);
      REQUIRE(marker.addressCount == 5);
      REQUIRE(marker.valueCount == 8);

      // Restored counter is two, so a bounded addall() only touches outer 0..1;
      // both entries already exist and the relation set stays at eight entries.
      const AuxFixture afterAddall = applyAddall(mixed);
      REQUIRE(afterAddall.values.size() == 8);
      expectRestored(seed, auxPrefix, afterAddall, "erc20-aux-mixed-after-addall");
    }

    SECTION("failed load publishes nothing and a later valid snapshot still restores") {
      ScopedDbDir dir("erc20-aux-rollback");
      DB db{dir.path()};
      DBBatch malformed = baseOnlyBatch(seed, auxPrefix);
      const DBEntry partialAddress = addressEntry(0, a1);
      malformed.push_back(partialAddress.key, partialAddress.value, auxPrefix);
      REQUIRE(db.putBatch(malformed));

      // Byte-exact oracle: a rejected load must not add, drop, repair or reorder
      // any persisted auxiliary record.
      const Bytes rejectedBytes = canonicalEntries(db.getBatch(auxPrefix));
      REQUIRE(rejectedBytes == canonicalEntries({partialAddress}));
      REQUIRE_THROWS(ERC20(seed.getContractAddress(), db));
      REQUIRE(canonicalEntries(db.getBatch(auxPrefix)) == rejectedBytes);

      // The rejected load must leave no partially published auxiliary state: a
      // complete snapshot written afterwards restores exactly and keeps main state.
      const AuxFixture valid{
        1,
        {a1},
        {{uint256_t(1), a1, uint256_t(0)}}
      };
      DBBatch good = baseOnlyBatch(seed, auxPrefix);
      for (const auto& entry : encodeAux(valid)) good.push_back(entry.key, entry.value, auxPrefix);
      REQUIRE(db.putBatch(good));
      ERC20 restored(seed.getContractAddress(), db);
      REQUIRE(canonicalAux(restored.dump(), auxPrefix) == canonicalEntries(encodeAux(valid)));
      REQUIRE(restored.name() == "AuxToken");
      REQUIRE(restored.symbol() == "AUX");
      REQUIRE(restored.decimals() == 18);
      REQUIRE(restored.totalSupply() == uint256_t(1000));
      REQUIRE(restored.balanceOf(creator) == uint256_t(1000));
    }

#ifndef BUILD_TESTNET
    SECTION("mixed generate and addall rejected reload preserves bytes and repair restores") {
      // Real mixed history: generate() then addall() then a second generate()
      // leaves the first generate's outer-2/outer-3 relations plus explicit
      // zeros for the newly appended addresses. Persist that state, corrupt one
      // address record, prove the rejected reload leaves every persisted byte
      // untouched, repair the same key, then prove the repaired restore performs
      // the same bounded addall() continuation as the uninterrupted object.
      ScopedDbDir dir("erc20-aux-mixed-rollback");
      DBBatch snapshot;
      DBBatch continuation;
      {
        ERC20 live("AuxToken", "AUX", 18, uint256_t(1000), contractAddress, creator, uint64_t(1));
        HostHarness liveHarness("erc20-aux-mixed-rollback-live");
        live.withHost(&liveHarness.host, [&]() {
          live.generate({a1, a2, a1, a3});
          live.addall();
          live.generate({b1, b2});
        });
        snapshot = live.dump();
        live.withHost(&liveHarness.host, [&]() {
          live.addall();
        });
        continuation = live.dump();
      }

      const AuxMarker snapshotMarker = readMarker(snapshot, auxPrefix);
      REQUIRE(snapshotMarker.provenance == PROVENANCE_COMPLETE);
      REQUIRE(snapshotMarker.counter == 2);
      REQUIRE(snapshotMarker.addressCount == 6);
      REQUIRE(snapshotMarker.valueCount == 9);

      DB db{dir.path()};
      REQUIRE(db.putBatch(snapshot));
      const Bytes intactBytes = canonicalEntries(db.getBatch(auxPrefix));
      REQUIRE(intactBytes == canonicalEntries(relativeAuxRecords(snapshot, auxPrefix)));

      const DBEntry corrupted = addressEntryRaw(0, Bytes(19, 0x00));
      DBBatch corruptBatch;
      corruptBatch.push_back(corrupted.key, corrupted.value, auxPrefix);
      REQUIRE(db.putBatch(corruptBatch));
      const Bytes corruptedBytes = canonicalEntries(db.getBatch(auxPrefix));
      REQUIRE(corruptedBytes != intactBytes);
      REQUIRE_THROWS(ERC20(contractAddress, db));
      REQUIRE(canonicalEntries(db.getBatch(auxPrefix)) == corruptedBytes);

      const DBEntry repaired = addressEntry(0, a1);
      DBBatch repairBatch;
      repairBatch.push_back(repaired.key, repaired.value, auxPrefix);
      REQUIRE(db.putBatch(repairBatch));
      REQUIRE(canonicalEntries(db.getBatch(auxPrefix)) == intactBytes);

      ERC20 restored(contractAddress, db);
      HostHarness restoredHarness("erc20-aux-mixed-rollback-restored");
      DBBatch restoredAfter = dumpAfter(restored, restoredHarness.host, [&]() {
        restored.addall();
      });

      // Restored counter is two, so addall() only changes outer 0 and outer 1.
      REQUIRE(countChangedRelations(snapshot, restoredAfter, auxPrefix) == 2);
      REQUIRE(canonicalAux(restoredAfter, auxPrefix) == canonicalAux(continuation, auxPrefix));
    }
#endif

    SECTION("malformed address key length is rejected") {
      Bytes badKey{AUX_TAG_ADDRESS};
      append(badKey, Bytes(7, 0x00));
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 0),
        DBEntry(std::move(badKey), a1.asBytes())
      }, "erc20-aux-address-key-length");
    }

    SECTION("malformed address payload length is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 0),
        addressEntryRaw(0, Bytes(19, 0x00))
      }, "erc20-aux-address-value-length");
    }

    SECTION("malformed relation key length is rejected") {
      Bytes badKey{AUX_TAG_VALUE};
      append(badKey, be256(uint256_t(0)));
      const Bytes addressBytes = a1.asBytes();
      badKey.insert(badKey.end(), addressBytes.begin(), addressBytes.begin() + 19);
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 1),
        addressEntry(0, a1),
        DBEntry(std::move(badKey), be256(uint256_t(0)))
      }, "erc20-aux-value-key-length");
    }

    SECTION("malformed relation payload length is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 1),
        addressEntry(0, a1),
        valueEntryRaw(uint256_t(1), a1, Bytes(31, 0x00))
      }, "erc20-aux-value-payload-length");
    }

    SECTION("relation count mismatch is rejected") {
      expectRejected(seed, auxPrefix, {
        markerEntry(1, 1, 2),
        addressEntry(0, a1),
        valueEntry(uint256_t(1), a1, uint256_t(0))
      }, "erc20-aux-value-count-mismatch");
    }

    SECTION("invalid marker magic is rejected") {
      Bytes badMarker = markerRecord(1, 0, 0);
      badMarker[0] = 0x00;
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{AUX_TAG_MARKER}, std::move(badMarker))
      }, "erc20-aux-bad-magic");
    }

    SECTION("unsupported marker version is rejected") {
      Bytes badMarker = markerRecord(1, 0, 0);
      badMarker[4] = 0x01;
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{AUX_TAG_MARKER}, std::move(badMarker))
      }, "erc20-aux-bad-version");
    }

    SECTION("marker key with trailing bytes is rejected") {
      Bytes badKey{AUX_TAG_MARKER, 0x00};
      expectRejected(seed, auxPrefix, {
        DBEntry(std::move(badKey), markerRecord(0, 0, 0))
      }, "erc20-aux-marker-key-length");
    }

    SECTION("invalid provenance is rejected") {
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{AUX_TAG_MARKER}, markerRecord(0, 0, 0, 2))
      }, "erc20-aux-bad-provenance");
    }

    SECTION("unknown key tag is rejected") {
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{0x7A}, Bytes{0x00})
      }, "erc20-aux-unknown-tag");
    }

    SECTION("legacy-sized marker is rejected") {
      Bytes oldMarker = markerRecord(0, 0, 0);
      oldMarker.pop_back(); // 29-byte version-1-era marker payload.
      expectRejected(seed, auxPrefix, {
        DBEntry(Bytes{AUX_TAG_MARKER}, std::move(oldMarker))
      }, "erc20-aux-legacy-marker-size");
    }
  }
}
