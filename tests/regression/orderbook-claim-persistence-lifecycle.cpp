/*
  Regression: OrderBook claim persistence lifecycle.

  An OrderBook snapshot must carry the complete identity of every reachable
  bid, ask and latent stop order, and a reload must publish those orders only
  after validating the canonical versioned order-record schema. The tests here
  build the persisted fixture with an independent encoder (never with the
  production writer), load it through the real `OrderBook(address, db)` load
  constructor, and then assert restored behaviour through the public product
  getters and through the product `dump()` writer. The write-fault section
  publishes that product `dump()` through `DB::putBatch`, the same
  checked-publication boundary `State::saveSnapshot` uses.

  The DB-fixture sections are socket-free: they never start CometBFT, HTTP,
  P2P or an EVM host. The lifecycle sections additionally drive the real
  product mutation paths through the in-process `SDKTestSuite` test
  environment, so cancellation, cross-match and snapshot-reload oracles observe
  actual ERC20 custody instead of reimplementing the book's token arithmetic.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/orderbook/orderbook.h"
#include "contract/templates/standards/erc20.h"
#include "utils/db.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace TFIXORDERBOOKCLAIMPERSISTENCE {
  namespace {
    /// RAII owner for one isolated RocksDB directory (mirrors the unit suite).
    class ScopedDbDir {
      public:
        explicit ScopedDbDir(const std::string& name)
          : path_(std::filesystem::current_path() / ("bdk-orderbook-" + name)) {
          std::error_code removeEc;
          std::filesystem::remove_all(path_, removeEc);
          if (removeEc) throw std::runtime_error("failed to clear orderbook DB fixture: " + removeEc.message());
          std::error_code createEc;
          std::filesystem::create_directories(path_, createEc);
          if (createEc) throw std::runtime_error("failed to create orderbook DB fixture: " + createEc.message());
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

    /// Fixed-width canonical unsigned big-endian encoders (independent of the
    /// production writer, which is what makes the dump comparison meaningful).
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
    Bytes concat(Bytes left, const Bytes& right) {
      append(left, right);
      return left;
    }
    Bytes textBytes(const char* text) {
      Bytes out;
      while (*text != '\0') out.push_back(static_cast<uint8_t>(*text++));
      return out;
    }

    /// Canonical persisted order-record schema mirrored independently here.
    /// version(1) | side(1) | id(32) | timestamp(8) | owner(20) |
    /// remaining amount(32) | price(32) | type(1) = 127 bytes.
    /// A stop record additionally carries the stop limit (32) = 159 bytes.
    constexpr uint8_t kSchemaVersion = 1;
    constexpr std::size_t kOrderRowSize = 127;
    constexpr std::size_t kStopRowSize = 159;
    const char* const kSchemaKey = "orderRecordSchema_";

    Bytes orderRow(const Order& order, OrderSide side) {
      Bytes row;
      row.reserve(kOrderRowSize);
      row.push_back(kSchemaVersion);
      row.push_back(static_cast<uint8_t>(side));
      append(row, be256(std::get<0>(order)));
      append(row, be64(std::get<1>(order)));
      append(row, std::get<2>(order).asBytes());
      append(row, be256(std::get<3>(order)));
      append(row, be256(std::get<4>(order)));
      row.push_back(static_cast<uint8_t>(std::get<5>(order)));
      return row;
    }

    Bytes stopRow(const StopOrder& order) {
      Bytes row;
      row.reserve(kStopRowSize);
      row.push_back(kSchemaVersion);
      row.push_back(static_cast<uint8_t>(std::get<6>(order)));
      append(row, be256(std::get<0>(order)));
      append(row, be64(std::get<1>(order)));
      append(row, std::get<2>(order).asBytes());
      append(row, be256(std::get<3>(order)));
      append(row, be256(std::get<4>(order)));
      append(row, be256(std::get<5>(order)));
      row.push_back(static_cast<uint8_t>(std::get<7>(order)));
      return row;
    }

    Bytes rowKey(const uint256_t& id) { return be256(id); }
    Bytes markerKey() { return textBytes(kSchemaKey); }

    bool hasPrefix(const Bytes& bytes, const Bytes& prefix) {
      return bytes.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), bytes.begin());
    }

    /// Order-independent canonical digest of a set of put records.
    Bytes canonical(std::vector<DBEntry> entries) {
      std::sort(entries.begin(), entries.end(), [](const DBEntry& a, const DBEntry& b) {
        if (a.key != b.key) return a.key < b.key;
        return a.value < b.value;
      });
      Bytes out;
      for (const auto& entry : entries) {
        for (int i = 7; i >= 0; --i) {
          out.push_back(static_cast<uint8_t>((static_cast<uint64_t>(entry.key.size()) >> (i * 8)) & 0xFF));
        }
        out.insert(out.end(), entry.key.begin(), entry.key.end());
        for (int i = 7; i >= 0; --i) {
          out.push_back(static_cast<uint8_t>((static_cast<uint64_t>(entry.value.size()) >> (i * 8)) & 0xFF));
        }
        out.insert(out.end(), entry.value.begin(), entry.value.end());
      }
      return out;
    }

    /// Records written under one container prefix, keys relative to the prefix.
    std::vector<DBEntry> relativeRows(const DBBatch& batch, const Bytes& prefix) {
      std::vector<DBEntry> rows;
      for (const auto& entry : batch.getPuts()) {
        if (!hasPrefix(entry.key, prefix)) continue;
        rows.emplace_back(Bytes(entry.key.begin() + prefix.size(), entry.key.end()), entry.value);
      }
      return rows;
    }

    /// Independent model of the records a dump must contain for one container.
    std::vector<DBEntry> expectedOrderRows(const std::vector<Order>& orders, OrderSide side) {
      std::vector<DBEntry> rows;
      for (const auto& order : orders) rows.emplace_back(rowKey(std::get<0>(order)), orderRow(order, side));
      return rows;
    }
    std::vector<DBEntry> expectedStopRows(const std::vector<StopOrder>& stops) {
      std::vector<DBEntry> rows;
      for (const auto& stop : stops) rows.emplace_back(rowKey(std::get<0>(stop)), stopRow(stop));
      return rows;
    }

    Bytes bidsPrefix(const OrderBook& book) { return book.getNewPrefix("bids_"); }

    /// One complete order-book state fixture.
    struct BookFixture {
      uint256_t nextOrderID;
      std::vector<Order> bids;
      std::vector<Order> asks;
      std::vector<StopOrder> stops;
    };

    void addMarker(DBBatch& batch, const OrderBook& book) {
      batch.push_back(markerKey(), be256(uint256_t(kSchemaVersion)), book.getDBPrefix());
    }

    /// Persist the fixture rows under the canonical per-container prefixes.
    void addRows(DBBatch& batch, const OrderBook& book, const BookFixture& fixture) {
      batch.push_back(textBytes("nextOrderID_"), be256(fixture.nextOrderID), book.getDBPrefix());
      for (const auto& order : fixture.bids) {
        batch.push_back(rowKey(std::get<0>(order)), orderRow(order, BID), bidsPrefix(book));
      }
      for (const auto& order : fixture.asks) {
        batch.push_back(rowKey(std::get<0>(order)), orderRow(order, ASK), book.getNewPrefix("asks_"));
      }
      for (const auto& stop : fixture.stops) {
        batch.push_back(rowKey(std::get<0>(stop)), stopRow(stop), book.getNewPrefix("stops_"));
      }
    }

    void addFixture(DBBatch& batch, const OrderBook& book, const BookFixture& fixture, bool withMarker = true) {
      if (withMarker) addMarker(batch, book);
      addRows(batch, book, fixture);
    }

    void addRawRow(DBBatch& batch, const OrderBook& book, const char* container, const Bytes& key, const Bytes& value) {
      batch.push_back(key, value, book.getNewPrefix(container));
    }

    /// Dispatch to the product dump writer through the public BaseContract
    /// virtual. OrderBook::dump() is a private override, so the test must not
    /// name it directly; static dispatch through the base class still invokes
    /// the OrderBook override.
    DBBatch dumpBook(const OrderBook& book) {
      return static_cast<const BaseContract&>(book).dump();
    }

    /// Every non-order record of a fresh deploy dump, so a fixture is a
    /// complete snapshot rather than a partial one. Order records and the
    /// schema marker are owned by the test-side fixture encoder.
    DBBatch seedBase(const OrderBook& seed) {
      const Bytes dbPrefix = seed.getDBPrefix();
      const Bytes markerFullKey = concat(dbPrefix, markerKey());
      const Bytes nextIdFullKey = concat(dbPrefix, textBytes("nextOrderID_"));
      const std::vector<Bytes> containerPrefixes{
        bidsPrefix(seed), seed.getNewPrefix("asks_"), seed.getNewPrefix("stops_")
      };
      const DBBatch seedBatch = dumpBook(seed);
      DBBatch batch;
      for (const auto& entry : seedBatch.getPuts()) {
        if (entry.key == markerFullKey || entry.key == nextIdFullKey) continue;
        bool containerRow = false;
        for (const auto& prefix : containerPrefixes) {
          if (hasPrefix(entry.key, prefix)) containerRow = true;
        }
        if (!containerRow) batch.push_back(entry);
      }
      return batch;
    }

    /// Canonical digest of every order-related record currently in the DB.
    Bytes orderDigest(const DB& db, const OrderBook& book) {
      const Bytes dbPrefix = book.getDBPrefix();
      Bytes out = canonical(db.getBatch(dbPrefix));
      out = concat(out, canonical(db.getBatch(book.getNewPrefix("bids_"))));
      out = concat(out, canonical(db.getBatch(book.getNewPrefix("asks_"))));
      out = concat(out, canonical(db.getBatch(book.getNewPrefix("stops_"))));
      out = concat(out, db.get(std::string(kSchemaKey), dbPrefix));
      return out;
    }

    bool markerIsCanonical(const DBBatch& batch, const OrderBook& book) {
      const Bytes fullKey = concat(book.getDBPrefix(), markerKey());
      for (const auto& entry : batch.getPuts()) {
        if (entry.key != fullKey) continue;
        return entry.value.size() == 32 && entry.value == be256(uint256_t(kSchemaVersion));
      }
      return false;
    }

    std::size_t countKey(const DBBatch& batch, const Bytes& fullKey) {
      std::size_t count = 0;
      for (const auto& entry : batch.getPuts()) if (entry.key == fullKey) ++count;
      return count;
    }

    /// Order identity helpers (id-keyed, so container iteration order is not
    /// assumed where the book has equal price/timestamp priorities).
    std::vector<Order> sortedById(std::vector<Order> orders) {
      std::sort(orders.begin(), orders.end(), [](const Order& a, const Order& b) {
        return std::get<0>(a) < std::get<0>(b);
      });
      return orders;
    }
    std::vector<std::pair<uint256_t, Bytes>> stopIdentity(const std::vector<StopOrder>& stops) {
      std::vector<std::pair<uint256_t, Bytes>> out;
      out.reserve(stops.size());
      for (const auto& stop : stops) out.emplace_back(std::get<0>(stop), stopRow(stop));
      std::sort(out.begin(), out.end(), [](const std::pair<uint256_t, Bytes>& a, const std::pair<uint256_t, Bytes>& b) {
        return a.first < b.first;
      });
      return out;
    }
    std::vector<Order> ordersOf(const std::vector<Order>& orders, const Address& owner) {
      std::vector<Order> out;
      for (const auto& order : orders) if (std::get<2>(order) == owner) out.push_back(order);
      return out;
    }
    std::vector<StopOrder> stopsOf(const std::vector<StopOrder>& stops, const Address& owner) {
      std::vector<StopOrder> out;
      for (const auto& stop : stops) if (std::get<2>(stop) == owner) out.push_back(stop);
      return out;
    }

    /// Claim ledger: remaining amount per owner, the book-side claim that a
    /// custody balance must be able to honour.
    uint256_t claimTotal(const std::vector<Order>& orders, const Address& owner) {
      uint256_t total = uint256_t(0);
      for (const auto& order : orders) if (std::get<2>(order) == owner) total += std::get<3>(order);
      return total;
    }
    uint256_t stopClaimTotal(const std::vector<StopOrder>& stops, const Address& owner) {
      uint256_t total = uint256_t(0);
      for (const auto& stop : stops) if (std::get<2>(stop) == owner) total += std::get<3>(stop);
      return total;
    }

    void setOrderAmount(std::vector<Order>& orders, const uint256_t& id, const uint256_t& amount) {
      for (auto& order : orders) if (std::get<0>(order) == id) std::get<3>(order) = amount;
    }
    void removeOrder(std::vector<Order>& orders, const uint256_t& id) {
      orders.erase(std::remove_if(orders.begin(), orders.end(), [&id](const Order& order) {
        return std::get<0>(order) == id;
      }), orders.end());
    }

    /// The reference state used by most sections. Bid 1 and ask 4 are partial
    /// fills: their remaining amount is already below the original order size,
    /// which is exactly the remainder a reload must not lose.
    BookFixture mainFixture(const Address& alice, const Address& bob, const Address& carol) {
      BookFixture fixture;
      fixture.nextOrderID = uint256_t(10);
      fixture.bids = {
        Order(uint256_t(1), 1000, alice, uint256_t(100), uint256_t(500), LIMIT),
        Order(uint256_t(3), 1000, bob,   uint256_t(40),  uint256_t(500), LIMIT),
        Order(uint256_t(5), 1001, alice, uint256_t(7),   uint256_t(450), LIMIT),
        Order(uint256_t(7), 1002, bob,   uint256_t(5),   uint256_t(400), MARKET)
      };
      fixture.asks = {
        Order(uint256_t(2), 1000, carol, uint256_t(60), uint256_t(600), LIMIT),
        Order(uint256_t(4), 1001, alice, uint256_t(33), uint256_t(600), LIMIT)
      };
      // StopOrder holds const tuple elements, so it is not assignable and its
      // vector cannot be populated with an initializer-list assignment.
      fixture.stops.push_back(
        StopOrder(uint256_t(6), 1002, carol, uint256_t(10), uint256_t(650), uint256_t(700), ASK, STOPLIMIT));
      fixture.stops.push_back(
        StopOrder(uint256_t(8), 1003, bob,   uint256_t(12), uint256_t(300), uint256_t(350), BID, STOPMARKET));
      return fixture;
    }
  }  // namespace

  TEST_CASE("OrderBook claim persistence lifecycle", "[regression-orderbook-claim-persistence-lifecycle]") {
    const Address bookAddress = makeAddress(0x11);
    const Address alice = makeAddress(0x21);
    const Address bob = makeAddress(0x22);
    const Address carol = makeAddress(0x23);
    const Address assetA = makeAddress(0x31);
    const Address assetB = makeAddress(0x32);
    const Address creator = makeAddress(0x33);

    SECTION("deploy and legacy load construct without a host") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      ScopedDbDir dir("construct");
      DB db{dir.path()};
      const BookFixture empty{uint256_t(0), {}, {}, {}};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, empty, false);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      REQUIRE(restored.getNextOrderID() == uint256_t(0));
      REQUIRE(restored.getAddressAssetA() == assetA);
      REQUIRE(restored.getAddressAssetB() == assetB);
      REQUIRE(restored.getTickerAssetA() == std::string("ALPHA"));
      REQUIRE(restored.getTickerAssetB() == std::string("BETA"));
      REQUIRE(restored.getBids().empty());
      REQUIRE(restored.getAsks().empty());
      const auto [bids, asks, stops] = restored.getUserOrders(alice);
      REQUIRE(bids.empty());
      REQUIRE(asks.empty());
      REQUIRE(stops.empty());
    }

    SECTION("legacy snapshot without a schema marker reloads as explicitly empty") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      ScopedDbDir dir("legacy-empty");
      DB db{dir.path()};
      const BookFixture empty{uint256_t(0), {}, {}, {}};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, empty, false);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      REQUIRE(restored.getNextOrderID() == uint256_t(0));
      REQUIRE(restored.getBids().empty());
      REQUIRE(restored.getAsks().empty());

      // A legacy scalar-only snapshot has no provenance for orders: it must
      // reload empty, and the next dump must state that explicitly.
      const DBBatch dumpBatch = dumpBook(restored);
      REQUIRE(markerIsCanonical(dumpBatch, restored));
      REQUIRE(countKey(dumpBatch, concat(restored.getDBPrefix(), markerKey())) == 1);
      REQUIRE(relativeRows(dumpBatch, bidsPrefix(restored)).empty());
      REQUIRE(relativeRows(dumpBatch, restored.getNewPrefix("asks_")).empty());
      REQUIRE(relativeRows(dumpBatch, restored.getNewPrefix("stops_")).empty());
    }

    SECTION("nonempty snapshot restores every bid ask and latent stop") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      const BookFixture fixture = mainFixture(alice, bob, carol);
      ScopedDbDir dir("round-trip");
      DB db{dir.path()};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, fixture);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);

      // Scalars are restored alongside the containers.
      REQUIRE(restored.getNextOrderID() == fixture.nextOrderID);
      REQUIRE(restored.getSpread() == seed.getSpread());
      REQUIRE(restored.getTickSize() == seed.getTickSize());
      REQUIRE(restored.getLotSize() == seed.getLotSize());
      REQUIRE(restored.getLastPrice() == seed.getLastPrice());

      // Complete order identity: id, timestamp, owner, remaining amount,
      // price and type for every reachable bid and ask.
      REQUIRE(sortedById(restored.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restored.getAsks()) == sortedById(fixture.asks));

      for (const Address& owner : {alice, bob, carol}) {
        const auto [ownerBids, ownerAsks, ownerStops] = restored.getUserOrders(owner);
        REQUIRE(sortedById(ownerBids) == sortedById(ordersOf(fixture.bids, owner)));
        REQUIRE(sortedById(ownerAsks) == sortedById(ordersOf(fixture.asks, owner)));
        REQUIRE(stopIdentity(ownerStops) == stopIdentity(stopsOf(fixture.stops, owner)));
      }

      // First-order accessors read the restored containers.
      const Order firstBid = restored.getFirstBid();
      bool firstBidKnown = false;
      for (const auto& order : fixture.bids) if (order == firstBid) firstBidKnown = true;
      REQUIRE(firstBidKnown);
      const Order firstAsk = restored.getFirstAsk();
      bool firstAskKnown = false;
      for (const auto& order : fixture.asks) if (order == firstAsk) firstAskKnown = true;
      REQUIRE(firstAskKnown);

      // The product writer must emit exactly the canonical rows, keyed by the
      // big-endian order id, with the declared widths.
      const DBBatch dumpBatch = dumpBook(restored);
      REQUIRE(markerIsCanonical(dumpBatch, restored));
      REQUIRE(countKey(dumpBatch, concat(restored.getDBPrefix(), markerKey())) == 1);

      const std::vector<DBEntry> bidRows = relativeRows(dumpBatch, bidsPrefix(restored));
      const std::vector<DBEntry> askRows = relativeRows(dumpBatch, restored.getNewPrefix("asks_"));
      const std::vector<DBEntry> stopRows = relativeRows(dumpBatch, restored.getNewPrefix("stops_"));
      REQUIRE(bidRows.size() == fixture.bids.size());
      REQUIRE(askRows.size() == fixture.asks.size());
      REQUIRE(stopRows.size() == fixture.stops.size());
      for (const auto& row : bidRows) REQUIRE(row.value.size() == kOrderRowSize);
      for (const auto& row : askRows) REQUIRE(row.value.size() == kOrderRowSize);
      for (const auto& row : stopRows) REQUIRE(row.value.size() == kStopRowSize);
      REQUIRE(canonical(bidRows) == canonical(expectedOrderRows(fixture.bids, BID)));
      REQUIRE(canonical(askRows) == canonical(expectedOrderRows(fixture.asks, ASK)));
      REQUIRE(canonical(stopRows) == canonical(expectedStopRows(fixture.stops)));

      // Dump -> load -> dump is idempotent: no fabricated and no dropped rows.
      ScopedDbDir secondDir("round-trip-again");
      DB secondDb{secondDir.path()};
      REQUIRE(secondDb.putBatch(dumpBatch));
      const OrderBook restoredAgain(bookAddress, secondDb);
      REQUIRE(sortedById(restoredAgain.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restoredAgain.getAsks()) == sortedById(fixture.asks));
      REQUIRE(restoredAgain.getBids() == restored.getBids());
      REQUIRE(restoredAgain.getAsks() == restored.getAsks());
      const DBBatch secondDump = dumpBook(restoredAgain);
      REQUIRE(canonical(relativeRows(secondDump, bidsPrefix(restoredAgain))) == canonical(bidRows));
      REQUIRE(canonical(relativeRows(secondDump, restoredAgain.getNewPrefix("asks_"))) == canonical(askRows));
      REQUIRE(canonical(relativeRows(secondDump, restoredAgain.getNewPrefix("stops_"))) == canonical(stopRows));
    }

    SECTION("duplicate priority orders keep distinct identity and stable order") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      BookFixture fixture;
      fixture.nextOrderID = uint256_t(5);
      fixture.bids = {
        Order(uint256_t(1), 5000, alice, uint256_t(10), uint256_t(700), LIMIT),
        Order(uint256_t(2), 5000, bob,   uint256_t(20), uint256_t(700), LIMIT)
      };
      fixture.asks = {
        Order(uint256_t(3), 5000, carol, uint256_t(30), uint256_t(800), LIMIT),
        Order(uint256_t(4), 5000, alice, uint256_t(40), uint256_t(800), LIMIT)
      };
      ScopedDbDir dir("duplicate-priority");
      DB db{dir.path()};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, fixture);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      REQUIRE(sortedById(restored.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restored.getAsks()) == sortedById(fixture.asks));
      REQUIRE(restored.getBids().size() == 2);
      REQUIRE(restored.getAsks().size() == 2);

      // Both equal-priority orders survive as distinct records, and the
      // bounded ordering is stable across a dump/reload cycle.
      const DBBatch dumpBatch = dumpBook(restored);
      const std::vector<DBEntry> bidRows = relativeRows(dumpBatch, bidsPrefix(restored));
      REQUIRE(bidRows.size() == 2);
      REQUIRE(canonical(bidRows) == canonical(expectedOrderRows(fixture.bids, BID)));

      ScopedDbDir secondDir("duplicate-priority-again");
      DB secondDb{secondDir.path()};
      REQUIRE(secondDb.putBatch(dumpBatch));
      const OrderBook restoredAgain(bookAddress, secondDb);
      REQUIRE(restoredAgain.getBids() == restored.getBids());
      REQUIRE(restoredAgain.getAsks() == restored.getAsks());
    }

    SECTION("cancellation removes exactly one persisted claim") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      BookFixture fixture = mainFixture(alice, bob, carol);
      // Post-cancellation state: bid id 3 was deleted, nextOrderID_ is unchanged.
      removeOrder(fixture.bids, uint256_t(3));
      ScopedDbDir dir("cancelled");
      DB db{dir.path()};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, fixture);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      REQUIRE(sortedById(restored.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restored.getAsks()) == sortedById(fixture.asks));
      REQUIRE(restored.getNextOrderID() == uint256_t(10));

      bool cancelledIdPresent = false;
      for (const auto& order : restored.getBids()) if (std::get<0>(order) == uint256_t(3)) cancelledIdPresent = true;
      const auto [bobBids, bobAsks, bobStops] = restored.getUserOrders(bob);
      for (const auto& order : bobBids) if (std::get<0>(order) == uint256_t(3)) cancelledIdPresent = true;
      REQUIRE_FALSE(cancelledIdPresent);

      const DBBatch dumpBatch = dumpBook(restored);
      const std::vector<DBEntry> bidRows = relativeRows(dumpBatch, bidsPrefix(restored));
      REQUIRE(bidRows.size() == fixture.bids.size());
      REQUIRE(canonical(bidRows) == canonical(expectedOrderRows(fixture.bids, BID)));
      REQUIRE(canonical(relativeRows(dumpBatch, restored.getNewPrefix("asks_"))) ==
              canonical(expectedOrderRows(fixture.asks, ASK)));

      // Claim conservation: only the cancelled claim left the book.
      REQUIRE(claimTotal(restored.getBids(), bob) == claimTotal(fixture.bids, bob));
      REQUIRE(claimTotal(restored.getBids(), bob) == uint256_t(5));

      ScopedDbDir secondDir("cancelled-again");
      DB secondDb{secondDir.path()};
      REQUIRE(secondDb.putBatch(dumpBatch));
      const OrderBook restoredAgain(bookAddress, secondDb);
      REQUIRE(sortedById(restoredAgain.getBids()) == sortedById(fixture.bids));
      REQUIRE(canonical(relativeRows(dumpBook(restoredAgain), bidsPrefix(restoredAgain))) == canonical(bidRows));
    }

    SECTION("later matching keeps partial-fill remainders and conserves claims") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      BookFixture fixture = mainFixture(alice, bob, carol);
      // Post-matching state: ask id 2 (60) was fully filled and removed, bid
      // id 1 keeps its 40-unit remainder; stop orders stay latent.
      removeOrder(fixture.asks, uint256_t(2));
      setOrderAmount(fixture.bids, uint256_t(1), uint256_t(40));
      ScopedDbDir dir("matched");
      DB db{dir.path()};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, fixture);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      REQUIRE(sortedById(restored.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restored.getAsks()) == sortedById(fixture.asks));
      REQUIRE(restored.getAsks().size() == 1);
      REQUIRE(std::get<3>(restored.getAsks().at(0)) == uint256_t(33));

      // The filled order is gone from every read path; the remainder is exact.
      bool filledAskPresent = false;
      for (const auto& order : restored.getAsks()) if (std::get<0>(order) == uint256_t(2)) filledAskPresent = true;
      const auto [carolBids, carolAsks, carolStops] = restored.getUserOrders(carol);
      for (const auto& order : carolAsks) if (std::get<0>(order) == uint256_t(2)) filledAskPresent = true;
      REQUIRE_FALSE(filledAskPresent);
      REQUIRE(carolBids.empty());
      REQUIRE(carolStops.size() == 1);
      REQUIRE(std::get<0>(carolStops.at(0)) == uint256_t(6));

      const DBBatch dumpBatch = dumpBook(restored);
      REQUIRE(canonical(relativeRows(dumpBatch, bidsPrefix(restored))) ==
              canonical(expectedOrderRows(fixture.bids, BID)));
      REQUIRE(canonical(relativeRows(dumpBatch, restored.getNewPrefix("asks_"))) ==
              canonical(expectedOrderRows(fixture.asks, ASK)));

      // Claim ledger matches the independent model for every owner.
      for (const Address& owner : {alice, bob, carol}) {
        const auto [ownerBids, ownerAsks, ownerStops] = restored.getUserOrders(owner);
        REQUIRE(claimTotal(ownerBids, owner) == claimTotal(fixture.bids, owner));
        REQUIRE(claimTotal(ownerAsks, owner) == claimTotal(fixture.asks, owner));
        REQUIRE(stopClaimTotal(ownerStops, owner) == stopClaimTotal(fixture.stops, owner));
      }

      ScopedDbDir secondDir("matched-again");
      DB secondDb{secondDir.path()};
      REQUIRE(secondDb.putBatch(dumpBatch));
      const OrderBook restoredAgain(bookAddress, secondDb);
      REQUIRE(sortedById(restoredAgain.getBids()) == sortedById(fixture.bids));
      REQUIRE(sortedById(restoredAgain.getAsks()) == sortedById(fixture.asks));
    }

    SECTION("custody and claim ledger conserve across reload") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      const BookFixture fixture = mainFixture(alice, bob, carol);
      ScopedDbDir dir("conservation");
      DB db{dir.path()};
      DBBatch batch = seedBase(seed);
      addFixture(batch, seed, fixture);
      REQUIRE(db.putBatch(batch));

      const OrderBook restored(bookAddress, db);
      const std::size_t expectedCount = fixture.bids.size() + fixture.asks.size() + fixture.stops.size();

      // One claim record per order, and no order id appears twice across the
      // bid/ask/stop containers (no duplicated custody claim).
      const DBBatch dumpBatch = dumpBook(restored);
      const std::size_t rowCount =
        relativeRows(dumpBatch, bidsPrefix(restored)).size() +
        relativeRows(dumpBatch, restored.getNewPrefix("asks_")).size() +
        relativeRows(dumpBatch, restored.getNewPrefix("stops_")).size();
      REQUIRE(rowCount == expectedCount);

      std::vector<uint256_t> ids;
      for (const auto& order : restored.getBids()) ids.push_back(std::get<0>(order));
      for (const auto& order : restored.getAsks()) ids.push_back(std::get<0>(order));
      for (const Address& owner : {alice, bob, carol}) {
        const auto [ownerBids, ownerAsks, ownerStops] = restored.getUserOrders(owner);
        for (const auto& stop : ownerStops) ids.push_back(std::get<0>(stop));
      }
      std::sort(ids.begin(), ids.end());
      REQUIRE(ids.size() == expectedCount);
      REQUIRE(std::adjacent_find(ids.begin(), ids.end()) == ids.end());

      // Per-owner claims equal the independent model, and every restored claim
      // is a positive remainder (a fully filled order must not linger).
      for (const Address& owner : {alice, bob, carol}) {
        const auto [ownerBids, ownerAsks, ownerStops] = restored.getUserOrders(owner);
        REQUIRE(claimTotal(ownerBids, owner) == claimTotal(fixture.bids, owner));
        REQUIRE(claimTotal(ownerAsks, owner) == claimTotal(fixture.asks, owner));
        REQUIRE(stopClaimTotal(ownerStops, owner) == stopClaimTotal(fixture.stops, owner));
        for (const auto& order : ownerBids) REQUIRE(std::get<3>(order) > uint256_t(0));
        for (const auto& order : ownerAsks) REQUIRE(std::get<3>(order) > uint256_t(0));
        for (const auto& stop : ownerStops) REQUIRE(std::get<3>(stop) > uint256_t(0));
      }
      REQUIRE(claimTotal(restored.getBids(), alice) == uint256_t(107));
      REQUIRE(claimTotal(restored.getAsks(), alice) == uint256_t(33));
      REQUIRE(claimTotal(restored.getBids(), bob) == uint256_t(45));
    }

    SECTION("malformed order rows are rejected before publication") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      const Order validBid(uint256_t(1), 1000, alice, uint256_t(10), uint256_t(500), LIMIT);
      const Order validAsk(uint256_t(1), 1000, bob, uint256_t(10), uint256_t(600), LIMIT);
      const StopOrder validStop(uint256_t(1), 1000, carol, uint256_t(10), uint256_t(650), uint256_t(700), ASK, STOPLIMIT);

      const auto expectRejected = [&](const std::string& name, auto&& prepare) {
        ScopedDbDir dir(name);
        DB db{dir.path()};
        DBBatch batch = seedBase(seed);
        prepare(batch);
        REQUIRE(db.putBatch(batch));
        const Bytes before = orderDigest(db, seed);
        REQUIRE_THROWS_AS((OrderBook(bookAddress, db)), std::runtime_error);
        // Rejection happens before publication: the DB is byte-for-byte intact.
        REQUIRE(orderDigest(db, seed) == before);
      };

      const auto addNextId = [&](DBBatch& batch, uint64_t nextId) {
        batch.push_back(textBytes("nextOrderID_"), be256(uint256_t(nextId)), seed.getDBPrefix());
      };

      expectRejected("schema-version", [&](DBBatch& batch) {
        addNextId(batch, 2);
        batch.push_back(markerKey(), be256(uint256_t(2)), seed.getDBPrefix());
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
      });

      expectRejected("schema-width", [&](DBBatch& batch) {
        addNextId(batch, 2);
        batch.push_back(markerKey(), Bytes(31, 0x01), seed.getDBPrefix());
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
      });

      // A marker key that is present with a zero-length value is not the same
      // fact as an absent legacy marker. The canonical schema is exactly 32
      // bytes, so a present-but-empty marker is corrupt and must be rejected
      // even when no order rows were written; it may never fall through to the
      // legacy scalar-only branch and be silently rewritten as canonical.
      expectRejected("schema-zero-width", [&](DBBatch& batch) {
        addNextId(batch, 1);
        batch.push_back(markerKey(), Bytes(), seed.getDBPrefix());
      });

      expectRejected("rows-without-marker", [&](DBBatch& batch) {
        addNextId(batch, 2);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
      });

      expectRejected("order-row-short", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        Bytes row = orderRow(validBid, BID);
        row.pop_back();
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), row);
      });

      expectRejected("order-row-long", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        Bytes row = orderRow(validBid, BID);
        row.push_back(0x00);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), row);
      });

      expectRejected("order-side-mismatch", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, ASK));
      });

      // The type byte is the last byte of a canonical order record. Mutate the
      // raw byte rather than casting 7 into OrderType: OrderType is an
      // unscoped enum without a fixed underlying type, so that conversion (and
      // the resulting invalid-enum load inside the tuple copy) is undefined
      // behaviour and UBSan aborts before the product loader is ever entered.
      expectRejected("order-type-out-of-range", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        Bytes row = orderRow(validBid, BID);
        REQUIRE(row.size() == kOrderRowSize);
        REQUIRE(row.back() == static_cast<uint8_t>(LIMIT));
        row.back() = 0x07;
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), row);
      });

      expectRejected("order-type-not-a-book-order", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        const Order badType(uint256_t(1), 1000, alice, uint256_t(10), uint256_t(500), STOPLIMIT);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(badType, BID));
      });

      expectRejected("order-key-mismatch", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 3);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(2)), orderRow(validBid, BID));
      });

      expectRejected("order-id-not-below-next", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 1);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
      });

      expectRejected("duplicate-id-across-containers", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 3);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
        addRawRow(batch, seed, "asks_", rowKey(uint256_t(1)), orderRow(validAsk, ASK));
      });

      expectRejected("stop-row-short", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        Bytes row = stopRow(validStop);
        row.pop_back();
        addRawRow(batch, seed, "stops_", rowKey(uint256_t(1)), row);
      });

      // The side byte is offset 1 of a canonical stop record. Mutate the raw
      // byte rather than casting 7 into OrderSide (an unscoped enum without a
      // fixed underlying type): that conversion is undefined behaviour and the
      // UBSan invalid-enum load aborts before the loader validates the domain.
      expectRejected("stop-side-out-of-range", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        Bytes row = stopRow(validStop);
        REQUIRE(row.size() == kStopRowSize);
        REQUIRE(row[1] == static_cast<uint8_t>(ASK));
        row[1] = 0x07;
        addRawRow(batch, seed, "stops_", rowKey(uint256_t(1)), row);
      });

      expectRejected("stop-type-not-a-stop-order", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 2);
        const StopOrder badType(uint256_t(1), 1000, carol, uint256_t(10), uint256_t(650),
                                uint256_t(700), ASK, LIMIT);
        addRawRow(batch, seed, "stops_", rowKey(uint256_t(1)), stopRow(badType));
      });

      expectRejected("stop-key-mismatch", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 3);
        addRawRow(batch, seed, "stops_", rowKey(uint256_t(2)), stopRow(validStop));
      });

      // A valid row followed by an invalid row must not be partially published.
      expectRejected("valid-then-invalid", [&](DBBatch& batch) {
        addMarker(batch, seed);
        addNextId(batch, 3);
        addRawRow(batch, seed, "bids_", rowKey(uint256_t(1)), orderRow(validBid, BID));
        Bytes row = orderRow(validAsk, ASK);
        row.pop_back();
        addRawRow(batch, seed, "asks_", rowKey(uint256_t(2)), row);
      });
    }

    SECTION("product cancel and cross-match keep custody and claims conserved") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("orderBookClaimCustody");
      const Address owner = sdk.getChainOwnerAccount().address;
      const Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                                       uint8_t(18), uint256_t("2000000000000000000"));
      const Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                                       uint8_t(18), uint256_t("2000000000000000000"));
      const uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
      const uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
      const Address book = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                        tokenB, std::string("B_Token"), decB);
      sdk.callFunction(tokenA, &ERC20::approve, book, uint256_t("2000000000000000000"));
      sdk.callFunction(tokenB, &ERC20::approve, book, uint256_t("2000000000000000000"));

      const uint256_t ownerA0 = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      const uint256_t ownerB0 = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      const uint256_t bookA0 = sdk.callViewFunction(tokenA, &ERC20::balanceOf, book);
      const uint256_t bookB0 = sdk.callViewFunction(tokenB, &ERC20::balanceOf, book);
      REQUIRE(ownerA0 > uint256_t(0));
      REQUIRE(ownerB0 > uint256_t(0));
      REQUIRE(bookA0 == uint256_t(0));
      REQUIRE(bookB0 == uint256_t(0));

      // Cancelling an untouched bid must restore the exact pre-order balance of
      // both the owner and the book: custody returns to the claim holder.
      sdk.callFunction(book, &OrderBook::addBidLimitOrder, uint256_t(1000), uint256_t(100));
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).size() == 1);
      const uint256_t cancelledId = std::get<0>(sdk.callViewFunction(book, &OrderBook::getBids).front());
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) < ownerB0);
      sdk.callFunction(book, &OrderBook::delBidLimitOrder, cancelledId);
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).size() == 0);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) == ownerB0);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, book) == bookB0);

      // A crossing ask partially fills the single resting bid: the bid keeps
      // its identity and price while its remaining amount shrinks by exactly
      // the matched quantity, and owner+book custody of both assets is
      // conserved across the match.
      const uint256_t beforeMatchOwnerA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      const uint256_t beforeMatchOwnerB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      const uint256_t beforeMatchBookA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, book);
      const uint256_t beforeMatchBookB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, book);
      sdk.callFunction(book, &OrderBook::addBidLimitOrder, uint256_t(1000), uint256_t(200));
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).size() == 1);
      const uint256_t restingId = std::get<0>(sdk.callViewFunction(book, &OrderBook::getBids).front());
      // Ask price 100 is at or below the resting bid price 200, so the ask
      // crosses and is fully consumed by the bid's 1000-unit remainder.
      sdk.callFunction(book, &OrderBook::addAskLimitOrder, uint256_t(150), uint256_t(100));
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getAsks).size() == 0);
      const auto remainingBids = sdk.callViewFunction(book, &OrderBook::getBids);
      REQUIRE(remainingBids.size() == 1);
      REQUIRE(std::get<0>(remainingBids.front()) == restingId);
      REQUIRE(std::get<3>(remainingBids.front()) == uint256_t(850));
      REQUIRE(std::get<4>(remainingBids.front()) == uint256_t(200));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) +
              sdk.callViewFunction(tokenA, &ERC20::balanceOf, book) ==
              beforeMatchOwnerA + beforeMatchBookA);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) +
              sdk.callViewFunction(tokenB, &ERC20::balanceOf, book) ==
              beforeMatchOwnerB + beforeMatchBookB);
    }

    SECTION("order-row write failure surfaces without partial publication") {
      const OrderBook seed(assetA, "ALPHA", 18, assetB, "BETA", 18, bookAddress, creator, 8080);
      const BookFixture fixture = mainFixture(alice, bob, carol);
      ScopedDbDir sourceDir("write-fault-source");
      DB sourceDb{sourceDir.path()};
      DBBatch sourceBatch = seedBase(seed);
      addFixture(sourceBatch, seed, fixture);
      REQUIRE(sourceDb.putBatch(sourceBatch));

      // Load through the product constructor, then publish the product dump()
      // through the same DB::putBatch boundary State::saveSnapshot uses.
      const OrderBook restored(bookAddress, sourceDb);
      REQUIRE(restored.getBids().size() == fixture.bids.size());
      REQUIRE(restored.getAsks().size() == fixture.asks.size());
      const DBBatch publication = dumpBook(restored);
      REQUIRE(markerIsCanonical(publication, restored));
      REQUIRE(relativeRows(publication, bidsPrefix(restored)).size() == fixture.bids.size());
      REQUIRE(relativeRows(publication, restored.getNewPrefix("asks_")).size() == fixture.asks.size());
      REQUIRE(relativeRows(publication, restored.getNewPrefix("stops_")).size() == fixture.stops.size());

      ScopedDbDir publishedDir("write-fault-published");
      DB published{publishedDir.path()};
      REQUIRE(published.putBatch(publication));
      const Bytes dbPrefix = restored.getDBPrefix();
      const std::vector<DBEntry> beforeBids = published.getBatch(bidsPrefix(restored));
      const std::vector<DBEntry> beforeAsks = published.getBatch(restored.getNewPrefix("asks_"));
      const std::vector<DBEntry> beforeStops = published.getBatch(restored.getNewPrefix("stops_"));
      const Bytes beforeMarker = published.get(std::string(kSchemaKey), dbPrefix);
      const Bytes beforeDigest = orderDigest(published, restored);
      REQUIRE(beforeBids.size() == fixture.bids.size());
      REQUIRE(beforeAsks.size() == fixture.asks.size());
      REQUIRE(beforeStops.size() == fixture.stops.size());

      // A second order-row batch must never be half-published: the wrapper
      // surfaces the injected write failure at the checked-publication boundary
      // and the previously published records survive byte-for-byte.
      DBBatch secondPublication = publication;
      const Order extraBid(uint256_t(9), 1004, alice, uint256_t(77), uint256_t(999), LIMIT);
      secondPublication.push_back(rowKey(std::get<0>(extraBid)), orderRow(extraBid, BID), bidsPrefix(restored));
      {
        DB::StatusInjection injection(
          published, "batch write", rocksdb::Status::IOError("injected order-row write failure"));
        REQUIRE_THROWS_AS(published.putBatch(secondPublication), DynamicException);
      }
      REQUIRE(canonical(published.getBatch(bidsPrefix(restored))) == canonical(beforeBids));
      REQUIRE(canonical(published.getBatch(restored.getNewPrefix("asks_"))) == canonical(beforeAsks));
      REQUIRE(canonical(published.getBatch(restored.getNewPrefix("stops_"))) == canonical(beforeStops));
      REQUIRE(published.get(std::string(kSchemaKey), dbPrefix) == beforeMarker);
      REQUIRE(orderDigest(published, restored) == beforeDigest);

      // The intact database still restores the exact pre-failure book, so the
      // rejected batch published neither the extra bid nor a truncated record.
      {
        const OrderBook afterFailure(bookAddress, published);
        REQUIRE(afterFailure.getNextOrderID() == fixture.nextOrderID);
        REQUIRE(sortedById(afterFailure.getBids()) == sortedById(fixture.bids));
        REQUIRE(sortedById(afterFailure.getAsks()) == sortedById(fixture.asks));
        REQUIRE(stopIdentity(std::get<2>(afterFailure.getUserOrders(carol))) ==
                stopIdentity(stopsOf(fixture.stops, carol)));
        REQUIRE(stopIdentity(std::get<2>(afterFailure.getUserOrders(bob))) ==
                stopIdentity(stopsOf(fixture.stops, bob)));
      }

      // Once disarmed the same batch publishes completely and reloads with the
      // additional order, proving the failure was the only thing suppressed.
      REQUIRE(published.putBatch(secondPublication));
      const OrderBook afterPublish(bookAddress, published);
      REQUIRE(afterPublish.getBids().size() == fixture.bids.size() + 1);
      const std::vector<Order> publishedBids = afterPublish.getBids();
      bool extraSeen = false;
      for (const auto& order : publishedBids) {
        if (std::get<0>(order) != uint256_t(9)) continue;
        extraSeen = true;
        REQUIRE(std::get<3>(order) == uint256_t(77));
        REQUIRE(std::get<4>(order) == uint256_t(999));
      }
      REQUIRE(extraSeen);
    }

    SECTION("state snapshot reload republishes order identities and custody") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("orderBookClaimRestart");
      const Address owner = sdk.getChainOwnerAccount().address;
      const Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                                       uint8_t(18), uint256_t("2000000000000000000"));
      const Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                                       uint8_t(18), uint256_t("2000000000000000000"));
      const uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
      const uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
      const Address book = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                        tokenB, std::string("B_Token"), decB);
      sdk.callFunction(tokenA, &ERC20::approve, book, uint256_t("2000000000000000000"));
      sdk.callFunction(tokenB, &ERC20::approve, book, uint256_t("2000000000000000000"));

      const uint256_t ownerA0 = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      const uint256_t ownerB0 = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      // Bid price 100 is below the ask price 120, so the two orders rest
      // instead of matching and both escrow claims stay on the book.
      sdk.callFunction(book, &OrderBook::addBidLimitOrder, uint256_t(1000), uint256_t(100));
      sdk.callFunction(book, &OrderBook::addAskLimitOrder, uint256_t(700), uint256_t(120));
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).size() == 1);
      REQUIRE(sdk.callViewFunction(book, &OrderBook::getAsks).size() == 1);
      const uint256_t bidId = std::get<0>(sdk.callViewFunction(book, &OrderBook::getBids).front());
      const uint256_t askId = std::get<0>(sdk.callViewFunction(book, &OrderBook::getAsks).front());
      const uint256_t ownerA1 = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      const uint256_t ownerB1 = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      const uint256_t bookA1 = sdk.callViewFunction(tokenA, &ERC20::balanceOf, book);
      const uint256_t bookB1 = sdk.callViewFunction(tokenB, &ERC20::balanceOf, book);
      REQUIRE(ownerA1 < ownerA0);
      REQUIRE(ownerB1 < ownerB0);

      const std::string snapshotPath = SDKTestSuite::createTestDumpPath("orderBookClaimRestartSnapshot");
      sdk.getState().saveSnapshot(snapshotPath);
      // The dump was produced by saveSnapshot() from a live chain, so it
      // already carries the SystemContract and the persisted height/time.
      // Replaying it as a genesis snapshot is rejected by State::loadSnapshot;
      // restore it as an ordinary snapshot instead.
      sdk.getState().loadSnapshot(snapshotPath, false, 0, 0);

      // The reloaded book must republish every reachable order with its full
      // identity (unique id, remaining amount, price) instead of an empty
      // legacy book, and the escrowed custody must survive the reload intact.
      const auto restoredBids = sdk.callViewFunction(book, &OrderBook::getBids);
      const auto restoredAsks = sdk.callViewFunction(book, &OrderBook::getAsks);
      REQUIRE(restoredBids.size() == 1);
      REQUIRE(restoredAsks.size() == 1);
      REQUIRE(std::get<0>(restoredBids.front()) == bidId);
      REQUIRE(std::get<3>(restoredBids.front()) == uint256_t(1000));
      REQUIRE(std::get<4>(restoredBids.front()) == uint256_t(100));
      REQUIRE(std::get<0>(restoredAsks.front()) == askId);
      REQUIRE(std::get<3>(restoredAsks.front()) == uint256_t(700));
      REQUIRE(std::get<4>(restoredAsks.front()) == uint256_t(120));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) == ownerA1);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) == ownerB1);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, book) == bookA1);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, book) == bookB1);
    }
  }
}  // namespace TFIXORDERBOOKCLAIMPERSISTENCE
