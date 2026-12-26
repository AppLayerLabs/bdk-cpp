/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Prices and addresses of native contracts after
// ContractActivation::lastLegacyHeight.
//
//   * a native creation keeps its names in the state for ever, but cost 50,000
//        gas for any size. Every calldata byte above 512 now costs 200 gas.
//   * a native call copies its arguments, but cost 1,000 gas for any size.
//        Every 32 bytes of calldata above 1,024 now cost 3 gas.
//   * an EVM contract that created a native contract in its constructor got
//        the same address for the next one, so it could never create another.
//
// The prices below are written out here and not read from contract/costs.h.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/activation.h"
#include "contract/common.h"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace native_prices {

constexpr uint64_t kLegacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t kPrice = 2'500'000'000;
constexpr uint64_t kEpochSeconds = 1'700'000'000;
constexpr uint64_t kGas = 5'000'000;

constexpr uint64_t kBase = 21'000;
constexpr uint64_t kCreation = 50'000;
constexpr uint64_t kCreationFreeBytes = 512;
constexpr uint64_t kCreationByte = 200;
constexpr uint64_t kCall = 1'000;
constexpr uint64_t kCallFreeBytes = 1'024;
constexpr uint64_t kCallWord = 3;

const PrivKey signerKey(Hash(uint256_t(0x5131)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address receiver(Hex::toBytes("0x00000000000000000000000000000000000005f1"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Address manager() { return ProtocolContractAddresses.at("ContractManager"); }

template <typename... Args> Bytes calldata(const std::string& signature, const Args&... args) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(digest.begin(), digest.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

Bytes createToken(const std::string& name) {
  return calldata("createNewERC20Contract(string,string,uint8,uint256)",
                  name, std::string("TOK"), uint8_t(18), uint256_t(1'000));
}

// What a transaction pays for its calldata before it runs.
uint64_t intrinsicOf(const Bytes& data) {
  uint64_t gas = kBase;
  for (const auto byte : data) gas += byte == 0 ? 4 : 16;
  return gas;
}

uint64_t creationExtra(const Bytes& data) {
  return data.size() > kCreationFreeBytes ? (data.size() - kCreationFreeBytes) * kCreationByte : 0;
}
uint64_t callExtra(const Bytes& data) {
  return data.size() > kCallFreeBytes ? (data.size() - kCallFreeBytes + 31) / 32 * kCallWord : 0;
}

// The gas a transaction really used. Older rows only have the charged gas.
template <typename Row> uint64_t usedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

struct Receipt {
  bool ok = false;
  uint64_t gas = 0;
};

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {
    state().initChain(kLegacy - 6, kEpochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
  }

  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }
  uint64_t nonce(const Address& who) { return state().getNativeNonce(who); }
  size_t contracts() { return state().getCppContracts().size(); }
  bool isToken(const Address& address) {
    const auto all = state().getCppContracts();
    return std::find(all.begin(), all.end(), std::pair<std::string, Address>("ERC20", address)) != all.end();
  }

  void block(std::vector<Bytes> txs) {
    const uint64_t next = height() + 1;
    txs.emplace_back(32, 0);
    CometBlock body{
      .height = next,
      .timeNanos = kEpochSeconds * 1'000'000'000 + next * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator),
      .txs = std::move(txs),
      .hash = Hash(uint256_t(next)).asBytes(),
      .prevHash = Hash(uint256_t(next - 1)).asBytes(),
    };
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(std::move(body)), appHash, results, updates);
    REQUIRE(height() == next);
  }

  // Empty blocks until `target` is the height of the latest block.
  void advanceTo(uint64_t target) {
    REQUIRE(height() <= target);
    while (height() < target) block({});
  }

  // One block with one transaction of the sender.
  Receipt run(const std::optional<Address>& to, const Bytes& data, uint64_t gas = kGas) {
    const uint64_t before = nonce(sender);
    const Bytes raw = TxBlock(to, sender, data, options.getChainID(), before, 0, 0, kPrice, gas, signerKey,
                              {}).rlpSerialize();
    block({raw});
    CHECK(nonce(sender) == before + 1);
    const auto row = chain.storage().getTxAdditionalData(Utils::sha3(raw));
    REQUIRE(row.has_value());
    return Receipt{row->succeeded, usedGas(*row)};
  }

  // eth_call from the sender: the gas it used, or nothing if it failed.
  std::optional<uint64_t> meter(const Address& to, const Bytes& data, uint64_t gas = kGas) {
    Gas left(gas);
    try {
      (void)state().ethCall(EncodedCallMessage(sender, to, left, uint256_t(0), data));
    } catch (const std::exception&) {
      return std::nullopt;
    }
    return gas - static_cast<uint64_t>(left);
  }

  Address ownerOf(const Address& nft, uint64_t token) {
    Gas left(kGas);
    const Bytes data = calldata("ownerOf(uint256)", uint256_t(token));
    const Bytes word = state().ethCall(EncodedCallMessage(sender, nft, left, uint256_t(0), data));
    REQUIRE(word.size() == 32);
    return Address(Bytes(word.begin() + 12, word.end()));
  }
};

void add(Bytes& code, const Bytes& more) { code.insert(code.end(), more.begin(), more.end()); }

Bytes push2(size_t value) {
  REQUIRE(value <= 0xffff);
  return Bytes{0x61, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value & 0xff)};
}
Bytes push20(const Address& address) {
  Bytes code{0x73};
  add(code, Bytes(address.begin(), address.end()));
  return code;
}

// With the success flag of a CALL on the stack: revert when it is zero.
void requireSuccess(Bytes& code) {
  add(code, push2(code.size() + 7));
  add(code, Bytes{0x57, 0x5f, 0x5f, 0xfd, 0x5b}); // JUMPI, REVERT(0, 0), JUMPDEST
}

// Init code for up to 255 bytes of runtime.
Bytes deployment(const Bytes& runtime) {
  REQUIRE(runtime.size() <= 255);
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  add(init, runtime);
  return init;
}

// Runtime: send the whole calldata to ContractManager.
Bytes creatorRuntime() {
  Bytes code{0x36, 0x5f, 0x5f, 0x37, 0x5f, 0x5f, 0x36, 0x5f, 0x5f};
  add(code, push20(manager()));
  add(code, Bytes{0x5a, 0xf1});
  requireSuccess(code);
  code.push_back(0x00);
  return code;
}

// Init code that creates `creations` native ERC20 tokens through ContractManager
// and then installs creatorRuntime(). Layout: code, runtime, token calldata.
Bytes creatorInit(size_t creations) {
  const Bytes runtime = creatorRuntime();
  const Bytes token = createToken("Token");
  const auto code = [&](size_t runtimeAt) {
    Bytes out;
    add(out, push2(token.size()));
    add(out, push2(runtimeAt + runtime.size()));
    add(out, Bytes{0x5f, 0x39}); // CODECOPY(0, token calldata)
    for (size_t i = 0; i < creations; ++i) {
      add(out, Bytes{0x5f, 0x5f});
      add(out, push2(token.size()));
      add(out, Bytes{0x5f, 0x5f});
      add(out, push20(manager()));
      add(out, Bytes{0x5a, 0xf1});
      requireSuccess(out);
    }
    add(out, push2(runtime.size()));
    add(out, push2(runtimeAt));
    add(out, Bytes{0x5f, 0x39}); // CODECOPY(0, runtime)
    add(out, push2(runtime.size()));
    add(out, Bytes{0x5f, 0xf3});
    return out;
  };
  Bytes init = code(code(0).size());
  add(init, runtime);
  add(init, token);
  return init;
}

// Runtime: call `target` with exactly the gas in the calldata word at 164 and with
// `size` bytes of input: the calldata, then zeros. The caller pays for the
// calldata only, so the price of the long input comes from the native call.
Bytes longCallRuntime(const Address& target, size_t size) {
  Bytes code{0x36, 0x5f, 0x5f, 0x37, 0x5f, 0x5f};
  add(code, push2(size));
  add(code, Bytes{0x5f, 0x5f});
  add(code, push20(target));
  add(code, Bytes{0x60, 0xa4, 0x35, 0xf1});
  requireSuccess(code);
  code.push_back(0x00);
  return code;
}

} // namespace native_prices

TEST_CASE("A native creation pays for a long name after the last legacy height",
          "[regression][native-prices]") {
  using namespace native_prices;
  Node node("creationPrice");
  const Bytes longest = createToken(std::string(2'000, 'n'));

  // Up to the last legacy height the price is flat.
  node.advanceTo(kLegacy - 1);
  const Receipt legacy = node.run(manager(), longest);
  REQUIRE(node.height() == kLegacy);
  CHECK(legacy.ok);
  CHECK(legacy.gas == kBase + kCreation);

  // 484 bytes of calldata are free and 516 are not.
  REQUIRE(createToken(std::string(256, 'n')).size() == 484);
  REQUIRE(createToken(std::string(257, 'n')).size() == 516);
  for (const size_t length : {size_t(5), size_t(256), size_t(257), size_t(2'000)}) {
    CAPTURE(length);
    const Bytes data = createToken(std::string(length, 'n'));
    const uint64_t exact = intrinsicOf(data) + kCreation + creationExtra(data);
    // One gas too little: nothing is created.
    const size_t before = node.contracts();
    CHECK_FALSE(node.run(manager(), data, exact - 1).ok);
    CHECK(node.contracts() == before);
    // With the exact price it is created and nothing is left.
    const size_t middle = node.contracts();
    const Receipt paid = node.run(manager(), data, exact);
    CHECK(paid.ok);
    CHECK(paid.gas == exact);
    CHECK(node.contracts() == middle + 1);
    // More gas does not change the price.
    CHECK(node.run(manager(), data).gas == exact);
  }
}

TEST_CASE("A native call pays for long calldata after the last legacy height",
          "[regression][native-prices]") {
  using namespace native_prices;
  Node node("callPrice");
  const Address nft = generateContractAddress(uint64_t(0), sender);
  const Address caller = generateContractAddress(uint64_t(1), sender);
  // safeTransferFrom of token 0 with `bytes` bytes for the receiver.
  const auto transfer = [](size_t bytes) {
    return calldata("safeTransferFrom(address,address,uint256,bytes)", sender, receiver, uint256_t(0),
                    Bytes(bytes, 0x01));
  };
  const Bytes longest = transfer(4'000);
  REQUIRE(longest.size() == 4'164);

  REQUIRE(node.run(manager(), calldata("createNewERC721TestContract(string,string,uint64)",
                                       std::string("Art"), std::string("ART"), uint64_t(10))).ok);
  REQUIRE(node.run(std::nullopt, deployment(longCallRuntime(nft, longest.size()))).ok);
  REQUIRE(node.run(nft, calldata("mint(address)", sender)).ok);
  REQUIRE(node.run(nft, calldata("setApprovalForAll(address,bool)", caller, true)).ok);
  REQUIRE(node.ownerOf(nft, 0) == sender);

  // Up to the last legacy height the price is flat.
  node.advanceTo(kLegacy);
  CHECK(node.meter(nft, longest) == kBase + kCall);

  node.advanceTo(kLegacy + 1);
  REQUIRE(transfer(832).size() == 996);
  REQUIRE(transfer(864).size() == 1'028);
  for (const size_t bytes : {size_t(0), size_t(832), size_t(864), size_t(4'000)}) {
    CAPTURE(bytes);
    const Bytes data = transfer(bytes);
    const uint64_t exact = kBase + kCall + callExtra(data);
    CHECK(node.meter(nft, data) == exact);
    CHECK(node.meter(nft, data, exact) == exact);
    CHECK_FALSE(node.meter(nft, data, exact - 1).has_value());
  }

  // The same call from an EVM contract inside a transaction.
  const auto forwarded = [&](uint64_t gas) {
    Bytes data(longest.begin(), longest.begin() + 164);
    add(data, Hash(uint256_t(gas)).asBytes());
    return data;
  };
  const uint64_t exact = kCall + callExtra(longest);
  REQUIRE(exact == 1'297);
  CHECK_FALSE(node.run(caller, forwarded(exact - 1)).ok);
  CHECK(node.ownerOf(nft, 0) == sender);
  CHECK(node.run(caller, forwarded(exact)).ok);
  CHECK(node.ownerOf(nft, 0) == receiver);
}

TEST_CASE("A contract that created a token in its constructor can create another one",
          "[regression][native-prices][constructor-creation]") {
  using namespace native_prices;
  Node node("constructorCreation");

  // Up to the last legacy height the nonce stays, so the address is used up.
  node.advanceTo(kLegacy - 3);
  const Address old = generateContractAddress(node.nonce(sender), sender);
  CHECK(node.run(std::nullopt, creatorInit(1)).ok);
  CHECK(node.isToken(generateContractAddress(uint64_t(1), old)));
  CHECK(node.nonce(old) == 1);
  CHECK_FALSE(node.run(old, createToken("Later")).ok);
  CHECK_FALSE(node.run(std::nullopt, creatorInit(2)).ok);
  REQUIRE(node.height() == kLegacy);

  // One token in the constructor, and two more later.
  const Address one = generateContractAddress(node.nonce(sender), sender);
  CHECK(node.run(std::nullopt, creatorInit(1)).ok);
  CHECK(node.isToken(generateContractAddress(uint64_t(1), one)));
  CHECK(node.nonce(one) == 2);
  CHECK(node.run(one, createToken("Later")).ok);
  CHECK(node.isToken(generateContractAddress(uint64_t(2), one)));
  CHECK(node.run(one, createToken("Last")).ok);
  CHECK(node.isToken(generateContractAddress(uint64_t(3), one)));
  CHECK(node.nonce(one) == 4);

  // Two tokens in one constructor.
  const Address two = generateContractAddress(node.nonce(sender), sender);
  CHECK(node.run(std::nullopt, creatorInit(2)).ok);
  CHECK(node.isToken(generateContractAddress(uint64_t(1), two)));
  CHECK(node.isToken(generateContractAddress(uint64_t(2), two)));
  CHECK(node.nonce(two) == 3);

  // The sender's own creations still use the transaction nonce once.
  const Address direct = generateContractAddress(node.nonce(sender), sender);
  CHECK(node.run(manager(), createToken("Direct")).ok);
  CHECK(node.isToken(direct));
}
