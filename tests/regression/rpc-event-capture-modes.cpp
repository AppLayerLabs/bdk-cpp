#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <format>
#include <map>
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
