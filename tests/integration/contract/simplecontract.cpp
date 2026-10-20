/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/templates/simplecontract.h"
#include "contract/templates/nativewrapper.h"
#include "contract/contracthost.h"
#include "evmone/evmone.h"

#include "../../sdktestsuite.hpp"

namespace TSimpleContract {
  TEST_CASE("Direct encoded native value admission and rollback", "[integration][contract][native-value]") {
    // Construct only local storage. Blockchain::start(), which launches Comet
    // and RPC, is deliberately absent from this direct ContractHost fixture.
    struct OfflineChain final : Blockchain {
      using Blockchain::Blockchain;
      Storage& storage() { return storage_; }
    };
    const std::string root = Utils::getTestDumpPath() + "/directEncodedNativeValueOffline";
    std::filesystem::remove_all(root);
    OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "direct-native-value-offline");
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
    REQUIRE(vm != nullptr);

    const Address owner = SDKTestSuite::chainOwnerAccount().address;
    const Address outsider = Address(Hex::toBytes("0x0000000000000000000000000000000000000103"));
    const Address aliasSender = Address(Hex::toBytes("0x0000000000000000000000000000000000000104"));
    const Address aliasSimple = Address(Hex::toBytes("0x0000000000000000000000000000000000000105"));
    const Address aliasPayableSender = Address(Hex::toBytes("0x0000000000000000000000000000000000000106"));
    const Address aliasViewSender = Address(Hex::toBytes("0x0000000000000000000000000000000000000107"));
    const Address simple = Address(Hex::toBytes("0x0000000000000000000000000000000000000101"));
    const Address wrapper = Address(Hex::toBytes("0x0000000000000000000000000000000000000102"));
    const uint256_t value("4294967297");
    const uint256_t ownerInitial("1000000000000000000000");
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(owner, NonNullUniquePtr<Account>(ownerInitial, uint64_t(0)));
    accounts.emplace(outsider, NonNullUniquePtr<Account>(value, uint64_t(0)));
    accounts.emplace(aliasSender, NonNullUniquePtr<Account>(value, uint64_t(0)));
    accounts.emplace(aliasPayableSender, NonNullUniquePtr<Account>(value, uint64_t(0)));
    accounts.emplace(aliasViewSender, NonNullUniquePtr<Account>(value, uint64_t(0)));
    accounts.emplace(simple, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.emplace(aliasSimple, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.emplace(wrapper, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.at(simple)->contractType = ContractType::CPP;
    accounts.at(aliasSimple)->contractType = ContractType::CPP;
    accounts.at(wrapper)->contractType = ContractType::CPP;
    auto simpleContract = std::make_unique<SimpleContract>(
      std::string("before"), uint256_t(7),
      std::make_tuple(std::string("tuple"), uint256_t(11)), simple, owner, uint64_t(8080));
    auto* simplePtr = simpleContract.get();
    contracts.emplace(simple, std::move(simpleContract));
    auto aliasSimpleContract = std::make_unique<SimpleContract>(
      std::string("alias-before"), uint256_t(7),
      std::make_tuple(std::string("tuple"), uint256_t(11)), aliasSimple, aliasSender, uint64_t(8080));
    auto* aliasSimplePtr = aliasSimpleContract.get();
    contracts.emplace(aliasSimple, std::move(aliasSimpleContract));
    auto nativeWrapper = std::make_unique<NativeWrapper>(
      std::string("Wrapped"), std::string("W"), uint8_t(18), wrapper, owner, uint64_t(8080));
    auto* wrapperPtr = nativeWrapper.get();
    contracts.emplace(wrapper, std::move(nativeWrapper));

    const auto encodedSelector = [] (const auto& method) {
      const auto selector = ABI::FunctorEncoder::encode<>(
        ContractReflectionInterface::getFunctionName(method));
      Bytes data;
      Utils::appendBytes(data, UintConv::uint32ToBytes(selector.value));
      return data;
    };
    SimpleContract::registerContract();
    NativeWrapper::registerContract();
    const Bytes depositData = encodedSelector(&NativeWrapper::deposit);
    const Bytes viewData = encodedSelector(&SimpleContract::getName);
    Bytes writeData;
    const auto writeSelector = ABI::FunctorEncoder::encode<std::string>(
      ContractReflectionInterface::getFunctionName(&SimpleContract::setName));
    Utils::appendBytes(writeData, UintConv::uint32ToBytes(writeSelector.value));
    Utils::appendBytes(writeData, ABI::Encoder::encodeData<std::string>(std::string("forbidden")));

    const auto callFrom = [&] (const Address& from, const Address& target, const uint256_t& sent,
                               const Bytes& data, bool staticCall = false, uint64_t gasLimit = 1'000'000) {
      ExecutionContext context = ExecutionContext::Builder()
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
      Gas gas(gasLimit);
      bool succeeded = false;
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        try {
          if (staticCall) {
            EncodedStaticCallMessage msg(from, target, gas, View<Bytes>(data));
            host.execute(msg);
          } else {
            EncodedCallMessage msg(from, target, gas, sent, View<Bytes>(data));
            host.execute(msg);
          }
          succeeded = true;
        } catch (const std::exception&) {
          // ContractHost's destructor rolls the entire failed frame back.
        }
      }
      return succeeded;
    };
    const auto call = [&] (const Address& target, const uint256_t& sent, const Bytes& data, bool staticCall = false) {
      return callFrom(owner, target, sent, data, staticCall);
    };
    const auto events = [&] { return chain.storage().events().getEvents({}, 100).size(); };

    // Payable V reaches both the transfer and BaseContract::getValue() mint.
    REQUIRE(call(wrapper, value, depositData));
    REQUIRE(accounts.at(wrapper)->balance == value);
    REQUIRE(wrapperPtr->balanceOf(owner) == value);
    REQUIRE(accounts.at(owner)->balance == ownerInitial - value);

    // NonPayable V must not retain its transfer, SafeString write or event.
    const size_t eventCount = events();
    CHECK_FALSE(call(simple, value, writeData));
    CHECK(accounts.at(simple)->balance == 0);
    CHECK(accounts.at(owner)->balance == ownerInitial - value);
    CHECK(simplePtr->getName() == "before");
    CHECK(events() == eventCount);

    // View is a separate ordinary CALL rejection, distinct from STATICCALL.
    CHECK_FALSE(call(simple, value, viewData));
    CHECK(accounts.at(simple)->balance == 0);
    CHECK(accounts.at(owner)->balance == ownerInitial - value);
    CHECK(simplePtr->getName() == "before");
    CHECK(events() == eventCount);

    // SimpleContract declares neither receive nor fallback. Both unmatched
    // paths retain their default rejection policy and must undo the transfer.
    const uint256_t beforeSpecialOwner = accounts.at(owner)->balance;
    const uint256_t beforeSpecialSimple = accounts.at(simple)->balance;
    const size_t beforeSpecialEvents = events();
    CHECK_FALSE(call(simple, value, Bytes{}));
    CHECK(accounts.at(owner)->balance == beforeSpecialOwner);
    CHECK(accounts.at(simple)->balance == beforeSpecialSimple);
    CHECK_FALSE(call(simple, value, Bytes{0xde, 0xad, 0xbe, 0xef}));
    CHECK(accounts.at(owner)->balance == beforeSpecialOwner);
    CHECK(accounts.at(simple)->balance == beforeSpecialSimple);
    CHECK(events() == beforeSpecialEvents);

    // A body exception after admission and an OOG at the native call charge
    // must each restore the entire frame, including a value transfer.
    const uint256_t beforeExceptionOwner = accounts.at(owner)->balance;
    const uint256_t beforeExceptionOutsider = accounts.at(outsider)->balance;
    const uint256_t beforeExceptionSimple = accounts.at(simple)->balance;
    const size_t beforeExceptionEvents = events();
    CHECK_FALSE(callFrom(outsider, simple, 0, writeData)); // setName requires creator.
    CHECK(accounts.at(outsider)->balance == beforeExceptionOutsider);
    CHECK(accounts.at(simple)->balance == beforeExceptionSimple);
    CHECK(events() == beforeExceptionEvents);
    const uint256_t beforeOOGWrapper = accounts.at(wrapper)->balance;
    const uint256_t beforeOOGMint = wrapperPtr->balanceOf(owner);
    CHECK_FALSE(callFrom(owner, wrapper, value, depositData, false, CONTRACT_EXECUTION_COST));
    CHECK(accounts.at(owner)->balance == beforeExceptionOwner);
    CHECK(accounts.at(wrapper)->balance == beforeOOGWrapper);
    CHECK(wrapperPtr->balanceOf(owner) == beforeOOGMint);
    CHECK(events() == beforeExceptionEvents);

    // A failed frame cannot leave stale admission metadata in later frames.
    REQUIRE(call(simple, 0, viewData));
    REQUIRE(call(simple, 0, viewData, true));
    CHECK_FALSE(call(simple, 0, writeData, true));
    CHECK_FALSE(call(wrapper, 0, depositData, true));
    const size_t eventsBeforeZeroWrite = events();
    REQUIRE(call(simple, 0, writeData));
    REQUIRE(simplePtr->getName() == "forbidden");
    REQUIRE(events() == eventsBeforeZeroWrite + 1);
    REQUIRE(call(wrapper, value, depositData));
    CHECK(accounts.at(wrapper)->balance == value * 2);
    CHECK(wrapperPtr->balanceOf(owner) == value * 2);

    // The encoded message deliberately borrows the sender account's balance
    // as its value. Transfer changes that account before native admission and
    // getValue inspect the message; both must still observe the original V.
    const uint256_t beforeAliasedViewSimple = accounts.at(simple)->balance;
    const std::string beforeAliasedViewName = simplePtr->getName();
    const size_t beforeAliasedViewEvents = events();
    CHECK_FALSE(callFrom(aliasViewSender, simple, accounts.at(aliasViewSender)->balance, viewData));
    CHECK(accounts.at(aliasViewSender)->balance == value);
    CHECK(accounts.at(simple)->balance == beforeAliasedViewSimple);
    CHECK(simplePtr->getName() == beforeAliasedViewName);
    CHECK(events() == beforeAliasedViewEvents);

    const size_t beforeAliasedEvents = events();
    CHECK_FALSE(callFrom(aliasSender, aliasSimple, accounts.at(aliasSender)->balance, writeData));
    CHECK(accounts.at(aliasSender)->balance == value);
    CHECK(accounts.at(aliasSimple)->balance == 0);
    CHECK(aliasSimplePtr->getName() == "alias-before");
    CHECK(events() == beforeAliasedEvents);

    const uint256_t beforeAliasedWrapper = accounts.at(wrapper)->balance;
    REQUIRE(callFrom(aliasPayableSender, wrapper, accounts.at(aliasPayableSender)->balance, depositData));
    CHECK(accounts.at(aliasPayableSender)->balance == 0);
    CHECK(accounts.at(wrapper)->balance == beforeAliasedWrapper + value);
    CHECK(wrapperPtr->balanceOf(aliasPayableSender) == value);
    REQUIRE(call(wrapper, 0, depositData));
    CHECK(accounts.at(wrapper)->balance == value * 3);
    CHECK(wrapperPtr->balanceOf(owner) == value * 2);
  }

  TEST_CASE("SimpleContract class", "[integration][contract][simplecontract]") {
    SECTION("SimpleContract creation and dump") {
      Address simpleContract;
      std::unique_ptr<Options> options;
      std::tuple<std::string, uint256_t> tuple;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractCreation");
        simpleContract = sdk.deployContract<SimpleContract>(
          std::string("TestName"), uint256_t(19283187581),
          std::make_tuple(std::string("TupleName"), uint256_t(987654321))
        );
        REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
        REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
        tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
        REQUIRE(std::get<0>(tuple) == "TupleName");
        REQUIRE(std::get<1>(tuple) == 987654321);
        // Dump to database
        options = std::make_unique<Options>(sdk.getOptions());
        sdk.saveSnapshot();
      }
      // SDKTestSuite should automatically load the state from the DB if we construct it with an Options object
      // (The createNewEnvironment DELETES the DB if any is found)
      SDKTestSuite sdk(*options);
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);
    }

    SECTION("SimpleContract setName, setNumber and setTuple") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractSetNameNumberAndTuple");
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      REQUIRE(sdk.callViewFunction(simpleContract, static_cast<uint256_t(SimpleContract::*)(const uint256_t&) const>(&SimpleContract::getNumber), uint256_t(1)) == 19283187582);
      std::tuple<std::string, uint256_t> tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);

      Hash nameTx = sdk.callFunction(simpleContract, &SimpleContract::setName, std::string("TryThisName"));
      Hash numberTx = sdk.callFunction(simpleContract, &SimpleContract::setNumber, uint256_t("918258172319061203818967178162134821351"));
      Hash tupleTx = sdk.callFunction(simpleContract, &SimpleContract::setTuple, std::make_tuple(std::string("AnotherName"), uint256_t(999999999)));
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TryThisName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == uint256_t("918258172319061203818967178162134821351"));
      tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "AnotherName");
      REQUIRE(std::get<1>(tuple) == 999999999);

      auto nameEvent = sdk.getEventsEmittedByTx(nameTx, &SimpleContract::nameChanged,
        std::make_tuple(EventParam<std::string, true>("TryThisName"))
      );
      auto numberEvent = sdk.getEventsEmittedByTx(numberTx, &SimpleContract::numberChanged,
        std::make_tuple(EventParam<uint256_t, false>(uint256_t("918258172319061203818967178162134821351")))
      );
      auto tupleEvent = sdk.getEventsEmittedByTx(tupleTx, &SimpleContract::tupleChanged,
        std::make_tuple(EventParam<std::tuple<std::string, uint256_t>, true>(std::make_tuple("AnotherName", uint256_t(999999999))))
      );
      REQUIRE(nameEvent.size() == 1);
      REQUIRE(numberEvent.size() == 1);
      REQUIRE(tupleEvent.size() == 1);
    }

    SECTION("SimpleContract setNames and setNumbers") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractSetNamesAndSetNumbers");
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      std::tuple<std::string, uint256_t> tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);

      Hash namesTx = sdk.callFunction(simpleContract, &SimpleContract::setNames, {std::string("Try"), std::string("This"), std::string("Name")});
      Hash numbersTx = sdk.callFunction(simpleContract, &SimpleContract::setNumbers, {uint256_t(111000000), uint256_t(222000), uint256_t(333)});
      std::vector<std::string> names = sdk.callViewFunction(simpleContract, &SimpleContract::getNames, uint256_t(3));
      std::vector<uint256_t> numbers = sdk.callViewFunction(simpleContract, &SimpleContract::getNumbers, uint256_t(3));
      REQUIRE(names.size() == 3);
      REQUIRE(numbers.size() == 3);
      for (int i = 0; i < 3; i++) {
        REQUIRE(names[i] == "TryThisName");
        REQUIRE(numbers[i] == uint256_t(111222333));
      }

      auto nameEvent = sdk.getEventsEmittedByTx(namesTx, &SimpleContract::nameChanged,
        std::make_tuple(EventParam<std::string, true>("TryThisName"))
      );
      auto numberEvent = sdk.getEventsEmittedByTx(numbersTx, &SimpleContract::numberChanged,
        std::make_tuple(EventParam<uint256_t, false>(uint256_t(111222333)))
      );
      REQUIRE(nameEvent.size() == 1);
      REQUIRE(numberEvent.size() == 1);
    }

    SECTION("SimpleContract setNamesAndNumbers") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractSetNamesAndNumbers");
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      std::tuple<std::string, uint256_t> tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);

      std::vector<std::string> names = {"111", "222", "333"};
      std::vector<uint256_t> numbers = {400, 300, 200, 100};
      Hash namesAndNumbersTx = sdk.callFunction(simpleContract, &SimpleContract::setNamesAndNumbers, names, numbers);
      std::tuple<std::string, uint256_t> nameAndNumber = sdk.callViewFunction(simpleContract, &SimpleContract::getNameAndNumber);
      std::tuple<std::vector<std::string>, std::vector<uint256_t>> namesAndNumbers = sdk.callViewFunction(simpleContract, &SimpleContract::getNamesAndNumbers, uint256_t(3));
      REQUIRE(std::get<0>(nameAndNumber) == "111222333");
      REQUIRE(std::get<1>(nameAndNumber) == 1000);
      REQUIRE(std::get<0>(namesAndNumbers).size() == 3);
      REQUIRE(std::get<1>(namesAndNumbers).size() == 3);
      for (int i = 0; i < 3; i++) {
        REQUIRE(std::get<0>(namesAndNumbers)[i] == "111222333");
        REQUIRE(std::get<1>(namesAndNumbers)[i] == 1000);
      }
    }

    SECTION("SimpleContract setNamesAndNumbersInTuple") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractSetNamesAndNumbersInTuple");
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      std::tuple<std::string, uint256_t> tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);

      std::vector<std::tuple<std::string, uint256_t>> list = {
        {"555", 1000}, {"444", 500}, {"333", 250}, {"222", 150}, {"111", 100}
      };
      Hash namesAndNumbersInTupleTx = sdk.callFunction(simpleContract, &SimpleContract::setNamesAndNumbersInTuple, list);
      std::vector<std::tuple<std::string, uint256_t>> namesAndNumbers = sdk.callViewFunction(simpleContract, &SimpleContract::getNamesAndNumbersInTuple, uint256_t(3));
      REQUIRE(namesAndNumbers.size() == 3);
      for (int i = 0; i < 3; i++) {
        REQUIRE(std::get<0>(namesAndNumbers[i]) == "555444333222111");
        REQUIRE(std::get<1>(namesAndNumbers[i]) == 2000);
      }
    }

    SECTION("SimpleContract setNamesAndNumbersInArrayOfArrays") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractSetNamesAndNumbersInArrayOfArrays");
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getName) == "TestName");
      REQUIRE(sdk.callViewFunction(simpleContract, &SimpleContract::getNumber) == 19283187581);
      std::tuple<std::string, uint256_t> tuple = sdk.callViewFunction(simpleContract, &SimpleContract::getTuple);
      REQUIRE(std::get<0>(tuple) == "TupleName");
      REQUIRE(std::get<1>(tuple) == 987654321);

      std::vector<std::vector<std::tuple<std::string, uint256_t>>> namesAndNumbers = {
        {std::make_tuple("a", uint256_t(1)), std::make_tuple("b", uint256_t(2)), std::make_tuple("c", uint256_t(3))},
        {std::make_tuple("d", uint256_t(4)), std::make_tuple("e", uint256_t(5)), std::make_tuple("f", uint256_t(6))}
      };
      Hash tx = sdk.callFunction(simpleContract, &SimpleContract::setNamesAndNumbersInArrayOfArrays, namesAndNumbers);
      std::vector<std::vector<std::tuple<std::string, uint256_t>>> arr = sdk.callViewFunction(simpleContract, &SimpleContract::getNamesAndNumbersInArrayOfArrays, uint256_t(3));
      REQUIRE(arr.size() == 3);
      for (int i = 0; i < 3; i++) {
        REQUIRE(arr[i].size() == 3);
        for (int j = 0; j < 3; j++) {
          REQUIRE(std::get<0>(arr[i][j]) == "abcdef");
          REQUIRE(std::get<1>(arr[i][j]) == 21);
        }
      }
    }

    SECTION("SimpleContract wrong caller (coverage)") {
      TestAccount acc = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testSimpleContractWrongCaller", {acc});
      Address simpleContract = sdk.deployContract<SimpleContract>(
        std::string("TestName"), uint256_t(19283187581),
        std::make_tuple(std::string("TupleName"), uint256_t(987654321))
      );

      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setName, std::string("aaa")));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNumber, uint256_t(123)));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setTuple, std::make_tuple(std::string("bbb"), uint256_t(456))));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNames, {std::string("ccc"), std::string("ddd")}));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNumbers, {uint256_t(789), uint256_t(987)}));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNamesAndNumbers,
        {std::string("eee"), std::string("fff")}, {uint256_t(654), uint256_t(321)}
      ));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNamesAndNumbersInTuple, {
        std::make_tuple(std::string("gggg"), uint256_t(1234)), std::make_tuple(std::string("hhhh"), uint256_t(5678))
      }));
      REQUIRE_THROWS(sdk.callFunction(simpleContract, acc, &SimpleContract::setNamesAndNumbersInArrayOfArrays, {
        {std::make_tuple(std::string("hhhh"), uint256_t(9999)), std::make_tuple(std::string("iiii"), uint256_t(1111))},
        {std::make_tuple(std::string("jjjj"), uint256_t(1000)), std::make_tuple(std::string("kkkk"), uint256_t(9000))}
      }));
    }
  }
}

TEST_CASE("ABI budget fixture counter diagnostics", "[abi-budget-metrics]") {
  SECTION("fixture-1440") {
    const Bytes encoded = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000000000002e0"
                                       "000000000000000000000000000000000000000000000000000000004d62c5dc"
                                       "0000000000000000000000000000000000000000000000000000000000000320"
                                       "0000000000000000000000000000000000000000000000000000000000000002"
                                       "0000000000000000000000000000000000000000000000000000000000000040"
                                       "0000000000000000000000000000000000000000000000000000000000000140"
                                       "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000037e5d62cd03"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "000000000000000000000000000000000000000000000000000004b83eb5817b"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207635210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000000000000002"
                                       "0000000000000000000000000000000000000000000000000000000000000040"
                                       "0000000000000000000000000000000000000000000000000000000000000140"
                                       "000000000000000000000000000000000000000000000000000049e26567d9a3"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "00000000000000000000000000000000000000000000000000000012ec4c9a30"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                       "0000000000000000000000000000000000000000000000000000037e5d62cd03"
                                       "0000000000000000000000000000000000000000000000000000000000000080"
                                       "000000000000000000000000000000000000000000000000000004b83eb5817b"
                                       "00000000000000000000000000000000000000000000000000000000000000c0"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                       "000000000000000000000000000000000000000000000000000000000000000f"
                                       "48656c6c6f20576f726c64207634210000000000000000000000000000000000");
    using Item = std::tuple<std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>, std::string, uint256_t, std::vector<std::tuple<uint256_t, std::string, uint256_t, std::string>>>;
    ABI::Decoder::DecodeContext context(encoded.size());
    std::tuple<Item> decoded;
    uint64_t cursor = 0;
    ABI::Decoder::decodeTupleHelper<0, Item>(encoded, cursor, decoded, context);
    INFO("ABI_METRIC label=fixture-1440 root=" << encoded.size() << " visits=" << context.visits << " logicalBytes=" << context.logicalBytes << " work=" << context.work << " peakDepth=" << context.peakDepth << " visitLimit=" << context.visitLimit << " byteLimit=" << context.byteLimit << " workLimit=" << context.workLimit);
    CHECK(context.visits == 0); // Deliberate diagnostic failure exposes measured counters.
  }
  SECTION("fixture-6272") {
    const Bytes encoded = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "0000000000000000000000000000000000000000000000000000000000000c40"
                                    "0000000000000000000000000000000000000000000000000000000000000c80"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000600"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "00000000000000000000000000000000000000000000000000000000000002e0"
                                    "000000000000000000000000000000000000000000000000000000004d62c5dc"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "000000000000000000000000000000000000000000000000000000011011b5fd"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000002509166"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000011011ba36"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000011016d484"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633342100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "0000000000000000000000000000000000000000000000000000000013f61ed8"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000020eca5e"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000321cb90"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000035c4649"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207634210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "00000000000000000000000000000000000000000000000000000000000002e0"
                                    "00000000000000000000000000000000000000000000000000000000024c9cef"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000000000049ab62fb"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000000455bbf1"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207637210000000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207638210000000000000000000000000000000000"
                                    "00000000000000000000000000000000000000000000000000000000155200a4"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000000000096109b"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "000000000000000000000000000000000000000000000000000000000000000f"
                                    "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631302100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "00000000000000000000000000000000000000000000000000000339d188cffe"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000024a2037"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000099c5bdcc"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "00000000000000000000000000000000000000000000000000000000021d86fb"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631342100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000000000000d"
                                    "6262626262626262626262626200000000000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000600"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "00000000000000000000000000000000000000000000000000000001104376fb"
                                    "0000000000000000000000000000000000000000000000000000000000000360"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "0000000000000000000000000000000000000000000000000000298b76fc8c04"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000000010e7ad169"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631352100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631362100000000000000000000000000000000"
                                    "00000000000000000000000000000000000000000000000000000000000c0c3c"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000000000361eb7b"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631372100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631382100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000000000000084a0d"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000036aa35f31bc"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207631392100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632302100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000e5e11e9267"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000005f177be8e64"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632322100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000000000000320"
                                    "000000000000000000000000000000000000000000000000000000000053359c"
                                    "0000000000000000000000000000000000000000000000000000000000000360"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000160"
                                    "000000000000000000000000000000000000000000000000000043d1af405ba5"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000002016e5a4d17a5"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632332100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632342100000000000000000000000000000000"
                                    "000000000000000000000000000000000000000000000000000000396725fc52"
                                    "0000000000000000000000000000000000000000000000000000000000000060"
                                    "00000000000000000000000000000000000000000000000000000000000000e0"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "000000000000000000000000000000000000000000000000000051bb61e4e478"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632352100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632362100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633312100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000002"
                                    "0000000000000000000000000000000000000000000000000000000000000040"
                                    "0000000000000000000000000000000000000000000000000000000000000140"
                                    "0000000000000000000000000000000000000000000000000002ce4915b71fee"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "0000000000000000000000000000000000000000000000000000c320e0d726e7"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632372100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632382100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000003319b32675595"
                                    "0000000000000000000000000000000000000000000000000000000000000080"
                                    "000000000000000000000000000000000000000000000000000002ecb56662e1"
                                    "00000000000000000000000000000000000000000000000000000000000000c0"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207632392100000000000000000000000000000000"
                                    "0000000000000000000000000000000000000000000000000000000000000010"
                                    "48656c6c6f20576f726c64207633302100000000000000000000000000000000");
    using Item = std::tuple<
                                         std::vector<
                                           std::tuple<
                                             std::vector<
                                               std::tuple<uint256_t, std::string, uint256_t, std::string>
                                             >,
                                             std::string,
                                             uint256_t,
                                             std::vector<
                                               std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                             >
                                           >
                                         >,
                                         std::string,
                                         std::vector<
                                           std::tuple<
                                             std::vector<
                                               std::tuple<uint256_t, std::tuple<std::string, uint256_t>, std::string>
                                             >,
                                             std::string,
                                             uint256_t,
                                             std::vector<
                                               std::tuple<uint256_t, std::string, uint256_t, std::string>
                                             >
                                           >
                                         >
                                        >;
    ABI::Decoder::DecodeContext context(encoded.size());
    std::tuple<Item> decoded;
    uint64_t cursor = 0;
    ABI::Decoder::decodeTupleHelper<0, Item>(encoded, cursor, decoded, context);
    INFO("ABI_METRIC label=fixture-6272 root=" << encoded.size() << " visits=" << context.visits << " logicalBytes=" << context.logicalBytes << " work=" << context.work << " peakDepth=" << context.peakDepth << " visitLimit=" << context.visitLimit << " byteLimit=" << context.byteLimit << " workLimit=" << context.workLimit);
    CHECK(context.visits == 0); // Deliberate diagnostic failure exposes measured counters.
  }
  SECTION("fixture-1120-nested") {
    const Bytes encoded = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000000000000001a0"
                                     "0000000000000000000000000000000000000000000000001118e61e9ca26003"
                                     "00000000000000000000000000000000000000000000000000000000000001e0"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000d17a5eb60"
                                     "000000000000000000000000000000000000000000000000000000b019b66262"
                                     "000000000000000000000000000000000000000000000000000000af2b45b47c"
                                     "0000000000000000000000000000000000000000000000000000051d4fe13f6b"
                                     "00000000000000000000000000000000000000000000000000000000048cef94"
                                     "0000000000000000000000000000000000000000000000000000009636cac286"
                                     "000000000000000000000000000000000000000000000000000006f5f55cb10e"
                                     "00000000000000000000000000000000000000000000000000000083762d8c7f"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207639210000000000000000000000000000000000"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000000000040"
                                     "0000000000000000000000000000000000000000000000000000000000000140"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "00000000000000000000000000000000000000000000000000001dffbac9c68b"
                                     "00000000000000000000000000000000000000000000000000004b7964a5f333"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207631210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207632210000000000000000000000000000000000"
                                     "0000000000000000000000000000000000000000000000000000000000000080"
                                     "0000000000000000000000000000000000000000000000000000b00cba5e323a"
                                     "00000000000000000000000000000000000000000000000000000001335d3307"
                                     "00000000000000000000000000000000000000000000000000000000000000c0"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207633210000000000000000000000000000000000"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "48656c6c6f20576f726c64207634210000000000000000000000000000000000");
    using Item = std::tuple<
                                         std::vector<
                                           std::tuple<uint256_t, uint256_t, uint256_t, uint256_t>
                                         >,
                                         std::string,
                                         uint256_t,
                                         std::vector<
                                           std::tuple<std::string, std::tuple<uint256_t, uint256_t>, std::string>
                                         >
                                        >;
    ABI::Decoder::DecodeContext context(encoded.size());
    std::tuple<Item> decoded;
    uint64_t cursor = 0;
    ABI::Decoder::decodeTupleHelper<0, Item>(encoded, cursor, decoded, context);
    INFO("ABI_METRIC label=fixture-1120-nested root=" << encoded.size() << " visits=" << context.visits << " logicalBytes=" << context.logicalBytes << " work=" << context.work << " peakDepth=" << context.peakDepth << " visitLimit=" << context.visitLimit << " byteLimit=" << context.byteLimit << " workLimit=" << context.workLimit);
    CHECK(context.visits == 0); // Deliberate diagnostic failure exposes measured counters.
  }
  SECTION("fixture-1120-grid") {
    const Bytes encoded = Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000020"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000060"
                                     "00000000000000000000000000000000000000000000000000000000000001a0"
                                     "00000000000000000000000000000000000000000000000000000000000002e0"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000001"
                                     "0000000000000000000000000000000000000000000000000000000000000002"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000004"
                                     "0000000000000000000000000000000000000000000000000000000000000005"
                                     "0000000000000000000000000000000000000000000000000000000000000006"
                                     "0000000000000000000000000000000000000000000000000000000000000007"
                                     "0000000000000000000000000000000000000000000000000000000000000008"
                                     "0000000000000000000000000000000000000000000000000000000000000009"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "000000000000000000000000000000000000000000000000000000000000000a"
                                     "000000000000000000000000000000000000000000000000000000000000000b"
                                     "000000000000000000000000000000000000000000000000000000000000000c"
                                     "000000000000000000000000000000000000000000000000000000000000000d"
                                     "000000000000000000000000000000000000000000000000000000000000000e"
                                     "000000000000000000000000000000000000000000000000000000000000000f"
                                     "0000000000000000000000000000000000000000000000000000000000000010"
                                     "0000000000000000000000000000000000000000000000000000000000000011"
                                     "0000000000000000000000000000000000000000000000000000000000000012"
                                     "0000000000000000000000000000000000000000000000000000000000000003"
                                     "0000000000000000000000000000000000000000000000000000000000000013"
                                     "0000000000000000000000000000000000000000000000000000000000000014"
                                     "0000000000000000000000000000000000000000000000000000000000000015"
                                     "0000000000000000000000000000000000000000000000000000000000000016"
                                     "0000000000000000000000000000000000000000000000000000000000000017"
                                     "0000000000000000000000000000000000000000000000000000000000000018"
                                     "0000000000000000000000000000000000000000000000000000000000000019"
                                     "000000000000000000000000000000000000000000000000000000000000001a"
                                     "000000000000000000000000000000000000000000000000000000000000001b");
    using Item = std::vector<std::vector<std::tuple<uint256_t,uint256_t,uint256_t>>>;
    ABI::Decoder::DecodeContext context(encoded.size());
    std::tuple<Item> decoded;
    uint64_t cursor = 0;
    ABI::Decoder::decodeTupleHelper<0, Item>(encoded, cursor, decoded, context);
    INFO("ABI_METRIC label=fixture-1120-grid root=" << encoded.size() << " visits=" << context.visits << " logicalBytes=" << context.logicalBytes << " work=" << context.work << " peakDepth=" << context.peakDepth << " visitLimit=" << context.visitLimit << " byteLimit=" << context.byteLimit << " workLimit=" << context.workLimit);
    CHECK(context.visits == 0); // Deliberate diagnostic failure exposes measured counters.
  }
}
