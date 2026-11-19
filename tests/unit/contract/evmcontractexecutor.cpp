/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "evmone/evmone.h"

#include "contract/evmcontractexecutor.h"
#include "contract/common.h"
#include "contract/precompiledcontractexecutor.h"

#include "bytes/random.h"
#include "bytes/hex.h"
#include "bytes/cast.h"

#include "utils/utils.h"

#include <cerrno>
#include <csignal>
#include <array>
#include <limits>
#include <map>
#include <utility>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

/**
 * Test cases
 * 
 * 1. Simple function call, run some math code, whatever
 * 2. Nested function call
 * 3. Call with value
 * 4. Out of gas call?
 * 5. Delegate Call
 * 6. Attempt to make mutable call from static call (error expected)
 * 7. Any other error call?
 * 
 * 8... Corner cases?
 */

constexpr Address ORIGIN_ADDRESS = bytes::hex("0x00dead00665771855a34155f5e7405489df2c3c6");
constexpr FixedBytes<585> SIMPLE_CONTRACT_BYTECODE = bytes::hex("0x608060405234801561001057600080fd5b50610229806100206000396000f3fe608060405234801561001057600080fd5b50600436106100365760003560e01c806306661abd1461003b57806311a1d3e814610059575b600080fd5b610043610089565b60405161005091906100d5565b60405180910390f35b610073600480360381019061006e9190610121565b610092565b60405161008091906100d5565b60405180910390f35b60008054905090565b600060016000546100a3919061017d565b60008190555081826100b591906101b1565b9050919050565b6000819050919050565b6100cf816100bc565b82525050565b60006020820190506100ea60008301846100c6565b92915050565b600080fd5b6100fe816100bc565b811461010957600080fd5b50565b60008135905061011b816100f5565b92915050565b600060208284031215610137576101366100f0565b5b60006101458482850161010c565b91505092915050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052601160045260246000fd5b6000610188826100bc565b9150610193836100bc565b92508282019050808211156101ab576101aa61014e565b5b92915050565b60006101bc826100bc565b91506101c7836100bc565b92508282026101d5816100bc565b915082820484148315176101ec576101eb61014e565b5b509291505056fea26469706673582212200803e42b1acf7991b8d0f02907360f1e72660bcb1a223e3e5b29bdcf8b283b2664736f6c63430008130033");
constexpr FixedBytes<477> FUNDS_CONTRACT_BYTECODE = bytes::hex("0x608060405234801561001057600080fd5b506101bd806100206000396000f3fe6080604052600436106100295760003560e01c8063d0e30db01461002e578063f3fef3a314610038575b600080fd5b610036610061565b005b34801561004457600080fd5b5061005f600480360381019061005a9190610147565b610063565b005b565b8173ffffffffffffffffffffffffffffffffffffffff166108fc829081150290604051600060405180830381858888f193505050501580156100a9573d6000803e3d6000fd5b505050565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b60006100de826100b3565b9050919050565b6100ee816100d3565b81146100f957600080fd5b50565b60008135905061010b816100e5565b92915050565b6000819050919050565b61012481610111565b811461012f57600080fd5b50565b6000813590506101418161011b565b92915050565b6000806040838503121561015e5761015d6100ae565b5b600061016c858286016100fc565b925050602061017d85828601610132565b915050925092905056fea2646970667358221220f033d70d7f542aeddd138086a36a545f06b35e7a56f135b907fa8a98160682b064736f6c63430008130033");
const uint256_t ONE_ETHER{"1000000000000000000"};
constexpr Hash EMPTY_HASH{};

struct NoOpObserver {
  constexpr void operator()(auto&&) const {}
};

template<typename Observer>
struct MockedEnvironment {
  MockedEnvironment(Observer observer)
    : vm(evmc_create_evmone(), evmc_destroy), storage(), accounts(), context(ExecutionContext::Builder()
        .storage(storage).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
        .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
        .blockCoinbase(Address{}).txOrigin(Address{})
        .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
        .build()),
      executor(AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE) {}

  MockedEnvironment() : MockedEnvironment(NoOpObserver{}) {}

  ~MockedEnvironment() = default;
  MockedEnvironment(const MockedEnvironment&) = delete;
  MockedEnvironment(MockedEnvironment&&) = delete;
  MockedEnvironment& operator=(const MockedEnvironment&) = delete;
  MockedEnvironment& operator=(MockedEnvironment&&) = delete;

  Bytes onMessage(concepts::CallMessage auto&& msg) {
    std::invoke(observer_, msg);
    return executor.execute(std::forward<decltype(msg)>(msg));
  }

  Address onMessage(concepts::CreateMessage auto&& msg) {
    std::invoke(observer_, msg);
    return executor.execute(std::forward<decltype(msg)>(msg));
  }

  std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm;
  ExecutionContext::Storage storage;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context;
  EvmContractExecutor executor;
  Observer observer_;
};

MockedEnvironment() -> MockedEnvironment<NoOpObserver>;

namespace {
  // Socket-free fixture: ExecutionContext carries the native BDK block time in
  // microseconds (as FinalizedBlock does); the executor is the EVMC boundary.
  struct TimestampSecondsFixture {
    std::unique_ptr<evmc_vm, void(*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
    ExecutionContext::Storage storage;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    ExecutionContext context;
    EvmContractExecutor executor;

    explicit TimestampSecondsFixture(int64_t nativeMicroseconds)
      : context(ExecutionContext::Builder()
          .storage(storage).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
          .blockGasLimit(30'000'000).blockNumber(7).blockTimestamp(nativeMicroseconds).txIndex(0)
          .blockCoinbase(Address{}).txOrigin(Address{})
          .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0))
          .build()),
        executor(context, vm.get(), IndexingMode::RPC_TRACE) {}
  };
}

TEST_CASE("EVM tx context floors native microsecond timestamps to whole seconds [evm-timestamp-seconds]",
          "[unit][contract][evm-timestamp-seconds]") {
  struct Case { int64_t nativeMicroseconds; int64_t expectedSeconds; };
  const Case cases[] = {
    {1'000'000, 1},                  // remainder 0
    {1'000'001, 1},                  // remainder 1
    {1'999'999, 1},                  // remainder 999999
    {2'000'000, 2},                  // next whole-second boundary
    {3'600'000'000'000, 3'600'000},  // large native value stays microsecond based
    {0, 0},
  };
  for (const auto& testCase : cases) {
    TimestampSecondsFixture fixture(testCase.nativeMicroseconds);
    // The native source unit is preserved (microseconds) for FinalizedBlock/RPC.
    CHECK(fixture.context.getBlockTimestamp() == testCase.nativeMicroseconds);
    // The EVMC boundary (and therefore the TIMESTAMP opcode) observes seconds.
    CHECK(fixture.executor.get_tx_context().block_timestamp == testCase.expectedSeconds);
  }
}

TEST_CASE("EVM TIMESTAMP opcode observes floored whole seconds at boundaries [evm-timestamp-opcode-boundary]",
          "[unit][contract][evm-timestamp-opcode-boundary]") {
  // Runtime: TIMESTAMP; PUSH0; MSTORE; PUSH1 0x20; PUSH0; RETURN.
  const Bytes runtime{0x42, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  const auto code = std::make_shared<Bytes>(runtime);
  const Hash codeHash = Utils::sha3(runtime);
  const Address contract = bytes::hex("0x4200000000000000000000000000000000000007");

  struct Case { int64_t nativeMicroseconds; uint64_t expectedSeconds; };
  const Case cases[] = {
    {0, 0},
    {1'000'000, 1},                  // remainder 0
    {1'000'001, 1},                  // remainder 1
    {1'999'999, 1},                  // remainder 999999
    {2'000'000, 2},                  // next whole-second boundary
    {3'600'000'000'000, 3'600'000},  // large native value stays microsecond based
  };

  for (const auto& testCase : cases) {
    TimestampSecondsFixture fixture(testCase.nativeMicroseconds);
    Account deployed;
    deployed.contractType = ContractType::EVM;
    deployed.code = code;
    deployed.codeHash = codeHash;
    fixture.accounts.emplace(contract, std::move(deployed));
    fixture.evmContracts.emplace(codeHash, code);

    // Host context still carries the native microseconds.
    REQUIRE(fixture.context.getBlockTimestamp() == testCase.nativeMicroseconds);

    Gas gas(1'000'000);
    EncodedStaticCallMessage message(ORIGIN_ADDRESS, contract, gas, Bytes{});
    const Bytes output = fixture.executor.execute(message);
    REQUIRE(output.size() == 32);
    uint256_t observed = 0;
    for (const uint8_t byte : output) {
      observed = (observed << 8) | uint256_t(byte);
    }
    REQUIRE(observed == uint256_t(testCase.expectedSeconds));
  }
}

TEST_CASE("EVM Message Executor Tests", "[unit][contract][evmcontractexecutor]") {
  // SECTION("Simple calls") {
  //   MockedEnvironment env;

  //   env.accounts.emplace(ORIGIN_ADDRESS, Account(1000000, 0));

  //   Gas gas(1000000);
  //   uint256_t value = 0;
  //   const Bytes getCountInput = Utils::makeBytes(bytes::hex("0x06661abd"));
  //   const Bytes getSquaredInput = Utils::makeBytes(bytes::hex("0x11a1d3e80000000000000000000000000000000000000000000000000000000000000019"));
  //   const Address expectedContractAddress = bytes::hex("0x5b41cef7f46a4a147e31150c3c5ffd077e54d0e1");

  //   EncodedCreateMessage createMessage(ORIGIN_ADDRESS, gas, value, SIMPLE_CONTRACT_BYTECODE);
  //   EncodedStaticCallMessage getCountMessage(ORIGIN_ADDRESS, expectedContractAddress, gas, getCountInput);
  //   EncodedCallMessage getSquaredMessage(ORIGIN_ADDRESS, expectedContractAddress, gas, value, getSquaredInput);

  //   const Address contractAddress = env.executor.execute(createMessage);
  //   REQUIRE(contractAddress == expectedContractAddress);
  
  //   uint256_t count = std::get<0>(ABI::Decoder::decodeData<uint256_t>(env.executor.execute(getCountMessage)));
  //   REQUIRE(count == uint256_t(0));

  //   uint256_t squared = std::get<0>(ABI::Decoder::decodeData<uint256_t>(env.executor.execute(getSquaredMessage)));
  //   REQUIRE(squared == uint256_t(625));

  //   count = std::get<0>(ABI::Decoder::decodeData<uint256_t>(env.executor.execute(getCountMessage)));
  //   REQUIRE(count == uint256_t(1));

  //   value = 200;
  //   REQUIRE_THROWS(env.executor.execute(getSquaredMessage));
  // }

  // SECTION("Calls with value") {
  //   MockedEnvironment env([] (const auto& msg) {
  //     printf("foo!\n");
  //   });

  //   const Address firstAccountAddress = bytes::hex("0x05ed5b0cec75408bb57ab2a5413b9d6b0d6c756f");
  //   const Address secondAccountAddress = bytes::hex("0xf11abf1f64dbcc256599b57e82f8d6654b0aba40");

  //   Account& firstAccount = *env.accounts.emplace(firstAccountAddress, Account(ONE_ETHER, 1)).first->second;
  //   Account& secondAccount = *env.accounts.emplace(secondAccountAddress, Account(0, 1)).first->second;

  //   const Bytes fundsBytecode = Utils::makeBytes(bytes::hex("0x608060405234801561001057600080fd5b50610225806100206000396000f3fe6080604052600436106100345760003560e01c8063b69ef8a814610039578063d0e30db014610064578063f3fef3a31461006e575b600080fd5b34801561004557600080fd5b5061004e610097565b60405161005b9190610105565b60405180910390f35b61006c61009f565b005b34801561007a57600080fd5b50610095600480360381019061009091906101af565b6100a1565b005b600047905090565b565b8173ffffffffffffffffffffffffffffffffffffffff166108fc829081150290604051600060405180830381858888f193505050501580156100e7573d6000803e3d6000fd5b505050565b6000819050919050565b6100ff816100ec565b82525050565b600060208201905061011a60008301846100f6565b92915050565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b600061015082610125565b9050919050565b61016081610145565b811461016b57600080fd5b50565b60008135905061017d81610157565b92915050565b61018c816100ec565b811461019757600080fd5b50565b6000813590506101a981610183565b92915050565b600080604083850312156101c6576101c5610120565b5b60006101d48582860161016e565b92505060206101e58582860161019a565b915050925092905056fea26469706673582212206df27ae5d2764317da225f7c3853c25e3786f13b2f78691a76f215a48ab6955a64736f6c63430008130033"));
  //   const Bytes casinoBytecode = Utils::makeBytes(bytes::hex("0x608060405260016000806101000a81548160ff02191690831515021790555034801561002a57600080fd5b506103ad8061003a6000396000f3fe6080604052600436106100555760003560e01c806311610c251461005a5780632ad957861461006457806343d726d61461008d57806347535d7b146100a4578063b69ef8a8146100cf578063fcfff16f146100fa575b600080fd5b610062610111565b005b34801561007057600080fd5b5061008b60048036038101906100869190610263565b610160565b005b34801561009957600080fd5b506100a26101aa565b005b3480156100b057600080fd5b506100b96101c6565b6040516100c691906102ab565b60405180910390f35b3480156100db57600080fd5b506100e46101dc565b6040516100f191906102df565b60405180910390f35b34801561010657600080fd5b5061010f6101e4565b005b60008054906101000a900460ff1661015e576040517f08c379a000000000000000000000000000000000000000000000000000000000815260040161015590610357565b60405180910390fd5b565b8073ffffffffffffffffffffffffffffffffffffffff166108fc479081150290604051600060405180830381858888f193505050501580156101a6573d6000803e3d6000fd5b5050565b60008060006101000a81548160ff021916908315150217905550565b60008060009054906101000a900460ff16905090565b600047905090565b60016000806101000a81548160ff021916908315150217905550565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b600061023082610205565b9050919050565b61024081610225565b811461024b57600080fd5b50565b60008135905061025d81610237565b92915050565b60006020828403121561027957610278610200565b5b60006102878482850161024e565b91505092915050565b60008115159050919050565b6102a581610290565b82525050565b60006020820190506102c0600083018461029c565b92915050565b6000819050919050565b6102d9816102c6565b82525050565b60006020820190506102f460008301846102d0565b92915050565b600082825260208201905092915050565b7f6265747320636c6f736564000000000000000000000000000000000000000000600082015250565b6000610341600b836102fa565b915061034c8261030b565b602082019050919050565b6000602082019050818103600083015261037081610334565b905091905056fea26469706673582212207757c95d521b5892342b02350317f2c90bcb46f0e30b16a13de45e34c659e21764736f6c63430008130033"));
  //   const Bytes gamblerBytecode = Utils::makeBytes(bytes::hex("0x608060405234801561001057600080fd5b50610292806100206000396000f3fe6080604052600436106100295760003560e01c80632c5433051461002e578063b69ef8a81461004a575b600080fd5b610048600480360381019061004391906101e8565b610075565b005b34801561005657600080fd5b5061005f61017d565b60405161006c9190610241565b60405180910390f35b600082905060008290508173ffffffffffffffffffffffffffffffffffffffff166311610c25346040518263ffffffff1660e01b81526004016000604051808303818588803b1580156100c757600080fd5b505af1935050505080156100d9575060015b610176573d8060008114610109576040519150601f19603f3d011682016040523d82523d6000602084013e61010e565b606091505b508173ffffffffffffffffffffffffffffffffffffffff1663d0e30db0346040518263ffffffff1660e01b81526004016000604051808303818588803b15801561015757600080fd5b505af115801561016b573d6000803e3d6000fd5b505050505050610177565b5b50505050565b600047905090565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b60006101b58261018a565b9050919050565b6101c5816101aa565b81146101d057600080fd5b50565b6000813590506101e2816101bc565b92915050565b600080604083850312156101ff576101fe610185565b5b600061020d858286016101d3565b925050602061021e858286016101d3565b9150509250929050565b6000819050919050565b61023b81610228565b82525050565b60006020820190506102566000830184610232565b9291505056fea2646970667358221220ce419e18421bafa55bf72c1e46652f2e313a338b574ece304a4044cb4cc9c05164736f6c63430008130033"));

  //   Gas gas(1'000'000);
  //   uint256_t value = 0;
  //   Bytes input;

  //   const Address fundsAddress = env.executor.execute(EncodedCreateMessage(firstAccountAddress, gas, value, fundsBytecode));
  //   firstAccount.nonce++;
  //   const Address casinoAddress = env.executor.execute(EncodedCreateMessage(firstAccountAddress, gas, value, casinoBytecode));
  //   firstAccount.nonce++;
  //   const Address gamblerAddress = env.executor.execute(EncodedCreateMessage(firstAccountAddress, gas, value, gamblerBytecode));
  //   firstAccount.nonce++;

  //   // TODO: with the call bellow, things doesn't work
  //   input.clear();
  //   auto functor1 = ABI::FunctorEncoder::encode<>("close");
  //   Utils::appendBytes(input, UintConv::uint32ToBytes(functor1.value));
  //   env.executor.execute(EncodedCallMessage(firstAccountAddress, casinoAddress, gas, value, input));

  //   input.clear();
  //   auto functor2 = ABI::FunctorEncoder::encode<Address, Address>("gamble");
  //   Utils::appendBytes(input, UintConv::uint32ToBytes(functor2.value));
  //   Utils::appendBytes(input, ABI::Encoder::encodeData<Address, Address>(casinoAddress, fundsAddress));

  //   value = ONE_ETHER / 2;
  //   env.executor.execute(EncodedCallMessage(firstAccountAddress, gamblerAddress, gas, value, input));

  //   std::cout << "gambler balance: " << env.accounts.at(gamblerAddress)->balance << "\n";
  //   std::cout << "casino balance: " << env.accounts.at(casinoAddress)->balance << "\n";
  //   std::cout << "funds balance: " << env.accounts.at(fundsAddress)->balance << "\n";
  // }

  // SECTION("Delegate calls") {
  //   // TODO: the code field from the create message also has the constructor arguments
    
  //   MockedEnvironment env;
  //   Gas gas(1'000'000);
  //   uint256_t value = 0;

  //   const Address accountAddress = bytes::hex("0x05ed5b0cec75408bb57ab2a5413b9d6b0d6c756f");
  //   Account& account = *env.accounts.emplace(accountAddress, Account(ONE_ETHER, 1)).first->second;

  //   const Bytes delegatorBytecode = Utils::makeBytes(bytes::hex("0x60806040526040518060400160405280600681526020017f416c666163650000000000000000000000000000000000000000000000000000815250600090816200004a91906200032e565b5073ab8483f64d9c6d1ecf9b849ae677dd3315835cb2600160006101000a81548173ffffffffffffffffffffffffffffffffffffffff021916908373ffffffffffffffffffffffffffffffffffffffff160217905550348015620000ad57600080fd5b5062000415565b600081519050919050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052604160045260246000fd5b7f4e487b7100000000000000000000000000000000000000000000000000000000600052602260045260246000fd5b600060028204905060018216806200013657607f821691505b6020821081036200014c576200014b620000ee565b5b50919050565b60008190508160005260206000209050919050565b60006020601f8301049050919050565b600082821b905092915050565b600060088302620001b67fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff8262000177565b620001c2868362000177565b95508019841693508086168417925050509392505050565b6000819050919050565b6000819050919050565b60006200020f620002096200020384620001da565b620001e4565b620001da565b9050919050565b6000819050919050565b6200022b83620001ee565b620002436200023a8262000216565b84845462000184565b825550505050565b600090565b6200025a6200024b565b6200026781848462000220565b505050565b5b818110156200028f576200028360008262000250565b6001810190506200026d565b5050565b601f821115620002de57620002a88162000152565b620002b38462000167565b81016020851015620002c3578190505b620002db620002d28562000167565b8301826200026c565b50505b505050565b600082821c905092915050565b60006200030360001984600802620002e3565b1980831691505092915050565b60006200031e8383620002f0565b9150826002028217905092915050565b6200033982620000b4565b67ffffffffffffffff811115620003555762000354620000bf565b5b6200036182546200011d565b6200036e82828562000293565b600060209050601f831160018114620003a6576000841562000391578287015190505b6200039d858262000310565b8655506200040d565b601f198416620003b68662000152565b60005b82811015620003e057848901518255600182019150602085019450602081019050620003b9565b86831015620004005784890151620003fc601f891682620002f0565b8355505b6001600288020188555050505b505050505050565b61076e80620004256000396000f3fe608060405234801561001057600080fd5b50600436106100575760003560e01c8063893d20e81461005c578063ce6d41de1461007a578063d129b79a14610098578063d6026296146100b6578063e7663079146100d2575b600080fd5b6100646100f0565b60405161007191906103e6565b60405180910390f35b61008261011a565b60405161008f9190610491565b60405180910390f35b6100a06101ac565b6040516100ad9190610491565b60405180910390f35b6100d060048036038101906100cb919061054e565b61023a565b005b6100da61037f565b6040516100e791906103e6565b60405180910390f35b6000600160009054906101000a900473ffffffffffffffffffffffffffffffffffffffff16905090565b606060008054610129906105dd565b80601f0160208091040260200160405190810160405280929190818152602001828054610155906105dd565b80156101a25780601f10610177576101008083540402835291602001916101a2565b820191906000526020600020905b81548152906001019060200180831161018557829003601f168201915b5050505050905090565b600080546101b9906105dd565b80601f01602080910402602001604051908101604052809291908181526020018280546101e5906105dd565b80156102325780601f1061020757610100808354040283529160200191610232565b820191906000526020600020905b81548152906001019060200180831161021557829003601f168201915b505050505081565b6000808473ffffffffffffffffffffffffffffffffffffffff1663368b877260e01b858560405160240161026f92919061064a565b604051602081830303815290604052907bffffffffffffffffffffffffffffffffffffffffffffffffffffffff19166020820180517bffffffffffffffffffffffffffffffffffffffffffffffffffffffff83818316178352505050506040516102d991906106b5565b600060405180830381855af49150503d8060008114610314576040519150601f19603f3d011682016040523d82523d6000602084013e610319565b606091505b509150915060001515821515036103785760008151111561033d5780518082602001fd5b6040517f08c379a000000000000000000000000000000000000000000000000000000000815260040161036f90610718565b60405180910390fd5b5050505050565b600160009054906101000a900473ffffffffffffffffffffffffffffffffffffffff1681565b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b60006103d0826103a5565b9050919050565b6103e0816103c5565b82525050565b60006020820190506103fb60008301846103d7565b92915050565b600081519050919050565b600082825260208201905092915050565b60005b8381101561043b578082015181840152602081019050610420565b60008484015250505050565b6000601f19601f8301169050919050565b600061046382610401565b61046d818561040c565b935061047d81856020860161041d565b61048681610447565b840191505092915050565b600060208201905081810360008301526104ab8184610458565b905092915050565b600080fd5b600080fd5b6104c6816103c5565b81146104d157600080fd5b50565b6000813590506104e3816104bd565b92915050565b600080fd5b600080fd5b600080fd5b60008083601f84011261050e5761050d6104e9565b5b8235905067ffffffffffffffff81111561052b5761052a6104ee565b5b602083019150836001820283011115610547576105466104f3565b5b9250929050565b600080600060408486031215610567576105666104b3565b5b6000610575868287016104d4565b935050602084013567ffffffffffffffff811115610596576105956104b8565b5b6105a2868287016104f8565b92509250509250925092565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052602260045260246000fd5b600060028204905060018216806105f557607f821691505b602082108103610608576106076105ae565b5b50919050565b82818337600083830152505050565b6000610629838561040c565b935061063683858461060e565b61063f83610447565b840190509392505050565b6000602082019050818103600083015261066581848661061d565b90509392505050565b600081519050919050565b600081905092915050565b600061068f8261066e565b6106998185610679565b93506106a981856020860161041d565b80840191505092915050565b60006106c18284610684565b915081905092915050565b7f46756e6374696f6e2063616c6c20726576657274656400000000000000000000600082015250565b600061070260168361040c565b915061070d826106cc565b602082019050919050565b60006020820190508181036000830152610731816106f5565b905091905056fea26469706673582212207bb9c9ffbef5fbdb6a396f9c4e1962581051cafee1ecbf4367476185b9bdaadd64736f6c63430008130033"));
  //   const Bytes delegatedBytecode = Utils::makeBytes(bytes::hex("0x60806040526040518060400160405280600681526020017f416c666163650000000000000000000000000000000000000000000000000000815250600090816200004a919062000340565b503480156200005857600080fd5b5060405162000caa38038062000caa83398181016040528101906200007e919062000491565b80600160006101000a81548173ffffffffffffffffffffffffffffffffffffffff021916908373ffffffffffffffffffffffffffffffffffffffff16021790555050620004c3565b600081519050919050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052604160045260246000fd5b7f4e487b7100000000000000000000000000000000000000000000000000000000600052602260045260246000fd5b600060028204905060018216806200014857607f821691505b6020821081036200015e576200015d62000100565b5b50919050565b60008190508160005260206000209050919050565b60006020601f8301049050919050565b600082821b905092915050565b600060088302620001c87fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff8262000189565b620001d4868362000189565b95508019841693508086168417925050509392505050565b6000819050919050565b6000819050919050565b6000620002216200021b6200021584620001ec565b620001f6565b620001ec565b9050919050565b6000819050919050565b6200023d8362000200565b620002556200024c8262000228565b84845462000196565b825550505050565b600090565b6200026c6200025d565b6200027981848462000232565b505050565b5b81811015620002a1576200029560008262000262565b6001810190506200027f565b5050565b601f821115620002f057620002ba8162000164565b620002c58462000179565b81016020851015620002d5578190505b620002ed620002e48562000179565b8301826200027e565b50505b505050565b600082821c905092915050565b60006200031560001984600802620002f5565b1980831691505092915050565b600062000330838362000302565b9150826002028217905092915050565b6200034b82620000c6565b67ffffffffffffffff811115620003675762000366620000d1565b5b6200037382546200012f565b62000380828285620002a5565b600060209050601f831160018114620003b85760008415620003a3578287015190505b620003af858262000322565b8655506200041f565b601f198416620003c88662000164565b60005b82811015620003f257848901518255600182019150602085019450602081019050620003cb565b868310156200041257848901516200040e601f89168262000302565b8355505b6001600288020188555050505b505050505050565b600080fd5b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b600062000459826200042c565b9050919050565b6200046b816200044c565b81146200047757600080fd5b50565b6000815190506200048b8162000460565b92915050565b600060208284031215620004aa57620004a962000427565b5b6000620004ba848285016200047a565b91505092915050565b6107d780620004d36000396000f3fe608060405234801561001057600080fd5b50600436106100575760003560e01c8063368b87721461005c578063893d20e814610078578063ce6d41de14610096578063d129b79a146100b4578063e7663079146100d2575b600080fd5b61007660048036038101906100719190610326565b6100f0565b005b610080610147565b60405161008d91906103b4565b60405180910390f35b61009e610171565b6040516100ab919061045f565b60405180910390f35b6100bc610203565b6040516100c9919061045f565b60405180910390f35b6100da610291565b6040516100e791906103b4565b60405180910390f35b8181600091826101019291906106d1565b5033600160006101000a81548173ffffffffffffffffffffffffffffffffffffffff021916908373ffffffffffffffffffffffffffffffffffffffff1602179055505050565b6000600160009054906101000a900473ffffffffffffffffffffffffffffffffffffffff16905090565b606060008054610180906104ea565b80601f01602080910402602001604051908101604052809291908181526020018280546101ac906104ea565b80156101f95780601f106101ce576101008083540402835291602001916101f9565b820191906000526020600020905b8154815290600101906020018083116101dc57829003601f168201915b5050505050905090565b60008054610210906104ea565b80601f016020809104026020016040519081016040528092919081815260200182805461023c906104ea565b80156102895780601f1061025e57610100808354040283529160200191610289565b820191906000526020600020905b81548152906001019060200180831161026c57829003601f168201915b505050505081565b600160009054906101000a900473ffffffffffffffffffffffffffffffffffffffff1681565b600080fd5b600080fd5b600080fd5b600080fd5b600080fd5b60008083601f8401126102e6576102e56102c1565b5b8235905067ffffffffffffffff811115610303576103026102c6565b5b60208301915083600182028301111561031f5761031e6102cb565b5b9250929050565b6000806020838503121561033d5761033c6102b7565b5b600083013567ffffffffffffffff81111561035b5761035a6102bc565b5b610367858286016102d0565b92509250509250929050565b600073ffffffffffffffffffffffffffffffffffffffff82169050919050565b600061039e82610373565b9050919050565b6103ae81610393565b82525050565b60006020820190506103c960008301846103a5565b92915050565b600081519050919050565b600082825260208201905092915050565b60005b838110156104095780820151818401526020810190506103ee565b60008484015250505050565b6000601f19601f8301169050919050565b6000610431826103cf565b61043b81856103da565b935061044b8185602086016103eb565b61045481610415565b840191505092915050565b600060208201905081810360008301526104798184610426565b905092915050565b600082905092915050565b7f4e487b7100000000000000000000000000000000000000000000000000000000600052604160045260246000fd5b7f4e487b7100000000000000000000000000000000000000000000000000000000600052602260045260246000fd5b6000600282049050600182168061050257607f821691505b602082108103610515576105146104bb565b5b50919050565b60008190508160005260206000209050919050565b60006020601f8301049050919050565b600082821b905092915050565b60006008830261057d7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff82610540565b6105878683610540565b95508019841693508086168417925050509392505050565b6000819050919050565b6000819050919050565b60006105ce6105c96105c48461059f565b6105a9565b61059f565b9050919050565b6000819050919050565b6105e8836105b3565b6105fc6105f4826105d5565b84845461054d565b825550505050565b600090565b610611610604565b61061c8184846105df565b505050565b5b8181101561064057610635600082610609565b600181019050610622565b5050565b601f821115610685576106568161051b565b61065f84610530565b8101602085101561066e578190505b61068261067a85610530565b830182610621565b50505b505050565b600082821c905092915050565b60006106a86000198460080261068a565b1980831691505092915050565b60006106c18383610697565b9150826002028217905092915050565b6106db8383610481565b67ffffffffffffffff8111156106f4576106f361048c565b5b6106fe82546104ea565b610709828285610644565b6000601f8311600181146107385760008415610726578287013590505b61073085826106b5565b865550610798565b601f1984166107468661051b565b60005b8281101561076e57848901358255600182019150602085019450602081019050610749565b8683101561078b5784890135610787601f891682610697565b8355505b6001600288020188555050505b5050505050505056fea26469706673582212204d0495ba5050deed7ead9ed3191f798cb26ec86deac8246cd32b297fec3664cb64736f6c634300081300330000000000000000000000009fc12574abe3e595c73b6d4380762f232507aeeb"));

  //   const Address delegatorAddress = env.executor.execute(EncodedCreateMessage(accountAddress, gas, value, delegatorBytecode));
  //   account.nonce++;

  //   const Address delegatedAddress = env.executor.execute(EncodedCreateMessage(accountAddress, gas, value, delegatedBytecode));
  //   account.nonce++;

  //   Bytes input;
  //   auto functor = ABI::FunctorEncoder::encode<Address, std::string>("delegateTo");
  //   Utils::appendBytes(input, UintConv::uint32ToBytes(functor.value));
  //   Utils::appendBytes(input, ABI::Encoder::encodeData<Address, std::string>(delegatedAddress, std::string("cometa")));

  //   std::cout << "\n\n";
  //   std::cout << "account address: " << accountAddress.hex(true) << "\n";
  //   std::cout << "delegator address: " << delegatorAddress.hex(true) << "\n";
  //   std::cout << "delegated address: " << delegatedAddress.hex(true) << "\n\n";

  //   env.executor.execute(EncodedCallMessage(accountAddress, delegatorAddress, gas, value, input));
  // }
}

namespace TEvmCallKindTotality {
  struct ProbeHandler {
    unsigned calls = 0;

    Bytes onMessage(concepts::CallMessage auto&&) {
      ++calls;
      return Bytes{0x5a};
    }

    Address onMessage(concepts::CreateMessage auto&&) {
      ++calls;
      return Address{};
    }
  };

  struct Fixture {
    ExecutionContext::Storage storage;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    ExecutionContext context;
    ProbeHandler handler;
    EvmContractExecutor executor;

    Fixture()
      : context(ExecutionContext::Builder()
          .storage(storage).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
          .blockGasLimit(1000000).blockNumber(1).blockTimestamp(1).txIndex(0)
          .blockCoinbase(Address{}).txOrigin(ORIGIN_ADDRESS)
          .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0))
          .build()),
        executor(AnyEncodedMessageHandler::from(handler), context, nullptr, IndexingMode::RPC_TRACE) {
      storage.emplace(StorageKey{ORIGIN_ADDRESS, Hash{}}, sentinelStorageValue());
      accounts.emplace(ORIGIN_ADDRESS, NonNullUniquePtr<Account>(uint256_t(17), uint64_t(3)));
    }

    static Hash sentinelStorageValue() { return Utils::sha3(Bytes{0x42}); }

    bool unchanged() const {
      const auto slot = storage.find(StorageKey{ORIGIN_ADDRESS, Hash{}});
      const auto account = accounts.find(ORIGIN_ADDRESS);
      return handler.calls == 0 && storage.size() == 1 && slot != storage.end() &&
        slot->second == sentinelStorageValue() && accounts.size() == 1 &&
        account != accounts.end() && account->second->balance == uint256_t(17) &&
        account->second->nonce == 3 && account->second->codeHash == Hash{} &&
        account->second->code == nullptr &&
        account->second->contractType == ContractType::NOT_A_CONTRACT &&
        contracts.empty() && evmContracts.empty() && context.getEvents().empty();
    }
  };

  evmc_message message(evmc_call_kind kind) {
    evmc_message msg{};
    msg.kind = kind;
    msg.gas = 12345;
    msg.sender = bytes::cast<evmc_address>(ORIGIN_ADDRESS);
    msg.recipient = bytes::cast<evmc_address>(ORIGIN_ADDRESS);
    msg.code_address = bytes::cast<evmc_address>(ORIGIN_ADDRESS);
    msg.value.bytes[31] = 5;
    return msg;
  }

  int rejectedKindCode(Fixture& fixture, evmc_call_kind kind) {
    auto msg = message(kind);
    evmc_status_code firstStatus = EVMC_SUCCESS;
    for (int repeat = 0; repeat < 2; ++repeat) {
      const auto result = fixture.executor.call(msg);
      if (result.status_code != EVMC_FAILURE) return 10;
      if (result.gas_left != 0) return 11;
      if (result.gas_refund != 0) return 12;
      if (result.output_size != 0) return 13;
      if (result.output_data != nullptr) return 16;
      if (!fixture.unchanged()) return 14;
      if (repeat == 1 && result.status_code != firstStatus) return 15;
      firstStatus = result.status_code;
    }
    return 0;
  }

  void requireRejectedInChild(evmc_call_kind kind) {
    Fixture fixture; // Prove setup succeeds before isolating a potentially aborting call.
    REQUIRE(fixture.unchanged());
    const pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
      int code = 20;
      try {
        code = rejectedKindCode(fixture, kind);
      } catch (...) {
        code = 21;
      }
      ::_exit(code);
    }

    int status = 0;
    bool reaped = false;
    for (int attempt = 0; attempt < 500; ++attempt) {
      const pid_t observed = ::waitpid(child, &status, WNOHANG);
      if (observed == child) { reaped = true; break; }
      if (observed == -1 && errno != EINTR) break;
      ::usleep(10000);
    }
    if (!reaped) {
      ::kill(child, SIGKILL);
      ::waitpid(child, &status, 0);
    }
    CAPTURE(kind);
    CAPTURE(status);
    REQUIRE(reaped);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    REQUIRE(fixture.unchanged());
  }
}

TEST_CASE(
  "EVM host rejects the retired EOFCREATE kind without effects",
  "[unit][contract][evmcontractexecutor][evmc-kind-totality]"
) {
  constexpr auto retiredEofCreate = static_cast<evmc_call_kind>(5);
  TEvmCallKindTotality::requireRejectedInChild(retiredEofCreate);
}

TEST_CASE(
  "EVM host rejects future call kind 6 without effects",
  "[unit][contract][evmcontractexecutor][evmc-kind-totality]"
) {
  TEvmCallKindTotality::requireRejectedInChild(static_cast<evmc_call_kind>(6));
}

TEST_CASE(
  "EVM host rejects future call kind 7 without effects",
  "[unit][contract][evmcontractexecutor][evmc-kind-totality]"
) {
  TEvmCallKindTotality::requireRejectedInChild(static_cast<evmc_call_kind>(7));
}

TEST_CASE(
  "EVM host retains direct dispatch for supported call kinds",
  "[unit][contract][evmcontractexecutor][evmc-kind-totality]"
) {
  using namespace TEvmCallKindTotality;
  Fixture fixture;
  evmc_call_kind kind = EVMC_CALL;
  bool isCreate = false;
  bool isStatic = false;
  SECTION("CALL") { kind = EVMC_CALL; }
  SECTION("STATICCALL") { kind = EVMC_CALL; isStatic = true; }
  SECTION("DELEGATECALL") { kind = EVMC_DELEGATECALL; }
  SECTION("CALLCODE") { kind = EVMC_CALLCODE; }
  SECTION("CREATE") { kind = EVMC_CREATE; isCreate = true; }
  SECTION("CREATE2") { kind = EVMC_CREATE2; isCreate = true; }
  auto msg = message(kind);
  if (isStatic) msg.flags = EVMC_STATIC;
  const auto result = fixture.executor.call(msg);
  REQUIRE(result.status_code == EVMC_SUCCESS);
  REQUIRE(result.gas_left == msg.gas);
  REQUIRE(result.gas_refund == 0);
  REQUIRE(fixture.handler.calls == 1);
  if (isCreate) {
    REQUIRE(result.output_size == 0);
  } else {
    REQUIRE(result.output_size == 1);
    REQUIRE(result.output_data != nullptr);
    REQUIRE(result.output_data[0] == 0x5a);
  }
}

TEST_CASE("EVM account callbacks preserve absent and present-empty membership",
          "[unit][contract][account-presence]") {
  TEvmCallKindTotality::Fixture fixture;
  const Address absent = bytes::hex("0x3000000000000000000000000000000000000001");
  const Address empty = bytes::hex("0x3000000000000000000000000000000000000002");
  fixture.accounts.emplace(empty, Account{});
  const Bytes emptyBefore = fixture.accounts.at(empty)->serialize();
  const auto evmcAbsent = bytes::cast<evmc_address>(absent);
  const auto evmcEmpty = bytes::cast<evmc_address>(empty);
  uint8_t buffer[1]{};

  REQUIRE_FALSE(fixture.executor.account_exists(evmcAbsent));
  REQUIRE(fixture.executor.account_exists(evmcEmpty));
  REQUIRE(fixture.executor.get_balance(evmcAbsent) == evmc::uint256be{});
  REQUIRE(fixture.executor.get_code_size(evmcAbsent) == 0);
  REQUIRE(fixture.executor.get_code_hash(evmcAbsent) == evmc::bytes32{});
  REQUIRE(fixture.executor.copy_code(evmcAbsent, 0, buffer, sizeof(buffer)) == 0);
  // Existing no-code hash semantics are covered by code-introspection parity.
  (void)fixture.executor.get_code_hash(evmcEmpty);
  REQUIRE_FALSE(fixture.executor.account_exists(evmcAbsent));
  REQUIRE(fixture.executor.account_exists(evmcEmpty));
  REQUIRE_FALSE(fixture.accounts.contains(absent));
  REQUIRE(fixture.accounts.at(empty)->serialize() == emptyBefore);
  REQUIRE(fixture.storage.size() == 1);
  REQUIRE(fixture.evmContracts.empty());
  REQUIRE(fixture.context.getEvents().empty());
}


TEST_CASE("EVM creation journals account, code, and object presence",
          "[unit][contract][account-presence]") {
  MockedEnvironment env;
  env.accounts.emplace(ORIGIN_ADDRESS, Account(100, 3));
  const Bytes creatorBefore = env.accounts.at(ORIGIN_ADDRESS)->serialize();
  // Return one runtime byte; empty runtime leaves a nonce-1 noncontract account.
  const Bytes initCode{0x60, 0x00, 0x60, 0x00, 0x53,
                       0x60, 0x01, 0x60, 0x00, 0xf3};
  const uint256_t value = 0;
  Gas gas(1'000'000);
  EncodedCreateMessage message(ORIGIN_ADDRESS, gas, value, initCode);
  Address created;

  {
    auto checkpoint = env.context.checkpoint();
    created = env.executor.execute(message);
    REQUIRE(env.accounts.contains(created));
    REQUIRE(env.accounts.at(created)->contractType == ContractType::EVM);
    REQUIRE(env.accounts.at(created)->nonce == 1);
    REQUIRE(env.contracts.empty());
    REQUIRE(env.evmContracts.contains(env.accounts.at(created)->codeHash));
    checkpoint.revert();
  }

  REQUIRE_FALSE(env.accounts.contains(created));
  REQUIRE(env.contracts.empty());
  REQUIRE(env.evmContracts.empty());
  REQUIRE(env.accounts.at(ORIGIN_ADDRESS)->serialize() == creatorBefore);
  REQUIRE(env.storage.empty());
  REQUIRE(env.context.getEvents().empty());
}

namespace TAccountPresenceHost {
  constexpr Address missingAddress = bytes::hex("0x1292837465564738291011121314151617181920");

  struct Fixture {
    ExecutionContext::Storage storage;
    ExecutionContext::Accounts accounts;
    ExecutionContext::Contracts contracts;
    ExecutionContext::EVMContracts evmContracts;
    ExecutionContext context;
    EvmContractExecutor executor;

    Fixture()
      : context(ExecutionContext::Builder()
          .storage(storage).accounts(accounts).contracts(contracts).evmContracts(evmContracts)
          .blockGasLimit(1000000).blockNumber(1).blockTimestamp(1).txIndex(0)
          .blockCoinbase(Address{}).txOrigin(ORIGIN_ADDRESS)
          .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0))
          .build()),
        executor(context, nullptr, IndexingMode::RPC_TRACE) {}
  };
}

TEST_CASE(
  "EVM host account observations preserve missing membership",
  "[unit][contract][account-presence]"
) {
  using namespace TAccountPresenceHost;
  Fixture fixture;
  const auto address = bytes::cast<evmc::address>(missingAddress);
  REQUIRE_FALSE(fixture.accounts.contains(missingAddress));
  REQUIRE_FALSE(fixture.executor.account_exists(address));

  SECTION("balance") {
    REQUIRE(fixture.executor.get_balance(address) == evmc::uint256be{});
  }
  SECTION("code size") {
    REQUIRE(fixture.executor.get_code_size(address) == 0);
  }
  SECTION("code hash") {
    REQUIRE(fixture.executor.get_code_hash(address) == evmc::bytes32{});
  }
  SECTION("code copy") {
    uint8_t buffer[3]{0x91, 0x92, 0x93};
    REQUIRE(fixture.executor.copy_code(address, 0, buffer, sizeof(buffer)) == 0);
    REQUIRE(buffer[0] == 0x91);
    REQUIRE(buffer[1] == 0x92);
    REQUIRE(buffer[2] == 0x93);
  }

  REQUIRE_FALSE(fixture.accounts.contains(missingAddress));
  REQUIRE(fixture.accounts.empty());
  REQUIRE(fixture.storage.empty());
  REQUIRE(fixture.contracts.empty());
  REQUIRE(fixture.evmContracts.empty());
  REQUIRE(fixture.context.getEvents().empty());
}

TEST_CASE(
  "EVM host account observations preserve existing empty membership",
  "[unit][contract][account-presence]"
) {
  using namespace TAccountPresenceHost;
  Fixture fixture;
  fixture.accounts.emplace(missingAddress, NonNullUniquePtr<Account>());
  const auto address = bytes::cast<evmc::address>(missingAddress);
  REQUIRE(fixture.executor.account_exists(address));
  REQUIRE(fixture.executor.get_balance(address) == evmc::uint256be{});
  REQUIRE(fixture.executor.get_code_size(address) == 0);
  // Observe the callback without selecting no-code account hash semantics.
  (void)fixture.executor.get_code_hash(address);
  REQUIRE(fixture.accounts.contains(missingAddress));
  REQUIRE(fixture.accounts.size() == 1);
  const auto& account = *fixture.accounts.at(missingAddress);
  REQUIRE(account.balance == uint256_t(0));
  REQUIRE(account.nonce == 0);
  REQUIRE(account.codeHash == Hash{});
  REQUIRE(account.code == nullptr);
  REQUIRE(account.contractType == ContractType::NOT_A_CONTRACT);
}

TEST_CASE(
  "EVM static call to missing code leaves destination absent",
  "[unit][contract][account-presence]"
) {
  MockedEnvironment env;
  env.accounts.emplace(ORIGIN_ADDRESS, NonNullUniquePtr<Account>(uint256_t(17), uint64_t(3)));
  REQUIRE_FALSE(env.accounts.contains(TAccountPresenceHost::missingAddress));
  Gas gas(100000);
  EncodedStaticCallMessage message(ORIGIN_ADDRESS, TAccountPresenceHost::missingAddress, gas, Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.empty());
  REQUIRE_FALSE(env.accounts.contains(TAccountPresenceHost::missingAddress));
  REQUIRE(env.accounts.size() == 1);
  REQUIRE(env.accounts.at(ORIGIN_ADDRESS)->balance == uint256_t(17));
  REQUIRE(env.accounts.at(ORIGIN_ADDRESS)->nonce == 3);
  REQUIRE(env.storage.empty());
  REQUIRE(env.evmContracts.empty());
  REQUIRE(env.context.getEvents().empty());
}

TEST_CASE("EVM balance and code opcodes leave observed account absent",
          "[unit][contract][account-presence]") {
  MockedEnvironment env;
  const Address contract = bytes::hex("0x4300000000000000000000000000000000000001");
  const Address observed = bytes::hex("0x4300000000000000000000000000000000000002");
  Bytes runtime;
  for (const uint8_t opcode : {uint8_t(0x31), uint8_t(0x3b), uint8_t(0x3f)}) {
    runtime.push_back(0x73); // PUSH20 observed address
    runtime.insert(runtime.end(), observed.begin(), observed.end());
    runtime.push_back(opcode); // BALANCE, EXTCODESIZE, EXTCODEHASH
    runtime.push_back(0x50); // POP
  }
  runtime.push_back(0x00); // STOP
  auto code = std::make_shared<Bytes>(runtime);
  Account deployed;
  deployed.contractType = ContractType::EVM;
  deployed.code = code;
  deployed.codeHash = Utils::sha3(runtime);
  env.accounts.emplace(contract, std::move(deployed));
  env.evmContracts.emplace(Utils::sha3(runtime), code);
  const Bytes contractBefore = env.accounts.at(contract)->serialize();
  Gas gas(1'000'000);
  const Bytes input;
  EncodedStaticCallMessage message(ORIGIN_ADDRESS, contract, gas, input);

  REQUIRE_FALSE(env.accounts.contains(observed));
  REQUIRE(env.executor.execute(message).empty());
  REQUIRE_FALSE(env.accounts.contains(observed));
  REQUIRE(env.accounts.size() == 1);
  REQUIRE(env.accounts.at(contract)->serialize() == contractBefore);
  REQUIRE(env.storage.empty());
  REQUIRE(env.contracts.empty());
  REQUIRE(env.evmContracts.size() == 1);
  REQUIRE(env.context.getEvents().empty());
}

namespace TCodeParityEdge {
  using Env = MockedEnvironment<NoOpObserver>;

  void deployEvm(Env& env, const Address& address, const Bytes& runtime) {
    auto code = std::make_shared<Bytes>(runtime);
    Account account;
    account.contractType = ContractType::EVM;
    account.code = code;
    account.codeHash = Utils::sha3(runtime);
    env.accounts.emplace(address, std::move(account));
    env.evmContracts.emplace(Utils::sha3(runtime), code);
  }

  void expectCopy(EvmContractExecutor& executor, const Address& address,
                  const Bytes& expected, size_t offset, size_t requested) {
    std::array<uint8_t, 64> buffer;
    buffer.fill(0xa5);
    const size_t count = executor.copy_code(bytes::cast<evmc_address>(address),
                                            offset, buffer.data(), requested);
    const size_t wanted = offset < expected.size()
      ? std::min(requested, expected.size() - offset) : 0;
    INFO("offset=" << offset << " requested=" << requested);
    CHECK(count == wanted);
    for (size_t i = 0; i < wanted; ++i) {
      CHECK(buffer[i] == expected[offset + i]);
    }
    for (size_t i = wanted; i < buffer.size(); ++i) {
      CHECK(buffer[i] == 0xa5);
    }
  }

  Bytes copyProgram(const Address& target, uint8_t offset, uint8_t count) {
    Bytes runtime{0x60, count, 0x60, offset, 0x60, 0x00, 0x73};
    runtime.insert(runtime.end(), target.begin(), target.end());
    runtime.insert(runtime.end(), {0x3c, 0x60, 0x20, 0x60, 0x00, 0xf3});
    return runtime;
  }

  Bytes codeHashProgram(const Address& target) {
    Bytes runtime{0x73};
    runtime.insert(runtime.end(), target.begin(), target.end());
    runtime.insert(runtime.end(), {0x3f, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3});
    return runtime;
  }
}

TEST_CASE("EVM callback copies exact code slices and preserves state",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address target = bytes::hex("0x9400000000000000000000000000000000000001");
  const Bytes runtime{0x60, 0x7e, 0x60, 0x2a, 0x01, 0x00};
  deployEvm(env, target, runtime);
  const Bytes before = env.accounts.at(target)->serialize();
  const auto evmcTarget = bytes::cast<evmc_address>(target);
  CHECK(env.executor.account_exists(evmcTarget));
  CHECK(env.executor.get_code_size(evmcTarget) == runtime.size());
  CHECK(env.executor.get_code_hash(evmcTarget) == bytes::cast<evmc::bytes32>(Utils::sha3(runtime)));
  expectCopy(env.executor, target, runtime, 0, 32);
  expectCopy(env.executor, target, runtime, 2, 3);
  expectCopy(env.executor, target, runtime, runtime.size() - 1, 8);
  expectCopy(env.executor, target, runtime, runtime.size(), 8);
  expectCopy(env.executor, target, runtime, std::numeric_limits<size_t>::max(), 8);
  CHECK(env.executor.copy_code(evmcTarget, 0, nullptr, 0) == 0);
  CHECK(env.accounts.size() == 1);
  CHECK(env.accounts.at(target)->serialize() == before);
  CHECK(env.storage.empty());
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.size() == 1);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVMC static host callbacks reject mutation and restore the caller frame", "[unit][static-capability]") {
  MockedEnvironment env;
  const auto address = bytes::cast<evmc::address>(ORIGIN_ADDRESS);
  evmc::bytes32 slot{};
  evmc::bytes32 value{};
  value.bytes[31] = 1;
  {
    ExecutionContext::ReadOnlyFrame frame(env.context, true);
    CHECK(env.executor.set_storage(address, slot, value) == EVMC_STORAGE_ASSIGNED);
    CHECK_NOTHROW(env.executor.set_transient_storage(address, slot, value));
    CHECK_NOTHROW(env.executor.emit_log(address, nullptr, 0, nullptr, 0));
    CHECK(env.storage.empty());
    CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
    CHECK(env.context.getEvents().empty());
  }
  CHECK_FALSE(env.context.isReadOnly());
  // The read-only frame above returns ASSIGNED without storing, so this is a
  // first-time write with original == current == 0 and new != 0: EVMC classifies
  // that transition as ADDED, not MODIFIED.
  CHECK(env.executor.set_storage(address, slot, value) == EVMC_STORAGE_ADDED);
  CHECK(env.context.retrieve(ORIGIN_ADDRESS, bytes::cast<Hash>(slot)) == bytes::cast<Hash>(value));
}

TEST_CASE("EVMC log callback faults remain inside noexcept boundary", "[unit][static-capability]") {
  const pid_t child = fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    alarm(8);
    try {
      MockedEnvironment env;
      const auto address = bytes::cast<evmc::address>(ORIGIN_ADDRESS);
      env.executor.emit_log(address, nullptr, 0, nullptr, std::numeric_limits<size_t>::max());
      _exit(env.context.getEvents().empty() ? 0 : 42);
    } catch (...) {
      _exit(43);
    }
  }
  int status = 0;
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited == -1 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("Native callback copies literal synthetic code slices",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address target = bytes::hex("0x9400000000000000000000000000000000000002");
  env.context.addContract(target, std::make_unique<BaseContract>("ProofNative", target, ORIGIN_ADDRESS, 1));
  env.context.commit();
  const std::string literal = "PrecompileContract-ProofNative";
  const Bytes expected(literal.begin(), literal.end());
  const Bytes before = env.accounts.at(target)->serialize();
  const auto evmcTarget = bytes::cast<evmc_address>(target);
  CHECK(env.executor.account_exists(evmcTarget));
  CHECK(env.executor.get_code_size(evmcTarget) == expected.size());
  CHECK(env.executor.get_code_hash(evmcTarget) == bytes::cast<evmc::bytes32>(Utils::sha3(expected)));
  expectCopy(env.executor, target, expected, 0, 64);
  expectCopy(env.executor, target, expected, 5, 8);
  expectCopy(env.executor, target, expected, expected.size() - 1, 8);
  expectCopy(env.executor, target, expected, expected.size(), 8);
  expectCopy(env.executor, target, expected, std::numeric_limits<size_t>::max(), 8);
  CHECK(env.executor.copy_code(evmcTarget, 0, nullptr, 0) == 0);
  CHECK(env.accounts.size() == 1);
  CHECK(env.accounts.at(target)->serialize() == before);
  CHECK(env.contracts.size() == 1);
  CHECK(env.storage.empty());
  CHECK(env.evmContracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("Absent empty and funded EOA code queries keep membership",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address absent = bytes::hex("0x9400000000000000000000000000000000000003");
  const Address empty = bytes::hex("0x9400000000000000000000000000000000000004");
  const Address funded = bytes::hex("0x9400000000000000000000000000000000000005");
  const Hash emptyCodeHash = bytes::hex("0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
  env.accounts.emplace(empty, Account{});
  env.accounts.emplace(funded, Account(17, 0));
  const Bytes emptyBefore = env.accounts.at(empty)->serialize();
  const Bytes fundedBefore = env.accounts.at(funded)->serialize();
  const auto evmcAbsent = bytes::cast<evmc_address>(absent);
  const auto evmcEmpty = bytes::cast<evmc_address>(empty);
  const auto evmcFunded = bytes::cast<evmc_address>(funded);
  CHECK_FALSE(env.executor.account_exists(evmcAbsent));
  CHECK(env.executor.get_code_size(evmcAbsent) == 0);
  CHECK(env.executor.get_code_hash(evmcAbsent) == evmc::bytes32{});
  expectCopy(env.executor, absent, Bytes{}, 0, 8);
  CHECK(env.executor.account_exists(evmcEmpty));
  CHECK(env.executor.get_code_size(evmcEmpty) == 0);
  expectCopy(env.executor, empty, Bytes{}, 0, 8);
  CHECK(env.executor.account_exists(evmcFunded));
  CHECK(env.executor.get_code_size(evmcFunded) == 0);
  CHECK(env.executor.get_code_hash(evmcFunded) == bytes::cast<evmc::bytes32>(emptyCodeHash));
  expectCopy(env.executor, funded, Bytes{}, 0, 8);
  CHECK(env.accounts.size() == 2);
  CHECK_FALSE(env.accounts.contains(absent));
  CHECK(env.accounts.at(empty)->serialize() == emptyBefore);
  CHECK(env.accounts.at(funded)->serialize() == fundedBefore);
  CHECK(env.storage.empty());
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM opcode code copy returns partial bytes with zero tail",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address target = bytes::hex("0x9400000000000000000000000000000000000006");
  const Address caller = bytes::hex("0x9400000000000000000000000000000000000007");
  const Bytes targetCode{0x60, 0x7e, 0x60, 0x2a, 0x01, 0x00};
  deployEvm(env, target, targetCode);
  deployEvm(env, caller, copyProgram(target, 2, 8));
  const Bytes targetBefore = env.accounts.at(target)->serialize();
  const Bytes callerBefore = env.accounts.at(caller)->serialize();
  Gas gas(1'000'000);
  const Bytes input;
  EncodedStaticCallMessage message(ORIGIN_ADDRESS, caller, gas, input);
  const Bytes output = env.executor.execute(message);
  Bytes expected(32, 0);
  std::copy(targetCode.begin() + 2, targetCode.end(), expected.begin());
  CHECK(output == expected);
  CHECK(env.accounts.size() == 2);
  CHECK(env.accounts.at(target)->serialize() == targetBefore);
  CHECK(env.accounts.at(caller)->serialize() == callerBefore);
  CHECK(env.storage.empty());
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.size() == 2);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("Native opcode code copy preserves literal ABI bytes",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address target = bytes::hex("0x9400000000000000000000000000000000000008");
  const Address caller = bytes::hex("0x9400000000000000000000000000000000000009");
  env.context.addContract(target, std::make_unique<BaseContract>("ProofNative", target, ORIGIN_ADDRESS, 1));
  env.context.commit();
  const std::string literal = "PrecompileContract-ProofNative";
  const Bytes synthetic(literal.begin(), literal.end());
  deployEvm(env, caller, copyProgram(target, 5, 8));
  const Bytes targetBefore = env.accounts.at(target)->serialize();
  const Bytes callerBefore = env.accounts.at(caller)->serialize();
  Gas gas(1'000'000);
  const Bytes input;
  EncodedStaticCallMessage message(ORIGIN_ADDRESS, caller, gas, input);
  const Bytes output = env.executor.execute(message);
  Bytes expected(32, 0);
  std::copy_n(synthetic.begin() + 5, 8, expected.begin());
  CHECK(output == expected);
  CHECK(env.accounts.size() == 2);
  CHECK(env.accounts.at(target)->serialize() == targetBefore);
  CHECK(env.accounts.at(caller)->serialize() == callerBefore);
  CHECK(env.contracts.size() == 1);
  CHECK(env.storage.empty());
  CHECK(env.evmContracts.size() == 1);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("Prague EXTCODEHASH separates funded EOA and absence",
          "[unit][contract][code-parity-edge]") {
  using namespace TCodeParityEdge;
  Env env;
  const Address funded = bytes::hex("0x940000000000000000000000000000000000000a");
  const Address absent = bytes::hex("0x940000000000000000000000000000000000000b");
  const Address fundedProbe = bytes::hex("0x940000000000000000000000000000000000000c");
  const Address absentProbe = bytes::hex("0x940000000000000000000000000000000000000d");
  const Hash emptyCodeHash = bytes::hex("0xc5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
  env.accounts.emplace(funded, Account(17, 0));
  deployEvm(env, fundedProbe, codeHashProgram(funded));
  deployEvm(env, absentProbe, codeHashProgram(absent));
  const Bytes fundedBefore = env.accounts.at(funded)->serialize();
  const Bytes fundedProbeBefore = env.accounts.at(fundedProbe)->serialize();
  const Bytes absentProbeBefore = env.accounts.at(absentProbe)->serialize();
  const Bytes input;
  Gas firstGas(1'000'000);
  EncodedStaticCallMessage first(ORIGIN_ADDRESS, fundedProbe, firstGas, input);
  CHECK(env.executor.execute(first) == Bytes(emptyCodeHash.begin(), emptyCodeHash.end()));
  Gas secondGas(1'000'000);
  EncodedStaticCallMessage second(ORIGIN_ADDRESS, absentProbe, secondGas, input);
  CHECK(env.executor.execute(second) == Bytes(32, 0));
  CHECK_FALSE(env.accounts.contains(absent));
  CHECK(env.accounts.size() == 3);
  CHECK(env.accounts.at(funded)->serialize() == fundedBefore);
  CHECK(env.accounts.at(fundedProbe)->serialize() == fundedProbeBefore);
  CHECK(env.accounts.at(absentProbe)->serialize() == absentProbeBefore);
  CHECK(env.storage.empty());
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.size() == 2);
  CHECK(env.context.getEvents().empty());
}

namespace TTransientJournal {
  evmc::bytes32 word(uint8_t value) {
    evmc::bytes32 result{};
    result.bytes[31] = value;
    return result;
  }

  evmc::address addressOf(const Address& address) {
    return bytes::cast<evmc::address>(address);
  }

  // The regression baseline is the unmodified earlier source and has no
  // fault-injection seam. This dependent feature check keeps one byte-identical
  // test translation unit compiling against both trees. The behavioral
  // overwrite and checkpoint oracles below never depend on the seam and fail
  // on the baseline; only the deterministic fault-injection case is skipped
  // when the seam is absent.
  template<typename Context>
  concept HasTransientFaultHooks = requires { typename Context::TransientFaultPoint; };

  template<typename Context>
  void armTransientFault(const Context& context, int point) {
    if constexpr (HasTransientFaultHooks<Context>) {
      using Point = typename Context::TransientFaultPoint;
      context.armTransientFault(static_cast<Point>(point));
    }
  }

  template<typename Context>
  bool hasTransientFault(const Context& context) {
    if constexpr (HasTransientFaultHooks<Context>) {
      return context.hasTransientFault();
    } else {
      return false;
    }
  }

  constexpr int journalPushFault = 1;
  constexpr int mapAssignFault = 2;
  constexpr int retrieveFault = 3;
}

TEST_CASE("Transient storage direct writes overwrite including zero",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const auto other = addressOf(bytes::hex("0x9500000000000000000000000000000000000002"));
  const evmc::bytes32 slot{};
  const evmc::bytes32 otherSlot = word(1);

  env.executor.set_transient_storage(address, slot, word(1));
  CHECK(env.executor.get_transient_storage(address, slot) == word(1));
  env.executor.set_transient_storage(address, slot, word(2));
  CHECK(env.executor.get_transient_storage(address, slot) == word(2));
  // A zero word is a real latest write, not an insertion miss.
  env.executor.set_transient_storage(address, slot, evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});

  // Keys are the storage address plus slot, so delegate recipient ownership
  // and distinct slots never alias.
  env.executor.set_transient_storage(other, slot, word(7));
  env.executor.set_transient_storage(address, otherSlot, word(8));
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(other, slot) == word(7));
  CHECK(env.executor.get_transient_storage(address, otherSlot) == word(8));
  CHECK(env.executor.get_transient_storage(other, otherSlot) == evmc::bytes32{});
  CHECK(env.storage.empty()); // Transient words never enter persistent storage.
}

TEST_CASE("Transient storage follows nested message checkpoints",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 slot{};

  env.executor.set_transient_storage(address, slot, word(1));
  {
    auto child = env.context.checkpoint();
    env.executor.set_transient_storage(address, slot, word(2));
    CHECK(env.executor.get_transient_storage(address, slot) == word(2));
    child.revert();
  }
  CHECK(env.executor.get_transient_storage(address, slot) == word(1));

  {
    auto child = env.context.checkpoint();
    env.executor.set_transient_storage(address, slot, word(3));
    child.commit();
  }
  CHECK(env.executor.get_transient_storage(address, slot) == word(3));

  {
    auto parent = env.context.checkpoint();
    env.executor.set_transient_storage(address, slot, word(4));
    {
      auto child = env.context.checkpoint();
      env.executor.set_transient_storage(address, slot, word(5));
      child.commit();
    }
    CHECK(env.executor.get_transient_storage(address, slot) == word(5));
    parent.revert(); // A committed child stays revertible by its parent.
  }
  CHECK(env.executor.get_transient_storage(address, slot) == word(3));

  env.context.revert(); // Root abort clears every transient word.
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage clears on both root finalizations",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 slot{};

  env.executor.set_transient_storage(address, slot, word(11));
  env.context.commit();
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});

  env.executor.set_transient_storage(address, slot, word(12));
  env.context.revert();
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage rejects static writes and keeps the caller frame",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 slot{};
  {
    ExecutionContext::ReadOnlyFrame frame(env.context, true);
    CHECK_NOTHROW(env.executor.set_transient_storage(address, slot, word(9)));
    CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
  }
  CHECK_FALSE(env.context.isReadOnly());
  env.executor.set_transient_storage(address, slot, word(9));
  CHECK(env.executor.get_transient_storage(address, slot) == word(9));
}

TEST_CASE("Transient storage deterministic latest-write oracle sequence",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 slot{};
  for (uint16_t i = 0; i < 48; ++i) {
    const auto latest = word(static_cast<uint8_t>(i));
    env.executor.set_transient_storage(address, slot, latest);
    CHECK(env.executor.get_transient_storage(address, slot) == latest);
    {
      auto child = env.context.checkpoint();
      env.executor.set_transient_storage(address, slot, word(static_cast<uint8_t>(i + 128)));
      CHECK(env.executor.get_transient_storage(address, slot) == word(static_cast<uint8_t>(i + 128)));
      child.revert();
    }
    CHECK(env.executor.get_transient_storage(address, slot) == latest);
  }
  env.context.revert();
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});
}

TEST_CASE("EVM TSTORE overwrites and TLOAD observes the latest word",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address contract = bytes::hex("0x9500000000000000000000000000000000000001");
  // TSTORE(0, 1); TSTORE(0, 2); TLOAD(0); MSTORE(0); RETURN(32)
  const Bytes runtime{
    0x60, 0x01, 0x60, 0x00, 0x5d,
    0x60, 0x02, 0x60, 0x00, 0x5d,
    0x60, 0x00, 0x5c, 0x60, 0x00, 0x52,
    0x60, 0x20, 0x60, 0x00, 0xf3
  };
  auto code = std::make_shared<Bytes>(runtime);
  Account account;
  account.contractType = ContractType::EVM;
  account.code = code;
  account.codeHash = Utils::sha3(runtime);
  env.accounts.emplace(contract, std::move(account));
  env.evmContracts.emplace(Utils::sha3(runtime), code);

  Gas gas(1'000'000);
  const Bytes input;
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), input);
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x02);
  for (size_t i = 0; i + 1 < output.size(); ++i) {
    CHECK(output[i] == 0x00);
  }
  CHECK(env.storage.empty()); // TSTORE never becomes persistent storage.
  CHECK(env.evmContracts.size() == 1);
}

namespace TTransientJournal {
  template<typename Env>
  Address installEvm(Env& env, const Address& address, const Bytes& runtime) {
    auto code = std::make_shared<Bytes>(runtime);
    const Hash codeHash = Utils::sha3(runtime);
    Account account;
    account.contractType = ContractType::EVM;
    account.code = code;
    account.codeHash = codeHash;
    env.evmContracts.emplace(codeHash, code);
    env.accounts.emplace(address, std::move(account));
    return address;
  }
}

namespace TEvmCallCode {
  // CALLCODE(gas, codeOwner, value = 7, no args, no ret), then SSTORE(1,
  // success) and RETURN the recipient storage slot 0, which the callee wrote
  // from CALLVALUE. A correct CALLCODE runs the callee code in the recipient's
  // address/storage/balance context and moves no value between accounts.
  Bytes parentRuntime(const Address& codeOwner) {
    Bytes code{
      0x60, 0x00, // retLength
      0x60, 0x00, // retOffset
      0x60, 0x00, // argsLength
      0x60, 0x00, // argsOffset
      0x60, 0x07, // value
      0x73        // PUSH20 codeOwner
    };
    const auto raw = bytes::cast<evmc::address>(codeOwner);
    code.insert(code.end(), raw.bytes, raw.bytes + 20);
    const Bytes tail{
      0x61, 0xff, 0xff,             // gas
      0xf2,                         // CALLCODE
      0x60, 0x01, 0x55,             // SSTORE(1, success)
      0x60, 0x00, 0x54,             // SLOAD(0)
      0x60, 0x00, 0x52,             // MSTORE(0, value)
      0x60, 0x20, 0x60, 0x00, 0xf3  // RETURN(0, 32)
    };
    code.insert(code.end(), tail.begin(), tail.end());
    return code;
  }

  // CALLCODE(gas, target, value = 0, no args, no ret). The stack order is
  // retLength, retOffset, argsLength, argsOffset, value, address, gas.
  Bytes callCodeTo(const Address& target, uint32_t gasLimit) {
    Bytes code{
      0x60, 0x00, // retLength
      0x60, 0x00, // retOffset
      0x60, 0x00, // argsLength
      0x60, 0x00, // argsOffset
      0x60, 0x00, // value
      0x73        // PUSH20 target
    };
    const auto raw = bytes::cast<evmc::address>(target);
    code.insert(code.end(), raw.bytes, raw.bytes + 20);
    code.push_back(0x62); // PUSH3 gas
    code.push_back(uint8_t((gasLimit >> 16) & 0xff));
    code.push_back(uint8_t((gasLimit >> 8) & 0xff));
    code.push_back(uint8_t(gasLimit & 0xff));
    code.push_back(0xf2); // CALLCODE
    return code;
  }

  // CALLVALUE; PUSH0; SSTORE -> slot 0 of the executing context gets the value
  // passed to the frame.
  const Bytes valueWriter{0x34, 0x5f, 0x55, 0x00};

  // CALLER; PUSH0; SSTORE -> the executing context records who called it.
  const Bytes callerWriter{0x33, 0x5f, 0x55, 0x00};

  // ADDRESS; PUSH0; SSTORE -> the executing context records its own address.
  const Bytes addressWriter{0x30, 0x5f, 0x55, 0x00};

  // PUSH0; PUSH0; REVERT.
  const Bytes revertWriter{0x5f, 0x5f, 0xfd};

  // MSTORE at an offset whose memory expansion alone exceeds the forwarded
  // gas, forcing an out-of-gas failure in the CALLCODE frame.
  const Bytes gasBurner{0x60, 0x00, 0x62, 0xff, 0xff, 0xff, 0x52, 0x00};

  Bytes addressWord(const Address& address) {
    const auto raw = bytes::cast<evmc::address>(address);
    Bytes result(32, 0);
    std::copy_n(raw.bytes, 20, result.begin() + 12);
    return result;
  }

  // A reentrant recipient: the first entry marks slot 0 then CALLCODEs the code
  // owner; the owner CALLCODEs the recipient back. The reentered recipient sees
  // the marker and returns, so the recursion is bounded while both frames still
  // execute in the recipient's context. Offset 0x35 is the JUMPDEST below; the
  // JUMPI branches on the marker being nonzero.
  Bytes reentrantRecipientRuntime(const Address& codeOwner) {
    Bytes code{
      0x60, 0x00, 0x54,             // SLOAD(0)
      0x60, 0x35,                   // PUSH1 done
      0x57,                         // JUMPI (taken when slot 0 is nonzero)
      0x60, 0x01, 0x60, 0x00, 0x55  // SSTORE(0, 1)
    };
    const Bytes call = callCodeTo(codeOwner, 0x00030000);
    code.insert(code.end(), call.begin(), call.end());
    const Bytes tail{
      0x60, 0x01, 0x55,             // SSTORE(1, success)
      0x5f, 0x5f, 0xf3,             // RETURN(0, 0)
      0x5b,                         // done: JUMPDEST
      0x5f, 0x5f, 0xf3              // RETURN(0, 0)
    };
    code.insert(code.end(), tail.begin(), tail.end());
    return code;
  }

  Bytes reentrantCodeOwnerRuntime(const Address& recipient) {
    Bytes code = callCodeTo(recipient, 0x0000ffff);
    const Bytes tail{
      0x60, 0x02, 0x55,             // SSTORE(2, success)
      0x00                          // STOP
    };
    code.insert(code.end(), tail.begin(), tail.end());
    return code;
  }
}

TEST_CASE("EVM CALLCODE runs code in the recipient context without moving value [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000c1");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000c2");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, valueWriter);
  env.accounts.at(recipient)->balance = uint256_t(100);
  env.accounts.at(codeOwner)->balance = uint256_t(3);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x07);
  // The callee ran against the recipient's storage, not the code owner's.
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == word(7));
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  // CALLCODE passes the value to the frame but transfers no balance and does
  // not bump either nonce.
  CHECK(env.accounts.at(recipient)->balance == uint256_t(100));
  CHECK(env.accounts.at(codeOwner)->balance == uint256_t(3));
  CHECK(env.accounts.at(recipient)->nonce == 0);
  CHECK(env.accounts.at(codeOwner)->nonce == 0);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.size() == 2);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE reports the recipient as caller [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000c3");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000c4");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, callerWriter);
  // CALLCODE forwards a nonzero value, so the executing account must be able
  // to cover it even though no balance actually moves.
  env.accounts.at(recipient)->balance = uint256_t(100);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  // In CALLCODE the sender of the executing frame is the recipient itself.
  CHECK(output == addressWord(recipient));
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE runs under the recipient address [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000c5");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000c6");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, addressWriter);
  // CALLCODE forwards a nonzero value, so the executing account must be able
  // to cover it even though no balance actually moves.
  env.accounts.at(recipient)->balance = uint256_t(100);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  // ADDRESS inside the callee frame is the recipient, not the code owner.
  CHECK(output == addressWord(recipient));
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE to an account without code succeeds without effects [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000d1");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000d2");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, Bytes{});
  // CALLCODE forwards a nonzero value, so the executing account must be able
  // to cover it even though no balance actually moves.
  env.accounts.at(recipient)->balance = uint256_t(100);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x00);
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE revert is caught without committing state [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000d3");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000d4");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, revertWriter);
  const Bytes recipientBefore = env.accounts.at(recipient)->serialize();
  const Bytes codeOwnerBefore = env.accounts.at(codeOwner)->serialize();

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  // The child revert pushes zero success and leaves no storage anywhere.
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.at(recipient)->serialize() == recipientBefore);
  CHECK(env.accounts.at(codeOwner)->serialize() == codeOwnerBefore);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE out of gas is caught without committing state [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000d5");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000d6");

  installEvm(env, recipient, parentRuntime(codeOwner));
  installEvm(env, codeOwner, gasBurner);
  const Bytes recipientBefore = env.accounts.at(recipient)->serialize();
  const Bytes codeOwnerBefore = env.accounts.at(codeOwner)->serialize();

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.at(recipient)->serialize() == recipientBefore);
  CHECK(env.accounts.at(codeOwner)->serialize() == codeOwnerBefore);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE reentrancy keeps the recipient context and restores depth [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000d7");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000d8");

  installEvm(env, recipient, reentrantRecipientRuntime(codeOwner));
  installEvm(env, codeOwner, reentrantCodeOwnerRuntime(recipient));
  env.accounts.at(recipient)->balance = uint256_t(21);
  env.accounts.at(codeOwner)->balance = uint256_t(9);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  REQUIRE(output.empty());
  // Both nested CALLCODE frames wrote only the recipient's storage.
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == word(1));
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  CHECK(env.executor.get_storage(addressOf(recipient), word(2)) == word(1));
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(1)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(2)) == evmc::bytes32{});
  CHECK(env.accounts.at(recipient)->balance == uint256_t(21));
  CHECK(env.accounts.at(codeOwner)->balance == uint256_t(9));
  CHECK(env.accounts.at(recipient)->nonce == 0);
  CHECK(env.accounts.at(codeOwner)->nonce == 0);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.evmContracts.size() == 2);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE selects the identity precompile by code address [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000e1");

  // PUSH4 0xdeadbeef; PUSH0; MSTORE -> input at memory[28..32].
  // CALLCODE(gas 0xffff, code address 0x04, value 7, args 28/4, ret 28/4);
  // SSTORE(1, success); RETURNDATACOPY(0, 0, size); RETURN(0, size).
  const Bytes runtime{
    0x63, 0xde, 0xad, 0xbe, 0xef,
    0x5f, 0x52,
    0x60, 0x04,
    0x60, 0x1c,
    0x60, 0x04,
    0x60, 0x1c,
    0x60, 0x07,
    0x60, 0x04,
    0x61, 0xff, 0xff,
    0xf2,
    0x60, 0x01, 0x55,
    0x3d, 0x5f, 0x5f, 0x3e,
    0x3d, 0x5f, 0xf3
  };
  installEvm(env, recipient, runtime);
  env.accounts.at(recipient)->balance = uint256_t(100);
  const Bytes recipientBefore = env.accounts.at(recipient)->serialize();

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);

  // The identity precompile is selected by the CALLCODE code address (0x04),
  // not by the recipient, and returns its input unchanged.
  REQUIRE(output == Bytes{0xde, 0xad, 0xbe, 0xef});
  CHECK(env.executor.get_storage(addressOf(recipient), word(1)) == word(1));
  // CALLCODE to a precompile transfers no value and touches no nonce.
  CHECK(env.accounts.at(recipient)->serialize() == recipientBefore);
  CHECK(env.accounts.at(recipient)->balance == uint256_t(100));
  CHECK(env.accounts.at(recipient)->nonce == 0);
  CHECK(env.accounts.size() == 1);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE custom randomness is selected by code address [evmc-callcode-semantics]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-semantics]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  const Address randomGenerator = bytes::hex("0x1000000000000000000000000000100000000001");

  // CALLCODE(gas 0xffff, random generator, value 0, no args, ret 0/32);
  // SSTORE(1, success); RETURNDATACOPY(0, 0, 32); RETURN(0, 32).
  Bytes runtime{
    0x60, 0x20, 0x5f, 0x5f, 0x5f, 0x5f,
    0x73
  };
  const auto raw = bytes::cast<evmc::address>(randomGenerator);
  runtime.insert(runtime.end(), raw.bytes, raw.bytes + 20);
  const Bytes tail{
    0x61, 0xff, 0xff,
    0xf2,
    0x60, 0x01, 0x55,
    0x60, 0x20, 0x5f, 0x5f, 0x3e,
    0x60, 0x20, 0x5f, 0xf3
  };
  runtime.insert(runtime.end(), tail.begin(), tail.end());

  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000e3");
  MockedEnvironment first;
  installEvm(first, recipient, runtime);
  Gas firstGas(1'000'000);
  EncodedCallMessage firstMessage(ORIGIN_ADDRESS, recipient, firstGas, uint256_t(0), Bytes{});
  const Bytes firstOutput = first.executor.execute(firstMessage);
  CHECK(first.executor.get_storage(addressOf(recipient), word(1)) == word(1));

  // A second executor with the same fixed seed must produce the same custom
  // randomness word, proving the code address selected the generator.
  MockedEnvironment second;
  installEvm(second, recipient, runtime);
  Gas secondGas(1'000'000);
  EncodedCallMessage secondMessage(ORIGIN_ADDRESS, recipient, secondGas, uint256_t(0), Bytes{});
  const Bytes secondOutput = second.executor.execute(secondMessage);
  CHECK(second.executor.get_storage(addressOf(recipient), word(1)) == word(1));

  REQUIRE(firstOutput.size() == 32);
  REQUIRE(secondOutput.size() == 32);
  CHECK(firstOutput == secondOutput);
  CHECK(first.accounts.at(recipient)->balance == uint256_t(0));
  CHECK(first.accounts.at(recipient)->nonce == 0);
  CHECK(first.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE rejects a native code address without effects [evmc-callcode-native-reject]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-native-reject]") {
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000f1");
  const Address native = bytes::hex("0x95000000000000000000000000000000000000f2");

  env.accounts.emplace(recipient, Account(uint256_t(100), 0));
  env.context.addContract(native, std::make_unique<BaseContract>("ProofNative", native, ORIGIN_ADDRESS, 1));
  env.context.commit();

  const Bytes recipientBefore = env.accounts.at(recipient)->serialize();
  const Bytes nativeBefore = env.accounts.at(native)->serialize();
  const size_t accountsBefore = env.accounts.size();
  const size_t contractsBefore = env.contracts.size();

  evmc_message msg{};
  msg.kind = EVMC_CALLCODE;
  msg.flags = 0;
  msg.gas = 500000;
  msg.sender = bytes::cast<evmc_address>(recipient);
  msg.recipient = bytes::cast<evmc_address>(recipient);
  msg.code_address = bytes::cast<evmc_address>(native);
  msg.value.bytes[31] = 7;

  // The native code owner must never be entered: the host path rejects the
  // frame deterministically, preserving the supplied gas and returning a
  // non-empty error body.
  const auto first = env.executor.call(msg);
  REQUIRE(first.status_code == EVMC_REVERT);
  REQUIRE(first.gas_left == msg.gas);
  REQUIRE(first.gas_refund == 0);
  REQUIRE(first.output_size > 0);
  REQUIRE(first.output_data != nullptr);
  const Bytes firstOutput(first.output_data, first.output_data + first.output_size);

  const auto second = env.executor.call(msg);
  REQUIRE(second.status_code == EVMC_REVERT);
  REQUIRE(second.gas_left == msg.gas);
  REQUIRE(second.gas_refund == 0);
  REQUIRE(second.output_size == first.output_size);
  REQUIRE(second.output_data != nullptr);
  const Bytes secondOutput(second.output_data, second.output_data + second.output_size);
  CHECK(secondOutput == firstOutput);

  CHECK(env.accounts.at(recipient)->serialize() == recipientBefore);
  CHECK(env.accounts.at(native)->serialize() == nativeBefore);
  CHECK(env.accounts.size() == accountsBefore);
  CHECK(env.contracts.size() == contractsBefore);
  CHECK(env.storage.empty());
  CHECK(env.evmContracts.empty());
  CHECK(env.context.getEvents().empty());
  CHECK_FALSE(env.context.isReadOnly());
}

TEST_CASE("EVM CALLCODE preserves monotonic static capability [evmc-callcode-static-capability]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-static-capability]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x95000000000000000000000000000000000000f3");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000f4");

  installEvm(env, recipient, Bytes{0x00});
  installEvm(env, codeOwner, valueWriter);
  env.accounts.at(recipient)->balance = uint256_t(100);
  const Bytes recipientBefore = env.accounts.at(recipient)->serialize();
  const Bytes codeOwnerBefore = env.accounts.at(codeOwner)->serialize();

  evmc_message msg{};
  msg.kind = EVMC_CALLCODE;
  msg.flags = EVMC_STATIC;
  msg.gas = 1'000'000;
  msg.sender = bytes::cast<evmc_address>(recipient);
  msg.recipient = bytes::cast<evmc_address>(recipient);
  msg.code_address = bytes::cast<evmc_address>(codeOwner);
  msg.value.bytes[31] = 7;

  // A static CALLCODE must reject the SSTORE in the callee and leave no
  // storage, balance, nonce, event or account effect behind.
  const auto rejected = env.executor.call(msg);
  REQUIRE(rejected.status_code == EVMC_REVERT);
  REQUIRE(rejected.gas_refund == 0);
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.at(recipient)->serialize() == recipientBefore);
  CHECK(env.accounts.at(codeOwner)->serialize() == codeOwnerBefore);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.storage.empty());
  CHECK(env.context.getEvents().empty());
  CHECK_FALSE(env.context.isReadOnly());

  // The read-only capability must not leak: the same frame run mutable writes
  // the recipient storage slot and never touches the code owner's storage.
  msg.flags = 0;
  const auto accepted = env.executor.call(msg);
  REQUIRE(accepted.status_code == EVMC_SUCCESS);
  REQUIRE(accepted.gas_refund == 0);
  CHECK(env.executor.get_storage(addressOf(recipient), word(0)) == word(7));
  CHECK(env.executor.get_storage(addressOf(codeOwner), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.at(recipient)->balance == uint256_t(100));
  CHECK(env.accounts.at(codeOwner)->balance == uint256_t(0));
  CHECK(env.accounts.at(recipient)->nonce == 0);
  CHECK(env.accounts.at(codeOwner)->nonce == 0);
  CHECK(env.accounts.size() == 2);
  CHECK(env.contracts.empty());
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("EVM CALLCODE native rejection identity is stable across entry points [evmc-callcode-reject-identity]",
          "[unit][contract][evmcontractexecutor][evmc-callcode-reject-identity]") {
  using namespace TTransientJournal;
  using namespace TEvmCallCode;
  MockedEnvironment env;
  const Address parent = bytes::hex("0x95000000000000000000000000000000000000f5");
  const Address native = bytes::hex("0x95000000000000000000000000000000000000f6");

  Bytes parentRuntime = callCodeTo(native, 0x0000ffff);
  const Bytes parentTail{
    0x60, 0x01, 0x55,             // SSTORE(1, success)
    0x60, 0x01, 0x54,             // SLOAD(1)
    0x60, 0x00, 0x52,             // MSTORE(0, value)
    0x60, 0x20, 0x60, 0x00, 0xf3  // RETURN(0, 32)
  };
  parentRuntime.insert(parentRuntime.end(), parentTail.begin(), parentTail.end());
  installEvm(env, parent, parentRuntime);
  env.context.addContract(native, std::make_unique<BaseContract>("ProofNative", native, ORIGIN_ADDRESS, 1));
  env.context.commit();

  const Bytes parentBefore = env.accounts.at(parent)->serialize();
  const Bytes nativeBefore = env.accounts.at(native)->serialize();
  const size_t accountsBefore = env.accounts.size();
  const size_t contractsBefore = env.contracts.size();

  evmc_message msg{};
  msg.kind = EVMC_CALLCODE;
  msg.flags = 0;
  msg.gas = 700000;
  msg.sender = bytes::cast<evmc_address>(parent);
  msg.recipient = bytes::cast<evmc_address>(parent);
  msg.code_address = bytes::cast<evmc_address>(native);

  const auto hostFirst = env.executor.call(msg);
  REQUIRE(hostFirst.status_code == EVMC_REVERT);
  REQUIRE(hostFirst.gas_left == msg.gas);
  REQUIRE(hostFirst.gas_refund == 0);
  REQUIRE(hostFirst.output_size > 0);
  REQUIRE(hostFirst.output_data != nullptr);
  const Bytes hostFirstOutput(hostFirst.output_data, hostFirst.output_data + hostFirst.output_size);

  // The EVM CALLCODE entry point must observe the same rejection as a child
  // failure (success 0) and continue without any native or recipient effect.
  Gas gas(2'000'000);
  EncodedCallMessage parentMessage(ORIGIN_ADDRESS, parent, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(parentMessage);
  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  CHECK(env.executor.get_storage(addressOf(parent), word(1)) == evmc::bytes32{});
  CHECK(env.executor.get_storage(addressOf(native), word(0)) == evmc::bytes32{});
  CHECK(env.accounts.at(parent)->serialize() == parentBefore);
  CHECK(env.accounts.at(native)->serialize() == nativeBefore);
  CHECK(env.accounts.size() == accountsBefore);
  CHECK(env.contracts.size() == contractsBefore);
  CHECK(env.context.getEvents().empty());

  const auto hostSecond = env.executor.call(msg);
  REQUIRE(hostSecond.status_code == hostFirst.status_code);
  REQUIRE(hostSecond.gas_left == hostFirst.gas_left);
  REQUIRE(hostSecond.gas_refund == hostFirst.gas_refund);
  REQUIRE(hostSecond.output_size == hostFirst.output_size);
  REQUIRE(hostSecond.output_data != nullptr);
  const Bytes hostSecondOutput(hostSecond.output_data, hostSecond.output_data + hostSecond.output_size);
  CHECK(hostSecondOutput == hostFirstOutput);
  CHECK(env.accounts.at(parent)->serialize() == parentBefore);
  CHECK(env.accounts.at(native)->serialize() == nativeBefore);
  CHECK(env.accounts.size() == accountsBefore);
  CHECK(env.contracts.size() == contractsBefore);
  CHECK(env.context.getEvents().empty());
}

TEST_CASE("Transient storage DELEGATECALL writes the recipient context",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address recipient = bytes::hex("0x9500000000000000000000000000000000000011");
  const Address codeOwner = bytes::hex("0x9500000000000000000000000000000000000012");
  const evmc::bytes32 slot{};

  // Code owner writes the same slot twice; the recipient delegates to it.
  const Bytes childRuntime{
    0x60, 0x01, 0x60, 0x00, 0x5d,
    0x60, 0x02, 0x60, 0x00, 0x5d,
    0x00
  };
  // DELEGATECALL(gas, codeOwner, 0, 0, 0, 0); TLOAD(0); MSTORE(0); RETURN(32)
  const Bytes parentRuntime{
    0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
    0x73, 0x95,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x12,
    0x61, 0xff, 0xff,
    0xf4, 0x50,
    0x60, 0x00, 0x5c, 0x60, 0x00, 0x52,
    0x60, 0x20, 0x60, 0x00, 0xf3
  };
  installEvm(env, recipient, parentRuntime);
  installEvm(env, codeOwner, childRuntime);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, recipient, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x02);
  // The delegated frame owns the recipient's transient storage, never the code
  // owner's, and the second write must overwrite the first.
  CHECK(env.executor.get_transient_storage(addressOf(recipient), slot) == word(2));
  CHECK(env.executor.get_transient_storage(addressOf(codeOwner), slot) == evmc::bytes32{});
  CHECK(env.storage.empty());
}

TEST_CASE("Transient storage nested call failure restores the parent frame",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address parent = bytes::hex("0x9500000000000000000000000000000000000021");
  const Address child = bytes::hex("0x9500000000000000000000000000000000000022");
  const evmc::bytes32 slot{};

  const Bytes childRuntime{
    0x60, 0x01, 0x60, 0x00, 0x5d, // TSTORE(0, 1)
    0x60, 0x00, 0x60, 0x00, 0xfd  // REVERT(0, 0)
  };
  // CALL(gas, child, 0, 0, 0, 0, 0); TLOAD(0); MSTORE(0); RETURN(32)
  const Bytes parentRuntime{
    0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
    0x73, 0x95,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x22,
    0x61, 0xff, 0xff,
    0xf1, 0x50,
    0x60, 0x00, 0x5c, 0x60, 0x00, 0x52,
    0x60, 0x20, 0x60, 0x00, 0xf3
  };
  installEvm(env, parent, parentRuntime);
  installEvm(env, child, childRuntime);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, parent, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  // The failed child's transient write is restored before the parent reads.
  CHECK(output.back() == 0x00);
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(addressOf(child), slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage whole-body abort leaves no words",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address contract = bytes::hex("0x9500000000000000000000000000000000000031");
  const evmc::bytes32 slot{};

  const Bytes runtime{
    0x60, 0x07, 0x60, 0x00, 0x5d, // TSTORE(0, 7)
    0x60, 0x00, 0x60, 0x00, 0xfd  // REVERT(0, 0)
  };
  installEvm(env, contract, runtime);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS(env.executor.execute(message));
  // The mutation was journaled; root abort must clear it, including for a
  // reused executor/context.
  env.context.revert();
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage simulation discard starts the next call empty",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address writer = bytes::hex("0x9500000000000000000000000000000000000041");
  const Address reader = bytes::hex("0x9500000000000000000000000000000000000042");
  const evmc::bytes32 slot{};

  const Bytes writerRuntime{
    0x60, 0x09, 0x60, 0x00, 0x5d, // TSTORE(0, 9)
    0x00
  };
  const Bytes readerRuntime{
    0x60, 0x00, 0x5c, 0x60, 0x00, 0x52,
    0x60, 0x20, 0x60, 0x00, 0xf3
  };
  installEvm(env, writer, writerRuntime);
  installEvm(env, reader, readerRuntime);

  Gas firstGas(1'000'000);
  EncodedCallMessage writeMessage(ORIGIN_ADDRESS, writer, firstGas, uint256_t(0), Bytes{});
  env.executor.execute(writeMessage);
  CHECK(env.executor.get_transient_storage(addressOf(writer), slot) == word(9));

  // eth_call-style simulation discard: temporary writes must not survive the
  // finalization, and a following call on the same host starts empty.
  env.context.revert();
  CHECK(env.executor.get_transient_storage(addressOf(writer), slot) == evmc::bytes32{});

  Gas secondGas(1'000'000);
  EncodedCallMessage readMessage(ORIGIN_ADDRESS, reader, secondGas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(readMessage);
  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  CHECK(env.storage.empty());
  CHECK(env.evmContracts.size() == 2);
}

namespace TTransientJournal {
  // Independent latest-write oracle: a stack of write frames. Reads search the
  // newest frame first, so prior existence and value are modeled without
  // consulting the executor's own map. Commit merges a child into its parent;
  // revert discards only the child; clear drops every frame.
  struct StackOfMapsModel {
    using Key = std::pair<Address, evmc::bytes32>;
    using Entry = std::pair<Key, evmc::bytes32>;
    std::vector<std::vector<Entry>> frames;

    StackOfMapsModel() { frames.emplace_back(); }

    void push() { frames.emplace_back(); }

    void commit() {
      if (frames.size() < 2) return;
      auto child = std::move(frames.back());
      frames.pop_back();
      for (const auto& entry : child) {
        set(entry.first.first, entry.first.second, entry.second);
      }
    }

    void revert() {
      if (frames.size() < 2) {
        frames.front().clear();
      } else {
        frames.pop_back();
      }
    }

    void clear() {
      frames.clear();
      frames.emplace_back();
    }

    void set(const Address& address, const evmc::bytes32& slot, const evmc::bytes32& value) {
      for (auto& entry : frames.back()) {
        if (entry.first.first == address && entry.first.second == slot) {
          entry.second = value;
          return;
        }
      }
      frames.back().push_back(Entry{Key{address, slot}, value});
    }

    evmc::bytes32 get(const Address& address, const evmc::bytes32& slot) const {
      for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame) {
        for (const auto& entry : *frame) {
          if (entry.first.first == address && entry.first.second == slot) {
            return entry.second;
          }
        }
      }
      return evmc::bytes32{};
    }
  };

  void appendBytes(Bytes& code, const Bytes& bytes) {
    code.insert(code.end(), bytes.begin(), bytes.end());
  }

  void pushAddress(Bytes& code, const Address& address) {
    code.push_back(0x73);
    const auto raw = bytes::cast<evmc::address>(address);
    code.insert(code.end(), raw.bytes, raw.bytes + 20);
  }

  void expectTransient(EvmContractExecutor& executor, const Address& address,
                       const evmc::bytes32& slot, const StackOfMapsModel& model) {
    CHECK(executor.get_transient_storage(bytes::cast<evmc::address>(address), slot)
          == model.get(address, slot));
  }
}

TEST_CASE("Transient storage matches an independent stack-of-maps model",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  StackOfMapsModel model;
  const Address first = bytes::hex("0x9500000000000000000000000000000000000051");
  const Address second = bytes::hex("0x9500000000000000000000000000000000000052");
  const Address third = bytes::hex("0x9500000000000000000000000000000000000053");
  const std::array<Address, 3> addresses{first, second, third};
  const std::array<evmc::bytes32, 2> slots{evmc::bytes32{}, word(1)};

  const auto setBoth = [&] (const Address& address, const evmc::bytes32& slot, uint8_t value) {
    env.executor.set_transient_storage(addressOf(address), slot, word(value));
    model.set(address, slot, word(value));
  };
  const auto checkAll = [&] () {
    for (const auto& address : addresses) {
      for (const auto& slot : slots) expectTransient(env.executor, address, slot, model);
    }
  };

  setBoth(first, slots[0], 1);
  setBoth(second, slots[1], 2);
  checkAll();

  {
    auto child = env.context.checkpoint();
    model.push();
    setBoth(first, slots[0], 3);
    setBoth(third, slots[0], 0); // An explicit zero is a real latest write.
    checkAll();
    child.revert();
    model.revert();
  }
  checkAll();

  {
    auto parent = env.context.checkpoint();
    model.push();
    setBoth(first, slots[0], 4);
    {
      auto child = env.context.checkpoint();
      model.push();
      setBoth(first, slots[0], 5);
      setBoth(second, slots[1], 6);
      child.commit();
      model.commit();
    }
    checkAll(); // A committed child stays revertible by its parent.
    parent.revert();
    model.revert();
  }
  checkAll();

  {
    auto root = env.context.checkpoint();
    model.push();
    setBoth(first, slots[0], 0);
    root.commit();
    model.commit();
  }
  checkAll();

  env.context.revert(); // Root abort clears every word in both model and host.
  model.clear();
  checkAll();
}

TEST_CASE("Transient journal faults stay inside noexcept and never partial-write",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  if constexpr (!HasTransientFaultHooks<ExecutionContext>) {
    SUCCEED("baseline has no transient fault-injection seam");
    return;
  }
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 slot{};

  env.executor.set_transient_storage(address, slot, word(5));
  CHECK(env.executor.get_transient_storage(address, slot) == word(5));

  // Journal allocation failure: the previous word must survive, and the
  // nonthrowing EVMC callback must latch a native whole-body fault.
  armTransientFault(env.context, journalPushFault);
  CHECK_NOTHROW(env.executor.set_transient_storage(address, slot, word(6)));
  CHECK(env.executor.get_transient_storage(address, slot) == word(5));
  CHECK(hasTransientFault(env.context));
  env.context.revert();
  CHECK_FALSE(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(address, slot) == evmc::bytes32{});

  // Map assignment failure after the undo record was installed: no partial
  // write is observable and no exception escapes the callback.
  env.executor.set_transient_storage(address, slot, word(7));
  armTransientFault(env.context, mapAssignFault);
  CHECK_NOTHROW(env.executor.set_transient_storage(address, slot, word(8)));
  CHECK(env.executor.get_transient_storage(address, slot) == word(7));
  CHECK(hasTransientFault(env.context));
  env.context.revert();

  // Retrieval failure returns a zero word across the ABI but latches a fault,
  // so it can never masquerade as a successful TLOAD(0).
  env.executor.set_transient_storage(address, slot, word(9));
  armTransientFault(env.context, retrieveFault);
  evmc::bytes32 observed{};
  CHECK_NOTHROW(observed = env.executor.get_transient_storage(address, slot));
  CHECK(observed == evmc::bytes32{});
  CHECK(hasTransientFault(env.context));
  env.context.revert();
  CHECK_FALSE(hasTransientFault(env.context));

  // A real EVM TSTORE hitting the fault must poison the whole body with a
  // native exception rather than return an EVMC_REVERT a caller can catch.
  const Address contract = bytes::hex("0x9500000000000000000000000000000000000061");
  const Bytes runtime{0x60, 0x01, 0x60, 0x00, 0x5d, 0x00};
  installEvm(env, contract, runtime);
  armTransientFault(env.context, mapAssignFault);
  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS_AS(env.executor.execute(message), DynamicException);
  CHECK(hasTransientFault(env.context));
  env.context.revert();
  CHECK_FALSE(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == evmc::bytes32{});
}

TEST_CASE("EVM opcode STATICCALL rejects TSTORE and restores the caller frame",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address caller = bytes::hex("0x9500000000000000000000000000000000000071");
  const Address staticTarget = bytes::hex("0x9500000000000000000000000000000000000072");
  const Address mutableTarget = bytes::hex("0x9500000000000000000000000000000000000073");
  const evmc::bytes32 slot{};

  // TSTORE(0, 1); TLOAD(0); MSTORE(0); RETURN(32)
  Bytes staticTargetRuntime;
  appendBytes(staticTargetRuntime, Bytes{0x60, 0x01, 0x60, 0x00, 0x5d});
  appendBytes(staticTargetRuntime, Bytes{0x60, 0x00, 0x5c, 0x60, 0x00, 0x52});
  appendBytes(staticTargetRuntime, Bytes{0x60, 0x20, 0x60, 0x00, 0xf3});

  const Bytes mutableTargetRuntime{0x60, 0x07, 0x60, 0x00, 0x5d, 0x00};

  // STATICCALL(staticTarget); CALL(mutableTarget); TLOAD(0); RETURN(32)
  Bytes callerRuntime;
  appendBytes(callerRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(callerRuntime, staticTarget);
  appendBytes(callerRuntime, Bytes{0x61, 0xff, 0xff, 0xfa, 0x50});
  appendBytes(callerRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(callerRuntime, mutableTarget);
  appendBytes(callerRuntime, Bytes{0x61, 0xff, 0xff, 0xf1, 0x50});
  appendBytes(callerRuntime, Bytes{0x60, 0x00, 0x5c, 0x60, 0x00, 0x52});
  appendBytes(callerRuntime, Bytes{0x60, 0x20, 0x60, 0x00, 0xf3});

  installEvm(env, caller, callerRuntime);
  installEvm(env, staticTarget, staticTargetRuntime);
  installEvm(env, mutableTarget, mutableTargetRuntime);

  Gas gas(2'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, caller, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  CHECK(env.executor.get_transient_storage(addressOf(staticTarget), slot) == evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(addressOf(caller), slot) == evmc::bytes32{});
  // The static rejection must not leak read-only capability to a mutable
  // sibling frame, which still writes its own transient slot.
  CHECK(env.executor.get_transient_storage(addressOf(mutableTarget), slot) == word(7));
  CHECK_FALSE(env.context.isReadOnly());
  CHECK(env.storage.empty());
}

TEST_CASE("EVM STATICCALL to DELEGATECALL keeps the recipient frame read-only",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address caller = bytes::hex("0x9500000000000000000000000000000000000081");
  const Address staticCaller = bytes::hex("0x9500000000000000000000000000000000000082");
  const Address delegateOwner = bytes::hex("0x9500000000000000000000000000000000000083");
  const evmc::bytes32 slot{};

  const Bytes delegateRuntime{0x60, 0x07, 0x60, 0x00, 0x5d, 0x00};

  // DELEGATECALL(delegateOwner); STOP
  Bytes staticCallerRuntime;
  appendBytes(staticCallerRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(staticCallerRuntime, delegateOwner);
  appendBytes(staticCallerRuntime, Bytes{0x61, 0xff, 0xff, 0xf4, 0x50, 0x00});

  // STATICCALL(staticCaller); STOP
  Bytes callerRuntime;
  appendBytes(callerRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(callerRuntime, staticCaller);
  appendBytes(callerRuntime, Bytes{0x61, 0xff, 0xff, 0xfa, 0x50, 0x00});

  installEvm(env, caller, callerRuntime);
  installEvm(env, staticCaller, staticCallerRuntime);
  installEvm(env, delegateOwner, delegateRuntime);

  Gas gas(2'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, caller, gas, uint256_t(0), Bytes{});
  CHECK_NOTHROW(env.executor.execute(message));
  // A delegated write is owned by the static recipient and must be rejected;
  // the code owner's own transient slot stays empty too.
  CHECK(env.executor.get_transient_storage(addressOf(staticCaller), slot) == evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(addressOf(delegateOwner), slot) == evmc::bytes32{});
  CHECK_FALSE(env.context.isReadOnly());
  CHECK(env.storage.empty());
}

TEST_CASE("Transient storage real TSTORE clears on successful root finalization",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address writer = bytes::hex("0x9500000000000000000000000000000000000091");
  const Address reader = bytes::hex("0x9500000000000000000000000000000000000092");
  const Address sender = ORIGIN_ADDRESS;
  const evmc::bytes32 slot{};

  auto senderAccount = env.context.createAccount(sender);
  senderAccount.setNonce(7);
  senderAccount.setBalance(uint256_t(123456));
  const uint64_t nonceBefore = env.context.getAccount(sender).getNonce();
  const uint256_t balanceBefore = env.context.getAccount(sender).getBalance();
  const uint256_t gasPriceBefore = env.context.getTxGasPrice();
  const uint256_t chainIdBefore = env.context.getChainId();

  const Bytes writerRuntime{0x60, 0x09, 0x60, 0x00, 0x5d, 0x00};
  const Bytes readerRuntime{0x60, 0x00, 0x5c, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
  installEvm(env, writer, writerRuntime);
  installEvm(env, reader, readerRuntime);

  Gas gas(1'000'000);
  EncodedCallMessage writeMessage(sender, writer, gas, uint256_t(0), Bytes{});
  env.executor.execute(writeMessage);
  CHECK(env.executor.get_transient_storage(addressOf(writer), slot) == word(9));

  // A successful root finalization must clear transient words before the same
  // context and executor are reused, without touching outer settlement fields.
  env.context.commit();
  CHECK(env.executor.get_transient_storage(addressOf(writer), slot) == evmc::bytes32{});
  CHECK_FALSE(hasTransientFault(env.context));
  CHECK(env.context.getAccount(sender).getNonce() == nonceBefore);
  CHECK(env.context.getAccount(sender).getBalance() == balanceBefore);
  CHECK(env.context.getTxGasPrice() == gasPriceBefore);
  CHECK(env.context.getChainId() == chainIdBefore);

  Gas secondGas(1'000'000);
  EncodedCallMessage readMessage(sender, reader, secondGas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(readMessage);
  REQUIRE(output.size() == 32);
  CHECK(output == Bytes(32, 0));
  CHECK(env.storage.empty());
}

TEST_CASE("EVM TLOAD retrieval fault poisons the whole body without a partial word",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  if constexpr (!HasTransientFaultHooks<ExecutionContext>) {
    SUCCEED("baseline has no transient fault-injection seam");
    return;
  }
  MockedEnvironment env;
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000d1");
  const evmc::bytes32 slot{};

  // TLOAD(0); MSTORE(0); RETURN(32)
  const Bytes runtime{
    0x60, 0x00, 0x5c,
    0x60, 0x00, 0x52,
    0x60, 0x20, 0x60, 0x00, 0xf3
  };
  installEvm(env, contract, runtime);
  env.executor.set_transient_storage(addressOf(contract), slot, word(7));

  // Arm the fault only for the EVM frame's TLOAD. The callback must not let a
  // zero word masquerade as a successful read: the whole body is poisoned.
  armTransientFault(env.context, retrieveFault);
  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS_AS(env.executor.execute(message), DynamicException);
  CHECK(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == word(7));
  CHECK(env.storage.empty());

  env.context.revert();
  CHECK_FALSE(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == evmc::bytes32{});
}

TEST_CASE("EVM TSTORE journal-push fault poisons the whole body without a partial write",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  if constexpr (!HasTransientFaultHooks<ExecutionContext>) {
    SUCCEED("baseline has no transient fault-injection seam");
    return;
  }
  MockedEnvironment env;
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000e1");
  const evmc::bytes32 slot{};

  // TSTORE(0, 1); STOP
  const Bytes runtime{0x60, 0x01, 0x60, 0x00, 0x5d, 0x00};
  installEvm(env, contract, runtime);
  env.executor.set_transient_storage(addressOf(contract), slot, word(7));

  // The failure happens before the undo record is installed. The previous word
  // must survive and the native fault must poison the body.
  armTransientFault(env.context, journalPushFault);
  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS_AS(env.executor.execute(message), DynamicException);
  CHECK(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == word(7));
  CHECK(env.storage.empty());

  env.context.revert();
  CHECK_FALSE(hasTransientFault(env.context));
  CHECK(env.executor.get_transient_storage(addressOf(contract), slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage DELEGATECALL revert restores an overwritten parent entry",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address parent = bytes::hex("0x95000000000000000000000000000000000000b1");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000b2");
  const evmc::bytes32 slot{};
  const evmc::bytes32 newSlot = word(1);

  // The delegated child overwrites the parent's existing word and also creates
  // a new entry, then reverts. Both changes must be undone in the parent frame.
  const Bytes childRuntime{
    0x60, 0x09, 0x60, 0x00, 0x5d, // TSTORE(0, 9)
    0x60, 0x05, 0x60, 0x01, 0x5d, // TSTORE(1, 5)
    0x60, 0x00, 0x60, 0x00, 0xfd  // REVERT(0, 0)
  };
  // TSTORE(0, 7); DELEGATECALL(codeOwner); TLOAD(0); MSTORE(0); RETURN(32)
  Bytes parentRuntime;
  appendBytes(parentRuntime, Bytes{0x60, 0x07, 0x60, 0x00, 0x5d});
  appendBytes(parentRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(parentRuntime, codeOwner);
  appendBytes(parentRuntime, Bytes{0x61, 0xff, 0xff, 0xf4, 0x50});
  appendBytes(parentRuntime, Bytes{0x60, 0x00, 0x5c, 0x60, 0x00, 0x52});
  appendBytes(parentRuntime, Bytes{0x60, 0x20, 0x60, 0x00, 0xf3});
  installEvm(env, parent, parentRuntime);
  installEvm(env, codeOwner, childRuntime);

  Gas gas(2'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, parent, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x07); // Parent observes its own restored word.
  for (size_t i = 0; i + 1 < output.size(); ++i) {
    CHECK(output[i] == 0x00);
  }
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == word(7));
  CHECK(env.executor.get_transient_storage(addressOf(parent), newSlot) == evmc::bytes32{});
  CHECK(env.executor.get_transient_storage(addressOf(codeOwner), slot) == evmc::bytes32{});
  CHECK(env.storage.empty());

  env.context.revert();
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == evmc::bytes32{});
}

TEST_CASE("Transient storage successful child commit stays revertible by the enclosing frame",
          "[unit][contract][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address parent = bytes::hex("0x95000000000000000000000000000000000000c1");
  const Address codeOwner = bytes::hex("0x95000000000000000000000000000000000000c2");
  const evmc::bytes32 slot{};

  const Bytes childRuntime{
    0x60, 0x09, 0x60, 0x00, 0x5d, // TSTORE(0, 9)
    0x00                          // STOP (successful child)
  };
  // TSTORE(0, 7); DELEGATECALL(codeOwner); TLOAD(0); MSTORE(0); RETURN(32)
  Bytes parentRuntime;
  appendBytes(parentRuntime, Bytes{0x60, 0x07, 0x60, 0x00, 0x5d});
  appendBytes(parentRuntime, Bytes{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00});
  pushAddress(parentRuntime, codeOwner);
  appendBytes(parentRuntime, Bytes{0x61, 0xff, 0xff, 0xf4, 0x50});
  appendBytes(parentRuntime, Bytes{0x60, 0x00, 0x5c, 0x60, 0x00, 0x52});
  appendBytes(parentRuntime, Bytes{0x60, 0x20, 0x60, 0x00, 0xf3});
  installEvm(env, parent, parentRuntime);
  installEvm(env, codeOwner, childRuntime);

  env.executor.set_transient_storage(addressOf(parent), slot, word(3));
  auto enclosing = env.context.checkpoint();

  Gas gas(2'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, parent, gas, uint256_t(0), Bytes{});
  const Bytes output = env.executor.execute(message);
  REQUIRE(output.size() == 32);
  CHECK(output.back() == 0x09); // The successful delegated write overwrote 7.
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == word(9));
  CHECK(env.executor.get_transient_storage(addressOf(codeOwner), slot) == evmc::bytes32{});

  // The child committed into the parent frame, but the enclosing revert must
  // still undo both writes and restore the pre-frame word.
  enclosing.revert();
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == word(3));
  CHECK(env.executor.get_transient_storage(addressOf(codeOwner), slot) == evmc::bytes32{});
  CHECK(env.storage.empty());
  CHECK_FALSE(hasTransientFault(env.context));

  env.context.revert();
  CHECK(env.executor.get_transient_storage(addressOf(parent), slot) == evmc::bytes32{});
}

namespace TSStoreTransition {
  template<typename Context>
  concept HasStorageFaultHooks = requires { typename Context::StorageFaultPoint; };

  template<typename Context>
  void armStorageFault(const Context& context, int point) {
    if constexpr (HasStorageFaultHooks<Context>) {
      using Point = typename Context::StorageFaultPoint;
      context.armStorageFault(static_cast<Point>(point));
    }
  }

  template<typename Context>
  bool hasStorageFault(const Context& context) {
    if constexpr (HasStorageFaultHooks<Context>) {
      return context.hasStorageFault();
    } else {
      return false;
    }
  }

  constexpr int originalMapFault = 1;
  constexpr int storageJournalFault = 2;
  constexpr int storageMapAssignFault = 3;
}

TEST_CASE("SSTORE classification matches every EVMC transition status",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 zero{};
  const auto seed = [&](const evmc::bytes32& slot, const evmc::bytes32& value) {
    env.executor.set_storage(address, slot, value);
    env.context.commit();
  };

  // Unchanged zero and unchanged non-zero are no-op ASSIGNED writes.
  CHECK(env.executor.set_storage(address, word(10), zero) == EVMC_STORAGE_ASSIGNED);
  // 0 -> non-zero is ADDED; repeating it and dirtying it stay ASSIGNED.
  CHECK(env.executor.set_storage(address, word(10), word(5)) == EVMC_STORAGE_ADDED);
  CHECK(env.executor.set_storage(address, word(10), word(5)) == EVMC_STORAGE_ASSIGNED);
  CHECK(env.executor.set_storage(address, word(10), word(6)) == EVMC_STORAGE_ASSIGNED);
  CHECK(env.executor.set_storage(address, word(10), zero) == EVMC_STORAGE_ADDED_DELETED);

  seed(word(11), word(5));
  CHECK(env.executor.set_storage(address, word(11), zero) == EVMC_STORAGE_DELETED);

  seed(word(12), word(5));
  CHECK(env.executor.set_storage(address, word(12), word(7)) == EVMC_STORAGE_MODIFIED);

  seed(word(13), word(5));
  CHECK(env.executor.set_storage(address, word(13), zero) == EVMC_STORAGE_DELETED);
  CHECK(env.executor.set_storage(address, word(13), word(7)) == EVMC_STORAGE_DELETED_ADDED);

  seed(word(14), word(5));
  CHECK(env.executor.set_storage(address, word(14), word(7)) == EVMC_STORAGE_MODIFIED);
  CHECK(env.executor.set_storage(address, word(14), zero) == EVMC_STORAGE_MODIFIED_DELETED);

  seed(word(15), word(5));
  CHECK(env.executor.set_storage(address, word(15), zero) == EVMC_STORAGE_DELETED);
  CHECK(env.executor.set_storage(address, word(15), word(5)) == EVMC_STORAGE_DELETED_RESTORED);

  seed(word(16), word(5));
  CHECK(env.executor.set_storage(address, word(16), word(7)) == EVMC_STORAGE_MODIFIED);
  CHECK(env.executor.set_storage(address, word(16), word(5)) == EVMC_STORAGE_MODIFIED_RESTORED);

  // A further dirty write to a third value is ASSIGNED.
  seed(word(17), word(5));
  CHECK(env.executor.set_storage(address, word(17), word(7)) == EVMC_STORAGE_MODIFIED);
  CHECK(env.executor.set_storage(address, word(17), word(9)) == EVMC_STORAGE_ASSIGNED);
}

TEST_CASE("SSTORE keeps the transaction original across nested checkpoints",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 zero{};
  const evmc::bytes32 slot = word(1);

  env.executor.set_storage(address, slot, word(10));
  env.context.commit();
  CHECK(env.executor.set_storage(address, slot, zero) == EVMC_STORAGE_DELETED);

  {
    auto child = env.context.checkpoint();
    CHECK(env.executor.set_storage(address, slot, word(5)) == EVMC_STORAGE_DELETED_ADDED);
    child.revert();
  }
  CHECK(env.executor.get_storage(address, slot) == zero);
  // The rollback must not have replaced or discarded the original 10.
  CHECK(env.executor.set_storage(address, slot, word(10)) == EVMC_STORAGE_DELETED_RESTORED);

  {
    auto child = env.context.checkpoint();
    CHECK(env.executor.set_storage(address, slot, word(7)) == EVMC_STORAGE_MODIFIED);
    child.commit();
  }
  CHECK(env.executor.get_storage(address, slot) == word(7));
  CHECK(env.executor.set_storage(address, slot, word(10)) == EVMC_STORAGE_MODIFIED_RESTORED);

  env.context.revert();
  CHECK(env.executor.get_storage(address, slot) == word(10));
}

TEST_CASE("SSTORE root commit clears transaction-original metadata",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 zero{};
  const evmc::bytes32 slot = word(2);

  env.executor.set_storage(address, slot, word(5));
  env.context.commit();
  CHECK(env.executor.set_storage(address, slot, zero) == EVMC_STORAGE_DELETED);
  env.context.commit();
  CHECK(env.executor.get_storage(address, slot) == zero);

  // A stale original of 5 would classify this as DELETED_RESTORED; clearing
  // root metadata makes the new transaction see a fresh 0 -> 5 ADDED write.
  CHECK(env.executor.set_storage(address, slot, word(5)) == EVMC_STORAGE_ADDED);
}

TEST_CASE("EVM SSTORE 0-to-nonzero is underpriced out of gas",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000d1");
  const evmc::bytes32 slot{};
  // PUSH1 1; PUSH1 0; SSTORE; STOP
  const Bytes runtime{0x60, 0x01, 0x60, 0x00, 0x55, 0x00};
  installEvm(env, contract, runtime);

  Gas gas(6'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS(env.executor.execute(message));
  CHECK(env.executor.get_storage(addressOf(contract), slot) == evmc::bytes32{});
  CHECK(env.storage.empty());
}

TEST_CASE("EVM SSTORE no-op succeeds with less gas than a dirty write",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000d2");
  const evmc::bytes32 slot{};
  env.executor.set_storage(addressOf(contract), slot, word(5));
  env.context.commit();

  // PUSH1 5; PUSH1 0; SSTORE; STOP - current already equals 5.
  const Bytes runtime{0x60, 0x05, 0x60, 0x00, 0x55, 0x00};
  installEvm(env, contract, runtime);

  // 2'500 leaves 2'494 after the two PUSH1s, which clears the unconditional
  // EIP-2200 SSTORE sentry (gas_left > 2'300) while staying well below the
  // ~2'900 a dirty (MODIFIED) write would cost. A correct no-op classification
  // therefore succeeds, while a misclassification still runs out of gas.
  Gas gas(2'500);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_NOTHROW(env.executor.execute(message));
  CHECK(env.executor.get_storage(addressOf(contract), slot) == word(5));
}

TEST_CASE("SSTORE allocation and journal failures are atomic and poison the body",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  using namespace TSStoreTransition;
  if constexpr (!HasStorageFaultHooks<ExecutionContext>) {
    SUCCEED("baseline has no storage fault-injection seam");
    return;
  }
  MockedEnvironment env;
  const auto address = addressOf(ORIGIN_ADDRESS);
  const evmc::bytes32 zero{};
  const evmc::bytes32 slot = word(3);

  // Original-map allocation failure happens before any mutation.
  armStorageFault(env.context, originalMapFault);
  CHECK(env.executor.set_storage(address, slot, word(1)) == EVMC_STORAGE_ASSIGNED);
  CHECK(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(address, slot) == zero);
  env.context.revert();
  CHECK_FALSE(hasStorageFault(env.context));

  env.executor.set_storage(address, slot, word(5));
  env.context.commit();

  // Journal push failure leaves the current word untouched.
  armStorageFault(env.context, storageJournalFault);
  CHECK(env.executor.set_storage(address, slot, zero) == EVMC_STORAGE_ASSIGNED);
  CHECK(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(address, slot) == word(5));
  env.context.revert();
  CHECK_FALSE(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(address, slot) == word(5));

  // Map assignment failure after the undo record is installed must pop the
  // unused record and leave the previous word observable.
  armStorageFault(env.context, storageMapAssignFault);
  CHECK(env.executor.set_storage(address, slot, zero) == EVMC_STORAGE_ASSIGNED);
  CHECK(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(address, slot) == word(5));
  env.context.revert();
  CHECK_FALSE(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(address, slot) == word(5));

  // An EVM body that hits the fault must fail natively, not as a catchable
  // EVMC_REVERT or a successful no-op SSTORE.
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000d3");
  const evmc::bytes32 contractSlot{};
  env.executor.set_storage(addressOf(contract), contractSlot, word(5));
  env.context.commit();
  const Bytes runtime{0x60, 0x01, 0x60, 0x00, 0x55, 0x00};
  installEvm(env, contract, runtime);
  armStorageFault(env.context, storageJournalFault);
  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
  CHECK_THROWS_AS(env.executor.execute(message), DynamicException);
  CHECK(hasStorageFault(env.context));
  CHECK(env.executor.get_storage(addressOf(contract), contractSlot) == word(5));
  env.context.revert();
  CHECK_FALSE(hasStorageFault(env.context));
}

TEST_CASE("SSTORE simulation persists nothing and replay matches uninterrupted execution",
          "[unit][contract][sstore-transition]") {
  using namespace TTransientJournal;
  const Address contract = bytes::hex("0x95000000000000000000000000000000000000d4");
  const evmc::bytes32 slot{};
  // PUSH1 0; SLOAD; PUSH1 1; ADD; PUSH1 0; SSTORE; STOP
  const Bytes runtime{
    0x60, 0x00, 0x54,
    0x60, 0x01, 0x01,
    0x60, 0x00, 0x55,
    0x00
  };

  // A read-only simulation must reject the write and leave persistent storage
  // and the transaction journal untouched.
  MockedEnvironment simulation;
  installEvm(simulation, contract, runtime);
  Gas simulationGas(1'000'000);
  EncodedStaticCallMessage staticMessage(ORIGIN_ADDRESS, contract, simulationGas, Bytes{});
  CHECK_THROWS(simulation.executor.execute(staticMessage));
  CHECK(simulation.executor.get_storage(addressOf(contract), slot) == evmc::bytes32{});
  CHECK(simulation.storage.empty());

  const auto run = [&](MockedEnvironment<NoOpObserver>& env) {
    installEvm(env, contract, runtime);
    for (int i = 0; i < 3; ++i) {
      Gas gas(1'000'000);
      EncodedCallMessage message(ORIGIN_ADDRESS, contract, gas, uint256_t(0), Bytes{});
      env.executor.execute(message);
    }
    return env.executor.get_storage(addressOf(contract), slot);
  };
  MockedEnvironment first;
  MockedEnvironment second;
  const evmc::bytes32 replayed = run(first);
  const evmc::bytes32 uninterrupted = run(second);
  CHECK(replayed == uninterrupted);
  CHECK(replayed == word(3));
}

TEST_CASE("EVM SSTORE mutable simulation discards canonical, journal and original state",
          "[unit][contract][sstore-transition][transient-journal]") {
  using namespace TTransientJournal;
  MockedEnvironment env;
  const Address parent = bytes::hex("0x95000000000000000000000000000000000000e1");
  const Address child = bytes::hex("0x95000000000000000000000000000000000000e2");
  const evmc::bytes32 slot{};

  // Pre-call canonical state: the parent slot already holds 5 and the
  // transaction-original map is empty after the root commit. This makes the
  // metadata-discard oracle below non-trivial.
  env.executor.set_storage(addressOf(parent), slot, word(5));
  env.context.commit();

  // Child body performs a real nested SSTORE(0, 9).
  const Bytes childRuntime{
    0x60, 0x09, 0x60, 0x00, 0x55,
    0x00
  };
  // Parent body performs SSTORE(0, 7), then CALL(gas, child, 0, 0, 0, 0, 0).
  const Bytes parentRuntime{
    0x60, 0x07, 0x60, 0x00, 0x55,
    0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
    0x73, 0x95,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xe2,
    0x61, 0xff, 0xff,
    0xf1, 0x50,
    0x00
  };
  installEvm(env, parent, parentRuntime);
  installEvm(env, child, childRuntime);

  Gas gas(1'000'000);
  EncodedCallMessage message(ORIGIN_ADDRESS, parent, gas, uint256_t(0), Bytes{});
  env.executor.execute(message);

  // The mutable eth_call-style body really executed both writes first.
  CHECK(env.executor.get_storage(addressOf(parent), slot) == word(7));
  CHECK(env.executor.get_storage(addressOf(child), slot) == word(9));

  // Discard the temporary transaction exactly like an eth_call simulation.
  env.context.revert();

  // Canonical Storage and the journal/current view are back to the pre-call
  // state: the parent keeps its durable 5, the child's temporary 9 is gone.
  CHECK(env.executor.get_storage(addressOf(parent), slot) == word(5));
  CHECK(env.executor.get_storage(addressOf(child), slot) == evmc::bytes32{});
  CHECK(env.storage.size() == 1);

  // Transaction-original metadata is discarded as well. The child slot now has
  // a fresh original of 0, so a new 0 -> 9 write is ADDED; the earlier
  // baseline reports MODIFIED unconditionally.
  CHECK(env.executor.set_storage(addressOf(child), slot, word(9)) == EVMC_STORAGE_ADDED);

  // Change the parent's canonical word behind the journal to 9. If the
  // simulation's original 5 had leaked, classifying 9 -> 5 would report
  // MODIFIED_RESTORED; a cleared map captures 9 and reports MODIFIED.
  env.storage.insert_or_assign(StorageKey{parent, Hash{}}, Hash(uint256_t(9)));
  CHECK(env.executor.set_storage(addressOf(parent), slot, word(5)) == EVMC_STORAGE_MODIFIED);
}




namespace TCreationBoundaryEdge {
  const Address creator = bytes::hex("0x6b00000000000000000000000000000000000001");
  const Hash salt(uint256_t(17));
  // MSTORE8 touches one memory word in both programs. Only RETURN's length
  // differs, so the one-byte program owes exactly 200 extra deposit gas.
  const Bytes oneByteInit{0x60, 0xfe, 0x60, 0x00, 0x53, 0x60, 0x01, 0x60, 0x00, 0xf3};

  evmc_message create2(const Bytes& initcode, int64_t gas, uint256_t value = 0) {
    evmc_message msg{};
    msg.kind = EVMC_CREATE2;
    msg.gas = gas;
    msg.sender = bytes::cast<evmc_address>(creator);
    msg.recipient = bytes::cast<evmc_address>(generateContractAddress(creator, salt, initcode));
    msg.input_data = initcode.data();
    msg.input_size = initcode.size();
    msg.value = EVMCConv::uint256ToEvmcUint256(value);
    return msg;
  }
}

TEST_CASE("CREATE2 deposit gas boundary rolls back a prefunded empty-code destination",
          "[unit][contract][evm-creation-edge]") {
  using namespace TCreationBoundaryEdge;
  Bytes emptyInit = oneByteInit;
  emptyInit[6] = 0x00;
  MockedEnvironment reference;
  reference.accounts.emplace(creator, Account(100, 4));
  auto referenceMsg = create2(emptyInit, 1'000'000);
  const auto referenceResult = reference.executor.call(referenceMsg);
  REQUIRE(referenceResult.status_code == EVMC_SUCCESS);
  const int64_t emptyCost = 1'000'000 - referenceResult.gas_left;
  REQUIRE(emptyCost >= 100'000);
  REQUIRE(referenceResult.gas_left > 0);

  const Address destination = generateContractAddress(creator, salt, oneByteInit);
  MockedEnvironment insufficient;
  insufficient.accounts.emplace(creator, Account(100, 4));
  insufficient.accounts.emplace(destination, Account(7, 0));
  auto staleCode = std::make_shared<Bytes>();
  const Hash staleHash(uint256_t(9));
  insufficient.accounts.at(destination)->code = staleCode;
  insufficient.accounts.at(destination)->codeHash = staleHash;
  auto enclosing = insufficient.context.checkpoint();
  auto tooLittle = create2(oneByteInit, emptyCost + 199, 11);
  const auto failed = insufficient.executor.call(tooLittle);
  CHECK(failed.status_code == EVMC_OUT_OF_GAS);
  CHECK(failed.gas_left == 0);
  CHECK(failed.output_size == 0);
  CHECK_FALSE(insufficient.executor.hasBodyAbort());
  CHECK(insufficient.accounts.at(creator)->nonce == 5);
  CHECK(insufficient.accounts.at(creator)->balance == uint256_t(100));
  CHECK(insufficient.accounts.at(destination)->nonce == 0);
  CHECK(insufficient.accounts.at(destination)->balance == uint256_t(7));
  CHECK(insufficient.accounts.at(destination)->code == staleCode);
  CHECK(insufficient.accounts.at(destination)->codeHash == staleHash);
  CHECK(insufficient.accounts.at(destination)->contractType == ContractType::NOT_A_CONTRACT);
  CHECK(insufficient.accounts.size() == 2);
  CHECK(insufficient.evmContracts.empty());
  CHECK(insufficient.storage.empty());
  CHECK(insufficient.context.getEvents().empty());
  enclosing.revert();
  CHECK(insufficient.accounts.at(creator)->nonce == 4);

  MockedEnvironment exact;
  exact.accounts.emplace(creator, Account(100, 4));
  exact.accounts.emplace(destination, Account(7, 0));
  auto justEnough = create2(oneByteInit, emptyCost + 200, 11);
  const auto succeeded = exact.executor.call(justEnough);
  REQUIRE(succeeded.status_code == EVMC_SUCCESS);
  CHECK(succeeded.gas_left == 0);
  CHECK(exact.accounts.at(creator)->nonce == 5);
  CHECK(exact.accounts.at(creator)->balance == uint256_t(89));
  CHECK(exact.accounts.at(destination)->nonce == 1);
  CHECK(exact.accounts.at(destination)->balance == uint256_t(18));
  REQUIRE(exact.accounts.at(destination)->code != nullptr);
  CHECK(*exact.accounts.at(destination)->code == Bytes{0xfe});
}

TEST_CASE("CREATE2 collision admission precedes initcode and endowment at distant storage and replay",
          "[unit][contract][evm-creation-edge]") {
  using namespace TCreationBoundaryEdge;
  const Address destination = generateContractAddress(creator, salt, oneByteInit);

  SECTION("nonzero storage at slot 256 collides without changing an eligible prefund") {
    MockedEnvironment env;
    env.accounts.emplace(creator, Account(100, 4));
    env.accounts.emplace(destination, Account(7, 0));
    const StorageKey key{destination, Hash(uint256_t(256))};
    env.storage.emplace(key, Hash(uint256_t(33)));
    auto msg = create2(oneByteInit, 1'000'000, 11);
    const auto result = env.executor.call(msg);
    CHECK(result.status_code == EVMC_INVALID_INSTRUCTION);
    CHECK(result.gas_left == 0);
    CHECK(result.output_size == 0);
    CHECK_FALSE(env.executor.hasBodyAbort());
    CHECK(env.accounts.at(creator)->nonce == 5);
    CHECK(env.accounts.at(creator)->balance == uint256_t(100));
    CHECK(env.accounts.at(destination)->nonce == 0);
    CHECK(env.accounts.at(destination)->balance == uint256_t(7));
    CHECK(env.accounts.at(destination)->code == nullptr);
    CHECK(env.accounts.size() == 2);
    REQUIRE(env.storage.size() == 1);
    CHECK(env.storage.at(key) == Hash(uint256_t(33)));
    CHECK(env.evmContracts.empty());
    CHECK(env.context.getEvents().empty());
  }

  SECTION("identical second CREATE2 collides after a successful empty-runtime creation") {
    MockedEnvironment env;
    env.accounts.emplace(creator, Account(100, 4));
    Bytes emptyInit = oneByteInit;
    emptyInit[6] = 0x00;
    const Address emptyDestination = generateContractAddress(creator, salt, emptyInit);
    auto first = create2(emptyInit, 1'000'000, 11);
    REQUIRE(env.executor.call(first).status_code == EVMC_SUCCESS);
    REQUIRE(env.accounts.contains(emptyDestination));
    CHECK(env.accounts.at(emptyDestination)->nonce == 1);
    CHECK(env.accounts.at(emptyDestination)->code == nullptr);
    auto second = create2(emptyInit, 1'000'000, 13);
    const auto result = env.executor.call(second);
    CHECK(result.status_code == EVMC_INVALID_INSTRUCTION);
    CHECK(result.gas_left == 0);
    CHECK(result.output_size == 0);
    CHECK_FALSE(env.executor.hasBodyAbort());
    CHECK(env.accounts.at(creator)->nonce == 6);
    CHECK(env.accounts.at(creator)->balance == uint256_t(89));
    CHECK(env.accounts.at(emptyDestination)->nonce == 1);
    CHECK(env.accounts.at(emptyDestination)->balance == uint256_t(11));
    CHECK(env.accounts.at(emptyDestination)->code == nullptr);
    CHECK(env.accounts.size() == 2);
    CHECK(env.evmContracts.empty());
    CHECK(env.storage.empty());
  }
}
