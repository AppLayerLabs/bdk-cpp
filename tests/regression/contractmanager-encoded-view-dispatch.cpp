/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractfactory.h"
#include "contract/contracthost.h"
#include "contract/contractmanager.h"
#include "contract/encodedmessages.h"
#include "contract/templates/simplecontract.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "evmone/evmone.h"
#include "utils/ecdsa.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using ContractListEntry = std::tuple<std::string, Address>;

// Explicit full-width 20-byte comparator. Deliberately an index loop rather
// than std::lexicographical_compare so the expected enumeration order does not
// mirror the production sort implementation.
bool addressLessExplicit(const Address& lhs, const Address& rhs) {
  for (std::size_t i = 0; i < 20; ++i) {
    const uint8_t left = lhs[i];
    const uint8_t right = rhs[i];
    if (left != right) return left < right;
  }
  return false;
}

Address rawAddress(uint8_t prefix, uint8_t last) {
  Bytes raw(20, 0);
  raw[0] = prefix;
  raw[19] = last;
  return Address(raw);
}

Bytes selectorCalldata(uint32_t selector, const Bytes& args = {}) {
  Bytes input{
    static_cast<uint8_t>((selector >> 24) & 0xFF),
    static_cast<uint8_t>((selector >> 16) & 0xFF),
    static_cast<uint8_t>((selector >> 8) & 0xFF),
    static_cast<uint8_t>(selector & 0xFF)
  };
  input.insert(input.end(), args.begin(), args.end());
  return input;
}

std::vector<ContractListEntry> decodeList(const Bytes& output) {
  return std::get<0>(ABI::Decoder::decodeData<std::vector<ContractListEntry>>(output));
}

// Minimal CPP contract used only to populate the manager enumeration with
// known names, addresses and creators.
class ViewListProbe final : public BaseContract {
 public:
  ViewListProbe(
    const std::string& name, const Address& address,
    const Address& creator, uint64_t chainId
  ) : BaseContract(name, address, creator, chainId) {}
};

// EVM forwarder: copies the full calldata to memory, performs a STATICCALL or a
// zero-value CALL to the manager, and returns the manager returndata. A failed
// inner call makes this frame revert as well.
Bytes managerForwarder(const Address& target, bool staticCall) {
  Bytes code;
  // CALLDATACOPY(destOffset=0, offset=0, size=CALLDATASIZE).
  code.insert(code.end(), {0x36, 0x60, 0x00, 0x60, 0x00, 0x37});
  // retSize=0, retOffset=0, argsSize=CALLDATASIZE, argsOffset=0.
  code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0x36, 0x60, 0x00});
  if (!staticCall) code.insert(code.end(), {0x60, 0x00}); // value=0
  code.push_back(0x73); // PUSH20 target
  code.insert(code.end(), target.begin(), target.end());
  code.push_back(0x5a); // GAS
  code.push_back(staticCall ? 0xfa : 0xf1);
  code.push_back(0x15); // ISZERO of the success flag
  code.push_back(0x60); // PUSH1 <failure jumpdest>
  const std::size_t jumpDestOperand = code.size();
  code.push_back(0x00);
  code.push_back(0x57); // JUMPI
  // Success: RETURNDATACOPY(0, 0, RETURNDATASIZE); RETURN(0, RETURNDATASIZE).
  code.insert(code.end(), {0x3d, 0x60, 0x00, 0x60, 0x00, 0x3e});
  code.insert(code.end(), {0x3d, 0x60, 0x00, 0xf3});
  const std::size_t jumpDest = code.size();
  code.push_back(0x5b); // JUMPDEST
  code.insert(code.end(), {0x60, 0x00, 0x60, 0x00, 0xfd}); // REVERT(0, 0)
  code[jumpDestOperand] = static_cast<uint8_t>(jumpDest);
  return code;
}

// Blockchain construction provides Storage without start(), so this fixture
// executes the real ContractHost path without launching Comet or ABCI.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

struct Outcome {
  bool succeeded = false;
  Bytes output;
};

class ManagerViewFixture {
 public:
  explicit ManagerViewFixture(const std::string& root)
    : options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, "contractmanager-encoded-view-dispatch"),
      vm(evmc_create_evmone(), evmc_destroy) {
    REQUIRE(vm != nullptr);
    managerAddress = ProtocolContractAddresses.at("ContractManager");
    owner = options.getChainOwner();
    sender = rawAddress(0x55, 0x01);
    accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
    addCppAccount(managerAddress);
    contracts.emplace(
      managerAddress,
      std::make_unique<ContractManager>(contracts, createContractFuncs, options));
    manager = dynamic_cast<ContractManager*>(contracts.at(managerAddress).get());
    REQUIRE(manager != nullptr);
    SimpleContract::registerContract();
    ContractFactory::addAllContractFuncs<std::tuple<SimpleContract>>(createContractFuncs);
  }

  void addCppAccount(const Address& address) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(address, std::move(account));
  }

  void addProbe(const Address& address, const std::string& name, const Address& creator) {
    addCppAccount(address);
    contracts.emplace(
      address,
      std::make_unique<ViewListProbe>(name, address, creator, options.getChainID()));
  }

  void addEvmContract(const Address& address, const Bytes& code) {
    auto shared = std::make_shared<Bytes>(code);
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->code = shared;
    account->codeHash = Utils::sha3(*shared);
    accounts.emplace(address, std::move(account));
    evmContracts.emplace(Utils::sha3(*shared), std::move(shared));
  }

  Outcome call(
    const Address& from, const Address& target, const uint256_t& value,
    const Bytes& input, bool staticCall = false
  ) {
    ExecutionContext context = ExecutionContext::Builder()
      .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
      .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
      .blockCoinbase(Address{}).txOrigin(from).blockHash(Hash{}).txHash(Hash{})
      .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();
    Gas gas(3'000'000);
    Outcome result;
    {
      ContractHost host(vm.get(), chain.storage(), Hash{}, context);
      try {
        if (staticCall) {
          EncodedStaticCallMessage msg(from, target, gas, View<Bytes>(input));
          result.output = host.execute(msg);
        } else {
          EncodedCallMessage msg(from, target, gas, value, View<Bytes>(input));
          result.output = host.execute(msg);
        }
        result.succeeded = true;
      } catch (const std::exception&) {
        // ContractHost rolls the failed frame back; report the failure.
      }
    }
    return result;
  }

  // Creation calldata uses the selector the factory itself registered for
  // SimpleContract, then the ABI encoding of that contract's constructor
  // arguments. The selector is not derived from the manager dispatch logic
  // under test.
  Bytes creationCalldata() const {
    REQUIRE(createContractFuncs.size() == 1);
    const Functor functor = createContractFuncs.begin()->first;
    return selectorCalldata(
      functor.value,
      ABI::Encoder::encodeData<std::string, uint256_t, std::tuple<std::string, uint256_t>>(
        std::string("created"), uint256_t(5),
        std::make_tuple(std::string("inner"), uint256_t(9))));
  }

  const Options options;
  OfflineChain chain;
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  CreateContractFuncsType createContractFuncs;
  ContractManager* manager = nullptr;
  Address managerAddress;
  Address owner;
  Address sender;
};

} // namespace

TEST_CASE(
  "ContractManager advertised views dispatch through encoded calls",
  "[contractmanager-encoded-view-dispatch][abi-consumer-activation]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("contractManagerEncodedViewDispatch");
  ManagerViewFixture fixture(root);

  const Address creatorA = rawAddress(0xA1, 0x11);
  const Address creatorB = rawAddress(0xB2, 0x22);
  const Address creatorNone = rawAddress(0xC3, 0x33);
  // Insertion order is deliberately descending by raw address.
  const Address probeA = rawAddress(0x10, 0x02);
  const Address probeB = rawAddress(0x10, 0x01);
  fixture.addProbe(probeA, "ProbeA", creatorA);
  fixture.addProbe(probeB, "ProbeB", creatorB);

  const Bytes allData = selectorCalldata(0xaa9a068f);
  const Bytes creatorAData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(creatorA));
  const Bytes creatorBData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(creatorB));
  const Bytes ownerData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(fixture.owner));
  const Bytes noneData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(creatorNone));

  // Expected enumeration derived independently from the known membership and
  // the explicit full-width comparator.
  std::vector<ContractListEntry> expectedAll{
    {"ContractManager", fixture.managerAddress},
    {"ProbeA", probeA},
    {"ProbeB", probeB}
  };
  std::sort(expectedAll.begin(), expectedAll.end(),
    [](const ContractListEntry& lhs, const ContractListEntry& rhs) {
      return addressLessExplicit(std::get<1>(lhs), std::get<1>(rhs));
    });
  const std::vector<ContractListEntry> expectedCreatorA{{"ProbeA", probeA}};
  const std::vector<ContractListEntry> expectedCreatorB{{"ProbeB", probeB}};
  const std::vector<ContractListEntry> expectedOwner{{"ContractManager", fixture.managerAddress}};
  // Negative control: the reverse of the expected order must not compare equal.
  std::vector<ContractListEntry> reversedExpected = expectedAll;
  std::reverse(reversedExpected.begin(), reversedExpected.end());
  CHECK_FALSE(reversedExpected == expectedAll);

  const uint256_t senderBefore = fixture.accounts.at(fixture.sender)->balance;
  const uint256_t managerBefore = fixture.accounts.at(fixture.managerAddress)->balance;
  const std::size_t contractsBefore = fixture.contracts.size();
  const std::size_t eventsBefore =
    fixture.chain.storage().events().getEvents({}, 1000).size();

  // Direct encoded view calls (the manager's evmEthCall entry point).
  const Outcome directAll =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), allData);
  REQUIRE(directAll.succeeded);
  CHECK(decodeList(directAll.output) == expectedAll);

  const Outcome directCreatorA =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), creatorAData);
  REQUIRE(directCreatorA.succeeded);
  CHECK(decodeList(directCreatorA.output) == expectedCreatorA);

  const Outcome directCreatorB =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), creatorBData);
  REQUIRE(directCreatorB.succeeded);
  CHECK(decodeList(directCreatorB.output) == expectedCreatorB);

  const Outcome directOwner =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), ownerData);
  REQUIRE(directOwner.succeeded);
  CHECK(decodeList(directOwner.output) == expectedOwner);

  const Outcome directNone =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), noneData);
  REQUIRE(directNone.succeeded);
  CHECK(decodeList(directNone.output).empty());

  // Views are exact read-only operations: no balance, contract set or event
  // change survives any of the successful view calls above.
  CHECK(fixture.accounts.at(fixture.sender)->balance == senderBefore);
  CHECK(fixture.accounts.at(fixture.managerAddress)->balance == managerBefore);
  CHECK(fixture.contracts.size() == contractsBefore);
  CHECK(fixture.chain.storage().events().getEvents({}, 1000).size() == eventsBefore);

  // Unknown, truncated and malformed calldata must be rejected, not routed.
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    selectorCalldata(0xdeadbeef)).succeeded);
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    Bytes{0xaa, 0x9a}).succeeded);
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    Bytes{0xaa, 0x9a, 0x06}).succeeded);
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    selectorCalldata(0xaa9a068f, Bytes(32, 0))).succeeded);
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    selectorCalldata(0x73474f5a)).succeeded);
  CHECK_FALSE(fixture.call(
    fixture.sender, fixture.managerAddress, uint256_t(0),
    selectorCalldata(0x73474f5a, Bytes(31, 0))).succeeded);

  // EVM STATICCALL and ordinary zero-value CALL forward the full calldata to
  // the manager and return the same bytes as the direct encoded call.
  const Address staticWrapper = rawAddress(0x60, 0x01);
  const Address callWrapper = rawAddress(0x60, 0x02);
  fixture.addEvmContract(staticWrapper, managerForwarder(fixture.managerAddress, true));
  fixture.addEvmContract(callWrapper, managerForwarder(fixture.managerAddress, false));

  const Outcome viaStatic =
    fixture.call(fixture.sender, staticWrapper, uint256_t(0), allData);
  REQUIRE(viaStatic.succeeded);
  CHECK(viaStatic.output == directAll.output);

  const Outcome viaCall =
    fixture.call(fixture.sender, callWrapper, uint256_t(0), allData);
  REQUIRE(viaCall.succeeded);
  CHECK(viaCall.output == directAll.output);

  const Outcome viaStaticCreator =
    fixture.call(fixture.sender, staticWrapper, uint256_t(0), creatorAData);
  REQUIRE(viaStaticCreator.succeeded);
  CHECK(viaStaticCreator.output == directCreatorA.output);

  // A nonzero-value ordinary CALL to an advertised view must be rejected
  // before the transfer survives: both the sender and the manager keep their
  // balances and no contract is created.
  const uint256_t value(7);
  const uint256_t senderBeforeValue = fixture.accounts.at(fixture.sender)->balance;
  const uint256_t managerBeforeValue = fixture.accounts.at(fixture.managerAddress)->balance;
  for (const Bytes& data : {allData, creatorAData}) {
    const Outcome rejected =
      fixture.call(fixture.sender, fixture.managerAddress, value, data);
    CHECK_FALSE(rejected.succeeded);
    CHECK(fixture.accounts.at(fixture.sender)->balance == senderBeforeValue);
    CHECK(fixture.accounts.at(fixture.managerAddress)->balance == managerBeforeValue);
    CHECK(fixture.contracts.size() == contractsBefore);
  }

  // Creation selectors keep their creation-only behavior: a static creation
  // attempt is denied and a non-static one succeeds.
  const Bytes createData = fixture.creationCalldata();
  const std::size_t beforeCreate = fixture.contracts.size();
  const Outcome staticCreate =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), createData, true);
  CHECK_FALSE(staticCreate.succeeded);
  CHECK(fixture.contracts.size() == beforeCreate);

  const Outcome created =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), createData);
  REQUIRE(created.succeeded);
  REQUIRE(fixture.contracts.size() == beforeCreate + 1);

  // The freshly created contract is visible through the encoded view dispatch.
  const Outcome afterCreate =
    fixture.call(fixture.sender, fixture.managerAddress, uint256_t(0), allData);
  REQUIRE(afterCreate.succeeded);
  const std::vector<ContractListEntry> afterList = decodeList(afterCreate.output);
  REQUIRE(afterList.size() == expectedAll.size() + 1);
  for (const ContractListEntry& entry : expectedAll) {
    CHECK(std::count(afterList.begin(), afterList.end(), entry) == 1);
  }
  Address newAddress = Address();
  std::size_t newCount = 0;
  for (const ContractListEntry& entry : afterList) {
    if (std::find(expectedAll.begin(), expectedAll.end(), entry) == expectedAll.end()) {
      newAddress = std::get<1>(entry);
      ++newCount;
    }
  }
  CHECK(newCount == 1);
  CHECK(fixture.contracts.count(newAddress) == 1);
  if (fixture.contracts.count(newAddress) == 1) {
    CHECK(fixture.contracts.at(newAddress)->getContractCreator() == fixture.sender);
  }
}

// Independent EVM-route oracle. Kept in its own TEST_CASE so the pre-fix
// failure of the STATICCALL path is observed even when the direct encoded path
// aborts earlier in a different case. The expected membership is derived here
// from the known fixture inputs, not from any manager output.
TEST_CASE(
  "ContractManager advertised views dispatch through EVM STATICCALL",
  "[contractmanager-encoded-view-dispatch][abi-consumer-activation]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("contractManagerEncodedViewDispatchStatic");
  ManagerViewFixture fixture(root);

  const Address creatorA = rawAddress(0xA1, 0x11);
  const Address creatorB = rawAddress(0xB2, 0x22);
  const Address probeA = rawAddress(0x10, 0x02);
  const Address probeB = rawAddress(0x10, 0x01);
  fixture.addProbe(probeA, "ProbeA", creatorA);
  fixture.addProbe(probeB, "ProbeB", creatorB);

  const Bytes allData = selectorCalldata(0xaa9a068f);
  const Bytes creatorBData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(creatorB));

  std::vector<ContractListEntry> expectedAll{
    {"ContractManager", fixture.managerAddress},
    {"ProbeA", probeA},
    {"ProbeB", probeB}
  };
  std::sort(expectedAll.begin(), expectedAll.end(),
    [](const ContractListEntry& lhs, const ContractListEntry& rhs) {
      return addressLessExplicit(std::get<1>(lhs), std::get<1>(rhs));
    });
  const std::vector<ContractListEntry> expectedCreatorB{{"ProbeB", probeB}};

  const uint256_t managerBefore = fixture.accounts.at(fixture.managerAddress)->balance;
  const std::size_t contractsBefore = fixture.contracts.size();

  const Address staticWrapper = rawAddress(0x60, 0x01);
  fixture.addEvmContract(staticWrapper, managerForwarder(fixture.managerAddress, true));

  // Baseline fails here: the manager has no encoded view dispatch, so the inner
  // STATICCALL reverts and the wrapper reverts. The fix returns the encoded
  // list, decoded independently below.
  const Outcome viaStatic =
    fixture.call(fixture.sender, staticWrapper, uint256_t(0), allData);
  REQUIRE(viaStatic.succeeded);
  CHECK(decodeList(viaStatic.output) == expectedAll);

  const Outcome viaStaticCreator =
    fixture.call(fixture.sender, staticWrapper, uint256_t(0), creatorBData);
  REQUIRE(viaStaticCreator.succeeded);
  CHECK(decodeList(viaStaticCreator.output) == expectedCreatorB);

  // The STATICCALL view route is read-only and leaves no surviving change.
  CHECK(fixture.accounts.at(fixture.managerAddress)->balance == managerBefore);
  CHECK(fixture.contracts.size() == contractsBefore);
}

// Independent RPC-route oracle: Blockchain::eth_call -> State::ethCall ->
// ContractHost -> ContractManager::evmEthCall. Chain initialization publishes
// a simulation context and installs both protocol contracts with the chain
// owner as creator, without starting CometBFT or HTTP.
TEST_CASE(
  "ContractManager advertised views dispatch through RPC eth_call",
  "[contractmanager-encoded-view-dispatch]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("contractManagerEncodedViewDispatchRpc");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain blockchain(options, root);
  const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
  blockchain.state().initChain(0, 1'700'000'000ULL, {{validator, 10}});

  const Address managerAddress = ProtocolContractAddresses.at("ContractManager");
  const Address owner = options.getChainOwner();
  const Address unknownCreator = rawAddress(0xC3, 0x33);

  const std::vector<ContractListEntry> expectedAll{
    {"ContractManager", managerAddress},
    {"SystemContract", ProtocolContractAddresses.at("SystemContract")},
  };

  const Bytes allData = selectorCalldata(0xaa9a068f);
  const Bytes ownerData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(owner));
  const Bytes unknownData = selectorCalldata(0x73474f5a, ABI::Encoder::encodeData(unknownCreator));

  const auto rpcCall = [&](const Bytes& data) {
    json tx;
    tx["from"] = Hex::fromBytes(Bytes(managerAddress.asBytes()), true).get();
    tx["to"] = Hex::fromBytes(Bytes(managerAddress.asBytes()), true).get();
    tx["data"] = Hex::fromBytes(data, true).get();
    json request;
    request["method"] = "eth_call";
    request["params"] = json::array({tx, "latest"});
    return blockchain.eth_call(request);
  };

  const uint256_t managerBefore = blockchain.state().getNativeBalance(managerAddress);

  // Baseline fails here: the manager has no encoded view dispatch, so
  // State::ethCall raises VMExecutionError instead of returning the list.
  // GasField binds a Gas&, so the messages must reference a named lvalue.
  Gas rpcGas(10'000'000);
  EncodedStaticCallMessage allMsg(
    managerAddress, managerAddress, rpcGas, View<Bytes>(allData));
  Bytes directAll;
  REQUIRE_NOTHROW(directAll = blockchain.state().ethCall(allMsg));
  CHECK(decodeList(directAll) == expectedAll);

  json rpcAll;
  REQUIRE_NOTHROW(rpcAll = rpcCall(allData));
  CHECK(rpcAll.get<std::string>() == Hex::fromBytes(directAll, true).get());

  EncodedStaticCallMessage ownerMsg(
    managerAddress, managerAddress, rpcGas, View<Bytes>(ownerData));
  Bytes directOwner;
  REQUIRE_NOTHROW(directOwner = blockchain.state().ethCall(ownerMsg));
  CHECK(decodeList(directOwner) == expectedAll);

  json rpcOwner;
  REQUIRE_NOTHROW(rpcOwner = rpcCall(ownerData));
  CHECK(rpcOwner.get<std::string>() == Hex::fromBytes(directOwner, true).get());

  EncodedStaticCallMessage unknownMsg(
    managerAddress, managerAddress, rpcGas, View<Bytes>(unknownData));
  Bytes directUnknown;
  REQUIRE_NOTHROW(directUnknown = blockchain.state().ethCall(unknownMsg));
  CHECK(decodeList(directUnknown).empty());

  json rpcUnknown;
  REQUIRE_NOTHROW(rpcUnknown = rpcCall(unknownData));
  CHECK(rpcUnknown.get<std::string>() == Hex::fromBytes(directUnknown, true).get());

  // Unknown selectors stay rejected through the same RPC route.
  CHECK_THROWS(rpcCall(selectorCalldata(0xdeadbeef)));

  // The RPC simulation leaves the manager balance untouched.
  CHECK(blockchain.state().getNativeBalance(managerAddress) == managerBefore);
}
