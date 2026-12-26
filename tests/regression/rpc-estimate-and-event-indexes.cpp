#include "libs/catch2/catch_amalgamated.hpp"
#include "core/blockchain.h"
#include "bytes/hex.h"
#include "utils/eventsdb.h"
#include "contract/contracthost.h"
#include "contract/evmcontractexecutor.h"
#include "evmone/evmone.h"
#include <memory>
#include "../sdktestsuite.hpp"

TEST_CASE("Direct and append event indexes persist through abandoned writes and normal RPC",
          "[regression][rpc-estimate-and-event-indexes]") {
  const std::string root = SDKTestSuite::createTestDumpPath("rpcEventIndexes");
  const auto options = SDKTestSuite::getOptionsForTest(root);
  const Hash blockHash(uint256_t(0x71));
  const Address address = bytes::hex("0x42000000000000000000000000000000000000f1");
  auto event = [&](uint64_t tx) {
    return Event(999, Hash(uint256_t(tx + 1)), tx, blockHash, 7, address,
                 Bytes{static_cast<Byte>(tx)}, {}, false);
  };
  json expected;
  {
    Blockchain chain(options, root);
    EventsDB& events = chain.storage().events();
    events.putEvent(event(0));
    events.putEvent(event(1));
    events.appendEvents({event(2), event(3)});
    {
      EventsDB::BlockWriter abandoned(events, 7);
      abandoned.putEvent(event(9));
    }
    events.putEvent(event(4));
    const auto rows = events.getEvents({.fromBlock = 7, .toBlock = 7}, 20);
    REQUIRE(rows.size() == 5);
    for (size_t i = 0; i < rows.size(); ++i) {
      CHECK(rows[i].getLogIndex() == i);
      CHECK(rows[i].getTxIndex() == i);
      CHECK(rows[i].getData() == Bytes{static_cast<Byte>(i)});
    }
    const json request{{"method", "eth_getLogs"},
      {"params", json::array({json{{"fromBlock", "0x7"}, {"toBlock", "0x7"}}})}};
    expected = chain.eth_getLogs(request);
    REQUIRE(expected.is_array());
    REQUIRE(expected.size() == 5);
    for (size_t i = 0; i < rows.size(); ++i) CHECK(expected.at(i) == rows[i].serializeForRPC());
  }
  Blockchain replay(options, root);
  const json request{{"method", "eth_getLogs"},
    {"params", json::array({json{{"fromBlock", "0x7"}, {"toBlock", "0x7"}}})}};
  CHECK(replay.eth_getLogs(request) == expected);
  const auto rows = replay.storage().events().getEvents({.fromBlock = 7, .toBlock = 7}, 20);
  REQUIRE(rows.size() == 5);
  for (size_t i = 0; i < rows.size(); ++i) CHECK(rows[i].getLogIndex() == i);
}

namespace TEstimateFallback {
Address address(uint8_t last) { Bytes data(20, 0); data[0] = 0xe3; data.back() = last; return Address(data); }
const Address sender = address(1), two = address(2), reverting = address(3), one = address(4);
Bytes emitter(std::initializer_list<uint8_t> topics, bool revert) {
  Bytes code{0x60,0xaa,0x5f,0x53};
  for (const auto topic : topics) code.insert(code.end(), {0x60,topic,0x60,0x01,0x5f,0xa1});
  if (revert) code.insert(code.end(), {0x5f,0x5f,0xfd}); else code.push_back(0x00);
  return code;
}
enum class Kind { Success, Failure, Discard };
struct Step { Address to; Kind kind; };
// Success, a reverted transaction that logged before reverting, a discarded
// simulation that logs, then another success.
const std::vector<Step> steps{{two, Kind::Success}, {reverting, Kind::Failure}, {two, Kind::Discard}, {one, Kind::Success}};
struct Env {
  const std::string root = SDKTestSuite::createTestDumpPath("finalizeFallback");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain{options, root};
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts codes;
  ExecutionContext context(int64_t block, const Hash& blockHash, uint64_t txIndex) {
    return ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(codes)
      .blockGasLimit(1'000'000).blockNumber(block).blockTimestamp(1'700'000'000'000'000ULL).txIndex(txIndex)
      .blockCoinbase(Address{}).txOrigin(sender).blockHash(blockHash)
      .txHash(Hash(uint256_t(uint64_t(block) * 100 + txIndex + 1)))
      .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  }
  void install(ExecutionContext& ctx, const Address& at, const Bytes& code) {
    auto account = ctx.createAccount(at); account.setNonce(1); account.setContractType(ContractType::EVM);
    const auto hash = Utils::sha3(code); account.setCode(ctx.checkEVMContract(hash, code), hash);
    ctx.commit();
  }
  Env() {
    REQUIRE(vm);
    REQUIRE(chain.storage().getIndexingMode() != IndexingMode::DISABLED);
    ExecutionContext ctx = context(1, Hash{}, 0);
    auto account = ctx.createAccount(sender); account.setNonce(1); account.setBalance(1'000'000);
    ctx.commit();
    install(ctx, two, emitter({1, 2}, false));
    install(ctx, reverting, emitter({3}, true));
    install(ctx, one, emitter({4}, false));
  }
  // Production processTransaction shape: stage, then finalize with the block
  // writer, or (with nullptr) the no-BlockWriter appendEvents fallback.
  void run(int64_t block, const Hash& blockHash, EventsDB::BlockWriter* writer) {
    for (uint64_t i = 0; i < steps.size(); ++i) {
      CAPTURE(block, i);
      ExecutionContext ctx = context(block, blockHash, i);
      Gas gas(500'000);
      const Bytes input;
      EncodedCallMessage message(sender, steps[i].to, gas, uint256_t(0), input);
      if (steps[i].kind == Kind::Discard) {
        ContractHost host(vm.get(), chain.storage(), Hash{}, ctx, ContractHost::ExecutionMode::Simulation);
        CHECK_NOTHROW(host.simulate(message));
        host.finalize(ContractHost::Outcome::DiscardSimulation, writer);
        continue;
      }
      ContractHost host(vm.get(), chain.storage(), Hash{}, ctx);
      auto outcome = ContractHost::Outcome::Success;
      try { host.stage(message); } catch (const std::exception&) { outcome = ContractHost::Outcome::Failure; }
      CHECK((outcome == ContractHost::Outcome::Failure) == (steps[i].kind == Kind::Failure));
      host.finalize(outcome, writer);
    }
  }
};
json logsRequest(int64_t height) {
  const auto tag = Hex::fromBytes(Utils::uintToBytes(uint64_t(height)), true).forRPC();
  return json{{"method", "eth_getLogs"}, {"params", json::array({json{{"fromBlock", tag}, {"toBlock", tag}}})}};
}
std::vector<uint64_t> receiptIndexes(const EventsDB& events, const Hash& blockHash, int64_t txIndex) {
  std::vector<uint64_t> indexes;
  events.visitBlockEvents(blockHash, txIndex, [&](Event&& event) { indexes.push_back(event.getLogIndex()); });
  return indexes;
}
}

TEST_CASE("No-BlockWriter finalize fallback matches the block writer across failed and discarded transactions",
          "[regression][rpc-estimate-events]") {
  using namespace TEstimateFallback;
  constexpr int64_t fallbackBlock = 31, writerBlock = 32;
  const Hash fallbackHash(uint256_t(0x31)), writerHash(uint256_t(0x32));
  auto env = std::make_unique<Env>();
  const Options options = env->options;
  const std::string root = env->root;
  env->run(fallbackBlock, fallbackHash, nullptr);
  {
    EventsDB::BlockWriter writer(env->chain.storage().events(), writerBlock);
    env->run(writerBlock, writerHash, &writer);
    writer.commit();
  }
  EventsDB& events = env->chain.storage().events();
  const auto fallback = events.getEvents({.fromBlock = fallbackBlock, .toBlock = fallbackBlock}, 20);
  const auto written = events.getEvents({.fromBlock = writerBlock, .toBlock = writerBlock}, 20);
  REQUIRE(fallback.size() == 3);
  REQUIRE(written.size() == 3);
  const std::vector<uint64_t> txIndexes{0, 0, 3};
  const std::vector<uint8_t> topics{1, 2, 4};
  const std::vector<Address> addresses{two, two, one};
  for (size_t i = 0; i < 3; ++i) {
    CAPTURE(i);
    for (const auto* row : {&fallback[i], &written[i]}) {
      CHECK(row->getLogIndex() == i);
      CHECK(row->getTxIndex() == txIndexes[i]);
      CHECK(row->getAddress() == addresses[i]);
      CHECK(row->getData() == Bytes{0xaa});
      CHECK(row->getTopics() == std::vector<Hash>{Hash(uint256_t(topics[i]))});
    }
    CHECK(fallback[i].getBlockHash() == fallbackHash);
    CHECK(written[i].getBlockHash() == writerHash);
    CHECK(fallback[i].getTxHash() == Hash(uint256_t(uint64_t(fallbackBlock) * 100 + txIndexes[i] + 1)));
    CHECK(written[i].getTxHash() == Hash(uint256_t(uint64_t(writerBlock) * 100 + txIndexes[i] + 1)));
  }
  // Receipt grouping (the per-transaction query eth_getTransactionReceipt uses).
  const std::vector<std::vector<uint64_t>> perTx{{0, 1}, {}, {}, {2}};
  for (int64_t tx = 0; tx < 4; ++tx) {
    CAPTURE(tx);
    CHECK(receiptIndexes(events, fallbackHash, tx) == perTx[tx]);
    CHECK(receiptIndexes(events, writerHash, tx) == perTx[tx]);
  }
  json fallbackLogs = env->chain.eth_getLogs(logsRequest(fallbackBlock));
  json writerLogs = env->chain.eth_getLogs(logsRequest(writerBlock));
  REQUIRE(fallbackLogs.size() == 3);
  REQUIRE(writerLogs.size() == 3);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(fallbackLogs.at(i) == fallback[i].serializeForRPC());
    CHECK(writerLogs.at(i) == written[i].serializeForRPC());
    CHECK(fallbackLogs.at(i)["logIndex"] == writerLogs.at(i)["logIndex"]);
    CHECK(fallbackLogs.at(i)["transactionIndex"] == writerLogs.at(i)["transactionIndex"]);
  }
  env.reset();
  Blockchain reopened(options, root);
  CHECK(reopened.eth_getLogs(logsRequest(fallbackBlock)) == fallbackLogs);
  CHECK(reopened.eth_getLogs(logsRequest(writerBlock)) == writerLogs);
}
