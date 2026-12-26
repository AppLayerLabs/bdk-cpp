#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <cryptopp/keccak.h>
#include <array>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

class EventLayoutProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  EventLayoutProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("EventLayoutProbe", self, creator, chain) {
    registerContractFunctions();
  }
  EventLayoutProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    registerContractFunctions();
  }

  uint64_t record(const uint64_t& indexes, const uint64_t& contents, const bool& cancel) {
    using Nested = std::tuple<std::tuple<uint256_t, uint256_t>, int24_t>;
    const Nested nestedValue{{uint256_t(11), uint256_t(7)}, int24_t(-2)};
    const std::string textValue = (contents & 1) ? "A" : "";
    const Bytes bytesValue = (contents & 2) ? Bytes{'B', 'C'} : Bytes{};
    const std::string emptyText;
    const Bytes emptyBytes;
    const EventParam<Nested, false> nested(nestedValue);
    const EventParam<std::string, false> text(textValue);
    const EventParam<Bytes, false> bytes(bytesValue);
    const EventParam<std::string, true> indexedText(emptyText);
    const EventParam<Bytes, true> indexedBytes(emptyBytes);
    if (indexes == 0) emitEvent("Layout", std::make_tuple(nested, text, bytes));
    else if (indexes == 1) emitEvent("Layout", std::make_tuple(indexedText, nested, text, bytes));
    else emitEvent("Layout", std::make_tuple(indexedText, nested, text, indexedBytes, bytes));
    if (cancel) throw DynamicException("test event cancelled");
    return 1;
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<EventLayoutProbe>(std::vector<std::string>{},
        std::make_tuple("record", &EventLayoutProbe::record, FunctionTypes::NonPayable,
                        std::vector<std::string>{"indexes", "contents", "cancel"}));
    });
  }

private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("record", &EventLayoutProbe::record, FunctionTypes::NonPayable, this));
  }
};

namespace {

using Rows = std::map<Bytes, Bytes>;
const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Address probe = generateContractAddress(uint64_t(0), sender);
const Address relay = generateContractAddress(uint64_t(1), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Bytes word(uint64_t value) {
  Bytes result(32, 0);
  for (size_t i = 0; i < 8; ++i) result[31 - i] = static_cast<uint8_t>(value >> (i * 8));
  return result;
}

Hash referenceDigest(const std::string& text) {
  std::array<uint8_t, 32> digest{};
  CryptoPP::Keccak_256 keccak;
  keccak.CalculateDigest(digest.data(), reinterpret_cast<const uint8_t*>(text.data()), text.size());
  return Hash(Bytes(digest.begin(), digest.end()));
}

Bytes expectedData(uint64_t contents) {
  // Three inline nested words followed by two dynamic heads. An empty tail
  // occupies only its length word, so the second offset is either 192 or 224.
  Bytes minusTwo(32, 0xff);
  minusTwo.back() = 0xfe;
  const bool haveText = (contents & 1) != 0;
  const bool haveBytes = (contents & 2) != 0;
  Bytes result;
  for (const auto& head : {word(11), word(7), minusTwo, word(160), word(haveText ? 224 : 192)}) {
    Utils::appendBytes(result, head);
  }
  Utils::appendBytes(result, word(haveText ? 1 : 0));
  if (haveText) {
    Bytes text(32, 0);
    text.front() = 'A';
    Utils::appendBytes(result, text);
  }
  Utils::appendBytes(result, word(haveBytes ? 2 : 0));
  if (haveBytes) {
    Bytes data(32, 0);
    data[0] = 'B';
    data[1] = 'C';
    Utils::appendBytes(result, data);
  }
  return result;
}

std::vector<Hash> expectedTopics(uint64_t indexes) {
  const std::array<std::string, 3> signatures{
    "Layout(((uint256,uint256),int24),string,bytes)",
    "Layout(string,((uint256,uint256),int24),string,bytes)",
    "Layout(string,((uint256,uint256),int24),string,bytes,bytes)",
  };
  std::vector<Hash> result{referenceDigest(signatures.at(indexes))};
  for (uint64_t i = 0; i < indexes; ++i) result.push_back(referenceDigest(""));
  return result;
}

Bytes input(const std::string& signature, const Bytes& args = {}) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes result(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(result, args);
  return result;
}

Bytes record(uint64_t indexes, uint64_t contents, bool cancel = false) {
  return input("record(uint64,uint64,bool)", ABI::Encoder::encodeData(indexes, contents, cancel));
}

Bytes relayInit() {
  const auto data = record(2, 3);
  REQUIRE(data.size() < 128);
  const auto size = static_cast<uint8_t>(data.size());
  // Call the fixture with fixed valid parameters, then cancel the enclosing scope.
  Bytes runtime{0x60, size, 0x60, 0, 0x5f, 0x39,
                0x5f, 0x5f, 0x60, size, 0x5f, 0x5f, 0x73};
  Utils::appendBytes(runtime, probe);
  Utils::appendBytes(runtime, Bytes{0x5a, 0xf1, 0x50, 0x5f, 0x5f, 0xfd});
  runtime[3] = static_cast<uint8_t>(runtime.size());
  Utils::appendBytes(runtime, data);
  const auto length = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, length, 0x60, 10, 0x5f, 0x39, 0x60, length, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

void installFixture() {
  EventLayoutProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<EventLayoutProbe>(), [] { EventLayoutProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<EventLayoutProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<EventLayoutProbe>(address, db);
    }});
}

Options indexedOptions(const std::string& root, IndexingMode mode) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), mode, base.getCometBFT());
}

Rows rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

class LayoutChain final : public Blockchain {
public:
  using Blockchain::Blockchain;

  void cache(const std::shared_ptr<const FinalizedBlock>& block) {
    setGetTxCacheSize(64);
    const auto height = block->getNHeight();
    fbCache_.insert(block);
    blockHeightToHashCache_.put(height, Hash(block->getHash()));
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{height, i});
    }
    latest_.store(block);
  }

  std::shared_ptr<TxBlock> transaction(std::optional<Address> to, const Bytes& data, uint64_t nonce) {
    const TxBlock tx(to, sender, data, opt().getChainID(), nonce, 0, 0, FeeProfile::price, 1'000'000, key, {});
    return std::make_shared<TxBlock>(tx.rlpSerialize(), opt().getChainID());
  }

  std::shared_ptr<FinalizedBlock> apply(std::vector<std::shared_ptr<TxBlock>> txs,
                                       const std::vector<bool>& expected) {
    const auto height = state().getHeight() + 1;
    auto block = std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height == 1 ? Hash{} : Hash(uint256_t(height - 1)), Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    state().processBlock(*block, succeeded, gas, updates);
    REQUIRE(succeeded == expected);
    REQUIRE(gas.size() == expected.size());
    cache(block);
    return block;
  }

  json request(const Bytes& data) const {
    return json{{"params", json::array({json{{"from", sender.hex(true).get()}, {"to", probe.hex(true).get()},
      {"data", Hex::fromBytes(data, true).get()}, {"gas", "0xf4240"}}, "latest"})}};
  }
};

void compareIndexed(LayoutChain& chain, const FinalizedBlock& block) {
  const Hash blockHash(block.getHash());
  const json filter{{"blockHash", blockHash.hex(true).get()}, {"address", probe.hex(true).get()}};
  const auto logs = chain.eth_getLogs(json{{"params", json::array({filter})}});
  EventsDB::Filters storedFilter;
  storedFilter.blockHash = blockHash;
  const auto stored = chain.storage().events().getEvents(storedFilter, 100);
  REQUIRE(logs.size() == 12);
  REQUIRE(stored.size() == logs.size());
  for (size_t i = 0; i < block.getTxs().size(); ++i) {
    const auto tx = block.getTxs()[i]->hash();
    const auto receipt = chain.eth_getTransactionReceipt(json{{"params", json::array({tx.hex(true).get()})}});
    REQUIRE(receipt.is_object());
    if (i >= 12) {
      CHECK(receipt.at("status") == "0x0");
      CHECK(receipt.at("logs").empty());
      continue;
    }
    CAPTURE(i);
    const auto indexCount = i / 4;
    const auto contents = i % 4;
    const auto& event = stored.at(i);
    CHECK(event.getAddress() == probe);
    CHECK(event.getBlockHash() == blockHash);
    CHECK(event.getBlockIndex() == block.getNHeight());
    CHECK(event.getTxHash() == tx);
    CHECK(event.getTxIndex() == i);
    CHECK(event.getLogIndex() == i);
    CHECK(event.getData() == expectedData(contents));
    CHECK(event.getTopics() == expectedTopics(indexCount));
    CHECK(receipt.at("logs") == json::array({event.serializeForRPC()}));
    CHECK(logs.at(i) == event.serializeForRPC());
  }
}

} // namespace

TEST_CASE("Literal native event layouts survive indexed capture, rollback, simulation, and reopen",
          "[regression][native-event-abi-crosscut]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE);
  DYNAMIC_SECTION(mode.toString()) {
    installFixture();
    const auto root = SDKTestSuite::createTestDumpPath("nativeEventLayout" + std::string(mode.toString()));
    const auto options = indexedOptions(root, mode);
    const auto committed = root + "/committed";
    const auto before = root + "/before";
    std::shared_ptr<const FinalizedBlock> block;
    {
      LayoutChain chain(options, root);
      chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
      chain.state().setBalance(sender, uint256_t("1000000000000000000000"));
      const auto manager = ProtocolContractAddresses.at("ContractManager");
      chain.apply({chain.transaction(manager, input("createNewEventLayoutProbeContract()"), 0)}, {true});
      chain.apply({chain.transaction(std::nullopt, relayInit(), 1)}, {true});
      REQUIRE_FALSE(chain.state().getContractCode(probe).empty());
      REQUIRE_FALSE(chain.state().getContractCode(relay).empty());

      const auto after = root + "/after";
      chain.state().saveSnapshot(before);
      const auto indexes = rows(root + "/blocksDb/");
      CHECK(Hex::toBytes(chain.eth_call(chain.request(record(2, 3))).get<std::string>()) == word(1));
      CHECK(chain.eth_estimateGas(chain.request(record(2, 0))).get<std::string>() != "0x0");
      CHECK_THROWS_AS(chain.eth_call(chain.request(record(2, 3, true))), VMExecutionError);
      CHECK_THROWS_AS(chain.eth_estimateGas(chain.request(record(2, 3, true))), VMExecutionError);
      chain.state().saveSnapshot(after);
      CHECK(rows(after) == rows(before));
      CHECK(rows(root + "/blocksDb/") == indexes);
      REQUIRE(chain.storage().events().getEvents({}, 100).empty());

      std::vector<std::shared_ptr<TxBlock>> transactions;
      uint64_t nonce = 2;
      for (uint64_t count = 0; count < 3; ++count) {
        for (uint64_t contents = 0; contents < 4; ++contents) {
          transactions.push_back(chain.transaction(probe, record(count, contents), nonce++));
        }
      }
      transactions.push_back(chain.transaction(probe, record(2, 3, true), nonce++));
      transactions.push_back(chain.transaction(relay, Bytes{}, nonce));
      std::vector<bool> expected(12, true);
      expected.insert(expected.end(), {false, false});
      block = chain.apply(std::move(transactions), expected);
      if (mode == IndexingMode::RPC_TRACE) {
        const auto trace = chain.storage().getCallTrace(block->getTxs().back()->hash());
        REQUIRE(trace.has_value());
        CHECK(trace->status == trace::CallStatus::EXECUTION_REVERTED);
        REQUIRE(trace->calls.size() == 1);
        CHECK(trace->calls.front().status == trace::CallStatus::SUCCEEDED);
        CHECK(trace->calls.front().to == probe);
      }
      compareIndexed(chain, *block);
      chain.state().saveSnapshot(committed);
    }

    const auto replayRoot = root + "/replay";
    LayoutChain replay(indexedOptions(replayRoot, mode), replayRoot);
    replay.state().loadSnapshot(before, false);
    REQUIRE(replay.storage().events().getEvents({}, 100).empty());
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    replay.state().processBlock(*block, succeeded, gas, updates);
    std::vector<bool> expected(12, true);
    expected.insert(expected.end(), {false, false});
    REQUIRE(succeeded == expected);
    REQUIRE(gas.size() == expected.size());
    replay.cache(block);
    compareIndexed(replay, *block);

    LayoutChain reopened(options, root);
    reopened.cache(block);
    const auto hash = block->getTxs().front()->hash().hex(true).get();
    CHECK(reopened.eth_getTransactionReceipt(json{{"params", json::array({hash})}}).is_null());
    reopened.state().loadSnapshot(committed, false);
    compareIndexed(reopened, *block);
  }
}

TEST_CASE("Mixed native and EVM logs retain block ordinals across failure and replay",
          "[regression][log-index]") {
  installFixture();
  const auto root = SDKTestSuite::createTestDumpPath("mixedLogIndex");
  const auto options = indexedOptions(root, IndexingMode::RPC_TRACE);
  const auto before = root + "/before-mixed";
  const auto committed = root + "/committed-mixed";
  std::shared_ptr<FinalizedBlock> mixed;
  std::vector<std::shared_ptr<TxBlock>> txs;
  json originalLogs;
  std::vector<json> originalReceipts;

  const auto compare = [&](LayoutChain& chain) {
    REQUIRE(mixed);
    EventsDB::Filters storedFilter;
    storedFilter.blockHash = Hash(mixed->getHash());
    const auto stored = chain.storage().events().getEvents(storedFilter, 10);
    const auto rpc = chain.eth_getLogs(json{{"params", json::array({
      json{{"blockHash", mixed->getHash().hex(true).get()}}
    })}});
    const std::array<size_t, 3> txIndexes{0, 1, 3};
    const std::array<Address, 3> emitters{probe, relay, probe};
    REQUIRE(stored.size() == txIndexes.size());
    REQUIRE(rpc.size() == txIndexes.size());
    for (size_t i = 0; i < txIndexes.size(); ++i) {
      CAPTURE(i);
      CHECK(stored[i].getLogIndex() == i);
      CHECK(stored[i].getTxIndex() == txIndexes[i]);
      CHECK(stored[i].getTxHash() == txs[txIndexes[i]]->hash());
      CHECK(stored[i].getAddress() == emitters[i]);
      CHECK(rpc[i] == stored[i].serializeForRPC());
      CHECK(rpc[i].at("logIndex") == std::format("0x{:x}", i));
      CHECK(rpc[i].at("transactionIndex") == std::format("0x{:x}", txIndexes[i]));
    }
    std::vector<json> receipts;
    for (size_t i = 0; i < txs.size(); ++i) {
      const auto receipt = chain.eth_getTransactionReceipt(json{{"params", json::array({
        txs[i]->hash().hex(true).get()
      })}});
      REQUIRE(receipt.is_object());
      CHECK(receipt.at("status") == (i == 2 ? "0x0" : "0x1"));
      CHECK(receipt.at("logs").size() == (i == 2 ? 0 : 1));
      if (i != 2) CHECK(receipt.at("logs").at(0) == rpc.at(i == 3 ? 2 : i));
      receipts.push_back(receipt);
    }
    return std::pair{rpc, receipts};
  };

  {
    LayoutChain chain(options, root);
    chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(sender, uint256_t("1000000000000000000000"));
    chain.apply({chain.transaction(ProtocolContractAddresses.at("ContractManager"),
                   input("createNewEventLayoutProbeContract()"), 0)}, {true});
    const Bytes loggerRuntime{
      0x60, 0x09, 0x5f, 0x53,       // MSTORE8(0, 9)
      0x60, 42, 0x60, 1, 0x5f, 0xa1, // LOG1(0, 1, 42)
      0x00,
    };
    Bytes loggerInit{0x60, static_cast<uint8_t>(loggerRuntime.size()),
                     0x60, 10, 0x5f, 0x39,
                     0x60, static_cast<uint8_t>(loggerRuntime.size()), 0x5f, 0xf3};
    Utils::appendBytes(loggerInit, loggerRuntime);
    chain.apply({chain.transaction(std::nullopt, loggerInit, 1)}, {true});
    REQUIRE_FALSE(chain.state().getContractCode(relay).empty());
    chain.state().saveSnapshot(before);
    txs = {
      chain.transaction(probe, record(0, 0), 2),
      chain.transaction(relay, Bytes{}, 3),
      chain.transaction(probe, record(1, 1, true), 4),
      chain.transaction(probe, record(2, 3), 5),
    };
    mixed = chain.apply(txs, {true, true, false, true});
    auto [logs, receipts] = compare(chain);
    originalLogs = std::move(logs);
    originalReceipts = std::move(receipts);
    chain.state().saveSnapshot(committed);
  }

  const auto replayRoot = root + "/replay";
  LayoutChain replay(indexedOptions(replayRoot, IndexingMode::RPC_TRACE), replayRoot);
  replay.state().loadSnapshot(before, false);
  std::vector<bool> success;
  std::vector<uint64_t> gas;
  std::vector<CometValidatorUpdate> updates;
  replay.state().processBlock(*mixed, success, gas, updates);
  REQUIRE((success == std::vector<bool>{true, true, false, true}));
  replay.cache(mixed);
  const auto [replayedLogs, replayedReceipts] = compare(replay);
  CHECK(replayedLogs == originalLogs);
  CHECK(replayedReceipts == originalReceipts);

  LayoutChain reopened(options, root);
  reopened.state().loadSnapshot(committed, false);
  reopened.cache(mixed);
  const auto [loadedLogs, loadedReceipts] = compare(reopened);
  CHECK(loadedLogs == originalLogs);
  CHECK(loadedReceipts == originalReceipts);
}
