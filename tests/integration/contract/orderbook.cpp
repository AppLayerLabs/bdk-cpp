/*
  Copyright (c) [2023-2024] [AppLayer Developers]

  This software is distributed under the MIT License.
  See the LICENSE.txt file in the project root for more information.
*/

#include "../../src/utils/db.h"
#include "../../src/contract/abi.h"
#include "../../src/utils/options.h"
#include "../../src/contract/contractmanager.h"
#include "../../src/libs/catch2/catch_amalgamated.hpp"

#include "../../src/contract/templates/orderbook/orderbook.h"
#include "../../sdktestsuite.hpp"

#include <filesystem>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <utility>

// tests/CMakeLists.txt generates this snapshot translation unit at configure
// time from the checked-out OrderBook sources. Consuming the snapshot keeps
// the source-text regressions bound to the tree that was actually built even
// though the Catch2 run-time sandbox does not expose the source checkout.
namespace bdk_test_snapshot {
const char* orderBookHeaderText();
const char* orderBookSourceText();
}  // namespace bdk_test_snapshot

namespace TORDERBOOK {
  std::string testDumpPath = Utils::getTestDumpPath();
  TEST_CASE("OrderBook Class", "[contract][orderbook]") {
    SECTION("Orderbook creation") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      REQUIRE(sdk.getState().getUserContractsSize() == 0);
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"),
                                                  std::string("TST"),
                                                  uint8_t(18),
                                                  uint256_t("1000000000000000000"));
      REQUIRE(sdk.getState().getUserContractsSize() == 1);
      REQUIRE(sdk.callViewFunction(askAddr, &ERC20::name) == "A_Token");
      REQUIRE(sdk.callViewFunction(askAddr, &ERC20::decimals) > 8);

      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"),
                                                  std::string("TST"),
                                                  uint8_t(18),
                                                  uint256_t("1000000000000000000"));
      REQUIRE(sdk.getState().getUserContractsSize() == 2);
      REQUIRE(sdk.callViewFunction(bidAddr, &ERC20::name) == "B_Token");

      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      REQUIRE(sdk.getState().getUserContractsSize() == 3);
    }

    SECTION("Orderbook add bid limit order") {
      // start the sdk environment
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      // create the ERC20 contract
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      // get decimals from the ERC20 contract
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
      // get bids
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(bids.size() == 3);
    }

    SECTION("Orderbook add ask limit order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      // get asks
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      // verify the number of bid orders
      REQUIRE(asks.size() == 3);
    }

    SECTION("Orderbook add bid and ask order limit to match a transaction") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      // get asks and bids
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(asks.size() == 0);
      REQUIRE(bids.size() == 0);
    }

    SECTION("Orderbook add ask and bid limit order to match a transaction") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      auto askAddrBalance = sdk.callViewFunction(askAddr, &ERC20::balanceOf, owner);
      // get bids
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      // verify the number of bid orders
      REQUIRE(asks.size() == 1);
      // get ask id
      uint256_t id = std::get<0>(*(asks.cbegin()));
      // delete bid order
      sdk.callFunction(orderBook, &OrderBook::delAskLimitOrder, id);
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("2000"), uint256_t("10000"));
      // verify balance
      auto bidAddrBalance = sdk.callViewFunction(bidAddr, &ERC20::balanceOf, owner);
      // add ask limit order again
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      // get asks and bids
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(asks.size() == 0);
      REQUIRE(bids.size() == 1);
    }

    SECTION("Orderbook delete bid limit order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
      // get bids
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(bids.size() == 1);
      // get bid id
      uint256_t id = std::get<0>(*(bids.cbegin()));
      // delete bid order
      sdk.callFunction(orderBook, &OrderBook::delBidLimitOrder, id);
      // verify the number of bid orders
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).size() == 0);
    }

    SECTION("Orderbook delete ask limit order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      // get bids
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      // verify the number of bid orders
      REQUIRE(asks.size() == 1);
      // get ask id
      uint256_t id = std::get<0>(*(asks.cbegin()));
      // delete bid order
      sdk.callFunction(orderBook, &OrderBook::delAskLimitOrder, id);
      // verify the number of bid orders
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 0);
    }

    SECTION("Orderbook add market order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add ask market order
      sdk.callFunction(orderBook, &OrderBook::addAskMarketOrder, uint256_t("100"), uint256_t("10"));
      // get asks orders
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      // verify the number of ask orders
      REQUIRE(asks.size() == 0);
    }

    SECTION("Orderbook add bid market order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid market order
      sdk.callFunction(orderBook, &OrderBook::addBidMarketOrder, uint256_t("100"), uint256_t("10"));
      // get bids orders
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid market orders
      REQUIRE(bids.size() == 0);
    }

    SECTION("Orderbook add ask limit order and bid market order to match a transaction") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("20"));
      sdk.callFunction(orderBook, &OrderBook::addBidMarketOrder, uint256_t("100"), uint256_t("10"));
      // get asks and bids
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(asks.size() == 0);
      REQUIRE(bids.size() == 0);
    }

    SECTION("Orderbook add bid limit order and ask market order to match a transaction") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(testDumpPath + "/testOrderBookCreation");
      Address owner = sdk.getChainOwnerAccount().address;
      Address askAddr = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"), uint8_t(18), uint256_t("2000000000000000000"));
      Address bidAddr = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"), uint8_t(18), uint256_t("2000000000000000000"));
      uint8_t decA = sdk.callViewFunction(askAddr, &ERC20::decimals);
      uint8_t decB = sdk.callViewFunction(bidAddr, &ERC20::decimals);
      // create the contract
      Address orderBook = sdk.deployContract<OrderBook>(askAddr, std::string("A_Token"), decA,
                                                        bidAddr, std::string("B_Token"), decB);
      // approve orderbook to transfer the tokens
      sdk.callFunction(askAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      sdk.callFunction(bidAddr, &ERC20::approve, orderBook, uint256_t("2000000000000000000"));
      // add bid order
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("50"), uint256_t("20"));
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("50"), uint256_t("20"));
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("30"));
      sdk.callFunction(orderBook, &OrderBook::addAskMarketOrder, uint256_t("100"), uint256_t("10"));
      sdk.callFunction(orderBook, &OrderBook::addAskMarketOrder, uint256_t("100"), uint256_t("10"));
      // get asks and bids
      auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // verify the number of bid orders
      REQUIRE(asks.size() == 0);
      REQUIRE(bids.size() == 0);
    }
  }

  namespace {
    /// ABI-encode a contract call so several distinct accounts can be batched
    /// into a single block through SDKTestSuite::createNewTx()/advanceChain().
    template <typename... Args>
    Bytes encodeCallData(const std::string& functionName, const Args&... args) {
      Functor functor = ABI::FunctorEncoder::encode<Args...>(functionName);
      Bytes data;
      Utils::appendBytes(data, UintConv::uint32ToBytes(functor.value));
      Utils::appendBytes(data, ABI::Encoder::encodeData<Args...>(args...));
      return data;
    }

    /// Resolve the owner recorded for a specific order identity. Transactions
    /// submitted in one block are not necessarily executed in argument order,
    /// so an ID-to-owner mapping must be read back instead of assuming that the
    /// first argument produced the lowest sequential ID.
    Address ownerOfOrder(const std::vector<Order>& orders, const uint256_t& id) {
      for (const auto& order : orders) {
        if (std::get<0>(order) == id) return std::get<2>(order);
      }
      throw std::runtime_error("ownerOfOrder: unknown order id");
    }
  }

  TEST_CASE("OrderBook single order erase", "[contract][orderbook][single-order-erase]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookSingleOrderErase";
    TestAccount askOwner1 = TestAccount::newRandomAccount();
    TestAccount askOwner2 = TestAccount::newRandomAccount();
    TestAccount bidOwner1 = TestAccount::newRandomAccount();
    TestAccount bidOwner2 = TestAccount::newRandomAccount();
    TestAccount takerBidOwner = TestAccount::newRandomAccount();
    TestAccount takerAskOwner = TestAccount::newRandomAccount();
    TestAccount noApprovalOwner = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = {
      askOwner1, askOwner2, bidOwner1, bidOwner2,
      takerBidOwner, takerAskOwner, noApprovalOwner
    };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
    uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
    Address orderBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                      tokenB, std::string("B_Token"), decB);

    const uint256_t lotSize = sdk.callViewFunction(orderBook, &OrderBook::getLotSize);
    const uint256_t askEscrow = lotSize * uint256_t("100");
    const uint256_t bidEscrow = uint256_t("10000000000000"); // tokensToBePaid(100, 10)
    // tokensToBePaid(100, 20) for a resting ask at price 20: twice the price-10
    // payment, using the same tick size and precision.
    const uint256_t askFillPayout = bidEscrow * uint256_t("2");
    const uint256_t funding = uint256_t("100000000000000000000");

    // Fund every participant, but deliberately leave `noApprovalOwner` without
    // an allowance so its market bid transfer fails.
    for (const TestAccount& account : participants) {
      sdk.callFunction(tokenA, &ERC20::transfer, account.address, funding);
      sdk.callFunction(tokenB, &ERC20::transfer, account.address, funding);
    }
    // The chain owner also acts as a taker below, so it needs an allowance too.
    sdk.callFunction(tokenA, &ERC20::approve, orderBook, funding);
    sdk.callFunction(tokenB, &ERC20::approve, orderBook, funding);
    std::vector<TestAccount> approved = {
      askOwner1, askOwner2, bidOwner1, bidOwner2, takerBidOwner, takerAskOwner
    };
    for (const TestAccount& account : approved) {
      sdk.callFunction(tokenA, account, &ERC20::approve, orderBook, funding);
      sdk.callFunction(tokenB, account, &ERC20::approve, orderBook, funding);
    }

    // Two equivalent bids and two equivalent asks, created once each. The test
    // chain does not let a test control block time, so a pair may land in one
    // block (equal timestamps) or in adjacent blocks (different timestamps).
    // The documented ordering relation is therefore asserted directly below
    // instead of retrying until both identities happen to share a timestamp.
    sdk.callFunction(orderBook, bidOwner1, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("10"));
    sdk.callFunction(orderBook, bidOwner2, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("10"));
    sdk.callFunction(orderBook, askOwner1, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));
    sdk.callFunction(orderBook, askOwner2, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));

    auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
    auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
    REQUIRE(asks.size() == 2);
    REQUIRE(bids.size() == 2);
    const uint256_t askId1 = std::get<0>(asks[0]);
    const uint256_t askId2 = std::get<0>(asks[1]);
    const uint256_t bidId1 = std::get<0>(bids[0]);
    const uint256_t bidId2 = std::get<0>(bids[1]);
    REQUIRE(askId1 != askId2);
    REQUIRE(bidId1 != bidId2);
    // Price/time priority: at equal price the earlier timestamp is ordered
    // first, and the lower sequential ID resolves an equal timestamp.
    const uint64_t askTimestamp1 = std::get<1>(asks[0]);
    const uint64_t askTimestamp2 = std::get<1>(asks[1]);
    const uint64_t bidTimestamp1 = std::get<1>(bids[0]);
    const uint64_t bidTimestamp2 = std::get<1>(bids[1]);
    const bool askOrderedByTimeOrId =
      (askTimestamp1 < askTimestamp2) ||
      (askTimestamp1 == askTimestamp2 && askId1 < askId2);
    const bool bidOrderedByTimeOrId =
      (bidTimestamp1 < bidTimestamp2) ||
      (bidTimestamp1 == bidTimestamp2 && bidId1 < bidId2);
    REQUIRE(askOrderedByTimeOrId);
    REQUIRE(bidOrderedByTimeOrId);
    // Record which owner each sequential ID received. Same-block transaction
    // execution order is not the argument order, so the owner must be read
    // back from the resting book rather than inferred from creation order.
    const Address ownerOfAskId1 = ownerOfOrder(asks, askId1);
    const Address ownerOfAskId2 = ownerOfOrder(asks, askId2);
    const Address ownerOfBidId1 = ownerOfOrder(bids, bidId1);
    const Address ownerOfBidId2 = ownerOfOrder(bids, bidId2);

    SECTION("filling one ask erases exactly that ask identity") {
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      // Payout attribution baselines: the matched identity's owner must receive
      // the fill proceeds and the surviving peer must receive nothing.
      const uint256_t matchedAskOwnerBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfAskId1);
      const uint256_t survivingAskOwnerBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfAskId2);
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // Baseline erases by equivalent key and removes BOTH asks here.
      REQUIRE(asks.size() == 1);
      REQUIRE(bids.size() == 2); // taker bid fully filled, nothing inserted
      const uint256_t survivingAskId = std::get<0>(asks[0]);
      // The earliest identity in price/time/ID order is filled first.
      REQUIRE(survivingAskId == askId2);
      // The survivor keeps its full stored remaining amount and owner.
      REQUIRE(std::get<3>(asks[0]) == uint256_t("100"));
      REQUIRE(std::get<2>(asks[0]) == ownerOfAskId2);
      // Exactly one ask's escrow was consumed; the survivor's escrow remains.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - askEscrow);
      // Payout attribution: the matched ask owner receives exactly this fill's
      // tokenB proceeds, and the surviving peer's tokenB is unchanged.
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfAskId1) ==
              matchedAskOwnerBBefore + askFillPayout);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfAskId2) ==
              survivingAskOwnerBBefore);
      // Cancel-one positive control: the surviving identity can be cancelled
      // by its owner and refunds exactly its own tokenA escrow.
      const Address survivingAskOwner = std::get<2>(asks[0]);
      const uint256_t ownerABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, survivingAskOwner);
      if (survivingAskOwner == askOwner1.address) {
        sdk.callFunction(orderBook, 0, askOwner1,
                         &OrderBook::delAskLimitOrder, survivingAskId);
      } else {
        REQUIRE(survivingAskOwner == askOwner2.address);
        sdk.callFunction(orderBook, 0, askOwner2,
                         &OrderBook::delAskLimitOrder, survivingAskId);
      }
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 0);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, survivingAskOwner) ==
              ownerABefore + askEscrow);
    }

    SECTION("filling one bid erases exactly that bid identity") {
      // Payout attribution baselines: the matched bid owner must receive the
      // fill proceeds in tokenA and the surviving peer must receive nothing.
      const uint256_t matchedBidOwnerABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, ownerOfBidId1);
      const uint256_t survivingBidOwnerABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, ownerOfBidId2);
      // Consume one ask first so the book has one resting ask at price 20 and
      // still has both equivalent bids at price 10.
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("20"));
      const uint256_t bookBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("10"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // Baseline erases by equivalent key and removes BOTH bids here.
      REQUIRE(bids.size() == 1);
      REQUIRE(asks.size() == 1);
      const uint256_t survivingBidId = std::get<0>(bids[0]);
      // The earliest identity in price/time/ID order is filled first.
      REQUIRE(survivingBidId == bidId2);
      // The survivor keeps its full stored remaining amount and owner.
      REQUIRE(std::get<3>(bids[0]) == uint256_t("100"));
      REQUIRE(std::get<2>(bids[0]) == ownerOfBidId2);
      // Exactly one bid's escrow was consumed; the survivor's escrow remains.
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBBefore - bidEscrow);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) == bidEscrow);
      // Payout attribution: the matched bid owner receives exactly
      // tokensLot(100) in tokenA, and the surviving peer's tokenA is unchanged.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, ownerOfBidId1) ==
              matchedBidOwnerABefore + askEscrow);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, ownerOfBidId2) ==
              survivingBidOwnerABefore);
    }

    SECTION("partial fill of one ask reduces only that ask identity") {
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      // A 50-unit taker bid at the resting price partially fills the first ask.
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("50"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(asks.size() == 2);
      REQUIRE(bids.size() == 2); // taker bid fully filled, nothing inserted
      // The matched identity keeps its place with the reduced amount; its peer
      // is untouched.
      REQUIRE(std::get<0>(asks[0]) == askId1);
      REQUIRE(std::get<3>(asks[0]) == uint256_t("50"));
      REQUIRE(std::get<2>(asks[0]) == ownerOfAskId1);
      REQUIRE(std::get<0>(asks[1]) == askId2);
      REQUIRE(std::get<3>(asks[1]) == uint256_t("100"));
      REQUIRE(std::get<2>(asks[1]) == ownerOfAskId2);
      // Exactly 50 lots of tokenA left the book escrow.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - lotSize * uint256_t("50"));
    }

    SECTION("partial fill of one bid reduces only that bid identity") {
      const uint256_t bookBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      // A 50-unit taker ask at the resting price partially fills the first bid.
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("50"), uint256_t("10"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 2);
      // Taker ask fully filled, no remainder inserted; the two original asks
      // resting at price 20 are untouched.
      REQUIRE(asks.size() == 2);
      REQUIRE(std::get<0>(bids[0]) == bidId1);
      REQUIRE(std::get<3>(bids[0]) == uint256_t("50"));
      REQUIRE(std::get<2>(bids[0]) == ownerOfBidId1);
      REQUIRE(std::get<0>(bids[1]) == bidId2);
      REQUIRE(std::get<3>(bids[1]) == uint256_t("100"));
      REQUIRE(std::get<2>(bids[1]) == ownerOfBidId2);
      // Exactly half of one bid's tokenB escrow was paid to the ask owner.
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBBefore - bidEscrow / uint256_t("2"));
    }

    SECTION("market bid erases exactly one ask identity") {
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      // Sized to exactly one 100-unit ask so no remainder is stranded.
      sdk.callFunction(orderBook, &OrderBook::addBidMarketOrder, uint256_t("100"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(asks.size() == 1);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(asks[0]) == askId2);
      REQUIRE(std::get<3>(asks[0]) == uint256_t("100"));
      REQUIRE(std::get<2>(asks[0]) == ownerOfAskId2);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - askEscrow);
    }

    SECTION("market ask erases exactly one bid identity") {
      const uint256_t bookBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      // Sized to exactly one 100-unit bid; the market-ask remainder is not tested here.
      sdk.callFunction(orderBook, &OrderBook::addAskMarketOrder, uint256_t("100"), uint256_t("0"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 1);
      // The market ask consumed one bid; the two resting asks at price 20
      // remain and no taker-ask remainder is inserted.
      REQUIRE(asks.size() == 2);
      REQUIRE(std::get<0>(bids[0]) == bidId2);
      REQUIRE(std::get<3>(bids[0]) == uint256_t("100"));
      REQUIRE(std::get<2>(bids[0]) == ownerOfBidId2);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBBefore - bidEscrow);
    }

    SECTION("multi-order sweep consumes lower identities first and keeps the remainder") {
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      // 150 units sweep the first ask completely and leave 50 on the second.
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("150"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(asks.size() == 1);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(asks[0]) == askId2);
      REQUIRE(std::get<3>(asks[0]) == uint256_t("50"));
      REQUIRE(std::get<2>(asks[0]) == ownerOfAskId2);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - askEscrow - lotSize * uint256_t("50"));
    }

    SECTION("price priority still selects the cheapest ask first") {
      // Newer identity, but a better price, so it must be matched first.
      sdk.callFunction(orderBook, &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("15"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      REQUIRE(asks.size() == 3);
      REQUIRE(std::get<4>(asks[0]) == uint256_t("15"));
      const uint256_t cheapAskId = std::get<0>(asks[0]);
      REQUIRE(cheapAskId > askId2);
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, &OrderBook::addBidMarketOrder, uint256_t("100"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(asks.size() == 2);
      REQUIRE(std::get<0>(asks[0]) == askId1);
      REQUIRE(std::get<0>(asks[1]) == askId2);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - askEscrow);
    }

    SECTION("timestamp priority still selects the older equal-price ask first") {
      // A third ask at the same price but in a later block gets a newer timestamp.
      TxBlock newerAskTx = sdk.createNewTx(askOwner1, orderBook, 0,
        encodeCallData("addAskLimitOrder", uint256_t("100"), uint256_t("20")));
      sdk.advanceChain({newerAskTx});
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      REQUIRE(asks.size() == 3);
      const uint256_t newerAskId = std::get<0>(asks.back());
      REQUIRE(newerAskId > askId2);
      REQUIRE(std::get<1>(asks.back()) > std::get<1>(asks[0]));
      const uint256_t bookABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(asks.size() == 2);
      REQUIRE(std::get<0>(asks[0]) == askId2);
      REQUIRE(std::get<0>(asks[1]) == newerAskId);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
              bookABefore - askEscrow);
    }

    SECTION("cancelling one bid identity refunds only that bid") {
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(bids[0]) == bidId1);
      REQUIRE(std::get<2>(bids[0]) == ownerOfBidId1);
      const uint256_t ownerBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfBidId1);
      if (ownerOfBidId1 == bidOwner1.address) {
        sdk.callFunction(orderBook, 0, bidOwner1, &OrderBook::delBidLimitOrder, bidId1);
      } else {
        REQUIRE(ownerOfBidId1 == bidOwner2.address);
        sdk.callFunction(orderBook, 0, bidOwner2, &OrderBook::delBidLimitOrder, bidId1);
      }
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 1);
      REQUIRE(std::get<0>(bids[0]) == bidId2);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, ownerOfBidId1) ==
              ownerBBefore + bidEscrow);
    }

    SECTION("wrong owner cannot cancel the surviving order") {
      sdk.callFunction(orderBook, askOwner1,
                       &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("20"));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      // The two equivalent resting asks are still present plus the new one.
      REQUIRE(asks.size() == 3);
      // Price/time/ID ordering places the newest identity last.
      const uint256_t guardedAskId = std::get<0>(asks.back());
      const uint256_t ownerABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner1.address);
      // Negative control: a different account must not be able to cancel it.
      REQUIRE_THROWS(sdk.callFunction(orderBook, 0, askOwner2,
                                      &OrderBook::delAskLimitOrder, guardedAskId));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      REQUIRE(asks.size() == 3);
      REQUIRE(std::get<0>(asks.back()) == guardedAskId);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner1.address) ==
              ownerABefore);
      // Positive control: the owner cancels exactly that identity and is refunded.
      sdk.callFunction(orderBook, askOwner1,
                       &OrderBook::delAskLimitOrder, guardedAskId);
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      REQUIRE(asks.size() == 2);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner1.address) ==
              ownerABefore + askEscrow);
    }

    SECTION("wrong owner cannot cancel a bid identity") {
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(bids[0]) == bidId1);
      REQUIRE(std::get<0>(bids[1]) == bidId2);
      const Address guardedBidOwner = ownerOfBidId1;
      const bool guardedIsBidOwner1 = (guardedBidOwner == bidOwner1.address);
      // The SDK identifies the sender by TestAccount, not by raw Address, so
      // resolve the non-owner back to the concrete account before submitting.
      const TestAccount& wrongBidAccount = guardedIsBidOwner1 ? bidOwner2 : bidOwner1;
      const Address wrongBidOwner = wrongBidAccount.address;
      REQUIRE(wrongBidOwner != guardedBidOwner);
      const uint256_t bookBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      const uint256_t wrongBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, wrongBidOwner);
      // Negative control: a non-owner must not be able to cancel the bid.
      REQUIRE_THROWS(sdk.callFunction(orderBook, 0, wrongBidAccount,
                                      &OrderBook::delBidLimitOrder, bidId1));
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(bids[0]) == bidId1);
      REQUIRE(std::get<0>(bids[1]) == bidId2);
      REQUIRE(std::get<2>(bids[0]) == ownerOfBidId1);
      REQUIRE(std::get<2>(bids[1]) == ownerOfBidId2);
      REQUIRE(std::get<3>(bids[0]) == uint256_t("100"));
      REQUIRE(std::get<3>(bids[1]) == uint256_t("100"));
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) == bookBBefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, wrongBidOwner) == wrongBBefore);
      // Positive control: the true owner cancels exactly that identity and is
      // refunded exactly that bid's escrow.
      const uint256_t ownerBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, guardedBidOwner);
      if (guardedBidOwner == bidOwner1.address) {
        sdk.callFunction(orderBook, 0, bidOwner1, &OrderBook::delBidLimitOrder, bidId1);
      } else {
        REQUIRE(guardedBidOwner == bidOwner2.address);
        sdk.callFunction(orderBook, 0, bidOwner2, &OrderBook::delBidLimitOrder, bidId1);
      }
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bids.size() == 1);
      REQUIRE(std::get<0>(bids[0]) == bidId2);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, guardedBidOwner) ==
              ownerBBefore + bidEscrow);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBBefore - bidEscrow);
    }

    SECTION("failed transfer rolls back with no leaked events") {
      // Keep one resting ask available for the market bid to match.
      sdk.callFunction(orderBook, 0, askOwner1,
                       &OrderBook::addAskLimitOrder, uint256_t("100"), uint256_t("20"));
      const uint256_t noApprovalBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, noApprovalOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t bookBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      const size_t asksBefore = sdk.callViewFunction(orderBook, &OrderBook::getAsks).size();
      const size_t bidsBefore = sdk.callViewFunction(orderBook, &OrderBook::getBids).size();
      const size_t eventsABefore = sdk.getEvents(0, 1000000, tokenA, {}).size();
      const size_t eventsBBefore = sdk.getEvents(0, 1000000, tokenB, {}).size();
      const size_t eventsOrderBookBefore = sdk.getEvents(0, 1000000, orderBook, {}).size();
      // Balance check passes, but the ERC20 transferFrom has no allowance.
      REQUIRE_THROWS(sdk.callFunction(orderBook, 0, noApprovalOwner,
                                      &OrderBook::addBidMarketOrder,
                                      uint256_t("100"), uint256_t("20")));
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, noApprovalOwner.address) ==
              noApprovalBBefore);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) == bookBBefore);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == asksBefore);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).size() == bidsBefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenA, {}).size() == eventsABefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenB, {}).size() == eventsBBefore);
      REQUIRE(sdk.getEvents(0, 1000000, orderBook, {}).size() == eventsOrderBookBefore);
    }

    SECTION("failed second match transfer restores an already consumed ask") {
      // Allowance sized for exactly one 100-unit match at the resting ask
      // price (20): the first transferToContract succeeds and consumes one ask,
      // then the second transferToContract in the same transaction must fail.
      const uint256_t oneMatchCost = bidEscrow * uint256_t("2");
      sdk.callFunction(tokenB, takerBidOwner, &ERC20::approve, orderBook, oneMatchCost);
      const uint256_t takerBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, takerBidOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t bookBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      const size_t eventsABefore = sdk.getEvents(0, 1000000, tokenA, {}).size();
      const size_t eventsBBefore = sdk.getEvents(0, 1000000, tokenB, {}).size();
      const size_t eventsOrderBookBefore = sdk.getEvents(0, 1000000, orderBook, {}).size();
      // Two 100-unit asks rest at price 20; a 200-unit market bid attempts a
      // second match after the first ask has already been consumed.
      REQUIRE_THROWS(sdk.callFunction(orderBook, 0, takerBidOwner,
                                      &OrderBook::addBidMarketOrder,
                                      uint256_t("200"), uint256_t("20")));
      asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
      bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
      // Both original ask identities, quantities, owners and escrow survive the
      // reverted transaction.
      REQUIRE(asks.size() == 2);
      REQUIRE(bids.size() == 2);
      REQUIRE(std::get<0>(asks[0]) == askId1);
      REQUIRE(std::get<0>(asks[1]) == askId2);
      REQUIRE(std::get<3>(asks[0]) == uint256_t("100"));
      REQUIRE(std::get<3>(asks[1]) == uint256_t("100"));
      REQUIRE(std::get<2>(asks[0]) == ownerOfAskId1);
      REQUIRE(std::get<2>(asks[1]) == ownerOfAskId2);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) == bookBBefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, takerBidOwner.address) ==
              takerBBefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenA, {}).size() == eventsABefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenB, {}).size() == eventsBBefore);
      REQUIRE(sdk.getEvents(0, 1000000, orderBook, {}).size() == eventsOrderBookBefore);
    }
  }

  TEST_CASE("OrderBook market ask remainder custody", "[contract][orderbook][market-ask-remainder]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookMarketAskRemainder";
    TestAccount askOwner = TestAccount::newRandomAccount();
    TestAccount bidOwner = TestAccount::newRandomAccount();
    TestAccount noApprovalAskOwner = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = {askOwner, bidOwner, noApprovalAskOwner};
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
    uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
    Address orderBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                      tokenB, std::string("B_Token"), decB);
    const uint256_t lotSize = sdk.callViewFunction(orderBook, &OrderBook::getLotSize);
    const uint256_t funding = uint256_t("100000000000000000000");

    // Fund every participant. `noApprovalAskOwner` deliberately never receives
    // an allowance, so its market-ask escrow transfer fails.
    for (const TestAccount& account : participants) {
      sdk.callFunction(tokenA, &ERC20::transfer, account.address, funding);
      sdk.callFunction(tokenB, &ERC20::transfer, account.address, funding);
    }
    // The chain owner also acts as a taker below, so it needs an allowance too.
    sdk.callFunction(tokenA, &ERC20::approve, orderBook, funding);
    sdk.callFunction(tokenB, &ERC20::approve, orderBook, funding);
    for (const TestAccount& account : {askOwner, bidOwner}) {
      sdk.callFunction(tokenA, account, &ERC20::approve, orderBook, funding);
      sdk.callFunction(tokenB, account, &ERC20::approve, orderBook, funding);
    }

    SECTION("zero liquidity refunds the whole market ask escrow") {
      const uint256_t askABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, askOwner, &OrderBook::addAskMarketOrder,
                       uint256_t("100"), uint256_t("0"));
      // Nothing matched, so the entire escrowed lot amount must come back and
      // the OrderBook must retain no asset A custody.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address) == askABefore);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    }

    SECTION("partial liquidity settles the fill once and refunds the remainder") {
      // Rest a 40-unit bid at price 10 and read its exact escrow from the book
      // balance delta instead of hard-coding the price conversion.
      const uint256_t bookBBeforeBid =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, bidOwner, &OrderBook::addBidLimitOrder,
                       uint256_t("40"), uint256_t("10"));
      const uint256_t bookBAfterBid =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      REQUIRE(bookBAfterBid > bookBBeforeBid);
      const uint256_t bidEscrow = bookBAfterBid - bookBBeforeBid;

      const uint256_t askABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address);
      const uint256_t bidABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t askBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address);

      sdk.callFunction(orderBook, askOwner, &OrderBook::addAskMarketOrder,
                       uint256_t("100"), uint256_t("0"));

      // 40 units settled: the taker pays exactly those lots and the bid owner
      // receives exactly those lots.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address) ==
              askABefore - lotSize * uint256_t("40"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address) ==
              bidABefore + lotSize * uint256_t("40"));
      // The unfilled 60 lots were refunded, so the book's asset A is unchanged.
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      // The fill paid the bid escrow exactly once to the taker ask owner.
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address) ==
              askBBefore + bidEscrow);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBAfterBid - bidEscrow);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    }

    SECTION("full liquidity settles exactly once and leaves no refund") {
      const uint256_t bookBBeforeBid =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      sdk.callFunction(orderBook, bidOwner, &OrderBook::addBidLimitOrder,
                       uint256_t("100"), uint256_t("10"));
      const uint256_t bookBAfterBid =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      REQUIRE(bookBAfterBid > bookBBeforeBid);
      const uint256_t bidEscrow = bookBAfterBid - bookBBeforeBid;

      const uint256_t askABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address);
      const uint256_t bidABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t askBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address);

      sdk.callFunction(orderBook, askOwner, &OrderBook::addAskMarketOrder,
                       uint256_t("100"), uint256_t("0"));

      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address) ==
              askABefore - lotSize * uint256_t("100"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address) ==
              bidABefore + lotSize * uint256_t("100"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address) ==
              askBBefore + bidEscrow);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBAfterBid - bidEscrow);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    }

    SECTION("failed market ask transfer rolls back with no partial fill or refund") {
      // A resting bid ensures the failing call would otherwise fill and refund.
      sdk.callFunction(orderBook, bidOwner, &OrderBook::addBidLimitOrder,
                       uint256_t("100"), uint256_t("10"));
      const uint256_t askABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, noApprovalAskOwner.address);
      const uint256_t bidABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t bookBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);
      const size_t asksBefore = sdk.callViewFunction(orderBook, &OrderBook::getAsks).size();
      const size_t bidsBefore = sdk.callViewFunction(orderBook, &OrderBook::getBids).size();
      const size_t eventsABefore = sdk.getEvents(0, 1000000, tokenA, {}).size();
      const size_t eventsBBefore = sdk.getEvents(0, 1000000, tokenB, {}).size();
      const size_t eventsOrderBookBefore = sdk.getEvents(0, 1000000, orderBook, {}).size();
      // The escrow transferFrom has no allowance, so native execution fails.
      REQUIRE_THROWS(sdk.callFunction(orderBook, noApprovalAskOwner,
                                      &OrderBook::addAskMarketOrder,
                                      uint256_t("100"), uint256_t("0")));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, noApprovalAskOwner.address) ==
              askABefore);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address) ==
              bidABefore);
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) == bookBBefore);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == asksBefore);
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).size() == bidsBefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenA, {}).size() == eventsABefore);
      REQUIRE(sdk.getEvents(0, 1000000, tokenB, {}).size() == eventsBBefore);
      REQUIRE(sdk.getEvents(0, 1000000, orderBook, {}).size() == eventsOrderBookBefore);
    }

    SECTION("refund failure rolls back the fill and the market ask") {
      // A stateful mock asset A. balanceOf reports a large balance so the
      // market-ask balance check passes; transferFrom reports success; the
      // first transfer (the fill to the bid owner) succeeds and records that a
      // fill happened; any later transfer (the custody refund) returns a zero
      // word and is therefore rejected by the REFUND_FAILED guard. The case is
      // a real oracle: it only throws when a fill executed before the refund,
      // and the old code (which never refunds) does not throw at all.
      //
      // Runtime layout (131 bytes):
      //   selector == balanceOf    -> return 2^248
      //   selector == transferFrom -> return 1
      //   selector == transfer     -> first call: slot0 = 1, return 1
      //                               later call: return 0
      //   otherwise                -> return 0
      const std::string mockRuntime =
        std::string("60003560e01c806370a0823114602d578063a9059cbb146062576323b872dd14605757")
        + "600060005260206000f35b7f" + "01" + std::string(62, '0')
        + "60005260206000f35b600160005260206000f35b6000546078576001600055600160005260206000f35b600060005260206000f3";
      const Address failingTokenA = sdk.deployBytecode(Hex::toBytes(
        std::string("0x6083600c60003960836000f3") + mockRuntime));
      const Address failingBook = sdk.deployContract<OrderBook>(
        failingTokenA, std::string("FAIL_A"), uint8_t(18),
        tokenB, std::string("TKN_B"), decB);
      sdk.callFunction(tokenB, bidOwner, &ERC20::approve, failingBook, funding);
      sdk.callFunction(failingBook, bidOwner, &OrderBook::addBidLimitOrder,
                       uint256_t("40"), uint256_t("10"));

      // The mock must pass the pre-escrow balance check, otherwise the refund
      // guard would never be reachable.
      REQUIRE(sdk.callViewFunction(failingTokenA, &ERC20::balanceOf, askOwner.address) >=
              lotSize * uint256_t("100"));
      // A real 40-unit bid is resting, and a market ask matches the first bid
      // unconditionally, so a fill is guaranteed before the refund.
      const auto bidsBeforeCall =
        sdk.callViewFunction(failingBook, &OrderBook::getBids);
      REQUIRE(bidsBeforeCall.size() == 1);
      REQUIRE(std::get<3>(bidsBeforeCall[0]) == uint256_t("40"));
      REQUIRE(std::get<4>(bidsBeforeCall[0]) == uint256_t("10"));
      REQUIRE(sdk.callViewFunction(failingBook, &OrderBook::getAsks).empty());

      const uint256_t bidBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, bidOwner.address);
      const uint256_t askBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address);
      const uint256_t bookBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, failingBook);
      const size_t eventsBBefore = sdk.getEvents(0, 1000000, tokenB, {}).size();
      const size_t eventsBookBefore = sdk.getEvents(0, 1000000, failingBook, {}).size();

      // The 40-unit bid matches, then the 60-unit remainder refund fails. The
      // mock only fails a transfer after the fill transfer already succeeded,
      // so the throw can only come from the post-fill refund guard.
      REQUIRE_THROWS(sdk.callFunction(failingBook, askOwner,
                                      &OrderBook::addAskMarketOrder,
                                      uint256_t("100"), uint256_t("0")));

      // Neither the fill nor any part of the ask may be published.
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, bidOwner.address) == bidBBefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address) == askBBefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, failingBook) == bookBBefore);
      REQUIRE(sdk.callViewFunction(failingBook, &OrderBook::getAsks).empty());
      const auto bidsAfterCall =
        sdk.callViewFunction(failingBook, &OrderBook::getBids);
      REQUIRE(bidsAfterCall.size() == 1);
      REQUIRE(std::get<0>(bidsAfterCall[0]) == std::get<0>(bidsBeforeCall[0]));
      REQUIRE(std::get<3>(bidsAfterCall[0]) == uint256_t("40"));
      REQUIRE(sdk.getEvents(0, 1000000, tokenB, {}).size() == eventsBBefore);
      REQUIRE(sdk.getEvents(0, 1000000, failingBook, {}).size() == eventsBookBefore);
    }

    SECTION("failed cancellation refund preserves the exact ask identity and escrow") {
      // A stateful mock asset A whose balanceOf is large, whose transferFrom
      // succeeds, and whose second transfer returns zero. The first transfer
      // below is consumed by the test itself, so the cancellation refund is
      // the next transfer and is rejected by the checked refund guard. The
      // whole cancellation must revert, leaving the exact identity and escrow
      // in place; no equivalent or unrelated order may disappear.
      const std::string mockRuntime =
        std::string("60003560e01c806370a0823114602d578063a9059cbb146062576323b872dd14605757")
        + "600060005260206000f35b7f" + "01" + std::string(62, '0')
        + "60005260206000f35b600160005260206000f35b6000546078576001600055600160005260206000f35b600060005260206000f3";
      const Address failingTokenA = sdk.deployBytecode(Hex::toBytes(
        std::string("0x6083600c60003960836000f3") + mockRuntime));
      const Address failingBook = sdk.deployContract<OrderBook>(
        failingTokenA, std::string("FAIL_A"), uint8_t(18),
        tokenB, std::string("TKN_B"), decB);
      // No bid is resting, so the escrowed ask is published and stays open.
      sdk.callFunction(failingBook, askOwner, &OrderBook::addAskLimitOrder,
                       uint256_t("100"), uint256_t("20"));
      const auto asksBefore = sdk.callViewFunction(failingBook, &OrderBook::getAsks);
      REQUIRE(asksBefore.size() == 1);
      const uint256_t askId = std::get<0>(asksBefore[0]);
      REQUIRE(std::get<2>(asksBefore[0]) == askOwner.address);
      REQUIRE(std::get<3>(asksBefore[0]) == uint256_t("100"));
      REQUIRE(std::get<4>(asksBefore[0]) == uint256_t("20"));
      // Consume the mock's one successful transfer so the cancellation refund
      // is the next transfer and returns zero.
      sdk.callFunction(failingTokenA, askOwner, &ERC20::transfer,
                       askOwner.address, uint256_t("0"));
      const size_t eventsBefore = sdk.getEvents(0, 1000000, failingBook, {}).size();
      REQUIRE_THROWS(sdk.callFunction(failingBook, 0, askOwner,
                                      &OrderBook::delAskLimitOrder, askId));
      // The rejected cancellation reverted atomically: the exact identity,
      // owner, amount and price survive and no event was published.
      const auto asksAfter = sdk.callViewFunction(failingBook, &OrderBook::getAsks);
      REQUIRE(asksAfter.size() == 1);
      REQUIRE(std::get<0>(asksAfter[0]) == askId);
      REQUIRE(std::get<2>(asksAfter[0]) == askOwner.address);
      REQUIRE(std::get<3>(asksAfter[0]) == uint256_t("100"));
      REQUIRE(std::get<4>(asksAfter[0]) == uint256_t("20"));
      REQUIRE(sdk.getEvents(0, 1000000, failingBook, {}).size() == eventsBefore);
    }

    SECTION("a limit bid at or above the ask limit crosses a cheaper resting ask") {
      // Rest a 40-unit ask at price 10, then submit a 100-unit limit bid at
      // price 20. A limit bid may only cross an ask whose price is at or below
      // its own limit, so this bid must consume the whole ask and leave only
      // its own 60-unit remainder resting. The old code compares
      // `bidPrice <= askPrice`, refuses this genuine crossing, and leaves the
      // ask untouched while the whole bid rests.
      const uint256_t tickSize =
        sdk.callViewFunction(orderBook, &OrderBook::getTickSize);
      const uint256_t precision =
        sdk.callViewFunction(orderBook, &OrderBook::getPrecision);
      const auto toBePaid = [&tickSize, &precision](const uint256_t& amount,
                                                    const uint256_t& price) {
        return amount * price * tickSize / precision;
      };
      // The open-obligation invariant: the book's custody must equal the exact
      // sum of what every resting order is owed, never more and never less.
      const auto assertEscrowCoversOpenObligations = [&]() {
        uint256_t bidObligation = 0;
        for (const auto& bid : sdk.callViewFunction(orderBook, &OrderBook::getBids)) {
          bidObligation += toBePaid(std::get<3>(bid), std::get<4>(bid));
        }
        uint256_t askObligation = 0;
        for (const auto& ask : sdk.callViewFunction(orderBook, &OrderBook::getAsks)) {
          askObligation += lotSize * std::get<3>(ask);
        }
        REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
                bidObligation);
        REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) ==
                askObligation);
      };

      const uint256_t askABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address);
      const uint256_t bidABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address);
      const uint256_t bookABefore =
        sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook);
      const uint256_t askBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address);
      const uint256_t bidBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, bidOwner.address);
      const uint256_t bookBBefore =
        sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook);

      sdk.callFunction(orderBook, askOwner, &OrderBook::addAskLimitOrder,
                       uint256_t("40"), uint256_t("10"));
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).size() == 1);
      assertEscrowCoversOpenObligations();
      sdk.callFunction(orderBook, bidOwner, &OrderBook::addBidLimitOrder,
                       uint256_t("100"), uint256_t("20"));
      // The cheaper ask was crossed and fully consumed.
      REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
      const auto bidsAfterCross =
        sdk.callViewFunction(orderBook, &OrderBook::getBids);
      REQUIRE(bidsAfterCross.size() == 1);
      REQUIRE(std::get<3>(bidsAfterCross[0]) == uint256_t("60"));
      REQUIRE(std::get<4>(bidsAfterCross[0]) == uint256_t("20"));

      // Both settlement legs are exact: the taker delivers 40 lots of asset A
      // and receives exactly 40 lots at the cheaper ask price in asset B.
      const uint256_t fillB = toBePaid(uint256_t("40"), uint256_t("10"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address) ==
              askABefore - lotSize * uint256_t("40"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address) ==
              bidABefore + lotSize * uint256_t("40"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, orderBook) == bookABefore);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, askOwner.address) ==
              askBBefore + fillB);

      // The bid escrowed 100 @ 20, paid 40 @ 10 and keeps 60 @ 20 locked. The
      // remaining 400 of price improvement must be refunded to the bid owner:
      // without the refund the book would still hold the whole 2000 escrow.
      const uint256_t remainderEscrow = toBePaid(uint256_t("60"), uint256_t("20"));
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, bidOwner.address) ==
              bidBBefore - fillB - remainderEscrow);
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, orderBook) ==
              bookBBefore + remainderEscrow);
      // Custody is exactly the sum of the surviving obligations, not a unit more.
      assertEscrowCoversOpenObligations();
    }
  }

  TEST_CASE("OrderBook bid price-improvement refund failure restores orders and balances",
            "[contract][orderbook][orderbook-bid-refund-atomicity]") {
    // A bid escrows asset B at its own limit price while each fill pays the ask
    // price, so the difference is price improvement owed back to the bid owner.
    // If that refund reverts, the whole native execution must roll back: both
    // orders, every balance and every event must be exactly as before.
    const std::string dumpPath = testDumpPath + "/testOrderBookBidRefundAtomicity";
    TestAccount askOwner = TestAccount::newRandomAccount();
    TestAccount bidOwner = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { askOwner, bidOwner };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    // Stateful mock asset B. balanceOf always reports a huge balance so the
    // pre-escrow balance check passes, transferFrom reports success so the
    // escrow succeeds, the first transfer (the fill to the ask owner) succeeds,
    // and every later transfer (the price-improvement refund) returns zero so
    // the checked refund guard rejects it. Runtime layout (131 bytes):
    //   selector == balanceOf    -> return 2^248
    //   selector == transferFrom -> return 1
    //   selector == transfer     -> first call: slot0 = 1, return 1
    //                               later call: return 0
    //   otherwise                -> return 0
    const std::string mockRuntime =
      std::string("60003560e01c806370a0823114602d578063a9059cbb146062576323b872dd14605757")
      + "600060005260206000f35b7f" + "01" + std::string(62, '0')
      + "60005260206000f35b600160005260206000f35b6000546078576001600055600160005260206000f35b600060005260206000f3";
    const Address failingTokenB = sdk.deployBytecode(Hex::toBytes(
      std::string("0x6083600c60003960836000f3") + mockRuntime));
    // The mock implements no decimals(); the constructor only needs the scale
    // to derive lot/tick/precision, so supply 18 for both assets.
    const Address failingBook = sdk.deployContract<OrderBook>(
      tokenA, std::string("TKN_A"), uint8_t(18),
      failingTokenB, std::string("TKN_B"), uint8_t(18));
    const uint256_t lotSize = sdk.callViewFunction(failingBook, &OrderBook::getLotSize);
    const uint256_t funding = uint256_t("100000000000000000000");
    sdk.callFunction(tokenA, &ERC20::transfer, askOwner.address, funding);
    sdk.callFunction(tokenA, askOwner, &ERC20::approve, failingBook, funding);

    // A real 40-unit ask rests at price 10 and is escrowed in real asset A.
    sdk.callFunction(failingBook, askOwner, &OrderBook::addAskLimitOrder,
                     uint256_t("40"), uint256_t("10"));
    const auto asksBefore = sdk.callViewFunction(failingBook, &OrderBook::getAsks);
    REQUIRE(asksBefore.size() == 1);
    const uint256_t askId = std::get<0>(asksBefore[0]);
    REQUIRE(std::get<2>(asksBefore[0]) == askOwner.address);
    REQUIRE(std::get<3>(asksBefore[0]) == uint256_t("40"));
    REQUIRE(std::get<4>(asksBefore[0]) == uint256_t("10"));
    REQUIRE(sdk.callViewFunction(failingBook, &OrderBook::getBids).empty());

    const uint256_t askABefore =
      sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address);
    const uint256_t bidABefore =
      sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address);
    const uint256_t bookABefore =
      sdk.callViewFunction(tokenA, &ERC20::balanceOf, failingBook);
    const uint256_t askBBefore =
      sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, askOwner.address);
    const uint256_t bidBBefore =
      sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, bidOwner.address);
    const uint256_t bookBBefore =
      sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, failingBook);
    const size_t eventsABefore = sdk.getEvents(0, 1000000, tokenA, {}).size();
    const size_t eventsBBefore = sdk.getEvents(0, 1000000, failingTokenB, {}).size();
    const size_t eventsBookBefore = sdk.getEvents(0, 1000000, failingBook, {}).size();

    // The 100 @ 20 bid crosses the 40 @ 10 ask: the fill transfers asset B to
    // the ask owner (mock transfer #1 succeeds) and asset A to the bid owner,
    // then the 400 price-improvement refund is mock transfer #2 and returns
    // zero. The checked refund guard throws, so the whole execution reverts.
    REQUIRE_THROWS(sdk.callFunction(failingBook, bidOwner,
                                    &OrderBook::addBidLimitOrder,
                                    uint256_t("100"), uint256_t("20")));

    // The ask keeps its exact identity, owner, amount, price and escrow.
    const auto asksAfter = sdk.callViewFunction(failingBook, &OrderBook::getAsks);
    REQUIRE(asksAfter.size() == 1);
    REQUIRE(std::get<0>(asksAfter[0]) == askId);
    REQUIRE(std::get<2>(asksAfter[0]) == askOwner.address);
    REQUIRE(std::get<3>(asksAfter[0]) == uint256_t("40"));
    REQUIRE(std::get<4>(asksAfter[0]) == uint256_t("10"));
    // The bid was never published, so no unbacked or half-settled order exists.
    REQUIRE(sdk.callViewFunction(failingBook, &OrderBook::getBids).empty());
    // Both fill legs were undone: no asset A moved at all.
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, askOwner.address) == askABefore);
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, bidOwner.address) == bidABefore);
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, failingBook) == bookABefore);
    REQUIRE(bookABefore == lotSize * uint256_t("40"));
    // The mock asset B balances are unchanged by the reverted execution.
    REQUIRE(sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, askOwner.address) ==
            askBBefore);
    REQUIRE(sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, bidOwner.address) ==
            bidBBefore);
    REQUIRE(sdk.callViewFunction(failingTokenB, &ERC20::balanceOf, failingBook) ==
            bookBBefore);
    // No order or transfer event from the failed execution was published.
    REQUIRE(sdk.getEvents(0, 1000000, tokenA, {}).size() == eventsABefore);
    REQUIRE(sdk.getEvents(0, 1000000, failingTokenB, {}).size() == eventsBBefore);
    REQUIRE(sdk.getEvents(0, 1000000, failingBook, {}).size() == eventsBookBefore);
  }

  TEST_CASE("OrderBook rejects unsupported token decimals before publication",
            "[contract][orderbook][orderbook-decimal-precondition]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookDecimalPrecondition";
    TestAccount maker = TestAccount::newRandomAccount();
    TestAccount taker = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { maker, taker };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));

    // 8 decimals is the smallest supported scale: tick/lot factor 10^4.
    Address validBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), uint8_t(8),
                                                      tokenB, std::string("B_Token"), uint8_t(8));
    REQUIRE(validBook != Address());
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getTickSize) == uint256_t("10000"));
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getLotSize) == uint256_t("10000"));
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getPrecision) == uint256_t("10000"));

    // A valid 8-decimal book still prices and escrows orders correctly:
    // 100 lots at price 10 costs 100 * 10 * 10^4 / 10^4 = 1000 token B units.
    const uint256_t funding = uint256_t("100000000000000000000");
    for (const TestAccount& account : participants) {
      sdk.callFunction(tokenA, &ERC20::transfer, account.address, funding);
      sdk.callFunction(tokenB, &ERC20::transfer, account.address, funding);
    }
    sdk.callFunction(tokenA, &ERC20::approve, validBook, funding);
    sdk.callFunction(tokenB, &ERC20::approve, validBook, funding);
    sdk.callFunction(validBook, &OrderBook::addBidLimitOrder, uint256_t("100"), uint256_t("10"));
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getBids).size() == 1);
    REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, validBook) == uint256_t("1000"));

    // 81 decimals is the largest representable 256-bit scale (10^77).
    Address upperBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), uint8_t(81),
                                                      tokenB, std::string("B_Token"), uint8_t(81));
    REQUIRE(upperBook != Address());
    REQUIRE(sdk.callViewFunction(upperBook, &OrderBook::getLotSize) == Utils::exp10<uint256_t>(77));
    REQUIRE(sdk.callViewFunction(upperBook, &OrderBook::getTickSize) == Utils::exp10<uint256_t>(77));

    const uint256_t makerABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, maker.address);
    const uint256_t makerBBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, maker.address);
    const size_t bidsBefore = sdk.callViewFunction(validBook, &OrderBook::getBids).size();
    // Snapshot the published contract registry so a rejected deployment can be
    // proven to leave no contract object or DB-backed row behind.
    // getCppContracts() is the same registry deployContract() diffs to discover
    // a newly created address, so a leaked object would change this snapshot.
    const auto contractsBefore = sdk.getState().getCppContracts();
    const size_t userContractsBefore = sdk.getState().getUserContractsSize();

    // Every scale below 8 or above 81 must be rejected for either asset, and
    // the rejection must name the decimal precondition. A failed deployment
    // throws instead of returning an empty address, so catch it and inspect
    // the reason; accepting an incidental overflow message would let the
    // precondition regress unnoticed.
    // 4 and 7 are listed first: an unvalidated baseline accepts them (the
    // subtract-four exponent is in range), so the old code fails on the
    // missing precondition immediately instead of first reaching 0/3, whose
    // wrapped uint64_t exponent would spin. Coverage is unchanged.
    const std::vector<uint8_t> invalidDecimals = {4, 7, 0, 3, 82, 255};
    // Watchdog: each attempt runs behind a real deadline. wait_for() returns
    // even if the deployment is stuck on an unrepresentable exponent, so the
    // bound is enforced rather than checked only after the call returns. On
    // timeout the future is intentionally leaked: destroying a future whose
    // async task is still running would block on that task and defeat the
    // bound, so the shared state is released instead.
    const auto deployInvalid = [&sdk, &tokenA, &tokenB](const uint8_t decA, const uint8_t decB) {
      auto task = std::async(std::launch::async, [&sdk, &tokenA, &tokenB, decA, decB]() {
        std::string reason;
        bool rejected = false;
        try {
          (void)sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                              tokenB, std::string("B_Token"), decB);
        } catch (const std::exception& e) {
          rejected = true;
          reason = e.what();
        }
        return std::make_pair(rejected, reason);
      });
      if (task.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        new std::future<std::pair<bool, std::string>>(std::move(task));
        return std::make_pair(false, std::string("WATCHDOG_TIMEOUT"));
      }
      return task.get();
    };
    for (const uint8_t dec : invalidDecimals) {
      for (const bool assetA : {true, false}) {
        INFO("unsupported decimals " << unsigned(dec) << (assetA ? " on asset A" : " on asset B"));
        const auto outcome = assetA ? deployInvalid(dec, uint8_t(8)) : deployInvalid(uint8_t(8), dec);
        REQUIRE(outcome.first);
        REQUIRE(outcome.second.find("unsupported") != std::string::npos);
        REQUIRE(outcome.second.find("decimals") != std::string::npos);
        // Each rejected attempt publishes nothing: the contract registry (and
        // therefore its DB-backed contract row) is unchanged.
        REQUIRE(sdk.getState().getCppContracts() == contractsBefore);
        REQUIRE(sdk.getState().getUserContractsSize() == userContractsBefore);
      }
    }
    // The rejected matrix as a whole also leaves the registry untouched.
    REQUIRE(sdk.getState().getCppContracts() == contractsBefore);
    REQUIRE(sdk.getState().getUserContractsSize() == userContractsBefore);

    // Failed deployments publish nothing and do not touch the existing book.
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getBids).size() == bidsBefore);
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getTickSize) == uint256_t("10000"));
    REQUIRE(sdk.callViewFunction(validBook, &OrderBook::getLotSize) == uint256_t("10000"));
    REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, maker.address) == makerABefore);
    REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, maker.address) == makerBBefore);
    REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, validBook) == uint256_t("1000"));

    // A valid deployment still works after the rejected attempts.
    Address afterBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), uint8_t(18),
                                                      tokenB, std::string("B_Token"), uint8_t(18));
    REQUIRE(afterBook != Address());
    REQUIRE(afterBook != validBook);
    REQUIRE(sdk.callViewFunction(afterBook, &OrderBook::getLotSize) == Utils::exp10<uint256_t>(14));
  }

  TEST_CASE("OrderBook returned timestamps match finalized block microseconds",
            "[contract][orderbook][orderbook-timestamp-units]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookTimestampUnits";
    TestAccount maker = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { maker };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
    uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
    Address orderBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                      tokenB, std::string("B_Token"), decB);

    const uint256_t funding = uint256_t("100000000000000000000");
    sdk.callFunction(tokenA, &ERC20::transfer, maker.address, funding);
    sdk.callFunction(tokenB, &ERC20::transfer, maker.address, funding);
    sdk.callFunction(tokenA, maker, &ERC20::approve, orderBook, funding);
    sdk.callFunction(tokenB, maker, &ERC20::approve, orderBook, funding);

    // A bid at price 10 and an ask at price 20 do not cross, so both rest and
    // each creation transaction keeps its own finalized-block timestamp.
    const Hash bidTx = sdk.callFunction(orderBook, maker, &OrderBook::addBidLimitOrder,
                                        uint256_t("100"), uint256_t("10"));
    const Hash askTx = sdk.callFunction(orderBook, maker, &OrderBook::addAskLimitOrder,
                                        uint256_t("100"), uint256_t("20"));

    const uint64_t bidTimestamp =
      sdk.getBlock(sdk.getTx(bidTx).blockHeight, nullptr)->getTimestamp();
    const uint64_t askTimestamp =
      sdk.getBlock(sdk.getTx(askTx).blockHeight, nullptr)->getTimestamp();
    // Native block time is epoch microseconds. A milliseconds interpretation
    // would be roughly three orders of magnitude smaller than this bound.
    REQUIRE(bidTimestamp > uint64_t(1000000000000000));
    REQUIRE(askTimestamp > uint64_t(1000000000000000));

    const auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
    const auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
    REQUIRE(bids.size() == 1);
    REQUIRE(asks.size() == 1);
    REQUIRE(std::get<1>(bids[0]) == bidTimestamp);
    REQUIRE(std::get<1>(asks[0]) == askTimestamp);

    const Order firstBid = sdk.callViewFunction(orderBook, &OrderBook::getFirstBid);
    const Order firstAsk = sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk);
    REQUIRE(std::get<1>(firstBid) == bidTimestamp);
    REQUIRE(std::get<1>(firstAsk) == askTimestamp);

    // `OrderBook::getUserOrders` returns a tuple that also carries
    // `StopOrder`s, whose tuple elements are declared `const`. The shared ABI
    // decoder assigns decoded fields back into the tuple, which cannot compile
    // for const elements, so decode the identical ABI layout into a mirror
    // tuple with non-const fields. The encoded wire shape and the values
    // returned by the deployed view are unchanged.
    using StopOrderMirror = std::tuple<uint256_t, uint64_t, Address, uint256_t,
                                       uint256_t, uint256_t, OrderSide, OrderType>;
    using UserOrdersMirror = std::tuple<std::vector<Order>, std::vector<Order>,
                                        std::vector<StopOrderMirror>>;
    // The deployed contract registers "getUserOrders" under its historical
    // selector name, so encode that exact name directly.
    Bytes userOrdersCall = encodeCallData<Address>("getUserOrders", maker.address);
    Gas userOrdersGas(10'000'000);
    // `TestAccount::address` is const and `getChainOwnerAccount()` returns the
    // account by value, so reading the member directly yields a const rvalue.
    // `FromField` requires a borrowed byte range, which a non-reference rvalue
    // does not satisfy; bind the owner address to a named lvalue first, as the
    // shared `callViewFunction` helpers do.
    const Address userOrdersFrom = sdk.getChainOwnerAccount().address;
    EncodedStaticCallMessage userOrdersMsg(
      userOrdersFrom, orderBook, userOrdersGas, userOrdersCall);
    const Bytes userOrdersBytes = sdk.getState().ethCall(userOrdersMsg);
    const auto userOrders =
      std::get<0>(ABI::Decoder::decodeData<UserOrdersMirror>(userOrdersBytes));
    const auto& userBids = std::get<0>(userOrders);
    const auto& userAsks = std::get<1>(userOrders);
    REQUIRE(userBids.size() == 1);
    REQUIRE(userAsks.size() == 1);
    REQUIRE(std::get<1>(userBids[0]) == bidTimestamp);
    REQUIRE(std::get<1>(userAsks[0]) == askTimestamp);
  }

  TEST_CASE("OrderBook header documents microsecond timestamps",
            "[contract][orderbook][orderbook-timestamp-units][orderbook-timestamp-header]") {
    // Consume the configure-time snapshot of the checked-out header so the
    // regression reads the exact tree under test without depending on a
    // run-time source path.
    const std::string header(bdk_test_snapshot::orderBookHeaderText());
    REQUIRE_FALSE(header.empty());
    // The getter and both tuple field-1 comments must name microseconds, and
    // the stale milliseconds claim must be gone.
    REQUIRE(header.find("Get the current epoch timestamp, in microseconds.") !=
            std::string::npos);
    REQUIRE(header.find("The epoch timestamp of the order's creation, in microseconds.") !=
            std::string::npos);
    REQUIRE(header.find("in milliseconds") == std::string::npos);
  }

  TEST_CASE("OrderBook empty first-order views are defined",
            "[contract][orderbook][orderbook-empty-first-bounds]") {
    // Guard: consume the configure-time snapshot of the
    // checked-out implementation and require an explicit empty-book guard in
    // both first-order views before any behavior that could dereference end().
    // This is fatal, so the old code stops here and still emits a complete
    // report instead of crashing inside the view call.
    const std::string source(bdk_test_snapshot::orderBookSourceText());
    REQUIRE_FALSE(source.empty());
    auto functionBody = [&source](const std::string& signature) {
      const auto begin = source.find(signature);
      if (begin == std::string::npos) return std::string{};
      const auto end = source.find("\n}", begin);
      if (end == std::string::npos) return std::string{};
      return source.substr(begin, end - begin);
    };
    const std::string firstBidBody = functionBody("Order OrderBook::getFirstBid() const");
    const std::string firstAskBody = functionBody("Order OrderBook::getFirstAsk() const");
    REQUIRE_FALSE(firstBidBody.empty());
    REQUIRE_FALSE(firstAskBody.empty());
    REQUIRE(firstBidBody.find("bids_.empty()") != std::string::npos);
    REQUIRE(firstAskBody.find("asks_.empty()") != std::string::npos);

    const std::string dumpPath = testDumpPath + "/testOrderBookEmptyFirstBounds";
    TestAccount maker = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { maker };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));
    const uint8_t decA = sdk.callViewFunction(tokenA, &ERC20::decimals);
    const uint8_t decB = sdk.callViewFunction(tokenB, &ERC20::decimals);
    Address orderBook = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"), decA,
                                                      tokenB, std::string("B_Token"), decB);

    // The specified empty result is the deterministic default Order, which
    // keeps the historical tuple shape and encoding.
    auto requireDefaultOrder = [](const Order& order) {
      REQUIRE(std::get<0>(order) == 0);
      REQUIRE(std::get<1>(order) == 0);
      REQUIRE(std::get<3>(order) == 0);
      REQUIRE(std::get<4>(order) == 0);
      REQUIRE(std::get<5>(order) == OrderType::MARKET);
    };
    auto requireEmpty = [&requireDefaultOrder](const Order& bid, const Order& ask) {
      requireDefaultOrder(bid);
      requireDefaultOrder(ask);
    };

    // Fresh-empty book.
    requireEmpty(sdk.callViewFunction(orderBook, &OrderBook::getFirstBid),
                 sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk));

    // Nonempty positive control: the same selectors must still return the
    // exact first resting orders with their original tuple fields.
    const uint256_t funding = uint256_t("100000000000000000000");
    sdk.callFunction(tokenA, &ERC20::transfer, maker.address, funding);
    sdk.callFunction(tokenB, &ERC20::transfer, maker.address, funding);
    sdk.callFunction(tokenA, maker, &ERC20::approve, orderBook, funding);
    sdk.callFunction(tokenB, maker, &ERC20::approve, orderBook, funding);
    sdk.callFunction(orderBook, maker, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("10"));
    sdk.callFunction(orderBook, maker, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));
    const auto bids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
    const auto asks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
    REQUIRE(bids.size() == 1);
    REQUIRE(asks.size() == 1);
    const Order firstBid = sdk.callViewFunction(orderBook, &OrderBook::getFirstBid);
    const Order firstAsk = sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk);
    REQUIRE(std::get<0>(firstBid) == std::get<0>(bids[0]));
    REQUIRE(std::get<1>(firstBid) == std::get<1>(bids[0]));
    REQUIRE(std::get<3>(firstBid) == std::get<3>(bids[0]));
    REQUIRE(std::get<4>(firstBid) == std::get<4>(bids[0]));
    REQUIRE(std::get<5>(firstBid) == std::get<5>(bids[0]));
    REQUIRE(std::get<0>(firstAsk) == std::get<0>(asks[0]));
    REQUIRE(std::get<1>(firstAsk) == std::get<1>(asks[0]));
    REQUIRE(std::get<3>(firstAsk) == std::get<3>(asks[0]));
    REQUIRE(std::get<4>(firstAsk) == std::get<4>(asks[0]));
    REQUIRE(std::get<5>(firstAsk) == std::get<5>(asks[0]));

    // Drained-empty book: after both resting orders are removed the views
    // must return the same defined default instead of dereferencing end().
    const uint256_t bidId = std::get<0>(bids[0]);
    const uint256_t askId = std::get<0>(asks[0]);
    sdk.callFunction(orderBook, maker, &OrderBook::delBidLimitOrder, bidId);
    sdk.callFunction(orderBook, maker, &OrderBook::delAskLimitOrder, askId);
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
    requireEmpty(sdk.callViewFunction(orderBook, &OrderBook::getFirstBid),
                 sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk));

    // One-sided-empty book, bid side only: the empty ask view must return the
    // defined default while the populated bid view keeps its exact first
    // order, so both getters are validated independently.
    sdk.callFunction(orderBook, maker, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("10"));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
    const auto bidOnlyBids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
    REQUIRE(bidOnlyBids.size() == 1);
    const Order bidOnlyFirst = sdk.callViewFunction(orderBook, &OrderBook::getFirstBid);
    REQUIRE(std::get<0>(bidOnlyFirst) == std::get<0>(bidOnlyBids[0]));
    REQUIRE(std::get<1>(bidOnlyFirst) == std::get<1>(bidOnlyBids[0]));
    REQUIRE(std::get<3>(bidOnlyFirst) == std::get<3>(bidOnlyBids[0]));
    REQUIRE(std::get<4>(bidOnlyFirst) == std::get<4>(bidOnlyBids[0]));
    REQUIRE(std::get<5>(bidOnlyFirst) == std::get<5>(bidOnlyBids[0]));
    requireDefaultOrder(sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk));
    sdk.callFunction(orderBook, maker, &OrderBook::delBidLimitOrder,
                     std::get<0>(bidOnlyBids[0]));

    // One-sided-empty book, ask side only: the mirror case must leave the bid
    // view on the defined default and return the exact resting ask.
    sdk.callFunction(orderBook, maker, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    const auto askOnlyAsks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
    REQUIRE(askOnlyAsks.size() == 1);
    const Order askOnlyFirst = sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk);
    REQUIRE(std::get<0>(askOnlyFirst) == std::get<0>(askOnlyAsks[0]));
    REQUIRE(std::get<1>(askOnlyFirst) == std::get<1>(askOnlyAsks[0]));
    REQUIRE(std::get<3>(askOnlyFirst) == std::get<3>(askOnlyAsks[0]));
    REQUIRE(std::get<4>(askOnlyFirst) == std::get<4>(askOnlyAsks[0]));
    REQUIRE(std::get<5>(askOnlyFirst) == std::get<5>(askOnlyAsks[0]));
    requireDefaultOrder(sdk.callViewFunction(orderBook, &OrderBook::getFirstBid));
    sdk.callFunction(orderBook, maker, &OrderBook::delAskLimitOrder,
                     std::get<0>(askOnlyAsks[0]));

    // Restored book: refill both sides after the drains. The views must again
    // return the exact first resting orders, proving the guard does not alter
    // nonempty behavior on a book restored from an empty state.
    sdk.callFunction(orderBook, maker, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("10"));
    sdk.callFunction(orderBook, maker, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));
    const auto restoredBids = sdk.callViewFunction(orderBook, &OrderBook::getBids);
    const auto restoredAsks = sdk.callViewFunction(orderBook, &OrderBook::getAsks);
    REQUIRE(restoredBids.size() == 1);
    REQUIRE(restoredAsks.size() == 1);
    const Order restoredFirstBid = sdk.callViewFunction(orderBook, &OrderBook::getFirstBid);
    const Order restoredFirstAsk = sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk);
    REQUIRE(std::get<0>(restoredFirstBid) == std::get<0>(restoredBids[0]));
    REQUIRE(std::get<4>(restoredFirstBid) == std::get<4>(restoredBids[0]));
    REQUIRE(std::get<0>(restoredFirstAsk) == std::get<0>(restoredAsks[0]));
    REQUIRE(std::get<4>(restoredFirstAsk) == std::get<4>(restoredAsks[0]));

    // Restored-empty book: draining the restored book must again yield the
    // deterministic default from both first-order views.
    sdk.callFunction(orderBook, maker, &OrderBook::delBidLimitOrder,
                     std::get<0>(restoredBids[0]));
    sdk.callFunction(orderBook, maker, &OrderBook::delAskLimitOrder,
                     std::get<0>(restoredAsks[0]));
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getBids).empty());
    REQUIRE(sdk.callViewFunction(orderBook, &OrderBook::getAsks).empty());
    requireEmpty(sdk.callViewFunction(orderBook, &OrderBook::getFirstBid),
                 sdk.callViewFunction(orderBook, &OrderBook::getFirstAsk));
  }

  namespace {
    /// Minimal EVM assembler for the callback-lifetime oracle. Jump targets are
    /// resolved after the runtime is emitted, so changing a handler cannot
    /// leave a stale hard-coded offset behind.
    class CallbackMockAsm {
     public:
      void op(const uint8_t byte) { code_.push_back(byte); }
      void push1(const uint8_t value) { op(0x60); op(value); }
      void push4(const uint32_t value) {
        op(0x63);
        op(static_cast<uint8_t>((value >> 24) & 0xff));
        op(static_cast<uint8_t>((value >> 16) & 0xff));
        op(static_cast<uint8_t>((value >> 8) & 0xff));
        op(static_cast<uint8_t>(value & 0xff));
      }
      void push2(const std::string& label) {
        op(0x61);
        jumpFixups_.emplace_back(code_.size(), label);
        op(0x00);
        op(0x00);
      }
      void push32(const std::string& word) {
        if (word.size() != 64) throw std::runtime_error("CallbackMockAsm: bad word");
        op(0x7f);
        for (size_t i = 0; i < word.size(); i += 2) {
          code_.push_back(static_cast<uint8_t>(std::stoi(word.substr(i, 2), nullptr, 16)));
        }
      }
      /// Emit a real JUMPDEST and record its offset. Jumping to a label that
      /// does not start with 0x5b aborts the frame with an invalid jump, which
      /// would make the whole oracle fail before any book code runs.
      void label(const std::string& name) {
        op(0x5b);
        labels_.emplace_back(name, code_.size() - 1);
      }
      Bytes assemble() const {
        Bytes out = code_;
        for (const auto& fixup : jumpFixups_) {
          size_t destination = 0;
          bool found = false;
          for (const auto& label : labels_) {
            if (label.first == fixup.second) {
              destination = label.second;
              found = true;
              break;
            }
          }
          if (not found or destination > 0xffff) {
            throw std::runtime_error("CallbackMockAsm: unresolved label");
          }
          out[fixup.first] = static_cast<uint8_t>((destination >> 8) & 0xff);
          out[fixup.first + 1] = static_cast<uint8_t>(destination & 0xff);
        }
        return out;
      }
     private:
      Bytes code_;
      std::vector<std::pair<size_t, std::string>> jumpFixups_;
      std::vector<std::pair<std::string, size_t>> labels_;
    };

    std::string callbackMockHex(const Bytes& bytes) {
      static const char* digits = "0123456789abcdef";
      std::string out;
      out.reserve(bytes.size() * 2);
      for (const uint8_t byte : bytes) {
        out.push_back(digits[(byte >> 4) & 0x0f]);
        out.push_back(digits[byte & 0x0f]);
      }
      return out;
    }

    uint32_t selectorValue(const Bytes& calldata) {
      if (calldata.size() < 4) throw std::runtime_error("selectorValue: short calldata");
      return (static_cast<uint32_t>(calldata[0]) << 24) |
             (static_cast<uint32_t>(calldata[1]) << 16) |
             (static_cast<uint32_t>(calldata[2]) << 8) |
             static_cast<uint32_t>(calldata[3]);
    }

    std::string selectorWordHex(const Bytes& calldata) {
      static const char* digits = "0123456789abcdef";
      if (calldata.size() < 4) throw std::runtime_error("selectorWordHex: short calldata");
      std::string word;
      word.reserve(64);
      for (size_t i = 0; i < 4; ++i) {
        word.push_back(digits[(calldata[i] >> 4) & 0x0f]);
        word.push_back(digits[calldata[i] & 0x0f]);
      }
      word.append(56, '0');
      return word;
    }

    /// Wrap runtime code in the standard init preamble that returns it as the
    /// deployed contract code.
    std::string deployableCallbackMock(const Bytes& runtime) {
      if (runtime.size() > 0xffff) throw std::runtime_error("callback mock: runtime too large");
      Bytes init;
      init.push_back(0x61);
      init.push_back(static_cast<uint8_t>((runtime.size() >> 8) & 0xff));
      init.push_back(static_cast<uint8_t>(runtime.size() & 0xff));
      init.push_back(0x60); init.push_back(0x0e);  // runtime starts at offset 14
      init.push_back(0x60); init.push_back(0x00);
      init.push_back(0x39);                        // CODECOPY
      init.push_back(0x61);
      init.push_back(static_cast<uint8_t>((runtime.size() >> 8) & 0xff));
      init.push_back(static_cast<uint8_t>(runtime.size() & 0xff));
      init.push_back(0x60); init.push_back(0x00);
      init.push_back(0xf3);                        // RETURN
      init.insert(init.end(), runtime.begin(), runtime.end());
      return "0x" + callbackMockHex(init);
    }
  }

  TEST_CASE("OrderBook cancellation callback lifetime",
            "[contract][orderbook][callback-lifetime]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookCallbackLifetime";
    TestAccount caller = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { caller };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));

    const Bytes addSelector = encodeCallData("add", Address());
    const Bytes cancelSelector = encodeCallData("cancel", uint256_t(0));
    const Bytes addAskSelector =
      encodeCallData("addAskLimitOrder", uint256_t(0), uint256_t(0));
    const Bytes delAskSelector = encodeCallData("delAskLimitOrder", uint256_t(0));

    CallbackMockAsm mock;
    // selector = calldata[0..3]
    mock.push1(0x00); mock.op(0x35); mock.push1(0xe0); mock.op(0x1c);
    mock.op(0x80); mock.push4(0x70a08231u); mock.op(0x14);
    mock.push2("balance"); mock.op(0x57);
    mock.op(0x80); mock.push4(0xa9059cbbu); mock.op(0x14);
    mock.push2("transfer"); mock.op(0x57);
    mock.op(0x80); mock.push4(0x23b872ddu); mock.op(0x14);
    mock.push2("transferFrom"); mock.op(0x57);
    mock.op(0x80); mock.push4(0x313ce567u); mock.op(0x14);
    mock.push2("decimals"); mock.op(0x57);
    mock.op(0x80); mock.push4(selectorValue(addSelector)); mock.op(0x14);
    mock.push2("add"); mock.op(0x57);
    mock.op(0x80); mock.push4(selectorValue(cancelSelector)); mock.op(0x14);
    mock.push2("cancel"); mock.op(0x57);
    // fallback: return a zero word
    mock.push1(0x00); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    // balanceOf(book) reports the transfer counter; every other account gets a
    // balance large enough to pass the escrow precondition.
    mock.label("balance");
    mock.push1(0x04); mock.op(0x35);
    mock.push1(0x01); mock.op(0x54);
    mock.op(0x14); mock.push2("balance_book"); mock.op(0x57);
    mock.push32(std::string("01") + std::string(62, '0'));
    mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);
    mock.label("balance_book");
    mock.push1(0x00); mock.op(0x54);
    mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    // transfer increments the counter and re-enters the book on the first call.
    mock.label("transfer");
    mock.push1(0x00); mock.op(0x54); mock.push1(0x01); mock.op(0x01);
    mock.push1(0x00); mock.op(0x55);
    mock.push1(0x00); mock.op(0x54); mock.push1(0x01); mock.op(0x14);
    mock.push2("reenter"); mock.op(0x57);
    mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    // reenter: book.delAskLimitOrder(slot2), ignoring the nested result.
    mock.label("reenter");
    mock.push32(selectorWordHex(delAskSelector));
    mock.push1(0x00); mock.op(0x52);
    mock.push1(0x02); mock.op(0x54); mock.push1(0x04); mock.op(0x52);
    mock.push1(0x00); mock.push1(0x00); mock.push1(0x24); mock.push1(0x00);
    mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
    mock.op(0x50);
    mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    mock.label("transferFrom");
    mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    mock.label("decimals");
    mock.push1(0x12); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    // add(book): remember the book and create one ask owned by this mock.
    mock.label("add");
    mock.push1(0x04); mock.op(0x35); mock.push1(0x01); mock.op(0x55);
    mock.push1(0x00); mock.push1(0x00); mock.op(0x55);
    mock.push32(selectorWordHex(addAskSelector));
    mock.push1(0x00); mock.op(0x52);
    mock.push1(0x64); mock.push1(0x04); mock.op(0x52);   // amount = 100
    mock.push1(0x14); mock.push1(0x24); mock.op(0x52);   // price = 20
    mock.push1(0x00); mock.push1(0x00); mock.push1(0x44); mock.push1(0x00);
    mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
    mock.op(0x50);
    mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    // cancel(id): ask the book to cancel the supplied identity.
    mock.label("cancel");
    mock.push32(selectorWordHex(delAskSelector));
    mock.push1(0x00); mock.op(0x52);
    mock.push1(0x04); mock.op(0x35); mock.push1(0x04); mock.op(0x52);
    // Publish the identity under cancellation in slot 2 so the nested callback
    // fired by the refund targets the same order instead of id 0.
    mock.push1(0x04); mock.op(0x35); mock.push1(0x02); mock.op(0x55);
    mock.push1(0x00); mock.push1(0x00); mock.push1(0x24); mock.push1(0x00);
    mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
    mock.op(0x50);
    mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
    mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

    Address maliciousToken =
      sdk.deployBytecode(Hex::toBytes(deployableCallbackMock(mock.assemble())));
    REQUIRE(maliciousToken != Address());

    Address book = sdk.deployContract<OrderBook>(maliciousToken, std::string("A_Token"),
                                                 uint8_t(18), tokenB,
                                                 std::string("B_Token"), uint8_t(18));
    REQUIRE(book != Address());

    auto send = [&sdk, &caller](const Address& to, const Bytes& data) {
      auto tx = sdk.createNewTx(caller, to, 0, data);
      sdk.advanceChain({tx});
    };

    send(maliciousToken, encodeCallData("add", book));
    const std::vector<Order> asks = sdk.callViewFunction(book, &OrderBook::getAsks);
    REQUIRE(asks.size() == 1);
    const uint256_t orderId = std::get<0>(asks[0]);
    REQUIRE(std::get<2>(asks[0]) != Address());
    // The escrow precondition is satisfied through the mock's reported balance.
    REQUIRE(sdk.callViewFunction(maliciousToken, &ERC20::balanceOf, book) == uint256_t("0"));

    send(maliciousToken, encodeCallData("cancel", orderId));

    REQUIRE(sdk.callViewFunction(book, &OrderBook::getAsks).empty());
    // The fixed cancellation erases the identity before its single refund, so
    // the reentrant callback observes no order and exactly one transfer runs.
    REQUIRE(sdk.callViewFunction(maliciousToken, &ERC20::balanceOf, book) == uint256_t("1"));
    // A later cancellation of the same identity is also a no-op.
    send(maliciousToken, encodeCallData("cancel", orderId));
    REQUIRE(sdk.callViewFunction(maliciousToken, &ERC20::balanceOf, book) == uint256_t("1"));
  }

  namespace {
    /// Build a token mock that re-enters the order book from inside the ERC20
    /// transfer it receives. The add/del selectors are parameters so the same
    /// proven bytecode shape can model both an ask token (asset A) and a bid
    /// token (asset B). The optional foreign-cancel handler lets the oracle
    /// aim the nested cancellation at an identity owned by somebody else.
    std::string buildCallbackMockHex(const Bytes& addSelector,
                                     const Bytes& delSelector,
                                     const Bytes& foreignCancelSelector) {
      CallbackMockAsm mock;
      // selector = calldata[0..3]
      mock.push1(0x00); mock.op(0x35); mock.push1(0xe0); mock.op(0x1c);
      mock.op(0x80); mock.push4(0x70a08231u); mock.op(0x14);
      mock.push2("balance"); mock.op(0x57);
      mock.op(0x80); mock.push4(0xa9059cbbu); mock.op(0x14);
      mock.push2("transfer"); mock.op(0x57);
      mock.op(0x80); mock.push4(0x23b872ddu); mock.op(0x14);
      mock.push2("transferFrom"); mock.op(0x57);
      mock.op(0x80); mock.push4(0x313ce567u); mock.op(0x14);
      mock.push2("decimals"); mock.op(0x57);
      // The test drives setup through add(address) and cancel(uint256); the
      // mock's own nested calls use addSelector and delSelector. Dispatch the
      // setup selectors explicitly, otherwise these handlers are unreachable
      // and every setup transaction falls through to the zero-word fallback.
      const Bytes setupAddSelector = encodeCallData("add", Address());
      const Bytes setupCancelSelector = encodeCallData("cancel", uint256_t(0));
      mock.op(0x80); mock.push4(selectorValue(setupAddSelector)); mock.op(0x14);
      mock.push2("add"); mock.op(0x57);
      mock.op(0x80); mock.push4(selectorValue(setupCancelSelector)); mock.op(0x14);
      mock.push2("cancel"); mock.op(0x57);
      if (not foreignCancelSelector.empty()) {
        mock.op(0x80); mock.push4(selectorValue(foreignCancelSelector)); mock.op(0x14);
        mock.push2("cancelForeign"); mock.op(0x57);
      }
      // fallback: return a zero word
      mock.push1(0x00); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      // balanceOf(book) reports the transfer counter; every other account gets
      // a balance large enough to pass the escrow precondition.
      mock.label("balance");
      mock.push1(0x04); mock.op(0x35);
      mock.push1(0x01); mock.op(0x54);
      mock.op(0x14); mock.push2("balance_book"); mock.op(0x57);
      mock.push32(std::string("01") + std::string(62, '0'));
      mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);
      mock.label("balance_book");
      mock.push1(0x00); mock.op(0x54);
      mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      // transfer increments the counter and re-enters the book on the first call.
      mock.label("transfer");
      mock.push1(0x00); mock.op(0x54); mock.push1(0x01); mock.op(0x01);
      mock.push1(0x00); mock.op(0x55);
      mock.push1(0x00); mock.op(0x54); mock.push1(0x01); mock.op(0x14);
      mock.push2("reenter"); mock.op(0x57);
      mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      // reenter: book.del*(slot2), ignoring the nested result.
      mock.label("reenter");
      mock.push32(selectorWordHex(delSelector));
      mock.push1(0x00); mock.op(0x52);
      mock.push1(0x02); mock.op(0x54); mock.push1(0x04); mock.op(0x52);
      mock.push1(0x00); mock.push1(0x00); mock.push1(0x24); mock.push1(0x00);
      mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
      mock.op(0x50);
      mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      mock.label("transferFrom");
      mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      mock.label("decimals");
      mock.push1(0x12); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      // add(book): remember the book and create one order owned by this mock.
      mock.label("add");
      mock.push1(0x04); mock.op(0x35); mock.push1(0x01); mock.op(0x55);
      mock.push1(0x00); mock.push1(0x00); mock.op(0x55);
      mock.push32(selectorWordHex(addSelector));
      mock.push1(0x00); mock.op(0x52);
      mock.push1(0x64); mock.push1(0x04); mock.op(0x52);   // amount = 100
      mock.push1(0x14); mock.push1(0x24); mock.op(0x52);   // price = 20
      mock.push1(0x00); mock.push1(0x00); mock.push1(0x44); mock.push1(0x00);
      mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
      mock.op(0x50);
      mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      // cancel(id): ask the book to cancel the supplied identity and publish
      // that identity under slot 2 for the nested callback.
      mock.label("cancel");
      mock.push32(selectorWordHex(delSelector));
      mock.push1(0x00); mock.op(0x52);
      mock.push1(0x04); mock.op(0x35); mock.push1(0x04); mock.op(0x52);
      mock.push1(0x04); mock.op(0x35); mock.push1(0x02); mock.op(0x55);
      mock.push1(0x00); mock.push1(0x00); mock.push1(0x24); mock.push1(0x00);
      mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
      mock.op(0x50);
      mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
      mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);

      if (not foreignCancelSelector.empty()) {
        // cancelForeign(ownId, nestedId): cancel ownId but aim the nested
        // callback at nestedId, which is owned by another account.
        mock.label("cancelForeign");
        mock.push32(selectorWordHex(delSelector));
        mock.push1(0x00); mock.op(0x52);
        mock.push1(0x04); mock.op(0x35); mock.push1(0x04); mock.op(0x52);
        mock.push1(0x24); mock.op(0x35); mock.push1(0x24); mock.op(0x52);
        mock.push1(0x24); mock.op(0x35); mock.push1(0x02); mock.op(0x55);
        mock.push1(0x00); mock.push1(0x00); mock.push1(0x24); mock.push1(0x00);
        mock.push1(0x00); mock.push1(0x01); mock.op(0x54); mock.op(0x5a); mock.op(0xf1);
        mock.op(0x50);
        mock.push1(0x01); mock.push1(0x00); mock.op(0x52);
        mock.push1(0x20); mock.push1(0x00); mock.op(0xf3);
      }

      return deployableCallbackMock(mock.assemble());
    }
  }

  TEST_CASE("OrderBook match callback lifetime",
            "[contract][orderbook][callback-lifetime]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookMatchCallbackLifetime";
    TestAccount caller = TestAccount::newRandomAccount();
    TestAccount bidder = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { caller, bidder };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));

    const Bytes addAskSelector =
      encodeCallData("addAskLimitOrder", uint256_t(0), uint256_t(0));
    const Bytes delAskSelector = encodeCallData("delAskLimitOrder", uint256_t(0));

    Address mockToken = sdk.deployBytecode(Hex::toBytes(
      buildCallbackMockHex(addAskSelector, delAskSelector, Bytes())));
    REQUIRE(mockToken != Address());

    Address book = sdk.deployContract<OrderBook>(mockToken, std::string("A_Token"),
                                                 uint8_t(18), tokenB,
                                                 std::string("B_Token"), uint8_t(18));
    REQUIRE(book != Address());

    auto send = [&sdk, &caller](const Address& to, const Bytes& data) {
      auto tx = sdk.createNewTx(caller, to, 0, data);
      sdk.advanceChain({tx});
    };

    send(mockToken, encodeCallData("add", book));
    const std::vector<Order> asks = sdk.callViewFunction(book, &OrderBook::getAsks);
    REQUIRE(asks.size() == 1);

    const uint256_t funding = uint256_t("1000000000000000000");
    sdk.callFunction(tokenB, &ERC20::transfer, bidder.address, funding);
    sdk.callFunction(tokenB, bidder, &ERC20::approve, book, funding);
    sdk.callFunction(book, bidder, &OrderBook::addBidLimitOrder,
                     uint256_t("100"), uint256_t("20"));

    REQUIRE(sdk.callViewFunction(book, &OrderBook::getAsks).empty());
    REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).empty());
    // The matched ask is consumed before the asset A transfer, so the callback
    // fired by that transfer cannot refund the escrow a second time.
    REQUIRE(sdk.callViewFunction(mockToken, &ERC20::balanceOf, book) == uint256_t("1"));
  }

  TEST_CASE("OrderBook bid cancellation callback lifetime",
            "[contract][orderbook][callback-lifetime]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookBidCallbackLifetime";
    TestAccount caller = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { caller };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenA = sdk.deployContract<ERC20>(std::string("A_Token"), std::string("TKN_A"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));

    const Bytes addBidSelector =
      encodeCallData("addBidLimitOrder", uint256_t(0), uint256_t(0));
    const Bytes delBidSelector = encodeCallData("delBidLimitOrder", uint256_t(0));

    Address mockToken = sdk.deployBytecode(Hex::toBytes(
      buildCallbackMockHex(addBidSelector, delBidSelector, Bytes())));
    REQUIRE(mockToken != Address());

    Address book = sdk.deployContract<OrderBook>(tokenA, std::string("A_Token"),
                                                 uint8_t(18), mockToken,
                                                 std::string("B_Token"), uint8_t(18));
    REQUIRE(book != Address());

    auto send = [&sdk, &caller](const Address& to, const Bytes& data) {
      auto tx = sdk.createNewTx(caller, to, 0, data);
      sdk.advanceChain({tx});
    };

    send(mockToken, encodeCallData("add", book));
    const std::vector<Order> bids = sdk.callViewFunction(book, &OrderBook::getBids);
    REQUIRE(bids.size() == 1);
    const uint256_t orderId = std::get<0>(bids[0]);

    send(mockToken, encodeCallData("cancel", orderId));

    REQUIRE(sdk.callViewFunction(book, &OrderBook::getBids).empty());
    // The bid is erased before its refund, so the re-entrant cancellation
    // observes no order and exactly one transfer runs.
    REQUIRE(sdk.callViewFunction(mockToken, &ERC20::balanceOf, book) == uint256_t("1"));
    send(mockToken, encodeCallData("cancel", orderId));
    REQUIRE(sdk.callViewFunction(mockToken, &ERC20::balanceOf, book) == uint256_t("1"));
  }

  TEST_CASE("OrderBook rejected callback lifetime",
            "[contract][orderbook][callback-lifetime]") {
    const std::string dumpPath = testDumpPath + "/testOrderBookRejectedCallbackLifetime";
    TestAccount caller = TestAccount::newRandomAccount();
    TestAccount foreignOwner = TestAccount::newRandomAccount();
    std::vector<TestAccount> participants = { caller, foreignOwner };
    SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(dumpPath, participants);

    Address tokenB = sdk.deployContract<ERC20>(std::string("B_Token"), std::string("TKN_B"),
                                               uint8_t(18), uint256_t("10000000000000000000000"));

    const Bytes addAskSelector =
      encodeCallData("addAskLimitOrder", uint256_t(0), uint256_t(0));
    const Bytes delAskSelector = encodeCallData("delAskLimitOrder", uint256_t(0));
    const Bytes foreignCancelSelector =
      encodeCallData("cancelForeign", uint256_t(0), uint256_t(0));

    Address mockToken = sdk.deployBytecode(Hex::toBytes(
      buildCallbackMockHex(addAskSelector, delAskSelector, foreignCancelSelector)));
    REQUIRE(mockToken != Address());

    Address book = sdk.deployContract<OrderBook>(mockToken, std::string("A_Token"),
                                                 uint8_t(18), tokenB,
                                                 std::string("B_Token"), uint8_t(18));
    REQUIRE(book != Address());

    // A real account rests an ask, then the mock rests its own ask.
    sdk.callFunction(book, foreignOwner, &OrderBook::addAskLimitOrder,
                     uint256_t("100"), uint256_t("20"));
    auto send = [&sdk, &caller](const Address& to, const Bytes& data) {
      auto tx = sdk.createNewTx(caller, to, 0, data);
      sdk.advanceChain({tx});
    };
    send(mockToken, encodeCallData("add", book));

    const std::vector<Order> asks = sdk.callViewFunction(book, &OrderBook::getAsks);
    REQUIRE(asks.size() == 2);
    uint256_t mockAskId = 0;
    uint256_t foreignAskId = 0;
    for (const auto& order : asks) {
      if (std::get<2>(order) == mockToken) {
        mockAskId = std::get<0>(order);
      } else {
        foreignAskId = std::get<0>(order);
      }
    }
    REQUIRE(mockAskId != foreignAskId);

    // The mock cancels its own ask while aiming the nested callback at the
    // foreign identity. The nested cancellation fails with INVALID_OWNER, and
    // a native failure poisons the whole transaction: the runtime
    // rejects the transaction outright instead of applying a partial
    // cancellation. The rejection therefore has to surface before the
    // transaction is included, and the state must be exactly as before.
    bool rejected = false;
    try {
      send(mockToken, encodeCallData("cancelForeign", mockAskId, foreignAskId));
    } catch (const std::exception&) {
      rejected = true;
    }
    REQUIRE(rejected);

    // Whole-transaction rollback: the mock's own ask had already been erased
    // when the nested callback failed, so both asks surviving with their
    // original identity, owner, amount and price proves the transaction was
    // not partially applied.
    const std::vector<Order> remaining = sdk.callViewFunction(book, &OrderBook::getAsks);
    REQUIRE(remaining.size() == 2);
    bool sawMockAsk = false;
    bool sawForeignAsk = false;
    for (const auto& order : remaining) {
      if (std::get<0>(order) == mockAskId) {
        sawMockAsk = true;
        REQUIRE(std::get<2>(order) == mockToken);
        REQUIRE(std::get<3>(order) == uint256_t("100"));
        REQUIRE(std::get<4>(order) == uint256_t("20"));
      } else if (std::get<0>(order) == foreignAskId) {
        sawForeignAsk = true;
        REQUIRE(std::get<2>(order) == foreignOwner.address);
        REQUIRE(std::get<3>(order) == uint256_t("100"));
        REQUIRE(std::get<4>(order) == uint256_t("20"));
      }
    }
    REQUIRE(sawMockAsk);
    REQUIRE(sawForeignAsk);
  }
}
