// SPDX-License-Identifier: MIT
//
// Native work that grows with stored state
// pays for itself from height 11; heights <= 10 stay byte-for-byte unchanged.
// Earlier blocks must replay with the gas that was charged when they were
// produced.
//
// Oracles are written from the protocol constants, not read from BDK helpers:
//   legacy native entry: 21000 tx/simulation base + 1000 per native call frame,
//   50000 for a ContractManager frame; height-11 signed transactions also pay
//   the type-2 intrinsic (4 per zero / 16 per nonzero calldata byte);
//   state-read price: 2100 gas (one cold SLOAD, EIP-2929) per 32-byte word that the
//   native method reads from state or returns ABI-encoded.
//
// Tags:
//   [erc20-aux]       ERC20 generate/addall pinned at 9/10, refused from 11 without writes
//   [orderbook-views] getBids/getAsks/getUserOrders: 22000 at 10, per-item gas at 11
//   [market-bid]      no-progress market bid spins to OOG at 10, terminates at 11; zero price
//   [listing]         DEXV2Factory allPairs, ContractManager lists, SimpleContract get*(i)
//   [string-getters]  creator-sized string getters: 22000 at 10, ceil(len/32) words (min 1) at 11
//   [system-delegate] SystemContract delegate/undelegate: gas(N) - gas(1) = (N - 1) * 4200 at 11
//   [wrapper]         ERC20Wrapper receipts pinned at 10; claim update no longer copies every token

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/contracthost.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/systemcontract.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace NativeWorkGas {

constexpr uint64_t word = 2'100;
constexpr uint64_t base = 21'000;
constexpr uint64_t nativeCall = 1'000;
constexpr uint64_t managerEntry = 50'000;
constexpr uint64_t legacyView = base + nativeCall;
constexpr uint64_t legacyManagerView = base + managerEntry;
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t epochSeconds = 1'700'000'000;
constexpr uint64_t viewGas = 10'000'000;

const PrivKey signerKey(Hash(uint256_t(0x05a1)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address stranger(Hex::toBytes("0x00000000000000000000000000000000000005e5"));
const Address manager = ProtocolContractAddresses.at("ContractManager");

Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(data, args);
  return data;
}

// Type-2 intrinsic of a call (charged once from height 11).
uint64_t intrinsicOf(const Bytes& data) {
  uint64_t gas = base;
  for (const auto byte : data) gas += (byte == 0) ? 4 : 16;
  return gas;
}

Bytes joined(const auto& prefix, const auto& suffix) { return Utils::makeBytes(bytes::join(prefix, suffix)); }

std::map<Bytes, Bytes> rowsWithPrefix(const std::string& path, const Bytes& prefix) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> out;
  for (const auto& row : db.getBatch(prefix)) out.emplace(row.key, row.value);
  return out;
}

CometBlock blockAt(uint64_t height, std::vector<Bytes> transactions) {
  transactions.emplace_back(32, 0);
  return CometBlock{
    .height = height,
    .timeNanos = epochSeconds * 1'000'000'000 + height * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .txs = std::move(transactions),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
}

// From the activation height gasUsed is the charged gas (the
// declared limit) and the really used gas is a separate field.
template<class Row>
uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

struct Receipt {
  uint64_t gas = 0;  // really used gas
  bool ok = false;
};

struct ViewResult {
  uint64_t consumed = 0;
  bool ok = false;
  Bytes output;
};

struct Call {
  Address to;
  Bytes data;
  uint64_t gas = 2'000'000;
};

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)),
      options(SDKTestSuite::getOptionsForTest(root)), chain(options, root) {
    state().initChain(0, epochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
  }

  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }

  Bytes sign(const Address& to, const Bytes& data, uint64_t nonce, uint64_t gas) const {
    return TxBlock(to, sender, data, options.getChainID(), nonce, 0, 0, price, gas, signerKey, {}).rlpSerialize();
  }

  // One block at the next height with the given calls (sequential nonces; never
  // mix a native creation with other calls). Checks the stored receipts.
  std::vector<Receipt> block(const std::vector<Call>& calls) {
    const uint64_t next = height() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<Bytes> txs;
    for (const auto& call : calls) txs.push_back(sign(call.to, call.data, nonce++, call.gas));
    const auto body = blockAt(next, txs);
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(body), appHash, results, updates);
    REQUIRE(height() == next);
    REQUIRE(results.size() >= calls.size());
    std::vector<Receipt> out;
    for (size_t i = 0; i < calls.size(); ++i) {
      const auto stored = chain.storage().getTxAdditionalData(Utils::sha3(txs[i]));
      REQUIRE(stored.has_value());
      CHECK(stored->gasUsed == static_cast<uint64_t>(results[i].gasUsed));
      CHECK(stored->succeeded == (results[i].code == 0));
      // Charged gas: the used gas up to height 10, the declared limit above it.
      CHECK(stored->gasUsed == (next > 10 ? calls[i].gas : executedGas(*stored)));
      out.push_back(Receipt{executedGas(*stored), results[i].code == 0});
    }
    return out;
  }

  Receipt exec(const Address& to, const Bytes& data, uint64_t gas = 2'000'000) {
    return block({Call{to, data, gas}}).front();
  }

  // Empty blocks until the next block is `target`.
  void advanceTo(uint64_t target) {
    REQUIRE(height() < target);
    while (height() + 1 < target) block({});
  }

  // Native creation through ContractManager; returns the one new native address.
  Address create(const Bytes& data) {
    std::set<Address> before;
    for (const auto& [name, address] : state().getCppContracts()) before.insert(address);
    const auto receipt = exec(manager, data);
    REQUIRE(receipt.ok);
    std::vector<Address> added;
    for (const auto& [name, address] : state().getCppContracts()) {
      if (!before.contains(address)) added.push_back(address);
    }
    REQUIRE(added.size() == 1);
    return added.front();
  }

  // eth_call at the committed height with an explicit gas budget.
  ViewResult view(const Address& to, const Bytes& data, uint64_t gas = viewGas) {
    Gas meter(gas);
    EncodedStaticCallMessage msg(sender, to, meter, data);
    ViewResult out;
    try {
      out.output = state().ethCall(msg);
      out.ok = true;
    } catch (const std::exception&) {
      out.ok = false;
    }
    out.consumed = gas - static_cast<uint64_t>(meter);
    return out;
  }

  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

Bytes createToken(const std::string& name, uint8_t decimals, const uint256_t& supply) {
  return calldata("createNewERC20Contract(string,string,uint8,uint256)",
                  ABI::Encoder::encodeData(name, name, decimals, supply));
}

Bytes approve(const Address& spender) {
  return calldata("approve(address,uint256)", ABI::Encoder::encodeData(spender, uint256_t("1000000000000000000")));
}

Bytes orderCall(const std::string& name, uint64_t amount, const uint256_t& tokenPrice) {
  return calldata(name + "(uint256,uint256)", ABI::Encoder::encodeData(uint256_t(amount), tokenPrice));
}

// Two 8-decimal tokens (tick = lot = 10^4) and an OrderBook approved for both.
struct Book {
  Address a, b, book;
};

Book makeBook(Node& node) {
  Book out;
  out.a = node.create(createToken("AAA", 8, uint256_t("1000000000000000")));
  out.b = node.create(createToken("BBB", 8, uint256_t("1000000000000000")));
  out.book = node.create(calldata("createNewOrderBookContract(address,string,uint8,address,string,uint8)",
    ABI::Encoder::encodeData(out.a, std::string("AAA"), uint8_t(8), out.b, std::string("BBB"), uint8_t(8))));
  const auto approvals = node.block({Call{out.a, approve(out.book)}, Call{out.b, approve(out.book)}});
  for (const auto& receipt : approvals) REQUIRE(receipt.ok);
  return out;
}

// --- ERC20 auxiliary relation oracle (format pinned by the legacy replay test).
Bytes beWord(uint64_t value, std::size_t size) {
  Bytes out(size, 0);
  for (auto it = out.rbegin(); it != out.rend() && value != 0; ++it) {
    *it = static_cast<uint8_t>(value);
    value >>= 8;
  }
  return out;
}

std::map<Bytes, Bytes> expectedAux(const Address& first, const Address& second, uint64_t additions) {
  Bytes marker{'B', 'D', 'K', '2', 2, 0};
  Utils::appendBytes(marker, beWord(2, 8));
  Utils::appendBytes(marker, beWord(2, 8));
  Utils::appendBytes(marker, beWord(additions == 0 ? 2 : 4, 8));
  std::map<Bytes, Bytes> rows{{Bytes{'M'}, marker}};
  rows.emplace(joined(Bytes{'A'}, beWord(0, 8)), first.asBytes());
  rows.emplace(joined(Bytes{'A'}, beWord(1, 8)), second.asBytes());
  const auto relation = [](uint64_t index, const Address& address) {
    return joined(joined(Bytes{'V'}, beWord(index, 32)), address);
  };
  rows.emplace(relation(2, first), beWord(0, 32));
  rows.emplace(relation(2, second), beWord(0, 32));
  if (additions != 0) {
    rows.emplace(relation(0, first), beWord(additions, 32));
    rows.emplace(relation(1, second), beWord(additions, 32));
  }
  return rows;
}

using ContractList = std::vector<std::tuple<std::string, Address>>;

ContractList decodeList(const Bytes& output) {
  return std::get<0>(ABI::Decoder::decodeData<ContractList>(output));
}

uint256_t decodeUint(const Bytes& output) {
  return std::get<0>(ABI::Decoder::decodeData<uint256_t>(output));
}

} // namespace NativeWorkGas

#ifndef BUILD_TESTNET
TEST_CASE("ERC20 generate and addall keep height 9/10 receipts and are refused from height 11 without writes",
          "[regression][native-work-gas][erc20-aux]") {
  using namespace NativeWorkGas;
  Node node("erc20Aux");
  const Address token = node.create(createToken("GEN", 18, uint256_t(100)));
  const Address first(Hex::toBytes("0x000000000000000000000000000000000000a801"));
  const Address second(Hex::toBytes("0x000000000000000000000000000000000000a802"));
  const Bytes generate = calldata("generate(address[])",
    ABI::Encoder::encodeData(std::vector<Address>{first, second}));
  const Bytes addall = calldata("addall()");
  const Bytes tokenPrefix = joined(DBPrefix::contracts, token);
  const Bytes auxPrefix = joined(tokenPrefix, StrConv::stringToBytes("erc20_aux_"));

  node.advanceTo(9);
  // Height 9 and 10: legacy receipts pinned (flat 21000 base + one native frame).
  const auto generated = node.exec(token, generate);
  CHECK(generated.ok);
  CHECK(generated.gas == legacyView);
  const auto added = node.exec(token, addall);
  CHECK(added.ok);
  CHECK(added.gas == legacyView);
  REQUIRE(node.height() == 10);
  const auto atTen = node.snapshot("at-10");
  CHECK(rowsWithPrefix(atTen, auxPrefix) == expectedAux(first, second, 1));

  // Height 11 and 12: both methods fail before any write; the receipt pays only
  // the intrinsic gas and the native entry.
  const auto refusedAdd = node.exec(token, addall);
  CHECK_FALSE(refusedAdd.ok);
  CHECK(refusedAdd.gas == intrinsicOf(addall) + nativeCall);
  const auto refusedGenerate = node.exec(token, generate);
  CHECK_FALSE(refusedGenerate.ok);
  CHECK(refusedGenerate.gas == intrinsicOf(generate) + nativeCall);
  REQUIRE(node.height() == 12);
  const auto atTwelve = node.snapshot("at-12");
  CHECK(rowsWithPrefix(atTwelve, tokenPrefix) == rowsWithPrefix(atTen, tokenPrefix));
}
#endif

TEST_CASE("OrderBook list views cost 22000 at height 10 and pay per item from height 11",
          "[regression][native-work-gas][orderbook-views]") {
  using namespace NativeWorkGas;
  Node node("bookViews");
  const Book book = makeBook(node);
  // Three bids at price 10 and two asks at price 1000: nothing crosses.
  const auto orders = node.block({
    Call{book.book, orderCall("addBidLimitOrder", 1, 10)},
    Call{book.book, orderCall("addBidLimitOrder", 1, 10)},
    Call{book.book, orderCall("addBidLimitOrder", 1, 10)},
    Call{book.book, orderCall("addAskLimitOrder", 1, 1000)},
    Call{book.book, orderCall("addAskLimitOrder", 1, 1000)}});
  for (const auto& receipt : orders) REQUIRE(receipt.ok);

  const Bytes getBids = calldata("getBids()");
  const Bytes getAsks = calldata("getAsks()");
  const Bytes mine = calldata("getUserOrders(address)", ABI::Encoder::encodeData(sender));
  const Bytes theirs = calldata("getUserOrders(address)", ABI::Encoder::encodeData(stranger));

  node.advanceTo(10);
  const auto signedTen = node.exec(book.book, getBids);
  CHECK(signedTen.ok);
  CHECK(signedTen.gas == legacyView);
  REQUIRE(node.height() == 10);
  const auto bidsTen = node.view(book.book, getBids);
  const auto asksTen = node.view(book.book, getAsks);
  const auto mineTen = node.view(book.book, mine);
  const auto theirsTen = node.view(book.book, theirs);
  for (const auto* v : {&bidsTen, &asksTen, &mineTen, &theirsTen}) {
    CHECK(v->ok);
    CHECK(v->consumed == legacyView);
  }
  // Even a budget of exactly the legacy entry succeeds at height 10.
  CHECK(node.view(book.book, getBids, legacyView).ok);

  const auto signedEleven = node.exec(book.book, getBids);
  CHECK(signedEleven.ok);
  CHECK(signedEleven.gas == intrinsicOf(getBids) + nativeCall + 3 * 6 * word);
  REQUIRE(node.height() == 11);
  const auto bids = node.view(book.book, getBids);
  const auto asks = node.view(book.book, getAsks);
  const auto mineEleven = node.view(book.book, mine);
  const auto theirsEleven = node.view(book.book, theirs);
  CHECK(bids.ok);
  CHECK(bids.consumed == legacyView + 3 * 6 * word);
  CHECK(bids.output == bidsTen.output);
  CHECK(asks.ok);
  CHECK(asks.consumed == legacyView + 2 * 6 * word);
  CHECK(asks.output == asksTen.output);
  // Five scanned entries (one owner word each), five matches (five more words each).
  CHECK(mineEleven.ok);
  CHECK(mineEleven.consumed == legacyView + 5 * word + 5 * 5 * word);
  CHECK(mineEleven.output == mineTen.output);
  CHECK(theirsEleven.ok);
  CHECK(theirsEleven.consumed == legacyView + 5 * word);
  CHECK(theirsEleven.output == theirsTen.output);
  // Exact budget succeeds; one gas less runs out before any copy.
  const auto exact = node.view(book.book, getBids, legacyView + 3 * 6 * word);
  CHECK(exact.ok);
  CHECK(exact.consumed == legacyView + 3 * 6 * word);
  const auto under = node.view(book.book, getBids, legacyView + 3 * 6 * word - 1);
  CHECK_FALSE(under.ok);
  CHECK(under.consumed == legacyView + 3 * 6 * word - 1);
}

TEST_CASE("A no-progress market bid spins to out of gas at height 10 and terminates from height 11; zero-priced asks",
          "[regression][native-work-gas][market-bid]") {
  using namespace NativeWorkGas;
  const Bytes marketBid = orderCall("addBidMarketOrder", 1, 0);
  const Bytes getAsks = calldata("getAsks()");
  const Bytes nextId = calldata("getNextOrderID()");

  SECTION("no-progress round") {
    Node node("marketSpin");
    const Book book = makeBook(node);
    // One lot costs more than the buyer owns (10^15; the legacy budget is only
    // 10^4), so the bid buys 0 lots: every round fills tokenAmount 0 and, before
    // height 11, re-inserts the same ask.
    REQUIRE(node.exec(book.book, orderCall("addAskLimitOrder", 1, uint256_t("10000000000000000"))).ok);
    node.advanceTo(10);
    const auto spun = node.exec(book.book, marketBid, 1'000'000);
    CHECK_FALSE(spun.ok);
    CHECK(spun.gas == 1'000'000);
    const auto asksTen = node.view(book.book, getAsks);
    REQUIRE(asksTen.ok);
    CHECK(decodeUint(node.view(book.book, nextId).output) == 1);

    const auto stopped = node.exec(book.book, marketBid, 1'000'000);
    CHECK(stopped.ok);
    // Intrinsic + OrderBook entry + one balanceOf frame; no fill, no transfer.
    CHECK(stopped.gas == intrinsicOf(marketBid) + 2 * nativeCall);
    REQUIRE(node.height() == 11);
    const auto asksEleven = node.view(book.book, getAsks);
    CHECK(asksEleven.output == asksTen.output);
    CHECK(decodeUint(node.view(book.book, nextId).output) == 2);
  }

  SECTION("zero-priced ask") {
    Node node("zeroPrice");
    const Book book = makeBook(node);
    node.advanceTo(9);
    const Bytes zeroAsk = orderCall("addAskLimitOrder", 1, 0);
    // Height 9: a zero-priced ask is still accepted (entry + balanceOf + transferFrom).
    const auto placed = node.exec(book.book, zeroAsk);
    CHECK(placed.ok);
    CHECK(placed.gas == base + 3 * nativeCall);
    // Height 10: the market bid divides by the zero price and reverts after balanceOf.
    const auto reverted = node.exec(book.book, marketBid);
    CHECK_FALSE(reverted.ok);
    CHECK(reverted.gas == base + 2 * nativeCall);
    const auto asksTen = node.view(book.book, getAsks);
    REQUIRE(asksTen.ok);

    // Height 11: a new zero-priced ask is refused before any call or write.
    const auto refused = node.exec(book.book, zeroAsk);
    CHECK_FALSE(refused.ok);
    CHECK(refused.gas == intrinsicOf(zeroAsk) + nativeCall);
    // Height 12: the market bid stops at the legacy zero-priced ask.
    const auto stopped = node.exec(book.book, marketBid);
    CHECK(stopped.ok);
    CHECK(stopped.gas == intrinsicOf(marketBid) + 2 * nativeCall);
    REQUIRE(node.height() == 12);
    const auto asksTwelve = node.view(book.book, getAsks);
    CHECK(asksTwelve.output == asksTen.output);
    CHECK(asksTwelve.consumed == legacyView + 6 * word);
    // Positive control: a priced ask is still accepted at height 13.
    CHECK(node.exec(book.book, orderCall("addAskLimitOrder", 1, 5)).ok);
  }
}

TEST_CASE("DEXV2Factory allPairs, ContractManager lists and SimpleContract get*(i) pay per item from height 11",
          "[regression][native-work-gas][listing]") {
  using namespace NativeWorkGas;
  Node node("nativeWorkListing");
  const Address factory = node.create(calldata("createNewDEXV2FactoryContract(address)",
                                               ABI::Encoder::encodeData(sender)));
  const Address t1(Hex::toBytes("0x00000000000000000000000000000000000000a1"));
  const Address t2(Hex::toBytes("0x00000000000000000000000000000000000000a2"));
  const Address t3(Hex::toBytes("0x00000000000000000000000000000000000000a3"));
  REQUIRE(node.exec(factory, calldata("createPair(address,address)", ABI::Encoder::encodeData(t1, t2))).ok);
  REQUIRE(node.exec(factory, calldata("createPair(address,address)", ABI::Encoder::encodeData(t1, t3))).ok);
  const Address simple = node.create(calldata("createNewSimpleContractContract(string,uint256,(string,uint256))",
    ABI::Encoder::encodeData(std::string("abc"), uint256_t(7), std::make_tuple(std::string("t"), uint256_t(8)))));

  const Bytes allPairs = calldata("allPairs()");
  const Bytes everyContract = Hex::toBytes("0xaa9a068f");
  const Bytes mineList = joined(Hex::toBytes("0x73474f5a"), ABI::Encoder::encodeData(sender));
  const Bytes theirList = joined(Hex::toBytes("0x73474f5a"), ABI::Encoder::encodeData(stranger));
  const auto counted = [](const std::string& name, uint64_t i) {
    return calldata(name + "(uint256)", ABI::Encoder::encodeData(uint256_t(i)));
  };
  // name "abc": one returned string item = element offset + length + 1 data word = 3 words.
  const std::vector<std::pair<Bytes, uint64_t>> simpleViews{
    {counted("getNumbers", 5), 5 * 1 * word},
    {counted("getNames", 5), 5 * 3 * word},
    {counted("getNamesAndNumbers", 5), 5 * 4 * word},
    {counted("getNamesAndNumbersInTuple", 5), 5 * 5 * word},
    {counted("getNamesAndNumbersInArrayOfArrays", 3), 3 * 2 * word + 9 * 5 * word},
  };

  node.advanceTo(11);
  REQUIRE(node.height() == 10);
  const auto pairsTen = node.view(factory, allPairs);
  CHECK(pairsTen.ok);
  CHECK(pairsTen.consumed == legacyView);
  const auto everyTen = node.view(manager, everyContract);
  const auto mineTen = node.view(manager, mineList);
  const auto theirTen = node.view(manager, theirList);
  for (const auto* v : {&everyTen, &mineTen, &theirTen}) {
    CHECK(v->ok);
    CHECK(v->consumed == legacyManagerView);
  }
  std::vector<ViewResult> simpleTen;
  for (const auto& entry : simpleViews) {
    simpleTen.push_back(node.view(simple, entry.first));
    CHECK(simpleTen.back().ok);
    CHECK(simpleTen.back().consumed == legacyView);
  }

  node.block({});
  REQUIRE(node.height() == 11);
  const auto pairs = node.view(factory, allPairs);
  CHECK(pairs.ok);
  CHECK(pairs.consumed == legacyView + 2 * word);
  CHECK(pairs.output == pairsTen.output);

  const auto every = node.view(manager, everyContract);
  REQUIRE(every.ok);
  CHECK(every.output == everyTen.output);
  const uint64_t contracts = decodeList(every.output).size();
  CHECK(contracts >= 4);  // factory, two pairs and the SimpleContract at least
  CHECK(every.consumed == legacyManagerView + contracts * 5 * word);
  const auto mine = node.view(manager, mineList);
  REQUIRE(mine.ok);
  CHECK(mine.output == mineTen.output);
  const uint64_t created = decodeList(mine.output).size();
  CHECK(created >= 2);  // the factory and the SimpleContract
  CHECK(mine.consumed == legacyManagerView + contracts * word + created * 4 * word);
  const auto theirs = node.view(manager, theirList);
  REQUIRE(theirs.ok);
  CHECK(decodeList(theirs.output).empty());
  CHECK(theirs.consumed == legacyManagerView + contracts * word);

  for (size_t i = 0; i < simpleViews.size(); ++i) {
    INFO("SimpleContract view " << i);
    const auto v = node.view(simple, simpleViews[i].first);
    CHECK(v.ok);
    CHECK(v.consumed == legacyView + simpleViews[i].second);
    CHECK(v.output == simpleTen[i].output);
  }
  // A count the 10,000,000 gas budget cannot pay runs out of gas before the
  // loop. The counts are bounded so that a build of the old code
  // still finishes: at height 10 the same calls return 10,000 items for
  // the flat entry charge.
  const Bytes manyNumbers = calldata("getNumbers(uint256)", ABI::Encoder::encodeData(uint256_t(10'000)));
  const auto many = node.view(simple, manyNumbers);  // needs 21,000,000 gas
  CHECK_FALSE(many.ok);
  CHECK(many.consumed == viewGas);
  const Bytes manySquare = calldata("getNamesAndNumbersInArrayOfArrays(uint256)",
                                    ABI::Encoder::encodeData(uint256_t(100)));
  const auto square = node.view(simple, manySquare);  // 100 * 4200 + 10,000 * 10,500
  CHECK_FALSE(square.ok);
  CHECK(square.consumed == viewGas);
  // The saturating product: a 2^255 count is refused by the first charge.
  const Bytes hugeNumbers = calldata("getNumbers(uint256)", ABI::Encoder::encodeData(uint256_t(1) << 255));
  if (many.ok) {
    WARN("unfixed build: the 2^255 count is not executed (it would never end)");
  } else {
    const auto huge = node.view(simple, hugeNumbers);
    CHECK_FALSE(huge.ok);
    CHECK(huge.consumed == viewGas);
  }
}

TEST_CASE("Creator-sized string getters cost the flat entry at height 10 and pay per returned word from height 11",
          "[regression][native-work-gas][string-getters]") {
  using namespace NativeWorkGas;
  Node node("nativeWorkStrings");
  const std::string longName(100, 'n');    // 4 words
  const std::string ticker(70, 't');       // 3 words
  const std::string tupleText(33, 'u');    // 2 words
  const auto words = [](std::size_t size) { return size == 0 ? uint64_t(1) : uint64_t((size + 31) / 32); };

  const Address token = node.create(calldata("createNewERC20Contract(string,string,uint8,uint256)",
    ABI::Encoder::encodeData(longName, std::string("S"), uint8_t(8), uint256_t("1000000000000000"))));
  const Address other = node.create(createToken("BBB", 8, uint256_t("1000000000000000")));
  const Address book = node.create(calldata("createNewOrderBookContract(address,string,uint8,address,string,uint8)",
    ABI::Encoder::encodeData(token, ticker, uint8_t(8), other, std::string(""), uint8_t(8))));
  const Address simple = node.create(calldata("createNewSimpleContractContract(string,uint256,(string,uint256))",
    ABI::Encoder::encodeData(longName, uint256_t(7), std::make_tuple(tupleText, uint256_t(8)))));
  // Inherited getters: NativeWrapper -> ERC20, ERC721Test -> ERC721.
  const Address wrapped = node.create(calldata("createNewNativeWrapperContract(string,string,uint8)",
    ABI::Encoder::encodeData(std::string(40, 'w'), std::string(""), uint8_t(18))));
  const Address nft = node.create(calldata("createNewERC721TestContract(string,string,uint64)",
    ABI::Encoder::encodeData(std::string(65, 'k'), std::string("NFT"), uint64_t(10))));
  REQUIRE(node.exec(nft, calldata("mint(address)", ABI::Encoder::encodeData(sender))).ok);

  struct Getter { Address to; Bytes data; uint64_t words; };
  const std::vector<Getter> getters{
    {token, calldata("name()"), words(100)},
    {token, calldata("symbol()"), words(1)},
    {book, calldata("getTickerAssetA()"), words(70)},
    {book, calldata("getTickerAssetB()"), words(0)},          // empty string: minimum one word
    {simple, calldata("getName()"), words(100)},
    {simple, calldata("getNameAndNumber()"), words(100)},
    {simple, calldata("getTuple()"), words(33)},
    {wrapped, calldata("name()"), words(40)},
    {wrapped, calldata("symbol()"), words(0)},
    {nft, calldata("name()"), words(65)},
    {nft, calldata("symbol()"), words(3)},
    {nft, calldata("tokenURI(uint256)", ABI::Encoder::encodeData(uint256_t(0))), words(1)},  // "0"
  };
  const Bytes nonView = calldata("getNameNonView()");

  node.advanceTo(10);
  const auto signedTen = node.exec(simple, nonView);
  CHECK(signedTen.ok);
  CHECK(signedTen.gas == legacyView);
  REQUIRE(node.height() == 10);
  std::vector<ViewResult> atTen;
  for (size_t i = 0; i < getters.size(); ++i) {
    INFO("getter " << i);
    atTen.push_back(node.view(getters[i].to, getters[i].data));
    CHECK(atTen.back().ok);
    CHECK(atTen.back().consumed == legacyView);
  }

  const auto signedEleven = node.exec(simple, nonView);
  CHECK(signedEleven.ok);
  CHECK(signedEleven.gas == intrinsicOf(nonView) + nativeCall + words(100) * word);
  REQUIRE(node.height() == 11);
  for (size_t i = 0; i < getters.size(); ++i) {
    INFO("getter " << i);
    const auto v = node.view(getters[i].to, getters[i].data);
    CHECK(v.ok);
    CHECK(v.consumed == legacyView + getters[i].words * word);
    CHECK(v.output == atTen[i].output);
  }
  // Exact budget succeeds; one gas less runs out before the copy.
  const uint64_t exact = legacyView + words(100) * word;
  CHECK(node.view(token, calldata("name()"), exact).ok);
  const auto under = node.view(token, calldata("name()"), exact - 1);
  CHECK_FALSE(under.ok);
  CHECK(under.consumed == exact - 1);
}

namespace NativeWorkSystem {

constexpr uint64_t stakeUnit = 1'000'000'000;
const Address systemAddress = ProtocolContractAddresses.at("SystemContract");
const PubKey ownKey = Secp256k1::toPub(PrivKey(Hash(uint256_t(0x05b1))));
const Address delegator = Secp256k1::toAddress(ownKey);

Storage& storage() {
  static const auto path = SDKTestSuite::createTestDumpPath("systemStorage");
  static const auto options = SDKTestSuite::getOptionsForTest(path);
  static Blockchain chain(options, "native-work-gas-system");
  return chain.storage();
}

Bytes call(const std::string& signature, const Bytes& args = {}) { return NativeWorkGas::calldata(signature, args); }

std::string hexKey(const PubKey& key) { return Hex::fromBytes(key.asBytes()).get(); }

struct Fixture {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  // `candidates` genesis validator keys; the first is the delegator's own key.
  explicit Fixture(size_t candidates) {
    REQUIRE(vm != nullptr);
    std::vector<std::string> keys{hexKey(ownKey)};
    for (size_t k = 1; k < candidates; ++k) {
      keys.push_back(hexKey(Secp256k1::toPub(PrivKey(Hash(uint256_t(0x05c0 + k))))));
    }
    contracts.emplace(systemAddress, std::make_unique<SystemContract>(
      keys, uint64_t(1), uint64_t(4), systemAddress, delegator, uint64_t(1)));
    auto context = execution(10);
    context.createAccount(delegator).setBalance(uint256_t(100 * stakeUnit));
    context.createAccount(systemAddress).setContractType(ContractType::CPP);
    context.commit();
  }

  ExecutionContext execution(int64_t height) {
    return ExecutionContext::Builder()
      .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
      .evmContracts(evmContracts).blockNumber(height).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(delegator).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).blockGasLimit(1'000'000).build();
  }

  // Executes and commits one message; returns the gas it consumed.
  uint64_t run(const Bytes& data, uint64_t amount, int64_t height) {
    auto context = execution(height);
    ContractHost host(vm.get(), storage(), Hash{}, context);
    Gas gas(500'000);
    EncodedCallMessage msg(delegator, systemAddress, gas, uint256_t(amount), View<Bytes>(data));
    host.execute(msg);
    return 500'000 - static_cast<uint64_t>(gas);
  }
};

struct Measured {
  uint64_t delegate = 0;
  uint64_t undelegate = 0;
};

Measured measure(size_t candidates, int64_t height) {
  Fixture fixture(candidates);
  fixture.run(call("stake()"), 7 * stakeUnit, height);
  Measured out;
  out.delegate = fixture.run(call("delegate(string,uint256)",
    ABI::Encoder::encodeData(hexKey(ownKey), uint256_t(3 * stakeUnit))), 0, height);
  out.undelegate = fixture.run(call("undelegate(string,uint256)",
    ABI::Encoder::encodeData(hexKey(ownKey), uint256_t(1 * stakeUnit))), 0, height);
  return out;
}

} // namespace NativeWorkSystem

TEST_CASE("SystemContract delegate and undelegate pay per validator candidate from height 11",
          "[regression][native-work-gas][system-delegate]") {
  using namespace NativeWorkSystem;
  constexpr uint64_t perCandidate = 2 * NativeWorkGas::word;  // 33-byte PubKey = 2 words
  for (const size_t candidates : {size_t(1), size_t(9)}) {
    INFO("candidates " << candidates);
    const auto legacy = measure(candidates, 10);
    CHECK(legacy.delegate == NativeWorkGas::legacyView);
    CHECK(legacy.undelegate == NativeWorkGas::legacyView);
    const auto activated = measure(candidates, 11);
    CHECK(activated.delegate == NativeWorkGas::legacyView + candidates * perCandidate);
    CHECK(activated.undelegate == NativeWorkGas::legacyView + candidates * perCandidate);
  }
}

namespace NativeWorkWrapper {

using Claims = SafeUnorderedMap<Address, boost::unordered_flat_map<Address, uint256_t, SafeHash>>;

// Test-only access to the private claim map and its update helper. Explicit
// instantiation may name inaccessible members; production code is unchanged.
template<class Tag, typename Tag::Member Pointer> struct Grant {
  friend typename Tag::Member reveal(Tag) { return Pointer; }
};
struct ClaimsTag { using Member = Claims ERC20Wrapper::*; friend Member reveal(ClaimsTag); };
struct SetTag {
  using Member = void (ERC20Wrapper::*)(const Address&, const Address&, const uint256_t&);
  friend Member reveal(SetTag);
};
template struct Grant<ClaimsTag, &ERC20Wrapper::tokensAndBalances_>;
template struct Grant<SetTag, &ERC20Wrapper::setUserBalance>;

const Address wrapperAddress(Hex::toBytes("0x00000000000000000000000000000000000005d1"));
const Address holder(Hex::toBytes("0x00000000000000000000000000000000000005d2"));
const Address touched(Hex::toBytes("0x00000000000000000000000000000000000005d3"));

Address tokenAt(uint64_t k) {
  Bytes raw(20, 0);
  raw[0] = 0x7e;
  for (int i = 19; i >= 12 && k != 0; --i, k >>= 8) raw[i] = static_cast<uint8_t>(k);
  return Address(raw);
}

struct Result {
  double seconds = 0;
  boost::unordered_flat_map<Address, uint256_t, SafeHash> touchedClaims;
  size_t tokens = 0;
};

// Seeds `tokens` wrapped tokens, then times `updates` claim updates of one
// token inside a single host frame at `height`, three rounds. `seconds` is the
// fastest single update over all rounds: scheduler preemption, ASan and a
// slower machine only add time to a sample, so the minimum is the stable
// per-update cost and the checks below compare minima measured in one run.
Result timeUpdates(int64_t height, uint64_t tokens, uint64_t updates) {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  REQUIRE(vm != nullptr);
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  ERC20Wrapper wrapper(wrapperAddress, holder, uint64_t(1));
  auto context = ExecutionContext::Builder()
    .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
    .evmContracts(evmContracts).blockNumber(height).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(holder).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).blockGasLimit(1'000'000).build();
  ContractHost host(vm.get(), NativeWorkSystem::storage(), Hash{}, context);
  Result out;
  wrapper.withHost(&host, [&] {
    Claims& claims = wrapper.*reveal(ClaimsTag{});
    for (uint64_t k = 0; k < tokens; ++k) {
      boost::unordered_flat_map<Address, uint256_t, SafeHash> one;
      one.emplace(holder, uint256_t(k + 1));
      claims.insert_or_assign(tokenAt(k), std::move(one));
    }
    const auto update = reveal(SetTag{});
    double best = 1e9;
    for (int round = 0; round < 3; ++round) {
      for (uint64_t u = 0; u < updates; ++u) {
        const auto start = std::chrono::steady_clock::now();
        (wrapper.*update)(touched, holder, uint256_t(u + 1));
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        best = std::min(best, elapsed.count());
      }
    }
    out.seconds = best;
    const auto& view = std::as_const(claims);
    if (auto it = view.find(touched); it != view.cend()) out.touchedClaims = it->second;
    out.tokens = claims.size();
  });
  return out;
}

} // namespace NativeWorkWrapper

TEST_CASE("ERC20Wrapper receipts are pinned at height 10 and a claim update no longer copies every wrapped token",
          "[regression][native-work-gas][wrapper]") {
  using namespace NativeWorkGas;
  SECTION("signed deposit and withdraw receipts") {
    Node node("nativeWorkWrapper");
    const Address token = node.create(createToken("WRP", 18, uint256_t(1'000'000)));
    const Address wrapper = node.create(calldata("createNewERC20WrapperContract()"));
    REQUIRE(node.exec(token, approve(wrapper)).ok);
    const Bytes deposit = calldata("deposit(address,uint256)", ABI::Encoder::encodeData(token, uint256_t(100)));
    const Bytes withdraw = calldata("withdraw(address,uint256)", ABI::Encoder::encodeData(token, uint256_t(40)));
    const Bytes balance = calldata("getUserBalance(address,address)", ABI::Encoder::encodeData(token, sender));
    node.advanceTo(10);
    // deposit: entry + balanceOf + transferFrom + balanceOf; withdraw: entry +
    // 2 x balanceOf(reserve) + 2 x balanceOf(recipient) + transfer.
    const auto legacy = node.block({Call{wrapper, deposit}, Call{wrapper, withdraw}});
    CHECK(legacy[0].ok);
    CHECK(legacy[0].gas == base + 4 * nativeCall);
    CHECK(legacy[1].ok);
    CHECK(legacy[1].gas == base + 6 * nativeCall);
    CHECK(decodeUint(node.view(wrapper, balance).output) == 60);
    const auto activated = node.block({Call{wrapper, deposit}, Call{wrapper, withdraw}});
    REQUIRE(node.height() == 11);
    CHECK(activated[0].ok);
    CHECK(activated[0].gas == intrinsicOf(deposit) + 4 * nativeCall);
    CHECK(activated[1].ok);
    CHECK(activated[1].gas == intrinsicOf(withdraw) + 6 * nativeCall);
    CHECK(decodeUint(node.view(wrapper, balance).output) == 120);
  }

  SECTION("claim update work does not grow with the number of wrapped tokens") {
    using namespace NativeWorkWrapper;
    constexpr uint64_t tokens = 50'000;
    constexpr uint64_t updates = 20;
    const auto legacy = timeUpdates(10, tokens, updates);
    const auto activated = timeUpdates(11, tokens, updates);
    const auto small = timeUpdates(11, 1, updates);
    INFO("fastest single update: legacy " << legacy.seconds << " s, activated " << activated.seconds
         << " s, one token " << small.seconds << " s");
    // Same resulting claims at both heights.
    CHECK(legacy.tokens == tokens + 1);
    CHECK(activated.tokens == tokens + 1);
    CHECK(legacy.touchedClaims == activated.touchedClaims);
    REQUIRE(activated.touchedClaims.size() == 1);
    CHECK(activated.touchedClaims.at(holder) == uint256_t(updates));
    // No src hook can count the copies, so the work is compared by timing
    // inside this one run (same machine, same build, same sanitizer). The
    // legacy update copies all 50,000 token entries per call (about 10 ms per
    // update in release); the height-11 update copies one inner map (a few
    // microseconds). Margins are deliberately wide so that ASan/UBSan and
    // slower hosts cannot flake: a 100x ratio where ~1000x is measured, and an
    // absolute 2 ms allowance against the one-token map.
    CHECK(activated.seconds * 100 < legacy.seconds);
    CHECK(activated.seconds < small.seconds * 50 + 0.002);
  }
}
