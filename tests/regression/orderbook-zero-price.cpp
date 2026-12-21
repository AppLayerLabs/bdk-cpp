// SPDX-License-Identifier: MIT
//
// OrderBook
// orders that pay nothing.
//
// After the last legacy height L:
//   * a new limit bid or ask whose price is zero, or whose whole payment rounds
//     down to zero, is rejected before any call or write;
//   * an old zero-price order never blocks the book, is never matched and never
//     moves asset A for nothing; its owner can cancel it and gets the exact
//     escrow back, also after a reload from the database;
//   * a single fill whose payment rounds to zero ends the matching round.
// At height L everything behaves as before (pinned below).
//
// Two 8-decimal tokens: tick = lot = 10^4, so `amount` lots at `price` pay
// amount * price of asset B and move amount * 10^4 of asset A.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/templates/orderbook/orderbook.h"
#include "contract/templates/standards/erc20.h"
#include "core/blockchain.h"
#include "utils/db.h"

#include "../sdktestsuite.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace zero_price_book {

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kLot = 10'000;

Address at(uint8_t last) {
  Bytes raw(20, 0);
  raw[18] = 0xe4;
  raw[19] = last;
  return Address(raw);
}

const Address kAlice = at(1); // Makes the resting orders.
const Address kBob = at(2);   // Trades against them.
const Address kTokenA = at(3);
const Address kTokenB = at(4);
const Address kBook = at(5);
const uint256_t kSupply("1000000000000000000");
const uint256_t kBobFunds("400000000000000000");

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

struct Balances {
  uint256_t aliceA, aliceB, bobA, bobB, bookA, bookB;
  bool operator==(const Balances&) const = default;
};

uint64_t nextMarket() {
  static uint64_t sequence = 0;
  return ++sequence;
}

struct Market {
  const std::string path;
  const Options options;
  Blockchain chain;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  int64_t height = kLegacy;
  int reloads = 0;

  explicit Market(const std::string& name)
    : path(SDKTestSuite::createTestDumpPath(name + std::to_string(nextMarket()))), options(SDKTestSuite::getOptionsForTest(path)),
      chain(options, path) {
    for (const auto& who : {kAlice, kBob}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    }
    for (const auto& where : {kTokenA, kTokenB, kBook}) {
      auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
      native->contractType = ContractType::CPP;
      accounts.emplace(where, std::move(native));
    }
    contracts.emplace(kTokenA, std::make_unique<ERC20>("A", "A", uint8_t(8), kSupply, kTokenA, kAlice, options.getChainID()));
    contracts.emplace(kTokenB, std::make_unique<ERC20>("B", "B", uint8_t(8), kSupply, kTokenB, kAlice, options.getChainID()));
    contracts.emplace(kBook, std::make_unique<OrderBook>(kTokenA, "A", uint8_t(8), kTokenB, "B", uint8_t(8),
                                                        kBook, kAlice, options.getChainID()));
    for (const auto& asset : {kTokenA, kTokenB}) {
      ok(kAlice, asset, call("transfer(address,uint256)", kBob, kBobFunds));
      for (const auto& who : {kAlice, kBob}) ok(who, asset, call("approve(address,uint256)", kBook, kSupply));
    }
  }

  std::optional<std::string> run(const Address& from, const Address& to, const Bytes& input) {
    auto ctx = ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(height).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(from).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    ContractHost host(nullptr, chain.storage(), Hash{}, ctx);
    Gas gas(10'000'000);
    std::optional<std::string> error;
    try {
      host.stage(EncodedCallMessage(from, to, gas, uint256_t(0), input));
    } catch (const std::exception& failure) {
      error = std::string(failure.what());
    }
    host.finalize(error ? ContractHost::Outcome::Failure : ContractHost::Outcome::Success);
    return error;
  }

  void ok(const Address& from, const Address& to, const Bytes& input) {
    const auto error = run(from, to, input);
    INFO("body error: " << error.value_or(std::string()));
    REQUIRE_FALSE(error.has_value());
  }

  std::optional<std::string> order(const Address& from, const std::string& name, const uint256_t& amount,
                                   const uint256_t& price) {
    return run(from, kBook, call(name + "(uint256,uint256)", amount, price));
  }

  void place(const Address& from, const std::string& name, const uint256_t& amount, const uint256_t& price) {
    const auto error = order(from, name, amount, price);
    INFO(name << " error: " << error.value_or(std::string()));
    REQUIRE_FALSE(error.has_value());
  }

  std::optional<std::string> cancel(const Address& from, const std::string& name, uint64_t id) {
    return run(from, kBook, call(name + "(uint256)", uint256_t(id)));
  }

  OrderBook& book() { return static_cast<OrderBook&>(*contracts.at(kBook)); }

  uint256_t balance(const Address& asset, const Address& who) {
    return dynamic_cast<ERC20&>(*contracts.at(asset)).balanceOf(who);
  }

  Balances balances() {
    return {balance(kTokenA, kAlice), balance(kTokenB, kAlice), balance(kTokenA, kBob),
            balance(kTokenB, kBob), balance(kTokenA, kBook), balance(kTokenB, kBook)};
  }

  // Replaces the book with one loaded from its dump. `tick` optionally replaces
  // the persisted tick size: older versions accepted asset B with fewer than
  // 8 decimals, whose tick is below the 10^4 precision.
  void reload(std::optional<uint64_t> tick = std::nullopt) {
    DB db(path + "/book-" + std::to_string(++reloads));
    DBBatch batch = static_cast<const BaseContract&>(book()).dump();
    if (tick) {
      batch.push_back(StrConv::stringToBytes("tickSize_"), UintConv::uint256ToBytes(uint256_t(*tick)),
                      book().getDBPrefix());
    }
    REQUIRE(db.putBatch(batch));
    contracts.at(kBook) = std::make_unique<OrderBook>(kBook, db);
    if (tick) REQUIRE(book().getTickSize() == *tick);
  }
};

uint64_t idOf(const Order& order) { return static_cast<uint64_t>(std::get<0>(order)); }
uint256_t amountOf(const Order& order) { return std::get<3>(order); }

} // namespace zero_price_book

TEST_CASE("A zero-price limit order is accepted at the last legacy height and rejected after it",
          "[regression][orderbook]") {
  using namespace zero_price_book;
  Market market("bookReject");
  // Last legacy height: both sides are accepted, as before.
  market.place(kBob, "addBidLimitOrder", 2, 0);
  REQUIRE(market.book().getBids().size() == 1);
  REQUIRE_FALSE(market.cancel(kBob, "delBidLimitOrder", 0).has_value());
  market.place(kAlice, "addAskLimitOrder", 2, 0);
  REQUIRE(market.book().getAsks().size() == 1);
  REQUIRE_FALSE(market.cancel(kAlice, "delAskLimitOrder", 1).has_value());

  market.height = kActive;
  const auto before = market.balances();
  const auto next = market.book().getNextOrderID();
  for (const std::string name : {"addBidLimitOrder", "addAskLimitOrder"}) {
    CAPTURE(name);
    const auto error = market.order(kAlice, name, 2, 0);
    REQUIRE(error.has_value());
    CHECK_THAT(*error, Catch::Matchers::ContainsSubstring("OrderBook::" + name + ": ZERO_PRICE"));
  }
  CHECK(market.balances() == before);
  CHECK(market.book().getNextOrderID() == next);
  CHECK(market.book().getBids().empty());
  CHECK(market.book().getAsks().empty());
  // The market functions ignore their price argument; zero stays valid there.
  market.place(kAlice, "addAskLimitOrder", 2, 3);
  market.place(kBob, "addBidMarketOrder", 2, 0);
  CHECK(market.book().getAsks().empty());
  market.place(kBob, "addBidLimitOrder", 2, 3);
  market.place(kAlice, "addAskMarketOrder", 2, 0);
  CHECK(market.book().getBids().empty());
}

TEST_CASE("An old zero-price ask blocks no market bid, is never sold for nothing and can be cancelled",
          "[regression][orderbook]") {
  using namespace zero_price_book;
  const bool reloaded = GENERATE(false, true);
  CAPTURE(reloaded);
  Market market("bookAsk");
  const auto start = market.balances();
  market.place(kAlice, "addAskLimitOrder", 3, 0); // id 0
  market.place(kAlice, "addAskLimitOrder", 5, 7); // id 1
  market.place(kAlice, "addAskLimitOrder", 4, 9); // id 2
  // Last legacy height: every market bid divides by the zero price and fails.
  CHECK(market.order(kBob, "addBidMarketOrder", 5, 0).has_value());
  if (reloaded) market.reload();

  market.height = kActive;
  // Market bid: passes the old order and buys the 5 lots at price 7.
  market.place(kBob, "addBidMarketOrder", 5, 0);
  auto now = market.balances();
  CHECK(now.bobA == start.bobA + 5 * kLot);
  CHECK(now.bobB == start.bobB - 35);
  CHECK(now.aliceB == start.aliceB + 35);
  CHECK(market.book().getLastPrice() == 7);

  // Limit bid: buys the 4 lots at price 9 and rests with the other 2. Bob does
  // not receive the 3 free lots, although a bid at 10 crosses price 0.
  market.place(kBob, "addBidLimitOrder", 6, 10); // id 4
  now = market.balances();
  CHECK(now.bobA == start.bobA + 9 * kLot);
  CHECK(now.bobB == start.bobB - 35 - 36 - 20);
  CHECK(now.aliceB == start.aliceB + 35 + 36);
  CHECK(now.bookB == 20);
  auto asks = market.book().getAsks();
  REQUIRE(asks.size() == 1);
  CHECK(idOf(asks[0]) == 0);
  CHECK(amountOf(asks[0]) == 3);
  auto bids = market.book().getBids();
  REQUIRE(bids.size() == 1);
  CHECK(amountOf(bids[0]) == 2);

  // With only the old ask left a market bid finds nothing: no error, no move.
  market.place(kBob, "addBidMarketOrder", 1, 0);
  CHECK(market.balances() == now);

  // Only the owner can cancel, and gets exactly the escrowed 3 lots.
  const auto refused = market.cancel(kBob, "delAskLimitOrder", 0);
  REQUIRE(refused.has_value());
  CHECK_THAT(*refused, Catch::Matchers::ContainsSubstring("INVALID_OWNER"));
  CHECK_FALSE(market.cancel(kAlice, "delAskLimitOrder", 0).has_value());
  CHECK_FALSE(market.cancel(kBob, "delBidLimitOrder", 4).has_value());
  const auto end = market.balances();
  CHECK(end.aliceA == start.aliceA - 9 * kLot);
  CHECK(end.bobB == start.bobB - 71);
  CHECK(end.bookA == 0);
  CHECK(end.bookB == 0);
  CHECK(market.book().getAsks().empty());
  CHECK(market.book().getBids().empty());
}

TEST_CASE("An old zero-price bid takes no asset for nothing and can be cancelled",
          "[regression][orderbook]") {
  using namespace zero_price_book;
  const bool reloaded = GENERATE(false, true);
  CAPTURE(reloaded);
  Market market("bookBid");
  const auto start = market.balances();
  // Last legacy height: a zero-price bid takes a market ask for nothing.
  market.place(kBob, "addBidLimitOrder", 1, 0); // id 0
  market.place(kAlice, "addAskMarketOrder", 1, 0);
  CHECK(market.balances().bobA == start.bobA + kLot);
  CHECK(market.balances().aliceB == start.aliceB);

  market.place(kBob, "addBidLimitOrder", 4, 0); // id 2
  market.place(kBob, "addBidLimitOrder", 2, 6); // id 3
  if (reloaded) market.reload();
  const auto placed = market.balances();
  CHECK(placed.bookB == 12);

  market.height = kActive;
  // Sells 2 lots to the paying bid; the other 3 lots are refunded.
  market.place(kAlice, "addAskMarketOrder", 5, 0);
  auto now = market.balances();
  CHECK(now.aliceA == placed.aliceA - 2 * kLot);
  CHECK(now.aliceB == placed.aliceB + 12);
  CHECK(now.bobA == placed.bobA + 2 * kLot);
  CHECK(now.bookA == 0);
  CHECK(now.bookB == 0);
  // Only the zero-price bid is left: a market ask is refunded in full.
  market.place(kAlice, "addAskMarketOrder", 4, 0);
  CHECK(market.balances() == now);
  const auto bids = market.book().getBids();
  REQUIRE(bids.size() == 1);
  CHECK(idOf(bids[0]) == 2);
  CHECK(amountOf(bids[0]) == 4);
  // Its escrow is zero; the owner can still remove it.
  CHECK_FALSE(market.cancel(kBob, "delBidLimitOrder", 2).has_value());
  CHECK(market.book().getBids().empty());
  CHECK(market.balances() == now);
}

TEST_CASE("A payment that rounds down to zero is treated like a zero price",
          "[regression][orderbook]") {
  using namespace zero_price_book;
  // tick 10: `amount` lots at `price` pay amount * price / 1000, rounded down.
  Market market("bookRound");
  market.reload(10);
  market.place(kAlice, "addAskLimitOrder", 999, 1); // id 0, pays 0
  market.place(kBob, "addBidLimitOrder", 3, 1);     // id 1, takes 3 lots for nothing at the legacy height
  REQUIRE(market.book().getBids().empty());
  REQUIRE(amountOf(market.book().getFirstAsk()) == 996);

  market.height = kActive;
  const auto start = market.balances();
  SECTION("new orders") {
    for (const std::string name : {"addBidLimitOrder", "addAskLimitOrder"}) {
      CAPTURE(name);
      const auto error = market.order(kAlice, name, 999, 1);
      REQUIRE(error.has_value());
      CHECK_THAT(*error, Catch::Matchers::ContainsSubstring("OrderBook::" + name + ": ZERO_PAYMENT"));
    }
    CHECK(market.balances() == start);
    // One lot more pays 1 and is accepted.
    market.place(kAlice, "addBidLimitOrder", 1000, 1);
    CHECK(market.balances().bookB == start.bookB + 1);
    market.place(kAlice, "addAskLimitOrder", 1000, 2);
    CHECK(market.balances().bookA == start.bookA + 1000 * kLot);
  }
  SECTION("a resting order that pays nothing is passed over") {
    market.place(kAlice, "addAskLimitOrder", 1000, 2); // id 2, pays 2
    market.place(kBob, "addBidLimitOrder", 1000, 2);   // id 3
    const auto now = market.balances();
    CHECK(now.bobA == start.bobA + 1000 * kLot);
    CHECK(now.bobB == start.bobB - 2);
    CHECK(amountOf(market.book().getFirstAsk()) == 996);
    CHECK_FALSE(market.cancel(kAlice, "delAskLimitOrder", 0).has_value());
    CHECK(market.balances().bookA == 0);
  }
  SECTION("a small fill of a paying order moves nothing when its own payment is zero") {
    REQUIRE_FALSE(market.cancel(kAlice, "delAskLimitOrder", 0).has_value());
    market.place(kAlice, "addAskLimitOrder", 1000, 1); // id 2, pays 1 in full
    const auto before = market.balances();
    market.place(kBob, "addBidLimitOrder", 500, 3);    // id 3, escrows 1; 500 lots at price 1 would pay 0
    auto now = market.balances();
    CHECK(now.bobA == before.bobA);
    CHECK(now.bookB == 1);
    REQUIRE(market.book().getBids().size() == 1);
    // Selling 100 lots into that bid would pay 0: refunded.
    market.place(kAlice, "addAskMarketOrder", 100, 0);
    CHECK(market.balances() == now);
    CHECK_FALSE(market.cancel(kBob, "delBidLimitOrder", 3).has_value());
    CHECK(market.balances() == before);
  }
}
