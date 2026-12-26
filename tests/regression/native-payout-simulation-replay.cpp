#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "utils/uintconv.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

class PayoutReplayProbe final : public DynamicContract {
  SafeUint256_t calls_;
public:
  using ConstructorArguments = std::tuple<>;
  PayoutReplayProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("PayoutReplayProbe", self, creator, chainId), calls_(this) {
    calls_.commit();
    registerContractFunctions();
    calls_.enableRegister();
  }
  PayoutReplayProbe(const Address& self, const DB& db)
    : DynamicContract(self, db), calls_(this) {
    calls_ = UintConv::bytesToUint256(db.get(std::string("calls_"), getDBPrefix()));
    calls_.commit();
    registerContractFunctions();
    calls_.enableRegister();
  }

  uint256_t pay(const Address& recipient) {
    calls_ = calls_.get() + uint256_t(1);
    const auto amount = getValue();
    sendTokens(recipient, amount);
    return getBalance(recipient);
  }

  uint256_t payAndRevert(const Address& recipient) {
    calls_ = calls_.get() + uint256_t(1);
    sendTokens(recipient, getValue());
    throw VMExecutionError(-32000, "forced enclosing native failure", Bytes{});
  }

  void payVoid(const Address& recipient) {
    calls_ = calls_.get() + uint256_t(1);
    sendTokens(recipient, getValue());
  }

  DBBatch dump() const override {
    DBBatch batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("calls_"), UintConv::uint256ToBytes(calls_.get()), getDBPrefix());
    return batch;
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<PayoutReplayProbe>(std::vector<std::string>{},
        std::make_tuple("pay", &PayoutReplayProbe::pay, FunctionTypes::Payable,
                        std::vector<std::string>{"recipient"}),
        std::make_tuple("payAndRevert", &PayoutReplayProbe::payAndRevert,
                        FunctionTypes::Payable, std::vector<std::string>{"recipient"}),
        std::make_tuple("payVoid", &PayoutReplayProbe::payVoid,
                        FunctionTypes::Payable, std::vector<std::string>{"recipient"}));
    });
  }

private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("pay", &PayoutReplayProbe::pay, FunctionTypes::Payable, this),
      std::make_tuple("payAndRevert", &PayoutReplayProbe::payAndRevert,
                      FunctionTypes::Payable, this),
      std::make_tuple("payVoid", &PayoutReplayProbe::payVoid,
                      FunctionTypes::Payable, this));
  }
};

namespace {

using Rows = std::map<Bytes, Bytes>;
const PrivKey key(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address payer = generateContractAddress(uint64_t(0), sender);
const Address accepting = generateContractAddress(uint64_t(1), sender);
const Address rejecting = generateContractAddress(uint64_t(2), sender);
constexpr uint64_t amount = 17;

void installPayoutFixture() {
  PayoutReplayProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<PayoutReplayProbe>(), [] { PayoutReplayProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<PayoutReplayProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<PayoutReplayProbe>(address, db);
    }});
}

Options traceOptions(const std::string& root) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), IndexingMode::RPC_TRACE, base.getCometBFT());
}

Bytes calldata(const std::string& signature, const Bytes& args = {}) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes result(digest.begin(), digest.begin() + 4);
  Utils::appendBytes(result, args);
  return result;
}

Bytes payment(const Address& recipient) {
  return calldata("pay(address)", ABI::Encoder::encodeData(recipient));
}

Bytes enclosingFailurePayment(const Address& recipient) {
  return calldata("payAndRevert(address)", ABI::Encoder::encodeData(recipient));
}

Bytes voidPayment(const Address& recipient) {
  return calldata("payVoid(address)", ABI::Encoder::encodeData(recipient));
}

Bytes receiverInit(bool reject) {
  // Record CALLVALUE in storage and emit it as log data. The rejecting
  // receiver performs the same work before explicitly declining payment.
  Bytes runtime{0x34, 0x5f, 0x55, 0x34, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xa0};
  if (reject) Utils::appendBytes(runtime, Bytes{0x5f, 0x5f, 0xfd});
  else runtime.push_back(0x00);
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  return init;
}

Bytes creationReceiverInit() {
  // CALLVALUE enters storage slot zero. CREATE executes a one-byte STOP
  // initcode from zeroed memory, stores its returned address at slot one and
  // emits that full word in LOG0 for independent receipt/snapshot comparison.
  Bytes runtime{0x34,0x5f,0x55,0x60,0x01,0x5f,0x5f,0xf0,
                0x60,0x01,0x55,0x60,0x01,0x54,0x5f,0x52,
                0x60,0x20,0x5f,0xa0,0x00};
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60,size,0x60,0x0a,0x5f,0x39,0x60,size,0x5f,0xf3};
  Utils::appendBytes(init,runtime);
  return init;
}

Rows rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Rows result;
  for (const auto& entry : db.getBatch(Bytes{})) result.emplace(entry.key, entry.value);
  return result;
}

uint256_t persistedCalls(const Rows& image) {
  const Bytes suffix = StrConv::stringToBytes("calls_");
  for (const auto& [key, value] : image) {
    if (key.size() >= suffix.size() &&
        std::equal(suffix.begin(), suffix.end(), key.end() - suffix.size()))
      return UintConv::bytesToUint256(value);
  }
  FAIL("Native payout probe's SafeUint calls_ row is absent from snapshot");
  return 0;
}

Bytes fullKey(Bytes prefix, const auto& suffix) {
  Utils::appendBytes(prefix, suffix);
  return prefix;
}

Bytes paymentWord() {
  Bytes word(32, 0);
  word.back() = static_cast<uint8_t>(amount);
  return word;
}

struct PayoutChain : Blockchain {
  using Blockchain::Blockchain;
  void cache(const std::shared_ptr<const FinalizedBlock>& block) {
    fbCache_.insert(block);
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{block->getNHeight(), i});
    }
  }
};

struct PayoutReplay {
  const std::string root;
  const Options options;
  PayoutChain chain;
  unsigned sequence = 0;

  explicit PayoutReplay(const std::string& name, const std::optional<std::string>& snapshot = std::nullopt)
    : root((installPayoutFixture(), SDKTestSuite::createTestDumpPath(name))),
      options(traceOptions(root)), chain(options, name) {
    if (snapshot) {
      chain.state().loadSnapshot(*snapshot, false);
    } else {
      chain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});
      chain.state().setBalance(sender, uint256_t("1000000000000000000000"));
      const auto& manager = ProtocolContractAddresses.at("ContractManager");
      REQUIRE(apply(*block(manager, calldata("createNewPayoutReplayProbeContract()"))).succeeded);
      REQUIRE(apply(*block(std::nullopt, receiverInit(false))).succeeded);
      REQUIRE(apply(*block(std::nullopt, receiverInit(true))).succeeded);
    }
    for (const auto& address : {payer, accepting, rejecting}) {
      REQUIRE_FALSE(chain.state().getContractCode(address).empty());
    }
  }

  std::shared_ptr<FinalizedBlock> block(std::optional<Address> target, const Bytes& input, uint256_t value = 0) {
    const uint64_t height = chain.state().getHeight() + 1;
    TxBlock tx(target, sender, input, options.getChainID(), chain.state().getNativeNonce(sender),
               value, FeeProfile::price, FeeProfile::price, 2'000'000, key, {});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height > 1 ? Hash(uint256_t(height + 299)) : Hash{}, Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height + 300)), Hash{});
  }

  TxAdditionalData apply(const FinalizedBlock& block) {
    std::vector<bool> success;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, success, gas, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(gas.size() == 1);
    auto receipt = chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(receipt.has_value());
    CHECK(receipt->hash == block.getTxs().front()->hash());
    CHECK(receipt->succeeded == success.front());
    CHECK(receipt->gasUsed == gas.front());
    CHECK(receipt->gasUsed > 0);
    return *receipt;
  }

  json rpcRequest(const Address& recipient) const {
    return json{{"params", json::array({json{{"from", sender.hex(true).get()}, {"to", payer.hex(true).get()},
      {"data", Hex::fromBytes(payment(recipient), true).get()}, {"value", "0x11"}, {"gas", "0x1e8480"}},
      "latest"})}};
  }

  json events() {
    auto result = json::array();
    for (const auto& event : chain.storage().events().getEvents({}, 100)) {
      result.push_back(event.serializeForRPC());
    }
    return result;
  }

  Rows indexes() const { return rows(root + "/blocksDb/"); }

  Rows image() {
    const auto path = root + "/image-" + std::to_string(sequence++);
    chain.state().saveSnapshot(path);
    return rows(path);
  }

  void checkTrace(const TxAdditionalData& receipt, const Address& recipient) {
    const auto trace = chain.storage().getCallTrace(receipt.hash);
    REQUIRE(trace.has_value());
    CHECK(trace->from == sender);
    CHECK(trace->to == payer);
    REQUIRE(trace->calls.size() == 1);
    const auto& callback = trace->calls.front();
    CHECK(callback.from == payer);
    CHECK(callback.to == recipient);
    CHECK(callback.input.empty());
    CHECK(Utils::makeBytes(callback.value) == paymentWord());
    const auto expected = receipt.succeeded ? trace::CallStatus::SUCCEEDED : trace::CallStatus::EXECUTION_REVERTED;
    CHECK(trace->status == expected);
    CHECK(callback.status == expected);
    if (receipt.succeeded) CHECK(trace->output == paymentWord());
  }

  template<class Operation> void discarded(Operation operation) {
    const auto before = image();
    const auto db = indexes();
    const auto logs = events();
    const auto membership = chain.state().getCppContracts();
    const auto inventory = chain.state().simulationInventoryForTest();
    operation();
    CHECK(image() == before);
    CHECK(indexes() == db);
    CHECK(events() == logs);
    CHECK(chain.state().getCppContracts() == membership);
    CHECK(chain.state().simulationInventoryForTest() == inventory);
  }
};

bool rejectTerminal(const Bytes& key, const Bytes&) {
  return key == fullKey(DBPrefix::snapshotMetadata, StrConv::stringToBytes("__END__"));
}

struct ScopedPublicationFault {
  ScopedPublicationFault() { State::setSnapshotWriteFaultPredicateForTest(&rejectTerminal); }
  ~ScopedPublicationFault() { State::clearSnapshotWriteFaultPredicateForTest(); }
};

} // namespace

TEST_CASE("Native payout callbacks execute in both RPC methods and leave no durable changes",
          "[regression][native-payout-replay]") {
  PayoutReplay env("payoutRpc");
  const auto accept = env.rpcRequest(accepting);
  const auto reject = env.rpcRequest(rejecting);
  env.discarded([&] {
    CHECK(Hex::toBytes(env.chain.eth_call(accept).get<std::string>()) == paymentWord());
  });
  env.discarded([&] { CHECK(env.chain.eth_estimateGas(accept).get<std::string>() != "0x0"); });
  env.discarded([&] { CHECK_THROWS_AS(env.chain.eth_call(reject), VMExecutionError); });
  env.discarded([&] { CHECK_THROWS_AS(env.chain.eth_estimateGas(reject), VMExecutionError); });
}

TEST_CASE("Payout callback outcomes survive replay and a failed snapshot publication",
          "[regression][native-payout-replay][native-application][trace-receipt]") {
  const bool reject = GENERATE(false, true);
  CAPTURE(reject);
  const auto suffix = reject ? std::string("Reject") : std::string("Accept");
  const Address& recipient = reject ? rejecting : accepting;
  PayoutReplay actual("nativePayout" + suffix);
  const auto origin = actual.root + "/origin";
  actual.chain.state().saveSnapshot(origin);
  const auto priorSnapshot = rows(origin);
  REQUIRE(persistedCalls(priorSnapshot) == uint256_t(0));
  const auto nonce = actual.chain.state().getNativeNonce(sender);
  const auto balance = actual.chain.state().getNativeBalance(sender);
  const auto db = actual.indexes();
  const auto members = actual.chain.state().getCppContracts();

  const auto signedBlock = actual.block(payer, payment(recipient), amount);
  const auto receipt = actual.apply(*signedBlock);
  actual.chain.cache(signedBlock);
  REQUIRE(receipt.succeeded == !reject);
  actual.checkTrace(receipt, recipient);
  const auto storedTrace = actual.chain.storage().getCallTrace(receipt.hash);
  REQUIRE(storedTrace.has_value());
  const json traceRpcRequest{{"params", json::array({receipt.hash.hex(true).get(), json{{"tracer", "callTracer"}}})}};
  const auto traceJson = actual.chain.debug_traceTransaction(traceRpcRequest);
  CHECK(traceJson == storedTrace->toJson());
  REQUIRE(traceJson.at("calls").size() == 1);
  CHECK(traceJson.at("from") == sender.hex(true).get());
  CHECK(traceJson.at("to") == payer.hex(true).get());
  CHECK(traceJson.at("calls").at(0).at("from") == payer.hex(true).get());
  CHECK(traceJson.at("calls").at(0).at("to") == recipient.hex(true).get());
  CHECK(traceJson.at("calls").at(0).at("value") == Hex::fromBytes(paymentWord(), true).forRPC());
  CHECK(traceJson.at("calls").at(0).contains("error") == reject);
  const json receiptRpcRequest{{"params", json::array({receipt.hash.hex(true).get()})}};
  const auto receiptJson = actual.chain.eth_getTransactionReceipt(receiptRpcRequest);
  REQUIRE(receiptJson.is_object());
  CHECK(receiptJson.at("transactionHash") == receipt.hash.hex(true).get());
  CHECK(receiptJson.at("status") == (reject ? "0x0" : "0x1"));
  CHECK(actual.chain.state().getNativeNonce(sender) == nonce + 1);
  const auto expectedBalance = balance - uint256_t(receipt.gasUsed) * FeeProfile::price
    - (reject ? uint256_t(0) : uint256_t(amount));
  CHECK(actual.chain.state().getNativeBalance(sender) == expectedBalance);
  CHECK(actual.chain.state().getNativeBalance(payer) == 0);
  CHECK(actual.chain.state().getNativeBalance(accepting) == (reject ? 0 : amount));
  CHECK(actual.chain.state().getNativeBalance(rejecting) == 0);
  CHECK(actual.chain.state().getCppContracts() == members);

  const auto canonicalIndexes = actual.indexes();
  auto txIndexes = canonicalIndexes;
  Rows replayIndexes;
  for (const auto& prefix : {DBPrefix::txToAdditionalData, DBPrefix::txToCallTrace}) {
    const auto txKey = fullKey(prefix, receipt.hash);
    const auto entry = txIndexes.find(txKey);
    REQUIRE(entry != txIndexes.end());
    replayIndexes.emplace(entry->first, entry->second);
    txIndexes.erase(entry);
  }
  const auto provenance = txIndexes.extract(fullKey(DBPrefix::txToTraceBlock,
    signedBlock->getTxs().front()->hash()));
  REQUIRE_FALSE(provenance.empty());
  auto expectedIdentity = Utils::makeBytes(UintConv::uint64ToBytes(signedBlock->getNHeight()));
  Utils::appendBytes(expectedIdentity, signedBlock->getHash());
  CHECK(provenance.mapped() == expectedIdentity);
  REQUIRE(replayIndexes.emplace(provenance.key(), expectedIdentity).second);
  CHECK(txIndexes == db);

  const auto canonical = actual.image();
  CHECK(persistedCalls(canonical) == uint256_t(reject ? 0 : 1));
  const auto logs = actual.events();
  if (reject) {
    CHECK(logs.empty());
    PayoutReplay control("payoutNoBody", origin);
    const auto noBody = control.apply(*control.block(Address{}, Bytes{}));
    REQUIRE(noBody.succeeded);
    CHECK(control.chain.state().getNativeBalance(sender) == balance - uint256_t(noBody.gasUsed) * FeeProfile::price);
    control.chain.state().setBalance(sender, expectedBalance);
    CHECK(control.image() == canonical);
  } else {
    REQUIRE(logs.size() == 1);
    CHECK(logs.front().at("address") == Address::checksum(accepting));
    CHECK(logs.front().at("transactionHash") == receipt.hash.hex(true).get());
    CHECK(logs.front().at("data") == Hex::fromBytes(paymentWord(), true).get());
    CHECK(logs.front().at("topics") == json::array());
    const auto slot = fullKey(fullKey(DBPrefix::vmStorage, accepting), Hash{});
    REQUIRE(canonical.contains(slot));
    CHECK(canonical.at(slot) == paymentWord());
  }

  const auto publication = actual.root + "/published";
  {
    ScopedPublicationFault injected;
    CHECK_THROWS_WITH(actual.chain.state().saveSnapshot(publication),
      Catch::Matchers::ContainsSubstring("injected write fault prevented publication"));
  }
  CHECK_FALSE(std::filesystem::exists(publication));
  CHECK(rows(origin) == priorSnapshot);
  CHECK(actual.indexes() == canonicalIndexes);
  CHECK(actual.events() == logs);
  CHECK(actual.image() == canonical);

  actual.chain.state().saveSnapshot(publication);
  CHECK(rows(publication) == canonical);
  PayoutReplay restored("payoutRestored" + suffix, publication);
  CHECK(restored.image() == canonical);
  CHECK(persistedCalls(restored.image()) == uint256_t(reject ? 0 : 1));
  PayoutReplay replay("payoutReplayed" + suffix, origin);
  REQUIRE(replay.indexes().empty());
  const auto replayReceipt = replay.apply(*signedBlock);
  replay.chain.cache(signedBlock);
  REQUIRE(replayReceipt.succeeded == !reject);
  replay.checkTrace(replayReceipt, recipient);
  CHECK(replay.chain.debug_traceTransaction(traceRpcRequest) == traceJson);
  CHECK(replay.chain.eth_getTransactionReceipt(receiptRpcRequest) == receiptJson);
  CHECK(replayReceipt.hash == receipt.hash);
  CHECK(replayReceipt.gasUsed == receipt.gasUsed);
  CHECK(replayReceipt.succeeded == receipt.succeeded);
  CHECK(replayReceipt.contractAddress == receipt.contractAddress);
  CHECK(replay.indexes() == replayIndexes);
  CHECK(replay.image() == canonical);
  CHECK(persistedCalls(replay.image()) == uint256_t(reject ? 0 : 1));
  CHECK(replay.events() == logs);
}

TEST_CASE("Native enclosing failure after a successful EVM payout discards body and replays",
          "[regression][native-application]") {
  PayoutReplay actual("nativeEnclosingFailure");
  const auto origin = actual.root + "/origin";
  actual.chain.state().saveSnapshot(origin);
  const auto before = rows(origin);
  const auto beforeNonce = actual.chain.state().getNativeNonce(sender);
  const auto beforeBalance = actual.chain.state().getNativeBalance(sender);
  const auto beforeMembers = actual.chain.state().getCppContracts();
  const auto block = actual.block(payer, enclosingFailurePayment(accepting), amount);
  const auto receipt = actual.apply(*block);
  actual.chain.cache(block);
  REQUIRE_FALSE(receipt.succeeded);
  CHECK(receipt.gasUsed > 0);
  CHECK(actual.chain.state().getNativeNonce(sender) == beforeNonce + 1);
  CHECK(actual.chain.state().getNativeBalance(sender)
    == beforeBalance - uint256_t(receipt.gasUsed) * FeeProfile::price);
  CHECK(actual.chain.state().getNativeBalance(payer) == 0);
  CHECK(actual.chain.state().getNativeBalance(accepting) == 0);
  CHECK(actual.chain.state().getCppContracts() == beforeMembers);
  CHECK(actual.events().empty());
  const auto canonical = actual.image();
  CHECK(persistedCalls(canonical) == uint256_t(0));
  CHECK(rows(origin) == before);
  const auto storedTrace = actual.chain.storage().getCallTrace(receipt.hash);
  REQUIRE(storedTrace.has_value());
  CHECK(storedTrace->status == trace::CallStatus::EXECUTION_REVERTED);
  const json traceRequest{{"params", json::array({receipt.hash.hex(true).get(),
    json{{"tracer", "callTracer"}}})}};
  const json receiptRequest{{"params", json::array({receipt.hash.hex(true).get()})}};
  const auto traceRpc = actual.chain.debug_traceTransaction(traceRequest);
  const auto receiptRpc = actual.chain.eth_getTransactionReceipt(receiptRequest);
  CHECK(traceRpc == storedTrace->toJson());
  CHECK(receiptRpc.at("status") == "0x0");

  PayoutReplay replay("nativeEnclosingReplay", origin);
  const auto replayReceipt = replay.apply(*block);
  replay.chain.cache(block);
  REQUIRE_FALSE(replayReceipt.succeeded);
  CHECK(replayReceipt.hash == receipt.hash);
  CHECK(replayReceipt.gasUsed == receipt.gasUsed);
  CHECK(replayReceipt.contractAddress == receipt.contractAddress);
  CHECK(replay.image() == canonical);
  CHECK(replay.events().empty());
  CHECK(replay.chain.debug_traceTransaction(traceRequest) == traceRpc);
  CHECK(replay.chain.eth_getTransactionReceipt(receiptRequest) == receiptRpc);
}

TEST_CASE("Real void and nonvoid native payout traces join EVM creation and unwind with replay",
          "[regression][trace-receipt]") {
  const int variant = GENERATE(0, 1, 2); // void, nonvoid, enclosing failure
  CAPTURE(variant);
  PayoutReplay actual("traceCreation" + std::to_string(variant));
  const auto creationDeployment = actual.apply(*actual.block(std::nullopt, creationReceiverInit()));
  REQUIRE(creationDeployment.succeeded);
  const Address receiver = creationDeployment.contractAddress;
  REQUIRE(receiver != Address{});
  const auto origin = actual.root + "/origin";
  actual.chain.state().saveSnapshot(origin);
  const Bytes input = variant == 0 ? voidPayment(receiver)
    : variant == 1 ? payment(receiver) : enclosingFailurePayment(receiver);
  const auto block = actual.block(payer, input, amount);
  const auto receipt = actual.apply(*block);
  actual.chain.cache(block);
  const bool success = variant != 2;
  REQUIRE(receipt.succeeded == success);
  REQUIRE(receipt.gasUsed > 0);
  const auto stored = actual.chain.storage().getCallTrace(receipt.hash);
  REQUIRE(stored.has_value());
  CHECK(stored->status == (success ? trace::CallStatus::SUCCEEDED
                                   : trace::CallStatus::EXECUTION_REVERTED));
  REQUIRE(stored->calls.size() == 1);
  const auto& callback = stored->calls.front();
  CHECK(callback.from == payer);
  CHECK(callback.to == receiver);
  CHECK(Utils::makeBytes(callback.value) == paymentWord());
  CHECK(callback.gas > 0);
  CHECK(callback.gasUsed > 0);
  REQUIRE(callback.calls.size() == 1);
  const auto& creation = callback.calls.front();
  CHECK(creation.type == trace::CallType::CREATE);
  CHECK(creation.from == receiver);
  CHECK(creation.to != Address{});
  CHECK(creation.gas > 0);
  CHECK(creation.gasUsed > 0);
  const json traceRequest{{"params", json::array({receipt.hash.hex(true).get(),
    json{{"tracer", "callTracer"}}})}};
  const json receiptRequest{{"params", json::array({receipt.hash.hex(true).get()})}};
  const auto traceRpc = actual.chain.debug_traceTransaction(traceRequest);
  const auto receiptRpc = actual.chain.eth_getTransactionReceipt(receiptRequest);
  CHECK(traceRpc == stored->toJson());
  CHECK(receiptRpc.at("status") == (success ? "0x1" : "0x0"));
  const auto logs = actual.events();
  CHECK(logs.size() == (success ? 1 : 0));
  REQUIRE(receiptRpc.at("logs").is_array());
  CHECK(receiptRpc.at("logs").size() == logs.size());
  const auto canonical = actual.image();
  CHECK(persistedCalls(canonical) == uint256_t(success ? 1 : 0));
  Bytes slot = fullKey(DBPrefix::vmStorage, receiver);
  slot = fullKey(slot, Hash(uint256_t(1)));
  if (success) {
    REQUIRE(canonical.contains(slot));
    CHECK(canonical.at(slot).size() == 32);
    CHECK(Address(Bytes(canonical.at(slot).end() - 20, canonical.at(slot).end())) == creation.to);
    REQUIRE(logs.size() == 1);
    CHECK(logs.front().at("address") == Address::checksum(receiver));
    CHECK(logs.front().at("data") == Hex::fromBytes(canonical.at(slot), true).get());
  } else {
    CHECK_FALSE(canonical.contains(slot));
    CHECK(logs.empty());
  }
  PayoutReplay replay("traceCreationReplay" + std::to_string(variant), origin);
  const auto replayReceipt = replay.apply(*block);
  replay.chain.cache(block);
  CHECK(replayReceipt.succeeded == receipt.succeeded);
  CHECK(replayReceipt.gasUsed == receipt.gasUsed);
  CHECK(replayReceipt.hash == receipt.hash);
  CHECK(replay.image() == canonical);
  CHECK(replay.events() == logs);
  CHECK(replay.chain.debug_traceTransaction(traceRequest) == traceRpc);
  CHECK(replay.chain.eth_getTransactionReceipt(receiptRequest) == receiptRpc);
}
