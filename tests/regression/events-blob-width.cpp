/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "utils/eventsdb.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace TEventsBlobWidth {

namespace fs = std::filesystem;

/// Unique scratch directory. EventsDB appends "events.db3" to the string form
/// of the path it is given, so `prefix()` is a directory name without a
/// trailing separator and `dbFile()` mirrors the exact file it opens.
class TempDir {
 public:
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    root_ = fs::temp_directory_path() /
      ("bdk-eventsdb-blobwidth-" + std::to_string(stamp) + "-" + std::to_string(nextId()++));
    std::error_code ec;
    fs::remove_all(root_, ec);
    fs::create_directories(root_);
  }

  ~TempDir() {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  fs::path prefix() const { return root_ / "db"; }
  std::string dbFile() const { return prefix().string() + "events.db3"; }

 private:
  static std::uint64_t& nextId() {
    static std::uint64_t id = 0;
    return id;
  }

  fs::path root_;
};

Address makeAddress(Byte seed) {
  Address address;
  std::fill(address.begin(), address.end(), seed);
  return address;
}

Hash makeHash(Byte seed) {
  Hash hash;
  std::fill(hash.begin(), hash.end(), seed);
  return hash;
}

/// Build a valid event. `seed` keeps address, hashes and topics distinct.
Event makeEvent(std::uint64_t blockIndex, Byte seed, std::size_t topicCount, Bytes data) {
  std::vector<Hash> topics;
  topics.reserve(topicCount);

  for (std::size_t i = 0; i < topicCount; ++i) {
    topics.push_back(makeHash(static_cast<Byte>(seed + 1 + i)));
  }

  return Event(0, makeHash(static_cast<Byte>(seed + 40)), 0,
               makeHash(static_cast<Byte>(seed + 20)), blockIndex,
               makeAddress(seed), std::move(data), std::move(topics), false);
}

TEST_CASE("Event reads wait for a concurrent writer to release the index",
          "[regression][event-index-read-contention]") {
  using namespace std::chrono_literals;
  TempDir dir;
  EventsDB events(dir.prefix());
  const auto event = makeEvent(7, 0x21, 2, Bytes{0x01, 0x02, 0x03});
  const Hash blockHash = event.getBlockHash();
  {
    EventsDB::BlockWriter writer(events, 7);
    writer.putEvent(event);
    writer.commit(&blockHash);
  }

  // Exercise a read during the exclusive phase of SQLite's regular journal
  // mode. The prior event and trace marker must both be visible afterward.
  SQLite::Database connection(dir.dbFile(), SQLite::OPEN_READWRITE);
  connection.exec("BEGIN EXCLUSIVE");
  std::promise<void> started;
  auto startedReading = started.get_future();
  auto pending = std::async(std::launch::async, [&] {
    started.set_value();
    return events.getEvents({.blockHash = blockHash, .txIndex = 0}, 10);
  });
  startedReading.wait();
  const auto resultWhileLocked = pending.wait_for(150ms);
  connection.exec("COMMIT");
  CHECK(resultWhileLocked == std::future_status::timeout);

  std::vector<Event> rows;
  try {
    rows = pending.get();
  } catch (const SQLite::Exception& error) {
    FAIL("EventsDB::getEvents returned SQLite error " << error.getErrorCode()
         << '/' << error.getExtendedErrorCode() << ": " << error.what());
  }
  REQUIRE(rows.size() == 1);
  const auto& row = rows.front();
  CHECK(row.getAddress() == event.getAddress());
  CHECK(row.getLogIndex() == 0);
  CHECK(row.getBlockIndex() == 7);
  CHECK(row.getBlockHash() == blockHash);
  CHECK(row.getTxIndex() == 0);
  CHECK(row.getTxHash() == event.getTxHash());
  CHECK(row.getData() == event.getData());
  CHECK(row.getTopics() == event.getTopics());
  CHECK(events.hasAppliedTraceBlock(7, blockHash.asBytes()));
}

/// Store one valid row, corrupt it through a direct SQLite connection, and
/// require a controlled rejection that names the offending rowid and column
/// instead of copying the malformed blob. The message assertions guard the
/// diagnostic context, not just the exception type.
void requireMalformedRowRejected(
  const std::string& updateSql, int64_t expectedRowId, const std::string& expectedColumn
) {
  TempDir dir;
  EventsDB db(dir.prefix());
  db.putEvent(makeEvent(1, 0x21, 1, Bytes{0x01, 0x02, 0x03}));

  {
    SQLite::Database raw(dir.dbFile(), SQLite::OPEN_READWRITE);
    raw.exec(updateSql);
  }

  EventsDB::Filters filters;
  std::string message;
  try {
    db.getEvents(filters, 10);
  } catch (const std::runtime_error& error) {
    message = error.what();
  }

  REQUIRE_FALSE(message.empty());
  REQUIRE(message.find("rowid " + std::to_string(expectedRowId)) != std::string::npos);
  REQUIRE(message.find(expectedColumn) != std::string::npos);
}

/// Update `topic_<index>` to a blob of `width` bytes, keeping the preceding
/// topic columns non-null so the row is contiguous but width-malformed.
std::string corruptTopicSql(int index, int width) {
  std::string sql = "UPDATE events SET ";
  for (int i = 1; i < index; ++i) {
    sql += "topic_" + std::to_string(i) + " = zeroblob(32), ";
  }
  sql += "topic_" + std::to_string(index) + " = zeroblob(" + std::to_string(width) +
         ") WHERE rowid = 1";
  return sql;
}

TEST_CASE("EventsDB rejects malformed event blob widths before copying",
          "[regression-events-blob-width]") {
  SECTION("valid rows with 0-4 contiguous topics round-trip and filter byte-for-byte") {
    TempDir dir;
    EventsDB db(dir.prefix());

    const std::vector<Bytes> payloads = {
      Bytes{},
      Bytes{0x00},
      Bytes{0xDE, 0xAD, 0xBE, 0xEF},
      Bytes(300, 0xA5),
      Bytes{0xFF}
    };

    std::vector<Event> expected;
    expected.reserve(payloads.size());

    for (std::size_t i = 0; i < payloads.size(); ++i) {
      expected.push_back(makeEvent(
        static_cast<std::uint64_t>(i + 1), static_cast<Byte>(0x10 + i), i, payloads[i]));
      db.putEvent(expected.back());
    }

    EventsDB::Filters all;
    const auto got = db.getEvents(all, 10);
    REQUIRE(got.size() == expected.size());

    for (std::size_t i = 0; i < expected.size(); ++i) {
      INFO("event index " << i);
      REQUIRE(got[i].getBlockIndex() == expected[i].getBlockIndex());
      REQUIRE(got[i].getTxIndex() == expected[i].getTxIndex());
      REQUIRE(got[i].getLogIndex() == 0);
      REQUIRE(got[i].getAddress() == expected[i].getAddress());
      REQUIRE(got[i].getBlockHash() == expected[i].getBlockHash());
      REQUIRE(got[i].getTxHash() == expected[i].getTxHash());
      REQUIRE(got[i].getData() == expected[i].getData());
      REQUIRE(got[i].getTopics() == expected[i].getTopics());
      REQUIRE(got[i].getTopics().size() == i);
    }

    EventsDB::Filters range;
    range.fromBlock = 2;
    range.toBlock = 4;
    const auto ranged = db.getEvents(range, 10);
    REQUIRE(ranged.size() == 3);
    for (std::size_t i = 0; i < ranged.size(); ++i) {
      REQUIRE(ranged[i].getBlockIndex() == static_cast<std::uint64_t>(i + 2));
    }

    EventsDB::Filters byAddress;
    byAddress.address = expected[2].getAddress();
    const auto byAddr = db.getEvents(byAddress, 10);
    REQUIRE(byAddr.size() == 1);
    REQUIRE(byAddr[0].getBlockIndex() == 3);
    REQUIRE(byAddr[0].getData() == payloads[2]);
    REQUIRE(byAddr[0].getTopics() == expected[2].getTopics());

    EventsDB::Filters byTopic;
    byTopic.topics = {{expected[3].getTopics()[0]}};
    const auto byTop = db.getEvents(byTopic, 10);
    REQUIRE(byTop.size() == 1);
    REQUIRE(byTop[0].getBlockIndex() == 4);
    REQUIRE(byTop[0].getTopics() == expected[3].getTopics());

    // topic_1..3 filters: only the 4-topic event in block 5 has them.
    EventsDB::Filters byTopic1;
    byTopic1.topics.resize(2);
    byTopic1.topics[1] = {expected[4].getTopics()[1]};
    const auto byTop1 = db.getEvents(byTopic1, 10);
    REQUIRE(byTop1.size() == 1);
    REQUIRE(byTop1[0].getBlockIndex() == 5);

    EventsDB::Filters byTopic2;
    byTopic2.topics.resize(3);
    byTopic2.topics[2] = {expected[4].getTopics()[2]};
    const auto byTop2 = db.getEvents(byTopic2, 10);
    REQUIRE(byTop2.size() == 1);
    REQUIRE(byTop2[0].getBlockIndex() == 5);

    EventsDB::Filters byTopic3;
    byTopic3.topics.resize(4);
    byTopic3.topics[3] = {expected[4].getTopics()[3]};
    const auto byTop3 = db.getEvents(byTopic3, 10);
    REQUIRE(byTop3.size() == 1);
    REQUIRE(byTop3[0].getBlockIndex() == 5);

    EventsDB::Filters limited;
    const auto limitedEvents = db.getEvents(limited, 2);
    REQUIRE(limitedEvents.size() == 2);
    REQUIRE(limitedEvents[0].getBlockIndex() == 1);
    REQUIRE(limitedEvents[1].getBlockIndex() == 2);
  }

  SECTION("RPC log presentation of a valid 4-topic event is unchanged") {
    TempDir dir;
    EventsDB db(dir.prefix());

    const std::vector<Hash> topics = {
      makeHash(0x61), makeHash(0x62), makeHash(0x63), makeHash(0x64)};
    const Event expected(0, makeHash(0x65), 0, makeHash(0x66), 9,
                         makeAddress(0x60), Bytes{0xDE, 0xAD, 0xBE, 0xEF},
                         topics, false);
    db.putEvent(expected);

    EventsDB::Filters filters;
    filters.fromBlock = 9;
    filters.toBlock = 9;
    const auto got = db.getEvents(filters, 10);
    REQUIRE(got.size() == 1);

    const auto rpc = got[0].serializeForRPC();
    REQUIRE(got[0].serializeForRPC() == expected.serializeForRPC());
    REQUIRE(rpc["address"] == Address::checksum(expected.getAddress()));
    REQUIRE(rpc["blockHash"] == expected.getBlockHash().hex(true).get());
    REQUIRE(rpc["transactionHash"] == expected.getTxHash().hex(true).get());
    REQUIRE(rpc["topics"].size() == 4);
    REQUIRE(rpc["removed"] == false);
  }

  SECTION("event_index, tx_index and multiple events per block are preserved") {
    TempDir dir;
    EventsDB db(dir.prefix());

    const Hash blockHash = makeHash(0x77);
    const Event first(0, makeHash(0x78), 0, blockHash, 7, makeAddress(0x41),
                      Bytes{0xAA}, {makeHash(0x81), makeHash(0x82)}, false);
    const Event second(0, makeHash(0x79), 3, blockHash, 7, makeAddress(0x42),
                       Bytes{0xBB}, {makeHash(0x91)}, false);
    db.putEvent(first);
    db.putEvent(second);

    EventsDB::Filters range;
    range.fromBlock = 7;
    range.toBlock = 7;
    const auto got = db.getEvents(range, 10);
    REQUIRE(got.size() == 2);
    REQUIRE(got[0].getLogIndex() == 0);
    REQUIRE(got[1].getLogIndex() == 1);
    REQUIRE(got[0].getTxIndex() == 0);
    REQUIRE(got[1].getTxIndex() == 3);
    REQUIRE(got[0].getData() == first.getData());
    REQUIRE(got[1].getData() == second.getData());
    REQUIRE(got[0].getTopics() == first.getTopics());
    REQUIRE(got[1].getTopics() == second.getTopics());

    EventsDB::Filters byBlockHash;
    byBlockHash.blockHash = blockHash;
    const auto byHash = db.getEvents(byBlockHash, 10);
    REQUIRE(byHash.size() == 2);
    REQUIRE(byHash[0].getBlockHash() == blockHash);
    REQUIRE(byHash[1].getBlockHash() == blockHash);

    EventsDB::Filters byTxIndex;
    byTxIndex.txIndex = 3;
    const auto byTx = db.getEvents(byTxIndex, 10);
    REQUIRE(byTx.size() == 1);
    REQUIRE(byTx[0].getTxIndex() == 3);
    REQUIRE(byTx[0].getData() == second.getData());

    EventsDB::Filters byTopic1;
    byTopic1.topics.resize(2);
    byTopic1.topics[1] = {makeHash(0x82)};
    const auto byTop1 = db.getEvents(byTopic1, 10);
    REQUIRE(byTop1.size() == 1);
    REQUIRE(byTop1[0].getData() == first.getData());

    EventsDB::Filters byTopic0;
    byTopic0.topics = {{makeHash(0x91)}};
    const auto byTop0 = db.getEvents(byTopic0, 10);
    REQUIRE(byTop0.size() == 1);
    REQUIRE(byTop0[0].getData() == second.getData());
  }

  SECTION("short address blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET address = zeroblob(19) WHERE rowid = 1", 1, "address");
  }

  SECTION("long address blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET address = zeroblob(21) WHERE rowid = 1", 1, "address");
  }

  SECTION("short block hash blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET block_hash = zeroblob(31) WHERE rowid = 1", 1, "block_hash");
  }

  SECTION("long block hash blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET block_hash = zeroblob(33) WHERE rowid = 1", 1, "block_hash");
  }

  SECTION("short transaction hash blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET tx_hash = zeroblob(31) WHERE rowid = 1", 1, "tx_hash");
  }

  SECTION("long transaction hash blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET tx_hash = zeroblob(33) WHERE rowid = 1", 1, "tx_hash");
  }

  SECTION("short non-null topic blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET topic_0 = zeroblob(31) WHERE rowid = 1", 1, "topic_0");
  }

  SECTION("long non-null topic blob is rejected before copying") {
    requireMalformedRowRejected("UPDATE events SET topic_0 = zeroblob(33) WHERE rowid = 1", 1, "topic_0");
  }

  SECTION("short and long topic_1..3 blobs are rejected with rowid and column context") {
    for (int index = 1; index <= 3; ++index) {
      for (const int width : {31, 33}) {
        INFO("topic_" << index << " width " << width);
        requireMalformedRowRejected(
          corruptTopicSql(index, width), 1, "topic_" + std::to_string(index));
      }
    }
  }

  SECTION("non-null topic after a null topic is rejected") {
    for (const int width : {31, 32, 33}) {
      INFO("topic_1 width " << width << " after null topic_0");
      requireMalformedRowRejected(
        "UPDATE events SET topic_0 = NULL, topic_1 = zeroblob(" + std::to_string(width) +
          ") WHERE rowid = 1",
        1, "topic_1");
    }
    // topic_0 and topic_1 are both null, so topic_2 is the first non-null
    // topic after a hole and must be reported as the offending column.
    requireMalformedRowRejected(
      "UPDATE events SET topic_0 = NULL, topic_1 = NULL, topic_2 = zeroblob(31)"
      " WHERE rowid = 1",
      1, "topic_2");
  }

  SECTION("NULL fixed-width columns are rejected with rowid and column context") {
    requireMalformedRowRejected("UPDATE events SET address = NULL WHERE rowid = 1", 1, "address");
    requireMalformedRowRejected("UPDATE events SET block_hash = NULL WHERE rowid = 1", 1, "block_hash");
    requireMalformedRowRejected("UPDATE events SET tx_hash = NULL WHERE rowid = 1", 1, "tx_hash");
  }

  SECTION("malformed row after a valid row returns no partial event vector") {
    TempDir dir;
    EventsDB db(dir.prefix());
    db.putEvent(makeEvent(1, 0x31, 0, Bytes{0x01}));
    db.putEvent(makeEvent(2, 0x32, 0, Bytes{0x02}));

    {
      SQLite::Database raw(dir.dbFile(), SQLite::OPEN_READWRITE);
      raw.exec("UPDATE events SET tx_hash = zeroblob(31) WHERE rowid = 2");
    }

    EventsDB::Filters filters;
    std::string message;
    try {
      db.getEvents(filters, 10);
    } catch (const std::runtime_error& error) {
      message = error.what();
    }
    REQUIRE_FALSE(message.empty());
    REQUIRE(message.find("rowid 2") != std::string::npos);
    REQUIRE(message.find("tx_hash") != std::string::npos);

    // A repaired row is readable again, so the rejected read left no partial
    // or poisoned state behind.
    {
      SQLite::Database raw(dir.dbFile(), SQLite::OPEN_READWRITE);
      raw.exec("UPDATE events SET tx_hash = zeroblob(32) WHERE rowid = 2");
    }

    const auto repaired = db.getEvents(filters, 10);
    REQUIRE(repaired.size() == 2);
    REQUIRE(repaired[0].getBlockIndex() == 1);
    REQUIRE(repaired[1].getBlockIndex() == 2);
  }
}

} // namespace TEventsBlobWidth
