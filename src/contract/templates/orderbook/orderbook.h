/*
  Copyright (c) [2023] [Sparq Network]

  This software is distributed under the MIT License.
  See the LICENSE.txt file in the project root for more information.
*/

#ifndef ORDERBOOK_H
#define ORDERBOOK_H

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../standards/erc20.h"

#include "../../dynamiccontract.h"
#include "../../variables/safeuint.h"
#include "../../variables/safestring.h"
#include "../../variables/safeaddress.h"
#include "../../variables/safemultiset.h"

#include "../../../utils/db.h"
#include "../../../utils/utils.h"
#include "../../../utils/strings.h"

/// Enum for identifying order types (market or limit, and the respective stops).
enum OrderType { MARKET, LIMIT, STOPMARKET, STOPLIMIT };

/// Enum for identifying order side (bid or ask).
enum OrderSide { BID, ASK };

/// Order Fields
enum OrderField {
  ID = 0,
  TIMESTAMP,
  OWNER,
  AMOUNT,
  PRICE,
  TYPE
};

/**
 * Tuple for a given stop order in the book.
 * 0 - const uint256_t  - id          - Sequential unique ID of the order.
 * 1 - const uint       - timestamp   - The epoch timestamp of the order's creation, in microseconds.
 * 2 - const Address    - owner       - The address that made the order.
 * 3 - uint256_t        - tokenAmount - The amount of the asset the order has to offer (tokenA for bids, tokenB for asks).
 * 4 - const uint256_t  - tokenPrice  - The unit price of the asset the order has to offer in WEI of tokenB.
 * 5 - const uint256_t  - stopLimit   - The stop limit price of the order (only for stop limit orders), in WEI.
 * 6 - const OrderSide  - side        - Whether the order originally is a bid or ask.
 * 7 - const OrderType  - type        - Whether the order originally is a market or limit.
 */
using StopOrder = std::tuple<const uint256_t,
                             const uint64_t,
                             const Address,
                             uint256_t,
                             const uint256_t,
                             const uint256_t,
                             const OrderSide,
                             const OrderType>;

/**
 * Lesser comparison operator.
 * @param lhs The left hand side of the comparison.
 * @param rhs The right hand side of the comparison.
 * @return True if lhs < rhs, false otherwise.
 */
inline bool operator<(const StopOrder& lhs, const StopOrder& rhs) {
  const auto& lhs_stopLimit = std::get<5>(lhs);
  const auto& rhs_stopLimit = std::get<5>(rhs);
  const auto& lhs_timestamp = std::get<1>(lhs);
  const auto& rhs_timestamp = std::get<1>(rhs);
  return (lhs_stopLimit < rhs_stopLimit) ||
    (lhs_stopLimit == rhs_stopLimit && lhs_timestamp < rhs_timestamp);
}

/**
 * Higher comparison operator.
 * @param lhs The left hand side of the comparison.
 * @param rhs The right hand side of the comparison.
 * @return True if lhs > rhs, false otherwise.
 */
inline bool operator>(const StopOrder& lhs, const StopOrder& rhs) {
  const auto& lhs_stopLimit = std::get<5>(lhs);
  const auto& rhs_stopLimit = std::get<5>(rhs);
  const auto& lhs_timestamp = std::get<1>(lhs);
  const auto& rhs_timestamp = std::get<1>(rhs);
  return (lhs_stopLimit > rhs_stopLimit) ||
    (lhs_stopLimit == rhs_stopLimit && lhs_timestamp < rhs_timestamp);
}

/**
 * Tuple for a given order in the book.
 * 0 - const uint256_t  - id          - Sequential unique ID of the order.
 * 1 - const uint       - timestamp   - The epoch timestamp of the order's creation, in microseconds.
 * 2 - const Address    - owner       - The address that made the order.
 * 3 - uint256_t        - tokenAmount - The amount of the asset the order has to offer (tokenA for bids, tokenB for asks).
 * 4 - const uint256_t  - tokenPrice  - The unit price of the asset the order has to offer in WEI of tokenB.
 * 5 - const OrderType  - type        - Whether the order originally is a market or limit.
 */
using Order = std::tuple<uint256_t,
                         uint64_t,
                         Address,
                         uint256_t,
                         uint256_t,
                         OrderType>;

// using Order = std::tuple<const uint256_t,
//                          const uint64_t,
//                          const Address,
//                          uint256_t,
//                          const uint256_t,
//                          const OrderType>;

/**
 * Lesser comparison operator.
 * @param lhs The left hand side of the comparison.
 * @param rhs The right hand side of the comparison.
 * @return True if lhs < rhs, false otherwise.
 */
inline bool operator<(const Order& lhs, const Order& rhs) {
  const auto& lhs_assetPrice = std::get<4>(lhs);
  const auto& rhs_assetPrice = std::get<4>(rhs);
  const auto& lhs_timestamp = std::get<1>(lhs);
  const auto& rhs_timestamp = std::get<1>(rhs);
  const auto& lhs_id = std::get<0>(lhs);
  const auto& rhs_id = std::get<0>(rhs);
  // Price/time priority, with the sequential order ID as a deterministic
  // tie-break so equal price/time orders remain distinct identities.
  return (lhs_assetPrice < rhs_assetPrice) ||
    (lhs_assetPrice == rhs_assetPrice && lhs_timestamp < rhs_timestamp) ||
    (lhs_assetPrice == rhs_assetPrice && lhs_timestamp == rhs_timestamp &&
     lhs_id < rhs_id);
}

/**
 * Higher comparison operator.
 * @param lhs The left hand side of the comparison.
 * @param rhs The right hand side of the comparison.
 * @return True if lhs > rhs, false otherwise.
 */
inline bool operator>(const Order& lhs, const Order& rhs) {
  const auto& lhs_assetPrice = std::get<4>(lhs);
  const auto& rhs_assetPrice = std::get<4>(rhs);
  const auto& lhs_timestamp = std::get<1>(lhs);
  const auto& rhs_timestamp = std::get<1>(rhs);
  const auto& lhs_id = std::get<0>(lhs);
  const auto& rhs_id = std::get<0>(rhs);
  // Price/time priority (earlier timestamp first at equal price), with the
  // sequential order ID as a deterministic tie-break.
  return (lhs_assetPrice > rhs_assetPrice) ||
    (lhs_assetPrice == rhs_assetPrice && lhs_timestamp < rhs_timestamp) ||
    (lhs_assetPrice == rhs_assetPrice && lhs_timestamp == rhs_timestamp &&
     lhs_id < rhs_id);
}

inline Order orderFromStopOrder(const StopOrder& stopOrder, const uint64_t& timestamp)
{
  return std::make_tuple(std::get<0>(stopOrder),
                         timestamp,
                         std::get<2>(stopOrder),
                         std::get<3>(stopOrder),
                         std::get<4>(stopOrder),
                         std::get<7>(stopOrder));
}

/// Contract template for a given exchange pair order book.
class OrderBook : public DynamicContract {
private:
  SafeUint256_t nextOrderID_;                           ///< Counter for the next order ID.
  SafeAddress addressAssetA_;                           ///< Address of the first asset of the pair. HAS TO BE AN ERC20 TOKEN.
  SafeAddress addressAssetB_;                           ///< Address of the second asset of the pair. HAS TO BE AN ERC20 TOKEN.
  SafeString tickerAssetA_;                             ///< Ticker of the first asset of the pair.
  SafeString tickerAssetB_;                             ///< Ticker of the second asset of the pair.
  SafeUint256_t spread_;                                ///< Current market spread.

  SafeUint256_t tickSize_;                              ///< The tick size of the order book (minimum difference between price levels). \
                                                        Should be pow(10, AssetB_.decimals() - 4), tokens MUST have at least 8 decimals.

  SafeUint256_t lotSize_;                               ///< The lot size of the order book (minimum difference between order amounts). \
                                                        Should be pow(10, AssetA_.decimals() - 4), tokens MUST have at least 8 decimals.

  SafeUint256_t lastPrice_;                             ///< The last price of the pair.
  const uint256_t precision_ = 10000;                   ///< Equivalent to 10^4, difference between tick/lot size to the actual token value

  SafeMultiSet<Order, std::greater<Order>> bids_;       ///< List of currently active bids, from highest to lowest price.
  SafeMultiSet<Order, std::less<Order>> asks_;          ///< List of currently active asks, from lowest to highest price.
  SafeMultiSet<StopOrder, std::less<StopOrder>> stops_; ///< List of stop orders, from lower to highest stop price.

  /**
   * Transfer tokens from an address to the order book contract.
   * @param address the address where to get the tokens from.
   * @param amount the amount to be transferred.
   */
  inline void transferToContract(const Address& address,
                                 const uint256_t& amount);

  /**
   * Take the next order ID before the first external call of an add function.
   * A token can place another order while it is called. If the ID were taken
   * only at the end, both orders would get the same one, and cancelling either
   * would delete both.
   * @return the reserved ID, or nullopt at a legacy height.
   */
  std::optional<uint256_t> reserveOrderID();

  /**
   * Advance the ID counter at the end of an add function at a legacy height.
   * @param reservedID the result of reserveOrderID().
   */
  void finishOrderID(const std::optional<uint256_t>& reservedID);

  /**
   * Create a order.
   * @param tokenAmount the order asset amount.
   * @param tokenPrice the order asset prince.
   * @param orderType the order type.
   * @param reservedID the result of reserveOrderID().
   * @return Order the nearly created order.
   */
  Order makeOrder(const uint256_t& tokenAmount,
                  const uint256_t& tokenPrice,
                  const OrderType orderType,
                  const std::optional<uint256_t>& reservedID) const;

  /**
   * Execute the order, i.e, transfer the token amount to the ask owner and
   * transfer the asset amount to the bid owner.
   *
   * @param askOwner the address of the ask owner.
   * @param bidOwner the address of the bid owner.
   * @param bidOwner the address of the bid owner.
   * @param tokenAmount the token amount to be transferred to the ask owner.
   * @param assetAmount the asset amount to be transferred to the bid owner.
   */
  void executeOrder(const Address& askOwner,
                    const Address& bidOwner,
                    const uint256_t& tokenAmount,
                    const uint256_t& assetAmount);

  /**
   * Insert an ask order to the ask order list.
   * @param askOrder the ask order to be inserted.
   */
  inline void insertAskOrder(Order&& askOrder);

  /**
   * Insert an bid order to the ask order list.
   * @param bidOrder the bid order to be inserted.
   */
  inline void insertBidOrder(Order&& bidOrder);

  /**
   * Erase (remove) an ask order from the ask order list.
   * @param askOrder the ask order to be removed.
   */
  inline void eraseAskOrder(const Order& askOrder);

  /**
   * Erase (remove) a bid order from the bid order list.
   * @param bidOrder the bid order to be removed.
   */
  inline void eraseBidOrder(const Order& bidOrder);

  /**
   * Erase exactly the ask order carrying the given unique ID.
   * @param id The unique order identifier.
   */
  inline void eraseAskOrderById(const uint256_t& id);

  /**
   * Erase exactly the bid order carrying the given unique ID.
   * @param id The unique order identifier.
   */
  inline void eraseBidOrderById(const uint256_t& id);

  /**
   * Look up an ask order by its stable unique ID.
   * @param id The unique order identifier.
   * @return A copy of the order when found, std::nullopt otherwise.
   */
  std::optional<Order> findAskOrderById(const uint256_t& id) const;

  /**
   * Look up a bid order by its stable unique ID.
   * @param id The unique order identifier.
   * @return A copy of the order when found, std::nullopt otherwise.
   */
  std::optional<Order> findBidOrderById(const uint256_t& id) const;

  /**
   * Reduce the remaining amount of the identified ask order after a fill,
   * erasing only that identity once fully filled.
   * @param id The unique order identifier.
   * @param filledAmount The amount that was filled.
   */
  void consumeAskOrder(const uint256_t& id, const uint256_t& filledAmount);

  /**
   * Reduce the remaining amount of the identified bid order after a fill,
   * erasing only that identity once fully filled.
   * @param id The unique order identifier.
   * @param filledAmount The amount that was filled.
   */
  void consumeBidOrder(const uint256_t& id, const uint256_t& filledAmount);

  /**
   * Evaluate the bid order, i.e, try to find the a matching ask order and
   * execute the order pair, if the order isn't filled add the bid order to
   * the bid order list (passive order).
   * @param bidOrder the bid order.
   */
  void evaluateBidOrder(Order&& bidOrder);

  /**
   * Evaluate the bid order, i.e, try to find the a matching ask order and
   * execute the order pair, if the order isn't filled the bid order is not
   * added to bid order list.
   * @param bidOrder the bid order. Its price is the highest one to accept (0 = no limit).
   * @param bidOwnerBalance the asset B balance of the bid owner, the most the
   * order may cost after the last legacy height.
   */
  void evaluateMarketBidOrder(Order&& bidOrder, const uint256_t& bidOwnerBalance);

  /**
   * Get the largest amount that can be bought with the given funds.
   * @param funds the asset B amount to spend.
   * @param tokenPrice the order asset price, not zero.
   * @return the largest amount whose payment (rounded down) is not above the funds.
   */
  uint256_t affordableAmount(const uint256_t& funds, const uint256_t& tokenPrice) const;

  /**
   * Evaluate the ask order, i.e, try to find the a matching bid order and
   * execute the order pair, if the order isn't filled add the ask order to
   * the ask order list (passive order).
   * @param askOrder the ask order.
   */
  void evaluateAskOrder(Order&& askOrder);

  /**
   * Check if an order pays nothing for its whole amount: its price is zero, or
   * the payment rounds down to zero.
   * @param tokenAmount the order asset amount.
   * @param tokenPrice the order asset price.
   * @return true if filling the whole order would move asset A for no asset B.
   */
  bool paysNothing(const uint256_t& tokenAmount, const uint256_t& tokenPrice) const;

  /// First resting ask (lowest price) that does not pay nothing, or nullptr.
  const Order* firstPayingAsk() const;

  /// First resting bid (highest price) that does not pay nothing, or nullptr.
  const Order* firstPayingBid() const;

  /**
   * Find a matching ask order for an arbitrary bid order.
   * @param bidOrder the bid order.
   * @return A order pointer if an ask order was found, nullptr otherwise.
   */
  Order* findMatchAskOrder(const Order& bidOrder);

  /**
   * Find a matching bid order for an arbitrary ask order.
   * @param askOrder the ask order.
   * @return A order pointer if a bid order was found, nullptr otherwise.
   */
  Order* findMatchBidOrder(const Order& askOrder);

  /**
   * Update the last price of the pair.
   * @param price The new last price.
   */
  inline void updateLastPrice(const uint256_t& price);

  /**
   * Update the current spread and mid price based on top bid and top ask prices.
   */
  void updateSpreadAndMidPrice();

  /**
   * Get the current epoch timestamp, in microseconds.
   */
  uint64_t getCurrentTimestamp() const;

  /**
   * Convert token amount to token lot.
   * @param tokenAmount the token amount to convert.
   * @return the computed token lot
   */
  inline uint256_t tokensLot(const uint256_t& tokenAmount) const
  {
    return tokenAmount * lotSize_.get();
  }

  /**
   * Convert from tick size to token amount.
   * @param value The value to convert.
   * @return The computed token amount
   */
  inline uint256_t tokensTick(const uint256_t& value) const
  {
    return value * tickSize_.get();
  }

  /**
   * Compute the amount of token at the asset's price.
   * @param assetAmount the token asset amount.
   * @param assetPrice the token asset price.
   * @return tokens to be paid regarding the asset's amount and price.
   */
  inline uint256_t tokensToBePaid(const uint256_t& assetAmount,
                                  const uint256_t& assetPrice) const
  {
    return ((this->tokensTick(assetAmount * assetPrice)) / this->precision_);
  }

  static inline bool isTickSizable(const uint256_t& tokenPrice) { return true; }

  inline bool isLotSizable(const uint256_t& tokenPrice) const
  {
    return ((tokenPrice % this->lotSize_.get()) == 0);
  }

  /// Call the register functions for the contract.
  void registerContractFunctions() override;

  /// Dump method
  DBBatch dump() const override;

public:
  using ConstructorArguments = std::tuple<
    const Address&, const std::string&, const uint8_t,
    const Address&, const std::string&, const uint8_t
    >;
  /**
   * Constructor from scratch.
   * @param addA The address of the pair's first asset.
   * @param tickerA The ticker of the pair's first asset.
   * @param decA The decimal number from the first asset.
   * @param addB The address of the pair's second asset.
   * @param tickerB The ticker of the pair's second asset.
   * @param decB The decimals of the second asset.
   * @param address The address of the contract.
   * @param creator The address of the creator of the contract.
   * @param chainId The chain ID.
   */
  OrderBook(const Address& addA, const std::string& tickerA, const uint8_t decA,
            const Address& addB, const std::string& tickerB, const uint8_t decB,
            const Address& address, const Address& creator, const uint64_t& chainId);

  /**
   * Constructor from load. Load contract from database.
   * @param address The address of the contract.
   * @param db The database to use.
   */
  OrderBook(const Address& address, const DB &db);

  /// Getter for `nextOrderID_`.
  uint256_t getNextOrderID() const { return this->nextOrderID_.get(); }

  /// Getter for `addressAssetA_`.
  Address getAddressAssetA() const { return this->addressAssetA_.get(); }

  /// Getter for `addressAssetB_`.
  Address getAddressAssetB() const { return this->addressAssetB_.get(); }

  /// Getter for `tickerAssetA_`.
  std::string getTickerAssetA() const {
    // Creator-sized ticker pays per returned word after the last legacy height.
    this->chargeReturnedBytes(this->tickerAssetA_.size());
    return this->tickerAssetA_.get();
  }

  /// Getter for `tickerAssetB_`.
  std::string getTickerAssetB() const {
    // Creator-sized ticker pays per returned word after the last legacy height.
    this->chargeReturnedBytes(this->tickerAssetB_.size());
    return this->tickerAssetB_.get();
  }

  /// Getter for `spread_`.
  uint256_t getSpread() const { return this->spread_.get(); }

  /// Getter for `tickSize_`.
  uint256_t getTickSize() const { return this->tickSize_.get(); }

  /// Getter for `lotSize_`.
  uint256_t getLotSize() const { return this->lotSize_.get(); }

  /// Getter for `lastPrice_`.
  uint256_t getLastPrice() const { return this->lastPrice_.get(); }

  /// Getter for `precision_`.
  uint256_t getPrecision() const { return this->precision_; }

  /**
   * Getter for all bids.
   * @return A vector with all bids. Each order's timestamp field is the epoch
   * creation time in microseconds.
   */
  std::vector<Order> getBids() const;

  /**
   * Get the first bid order.
   * @return The bid order. Its timestamp field is the epoch creation time in
   * microseconds.
   */
  Order getFirstBid() const;

  /**
   * Get the first ask order.
   * @return The ask order. Its timestamp field is the epoch creation time in
   * microseconds.
   */
  Order getFirstAsk() const;

  /**
   * Getter for all asks.
   * @return A vector with all asks. Each order's timestamp field is the epoch
   * creation time in microseconds.
   */
  std::vector<Order> getAsks() const;

  /**
   * Getter for all users orders
   * @param user The user to get orders from.
   * @return A tuple with a vector of bids, a vector of asks and a vector of
   * stops. Every order's timestamp field is the epoch creation time in
   * microseconds.
   */
  std::tuple<std::vector<Order>,
             std::vector<Order>,
             std::vector<StopOrder>> getUserOrders(const Address& user) const;

  /**
   * Add bid limit order to be evaluated, i.e, to be executed or be put in the
   * bid order list.
   * @param assetAmount the bid order asset amount.
   * @param assetPrice the bid order asset price.
   */
  void addBidLimitOrder(const uint256_t& assetAmount,
                        const uint256_t& assetPrice);

  /**
   * Remove the bid order from the bid order list.
   * @param id the bid order identifier.
   */
  void delBidLimitOrder(const uint256_t& id);

  /**
   * Add ask limit order to be evaluated, i.e, to be executed or be put in the
   * ask order list.
   * @param assetAmount the ask order asset amount.
   * @param assetPrice the ask order asset price.
   */
  void addAskLimitOrder(const uint256_t& assetAmount,
                        const uint256_t& assetPrice);

  /**
   * Remove the ask order from the ask order list.
   * @param id the ask order identifier.
   */
  void delAskLimitOrder(const uint256_t& id);

  /**
   * Add a market ask order to be evaluated.
   * @param assetAmount the market ask order asset amount.
   * @param assetPrice ignored: the order sells at the price of the bids.
   */
  void addAskMarketOrder(const uint256_t& assetAmount,
                         const uint256_t& assetPrice);

  /**
   * Add a market bid order to be evaluated: buy the amount from the cheapest
   * asks, as far as the caller's asset B balance and the book allow. What
   * cannot be bought is dropped.
   * @param assetAmount the market bid order asset amount.
   * @param assetPrice the highest price to accept per unit, 0 for no limit.
   * Up to ContractActivation::lastLegacyHeight it is ignored.
   */
  void addBidMarketOrder(const uint256_t& assetAmount,
                         const uint256_t& assetPrice);

  /// Register the contract structure.
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, []() {
      DynamicContract::registerContractMethods<OrderBook>(
          std::vector<std::string>{ "addA", "tickerA", "decA", "addB", "tickerB", "decB"},
          std::make_tuple("getNextOrderID", &OrderBook::getNextOrderID, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getAddressAssetA", &OrderBook::getAddressAssetA, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getAddressAssetB", &OrderBook::getAddressAssetB, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getTickerAssetA", &OrderBook::getTickerAssetA, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getTickerAssetB", &OrderBook::getTickerAssetB, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getSpread", &OrderBook::getSpread, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getTickSize", &OrderBook::getTickSize, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getLotSize", &OrderBook::getLotSize, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getLastPrice", &OrderBook::getLastPrice, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getPrecision", &OrderBook::getPrecision, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getAsks", &OrderBook::getAsks, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getBids", &OrderBook::getBids, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getFirstAsk", &OrderBook::getFirstAsk, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getFirstBid", &OrderBook::getFirstBid, FunctionTypes::View, std::vector<std::string>{}),
          std::make_tuple("getUserOrders", &OrderBook::getUserOrders, FunctionTypes::View, std::vector<std::string>{"user"}),
          std::make_tuple("addBidLimitOrder", &OrderBook::addBidLimitOrder, FunctionTypes::NonPayable, std::vector<std::string>{"assetAmount", "assetPrice"}),
          std::make_tuple("addAskLimitOrder", &OrderBook::addAskLimitOrder, FunctionTypes::NonPayable, std::vector<std::string>{"assetAmount", "assetPrice"}),
          std::make_tuple("delAskLimitOrder", &OrderBook::delAskLimitOrder, FunctionTypes::NonPayable, std::vector<std::string>{"id"}),
          std::make_tuple("delBidLimitOrder", &OrderBook::delBidLimitOrder, FunctionTypes::NonPayable, std::vector<std::string>{"id"}),
          std::make_tuple("addAskMarketOrder", &OrderBook::addAskMarketOrder, FunctionTypes::NonPayable, std::vector<std::string>{"assetAmount", "assetPrice"}),
          std::make_tuple("addBidMarketOrder", &OrderBook::addBidMarketOrder, FunctionTypes::NonPayable, std::vector<std::string>{"assetAmount", "assetPrice"})
        );
    });
  }
};

#endif  // ORDERBOOK_H
