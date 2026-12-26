// SPDX-License-Identifier: MIT
//
// The native
// contracts that hold tokens or coins of their users.
//
//   [wrapper-reentry]  ERC20Wrapper pays a claim once, also when the token calls its receiver
//   [native-load]      DEXV2Factory and ERC20Wrapper load every entry
//   [orderbook-fee]    OrderBook refuses a token that delivers less than requested
//   [native-withdraw]  NativeWrapper::withdraw refuses attached coins
//   [router-abi]       argument names of the DEXV2Router02 swaps
//
// The tokens are small EVM contracts written here byte by byte. The native
// contracts run behind the real contract host, without a node.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/nativewrapper.h"
#include "contract/templates/orderbook/orderbook.h"
#include "contract/templates/standards/erc20.h"
#include "core/blockchain.h"
#include "utils/contractreflectioninterface.h"
#include "utils/db.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace native_contracts {

constexpr int64_t kLegacy = ContractActivation::lastLegacyHeight;
constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;

using Rows = std::map<Bytes, Bytes>;

Bytes bigEndian(uint64_t value, size_t width) {
  Bytes out(width, 0);
  for (size_t i = 0; i < width && i < 8; ++i) out[width - 1 - i] = static_cast<uint8_t>(value >> (8 * i));
  return out;
}

Address at(uint64_t number) { return Address(bigEndian(0x00c20000 + number, 20)); }

const Address kOperator = at(1); // Starts transactions, owns nothing.
const Address kAlice = at(2);
const Address kBob = at(3);
const Address kThief = at(4);
const Address kHelper = at(5);
const Address kTokenA = at(6);
const Address kTokenB = at(7);
const Address kNative = at(8); // The native contract under test.

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

// EVM code with named jump targets.
struct Code {
  Bytes bytes;
  std::map<std::string, size_t> labels;
  std::vector<std::pair<size_t, std::string>> jumps;

  void op(std::initializer_list<int> list) {
    for (const int byte : list) bytes.push_back(static_cast<uint8_t>(byte));
  }
  void push(const Bytes& data) {
    bytes.push_back(static_cast<uint8_t>(0x5f + data.size()));
    Utils::appendBytes(bytes, data);
  }
  void jumpIf(const std::string& label) {
    op({0x61, 0, 0, 0x57});
    jumps.emplace_back(bytes.size() - 3, label);
  }
  void label(const std::string& name) {
    labels[name] = bytes.size();
    op({0x5b});
  }
  Bytes done() {
    for (const auto& [where, name] : jumps) {
      bytes[where] = static_cast<uint8_t>(labels.at(name) >> 8);
      bytes[where + 1] = static_cast<uint8_t>(labels.at(name));
    }
    return bytes;
  }
};

// A token without allowances. The balance of an address is in the storage slot
// with its number. Calldata of 64 bytes (address, amount) creates tokens.
//   feePercent     part of every transfer that is destroyed on the way
//   callsReceiver  transfer() calls a receiver that has code, with empty calldata
Bytes tokenCode(int feePercent, bool callsReceiver) {
  Code code;
  code.op({0x36, 0x60, 0x40, 0x14}); code.jumpIf("mint"); // calldatasize == 64
  code.op({0x5f, 0x35, 0x60, 0xe0, 0x1c});                // selector
  for (const std::string name : {"balanceOf(address)", "transfer(address,uint256)",
                                 "transferFrom(address,address,uint256)"}) {
    code.op({0x80}); code.push(call(name)); code.op({0x14}); code.jumpIf(name);
  }
  code.label("fail");
  code.op({0x5f, 0x5f, 0xfd});
  code.label("true");
  code.op({0x60, 0x01, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3});

  code.label("mint");
  code.op({0x60, 0x20, 0x35, 0x5f, 0x35});                // amount, to
  code.op({0x80, 0x54, 0x82, 0x01, 0x90, 0x55, 0x00});    // balance[to] += amount
  code.label("balanceOf(address)");
  code.op({0x60, 0x04, 0x35, 0x54, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3});

  // Moves calldata[amountAt] from the address that `from` puts on the stack to
  // the address calldata[toAt]. Leaves (amount, to) on the stack.
  const auto move = [&](int amountAt, int toAt, std::initializer_list<int> from) {
    code.op({0x60, amountAt, 0x35, 0x60, toAt, 0x35});
    code.op(from);
    code.op({0x80, 0x54, 0x83, 0x81, 0x10}); code.jumpIf("fail"); // balance < amount
    code.op({0x83, 0x90, 0x03, 0x90, 0x55});                      // balance[from] = balance - amount
    code.op({0x81});                                              // received = amount
    if (feePercent > 0) code.op({0x60, 100, 0x60, feePercent, 0x82, 0x02, 0x04, 0x90, 0x03}); // minus the fee
    code.op({0x81, 0x54, 0x01, 0x81, 0x55});                      // balance[to] += received
  };
  code.label("transfer(address,uint256)");
  move(0x24, 0x04, {0x33});
  if (callsReceiver) {
    code.op({0x80, 0x3b, 0x15}); code.jumpIf("true");             // no code at the receiver
    code.op({0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x85, 0x5a, 0xf1, 0x15}); code.jumpIf("fail");
  }
  code.op({0x60, 0x01}); code.jumpIf("true");
  code.label("transferFrom(address,address,uint256)");
  move(0x44, 0x24, {0x60, 0x04, 0x35});
  code.op({0x60, 0x01}); code.jumpIf("true");
  return code.done();
}

// A contract that calls the address in the first 20 bytes of its calldata with
// the rest of the calldata. Called without calldata (by the token that pays it),
// it makes the calls in `whenPaid` instead.
Bytes relayCode(const std::vector<std::pair<Address, Bytes>>& whenPaid) {
  Code code;
  code.op({0x36, 0x15}); code.jumpIf("paid");
  code.op({0x60, 0x14, 0x36, 0x03, 0x80, 0x60, 0x14, 0x5f, 0x37}); // calldata without the address to memory
  code.op({0x5f, 0x5f, 0x82, 0x5f, 0x34, 0x5f, 0x35, 0x60, 0x60, 0x1c, 0x5a, 0xf1, 0x15}); code.jumpIf("fail");
  code.op({0x00});
  code.label("paid");
  for (const auto& [target, input] : whenPaid) {
    for (size_t from = 0; from < input.size(); from += 32) {
      Bytes word(input.begin() + static_cast<std::ptrdiff_t>(from),
                 input.begin() + static_cast<std::ptrdiff_t>(std::min(from + 32, input.size())));
      word.resize(32, 0);
      code.push(word);
      code.op({0x60, static_cast<int>(from), 0x52});
    }
    code.op({0x5f, 0x5f, 0x60, static_cast<int>(input.size()), 0x5f, 0x5f});
    code.push(target.asBytes());
    code.op({0x5a, 0xf1, 0x15}); code.jumpIf("fail");
  }
  code.op({0x00});
  code.label("fail");
  code.op({0x5f, 0x5f, 0xfd});
  return code.done();
}

Bytes relayed(const Address& target, const Bytes& input) {
  Bytes data = target.asBytes();
  Utils::appendBytes(data, input);
  return data;
}

Storage& sharedStorage() {
  static const auto path = SDKTestSuite::createTestDumpPath("nativeStorage");
  static const auto options = SDKTestSuite::getOptionsForTest(path);
  static Blockchain chain(options, "native-contracts");
  return chain.storage();
}

// Accounts and contracts of one test.
struct World {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  int64_t height = kLegacy;

  World() {
    REQUIRE(vm != nullptr);
    // Native contracts look up the names of the token methods here.
    ERC20::registerContract();
    for (const auto& who : {kOperator, kAlice, kBob}) {
      accounts.emplace(who, NonNullUniquePtr<Account>(uint256_t(1'000), uint64_t(0)));
    }
  }

  void addNative(const Address& where, std::unique_ptr<BaseContract> contract) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(where, std::move(account));
    contracts.emplace(where, std::move(contract));
  }

  void addCode(const Address& where, const Bytes& code) {
    const auto shared = std::make_shared<Bytes>(code);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    account->contractType = ContractType::EVM;
    accounts.emplace(where, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), shared);
  }

  ExecutionContext execution(const Address& origin) {
    return ExecutionContext::Builder()
      .accounts(accounts).storage(slots).storageOccupancy(occupancy).contracts(contracts)
      .evmContracts(evmContracts).blockNumber(height).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).blockGasLimit(30'000'000).build();
  }

  // One transaction. Returns its error, or an empty string when it succeeded.
  std::string run(const Address& from, const Address& to, const Bytes& data, const uint256_t& value = 0) {
    auto context = execution(from);
    ContractHost host(vm.get(), sharedStorage(), Hash{}, context);
    Gas gas(10'000'000);
    EncodedCallMessage message(from, to, gas, value, View<Bytes>(data));
    std::string error;
    try {
      host.stage(message);
    } catch (const std::exception& failure) {
      error = std::string("error: ") + failure.what();
    }
    host.finalize(error.empty() ? ContractHost::Outcome::Success : ContractHost::Outcome::Failure);
    return error;
  }

  void ok(const Address& from, const Address& to, const Bytes& data, const uint256_t& value = 0) {
    const std::string error = run(from, to, data, value);
    INFO(error);
    REQUIRE(error.empty());
  }

  void mint(const Address& token, const Address& who, const uint256_t& amount) {
    ok(kOperator, token, ABI::Encoder::encodeData(who, amount));
  }

  uint256_t balance(const Address& token, const Address& who) {
    const Bytes input = call("balanceOf(address)", who);
    auto context = execution(kOperator);
    ContractHost host(vm.get(), sharedStorage(), Hash{}, context);
    Gas gas(1'000'000);
    EncodedCallMessage message(kOperator, token, gas, uint256_t(0), View<Bytes>(input));
    const Bytes output = host.simulate(message);
    host.finalize(ContractHost::Outcome::DiscardSimulation);
    if (output.size() != 32) throw std::runtime_error("balanceOf returned no number");
    return UintConv::bytesToUint256(output);
  }
};

// The wrapper holds 900 tokens of Alice and 100 of the thief. When the token
// pays the thief, the thief sends the same claim to its helper, which deposits
// the tokens again: the reserve looks right, and one claim was paid twice.
struct WrapperWorld : World {
  WrapperWorld() {
    addNative(kNative, std::make_unique<ERC20Wrapper>(kNative, kOperator, uint64_t(1)));
    addCode(kTokenA, tokenCode(0, true));
    addCode(kThief, relayCode({
      {kNative, call("transferTo(address,address,uint256)", kTokenA, kHelper, uint256_t(100))},
      {kHelper, relayed(kNative, deposit(100))},
    }));
    addCode(kHelper, relayCode({}));
    mint(kTokenA, kAlice, 900);
    mint(kTokenA, kThief, 100);
    ok(kAlice, kNative, deposit(900));
    ok(kOperator, kThief, relayed(kNative, deposit(100)));
  }

  static Bytes deposit(uint64_t amount) {
    return call("deposit(address,uint256)", kTokenA, uint256_t(amount));
  }
  static Bytes withdraw(uint64_t amount) {
    return call("withdraw(address,uint256)", kTokenA, uint256_t(amount));
  }

  uint256_t claim(const Address& who) {
    return dynamic_cast<ERC20Wrapper&>(*contracts.at(kNative)).getUserBalance(kTokenA, who);
  }
  uint256_t claims() { return claim(kAlice) + claim(kThief) + claim(kHelper); }
  uint256_t reserve() { return balance(kTokenA, kNative); }
  // Everything the thief and its helper own, in tokens and in claims.
  uint256_t loot() {
    return balance(kTokenA, kThief) + balance(kTokenA, kHelper) + claim(kThief) + claim(kHelper);
  }
};

// Two EVM tokens and an order book. Both tokens have 8 decimals, so one lot is
// 10^4 of asset A, and a lot at price 10'000 costs 10^4 of asset B.
struct BookWorld : World {
  struct Held {
    uint256_t aliceA, aliceB, bobA, bobB, bookA, bookB, nextID;
    size_t asks = 0, bids = 0;
    bool operator==(const Held&) const = default;
  };

  BookWorld(int feeA, int feeB) {
    addCode(kTokenA, tokenCode(feeA, false));
    addCode(kTokenB, tokenCode(feeB, false));
    addNative(kNative, std::make_unique<OrderBook>(kTokenA, "A", uint8_t(8), kTokenB, "B", uint8_t(8),
                                                   kNative, kOperator, uint64_t(1)));
    for (const auto& token : {kTokenA, kTokenB}) {
      for (const auto& who : {kAlice, kBob}) mint(token, who, 1'000'000'000);
    }
  }

  OrderBook& book() { return dynamic_cast<OrderBook&>(*contracts.at(kNative)); }

  std::string order(const Address& who, const std::string& name, uint64_t amount, uint64_t price) {
    return run(who, kNative, call(name + "(uint256,uint256)", uint256_t(amount), uint256_t(price)));
  }

  Held held() {
    return Held{balance(kTokenA, kAlice), balance(kTokenB, kAlice), balance(kTokenA, kBob),
                balance(kTokenB, kBob), balance(kTokenA, kNative), balance(kTokenB, kNative),
                book().getNextOrderID(), book().getAsks().size(), book().getBids().size()};
  }
};

Bytes joined(Bytes first, const Bytes& second) {
  first.insert(first.end(), second.begin(), second.end());
  return first;
}

// The rows of one native contract on disk, written here and not by the contract.
struct Image {
  Bytes prefix;
  DBBatch batch;

  Image(const Address& address, const std::string& name) : prefix(joined(DBPrefix::contracts, address.asBytes())) {
    row("contractName_", StrConv::stringToBytes(name));
    row("contractAddress_", address.asBytes());
    row("contractCreator_", kOperator.asBytes());
    row("contractChainId_", bigEndian(1, 8));
  }

  Bytes named(const std::string& name) const { return joined(prefix, StrConv::stringToBytes(name)); }
  void row(const std::string& name, const Bytes& value) {
    batch.push_back(StrConv::stringToBytes(name), value, prefix);
  }

  // Entries with two addresses as key, and the row with their number and digest.
  void relation(const std::string& name, const Rows& entries) {
    Bytes content;
    for (const auto& [addresses, value] : entries) {
      const Bytes key = joined(Bytes{'v', '1', '_'}, addresses);
      batch.push_back(key, value, named(name));
      content = joined(joined(std::move(content), key), value);
    }
    batch.push_back(StrConv::stringToBytes("v1_manifest_"),
                    joined(bigEndian(entries.size(), 8), Utils::sha3(content).asBytes()), named(name));
  }
};

Rows rowsOf(const DB& db) {
  Rows out;
  for (const auto& entry : db.getBatch(DBPrefix::contracts)) out.emplace(entry.key, entry.value);
  return out;
}

} // namespace native_contracts

TEST_CASE("A token that calls its receiver cannot make the ERC20Wrapper pay one claim twice",
          "[wrapper-reentry]") {
  using namespace native_contracts;
  const bool withdraws = GENERATE(true, false);
  CAPTURE(withdraws);
  WrapperWorld world;
  REQUIRE(world.reserve() == 1'000);
  REQUIRE(world.claims() == 1'000);
  REQUIRE(world.loot() == 100);
  const Bytes attack = relayed(kNative, withdraws ? WrapperWorld::withdraw(100)
    : call("transferTo(address,address,uint256)", kTokenA, kThief, uint256_t(100)));

  SECTION("after the last legacy height the attack fails and moves nothing") {
    world.height = kActive;
    CHECK_FALSE(world.run(kOperator, kThief, attack).empty());
    CHECK(world.loot() == 100);
    CHECK(world.claims() == world.reserve());
    CHECK(world.claim(kThief) == 100);
    CHECK(world.claim(kAlice) == 900);

    // Honest users still get their tokens: a contract that accepts them, and an account.
    world.mint(kTokenA, kHelper, 50);
    world.ok(kOperator, kHelper, relayed(kNative, WrapperWorld::deposit(50)));
    world.ok(kOperator, kHelper, relayed(kNative, WrapperWorld::withdraw(50)));
    CHECK(world.balance(kTokenA, kHelper) == 50);
    CHECK(world.claim(kHelper) == 0);
    world.ok(kAlice, kNative, WrapperWorld::withdraw(600));
    world.ok(kAlice, kNative, call("transferTo(address,address,uint256)", kTokenA, kBob, uint256_t(300)));
    CHECK(world.balance(kTokenA, kAlice) == 600);
    CHECK(world.balance(kTokenA, kBob) == 300);
    CHECK(world.claim(kAlice) == 0);
    CHECK(world.claims() == world.reserve());
    // More than the claim is refused.
    CHECK_FALSE(world.run(kAlice, kNative, WrapperWorld::withdraw(1)).empty());
  }

  SECTION("up to the last legacy height nothing changes: the claim is paid twice") {
    world.height = kLegacy;
    world.ok(kOperator, kThief, attack);
    CHECK(world.loot() == 200);
    CHECK(world.claims() == 1'000);
    CHECK(world.reserve() == 900);
  }
}

TEST_CASE("DEXV2Factory and ERC20Wrapper load every entry of a large database",
          "[native-load]") {
  using namespace native_contracts;

  SECTION("DEXV2Factory") {
    constexpr uint64_t tokens = 30;
    const auto token = [](uint64_t i) { return at(0x1000 + i); };
    Image image(kNative, "DEXV2Factory");
    image.row("feeTo_", kAlice.asBytes());
    image.row("feeToSetter_", kBob.asBytes());
    std::vector<Address> pairs;
    Rows entries;
    for (uint64_t i = 0; i < tokens; ++i) {
      for (uint64_t k = i + 1; k < tokens; ++k) {
        // Addresses go down while the index goes up, so the order is visible.
        const Address pair = at(0x9000 - pairs.size());
        image.batch.push_back(bigEndian(pairs.size(), 4), pair.asBytes(), image.named("allPairs_"));
        pairs.push_back(pair);
        entries.emplace(joined(token(i).asBytes(), token(k).asBytes()), pair.asBytes());
        entries.emplace(joined(token(k).asBytes(), token(i).asBytes()), pair.asBytes());
      }
    }
    image.relation("getPair_", entries);

    const auto root = SDKTestSuite::createTestDumpPath("factoryLoad");
    DB saved(root + "/saved");
    REQUIRE(saved.putBatch(image.batch));
    const DEXV2Factory factory(kNative, saved);
    CHECK(factory.feeTo() == kAlice);
    CHECK(factory.feeToSetter() == kBob);
    CHECK(factory.allPairsLength() == pairs.size());
    CHECK(factory.allPairs() == pairs);
    uint64_t index = 0;
    uint64_t wrong = 0;
    for (uint64_t i = 0; i < tokens; ++i) {
      for (uint64_t k = i + 1; k < tokens; ++k) {
        const Address& pair = pairs.at(index);
        if (factory.getPair(token(i), token(k)) != pair || factory.getPair(token(k), token(i)) != pair) ++wrong;
        ++index;
      }
    }
    CHECK(wrong == 0);

    DB again(root + "/again");
    REQUIRE(again.putBatch(factory.dump()));
    CHECK(rowsOf(again) == rowsOf(saved));
  }

  SECTION("ERC20Wrapper") {
    constexpr uint64_t tokens = 20;
    constexpr uint64_t users = 40;
    const auto token = [](uint64_t i) { return at(0x1000 + i); };
    const auto user = [](uint64_t i) { return at(0x2000 + i); };
    // The first claim is zero, the others are larger than 64 bits.
    const auto amount = [](uint64_t i, uint64_t k) {
      return i == 0 && k == 0 ? uint256_t(0) : (uint256_t(1) << 200) + i * users + k;
    };
    Rows entries;
    for (uint64_t i = 0; i < tokens; ++i) {
      for (uint64_t k = 0; k < users; ++k) {
        entries.emplace(joined(token(i).asBytes(), user(k).asBytes()),
                        Utils::makeBytes(UintConv::uint256ToBytes(amount(i, k))));
      }
    }
    Image image(kNative, "ERC20Wrapper");
    image.relation("tokensAndBalances_", entries);

    const auto root = SDKTestSuite::createTestDumpPath("wrapperLoad");
    DB saved(root + "/saved");
    REQUIRE(saved.putBatch(image.batch));
    const ERC20Wrapper wrapper(kNative, saved);
    uint64_t wrong = 0;
    for (uint64_t i = 0; i < tokens; ++i) {
      for (uint64_t k = 0; k < users; ++k) {
        if (wrapper.getUserBalance(token(i), user(k)) != amount(i, k)) ++wrong;
      }
    }
    CHECK(wrong == 0);

    DB again(root + "/again");
    REQUIRE(again.putBatch(wrapper.dump()));
    CHECK(rowsOf(again) == rowsOf(saved));
  }
}

TEST_CASE("The OrderBook refuses a token that delivers less than the order records",
          "[orderbook-fee]") {
  using namespace native_contracts;
  constexpr uint64_t lots = 100;
  constexpr uint64_t price = 10'000;
  constexpr uint64_t moved = lots * 10'000; // Of either asset.
  const auto refused = Catch::Matchers::ContainsSubstring("RECEIVED_AMOUNT_DIFFERS");

  SECTION("asset A keeps a fee: no asks") {
    BookWorld world(1, 0);
    world.height = kActive;
    const auto before = world.held();
    CHECK_THAT(world.order(kAlice, "addAskLimitOrder", lots, price), refused);
    CHECK_THAT(world.order(kAlice, "addAskMarketOrder", lots, 0), refused);
    CHECK(world.held() == before);
  }

  SECTION("asset B keeps a fee: no bids") {
    BookWorld world(0, 1);
    world.height = kActive;
    REQUIRE(world.order(kAlice, "addAskLimitOrder", lots, price).empty());
    const auto before = world.held();
    REQUIRE(before.asks == 1);
    CHECK_THAT(world.order(kBob, "addBidLimitOrder", lots, price), refused);
    CHECK_THAT(world.order(kBob, "addBidMarketOrder", lots, 0), refused);
    CHECK(world.held() == before);
  }

  SECTION("tokens without a fee trade with every kind of order") {
    BookWorld world(0, 0);
    world.height = kActive;
    const auto before = world.held();
    CHECK(world.order(kAlice, "addAskLimitOrder", lots, price).empty());
    CHECK(world.order(kBob, "addBidMarketOrder", lots, 0).empty());
    CHECK(world.order(kBob, "addBidLimitOrder", lots, price).empty());
    CHECK(world.order(kAlice, "addAskMarketOrder", lots, 0).empty());
    const auto after = world.held();
    CHECK(after.aliceA == before.aliceA - 2 * moved);
    CHECK(after.aliceB == before.aliceB + 2 * moved);
    CHECK(after.bobA == before.bobA + 2 * moved);
    CHECK(after.bobB == before.bobB - 2 * moved);
    CHECK(after.bookA == 0);
    CHECK(after.bookB == 0);
    CHECK(after.asks == 0);
    CHECK(after.bids == 0);
  }

  SECTION("up to the last legacy height the order is accepted as before") {
    BookWorld world(1, 0);
    world.height = kLegacy;
    CHECK(world.order(kAlice, "addAskLimitOrder", lots, price).empty());
    const auto asks = world.book().getAsks();
    REQUIRE(asks.size() == 1);
    CHECK(std::get<3>(asks[0]) == lots);
    CHECK(world.balance(kTokenA, kNative) == moved - moved / 100); // Less than the order records.
  }
}

TEST_CASE("NativeWrapper::withdraw refuses coins that nobody could get back",
          "[native-withdraw]") {
  using namespace native_contracts;
  const int64_t height = GENERATE(kLegacy, kActive);
  CAPTURE(height);
  World world;
  world.height = height;
  world.addNative(kNative, std::make_unique<NativeWrapper>("Wrapped", "WRP", uint8_t(18), kNative, kOperator, uint64_t(1)));
  const Bytes withdraw = call("withdraw(uint256)", uint256_t(5));
  world.ok(kAlice, kNative, call("deposit()"), 10);
  REQUIRE(world.accounts.at(kAlice)->balance == 990);
  REQUIRE(world.accounts.at(kNative)->balance == 10);
  REQUIRE(world.balance(kNative, kAlice) == 10);

  const std::string error = world.run(kAlice, kNative, withdraw, 2);
  if (height > kLegacy) {
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("UNEXPECTED_NATIVE_VALUE"));
    CHECK(world.accounts.at(kAlice)->balance == 990);
    CHECK(world.accounts.at(kNative)->balance == 10);
    CHECK(world.balance(kNative, kAlice) == 10);
    // Without coins the same call works.
    world.ok(kAlice, kNative, withdraw);
    CHECK(world.accounts.at(kAlice)->balance == 995);
    CHECK(world.accounts.at(kNative)->balance == 5);
    CHECK(world.balance(kNative, kAlice) == 5);
  } else {
    // Unchanged: the two coins stay in the wrapper, and no token stands for them.
    CHECK(error.empty());
    CHECK(world.accounts.at(kAlice)->balance == 993);
    CHECK(world.accounts.at(kNative)->balance == 7);
    CHECK(world.balance(kNative, kAlice) == 5);
  }
}

TEST_CASE("The published ABI names the swap arguments of DEXV2Router02 by their meaning",
          "[router-abi]") {
  using namespace native_contracts;
  using Names = std::vector<std::string>;
  // A wallet shows these names. "amountIn" for an exact output makes a user type
  // the two amounts into the wrong fields.
  const Names exactInput{"amountIn", "amountOutMin", "path", "to", "deadline"};
  const Names exactOutput{"amountOut", "amountInMax", "path", "to", "deadline"};
  const std::map<std::string, Names> expected{
    {"swapExactTokensForTokens", exactInput},
    {"swapTokensForExactTokens", exactOutput},
    {"swapExactNativeForTokens", {"amountOutMin", "path", "to", "deadline"}},
    {"swapTokensForExactNative", exactOutput},
    {"swapExactTokensForNative", exactInput},
    {"swapNativeForExactTokens", exactOutput},
  };
  DEXV2Router02::registerContract();
  std::map<std::string, Names> actual;
  for (const auto& method : ContractReflectionInterface::getFunctionsDataStructure<DEXV2Router02>()) {
    if (!expected.contains(method.name)) continue;
    Names names;
    for (const auto& input : method.inputs) names.push_back(input.second);
    actual[method.name] = names;
  }
  REQUIRE(actual.size() == expected.size());
  for (const auto& [name, names] : expected) {
    CAPTURE(name);
    CHECK(actual.at(name) == names);
  }
}
