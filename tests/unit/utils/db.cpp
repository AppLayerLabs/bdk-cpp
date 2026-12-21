/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "utils/db.h" // utils.h -> strings.h, libs/json.hpp -> (filesystem, string)
#include "utils/strconv.h"

#include "bytes/random.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::Equals;

namespace TDB {
  namespace {
    /**
     * RAII owner for one isolated DB directory.
     *
     * The directory is removed in the destructor, which Catch2 runs while
     * unwinding a failed REQUIRE/CHECK. This keeps a fixture assertion failure
     * from leaving a RocksDB directory behind or from contaminating the next
     * test case. A constructor failure is reported as a fixture failure, not as
     * a RocksDB status or persistence result.
     */
    class ScopedDbDir {
      public:
        explicit ScopedDbDir(const std::string& name)
          : path_(std::filesystem::current_path() / ("bdk-" + name)) {
          // Remove any stale directory first, then create a fresh one. The two
          // steps use separate error codes so a failed removal cannot be
          // masked by a later successful creation and leave stale RocksDB
          // files behind. Both failures are fixture failures, not RocksDB
          // status or persistence results.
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
          // Destructors must not throw. Report a cleanup failure on stderr so
          // it is visible in captured test output instead of being silent.
          std::error_code ec;
          std::filesystem::remove_all(path_, ec);
          if (ec) std::cerr << "warning: failed to remove isolated DB fixture directory '" << path_.string() << "': " << ec.message() << std::endl;
        }

        ScopedDbDir(const ScopedDbDir&) = delete;
        ScopedDbDir& operator=(const ScopedDbDir&) = delete;

        const std::filesystem::path& path() const { return path_; }

      private:
        std::filesystem::path path_;
    };

    /// Return a full DB key by prepending the logical key with the prefix.
    Bytes withPrefix(const Bytes& pfx, const Bytes& key) {
      Bytes out = pfx;
      out.reserve(pfx.size() + key.size());
      out.insert(out.end(), key.begin(), key.end());
      return out;
    }

    /**
     * Build the update batch for keys that are already full DB keys.
     *
     * DBBatch::push_back(DBEntry) takes the key verbatim. The prefix argument is
     * retained in the signature so the regression baseline and the corrected
     * fixture share one byte-identical oracle body; the corrected helper must not
     * prepend it a second time.
     */
    DBBatch makeUpdateBatchForPuts(
      const std::vector<DBEntry>& puts, const std::vector<Bytes>& values, const Bytes& pfx
    ) {
      (void)pfx; // The put keys already contain the prefix.
      if (puts.size() != values.size()) throw std::logic_error("update fixture size mismatch");
      DBBatch updates;
      for (std::size_t i = 0; i < puts.size(); ++i) updates.push_back(DBEntry(puts[i].key, values[i]));
      return updates;
    }

    /**
     * Build the delete batch for keys that are already full DB keys.
     *
     * DBBatch::delete_key(Bytes) takes the key verbatim. The prefix argument is
     * retained for the byte-identical oracle body; the corrected helper must not
     * prepend it a second time.
     */
    DBBatch makeDeleteBatchForPuts(const std::vector<DBEntry>& puts, const Bytes& pfx) {
      (void)pfx; // The put keys already contain the prefix.
      DBBatch dels;
      for (const DBEntry& entry : puts) dels.delete_key(entry.key);
      return dels;
    }

    /**
     * Historical false-oracle fixture behavior, preserved only for the bounded
     * diagnostic below. This double-prefixes an already-prefixed key, so it
     * targets keys that were never written.
     */
    DBBatch makeLegacyDoublePrefixedDeleteBatch(const std::vector<DBEntry>& puts, const Bytes& pfx) {
      DBBatch dels;
      for (const DBEntry& entry : puts) dels.delete_key(entry.key, pfx);
      return dels;
    }
  }

  TEST_CASE("DB Tests", "[unit][utils][db]") {
    // One isolated directory for every section. The RAII guard also cleans up
    // when a section fails an assertion.
    ScopedDbDir legacyDir("db-tests-legacy");

    SECTION("DBBatch Manipulation") {
      DBBatch batch;
      batch.push_back(StrConv::stringToBytes("aaaa"), StrConv::stringToBytes("1234"), StrConv::stringToBytes("0000"));
      batch.push_back(DBEntry(Bytes{0xbb, 0xbb}, Bytes{0x56, 0x78}));
      batch.delete_key(StrConv::stringToBytes("aaaa"), StrConv::stringToBytes("0000"));
      batch.delete_key(Bytes{0xbb, 0xbb});
      auto puts = batch.getPuts();
      auto dels = batch.getDels();
      REQUIRE(puts[0].key == StrConv::stringToBytes("0000aaaa"));
      REQUIRE(puts[0].value == StrConv::stringToBytes("1234"));
      REQUIRE(puts[1].key == Bytes{0xbb, 0xbb});
      REQUIRE(puts[1].value == Bytes{0x56, 0x78});
      REQUIRE(dels[0] == StrConv::stringToBytes("0000aaaa"));
      REQUIRE(dels[1] == Bytes{0xbb, 0xbb});
    }

    SECTION("Open and Close DB (w/ throw)") {
      bool catched = false;
      DB db{legacyDir.path()};
      REQUIRE(std::filesystem::exists(legacyDir.path()));
      try { DB db2{legacyDir.path()}; } catch (std::exception& e) { catched = true; }
      REQUIRE(catched == true);
      REQUIRE(db.close());
    }

    SECTION("Simple CRUD (Create + Read + Update + Delete)") {
      // Open
      DB db{legacyDir.path()};
      std::string key = "d41472b71899ccc0cf16c09ac97af95e";
      std::string value = "5ea04e91c96033ae312af0bb22ec3e370c7789dc28858ea0135966ee2966a616";
      Bytes pfx{0x00, 0x01};

      // Create
      REQUIRE(db.put(key, value, pfx));
      REQUIRE(db.has(key, pfx));

      // Read
      REQUIRE(StrConv::bytesToString(db.get(key, pfx)) == value);

      // Update
      std::string newValue = "f5ea6cbe8cddc3f73bc40e156ced5ef0f80d75bd6794ba18a457c46edaeee6a4";
      REQUIRE(db.put(key, newValue, pfx));
      REQUIRE(db.has(key, pfx));
      REQUIRE(StrConv::bytesToString(db.get(key, pfx)) == newValue);

      // Delete
      REQUIRE(db.del(key, pfx));
      REQUIRE(!db.has(key, pfx));

      // Close
      REQUIRE(db.close());
    }

    // The original batch fixture is deliberately preserved as historical
    // false-oracle evidence. It double-prefixes already-prefixed put keys and
    // its nested read comparisons are unreachable, so its PASS does not prove
    // that the intended rows were updated or deleted. The corrected oracle is
    // the separate "[db-batch-oracle]" TEST_CASE below.
    SECTION("Batched CRUD (legacy false-oracle fixture, preserved as evidence)") {
      // Open
      DB db{legacyDir.path()};
      Bytes pfx{0x00, 0x00}; // 0000 - "test prefix", doesn't actually exist
      DBBatch batchP;
      DBBatch batchD;
      for (int i = 0; i < 32; i++) {
        batchP.push_back(Utils::makeBytes(bytes::random(32)), Utils::makeBytes(bytes::random(32)), pfx);
        batchD.delete_key(batchP.getPuts()[i].key, pfx);
      }
      std::vector<Bytes> keys; // Reference vector for read checks
      for (const DBEntry& e : batchP.getPuts()) keys.push_back(e.key);
      for (Bytes& k : keys) k.erase(k.begin(), k.begin() + 2); // Remove prefixes (2 bytes)
      std::sort(keys.begin(), keys.end(), [&](Bytes a, Bytes b){ return a < b; }); // Sort the vector for querying key range

      // Create
      std::cout << "BatchPuts: " << batchP.getPuts().size() << std::endl;
      REQUIRE(db.putBatch(batchP));
      for (const DBEntry& entry : batchP.getPuts()) {
        REQUIRE(db.has(entry.key)); // No need to pass prefix as entry.key already contains it
      }

      // Read (all)
      std::vector<DBEntry> getB = db.getBatch(pfx);
      REQUIRE(!getB.empty());
      for (const DBEntry& getE : getB) {
        for (const DBEntry& putE : batchP.getPuts()) {
          if (getE.key == putE.key) REQUIRE(getE.value == putE.value);
        }
      }

      // Read (specific, for coverage)
      std::vector<Bytes> keysToSearch = {keys[0], keys[8], keys[16], keys[24]};
      std::vector<DBEntry> getBS = db.getBatch(pfx, keysToSearch);
      REQUIRE(!getBS.empty());
      REQUIRE(getBS.size() == 4);

      for (const DBEntry& getES : getBS) {
        REQUIRE(std::find(keys.begin(), keys.end(), getES.key) != keys.end());
      }

      // Read (getKeys without limits, for coverage)
      std::vector<Bytes> getBKAll = db.getKeys(pfx);
      for (const Bytes& b : getBKAll) {
        REQUIRE(std::find(keys.begin(), keys.end(), b) != keys.end());
      }

      // Read (getKeys with limits, for coverage)
      std::vector<Bytes> getBK = db.getKeys(pfx, keys[0], keys[7]);
      for (const Bytes& b : getBK) {
        REQUIRE(std::find(keys.begin(), keys.end(), b) != keys.end());
      }

      // Read (getLastByPrefix, for coverage)
      Bytes getLast = db.getLastByPrefix(pfx);
      bool found = false;
      for (const DBEntry& getE : getB) {
        if (getE.value == getLast) found = true;
      }
      REQUIRE(found);

      // Update
      DBBatch newPutB;
      for (int i = 0; i < 32; i++) {
        newPutB.push_back(batchP.getPuts()[i].key, Utils::makeBytes(bytes::random(32)), pfx);
      }
      REQUIRE(db.putBatch(newPutB));
      // No need to pass prefix as entry.key already contains it
      for (const DBEntry& entry : newPutB.getPuts()) REQUIRE(db.has(entry.key));
      std::vector<DBEntry> newGetB = db.getBatch(pfx);
      REQUIRE(!newGetB.empty());
      for (const DBEntry& newGetE : newGetB) {
        for (const DBEntry& newPutE : newPutB.getPuts()) {
          if (newGetE.key == newPutE.key) {
            REQUIRE(newGetE.value == newPutE.value);
          }
        }
      }

      // Delete
      REQUIRE(db.putBatch(batchD));
      // No need to pass prefix as key already contains it
      for (const Bytes& key : batchD.getDels()) REQUIRE(!db.has(key));

      // Close
      REQUIRE(db.close());
    }

    SECTION("Throws/Errors") {
      DB db{legacyDir.path()};
      REQUIRE(!db.has(StrConv::stringToBytes("dummy")));
      REQUIRE(db.get(StrConv::stringToBytes("dummy")).empty());
      REQUIRE(db.getBatch(StrConv::stringToBytes("0001"), {StrConv::stringToBytes("dummy")}).empty());
      REQUIRE(db.close());
    }
  }

  /**
   * Corrected DB batch oracle.
   *
   * Fixed literal keys and values are used throughout; expected sets are built
   * independently of DBBatch::getPuts(). The all-key reads are compared one-to-
   * one instead of using the old nested "if key matches then compare" loops.
   *
   * Specific-key and range exactness are separate subjects (for keys see
   * "[db-specific-key-exactness]"). The bounded coverage checks below only
   * require the requested rows to be present and returned keys to be known
   * rows; they do not require exact specific-key or range semantics to
   * pass.
   */
  TEST_CASE("DB batch oracle: original full keys update and delete", "[unit][utils][db][db-batch-oracle]") {
    const Bytes pfx{0x00, 0x00};
    const Bytes adjacentPfx{0x00, 0x01};

    // Independent literal expectations: logical key -> initial value.
    const std::vector<std::pair<Bytes, Bytes>> initial = {
      {StrConv::stringToBytes("alpha-01"), StrConv::stringToBytes("value-alpha-01")},
      {StrConv::stringToBytes("bravo-02"), StrConv::stringToBytes("value-bravo-02")},
      {StrConv::stringToBytes("charlie-03"), StrConv::stringToBytes("value-charlie-03")},
      {StrConv::stringToBytes("delta-04"), StrConv::stringToBytes("value-delta-04")},
      {StrConv::stringToBytes("echo-05"), StrConv::stringToBytes("value-echo-05")},
      {StrConv::stringToBytes("foxtrot-06"), StrConv::stringToBytes("value-foxtrot-06")},
      {StrConv::stringToBytes("golf-07"), StrConv::stringToBytes("value-golf-07")},
      {StrConv::stringToBytes("hotel-08"), StrConv::stringToBytes("value-hotel-08")},
    };
    const std::vector<Bytes> updatedValues = {
      StrConv::stringToBytes("updated-alpha-01"),
      StrConv::stringToBytes("updated-bravo-02"),
      StrConv::stringToBytes("updated-charlie-03"),
      StrConv::stringToBytes("updated-delta-04"),
      StrConv::stringToBytes("updated-echo-05"),
      StrConv::stringToBytes("updated-foxtrot-06"),
      StrConv::stringToBytes("updated-golf-07"),
      StrConv::stringToBytes("updated-hotel-08"),
    };

    const Bytes sentinelKey = StrConv::stringToBytes("sentinel-keep");
    const Bytes sentinelValue = StrConv::stringToBytes("sentinel-value");
    const Bytes sentinelZKey = StrConv::stringToBytes("sentinel-zzz");
    const Bytes sentinelZValue = StrConv::stringToBytes("sentinel-z-value");
    const Bytes adjacentKey = StrConv::stringToBytes("adjacent-keep");
    const Bytes adjacentValue = StrConv::stringToBytes("adjacent-value");
    const std::vector<std::pair<Bytes, Bytes>> sentinels = {
      {sentinelKey, sentinelValue},
      {sentinelZKey, sentinelZValue},
    };

    // One isolated directory per Catch2 section invocation, with failure-safe
    // cleanup through ScopedDbDir.
    ScopedDbDir dir("db-batch-oracle");
    DB db{dir.path()};

    // The fixture writes unprefixed logical keys with a prefix.
    DBBatch originalPuts;
    for (const auto& [key, value] : initial) originalPuts.push_back(key, value, pfx);

    DBBatch allPuts = originalPuts;
    for (const auto& [key, value] : sentinels) allPuts.push_back(DBEntry(withPrefix(pfx, key), value));
    // An already-prefixed full key passed without a prefix is the second
    // supported fixture style.
    allPuts.push_back(DBEntry(withPrefix(adjacentPfx, adjacentKey), adjacentValue));

    {
      // This hint is scoped to the status assertion only. A later key/value
      // mismatch is a fixture key mismatch and must never be reported as a
      // RocksDB write-status failure.
      INFO("DB::putBatch returned false here; that is a RocksDB write-status failure, not a fixture key mismatch");
      REQUIRE(db.putBatch(allPuts));
    }

    // Positive pre-update/pre-delete checks on the original full keys.
    for (const auto& [key, value] : initial) {
      const Bytes fullKey = withPrefix(pfx, key);
      INFO("expected original full key to exist: " << StrConv::bytesToString(key));
      REQUIRE(db.has(fullKey));
      REQUIRE(db.get(fullKey) == value);
      REQUIRE(db.has(key, pfx));
      REQUIRE(db.get(key, pfx) == value);
    }
    for (const auto& [key, value] : sentinels) {
      REQUIRE(db.has(withPrefix(pfx, key)));
      REQUIRE(db.get(withPrefix(pfx, key)) == value);
    }
    REQUIRE(db.has(withPrefix(adjacentPfx, adjacentKey)));
    REQUIRE(db.get(withPrefix(adjacentPfx, adjacentKey)) == adjacentValue);

    // All-key read: exact one-to-one key/value comparison (keys are returned
    // without the prefix by DB::getBatch).
    {
      std::vector<DBEntry> all = db.getBatch(pfx);
      REQUIRE(all.size() == initial.size() + sentinels.size());
      std::map<Bytes, Bytes> got;
      for (const DBEntry& entry : all) got[entry.key] = entry.value;
      REQUIRE(got.size() == all.size());
      for (const auto& [key, value] : initial) {
        REQUIRE(got.count(key) == 1);
        REQUIRE(got.at(key) == value);
      }
      for (const auto& [key, value] : sentinels) {
        REQUIRE(got.count(key) == 1);
        REQUIRE(got.at(key) == value);
      }
    }

    // All-key key set: exact set equality for the no-limit query.
    {
      std::set<Bytes> expectedKeys;
      for (const auto& [key, value] : initial) expectedKeys.insert(key);
      for (const auto& [key, value] : sentinels) expectedKeys.insert(key);
      std::vector<Bytes> gotKeys = db.getKeys(pfx);
      std::set<Bytes> gotSet(gotKeys.begin(), gotKeys.end());
      REQUIRE(gotSet == expectedKeys);
    }

    // Specific-key coverage. Exactness of this product path belongs to
    // "[db-specific-key-exactness]"; here only the requested rows are
    // required to be present.
    {
      const std::vector<std::pair<Bytes, Bytes>> requested = {initial[0], initial[2]};
      std::vector<Bytes> keysToSearch;
      for (const auto& [key, value] : requested) keysToSearch.push_back(key);
      std::vector<DBEntry> found = db.getBatch(pfx, keysToSearch);
      for (const auto& [key, value] : requested) {
        auto it = std::find_if(found.begin(), found.end(), [&](const DBEntry& entry) { return entry.key == key; });
        REQUIRE(it != found.end());
        REQUIRE(it->value == value);
      }
    }

    // Range coverage. Exact range semantics are a separate subject;
    // this only checks that the no-limit and bounded queries return known rows.
    {
      std::set<Bytes> expectedKeys;
      for (const auto& [key, value] : initial) expectedKeys.insert(key);
      for (const auto& [key, value] : sentinels) expectedKeys.insert(key);
      std::vector<Bytes> bounded = db.getKeys(pfx, initial[0].first, initial[3].first);
      for (const Bytes& key : bounded) REQUIRE(expectedKeys.count(key) == 1);
    }

    // getLastByPrefix must report the value of the lexicographically last
    // logical key under the prefix (sentinel-zzz in this fixed set).
    REQUIRE(db.getLastByPrefix(pfx) == sentinelZValue);

    SECTION("update keeps and rewrites the original full keys") {
      // The fixture passes already-prefixed full keys without a prefix.
      DBBatch updates = makeUpdateBatchForPuts(originalPuts.getPuts(), updatedValues, pfx);
      {
        // Scoped to the status assertion: the value checks below are fixture
        // key/value expectations, not a write-status report.
        INFO("DB::putBatch returned false here; that is a RocksDB write-status failure, not a fixture key mismatch");
        REQUIRE(db.putBatch(updates));
      }
      INFO("a key/value mismatch below is a fixture key mismatch, not a RocksDB write-status failure");

      for (std::size_t i = 0; i < initial.size(); ++i) {
        const Bytes fullKey = withPrefix(pfx, initial[i].first);
        INFO("expected updated original full key: " << StrConv::bytesToString(initial[i].first));
        REQUIRE(db.has(fullKey));
        REQUIRE(db.get(fullKey) == updatedValues[i]);
        REQUIRE(db.get(initial[i].first, pfx) == updatedValues[i]);
      }
      for (const auto& [key, value] : sentinels) {
        REQUIRE(db.get(withPrefix(pfx, key)) == value);
      }
      REQUIRE(db.get(withPrefix(adjacentPfx, adjacentKey)) == adjacentValue);

      // All-key read after update: exact one-to-one key/value comparison.
      std::vector<DBEntry> all = db.getBatch(pfx);
      REQUIRE(all.size() == initial.size() + sentinels.size());
      std::map<Bytes, Bytes> got;
      for (const DBEntry& entry : all) got[entry.key] = entry.value;
      REQUIRE(got.size() == all.size());
      for (std::size_t i = 0; i < initial.size(); ++i) {
        REQUIRE(got.count(initial[i].first) == 1);
        REQUIRE(got.at(initial[i].first) == updatedValues[i]);
      }
      for (const auto& [key, value] : sentinels) {
        REQUIRE(got.count(key) == 1);
        REQUIRE(got.at(key) == value);
      }
    }

    SECTION("delete removes the original full keys and keeps sentinels") {
      // The fixture passes already-prefixed full keys without a prefix.
      DBBatch dels = makeDeleteBatchForPuts(originalPuts.getPuts(), pfx);
      {
        // Scoped to the status assertion: the absence checks below are fixture
        // key expectations, not a write-status report.
        INFO("DB::putBatch returned false here; that is a RocksDB write-status failure, not a fixture key mismatch");
        REQUIRE(db.putBatch(dels));
      }
      INFO("a presence mismatch below is a fixture key expectation, not a RocksDB write-status failure");

      // Negative post-delete checks on every original full key.
      for (const auto& [key, value] : initial) {
        const Bytes fullKey = withPrefix(pfx, key);
        INFO("expected original full key to be absent after delete: " << StrConv::bytesToString(key));
        REQUIRE_FALSE(db.has(fullKey));
        REQUIRE_FALSE(db.has(key, pfx));
        REQUIRE(db.get(fullKey).empty());
      }

      // Adjacent sentinel keys under the same prefix survive.
      for (const auto& [key, value] : sentinels) {
        REQUIRE(db.has(withPrefix(pfx, key)));
        REQUIRE(db.get(withPrefix(pfx, key)) == value);
      }
      // A key under an adjacent prefix survives too.
      REQUIRE(db.has(withPrefix(adjacentPfx, adjacentKey)));
      REQUIRE(db.get(withPrefix(adjacentPfx, adjacentKey)) == adjacentValue);

      // All-key read after delete: only the sentinels remain.
      std::vector<DBEntry> remaining = db.getBatch(pfx);
      REQUIRE(remaining.size() == sentinels.size());
      std::map<Bytes, Bytes> got;
      for (const DBEntry& entry : remaining) got[entry.key] = entry.value;
      REQUIRE(got.size() == remaining.size());
      for (const auto& [key, value] : initial) REQUIRE(got.count(key) == 0);
      for (const auto& [key, value] : sentinels) {
        REQUIRE(got.count(key) == 1);
        REQUIRE(got.at(key) == value);
      }
    }
  }

  /**
   * Bounded historical diagnostic on the exact integration base.
   *
   * This reproduces the old fixture's double-prefixed delete and observes that
   * the original rows survive. It is evidence that the old unit test was a
   * false oracle; it is NOT a production defect claim. DB::putBatch deletes
   * exactly the key it is given, and the legacy fixture handed it a key that
   * was never written. It carries the [db-batch-oracle] tag so the focused
   * selection executes this bounded diagnostic alongside the corrected oracle.
   */
  TEST_CASE("DB batch legacy double-prefixed delete diagnostic", "[unit][utils][db][db-batch-oracle][db-batch-legacy-diagnostic]") {
    const Bytes pfx{0x00, 0x00};
    const Bytes logicalKey = StrConv::stringToBytes("legacy-key");
    const Bytes value = StrConv::stringToBytes("legacy-value");
    const Bytes fullKey = withPrefix(pfx, logicalKey);
    const Bytes doublePrefixedKey = withPrefix(pfx, fullKey);

    ScopedDbDir dir("db-batch-legacy-diagnostic");
    DB db{dir.path()};

    DBBatch puts;
    puts.push_back(logicalKey, value, pfx);
    REQUIRE(db.putBatch(puts));
    REQUIRE(db.has(fullKey));
    REQUIRE(db.get(fullKey) == value);

    DBBatch legacyDels = makeLegacyDoublePrefixedDeleteBatch(puts.getPuts(), pfx);
    REQUIRE(legacyDels.getDels().size() == 1);
    REQUIRE(legacyDels.getDels()[0] == doublePrefixedKey);

    REQUIRE(db.putBatch(legacyDels));

    // The original row survives the legacy double-prefixed delete.
    REQUIRE(db.has(fullKey));
    REQUIRE(db.get(fullKey) == value);
    REQUIRE_FALSE(db.has(doublePrefixedKey));
  }

  namespace {
    /**
     * Shared baseline/final oracle body. The baseline DB has no explicit open
     * modes, so the constexpr branch degrades to SUCCEED there and the final
     * branch exercises the current API. The body is byte-identical for both
     * versions of the code.
     */
    template <typename T>
    void checkExplicitOpenModes(
      const std::filesystem::path& existingDir, const std::filesystem::path& missingDir
    ) {
      if constexpr (requires { typename T::OpenMode; }) {
        // Opening a missing path for existing-only access must fail and must
        // not create the candidate directory.
        bool openThrew = false;
        std::string openMessage;
        try {
          T unopened(missingDir, T::OpenMode::OpenExisting);
        } catch (const std::exception& ex) {
          openThrew = true;
          openMessage = ex.what();
        }
        CHECK(openThrew);
        CHECK(openMessage.find("open") != std::string::npos);
        CHECK(openMessage.find(missingDir.string()) != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(missingDir));

        // A read-only handle reads existing data and surfaces write rejection
        // with operation/path context instead of silently succeeding.
        T writer(existingDir, T::OpenMode::CreateForWrite);
        REQUIRE(writer.put(std::string("mode-key"), std::string("mode-value"), Bytes{0x00, 0x01}));
        REQUIRE(writer.close());

        T reader(existingDir, T::OpenMode::ReadOnly);
        CHECK(StrConv::bytesToString(reader.get(std::string("mode-key"), Bytes{0x00, 0x01})) == "mode-value");
        bool writeThrew = false;
        std::string writeMessage;
        try {
          reader.put(std::string("mode-key"), std::string("other"), Bytes{0x00, 0x01});
        } catch (const std::exception& ex) {
          writeThrew = true;
          writeMessage = ex.what();
        }
        CHECK(writeThrew);
        CHECK(writeMessage.find("put") != std::string::npos);
        CHECK(writeMessage.find(existingDir.string()) != std::string::npos);
        CHECK(reader.close());
      } else {
        SUCCEED("baseline DB has no explicit open modes; discovery regression covers the fix");
      }
    }

    /**
     * Shared baseline/final oracle body for status propagation.
     *
     * The baseline DB has no injection seam, so the constexpr branch degrades
     * to SUCCEED there; the final branch injects one non-OK RocksDB status per
     * operation and requires the wrapper to surface the operation, path and
     * status instead of returning absence or success.
     */
    template <typename T>
    void checkStatusPropagation(const std::filesystem::path& dir) {
      if constexpr (requires { typename T::StatusInjection; }) {
        T db(dir, T::OpenMode::CreateForWrite);
        const Bytes pfx{0x00, 0x02};
        REQUIRE(db.put(std::string("key"), std::string("value"), pfx));
        REQUIRE(StrConv::bytesToString(db.get(std::string("key"), pfx)) == "value");
        // Absence stays a normal empty result, not an error.
        CHECK(db.get(std::string("absent"), pfx).empty());

        // An injected NotFound is absence too: it must not become an exception,
        // so the wrapper keeps absence distinguishable from a real failure.
        {
          typename T::StatusInjection injection(db, "get", rocksdb::Status::NotFound("injected-not-found"));
          CHECK_NOTHROW(db.get(std::string("key"), pfx));
          CHECK(db.get(std::string("key"), pfx).empty());
        }

        auto expectError = [&](const std::string& operation, const std::string& marker, auto&& call) {
          bool threw = false;
          std::string message;
          {
            typename T::StatusInjection injection(db, operation, rocksdb::Status::IOError(marker));
            try {
              call();
            } catch (const std::exception& ex) {
              threw = true;
              message = ex.what();
            }
          }
          INFO("operation " << operation << " must surface its injected status");
          CHECK(threw);
          CHECK(message.find(operation) != std::string::npos);
          CHECK(message.find(dir.string()) != std::string::npos);
          CHECK(message.find(marker) != std::string::npos);
        };

        expectError("get", "injected-get-error", [&] { (void)db.get(std::string("key"), pfx); });
        expectError("has seek", "injected-has-error", [&] { (void)db.has(std::string("key"), pfx); });
        expectError("hasPrefix seek", "injected-has-prefix-error", [&] { (void)db.hasPrefix(pfx); });
        expectError("getBatch scan", "injected-getbatch-error", [&] { (void)db.getBatch(pfx); });
        expectError("getKeys scan", "injected-getkeys-error", [&] { (void)db.getKeys(pfx); });
        expectError("getLastByPrefix seek", "injected-last-error", [&] { (void)db.getLastByPrefix(pfx); });
        expectError("put", "injected-put-error", [&] { (void)db.put(std::string("key"), std::string("other"), pfx); });
        expectError("delete", "injected-delete-error", [&] { (void)db.del(std::string("key"), pfx); });

        DBBatch batch;
        batch.push_back(StrConv::stringToBytes("batch-key"), StrConv::stringToBytes("batch-value"), pfx);
        expectError("batch write", "injected-batch-error", [&] { (void)db.putBatch(batch); });

        expectError("flush", "injected-flush-error", [&] { db.flush(); });
        expectError("sync WAL", "injected-sync-error", [&] { db.flush(true); });

        // Disarming the injection restores real behavior.
        CHECK(StrConv::bytesToString(db.get(std::string("key"), pfx)) == "value");

        // The hook is bound to one handle: arming it on `db` must not affect a
        // sibling handle, even for the same operation name.
        const std::filesystem::path siblingDir = dir / "sibling";
        std::filesystem::create_directories(siblingDir);
        T sibling(siblingDir, T::OpenMode::CreateForWrite);
        REQUIRE(sibling.put(std::string("key"), std::string("value"), pfx));
        {
          typename T::StatusInjection injection(db, "get", rocksdb::Status::IOError("handle-bound-error"));
          CHECK(StrConv::bytesToString(sibling.get(std::string("key"), pfx)) == "value");
        }
        CHECK(StrConv::bytesToString(db.get(std::string("key"), pfx)) == "value");

        // Close reports failure through its boolean result, not success.
        bool closeResult = true;
        {
          typename T::StatusInjection injection(db, "close", rocksdb::Status::IOError("injected-close-error"));
          closeResult = db.close();
        }
        CHECK_FALSE(closeResult);
      } else {
        SUCCEED("baseline DB has no status-injection seam; discovery regression covers the fix");
      }
    }
  }

  TEST_CASE("DB status failures are contextual and distinguishable", "[unit][utils][db][snapshot-db-status]") {
    ScopedDbDir dir("db-snapshot-status-propagation");
    checkStatusPropagation<DB>(dir.path());
  }

  TEST_CASE("DB explicit open modes never create or write", "[unit][utils][db][snapshot-db-status]") {
    ScopedDbDir dir("db-snapshot-status");
    checkExplicitOpenModes<DB>(dir.path(), dir.path() / "missing-open-existing");
  }

  /**
   * Bounded regression for getLastByPrefix with an empty prefix.
   *
   * An empty prefix means the whole keyspace: the result is the value at
   * RocksDB's lexicographically last key, or empty when the database has no
   * key. The baseline helper enters its increment loop with index -1 for an
   * empty Bytes prefix, which is an out-of-bounds access; this fixture fails
   * behaviorally (crash/sanitizer report) before the fix and must pass with
   * no invalid read/write after it. Nonempty prefix controls, including
   * trailing-0xff carry, all-0xff carry and an absent prefix, pin the
   * pre-existing behavior.
   *
   * Layout: the nonempty controls are separate leaves so the baseline executes
   * and records them before any crash. Both empty-prefix scenarios (populated
   * and empty DB) share the single final leaf because every empty-prefix call
   * aborts the baseline process; keeping them together preserves a byte-for-
   * byte identical before/after leaf set while the populated scenario still
   * runs and fails on the baseline.
   */
  TEST_CASE("DB getLastByPrefix nonempty prefix controls", "[unit][utils][db][db-last-by-prefix-empty]") {
    SECTION("nonempty prefix with trailing 0xff keeps its own keyspace") {
      ScopedDbDir dir("db-last-trailing-ff");
      DB db{dir.path()};
      const Bytes pfx{0x10, 0xff};
      REQUIRE(db.put(Bytes{0x10, 0xfe, 0x01}, StrConv::stringToBytes("below-adjacent")));
      REQUIRE(db.put(Bytes{0x10, 0xff, 0x01}, StrConv::stringToBytes("trailing-a")));
      REQUIRE(db.put(Bytes{0x10, 0xff, 0x7f}, StrConv::stringToBytes("trailing-m")));
      REQUIRE(db.put(Bytes{0x10, 0xff, 0xff, 0xff}, StrConv::stringToBytes("trailing-max")));
      REQUIRE(db.put(Bytes{0x11, 0x01}, StrConv::stringToBytes("above-adjacent")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("trailing-max"));
    }

    SECTION("all-0xff prefix carries and returns the last value") {
      ScopedDbDir dir("db-last-all-ff");
      DB db{dir.path()};
      const Bytes pfx{0xff, 0xff};
      REQUIRE(db.put(Bytes{0x01}, StrConv::stringToBytes("before")));
      REQUIRE(db.put(Bytes{0xff, 0xfe, 0x01}, StrConv::stringToBytes("near")));
      REQUIRE(db.put(Bytes{0xff, 0xff, 0x01}, StrConv::stringToBytes("all-ff-a")));
      REQUIRE(db.put(Bytes{0xff, 0xff, 0x02}, StrConv::stringToBytes("all-ff-z")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("all-ff-z"));
    }

    SECTION("absent prefix returns empty without reading a neighbor") {
      ScopedDbDir dir("db-last-absent-prefix");
      DB db{dir.path()};
      const Bytes pfx{0x42, 0x42};
      REQUIRE(db.put(Bytes{0x42, 0x41, 0xff}, StrConv::stringToBytes("below")));
      REQUIRE(db.put(Bytes{0x42, 0x43, 0x00}, StrConv::stringToBytes("above")));
      CHECK(db.getLastByPrefix(pfx).empty());
    }
  }

  TEST_CASE("DB getLastByPrefix empty prefix whole keyspace", "[unit][utils][db][db-last-by-prefix-empty]") {
    SECTION("empty prefix returns the last value or empty") {
      // Populated DB: the empty prefix denotes the whole keyspace, so the
      // result is the value at the lexicographically last key. This scenario
      // is placed first so the baseline still reaches and fails it before the
      // process aborts on the empty-prefix increment.
      {
        ScopedDbDir dir("db-last-empty-prefix");
        DB db{dir.path()};
        REQUIRE(db.put(Bytes{0x00, 0x01, 0x02}, StrConv::stringToBytes("first")));
        REQUIRE(db.put(Bytes{0x80}, StrConv::stringToBytes("middle")));
        REQUIRE(db.put(Bytes{0xfe, 0x01}, StrConv::stringToBytes("last")));
        CHECK(db.getLastByPrefix(Bytes{}) == StrConv::stringToBytes("last"));
      }
      // Empty DB: no key exists, so the whole-keyspace result is empty.
      {
        ScopedDbDir dir("db-last-empty-keyspace");
        DB db{dir.path()};
        CHECK(db.getLastByPrefix(Bytes{}).empty());
      }
    }
  }

  /**
   * Isolated single-scenario regression for an empty prefix in an empty database.
   *
   * An empty prefix over a database that holds no key at all must return an
   * empty result. The case lives in its own leaf with a unique tag so the
   * baseline out-of-bounds prefix increment (nextPfx[-1] for an empty Bytes)
   * is observed against an empty isolated DB without depending on the
   * populated-DB fixture above, which aborts the baseline process first.
   */
  TEST_CASE("DB getLastByPrefix empty keyspace", "[unit][utils][db][db-last-by-prefix-empty-keyspace]") {
    ScopedDbDir dir("db-last-empty-keyspace-only");
    DB db{dir.path()};
    CHECK(db.getLastByPrefix(Bytes{}).empty());
  }

  /**
   * Bounded regression for exact specific-key reads.
   *
   * The specific-key overload accepts complete logical keys, not prefixes.
   * Baseline behavior seeks `pfx || key` and accepts every key that starts
   * with it, so a request for `A` also returns `A\0` and `AB`. This oracle
   * fails behaviorally on that baseline and passes only when each unique
   * requested key is matched byte-for-byte. The empty-list all-keys scan is
   * pinned as a positive control: it must keep returning every entry under the
   * prefix in lexicographic order.
   */
  TEST_CASE("DB specific-key getBatch returns only exact requested keys", "[unit][utils][db][db-specific-key-exactness]") {
    const Bytes pfx{0x00, 0x00};
    const Bytes adjacentPfx{0x00, 0x01};

    // Fixed literal keys: A, A-NUL and AB all share the leading A byte.
    const Bytes keyA = StrConv::stringToBytes("A");
    const Bytes keyANul{0x41, 0x00};
    const Bytes keyAB = StrConv::stringToBytes("AB");
    const Bytes keyMissing = StrConv::stringToBytes("Z");
    const Bytes valueA = StrConv::stringToBytes("value-A");
    const Bytes valueANul = StrConv::stringToBytes("value-A-nul");
    const Bytes valueAB = StrConv::stringToBytes("value-AB");
    const Bytes valueAdjacent = StrConv::stringToBytes("value-adjacent-A");

    ScopedDbDir dir("db-specific-key-exactness");
    DB db{dir.path()};

    DBBatch puts;
    puts.push_back(keyA, valueA, pfx);
    puts.push_back(keyANul, valueANul, pfx);
    puts.push_back(keyAB, valueAB, pfx);
    // Adjacent-prefix control: the same logical key under a different prefix.
    puts.push_back(DBEntry(withPrefix(adjacentPfx, keyA), valueAdjacent));
    REQUIRE(db.putBatch(puts));

    SECTION("single requested key A is exact") {
      const std::vector<DBEntry> got = db.getBatch(pfx, {keyA});
      // Baseline prefix matching returns A, A-NUL and AB here.
      REQUIRE(got.size() == 1);
      CHECK(got[0].key == keyA);
      CHECK(got[0].value == valueA);
    }

    SECTION("duplicate requested A is returned once") {
      const std::vector<DBEntry> got = db.getBatch(pfx, {keyA, keyA, keyA});
      REQUIRE(got.size() == 1);
      CHECK(got[0].key == keyA);
      CHECK(got[0].value == valueA);
    }

    SECTION("missing key contributes nothing") {
      const std::vector<DBEntry> got = db.getBatch(pfx, {keyA, keyMissing});
      REQUIRE(got.size() == 1);
      CHECK(got[0].key == keyA);
      CHECK(got[0].value == valueA);
    }

    SECTION("multiple exact requested keys exclude extension keys") {
      const std::vector<DBEntry> got = db.getBatch(pfx, {keyA, keyAB});
      REQUIRE(got.size() == 2);
      std::map<Bytes, Bytes> byKey;
      for (const DBEntry& entry : got) byKey[entry.key] = entry.value;
      CHECK(byKey.size() == got.size());
      CHECK(byKey.count(keyA) == 1);
      CHECK(byKey[keyA] == valueA);
      CHECK(byKey.count(keyAB) == 1);
      CHECK(byKey[keyAB] == valueAB);
      CHECK(byKey.count(keyANul) == 0);
    }

    SECTION("adjacent prefix key is not returned") {
      const std::vector<DBEntry> got = db.getBatch(pfx, {keyA});
      REQUIRE(got.size() == 1);
      CHECK(got[0].value == valueA);
      const std::vector<DBEntry> adjacent = db.getBatch(adjacentPfx, {keyA});
      REQUIRE(adjacent.size() == 1);
      CHECK(adjacent[0].key == keyA);
      CHECK(adjacent[0].value == valueAdjacent);
    }

    SECTION("all-keys scan keeps lexicographic order") {
      const std::vector<DBEntry> all = db.getBatch(pfx);
      REQUIRE(all.size() == 3);
      CHECK(all[0].key == keyA);
      CHECK(all[1].key == keyANul);
      CHECK(all[2].key == keyAB);
      CHECK(all[0].value == valueA);
      CHECK(all[1].value == valueANul);
      CHECK(all[2].value == valueAB);
    }

    SECTION("specific-key iterator failure is propagated") {
      bool threw = false;
      std::string message;
      {
        DB::StatusInjection injection(
          db, "getBatch specific-key scan", rocksdb::Status::IOError("injected-specific-key-error")
        );
        try {
          (void)db.getBatch(pfx, {keyA});
        } catch (const std::exception& ex) {
          threw = true;
          message = ex.what();
        }
      }
      CHECK(threw);
      CHECK(message.find("getBatch specific-key scan") != std::string::npos);
      CHECK(message.find("injected-specific-key-error") != std::string::npos);
    }
  }

  /**
   * Bounded negative oracle for exact specific-key reads.
   *
   * The exactness guard (it->key() != fullKeySlice) is only reachable when an
   * absent requested key seeks onto a longer stored extension. The fixture
   * stores A (0x41), A-NUL (0x41 0x00) and AB (0x41 0x42) under the same
   * prefix, so requesting AA (0x41 0x41) or 0x41 0x01 lands Seek on AB. The
   * request must be rejected instead of returning AB as if it were an exact
   * match. Baseline prefix matching already fails the mixed request below
   * because it over-returns A's extensions; the extension-only requests
   * additionally pin the equality-rejection branch itself, so deleting that
   * guard cannot pass this case.
   */
  TEST_CASE("DB specific-key getBatch rejects longer extension at seek landing", "[unit][utils][db][db-specific-key-exactness-extension-reject]") {
    const Bytes pfx{0x00, 0x00};
    const Bytes adjacentPfx{0x00, 0x01};

    // Fixed literal keys: A, A-NUL and AB all share the leading A byte.
    const Bytes keyA = StrConv::stringToBytes("A");
    const Bytes keyANul{0x41, 0x00};
    const Bytes keyAB = StrConv::stringToBytes("AB");
    // Both sort after A-NUL and before AB, so Seek lands on AB.
    const Bytes keyAA{0x41, 0x41};
    const Bytes keyA01{0x41, 0x01};
    const Bytes valueA = StrConv::stringToBytes("value-A");
    const Bytes valueANul = StrConv::stringToBytes("value-A-nul");
    const Bytes valueAB = StrConv::stringToBytes("value-AB");

    ScopedDbDir dir("db-specific-key-extension-reject");
    DB db{dir.path()};

    DBBatch puts;
    puts.push_back(keyA, valueA, pfx);
    puts.push_back(keyANul, valueANul, pfx);
    puts.push_back(keyAB, valueAB, pfx);
    // Adjacent-prefix control: the same logical key under a different prefix.
    puts.push_back(DBEntry(withPrefix(adjacentPfx, keyA), StrConv::stringToBytes("value-adjacent-A")));
    REQUIRE(db.putBatch(puts));

    // Seek(pfx || AA) lands on pfx || AB, which is a longer extension, not an
    // exact match for AA.
    CHECK(db.getBatch(pfx, {keyAA}).empty());
    // Seek(pfx || 0x41 0x01) also lands on pfx || AB; it must be rejected too.
    CHECK(db.getBatch(pfx, {keyA01}).empty());
    // Mixing an existing exact key with an absent extension returns only A.
    const std::vector<DBEntry> mixed = db.getBatch(pfx, {keyA, keyAA});
    REQUIRE(mixed.size() == 1);
    CHECK(mixed[0].key == keyA);
    CHECK(mixed[0].value == valueA);
  }

  /**
   * Bounded regression for the exact successor key of a prefix.
   *
   * SeekForPrev is inclusive: when the exact successor(prefix) key exists the
   * baseline helper lands on it, rejects it with the prefix check and returns
   * empty without stepping back, even though keys under the prefix exist. The
   * first section stores prefix||0x01 plus the exact successor(prefix) and
   * requires the last matching value. Control sections pin absent prefix,
   * trailing-0xff carry, all-0xff carry, empty prefix and iterator-status
   * propagation.
   *
   * The single unique tag lets this socket-free unit regression run in
   * parallel.
   */
  TEST_CASE("DB opened as existing writes nothing into a directory without a database", "[unit][utils][db][db-empty-directory]") {
    // Loading an empty snapshot directory left database files in it.
    for (const auto mode : {DB::OpenMode::OpenExisting, DB::OpenMode::ReadOnly}) {
      ScopedDbDir dir("db-empty-directory");
      std::filesystem::create_directories(dir.path());
      REQUIRE(std::filesystem::is_empty(dir.path()));
      CHECK_THROWS_WITH(DB(dir.path(), mode), Catch::Matchers::ContainsSubstring("directory holds no database"));
      CHECK(std::filesystem::is_empty(dir.path()));
      std::filesystem::create_directory(dir.path() / "leftover");
      CHECK_THROWS(DB(dir.path(), mode));
      CHECK(std::distance(std::filesystem::directory_iterator(dir.path()), {}) == 1);
    }
    // A real database still opens in both modes, and the default constructor
    // still creates one in an empty directory.
    ScopedDbDir dir("db-empty-directory-default");
    std::filesystem::create_directories(dir.path());
    {
      DB db{dir.path()};
      REQUIRE(db.put(std::string("key"), std::string("value")));
    }
    for (const auto mode : {DB::OpenMode::OpenExisting, DB::OpenMode::ReadOnly}) {
      DB db(dir.path(), mode);
      CHECK(StrConv::bytesToString(db.get(std::string("key"))) == "value");
    }
  }

  TEST_CASE("DB getLastByPrefix excludes exact successor key", "[unit][utils][db][db-last-by-prefix-successor]") {
    SECTION("exact successor key is excluded and last prefix value returned") {
      ScopedDbDir dir("db-last-successor");
      DB db{dir.path()};
      const Bytes pfx{0x30, 0x40};
      const Bytes successor{0x30, 0x41}; // prefix incremented by one
      REQUIRE(db.put(withPrefix(pfx, Bytes{0x01}), StrConv::stringToBytes("prefix-last")));
      REQUIRE(db.put(successor, StrConv::stringToBytes("successor-value")));
      // Baseline SeekForPrev(successor) is inclusive and lands on the exact
      // successor key, so it returns empty instead of prefix-last.
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("prefix-last"));
    }

    SECTION("greatest key under prefix wins with several prefix keys") {
      ScopedDbDir dir("db-last-successor-multi");
      DB db{dir.path()};
      const Bytes pfx{0x30, 0x40};
      const Bytes successor{0x30, 0x41};
      REQUIRE(db.put(withPrefix(pfx, Bytes{0x01}), StrConv::stringToBytes("prefix-01")));
      REQUIRE(db.put(withPrefix(pfx, Bytes{0x7f}), StrConv::stringToBytes("prefix-7f")));
      REQUIRE(db.put(successor, StrConv::stringToBytes("successor-value")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("prefix-7f"));
    }

    SECTION("trailing 0xff successor is excluded across the carry boundary") {
      ScopedDbDir dir("db-last-successor-carry");
      DB db{dir.path()};
      const Bytes pfx{0x10, 0xff};
      const Bytes successor{0x11, 0x00};
      REQUIRE(db.put(withPrefix(pfx, Bytes{0x01}), StrConv::stringToBytes("trailing-01")));
      REQUIRE(db.put(successor, StrConv::stringToBytes("successor-value")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("trailing-01"));
    }

    SECTION("trailing 0xff prefix with both keys right after its range") {
      ScopedDbDir dir("db-last-successor-carry-short");
      DB db{dir.path()};
      REQUIRE(db.put(withPrefix(Bytes{0x10, 0xff}, Bytes{0x01}), StrConv::stringToBytes("inside-01")));
      REQUIRE(db.put(withPrefix(Bytes{0x10, 0xff}, Bytes{0xff, 0xff}), StrConv::stringToBytes("inside-ff")));
      REQUIRE(db.put(Bytes{0x11}, StrConv::stringToBytes("after-short")));
      REQUIRE(db.put(Bytes{0x11, 0x00}, StrConv::stringToBytes("after-long")));
      REQUIRE(db.put(Bytes{0x11, 0x00, 0x00}, StrConv::stringToBytes("after-longer")));
      CHECK(db.getLastByPrefix(Bytes{0x10, 0xff}) == StrConv::stringToBytes("inside-ff"));
      CHECK(db.getLastByPrefix(Bytes{0x10, 0xff, 0xff}) == StrConv::stringToBytes("inside-ff"));
      CHECK(db.getLastByPrefix(Bytes{0x10}) == StrConv::stringToBytes("inside-ff"));
      CHECK(db.getLastByPrefix(Bytes{0x11}) == StrConv::stringToBytes("after-longer"));
      CHECK(db.getLastByPrefix(Bytes{0x0f, 0xff}).empty());
      CHECK(db.getLastByPrefix(Bytes{0x12, 0xff}).empty());
    }

    SECTION("absent prefix returns empty without reading a neighbor") {
      ScopedDbDir dir("db-last-successor-absent");
      DB db{dir.path()};
      const Bytes pfx{0x42, 0x42};
      REQUIRE(db.put(Bytes{0x42, 0x41, 0xff}, StrConv::stringToBytes("below")));
      REQUIRE(db.put(Bytes{0x42, 0x43, 0x00}, StrConv::stringToBytes("above")));
      CHECK(db.getLastByPrefix(pfx).empty());
    }

    SECTION("trailing 0xff prefix keeps its own keyspace") {
      ScopedDbDir dir("db-last-successor-trailing-ff");
      DB db{dir.path()};
      const Bytes pfx{0x10, 0xff};
      REQUIRE(db.put(Bytes{0x10, 0xfe, 0x01}, StrConv::stringToBytes("below-adjacent")));
      REQUIRE(db.put(Bytes{0x10, 0xff, 0x01}, StrConv::stringToBytes("trailing-a")));
      REQUIRE(db.put(Bytes{0x10, 0xff, 0xff, 0xff}, StrConv::stringToBytes("trailing-max")));
      REQUIRE(db.put(Bytes{0x11, 0x01}, StrConv::stringToBytes("above-adjacent")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("trailing-max"));
    }

    SECTION("all-0xff prefix carries and returns the last value") {
      ScopedDbDir dir("db-last-successor-all-ff");
      DB db{dir.path()};
      const Bytes pfx{0xff, 0xff};
      REQUIRE(db.put(Bytes{0x01}, StrConv::stringToBytes("before")));
      REQUIRE(db.put(Bytes{0xff, 0xfe, 0x01}, StrConv::stringToBytes("near")));
      REQUIRE(db.put(Bytes{0xff, 0xff, 0x01}, StrConv::stringToBytes("all-ff-a")));
      REQUIRE(db.put(Bytes{0xff, 0xff, 0x02}, StrConv::stringToBytes("all-ff-z")));
      CHECK(db.getLastByPrefix(pfx) == StrConv::stringToBytes("all-ff-z"));
    }

    SECTION("empty prefix denotes the whole keyspace") {
      ScopedDbDir dir("db-last-successor-empty-prefix");
      DB db{dir.path()};
      REQUIRE(db.put(Bytes{0x00, 0x01, 0x02}, StrConv::stringToBytes("first")));
      REQUIRE(db.put(Bytes{0xfe, 0x01}, StrConv::stringToBytes("last")));
      CHECK(db.getLastByPrefix(Bytes{}) == StrConv::stringToBytes("last"));
    }

    SECTION("iterator status is propagated with operation and path context") {
      ScopedDbDir dir("db-last-successor-status");
      DB db{dir.path()};
      const Bytes pfx{0x30, 0x40};
      REQUIRE(db.put(withPrefix(pfx, Bytes{0x01}), StrConv::stringToBytes("prefix-last")));
      REQUIRE(db.put(Bytes{0x30, 0x41}, StrConv::stringToBytes("successor-value")));
      bool threw = false;
      std::string message;
      {
        DB::StatusInjection injection(
          db, "getLastByPrefix seek", rocksdb::Status::IOError("injected-last-prefix-error")
        );
        try {
          (void)db.getLastByPrefix(pfx);
        } catch (const std::exception& ex) {
          threw = true;
          message = ex.what();
        }
      }
      CHECK(threw);
      CHECK(message.find("getLastByPrefix seek") != std::string::npos);
      CHECK(message.find(dir.path().string()) != std::string::npos);
      CHECK(message.find("injected-last-prefix-error") != std::string::npos);
    }
  }
}
