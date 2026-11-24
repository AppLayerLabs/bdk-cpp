/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/dynamiccontract.h"
#include "contract/contracthost.h"
#include "contract/encodedmessages.h"
#include "contract/packedmessages.h"
#include "contract/templates/erc20wrapper.h"
#include "contract/templates/standards/erc20.h"
#include "core/blockchain.h"
#include "core/state.h"
#include "evmone/evmone.h"

#include "../sdktestsuite.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <tuple>

namespace {

// Blockchain construction provides Storage without start(), so the real
// ContractHost/CppContractExecutor path runs without Comet or ABCI.
struct OfflineChain final : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

// Native contract whose mutable entry point performs a host-dependent
// self-reentrant view call. The parent frame (host, caller, value) must be
// restored after every nested dispatch and after the outer dispatch returns.
class FrameContextProbe final : public DynamicContract {
 public:
  FrameContextProbe(const Address& address, const Address& creator, uint64_t chainId)
    : DynamicContract("FrameContextProbe", address, creator, chainId) {
    registerContractFunctions();
  }

  uint256_t ping() const { return uint256_t(7); }

  uint256_t outer() {
    const uint256_t first =
      this->callContractViewFunction(getContractAddress(), &FrameContextProbe::ping);
    const uint256_t second =
      this->callContractViewFunction(getContractAddress(), &FrameContextProbe::ping);
    return first * uint256_t(100) + second;
  }

  // Host-dependent view that is dispatched with no host bound on this
  // instance. It reaches a live peer parent frame through the real nested
  // dispatch path, twice, so both the inactive frame and the peer frame are
  // observable after the call.
  uint256_t peerTwice() const {
    const uint256_t first =
      this->callContractViewFunction(peer_, &FrameContextProbe::ping);
    const uint256_t second =
      this->callContractViewFunction(peer_, &FrameContextProbe::ping);
    return first * uint256_t(100) + second;
  }

  std::tuple<Address, Address, uint256_t> viewContext() const {
    return {getOrigin(), getCaller(), getBalance(getContractAddress())};
  }

  std::tuple<Address, Address, uint256_t> peerContext() const {
    return this->callContractViewFunction(peer_, &FrameContextProbe::viewContext);
  }

  // Throws while the dispatch frame is active, so the parent frame must be
  // restored on an exceptional exit as well.
  uint256_t boom() {
    throw DynamicException("frame-context probe failure");
  }

  // Simulate an already-active parent frame binding this contract instance.
  void bindHost(ContractHost* host) { host_ = host; }

  void setPeer(const Address& peer) { peer_ = peer; }

 private:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("ping", &FrameContextProbe::ping, FunctionTypes::View, this),
      std::make_tuple("outer", &FrameContextProbe::outer, FunctionTypes::NonPayable, this),
      std::make_tuple("peerTwice", &FrameContextProbe::peerTwice, FunctionTypes::View, this),
      std::make_tuple("viewContext", &FrameContextProbe::viewContext, FunctionTypes::View, this),
      std::make_tuple("peerContext", &FrameContextProbe::peerContext, FunctionTypes::View, this),
      std::make_tuple("boom", &FrameContextProbe::boom, FunctionTypes::NonPayable, this));
  }

  Address peer_{};
};

// ERC20/ERC20Wrapper keep the frame host protected, so these test-local
// subclasses expose the same binding an enclosing native frame performs. This
// keeps the regression free of production API changes while still driving the
// real wrapper/token dispatch paths.
class BindableERC20 final : public ERC20 {
 public:
  // ERC20 inherits DynamicContract virtually, so the most-derived type has to
  // initialize the virtual base itself and forward to the derived-type ERC20
  // constructor (which performs the ERC20 registration).
  BindableERC20(
    const std::string& name, const std::string& symbol, const uint8_t& decimals,
    const uint256_t& mintValue, const Address& address, const Address& creator,
    const uint64_t& chainId
  ) : DynamicContract("BindableERC20", address, creator, chainId),
      ERC20("BindableERC20", name, symbol, decimals, mintValue, address, creator, chainId) {}

  void bindHost(ContractHost* host) { host_ = host; }
};

class BindableERC20Wrapper final : public ERC20Wrapper {
 public:
  using ERC20Wrapper::ERC20Wrapper;
  void bindHost(ContractHost* host) { host_ = host; }
};

Bytes selectorOf(const Functor& functor, const Bytes& args = {}) {
  Bytes out{
    static_cast<uint8_t>((functor.value >> 24) & 0xFF),
    static_cast<uint8_t>((functor.value >> 16) & 0xFF),
    static_cast<uint8_t>((functor.value >> 8) & 0xFF),
    static_cast<uint8_t>(functor.value & 0xFF)
  };
  out.insert(out.end(), args.begin(), args.end());
  return out;
}

} // namespace

TEST_CASE(
  "Native dispatch restores the parent execution frame",
  "[native-execution-frame-context]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("nativeExecutionFrameContext");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain(options, "native-execution-frame-context");

  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address owner = options.getChainOwner();
  const Address sender(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Address target(Hex::toBytes("0x00000000000000000000000000000000000000bb"));
  const Address parentCaller(Hex::toBytes("0x00000000000000000000000000000000000000cc"));

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(target, std::move(account));
  }
  contracts.emplace(
    target,
    std::make_unique<FrameContextProbe>(target, owner, uint64_t(options.getChainID())));
  auto* probe = dynamic_cast<FrameContextProbe*>(contracts.at(target).get());
  REQUIRE(probe != nullptr);

  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();

  const Bytes pingData = selectorOf(Utils::makeFunctor("ping()"));
  const Bytes outerData = selectorOf(Utils::makeFunctor("outer()"));

  ContractHost host(vm.get(), chain.storage(), Hash{}, context);

  // Every dispatch below runs through the authoritative ContractHost::execute
  // entry point, exactly as a real transaction would. The contract starts the
  // call already bound by a parent frame; after the call returns (or throws)
  // the exact parent host/caller/value must still be in place.

  // Packed static view dispatch: the parent frame host must survive.
  probe->bindHost(&host);
  probe->caller_ = parentCaller;
  probe->value_ = uint256_t(5);
  {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&FrameContextProbe::ping)> msg(
      sender, target, gas, *probe, &FrameContextProbe::ping);
    CHECK(host.execute(msg) == uint256_t(7));
  }
  CHECK(probe->getHost() == &host);
  CHECK(probe->caller_ == parentCaller);
  CHECK(probe->value_ == uint256_t(5));

  // Encoded static view dispatch: the parent frame host must survive.
  probe->bindHost(&host);
  {
    Gas gas(3'000'000);
    EncodedStaticCallMessage msg(sender, target, gas, View<Bytes>(pingData));
    const Bytes output = host.execute(msg);
    CHECK(std::get<0>(ABI::Decoder::decodeData<uint256_t>(output)) == uint256_t(7));
  }
  CHECK(probe->getHost() == &host);
  CHECK(probe->caller_ == parentCaller);
  CHECK(probe->value_ == uint256_t(5));

  // Packed mutable dispatch with two self-reentrant view calls. Baseline
  // nullifies the host when the nested frame unwinds; the parent frame must
  // remain bound and the exact caller/value must be restored.
  probe->bindHost(&host);
  {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&FrameContextProbe::outer)> msg(
      sender, target, gas, uint256_t(0), *probe, &FrameContextProbe::outer);
    CHECK(host.execute(msg) == uint256_t(707));
  }
  CHECK(probe->getHost() == &host);
  CHECK(probe->caller_ == parentCaller);
  CHECK(probe->value_ == uint256_t(5));

  // Encoded mutable dispatch with two self-reentrant view calls.
  probe->bindHost(&host);
  {
    Gas gas(3'000'000);
    EncodedCallMessage msg(sender, target, gas, uint256_t(0), View<Bytes>(outerData));
    const Bytes output = host.execute(msg);
    CHECK(std::get<0>(ABI::Decoder::decodeData<uint256_t>(output)) == uint256_t(707));
  }
  CHECK(probe->getHost() == &host);
  CHECK(probe->caller_ == parentCaller);
  CHECK(probe->value_ == uint256_t(5));

  // Exceptional exit: a throwing native dispatch must also restore the exact
  // parent frame instead of leaving the host nulled for the caller.
  probe->bindHost(&host);
  {
    Gas gas(3'000'000);
    PackedCallMessage<decltype(&FrameContextProbe::boom)> msg(
      sender, target, gas, uint256_t(0), *probe, &FrameContextProbe::boom);
    CHECK_THROWS(host.execute(msg));
  }
  CHECK(probe->getHost() == &host);
  CHECK(probe->caller_ == parentCaller);
  CHECK(probe->value_ == uint256_t(5));
}

TEST_CASE(
  "Native view dispatched with no bound host restores every parent frame",
  "[native-inactive-host-view]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("nativeInactiveHostView");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain(options, "native-inactive-host-view");

  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address owner = options.getChainOwner();
  const Address sender(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Address inactiveAddr(Hex::toBytes("0x00000000000000000000000000000000000000bb"));
  const Address peerAddr(Hex::toBytes("0x00000000000000000000000000000000000000cc"));
  const Address peerCaller(Hex::toBytes("0x00000000000000000000000000000000000000dd"));
  const uint64_t chainId = uint64_t(options.getChainID());

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  for (const Address& addr : {inactiveAddr, peerAddr}) {
    auto account = NonNullUniquePtr<Account>(uint256_t(addr == peerAddr ? 37 : 0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(addr, std::move(account));
  }

  contracts.emplace(
    inactiveAddr,
    std::make_unique<FrameContextProbe>(inactiveAddr, owner, chainId));
  contracts.emplace(
    peerAddr,
    std::make_unique<FrameContextProbe>(peerAddr, owner, chainId));
  auto* inactive = dynamic_cast<FrameContextProbe*>(contracts.at(inactiveAddr).get());
  auto* peer = dynamic_cast<FrameContextProbe*>(contracts.at(peerAddr).get());
  REQUIRE(inactive != nullptr);
  REQUIRE(peer != nullptr);
  inactive->setPeer(peerAddr);

  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();

  ContractHost host(vm.get(), chain.storage(), Hash{}, context);

  // The dispatched contract has no bound host at all; the peer holds a live
  // parent frame that the nested dispatches must not destroy.
  peer->bindHost(&host);
  peer->caller_ = peerCaller;
  peer->value_ = uint256_t(5);
  REQUIRE(inactive->getHost() == nullptr);

  {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&FrameContextProbe::peerTwice)> msg(
      sender, inactiveAddr, gas, *inactive, &FrameContextProbe::peerTwice);
    CHECK(host.execute(msg) == uint256_t(707));
  }
  {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&FrameContextProbe::peerContext)> msg(
      sender, inactiveAddr, gas, *inactive, &FrameContextProbe::peerContext);
    const auto [origin, caller, balance] = host.execute(msg);
    CHECK(origin == sender);
    CHECK(caller == inactiveAddr);
    CHECK(balance == uint256_t(37));
  }

  // The inactive frame is restored exactly, and the live peer frame survives.
  CHECK(inactive->getHost() == nullptr);
  CHECK(inactive->caller_ == Address{});
  CHECK(inactive->value_ == uint256_t(0));
  CHECK(peer->getHost() == &host);
  CHECK(peer->caller_ == peerCaller);
  CHECK(peer->value_ == uint256_t(5));
}

TEST_CASE(
  "ERC20Wrapper contract balance resolves native and EVM token targets",
  "[erc20wrapper-contract-balance-targets]"
) {
  const std::string root =
    SDKTestSuite::createTestDumpPath("erc20WrapperContractBalanceTargets");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  OfflineChain chain(options, "erc20wrapper-contract-balance-targets");

  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm(evmc_create_evmone(), evmc_destroy);
  REQUIRE(vm != nullptr);

  const Address owner = options.getChainOwner();
  const Address sender(Hex::toBytes("0x00000000000000000000000000000000000000aa"));
  const Address wrapperAddr(Hex::toBytes("0x00000000000000000000000000000000000000bb"));
  const Address nativeTokenAddr(Hex::toBytes("0x00000000000000000000000000000000000000cc"));
  const Address evmTokenAddr(Hex::toBytes("0x00000000000000000000000000000000000000dd"));
  const uint64_t chainId = uint64_t(options.getChainID());

  // Runtime bytecode returns the 32-byte word 0x2a (42) for balanceOf(address).
  const Bytes evmRuntimeCode = Hex::toBytes("0x602a60005260206000f3");
  const Hash evmCodeHash = Utils::sha3(View<Bytes>(evmRuntimeCode));

  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;

  accounts.emplace(owner, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  accounts.emplace(sender, NonNullUniquePtr<Account>(uint256_t(1'000'000), uint64_t(0)));
  for (const Address& addr : {wrapperAddr, nativeTokenAddr}) {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::CPP;
    accounts.emplace(addr, std::move(account));
  }
  {
    auto account = NonNullUniquePtr<Account>(uint256_t(0), uint64_t(1));
    account->contractType = ContractType::EVM;
    account->codeHash = evmCodeHash;
    account->code = std::make_shared<Bytes>(evmRuntimeCode);
    accounts.emplace(evmTokenAddr, std::move(account));
  }
  evmContracts.emplace(evmCodeHash, std::make_shared<Bytes>(evmRuntimeCode));

  contracts.emplace(
    nativeTokenAddr,
    std::make_unique<BindableERC20>(
      "NativeToken", "NTK", uint8_t(18), uint256_t(1'000),
      nativeTokenAddr, wrapperAddr, chainId));
  contracts.emplace(
    wrapperAddr,
    std::make_unique<BindableERC20Wrapper>(wrapperAddr, owner, chainId));

  auto* nativeToken = dynamic_cast<BindableERC20*>(contracts.at(nativeTokenAddr).get());
  auto* wrapper = dynamic_cast<BindableERC20Wrapper*>(contracts.at(wrapperAddr).get());
  REQUIRE(nativeToken != nullptr);
  REQUIRE(wrapper != nullptr);

  ExecutionContext context = ExecutionContext::Builder()
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(3'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(options.getChainID())).txGasPrice(uint256_t(0)).build();

  ContractHost host(vm.get(), chain.storage(), Hash{}, context);

  // A parent frame already bound the wrapper. Both token targets must resolve
  // through the wrapper's own dispatch path and the parent host must survive.
  wrapper->bindHost(&host);
  nativeToken->bindHost(&host);
  const uint256_t nativeExpected = nativeToken->balanceOf(wrapperAddr);

  {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&ERC20Wrapper::getContractBalance), const Address&> msg(
      sender, wrapperAddr, gas, *wrapper, &ERC20Wrapper::getContractBalance, nativeTokenAddr);
    CHECK(host.execute(msg) == nativeExpected);
  }
  CHECK(wrapper->getHost() == &host);
  CHECK(nativeToken->getHost() == &host);

  {
    Gas gas(3'000'000);
    PackedStaticCallMessage<decltype(&ERC20Wrapper::getContractBalance), const Address&> msg(
      sender, wrapperAddr, gas, *wrapper, &ERC20Wrapper::getContractBalance, evmTokenAddr);
    CHECK(host.execute(msg) == uint256_t(42));
  }
  CHECK(wrapper->getHost() == &host);
}
