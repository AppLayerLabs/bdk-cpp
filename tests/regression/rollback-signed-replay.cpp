#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/abi.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"

#include "../sdktestsuite.hpp"

#include <initializer_list>
#include <map>

#ifndef BUILD_TESTNET
namespace {

const PrivKey signer(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signer));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address randomContract = generateContractAddress(uint64_t(0), sender);
const Address throwA = generateContractAddress(uint64_t(1), sender);
const Address throwB = generateContractAddress(uint64_t(2), sender);
const Address throwC = generateContractAddress(uint64_t(3), sender);
constexpr uint64_t price = 2'500'000'000;

Bytes input(const std::string& signature, const Bytes& arguments = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(data, arguments);
  return data;
}

struct Call {
  Address to;
  Bytes data;
};

struct Result {
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  bool operator==(const Result&) const = default;
};

struct Replay {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Replay(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)),
      options(SDKTestSuite::getOptionsForTest(root)), chain(options, root) {}

  State& state() { return chain.state(); }

  std::unique_ptr<FinalizedBlock> block(std::initializer_list<Call> calls) {
    const uint64_t height = state().getHeight() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& call : calls) {
      const TxBlock tx(call.to, sender, call.data, options.getChainID(), nonce++,
                       0, 0, price, 2'000'000, signer, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    return std::make_unique<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  Result apply(const FinalizedBlock& block) {
    Result result;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(block, result.succeeded, result.gas, updates);
    REQUIRE(result.succeeded.size() == block.getTxs().size());
    REQUIRE(result.gas.size() == result.succeeded.size());
    return result;
  }

  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& entry : db.getBatch(Bytes{})) result.emplace(entry.key, entry.value);
  return result;
}

uint8_t storedNumber(const std::string& path, const Address& contract) {
  DB db(path, DB::OpenMode::ReadOnly);
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, contract);
  return UintConv::bytesToUint8(db.get(std::string("num_"), prefix));
}

} // namespace

TEST_CASE("Signed scalar replay crosses the historical height-ten boundary",
          "[signed-rollback-replay]") {
  Replay live("signedScalarLive");
  live.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
  live.state().setBalance(sender, uint256_t("1000000000000000000000"));
  const auto manager = ProtocolContractAddresses.at("ContractManager");
  const auto deployment = live.block({
    {manager, input("createNewRandomnessTestContract()")},
    {manager, input("createNewThrowTestAContract()")},
    {manager, input("createNewThrowTestBContract()")},
    {manager, input("createNewThrowTestCContract()")}
  });
  REQUIRE((live.apply(*deployment).succeeded == std::vector<bool>{true, true, true, true}));
  const auto beforeTen = live.snapshot("height-nine");

  const auto legacy = live.block({
    {randomContract, input("setRandom()")},
    {throwC, input("setNumC(uint8)", ABI::Encoder::encodeData(uint8_t(5)))}
  });
  const auto legacyResult = live.apply(*legacy);
  REQUIRE((legacyResult.succeeded == std::vector<bool>{true, true}));
  const auto heightTen = live.snapshot("height-ten");
  REQUIRE(storedNumber(heightTen, throwC) == 5);

  const auto activated = live.block({
    {throwA, input("setNumA(uint8,address,uint8,address,uint8)",
      ABI::Encoder::encodeData(uint8_t(1), throwB, uint8_t(2), throwC, uint8_t(3)))},
    {randomContract, input("setRandom()")},
    {throwC, input("setNumC(uint8)", ABI::Encoder::encodeData(uint8_t(9)))}
  });
  const auto activatedResult = live.apply(*activated);
  REQUIRE((activatedResult.succeeded == std::vector<bool>{false, true, true}));
  const auto heightEleven = live.snapshot("height-eleven");
  CHECK(storedNumber(heightEleven, throwA) == 0);
  CHECK(storedNumber(heightEleven, throwB) == 0);
  CHECK(storedNumber(heightEleven, throwC) == 9);

  Replay replay("signedScalarReplay");
  replay.state().loadSnapshot(beforeTen, false);
  CHECK(replay.apply(*legacy) == legacyResult);
  CHECK(rows(replay.snapshot("height-ten")) == rows(heightTen));
  CHECK(replay.apply(*activated) == activatedResult);
  CHECK(rows(replay.snapshot("height-eleven")) == rows(heightEleven));
}
#endif
