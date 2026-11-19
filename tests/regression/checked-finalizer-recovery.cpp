#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "core/blockchain.h"
#include "core/feeprofile.h"
#include "utils/finalizedblock.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <memory>
#include <vector>

namespace {

const PrivKey signerKey(Hash(uint256_t(4)));
const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address recipient(Hex::toBytes("0xac00000000000000000000000000000000000001"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address proposer(Comet::getCometAddressFromPubKey(validator));

Options indexedOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
    base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
    IndexingMode::RPC, base.getCometBFT());
}

Bytes calldata(const std::string& signature, const Bytes& arguments) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(data, arguments);
  return data;
}

std::shared_ptr<TxBlock> signedCall(const Options& options, const Address& to,
                                    uint64_t nonce, const Bytes& data) {
  const TxBlock tx(to, signer, data, options.getChainID(), nonce, 0, 0,
                   FeeProfile::price, 1'000'000, signerKey, {});
  return std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID());
}

FinalizedBlock block(uint64_t height, std::vector<std::shared_ptr<TxBlock>> txs) {
  return FinalizedBlock(Address(proposer), Hash(uint256_t(height - 1)), Hash{},
    1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
}

std::vector<uint64_t> apply(Blockchain& chain, const FinalizedBlock& finalized) {
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  std::vector<CometValidatorUpdate> updates;
  chain.state().processBlock(finalized, succeeded, gas, updates);
  REQUIRE(succeeded.size() == finalized.getTxs().size());
  REQUIRE(std::all_of(succeeded.begin(), succeeded.end(), [](bool success) { return success; }));
  REQUIRE(gas.size() == succeeded.size());
  return gas;
}

} // namespace

TEST_CASE("Reopening and replaying a committed snapshot preserves event identity and ordering",
          "[checked-finalizer-event-replay]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerReplay");
  const auto options = indexedOptions(root);
  const auto token = generateContractAddress(uint64_t(0), signer);
  const auto createToken = calldata("createNewERC20Contract(string,string,uint8,uint256)",
    ABI::Encoder::encodeData(std::string("Replay fixture"), std::string("RPL"), uint8_t(18), uint256_t(100)));
  const auto transfer = calldata("transfer(address,uint256)",
    ABI::Encoder::encodeData(recipient, uint256_t(7)));
  const auto first = signedCall(options, token, 1, transfer);
  const auto second = signedCall(options, token, 2, transfer);
  const auto transfers = block(2, {first, second});
  EventsDB::Filters filters;
  filters.blockHash = transfers.getHash();
  const auto prior = root + "/before-transfers";
  const auto committed = root + "/after-transfers";
  std::vector<uint64_t> originalGas;
  std::vector<Event> originalEvents;

  {
    Blockchain uninterrupted(options, "checked-finalizer-original");
    uninterrupted.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    uninterrupted.state().setBalance(signer, uint256_t("1000000000000000000000"));
    const auto deployment = signedCall(options, ProtocolContractAddresses.at("ContractManager"), 0, createToken);
    apply(uninterrupted, block(1, {deployment}));
    uninterrupted.state().saveSnapshot(prior);

    originalGas = apply(uninterrupted, transfers);
    originalEvents = uninterrupted.storage().events().getEvents(filters, 10);
    REQUIRE(originalEvents.size() == 2);
    CHECK(originalEvents[0].getTxHash() == first->hash());
    CHECK(originalEvents[1].getTxHash() == second->hash());
    CHECK(originalEvents[0].getLogIndex() == 0);
    CHECK(originalEvents[1].getLogIndex() == 1);
    CHECK(originalEvents[0].getData() == originalEvents[1].getData());
    uninterrupted.state().saveSnapshot(committed);
  }

  Blockchain replayed(options, "checked-finalizer-reopened");
  replayed.state().loadSnapshot(prior, false);
  CHECK(apply(replayed, transfers) == originalGas);
  const auto replayedEvents = replayed.storage().events().getEvents(filters, 10);
  CHECK(replayedEvents.size() == originalEvents.size());
  CHECK(std::equal(originalEvents.begin(), originalEvents.end(), replayedEvents.begin(), replayedEvents.end(),
    [](const Event& a, const Event& b) { return a.serializeToJson() == b.serializeToJson(); }));

  const auto replayedImage = root + "/replayed-transfers";
  replayed.state().saveSnapshot(replayedImage);
  const auto committedRows = DB(committed).getBatch(Bytes{});
  const auto replayedRows = DB(replayedImage).getBatch(Bytes{});
  CHECK(std::equal(committedRows.begin(), committedRows.end(), replayedRows.begin(), replayedRows.end(),
    [](const auto& a, const auto& b) { return a.key == b.key && a.value == b.value; }));
}
