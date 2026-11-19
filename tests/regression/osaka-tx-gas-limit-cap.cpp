#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "contract/abi.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/finalizedblock.h"

namespace {

constexpr uint64_t cap = 16'777'216;
constexpr uint64_t epochSeconds = 1'700'000'000;
const PrivKey signerKey(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const uint256_t openingBalance("1000000000000000000000");

Bytes calldata(const std::string& signature, const Bytes& args) {
  const auto selector = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes bytes(selector.begin(), selector.begin() + 4);
  Utils::appendBytes(bytes, args);
  return bytes;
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

void finalize(Blockchain& chain, const CometBlock& block, std::vector<CometExecTxResult>& results) {
  Bytes appHash;
  std::vector<CometValidatorUpdate> updates;
  chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
}

struct Fixture {
  std::string root = SDKTestSuite::createTestDumpPath("osakaTxGasLimit");
  Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain{options, root};
  const Address token = generateContractAddress(uint64_t(0), sender);
  const Address evm = generateContractAddress(uint64_t(1), sender);

  explicit Fixture(uint64_t height) {
    chain.state().initChain(height - 1, epochSeconds, {{validator, 10}});
    chain.state().setBalance(sender, openingBalance);
    const auto tokenArgs = ABI::Encoder::encodeData(
      std::string("Cap fixture"), std::string("CAP"), uint8_t(18), uint256_t(100));
    const auto createToken = calldata("createNewERC20Contract(string,string,uint8,uint256)", tokenArgs);
    const Bytes deployStop{0x5f, 0x5f, 0x53, 0x60, 0x01, 0x5f, 0xf3};
    const auto deploy = blockAt(height, {
      sign(ProtocolContractAddresses.at("ContractManager"), createToken, 0, 1'000'000),
      sign(std::nullopt, deployStop, 1, 1'000'000),
    });
    std::vector<CometExecTxResult> results;
    finalize(chain, deploy, results);
    REQUIRE(results.size() == 3);
    REQUIRE(results[0].code == 0);
    REQUIRE(results[1].code == 0);
    REQUIRE(chain.state().getContractCode(evm) == Bytes{0});
    REQUIRE_FALSE(chain.state().getContractCode(token).empty());
  }

  Bytes sign(std::optional<Address> to, const Bytes& data, uint64_t nonce, uint64_t gas) const {
    return TxBlock(to, sender, data, options.getChainID(), nonce, 0, 0, FeeProfile::price,
                   gas, signerKey, {}).rlpSerialize();
  }

  Bytes call(bool native, uint64_t gas) const {
    const Address recipient(Hex::toBytes("0xac00000000000000000000000000000000000001"));
    const Bytes data = native
      ? calldata("transfer(address,uint256)", ABI::Encoder::encodeData(recipient, uint256_t(7)))
      : Bytes{};
    return sign(native ? token : evm, data, 2, gas);
  }
};

} // namespace

TEST_CASE("Osaka transaction gas cap governs signed admission and replay at height 11",
          "[osaka-tx-gas-limit-cap]") {
  const auto height = GENERATE(uint64_t(10), uint64_t(11));
  const bool native = GENERATE(false, true);
  const auto gas = GENERATE(cap, cap + 1);
  DYNAMIC_SECTION("height " << height << " native " << native << " gas " << gas) {
    Fixture fixture(height - 1);
    auto& chain = fixture.chain;
    auto& state = chain.state();
    const auto raw = fixture.call(native, gas);
    const auto body = blockAt(height, {raw});
    const auto txHash = Utils::sha3(raw);
    const auto balance = state.getNativeBalance(sender);
    const bool expected = height == 10 || gas == cap;

    int64_t gasWanted = 0;
    bool accepted = false;
    chain.checkTx(raw, false, gasWanted, accepted);
    CHECK(accepted == expected);
    CHECK((chain.getUnconfirmedTx(txHash) != nullptr) == expected);
    if (expected) CHECK(gasWanted == static_cast<int64_t>(gas));
    CHECK(state.validateTransaction(TxBlock(raw, fixture.options.getChainID()), false) == expected);

    auto prepare = body;
    prepare.txs.pop_back();
    if (!expected) prepare.txs.push_back(fixture.call(native, cap));
    bool noChange = true;
    std::vector<size_t> txIds;
    std::vector<Bytes> injected;
    chain.buildBlockProposal(1'000'000, prepare, noChange, txIds, injected);
    CHECK_FALSE(noChange);
    CHECK(txIds == std::vector<size_t>{expected ? size_t(0) : size_t(1)});
    REQUIRE(injected.size() == 1);
    CHECK(injected.front().size() == 32);
    accepted = false;
    chain.validateBlockProposal(body, accepted);
    CHECK(accepted == expected);

    SECTION("finalize callback") {
      std::vector<CometExecTxResult> results;
      if (expected) {
        REQUIRE_NOTHROW(finalize(chain, body, results));
        REQUIRE(results.size() == 2);
        CHECK(results[0].code == 0);
        CHECK(results[0].gasWanted == static_cast<int64_t>(gas));
      } else {
        CHECK_THROWS_WITH(finalize(chain, body, results),
          Catch::Matchers::ContainsSubstring("Osaka transaction gas limit"));
        CHECK(results.empty());
      }
    }

    SECTION("direct replay") {
      const auto finalized = FinalizedBlock::fromCometBlock(body, fixture.options.getChainID());
      std::vector<bool> succeeded;
      std::vector<uint64_t> gasUsed;
      std::vector<CometValidatorUpdate> updates;
      if (expected) {
        REQUIRE_NOTHROW(state.processBlock(finalized, succeeded, gasUsed, updates));
        CHECK(succeeded == std::vector<bool>{true});
      } else {
        CHECK_THROWS_WITH(state.processBlock(finalized, succeeded, gasUsed, updates),
          Catch::Matchers::ContainsSubstring("Osaka transaction gas limit"));
        CHECK(succeeded.empty());
        CHECK(gasUsed.empty());
      }
    }

    CHECK(state.getHeight() == (expected ? height : height - 1));
    CHECK(state.getNativeNonce(sender) == (expected ? 3 : 2));
    if (!expected) {
      CHECK(state.getNativeBalance(sender) == balance);
      CHECK_FALSE(chain.storage().getTxAdditionalData(txHash).has_value());
    }
  }
}

TEST_CASE("CheckTx recheck drops a legacy-sized pending type-2 transaction at Osaka activation",
          "[osaka-tx-gas-limit-cap]") {
  Fixture fixture(9);
  auto& chain = fixture.chain;
  const auto raw = fixture.call(GENERATE(false, true), cap + 1);
  const Hash hash = Utils::sha3(raw);
  int64_t gasWanted = 0;
  bool accepted = false;
  chain.checkTx(raw, false, gasWanted, accepted);
  REQUIRE(accepted);
  REQUIRE(chain.getUnconfirmedTx(hash) != nullptr);

  std::vector<CometExecTxResult> results;
  REQUIRE_NOTHROW(finalize(chain, blockAt(10, {}), results));
  chain.checkTx(raw, true, gasWanted, accepted);
  CHECK_FALSE(accepted);
  CHECK(chain.getUnconfirmedTx(hash) == nullptr);
  chain.checkTx(fixture.call(false, cap), false, gasWanted, accepted);
  CHECK(accepted);
}

TEST_CASE("Proposal selection and validation apply the same explicit height",
          "[osaka-tx-gas-limit-cap][osaka-proposal-height]") {
  Fixture fixture(10);
  auto& chain = fixture.chain;
  const auto raw = fixture.call(GENERATE(false, true), cap + 1);
  REQUIRE(chain.state().getHeight() == 10);
  // The pending height is Osaka. Both proposal paths use the supplied legacy
  // height, or fall back to the pending height when the caller omits it.
  const auto height = GENERATE(uint64_t{10}, uint64_t{0});
  const bool expected = height == 10;
  auto decision = blockAt(10, {raw});
  decision.height = height;
  auto prepare = decision;
  prepare.txs.pop_back();
  bool noChange = true;
  std::vector<size_t> selected;
  std::vector<Bytes> injected;
  chain.buildBlockProposal(1'000'000, prepare, noChange, selected, injected);
  CHECK(selected == (expected ? std::vector<size_t>{0} : std::vector<size_t>{}));
  bool accepted = false;
  chain.validateBlockProposal(decision, accepted);
  CHECK(accepted == expected);
}
