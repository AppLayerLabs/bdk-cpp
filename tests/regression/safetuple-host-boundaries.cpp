#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/templates/simplecontract.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

// Test-only native caller. It creates a production SimpleContract through the
// admitted host path, then calls its real setTuple method in a nested frame.
class TupleCaller final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  TupleCaller(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("TupleCaller", self, creator, chain) { registerContractFunctions(); }
  TupleCaller(const Address& self, const DB& db) : DynamicContract(self, db) {
    registerContractFunctions();
  }
  Address createSimple() {
    return callCreateContract<SimpleContract>(std::string("ordinary"), uint256_t(3),
      std::make_tuple(std::string("first"), uint256_t(7)));
  }
  std::tuple<std::string, uint256_t> change(const std::tuple<std::string, uint256_t>& value, const bool& cancel) {
    // Native contract accounts start at nonce 1 before their first creation.
    const Address simple = generateContractAddress(uint64_t(1), getContractAddress());
    callContractFunction(simple, &SimpleContract::setTuple, value);
    if (cancel) throw DynamicException("tuple caller cancelled after nested setTuple");
    return callContractViewFunction(simple, &SimpleContract::getTuple);
  }
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<TupleCaller>(std::vector<std::string>{},
        std::make_tuple("createSimple", &TupleCaller::createSimple, FunctionTypes::NonPayable,
          std::vector<std::string>{}),
        std::make_tuple("change", &TupleCaller::change, FunctionTypes::NonPayable,
          std::vector<std::string>{"value", "cancel"}));
    });
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("createSimple", &TupleCaller::createSimple, FunctionTypes::NonPayable, this),
      std::make_tuple("change", &TupleCaller::change, FunctionTypes::NonPayable, this));
  }
};

namespace {
using Model = std::tuple<std::string, uint256_t>;
using Rows = std::map<Bytes, Bytes>;
const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address callerAddress = generateContractAddress(uint64_t(0), sender);
const Address simpleAddress = generateContractAddress(uint64_t(1), callerAddress);
const Model initial{std::string("first"), uint256_t(7)};
const Model changed{std::string("second"), uint256_t(29)};
const Model changedAgain{std::string("third"), uint256_t(51)};

Bytes selector(const std::string& signature) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(hash.begin(), hash.begin() + 4);
}
Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  auto result = selector(signature); Utils::appendBytes(result, args); return result;
}
Bytes changeInput(const Model& value, bool cancel) {
  return calldata("change((string,uint256),bool)", ABI::Encoder::encodeData(value, cancel));
}
void install() {
  TupleCaller::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "TupleCaller", [] { TupleCaller::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<TupleCaller>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<TupleCaller>(address, db);
    }});
}
Options traceOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}
Rows rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly); Rows result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}
Bytes fullKey(Bytes prefix, const auto& suffix) {
  Utils::appendBytes(prefix, suffix); return prefix;
}
struct Fixture {
  const std::string root;
  const Options options;
  Blockchain chain;
  unsigned sequence = 0;
  explicit Fixture(const std::string& name, const std::optional<std::string>& snapshot = std::nullopt)
    : root((install(), SDKTestSuite::createTestDumpPath(name))), options(traceOptions(root)), chain(options, name) {
    if (snapshot) chain.state().loadSnapshot(*snapshot, false);
    else {
      chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
      chain.state().setBalance(sender, uint256_t("1000000000000000000000"));
      REQUIRE(apply(*block(ProtocolContractAddresses.at("ContractManager"),
        selector("createNewTupleCallerContract()"))).succeeded);
      REQUIRE(apply(*block(callerAddress, selector("createSimple()"))).succeeded);
    }
    REQUIRE_FALSE(chain.state().getContractCode(callerAddress).empty());
    REQUIRE_FALSE(chain.state().getContractCode(simpleAddress).empty());
  }
  std::shared_ptr<FinalizedBlock> block(std::optional<Address> to, const Bytes& input) {
    const uint64_t height = chain.state().getHeight() + 1;
    TxBlock tx(to, sender, input, options.getChainID(), chain.state().getNativeNonce(sender),
      0, FeeProfile::price, FeeProfile::price, 2'000'000, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height > 1 ? Hash(uint256_t(height + 199)) : Hash{}, Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height + 200)), Hash{});
  }
  TxAdditionalData apply(const FinalizedBlock& block) {
    std::vector<bool> ok; std::vector<uint64_t> gas; std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, ok, gas, updates);
    REQUIRE(ok.size() == 1); REQUIRE(gas.size() == 1);
    auto receipt = chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(receipt.has_value());
    CHECK(receipt->succeeded == ok.front()); CHECK(receipt->gasUsed == gas.front());
    CHECK(receipt->gasUsed > 0); return *receipt;
  }
  json request(const Address& to, const Bytes& input) const {
    return json{{"params", json::array({json{{"from", sender.hex(true).get()},
      {"to", to.hex(true).get()}, {"data", Hex::fromBytes(input, true).get()}, {"gas", "0x1e8480"}}, "latest"})}};
  }
  Bytes call(const Address& to, const Bytes& input) {
    return Hex::toBytes(chain.eth_call(request(to, input)).get<std::string>());
  }
  void checkTuple(const Model& expected) {
    const auto actual = call(simpleAddress, selector("getTuple()"));
    CHECK(actual == ABI::Encoder::encodeData(expected));
    CHECK(std::get<0>(ABI::Decoder::decodeData<Model>(actual)) == expected);
  }
  Rows snapshotRows() {
    const auto path = root + "/observation-" + std::to_string(sequence++);
    chain.state().saveSnapshot(path); return rows(path);
  }
  Rows durable() const { return rows(root + "/blocksDb/"); }
  json events() {
    auto result = json::array();
    for (const auto& event : chain.storage().events().getEvents({}, 100)) result.push_back(event.serializeForRPC());
    return result;
  }
  void checkStored(const Model& expected) {
    const auto snapshot = snapshotRows();
    const Bytes prefix = fullKey(DBPrefix::contracts, simpleAddress);
    const auto name = snapshot.find(fullKey(prefix, StrConv::stringToBytes("tuple_name")));
    const auto number = snapshot.find(fullKey(prefix, StrConv::stringToBytes("tuple_number")));
    REQUIRE(name != snapshot.end()); REQUIRE(number != snapshot.end());
    CHECK(name->second == StrConv::stringToBytes(std::get<0>(expected)));
    const auto expectedNumber = UintConv::uint256ToBytes(std::get<1>(expected));
    CHECK(number->second == Bytes(expectedNumber.begin(), expectedNumber.end()));
  }
  template<class Operation> void discarded(Operation op) {
    const auto state = snapshotRows(), db = durable(); const auto logs = events();
    const auto inventory = chain.state().simulationInventoryForTest();
    const auto membership = chain.state().getCppContracts();
    op();
    CHECK(snapshotRows() == state); CHECK(durable() == db); CHECK(events() == logs);
    CHECK(chain.state().simulationInventoryForTest() == inventory);
    CHECK(chain.state().getCppContracts() == membership);
  }
};
void expectCancellation(const auto& operation) {
  try { operation(); FAIL("Expected native cancellation"); }
  catch (const VMExecutionError& error) {
    CHECK(error.message().find("tuple caller cancelled after nested setTuple") != std::string_view::npos);
  }
}
void checkSimulation(Fixture& fixture, const Model& baseline) {
  fixture.discarded([&] {
    CHECK(fixture.call(callerAddress, changeInput(changed, false)) == ABI::Encoder::encodeData(changed));
  });
  fixture.discarded([&] { CHECK_NOTHROW(fixture.chain.eth_estimateGas(fixture.request(callerAddress, changeInput(changed, false)))); });
  fixture.discarded([&] { expectCancellation([&] { (void)fixture.call(callerAddress, changeInput(changed, true)); }); });
  fixture.discarded([&] { expectCancellation([&] { (void)fixture.chain.eth_estimateGas(fixture.request(callerAddress, changeInput(changed, true))); }); });
  fixture.checkTuple(baseline);
}
json continueExecution(Fixture& fixture, const Model& baseline) {
  fixture.checkTuple(baseline); fixture.checkStored(baseline);
  const auto before = fixture.events().size();
  const auto failed = fixture.apply(*fixture.block(callerAddress, changeInput(changedAgain, true)));
  REQUIRE_FALSE(failed.succeeded); fixture.checkTuple(baseline);
  CHECK(fixture.events().size() == before);
  checkSimulation(fixture, baseline);
  const auto success = fixture.apply(*fixture.block(callerAddress, changeInput(changedAgain, false)));
  REQUIRE(success.succeeded); fixture.checkTuple(changedAgain); fixture.checkStored(changedAgain);
  const auto logs = fixture.events(); REQUIRE(logs.size() == before + 1);
  CHECK(logs.back().at("address") == Address::checksum(simpleAddress));
  CHECK(logs.back().at("transactionHash") == success.hash.hex(true).get());
  CHECK(logs.back().at("topics").size() == 2);
  CHECK(logs.back().at("topics").at(0) ==
    Utils::sha3(StrConv::stringToBytes("tupleChanged((string,uint256))")).hex(true).get());
  CHECK(logs.back().at("data") == Hex::fromBytes(Bytes{}, true).get());
  return logs.back();
}
} // namespace

TEST_CASE("Admitted SimpleContract tuple mutation is undone by an outer native failure",
  "[regression][tuple-host]") {
  Fixture actual("tupleNativeFailure"); actual.checkTuple(initial); actual.checkStored(initial);
  const auto origin = actual.root + "/origin"; actual.chain.state().saveSnapshot(origin);
  const auto logs = actual.events(); const auto durable = actual.durable();
  const auto balance = actual.chain.state().getNativeBalance(sender);
  const auto nonce = actual.chain.state().getNativeNonce(sender);
  const auto inventory = actual.chain.state().simulationInventoryForTest();
  const auto members = actual.chain.state().getCppContracts();
  const auto block = actual.block(callerAddress, changeInput(changed, true));
  const auto receipt = actual.apply(*block); REQUIRE_FALSE(receipt.succeeded);
  actual.checkTuple(initial); actual.checkStored(initial);
  CHECK(actual.chain.state().getNativeNonce(sender) == nonce + 1);
  CHECK(actual.chain.state().getNativeBalance(sender) == balance - uint256_t(receipt.gasUsed) * FeeProfile::price);
  CHECK(actual.chain.state().simulationInventoryForTest() == inventory);
  CHECK(actual.chain.state().getCppContracts() == members); CHECK(actual.events() == logs);
  const auto trace = actual.chain.storage().getCallTrace(receipt.hash); REQUIRE(trace.has_value());
  CHECK(trace->status == trace::CallStatus::EXECUTION_REVERTED);
  REQUIRE(trace->calls.size() == 1); CHECK(trace->calls.front().to == simpleAddress);
  CHECK(trace->calls.front().status == trace::CallStatus::SUCCEEDED);
  auto remaining = actual.durable();
  auto receiptRow = remaining.extract(fullKey(DBPrefix::txToAdditionalData, receipt.hash));
  auto traceRow = remaining.extract(fullKey(DBPrefix::txToCallTrace, receipt.hash));
  auto provenanceRow = remaining.extract(fullKey(DBPrefix::txToTraceBlock,
    block->getTxs().front()->hash()));
  REQUIRE_FALSE(receiptRow.empty());
  REQUIRE_FALSE(traceRow.empty());
  REQUIRE_FALSE(provenanceRow.empty());
  auto expectedIdentity = Utils::makeBytes(UintConv::uint64ToBytes(block->getNHeight()));
  Utils::appendBytes(expectedIdentity, block->getHash());
  CHECK(provenanceRow.mapped() == expectedIdentity);
  CHECK(remaining == durable);
  Fixture control("tupleNoBody", origin);
  const auto empty = control.apply(*control.block(Address{}, Bytes{})); REQUIRE(empty.succeeded);
  control.chain.state().setBalance(sender, balance - uint256_t(receipt.gasUsed) * FeeProfile::price);
  const auto expectedState = actual.snapshotRows(); CHECK(control.snapshotRows() == expectedState);
  Fixture replay("tupleFailureReplay", origin);
  auto expectedReplay = replay.durable();
  REQUIRE(expectedReplay.insert(std::move(receiptRow)).inserted);
  REQUIRE(expectedReplay.insert(std::move(traceRow)).inserted);
  REQUIRE(expectedReplay.emplace(provenanceRow.key(), expectedIdentity).second);
  REQUIRE_FALSE(replay.apply(*block).succeeded); replay.checkTuple(initial);
  CHECK(replay.durable() == expectedReplay);
  CHECK(replay.events() == logs); CHECK(replay.snapshotRows() == expectedState);
}

TEST_CASE("Tuple simulations discard successful and failed nested mutations", "[regression][tuple-host]") {
  Fixture fixture("tupleSimulation"); checkSimulation(fixture, initial);
}

TEST_CASE("Committed SimpleContract tuple survives replay and fresh process continuation", "[regression][tuple-host]") {
  Fixture fixture("tupleCommit");
  const auto origin = fixture.root + "/origin"; fixture.chain.state().saveSnapshot(origin);
  const auto block = fixture.block(callerAddress, changeInput(changed, false));
  REQUIRE(fixture.apply(*block).succeeded); fixture.checkTuple(changed); fixture.checkStored(changed);
  Fixture replay("tupleCommitReplay", origin);
  REQUIRE(replay.apply(*block).succeeded); replay.checkTuple(changed); replay.checkStored(changed);
  CHECK(replay.events() == fixture.events()); CHECK(replay.snapshotRows() == fixture.snapshotRows());
  const auto snapshot = fixture.root + "/fresh-start"; fixture.chain.state().saveSnapshot(snapshot);
  const auto event = continueExecution(fixture, changed);
  const auto expected = fixture.root + "/continuation"; fixture.chain.state().saveSnapshot(expected);
  const auto metadata = fixture.root + "/fresh.json";
  { std::ofstream out(metadata); REQUIRE(out.good());
    out << json{{"snapshot", snapshot}, {"expected", expected}, {"event", event}}; REQUIRE(out.good()); }
  const auto report = fixture.root + "/fresh-child.junit.xml";
  REQUIRE(::setenv("BDK_TUPLE_RESTORE", metadata.c_str(), 1) == 0);
  const auto pid = ::fork(); REQUIRE(pid >= 0);
  if (pid == 0) {
    ::execl("/proc/self/exe", "bdkd-tests", "[tuple-host-child]", "--reporter", "junit", "--out",
      report.c_str(), static_cast<char*>(nullptr)); ::_exit(127);
  }
  int status = 0; const auto waited = ::waitpid(pid, &status, 0); ::unsetenv("BDK_TUPLE_RESTORE");
  REQUIRE(waited == pid); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status) == 0);
  std::ifstream childReport(report); REQUIRE(childReport.good());
  const std::string xml((std::istreambuf_iterator<char>(childReport)), std::istreambuf_iterator<char>());
  CHECK(xml.find("Fresh process tuple snapshot child") != std::string::npos);
  CHECK(xml.find("failures=\"0\"") != std::string::npos);
}

TEST_CASE("Fresh process tuple snapshot child", "[.][tuple-host-child]") {
  const auto* path = std::getenv("BDK_TUPLE_RESTORE"); REQUIRE(path != nullptr);
  std::ifstream input(path); REQUIRE(input.good()); const auto metadata = json::parse(input);
  Fixture fixture("tupleFreshProcess", metadata.at("snapshot").get<std::string>());
  CHECK(continueExecution(fixture, changed) == metadata.at("event"));
  CHECK(fixture.snapshotRows() == rows(metadata.at("expected").get<std::string>()));
}
