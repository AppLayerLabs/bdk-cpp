/*
Copyright (c) [2023-2024] [AppLayer Developers]
Distributed under the MIT License.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/templates/throwtestB.h"
#include "bytes/hex.h"
#include "bytes/cast.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <filesystem>
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <vector>

namespace TCreateExactStorage {
struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context{ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
    .build()};
  EvmContractExecutor executor{context, vm.get(), IndexingMode::RPC_TRACE};
};
}

TEST_CASE("CREATE entry rejects sparse storage in an absent account before initcode",
          "[unit][contract][create-exact-storage-entry]") {
  using namespace TCreateExactStorage;
  const Address creator = bytes::hex("0x5000000000000000000000000000000000000001");
  const Bytes revertingInitcode{0x60, 0x00, 0x60, 0x00, 0xfd};
  const Hash highSlot = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000001");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");

  for (const bool salted : {false, true}) {
    Fixture fixture;
    fixture.accounts.emplace(creator, Account(1000, 3));
    const Hash salt(uint256_t(11));
    const Address destination = salted
      ? generateContractAddress(creator, salt, revertingInitcode)
      : generateContractAddress(uint64_t(3), creator);
    fixture.storage.emplace(StorageKeyView(destination, highSlot), highValue);
    const Bytes creatorBefore = fixture.accounts.at(creator)->serialize();
    const size_t accountCount = fixture.accounts.size();
    const size_t storageCount = fixture.storage.size();
    Gas gas(1'000'000);

    if (salted) {
      EncodedSaltCreateMessage msg(creator, gas, uint256_t(0), revertingInitcode, salt);
      CHECK_THROWS_WITH(fixture.executor.execute(msg), Catch::Matchers::ContainsSubstring("creation destination collides"));
    } else {
      EncodedCreateMessage msg(creator, gas, uint256_t(0), revertingInitcode);
      CHECK_THROWS_WITH(fixture.executor.execute(msg), Catch::Matchers::ContainsSubstring("creation destination collides"));
    }
    CHECK_FALSE(fixture.accounts.contains(destination));
    CHECK(fixture.accounts.size() == accountCount);
    CHECK(fixture.accounts.at(creator)->serialize() == creatorBefore);
    CHECK(fixture.storage.size() == storageCount);
    CHECK(fixture.storage.at(StorageKeyView(destination, highSlot)) == highValue);
    CHECK(fixture.contracts.empty());
    CHECK(fixture.code.empty());
    CHECK(fixture.context.getEvents().empty());
  }
}

TEST_CASE("Creation destination facts cover complete current storage and preserve membership",
          "[unit][contract][create-exact-storage-facts]") {
  using namespace TCreateExactStorage;
  Fixture fixture;
  const Address destination = bytes::hex("0x4100000000000000000000000000000000000001");
  const Address other = bytes::hex("0x4000000000000000000000000000000000000001");
  const Hash lowSlot(uint256_t(32));
  const Hash highSlot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");
  fixture.storage.emplace(StorageKeyView(other, highSlot), highValue);
  fixture.storage.emplace(StorageKeyView(destination, lowSlot), Hash{});

  auto facts = fixture.context.inspectCreationDestination(destination);
  CHECK_FALSE(facts.present);
  CHECK_FALSE(facts.collision());
  CHECK(fixture.accounts.empty());
  CHECK(fixture.storage.size() == 2);

  fixture.accounts.emplace(destination, Account(100, 0));
  const Bytes prefunded = fixture.accounts.at(destination)->serialize();
  facts = fixture.context.inspectCreationDestination(destination);
  CHECK(facts.present);
  CHECK_FALSE(facts.collision());
  CHECK(fixture.accounts.at(destination)->serialize() == prefunded);

  fixture.storage.emplace(StorageKeyView(destination, highSlot), highValue);
  facts = fixture.context.inspectCreationDestination(destination);
  CHECK(facts.storageOccupied);
  CHECK(facts.collision());
  CHECK(fixture.storage.size() == 3);

  {
    auto clear = fixture.context.checkpoint();
    fixture.context.store(destination, highSlot, Hash{});
    facts = fixture.context.inspectCreationDestination(destination);
    CHECK_FALSE(facts.storageOccupied);
    CHECK_FALSE(facts.collision());
    clear.revert();
  }
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  CHECK(fixture.storage.at(StorageKeyView(destination, highSlot)) == highValue);

  fixture.accounts.at(destination)->nonce = 1;
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->nonce = 0;
  fixture.accounts.at(destination)->code = std::make_shared<Bytes>(Bytes{0x00});
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->code.reset();
  fixture.accounts.at(destination)->contractType = ContractType::CPP;
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->contractType = ContractType::NOT_A_CONTRACT;

  fixture.context.store(destination, highSlot, Hash{});
  CHECK_FALSE(fixture.context.inspectCreationDestination(destination).collision());
  // A stale hash or an EVM type marker is not itself executable code. The
  // selected predicate is nonce, actual nonempty code, or nonzero storage.
  fixture.accounts.at(destination)->codeHash = Hash(uint256_t(9));
  fixture.accounts.at(destination)->contractType = ContractType::EVM;
  CHECK_FALSE(fixture.context.inspectCreationDestination(destination).collision());
  fixture.accounts.at(destination)->codeHash = Hash{};
  fixture.accounts.at(destination)->contractType = ContractType::NOT_A_CONTRACT;
  fixture.contracts.emplace(destination, nullptr);
  CHECK(fixture.context.inspectCreationDestination(destination).collision());
  CHECK(fixture.accounts.at(destination)->serialize() == prefunded);
}

TEST_CASE("Fresh creation may initialize a high slot after admission",
          "[unit][contract][create-exact-storage-initcode]") {
  using namespace TCreateExactStorage;
  Fixture fixture;
  const Address creator = bytes::hex("0x5200000000000000000000000000000000000001");
  fixture.accounts.emplace(creator, Account(1000, 3));
  const Bytes initcode{0x60, 0x01, 0x60, 0x20, 0x55, 0x60, 0x00, 0x60, 0x00, 0xf3};
  const Address destination = generateContractAddress(uint64_t(3), creator);
  Gas gas(1'000'000);
  EncodedCreateMessage msg(creator, gas, uint256_t(0), initcode);
  CHECK(fixture.executor.execute(msg) == destination);
  CHECK(fixture.accounts.contains(destination));
  CHECK(fixture.storage.at(StorageKeyView(destination, Hash(uint256_t(32)))) == Hash(uint256_t(1)));
}

TEST_CASE("Creation inspection compares all slot, address and value bytes",
          "[unit][contract][create-exact-storage-width]") {
  using namespace TCreateExactStorage;
  Fixture fixture;
  const Address target = bytes::hex("0x01000000000000000000000000000000000000aa");
  const Address otherFirstByte = bytes::hex("0x02000000000000000000000000000000000000aa");
  const Address otherLastByte = bytes::hex("0x01000000000000000000000000000000000000ab");
  const Hash lowSlot = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000021");
  const Hash highSlot = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000021");
  const Hash highValue = bytes::hex("0x8000000000000000000000000000000000000000000000000000000000000000");
  fixture.storage.emplace(StorageKeyView(otherFirstByte, highSlot), highValue);
  fixture.storage.emplace(StorageKeyView(otherLastByte, lowSlot), highValue);
  fixture.storage.emplace(StorageKeyView(target, lowSlot), Hash{});
  for (uint64_t i = 0; i < 4096; ++i) {
    fixture.storage.emplace(StorageKeyView(otherFirstByte, Hash(uint256_t(1000 + i))), Hash(uint256_t(i + 1)));
  }
  const size_t before = fixture.storage.size();
  CHECK_FALSE(fixture.context.inspectCreationDestination(target).collision());
  CHECK(fixture.storage.size() == before);
  fixture.storage.emplace(StorageKeyView(target, highSlot), highValue);
  // Repeated lookups in a larger distractor state must have the same answer;
  // no latency or constant-time claim is inferred from this bounded test.
  for (unsigned attempt = 0; attempt < 32; ++attempt)
    CHECK(fixture.context.inspectCreationDestination(target).storageOccupied);
  CHECK(fixture.storage.size() == before + 1);
  CHECK_FALSE(fixture.accounts.contains(target));
}

namespace TCreateExactStorage {
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};
}

TEST_CASE("Native factory rejects sparse destination before construction",
          "[unit][contract][create-exact-storage-native]") {
  using namespace TCreateExactStorage;
  ThrowTestB::registerContract();
  const std::string root = Utils::getTestDumpPath() + "/createExactStorageNative";
  std::filesystem::remove_all(root);
  OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "create-exact-storage-native");
  Fixture fixture;
  ContractHost host(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  const Address creator = bytes::hex("0x4300000000000000000000000000000000000001");
  const Address destination = bytes::hex("0x4300000000000000000000000000000000000002");
  const Hash slot(uint256_t(65536));
  const Hash value(uint256_t(1));
  fixture.storage.emplace(StorageKeyView(destination, slot), value);
  evmc_message message{};
  message.sender = bytes::cast<evmc_address>(creator);

  CHECK_THROWS_WITH(ContractFactory::createNewContract<ThrowTestB>(
      message, destination, fixture.contracts, uint64_t(8080), &host),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == value);
  CHECK(fixture.contracts.empty());
  CHECK(fixture.context.getEvents().empty());
}

namespace TCreateExactStorage {
// Test-target-only contract. It writes the future CREATE destination through
// the real transaction context, so State's own snapshot writer certifies the
// row and the fresh loader must restore it without a read or prewarm.
class StorageSeedProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  inline static unsigned constructionCount = 0;

  StorageSeedProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("StorageSeedProbe", self, creator, chainId) {
    ++constructionCount;
    registerContractFunctions();
  }
  StorageSeedProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) { registerContractFunctions(); }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<StorageSeedProbe>(
        std::vector<std::string>{},
        std::make_tuple("seed", &StorageSeedProbe::seed, FunctionTypes::NonPayable,
          std::vector<std::string>{"destination", "slot", "value"}));
    });
  }

  void seed(const Address& destination, const Hash& slot, const Hash& value) {
    getHost()->context().store(destination, slot, value);
  }

  DBBatch dump() const override { return BaseContract::dump(); }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("seed", &StorageSeedProbe::seed,
      FunctionTypes::NonPayable, this));
  }
};

void installStorageSeedProbe() {
  StorageSeedProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "StorageSeedProbe",
    [] { StorageSeedProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<StorageSeedProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<StorageSeedProbe>(address, db);
    }
  });
}
}

TEST_CASE("Native destination gate runs before the constructor",
          "[unit][contract][create-exact-storage-constructor]") {
  using namespace TCreateExactStorage;
  installStorageSeedProbe();
  const std::string root = Utils::getTestDumpPath() + "/createExactStorageConstructor";
  std::filesystem::remove_all(root);
  OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "create-exact-storage-constructor");
  Fixture fixture;
  ContractHost host(fixture.vm.get(), chain.storage(), Hash{}, fixture.context);
  const Address destination = bytes::hex("0x4400000000000000000000000000000000000001");
  const Address creator = bytes::hex("0x4400000000000000000000000000000000000002");
  const Hash slot(uint256_t(33));
  fixture.storage.emplace(StorageKeyView(destination, slot), Hash(uint256_t(1)));
  evmc_message message{};
  message.sender = bytes::cast<evmc_address>(creator);
  const unsigned before = StorageSeedProbe::constructionCount;
  CHECK_THROWS_WITH(ContractFactory::createNewContract<StorageSeedProbe>(
      message, destination, fixture.contracts, uint64_t(8080), &host),
    Catch::Matchers::ContainsSubstring("creation destination collides"));
  CHECK(StorageSeedProbe::constructionCount == before);
  CHECK_FALSE(fixture.accounts.contains(destination));
  CHECK(fixture.contracts.empty());
  CHECK(fixture.storage.at(StorageKeyView(destination, slot)) == Hash(uint256_t(1)));
}

TEST_CASE("Restored sparse storage rejects a signed creation without prewarming",
          "[integration][contract][create-exact-storage-durable]") {
  using namespace TCreateExactStorage;
  installStorageSeedProbe();
  const std::string root = SDKTestSuite::createTestDumpPath("createExactStorageDurable");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  const std::string snapshot = root + "/snapshot";
  const PrivKey writerKey = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000003"));
  const PrivKey creatorKey = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address writer = Secp256k1::toAddress(Secp256k1::toUPub(writerKey));
  const Address creator = Secp256k1::toAddress(Secp256k1::toUPub(creatorKey));
  const Bytes validatorPub = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  const Address destination = generateContractAddress(uint64_t(0), creator);
  const Hash slot = bytes::hex("0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  const Hash value(uint256_t(1));
  Address probeAddress;
  uint64_t lastGasUsed = 0;

  const auto apply = [&](State& state, const PrivKey& key, const Address& from,
                         std::optional<Address> to, const Bytes& input,
                         uint64_t nonce, uint64_t height) {
    TxBlock tx(to, from, input, options.getChainID(), uint256_t(nonce),
      uint256_t(0), uint256_t(1), uint256_t(1), uint256_t(1'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> transactions;
    transactions.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validatorPub)),
      Hash{}, Hash{}, 1'700'000'000'000'001ULL + height, height,
      std::move(transactions), Hash{}, Hash{});
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
    REQUIRE(succeeded.size() == 1);
    REQUIRE(gasUsed.size() == 1);
    lastGasUsed = gasUsed.front();
    // vector<bool>::front() returns a proxy tied to the local vector.
    // Materialize the receipt before the vector is destroyed.
    return bool(succeeded.front());
  };

  {
    Blockchain initial(options, root);
    initial.state().initChain(9, 1'700'000'000ULL, {{validatorPub, 10}});
    initial.state().setBalance(writer, uint256_t(1'000'000'000'000'000'000ULL));
    initial.state().setBalance(creator, uint256_t(1'000'000'000'000'000'000ULL));

    const std::string createSignature = "createNew" +
      Utils::getRealTypeName<StorageSeedProbe>() + "Contract()";
    const Hash createHash = Utils::sha3(Utils::create_view_span(createSignature));
    const Bytes createInput(createHash.begin(), createHash.begin() + 4);
    REQUIRE(apply(initial.state(), writerKey, writer,
      ProtocolContractAddresses.at("ContractManager"), createInput, 0, 10));
    const auto native = initial.state().getCppContracts();
    const auto probe = std::find_if(native.begin(), native.end(), [](const auto& entry) {
      return entry.first == "StorageSeedProbe";
    });
    REQUIRE(probe != native.end());
    probeAddress = probe->second;

    const auto seedSelector = UintConv::uint32ToBytes(
      ABI::FunctorEncoder::encode<Address, Hash, Hash>("seed").value);
    Bytes seedInput(seedSelector.begin(), seedSelector.end());
    Utils::appendBytes(seedInput, ABI::Encoder::encodeData(destination, slot, value));
    REQUIRE(apply(initial.state(), writerKey, writer, probe->second, seedInput, 1, 11));
    initial.state().saveSnapshot(snapshot);
  }

  const auto rowsBefore = DB(snapshot).getBatch(DBPrefix::vmStorage);
  REQUIRE(std::any_of(rowsBefore.begin(), rowsBefore.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));

  const std::string reloadRoot = SDKTestSuite::createTestDumpPath("createExactStorageDurableReload");
  Blockchain restored(SDKTestSuite::getOptionsForTest(reloadRoot), reloadRoot);
  restored.state().loadSnapshot(snapshot, false);
  CHECK(restored.state().getNativeNonce(creator) == 0);
  const uint256_t creatorBalanceBefore = restored.state().getNativeBalance(creator);
  // Valid initcode returns a one-byte runtime. If admission is skipped, this
  // transaction succeeds and overwrites the storage-only destination.
  const Bytes initcode{0x60, 0x01, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};
  CHECK_FALSE(apply(restored.state(), creatorKey, creator, std::nullopt, initcode, 0, 12));
  CHECK(restored.state().getNativeNonce(creator) == 1);
  CHECK(lastGasUsed > 0);
  CHECK(restored.state().getNativeBalance(creator) + uint256_t(lastGasUsed) == creatorBalanceBefore);
  CHECK(restored.state().getNativeBalance(destination) == 0);

  const std::string after = reloadRoot + "/after";
  restored.state().saveSnapshot(after);
  DB db(after);
  const auto accounts = db.getBatch(DBPrefix::nativeAccounts);
  CHECK(std::none_of(accounts.begin(), accounts.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(destination);
  }));
  const auto words = db.getBatch(DBPrefix::vmStorage);
  CHECK(std::any_of(words.begin(), words.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(value);
  }));

  // A committed clear retains a zero-valued row in the current storage map.
  // After another canonical snapshot/reload, that row must admit creation.
  const std::string clearRoot = SDKTestSuite::createTestDumpPath("createExactStorageDurableClear");
  Blockchain clearChain(SDKTestSuite::getOptionsForTest(clearRoot), clearRoot);
  clearChain.state().loadSnapshot(snapshot, false);
  const auto seedSelector = UintConv::uint32ToBytes(
    ABI::FunctorEncoder::encode<Address, Hash, Hash>("seed").value);
  Bytes clearInput(seedSelector.begin(), seedSelector.end());
  Utils::appendBytes(clearInput, ABI::Encoder::encodeData(destination, slot, Hash{}));
  REQUIRE(apply(clearChain.state(), writerKey, writer, probeAddress, clearInput, 2, 12));
  const std::string clearSnapshot = clearRoot + "/cleared";
  clearChain.state().saveSnapshot(clearSnapshot);
  const auto zeroRows = DB(clearSnapshot).getBatch(DBPrefix::vmStorage);
  REQUIRE(std::any_of(zeroRows.begin(), zeroRows.end(), [&](const DBEntry& row) {
    return row.key == Utils::makeBytes(bytes::join(destination, slot)) &&
           row.value == Utils::makeBytes(Hash{});
  }));
  const std::string clearReloadRoot = SDKTestSuite::createTestDumpPath("createExactStorageClearReload");
  Blockchain clearReload(SDKTestSuite::getOptionsForTest(clearReloadRoot), clearReloadRoot);
  clearReload.state().loadSnapshot(clearSnapshot, false);
  CHECK(apply(clearReload.state(), creatorKey, creator, std::nullopt, initcode, 0, 13));
  const auto evmAddresses = clearReload.state().getEvmContracts();
  CHECK(std::find(evmAddresses.begin(), evmAddresses.end(), destination) != evmAddresses.end());
}
