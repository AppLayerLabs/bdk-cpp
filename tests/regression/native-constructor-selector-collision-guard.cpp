#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/nativewrapper.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <memory>
#include <stdexcept>

// Test-only names independently searched with host OpenSSL KECCAK-256. These
// are registration callback types, never native deployments or profile members.
struct Collision49678 { using ConstructorArguments = std::tuple<>; };
struct Collision81219 { using ConstructorArguments = std::tuple<>; };

TEST_CASE("Distinct constructor signatures with literal colliding selectors reject without replacement",
          "[regression][native-selector-collision-guard]") {
  constexpr uint32_t selector = 0xcb625041U;
  const std::string firstName = "createNewCollision49678Contract()";
  const std::string secondName = "createNewCollision81219Contract()";
  for (const auto& name : {firstName, secondName})
    REQUIRE(UintConv::bytesToUint32(Utils::sha3(Utils::create_view_span(name)).view(0,4)) == selector);
  for (const bool reverse : {false, true}) {
    DYNAMIC_SECTION("reverse=" << reverse) {
      CreateContractFuncsType map;
      int selected = 0;
      const CreateContractFuncsType::mapped_type first =
        [&](const auto&, const auto&, auto&, const auto&, auto*) { selected = 1; };
      const CreateContractFuncsType::mapped_type second =
        [&](const auto&, const auto&, auto&, const auto&, auto*) { selected = 2; };
      if (reverse) ContractFactory::addContractFuncs<Collision81219>(first, map);
      else ContractFactory::addContractFuncs<Collision49678>(first, map);
      std::string error;
      try {
        if (reverse) ContractFactory::addContractFuncs<Collision49678>(second, map);
        else ContractFactory::addContractFuncs<Collision81219>(second, map);
      } catch (const DynamicException& exception) { error = exception.what(); }
      CHECK_FALSE(error.empty());
      CHECK(error.find(firstName) != std::string::npos);
      CHECK(error.find(secondName) != std::string::npos);
      CHECK(map.size() == 1);
      ExecutionContext::Contracts dummy;
      map.at(Functor(selector))(evmc_message{}, Address{}, dummy, 1, nullptr);
      CHECK(selected == 1);
    }
  }
}

TEST_CASE("Failed callback copying and repeated registration preserve the complete selector map",
          "[regression][native-selector-collision-guard]") {
  struct ThrowingCopy {
    bool* armed;
    explicit ThrowingCopy(bool* flag) : armed(flag) {}
    ThrowingCopy(const ThrowingCopy& other) : armed(other.armed) {
      if (*armed) throw std::runtime_error("controlled callback copy failure");
    }
    void operator()(const evmc_message&, const Address&, ExecutionContext::Contracts&,
                    const uint64_t&, ContractHost*) const {}
  };
  CreateContractFuncsType map;
  int calls = 0;
  CreateContractFuncsType::mapped_type original =
    [&](const auto&, const auto&, auto&, const auto&, auto*) { ++calls; };
  ContractFactory::addContractFuncs<ERC20Wrapper>(original, map);
  bool armed = false;
  CreateContractFuncsType::mapped_type throwing = ThrowingCopy(&armed);
  armed = true;
  CHECK_THROWS(ContractFactory::addContractFuncs<NativeWrapper>(throwing, map));
  CHECK_THROWS_AS(ContractFactory::addContractFuncs<ERC20Wrapper>(original, map), DynamicException);
  REQUIRE(map.size() == 1);
  REQUIRE(map.contains(Functor(0x97aa51a3U)));
  ExecutionContext::Contracts dummy;
  map.at(Functor(0x97aa51a3U))(evmc_message{}, Address{}, dummy, 1, nullptr);
  CHECK(calls == 1);
  CHECK_FALSE(map.contains(Functor(0xb296fad4U)));
}

TEST_CASE("Historical literal creation calldata deploys distinct native types and survives snapshot load",
          "[regression][native-selector-collision-guard]") {
  const std::string root = SDKTestSuite::createTestDumpPath("nativeSelectorDeployment");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  const PrivKey key = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  chain.state().initChain(9, 1'700'000'000ULL, {{validator, 10}});
  chain.state().setBalance(sender, uint256_t(1'000'000'000'000'000'000ULL));
  const auto initial = chain.state().getCppContracts();
  const auto apply = [&](const Bytes& input, uint64_t nonce, uint64_t height, bool expected) {
    TxBlock tx(ProtocolContractAddresses.at("ContractManager"), sender, input,
      options.getChainID(), uint256_t(nonce), uint256_t(0), uint256_t(0), uint256_t(2'500'000'000ULL),
      uint256_t(1'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash{}, Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash{}, Hash{});
    std::vector<bool> success; std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, success, used, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(bool(success.front()) == expected);
    REQUIRE(used.size() == 1);
    CHECK(used.front() > 0);
    CHECK(chain.state().getNativeNonce(sender) == nonce + 1);
  };
  apply(Bytes{0xff,0xff,0xff,0xff}, 0, 10, false);
  REQUIRE(chain.state().getCppContracts() == initial);
  apply(Bytes{0x97,0xaa,0x51,0xa3}, 1, 11, true);
  const auto first = generateContractAddress(uint64_t(1), sender);
  Bytes input{0xb2,0x96,0xfa,0xd4};
  Utils::appendBytes(input, ABI::Encoder::encodeData(std::string("Historical Native"), std::string("HN"), uint8_t(18)));
  apply(input, 2, 12, true);
  const auto second = generateContractAddress(uint64_t(2), sender);
  const auto deployed = chain.state().getCppContracts();
  CHECK(std::find(deployed.begin(), deployed.end(), std::make_pair(std::string("ERC20Wrapper"), first)) != deployed.end());
  CHECK(std::find(deployed.begin(), deployed.end(), std::make_pair(std::string("NativeWrapper"), second)) != deployed.end());
  CHECK(chain.state().getNativeNonce(first) == 1);
  CHECK(chain.state().getNativeNonce(second) == 1);
  const std::string image = root + "/native-selector-snapshot";
  chain.state().saveSnapshot(image);
  const std::string restoreRoot = SDKTestSuite::createTestDumpPath("nativeSelectorRestored");
  Blockchain restored(SDKTestSuite::getOptionsForTest(restoreRoot), restoreRoot);
  restored.state().loadSnapshot(image, false);
  CHECK(restored.state().getCppContracts() == deployed);
  CHECK(restored.state().getNativeNonce(sender) == 3);
}
