#ifndef BDK_EVENTSDB_H
#define BDK_EVENTSDB_H

#include "utils.h"
#include "contract/event.h"
#include "SQLiteCpp/SQLiteCpp.h"
#include <boost/algorithm/string/case_conv.hpp>
#include <functional>

class EventsDB {
public:
  // Uses a separate connection so readers see the previous committed rows
  // until the entire canonical replacement is committed.
  class BlockWriter {
  public:
    BlockWriter(const EventsDB& events, int64_t height);
    void putEvent(const Event& event);
    void commit(const Hash* traceBlockHash = nullptr);

  private:
    SQLite::Database db_;
    bool committed_ = false;
    int64_t height_;
    int64_t nextIndex_ = 0;
  };

  struct Filters {
    std::optional<int64_t> fromBlock;
    std::optional<int64_t> toBlock;
    std::optional<Hash> blockHash;
    std::optional<Address> address;
    std::optional<int64_t> txIndex;
    std::vector<std::vector<Hash>> topics;
  };

  explicit EventsDB(const std::filesystem::path& path);

  std::vector<Event> getEvents(const Filters& filters, const int64_t& limit) const;

  bool hasAppliedTraceBlock(uint64_t height, const View<Bytes> hash) const;

  /// Visit every event from one finalized block in log-index order.
  void visitBlockEvents(const Hash& blockHash, std::optional<int64_t> txIndex,
                        const std::function<void(Event&&)>& visitor) const;

  void putEvent(const Event& event);

  void appendEvents(const std::vector<Event>& events);

private:
  void visitEvents(const Filters& filters, int64_t limit,
                   const std::function<void(Event&&)>& visitor) const;

  SQLite::Database db_;
};

#endif // BDK_EVENTSDB_H
