#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeunorderedmap.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using Model = std::map<std::string, uint64_t>;
using Rows = std::map<Bytes, Bytes>;
const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address probeAddress = generateContractAddress(uint64_t(0), sender);
const Address relayAddress = generateContractAddress(uint64_t(1), sender);
constexpr auto cancellation = "map fixture cancelled the operation";

Model initialMap() { return {{"alpha", 7}, {"beta", 14}, {"gamma", 21}}; }

Model nextMap(Model model, uint64_t revision) {
  const auto suffix = std::to_string(revision);
  for (auto& [name, value] : model) ++value;
  model.at("alpha") += 3;
  model.emplace("moved-" + suffix, 30);
  model.emplace("range-" + suffix, 40);
  model.emplace("extra-" + suffix, 50);
  return model;
}

Bytes modelBytes(const Model& model) {
  return StrConv::stringToBytes(json(model).dump());
}

struct StreamPair : std::pair<std::string, uint64_t> {
  friend std::istream& operator>>(std::istream& stream, StreamPair& entry) {
    return stream >> entry.first >> entry.second;
  }
};

} // namespace

// Test fixture. All mutable aliases stay within one native call, and each
// structural operation happens after the earlier iterators have gone away.
class MapHostProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  MapHostProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("MapHostProbe", self, creator, chain) {
    load(initialMap());
  }
  MapHostProbe(const Address& self, const DB& db) : DynamicContract(self, db) {
    load(json::parse(StrConv::bytesToString(db.get(std::string("entries"), getDBPrefix()))).get<Model>());
  }

  Bytes read() const {
    return modelBytes(Model(entries_.cbegin(), entries_.cend()));
  }

  Bytes change(const uint64_t& revision, const bool& cancel) {
    for (auto it = entries_.begin(); it != entries_.cend(); ++it) ++it->second;
    for (unsigned i = 0; i < 3; ++i) ++entries_.find("alpha")->second;
    auto movedKey = "moved-" + std::to_string(revision);
    entries_.try_emplace(std::move(movedKey), uint64_t(30));

    const auto suffix = std::to_string(revision);
    std::istringstream source("alpha 999 range-" + suffix + " 40 extra-" + suffix + " 50");
    entries_.insert(std::istream_iterator<StreamPair>(source), std::istream_iterator<StreamPair>());
    auto result = read();
    emitEvent("MapChanged", std::make_tuple(EventParam<Bytes, false>{result}));
    if (cancel) throw DynamicException(cancellation);
    return result;
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<MapHostProbe>(std::vector<std::string>{},
        std::make_tuple("read", &MapHostProbe::read, FunctionTypes::View, std::vector<std::string>{}),
        std::make_tuple("change", &MapHostProbe::change, FunctionTypes::NonPayable,
                        std::vector<std::string>{"revision", "cancel"}));
    });
  }

  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("entries"), read(), getDBPrefix());
    return batch;
  }

private:
  SafeUnorderedMap<std::string, uint64_t> entries_{this};

  void load(const Model& model) {
    for (const auto& [name, value] : model) entries_.try_emplace(name, value);
    entries_.commit();
    entries_.enableRegister();
    registerMemberFunctions(
      std::make_tuple("read", &MapHostProbe::read, FunctionTypes::View, this),
      std::make_tuple("change", &MapHostProbe::change, FunctionTypes::NonPayable, this));
  }
};

namespace {

Bytes selector(const std::string& signature) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(hash.begin(), hash.begin() + 4);
}

Bytes changeInput(uint64_t revision, bool cancel = false) {
  auto data = selector("change(uint64,bool)");
  Utils::appendBytes(data, ABI::Encoder::encodeData(revision, cancel));
  return data;
}

// A local EVM fixture invokes the test map, then aborts its own scope.
Bytes abortingRelayInit(const Bytes& input) {
  REQUIRE(input.size() < 128);
  Bytes runtime{0x60, static_cast<uint8_t>(input.size()), 0x60, 0, 0x5f, 0x39,
                0x5f, 0x5f, 0x60, static_cast<uint8_t>(input.size()), 0x5f, 0x5f, 0x73};
  Utils::appendBytes(runtime, probeAddress);
  Utils::appendBytes(runtime, Bytes{0x5a, 0xf1, 0x50, 0x5f, 0x5f, 0xfd});
  runtime[3] = static_cast<uint8_t>(runtime.size());
  Utils::appendBytes(runtime, input);
  Bytes init{0x60, static_cast<uint8_t>(runtime.size()), 0x60, 10, 0x5f, 0x39,
             0x60, static_cast<uint8_t>(runtime.size()), 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

void installFixture() {
  MapHostProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<MapHostProbe>(), [] { MapHostProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<MapHostProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<MapHostProbe>(address, db);
    }});
}

Options traceOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}

Rows readRows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows rows;
  for (const auto& row : db.getBatch(Bytes{})) rows.emplace(row.key, row.value);
  return rows;
}

Bytes databaseKey(Bytes prefix, const auto& suffix) {
  Utils::appendBytes(prefix, suffix);
  return prefix;
}

Bytes traceBlockIdentity(const FinalizedBlock& block) {
  auto identity = Utils::makeBytes(UintConv::uint64ToBytes(block.getNHeight()));
  Utils::appendBytes(identity, block.getHash());
  return identity;
}

struct Fixture {
  const std::string root;
  const Options options;
  Blockchain chain;
  unsigned sequence = 0;

  explicit Fixture(const std::string& name, const std::optional<std::string>& snapshot = std::nullopt)
    : root((installFixture(), SDKTestSuite::createTestDumpPath(name))),
      options(traceOptions(root)), chain(options, name) {
    if (snapshot) {
      chain.state().loadSnapshot(*snapshot, false);
    } else {
      chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
      chain.state().setBalance(sender, uint256_t("1000000000000000000000"));
      REQUIRE(apply(*makeBlock(ProtocolContractAddresses.at("ContractManager"),
                              selector("createNewMapHostProbeContract()"))).succeeded);
      REQUIRE(apply(*makeBlock(std::nullopt, abortingRelayInit(changeInput(91)))).succeeded);
    }
    REQUIRE_FALSE(chain.state().getContractCode(probeAddress).empty());
    REQUIRE_FALSE(chain.state().getContractCode(relayAddress).empty());
  }

  std::shared_ptr<FinalizedBlock> makeBlock(std::optional<Address> to, const Bytes& data, uint256_t value = 0) {
    const uint64_t height = chain.state().getHeight() + 1;
    TxBlock tx(to, sender, data, options.getChainID(), chain.state().getNativeNonce(sender),
               value, FeeProfile::price, FeeProfile::price, 2'000'000, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height > 1 ? Hash(uint256_t(height + 199)) : Hash{}, Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height + 200)), Hash{});
  }

  TxAdditionalData apply(const FinalizedBlock& block) {
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, succeeded, gas, updates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gas.size() == 1);
    auto receipt = chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(receipt.has_value());
    CHECK(receipt->hash == block.getTxs().front()->hash());
    CHECK(receipt->succeeded == succeeded.front());
    CHECK(receipt->gasUsed == gas.front());
    CHECK(receipt->gasUsed > 0);
    return *receipt;
  }

  json request(const Bytes& data) const {
    return json{{"params", json::array({json{{"from", sender.hex(true).get()},
      {"to", probeAddress.hex(true).get()}, {"data", Hex::fromBytes(data, true).get()}, {"gas", "0x1e8480"}},
      "latest"})}};
  }

  Bytes call(const Bytes& data) {
    const Bytes output = Hex::toBytes(chain.eth_call(request(data)).get<std::string>());
    return std::get<0>(ABI::Decoder::decodeData<Bytes>(output));
  }

  json events() {
    auto result = json::array();
    for (const auto& event : chain.storage().events().getEvents({}, 100)) {
      result.push_back(event.serializeForRPC());
    }
    return result;
  }

  void checkMap(const Model& expected) {
    const auto actual = call(selector("read()"));
    CHECK(actual == modelBytes(expected));
    CHECK(Utils::sha3(actual) == Utils::sha3(modelBytes(expected)));
  }

  Rows durable() const { return readRows(root + "/blocksDb/"); }

  Rows snapshotRows() {
    const auto path = root + "/observation-" + std::to_string(sequence++);
    chain.state().saveSnapshot(path);
    return readRows(path);
  }

  void checkPersistedMap(const Model& expected) {
    const auto rows = snapshotRows();
    const auto prefix = databaseKey(DBPrefix::contracts, probeAddress);
    const auto row = rows.find(databaseKey(prefix, StrConv::stringToBytes("entries")));
    REQUIRE(row != rows.end());
    CHECK(row->second == modelBytes(expected));
  }

  template<class Operation> void discarded(Operation operation) {
    const auto state = snapshotRows();
    const auto db = durable();
    const auto logs = events();
    const auto inventory = chain.state().simulationInventoryForTest();
    const auto native = chain.state().getCppContracts();
    operation();
    CHECK(snapshotRows() == state);
    CHECK(durable() == db);
    CHECK(events() == logs);
    CHECK(chain.state().simulationInventoryForTest() == inventory);
    CHECK(chain.state().getCppContracts() == native);
  }
};

void checkReplayIndexes(Fixture& replay, Rows beforeReplay, const Fixture& original,
                        const FinalizedBlock& block) {
  // A state snapshot does not carry pre-snapshot transaction indexes. Replay
  // must add exactly the receipt, trace and block identity for the replayed body.
  const auto hash = block.getTxs().front()->hash();
  const auto originalRows = original.durable();
  for (const auto& prefix : {DBPrefix::txToAdditionalData, DBPrefix::txToCallTrace}) {
    const auto row = originalRows.find(databaseKey(prefix, hash));
    REQUIRE(row != originalRows.end());
    REQUIRE(beforeReplay.emplace(row->first, row->second).second);
  }
  const auto provenanceKey = databaseKey(DBPrefix::txToTraceBlock, hash);
  const auto expectedIdentity = traceBlockIdentity(block);
  REQUIRE(originalRows.contains(provenanceKey));
  CHECK(originalRows.at(provenanceKey) == expectedIdentity);
  REQUIRE(beforeReplay.emplace(provenanceKey, expectedIdentity).second);
  CHECK(replay.durable() == beforeReplay);
}

void expectCancellation(const auto& operation) {
  try {
    operation();
    FAIL("Expected explicit cancellation from the native fixture");
  } catch (const VMExecutionError& error) {
    CHECK(error.message().find(cancellation) != std::string_view::npos);
  }
}

void checkSimulation(Fixture& fixture, const Model& baseline, uint64_t revision) {
  const auto input = changeInput(revision);
  const auto cancelled = changeInput(revision, true);
  fixture.discarded([&] { CHECK(fixture.call(input) == modelBytes(nextMap(baseline, revision))); });
  fixture.discarded([&] { CHECK_NOTHROW(fixture.chain.eth_estimateGas(fixture.request(input))); });
  fixture.discarded([&] { expectCancellation([&] { (void)fixture.call(cancelled); }); });
  fixture.discarded([&] {
    expectCancellation([&] { (void)fixture.chain.eth_estimateGas(fixture.request(cancelled)); });
  });
  fixture.checkMap(baseline);
}

json continuedExecution(Fixture& fixture, const Model& baseline) {
  fixture.checkMap(baseline);
  fixture.checkPersistedMap(baseline);
  const auto previousLogs = fixture.events().size();
  const auto cancelled = fixture.apply(*fixture.makeBlock(probeAddress, changeInput(3, true)));
  REQUIRE_FALSE(cancelled.succeeded);
  CHECK(fixture.events().size() == previousLogs);
  fixture.checkMap(baseline);
  checkSimulation(fixture, baseline, 3);
  const auto committed = fixture.apply(*fixture.makeBlock(probeAddress, changeInput(3)));
  REQUIRE(committed.succeeded);
  const auto expected = nextMap(baseline, 3);
  fixture.checkMap(expected);
  fixture.checkPersistedMap(expected);
  const auto logs = fixture.events();
  REQUIRE(logs.size() == previousLogs + 1);
  const auto& log = logs.back();
  CHECK(log.at("address") == Address::checksum(probeAddress));
  CHECK(log.at("transactionHash") == committed.hash.hex(true).get());
  CHECK(log.at("topics") == json::array({Utils::sha3(StrConv::stringToBytes("MapChanged(bytes)")).hex(true).get()}));
  CHECK(log.at("data") == Hex::fromBytes(ABI::Encoder::encodeData(modelBytes(expected)), true).get());
  return log;
}

} // namespace

TEST_CASE("A cancelled mixed fixture restores the map and leaves only outer settlement",
          "[regression][map-host]") {
  Fixture actual("mapMixed");
  const auto baseline = initialMap();
  actual.checkMap(baseline);
  const auto origin = actual.root + "/origin";
  actual.chain.state().saveSnapshot(origin);
  const auto logs = actual.events();
  const auto durable = actual.durable();
  const auto balance = actual.chain.state().getNativeBalance(sender);
  const auto nonce = actual.chain.state().getNativeNonce(sender);
  const auto inventory = actual.chain.state().simulationInventoryForTest();
  const auto members = actual.chain.state().getCppContracts();

  const auto block = actual.makeBlock(relayAddress, Bytes{}, 11);
  const auto receipt = actual.apply(*block);
  REQUIRE_FALSE(receipt.succeeded);
  actual.checkMap(baseline);
  actual.checkPersistedMap(baseline);
  CHECK(actual.chain.state().getNativeNonce(sender) == nonce + 1);
  CHECK(actual.chain.state().getNativeBalance(sender) == balance - uint256_t(receipt.gasUsed) * FeeProfile::price);
  CHECK(actual.chain.state().simulationInventoryForTest() == inventory);
  CHECK(actual.chain.state().getCppContracts() == members);
  CHECK(actual.events() == logs);

  const auto trace = actual.chain.storage().getCallTrace(receipt.hash);
  REQUIRE(trace.has_value());
  CHECK(trace->status == trace::CallStatus::EXECUTION_REVERTED);
  REQUIRE(trace->calls.size() == 1);
  CHECK(trace->calls.front().status == trace::CallStatus::SUCCEEDED);
  CHECK(trace->calls.front().to == probeAddress);
  CHECK(std::get<0>(ABI::Decoder::decodeData<Bytes>(trace->calls.front().output))
        == modelBytes(nextMap(baseline, 91)));
  auto remaining = actual.durable();
  CHECK(remaining.erase(databaseKey(DBPrefix::txToAdditionalData, receipt.hash)) == 1);
  CHECK(remaining.erase(databaseKey(DBPrefix::txToCallTrace, receipt.hash)) == 1);
  const auto provenance = remaining.extract(databaseKey(DBPrefix::txToTraceBlock,
    block->getTxs().front()->hash()));
  REQUIRE_FALSE(provenance.empty());
  CHECK(provenance.mapped() == traceBlockIdentity(*block));
  CHECK(remaining == durable);

  Fixture control("mapNoBodyControl", origin);
  const auto noBody = control.apply(*control.makeBlock(Address{}, Bytes{}));
  REQUIRE(noBody.succeeded);
  CHECK(control.chain.state().getNativeBalance(sender) == balance - uint256_t(noBody.gasUsed) * FeeProfile::price);
  // The no-body call advances the same outer nonce. Normalize the fee only,
  // then compare every certified snapshot row, including the manifest digest.
  control.chain.state().setBalance(sender, balance - uint256_t(receipt.gasUsed) * FeeProfile::price);
  const auto expectedState = actual.snapshotRows();
  CHECK(control.snapshotRows() == expectedState);

  Fixture replay("mapMixedReplay", origin);
  const auto replayBefore = replay.durable();
  REQUIRE_FALSE(replay.apply(*block).succeeded);
  CHECK(replay.events() == logs);
  CHECK(replay.snapshotRows() == expectedState);
  checkReplayIndexes(replay, replayBefore, actual, *block);
}

TEST_CASE("Map changes made by either simulation method are discarded", "[regression][map-host]") {
  Fixture fixture("mapSimulation");
  checkSimulation(fixture, initialMap(), 1);
}

TEST_CASE("Committed map state replays and survives continuation in a fresh process",
          "[regression][map-host]") {
  Fixture fixture("mapPersist");
  const auto origin = fixture.root + "/origin";
  fixture.chain.state().saveSnapshot(origin);
  const auto committed = fixture.makeBlock(probeAddress, changeInput(1));
  const auto receipt = fixture.apply(*committed);
  REQUIRE(receipt.succeeded);
  const auto baseline = nextMap(initialMap(), 1);
  fixture.checkMap(baseline);
  fixture.checkPersistedMap(baseline);

  Fixture replay("mapCommitReplay", origin);
  const auto replayBefore = replay.durable();
  REQUIRE(replay.apply(*committed).succeeded);
  replay.checkMap(baseline);
  CHECK(replay.events() == fixture.events());
  CHECK(replay.snapshotRows() == fixture.snapshotRows());
  checkReplayIndexes(replay, replayBefore, fixture, *committed);

  const auto snapshot = fixture.root + "/fresh-start";
  fixture.chain.state().saveSnapshot(snapshot);
  const auto continuationEvent = continuedExecution(fixture, baseline);
  const auto expected = fixture.root + "/continuation";
  fixture.chain.state().saveSnapshot(expected);
  const auto metadata = fixture.root + "/fresh.json";
  {
    std::ofstream out(metadata);
    REQUIRE(out.good());
    out << json{{"snapshot", snapshot}, {"expected", expected}, {"baseline", baseline},
                {"event", continuationEvent}};
    REQUIRE(out.good());
  }

  const auto report = fixture.root + "/fresh-child.junit.xml";
  REQUIRE(::setenv("BDK_MAP_RESTORE", metadata.c_str(), 1) == 0);
  const auto pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::execl("/proc/self/exe", "bdkd-tests", "[map-host-child]", "--reporter", "junit", "--out",
            report.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status = 0;
  const auto waited = ::waitpid(pid, &status, 0);
  ::unsetenv("BDK_MAP_RESTORE");
  REQUIRE(waited == pid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  std::ifstream childReport(report);
  REQUIRE(childReport.good());
  const std::string xml((std::istreambuf_iterator<char>(childReport)), std::istreambuf_iterator<char>());
  CHECK(xml.find("Fresh process map snapshot child") != std::string::npos);
  CHECK(xml.find("failures=\"0\"") != std::string::npos);
}

TEST_CASE("Fresh process map snapshot child", "[.][map-host-child]") {
  const auto* path = std::getenv("BDK_MAP_RESTORE");
  REQUIRE(path != nullptr);
  std::ifstream input(path);
  REQUIRE(input.good());
  const auto metadata = json::parse(input);
  Fixture fixture("mapFreshProcess", metadata.at("snapshot").get<std::string>());
  CHECK(continuedExecution(fixture, metadata.at("baseline").get<Model>()) == metadata.at("event"));
  CHECK(fixture.snapshotRows() == readRows(metadata.at("expected").get<std::string>()));
}

TEST_CASE("Map snapshot resource sample uses 1024 entries and 32 mutable aliases",
          "[regression][map-host]") {
  constexpr size_t count = 1024;
  constexpr size_t aliases = 32;
  SafeUnorderedMap<std::string, uint64_t> map;
  for (size_t i = 0; i < count; ++i) map.try_emplace("key-" + std::to_string(i), uint64_t(i));
  map.commit();

  rusage before{}, after{};
  REQUIRE(::getrusage(RUSAGE_SELF, &before) == 0);
  const auto start = std::chrono::steady_clock::now();
  for (size_t i = 0; i < aliases; ++i) {
    const auto found = map.find("key-" + std::to_string(i));
    REQUIRE(found != map.cend());
    ++found->second;
  }
  map.revert();
  const auto duration = std::chrono::steady_clock::now() - start;
  REQUIRE(::getrusage(RUSAGE_SELF, &after) == 0);
  const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
  const auto highWaterGrowthKiB = after.ru_maxrss - before.ru_maxrss;
  const auto root = SDKTestSuite::createTestDumpPath("mapResource");
  std::ofstream sample(root + "/resource.json");
  REQUIRE(sample.good());
  sample << json{{"entries", count}, {"aliases", aliases}, {"elapsed_us", elapsedUs},
                 {"process_peak_rss_growth_kib", highWaterGrowthKiB}}.dump(2) << '\n';
  REQUIRE(sample.good());
  CHECK(duration < std::chrono::seconds(5));
  CHECK(highWaterGrowthKiB <= 64 * 1024);
  CHECK(map.size() == count);
  for (size_t i = 0; i < count; ++i) CHECK(std::as_const(map).at("key-" + std::to_string(i)) == i);
}
