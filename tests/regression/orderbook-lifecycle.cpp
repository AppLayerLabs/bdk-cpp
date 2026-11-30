// SPDX-License-Identifier: MIT

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/templates/orderbook/orderbook.h"
#include "contract/templates/standards/erc20.h"
#include "core/blockchain.h"
#include "utils/strconv.h"

#include "../sdktestsuite.hpp"

namespace {

Bytes orderInput(const std::string& signature) {
  auto input = Utils::makeBytes(Utils::sha3(StrConv::stringToBytes(signature)));
  input.resize(4);
  return input;
}

DBBatch dumpBook(const OrderBook& book) {
  return static_cast<const BaseContract&>(book).dump();
}

struct OrderState {
  std::vector<DBEntry> rows;
  uint256_t next;
  uint256_t spread;
  uint256_t last;
  std::vector<Order> bids;
  std::vector<Order> asks;
  uint256_t ownerA;
  uint256_t ownerB;
  uint256_t bookA;
  uint256_t bookB;
};

bool sameRows(const std::vector<DBEntry>& a, const std::vector<DBEntry>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].key != b[i].key || a[i].value != b[i].value) return false;
  }
  return true;
}

bool sameState(const OrderState& a, const OrderState& b) {
  return sameRows(a.rows, b.rows) && a.next == b.next &&
    a.spread == b.spread && a.last == b.last && a.bids == b.bids &&
    a.asks == b.asks && a.ownerA == b.ownerA && a.ownerB == b.ownerB &&
    a.bookA == b.bookA && a.bookB == b.bookB;
}

struct OrderLifecycle {
  const Address sender{Hex::toBytes("0x0000000000000000000000000000000000000b01")};
  const Address bookAddress{Hex::toBytes("0x0000000000000000000000000000000000000b02")};
  const Address assetA{Hex::toBytes("0x0000000000000000000000000000000000000b03")};
  const Address assetB{Hex::toBytes("0x0000000000000000000000000000000000000b04")};
  const std::string path{SDKTestSuite::createTestDumpPath("orderLifecycle")};
  const Options options{SDKTestSuite::getOptionsForTest(path)};
  Blockchain chain{options, path};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;

  OrderLifecycle() {
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1000000000000000000ULL), uint64_t(0)));
    for (const auto& address : {bookAddress, assetA, assetB}) {
      auto native = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
      native->contractType = ContractType::CPP;
      accounts.emplace(address, std::move(native));
    }
    const uint256_t supply("2000000000000000000");
    contracts.emplace(assetA, std::make_unique<ERC20>("A_Token", "TKN_A", uint8_t(18),
      supply, assetA, sender, options.getChainID()));
    contracts.emplace(assetB, std::make_unique<ERC20>("B_Token", "TKN_B", uint8_t(18),
      supply, assetB, sender, options.getChainID()));
    contracts.emplace(bookAddress, std::make_unique<OrderBook>(
      assetA, "A_Token", uint8_t(18), assetB, "B_Token", uint8_t(18),
      bookAddress, sender, options.getChainID()));
  }

  auto context() {
    return ExecutionContext::Builder().storage(slots).accounts(accounts)
      .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
      .blockNumber(11).blockTimestamp(1).txIndex(0).blockCoinbase(Address{})
      .txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
  }

  OrderBook& book() { return static_cast<OrderBook&>(*contracts.at(bookAddress)); }
  ERC20& token(const Address& address) { return dynamic_cast<ERC20&>(*contracts.at(address)); }

  OrderState state() {
    OrderBook& current = book();
    return {dumpBook(current).getPuts(), current.getNextOrderID(), current.getSpread(),
      current.getLastPrice(), current.getBids(), current.getAsks(),
      token(assetA).balanceOf(sender), token(assetB).balanceOf(sender),
      token(assetA).balanceOf(bookAddress), token(assetB).balanceOf(bookAddress)};
  }

  OrderState call(const Address& target, Bytes input, ContractHost::Outcome outcome) {
    auto ctx = context();
    ContractHost host(nullptr, chain.storage(), Hash{}, ctx);
    Gas gas(30'000'000);
    host.stage(EncodedCallMessage(sender, target, gas, uint256_t(0), input));
    const auto staged = state();
    host.finalize(outcome);
    return staged;
  }

  void approve(const Address& asset) {
    auto input = orderInput("approve(address,uint256)");
    Utils::appendBytes(input, ABI::Encoder::encodeData<Address, uint256_t>(
      bookAddress, uint256_t("2000000000000000000")));
    (void)call(asset, input, ContractHost::Outcome::Success);
  }

  OrderState order(const char* signature, const uint256_t& amount, const uint256_t& price,
                   ContractHost::Outcome outcome) {
    auto input = orderInput(signature);
    Utils::appendBytes(input, ABI::Encoder::encodeData<uint256_t, uint256_t>(amount, price));
    return call(bookAddress, input, outcome);
  }
};

void exercise(OrderLifecycle& fixture, bool restored) {
  INFO("restored=" << restored);
  const uint256_t bidPrice = restored ? uint256_t(110) : uint256_t(100);
  const uint256_t restingAskPrice = restored ? uint256_t(115) : uint256_t(120);
  const auto start = fixture.state();
  const auto failedBid = fixture.order("addBidLimitOrder(uint256,uint256)", uint256_t(1000), bidPrice,
                                      ContractHost::Outcome::Failure);
  REQUIRE(failedBid.next == start.next + 1);
  REQUIRE(failedBid.bids.size() == start.bids.size() + 1);
  REQUIRE_FALSE(sameRows(failedBid.rows, start.rows));
  REQUIRE(sameState(fixture.state(), start));

  const auto committedBid = fixture.order("addBidLimitOrder(uint256,uint256)", uint256_t(1000), bidPrice,
                                         ContractHost::Outcome::Success);
  REQUIRE(committedBid.next == start.next + 1);
  const auto withBid = fixture.state();
  REQUIRE(sameState(withBid, committedBid));
  REQUIRE(withBid.bids.size() == start.bids.size() + 1);

  const auto failedAsk = fixture.order("addAskLimitOrder(uint256,uint256)", uint256_t(700), restingAskPrice,
                                      ContractHost::Outcome::Failure);
  REQUIRE(failedAsk.next == withBid.next + 1);
  REQUIRE(failedAsk.asks.size() == withBid.asks.size() + 1);
  REQUIRE(failedAsk.spread != withBid.spread);
  REQUIRE(sameState(fixture.state(), withBid));

  const auto committedAsk = fixture.order("addAskLimitOrder(uint256,uint256)", uint256_t(700), restingAskPrice,
                                         ContractHost::Outcome::Success);
  const auto withAsk = fixture.state();
  REQUIRE(sameState(withAsk, committedAsk));
  REQUIRE(withAsk.asks.size() == withBid.asks.size() + 1);
  REQUIRE(withAsk.spread != withBid.spread);

  const auto failedCross = fixture.order("addAskLimitOrder(uint256,uint256)", uint256_t(150), uint256_t(100),
                                        ContractHost::Outcome::Failure);
  REQUIRE(failedCross.last != withAsk.last);
  REQUIRE_FALSE(sameRows(failedCross.rows, withAsk.rows));
  REQUIRE(sameState(fixture.state(), withAsk));

  const auto committedCross = fixture.order("addAskLimitOrder(uint256,uint256)", uint256_t(150), uint256_t(100),
                                           ContractHost::Outcome::Success);
  REQUIRE(sameState(fixture.state(), committedCross));
  REQUIRE(committedCross.last != withAsk.last);
}

} // namespace

TEST_CASE("I OrderBook persistent fields revert and commit on new and restored API paths",
          "[orderbook-lifecycle]") {
  OrderLifecycle fixture;
  fixture.approve(fixture.assetA);
  fixture.approve(fixture.assetB);
  exercise(fixture, false);

  DB database(fixture.path + "/book");
  const auto beforeLoad = fixture.state();
  REQUIRE(database.putBatch(dumpBook(fixture.book())));
  fixture.contracts.at(fixture.bookAddress) = std::make_unique<OrderBook>(
    fixture.bookAddress, database);
  REQUIRE(sameState(fixture.state(), beforeLoad));
  exercise(fixture, true);

  const auto beforeSecondLoad = fixture.state();
  REQUIRE(database.putBatch(dumpBook(fixture.book())));
  OrderBook loaded(fixture.bookAddress, database);
  REQUIRE(sameRows(dumpBook(loaded).getPuts(), beforeSecondLoad.rows));
}
