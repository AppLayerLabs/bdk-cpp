/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/executioncontext.h"

#include "bytes/hex.h"

#include <new>

namespace TExecutionContextFixtures {
  // Complete, explicitly neutral builder used by fixtures that do not assert
  // any particular environment value.
  inline ExecutionContext::Builder neutral(ExecutionContext::Accounts& accounts,
      ExecutionContext::Storage& storage, ExecutionContext::Contracts& contracts,
      ExecutionContext::EVMContracts& evmContracts) {
    return ExecutionContext::Builder()
      .accounts(accounts).storage(storage).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(Address{})
      .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0));
  }
}

namespace TPublicationJournal {
  // Dependent feature detection keeps this translation unit byte-identical
  // against the earlier baseline, which has no publication fault seam.
  template<typename Context>
  concept HasPublicationFaultHooks = requires { typename Context::PublicationFaultPoint; };

  template<typename Context>
  void armPublicationFault(const Context& context, int point) {
    if constexpr (HasPublicationFaultHooks<Context>) {
      using Point = typename Context::PublicationFaultPoint;
      context.armPublicationFault(static_cast<Point>(point));
    }
  }

  constexpr int eraseRecordFault = 1;
  constexpr int missingAccountFault = 2;
  constexpr int nonceJournalFault = 3;
  constexpr int contractTypeJournalFault = 4;

  struct LifetimeProbe : BaseContract {
    LifetimeProbe(const Address& address, int& destroyed)
      : BaseContract("PublicationLifetimeProbe", address, Address{}, uint64_t(1)), destroyed_(destroyed) {}
    ~LifetimeProbe() override { ++destroyed_; }
    int& destroyed_;
  };
}

TEST_CASE("Native publication erase record preserves a later occupant at the same address",
          "[unit][contract][native-publication-journal][native-publication-journal-ownership]") {
  using namespace TPublicationJournal;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address address = bytes::hex("0x93000000000000000000000000000000000000a1");
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  int originalDestroyed = 0;
  int replacementDestroyed = 0;
  {
    auto outer = context.checkpoint();
    context.addContract(address, std::make_unique<LifetimeProbe>(address, originalDestroyed));
    REQUIRE(contracts.contains(address));
    REQUIRE(accounts.contains(address));

    // Replace the occupant while the first publication's erase record is live.
    auto published = std::move(contracts.at(address));
    contracts.erase(address);
    auto replacement = std::make_unique<LifetimeProbe>(address, replacementDestroyed);
    BaseContract* const replacementPtr = replacement.get();
    contracts.emplace(address, std::move(replacement));

    outer.revert();

    // The earlier publication must erase only its own object, never this one.
    REQUIRE(contracts.contains(address));
    REQUIRE(contracts.at(address).get() == replacementPtr);
    REQUIRE(replacementDestroyed == 0);
    REQUIRE(published.get() != nullptr);
    published.reset();
    REQUIRE(originalDestroyed == 1);
    REQUIRE(replacementDestroyed == 0);
  }
  REQUIRE(contracts.contains(address));
  REQUIRE(replacementDestroyed == 0);
  contracts.clear();
  REQUIRE(replacementDestroyed == 1);
}

TEST_CASE("Native publication failure matrix restores map and account state",
          "[unit][contract][native-publication-journal][native-publication-journal-exception-matrix]") {
  using namespace TPublicationJournal;
  if constexpr (!HasPublicationFaultHooks<ExecutionContext>) {
    SUCCEED("baseline has no publication fault-injection seam");
    return;
  }

  const int points[] = {eraseRecordFault, missingAccountFault, nonceJournalFault, contractTypeJournalFault};
  for (const int point : points) {
    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts code;
    const Address address = bytes::hex("0x93000000000000000000000000000000000000b1");
    auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();
    auto outer = context.checkpoint();

    armPublicationFault(context, point);
    CHECK_THROWS_AS(context.addContract(address,
        std::make_unique<BaseContract>("PublicationFault", address, Address{}, uint64_t(1))), std::bad_alloc);

    // Strong exception guarantee: no partial map or account publication.
    CHECK_FALSE(contracts.contains(address));
    CHECK_FALSE(accounts.contains(address));

    // The armed point was consumed; the identical publication now succeeds.
    context.addContract(address, std::make_unique<BaseContract>("PublicationFault", address, Address{}, uint64_t(1)));
    CHECK(contracts.contains(address));
    CHECK(accounts.contains(address));
    CHECK(accounts.at(address)->nonce == uint64_t(1));
    CHECK(accounts.at(address)->contractType == ContractType::CPP);

    outer.revert();
    CHECK_FALSE(contracts.contains(address));
    CHECK_FALSE(accounts.contains(address));
  }
}

TEST_CASE("Native capability binding rejects concurrent contexts and expires with its owner",
          "[unit][static-capability][static-capability-binding]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address address = bytes::hex("0x9300000000000000000000000000000000000001");
  auto contract = std::make_unique<BaseContract>("CapabilityProbe", address, Address{}, uint64_t(1));
  BaseContract* contractPtr = contract.get();
  contracts.emplace(address, std::move(contract));

  auto first = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).buildPtr();
  auto second = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).buildPtr();
  REQUIRE(&first->getContract(address) == contractPtr);
  {
    ExecutionContext::ReadOnlyFrame outer(*first, true);
    REQUIRE(first->isReadOnly());
    {
      ExecutionContext::ReadOnlyFrame nested(*first, false);
      CHECK(first->isReadOnly());
    }
    CHECK(first->isReadOnly());
    CHECK_FALSE(second->isReadOnly());
    CHECK_THROWS(second->getContract(address));
  }
  CHECK_FALSE(first->isReadOnly());
  first.reset();
  CHECK_NOTHROW(second->getContract(address));
  CHECK_FALSE(second->isReadOnly());
}

TEST_CASE("Nested account creation honors outer rollback order",
          "[unit][contract][account-presence][presence-edge]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address sender = bytes::hex("0x9100000000000000000000000000000000000001");
  const Address first = bytes::hex("0x9100000000000000000000000000000000000002");
  const Address second = bytes::hex("0x9100000000000000000000000000000000000003");
  const Address presentEmpty = bytes::hex("0x9100000000000000000000000000000000000004");
  const Hash slot = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000001");
  const Hash data = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000002");
  accounts.emplace(sender, Account(100, 7));
  accounts.emplace(presentEmpty, Account{});
  const Bytes presentBefore = accounts.at(presentEmpty)->serialize();
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  {
    auto outer = context.checkpoint();
    context.transferBalance(sender, first, uint256_t(30));
    REQUIRE(accounts.contains(first));
    {
      auto inner = context.checkpoint();
      context.transferBalance(first, second, uint256_t(11));
      context.transferBalance(first, presentEmpty, uint256_t(7));
      context.store(first, slot, data);
      REQUIRE(accounts.contains(second));
      REQUIRE(accounts.at(second)->balance == uint256_t(11));
      REQUIRE(accounts.at(presentEmpty)->balance == uint256_t(7));
      inner.commit();
    }
    REQUIRE(accounts.at(first)->balance == uint256_t(12));
    outer.revert();
  }
  REQUIRE_FALSE(accounts.contains(first));
  REQUIRE_FALSE(accounts.contains(second));
  REQUIRE(accounts.at(sender)->serialize() == Account(100, 7).serialize());
  REQUIRE(accounts.contains(presentEmpty));
  REQUIRE(accounts.at(presentEmpty)->serialize() == presentBefore);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Inner rollback preserves outer creation and prior empty account",
          "[unit][contract][account-presence][presence-edge]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address sender = bytes::hex("0x9200000000000000000000000000000000000001");
  const Address first = bytes::hex("0x9200000000000000000000000000000000000002");
  const Address second = bytes::hex("0x9200000000000000000000000000000000000003");
  const Address presentEmpty = bytes::hex("0x9200000000000000000000000000000000000004");
  accounts.emplace(sender, Account(100, 7));
  accounts.emplace(presentEmpty, Account{});
  const Bytes presentBefore = accounts.at(presentEmpty)->serialize();
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  {
    auto outer = context.checkpoint();
    context.transferBalance(sender, first, uint256_t(40));
    {
      auto inner = context.checkpoint();
      context.transferBalance(first, second, uint256_t(10));
      context.transferBalance(first, presentEmpty, uint256_t(5));
      REQUIRE_THROWS(context.transferBalance(first, second, uint256_t(26)));
      REQUIRE(accounts.at(first)->balance == uint256_t(25));
      inner.revert();
    }
    REQUIRE(accounts.contains(first));
    REQUIRE(accounts.at(first)->balance == uint256_t(40));
    REQUIRE_FALSE(accounts.contains(second));
    REQUIRE(accounts.at(presentEmpty)->serialize() == presentBefore);
    outer.commit();
  }
  context.commit();
  REQUIRE(accounts.contains(first));
  REQUIRE(accounts.at(first)->balance == uint256_t(40));
  REQUIRE(accounts.at(sender)->balance == uint256_t(60));
  REQUIRE_FALSE(accounts.contains(second));
  REQUIRE(accounts.at(presentEmpty)->serialize() == presentBefore);
  REQUIRE(accounts.size() == 3);
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Account observations preserve absence [account-presence]", "[unit][contract][account-presence]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address absent = bytes::hex("0x1000000000000000000000000000000000000001");
  const Address present = bytes::hex("0x1000000000000000000000000000000000000002");
  accounts.emplace(present, Account{});
  const Bytes original = accounts.at(present)->serialize();
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  REQUIRE_FALSE(context.accountExists(absent));
  REQUIRE(context.getAccount(absent).getBalance() == uint256_t(0));
  REQUIRE(context.getAccount(absent).getNonce() == 0);
  REQUIRE(context.getAccount(absent).getCodeHash() == Hash{});
  REQUIRE(context.getAccount(absent).getCode().empty());
  REQUIRE(context.getAccount(absent).getContractType() == ContractType::NOT_A_CONTRACT);
  REQUIRE_FALSE(context.accountExists(absent));
  REQUIRE(accounts.size() == 1);
  REQUIRE(accounts.at(present)->serialize() == original);
  context.commit();
  REQUIRE_FALSE(accounts.contains(absent));
  REQUIRE(accounts.contains(present));
  REQUIRE(storage.empty());
  REQUIRE(contracts.empty());
  REQUIRE(code.empty());
}

TEST_CASE("Transfers journal account presence [account-presence]", "[unit][contract][account-presence]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address sender = bytes::hex("0x2000000000000000000000000000000000000001");
  const Address absent = bytes::hex("0x2000000000000000000000000000000000000002");
  const Address empty = bytes::hex("0x2000000000000000000000000000000000000003");
  accounts.emplace(sender, Account(100, 7));
  accounts.emplace(empty, Account{});
  const Bytes emptyBefore = accounts.at(empty)->serialize();
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  SECTION("zero and insufficient amounts do not create a recipient") {
    context.transferBalance(sender, absent, uint256_t(0));
    REQUIRE_FALSE(accounts.contains(absent));
    REQUIRE_THROWS(context.transferBalance(sender, absent, uint256_t(101)));
    REQUIRE_FALSE(accounts.contains(absent));
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
    context.transferBalance(sender, sender, uint256_t(20));
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
  }
  SECTION("new recipient is visible and removed on checkpoint rollback") {
    {
      auto checkpoint = context.checkpoint();
      context.transferBalance(sender, absent, uint256_t(20));
      REQUIRE(accounts.contains(absent));
      REQUIRE(accounts.at(absent)->balance == uint256_t(20));
      REQUIRE(accounts.at(sender)->balance == uint256_t(80));
      checkpoint.revert();
    }
    REQUIRE_FALSE(accounts.contains(absent));
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
    REQUIRE(accounts.at(empty)->serialize() == emptyBefore);
    REQUIRE(storage.empty());
    REQUIRE(contracts.empty());
    REQUIRE(code.empty());
  }
  SECTION("existing empty recipient remains after rollback") {
    auto checkpoint = context.checkpoint();
    context.transferBalance(sender, empty, uint256_t(20));
    REQUIRE(accounts.at(empty)->balance == uint256_t(20));
    checkpoint.revert();
    REQUIRE(accounts.contains(empty));
    REQUIRE(accounts.at(empty)->serialize() == emptyBefore);
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
  }
  SECTION("creation survives commit") {
    context.transferBalance(sender, absent, uint256_t(20));
    context.commit();
    REQUIRE(accounts.contains(absent));
    REQUIRE(accounts.at(absent)->balance == uint256_t(20));
    REQUIRE(accounts.at(sender)->balance == uint256_t(80));
  }
  SECTION("amount aliased to sender balance is transferred exactly") {
    context.transferBalance(sender, absent, context.getAccount(sender).getBalance());
    REQUIRE(accounts.at(sender)->balance == uint256_t(0));
    REQUIRE(accounts.at(absent)->balance == uint256_t(100));
  }
  SECTION("self transfer with aliased amount conserves balance") {
    context.transferBalance(sender, sender, context.getAccount(sender).getBalance());
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
    REQUIRE(accounts.size() == 2);
  }
  SECTION("zero transfer from an absent sender preserves both absences") {
    context.transferBalance(absent, sender, uint256_t(0));
    REQUIRE_FALSE(accounts.contains(absent));
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
  }
  SECTION("insufficient transfer from an absent sender preserves both absences") {
    REQUIRE_THROWS(context.transferBalance(absent, sender, uint256_t(1)));
    REQUIRE_FALSE(accounts.contains(absent));
    REQUIRE(accounts.at(sender)->balance == uint256_t(100));
  }
}

TEST_CASE("Native creation journals account and object presence",
          "[unit][contract][account-presence]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address creator = bytes::hex("0x3100000000000000000000000000000000000001");
  const Address created = bytes::hex("0x3100000000000000000000000000000000000002");
  accounts.emplace(creator, Account(100, 7));
  auto context = TExecutionContextFixtures::neutral(accounts, storage, contracts, code).build();

  SECTION("new account and object roll back together") {
    {
      auto checkpoint = context.checkpoint();
      context.addContract(created, std::make_unique<BaseContract>("Presence", created, creator, 1));
      REQUIRE(accounts.contains(created));
      REQUIRE(accounts.at(created)->nonce == 1);
      REQUIRE(accounts.at(created)->contractType == ContractType::CPP);
      REQUIRE(contracts.contains(created));
      checkpoint.revert();
    }
    REQUIRE_FALSE(accounts.contains(created));
    REQUIRE_FALSE(contracts.contains(created));
  }
  SECTION("previously present empty account remains after object rollback") {
    accounts.emplace(created, Account{});
    const Bytes before = accounts.at(created)->serialize();
    auto checkpoint = context.checkpoint();
    context.addContract(created, std::make_unique<BaseContract>("Presence", created, creator, 1));
    REQUIRE(contracts.contains(created));
    checkpoint.revert();
    REQUIRE(accounts.contains(created));
    REQUIRE(accounts.at(created)->serialize() == before);
    REQUIRE_FALSE(contracts.contains(created));
  }
  SECTION("creation survives commit") {
    context.addContract(created, std::make_unique<BaseContract>("Presence", created, creator, 1));
    context.commit();
    REQUIRE(accounts.contains(created));
    REQUIRE(accounts.at(created)->contractType == ContractType::CPP);
    REQUIRE(contracts.contains(created));
  }
  REQUIRE(accounts.at(creator)->balance == uint256_t(100));
  REQUIRE(accounts.at(creator)->nonce == 7);
  REQUIRE(storage.empty());
  REQUIRE(code.empty());
  REQUIRE(context.getEvents().empty());
}

static inline void addAccount(ExecutionContext& context, View<Address> address, const Account& account) {
  auto pointer = [&]<typename Context>(Context& actual) {
    if constexpr (requires { actual.createAccount(address); }) {
      return actual.createAccount(address);
    } else {
      return actual.getAccount(address);
    }
  }(context);
  pointer.setBalance(account.balance);
  pointer.setNonce(account.nonce);
  pointer.setCode(account.code, account.codeHash);
  pointer.setContractType(account.contractType);
}

TEST_CASE("Execution Context Test Cases", "[unit][contract][executioncontext]") {
  SECTION("Building correctly") {
    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;

    const Address accountAddress1 = bytes::hex("0xa29F7649159DBF66daaa6D03F9ed5733c85BDc27");
    const Address accountAddress2 = bytes::hex("0x87e42c3307c79334e4A22EF406BDe0A004D9c8C7");

    accounts.emplace(accountAddress1, Account(1000, 5));
    accounts.emplace(accountAddress2, Account(666, 3));

    const Hash slot1 = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000001");
    const Hash slot2 = bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000002");
    const Hash data = bytes::hex("0xc89a747ae61fb49aeefadaa8d6fce73ab2f61b444a196c026d46cbe550b90b5b");

    storage.emplace(StorageKeyView(accountAddress1, slot1), data);

    const int64_t blockGasLimit = 5000;
    const int64_t blockNumber = 123;
    const int64_t blockTimestamp = 31987233180528;
    const int64_t txIndex = 2;
    const Address blockCoinbase = bytes::hex("0xe4d327487dd563e93dd09743d1aad131f89e1866");
    const Address txOrigin = bytes::hex("0x35b5758593b3da41a2cc5574d1c4a9aa7cc994f4");
    const Hash blockHash = bytes::hex("0x044475f2cb0876a477b9f7fb401162317ea6ae98c5a7fc84b84cda820c864541");
    const Hash txHash = bytes::hex("0xac7dbb9fd2bf03c58b61664bf453bf7760de39edd91cf812f4b8d49763d29a03");
    const uint256_t chainId = 45;
    const uint256_t txGasPrice = 1234753453245;

    ExecutionContext context = ExecutionContext::Builder()
      .storage(storage)
      .accounts(accounts)
      .contracts(contracts)
      .evmContracts(evmContracts)
      .blockHash(blockHash)
      .txHash(txHash)
      .txOrigin(txOrigin)
      .blockCoinbase(blockCoinbase)
      .txIndex(txIndex)
      .blockNumber(blockNumber)
      .blockTimestamp(blockTimestamp)
      .blockGasLimit(blockGasLimit)
      .txGasPrice(txGasPrice)
      .chainId(chainId)
      .build();

    REQUIRE(context.getBlockHash() == blockHash);
    REQUIRE(context.getTxHash() == txHash);
    REQUIRE(context.getTxOrigin() == txOrigin);
    REQUIRE(context.getBlockCoinbase() == blockCoinbase);
    REQUIRE(context.getTxIndex() == txIndex);
    REQUIRE(context.getBlockNumber() == blockNumber);
    REQUIRE(context.getBlockTimestamp() == blockTimestamp);
    REQUIRE(context.getBlockGasLimit() == blockGasLimit);
    REQUIRE(context.getTxGasPrice() == txGasPrice);
    REQUIRE(context.getChainId() == chainId);
    REQUIRE(context.retrieve(accountAddress1, slot1) == data);
    REQUIRE(context.retrieve(accountAddress1, slot2) == Hash());
    REQUIRE(context.retrieve(accountAddress2, slot1) == Hash());
    REQUIRE(context.getAccount(accountAddress1).getBalance() == 1000);
    REQUIRE(context.getAccount(accountAddress2).getBalance() == 666);
  }

  SECTION("Checkpoint revert to accounts") {
    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;

    const std::array<const Account, 10> accountsArr = {
      Account(200, 3), Account(100, 2), Account(150, 1),
      Account(800, 2), Account(100, 4), Account(666, 0),
      Account(111, 0), Account(222, 3), Account(0, 0)
    };

    const std::array<const Address, 10> addresses = {
      bytes::hex("0xbb1fe74127ed514da3715ea15f567095215dbf9c"),
      bytes::hex("0x0eb51dd6be2169a9a0696a34034a31886647dc3f"),
      bytes::hex("0x2a2baa3d4772ed5f2fa34758e4f23633c70fcc9b"),
      bytes::hex("0x349dbcc860b78cdeac089bace1eb6a212d8460c4"),
      bytes::hex("0xaba088c6004908ab1eee30598ffe528472c15f0f"),
      bytes::hex("0x6efa98097f6b6b8f4e6347af82220eb969e1f509"),
      bytes::hex("0xaa8b62e65fb53029d46de33e0073a4e813249ab2"),
      bytes::hex("0x2f6ea6302015283fe13a38e8d8ba813426acacf2"),
      bytes::hex("0x9a6cabc2cd5f053961bbc2dae59f0bde2d5daa76"),
      bytes::hex("0xa0ca021de6ee33fd980129ce06af50764a461771")
    };

    accounts.emplace(addresses[0], accountsArr[0]);

    ExecutionContext context = TExecutionContextFixtures::neutral(accounts, storage, contracts, evmContracts).build();

    addAccount(context, addresses[1], accountsArr[1]);
    addAccount(context, addresses[2], accountsArr[2]);

    REQUIRE(context.getAccount(addresses[0]).getBalance() == accountsArr[0].balance);
    REQUIRE(context.getAccount(addresses[1]).getBalance() == accountsArr[1].balance);
    REQUIRE(context.getAccount(addresses[2]).getBalance() == accountsArr[2].balance);

    auto checkpoint = context.checkpoint();

    addAccount(context, addresses[3], accountsArr[3]);
    addAccount(context, addresses[4], accountsArr[4]);

    REQUIRE(context.getAccount(addresses[0]).getBalance() == accountsArr[0].balance);
    REQUIRE(context.getAccount(addresses[1]).getBalance() == accountsArr[1].balance);
    REQUIRE(context.getAccount(addresses[2]).getBalance() == accountsArr[2].balance);
    REQUIRE(context.getAccount(addresses[3]).getBalance() == accountsArr[3].balance);
    REQUIRE(context.getAccount(addresses[4]).getBalance() == accountsArr[4].balance);

    context.transferBalance(addresses[0], addresses[1], 100);
    REQUIRE(context.getAccount(addresses[0]).getBalance() == accountsArr[0].balance - 100);
    REQUIRE(context.getAccount(addresses[1]).getBalance() == accountsArr[1].balance + 100);
    REQUIRE_THROWS(context.transferBalance(addresses[0], addresses[1], 101));

    checkpoint.revert();

    REQUIRE(context.getAccount(addresses[0]).getBalance() == accountsArr[0].balance);
    REQUIRE(context.getAccount(addresses[1]).getBalance() == accountsArr[1].balance);
    REQUIRE(context.getAccount(addresses[2]).getBalance() == accountsArr[2].balance);
    REQUIRE(context.getAccount(addresses[3]).getBalance() == uint256_t(0));
    REQUIRE(context.getAccount(addresses[4]).getBalance() == uint256_t(0));

    {
      auto checkpoint2 = context.checkpoint();

      addAccount(context, addresses[5], accountsArr[5]);
      addAccount(context, addresses[6], accountsArr[6]);
      context.transferBalance(addresses[1], addresses[2], 50);

      checkpoint2.commit();
    }

    REQUIRE(context.getAccount(addresses[1]).getBalance() == accountsArr[1].balance - 50);
    REQUIRE(context.getAccount(addresses[2]).getBalance() == accountsArr[2].balance + 50);
    REQUIRE(context.getAccount(addresses[5]).getBalance() == accountsArr[5].balance);
    REQUIRE(context.getAccount(addresses[6]).getBalance() == accountsArr[6].balance);
  }

  SECTION("Nested: revert, revert, revert") {

    std::array<const Address, 10> addr = {
      bytes::hex("5f6e2d4d9d847b820362bf62e1e8b4d4897ce760"),
      bytes::hex("c84c5ecbcc4d5932dfdb4034ab2b8e2b246aef41"),
      bytes::hex("69ca633ac018da9f3356148717b6818b8b37c379"),
      bytes::hex("cc75db077372b3dfcfbf0f3bb37b995aaf8ef155"),
      bytes::hex("0625070d23c0228e75c08c2aac6beba86d349f76"),
      bytes::hex("9c1d041e67b9fb6367a857a98e7a22097f02b28d"),
      bytes::hex("671a7c172bd07caf482c6b6a0e8f74740bf0b2b4"),
      bytes::hex("404e19eca6b9ce9012f6959650a7d19cea4cfb39"),
      bytes::hex("47212cde146e973b8291038e4b7da890e128d2d9"),
      bytes::hex("061e32675637d8accd4a23e32cb6d31dd082f344")
    };

    std::array<const Hash, 10> slots = {
      Hash(uint256_t(0)), Hash(uint256_t(1)), Hash(uint256_t(2)),
      Hash(uint256_t(3)), Hash(uint256_t(4)), Hash(uint256_t(5)),
      Hash(uint256_t(6)), Hash(uint256_t(7)), Hash(uint256_t(8)),
      Hash(uint256_t(9))
    };

    std::array<const Hash, 10> data = {
      bytes::hex("a2122ba388a9bf54565d31a711a1a863cb0c7472433253122f8307f8edca73a8"),
      bytes::hex("4a84e91e23c4872751210b7088ba266cbdf515e0a053e95f567aac5e1a45b537"),
      bytes::hex("432b7b1c5c00d2bd3b37d72672328468271884b311cd094fa5759cbd66310048"),
      bytes::hex("b80d1fcfb14cc5b8a01f7264f326786cefe5db0fc6b1a75d3b7dd0730120678f"),
      bytes::hex("a559ea3e765536ab3610fcf455e44320a5ce221275eb3ed7f84470a370ac2aee"),
      bytes::hex("78886f68e66985f4e7813dc929e6ad0e427ae577ca0a6336442e18426f5a80a1"),
      bytes::hex("66db09b48ea9a16269f07cbd6442abdf19a11d442fe5697b833c99e6cf9e3794"),
      bytes::hex("41047dcdfb2e6dd03a61511beaabc0be7c7f72a74bb999622566bb2e1d0628ca"),
      bytes::hex("6f9f1638daa7e7a8bd2bfaab03db43e29f78f1c920414638cfcebaff41c70ffa"),
      bytes::hex("7bc77af21a9f554fb5d8e5f12255191b96b830c953420072f62b1e507aeed638")
    };

    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;

    storage.emplace(StorageKeyView(addr[0], slots[0]), data[0]);

    ExecutionContext context = TExecutionContextFixtures::neutral(accounts, storage, contracts, evmContracts).build();

    context.store(addr[1], slots[1], data[1]);
    context.store(addr[2], slots[2], data[2]);

    {
      auto cp1 = context.checkpoint();

      context.store(addr[3], slots[3], data[3]);
      context.store(addr[4], slots[4], data[4]);

      {
        auto cp2 = context.checkpoint();

        context.store(addr[5], slots[5], data[5]);
        context.store(addr[6], slots[6], data[6]);

        REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
        REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
        REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
        REQUIRE(context.retrieve(addr[3], slots[3]) == data[3]);
        REQUIRE(context.retrieve(addr[4], slots[4]) == data[4]);
        REQUIRE(context.retrieve(addr[5], slots[5]) == data[5]);
        REQUIRE(context.retrieve(addr[6], slots[6]) == data[6]);
      }

      REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
      REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
      REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
      REQUIRE(context.retrieve(addr[3], slots[3]) == data[3]);
      REQUIRE(context.retrieve(addr[4], slots[4]) == data[4]);
      REQUIRE(context.retrieve(addr[5], slots[5]) == Hash());
      REQUIRE(context.retrieve(addr[6], slots[6]) == Hash());
    }

    REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
    REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
    REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
    REQUIRE(context.retrieve(addr[3], slots[3]) == Hash());
    REQUIRE(context.retrieve(addr[4], slots[4]) == Hash());
    REQUIRE(context.retrieve(addr[5], slots[5]) == Hash());
    REQUIRE(context.retrieve(addr[6], slots[6]) == Hash());

    context.revert();

    REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
    REQUIRE(context.retrieve(addr[1], slots[1]) == Hash());
    REQUIRE(context.retrieve(addr[2], slots[2]) == Hash());
    REQUIRE(context.retrieve(addr[3], slots[3]) == Hash());
    REQUIRE(context.retrieve(addr[4], slots[4]) == Hash());
    REQUIRE(context.retrieve(addr[5], slots[5]) == Hash());
    REQUIRE(context.retrieve(addr[6], slots[6]) == Hash());
  }

    SECTION("Nested: commit, revert, commit") {

    std::array<const Address, 10> addr = {
      bytes::hex("5f6e2d4d9d847b820362bf62e1e8b4d4897ce760"),
      bytes::hex("c84c5ecbcc4d5932dfdb4034ab2b8e2b246aef41"),
      bytes::hex("69ca633ac018da9f3356148717b6818b8b37c379"),
      bytes::hex("cc75db077372b3dfcfbf0f3bb37b995aaf8ef155"),
      bytes::hex("0625070d23c0228e75c08c2aac6beba86d349f76"),
      bytes::hex("9c1d041e67b9fb6367a857a98e7a22097f02b28d"),
      bytes::hex("671a7c172bd07caf482c6b6a0e8f74740bf0b2b4"),
      bytes::hex("404e19eca6b9ce9012f6959650a7d19cea4cfb39"),
      bytes::hex("47212cde146e973b8291038e4b7da890e128d2d9"),
      bytes::hex("061e32675637d8accd4a23e32cb6d31dd082f344")
    };

    std::array<const Hash, 10> slots = {
      Hash(uint256_t(0)), Hash(uint256_t(1)), Hash(uint256_t(2)),
      Hash(uint256_t(3)), Hash(uint256_t(4)), Hash(uint256_t(5)),
      Hash(uint256_t(6)), Hash(uint256_t(7)), Hash(uint256_t(8)),
      Hash(uint256_t(9))
    };

    std::array<const Hash, 10> data = {
      bytes::hex("a2122ba388a9bf54565d31a711a1a863cb0c7472433253122f8307f8edca73a8"),
      bytes::hex("4a84e91e23c4872751210b7088ba266cbdf515e0a053e95f567aac5e1a45b537"),
      bytes::hex("432b7b1c5c00d2bd3b37d72672328468271884b311cd094fa5759cbd66310048"),
      bytes::hex("b80d1fcfb14cc5b8a01f7264f326786cefe5db0fc6b1a75d3b7dd0730120678f"),
      bytes::hex("a559ea3e765536ab3610fcf455e44320a5ce221275eb3ed7f84470a370ac2aee"),
      bytes::hex("78886f68e66985f4e7813dc929e6ad0e427ae577ca0a6336442e18426f5a80a1"),
      bytes::hex("66db09b48ea9a16269f07cbd6442abdf19a11d442fe5697b833c99e6cf9e3794"),
      bytes::hex("41047dcdfb2e6dd03a61511beaabc0be7c7f72a74bb999622566bb2e1d0628ca"),
      bytes::hex("6f9f1638daa7e7a8bd2bfaab03db43e29f78f1c920414638cfcebaff41c70ffa"),
      bytes::hex("7bc77af21a9f554fb5d8e5f12255191b96b830c953420072f62b1e507aeed638")
    };

    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;

    storage.emplace(StorageKeyView(addr[0], slots[0]), data[0]);

    ExecutionContext context = TExecutionContextFixtures::neutral(accounts, storage, contracts, evmContracts).build();

    context.store(addr[1], slots[1], data[1]);
    context.store(addr[2], slots[2], data[2]);

    {
      auto cp1 = context.checkpoint();

      context.store(addr[3], slots[3], data[3]);
      context.store(addr[4], slots[4], data[4]);

      {
        auto cp2 = context.checkpoint();

        context.store(addr[5], slots[5], data[5]);
        context.store(addr[6], slots[6], data[6]);

        REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
        REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
        REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
        REQUIRE(context.retrieve(addr[3], slots[3]) == data[3]);
        REQUIRE(context.retrieve(addr[4], slots[4]) == data[4]);
        REQUIRE(context.retrieve(addr[5], slots[5]) == data[5]);
        REQUIRE(context.retrieve(addr[6], slots[6]) == data[6]);

        cp2.commit();
      }

      REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
      REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
      REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
      REQUIRE(context.retrieve(addr[3], slots[3]) == data[3]);
      REQUIRE(context.retrieve(addr[4], slots[4]) == data[4]);
      REQUIRE(context.retrieve(addr[5], slots[5]) == data[5]);
      REQUIRE(context.retrieve(addr[6], slots[6]) == data[6]);
    }

    REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
    REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
    REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
    REQUIRE(context.retrieve(addr[3], slots[3]) == Hash());
    REQUIRE(context.retrieve(addr[4], slots[4]) == Hash());
    REQUIRE(context.retrieve(addr[5], slots[5]) == Hash());
    REQUIRE(context.retrieve(addr[6], slots[6]) == Hash());

    context.commit();

    REQUIRE(context.retrieve(addr[0], slots[0]) == data[0]);
    REQUIRE(context.retrieve(addr[1], slots[1]) == data[1]);
    REQUIRE(context.retrieve(addr[2], slots[2]) == data[2]);
    REQUIRE(context.retrieve(addr[3], slots[3]) == Hash());
    REQUIRE(context.retrieve(addr[4], slots[4]) == Hash());
    REQUIRE(context.retrieve(addr[5], slots[5]) == Hash());
    REQUIRE(context.retrieve(addr[6], slots[6]) == Hash());
  }
}

namespace TBuilderValidation {
  struct Containers {
    ExecutionContext::Accounts accounts;
    ExecutionContext::Storage storage;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
  };

  ExecutionContext::Builder allBut(Containers& containers, const std::string& skip) {
    ExecutionContext::Builder builder;
    if (skip != "accounts") builder.accounts(containers.accounts);
    if (skip != "storage") builder.storage(containers.storage);
    if (skip != "contracts") builder.contracts(containers.contracts);
    if (skip != "evmContracts") builder.evmContracts(containers.evmContracts);
    if (skip != "blockGasLimit") builder.blockGasLimit(0);
    if (skip != "blockNumber") builder.blockNumber(0);
    if (skip != "blockTimestamp") builder.blockTimestamp(0);
    if (skip != "txIndex") builder.txIndex(0);
    if (skip != "blockCoinbase") builder.blockCoinbase(Address{});
    if (skip != "txOrigin") builder.txOrigin(Address{});
    if (skip != "blockHash") builder.blockHash(Hash{});
    if (skip != "txHash") builder.txHash(Hash{});
    if (skip != "chainId") builder.chainId(uint256_t(0));
    if (skip != "txGasPrice") builder.txGasPrice(uint256_t(0));
    return builder;
  }

  void requireMissing(const std::string& field, ExecutionContext::Builder builder) {
    try {
      (void)builder.build();
      FAIL("builder accepted missing field '" << field << "'");
    } catch (const DynamicException& exception) {
      CHECK(std::string(exception.what()).find(field) != std::string::npos);
    }
  }

  void requireMissingPtr(const std::string& field, ExecutionContext::Builder builder) {
    try {
      (void)builder.buildPtr();
      FAIL("builder accepted missing field '" << field << "'");
    } catch (const DynamicException& exception) {
      CHECK(std::string(exception.what()).find(field) != std::string::npos);
    }
  }

  // The exact message is part of the contract: only the first field that is
  // absent in the stable validation order may be named.
  void requireFirstMissing(const std::string& field, ExecutionContext::Builder builder) {
    const std::string expected =
      "ExecutionContext::Builder: missing required field '" + field + "'";
    try {
      (void)builder.build();
      FAIL("builder accepted a context whose first missing field is '" << field << "'");
    } catch (const DynamicException& exception) {
      CHECK(std::string(exception.what()) == expected);
    }
    try {
      (void)builder.buildPtr();
      FAIL("buildPtr accepted a context whose first missing field is '" << field << "'");
    } catch (const DynamicException& exception) {
      CHECK(std::string(exception.what()) == expected);
    }
  }

  void supply(ExecutionContext::Builder& builder, Containers& containers, const std::string& field) {
    if (field == "accounts") builder.accounts(containers.accounts);
    else if (field == "storage") builder.storage(containers.storage);
    else if (field == "contracts") builder.contracts(containers.contracts);
    else if (field == "evmContracts") builder.evmContracts(containers.evmContracts);
    else if (field == "blockGasLimit") builder.blockGasLimit(0);
    else if (field == "blockNumber") builder.blockNumber(0);
    else if (field == "blockTimestamp") builder.blockTimestamp(0);
    else if (field == "txIndex") builder.txIndex(0);
    else if (field == "blockCoinbase") builder.blockCoinbase(Address{});
    else if (field == "txOrigin") builder.txOrigin(Address{});
    else if (field == "blockHash") builder.blockHash(Hash{});
    else if (field == "txHash") builder.txHash(Hash{});
    else if (field == "chainId") builder.chainId(uint256_t(0));
    else if (field == "txGasPrice") builder.txGasPrice(uint256_t(0));
    else FAIL("unknown field '" << field << "'");
  }
}

TEST_CASE("ExecutionContext builder rejects every omitted field deterministically",
          "[unit][contract][executioncontext][builder-validation]") {
  using namespace TBuilderValidation;
  Containers containers;

  SECTION("complete explicit zero builder constructs") {
    auto context = allBut(containers, "").build();
    CHECK(context.getBlockGasLimit() == 0);
    CHECK(context.getBlockNumber() == 0);
    CHECK(context.getBlockTimestamp() == 0);
    CHECK(context.getTxIndex() == 0);
    CHECK(context.getBlockCoinbase() == Address{});
    CHECK(context.getTxOrigin() == Address{});
    CHECK(context.getBlockHash() == Hash{});
    CHECK(context.getTxHash() == Hash{});
    CHECK(context.getChainId() == uint256_t(0));
    CHECK(context.getTxGasPrice() == uint256_t(0));
    auto pointer = allBut(containers, "").buildPtr();
    CHECK(pointer != nullptr);
  }

  SECTION("every omitted dependency and environment field is rejected") {
    const char* fields[] = {
      "accounts", "storage", "contracts", "evmContracts",
      "blockGasLimit", "blockNumber", "blockTimestamp", "txIndex",
      "blockCoinbase", "txOrigin", "blockHash", "txHash", "chainId", "txGasPrice"
    };
    for (const char* field : fields) {
      INFO("omitted field=" << field);
      requireMissing(field, allBut(containers, field));
      requireMissingPtr(field, allBut(containers, field));
    }
  }

  SECTION("first missing field follows the stable validation order") {
    const char* order[] = {
      "accounts", "storage", "contracts", "evmContracts",
      "blockGasLimit", "blockNumber", "blockTimestamp", "txIndex",
      "blockCoinbase", "txOrigin", "blockHash", "txHash", "chainId", "txGasPrice"
    };
    ExecutionContext::Builder builder;
    for (const char* field : order) {
      INFO("expected first missing field=" << field);
      requireFirstMissing(field, builder);
      supply(builder, containers, field);
    }
    ExecutionContext complete = builder.build();
    CHECK(complete.getBlockGasLimit() == 0);
    CHECK(complete.getChainId() == uint256_t(0));
    auto pointer = builder.buildPtr();
    CHECK(pointer != nullptr);
  }

  SECTION("dependency-only builder fails closed on the first environment field") {
    // Mirrors the integration fixture call shape: all four containers are
    // present, but no environment field is supplied. Validation must run
    // before the context is constructed or allocated.
    ExecutionContext::Builder builder;
    builder.accounts(containers.accounts).storage(containers.storage)
      .contracts(containers.contracts).evmContracts(containers.evmContracts);
    requireFirstMissing("blockGasLimit", builder);
  }
}

