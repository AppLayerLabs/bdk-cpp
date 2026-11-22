#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/evmcontractexecutor.h"
#include "contract/executioncontext.h"
#include "contract/common.h"
#include "bytes/cast.h"
#include "evmone/evmone.h"
#include <memory>

namespace TRevertFrame {
Address address(uint8_t n) { Bytes raw(20, 0); raw[0] = 0xb9; raw.back() = n; return Address(raw); }
const Address origin = address(1), child = address(2), parent = address(3), outer = address(4);
void append(Bytes& dst, const Bytes& src) { dst.insert(dst.end(), src.begin(), src.end()); }
void pushAddress(Bytes& code, const Address& at) {
  code.push_back(0x73);
  const auto raw = bytes::cast<evmc_address>(at);
  code.insert(code.end(), raw.bytes, raw.bytes + 20);
}
Bytes call(const Address& at) {
  Bytes code{0x5f, 0x5f, 0x5f, 0x5f, 0x5f};
  pushAddress(code, at);
  append(code, Bytes{0x61, 0xc3, 0x50, 0xf1});
  return code;
}
Bytes revert(uint8_t byte) { return Bytes{0x60, byte, 0x5f, 0x53, 0x60, 0x01, 0x5f, 0xfd}; }
struct Fixture {
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context;
  EvmContractExecutor executor;
  explicit Fixture(uint64_t height)
    : context(ExecutionContext::Builder().storage(storage).storageOccupancy(occupancy)
        .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(1'000'000)
        .blockNumber(height).blockTimestamp(1).txIndex(0).blockCoinbase(Address{}).txOrigin(origin)
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build()),
      executor(AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE) {
    REQUIRE(vm);
  }
  template<concepts::CallMessage M> Bytes onMessage(M& msg) { return executor.execute(msg); }
  template<concepts::CreateMessage M> Address onMessage(M& msg) { return executor.execute(msg); }
  void install(const Address& at, const Bytes& runtime) {
    auto account = context.createAccount(at);
    account.setNonce(1); account.setBalance(100); account.setContractType(ContractType::EVM);
    const auto hash = Utils::sha3(runtime);
    account.setCode(context.checkEVMContract(hash, runtime), hash);
  }
  void prepare() {
    install(child, revert(0xa1));
    auto middle = call(child); middle.push_back(0x50); append(middle, revert(0xb2));
    install(parent, middle);
    auto top = call(parent); top.push_back(0x50);
    append(top, Bytes{0x3d, 0x5f, 0x5f, 0x3e, 0x3d, 0x5f, 0xf3});
    install(outer, top); context.commit();
  }
};
}

TEST_CASE("Returning EVM frame supplies its own revert bytes to the enclosing EVM frame at height 11",
          "[regression][evmc-revert-frame]") {
  using namespace TRevertFrame;
  for (uint64_t height : {uint64_t(10), uint64_t(11)}) {
    DYNAMIC_SECTION("height=" << height) {
      Fixture env(height); env.prepare();
      Gas gas(1'000'000); const Bytes input;
      EncodedCallMessage msg(origin, outer, gas, uint256_t(0), input);
      const auto output = env.executor.execute(msg);
      CHECK(output == Bytes{height == 10 ? uint8_t(0xa1) : uint8_t(0xb2)});
      CHECK(env.storage.empty()); CHECK(env.context.getEvents().empty());
    }
  }
}
