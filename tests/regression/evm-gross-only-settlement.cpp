#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/evmcontractexecutor.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <limits>
#include <memory>

namespace TGrossGas {
const Address origin = bytes::hex("0xa200000000000000000000000000000000000001");
const Address first = bytes::hex("0xa200000000000000000000000000000000000002");
const Address second = bytes::hex("0xa200000000000000000000000000000000000003");
const Address bridge = bytes::hex("0xa200000000000000000000000000000000000004");

template<class Meter>
void tryLegacyRefund(Meter& meter) {
  if constexpr (requires { meter.refund(uint256_t(20)); }) meter.refund(uint256_t(20));
}

struct Chain : Blockchain {
  using Blockchain::Blockchain;
  void cache(std::shared_ptr<const FinalizedBlock> block) {
    fbCache_.insert(block);
    blockHeightToHashCache_.put(block->getNHeight(), block->getHash());
    for (size_t i = 0; i < block->getTxs().size(); ++i)
      txCache_.put(block->getTxs()[i]->hash(), TxCacheValueType{block->getNHeight(), i});
  }
};

// A complete EVMC boundary fixture, rather than a second implementation of
// settlement. Only the refund counter changes; executable gas cost stays 17.
struct CounterVm : evmc_vm {
  int64_t counter = 0;
  CounterVm() : evmc_vm{
    .abi_version = EVMC_ABI_VERSION,
    .name = "gross-gas-counter",
    .version = "1",
    .destroy = [](evmc_vm*) {},
    .execute = &run,
    .set_option = nullptr
  } {}
  static evmc_result run(evmc_vm* vm, const evmc_host_interface*, evmc_host_context*,
                        evmc_revision, const evmc_message* message, const uint8_t*, size_t) {
    static const uint8_t empty = 0;
    evmc_result result{};
    result.status_code = EVMC_SUCCESS;
    result.gas_left = message->gas - 17;
    result.gas_refund = static_cast<CounterVm*>(vm)->counter;
    result.output_data = &empty;
    return result;
  }
};

struct Host {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> realVm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(code)
    .blockGasLimit(1'000'000).blockNumber(10).blockTimestamp(1'700'000'000'000'010ULL)
    .txIndex(0).blockCoinbase(Address{}).txOrigin(origin).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  evmc_vm* vm;
  EvmContractExecutor executor;
  explicit Host(evmc_vm* alternate = nullptr) : vm(alternate ? alternate : realVm.get()),
    executor(AnyEncodedMessageHandler::from(*this), context, vm, IndexingMode::RPC_TRACE) {}
  Bytes onMessage(concepts::CallMessage auto& msg) { return executor.execute(msg); }
  Address onMessage(concepts::CreateMessage auto& msg) { return executor.execute(msg); }
  void install(const Address& address, const Bytes& runtime) {
    auto account = context.createAccount(address);
    account.setNonce(1); account.setContractType(ContractType::EVM);
    const auto hash = Utils::sha3(runtime);
    account.setCode(context.checkEVMContract(hash, runtime), hash);
    context.commit();
  }
};

// Gross opcode cost: PUSH1(1)=3, PUSH0=2, SSTORE add=20000,
// PUSH0=2, PUSH0=2, SSTORE dirty restore=100. Total 20109, refund 19900.
// These constants follow the pinned evmone 0.18 Prague table with BDK warm
// access. A refund policy must never reduce the 20109 executable-gas cost.
const Bytes clearDirty{0x60,0x01,0x5f,0x55,0x5f,0x5f,0x55,0x00};

class NativeBridge final : public DynamicContract {
public:
  NativeBridge() : DynamicContract("GrossGasBridge", bridge, origin, 1) { registerContractFunctions(); }
  void run(const bool& fail) {
    sendTokens(first, uint256_t(0));
    sendTokens(second, uint256_t(0));
    if (fail) throw DynamicException("gross-gas late native failure");
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("run", &NativeBridge::run, FunctionTypes::NonPayable, this));
  }
};

// From the activation height gasUsed is the charged gas (the
// declared limit) and the really used gas is a separate field.
template<class Row>
uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}

struct StateFixture {
  const std::string root = SDKTestSuite::createTestDumpPath("grossGasState");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const PrivKey key = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Chain chain{options, root};
  StateFixture() {
    chain.state().initChain(9, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  }
  struct Outcome { Hash hash; uint64_t used; bool success; uint64_t executed; };
  Outcome apply(Chain& node, std::optional<Address> to, const Bytes& input,
                uint64_t nonce, uint64_t height, bool expected = true) const {
    const auto before = node.state().getNativeBalance(signer);
    TxBlock tx(to, signer, input, options.getChainID(), uint256_t(nonce), uint256_t(0),
      uint256_t(0), FeeProfile::price, uint256_t(1'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    auto block = std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{}, Hash{}, 1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> success; std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(*block, success, used, updates);
    REQUIRE(success.size() == 1); REQUIRE(used.size() == 1);
    REQUIRE(bool(success.front()) == expected);
    node.cache(block);
    const auto metadata = node.storage().getTxAdditionalData(tx.hash());
    REQUIRE(metadata.has_value());
    CHECK(metadata->gasUsed == used.front());
    CHECK(metadata->succeeded == expected);
    CHECK(node.state().getNativeBalance(signer) == before - uint256_t(used.front()) * 2'500'000'000ULL);
    const auto receipt = node.eth_getTransactionReceipt(json{{"params", json::array({tx.hash().hex(true).get()})}});
    REQUIRE(receipt.is_object());
    CHECK(std::stoull(receipt["gasUsed"].get<std::string>(), nullptr, 16) == used.front());
    CHECK(receipt["effectiveGasPrice"] == "0x9502f900");
    CHECK(receipt["status"] == (expected ? "0x1" : "0x0"));
    return {tx.hash(), used.front(), bool(success.front()), executedGas(*metadata)};
  }
  Address deploy(const Bytes& runtime) {
    Bytes creation{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
    creation.insert(creation.end(), runtime.begin(), runtime.end());
    apply(chain, std::nullopt, creation, 0, 10);
    return generateContractAddress(uint64_t(0), signer);
  }
};
}

TEST_CASE("Gas refunds cannot replenish executable gas", "[regression][evm-gross-only]") {
  Gas meter(100);
  meter.use(10);
  TGrossGas::tryLegacyRefund(meter);
  CHECK(uint256_t(meter) == uint256_t(90));
  CHECK_THROWS_AS(meter.use(91), OutOfGas);
  CHECK(uint256_t(meter) == uint256_t(0));
}

TEST_CASE("EVMC refund counters never alter gross execution or host callback results",
          "[regression][evm-gross-only]") {
  using namespace TGrossGas;
  for (const int64_t counter : {int64_t(0), int64_t(4800), int64_t(19900),
       std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min()}) {
    DYNAMIC_SECTION("counter=" << counter) {
      CounterVm vm; vm.counter = counter;
      Host host(&vm); host.install(first, Bytes{0x00});
      Gas gas(100'000);
      const Bytes input;
      EncodedCallMessage root(origin, first, gas, uint256_t(0), input);
      CHECK(host.executor.execute(root).empty());
      CHECK(uint256_t(gas) == uint256_t(99'983));
      for (int i = 0; i < 2; ++i) {
        evmc_message child{};
        child.kind = EVMC_CALL; child.gas = 100'000;
        child.sender = bytes::cast<evmc_address>(origin);
        child.recipient = child.code_address = bytes::cast<evmc_address>(first);
        const auto result = host.executor.call(child);
        CHECK(result.status_code == EVMC_SUCCESS);
        CHECK(result.gas_left == 99'983);
        CHECK(result.gas_refund == 0);
      }
    }
  }
}

TEST_CASE("Real refundable SSTORE children stay gross through native success failure and simulation",
          "[regression][evm-gross-only]") {
  using namespace TGrossGas;
  for (const bool fail : {false, true}) {
    for (const bool simulate : {false, true}) {
      DYNAMIC_SECTION("fail=" << fail << " simulate=" << simulate) {
        StateFixture env;
        Host host;
        host.install(first, clearDirty); host.install(second, clearDirty);
        host.context.addContract(bridge, std::make_unique<NativeBridge>());
        host.context.commit();
        const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<bool>("run").value);
        Bytes input(selector.begin(), selector.end());
        Utils::appendBytes(input, ABI::Encoder::encodeData(fail));
        Gas gas(1'000'000);
        {
          ContractHost dispatcher(host.vm, env.chain.storage(), Hash{}, host.context);
          EncodedCallMessage message(origin, bridge, gas, uint256_t(0), input);
          const auto run = [&] { return simulate ? dispatcher.simulate(message) : dispatcher.execute(message); };
          if (fail) {
            std::string error;
            try { run(); } catch (const std::exception& exception) { error = exception.what(); }
            CHECK(error.find("gross-gas late native failure") != std::string::npos);
          } else CHECK_NOTHROW(run());
        }
        // Root 21000 + one native entry 1000 + two refundable children 20109.
        CHECK(uint256_t(1'000'000) - uint256_t(gas) == uint256_t(62'218));
        CHECK(host.context.retrieve(first, Hash{}) == Hash{});
        CHECK(host.context.retrieve(second, Hash{}) == Hash{});
      }
    }
  }
}

TEST_CASE("Pinned engine produces refunds while nested EVM host settlement remains gross",
          "[regression][evm-gross-only]") {
  using namespace TGrossGas;
  {
    Host host; host.install(first, clearDirty);
    evmc_message message{};
    message.kind = EVMC_CALL; message.gas = 1'000'000;
    message.sender = bytes::cast<evmc_address>(origin);
    message.recipient = message.code_address = bytes::cast<evmc_address>(first);
    const evmc::Result raw(::evmc_execute(host.vm, &host.executor.get_interface(), host.executor.to_context(),
      EVMC_PRAGUE, &message, clearDirty.data(), clearDirty.size()));
    REQUIRE(raw.status_code == EVMC_SUCCESS);
    CHECK(raw.gas_left == 1'000'000 - 20'109);
    CHECK(raw.gas_refund == 19'900); // genuine engine counter, not a mock-only fixture
    host.context.revert();
  }
  for (const bool fail : {false, true}) {
    DYNAMIC_SECTION("enclosing revert=" << fail) {
      StateFixture env;
      Host host; host.install(first, clearDirty); host.install(second, clearDirty);
      Bytes runtime;
      for (const auto& child : {first, second}) {
        const Bytes args{0x5f,0x5f,0x5f,0x5f,0x5f,0x73};
        runtime.insert(runtime.end(), args.begin(), args.end());
        runtime.insert(runtime.end(), child.begin(), child.end());
        runtime.insert(runtime.end(), {0x5a,0xf1,0x50}); // GAS; CALL; POP
      }
      if (fail) runtime.insert(runtime.end(), {0x5f,0x5f,0xfd});
      else runtime.push_back(0x00);
      const Address parent = bytes::hex("0xa200000000000000000000000000000000000005");
      host.install(parent, runtime);
      Gas gas(1'000'000);
      {
        ContractHost dispatcher(host.vm, env.chain.storage(), Hash{}, host.context);
        const Bytes input;
        EncodedCallMessage message(origin, parent, gas, uint256_t(0), input);
        if (fail) CHECK_THROWS(dispatcher.execute(message));
        else CHECK_NOTHROW(dispatcher.execute(message));
      }
      // Each warm CALL site costs 5*PUSH0(2)+PUSH20(3)+GAS(2)+CALL(100)+POP(2)=117.
      CHECK(uint256_t(1'000'000) - uint256_t(gas) == uint256_t(61'452 + (fail ? 4 : 0)));
      CHECK(host.context.retrieve(first, Hash{}) == Hash{});
      CHECK(host.context.retrieve(second, Hash{}) == Hash{});
    }
  }
}

TEST_CASE("Pinned engine reports clean clear and original-value restore refunds",
          "[regression][evm-gross-only]") {
  using namespace TGrossGas;
  const auto revision = GENERATE(EVMC_PRAGUE, EVMC_OSAKA);
  const auto restore = GENERATE(false, true);
  CAPTURE(revision, restore);

  // SSTORE(slot 0, 0), followed optionally by SSTORE(slot 0, original).
  Bytes runtime{0x5f, 0x5f, 0x55};
  if (restore) runtime.insert(runtime.end(), {0x60, 0x07, 0x5f, 0x55});
  runtime.push_back(0x00);
  Host host;
  host.install(first, runtime);
  const Hash original(uint256_t(7));
  host.context.store(first, Hash{}, original);
  host.context.commit();

  evmc_message message{};
  message.kind = EVMC_CALL;
  message.gas = 1'000'000;
  message.sender = bytes::cast<evmc_address>(origin);
  message.recipient = message.code_address = bytes::cast<evmc_address>(first);
  const evmc::Result result(::evmc_execute(host.vm, &host.executor.get_interface(),
    host.executor.to_context(), revision, &message, runtime.data(), runtime.size()));
  REQUIRE(result.status_code == EVMC_SUCCESS);
  // Warm clean clear costs 2900 and earns 4800. Restoring the original removes
  // the clear credit and earns 2900 - 100. The stack pushes cost 4 or 9.
  CHECK(result.gas_left == message.gas - (restore ? 3009 : 2904));
  CHECK(result.gas_refund == (restore ? 2800 : 4800));
  CHECK(host.context.retrieve(first, Hash{}) == (restore ? original : Hash{}));
  host.context.revert();
  CHECK(host.context.retrieve(first, Hash{}) == original);
}

TEST_CASE("Signed refundable SSTORE settlement receipts burned fees and replay remain gross",
          "[regression][evm-gross-only]") {
  using namespace TGrossGas;
  StateFixture env;
  // Calldata word -> SSTORE(0). Gross cost is 20007 for add and 2907 for
  // clean deletion, which produces a genuine EVMC refund counter of 4800.
  // Both run at heights 11 and 12, so the type-2 calldata intrinsic is also
  // charged once: 31 zero bytes and one nonzero byte add 140,
  // 32 zero bytes add 128. The sender pays the declared 1,000,000;
  // the gross amounts are the really used gas.
  const Address deployed = env.deploy(Bytes{0x5f,0x35,0x5f,0x55,0x00});
  const auto added = env.apply(env.chain, deployed, Utils::makeBytes(Hash(uint256_t(7))), 1, 11);
  CHECK(added.used == 1'000'000);
  // EIP-2929: SSTORE to a slot not yet accessed adds the 2,100 cold charge above height 10.
  CHECK(added.executed == 41'147 + 2'100);
  const std::string image = env.root + "/before-clear";
  env.chain.state().saveSnapshot(image);
  const std::string restoreRoot = SDKTestSuite::createTestDumpPath("grossGasReplay");
  Chain restored(SDKTestSuite::getOptionsForTest(restoreRoot), restoreRoot);
  restored.state().loadSnapshot(image, false);
  const auto direct = env.apply(env.chain, deployed, Bytes(32, 0), 2, 12);
  const auto replayed = env.apply(restored, deployed, Bytes(32, 0), 2, 12);
  CHECK(direct.used == 1'000'000);
  CHECK(direct.executed == 24'035 + 2'100);
  CHECK(replayed.used == direct.used);
  CHECK(replayed.executed == direct.executed);
  CHECK(replayed.hash == direct.hash);
  CHECK(restored.state().getNativeBalance(env.signer) == env.chain.state().getNativeBalance(env.signer));
  const std::string a = env.root + "/after", b = restoreRoot + "/after";
  env.chain.state().saveSnapshot(a); restored.state().saveSnapshot(b);
  const auto left = DB(a).getBatch(Bytes{}), right = DB(b).getBatch(Bytes{});
  REQUIRE(left.size() == right.size());
  CHECK(std::equal(left.begin(), left.end(), right.begin(), right.end(), [](const auto& x, const auto& y) {
    return x.key == y.key && x.value == y.value;
  }));
}
