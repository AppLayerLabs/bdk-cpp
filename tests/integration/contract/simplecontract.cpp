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
  class ArrayDispatchProbe final : public DynamicContract {
  public:
    using Strings = std::array<std::string, 2>;
    unsigned calls = 0;
    ArrayDispatchProbe(const Address& address, const Address& creator)
      : DynamicContract("ArrayDispatchProbe", address, creator, uint64_t(8080)) {
      registerContractFunctions();
    }
    Strings echo(const Strings& value) { ++calls; return value; }
    Strings first(const Strings& value, const std::string&) { ++calls; return value; }
    Strings middle(const std::string&, const Strings& value, const std::string&) { ++calls; return value; }
    Strings last(const std::string&, const Strings& value) { ++calls; return value; }
  private:
    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("echo", &ArrayDispatchProbe::echo, FunctionTypes::NonPayable, this),
        std::make_tuple("first", &ArrayDispatchProbe::first, FunctionTypes::NonPayable, this),
        std::make_tuple("middle", &ArrayDispatchProbe::middle, FunctionTypes::NonPayable, this),
        std::make_tuple("last", &ArrayDispatchProbe::last, FunctionTypes::NonPayable, this));
    }
  };

  TEST_CASE("Native registered array member rejects ambiguous calldata before invocation", "[integration][contract][abi-array]") {
    struct OfflineChain final : Blockchain {
      using Blockchain::Blockchain;
      Storage& storage() { return storage_; }
    };
    const std::string root = Utils::getTestDumpPath() + "/nativeArrayDispatchOffline";
    std::filesystem::remove_all(root);
    OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "native-array-dispatch-offline");
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
    REQUIRE(vm != nullptr);
    const Address owner = SDKTestSuite::chainOwnerAccount().address;
    const Address address = Address(Hex::toBytes("0x0000000000000000000000000000000000000191"));
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1000000), uint64_t(0)));
    accounts.emplace(address, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.at(address)->contractType = ContractType::CPP;
    auto probe = std::make_unique<ArrayDispatchProbe>(address, owner);
    auto* probePtr = probe.get();
    contracts.emplace(address, std::move(probe));
    const auto dispatch = [&](const Bytes& input) -> std::pair<bool, Bytes> {
      ExecutionContext context = ExecutionContext::Builder()
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
      Gas gas(1'000'000);
      Bytes result;
      bool succeeded = false;
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        try {
          EncodedCallMessage msg(owner, address, gas, uint256_t(0), View<Bytes>(input));
          result = host.execute(msg);
          succeeded = true;
        } catch (const std::exception&) {
          // Failed decode marks this frame for rollback before the member runs.
        }
      }
      return {succeeded, result};
    };
    const auto calldata = [](const auto& selector, const Bytes& args) {
      Bytes input;
      Utils::appendBytes(input, UintConv::uint32ToBytes(selector.value));
      input.insert(input.end(), args.begin(), args.end());
      return input;
    };
    const ArrayDispatchProbe::Strings value{"A", "BC"};
    const Bytes standalone = ABI::Encoder::encodeData(value);
    const auto echo = ABI::FunctorEncoder::encode<ArrayDispatchProbe::Strings>("echo");
    const auto [accepted, returned] = dispatch(calldata(echo, standalone));
    REQUIRE(accepted);
    REQUIRE(probePtr->calls == 1);
    REQUIRE(returned == standalone); // Native return retains the inline seven-word body.

    Bytes badCount = standalone;
    badCount[23] = 1;
    CHECK_FALSE(dispatch(calldata(echo, badCount)).first);
    CHECK(probePtr->calls == 1);
    const auto first = ABI::FunctorEncoder::encode<ArrayDispatchProbe::Strings, std::string>("first");
    const auto middle = ABI::FunctorEncoder::encode<std::string, ArrayDispatchProbe::Strings, std::string>("middle");
    const auto last = ABI::FunctorEncoder::encode<std::string, ArrayDispatchProbe::Strings>("last");
    // Historical encoder wire (before the offset fix): the head counted the
    // seven-word inline array as one word, so each string offset lands inside
    // the array body. The corrected encoder output differs only in these
    // offset words; patch them back to keep the ambiguous calldata.
    const auto historical = [](Bytes encoded, std::initializer_list<std::pair<size_t, uint8_t>> offsets) {
      for (const auto& [index, offset] : offsets) {
        std::fill(encoded.begin() + index * 32, encoded.begin() + index * 32 + 32, uint8_t{0});
        encoded[index * 32 + 31] = offset;
      }
      return encoded;
    };
    CHECK_FALSE(dispatch(calldata(first, historical(ABI::Encoder::encodeData(value, std::string("Z")), {{7, 0x40}}))).first);
    CHECK_FALSE(dispatch(calldata(middle, historical(ABI::Encoder::encodeData(std::string("Q"), value, std::string("Z")), {{0, 0x60}, {8, 0xa0}}))).first);
    CHECK_FALSE(dispatch(calldata(last, historical(ABI::Encoder::encodeData(std::string("Z"), value), {{0, 0x40}}))).first);
    CHECK(probePtr->calls == 1);
  }
  TEST_CASE("Direct encoded native value admission and rollback", "[integration][contract][native-value][abi-budget]") {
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

    // A compact ABI input can name the same string tail repeatedly. Decode
    // must reject the cumulative copy before the native member mutates state.
    const auto appendWord = [](Bytes& bytes, uint64_t value) {
      const Bytes word = ABI::Encoder::encodeUint(uint256_t(value));
      bytes.insert(bytes.end(), word.begin(), word.end());
    };
    Bytes aliasedArgs;
    constexpr uint64_t elementCount = 128;
    constexpr uint64_t stringLength = 512;
    appendWord(aliasedArgs, 32); // Top-level string[] offset.
    appendWord(aliasedArgs, elementCount);
    for (uint64_t i = 0; i < elementCount; ++i)
      appendWord(aliasedArgs, elementCount * 32); // One shared string tail.
    appendWord(aliasedArgs, stringLength);
    aliasedArgs.insert(aliasedArgs.end(), stringLength, 0x41);
    REQUIRE(aliasedArgs.size() == 4704);
    REQUIRE_THROWS_AS(ABI::Decoder::decodeData<std::vector<std::string>>(aliasedArgs), std::length_error);
    const auto namesSelector = ABI::FunctorEncoder::encode<std::vector<std::string>>(
      ContractReflectionInterface::getFunctionName(&SimpleContract::setNames));
    Bytes aliasedCall;
    Utils::appendBytes(aliasedCall, UintConv::uint32ToBytes(namesSelector.value));
    Utils::appendBytes(aliasedCall, aliasedArgs);
    const uint256_t beforeBudgetOwner = accounts.at(owner)->balance;
    const uint256_t beforeBudgetSimple = accounts.at(simple)->balance;
    const std::string beforeBudgetName = simplePtr->getName();
    const size_t beforeBudgetEvents = events();
    CHECK_FALSE(call(simple, 0, aliasedCall));
    CHECK(accounts.at(owner)->balance == beforeBudgetOwner);
    CHECK(accounts.at(simple)->balance == beforeBudgetSimple);
    CHECK(simplePtr->getName() == beforeBudgetName);
    CHECK(events() == beforeBudgetEvents);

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

  class RecursiveHeadProbe final : public DynamicContract {
  public:
    using Inner = std::tuple<uint256_t, uint256_t>;
    using S = std::tuple<Inner, uint256_t>;
    unsigned calls = 0;
    RecursiveHeadProbe(const Address& address, const Address& creator)
      : DynamicContract("RecursiveHeadProbe", address, creator, uint64_t(8080)) {
      registerContractFunctions();
    }
    S roundTrip(const S& value, const Bytes& tail) {
      ++calls;
      this->emitEvent("roundTrip", std::make_tuple(
        EventParam<S, false>(value), EventParam<Bytes, false>(tail)));
      return value;
    }
    void explode(const S& value, const Bytes& tail) {
      ++calls;
      this->emitEvent("explode", std::make_tuple(
        EventParam<S, false>(value), EventParam<Bytes, false>(tail)));
      throw DynamicException("probe rollback");
    }
  private:
    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("roundTrip", &RecursiveHeadProbe::roundTrip, FunctionTypes::NonPayable, this),
        std::make_tuple("explode", &RecursiveHeadProbe::explode, FunctionTypes::NonPayable, this));
    }
  };

  TEST_CASE("Native recursive static tuple head admits canonical calldata and event", "[integration][contract][abi-recursive-head]") {
    struct OfflineChain final : Blockchain {
      using Blockchain::Blockchain;
      Storage& storage() { return storage_; }
    };
    const std::string root = Utils::getTestDumpPath() + "/recursiveHeadOffline";
    std::filesystem::remove_all(root);
    OfflineChain chain(SDKTestSuite::getOptionsForTest(root), "recursive-head-offline");
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
    REQUIRE(vm != nullptr);
    const Address owner = SDKTestSuite::chainOwnerAccount().address;
    const Address address = Address(Hex::toBytes("0x0000000000000000000000000000000000000192"));
    ExecutionContext::Storage slots;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1000000), uint64_t(0)));
    accounts.emplace(address, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
    accounts.at(address)->contractType = ContractType::CPP;
    auto probe = std::make_unique<RecursiveHeadProbe>(address, owner);
    auto* probePtr = probe.get();
    contracts.emplace(address, std::move(probe));
    const auto dispatch = [&](const Bytes& input) -> std::pair<bool, Bytes> {
      ExecutionContext context = ExecutionContext::Builder()
        .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(Hash{})
        .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
      Gas gas(1'000'000);
      Bytes result;
      bool succeeded = false;
      {
        ContractHost host(vm.get(), chain.storage(), Hash{}, context);
        try {
          EncodedCallMessage msg(owner, address, gas, uint256_t(0), View<Bytes>(input));
          result = host.execute(msg);
          succeeded = true;
        } catch (const std::exception&) {
          // Failed decode marks this frame for rollback before the member runs.
        }
      }
      return {succeeded, result};
    };
    const auto calldata = [](const auto& selector, const Bytes& args) {
      Bytes input;
      Utils::appendBytes(input, UintConv::uint32ToBytes(selector.value));
      input.insert(input.end(), args.begin(), args.end());
      return input;
    };
    const auto word = [](uint64_t value) {
      Bytes out(32, 0);
      for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
      return out;
    };
    const auto tailWord = [](uint8_t value) {
      Bytes out(32, 0);
      out[0] = value;
      return out;
    };
    const auto concat = [](std::initializer_list<Bytes> parts) {
      Bytes out;
      for (const Bytes& part : parts) Utils::appendBytes(out, part);
      return out;
    };
    const RecursiveHeadProbe::Inner inner{uint256_t(1), uint256_t(2)};
    const RecursiveHeadProbe::S value{inner, uint256_t(3)};
    const Bytes tail{0x61};
    const Bytes canonicalArgs = concat({
      word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3)),
      word(static_cast<uint64_t>(0x80)), word(static_cast<uint64_t>(1)), tailWord(0x61)});
    const auto selector = ABI::FunctorEncoder::encode<RecursiveHeadProbe::S, Bytes>("roundTrip");
    const Bytes input = calldata(selector, canonicalArgs);

    // A noncanonical offset into the head and a truncated tail both fail before invocation.
    Bytes badOffset = canonicalArgs;
    badOffset[31 + 3 * 32] = 0x60;
    CHECK_FALSE(dispatch(calldata(selector, badOffset)).first);
    CHECK(probePtr->calls == 0);
    Bytes truncated = canonicalArgs;
    // Drop a whole data word: the decoder tolerates trailing padding but not a
    // short dynamic payload.
    truncated.resize(truncated.size() - 32);
    CHECK_FALSE(dispatch(calldata(selector, truncated)).first);
    CHECK(probePtr->calls == 0);

    // Canonical input commits: independent decode of the return and the event body.
    const auto [accepted, returned] = dispatch(input);
    REQUIRE(accepted);
    REQUIRE(probePtr->calls == 1);
    REQUIRE(returned == concat({
      word(static_cast<uint64_t>(1)), word(static_cast<uint64_t>(2)), word(static_cast<uint64_t>(3))}));
    const auto decoded = ABI::Decoder::decodeData<RecursiveHeadProbe::S>(returned);
    REQUIRE(std::get<0>(decoded) == value);
    REQUIRE(chain.storage().events().getEvents({}, 100).size() == 1);
    REQUIRE(chain.storage().events().getEvents({}, 100).back().getData() == canonicalArgs);

    // A body failure rolls the call counter and event frame back.
    const auto explodeSelector = ABI::FunctorEncoder::encode<RecursiveHeadProbe::S, Bytes>("explode");
    CHECK_FALSE(dispatch(calldata(explodeSelector, canonicalArgs)).first);
    // `calls` is a plain member and is not rolled back; the event frame is the
    // rollback oracle here.
    CHECK(probePtr->calls == 2);
    CHECK(chain.storage().events().getEvents({}, 100).size() == 1);
  }

  class EmptyTailEventProbe final : public DynamicContract {
  public:
    EmptyTailEventProbe(const Address& address, const Address& creator)
      : DynamicContract("EmptyTailEventProbe", address, creator, uint64_t(8080)) {
      registerContractFunctions();
    }
    void fire() {
      this->emitEvent("fired", std::make_tuple(EventParam<Bytes, false>(Bytes{})));
    }
  private:
    void registerContractFunctions() override {
      registerMemberFunctions(
        std::make_tuple("fire", &EmptyTailEventProbe::fire, FunctionTypes::NonPayable, this));
    }
  };

  // Normal (non-static, no CometBFT/RPC) contract path plus on-disk event
  // readback. Literal words and literal Keccak preimages are the oracle; the
  // only encoder calls here are the production calls under test. The persisted
  // legacy fixture pins compatibility with already-stored overlong tails.
  TEST_CASE("Empty dynamic tails survive the native contract path and event persistence",
            "[abi-empty-dynamic-padding]") {
    struct OfflineChain final : Blockchain {
      using Blockchain::Blockchain;
      Storage& storage() { return storage_; }
    };
    const std::string root = Utils::getTestDumpPath() + "/emptyDynamicTailOffline";
    std::filesystem::remove_all(root);

    const Address owner = SDKTestSuite::chainOwnerAccount().address;
    const Address simple = Address(Hex::toBytes("0x00000000000000000000000000000000000001a1"));
    const Address probeAddress = Address(Hex::toBytes("0x00000000000000000000000000000000000001a2"));
    const Address legacyAddress = Address(Hex::toBytes("0x00000000000000000000000000000000000001a3"));
    const std::string tupleSignature("tupleChanged((string,uint256))");
    const std::string firedSignature("fired(bytes)");
    SimpleContract::registerContract();

    const auto word = [](uint64_t value) {
      Bytes out(32, 0);
      for (size_t i = 0; i < 8; ++i) out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
      return out;
    };
    const auto concat = [](std::initializer_list<Bytes> parts) {
      Bytes out;
      for (const Bytes& part : parts) Utils::appendBytes(out, part);
      return out;
    };
    const auto calldata = [](const auto& selector, const Bytes& args) {
      Bytes input;
      Utils::appendBytes(input, UintConv::uint32ToBytes(selector.value));
      input.insert(input.end(), args.begin(), args.end());
      return input;
    };

    const Options options = SDKTestSuite::getOptionsForTest(root);
    const Bytes minimalEmptyTail = concat({word(0x20), word(0)});
    const Bytes overlongEmptyTail = concat({word(0x20), word(0), word(0)});
    const Hash tupleTopic0 = Utils::sha3(Utils::create_view_span(tupleSignature));
    const Hash firedTopic0 = Utils::sha3(Utils::create_view_span(firedSignature));
    const Hash minimalTupleTopic1 = Utils::sha3(word(7));
    const Hash overlongTupleTopic1 = Utils::sha3(concat({word(0), word(7)}));

    {
      OfflineChain chain(options, "empty-dynamic-tail-offline");
      std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
      REQUIRE(vm != nullptr);

      ExecutionContext::Storage slots;
      ExecutionContext::Accounts accounts;
      ExecutionContext::Contracts contracts;
      ExecutionContext::EVMContracts evmContracts;
      accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1000000), uint64_t(0)));
      accounts.emplace(simple, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
      accounts.emplace(probeAddress, NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1)));
      accounts.at(simple)->contractType = ContractType::CPP;
      accounts.at(probeAddress)->contractType = ContractType::CPP;
      contracts.emplace(simple, std::make_unique<SimpleContract>(
        std::string(""), uint256_t(0), std::make_tuple(std::string(""), uint256_t(0)),
        simple, owner, uint64_t(8080)));
      contracts.emplace(probeAddress,
        std::make_unique<EmptyTailEventProbe>(probeAddress, owner));

      const auto execute = [&](const Address& target, const Bytes& input) {
        ExecutionContext context = ExecutionContext::Builder()
          .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
          .blockGasLimit(1'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
          .blockCoinbase(Address{}).txOrigin(owner).blockHash(Hash{}).txHash(Hash{})
          .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
        Gas gas(1'000'000);
        Bytes result;
        bool succeeded = false;
        {
          ContractHost host(vm.get(), chain.storage(), Hash{}, context);
          try {
            EncodedCallMessage msg(owner, target, gas, uint256_t(0), View<Bytes>(input));
            result = host.execute(msg);
            succeeded = true;
          } catch (const std::exception&) {
            // Failed decode marks this frame for rollback before the member runs.
          }
        }
        return std::make_pair(succeeded, result);
      };

      // Empty native string return: the getter path must emit offset plus the
      // single zero length word, not the former extra zero data word.
      const Bytes getNameInput = calldata(
        ABI::FunctorEncoder::encode<>(
          ContractReflectionInterface::getFunctionName(&SimpleContract::getName)),
        Bytes{});
      const auto [viewOk, viewRet] = execute(simple, getNameInput);
      REQUIRE(viewOk);
      REQUIRE(viewRet == minimalEmptyTail);

      // setTuple with an empty string member: the indexed composite topic must
      // hash only the remaining uint word.
      const auto setTupleSelector = ABI::FunctorEncoder::encode<
        std::tuple<std::string, uint256_t>>("setTuple");
      REQUIRE(execute(simple, calldata(setTupleSelector,
        ABI::Encoder::encodeData(std::make_tuple(std::string(""), uint256_t(7))))).first);
      {
        EventsDB::Filters filter;
        filter.address = simple;
        const auto events = chain.storage().events().getEvents(filter, 100);
        REQUIRE(events.size() == 1);
        const Event& changed = events.front();
        REQUIRE(changed.getData().empty());
        REQUIRE(changed.getTopics().size() == 2);
        REQUIRE(changed.getTopics()[0] == tupleTopic0);
        REQUIRE(changed.getTopics()[1] == minimalTupleTopic1);
      }

      // Nonindexed empty Bytes event: offset plus one zero length word.
      REQUIRE(execute(probeAddress, calldata(ABI::FunctorEncoder::encode<>("fire"), Bytes{})).first);
      {
        EventsDB::Filters filter;
        filter.address = probeAddress;
        const auto events = chain.storage().events().getEvents(filter, 100);
        REQUIRE(events.size() == 1);
        REQUIRE(events.front().getData() == minimalEmptyTail);
        REQUIRE(events.front().getTopics().size() == 1);
        REQUIRE(events.front().getTopics()[0] == firedTopic0);
      }

      // Historical fixture: an event persisted by the former encoder keeps
      // its overlong body and old composite topic on disk.
      chain.storage().events().putEvent(Event(
        0, Hash{}, 0, Hash{}, 2, legacyAddress, overlongEmptyTail,
        std::vector<Hash>{tupleTopic0, overlongTupleTopic1}, false));
    }

    // Reopen the same store: committed events survive byte-for-byte and the
    // tolerant decoder still reads the historical overlong body as empty.
    OfflineChain reopened(options, "empty-dynamic-tail-offline");
    {
      EventsDB::Filters filter;
      filter.address = simple;
      const auto events = reopened.storage().events().getEvents(filter, 100);
      REQUIRE(events.size() == 1);
      REQUIRE(events.front().getData().empty());
      REQUIRE(events.front().getTopics().size() == 2);
      REQUIRE(events.front().getTopics()[0] == tupleTopic0);
      REQUIRE(events.front().getTopics()[1] == minimalTupleTopic1);
    }
    {
      EventsDB::Filters filter;
      filter.address = probeAddress;
      const auto events = reopened.storage().events().getEvents(filter, 100);
      REQUIRE(events.size() == 1);
      REQUIRE(events.front().getData() == minimalEmptyTail);
    }
    {
      EventsDB::Filters filter;
      filter.address = legacyAddress;
      const auto events = reopened.storage().events().getEvents(filter, 100);
      REQUIRE(events.size() == 1);
      const Event& legacy = events.front();
      REQUIRE(legacy.getData() == overlongEmptyTail);
      REQUIRE(legacy.getTopics().size() == 2);
      REQUIRE(legacy.getTopics()[0] == tupleTopic0);
      REQUIRE(legacy.getTopics()[1] == overlongTupleTopic1);
      REQUIRE(std::get<0>(ABI::Decoder::decodeData<std::string>(legacy.getData())).empty());
      // Rewriting the same value now produces the minimal tail, so a migration
      // can replace the legacy record without changing its decoded meaning.
      REQUIRE(ABI::Encoder::encodeData(std::string()) == minimalEmptyTail);
    }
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
