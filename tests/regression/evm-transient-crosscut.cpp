#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <map>
#include <optional>

namespace {

using SnapshotRows = std::map<Bytes, Bytes>;

SnapshotRows snapshotRows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  SnapshotRows result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

struct TransientRpcFixture {
  const std::string root = SDKTestSuite::createTestDumpPath("transientRpcCrosscut");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const PrivKey key{Hash(uint256_t(4))};
  const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Address contract = generateContractAddress(uint64_t(0), signer);
  const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
  Blockchain chain{options, root};

  TransientRpcFixture() {
    chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  }

  void deploy() {
    // Empty calldata reads slot zero. Nonempty calldata writes 11 and then
    // 42 before reading it. The program contains no persistent storage writes.
    const Bytes runtime{
      0x36, 0x15, 0x60, 0x0d, 0x57, // CALLDATASIZE; ISZERO; JUMPI(read)
      0x60, 0x0b, 0x5f, 0x5d,       // TSTORE(0, 11)
      0x60, 0x2a, 0x5f, 0x5d,       // TSTORE(0, 42)
      0x5b, 0x5f, 0x5c,             // read: JUMPDEST; TLOAD(0)
      0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3 // MSTORE(0); RETURN(0, 32)
    };
    const auto length = static_cast<uint8_t>(runtime.size());
    Bytes init{0x60, length, 0x60, 0x0a, 0x5f, 0x39, 0x60, length, 0x5f, 0xf3};
    Utils::appendBytes(init, runtime);
    TxBlock tx(std::nullopt, signer, init, options.getChainID(), 0, 0,
               FeeProfile::price, FeeProfile::price, 1'000'000, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash{}, Hash{},
      1'700'000'000'000'001ULL, 1, std::move(txs), Hash(uint256_t(1)), Hash{});
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, success, gas, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(success.front());
    REQUIRE(chain.state().getContractCode(contract) == runtime);
  }

  json request(const Bytes& data) const {
    return json{{"params", json::array({json{{"from", signer.hex(true).get()},
      {"to", contract.hex(true).get()}, {"data", Hex::fromBytes(data, true).get()}, {"gas", "0xf4240"}},
      "latest"})}};
  }

  Bytes call(const Bytes& data) {
    return Hex::toBytes(chain.eth_call(request(data)).get<std::string>());
  }
};

} // namespace

TEST_CASE("RPC calls see temporary transient writes and the next call starts empty",
          "[regression][transient-crosscut]") {
  TransientRpcFixture fixture;
  fixture.deploy();
  const auto beforePath = fixture.root + "/before";
  const auto afterPath = fixture.root + "/after";
  fixture.chain.state().saveSnapshot(beforePath);
  const auto before = snapshotRows(beforePath);
  const auto blocks = snapshotRows(fixture.root + "/blocksDb/");
  const auto inventory = fixture.chain.state().simulationInventoryForTest();
  const auto logs = fixture.chain.storage().events().getEvents({}, 100).size();

  Bytes word(32, 0);
  CHECK(fixture.call(Bytes{}) == word);
  word.back() = 42;
  CHECK(fixture.call(Bytes{1}) == word);
  const auto estimate = fixture.chain.eth_estimateGas(fixture.request(Bytes{1})).get<std::string>();
  CHECK(estimate != "0x0");
  CHECK(fixture.call(Bytes{}) == Bytes(32, 0));

  fixture.chain.state().saveSnapshot(afterPath);
  CHECK(snapshotRows(afterPath) == before);
  CHECK(snapshotRows(fixture.root + "/blocksDb/") == blocks);
  CHECK(fixture.chain.state().simulationInventoryForTest() == inventory);
  CHECK(fixture.chain.storage().events().getEvents({}, 100).size() == logs);
  CHECK(DB(afterPath, DB::OpenMode::ReadOnly).getBatch(DBPrefix::vmStorage).empty());
}
