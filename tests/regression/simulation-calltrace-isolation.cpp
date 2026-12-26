/*
Copyright (c) [2023-2024] [AppLayer Developers]
Distributed under the MIT License.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/encodedmessages.h"
#include "contract/contracthost.h"
#include "contract/trace/call.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "core/state.h"
#include "core/storage.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace TSimulationCalltraceIsolation {
struct Harness {
  static constexpr uint64_t gasLimit = 1'000'000;
  const std::string root;
  const Options options;
  const PrivKey signerKey;
  const Address signer;
  const Bytes validatorPub;

  explicit Harness(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)),
      options(SDKTestSuite::getOptionsForTest(root)),
      signerKey(Hash(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000004"))),
      signer(Secp256k1::toAddress(Secp256k1::toUPub(signerKey))),
      validatorPub(Secp256k1::toPub(PrivKey(bytes::hex(
        "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes()) {}

  struct Receipt { Hash hash; bool succeeded; uint64_t gasUsed; };

  Receipt apply(Blockchain& chain, std::optional<Address> to, const Bytes& input,
                uint64_t nonce, uint64_t height, uint256_t value = 0) const {
    TxBlock signedTx(to, signer, input, options.getChainID(), uint256_t(nonce),
      value, uint256_t(0), FeeProfile::price, uint256_t(gasLimit), signerKey, {});
    const Hash hash = signedTx.hash();
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(signedTx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash{}, Hash{}, 1'700'000'000'000'001ULL + height, height,
      std::move(txs), Hash{}, Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block, succeeded, gasUsed, updates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    return {hash, bool(succeeded.front()), gasUsed.front()};
  }
};

Bytes initcodeFor(const Bytes& runtime) {
  REQUIRE(runtime.size() <= 255);
  Bytes code{0x60, uint8_t(runtime.size()), 0x60, 0x0c, 0x60, 0x00, 0x39,
             0x60, uint8_t(runtime.size()), 0x60, 0x00, 0xf3};
  code.insert(code.end(), runtime.begin(), runtime.end());
  return code;
}

bool sameRows(const std::vector<DBEntry>& lhs, const std::vector<DBEntry>& rhs) {
  if (lhs.size() != rhs.size()) return false;
  for (size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].key != rhs[i].key || lhs[i].value != rhs[i].value) return false;
  }
  return true;
}

bool containsTraceKey(const std::vector<DBEntry>& rows, const Hash& key) {
  return std::any_of(rows.begin(), rows.end(), [&](const DBEntry& row) {
    return row.key == Bytes(key.begin(), key.end());
  });
}

trace::Call sentinelTrace() {
  trace::Call trace{};
  trace.type = trace::CallType::CALL;
  trace.status = trace::CallStatus::SUCCEEDED;
  trace.from = bytes::hex("0x7700000000000000000000000000000000000001");
  trace.to = bytes::hex("0x7700000000000000000000000000000000000002");
  trace.gas = 777;
  trace.gasUsed = 17;
  trace.output = Bytes{0xa5, 0x5a};
  return trace;
}

void checkSentinel(const Storage& storage) {
  const auto stored = storage.getCallTrace(Hash{});
  REQUIRE(stored.has_value());
  const auto expected = sentinelTrace();
  CHECK(stored->type == expected.type);
  CHECK(stored->status == expected.status);
  CHECK(stored->from == expected.from);
  CHECK(stored->to == expected.to);
  CHECK(stored->gas == expected.gas);
  CHECK(stored->gasUsed == expected.gasUsed);
  CHECK(stored->output == expected.output);
}

enum class Scenario {
  EstimateCreateSuccess, EstimateCreateFailure,
  EstimateCallSuccess, EstimateCallFailure,
  EthCallSuccess, EthCallFailure
};

const char* scenarioName(Scenario scenario) {
  switch (scenario) {
    case Scenario::EstimateCreateSuccess: return "estimateCreateSuccess";
    case Scenario::EstimateCreateFailure: return "estimateCreateFailure";
    case Scenario::EstimateCallSuccess: return "estimateCallSuccess";
    case Scenario::EstimateCallFailure: return "estimateCallFailure";
    case Scenario::EthCallSuccess: return "ethCallSuccess";
    case Scenario::EthCallFailure: return "ethCallFailure";
  }
  return "unknown";
}
}

TEST_CASE("Unseeded RPC_TRACE estimateGas creation does not create a zero-hash trace",
          "[simulation-calltrace-isolation]") {
  using namespace TSimulationCalltraceIsolation;
  Harness harness("traceIsolationUnseededCreate");
  {
    Blockchain chain(harness.options, "traceIsolationUnseededCreate");
    chain.state().initChain(9, 1'700'000'000ULL, {{harness.validatorPub, 10}});
    chain.state().setBalance(harness.signer, uint256_t(1'000'000'000));
    REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
    REQUIRE_FALSE(chain.storage().getCallTrace(Hash{}).has_value());
    Gas gas(1'000'000);
    const Bytes initcode = initcodeFor(Bytes{0x00});
    EncodedCreateMessage create(harness.signer, gas, uint256_t(11), View<Bytes>(initcode));
    REQUIRE(chain.state().estimateGas(EncodedMessageVariant{create}) > 0);
    CHECK(chain.state().getNativeNonce(harness.signer) == 0);
    CHECK(chain.state().getNativeBalance(harness.signer) == uint256_t(1'000'000'000));
    CHECK_FALSE(chain.storage().getCallTrace(Hash{}).has_value());
  }
  const DB reopened(harness.root + "/blocksDb/", DB::OpenMode::ReadOnly);
  CHECK(reopened.get(Hash{}, DBPrefix::txToCallTrace).empty());
  CHECK(reopened.getBatch(DBPrefix::txToCallTrace).empty());
}

TEST_CASE("RPC_TRACE simulations preserve a sentinel and genuine included traces",
          "[simulation-calltrace-isolation]") {
  using namespace TSimulationCalltraceIsolation;
  for (const Scenario scenario : {
       Scenario::EstimateCreateSuccess, Scenario::EstimateCreateFailure,
       Scenario::EstimateCallSuccess, Scenario::EstimateCallFailure,
       Scenario::EthCallSuccess, Scenario::EthCallFailure}) {
    DYNAMIC_SECTION(scenarioName(scenario)) {
      const std::string name = std::string("traceIsolation") + scenarioName(scenario);
      Harness harness(name);
      const Address stop = generateContractAddress(uint64_t(0), harness.signer);
      const Address reverting = generateContractAddress(uint64_t(1), harness.signer);
      const std::string snapshotPath = harness.root + "/before-simulation";
      Hash includedSuccess;
      Hash includedFailure;
      uint256_t signerBalance;
      std::vector<Address> evmContracts;

      {
        Blockchain chain(harness.options, name);
        chain.state().initChain(9, 1'700'000'000ULL, {{harness.validatorPub, 10}});
        // Fund all three included transactions and leave value for the simulations.
        chain.state().setBalance(harness.signer, FeeProfile::price * Harness::gasLimit * 4);
        REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
        REQUIRE_FALSE(chain.storage().getCallTrace(Hash{}).has_value());
        const auto deployedStop = harness.apply(chain, std::nullopt,
          initcodeFor(Bytes{0x00}), 0, 10);
        REQUIRE(deployedStop.succeeded);
        const auto deployedRevert = harness.apply(chain, std::nullopt,
          initcodeFor(Bytes{0x60, 0x00, 0x60, 0x00, 0xfd}), 1, 11);
        REQUIRE(deployedRevert.succeeded);
        const auto revertedCall = harness.apply(chain, reverting, Bytes{}, 2, 12);
        REQUIRE_FALSE(revertedCall.succeeded);
        includedSuccess = deployedStop.hash;
        includedFailure = revertedCall.hash;
        REQUIRE(includedSuccess != Hash{});
        REQUIRE(includedFailure != Hash{});
        REQUIRE(chain.storage().getCallTrace(includedSuccess).has_value());
        REQUIRE(chain.storage().getCallTrace(includedFailure).has_value());
        REQUIRE(chain.state().getContractCode(stop) == Bytes{0x00});
        REQUIRE(chain.state().getContractCode(reverting)
          == Bytes({0x60, 0x00, 0x60, 0x00, 0xfd}));
        signerBalance = chain.state().getNativeBalance(harness.signer);
        evmContracts = chain.state().getEvmContracts();
        chain.storage().putCallTrace(Hash{}, sentinelTrace());
        checkSentinel(chain.storage());
        REQUIRE_NOTHROW(chain.state().saveSnapshot(snapshotPath));
      }

      std::vector<DBEntry> beforeRows;
      Bytes beforeSentinel;
      {
        const DB before(harness.root + "/blocksDb/", DB::OpenMode::ReadOnly);
        beforeRows = before.getBatch(DBPrefix::txToCallTrace);
        beforeSentinel = before.get(Hash{}, DBPrefix::txToCallTrace);
      }
      REQUIRE_FALSE(beforeSentinel.empty());
      REQUIRE(containsTraceKey(beforeRows, Hash{}));
      REQUIRE(containsTraceKey(beforeRows, includedSuccess));
      REQUIRE(containsTraceKey(beforeRows, includedFailure));

      {
        Blockchain chain(harness.options, name);
        REQUIRE_NOTHROW(chain.state().loadSnapshot(snapshotPath, false));
        REQUIRE(chain.state().getHeight() == 12);
        checkSentinel(chain.storage());
        REQUIRE(chain.storage().getCallTrace(includedSuccess).has_value());
        REQUIRE(chain.storage().getCallTrace(includedFailure).has_value());
        Gas gas(1'000'000);
        const Bytes empty;
        if (scenario == Scenario::EstimateCreateSuccess) {
          const Bytes initcode = initcodeFor(Bytes{0x00});
          EncodedCreateMessage msg(harness.signer, gas, uint256_t(11), View<Bytes>(initcode));
          REQUIRE(chain.state().estimateGas(EncodedMessageVariant{msg}) > 0);
        } else if (scenario == Scenario::EstimateCreateFailure) {
          const Bytes initcode{0x60, 0x00, 0x60, 0x00, 0xfd};
          EncodedCreateMessage msg(harness.signer, gas, uint256_t(11), View<Bytes>(initcode));
          REQUIRE_THROWS(chain.state().estimateGas(EncodedMessageVariant{msg}));
        } else if (scenario == Scenario::EstimateCallSuccess) {
          EncodedCallMessage msg(harness.signer, stop, gas, uint256_t(5), View<Bytes>(empty));
          REQUIRE(chain.state().estimateGas(EncodedMessageVariant{msg}) > 0);
        } else if (scenario == Scenario::EstimateCallFailure) {
          EncodedCallMessage msg(harness.signer, reverting, gas, uint256_t(0), View<Bytes>(empty));
          REQUIRE_THROWS(chain.state().estimateGas(EncodedMessageVariant{msg}));
        } else if (scenario == Scenario::EthCallSuccess) {
          EncodedStaticCallMessage msg(harness.signer, stop, gas, View<Bytes>(empty));
          REQUIRE(chain.state().ethCall(msg).empty());
        } else {
          EncodedStaticCallMessage msg(harness.signer, reverting, gas, View<Bytes>(empty));
          REQUIRE_THROWS(chain.state().ethCall(msg));
        }
        CHECK(chain.state().getNativeNonce(harness.signer) == 3);
        CHECK(chain.state().getNativeBalance(harness.signer) == signerBalance);
        CHECK(chain.state().getNativeBalance(stop) == uint256_t(0));
        CHECK(chain.state().getNativeBalance(reverting) == uint256_t(0));
        CHECK(chain.state().getContractCode(stop) == Bytes{0x00});
        CHECK(chain.state().getContractCode(reverting)
          == Bytes({0x60, 0x00, 0x60, 0x00, 0xfd}));
        CHECK(chain.state().getEvmContracts() == evmContracts);
        checkSentinel(chain.storage());
        CHECK(chain.storage().getCallTrace(includedSuccess).has_value());
        CHECK(chain.storage().getCallTrace(includedFailure).has_value());
      }

      const DB after(harness.root + "/blocksDb/", DB::OpenMode::ReadOnly);
      CHECK(after.get(Hash{}, DBPrefix::txToCallTrace) == beforeSentinel);
      CHECK(sameRows(after.getBatch(DBPrefix::txToCallTrace), beforeRows));
    }
  }
}

// A synthetic request can carry a nonzero identity. Its value must not grant
// permission to publish diagnostics; the execution mode controls that choice.
TEST_CASE("Nonzero synthetic identities never publish simulated call traces",
          "[simulation-calltrace-edge]") {
  using namespace TSimulationCalltraceIsolation;
  const std::string root = SDKTestSuite::createTestDumpPath("traceNonzeroSimulationEdge");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const Address sender = bytes::hex("0x6100000000000000000000000000000000000001");
  const Address stop = bytes::hex("0x6100000000000000000000000000000000000002");
  const Address revert = bytes::hex("0x6100000000000000000000000000000000000003");
  const Hash syntheticSuccess(uint256_t(0x51));
  const Hash syntheticFailure(uint256_t(0x52));
  const Hash includedSuccess(uint256_t(0x53));
  const Hash includedFailure(uint256_t(0x54));
  std::vector<DBEntry> beforeRows;
  Bytes sentinelBytes;
  struct OfflineChain : Blockchain {
    using Blockchain::Blockchain;
    Storage& storage() { return storage_; }
  };
  {
    OfflineChain chain(options, "traceNonzeroSimulationEdge");
    REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
    chain.storage().putCallTrace(syntheticSuccess, sentinelTrace());
  }
  {
    const DB before(root + "/blocksDb/", DB::OpenMode::ReadOnly);
    sentinelBytes = before.get(syntheticSuccess, DBPrefix::txToCallTrace);
    REQUIRE_FALSE(sentinelBytes.empty());
    beforeRows = before.getBatch(DBPrefix::txToCallTrace);
  }
  {
    OfflineChain chain(options, "traceNonzeroSimulationEdge");
    REQUIRE(chain.storage().getIndexingMode() == IndexingMode::RPC_TRACE);
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
    REQUIRE(vm != nullptr);
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts code;
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    const auto addCode = [&](const Address& address, const Bytes& runtime) {
      auto shared = std::make_shared<Bytes>(runtime);
      auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
      account->contractType = ContractType::EVM;
      account->code = shared;
      account->codeHash = Utils::sha3(*shared);
      accounts.emplace(address, std::move(account));
      code.emplace(Utils::sha3(*shared), std::move(shared));
    };
    addCode(stop, Bytes{0x00});
    addCode(revert, Bytes{0x60, 0x00, 0x60, 0x00, 0xfd});

    const auto invoke = [&](const Hash& identity, const Address& target, bool simulated,
                            bool shouldThrow) {
      ExecutionContext context = ExecutionContext::Builder{}
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(code)
        .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(identity)
        .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
      Gas gas(1'000'000);
      const Bytes input;
      ContractHost host(vm.get(), chain.storage(), Hash{}, context);
      EncodedCallMessage message(sender, target, gas, uint256_t(0), View<Bytes>(input));
      if (simulated) {
        if (shouldThrow) CHECK_THROWS(host.simulate(message));
        else CHECK_NOTHROW(host.simulate(message));
      } else {
        if (shouldThrow) CHECK_THROWS(host.execute(message));
        else CHECK_NOTHROW(host.execute(message));
      }
    };

    invoke(syntheticSuccess, stop, true, false);
    invoke(syntheticFailure, revert, true, true);
    CHECK(chain.storage().getCallTrace(syntheticSuccess).has_value());
    CHECK_FALSE(chain.storage().getCallTrace(syntheticFailure).has_value());

    invoke(includedSuccess, stop, false, false);
    invoke(includedFailure, revert, false, true);
    CHECK(chain.storage().getCallTrace(includedSuccess).has_value());
    CHECK(chain.storage().getCallTrace(includedFailure).has_value());
  }
  const DB reopened(root + "/blocksDb/", DB::OpenMode::ReadOnly);
  CHECK(reopened.get(syntheticSuccess, DBPrefix::txToCallTrace) == sentinelBytes);
  CHECK(reopened.get(syntheticFailure, DBPrefix::txToCallTrace).empty());
  CHECK_FALSE(reopened.get(includedSuccess, DBPrefix::txToCallTrace).empty());
  CHECK_FALSE(reopened.get(includedFailure, DBPrefix::txToCallTrace).empty());
  CHECK(reopened.getBatch(DBPrefix::txToCallTrace).size() == beforeRows.size() + 2);
}
