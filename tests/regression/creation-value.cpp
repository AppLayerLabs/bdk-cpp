// SPDX-License-Identifier: MIT
//
// Coins attached
// to the creation of a native contract through ContractManager.
//
// The dispatcher moves the coins to ContractManager before the creation runs,
// and the new contract never receives them. Up to the last legacy height the
// creation succeeds and the coins stay there for good (pinned here). After it
// the call fails and the sender keeps the coins.
//
// Blocks: L-1 deploys the fixtures, L is the last legacy height, L+1 the first
// activated height.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/activation.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/standards/erc20.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"

#include "../sdktestsuite.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#ifndef BUILD_TESTNET

// A native contract that accepts coins, creates an ERC20 and pays out.
class CreationValueProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  CreationValueProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("CreationValueProbe", self, creator, chain) { registerContractFunctions(); }
  CreationValueProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    registerContractFunctions();
  }

  void spawn() {
    callCreateContract<ERC20>(std::string("Spawned"), std::string("SPW"), uint8_t(18), uint256_t(1000));
  }
  void pay(const Address& to, const uint256_t& amount) { sendTokens(to, amount); }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<CreationValueProbe>(
        std::vector<std::string>{},
        std::make_tuple("spawn", &CreationValueProbe::spawn, FunctionTypes::Payable,
                        std::vector<std::string>{}),
        std::make_tuple("pay", &CreationValueProbe::pay, FunctionTypes::NonPayable,
                        std::vector<std::string>{"to", "amount"}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("spawn", &CreationValueProbe::spawn, FunctionTypes::Payable, this),
      std::make_tuple("pay", &CreationValueProbe::pay, FunctionTypes::NonPayable, this));
  }
};

namespace creation_value {

constexpr uint64_t kLegacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t kPrice = 2'500'000'000;
constexpr uint64_t kGas = 5'000'000;
const std::string kRejected = "ContractManager: Value transfer to contract creation is not allowed";

const PrivKey signingKey(Hash(uint256_t(0x5045)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const Address forwarder = generateContractAddress(uint64_t(0), sender);
const Address probe = generateContractAddress(uint64_t(1), sender);
const Address factory = generateContractAddress(uint64_t(2), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Address manager() { return ProtocolContractAddresses.at("ContractManager"); }

template <typename... Args> Bytes call(const std::string& signature, const Args&... args) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  if constexpr (sizeof...(Args) > 0) Utils::appendBytes(data, ABI::Encoder::encodeData(args...));
  return data;
}

Bytes createToken() {
  return call("createNewERC20Contract(string,string,uint8,uint256)",
              std::string("Token"), std::string("TOK"), uint8_t(18), uint256_t(1000));
}

// Sends its calldata and its value on to ContractManager. When that fails it
// reverts with the same return data.
Bytes forwarderInit() {
  Bytes runtime{0x36, 0x5f, 0x5f, 0x37, 0x5f, 0x5f, 0x36, 0x5f, 0x34, 0x73};
  const Address to = manager();
  runtime.insert(runtime.end(), to.begin(), to.end());
  for (const uint8_t byte : {0x5a, 0xf1, 0x60, 0x2a, 0x57, 0x3d, 0x5f, 0x5f, 0x3e, 0x3d, 0x5f, 0xfd, 0x5b, 0x00}) {
    runtime.push_back(byte);
  }
  const auto length = static_cast<uint8_t>(runtime.size());
  REQUIRE(runtime.at(0x2a) == 0x5b);
  Bytes init{0x60, length, 0x60, 0x0a, 0x5f, 0x39, 0x60, length, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

struct Signed {
  std::optional<Address> to;
  Bytes data;
  uint64_t value = 0;
};

struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }
  uint256_t balance(const Address& who) { return state().getNativeBalance(who); }
  size_t contracts() { return state().getCppContracts().size(); }

  // Applies one signed block with one transaction. Checks the sender's nonce,
  // its fee and whether it kept the value. Returns whether it succeeded.
  bool apply(const Signed& item) {
    const uint64_t height = state().getHeight() + 1;
    const uint64_t nonce = state().getNativeNonce(sender);
    const uint256_t before = balance(sender);
    const TxBlock tx(item.to, sender, item.data, options.getChainID(), nonce, item.value, 0, kPrice, kGas,
                     signingKey, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    const FinalizedBlock block(
      Address(Comet::getCometAddressFromPubKey(validator)), Hash(uint256_t(height - 1)), Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, succeeded, gas, updates);
    REQUIRE(succeeded.size() == 1);
    CHECK(state().getNativeNonce(sender) == nonce + 1);
    CHECK(balance(sender) == before - uint256_t(gas.at(0)) * kPrice - (succeeded[0] ? item.value : 0));
    return succeeded[0];
  }

  // The error of an eth_call or a gas estimate, or nullopt.
  std::optional<std::string> simulate(const Address& from, const Signed& item, bool estimate) {
    Gas gas(kGas);
    EncodedCallMessage message(from, *item.to, gas, uint256_t(item.value), item.data);
    int64_t estimated = 0;
    try {
      if (estimate) {
        estimated = state().estimateGas(message);
      } else {
        state().ethCall(message);
      }
    } catch (const VMExecutionError& error) {
      return std::string(error.message());
    }
    if (estimate) CHECK(estimated > 21'000);
    return std::nullopt;
  }
};

void install() {
  CreationValueProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "CreationValueProbe",
    &CreationValueProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<CreationValueProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<CreationValueProbe>(address, db);
    }
  });
}

// Three setup blocks end at `height - 1`, so that the next block is `height`.
void setUp(Node& node, uint64_t height) {
  node.state().initChain(height - 4, 1'700'000'000ULL, {{validator, 10}});
  node.state().setBalance(sender, uint256_t("1000000000000000000000"));
  REQUIRE(node.apply({std::nullopt, forwarderInit()}));
  REQUIRE(node.apply({manager(), call("createNewCreationValueProbeContract()")}));
  REQUIRE(node.apply({manager(), call("createNewDEXV2FactoryContract(address)", sender)}));
  REQUIRE(node.state().getHeight() == height - 1);
}

} // namespace creation_value

TEST_CASE("A native creation with coins succeeds at the last legacy height and fails after it",
          "[regression][creation-value]") {
  using namespace creation_value;
  install();
  const bool active = GENERATE(false, true);
  const bool throughEvm = GENERATE(false, true);
  CAPTURE(active, throughEvm);
  Node node("creationValue");
  setUp(node, active ? kLegacy + 1 : kLegacy);
  const Address target = throughEvm ? forwarder : manager();
  const uint256_t managerBefore = node.balance(manager());
  const size_t contractsBefore = node.contracts();

  CHECK(node.apply({target, createToken(), 5}) == !active);
  CHECK(node.contracts() == contractsBefore + (active ? 0 : 1));
  // Legacy: the coins are stuck in ContractManager. Activated: they never left.
  CHECK(node.balance(manager()) == managerBefore + (active ? 0 : 5));
  CHECK(node.balance(forwarder) == 0);

  // Without coins the same creation works at every height.
  CHECK(node.apply({target, createToken()}));
  CHECK(node.contracts() == contractsBefore + (active ? 1 : 2));
}

TEST_CASE("eth_call and estimateGas report the rejection of a native creation with coins",
          "[regression][creation-value]") {
  using namespace creation_value;
  install();
  Node node("creationValueRpc");
  setUp(node, kLegacy);
  REQUIRE(node.apply({probe, call("spawn()"), 9})); // The probe now owns coins.
  REQUIRE(node.state().getHeight() == kLegacy);
  // eth_call runs at the height of the latest block. estimateGas uses the rules
  // of the next block, so at the last legacy height an estimate already
  // sees the rejection, on every route.
  for (const bool active : {false, true}) {
    if (active) REQUIRE(node.apply({forwarder, createToken()}));
    REQUIRE((node.state().getHeight() > kLegacy) == active);
    const size_t contracts = node.contracts();
    // From an account, through an EVM contract, and in the name of a native contract.
    const std::vector<std::pair<Address, Address>> routes{
      {sender, manager()}, {sender, forwarder}, {probe, manager()}};
    for (const bool estimate : {false, true}) {
      for (const auto& [from, to] : routes) {
        CAPTURE(active, estimate, from.hex().get(), to.hex().get());
        const auto error = node.simulate(from, {to, createToken(), 1}, estimate);
        CHECK(error.has_value() == (active || estimate));
        if ((active || estimate) && to == manager()) {
          CHECK_THAT(error.value_or(""), Catch::Matchers::ContainsSubstring(kRejected));
        }
        CHECK_FALSE(node.simulate(from, {to, createToken()}, estimate).has_value());
      }
    }
    CHECK(node.contracts() == contracts);
  }
}

TEST_CASE("Creations made by native contracts send no coins and keep working",
          "[regression][creation-value]") {
  using namespace creation_value;
  install();
  const bool active = GENERATE(false, true);
  CAPTURE(active);
  Node node("creationValueNative");
  setUp(node, active ? kLegacy + 1 : kLegacy);
  const uint256_t managerBefore = node.balance(manager());
  const size_t contractsBefore = node.contracts();

  // The coins of the outer call stay with the native contract that received
  // them; its creation carries none.
  CHECK(node.apply({probe, call("spawn()"), 7}));
  CHECK(node.balance(probe) == 7);
  // The DEX factory creates its pair in the same way.
  CHECK(node.apply({factory, call("createPair(address,address)", Address(Bytes(20, 1)), Address(Bytes(20, 2)))}));
  CHECK_FALSE(node.apply({factory, call("createPair(address,address)", Address(Bytes(20, 3)), Address(Bytes(20, 4))), 1}));
  CHECK(node.contracts() == contractsBefore + 2);
  CHECK(node.balance(manager()) == managerBefore);
}

TEST_CASE("Coins sent to ContractManager without a creation: a call fails, a native payout fails after the last legacy height",
          "[regression][creation-value]") {
  using namespace creation_value;
  install();
  const bool active = GENERATE(false, true);
  CAPTURE(active);
  Node node("creationValueOther");
  setUp(node, active ? kLegacy + 1 : kLegacy);
  const uint256_t managerBefore = node.balance(manager());
  for (const auto& target : {manager(), forwarder}) {
    CHECK_FALSE(node.apply({target, Bytes(), 5}));
    CHECK_FALSE(node.apply({target, Bytes{0x01, 0x02, 0x03}, 5}));
    CHECK_FALSE(node.apply({target, call("notAFunction()"), 5}));
    CHECK_FALSE(node.apply({target, call("getDeployedContracts()"), 5}));
  }
  CHECK(node.balance(manager()) == managerBefore);
  // A payout by a native contract is a plain transfer that does not call the
  // receiver. After the last legacy height it
  // fails, so the coins are not lost. Every call above was a block of its own,
  // so a second node makes this payout in exactly the last legacy block or the
  // block after it.
  Node payer("creationValuePayout");
  setUp(payer, active ? kLegacy : kLegacy - 1);
  const uint256_t payerManagerBefore = payer.balance(manager());
  REQUIRE(payer.apply({probe, call("spawn()"), 7}));
  const Bytes pay = call("pay(address,uint256)", manager(), uint256_t(3));
  REQUIRE(payer.state().getHeight() == (active ? kLegacy : kLegacy - 1));
  CHECK(payer.apply({probe, pay}) == !active);
  CHECK(payer.balance(manager()) == payerManagerBefore + (active ? 0 : 3));
  CHECK(payer.balance(probe) == (active ? 7 : 4));
  if (active) {
    for (const bool estimate : {false, true}) {
      const auto error = payer.simulate(sender, {probe, pay}, estimate);
      CHECK_THAT(error.value_or(""), Catch::Matchers::ContainsSubstring("Value transfer to the ContractManager is not allowed"));
    }
  }
  // A payout of nothing and one to another native contract still work.
  CHECK(payer.apply({probe, call("pay(address,uint256)", manager(), uint256_t(0))}));
  const uint256_t factoryBefore = payer.balance(factory);
  CHECK(payer.apply({probe, call("pay(address,uint256)", factory, uint256_t(2))}));
  CHECK(payer.balance(factory) == factoryBefore + 2);
}

#endif // BUILD_TESTNET
