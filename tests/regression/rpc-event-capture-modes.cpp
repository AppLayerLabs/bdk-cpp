#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <chrono>
#include <format>
#include <future>
#include <map>
#include <mutex>
#include <optional>

namespace {

using Rows = std::map<Bytes, Bytes>;
const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Address beneficiary(Hex::toBytes("0xac00000000000000000000000000000000000001"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Bytes word(uint8_t value) {
  Bytes result(32, 0);
  result.back() = value;
  return result;
}

Bytes addressWord(const Address& address) {
  Bytes result(12, 0);
  Utils::appendBytes(result, address);
  return result;
}

Bytes input(const std::string& signature, const Bytes& arguments = {}) {
  auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(data, arguments);
  return data;
}

Bytes transfer() {
  return input("transfer(address,uint256)", ABI::Encoder::encodeData(beneficiary, uint256_t(7)));
}

Bytes creation(const Bytes& runtime) {
  REQUIRE(runtime.size() < 256);
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 10, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

Bytes logOne(uint8_t topic, uint8_t data) {
  return Bytes{0x60, data, 0x5f, 0x52, 0x60, topic, 0x60, 0x20, 0x5f, 0xa1};
}

Bytes simpleLogger() {
  auto runtime = logOne(1, 42);
  // Empty calldata commits, nonempty calldata rolls back the emitted log.
  Utils::appendBytes(runtime, Bytes{0x36, 0x15, 0x60, 0x12, 0x57, 0x5f, 0x5f, 0xfd, 0x5b, 0x00});
  return runtime;
}

Bytes callingLogger(const Address& target, const Bytes& data) {
  REQUIRE(data.size() < 128);
  const auto size = static_cast<uint8_t>(data.size());
  Bytes runtime{
    0x60, size, 0x60, 0, 0x5f, 0x39, // Copy the appended input into memory.
    0x5f, 0x5f, 0x60, size, 0x5f, 0x5f, 0x73 // CALL arguments followed by PUSH20.
  };
  Utils::appendBytes(runtime, target);
  Utils::appendBytes(runtime, Bytes{0x5a, 0xf1, 0x50});
  Utils::appendBytes(runtime, logOne(2, 43));
  runtime.push_back(0x00);
  runtime[3] = static_cast<uint8_t>(runtime.size());
  Utils::appendBytes(runtime, data);
  return runtime;
}

Options optionsFor(const std::string& root, IndexingMode mode) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), mode, base.getCometBFT());
}

Rows rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows result;
  for (const auto& entry : db.getBatch(Bytes{})) result.emplace(entry.key, entry.value);
  return result;
}

struct EventChain final : Blockchain {
  using Blockchain::Blockchain;

  void cacheFinalized(std::shared_ptr<const FinalizedBlock> block) {
    const auto height = block->getNHeight();
    fbCache_.insert(block);
    blockHeightToHashCache_.put(height, Hash(block->getHash()));
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{height, i});
    }
    latest_.store(std::move(block));
  }
};

struct Fixture {
  const std::string root;
  const Options options;
  EventChain chain;
  const Address token = generateContractAddress(uint64_t(0), sender);
  const Address logger = generateContractAddress(uint64_t(1), sender);
  const Address nested = generateContractAddress(uint64_t(2), sender);
  const Address nativeFailure = generateContractAddress(uint64_t(3), sender);
  const uint256_t openingBalance{"1000000000000000000000"};
  uint256_t fees = 0;
  std::vector<std::vector<uint64_t>> blockGas;

  explicit Fixture(IndexingMode mode, std::string kind)
    : root(SDKTestSuite::createTestDumpPath("eventCapture" + kind + std::string(mode.toString()))),
      options(optionsFor(root, mode)), chain(options, root) {
    chain.setGetTxCacheSize(64);
    chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(sender, openingBalance);
    const auto createToken = input("createNewERC20Contract(string,string,uint8,uint256)",
      ABI::Encoder::encodeData(std::string("Event fixture"), std::string("EVT"), uint8_t(18), uint256_t(100)));
    const auto manager = ProtocolContractAddresses.at("ContractManager");
    apply({transaction(manager, createToken, 0)}, {true});
    apply({transaction(std::nullopt, creation(simpleLogger()), 1)}, {true});
    apply({transaction(std::nullopt, creation(callingLogger(logger, Bytes{1})), 2)}, {true});
    // This fixture holds zero ERC20 units, so its standard transfer declines.
    apply({transaction(std::nullopt, creation(callingLogger(token, transfer())), 3)}, {true});
    REQUIRE_FALSE(chain.state().getContractCode(token).empty());
    REQUIRE_FALSE(chain.state().getContractCode(logger).empty());
  }

  std::shared_ptr<TxBlock> transaction(std::optional<Address> target, const Bytes& data, uint64_t nonce) {
    const TxBlock tx(target, sender, data, options.getChainID(), nonce, 0, 0,
                     FeeProfile::price, 1'000'000, key, {});
    return std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID());
  }

  std::shared_ptr<FinalizedBlock> apply(std::vector<std::shared_ptr<TxBlock>> txs,
                                        const std::vector<bool>& expected) {
    const auto height = chain.state().getHeight() + 1;
    auto block = std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height == 1 ? Hash{} : Hash(uint256_t(height - 1)), Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(*block, success, gas, updates);
    REQUIRE(success == expected);
    REQUIRE(gas.size() == expected.size());
    for (const auto used : gas) {
      CHECK(used > 0);
      fees += uint256_t(used) * FeeProfile::price;
    }
    blockGas.push_back(gas);
    chain.cacheFinalized(block);
    CHECK(chain.state().getNativeBalance(sender) == openingBalance - fees);
    return block;
  }

  std::vector<Event> persisted(const Hash& block) {
    EventsDB::Filters filters;
    filters.blockHash = block;
    return chain.storage().events().getEvents(filters, 100);
  }

  json request(const Address& to, const Bytes& data) const {
    return json{{"params", json::array({json{{"from", sender.hex(true).get()}, {"to", to.hex(true).get()},
      {"data", Hex::fromBytes(data, true).get()}, {"gas", "0xf4240"}}, "latest"})}};
  }

  json logs(const json& filter) {
    return chain.eth_getLogs(json{{"params", json::array({filter})}});
  }

  json receipt(const Hash& tx) {
    return chain.eth_getTransactionReceipt(json{{"params", json::array({tx.hex(true).get()})}});
  }
};

struct ExpectedEvent {
  Address emitter;
  size_t txIndex;
  std::vector<Hash> topics;
  Bytes data;
};

void checkEvent(const Event& actual, const ExpectedEvent& expected, size_t index, const FinalizedBlock& block) {
  CHECK(actual.getAddress() == expected.emitter);
  CHECK(actual.getTxIndex() == expected.txIndex);
  CHECK(actual.getTxHash() == block.getTxs()[expected.txIndex]->hash());
  CHECK(actual.getTopics() == expected.topics);
  CHECK(actual.getData() == expected.data);
  CHECK(actual.getBlockHash() == Hash(block.getHash()));
  CHECK(actual.getBlockIndex() == block.getNHeight());
  CHECK(actual.getLogIndex() == index);
}

std::string quantity(uint64_t value) {
  return std::format("0x{:x}", value);
}

json expectedRpcLog(const ExpectedEvent& expected, size_t logIndex, const FinalizedBlock& block) {
  auto topics = json::array();
  for (const auto& topic : expected.topics) topics.push_back(topic.hex(true).get());
  return {
    {"address", Address::checksum(expected.emitter)},
    {"blockHash", Hash(block.getHash()).hex(true).get()},
    {"blockNumber", quantity(block.getNHeight())},
    {"data", Hex::fromBytes(expected.data, true).get()},
    {"logIndex", quantity(logIndex)},
    {"removed", false},
    {"topics", topics},
    {"transactionHash", block.getTxs().at(expected.txIndex)->hash().hex(true).get()},
    {"transactionIndex", quantity(expected.txIndex)},
  };
}

} // namespace

TEST_CASE("Indexed modes keep native and EVM logs with exact block-wide ordering", "[regression][event-index]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE, IndexingMode::DISABLED);
  DYNAMIC_SECTION("indexing mode " << mode.toString()) {
    Fixture fixture(mode, "Blocks");
    auto block = fixture.apply({
      fixture.transaction(fixture.token, transfer(), 4),
      fixture.transaction(fixture.logger, Bytes{}, 5),
      fixture.transaction(fixture.logger, Bytes{1}, 6),
      fixture.transaction(fixture.nested, Bytes{}, 7),
      fixture.transaction(fixture.nativeFailure, Bytes{}, 8)
    }, {true, true, false, true, false});
    CHECK(fixture.chain.state().getNativeNonce(sender) == 9);
    const auto persisted = fixture.persisted(Hash(block->getHash()));
    const auto& txs = block->getTxs();
    for (const auto& tx : txs) {
      CHECK(fixture.chain.storage().getTxAdditionalData(tx->hash()).has_value() == (mode != IndexingMode::DISABLED));
      CHECK(fixture.chain.storage().getCallTrace(tx->hash()).has_value() == (mode == IndexingMode::RPC_TRACE));
    }
    if (mode == IndexingMode::DISABLED) {
      CHECK(persisted.empty());
      CHECK(fixture.chain.storage().events().getEvents({}, 100).empty());
      return;
    }
    const Hash transferTopic(Hex::toBytes("0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef"));
    const std::vector<ExpectedEvent> expected{
      {fixture.token, 0, {transferTopic, Hash(addressWord(sender)), Hash(addressWord(beneficiary))}, word(7)},
      {fixture.logger, 1, {Hash(word(1))}, word(42)},
      {fixture.nested, 3, {Hash(word(2))}, word(43)},
    };
    const json blockFilter{{"blockHash", Hash(block->getHash()).hex(true).get()}};
    const auto logs = fixture.logs(blockFilter);
    CHECK(persisted.size() == expected.size());
    CHECK(logs.size() == expected.size());

    // Check each transaction independently so a missing native event cannot
    // hide the ordinary-RPC EVM failure, or vice versa.
    for (size_t index = 0; index < txs.size(); ++index) {
      const auto receipt = fixture.receipt(txs[index]->hash());
      REQUIRE(receipt.is_object());
      CHECK(receipt.at("status") == ((index == 2 || index == 4) ? "0x0" : "0x1"));
      CHECK(receipt.at("transactionHash") == txs[index]->hash().hex(true).get());
      CHECK(receipt.at("transactionIndex") == quantity(index));
      CHECK(receipt.at("blockHash") == Hash(block->getHash()).hex(true).get());
      CHECK(receipt.at("blockNumber") == quantity(block->getNHeight()));
      CHECK(receipt.at("gasUsed") == quantity(fixture.blockGas.back().at(index)));
      const auto stored = std::find_if(persisted.begin(), persisted.end(),
        [index](const Event& event) { return event.getTxIndex() == index; });
      const auto matching = std::find_if(expected.begin(), expected.end(),
        [index](const ExpectedEvent& event) { return event.txIndex == index; });
      if (matching == expected.end()) {
        CHECK(stored == persisted.end());
        CHECK(receipt.at("logs").empty());
        continue;
      }
      INFO("expected emitter " << matching->emitter.hex(true).get());
      CHECK(receipt.at("logs").size() == 1);
      CHECK(stored != persisted.end());
      const auto logIndex = static_cast<size_t>(matching - expected.begin());
      if (stored != persisted.end()) checkEvent(*stored, *matching, logIndex, *block);
      const auto expectedLog = expectedRpcLog(*matching, logIndex, *block);
      CHECK(receipt.at("logs") == json::array({expectedLog}));
      if (logIndex < logs.size()) CHECK(logs.at(logIndex) == expectedLog);

      auto subset = blockFilter;
      subset["address"] = matching->emitter.hex(true).get();
      subset["topics"] = json::array({matching->topics.front().hex(true).get()});
      CHECK(fixture.logs(subset) == json::array({expectedLog}));
      subset["topics"] = json::array({Hash(word(99)).hex(true).get()});
      CHECK(fixture.logs(subset).empty());
    }
  }
}

TEST_CASE("Successful and failed event simulations leave all indexing modes unchanged", "[regression][event-index]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE, IndexingMode::DISABLED);
  DYNAMIC_SECTION("indexing mode " << mode.toString()) {
    Fixture fixture(mode, "Simulation");
    const auto beforePath = fixture.root + "/before";
    const auto afterPath = fixture.root + "/after";
    fixture.chain.state().saveSnapshot(beforePath);
    const auto before = rows(beforePath);
    const auto indexes = rows(fixture.root + "/blocksDb/");
    REQUIRE(fixture.chain.storage().events().getEvents({}, 100).empty());
    REQUIRE_FALSE(fixture.chain.storage().getCallTrace(Hash{}).has_value());
    REQUIRE_FALSE(fixture.chain.storage().getTxAdditionalData(Hash{}).has_value());

    const auto native = fixture.request(fixture.token, transfer());
    CHECK(Hex::toBytes(fixture.chain.eth_call(native).get<std::string>()) == word(1));
    CHECK(fixture.chain.eth_estimateGas(native).get<std::string>() != "0x0");
    const auto evm = fixture.request(fixture.logger, Bytes{});
    CHECK_NOTHROW(fixture.chain.eth_call(evm));
    CHECK(fixture.chain.eth_estimateGas(evm).get<std::string>() != "0x0");
    const auto rejected = fixture.request(fixture.logger, Bytes{1});
    CHECK_THROWS_AS(fixture.chain.eth_call(rejected), VMExecutionError);
    CHECK_THROWS_AS(fixture.chain.eth_estimateGas(rejected), VMExecutionError);

    fixture.chain.state().saveSnapshot(afterPath);
    CHECK(rows(afterPath) == before);
    CHECK(rows(fixture.root + "/blocksDb/") == indexes);
    CHECK(fixture.chain.storage().events().getEvents({}, 100).empty());
    CHECK_FALSE(fixture.chain.storage().getCallTrace(Hash{}).has_value());
    CHECK_FALSE(fixture.chain.storage().getTxAdditionalData(Hash{}).has_value());
  }
}

TEST_CASE("Indexing mode leaves gross gas and every canonical snapshot row equal",
          "[regression][event-index][event-mode-parity]") {
  std::vector<std::vector<uint64_t>> baselineGas;
  Rows baselineSnapshot;
  const Address created = generateContractAddress(uint64_t(6), sender);
  for (const auto mode : {IndexingMode::DISABLED, IndexingMode::RPC, IndexingMode::RPC_TRACE}) {
    CAPTURE(mode.toString());
    std::string root;
    std::shared_ptr<FinalizedBlock> block;
    Rows indexes;
    {
      Fixture fixture(mode, "ModeParity");
      root = fixture.root;
      auto init = logOne(3, 44);
      // Return valid empty runtime after emitting from the constructor.
      Utils::appendBytes(init, Bytes{0x5f, 0x5f, 0xf3});
      block = fixture.apply({
        fixture.transaction(fixture.token, transfer(), 4),
        fixture.transaction(fixture.logger, Bytes{}, 5),
        fixture.transaction(std::nullopt, init, 6),
      }, {true, true, true});
      const auto snapshotPath = root + "/after";
      fixture.chain.state().saveSnapshot(snapshotPath);
      const auto canonical = rows(snapshotPath);
      REQUIRE_FALSE(canonical.empty());
      if (mode == IndexingMode::DISABLED) {
        baselineGas = fixture.blockGas;
        baselineSnapshot = canonical;
      } else {
        CHECK(fixture.blockGas == baselineGas);
        CHECK(canonical == baselineSnapshot);
      }
      const auto& txs = block->getTxs();
      for (size_t i = 0; i < txs.size(); ++i) {
        const auto hash = txs[i]->hash();
        const auto additional = fixture.chain.storage().getTxAdditionalData(hash);
        CHECK(additional.has_value() == (mode != IndexingMode::DISABLED));
        if (additional) CHECK(additional->gasUsed == fixture.blockGas.back().at(i));
        const auto trace = fixture.chain.storage().getCallTrace(hash);
        CHECK(trace.has_value() == (mode == IndexingMode::RPC_TRACE));
      }
      if (mode != IndexingMode::DISABLED) {
        const auto receipt = fixture.receipt(txs.back()->hash());
        CHECK(receipt.at("contractAddress") == created.hex(true).get());
        const ExpectedEvent event{created, 2, {Hash(word(3))}, word(44)};
        CHECK(receipt.at("logs") == json::array({expectedRpcLog(event, 2, *block)}));
      }
      indexes = rows(root + "/blocksDb/");
    }

    CHECK(rows(root + "/blocksDb/") == indexes);
    EventsDB reopened(root + "/newEventsDb/");
    const auto events = reopened.getEvents({}, 100);
    if (mode == IndexingMode::DISABLED) {
      CHECK(events.empty());
      continue;
    }

    REQUIRE(events.size() == 3);
    const Hash transferTopic(Hex::toBytes("0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef"));
    const std::vector<ExpectedEvent> expected{
      {generateContractAddress(uint64_t(0), sender), 0,
       {transferTopic, Hash(addressWord(sender)), Hash(addressWord(beneficiary))}, word(7)},
      {generateContractAddress(uint64_t(1), sender), 1, {Hash(word(1))}, word(42)},
      {created, 2, {Hash(word(3))}, word(44)},
    };
    for (size_t i = 0; i < expected.size(); ++i) checkEvent(events.at(i), expected.at(i), i, *block);
  }
}

namespace {

using namespace std::chrono_literals;

struct PublicationGate {
  std::promise<void> reached;
  std::shared_future<void> resume;
};

} // namespace

class EventPublicationPause final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  inline static thread_local PublicationGate* gate = nullptr;

  EventPublicationPause(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("EventPublicationPause", self, creator, chainId) {
    registerContractFunctions();
  }

  EventPublicationPause(const Address& self, const DB& db) : DynamicContract(self, db) {
    registerContractFunctions();
  }

  void pause() {
    if (!gate) return;
    gate->reached.set_value();
    if (gate->resume.wait_for(5s) != std::future_status::ready) {
      throw DynamicException("Event publication fixture timed out");
    }
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<EventPublicationPause>(
        std::vector<std::string>{},
        std::make_tuple("pause", &EventPublicationPause::pause,
                        FunctionTypes::NonPayable, std::vector<std::string>{}));
    });
  }

private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("pause", &EventPublicationPause::pause,
                      FunctionTypes::NonPayable, this));
  }
};

namespace {

void installPublicationPause() {
  // Other cases may already have initialized State's one-time registration.
  EventPublicationPause::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<EventPublicationPause>(),
    [] { EventPublicationPause::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<EventPublicationPause>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<EventPublicationPause>(address, db);
    }});
}

CometBlock finalizedBody(uint64_t height, const std::vector<std::shared_ptr<TxBlock>>& txs) {
  CometBlock block{
    .height = height,
    .timeNanos = (1'700'000'000'000'000ULL + height) * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
  for (const auto& tx : txs) block.txs.push_back(tx->rlpSerialize());
  block.txs.push_back(Bytes(32, 0));
  return block;
}

using ExecutionResults = std::vector<std::pair<int64_t, int64_t>>;

ExecutionResults deliver(EventChain& chain, const CometBlock& block) {
  Bytes appHash;
  std::vector<CometExecTxResult> results;
  std::vector<CometValidatorUpdate> updates;
  chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
  if (results.size() != block.txs.size() || !updates.empty()) {
    throw std::logic_error("Unexpected event fixture block result");
  }
  ExecutionResults out;
  for (const auto& result : results) out.emplace_back(result.code, result.gasUsed);
  return out;
}

json indexedLogs(EventChain& chain, const Hash& blockHash) {
  return chain.eth_getLogs(json{{"params", json::array({
    json{{"blockHash", blockHash.hex(true).get()}}})}});
}

json receipts(EventChain& chain, const std::vector<std::shared_ptr<TxBlock>>& txs) {
  auto result = json::array();
  for (const auto& tx : txs) {
    result.push_back(chain.eth_getTransactionReceipt(
      json{{"params", json::array({tx->hash().hex(true).get()})}}));
  }
  return result;
}

json traceRows(EventChain& chain, const std::vector<std::shared_ptr<TxBlock>>& txs) {
  auto result = json::array();
  for (const auto& tx : txs) {
    const auto trace = chain.storage().getCallTrace(tx->hash());
    result.push_back(trace ? trace->toJson() : json(nullptr));
  }
  return result;
}

} // namespace

TEST_CASE("Restart rebuild and retained-index replay preserve canonical RPC logs and receipts",
          "[event-index-lifecycle]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE);
  auto fixture = std::make_unique<Fixture>(mode, "LifecycleRestart");
  const auto root = fixture->root;
  const auto before = root + "/lifecycle-prior";
  const auto after = root + "/lifecycle-committed";
  const Hash identity(uint256_t(5));
  const std::vector<std::shared_ptr<TxBlock>> signedTxs{
    fixture->transaction(fixture->token, transfer(), 4),
    fixture->transaction(fixture->logger, Bytes{1}, 5),
    fixture->transaction(fixture->logger, Bytes{}, 6),
  };
  const auto block = finalizedBody(5, signedTxs);
  fixture->chain.state().saveSnapshot(before);
  const auto originalResults = deliver(fixture->chain, block);
  REQUIRE(originalResults.size() == 4);
  CHECK(originalResults[0].first == 0);
  CHECK(originalResults[1].first == 1);
  CHECK(originalResults[2].first == 0);

  const auto originalLogs = indexedLogs(fixture->chain, identity);
  const auto originalReceipts = receipts(fixture->chain, signedTxs);
  const auto committedTraces = traceRows(fixture->chain, signedTxs);
  REQUIRE(originalLogs.size() == 2);
  REQUIRE(originalReceipts.size() == 3);
  REQUIRE(originalReceipts[1].is_object());
  CHECK(originalReceipts[1].at("logs").empty());
  const Hash transferTopic(Hex::toBytes("0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef"));
  const ExpectedEvent native{fixture->token, 0,
    {transferTopic, Hash(addressWord(sender)), Hash(addressWord(beneficiary))}, word(7)};
  const ExpectedEvent evm{fixture->logger, 2, {Hash(word(1))}, word(42)};
  const auto finalized = fixture->chain.latest();
  REQUIRE(finalized);
  CHECK(originalLogs[0] == expectedRpcLog(native, 0, *finalized));
  CHECK(originalLogs[1] == expectedRpcLog(evm, 1, *finalized));
  CHECK(originalReceipts[0].at("logs") == json::array({originalLogs[0]}));
  CHECK(originalReceipts[2].at("logs") == json::array({originalLogs[1]}));
  for (const auto& trace : committedTraces) {
    CHECK(trace.is_object() == (mode == IndexingMode::RPC_TRACE));
  }
  fixture->chain.state().saveSnapshot(after);
  fixture.reset();

  {
    EventChain reopened(optionsFor(root, mode), "event-index-lifecycle-reopen");
    reopened.state().loadSnapshot(after, false);
    CHECK(indexedLogs(reopened, identity) == originalLogs);
    CHECK(traceRows(reopened, signedTxs) == committedTraces);
  }

  const auto rebuild = SDKTestSuite::createTestDumpPath("lifecycleIndexRebuild" + std::string(mode.toString()));
  for (const auto& target : {root, rebuild}) {
    CAPTURE(target);
    EventChain restored(optionsFor(target, mode), "event-index-lifecycle-restart");
    restored.setGetTxCacheSize(64);
    restored.state().loadSnapshot(before, false);
    EventsDB::Filters filter;
    filter.blockHash = identity;
    CHECK(restored.storage().events().getEvents(filter, 10).size() == (target == root ? 2 : 0));

    CHECK(deliver(restored, block) == originalResults);
    CHECK(indexedLogs(restored, identity) == originalLogs);
    CHECK(receipts(restored, signedTxs) == originalReceipts);
    CHECK(traceRows(restored, signedTxs) == committedTraces);
    const auto snapshot = target + "/lifecycle-replayed";
    restored.state().saveSnapshot(snapshot);
    CHECK(rows(snapshot) == rows(after));
  }
}

TEST_CASE("Event readers see a complete block across concurrent finalization and simulations",
          "[event-index-lifecycle]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE);
  installPublicationPause();
  Fixture fixture(mode, "LifecycleConcurrency");
  const auto pauseAddress = generateContractAddress(uint64_t(4), sender);
  fixture.apply({fixture.transaction(ProtocolContractAddresses.at("ContractManager"),
    input("createNewEventPublicationPauseContract()"), 4)}, {true});
  const auto before = fixture.root + "/concurrent-prior";
  fixture.chain.state().saveSnapshot(before);
  const std::vector<std::shared_ptr<TxBlock>> signedTxs{
    fixture.transaction(fixture.token, transfer(), 5),
    fixture.transaction(pauseAddress, input("pause()"), 6),
    fixture.transaction(fixture.logger, Bytes{}, 7),
    fixture.transaction(fixture.logger, Bytes{1}, 8),
  };
  const auto block = finalizedBody(6, signedTxs);
  const Hash identity(uint256_t(6));

  std::promise<void> release;
  PublicationGate gate{.resume = release.get_future().share()};
  auto reached = gate.reached.get_future();
  auto writer = std::async(std::launch::async, [&] {
    EventPublicationPause::gate = &gate;
    return deliver(fixture.chain, block);
  });
  REQUIRE(reached.wait_for(5s) == std::future_status::ready);

  // The first transfer finished before the second transaction entered the gate.
  // Its event must remain private while the rest of the block is pending: a log
  // query waits for the block.
  auto pendingLogs = std::async(std::launch::async, [&] { return indexedLogs(fixture.chain, identity); });
  CHECK(pendingLogs.wait_for(25ms) == std::future_status::timeout);
  const auto successRequest = fixture.request(fixture.logger, Bytes{});
  const auto failureRequest = fixture.request(fixture.logger, Bytes{1});
  std::promise<void> simulationStarted;
  auto started = simulationStarted.get_future();
  auto simulations = std::async(std::launch::async, [&] {
    simulationStarted.set_value();
    const bool call = fixture.chain.eth_call(successRequest).is_string();
    const bool estimate = fixture.chain.eth_estimateGas(successRequest).get<std::string>() != "0x0";
    bool failure = false;
    try {
      fixture.chain.eth_call(failureRequest);
    } catch (const VMExecutionError&) {
      failure = true;
    }
    return call && estimate && failure;
  });
  CHECK(started.wait_for(2s) == std::future_status::ready);
  CHECK(simulations.wait_for(25ms) == std::future_status::timeout);
  release.set_value();

  const auto concurrentResults = writer.get();
  CHECK(simulations.get());
  REQUIRE(concurrentResults.size() == 5);
  CHECK(concurrentResults[0].first == 0);
  CHECK(concurrentResults[1].first == 0);
  CHECK(concurrentResults[2].first == 0);
  CHECK(concurrentResults[3].first == 1);
  const auto logRows = indexedLogs(fixture.chain, identity);
  REQUIRE(logRows.size() == 2);
  CHECK(pendingLogs.get() == logRows);
  CHECK(logRows[0].at("transactionHash") == signedTxs[0]->hash().hex(true).get());
  CHECK(logRows[1].at("transactionHash") == signedTxs[2]->hash().hex(true).get());
  const auto concurrentReceipts = receipts(fixture.chain, signedTxs);
  REQUIRE(concurrentReceipts[3].is_object());
  CHECK(concurrentReceipts[3].at("logs").empty());
  CHECK_FALSE(fixture.chain.storage().getCallTrace(Hash{}).has_value());
  CHECK_FALSE(fixture.chain.storage().getTxAdditionalData(Hash{}).has_value());

  const auto serialRoot = SDKTestSuite::createTestDumpPath("lifecycleSerial" + std::string(mode.toString()));
  EventChain serial(optionsFor(serialRoot, mode), "event-index-lifecycle-serial");
  serial.setGetTxCacheSize(64);
  serial.state().loadSnapshot(before, false);
  CHECK(deliver(serial, block) == concurrentResults);
  CHECK(indexedLogs(serial, identity) == logRows);
  CHECK(receipts(serial, signedTxs) == concurrentReceipts);
  CHECK(traceRows(serial, signedTxs) == traceRows(fixture.chain, signedTxs));
  const auto concurrentSnapshot = fixture.root + "/concurrent-after";
  const auto serialSnapshot = serialRoot + "/serial-after";
  fixture.chain.state().saveSnapshot(concurrentSnapshot);
  serial.state().saveSnapshot(serialSnapshot);
  CHECK(rows(serialSnapshot) == rows(concurrentSnapshot));
  const DB serialDb(serialRoot + "/blocksDb/", DB::OpenMode::ReadOnly);
  const DB concurrentDb(fixture.root + "/blocksDb/", DB::OpenMode::ReadOnly);
  for (const auto& tx : signedTxs) {
    const auto key = tx->hash();
    CHECK(serialDb.get(key, DBPrefix::txToAdditionalData) ==
          concurrentDb.get(key, DBPrefix::txToAdditionalData));
  }
}
