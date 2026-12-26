#include "libs/catch2/catch_amalgamated.hpp"
#include "evmone/evmone.h"
#include "bytes/cast.h"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/evmcontractexecutor.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>

namespace TTransientEdge {
const Address sender = bytes::hex("0xa100000000000000000000000000000000000001");
const Address target = bytes::hex("0xa100000000000000000000000000000000000002");

struct Host {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context = ExecutionContext::Builder()
    .storage(storage).accounts(accounts).contracts(contracts).evmContracts(code)
    .blockGasLimit(30'000'000).blockNumber(10).blockTimestamp(1'700'000'000'000'010ULL)
    .txIndex(0).blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  EvmContractExecutor executor{context, vm.get(), IndexingMode::RPC_TRACE};
  void install(const Address& address, const Bytes& runtime) {
    auto account = context.createAccount(address);
    account.setContractType(ContractType::EVM);
    account.setNonce(1);
    const auto hash = Utils::sha3(runtime);
    account.setCode(context.checkEVMContract(hash, runtime), hash);
    context.commit();
  }
};

// SplitMix64 has a fully specified sequence; Catch's seed and stdlib PRNG
// implementations cannot change a counterexample. Values/slots use all bytes.
uint64_t next(uint64_t& state) {
  uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}
Hash randomWord(uint64_t& state) {
  Bytes value(32);
  for (size_t i = 0; i < 32; i += 8) {
    const auto n = next(state);
    for (size_t j = 0; j < 8; ++j) value[i + j] = uint8_t(n >> (8 * j));
  }
  return Hash(value);
}
evmc::bytes32 raw(const Hash& value) { return bytes::cast<evmc::bytes32>(value); }
evmc::address raw(const Address& value) { return bytes::cast<evmc::address>(value); }

struct Chain {
  const std::string root = SDKTestSuite::createTestDumpPath("transientReplay");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const PrivKey key = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Blockchain chain{options, root};
  Chain() {
    chain.state().initChain(9, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(signer, uint256_t("1000000000000000000000"));
  }
  void apply(State& state, std::optional<Address> to, const Bytes& input,
             uint64_t nonce, uint64_t height) const {
    TxBlock tx(to, signer, input, options.getChainID(), uint256_t(nonce), uint256_t(0),
      FeeProfile::price, FeeProfile::price, uint256_t(1'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),
      height == 10 ? Hash{} : Hash(uint256_t(height - 1)), Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash(uint256_t(height)), Hash{});
    std::vector<bool> success; std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    state.processBlock(block, success, used, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(success.front());
    REQUIRE(used.size() == 1);
    CHECK(used.front() > 0);
  }
};

void checkStorageImage(State& state, const std::string& path, const Address& address, uint8_t latest) {
  state.saveSnapshot(path);
  const auto rows = DB(path).getBatch(DBPrefix::vmStorage);
  Bytes key(address.begin(), address.end());
  const Hash slot(uint256_t(1));
  key.insert(key.end(), slot.begin(), slot.end());
  // No TSTORE word (slot 0) is serialized. Slot 1 deliberately records the
  // read-your-write positive control, proving that the transaction executed.
  REQUIRE(rows.size() == 1);
  CHECK(rows.front().key == key);
  CHECK(rows.front().value == Utils::makeBytes(Hash(uint256_t(latest))));
}

class NativeFailure final : public DynamicContract {
public:
  NativeFailure(const Address& self) : DynamicContract("TransientFailure", self, sender, 1) {
    registerContractFunctions();
  }
  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<NativeFailure>(std::vector<std::string>{},
      std::make_tuple("fail", &NativeFailure::fail, FunctionTypes::NonPayable,
        std::vector<std::string>{}));
  }
  void fail() {
    getHost()->context().storeTransient(getContractAddress(), Hash{}, Hash(uint256_t(99)));
    throw DynamicException("transient native poison");
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("fail", &NativeFailure::fail, FunctionTypes::NonPayable, this));
  }
};
}

TEST_CASE("Seeded full-width transient frames match independent value snapshots",
          "[regression][transient-journal-edge]") {
  using namespace TTransientEdge;
  for (const uint64_t seed : {0ULL, 1ULL, 0x1153ULL, 0xffffffffffffffffULL}) {
    CAPTURE(seed);
    Host host;
    uint64_t rng = seed;
    using Key = std::pair<size_t, size_t>;
    std::map<Key, Hash> expected;
    std::array<Address, 4> addresses{sender, target, Address{}, Address(bytes::hex(
      "0xffffffffffffffffffffffffffffffffffffffff"))};
    std::array<Hash, 8> slots{};
    for (auto& slot : slots) slot = randomWord(rng);
    slots[0] = Hash{};
    size_t step = 0;
    const auto verify = [&] {
      for (size_t a = 0; a < addresses.size(); ++a) {
        for (size_t s = 0; s < slots.size(); ++s) {
          const auto found = expected.find({a, s});
          const Hash value = found == expected.end() ? Hash{} : found->second;
          INFO("seed=" << seed << " step=" << step << " address=" << a << " slot=" << s);
          REQUIRE(host.executor.get_transient_storage(raw(addresses[a]), raw(slots[s])) == raw(value));
        }
      }
      REQUIRE_FALSE(host.context.hasTransientFault());
      REQUIRE(host.storage.empty());
    };
    // Each oracle checkpoint copies VALUES. It knows nothing about BDK undo
    // records, existence markers, or the production journal's representation.
    std::function<void(unsigned)> frame = [&](unsigned depth) {
      auto checkpoint = host.context.checkpoint();
      const auto before = expected;
      for (unsigned i = 0; i < 24; ++i) {
        ++step;
        const size_t a = next(rng) % addresses.size(), s = next(rng) % slots.size();
        const Hash value = i % 3 == 0 ? Hash{} : randomWord(rng);
        host.executor.set_transient_storage(raw(addresses[a]), raw(slots[s]), raw(value));
        expected[{a, s}] = value;
        verify();
        if (depth < 3 && i % 8 == 0) frame(depth + 1);
      }
      if (next(rng) & 1) checkpoint.commit();
      else { checkpoint.revert(); expected = before; }
      verify();
    };
    frame(0);
    host.context.revert(); expected.clear(); verify();
    frame(0);
    host.context.commit(); expected.clear(); verify();
  }
}

TEST_CASE("Transient undo remains valid across map growth and absent-key assignment faults",
          "[regression][transient-journal-edge]") {
  using namespace TTransientEdge;
  Host host;
  host.context.storeTransient(target, Hash{}, Hash(uint256_t(17)));
  auto outer = host.context.checkpoint();
  host.context.storeTransient(target, Hash{}, Hash{});
  {
    auto child = host.context.checkpoint();
    for (unsigned i = 1; i <= 512; ++i)
      host.context.storeTransient(target, Hash(uint256_t(i)), Hash(uint256_t(i + 1)));
    child.commit();
  }
  const Hash absent(uint256_t(513));
  host.context.armTransientFault(ExecutionContext::TransientFaultPoint::MapAssign);
  CHECK_NOTHROW(host.executor.set_transient_storage(raw(target), raw(absent), raw(Hash(uint256_t(7)))));
  CHECK(host.context.hasTransientFault());
  CHECK(host.context.retrieveTransient(target, absent) == Hash{});
  outer.revert();
  CHECK(host.context.retrieveTransient(target, Hash{}) == Hash(uint256_t(17)));
  for (unsigned i = 1; i <= 513; ++i)
    REQUIRE(host.context.retrieveTransient(target, Hash(uint256_t(i))) == Hash{});
  // Poison is transaction-wide: reverting a frame must not erase the latch.
  CHECK(host.context.hasTransientFault());
  host.context.revert();
  CHECK_FALSE(host.context.hasTransientFault());
}

TEST_CASE("Real State transient writes clear between signed transactions and snapshot replay",
          "[regression][transient-journal-edge]") {
  using namespace TTransientEdge;
  Chain env;
  const Address deployed = generateContractAddress(uint64_t(0), env.signer);
  // TLOAD(0); SSTORE(0, loaded); TSTORE(0, CALLDATALOAD(0));
  // TLOAD(0); SSTORE(1, loaded); STOP. A leaked prior word becomes a durable
  // slot-0 row; a missing TSTORE becomes a missing slot-1 positive control.
  const Bytes runtime{0x5f,0x5c,0x5f,0x55,0x5f,0x35,0x5f,0x5d,0x5f,0x5c,0x60,0x01,0x55,0x00};
  Bytes creation{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
  creation.insert(creation.end(), runtime.begin(), runtime.end());
  env.apply(env.chain.state(), std::nullopt, creation, 0, 10);
  env.apply(env.chain.state(), deployed, Utils::makeBytes(Hash(uint256_t(7))), 1, 11);
  const std::string saved = env.root + "/saved";
  checkStorageImage(env.chain.state(), saved, deployed, 7);
  const std::string restoredRoot = SDKTestSuite::createTestDumpPath("transientRestored");
  Blockchain restored(SDKTestSuite::getOptionsForTest(restoredRoot), restoredRoot);
  restored.state().loadSnapshot(saved, false);
  env.apply(env.chain.state(), deployed, Utils::makeBytes(Hash(uint256_t(9))), 2, 12);
  env.apply(restored.state(), deployed, Utils::makeBytes(Hash(uint256_t(9))), 2, 12);
  const std::string direct = env.root + "/direct", replay = restoredRoot + "/replayed";
  checkStorageImage(env.chain.state(), direct, deployed, 9);
  checkStorageImage(restored.state(), replay, deployed, 9);
  const auto a = DB(direct).getBatch(Bytes{}), b = DB(replay).getBatch(Bytes{});
  REQUIRE(a.size() == b.size());
  CHECK(std::equal(a.begin(), a.end(), b.begin(), [](const auto& x, const auto& y) {
    return x.key == y.key && x.value == y.value;
  }));
}

TEST_CASE("Ignored native failure discards transient words from both runtimes",
          "[regression][transient-journal-edge]") {
  using namespace TTransientEdge;
  Chain env;
  Host host;
  const Address native = bytes::hex("0xa100000000000000000000000000000000000003");
  NativeFailure::registerContract();
  host.context.addContract(native, std::make_unique<NativeFailure>(native));
  host.context.commit();
  // TSTORE(0,7); MSTORE(0, selector); CALL(native, calldata[28:32]); POP;
  // TSTORE(0,9); SSTORE(1,42); STOP. Ignoring the child result cannot commit.
  Bytes runtime{0x60,0x07,0x5f,0x5d,0x63};
  const auto selector = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>("fail").value);
  runtime.insert(runtime.end(), selector.begin(), selector.end());
  const Bytes args{0x5f,0x52,0x5f,0x5f,0x60,0x04,0x60,0x1c,0x5f,0x73};
  runtime.insert(runtime.end(), args.begin(), args.end());
  runtime.insert(runtime.end(), native.begin(), native.end());
  const Bytes tail{0x5a,0xf1,0x50,0x60,0x09,0x5f,0x5d,0x60,0x2a,0x60,0x01,0x55,0x00};
  runtime.insert(runtime.end(), tail.begin(), tail.end());
  host.install(target, runtime);
  {
    ContractHost dispatcher(host.vm.get(), env.chain.storage(), Hash{}, host.context);
    Gas gas(1'000'000);
    const Bytes input;
    EncodedCallMessage message(sender, target, gas, uint256_t(0), input);
    CHECK_THROWS_AS(dispatcher.execute(message), DynamicException);
  }
  CHECK(host.context.retrieveTransient(target, Hash{}) == Hash{});
  CHECK(host.context.retrieveTransient(native, Hash{}) == Hash{});
  CHECK(host.storage.empty());
  CHECK(host.context.getEvents().empty());
  CHECK_FALSE(host.context.hasTransientFault());
}

TEST_CASE("Ordinary ContractHost simulation permits TSTORE and discards it before reuse",
          "[regression][transient-journal-edge]") {
  using namespace TTransientEdge;
  Chain env;
  Host host;
  // Return the slot before the write and a fresh TLOAD after TSTORE. Both
  // roots use the same recipient, so the first word detects any leaked value.
  host.install(target, Bytes{
    0x5f,0x5c,0x5f,0x52,      // MSTORE(0, TLOAD(0))
    0x5f,0x35,0x5f,0x5d,      // TSTORE(0, CALLDATALOAD(0))
    0x5f,0x5c,0x60,0x20,0x52, // MSTORE(32, TLOAD(0))
    0x60,0x40,0x5f,0xf3       // RETURN(0, 64)
  });
  for (const bool simulate : {true, false}) {
    DYNAMIC_SECTION("simulation=" << simulate) {
      for (const uint8_t value : {7, 9}) {
        {
          ContractHost dispatcher(host.vm.get(), env.chain.storage(), Hash{}, host.context);
          Gas gas(1'000'000);
          const Bytes input = Utils::makeBytes(Hash(uint256_t(value)));
          EncodedCallMessage message(sender, target, gas, uint256_t(0), input);
          Bytes expected(32, 0);
          expected.insert(expected.end(), input.begin(), input.end());
          const auto result = simulate ? dispatcher.simulate(message) : dispatcher.execute(message);
          REQUIRE(result == expected);
          // Simulation is still staged here. execute() has already committed
          // the root and cleared its transient slots.
          const Hash expectedStaged = simulate ? Hash(uint256_t(value)) : Hash{};
          CHECK(host.context.retrieveTransient(target, Hash{}) == expectedStaged);
        }
        CHECK(host.context.retrieveTransient(target, Hash{}) == Hash{});
        CHECK(host.storage.empty());
      }
    }
  }
}
