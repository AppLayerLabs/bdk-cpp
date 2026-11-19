#include "eventsdb.h"
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace {

template<typename T>
T blobTo(const void *data) {
  T target;
  std::memcpy(target.data(), data, target.size());
  return target;
}

Bytes blobToBytes(const void *data, const size_t size) {
  return Bytes(reinterpret_cast<const Byte*>(data), reinterpret_cast<const Byte*>(data) + size);
}

/**
 * Reject a persisted event row whose fixed-width column does not have the
 * exact width required by its in-memory type. The error carries the SQLite
 * rowid and column name so a corrupt local row can be located without
 * decoding it. This is a controlled rejection, never a sanitizer crash.
 */
[[noreturn]] void throwMalformedEventColumn(
  const int64_t rowId, const std::string_view column, const size_t expected, const size_t actual
) {
  std::ostringstream message;
  message << "EventsDB: malformed event rowid " << rowId << " column '" << column
          << "': expected " << expected << " bytes but found " << actual;
  throw std::runtime_error(message.str());
}

/**
 * Reject a non-null topic that follows an already-null topic. Topics are
 * persisted contiguously from topic_0, so a hole followed by data means the
 * row is malformed and must not be published with silently truncated topics.
 */
[[noreturn]] void throwNonContiguousTopic(
  const int64_t rowId, const std::string& column, const size_t actual
) {
  std::ostringstream message;
  message << "EventsDB: malformed event rowid " << rowId << " column '" << column
          << "': non-null topic after null topic (" << actual << " bytes)";
  throw std::runtime_error(message.str());
}

/// Require an exactly sized non-null blob before any fixed-size copy.
void requireColumnWidth(
  const SQLite::Column& column, const size_t expected, const std::string_view name, const int64_t rowId
) {
  const size_t actual = column.isNull() ? 0 : static_cast<size_t>(column.getBytes());
  if (actual != expected) throwMalformedEventColumn(rowId, name, expected, actual);
}

std::vector<Hash> blobToTopics(const void *data, const size_t size) {
  std::vector<Hash> topics;

  const Byte *start = reinterpret_cast<const Byte*>(data);
  const Byte *end = start + size;

  while (start < end) {
    topics.emplace_back(blobTo<Hash>(start));
    start += 32;
  }

  return topics;
}

int64_t getLogIndex(const SQLite::Database& db, int64_t blockNumber) {
  SQLite::Statement statement(db, "SELECT MAX(event_index), COUNT() FROM events WHERE block_number = ?");
  statement.bind(1, blockNumber);

  int64_t logIndex = 0;
  
  if (statement.executeStep()) {
    logIndex = (statement.getColumn(1).getUInt() > 0) ? (statement.getColumn(0).getUInt() + 1) : 0;
  }

  return logIndex;
}

SQLite::Database makeDatabase(const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) {
    std::filesystem::create_directories(path);
  }

  // BlockWriter uses a separate connection. Give the main connection the same
  // bounded busy wait so a reader can outlast a temporary SQLite write lock
  // instead of failing an otherwise valid event lookup with SQLITE_BUSY.
  return SQLite::Database(std::string(path) + "events.db3", SQLite::OPEN_READWRITE|SQLite::OPEN_CREATE, 5'000);
}

void insertEvent(SQLite::Database& db, const Event& event, int64_t index) {
  SQLite::Statement query(db, "INSERT INTO events VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");

  query.bind(1, event.getAddress().data(), event.getAddress().size());
  query.bind(2, index);
  query.bind(3, static_cast<int64_t>(event.getBlockIndex()));
  query.bind(4, event.getBlockHash().data(), event.getBlockHash().size());
  query.bind(5, static_cast<int64_t>(event.getTxIndex()));
  query.bind(6, event.getTxHash().data(), event.getTxHash().size());
  query.bind(7, event.getData().data(), event.getData().size());

  const auto& topics = event.getTopics();

  for (int i = 0; i < 4; i++) {
    if (i >= topics.size()) {
      query.bind(8 + i); // binds null
    } else {
      query.bind(8 + i, topics[i].data(), topics[i].size());
    }
  }

  if (query.exec() != 1) {
    throw std::runtime_error("Event insert did not write a row");
  }
}

} // namespace

EventsDB::EventsDB(const std::filesystem::path& path) : db_(makeDatabase(path)) {
  std::string_view createEventsStatement =
    "CREATE TABLE IF NOT EXISTS events ("
    " address BLOB,"
    " event_index INTEGER,"
    " block_number INTEGER,"
    " block_hash BLOB,"
    " tx_index INTEGER,"
    " tx_hash BLOB,"
    " data BLOB,"
    " topic_0 BLOB,"
    " topic_1 BLOB,"
    " topic_2 BLOB,"
    " topic_3 BLOB)";

  db_.exec(createEventsStatement.data());
  db_.exec("CREATE INDEX IF NOT EXISTS block_number_index ON events (block_number)");
  db_.exec("CREATE INDEX IF NOT EXISTS block_hash_index ON events (block_hash)");
  db_.exec("CREATE INDEX IF NOT EXISTS address_index ON events (address)");
  db_.exec("CREATE INDEX IF NOT EXISTS tx_index_index ON events (tx_index)");
  db_.exec("CREATE INDEX IF NOT EXISTS topic_0_index ON events (topic_0)");
  db_.exec("CREATE INDEX IF NOT EXISTS topic_1_index ON events (topic_1)");
  db_.exec("CREATE INDEX IF NOT EXISTS topic_2_index ON events (topic_2)");
  db_.exec("CREATE INDEX IF NOT EXISTS topic_3_index ON events (topic_3)");
  db_.exec("CREATE TABLE IF NOT EXISTS applied_trace_blocks ("
           " block_number INTEGER PRIMARY KEY, block_hash BLOB NOT NULL)");
}

void EventsDB::putEvent(const Event& event) {
  insertEvent(db_, event, getLogIndex(db_, event.getBlockIndex()));
}

EventsDB::BlockWriter::BlockWriter(const EventsDB& events, int64_t height)
  : db_(events.db_.getFilename(), SQLite::OPEN_READWRITE, 5'000), height_(height) {
  // Closing this dedicated connection rolls back an uncommitted transaction
  // in SQLite itself, without constructing an exception during unwinding.
  db_.exec("BEGIN IMMEDIATE");
  SQLite::Statement remove(db_, "DELETE FROM events WHERE block_number = ?");
  remove.bind(1, height_);
  remove.exec();
}

void EventsDB::BlockWriter::putEvent(const Event& event) {
  if (committed_) throw std::logic_error("Block events are already committed");
  if (event.getBlockIndex() != static_cast<uint64_t>(height_)) {
    throw std::logic_error("Event does not belong to the block being written");
  }
  insertEvent(db_, event, nextIndex_);
  ++nextIndex_;
}

void EventsDB::BlockWriter::commit(const Hash* traceBlockHash) {
  if (committed_) throw std::logic_error("Block events are already committed");
  if (traceBlockHash) {
    SQLite::Statement publish(db_, "INSERT OR REPLACE INTO applied_trace_blocks VALUES (?, ?)");
    publish.bind(1, height_);
    publish.bind(2, traceBlockHash->data(), traceBlockHash->size());
    if (publish.exec() != 1) throw std::runtime_error("Trace block publication did not write a row");
  }
  db_.exec("COMMIT");
  committed_ = true;
}

bool EventsDB::hasAppliedTraceBlock(uint64_t height, const View<Bytes> hash) const {
  SQLite::Statement query(db_, "SELECT 1 FROM applied_trace_blocks WHERE block_number = ? AND block_hash = ?");
  query.bind(1, static_cast<int64_t>(height));
  query.bind(2, hash.data(), hash.size());
  return query.executeStep();
}

std::vector<Event> EventsDB::getEvents(const EventsDB::Filters& filters, const int64_t& limit) const {
  std::vector<Event> events;
  visitEvents(filters, limit, [&events](Event&& event) { events.push_back(std::move(event)); });
  return events;
}

void EventsDB::visitBlockEvents(const Hash& blockHash, std::optional<int64_t> txIndex,
                                const std::function<void(Event&&)>& visitor) const {
  // SQLite interprets -1 as no row cap. The fixed block hash scopes this query.
  visitEvents({.blockHash = blockHash, .txIndex = txIndex}, -1, visitor);
}

void EventsDB::visitEvents(const EventsDB::Filters& filters, int64_t limit,
                           const std::function<void(Event&&)>& visitor) const {
  std::stringstream query; // Print current clock wall with millisecond precision
  query << "SELECT rowid, address, event_index, block_number, block_hash, tx_index,"
           "       tx_hash, data, topic_0, topic_1, topic_2, topic_3"
           "  FROM events";
  // decide which single index to force, in priority order:
  if (filters.fromBlock.has_value() || filters.toBlock.has_value()) {
    query << " INDEXED BY block_number_index";
  }
  else if (filters.blockHash.has_value()) {
    query << " INDEXED BY block_hash_index";
  }
  else if (filters.address.has_value()) {
    query << " INDEXED BY address_index";
  }
  auto whereOrAnd = [first = true] () mutable -> std::string_view {
    if (first) {
      first = false;
      return " WHERE";
    }

    return " AND";
  };

  if (filters.address.has_value()) {
    query << whereOrAnd() << " address = ?";
  }

  if (filters.fromBlock.has_value()) {
    query << whereOrAnd() << " block_number >= ?";
  }

  if (filters.toBlock.has_value()) {
    query << whereOrAnd() << " block_number <= ?";
  }

  if (filters.blockHash.has_value()) {
    query << whereOrAnd() << " block_hash = ?";
  }

  if (filters.txIndex.has_value()) {
    query << whereOrAnd() << " tx_index = ?";
  }

  for (int i = 0; i < filters.topics.size(); i++) {
    const size_t count = filters.topics[i].size();

    if (count == 0) {
      continue;
    }

    query << whereOrAnd() << " topic_" << i << " IN (?";

    for (int j = 0; j < count - 1; j++) {
      query << ", ?";
    }

    query << ")";
  }

  query << " ORDER BY block_number, event_index " << " LIMIT ?";
  SQLite::Statement statement(db_, query.str());
  unsigned count = 1;
  if (filters.address.has_value()) {
    statement.bind(count++, filters.address.value().data(), filters.address.value().size());
  }

  if (filters.fromBlock.has_value()) {
    statement.bind(count++, filters.fromBlock.value());
  }

  if (filters.toBlock.has_value()) {
    statement.bind(count++, filters.toBlock.value());
  }

  if (filters.blockHash.has_value()) {
    statement.bind(count++, filters.blockHash.value().data(), filters.blockHash.value().size());
  }

  if (filters.txIndex.has_value()) {
    statement.bind(count++, filters.txIndex.value());
  }

  for (int i = 0; i < filters.topics.size(); i++) {
    for (int j = 0; j < filters.topics[i].size(); j++) {
      statement.bind(count++, filters.topics[i][j].data(), filters.topics[i][j].size());
    }
  }

  statement.bind(count++, limit);

  while (statement.executeStep()) {
    // Column 0 is the SQLite rowid, used only to locate a malformed row.
    const int64_t rowId = statement.getColumn(0).getInt64();

    // Validate every fixed-width blob before copying it into a fixed-size type.
    // Nothing is appended to `events` unless the whole row is well formed.
    requireColumnWidth(statement.getColumn(1), Address().size(), "address", rowId);
    const auto eventIndex = statement.getColumn(2).getUInt();
    const auto blockNumber = statement.getColumn(3).getUInt();
    requireColumnWidth(statement.getColumn(4), Hash().size(), "block_hash", rowId);
    const auto txIndex = statement.getColumn(5).getUInt();
    requireColumnWidth(statement.getColumn(6), Hash().size(), "tx_hash", rowId);

    auto address = blobTo<Address>(statement.getColumn(1).getBlob());
    auto blockHash = blobTo<Hash>(statement.getColumn(4).getBlob());
    auto txHash = blobTo<Hash>(statement.getColumn(6).getBlob());

    Bytes data;
    if (!statement.getColumn(7).isNull()) {
      const auto dataSize = static_cast<size_t>(statement.getColumn(7).getBytes());
      if (dataSize > 0) {
        data = blobToBytes(statement.getColumn(7).getBlob(), dataSize);
      }
    }

    std::vector<Hash> topics;
    bool sawNullTopic = false;

    for (int i = 8; i < 12; i++) {
      auto column = statement.getColumn(i);
      const std::string topicName = "topic_" + std::to_string(i - 8);

      if (column.isNull()) {
        sawNullTopic = true;
        continue;
      }

      if (sawNullTopic) {
        throwNonContiguousTopic(rowId, topicName, static_cast<size_t>(column.getBytes()));
      }

      requireColumnWidth(column, Hash().size(), topicName, rowId);

      Hash& topic = topics.emplace_back();
      std::memcpy(topic.data(), column.getBlob(), topic.size());
    }

    visitor(Event(eventIndex, txHash, txIndex, blockHash, blockNumber, address,
                  std::move(data), std::move(topics), false));
  }
}

void EventsDB::appendEvents(const std::vector<Event>& events) {
  SQLite::Database writer(db_.getFilename(), SQLite::OPEN_READWRITE, 5'000);
  writer.exec("BEGIN IMMEDIATE");
  for (const auto& event : events) {
    insertEvent(writer, event, getLogIndex(writer, event.getBlockIndex()));
  }
  writer.exec("COMMIT");
}
