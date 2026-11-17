#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "contract/evmcontractexecutor.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "bytes/hex.h"
#include "../sdktestsuite.hpp"
#include <memory>

namespace TRefundEdge {
Address address(uint8_t last) { Bytes data(20, 0); data[0] = 0xb6; data.back() = last; return Address(data); }
const Address sender = address(1), first = address(2), second = address(3), parent = address(4);
const Address bridge = address(5), third = address(6);
const Bytes reset = Hex::toBytes("60015f555f5f5500");
struct Fixture {
  const std::string root = SDKTestSuite::createTestDumpPath("refundEdge");
  Blockchain chain{SDKTestSuite::getOptionsForTest(root), root};
  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts codes;
  ExecutionContext context = ExecutionContext::Builder().storage(slots).accounts(accounts).contracts(contracts).evmContracts(codes)
    .blockGasLimit(1'000'000).blockNumber(10).blockTimestamp(1'700'000'000'000'000ULL).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  EvmContractExecutor executor{AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE};
  Fixture() {
    REQUIRE(vm);
    auto account = context.createAccount(sender); account.setNonce(1); account.setBalance(1'000'000);
    context.commit();
  }
  Bytes onMessage(concepts::CallMessage auto& message) { return executor.execute(message); }
  Address onMessage(concepts::CreateMessage auto& message) { return executor.execute(message); }
  void install(const Address& at, const Bytes& code) {
    auto account = context.createAccount(at); account.setNonce(1); account.setContractType(ContractType::EVM);
    const auto hash = Utils::sha3(code); account.setCode(context.checkEVMContract(hash, code), hash);
    context.commit();
  }
  void initial(const Address& at, uint64_t original, bool previouslyCleared = false) {
    context.store(at, Hash{}, Hash(uint256_t(original))); context.commit();
    if (previouslyCleared) context.store(at, Hash{}, Hash{});
  }
};
void call(Bytes& code, const Address& to, uint32_t budget, bool discard = true, bool input = false) {
  // Warm CALL: 5 PUSH0=10, PUSH20=3, PUSH3=3, CALL=100,
  // POP=2 =>118. Four-byte input replaces two PUSH0 with PUSH1 =>+2.
  code.insert(code.end(), {0x5f, 0x5f});
  if (input) code.insert(code.end(), {0x60,0x04,0x60,0x1c});
  else code.insert(code.end(), {0x5f,0x5f});
  code.insert(code.end(), {0x5f,0x73}); code.insert(code.end(), to.begin(), to.end());
  code.insert(code.end(), {0x62,uint8_t(budget>>16),uint8_t(budget>>8),uint8_t(budget),0xf1});
  if (discard) code.push_back(0x50);
}
class Bridge final : public DynamicContract {
  SafeUint256_t marker_{this};
  bool fail_;
public:
  explicit Bridge(bool fail) : DynamicContract("RefundEdgeBridge", bridge, sender, 8080), fail_(fail) {
    marker_.commit(); marker_.enableRegister();
    registerMemberFunctions(std::make_tuple("cross", &Bridge::cross, FunctionTypes::NonPayable, this));
  }
  void cross() {
    marker_ = 7;
    sendTokens(second, uint256_t(0));
    if (fail_) throw DynamicException("late native failure after a refund");
  }
  uint256_t marker() const { return marker_.get(); }
};
}

TEST_CASE("Signed genuine engine refund deltas never enter executable host gas",
          "[regression][refund-edge]") {
  using namespace TRefundEdge;
  struct Scenario { const char* name; Bytes code; uint64_t original; bool cleared; uint64_t gross; int64_t refund; uint64_t after; };
  const Scenario cases[]{
    {"zero add then restore", reset, 0, false, 20'109, 19'900, 0},
    {"clear then restore original", Hex::toBytes("5f5f5560075f5500"), 7, false, 3'009, 2'800, 7},
    {"clear change restore", Hex::toBytes("5f5f5560095f5560075f5500"), 7, false, 3'114, 2'800, 7},
    {"negative child delta cancels prior clear", Hex::toBytes("60095f5500"), 7, true, 105, -4'800, 9}
  };
  for (const auto& scenario : cases) for (bool raw : {true, false}) {
    DYNAMIC_SECTION(scenario.name << " raw=" << raw) {
      Fixture env; env.install(first, scenario.code); env.initial(first, scenario.original, scenario.cleared);
      if (raw) {
        evmc_message message{}; message.kind = EVMC_CALL; message.gas = 100'000;
        message.sender = bytes::cast<evmc_address>(sender);
        message.recipient = message.code_address = bytes::cast<evmc_address>(first);
        const evmc::Result result(::evmc_execute(env.vm.get(), &env.executor.get_interface(), env.executor.to_context(),
          EVMC_PRAGUE, &message, scenario.code.data(), scenario.code.size()));
        REQUIRE(result.status_code == EVMC_SUCCESS);
        CHECK(result.gas_refund == scenario.refund); // real signed engine counter
        CHECK(result.gas_left == int64_t(100'000 - scenario.gross));
      } else {
        Gas gas(100'000); const Bytes input;
        EncodedCallMessage message(sender, first, gas, uint256_t(0), input);
        REQUIRE_NOTHROW(env.executor.execute(message));
        CHECK(uint256_t(gas) == 100'000 - scenario.gross);
      }
      CHECK(env.context.retrieve(first, Hash{}) == Hash(uint256_t(scenario.after)));
    }
  }
}

TEST_CASE("A positive refund cannot pay the second SSTORE gas sentry",
          "[regression][refund-edge]") {
  using namespace TRefundEdge;
  // First write costs 20005. Two PUSH0 cost4. At second SSTORE the
  // EIP-2200 sentry requires MORE than2300 gas even for a dirty100-gas write.
  for (uint64_t budget : {22'309ULL, 22'310ULL}) {
    DYNAMIC_SECTION("budget=" << budget) {
      Fixture env; env.install(first, reset);
      Gas gas(budget); const Bytes input;
      EncodedCallMessage message(sender, first, gas, uint256_t(0), input);
      if (budget == 22'309) {
        CHECK_THROWS_AS(env.executor.execute(message), OutOfGas);
        CHECK(uint256_t(gas) == 0);
      } else {
        CHECK_NOTHROW(env.executor.execute(message));
        CHECK(uint256_t(gas) == 2'201);
      }
      CHECK(env.context.retrieve(first, Hash{}) == Hash{});
    }
  }
}

TEST_CASE("Refunded first sibling cannot rescue a gas-starved second sibling",
          "[regression][refund-edge]") {
  using namespace TRefundEdge;
  for (uint32_t childGas : {22'309U, 22'310U}) {
    DYNAMIC_SECTION("second child=" << childGas) {
      Fixture env; env.install(first, reset); env.install(second, reset);
      Bytes code; call(code, first, 100'000); call(code, second, childGas, false);
      // Return the second CALL's success word. No last POP saves2; store and
      // return add13 including memory expansion, for a net11 over two118 sites.
      const Bytes finish = Hex::toBytes("5f5260205ff3"); Utils::appendBytes(code, finish);
      env.install(parent, code);
      Gas gas(1'000'000); const Bytes input; Bytes output;
      { ContractHost host(env.vm.get(), env.chain.storage(), Hash{}, env.context);
        EncodedCallMessage message(sender, parent, gas, uint256_t(0), input);
        output = host.execute(message); }
      Bytes expected(32, 0); expected.back() = childGas == 22'310 ? 1 : 0;
      CHECK(output == expected);
      const uint64_t secondCost = childGas == 22'310 ? 20'109 : 22'309;
      const uint64_t gross = 21'000 + 2*118 + 11 + 20'109 + secondCost;
      CHECK(uint256_t(gas) == 1'000'000 - gross);
      CHECK(env.context.retrieve(first, Hash{}) == Hash{});
      CHECK(env.context.retrieve(second, Hash{}) == Hash{});
    }
  }
}

TEST_CASE("Mixed refundable siblings retain gross charges through native failure and discard",
          "[regression][refund-edge]") {
  using namespace TRefundEdge;
  for (bool fail : {false, true}) for (bool simulate : {false, true}) {
    DYNAMIC_SECTION("native fail=" << fail << " simulate=" << simulate) {
      Fixture env; env.install(first, reset); env.install(second, reset);
      Bytes thirdCode(reset.begin(), reset.end()-1); Utils::appendBytes(thirdCode, Hex::toBytes("60015f5500"));
      env.install(third, thirdCode);
      auto native = std::make_unique<Bridge>(fail); auto* pointer = native.get();
      env.context.addContract(bridge, std::move(native)); env.context.commit();
      Bytes code; call(code, first, 100'000);
      // PUSH4 selector, PUSH0, MSTORE:11 including initial memory expansion.
      code.push_back(0x63);
      const auto selector = UintConv::uint32ToBytes(Utils::makeFunctor("cross()").value);
      code.insert(code.end(), selector.begin(), selector.end()); code.insert(code.end(), {0x5f,0x52});
      call(code, bridge, 100'000, true, true); call(code, third, 100'000); code.push_back(0x00);
      env.install(parent, code);
      Gas gas(1'000'000); const Bytes input;
      { ContractHost host(env.vm.get(), env.chain.storage(), Hash{}, env.context);
        EncodedCallMessage message(sender, parent, gas, uint256_t(0), input);
        const auto execute = [&] { return simulate ? host.simulate(message) : host.execute(message); };
        if (fail) CHECK_THROWS(execute()); else CHECK_NOTHROW(execute()); }
      const auto gross = uint256_t(1'000'000) - uint256_t(gas);
      if (!fail) CHECK(gross == 102'699); // 21000+118+20109+11+120+21109+118+40114
      else { CHECK(gross >= 62'465); CHECK(gross <= 1'000'000); }
      CHECK(pointer->marker() == ((!fail && !simulate) ? 7 : 0));
      CHECK(env.context.retrieve(first, Hash{}) == Hash{});
      CHECK(env.context.retrieve(second, Hash{}) == Hash{});
      CHECK(env.context.retrieve(third, Hash{}) == Hash(uint256_t(!fail && !simulate ? 1 : 0)));
    }
  }
}

TEST_CASE("Refundable CREATE and CREATE2 initcode cannot replenish creation gas",
          "[regression][refund-edge]") {
  using namespace TRefundEdge;
  for (bool salted : {false, true}) for (uint64_t budget : {143'309ULL, 143'310ULL}) {
    DYNAMIC_SECTION("salted=" << salted << " gas=" << budget) {
      Fixture env;
      Bytes init(reset.begin(), reset.end()-1); Utils::appendBytes(init, Hex::toBytes("5f5ff3"));
      const Hash salt(uint256_t(7));
      const Address destination = salted ? generateContractAddress(sender, salt, init) : generateContractAddress(uint64_t(1), sender);
      Gas gas(budget);
      { ContractHost host(env.vm.get(), env.chain.storage(), Hash{}, env.context);
        const auto execute = [&]() -> Address {
          if (salted) { EncodedSaltCreateMessage message(sender, gas, uint256_t(0), init, salt); return host.execute(message); }
          EncodedCreateMessage message(sender, gas, uint256_t(0), init); return host.execute(message);
        };
        if (budget == 143'309) CHECK_THROWS_AS(execute(), OutOfGas);
        else CHECK(execute() == destination);
      }
      if (budget == 143'309) { CHECK(uint256_t(gas) == 0); CHECK_FALSE(env.context.accountExists(destination)); }
      else {
        // Current BDK creation surcharge100000 + root21000 + reset20109 + empty RETURN4.
        CHECK(uint256_t(gas) == 2'197); CHECK(env.context.accountExists(destination));
        CHECK(env.context.getAccount(destination).getNonce() == 1);
      }
      CHECK(env.context.retrieve(destination, Hash{}) == Hash{});
    }
  }
}
