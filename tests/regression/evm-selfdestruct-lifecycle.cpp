#include "libs/catch2/catch_amalgamated.hpp"

#include "bytes/cast.h"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/evmcontractexecutor.h"
#include "evmone/evmone.h"
#include "utils/evmcconv.h"

#include <limits>
#include <memory>

namespace {

const Address owner = bytes::hex("0x6500000000000000000000000000000000000001");
const Address existing = bytes::hex("0x6500000000000000000000000000000000000002");
const Address recipient = bytes::hex("0x6500000000000000000000000000000000000003");
const Address unrelated = bytes::hex("0x6500000000000000000000000000000000000004");
const Address sibling = bytes::hex("0x6500000000000000000000000000000000000005");
const Hash slot(uint256_t(7));
const Hash value(uint256_t(91));
const Bytes stop{0x00};
const Bytes returnStop{0x5f, 0x5f, 0x53, 0x60, 1, 0x5f, 0xf3};

Bytes destroyTo(const Address& beneficiary) {
  Bytes code{0x73};
  Utils::appendBytes(code, beneficiary);
  code.push_back(0xff);
  return code;
}

struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context;
  EvmContractExecutor executor;

  explicit Fixture(int64_t height)
    : context(ExecutionContext::Builder().accounts(accounts).storage(storage).storageOccupancy(occupancy)
        .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000).blockNumber(height)
        .blockTimestamp(0).txIndex(0).blockCoinbase(Address{}).txOrigin(owner)
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build()),
      executor(AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE) {
    accounts.emplace(owner, Account(1000, 1));
  }

  Address onMessage(EncodedCreateMessage& message) { return executor.execute(message); }
  Address onMessage(EncodedSaltCreateMessage& message) { return executor.execute(message); }
  Bytes onMessage(EncodedCallMessage& message) { return executor.execute(message); }
  Bytes onMessage(EncodedStaticCallMessage& message) { return executor.execute(message); }
  Bytes onMessage(EncodedDelegateCallMessage& message) { return executor.execute(message); }
  Bytes onMessage(EncodedCallCodeMessage& message) { return executor.execute(message); }

  void seedEvm(const Address& address, uint64_t balance, const Bytes& runtime = stop) {
    const auto hash = Utils::sha3(runtime);
    auto account = context.createAccount(address);
    account.setBalance(balance);
    account.setNonce(1);
    account.setContractType(ContractType::EVM);
    account.setCode(context.checkEVMContract(hash, runtime), hash);
  }

  void seedNative(const Address& address, uint64_t balance) {
    context.addContract(address, std::make_unique<BaseContract>("SelfdestructEdge", address, owner, 1));
    context.createAccount(address).setBalance(balance);
  }

  Address create(const Bytes& init, uint64_t balance, evmc_call_kind kind = EVMC_CREATE, Hash salt = {}) {
    evmc_message msg{};
    msg.kind = kind;
    msg.gas = 1'000'000;
    msg.sender = bytes::cast<evmc_address>(owner);
    msg.input_data = init.data();
    msg.input_size = init.size();
    msg.value = EVMCConv::uint256ToEvmcUint256(uint256_t(balance));
    const Address destination = kind == EVMC_CREATE2 ? generateContractAddress(owner, salt, init) :
      generateContractAddress(context.getAccount(owner).getNonce(), owner);
    msg.recipient = bytes::cast<evmc_address>(destination);
    const auto result = executor.call(msg);
    REQUIRE(result.status_code == EVMC_SUCCESS);
    return destination;
  }

  bool destroy(const Address& source, const Address& beneficiary) {
    return executor.selfdestruct(bytes::cast<evmc::address>(source), bytes::cast<evmc::address>(beneficiary));
  }
};

enum class Target { Self, Absent, Eoa, Evm, Native };

} // namespace

TEST_CASE("SELFDESTRUCT registration and repeated credits match the height-gated balance matrix",
          "[regression][selfdestruct-lifecycle]") {
  for (const auto height : {10, 11}) {
    for (const bool created : {false, true}) {
      for (const auto kind : {Target::Self, Target::Absent, Target::Eoa, Target::Evm, Target::Native}) {
        for (const bool cancelled : {false, true}) {
          CAPTURE(height, created, static_cast<int>(kind), cancelled);
          Fixture fixture(height);
          const bool active = height == 11;
          const bool self = kind == Target::Self;
          const uint64_t initialCredit = kind == Target::Absent ? 0 : 19;
          fixture.seedEvm(sibling, 31);
          fixture.context.storeStorage(unrelated, slot, value);
          if (!created) {
            fixture.seedEvm(existing, 23);
            fixture.context.storeStorage(existing, slot, value);
          }
          if (kind == Target::Eoa) fixture.context.createAccount(recipient).setBalance(initialCredit);
          if (kind == Target::Evm) fixture.seedEvm(recipient, initialCredit);
          if (kind == Target::Native) fixture.seedNative(recipient, initialCredit);
          fixture.context.commit();

          const auto source = created ? fixture.create(returnStop, 23) : existing;
          if (created) fixture.context.storeStorage(source, slot, value);
          const auto target = self ? source : recipient;
          auto* native = kind == Target::Native ? fixture.contracts.at(recipient).get() : nullptr;
          const auto originalSource = fixture.accounts.at(source)->serialize();
          const auto codeHash = Utils::sha3(stop);
          auto enclosing = fixture.context.checkpoint();
          CHECK(fixture.destroy(source, target) == (active && created));
          CHECK(fixture.accounts.contains(source));
          CHECK(fixture.context.isDestructed(source) == (active && created));
          CHECK(fixture.context.getAccount(source).getBalance() == (active && (!self || created) ? 0 : 23));
          if (!self) CHECK(fixture.context.getAccount(target).getBalance() == initialCredit + (active ? 23 : 0));
          fixture.context.transferBalance(owner, source, 7);
          CHECK_FALSE(fixture.destroy(source, target));
          CHECK(fixture.context.getAccount(source).getBalance() == (active && (!self || created) ? 0 : 30));
          if (!self) CHECK(fixture.context.getAccount(target).getBalance() == initialCredit + (active ? 30 : 0));
          if (cancelled) enclosing.revert();
          else enclosing.commit();
          fixture.context.commit();

          const bool removed = active && created && !cancelled;
          CHECK(fixture.accounts.contains(source) == !removed);
          CHECK_FALSE(fixture.context.isDestructed(source));
          CHECK(fixture.storage.contains(StorageKey{source, slot}) == !removed);
          CHECK(fixture.occupancy.nonzero.contains(source) == !removed);
          CHECK(fixture.storage.at(StorageKey{unrelated, slot}) == value);
          CHECK(fixture.accounts.at(sibling)->balance == 31);
          REQUIRE(fixture.code.contains(codeHash));
          CHECK(fixture.accounts.at(sibling)->code == fixture.code.at(codeHash));
          if (cancelled) CHECK(fixture.accounts.at(source)->serialize() == originalSource);
          if (kind == Target::Absent) CHECK(fixture.accounts.contains(target) == (active && !cancelled));
          if (kind == Target::Native) {
            CHECK(fixture.contracts.at(recipient).get() == native);
            CHECK(fixture.accounts.at(recipient)->contractType == ContractType::CPP);
          }
          CHECK_FALSE(fixture.executor.hasBodyAbort());
        }
      }
    }
  }
}

TEST_CASE("Same-transaction CREATE and CREATE2 include prefund and endowment in destruction",
          "[regression][selfdestruct-lifecycle]") {
  for (const auto kind : {EVMC_CREATE, EVMC_CREATE2}) {
    for (const auto height : {10, 11}) {
      for (const bool self : {false, true}) {
        CAPTURE(static_cast<int>(kind), height, self);
        Fixture fixture(height);
        const Bytes init = self ? Bytes{0x30, 0xff} : destroyTo(recipient);
        const Hash salt(uint256_t(35));
        const auto expected = kind == EVMC_CREATE ? generateContractAddress(uint64_t(1), owner)
                                                 : generateContractAddress(owner, salt, init);
        fixture.context.createAccount(expected).setBalance(7);
        fixture.context.commit();
        CHECK(fixture.create(init, 11, kind, salt) == expected);
        CHECK(fixture.accounts.contains(expected));
        CHECK(fixture.context.getAccount(expected).getBalance() == (height == 11 ? 0 : 18));
        CHECK(fixture.context.isDestructed(expected) == (height == 11));
        fixture.context.commit();
        CHECK(fixture.accounts.contains(expected) == (height == 10));
        CHECK(fixture.context.getAccount(recipient).getBalance() == (height == 11 && !self ? 18 : 0));
        CHECK(fixture.accounts.at(owner)->balance == 989);
        CHECK(fixture.code.empty());
      }
    }
  }
}

TEST_CASE("SELFDESTRUCT protects native sources and the VM rejects a static frame",
          "[regression][selfdestruct-lifecycle]") {
  for (const auto height : {10, 11}) {
    CAPTURE(height);
    Fixture fixture(height);
    fixture.seedNative(existing, 23);
    fixture.seedEvm(sibling, 31, destroyTo(recipient));
    fixture.context.commit();
    const auto* native = fixture.contracts.at(existing).get();
    const auto before = fixture.accounts.at(existing)->serialize();
    CHECK_FALSE(fixture.destroy(existing, recipient));
    CHECK(fixture.accounts.at(existing)->serialize() == before);
    CHECK(fixture.contracts.at(existing).get() == native);
    CHECK_FALSE(fixture.accounts.contains(recipient));
    CHECK_FALSE(fixture.context.isDestructed(existing));

    {
      auto inconsistent = fixture.context.checkpoint();
      fixture.context.createAccount(existing).setContractType(ContractType::EVM);
      CHECK_FALSE(fixture.destroy(existing, recipient));
      CHECK(fixture.accounts.at(existing)->balance == 23);
      CHECK(fixture.contracts.at(existing).get() == native);
      CHECK_FALSE(fixture.accounts.contains(recipient));
      CHECK_FALSE(fixture.context.isDestructed(existing));
      inconsistent.revert();
      CHECK(fixture.accounts.at(existing)->serialize() == before);
    }

    evmc_message msg{};
    msg.kind = EVMC_CALL;
    msg.flags = EVMC_STATIC;
    msg.gas = 100'000;
    msg.recipient = bytes::cast<evmc_address>(sibling);
    msg.code_address = msg.recipient;
    const auto runtime = destroyTo(recipient);
    const evmc::Result result(evmc_execute(fixture.vm.get(), &evmc::Host::get_interface(),
      fixture.executor.to_context(), EVMC_PRAGUE, &msg, runtime.data(), runtime.size()));
    CHECK(result.status_code == EVMC_STATIC_MODE_VIOLATION);
    CHECK(fixture.accounts.at(sibling)->balance == 31);
    CHECK_FALSE(fixture.accounts.contains(recipient));
  }
}

TEST_CASE("A noexcept SELFDESTRUCT credit fault rolls back registration and debit",
          "[regression][selfdestruct-lifecycle]") {
  for (const bool faultBeforeCredit : {false, true}) {
    CAPTURE(faultBeforeCredit);
    Fixture fixture(11);
    const auto source = fixture.create(returnStop, 23);
    if (faultBeforeCredit) {
      fixture.context.armPublicationFault(ExecutionContext::PublicationFaultPoint::MissingAccount);
      CHECK_FALSE(fixture.destroy(source, recipient));
      CHECK_FALSE(fixture.accounts.contains(recipient));
    } else {
      // Range check allows the sum. The origin's outstanding fee reservation
      // rejects the credit after the source debit and destruction registration.
      const uint256_t available = std::numeric_limits<uint256_t>::max() - 23;
      fixture.context.createAccount(owner).setBalance(available);
      fixture.context.setTxFeeReservation(23);
      CHECK_FALSE(fixture.destroy(source, owner));
      CHECK(fixture.accounts.at(owner)->balance == available);
    }
    CHECK(fixture.accounts.at(source)->balance == 23);
    CHECK_FALSE(fixture.context.isDestructed(source));
    CHECK(fixture.executor.hasBodyAbort());
    fixture.context.revert();
    CHECK_FALSE(fixture.accounts.contains(source));
    CHECK_FALSE(fixture.context.isDestructed(source));
    CHECK(fixture.accounts.at(owner)->balance == 1000);
    CHECK(fixture.code.empty());
  }
}
