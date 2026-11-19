#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "contract/contracthost.h"
#include "core/blockchain.h"
#include "core/feeprofile.h"
#include "evmone/evmone.h"
#include "utils/finalizedblock.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <spawn.h>
#include <sys/wait.h>
#include <vector>

extern char** environ;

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

template<class Host>
void stageTransfer(Host& host, EncodedCallMessage&& message) {
  if constexpr (requires { host.stage(std::move(message)); }) {
    host.stage(std::move(message));
  } else {
    host.execute(std::move(message));
  }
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

TEST_CASE("Abandoning a staged host aborts its provisional balance change",
          "[checked-finalizer-abort]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerAbort");
  const auto options = indexedOptions(root);
  Blockchain chain(options, "checked-finalizer-abort");
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto context = ExecutionContext::Builder().storage(slots).accounts(accounts)
    .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
    .blockNumber(1).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
    .txOrigin(signer).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(options.getChainID()))
    .txGasPrice(FeeProfile::price).build();
  context.createAccount(signer).setBalance(9);
  context.commit();

  struct Abandoned {};
  const auto abandon = [&] {
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    Gas gas(200'000);
    stageTransfer(host, EncodedCallMessage(signer, recipient, gas, uint256_t(7), Bytes{}));
    CHECK(context.getAccount(signer).getBalance() == 2);
    CHECK(context.getAccount(recipient).getBalance() == 7);
    throw Abandoned{};
  };
  CHECK_THROWS_AS(abandon(), Abandoned);
  CHECK(context.getAccount(signer).getBalance() == 9);
  CHECK_FALSE(context.accountExists(recipient));
}

TEST_CASE("A synthetic event write fault escapes through the checked block boundary",
          "[.checked-finalizer-event-fault-worker]") {
  std::set_terminate([] { std::_Exit(90); });
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerFault");
  const auto options = indexedOptions(root);
  Blockchain chain(options, "checked-finalizer-fault");
  chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
  chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  const auto token = generateContractAddress(uint64_t(0), signer);
  const auto deployment = calldata("createNewERC20Contract(string,string,uint8,uint256)",
    ABI::Encoder::encodeData(std::string("Storage fixture"), std::string("STR"), uint8_t(18), uint256_t(100)));
  apply(chain, block(1, {signedCall(options, ProtocolContractAddresses.at("ContractManager"), 0, deployment)}));

  {
    SQLite::Database faultDb(root + "/newEventsDb/events.db3", SQLite::OPEN_READWRITE);
    faultDb.exec("CREATE TRIGGER fixture_reject_second_event BEFORE INSERT ON events "
                 "WHEN NEW.tx_index = 1 BEGIN SELECT RAISE(ABORT, 'fixture event write failed'); END");
  }

  const auto transfer = calldata("transfer(address,uint256)",
    ABI::Encoder::encodeData(recipient, uint256_t(7)));
  const auto transfers = block(2, {
    signedCall(options, token, 1, transfer),
    signedCall(options, token, 2, transfer),
  });
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  std::vector<CometValidatorUpdate> updates;
  CHECK_THROWS_WITH(chain.state().processBlock(transfers, succeeded, gas, updates),
    Catch::Matchers::ContainsSubstring("fixture event write failed"));
  CHECK(succeeded.empty());
  CHECK(gas.empty());
  CHECK(chain.state().getHeight() == 1);
  CHECK_THROWS_WITH(chain.state().processBlock(transfers, succeeded, gas, updates),
    Catch::Matchers::ContainsSubstring("recover State"));
  EventsDB::Filters filters;
  filters.blockHash = transfers.getHash();
  CHECK(chain.storage().events().getEvents(filters, 10).empty());
}

TEST_CASE("Event index IO errors fail the block without terminating the process",
          "[checked-finalizer-event-fault]") {
  auto executable = std::filesystem::read_symlink("/proc/self/exe").string();
  std::string selection = "[.checked-finalizer-event-fault-worker]";
  char* args[]{executable.data(), selection.data(), nullptr};
  pid_t child = -1;
  REQUIRE(::posix_spawn(&child, executable.c_str(), nullptr, nullptr, args, environ) == 0);

  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}
