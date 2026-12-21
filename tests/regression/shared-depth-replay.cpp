#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <initializer_list>
#include <exception>
#include <map>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <string_view>

class DepthReplayProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  DepthReplayProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("DepthReplayProbe", self, creator, chain) {
    initialize();
  }

  DepthReplayProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) {
    visits_ = UintConv::bytesToUint256(db.get(std::string_view("visits"), getDBPrefix()));
    initialize();
  }

  DBBatch dump() const override {
    auto batch = BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("visits"), UintConv::uint256ToBytes(visits_.get()),
                     getDBPrefix());
    return batch;
  }

  void walk(const uint256_t& frames) {
    if (frames == 0 || frames > 1025) throw DynamicException("Depth fixture frame count out of range");
    visits_ += 1;
    if (frames > 1) {
      const uint256_t remaining = frames - 1;
      callContractFunction(getContractAddress(), &DepthReplayProbe::walk, remaining);
    }
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<DepthReplayProbe>(
        std::vector<std::string>{},
        std::make_tuple("walk", &DepthReplayProbe::walk, FunctionTypes::Payable,
                        std::vector<std::string>{"frames"}));
    });
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("walk", &DepthReplayProbe::walk, FunctionTypes::Payable, this));
  }

private:
  void initialize() {
    visits_.commit();
    visits_.enableRegister();
    registerContractFunctions();
  }

  SafeUint256_t visits_{this};
};

namespace {

const PrivKey signingKey(Hash(uint256_t(4)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signingKey));
const Address probe = generateContractAddress(uint64_t(0), sender);
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
constexpr uint64_t transactionGas = 2'000'000;
constexpr uint64_t price = 2'500'000'000;

Bytes input(const std::string& signature, const Bytes& arguments = {}) {
  const auto hash = Utils::sha3(StrConv::stringToBytes(signature));
  Bytes data(hash.begin(), hash.begin() + 4);
  Utils::appendBytes(data, arguments);
  return data;
}

void install() {
  DepthReplayProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "DepthReplayProbe",
    &DepthReplayProbe::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<DepthReplayProbe>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<DepthReplayProbe>(address, db);
    }
  });
}

struct SignedCall {
  Address recipient;
  Bytes data;
  uint64_t value;
};

struct DepthBlockRun {
  State& state;
  const FinalizedBlock& block;
  std::vector<bool>& succeeded;
  std::vector<uint64_t>& gas;
  std::vector<CometValidatorUpdate>& updates;
  std::exception_ptr error;
};

void* processDepthBlock(void* argument) noexcept {
  auto& run = *static_cast<DepthBlockRun*>(argument);
  try {
    run.state.processBlock(run.block, run.succeeded, run.gas, run.updates);
  } catch (...) {
    run.error = std::current_exception();
  }
  return nullptr;
}

void processDepthBlockWithStack(State& state, const FinalizedBlock& block,
                                std::vector<bool>& succeeded, std::vector<uint64_t>& gas,
                                std::vector<CometValidatorUpdate>& updates) {
  // ASan inflates each of the 1,025 nested native call frames. Give this
  // fixture's block execution room while keeping the execution depth intact.
  constexpr size_t stackBytes = 64 * 1024 * 1024;
  pthread_attr_t attributes;
  if (pthread_attr_init(&attributes) != 0) throw std::runtime_error("depth pthread_attr_init failed");
  const int configured = pthread_attr_setstacksize(&attributes, stackBytes);
  if (configured != 0) {
    pthread_attr_destroy(&attributes);
    throw std::runtime_error("depth pthread_attr_setstacksize failed");
  }
  DepthBlockRun run{state, block, succeeded, gas, updates, {}};
  pthread_t worker;
  const int created = pthread_create(&worker, &attributes, processDepthBlock, &run);
  pthread_attr_destroy(&attributes);
  if (created != 0) throw std::runtime_error("depth pthread_create failed");
  if (pthread_join(worker, nullptr) != 0) throw std::runtime_error("depth pthread_join failed");
  if (run.error) std::rethrow_exception(run.error);
}

template <typename Row> uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

struct Chain {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Chain(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  State& state() { return chain.state(); }

  std::unique_ptr<FinalizedBlock> block(std::initializer_list<SignedCall> calls) {
    const uint64_t height = state().getHeight() + 1;
    uint64_t nonce = state().getNativeNonce(sender);
    std::vector<std::shared_ptr<TxBlock>> txs;
    for (const auto& call : calls) {
      const TxBlock tx(call.recipient, sender, call.data, options.getChainID(), nonce++,
                       call.value, 0, price, transactionGas, signingKey, {});
      txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    }
    return std::make_unique<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(validator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  std::vector<uint64_t> apply(const FinalizedBlock& block, const std::vector<bool>& expected) {
    std::vector<bool> succeeded;
    std::vector<uint64_t> gas;
    std::vector<CometValidatorUpdate> updates;
    processDepthBlockWithStack(state(), block, succeeded, gas, updates);
    REQUIRE(succeeded == expected);
    REQUIRE(gas.size() == expected.size());
    for (size_t i = 0; i < gas.size(); ++i) {
      const auto receipt = chain.storage().getTxAdditionalData(block.getTxs().at(i)->hash());
      REQUIRE(receipt.has_value());
      CHECK(receipt->succeeded == expected[i]);
      CHECK(receipt->gasUsed == gas[i]);
    }
    return gas;
  }

  // Gas each transaction really used. From height 11 the receipt keeps it in a
  // separate field, because gasUsed is the declared limit.
  std::vector<uint64_t> executed(const FinalizedBlock& block) {
    std::vector<uint64_t> result;
    for (const auto& tx : block.getTxs()) {
      result.push_back(executedGas(*chain.storage().getTxAdditionalData(tx->hash())));
    }
    return result;
  }

  std::string snapshot(const std::string& label) {
    auto path = root + "/" + label;
    state().saveSnapshot(path);
    return path;
  }
};

std::map<Bytes, Bytes> rows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

void checkSameSnapshotRows(const std::string& replayPath, const std::string& originalPath) {
  const auto replayRows = rows(replayPath);
  const auto originalRows = rows(originalPath);
  INFO("replay snapshot: " << replayPath);
  INFO("original snapshot: " << originalPath);
  REQUIRE(replayRows.size() == originalRows.size());
  auto replay = replayRows.begin();
  auto original = originalRows.begin();
  size_t row = 0;
  while (replay != replayRows.end()) {
    INFO("row " << row);
    CHECK(static_cast<bool>(replay->first == original->first));
    CHECK(static_cast<bool>(replay->second == original->second));
    ++replay;
    ++original;
    ++row;
  }
}

uint256_t visits(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  Bytes prefix = DBPrefix::contracts;
  Utils::appendBytes(prefix, probe);
  return UintConv::bytesToUint256(db.get(std::string_view("visits"), prefix));
}

SignedCall walk(unsigned frames) {
  return {probe, input("walk(uint256)", ABI::Encoder::encodeData(uint256_t(frames))), 1};
}

} // namespace

TEST_CASE("Native depth activation preserves signed height ten replay and gross fee settlement",
          "[regression][mixed-runtime-depth-replay]") {
  install();
  Chain original("depthReplayOriginal");
  original.state().initChain(8, 1'700'000'000ULL, {{validator, 10}});
  original.state().setBalance(sender, uint256_t("1000000000000000000000"));
  original.apply(*original.block({
    {ProtocolContractAddresses.at("ContractManager"), input("createNewDepthReplayProbeContract()"), 0}
  }), {true});
  const auto base = original.snapshot("before-ten");

  const auto legacy = original.block({walk(1025)});
  CHECK(original.apply(*legacy, {true}) == std::vector<uint64_t>{1'046'000});
  const auto heightTen = original.snapshot("height-ten");
  CHECK(visits(heightTen) == 1025);

  Chain replay("depthReplayRestored");
  replay.state().loadSnapshot(base, false);
  CHECK(replay.apply(*legacy, {true}) == std::vector<uint64_t>{1'046'000});
  checkSameSnapshotRows(replay.snapshot("height-ten"), heightTen);

  const auto before = original.state().getNativeBalance(sender);
  // Height 11 also charges the type-2 calldata intrinsic once:
  // walk(1024) adds 204 and walk(1025) adds 216 on top of 1'045'000.
  constexpr uint64_t expectedGasShallow = 1'045'204;
  constexpr uint64_t expectedGasDeep = 1'045'216;
  const auto switched = original.block({walk(1024), walk(1025)});
  const auto gas = original.apply(*switched, {true, false});
  CHECK((original.executed(*switched) == std::vector<uint64_t>{expectedGasShallow, expectedGasDeep}));
  CHECK((gas == std::vector<uint64_t>{transactionGas, transactionGas}));
  CHECK(original.state().getNativeBalance(sender) ==
        before - uint256_t(2 * transactionGas) * price - 1);
  CHECK(original.state().getNativeNonce(sender) == 4);
  CHECK(original.state().getNativeBalance(probe) == 2);
  const auto heightEleven = original.snapshot("height-eleven");
  CHECK(visits(heightEleven) == 2049);

  CHECK(replay.apply(*switched, {true, false}) == gas);
  CHECK(replay.executed(*switched) == original.executed(*switched));
  checkSameSnapshotRows(replay.snapshot("height-eleven"), heightEleven);
}
