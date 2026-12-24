/*
  Copyright (c) [2023] [Sparq Network]

  This software is distributed under the MIT License.
  See the LICENSE.txt file in the project root for more information.
*/

#include "orderbook.h"
#include "../../costs.h"

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>

namespace {

/// Canonical versioned persisted order-record schema.
///
/// Every restored container row is self-describing: a schema version byte, the
/// order side, and the complete order identity (unique ID, creation timestamp,
/// owner, remaining amount, price and type), plus the stop limit for stop
/// orders. Rows live under `getNewPrefix("<container>_")`, keyed by the
/// big-endian order ID, so dumps are deterministic and reloads can detect
/// key/value identity mismatches before publishing any state.
constexpr uint8_t kOrderRecordSchemaVersion = 1;
constexpr size_t kPersistedAddressSize = 20;
constexpr size_t kPersistedOrderRecordSize =
  1 + 1 + 32 + 8 + kPersistedAddressSize + 32 + 32 + 1;
constexpr size_t kPersistedStopRecordSize =
  1 + 1 + 32 + 8 + kPersistedAddressSize + 32 + 32 + 32 + 1;

[[noreturn]] void throwOrderRecord(const char* reason) {
  throw std::runtime_error(std::string("OrderBook: ") + reason);
}

uint8_t readRecordByte(const View<Bytes>& view, size_t& offset) {
  return view[offset++];
}

uint256_t readRecordUint256(const View<Bytes>& view, size_t& offset) {
  const uint256_t value = Utils::fromBigEndian<uint256_t>(view.subspan(offset, 32));
  offset += 32;
  return value;
}

uint64_t readRecordUint64(const View<Bytes>& view, size_t& offset) {
  const uint64_t value = Utils::fromBigEndian<uint64_t>(view.subspan(offset, 8));
  offset += 8;
  return value;
}

Address readRecordAddress(const View<Bytes>& view, size_t& offset) {
  Address value(view.subspan(offset, kPersistedAddressSize));
  offset += kPersistedAddressSize;
  return value;
}

Bytes encodeOrderRecord(const Order& order, const OrderSide side) {
  Bytes record;
  record.reserve(kPersistedOrderRecordSize);
  record.push_back(kOrderRecordSchemaVersion);
  record.push_back(static_cast<uint8_t>(side));
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<0>(order)));
  Utils::appendBytes(record, UintConv::uint64ToBytes(std::get<1>(order)));
  Utils::appendBytes(record, std::get<2>(order).asBytes());
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<3>(order)));
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<4>(order)));
  record.push_back(static_cast<uint8_t>(std::get<5>(order)));
  return record;
}

Bytes encodeStopRecord(const StopOrder& order) {
  Bytes record;
  record.reserve(kPersistedStopRecordSize);
  record.push_back(kOrderRecordSchemaVersion);
  record.push_back(static_cast<uint8_t>(std::get<6>(order)));
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<0>(order)));
  Utils::appendBytes(record, UintConv::uint64ToBytes(std::get<1>(order)));
  Utils::appendBytes(record, std::get<2>(order).asBytes());
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<3>(order)));
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<4>(order)));
  Utils::appendBytes(record, UintConv::uint256ToBytes(std::get<5>(order)));
  record.push_back(static_cast<uint8_t>(std::get<7>(order)));
  return record;
}

Order decodeOrderRecord(const Bytes& value, const OrderSide expectedSide) {
  if (value.size() != kPersistedOrderRecordSize) {
    throwOrderRecord("invalid order record width");
  }
  const View<Bytes> view(value);
  size_t offset = 0;
  if (readRecordByte(view, offset) != kOrderRecordSchemaVersion) {
    throwOrderRecord("unsupported order record schema version");
  }
  if (readRecordByte(view, offset) != static_cast<uint8_t>(expectedSide)) {
    throwOrderRecord("order record side does not match its container");
  }
  const uint256_t id = readRecordUint256(view, offset);
  const uint64_t timestamp = readRecordUint64(view, offset);
  const Address owner = readRecordAddress(view, offset);
  const uint256_t amount = readRecordUint256(view, offset);
  const uint256_t price = readRecordUint256(view, offset);
  const uint8_t type = readRecordByte(view, offset);
  if (type != static_cast<uint8_t>(MARKET) && type != static_cast<uint8_t>(LIMIT)) {
    throwOrderRecord("order record type is not a supported book order type");
  }
  return Order(id, timestamp, owner, amount, price, static_cast<OrderType>(type));
}

StopOrder decodeStopRecord(const Bytes& value) {
  if (value.size() != kPersistedStopRecordSize) {
    throwOrderRecord("invalid stop order record width");
  }
  const View<Bytes> view(value);
  size_t offset = 0;
  if (readRecordByte(view, offset) != kOrderRecordSchemaVersion) {
    throwOrderRecord("unsupported stop order record schema version");
  }
  const uint8_t side = readRecordByte(view, offset);
  if (side != static_cast<uint8_t>(BID) && side != static_cast<uint8_t>(ASK)) {
    throwOrderRecord("stop order record side is out of range");
  }
  const uint256_t id = readRecordUint256(view, offset);
  const uint64_t timestamp = readRecordUint64(view, offset);
  const Address owner = readRecordAddress(view, offset);
  const uint256_t amount = readRecordUint256(view, offset);
  const uint256_t price = readRecordUint256(view, offset);
  const uint256_t stopLimit = readRecordUint256(view, offset);
  const uint8_t type = readRecordByte(view, offset);
  if (type != static_cast<uint8_t>(STOPMARKET) &&
      type != static_cast<uint8_t>(STOPLIMIT)) {
    throwOrderRecord("stop order record type is out of range");
  }
  return StopOrder(id, timestamp, owner, amount, price, stopLimit,
                   static_cast<OrderSide>(side), static_cast<OrderType>(type));
}

}  // namespace

OrderBook::OrderBook(const Address& addA, const std::string& tickerA, const uint8_t decA,
                     const Address& addB, const std::string& tickerB, const uint8_t decB,
                     const Address& address, const Address& creator,
                     const uint64_t& chainId)
  : DynamicContract("OrderBook", address, creator, chainId),
    nextOrderID_(this),
    addressAssetA_(this),
    tickerAssetA_(this),
    addressAssetB_(this),
    tickerAssetB_(this),
    spread_(this),
    tickSize_(this),
    lotSize_(this),
    lastPrice_(this),
    bids_(this),
    asks_(this),
    stops_(this)
{
  // Reject decimal scales whose tick/lot factor 10^(decimals - 4) cannot be
  // represented by the 256-bit integer storage used below. Supported scales
  // are 8..81 (10^4..10^77); anything else must fail before the contract is
  // committed or registered, leaving no contract or token side effects.
  if (decA < 8 || decA > 81) {
    throw std::runtime_error("OrderBook: unsupported asset A decimals");
  }
  if (decB < 8 || decB > 81) {
    throw std::runtime_error("OrderBook: unsupported asset B decimals");
  }
  // set
  this->nextOrderID_ = 0;
  this->addressAssetA_ = addA;
  this->addressAssetB_ = addB;
  this->tickerAssetA_ = tickerA;
  this->tickerAssetB_ = tickerB;
  this->spread_ = 0;
  this->lastPrice_ = 0;
  // constant
  this->tickSize_ = Utils::exp10<uint256_t>(decB - 4);
  this->lotSize_ = Utils::exp10<uint256_t>(decA - 4);
  // commit
  this->nextOrderID_.commit();
  this->addressAssetA_.commit();
  this->addressAssetB_.commit();
  this->tickerAssetA_.commit();
  this->tickerAssetB_.commit();
  this->spread_.commit();
  this->lotSize_.commit();
  this->tickSize_.commit();
  this->lastPrice_.commit();
  this->bids_.commit();
  this->asks_.commit();
  this->stops_.commit();
  // register functions
  this->registerContractFunctions();
  // enable register
  this->nextOrderID_.enableRegister();
  this->addressAssetA_.enableRegister();
  this->addressAssetB_.enableRegister();
  this->tickerAssetA_.enableRegister();
  this->tickerAssetB_.enableRegister();
  this->spread_.enableRegister();
  this->lotSize_.enableRegister();
  this->tickSize_.enableRegister();
  this->lastPrice_.enableRegister();
  this->bids_.enableRegister();
  this->asks_.enableRegister();
  this->stops_.enableRegister();
}

OrderBook::OrderBook(const Address& address,
                     const DB &db)
  : DynamicContract(address, db),
    nextOrderID_(this),
    addressAssetA_(this),
    addressAssetB_(this),
    tickerAssetA_(this),
    tickerAssetB_(this),
    spread_(this),
    tickSize_(this),
    lotSize_(this),
    lastPrice_(this),
    bids_(this),
    asks_(this),
    stops_(this)
{
  // set
  this->nextOrderID_ = UintConv::bytesToUint256(db.get(std::string("nextOrderID_"), this->getDBPrefix()));
  this->addressAssetA_ = Address(db.get(std::string("addressAssetA_"), this->getDBPrefix()));
  this->addressAssetB_ = Address(db.get(std::string("addressAssetB_"), this->getDBPrefix()));
  this->tickerAssetA_ = StrConv::bytesToString(db.get(std::string("tickerAssetA_"), this->getDBPrefix()));
  this->tickerAssetB_ = StrConv::bytesToString(db.get(std::string("tickerAssetB_"), this->getDBPrefix()));
  this->spread_ = UintConv::bytesToUint256(db.get(std::string("spread_"), this->getDBPrefix()));
  this->tickSize_ = UintConv::bytesToUint256(db.get(std::string("tickSize_"), this->getDBPrefix()));
  this->lotSize_ = UintConv::bytesToUint256(db.get(std::string("lotSize_"), this->getDBPrefix()));
  this->lastPrice_ = UintConv::bytesToUint256(db.get(std::string("lastPrice_"), this->getDBPrefix()));

  // Restore the canonical persisted order-record schema. A dump written by
  // this version always carries `orderRecordSchema_`; its absence identifies a
  // legacy scalar-only snapshot, which never persisted any order rows, so no
  // orders may be fabricated from it. Rows without the marker are inconsistent.
  // Presence and width are independent facts: a marker that is present but
  // zero-width is a corrupt record and must be rejected even when no order rows
  // were written, so it may never fall through to the legacy branch.
  const std::string schemaKey = std::string("orderRecordSchema_");
  const bool hasSchema = db.has(schemaKey, this->getDBPrefix());
  const Bytes schema = hasSchema ? db.get(schemaKey, this->getDBPrefix()) : Bytes();
  const std::vector<DBEntry> bidRows = db.getBatch(this->getNewPrefix("bids_"));
  const std::vector<DBEntry> askRows = db.getBatch(this->getNewPrefix("asks_"));
  const std::vector<DBEntry> stopRows = db.getBatch(this->getNewPrefix("stops_"));
  if (!hasSchema) {
    if (!bidRows.empty() || !askRows.empty() || !stopRows.empty()) {
      throwOrderRecord("order rows present without a schema marker");
    }
  } else {
    if (schema.size() != 32 ||
        UintConv::bytesToUint256(schema) != kOrderRecordSchemaVersion) {
      throwOrderRecord("unsupported order record schema version");
    }
    std::set<uint256_t> restoredIds;
    auto restoreOrder = [&restoredIds, this](const DBEntry& row, const OrderSide side) {
      if (row.key.size() != 32) {
        throwOrderRecord("invalid order record key width");
      }
      const Order order = decodeOrderRecord(row.value, side);
      if (Utils::fromBigEndian<uint256_t>(row.key) != std::get<0>(order)) {
        throwOrderRecord("order record key does not match its identity");
      }
      if (std::get<0>(order) >= this->nextOrderID_.get()) {
        throwOrderRecord("order record id is not below nextOrderID_");
      }
      if (!restoredIds.insert(std::get<0>(order)).second) {
        throwOrderRecord("duplicate order record id");
      }
      if (side == BID) {
        this->bids_.insert(order);
      } else {
        this->asks_.insert(order);
      }
    };
    for (const auto& row : bidRows) {
      restoreOrder(row, BID);
    }
    for (const auto& row : askRows) {
      restoreOrder(row, ASK);
    }
    for (const auto& row : stopRows) {
      if (row.key.size() != 32) {
        throwOrderRecord("invalid stop order record key width");
      }
      const StopOrder order = decodeStopRecord(row.value);
      if (Utils::fromBigEndian<uint256_t>(row.key) != std::get<0>(order)) {
        throwOrderRecord("stop order record key does not match its identity");
      }
      if (std::get<0>(order) >= this->nextOrderID_.get()) {
        throwOrderRecord("stop order record id is not below nextOrderID_");
      }
      if (!restoredIds.insert(std::get<0>(order)).second) {
        throwOrderRecord("duplicate stop order record id");
      }
      this->stops_.insert(order);
    }
  }
  // commit
  this->nextOrderID_.commit();
  this->addressAssetA_.commit();
  this->addressAssetB_.commit();
  this->tickerAssetA_.commit();
  this->tickerAssetB_.commit();
  this->spread_.commit();
  this->lotSize_.commit();
  this->tickSize_.commit();
  this->lastPrice_.commit();
  this->bids_.commit();
  this->asks_.commit();
  this->stops_.commit();
  // register functions
  this->registerContractFunctions();
  // enable register
  this->nextOrderID_.enableRegister();
  this->addressAssetA_.enableRegister();
  this->addressAssetB_.enableRegister();
  this->tickerAssetA_.enableRegister();
  this->tickerAssetB_.enableRegister();
  this->spread_.enableRegister();
  this->lotSize_.enableRegister();
  this->tickSize_.enableRegister();
  this->lastPrice_.enableRegister();
  this->bids_.enableRegister();
  this->asks_.enableRegister();
  this->stops_.enableRegister();
}

inline void OrderBook::insertAskOrder(Order&& askOrder)
{
  this->asks_.insert(askOrder);
}

inline void OrderBook::insertBidOrder(Order&& bidOrder)
{
  this->bids_.insert(std::move(bidOrder));
}

inline void OrderBook::eraseAskOrder(const Order& askOrder)
{
  this->eraseAskOrderById(std::get<0>(askOrder));
}

inline void OrderBook::eraseBidOrder(const Order& bidOrder)
{
  this->eraseBidOrderById(std::get<0>(bidOrder));
}

inline void OrderBook::eraseAskOrderById(const uint256_t& id)
{
  // Erase exactly one identity. Never erase by an equivalent price/time key,
  // which would remove every resting order in the same equivalence class.
  this->asks_.erase_if([&id](const Order& askOrder) {
    return std::get<0>(askOrder) == id;
  });
}

inline void OrderBook::eraseBidOrderById(const uint256_t& id)
{
  this->bids_.erase_if([&id](const Order& bidOrder) {
    return std::get<0>(bidOrder) == id;
  });
}

std::optional<Order> OrderBook::findAskOrderById(const uint256_t& id) const
{
  for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it) {
    if (std::get<0>(*it) == id) return *it;
  }
  return std::nullopt;
}

std::optional<Order> OrderBook::findBidOrderById(const uint256_t& id) const
{
  for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it) {
    if (std::get<0>(*it) == id) return *it;
  }
  return std::nullopt;
}

void OrderBook::consumeAskOrder(const uint256_t& id, const uint256_t& filledAmount)
{
  const std::optional<Order> order = this->findAskOrderById(id);
  if (!order.has_value()) return;
  const uint256_t remaining = std::get<3>(*order);
  if (remaining <= filledAmount) {
    this->eraseAskOrderById(id);
    return;
  }
  Order updated = *order;
  std::get<3>(updated) = remaining - filledAmount;
  this->eraseAskOrderById(id);
  this->insertAskOrder(std::move(updated));
}

void OrderBook::consumeBidOrder(const uint256_t& id, const uint256_t& filledAmount)
{
  const std::optional<Order> order = this->findBidOrderById(id);
  if (!order.has_value()) return;
  const uint256_t remaining = std::get<3>(*order);
  if (remaining <= filledAmount) {
    this->eraseBidOrderById(id);
    return;
  }
  Order updated = *order;
  std::get<3>(updated) = remaining - filledAmount;
  this->eraseBidOrderById(id);
  this->insertBidOrder(std::move(updated));
}

void OrderBook::executeOrder(const Address& askOwner,
                             const Address& bidOwner,
                             const uint256_t& tokensToBePaid,
                             const uint256_t& tokenAmount)
{
  this->callContractFunctionChecked(this->addressAssetB_.get(), &ERC20::transfer, askOwner, tokensToBePaid);
  this->callContractFunctionChecked(this->addressAssetA_.get(), &ERC20::transfer, bidOwner, this->tokensLot(tokenAmount));
}

bool OrderBook::paysNothing(const uint256_t& tokenAmount,
                            const uint256_t& tokenPrice) const
{
  if (tokenPrice == 0) return true;
  if (tokenAmount == 0) return false;
  // tick * amount * price < precision, tested factor by factor so that large
  // operands cannot overflow before tokensToBePaid sees them.
  const uint256_t& tick = this->tickSize_.get();
  return tokenAmount < this->precision_ && tokenPrice < this->precision_ &&
    tick < this->precision_ && tokenAmount * tokenPrice * tick < this->precision_;
}

const Order* OrderBook::firstPayingAsk() const
{
  for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it) {
    if (!this->paysNothing(std::get<3>(*it), std::get<4>(*it))) return &(*it);
  }
  return nullptr;
}

const Order* OrderBook::firstPayingBid() const
{
  for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it) {
    if (!this->paysNothing(std::get<3>(*it), std::get<4>(*it))) return &(*it);
  }
  return nullptr;
}

Order* OrderBook::findMatchAskOrder(const Order& bidOrder)
{
  // auto& bidTokenAmount = std::get<3>(bidOrder);
  // do we have any asks orders?
  if (this->asks_.empty()) {
    return nullptr;
  }
  // get the first ask order. After the last
  // legacy height an old order that pays nothing is passed over. It stays in
  // the book until its owner cancels it.
  const Order* askOrder = this->isPostLegacyNativeFrame() ?
    this->firstPayingAsk() : &(*(this->asks_.begin()));
  if (askOrder == nullptr) return nullptr;
  auto& askTokenPrice = std::get<4>(*askOrder);
  auto& bidTokenPrice = std::get<4>(bidOrder);
  auto& bidOrderType = std::get<5>(bidOrder);

  switch (bidOrderType) {
    // the first ask order found, unless it is above the highest price the buyer
    // accepts (0 = no limit; always 0 up to the last legacy height)
  case OrderType::MARKET: {
    return (bidTokenPrice == 0 || askTokenPrice <= bidTokenPrice) ? const_cast<Order*>(askOrder) : nullptr;
  }
    // we want to buy for the lowest price, but never above the bid limit:
    // a bid may only cross an ask whose price is at or below its own limit.
    // The previous `<=` here matched bids to strictly more expensive asks,
    // paying out of the contract more asset B than the bid had escrowed (i.e.
    // other users' escrow) and refusing every genuine crossing.
  case OrderType::LIMIT: {
    return ((bidTokenPrice >= askTokenPrice) ? const_cast<Order*>(askOrder) : nullptr);
  }
    // default do nothing
  default:
    break;
  }
  // not found
  return nullptr;
}

Order* OrderBook::findMatchBidOrder(const Order& askOrder)
{
  //auto& askTokenAmount = std::get<3>(askOrder);
  // do we have bid orders?
  if (this->bids_.empty()) {
    return nullptr;
  }
  // get the first bid order (the higher value), passing over old orders that
  // pay nothing after the last legacy height (see findMatchAskOrder)
  const Order* bidOrder = this->isPostLegacyNativeFrame() ?
    this->firstPayingBid() : &(*(this->bids_.begin()));
  if (bidOrder == nullptr) return nullptr;
  // we want to sell for the higher bid price
  // but never not lower to the ask price limit
  auto& bidTokenPrice = std::get<4>(*bidOrder);
  auto& askTokenPrice = std::get<4>(askOrder);
  auto& askOrderType = std::get<5>(askOrder);
  switch (askOrderType) {
    // doesn't matter the price return the first bid order found
  case OrderType::MARKET: {
    return const_cast<Order*>(bidOrder);
  }
    // we want to sell at the highest price
  case OrderType::LIMIT: {
    return ((bidTokenPrice >= askTokenPrice) ? const_cast<Order*>(bidOrder) : nullptr);
  }
  default:
    break;
  }
  // not found
  return nullptr;
}

uint256_t OrderBook::affordableAmount(const uint256_t& funds, const uint256_t& tokenPrice) const
{
  // tick * amount * price / precision <= funds, solved for the amount. Only
  // divisions, so that a very high price cannot overflow.
  const uint256_t max = std::numeric_limits<uint256_t>::max();
  const uint256_t limit = funds >= max / this->precision_ ? max : (funds + 1) * this->precision_ - 1;
  return limit / this->tickSize_.get() / tokenPrice;
}

void OrderBook::evaluateMarketBidOrder(Order&& bidOrder, const uint256_t& bidOwnerBalance)
{
  Order *matchAskOrder;
  // get bid order attributes values
  const auto& bidOwner = std::get<2>(bidOrder);
  auto& bidTokenAmount = std::get<3>(bidOrder);
  // After the last legacy height the buyer
  // gets the amount asked for and may spend up to their balance. Before, the
  // amount was also the limit on the payment and the wanted amount did not
  // limit a fill, so the subtractions below threw when the best ask was larger
  // than the bid or its price was above 1.0.
  const bool boundedByAmountAndBalance = this->isPostLegacyNativeFrame();
  uint256_t bidTokensToBePaid = boundedByAmountAndBalance ? bidOwnerBalance : this->tokensTick(bidTokenAmount);
  // After the last legacy height a round that cannot fill
  // anything ends the market bid instead of re-inserting the same ask and
  // spinning until out of gas. The unfilled remainder is dropped exactly like
  // the existing end-of-book case (a market bid never rests or escrows).
  // Zero-priced resting asks are never returned as a match
  // there, so the division below cannot be by zero.
  const bool stopWithoutProgress = this->isPostLegacyNativeFrame();
  // find the ask order
  while(((matchAskOrder = findMatchAskOrder(bidOrder)) != nullptr) and \
        (bidTokensToBePaid > 0) and \
        (bidTokenAmount > 0)) {
    // Copy the matched fields and stable identity before any external call;
    // the callback may invalidate the container reference/iterator.
    const uint256_t matchAskId = std::get<0>(*matchAskOrder);
    const auto askOwner = std::get<2>(*matchAskOrder);
    const auto askTokenAmount = std::get<3>(*matchAskOrder);
    const auto askTokenPrice = std::get<4>(*matchAskOrder);
    // compute the tokens amount and how much must be transfer (temporary variables)
    const uint256_t tokenAmount = boundedByAmountAndBalance
      ? std::min({askTokenAmount, bidTokenAmount, this->affordableAmount(bidTokensToBePaid, askTokenPrice)})
      : std::min(askTokenAmount, uint256_t((bidTokensToBePaid * 10000) / askTokenPrice));
    // No progress: nothing fills and consumeAskOrder would re-insert the same
    // ask unchanged. (A zero-amount ask is still erased as before.)
    if (stopWithoutProgress && tokenAmount == 0 && askTokenAmount > 0) break;
    uint256_t tokensToBePaid = this->tokensToBePaid(tokenAmount, askTokenPrice);
    // Asset A never moves for a payment that rounds to zero.
    if (stopWithoutProgress && tokenAmount > 0 && tokensToBePaid == 0) break;
    // Commit the fill against the stable identity before any external call. A
    // token callback can re-enter delAskLimitOrder for this identity; if the
    // order were still resting here the callback could refund the same escrow
    // that is about to be paid out (double payment / custody leak).
    this->consumeAskOrder(matchAskId, tokenAmount);
    // transfer the tokens to the contract
    this->transferToContract(this->addressAssetB_.get(), tokensToBePaid);
    // executes the order, transfer the tokens from ask owner to bid owner
    this->executeOrder(askOwner, bidOwner, tokensToBePaid, tokenAmount);
    // update bid tokens to be paid information
    bidTokensToBePaid -= tokensToBePaid;
    // update amount information
    bidTokenAmount -= tokenAmount;
    // update the current price
    this->updateLastPrice(askTokenPrice);
  }
  // update spread and mid price
  this->updateSpreadAndMidPrice();
}

void OrderBook::evaluateBidOrder(Order&& bidOrder)
{
  Order *matchAskOrder;
  // Copy every value needed after the possible move of bidOrder into the book;
  // reading std::get on a moved-from tuple is not a stable read.
  const Address bidOwner = std::get<2>(bidOrder);
  const uint256_t bidTokenAmountTotal = std::get<3>(bidOrder);
  const uint256_t bidTokenPrice = std::get<4>(bidOrder);
  auto& bidTokenAmount = std::get<3>(bidOrder);
  // Asset B is escrowed at the bid's limit price, but each fill pays the ask
  // price. The difference is price improvement that still belongs to the bid
  // owner. Track the real payment so the unused escrow can be returned instead
  // of being stranded in the contract and later spent by other callers.
  uint256_t bidTokensPaid = 0;
  const bool refuseZeroPayment = this->isPostLegacyNativeFrame();
  while(((matchAskOrder = findMatchAskOrder(bidOrder)) != nullptr) and
        (bidTokenAmount > 0)) {
    // Copy the matched fields and stable identity before any external call;
    // the callback may invalidate the container reference/iterator.
    const uint256_t matchAskId = std::get<0>(*matchAskOrder);
    const auto askOwner = std::get<2>(*matchAskOrder);
    const auto askTokenAmount = std::get<3>(*matchAskOrder);
    const auto askTokenPrice = std::get<4>(*matchAskOrder);
    // compute the aTokens and bTokens to be transfered
    uint256_t tokenAmount = std::min(askTokenAmount, bidTokenAmount);
    uint256_t tokensToBePaid = this->tokensToBePaid(tokenAmount, askTokenPrice);
    // Asset A never moves for a payment that rounds to zero; the
    // remainder rests with its own escrow.
    if (refuseZeroPayment && tokenAmount > 0 && tokensToBePaid == 0) break;
    // Commit the fill against the stable identity before any external call so a
    // re-entrant cancellation cannot refund escrow that is already being paid.
    this->consumeAskOrder(matchAskId, tokenAmount);
    // executes the order, transfer the tokens from ask owner to bid owner
    this->executeOrder(askOwner, bidOwner, tokensToBePaid, tokenAmount);
    bidTokensPaid += tokensToBePaid;
    // update amount information
    bidTokenAmount -= tokenAmount;
    // update the current price
    this->updateLastPrice(askTokenPrice);
  }
  const uint256_t bidTokenAmountRemaining = bidTokenAmount;
  // handle the bid order that was not filled (remainder)
  if (bidTokenAmountRemaining > 0) {
    this->insertBidOrder(std::move(bidOrder));
  }
  // Exactly the remainder's escrow must stay locked for the resting order;
  // everything else was paid to ask owners or is improvement owed back. The
  // refund is a single checked transfer: if it fails, native execution rolls
  // back the fills and the insertion so no partial settlement is published.
  const uint256_t escrowed = this->tokensToBePaid(bidTokenAmountTotal, bidTokenPrice);
  const uint256_t remainderEscrow =
    this->tokensToBePaid(bidTokenAmountRemaining, bidTokenPrice);
  if (escrowed > bidTokensPaid + remainderEscrow) {
    const uint256_t refund = escrowed - bidTokensPaid - remainderEscrow;
    try {
      this->callContractFunctionChecked(this->addressAssetB_.get(),
                                        &ERC20::transfer,
                                        bidOwner,
                                        refund);
    } catch (const DynamicException&) {
      throw std::runtime_error("OrderBook::evaluateBidOrder: REFUND_FAILED");
    }
  }
  // update spread and mid price
  this->updateSpreadAndMidPrice();
}

void OrderBook::evaluateAskOrder(Order&& askOrder)
{
  Order *matchBidOrder;
  const auto& askOwner = std::get<2>(askOrder);
  auto& askTokenAmount = std::get<3>(askOrder);
  // auto& askTokenPrice = std::get<4>(askOrder);
  auto& askOrderType = std::get<5>(askOrder);
  const bool refuseZeroPayment = this->isPostLegacyNativeFrame();
  while (((matchBidOrder = findMatchBidOrder(askOrder)) != nullptr) and \
         (askTokenAmount > 0)) {
    // Copy the matched fields and stable identity before any external call;
    // the callback may invalidate the container reference/iterator.
    const uint256_t matchBidId = std::get<0>(*matchBidOrder);
    const auto bidOwner = std::get<2>(*matchBidOrder);
    const auto bidTokenAmount = std::get<3>(*matchBidOrder);
    const auto bidTokenPrice = std::get<4>(*matchBidOrder);
    // compute the asset and token amount
    uint256_t tokenAmount = std::min(askTokenAmount, bidTokenAmount);
    uint256_t tokensToBePaid = this->tokensToBePaid(tokenAmount, bidTokenPrice);
    // Asset A never moves for a payment that rounds to zero; the
    // remainder rests (limit) or is refunded (market) below.
    if (refuseZeroPayment && tokenAmount > 0 && tokensToBePaid == 0) break;
    // Commit the fill against the stable identity before any external call so a
    // re-entrant cancellation cannot refund escrow that is already being paid.
    this->consumeBidOrder(matchBidId, tokenAmount);
    // executes the order, transfer the tokens from ask owner to bid owner
    this->executeOrder(askOwner, bidOwner, tokensToBePaid, tokenAmount);
    // update order asset amounts
    askTokenAmount -= tokenAmount;
    // update the current price
    this->updateLastPrice(bidTokenPrice);
  }
  // handle the ask order that was not filled (remainder)
  if (askTokenAmount > 0) {
    if (askOrderType == OrderType::MARKET) {
      // A market ask can never rest in the book, so any unmatched part of its
      // escrowed asset must return to the caller. Without this refund the
      // OrderBook keeps custody of asset A with no owner claim and no order
      // that could ever release it. The refund is a single transfer made after
      // the fills; if it reverts, the whole native execution rolls back so
      // neither the fills nor a partial refund are published.
      // A false return is also treated as failure here. General false-return
      // token handling is not done here; this guard only protects the
      // custody refund from silently publishing a lost remainder.
      try {
        this->callContractFunctionChecked(
          this->addressAssetA_.get(),
          &ERC20::transfer,
          askOwner,
          this->tokensLot(askTokenAmount));
      } catch (const DynamicException&) {
        throw std::runtime_error("OrderBook::evaluateAskOrder: REFUND_FAILED");
      }
    } else {
      this->insertAskOrder(std::move(askOrder));
    }
  }
  // update spread and mid price
  this->updateSpreadAndMidPrice();
}

void OrderBook::transferToContract(const Address& assetAddress,
                                   const uint256_t& tokenAmount)
{
  // The book records the requested amount. A token that delivers less (one that
  // keeps a fee) would leave the difference to be paid from other users' orders.
  const bool measured = this->isPostLegacyNativeFrame();
  const auto balance = [&]() -> uint256_t {
    return this->callContractViewFunction(assetAddress, &ERC20::balanceOf, this->getContractAddress());
  };
  const uint256_t before = measured ? balance() : uint256_t(0);
  this->callContractFunctionChecked(assetAddress,
                             &ERC20::transferFrom,
                             this->getCaller(),
                             this->getContractAddress(),
                             tokenAmount);
  if (!measured) return;
  const uint256_t after = balance();
  if (after < before || after - before != tokenAmount)
    throw std::runtime_error("OrderBook::transferToContract: RECEIVED_AMOUNT_DIFFERS");
}

std::optional<uint256_t> OrderBook::reserveOrderID()
{
  if (!this->isPostLegacyNativeFrame()) return std::nullopt;
  const uint256_t id = this->nextOrderID_.get();
  ++this->nextOrderID_;
  return id;
}

void OrderBook::finishOrderID(const std::optional<uint256_t>& reservedID)
{
  if (!reservedID.has_value()) ++this->nextOrderID_;
}

Order OrderBook::makeOrder(const uint256_t& tokenAmount,
                           const uint256_t& tokenPrice,
                           const OrderType orderType,
                           const std::optional<uint256_t>& reservedID) const
{
  return Order(reservedID.has_value() ? *reservedID : this->nextOrderID_.get(),
               this->getCurrentTimestamp(),
               this->getCaller(),
               tokenAmount,
               tokenPrice,
               orderType);
}

void OrderBook::addBidLimitOrder(const uint256_t& tokenAmount,
                                 // we want to buy for the lowest price
                                 const uint256_t& tokenPrice)
{
  // After the last legacy height a bid that
  // pays nothing is rejected before any call or state change, as asks are.
  if (this->isPostLegacyNativeFrame()) {
    if (tokenPrice == 0)
      throw std::runtime_error("OrderBook::addBidLimitOrder: ZERO_PRICE");
    if (this->paysNothing(tokenAmount, tokenPrice))
      throw std::runtime_error("OrderBook::addBidLimitOrder: ZERO_PAYMENT");
  }
  const auto orderID = this->reserveOrderID();
  // set the amount of B tokens available
  uint256_t tokensBTotalBalance = \
    this->callContractViewFunction(this->addressAssetB_.get(),
                                   &ERC20::balanceOf,
                                   this->getCaller());

  // convert to the number of tokens
  uint256_t tokensBToBePaid = this->tokensToBePaid(tokenAmount, tokenPrice);

  // verify the tokens balance
  if (tokensBToBePaid > tokensBTotalBalance) {
    throw std::runtime_error("OrderBook::addBidLimitOrder: INSUFFICIENT_BALANCE");
  }
  // transfer token to be paid to order book contract
  // evaluate the bid limit order and increment the next order id
  this->transferToContract(this->addressAssetB_.get(), tokensBToBePaid);
  this->evaluateBidOrder(std::move(this->makeOrder(tokenAmount,
                                                   tokenPrice,
                                                   OrderType::LIMIT,
                                                   orderID)));
  this->finishOrderID(orderID);
}

void OrderBook::delBidLimitOrder(const uint256_t& id)
{
  // Resolve the order by its stable identity and copy out every value needed
  // before any external call. Holding a reference or iterator into bids_ across
  // the ERC20 transfer below is unsafe: a reentrant callback can erase the
  // element the reference points at.
  const std::optional<Order> bidOrder = this->findBidOrderById(id);
  if (!bidOrder.has_value()) {
    return;
  }
  const Address bidOwner = std::get<2>(*bidOrder);
  if (bidOwner != this->getCaller()) {
    throw std::runtime_error("OrderBook::delBidLimitOrder: INVALID_OWNER");
  }
  const uint256_t tokenAmount = this->tokensToBePaid(std::get<3>(*bidOrder),
                                                     std::get<4>(*bidOrder));
  // Erase the identity before the external transfer so a nested cancellation
  // observes no matching order and cannot refund the same escrow twice.
  this->eraseBidOrderById(id);
  this->callContractFunctionChecked(this->addressAssetB_.get(),
                             &ERC20::transfer,
                             bidOwner,
                             tokenAmount);
}

// you can sell for the limit value that you want, but
// the value must be a multiplier of the lot size and
// and the tokens amount needs to be less then the total of A tokens
// available
void OrderBook::addAskLimitOrder(const uint256_t& tokenAmount,
                                 // remember this is the low limit, we
                                 // want to sell for the biggest available in
                                 // the order book
                                 const uint256_t& tokenPrice)
{
  // After the last legacy height a zero-priced ask is rejected
  // before any call or state change; it would otherwise sit at the top of the
  // book and make every market bid divide by zero. The same holds for
  // a price at which the whole order would be paid zero after rounding.
  if (this->isPostLegacyNativeFrame()) {
    if (tokenPrice == 0)
      throw std::runtime_error("OrderBook::addAskLimitOrder: ZERO_PRICE");
    if (this->paysNothing(tokenAmount, tokenPrice))
      throw std::runtime_error("OrderBook::addAskLimitOrder: ZERO_PAYMENT");
  }
  const auto orderID = this->reserveOrderID();
  uint256_t tokensTotalBalance = \
    this->callContractViewFunction(this->addressAssetA_.get(),
                                   &ERC20::balanceOf,
                                   this->getCaller());

  // convert tokens amount to tokens lot
  uint256_t tokensLot = this->tokensLot(tokenAmount);
  // verify tokens available
  if (tokensLot > tokensTotalBalance) {
    throw std::runtime_error("OrderBook::addAskLimitOrder:" \
                             "Insufficient number of tokens");
  }
  // verify if asset price is of lot sizable
  if (not(isLotSizable(tokensLot))) {
    throw std::runtime_error("OrderBook::addAskLimitOrder:" \
                             "The asset amount must be a multiple of the lot size");
  }
  // transfer lot amount to order book contract
  // evaluate the the nearly created ask limit order and increment next order id
  this->transferToContract(this->addressAssetA_.get(), this->tokensLot(tokenAmount));
  // this should be transfer to another thread of execution?
  this->evaluateAskOrder(std::move(this->makeOrder(tokenAmount,
                                                   tokenPrice,
                                                   OrderType::LIMIT,
                                                   orderID)));
  this->finishOrderID(orderID);
}

void OrderBook::delAskLimitOrder(const uint256_t& id)
{
  // Resolve the order by its stable identity and copy out every value needed
  // before any external call. Holding a reference or iterator into asks_ across
  // the ERC20 transfer below is unsafe: a reentrant callback can erase the
  // element the reference points at.
  const std::optional<Order> askOrder = this->findAskOrderById(id);
  if (!askOrder.has_value()) {
    return;
  }
  const Address askOwner = std::get<2>(*askOrder);
  if (askOwner != this->getCaller()) {
    throw std::runtime_error("OrderBook::delAskLimitOrder: INVALID_OWNER");
  }
  const uint256_t tokenAmount = this->tokensLot(std::get<3>(*askOrder));
  // Erase the identity before the external transfer so a nested cancellation
  // observes no matching order and cannot refund the same escrow twice.
  this->eraseAskOrderById(id);
  this->callContractFunctionChecked(this->addressAssetA_.get(),
                             &ERC20::transfer,
                             askOwner,
                             tokenAmount);
}

void OrderBook::addAskMarketOrder(const uint256_t& tokenAmount,
                                  const uint256_t& tokenPrice)
{
  const auto orderID = this->reserveOrderID();
  // set tokens balance
  uint256_t tokenBalance = \
    this->callContractViewFunction(this->addressAssetA_.get(),
                                   &ERC20::balanceOf,
                                   this->getCaller());
  // convert lot amount
  uint256_t tokenLotAmount = this->tokensLot(tokenAmount);
  // verify if token lot amount is bigger than user token balance
  if (tokenLotAmount > tokenBalance) {
    throw std::runtime_error("OrderBook::addAskMarketOrder: INSUFFICIENT_BALANCE");
  }
  this->transferToContract(this->addressAssetA_.get(), tokenLotAmount);
  this->evaluateAskOrder(std::move(this->makeOrder(tokenAmount, 0, OrderType::MARKET, orderID)));
  this->finishOrderID(orderID);
}

void OrderBook::addBidMarketOrder(const uint256_t& tokenAmount,
                                  const uint256_t& tokenPrice)
{
  const auto orderID = this->reserveOrderID();
  // set asset balance
  uint256_t tokenBalance = \
    this->callContractViewFunction(this->addressAssetB_.get(),
                                   &ERC20::balanceOf,
                                   this->getCaller());
  // After the last legacy height the buyer
  // needs some balance, not a payment of 1.0 per unit, and the price is the
  // highest one to accept (0 = no limit). Before, the price was ignored.
  const bool postLegacy = this->isPostLegacyNativeFrame();
  if (postLegacy ? (tokenAmount > 0 && tokenBalance == 0) : (this->tokensTick(tokenAmount) > tokenBalance)) {
    throw std::runtime_error("OrderBook::addBidMarketOrder: INSUFFICIENT_BALANCE");
  }
  this->evaluateMarketBidOrder(
    this->makeOrder(tokenAmount, postLegacy ? tokenPrice : uint256_t(0), OrderType::MARKET, orderID), tokenBalance);
  this->finishOrderID(orderID);
}

inline void OrderBook::updateLastPrice(const uint256_t &price)
{
  this->lastPrice_ = price;
}

void OrderBook::updateSpreadAndMidPrice()
{
  if (this->bids_.empty() or
      this->asks_.empty())
    return;
  uint256_t bidPrice = std::get<4>(*this->bids_.cbegin());
  uint256_t askPrice = std::get<4>(*this->asks_.cbegin());
  this->spread_ = (std::max(bidPrice, askPrice) -\
                   std::min(bidPrice, askPrice));
}

uint64_t OrderBook::getCurrentTimestamp() const
{
  return this->getBlockTimestamp();
}

Order OrderBook::getFirstBid() const
{
  // An empty book has no first bid. Mirror updateSpreadAndMidPrice() and
  // return a deterministic default Order instead of dereferencing cbegin()
  // past the end of the container. The Order tuple shape, and therefore the
  // ABI encoding of a nonempty view, is unchanged.
  if (this->bids_.empty())
    return Order{};
  return *(this->bids_.cbegin());
}

Order OrderBook::getFirstAsk() const
{
  // An empty book has no first ask. Return the same deterministic default
  // Order as getFirstBid() without touching the end iterator.
  if (this->asks_.empty())
    return Order{};
  return *(this->asks_.cbegin());
}

std::vector<Order> OrderBook::getBids() const
{
  // Per-order gas after the last legacy height, charged before the copy.
  this->chargeNativeWork(this->bids_.size(), ORDERBOOK_ORDER_ITEM_COST);
  std::vector<Order> ret;
  for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it) {
    ret.push_back(*it);
  }
  return ret;
}

std::vector<Order> OrderBook::getAsks() const
{
  // Per-order gas after the last legacy height, charged before the copy.
  this->chargeNativeWork(this->asks_.size(), ORDERBOOK_ORDER_ITEM_COST);
  std::vector<Order> ret;
  for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it) {
    ret.push_back(*it);
  }
  return ret;
}

std::tuple<std::vector<Order>,
           std::vector<Order>,
           std::vector<StopOrder>>
OrderBook::getUserOrders(const Address& user) const
{
  // After the last legacy height pay one word per scanned entry first, then (after
  // a paid counting pass) the remaining words of every matching entry, all
  // before any result is allocated. Earlier heights skip this block entirely.
  if (this->isPostLegacyNativeFrame()) {
    this->chargeNativeWork(uint256_t(this->asks_.size()) + this->bids_.size() + this->stops_.size(),
                           ORDERBOOK_SCAN_ITEM_COST);
    uint64_t matchedOrders = 0;
    uint64_t matchedStops = 0;
    for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it)
      if (std::get<2>(*it) == user) ++matchedOrders;
    for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it)
      if (std::get<2>(*it) == user) ++matchedOrders;
    for (auto it = this->stops_.cbegin(); it != this->stops_.cend(); ++it)
      if (std::get<2>(*it) == user) ++matchedStops;
    this->chargeNativeWork(matchedOrders, ORDERBOOK_ORDER_ITEM_COST - ORDERBOOK_SCAN_ITEM_COST);
    this->chargeNativeWork(matchedStops, ORDERBOOK_STOP_ITEM_COST - ORDERBOOK_SCAN_ITEM_COST);
  }
  std::tuple<std::vector<Order>, std::vector<Order>, std::vector<StopOrder>> ret;
  auto& bids = std::get<0>(ret);
  auto& asks = std::get<1>(ret);
  auto& stops = std::get<2>(ret);
  for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it) {
    const auto& askAddress = std::get<2>(*it);
    if (askAddress == user) asks.push_back(*it);
  }
  for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it) {
    const auto& bidAddress = std::get<2>(*it);
    if (bidAddress == user) bids.push_back(*it);
  }
  for (auto it = this->stops_.cbegin(); it != this->stops_.cend(); ++it) {
    const auto& stopAddress = std::get<2>(*it);
    if (stopAddress == user) stops.push_back(*it);
  }
  return ret;
}

void OrderBook::registerContractFunctions()
{
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("getNextOrderID", &OrderBook::getNextOrderID, FunctionTypes::View, this),
    std::make_tuple("getAddressAssetA", &OrderBook::getAddressAssetA, FunctionTypes::View, this),
    std::make_tuple("getAddressAssetB", &OrderBook::getAddressAssetB, FunctionTypes::View, this),
    std::make_tuple("getTickerAssetA", &OrderBook::getTickerAssetA, FunctionTypes::View, this),
    std::make_tuple("getTickerAssetB", &OrderBook::getTickerAssetB, FunctionTypes::View, this),
    std::make_tuple("getSpread", &OrderBook::getSpread, FunctionTypes::View, this),
    std::make_tuple("getTickSize", &OrderBook::getTickSize, FunctionTypes::View, this),
    std::make_tuple("getLotSize", &OrderBook::getLotSize, FunctionTypes::View, this),
    std::make_tuple("getLastPrice", &OrderBook::getLastPrice, FunctionTypes::View, this),
    std::make_tuple("getPrecision", &OrderBook::getPrecision, FunctionTypes::View, this),
    std::make_tuple("getAsks", &OrderBook::getAsks, FunctionTypes::View, this),
    std::make_tuple("getBids", &OrderBook::getBids, FunctionTypes::View, this),
    std::make_tuple("getFirstAsk", &OrderBook::getFirstAsk, FunctionTypes::View, this),
    std::make_tuple("getFirstBid", &OrderBook::getFirstBid, FunctionTypes::View, this),
    std::make_tuple("getUserOrders", &OrderBook::getUserOrders, FunctionTypes::View, this),
    std::make_tuple("addAskLimitOrder", &OrderBook::addAskLimitOrder, FunctionTypes::NonPayable, this),
    std::make_tuple("addBidLimitOrder", &OrderBook::addBidLimitOrder, FunctionTypes::NonPayable, this),
    std::make_tuple("delAskLimitOrder", &OrderBook::delAskLimitOrder, FunctionTypes::NonPayable, this),
    std::make_tuple("delBidLimitOrder", &OrderBook::delBidLimitOrder, FunctionTypes::NonPayable, this),
    std::make_tuple("addAskMarketOrder", &OrderBook::addAskMarketOrder, FunctionTypes::NonPayable, this),
    std::make_tuple("addBidMarketOrder", &OrderBook::addBidMarketOrder, FunctionTypes::NonPayable, this)
  );
}

DBBatch OrderBook::dump() const
{
  DBBatch b = BaseContract::dump();

  b.push_back(StrConv::stringToBytes("orderRecordSchema_"), UintConv::uint256ToBytes(kOrderRecordSchemaVersion), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("nextOrderID_"), UintConv::uint256ToBytes(this->nextOrderID_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("addressAssetA_"), this->addressAssetA_.get().view(), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("addressAssetB_"), this->addressAssetB_.get().view(), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("tickerAssetA_"), StrConv::stringToBytes(this->tickerAssetA_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("tickerAssetB_"), StrConv::stringToBytes(this->tickerAssetB_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("spread_"), UintConv::uint256ToBytes(this->spread_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("tickSize_"), UintConv::uint256ToBytes(this->tickSize_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("lotSize_"), UintConv::uint256ToBytes(this->lotSize_.get()), this->getDBPrefix());
  b.push_back(StrConv::stringToBytes("lastPrice_"), UintConv::uint256ToBytes(this->lastPrice_.get()), this->getDBPrefix());

  for (auto it = this->bids_.cbegin(); it != this->bids_.cend(); ++it) {
    b.push_back(UintConv::uint256ToBytes(std::get<0>(*it)),
                encodeOrderRecord(*it, BID),
                this->getNewPrefix("bids_"));
  }
  for (auto it = this->asks_.cbegin(); it != this->asks_.cend(); ++it) {
    b.push_back(UintConv::uint256ToBytes(std::get<0>(*it)),
                encodeOrderRecord(*it, ASK),
                this->getNewPrefix("asks_"));
  }
  for (auto it = this->stops_.cbegin(); it != this->stops_.cend(); ++it) {
    b.push_back(UintConv::uint256ToBytes(std::get<0>(*it)),
                encodeStopRecord(*it),
                this->getNewPrefix("stops_"));
  }

  return b;
}
