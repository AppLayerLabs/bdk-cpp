#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/evmcontractexecutor.h"
#include <evmc/evmc.hpp>
#include <evmone/evmone.h>

#include <memory>
#include <string_view>

TEST_CASE("The linked evmone VM implements the pinned EVMC ABI",
          "[evmone-024-host]") {
  const evmc::VM vm{evmc_create_evmone()};
  REQUIRE(static_cast<bool>(vm));
  CHECK(vm.is_abi_compatible());
  CHECK(std::string_view{vm.version()} == "0.24.0");
  CHECK(EVMC_ABI_VERSION == 19);
}

namespace {
struct PragueCreationFixture {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts nativeContracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context = ExecutionContext::Builder()
    .accounts(accounts).storage(storage).storageOccupancy(occupancy)
    .contracts(nativeContracts).evmContracts(evmContracts).blockGasLimit(1'000'000)
    .blockNumber(1).blockTimestamp(0).txIndex(0).blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  EvmContractExecutor executor{
    AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE};

  template<concepts::CreateMessage M>
  Address onMessage(M& message) { return executor.execute(message); }

  template<concepts::CallMessage M>
  Bytes onMessage(M& message) { return executor.execute(message); }
};
}

TEST_CASE("Prague CREATE opcodes preserve address, nonce and gross gas across evmone versions",
          "[evmone-024-prague-parity]") {
  PragueCreationFixture fixture;
  REQUIRE(fixture.vm);
  const Address creator{};
  // Write a single STOP byte as the initcode, then pass size 1 and zero offset
  // and value. Both constructors return an empty runtime.
  Bytes parent{0x5f, 0x5f, 0x53};
  bool salted = false;
  SECTION("CREATE") {}
  SECTION("CREATE2 with zero salt") { salted = true; }
  if (salted) {
    parent.push_back(0x5f);
  }
  const Bytes invoke{0x60, 0x01, 0x5f, 0x5f, uint8_t(salted ? 0xf5 : 0xf0)};
  parent.insert(parent.end(), invoke.begin(), invoke.end());
  const Bytes returnAddress{0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  parent.insert(parent.end(), returnAddress.begin(), returnAddress.end());

  const auto hash = Utils::sha3(parent);
  auto account = fixture.context.createAccount(creator);
  account.setNonce(1);
  account.setCode(fixture.context.checkEVMContract(hash, parent), hash);
  account.setContractType(ContractType::EVM);
  fixture.context.commit();

  // Keccak of RLP([zero address, 1]) and the EIP-1014 zero salt, STOP vector.
  const Address expected = salted ? bytes::hex("0x4d1a2e2bb4f88f0250f26ffff098b0b30b26bf38") :
    bytes::hex("0x5a443704dd4b594b382c22a083e2bd3090a6fef3");
  Bytes expectedOutput(12, 0);
  expectedOutput.insert(expectedOutput.end(), expected.begin(), expected.end());
  Gas gas(1'000'000);
  const Address sender = bytes::hex("0xba00000000000000000000000000000000000001");
  EncodedCallMessage message(sender, creator, gas, uint256_t(0), View<Bytes>{});
  CHECK(fixture.executor.execute(message) == expectedOutput);
  CHECK(static_cast<uint64_t>(gas) == (salted ? 867'963 : 867'971));
  CHECK(fixture.context.getAccount(creator).getNonce() == 2);
  REQUIRE(fixture.context.accountExists(expected));
  CHECK(fixture.context.getAccount(expected).getNonce() == 1);
  CHECK(fixture.context.getAccount(expected).getCode().empty());
}
