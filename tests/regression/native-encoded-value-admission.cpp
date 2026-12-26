#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contracthost.h"
#include "contract/dynamiccontract.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
#include "bytes/cast.h"
#include "../sdktestsuite.hpp"
#include <array>
#include <map>
#include <memory>
#include <string>

namespace TNativeValueEdge {
Address address(uint8_t last) { Bytes raw(20,0);raw[0]=0xb9;raw.back()=last;return Address(raw); }
const Address sender=address(1), target=address(2), evm=address(3), parentCaller=address(4);
Bytes selector(const char* signature) {
  const auto raw=UintConv::uint32ToBytes(Utils::makeFunctor(signature).value);return Bytes(raw.begin(),raw.end());
}
class Probe final : public DynamicContract {
  SafeUint256_t total_{this};
public:
  unsigned entries=0;
  Address seenCaller{};
  uint256_t seenValue=0,adapterValue=0,childValue=0;
  bool fail=false,exhaust=false,rejectChild=false,restored=false,exhausted=false;
  unsigned completedViews=0;
  Probe() : DynamicContract("NativeValueProbe",target,sender,8080) {
    total_.commit();total_.enableRegister();registerContractFunctions();
    caller_=parentCaller;value_=77;
  }
  uint256_t total() const { return total_.get(); }
  uint256_t pay() {
    ++entries;seenCaller=getCaller();seenValue=getValue();total_+=getValue();
    const uint256_t amount=getValue();emitEvent("ValueSeen",std::make_tuple(EventParam<uint256_t,false>(amount)));
    // Spend real shared native gas through bounded nested view dispatches.
    if (exhaust) try {
      for (unsigned i=0;i<2000;++i) {
        getHost()->callContractViewFunction(this,target,&Probe::view);
        ++completedViews;
      }
    } catch (const OutOfGas&) { exhausted=true; throw; }
    if (fail) throw DynamicException("late value probe failure");
    return amount;
  }
  uint256_t nonpay() { ++entries;total_+=1;return getValue(); }
  uint256_t view() const { return getValue(); }
  uint256_t nested() {
    const auto from=getCaller();const auto amount=getValue();auto* host=getHost();
    total_+=amount;
    try {
      if (rejectChild) childValue=host->callContractFunction(this,target,uint256_t(3),&Probe::nonpay);
      else childValue=host->callContractFunction(this,target,uint256_t(3),&Probe::pay);
    } catch (const std::exception&) { total_+=999; }
    restored=getCaller()==from && getValue()==amount && getHost()==host;
    return amount;
  }
  static void registerContract() {
    DynamicContract::registerContractMethods<Probe>(std::vector<std::string>{},
      std::make_tuple("pay",&Probe::pay,FunctionTypes::Payable,std::vector<std::string>{}),
      std::make_tuple("nonpay",&Probe::nonpay,FunctionTypes::NonPayable,std::vector<std::string>{}),
      std::make_tuple("view",&Probe::view,FunctionTypes::View,std::vector<std::string>{}),
      std::make_tuple("nested",&Probe::nested,FunctionTypes::Payable,std::vector<std::string>{}));
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("pay",&Probe::pay,FunctionTypes::Payable,this),
      std::make_tuple("nonpay",&Probe::nonpay,FunctionTypes::NonPayable,this),
      std::make_tuple("view",&Probe::view,FunctionTypes::View,this),
      std::make_tuple("nested",&Probe::nested,FunctionTypes::Payable,this));
  }
  void receive(const evmc_message& msg) override { adapterValue=EVMCConv::evmcUint256ToUint256(msg.value);pay(); }
  Bytes fallback(const evmc_message& msg) override { adapterValue=EVMCConv::evmcUint256ToUint256(msg.value);pay();return Bytes{0xab,0x00,0xcd}; }
};
struct OfflineChain : Blockchain { using Blockchain::Blockchain;Storage& storage(){return storage_;} };
// Transparent test-only VM boundary observer. The real engine receives the
// actual host/context; only its CALL callback is wrapped to copy child results.
struct ObservedVM : evmc_vm {
  std::unique_ptr<evmc_vm,void(*)(evmc_vm*)> engine{evmc_create_evmone(),evmc_destroy};
  inline static thread_local ObservedVM* active=nullptr;
  const evmc_host_interface* original=nullptr;
  bool nativeCalled=false;
  int64_t childGasIn=-1,childGasLeft=-1;
  evmc_status_code childStatus=EVMC_FAILURE;
  ObservedVM() : evmc_vm{} {
    REQUIRE(engine);
    execute=[](evmc_vm* raw,const evmc_host_interface* host,evmc_host_context* context,
               evmc_revision revision,const evmc_message* message,const uint8_t* code,size_t size) {
      auto& self=*static_cast<ObservedVM*>(raw);
      auto* previous=active;auto* previousHost=self.original;
      active=&self;self.original=host;
      auto observed=*host;
      observed.call=[](evmc_host_context* childContext,const evmc_message* child) {
        auto& observer=*active;
        auto result=observer.original->call(childContext,child);
        if(child->kind==EVMC_CALL && Address(child->recipient)==target) {
          observer.nativeCalled=true;observer.childGasIn=child->gas;
          observer.childGasLeft=result.gas_left;observer.childStatus=result.status_code;
        }
        return result;
      };
      const auto result=evmc_execute(self.engine.get(),&observed,context,revision,message,code,size);
      self.original=previousHost;active=previous;
      return result;
    };
  }
};
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("nativeValueEdge");
  OfflineChain chain{SDKTestSuite::getOptionsForTest(root),root};
  ObservedVM vm;
  ExecutionContext::Storage slots;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  ExecutionContext context=ExecutionContext::Builder().storage(slots).storageOccupancy(occupancy)
    .accounts(accounts).contracts(contracts).evmContracts(code).blockGasLimit(3'000'000)
    .blockNumber(1).blockTimestamp(1).txIndex(0).blockCoinbase(Address{}).txOrigin(sender)
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(8080)).txGasPrice(uint256_t(0)).build();
  Probe* probe=nullptr;
  const uint256_t initial=(uint256_t(1)<<255)+0x10203;
  Fixture() {
    Probe::registerContract();context.createAccount(sender).setBalance(initial);
    auto owned=std::make_unique<Probe>();probe=owned.get();context.addContract(target,std::move(owned));context.commit();
  }
  std::map<Address,Bytes> state() const {
    std::map<Address,Bytes> result;for(const auto& [at,account]:accounts)result.emplace(at,account->serialize());return result;
  }
  size_t events() { return chain.storage().events().getEvents({.fromBlock=1,.toBlock=1},100).size(); }
  void frameRestored() {
    CHECK(probe->getHost()==nullptr);CHECK(probe->caller_==parentCaller);CHECK(probe->value_==77);
    CHECK_FALSE(context.isReadOnly());CHECK(context.getEvents().empty());CHECK(ObservedVM::active==nullptr);
  }
  struct Result {
    enum class Cause { None,OutOfGas,VM,Other } cause=Cause::None;
    bool success=false;Bytes output;uint256_t gas=0;std::string error,decoded;
  };
  Result run(const Address& at,const uint256_t& value,const Bytes& input,bool simulate=false,uint64_t budget=1'000'000) {
    Gas gas(budget);EncodedCallMessage msg(sender,at,gas,value,input);Result result;
    {
      ContractHost host(&vm,chain.storage(),Hash{},context,simulate?ContractHost::ExecutionMode::Simulation:ContractHost::ExecutionMode::IncludedTransaction);
      try {result.output=simulate?host.simulate(msg):host.execute(msg);result.success=true;}
      catch(const OutOfGas& error) {result.cause=Result::Cause::OutOfGas;result.error=error.what();}
      catch(const VMExecutionError& error) {
        result.cause=Result::Cause::VM;result.error=error.what();
        if(!error.data().empty())result.decoded=ABI::Decoder::decodeError(error.data());
      }
      catch(const std::exception& error) {result.cause=Result::Cause::Other;result.error=error.what();}
    }
    result.gas=uint256_t(gas);frameRestored();return result;
  }
  void forwarder(const Bytes& input,uint16_t childGas=0xffff) {
    REQUIRE(input.size()<=255);
    // Persist a marker and LOG0, copy all root input, CALL target with root
    // CALLVALUE, ignore failure and return its bit. The failure must still poison root.
    Bytes runtime{0x60,0x01,0x5f,0x55,0x5f,0x5f,0xa0,0x36,0x5f,0x5f,0x37,
      0x60,0x20,0x5f,0x36,0x5f,0x34,0x73};
    runtime.insert(runtime.end(),target.begin(),target.end());
    runtime.insert(runtime.end(),{0x61,uint8_t(childGas>>8),uint8_t(childGas),0xf1,0x5f,0x52,0x60,0x20,0x5f,0xf3});
    auto account=context.createAccount(evm);account.setNonce(1);account.setContractType(ContractType::EVM);
    const auto hash=Utils::sha3(runtime);account.setCode(context.checkEVMContract(hash,runtime),hash);context.commit();
  }
};
}

TEST_CASE("Independent native value magnitudes agree across direct and EVM-caught admission",
          "[regression][native-value-edge]") {
  using namespace TNativeValueEdge;
  const std::array<uint256_t,5> values{0,1,(uint256_t(1)<<32)+1,(uint256_t(1)<<128)+0x1234,(uint256_t(1)<<248)+0x1020304};
  for(const auto& amount:values) for(int method:{0,1,2}) for(bool throughEvm:{false,true}) {
    DYNAMIC_SECTION("value="<<amount<<" method="<<method<<" evm="<<throughEvm) {
      Fixture env;const auto input=selector(method==0?"pay()":method==1?"nonpay()":"view()");
      if(throughEvm)env.forwarder(input);
      const auto before=env.state();const auto result=env.run(throughEvm?evm:target,amount,input);
      const bool accepted=method==0||amount==0;
      CHECK(result.success==accepted);
      if(!accepted) {
        CHECK(env.state()==before);CHECK(env.probe->entries==0);CHECK(env.probe->total()==0);CHECK(env.slots.empty());CHECK(env.events()==0);
      } else {
        REQUIRE(result.output.size()==32);
        CHECK(UintConv::bytesToUint256(result.output)==(throughEvm?uint256_t(1):amount));
        CHECK(env.accounts.at(sender)->balance==env.initial-amount);CHECK(env.accounts.at(target)->balance==amount);
        CHECK(env.probe->total()==(method==0?amount:method==1?uint256_t(1):uint256_t(0)));
        if(method==0){CHECK(env.probe->seenCaller==(throughEvm?evm:sender));CHECK(env.probe->seenValue==amount);}
        if(throughEvm){CHECK(env.accounts.at(evm)->balance==0);CHECK(env.context.retrieve(evm,Hash{})==Hash(uint256_t(1)));}
        CHECK(env.events()==size_t((method==0?1:0)+(throughEvm?1:0)));
      }
      CHECK(env.accounts.at(sender)->nonce==0);CHECK(env.accounts.at(target)->nonce==1);
    }
  }
}

TEST_CASE("Native body failures and charge boundaries cannot retain preceding EVM or value effects",
          "[regression][native-value-edge]") {
  using namespace TNativeValueEdge;
  for(int failure:{0,1,2,3}) for(bool throughEvm:{false,true}) {
    DYNAMIC_SECTION("failure="<<failure<<" evm="<<throughEvm) {
      Fixture env;const auto input=selector("pay()");
      env.probe->fail=failure==0;env.probe->exhaust=failure==1;
      if(throughEvm)env.forwarder(input,failure==2?500:0xffff);
      const auto before=env.state();
      const auto result=env.run(throughEvm?evm:target,uint256_t(throughEvm&&failure==2?0:19),input,false,
        failure==3?CONTRACT_EXECUTION_COST-1:(!throughEvm&&failure==2?CONTRACT_EXECUTION_COST:1'000'000));
      CHECK_FALSE(result.success);CHECK(env.state()==before);CHECK(env.probe->total()==0);
      CHECK(env.slots.empty());CHECK(env.occupancy.nonzero.empty());CHECK(env.events()==0);
      CHECK(env.probe->entries==unsigned(failure<2?1:0));
      if(failure==0) {
        CHECK_FALSE(env.probe->exhausted);CHECK(env.probe->completedViews==0);
        if(!throughEvm) {CHECK(result.cause==Fixture::Result::Cause::VM);CHECK(result.decoded=="late value probe failure");CHECK(result.gas==978000);}
        else {CHECK(env.vm.nativeCalled);CHECK(env.vm.childStatus==EVMC_REVERT);CHECK(env.vm.childGasLeft==66835);}
      } else {
        if(!throughEvm||failure==3) {
          CHECK(result.gas==0);
          if(failure==1) {CHECK(result.cause==Fixture::Result::Cause::VM);CHECK(result.decoded=="Out of gas");}
          else CHECK(result.cause==Fixture::Result::Cause::OutOfGas);
        }
        if(failure==1) {
          REQUIRE(env.probe->exhausted);
          // Direct: (1,000,000 - 21,000 - 1,000)/1,000 =978.
          // EVM: (65,535 + 2,300 stipend - 1,000)/1,000 =66.
          CHECK(env.probe->completedViews==unsigned(throughEvm?66:978));
        } else {CHECK_FALSE(env.probe->exhausted);CHECK(env.probe->completedViews==0);}
        if(throughEvm&&failure!=3) {
          REQUIRE(env.vm.nativeCalled);CHECK(env.vm.childGasIn==(failure==2?500:67835));
          CHECK(env.vm.childGasLeft==0);
          // Encoded in-body native OutOfGas is error-wrapped to EVMC_REVERT;
          // the pre-dispatch charge escapes as EVMC_OUT_OF_GAS.
          CHECK(env.vm.childStatus==(failure==2?EVMC_OUT_OF_GAS:EVMC_REVERT));
          CHECK(result.gas>0);
        } else CHECK_FALSE(env.vm.nativeCalled);
      }
    }
  }
}

TEST_CASE("Native self-reentrant differing values restore parent frame and rejected children poison caught roots",
          "[regression][native-value-edge]") {
  using namespace TNativeValueEdge;
  for(bool reject:{false,true})for(bool discard:{false,true}) {
    DYNAMIC_SECTION("reject="<<reject<<" discard="<<discard) {
      Fixture env;env.probe->rejectChild=reject;const auto before=env.state();
      const auto result=env.run(target,uint256_t(19),selector("nested()"),discard);
      CHECK(result.success==!reject);CHECK(env.probe->restored);
      const bool persists=!reject&&!discard;
      CHECK(env.probe->total()==uint256_t(persists?22:0));CHECK(env.events()==size_t(persists?1:0));
      if(persists){CHECK(env.accounts.at(sender)->balance==env.initial-19);CHECK(env.accounts.at(target)->balance==19);CHECK(env.probe->childValue==3);CHECK(env.probe->seenCaller==target);CHECK(env.probe->seenValue==3);}
      else CHECK(env.state()==before);
    }
  }
}

TEST_CASE("Receive fallback and payable simulation preserve adapter value and discard native state",
          "[regression][native-value-edge]") {
  using namespace TNativeValueEdge;
  for(int route:{0,1,2})for(bool discard:{false,true})for(bool fail:{false,true}) {
    DYNAMIC_SECTION("route="<<route<<" discard="<<discard<<" fail="<<fail) {
      Fixture env;env.probe->fail=fail;const auto before=env.state();const uint256_t amount=(uint256_t(1)<<128)+7;
      const Bytes input=route==0?Bytes{}:route==1?Bytes{0xfe,0xed,0x00,0xff}:selector("pay()");
      const auto result=env.run(target,amount,input,discard);CHECK(result.success==!fail);
      CHECK(env.probe->seenValue==amount);CHECK(env.probe->seenCaller==sender);
      if(route<2)CHECK(env.probe->adapterValue==amount);
      const bool persists=!discard&&!fail;
      CHECK(env.probe->total()==(persists?amount:uint256_t(0)));CHECK(env.events()==size_t(persists?1:0));
      if(!persists)CHECK(env.state()==before);
      else {CHECK(env.accounts.at(sender)->balance==env.initial-amount);CHECK(env.accounts.at(target)->balance==amount);}
      if(!fail&&route==1)CHECK(result.output==Bytes{0xab,0x00,0xcd});
    }
  }
}
