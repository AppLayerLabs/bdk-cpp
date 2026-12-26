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
//   * an order takes its ID before the first external call, so an order that a
//     token places while it is called gets another ID (order-ID defect found in
//     earlier versions: there, cancelling one of the two deleted both).
// At height L everything behaves as before (pinned below).
//
// After L a market bid takes the lots asked
// for, spends at most the buyer's balance and never pays more than its price
// argument (0 = no limit). At L it still fails when the best ask is larger than
// the bid or its price is above 1.0 (price 10'000).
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

#include <evmone/evmone.h>

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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

// A token that places an order in the book while one of its transfers runs.
// balanceOf reports 2^248 plus everything that transferFrom moved, so the book
// sees its deposits arrive; transfer and transferFrom return true. A
// 32-byte call stores a mode that applies to the next transfer only:
//   1  call the book with `nested`
//   2  the same, and then report a failed transfer
Bytes callbackToken(const Bytes& nested) {
  Bytes code;
  std::map<std::string, size_t> labels;
  std::vector<std::pair<size_t, std::string>> jumps;
  const auto op = [&](std::initializer_list<int> bytes) {
    for (const int byte : bytes) code.push_back(static_cast<uint8_t>(byte));
  };
  const auto push = [&](const Bytes& bytes) {
    code.push_back(static_cast<uint8_t>(0x5f + bytes.size()));
    Utils::appendBytes(code, bytes);
  };
  const auto jumpIf = [&](const std::string& label) {
    op({0x61, 0, 0, 0x57});
    jumps.emplace_back(code.size() - 3, label);
  };
  const auto label = [&](const std::string& name) {
    labels[name] = code.size();
    op({0x5b});
  };
  op({0x36, 0x60, 0x20, 0x14}); jumpIf("mode");
  op({0x5f, 0x35, 0x60, 0xe0, 0x1c, 0x80});
  push(call("balanceOf(address)")); op({0x14}); jumpIf("balance");
  op({0x80}); push(call("transfer(address,uint256)")); op({0x14}); jumpIf("transfer");
  push(call("transferFrom(address,address,uint256)")); op({0x14, 0x15}); jumpIf("true");
  op({0x60, 0x44, 0x35, 0x60, 0x01, 0x54, 0x01, 0x60, 0x01, 0x55});
  label("true");
  op({0x60, 0x01, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3});
  label("mode");
  op({0x5f, 0x35, 0x5f, 0x55, 0x00});
  label("balance");
  op({0x60, 0x01, 0x60, 0xf8, 0x1b, 0x60, 0x01, 0x54, 0x01, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3});
  label("transfer");
  op({0x5f, 0x54, 0x80, 0x15}); jumpIf("true");
  op({0x5f, 0x5f, 0x55});
  // Write `nested` (selector and two words) to memory and CALL the book.
  for (size_t from = 0; from < nested.size(); from += 32) {
    Bytes word(nested.begin() + from, nested.begin() + std::min(from + 32, nested.size()));
    word.resize(32, 0);
    push(word); op({0x60, static_cast<int>(from), 0x52});
  }
  op({0x5f, 0x5f, 0x60, static_cast<int>(nested.size()), 0x5f, 0x5f});
  push(Bytes(kBook.begin(), kBook.end())); op({0x5a, 0xf1, 0x15}); jumpIf("fail");
  op({0x60, 0x01, 0x14}); jumpIf("true");
  op({0x5f, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3});
  label("fail");
  op({0x5f, 0x5f, 0xfd});
  for (const auto& [where, name] : jumps) {
    code[where] = static_cast<uint8_t>(labels.at(name) >> 8);
    code[where + 1] = static_cast<uint8_t>(labels.at(name));
  }
  return code;
}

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
  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  int64_t height = kLegacy;
  int reloads = 0;

  // `tokenB` optionally replaces asset B with EVM code.
  explicit Market(const std::string& name, const Bytes& tokenB = Bytes())
    : path(SDKTestSuite::createTestDumpPath(name + std::to_string(nextMarket()))), options(SDKTestSuite::getOptionsForTest(path)),
      chain(options, path) {
    for (const auto& who : {kAlice, kBob}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    }
    for (const auto& where : {kTokenA, kTokenB, kBook}) {
      auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
      if (where == kTokenB && !tokenB.empty()) {
        auto shared = std::make_shared<Bytes>(tokenB);
        native->code = shared;
        native->codeHash = Utils::sha3(*shared);
        native->contractType = ContractType::EVM;
        code.emplace(Utils::sha3(*shared), shared);
      } else {
        native->contractType = ContractType::CPP;
      }
      accounts.emplace(where, std::move(native));
    }
    contracts.emplace(kTokenA, std::make_unique<ERC20>("A", "A", uint8_t(8), kSupply, kTokenA, kAlice, options.getChainID()));
    if (tokenB.empty()) contracts.emplace(kTokenB, std::make_unique<ERC20>("B", "B", uint8_t(8), kSupply, kTokenB, kAlice, options.getChainID()));
    contracts.emplace(kBook, std::make_unique<OrderBook>(kTokenA, "A", uint8_t(8), kTokenB, "B", uint8_t(8),
                                                        kBook, kAlice, options.getChainID()));
    for (const auto& asset : {kTokenA, kTokenB}) {
      if (!contracts.contains(asset)) continue;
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
    ContractHost host(vm.get(), chain.storage(), Hash{}, ctx);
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
  // Zero stays valid for market orders: "no limit" for a bid, ignored for an ask.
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

TEST_CASE("An order placed during a token transfer gets its own ID after the last legacy height",
          "[regression][orderbook][orderbook-ids]") {
  using namespace zero_price_book;
  const int64_t height = GENERATE(kLegacy, kActive);
  const bool active = height == kActive;
  CAPTURE(height);
  const auto arm = [](Market& market, uint64_t mode) {
    market.ok(kAlice, kTokenB, ABI::Encoder::encodeData(uint256_t(mode)));
  };
  // The token owns the nested order. When it is an ask, its escrow is 2 lots of asset A.
  const auto fund = [](Market& market) {
    market.ok(kAlice, kTokenA, call("transfer(address,uint256)", kTokenB, uint256_t(2 * kLot)));
    market.ok(kTokenB, kTokenA, call("approve(address,uint256)", kBook, kSupply));
  };

  SECTION("nested ask during a limit ask: each owner gets its own escrow back") {
    Market market("bookAskIds",
                  callbackToken(call("addAskLimitOrder(uint256,uint256)", uint256_t(2), uint256_t(9))));
    fund(market);
    const auto aliceStart = market.balance(kTokenA, kAlice);
    market.height = height;
    market.place(kBob, "addBidLimitOrder", 5, 7); // id 0
    arm(market, 1);
    // Fills 5 lots; paying Alice makes the token place its ask; 3 lots rest.
    market.place(kAlice, "addAskLimitOrder", 8, 7);
    CHECK(market.book().getNextOrderID() == 3);
    const auto asks = market.book().getAsks();
    REQUIRE(asks.size() == 2);
    CHECK(std::get<2>(asks[0]) == kAlice);
    CHECK(amountOf(asks[0]) == 3);
    CHECK(idOf(asks[0]) == 1);
    CHECK(std::get<2>(asks[1]) == kTokenB);
    CHECK(amountOf(asks[1]) == 2);
    CHECK(idOf(asks[1]) == (active ? 2 : 1));
    CHECK(market.balance(kTokenA, kBook) == 5 * kLot);

    CHECK_FALSE(market.cancel(kAlice, "delAskLimitOrder", 1).has_value());
    CHECK(market.balance(kTokenA, kAlice) == aliceStart - 5 * kLot);
    // The defect: Alice's cancellation also deleted the token's order, whose
    // 2 lots then belong to no order.
    CHECK(market.book().getAsks().size() == (active ? 1 : 0));
    CHECK(market.balance(kTokenA, kBook) == 2 * kLot);
    if (active) {
      CHECK_FALSE(market.cancel(kTokenB, "delAskLimitOrder", 2).has_value());
      CHECK(market.balance(kTokenA, kTokenB) == 2 * kLot);
      CHECK(market.balance(kTokenA, kBook) == 0);
      CHECK(market.book().getAsks().empty());
    }
  }
  SECTION("nested bid during a limit bid") {
    Market market("bookBidIds",
                  callbackToken(call("addBidLimitOrder(uint256,uint256)", uint256_t(2), uint256_t(3))));
    market.height = height;
    market.place(kAlice, "addAskLimitOrder", 5, 7); // id 0
    arm(market, 1);
    market.place(kBob, "addBidLimitOrder", 8, 7);
    CHECK(market.book().getNextOrderID() == 3);
    const auto bids = market.book().getBids();
    REQUIRE(bids.size() == 2);
    CHECK(std::get<2>(bids[0]) == kBob);
    CHECK(idOf(bids[0]) == 1);
    CHECK(std::get<2>(bids[1]) == kTokenB);
    CHECK(idOf(bids[1]) == (active ? 2 : 1));
    CHECK_FALSE(market.cancel(kBob, "delBidLimitOrder", 1).has_value());
    CHECK(market.book().getBids().size() == (active ? 1 : 0));
  }
  SECTION("nested ask during market orders") {
    Market market("bookMarketIds",
                  callbackToken(call("addAskLimitOrder(uint256,uint256)", uint256_t(1), uint256_t(9))));
    fund(market);
    market.height = height;
    market.place(kBob, "addBidLimitOrder", 5, 7); // id 0
    arm(market, 1);
    market.place(kAlice, "addAskMarketOrder", 5, 0); // id 1
    CHECK(market.book().getNextOrderID() == 3);
    REQUIRE(market.book().getAsks().size() == 1);
    CHECK(idOf(market.book().getFirstAsk()) == (active ? 2 : 1));
    CHECK_FALSE(market.cancel(kTokenB, "delAskLimitOrder", active ? 2 : 1).has_value());

    market.place(kAlice, "addAskLimitOrder", 5, 7); // id 3
    arm(market, 1);
    market.place(kBob, "addBidMarketOrder", 5, 0); // id 4
    CHECK(market.book().getNextOrderID() == 6);
    REQUIRE(market.book().getAsks().size() == 1);
    CHECK(idOf(market.book().getFirstAsk()) == (active ? 5 : 4));
  }
  SECTION("a failed order gives its ID back, also after a nested order") {
    Market market("bookRollbackIds",
                  callbackToken(call("addAskLimitOrder(uint256,uint256)", uint256_t(2), uint256_t(9))));
    fund(market);
    market.height = height;
    market.place(kBob, "addBidLimitOrder", 5, 7); // id 0
    const auto balance = market.balance(kTokenA, kAlice);
    arm(market, 2);
    // The nested order is placed, then the token reports a failed payment.
    CHECK(market.order(kAlice, "addAskLimitOrder", 8, 7).has_value());
    CHECK(market.book().getNextOrderID() == 1);
    CHECK(market.book().getAsks().empty());
    REQUIRE(market.book().getBids().size() == 1);
    CHECK(amountOf(market.book().getFirstBid()) == 5);
    CHECK(market.balance(kTokenA, kAlice) == balance);
    CHECK(market.balance(kTokenA, kTokenB) == 2 * kLot);
    CHECK(market.balance(kTokenA, kBook) == 0);
    // A refused order does not use an ID either, and the next one takes it.
    CHECK(market.order(kBob, "addAskMarketOrder", kBobFunds, 0).has_value());
    CHECK(market.book().getNextOrderID() == 1);
    market.ok(kAlice, kTokenB, ABI::Encoder::encodeData(uint256_t(0)));
    market.place(kAlice, "addAskLimitOrder", 1, 20);
    CHECK(idOf(market.book().getFirstAsk()) == 1);
  }
}

TEST_CASE("Ordinary orders keep the same IDs before and after the last legacy height",
          "[regression][orderbook][orderbook-ids]") {
  using namespace zero_price_book;
  const int64_t height = GENERATE(kLegacy, kActive);
  CAPTURE(height);
  Market market("bookPlainIds");
  market.height = height;
  market.place(kAlice, "addAskLimitOrder", 5, 7);  // id 0
  market.place(kBob, "addBidLimitOrder", 8, 7);    // id 1, 3 lots rest
  CHECK(idOf(market.book().getFirstBid()) == 1);
  market.place(kAlice, "addAskMarketOrder", 1, 0); // id 2
  market.place(kAlice, "addAskLimitOrder", 4, 9);  // id 3
  CHECK(idOf(market.book().getFirstAsk()) == 3);
  market.place(kBob, "addBidMarketOrder", 4, 0);   // id 4
  market.place(kBob, "addBidLimitOrder", 1, 8);    // id 5
  CHECK(idOf(market.book().getFirstBid()) == 5);
  CHECK(market.book().getNextOrderID() == 6);
}

TEST_CASE("A market bid buys what it asks for whatever the size and price of the best ask",
          "[regression][market-bid]") {
  using namespace zero_price_book;
  struct Case { std::string label; uint64_t ask; uint64_t price; uint64_t bid; };
  const auto c = GENERATE(Case{"ask larger than the bid at 1.0", 10, 10'000, 4}, Case{"price 2.5", 5, 25'000, 5},
                          Case{"larger ask at 2.5", 9, 25'000, 5}, Case{"larger ask at a low price", 9, 7, 5});
  CAPTURE(c.label);
  Market market("bookBuy");
  market.place(kAlice, "addAskLimitOrder", c.ask, c.price);
  const auto start = market.balances();
  // Last legacy height: every one of these purchases fails and changes nothing.
  CHECK(market.order(kBob, "addBidMarketOrder", c.bid, 0).has_value());
  CHECK(market.balances() == start);

  market.height = kActive;
  market.place(kBob, "addBidMarketOrder", c.bid, 0);
  const auto now = market.balances();
  CHECK(now.bobA == start.bobA + c.bid * kLot);
  CHECK(now.bobB == start.bobB - c.bid * c.price);
  CHECK(now.aliceB == start.aliceB + c.bid * c.price);
  CHECK(now.bookA == (c.ask - c.bid) * kLot);
  CHECK(now.bookB == 0);
  CHECK(market.book().getLastPrice() == c.price);
  CHECK(market.book().getBids().empty());
  const auto asks = market.book().getAsks();
  REQUIRE(asks.size() == (c.ask == c.bid ? 0 : 1));
  if (!asks.empty()) CHECK(amountOf(asks[0]) == c.ask - c.bid);
}

TEST_CASE("A market bid never pays more than its highest price",
          "[regression][market-bid]") {
  using namespace zero_price_book;
  struct Case { uint64_t limit; uint64_t lots; uint64_t paid; };
  // Asks: 3 at 7, 5 at 9, 4 at 20. The bid asks for 10 lots.
  const auto c = GENERATE(Case{0, 10, 21 + 45 + 40}, Case{20, 10, 21 + 45 + 40}, Case{19, 8, 21 + 45},
                          Case{9, 8, 21 + 45}, Case{8, 3, 21}, Case{7, 3, 21}, Case{6, 0, 0});
  CAPTURE(c.limit);
  Market market("bookLimit");
  market.height = kActive;
  market.place(kAlice, "addAskLimitOrder", 3, 7);
  market.place(kAlice, "addAskLimitOrder", 5, 9);
  market.place(kAlice, "addAskLimitOrder", 4, 20);
  const auto start = market.balances();
  market.place(kBob, "addBidMarketOrder", 10, c.limit);
  const auto now = market.balances();
  CHECK(now.bobA == start.bobA + c.lots * kLot);
  CHECK(now.bobB == start.bobB - c.paid); // the price of the asks, not the limit
  CHECK(now.aliceB == start.aliceB + c.paid);
  CHECK(now.bookA == (12 - c.lots) * kLot);
  CHECK(now.bookB == 0);
  // What was not bought is dropped: nothing rests in the book.
  CHECK(market.book().getBids().empty());
}

TEST_CASE("A market bid spends at most the buyer's balance",
          "[regression][market-bid]") {
  using namespace zero_price_book;
  Market market("bookFunds");
  const auto leaveBob = [&](uint64_t funds) {
    const auto have = market.balance(kTokenB, kBob);
    market.ok(kBob, kTokenB, call("transfer(address,uint256)", kAlice, have - funds));
  };
  SECTION("a balance that pays for a part of the order") {
    market.place(kAlice, "addAskLimitOrder", 3, 7);
    market.place(kAlice, "addAskLimitOrder", 5, 9);
    leaveBob(50);
    const auto start = market.balances();
    // Last legacy height: 8 lots needed a balance of 8 * tick, whatever they cost.
    const auto refused = market.order(kBob, "addBidMarketOrder", 8, 0);
    REQUIRE(refused.has_value());
    CHECK_THAT(*refused, Catch::Matchers::ContainsSubstring("INSUFFICIENT_BALANCE"));
    market.height = kActive;
    market.place(kBob, "addBidMarketOrder", 8, 0);
    const auto now = market.balances();
    CHECK(now.bobA == start.bobA + 6 * kLot); // 3 at 7, then 3 of the 5 at 9
    CHECK(now.bobB == 2);
    CHECK(amountOf(market.book().getFirstAsk()) == 2);
  }
  SECTION("no balance") {
    market.place(kAlice, "addAskLimitOrder", 3, 7);
    leaveBob(0);
    market.height = kActive;
    const auto start = market.balances();
    const auto next = market.book().getNextOrderID();
    const auto refused = market.order(kBob, "addBidMarketOrder", 1, 0);
    REQUIRE(refused.has_value());
    CHECK_THAT(*refused, Catch::Matchers::ContainsSubstring("INSUFFICIENT_BALANCE"));
    CHECK(market.balances() == start);
    CHECK(market.book().getNextOrderID() == next);
  }
  SECTION("an allowance below the cost fails the whole order") {
    market.place(kAlice, "addAskLimitOrder", 3, 7);
    market.place(kAlice, "addAskLimitOrder", 5, 9);
    market.ok(kBob, kTokenB, call("approve(address,uint256)", kBook, uint256_t(21)));
    market.height = kActive;
    const auto start = market.balances();
    CHECK(market.order(kBob, "addBidMarketOrder", 8, 0).has_value());
    CHECK(market.balances() == start);
    CHECK(market.book().getAsks().size() == 2);
    market.place(kBob, "addBidMarketOrder", 3, 0);
    CHECK(market.balances().bobB == start.bobB - 21);
  }
  SECTION("payments that are rounded down: the most lots the balance pays for") {
    market.reload(10); // `amount` lots at `price` pay amount * price / 1000
    market.place(kAlice, "addAskLimitOrder", 5000, 3);
    leaveBob(5);
    market.height = kActive;
    market.place(kBob, "addBidMarketOrder", 5000, 0);
    // 1999 * 3 / 1000 = 5 (rounded down); 2000 lots would cost 6.
    CHECK(amountOf(market.book().getFirstAsk()) == 5000 - 1999);
    CHECK(market.balance(kTokenB, kBob) == 0);
  }
  SECTION("the largest amount and price do not overflow") {
    const uint256_t huge = std::numeric_limits<uint256_t>::max();
    market.place(kAlice, "addAskLimitOrder", 3, 7);
    market.place(kAlice, "addAskLimitOrder", 1, huge);
    market.height = kActive;
    const auto start = market.balances();
    market.place(kBob, "addBidMarketOrder", huge, huge);
    CHECK(market.balances().bobA == start.bobA + 3 * kLot);
    CHECK(market.balances().bobB == start.bobB - 21);
    CHECK(market.book().getAsks().size() == 1);
  }
}

TEST_CASE("A token balance near the largest number does not overflow a market bid",
          "[regression][market-bid]") {
  using namespace zero_price_book;
  // This token reports a balance of at least 2^248 for everybody.
  Market market("bookSaturate", callbackToken(Bytes()));
  market.height = kActive;
  market.place(kAlice, "addAskLimitOrder", 5, 25'000);
  const auto start = market.balance(kTokenA, kBob);
  market.place(kBob, "addBidMarketOrder", 4, 0);
  CHECK(market.balance(kTokenA, kBob) == start + 4 * kLot);
  CHECK(amountOf(market.book().getFirstAsk()) == 1);
}
