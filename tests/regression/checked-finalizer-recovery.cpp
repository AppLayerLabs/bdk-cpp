#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/common.h"
#include "utils/db.h"
#include "utils/eventsdb.h"
#include "utils/options.h"
#include "utils/randomgen.h"
#include "utils/safehash.h"
#include "contract/calltracer.h"
#include "contract/event.h"
#define private public
#include "core/storage.h"
#undef private
#include "contract/contracthost.h"
#include "contract/variables/safemultiset.h"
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
#include <utility>
#include <vector>

extern char** environ;

namespace {

const PrivKey signerKey(Hash(uint256_t(4)));
const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Address recipient(Hex::toBytes("0xac00000000000000000000000000000000000001"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address proposer(Comet::getCometAddressFromPubKey(validator));

Options indexedOptions(const std::string& root, IndexingMode mode = IndexingMode::RPC) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(),
    base.getEventBlockCap(), base.getEventLogCap(), base.getStateDumpTrigger(),
    mode, base.getCometBFT());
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
  const auto options = indexedOptions(root, IndexingMode::RPC_TRACE);
  Blockchain chain(options, "checked-finalizer-fault");
  chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
  chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  const auto token = generateContractAddress(uint64_t(0), signer);
  const auto deployment = calldata("createNewERC20Contract(string,string,uint8,uint256)",
    ABI::Encoder::encodeData(std::string("Storage fixture"), std::string("STR"), uint8_t(18), uint256_t(100)));
  const auto deployTx = signedCall(options, ProtocolContractAddresses.at("ContractManager"), 0, deployment);
  apply(chain, block(1, {deployTx}));
  const auto trace = [&](const Hash& hash) {
    return chain.debug_traceTransaction({
      {"params", json::array({hash.hex(true).get(), json{{"tracer", "callTracer"}}})}
    });
  };
  const auto appliedTrace = trace(deployTx->hash());
  REQUIRE(appliedTrace.is_object());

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
  for (const auto& tx : transfers.getTxs()) {
    REQUIRE(chain.storage().getCallTrace(tx->hash()).has_value());
    CHECK(trace(tx->hash()).is_null());
  }
  CHECK(trace(deployTx->hash()) == appliedTrace);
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

namespace {

template <typename Undo>
concept AdmissibleUndo = requires(int& value, Undo undo) {
  transactional::BasicTransactional(value, undo);
};

static_assert(AdmissibleUndo<decltype([](int&) noexcept {})>);
static_assert(!AdmissibleUndo<decltype([](int&) {})>);
static_assert(std::is_nothrow_destructible_v<ContractHost>);

struct CopyProbe {
  inline static bool failNextCopy = false;
  int value;
  explicit CopyProbe(int value) : value(value) {}
  CopyProbe(const CopyProbe& other) : value(other.value) {
    if (std::exchange(failNextCopy, false)) throw std::bad_alloc();
  }
  bool operator<(const CopyProbe& other) const noexcept { return value < other.value; }
};

struct RollbackProbe : SafeBase {
  bool& attempted;
  bool shouldThrow;

  RollbackProbe(bool& attempted, bool shouldThrow) : attempted(attempted), shouldThrow(shouldThrow) {}

  void applyCommit() noexcept override {}

  void revert() override {
    attempted = true;
    if (shouldThrow) throw std::bad_alloc();
  }
};

struct LocalExecution {
  Blockchain chain;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context;

  explicit LocalExecution(const Options& options)
    : chain(options, "checked-finalizer-native"),
      context(ExecutionContext::Builder().storage(slots).accounts(accounts)
        .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
        .blockNumber(1).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
        .txOrigin(signer).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(options.getChainID()))
        .txGasPrice(FeeProfile::price).build()) {
    context.createAccount(signer).setBalance(9);
    context.commit();
  }
};

} // namespace

TEST_CASE("Every native preparation precedes journal publication",
          "[checked-finalizer-native-prepare]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerNativePrepare");
  LocalExecution fixture(indexedOptions(root));
  SafeUint_t<256> first(uint256_t(3));
  SafeMultiSet<CopyProbe> second{CopyProbe(11)};

  {
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, fixture.context);
    Gas gas(200'000);
    host.stage(EncodedCallMessage(signer, recipient, gas, uint256_t(7), Bytes{}));
    first = uint256_t(19);
    second.emplace(27);
    host.registerVariableUse(first);
    host.registerVariableUse(second);
    CopyProbe::failNextCopy = true;
    CHECK_THROWS_AS(host.finalize(ContractHost::Outcome::Success), std::bad_alloc);
    CHECK(first.get() == 19);
    CHECK(second.size() == 2);
    CHECK(fixture.context.getAccount(recipient).getBalance() == 7);
  }

  CHECK(first.get() == 3);
  REQUIRE(second.size() == 1);
  CHECK(second.cbegin()->value == 11);
  CHECK(fixture.context.getAccount(signer).getBalance() == 9);
  CHECK_FALSE(fixture.context.accountExists(recipient));
}

TEST_CASE("A native restoration fault drains the remaining undo records and requires recovery",
          "[checked-finalizer-native-rollback]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerNativeRollback");
  LocalExecution fixture(indexedOptions(root));
  bool firstReverted = false;
  bool failedRevertAttempted = false;
  bool recoveryRequired = false;
  RollbackProbe first(firstReverted, false);
  RollbackProbe second(failedRevertAttempted, true);

  {
    ContractHost host(nullptr, fixture.chain.storage(), Hash{}, fixture.context,
                      ContractHost::ExecutionMode::IncludedTransaction, &recoveryRequired);
    Gas gas(200'000);
    host.stage(EncodedCallMessage(signer, recipient, gas, uint256_t(7), Bytes{}));
    host.registerVariableUse(first);
    host.registerVariableUse(second);
    CHECK_THROWS_WITH(host.finalize(ContractHost::Outcome::Failure),
      Catch::Matchers::ContainsSubstring("Native variable rollback failed"));
  }

  CHECK(firstReverted);
  CHECK(failedRevertAttempted);
  CHECK(recoveryRequired);
  CHECK(fixture.context.getAccount(signer).getBalance() == 9);
  CHECK_FALSE(fixture.context.accountExists(recipient));
}

TEST_CASE("A required trace or metadata write error leaves the block unpublished",
          "[checked-finalizer-db-fault]") {
  const auto mode = GENERATE(IndexingMode::RPC, IndexingMode::RPC_TRACE);
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerDbFault");
  const auto options = indexedOptions(root, mode);
  Blockchain chain(options, "checked-finalizer-db-fault");
  chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
  chain.state().setBalance(signer, uint256_t("1000000000000000000000"));

  const auto tx = signedCall(options, recipient, 0, Bytes{});
  const auto finalized = block(1, {tx});
  std::vector<bool> succeeded;
  std::vector<uint64_t> gas;
  std::vector<CometValidatorUpdate> updates;
  {
    DB::StatusInjection fault(chain.storage().blocksDb_, "put",
      rocksdb::Status::IOError("fixture auxiliary write failed"));
    CHECK_THROWS_WITH(chain.state().processBlock(finalized, succeeded, gas, updates),
      Catch::Matchers::ContainsSubstring("fixture auxiliary write failed"));
  }
  CHECK(succeeded.empty());
  CHECK(gas.empty());
  CHECK(updates.empty());
  CHECK(chain.state().getHeight() == 0);
  CHECK_THROWS_WITH(chain.state().getNativeNonce(signer),
    Catch::Matchers::ContainsSubstring("requires recovery"));
  CHECK_THROWS_WITH(chain.state().getNativeBalance(recipient),
    Catch::Matchers::ContainsSubstring("requires recovery"));
  CHECK_FALSE(chain.storage().getTxAdditionalData(tx->hash()).has_value());
  CHECK_FALSE(chain.storage().getCallTrace(tx->hash()).has_value());
  if (mode == IndexingMode::RPC) {
    // The metadata write failed after settlement. The next nonce must not
    // be accepted against the partially applied in-memory account.
    const auto next = signedCall(options, recipient, 1, Bytes{});
    CHECK_FALSE(chain.state().validateTransaction(*next, false));
    ProposalModel model;
    CHECK_FALSE(chain.state().validateProposalTransaction(*next, model));
    CHECK(model.senders.empty());

    int64_t gasWanted = 0;
    bool accepted = true;
    chain.checkTx(next->rlpSerialize(), false, gasWanted, accepted);
    CHECK_FALSE(accepted);
    CHECK(chain.getUnconfirmedTx(next->hash()) == nullptr);
  }
}

TEST_CASE("A block event replacement is visible only after commit",
          "[checked-finalizer-event-visibility]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerEventVisibility");
  EventsDB events(root + "/events/");
  const Hash blockHash(uint256_t(1));
  const Hash txHash(uint256_t(2));
  const Hash topic(uint256_t(3));
  const Event before(0, txHash, 0, blockHash, 1, recipient, Bytes{1}, {topic}, false);
  const Event after(0, txHash, 0, blockHash, 1, recipient, Bytes{2}, {topic}, false);
  EventsDB::Filters filters;
  filters.blockHash = blockHash;
  events.putEvent(before);

  const auto checkVisible = [&](const Bytes& expected) {
    const auto rows = events.getEvents(filters, 10);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].getLogIndex() == 0);
    CHECK(rows[0].getData() == expected);
  };
  const View<Bytes> blockIdentity(blockHash.data(), blockHash.size());
  {
    EventsDB::BlockWriter abandoned(events, 1);
    abandoned.putEvent(after);
    checkVisible(Bytes{1});
  }
  checkVisible(Bytes{1});

  // An independent reader keeps SQLite's shared lock until its statement
  // closes, so the writer's commit fails while the previous rows stay visible.
  {
    SQLite::Database reader(root + "/events/events.db3", SQLite::OPEN_READONLY);
    SQLite::Statement read(reader, "SELECT data FROM events");
    REQUIRE(read.executeStep());
    EventsDB::BlockWriter blocked(events, 1);
    blocked.putEvent(after);
    CHECK_THROWS_AS(blocked.commit(&blockHash), SQLite::Exception);
  }
  checkVisible(Bytes{1});
  CHECK_FALSE(events.hasAppliedTraceBlock(1, blockIdentity));

  EventsDB::BlockWriter committed(events, 1);
  committed.putEvent(after);
  committed.commit(&blockHash);
  checkVisible(Bytes{2});
  CHECK(events.hasAppliedTraceBlock(1, blockIdentity));
  CHECK_FALSE(events.hasAppliedTraceBlock(2, blockIdentity));
}

TEST_CASE("Replay overwrites trace and receipt metadata with the same bytes",
          "[checked-finalizer-aux-replay]") {
  const auto root = SDKTestSuite::createTestDumpPath("checkedFinalizerAuxReplay");
  const auto options = indexedOptions(root, IndexingMode::RPC_TRACE);
  const auto prior = root + "/before-call";
  const auto tx = signedCall(options, recipient, 0, Bytes{});
  const auto finalized = block(2, {tx});
  std::vector<uint64_t> originalGas;
  Bytes trace;
  Bytes metadata;
  {
    Blockchain original(options, "checked-finalizer-aux-original");
    original.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
    original.state().setBalance(signer, uint256_t("1000000000000000000000"));
    apply(original, block(1, {}));
    original.state().saveSnapshot(prior);
    originalGas = apply(original, finalized);
    DB& db = original.storage().blocksDb_;
    trace = db.get(tx->hash(), DBPrefix::txToCallTrace);
    metadata = db.get(tx->hash(), DBPrefix::txToAdditionalData);
    REQUIRE_FALSE(trace.empty());
    REQUIRE_FALSE(metadata.empty());
  }

  Blockchain replayed(options, "checked-finalizer-aux-replay");
  replayed.state().loadSnapshot(prior, false);
  CHECK(apply(replayed, finalized) == originalGas);
  DB& db = replayed.storage().blocksDb_;
  CHECK(db.get(tx->hash(), DBPrefix::txToCallTrace) == trace);
  CHECK(db.get(tx->hash(), DBPrefix::txToAdditionalData) == metadata);
  CHECK(db.getBatch(DBPrefix::txToCallTrace).size() == 1);
  CHECK(db.getBatch(DBPrefix::txToAdditionalData).size() == 1);
  CHECK(replayed.state().getNativeNonce(signer) == 1);
  CHECK(replayed.state().getHeight() == 2);
}
