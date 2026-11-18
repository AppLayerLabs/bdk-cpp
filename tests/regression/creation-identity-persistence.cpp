#include "libs/catch2/catch_amalgamated.hpp"
#include "evmone/evmone.h"
#include "bytes/cast.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "utils/uintconv.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <memory>
#include <optional>

// Test-only privileged fixture: produce malformed logical state through the
// actual snapshot writer, so its completeness certificate remains valid. These
// cases test identity validation rather than an unrelated digest rejection.
class IdentityPersistenceProbe final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  IdentityPersistenceProbe(const Address& self, const Address& creator, const uint64_t& chainId)
    : DynamicContract("IdentityPersistenceProbe", self, creator, chainId) { registerContractFunctions(); }
  IdentityPersistenceProbe(const Address& self, const DB& db)
    : DynamicContract(self, db) { registerContractFunctions(); }
  static void registerContract() {
    ContractReflectionInterface::registerContractMethods<IdentityPersistenceProbe>(
      std::vector<std::string>{},
      std::make_tuple("poison", &IdentityPersistenceProbe::poison,
        FunctionTypes::NonPayable, std::vector<std::string>{"mode"}));
  }
  void poison(const uint8_t& mode) {
    auto& context = getHost()->context();
    const Bytes code{0x00};
    const Hash hash = Utils::sha3(code);
    const Hash wrong(uint256_t(7));
    const Address other = bytes::hex("0x8800000000000000000000000000000000000042");
    if (mode == 7) {
      forgeManager_ = true;
    } else if (mode <= 2) {
      auto self = context.createAccount(getContractAddress());
      if (mode == 0) self.setCode(context.checkEVMContract(hash, code), hash); // stale CPP hash
      if (mode == 1) {
        self.setContractType(ContractType::EVM); // EVM plus persisted native object
        self.setCode(context.checkEVMContract(hash, code), hash);
      }
      if (mode == 2) self.setContractType(ContractType::NOT_A_CONTRACT); // EOA plus native object
    } else if (mode == 4) {
      context.checkEVMContract(wrong, code); // unreferenced code row with a false hash
    } else {
      auto account = context.createAccount(other);
      if (mode == 3) {
        account.setNonce(1);
        account.setContractType(ContractType::EVM);
        account.setCode(std::make_shared<Bytes>(code), wrong); // missing code-cache binding
      }
      if (mode == 5) account.setCode(nullptr, wrong); // stale EOA hash without code
      if (mode == 6) {
        account.setNonce(1);
        account.setContractType(ContractType::CPP); // missing native object
      }
    }
  }
  DBBatch dump() const override {
    DBBatch batch = BaseContract::dump();
    if (forgeManager_) {
      const auto& manager = ProtocolContractAddresses.at("ContractManager");
      Bytes prefix = DBPrefix::contracts;
      Utils::appendBytes(prefix, manager);
      batch.push_back(Utils::makeBytes(manager), StrConv::stringToBytes("IdentityPersistenceProbe"),
        DBPrefix::contractManager);
      batch.push_back(StrConv::stringToBytes("contractName_"),
        StrConv::stringToBytes("IdentityPersistenceProbe"), prefix);
      batch.push_back(StrConv::stringToBytes("contractAddress_"), manager, prefix);
      batch.push_back(StrConv::stringToBytes("contractCreator_"), getContractCreator(), prefix);
      batch.push_back(StrConv::stringToBytes("contractChainId_"),
        UintConv::uint64ToBytes(getContractChainId()), prefix);
    }
    return batch;
  }
private:
  bool forgeManager_ = false;
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("poison", &IdentityPersistenceProbe::poison,
      FunctionTypes::NonPayable, this));
  }
};

namespace TIdentityPersistence {
void install() {
  IdentityPersistenceProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "IdentityPersistenceProbe",
    [] { IdentityPersistenceProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<IdentityPersistenceProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<IdentityPersistenceProbe>(address, db);
    }
  });
}
struct Chain {
  const std::string root;
  const Options options;
  const PrivKey key = Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator = Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Blockchain chain;
  explicit Chain(const std::string& name)
    : root(SDKTestSuite::createTestDumpPath(name)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {
    chain.state().initChain(9, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(sender, uint256_t(1'000'000'000'000'000'000ULL));
  }
  bool apply(State& state, std::optional<Address> to, const Bytes& input,
             uint64_t nonce, uint64_t height) const {
    TxBlock tx(to, sender, input, options.getChainID(), uint256_t(nonce), uint256_t(0),
      uint256_t(0), FeeProfile::price, uint256_t(3'000'000), key, {});
    std::vector<std::shared_ptr<TxBlock>> txs;
    txs.push_back(std::make_shared<TxBlock>(tx.rlpSerialize(), options.getChainID()));
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)), Hash{}, Hash{},
      1'700'000'000'000'000ULL + height, height, std::move(txs), Hash{}, Hash{});
    std::vector<bool> success; std::vector<uint64_t> used;
    std::vector<CometValidatorUpdate> updates;
    state.processBlock(block, success, used, updates);
    REQUIRE(success.size() == 1);
    REQUIRE(used.size() == 1);
    CHECK(used.front() > 0);
    return bool(success.front());
  }
};
void sameRows(const std::string& first, const std::string& second) {
  const auto a = DB(first).getBatch(Bytes{});
  const auto b = DB(second).getBatch(Bytes{});
  CHECK(a.size() == b.size());
  CHECK(std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
    return x.key == y.key && x.value == y.value;
  }));
}
}

TEST_CASE("Successful empty-runtime creation preserves its identity through snapshot and replay",
          "[regression][creation-identity-persistence][creation-empty-runtime]") {
  using namespace TIdentityPersistence;
  install();
  for (const bool legacy : {false, true}) {
    DYNAMIC_SECTION("legacy loader " << legacy) {
      Chain env("identityEmptyRuntime");
      const Address destination = generateContractAddress(uint64_t(0), env.sender);
      env.chain.state().setBalance(destination, uint256_t(17));
      REQUIRE(env.apply(env.chain.state(), std::nullopt, Bytes{0x00}, 0, 10));
      CHECK(env.chain.state().getNativeNonce(destination) == 1);
      CHECK(env.chain.state().getNativeBalance(destination) == 17);
      const auto before = env.chain.state().getEvmContracts();
      CHECK(std::find(before.begin(), before.end(), destination) == before.end());
      CHECK(env.chain.state().getContractCode(destination).empty());
      const std::string image = env.root + "/empty-runtime";
      env.chain.state().saveSnapshot(image);
      const auto rows = DB(image).getBatch(DBPrefix::evmContracts);
      CHECK(rows.empty());
      const auto accounts = DB(image).getBatch(DBPrefix::nativeAccounts);
      const auto saved = std::find_if(accounts.begin(), accounts.end(), [&](const auto& row) {
        return row.key == Utils::makeBytes(destination);
      });
      REQUIRE(saved != accounts.end());
      const Account identity(saved->value);
      CHECK(identity.contractType == ContractType::NOT_A_CONTRACT);
      CHECK(identity.nonce == 1);
      CHECK(identity.codeHash == Hash{});
      const auto restoredRoot = SDKTestSuite::createTestDumpPath("identityEmptyRestored");
      Blockchain restored(SDKTestSuite::getOptionsForTest(restoredRoot), restoredRoot);
      if (legacy) REQUIRE_NOTHROW(restored.state().loadOldSnapshot(image));
      else REQUIRE_NOTHROW(restored.state().loadSnapshot(image, false));
      CHECK(restored.state().getEvmContracts() == before);
      CHECK(restored.state().getNativeNonce(destination) == 1);
      CHECK(restored.state().getNativeBalance(destination) == 17);
      if (!legacy) {
        REQUIRE(env.apply(env.chain.state(), destination, {}, 1, 11));
        REQUIRE(env.apply(restored.state(), destination, {}, 1, 11));
        const std::string uninterrupted = env.root + "/uninterrupted";
        const std::string replayed = restoredRoot + "/replayed";
        env.chain.state().saveSnapshot(uninterrupted);
        restored.state().saveSnapshot(replayed);
        sameRows(uninterrupted, replayed);
      }
    }
  }
}

TEST_CASE("Certified malformed execution identities reject without publishing either snapshot format",
          "[regression][creation-identity-persistence][creation-malformed-identity]") {
  using namespace TIdentityPersistence;
  install();
  for (uint8_t mode = 0; mode <= 7; ++mode) {
    for (const bool legacy : {false, true}) {
      DYNAMIC_SECTION("mode " << unsigned(mode) << " legacy loader " << legacy) {
        Chain env("identityMalformedImage");
        const auto selector = Utils::sha3(Utils::create_view_span(
          std::string("createNewIdentityPersistenceProbeContract()")));
        const Bytes create(selector.begin(), selector.begin() + 4);
        const Address probe = generateContractAddress(uint64_t(0), env.sender);
        REQUIRE(env.apply(env.chain.state(), ProtocolContractAddresses.at("ContractManager"), create, 0, 10));
        const std::string clean = env.root + "/clean";
        env.chain.state().saveSnapshot(clean);
        const auto method = UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<uint8_t>("poison").value);
        Bytes input(method.begin(), method.end());
        Utils::appendBytes(input, ABI::Encoder::encodeData(mode));
        REQUIRE(env.apply(env.chain.state(), probe, input, 1, 11));
        const std::string malformed = env.root + "/malformed";
        env.chain.state().saveSnapshot(malformed);
        const auto liveRoot = SDKTestSuite::createTestDumpPath("identityMalformedLive");
        Blockchain live(SDKTestSuite::getOptionsForTest(liveRoot), liveRoot);
        REQUIRE_NOTHROW(live.state().loadSnapshot(clean, false));
        const auto balanceBefore = live.state().getNativeBalance(env.sender);
        const auto nativeBefore = live.state().getCppContracts();
        const auto evmBefore = live.state().getEvmContracts();
        if (legacy) CHECK_THROWS(live.state().loadOldSnapshot(malformed));
        else CHECK_THROWS(live.state().loadSnapshot(malformed, false));
        CHECK(live.state().getNativeNonce(env.sender) == 1);
        CHECK(live.state().getNativeBalance(env.sender) == balanceBefore);
        CHECK(live.state().getCppContracts() == nativeBefore);
        CHECK(live.state().getEvmContracts() == evmBefore);
        CHECK(live.state().debugStorageOccupancyMatchesMap());
        const std::string retained = liveRoot + "/retained";
        live.state().saveSnapshot(retained);
        sameRows(clean, retained);
      }
    }
  }
}

TEST_CASE("Native publication normalizes admissible empty code metadata and journals its restoration",
          "[regression][creation-identity-persistence][creation-native-metadata]") {
  using namespace TIdentityPersistence;
  install();
  Chain env("identityNativeMetadata");
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address target = bytes::hex("0x8800000000000000000000000000000000000042");
  const Hash oldHash(uint256_t(7));
  auto oldCode = std::make_shared<Bytes>();
  accounts.emplace(target, Account(17, 0));
  accounts.at(target)->contractType = ContractType::EVM;
  accounts.at(target)->codeHash = oldHash;
  accounts.at(target)->code = oldCode;
  ExecutionContext context = ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(3'000'000).blockNumber(10).blockTimestamp(1'700'000'000'000'010ULL)
    .txIndex(0).blockCoinbase(Address{}).txOrigin(env.sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(env.options.getChainID())).txGasPrice(uint256_t(0)).build();
  ContractHost host(vm.get(), env.chain.storage(), Hash{}, context);
  // The collision check tests actual bytes/nonce/storage, so an enum-only empty EVM marker is
  // admissible. Its stale empty-code fields must not become native metadata.
  REQUIRE_FALSE(context.inspectCreationDestination(target).collision());
  const Bytes original = accounts.at(target)->serialize();
  auto checkpoint = context.checkpoint();
  const auto selector = Utils::sha3(Utils::create_view_span(
    std::string("createNewIdentityPersistenceProbeContract()")));
  const Bytes input(selector.begin(), selector.begin() + 4);
  evmc_message message{};
  message.sender = bytes::cast<evmc_address>(env.sender);
  message.input_data = input.data();
  message.input_size = input.size();
  REQUIRE_NOTHROW(ContractFactory::createNewContract<IdentityPersistenceProbe>(
    message, target, contracts, env.options.getChainID(), &host));
  REQUIRE(contracts.contains(target));
  CHECK(accounts.at(target)->balance == 17);
  CHECK(accounts.at(target)->nonce == 1);
  CHECK(accounts.at(target)->contractType == ContractType::CPP);
  CHECK(accounts.at(target)->codeHash == Hash{});
  CHECK(accounts.at(target)->code == nullptr);
  SECTION("committed native identity is canonical") {
    checkpoint.commit();
    CHECK(context.inspectCreationDestination(target).collision());
  }
  SECTION("enclosing rollback restores the exact prefunded identity") {
    checkpoint.revert();
    CHECK(accounts.at(target)->serialize() == original);
    CHECK(accounts.at(target)->code == oldCode);
    CHECK_FALSE(contracts.contains(target));
    CHECK_FALSE(context.inspectCreationDestination(target).collision());
  }
}
