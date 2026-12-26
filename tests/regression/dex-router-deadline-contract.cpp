#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/contractreflectioninterface.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace TDeadline {
const uint256_t price=2'500'000'000ULL;
const uint256_t reserve=1'000'000'000'000'000'000ULL;
const uint256_t amount=1'000'000'000'000'000ULL;
// Independently calculated integer 0.3% constant-product quotes at equal 1e18 reserves.
const uint256_t exactInputOutput=996'006'981'039'903ULL;
const uint256_t exactOutputInput=1'004'013'040'121'366ULL;
const Address recipient=bytes::hex("0xa480000000000000000000000000000000000001");
constexpr uint64_t epoch=1'700'000'000'000'000ULL;
const std::array<std::string,10> signatures{{
  "addLiquidity(address,address,uint256,uint256,uint256,uint256,address,uint256)",
  "addLiquidityNative(address,uint256,uint256,uint256,address,uint256)",
  "removeLiquidity(address,address,uint256,uint256,uint256,address,uint256)",
  "removeLiquidityNative(address,uint256,uint256,uint256,address,uint256)",
  "swapExactTokensForTokens(uint256,uint256,address[],address,uint256)",
  "swapTokensForExactTokens(uint256,uint256,address[],address,uint256)",
  "swapExactNativeForTokens(uint256,address[],address,uint256)",
  "swapTokensForExactNative(uint256,uint256,address[],address,uint256)",
  "swapExactTokensForNative(uint256,uint256,address[],address,uint256)",
  "swapNativeForExactTokens(uint256,uint256,address[],address,uint256)"
}};
template<class... Args> Bytes input(const std::string& name,const Args&... args) {
  const auto functor=ABI::FunctorEncoder::encode<Args...>(name);
  Bytes data=Utils::makeBytes(UintConv::uint32ToBytes(functor.value));
  if constexpr(sizeof...(Args)>0) Utils::appendBytes(data,ABI::Encoder::encodeData(args...));
  return data;
}
bool equalSnapshots(const std::string& a,const std::string& b) {
  const auto left=DB(a).getBatch(Bytes{}),right=DB(b).getBatch(Bytes{});
  return left.size()==right.size() && std::equal(left.begin(),left.end(),right.begin(),
    [](const auto& x,const auto& y){return x.key==y.key && x.value==y.value;});
}
struct Observation {
  std::map<std::pair<Address,Address>,uint256_t> tokens;
  std::map<Address,uint256_t> native,supply;
};
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("dexDeadline");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  const PrivKey key=Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address owner=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  Blockchain chain{options,root};
  Address a,b,wrapped,factory,router,ab,aw;
  uint64_t serial=0;
  struct Outcome { bool success;uint64_t gas; };
  static Outcome execute(Blockchain& node,const FinalizedBlock& body) {
    std::vector<bool> ok;std::vector<uint64_t> gas;std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(body,ok,gas,updates);
    REQUIRE(ok.size()==1);REQUIRE(gas.size()==1);
    const auto metadata=node.storage().getTxAdditionalData(body.getTxs()[0]->hash());
    REQUIRE(metadata.has_value());CHECK(metadata->succeeded==ok[0]);CHECK(metadata->gasUsed==gas[0]);
    return {bool(ok[0]),gas[0]};
  }
  std::shared_ptr<FinalizedBlock> block(const Address& target,const uint256_t& value,
                                      const Bytes& data,uint64_t timestamp) {
    const auto nonce=chain.state().getNativeNonce(owner);
    const TxBlock tx(target,owner,data,options.getChainID(),nonce,value,0,price,2'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx)};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},timestamp,chain.state().getHeight()+1,std::move(txs),Hash(uint256_t(++serial)),Hash{});
  }
  template<class... Args> void setupCall(const Address& target,const uint256_t& value,
                                       const std::string& name,const Args&... args) {
    REQUIRE(execute(chain,*block(target,value,input(name,args...),epoch-100)).success);
  }
  template<class... Args> Address deploy(const std::string& name,const Args&... args) {
    const auto nonce=chain.state().getNativeNonce(owner);
    setupCall(ProtocolContractAddresses.at("ContractManager"),0,name,args...);
    return generateContractAddress(nonce,owner);
  }
  template<class R,class... Args> R query(const Address& target,const std::string& name,const Args&... args) {
    const auto data=input(name,args...);Gas gas(1'000'000);
    EncodedStaticCallMessage msg(owner,target,gas,data);
    return std::get<0>(ABI::Decoder::decodeData<R>(chain.state().ethCall(msg)));
  }
  Fixture() {
    chain.state().initChain(9,1'699'999'999ULL,{{validator,10}});
    chain.state().setBalance(owner,uint256_t("1000000000000000000000000"));
    const uint256_t supply("1000000000000000000000000");
    a=deploy("createNewERC20Contract",std::string("A"),std::string("A"),uint8_t(18),supply);
    b=deploy("createNewERC20Contract",std::string("B"),std::string("B"),uint8_t(18),supply);
    wrapped=deploy("createNewNativeWrapperContract",std::string("W"),std::string("W"),uint8_t(18));
    factory=deploy("createNewDEXV2FactoryContract",owner);
    router=deploy("createNewDEXV2Router02Contract",factory,wrapped);
    setupCall(a,0,"approve",router,supply);setupCall(b,0,"approve",router,supply);
    setupCall(router,0,"addLiquidity",a,b,reserve,reserve,uint256_t(0),uint256_t(0),owner,uint256_t(epoch));
    setupCall(router,reserve,"addLiquidityNative",a,reserve,uint256_t(0),uint256_t(0),owner,uint256_t(epoch));
    ab=query<Address>(factory,"getPair",a,b);aw=query<Address>(factory,"getPair",a,wrapped);
    REQUIRE(ab!=Address{});REQUIRE(aw!=Address{});
    setupCall(ab,0,"approve",router,supply);setupCall(aw,0,"approve",router,supply);
    REQUIRE(query<uint256_t>(ab,"totalSupply")==reserve);
    REQUIRE(query<uint256_t>(aw,"totalSupply")==reserve);
    chain.state().saveSnapshot(root+"/seed");
  }
  Observation observe() {
    Observation result;
    for (const auto& token:{a,b,wrapped,ab,aw}) {
      result.supply[token]=query<uint256_t>(token,"totalSupply");
      for (const auto& who:{owner,recipient,ab,aw,router,wrapped})
        result.tokens[{token,who}]=query<uint256_t>(token,"balanceOf",who);
    }
    for (const auto& who:{owner,recipient,ab,aw,router,wrapped})
      result.native[who]=chain.state().getNativeBalance(who);
    return result;
  }
  std::pair<Bytes,uint256_t> operation(unsigned op,const uint256_t& deadline) {
    const std::vector<Address> pathAB{a,b},pathWA{wrapped,a},pathAW{a,wrapped};
    const uint256_t zero=0,limit=amount*2;
    switch(op) {
      case 0:return {input("addLiquidity",a,b,amount,amount,zero,zero,owner,deadline),0};
      case 1:return {input("addLiquidityNative",a,amount,zero,zero,owner,deadline),amount};
      case 2:return {input("removeLiquidity",a,b,amount,zero,zero,recipient,deadline),0};
      case 3:return {input("removeLiquidityNative",a,amount,zero,zero,recipient,deadline),0};
      case 4:return {input("swapExactTokensForTokens",amount,zero,pathAB,recipient,deadline),0};
      case 5:return {input("swapTokensForExactTokens",amount,limit,pathAB,recipient,deadline),0};
      case 6:return {input("swapExactNativeForTokens",zero,pathWA,recipient,deadline),amount};
      case 7:return {input("swapTokensForExactNative",amount,limit,pathAW,recipient,deadline),0};
      case 8:return {input("swapExactTokensForNative",amount,zero,pathAW,recipient,deadline),0};
      case 9:return {input("swapNativeForExactTokens",amount,limit,pathWA,recipient,deadline),limit};
    }
    throw std::logic_error("unknown deadline case");
  }
  void expected(Observation& e,unsigned op) {
    auto move=[&](const Address& token,const Address& from,const Address& to,const uint256_t& n) {
      e.tokens.at({token,from})-=n;e.tokens.at({token,to})+=n;
    };
    if (op<4) {
      const bool native=op%2,add=op<2;const auto pair=native?aw:ab;
      if (add) {
        move(a,owner,pair,amount);
        e.tokens.at({pair,owner})+=amount;e.supply.at(pair)+=amount;
        if (!native) move(b,owner,pair,amount);
        else {
          e.tokens.at({wrapped,pair})+=amount;e.supply.at(wrapped)+=amount;
          e.native.at(owner)-=amount;e.native.at(wrapped)+=amount;
        }
      } else {
        move(a,pair,recipient,amount);
        e.tokens.at({pair,owner})-=amount;e.supply.at(pair)-=amount;
        if (!native) move(b,pair,recipient,amount);
        else {
          e.tokens.at({wrapped,pair})-=amount;e.supply.at(wrapped)-=amount;
          e.native.at(wrapped)-=amount;e.native.at(recipient)+=amount;
        }
      }
    } else {
      const bool exactOutput=op==5 || op==7 || op==9;
      const uint256_t in=exactOutput?exactOutputInput:amount;
      const uint256_t out=exactOutput?amount:exactInputOutput;
      if (op<=5) {move(a,owner,ab,in);move(b,ab,recipient,out);}
      else if (op==6 || op==9) {
        e.native.at(owner)-=in;e.native.at(wrapped)+=in;e.supply.at(wrapped)+=in;
        e.tokens.at({wrapped,aw})+=in;move(a,aw,recipient,out);
      } else {
        move(a,owner,aw,in);e.tokens.at({wrapped,aw})-=out;e.supply.at(wrapped)-=out;
        e.native.at(wrapped)-=out;e.native.at(recipient)+=out;
      }
    }
  }
};
}

TEST_CASE("DEX deadline documentation and ten native signatures retain their contract",
          "[regression][dex-deadline][dex-deadline-docs]") {
  using namespace TDeadline;
  // __FILE__ is the absolute path of this test; no runtime ancestor search.
  const auto path=std::filesystem::path(__FILE__).parent_path().parent_path().parent_path()/
    "src/contract/templates/dexv2/dexv2router02.h";
  std::ifstream file(path);REQUIRE(file.is_open());
  std::string line;unsigned parameters=0;
  while(std::getline(file,line)) if(line.find("@param deadline")!=std::string::npos) {
    ++parameters;CHECK(line.find("epoch microseconds")!=std::string::npos);
    CHECK(line.find("equality is accepted")!=std::string::npos);
  }
  CHECK(parameters==11);
  DEXV2Router02::registerContract();
  std::map<std::string,std::string> actual;
  for (const auto& method:ContractReflectionInterface::getFunctionsDataStructure<DEXV2Router02>()) {
    std::string signature=method.name+"(";
    for(size_t i=0;i<method.inputs.size();++i) {if(i) signature+=",";signature+=method.inputs[i].first;}
    actual[method.name]=signature+")";
  }
  for(const auto& signature:signatures) {
    const auto name=signature.substr(0,signature.find('('));
    REQUIRE(actual.contains(name));CHECK(actual.at(name)==signature);
  }
}

TEST_CASE("All ten DEX operations complete at exact microsecond equality and discard expired bodies",
          "[regression][dex-deadline][dex-deadline-runtime]") {
  using namespace TDeadline;
  Fixture env;
  const auto transfer=Utils::sha3(StrConv::stringToBytes("Transfer(address,address,uint256)"));
  for (const uint64_t t:{epoch,epoch+123'456}) {
    for(unsigned op=0;op<10;++op) {
      for(const int boundary:{-2,-1,0,1}) {
        DYNAMIC_SECTION("T="<<t<<" operation="<<signatures[op]<<" deadline case="<<boundary) {
          env.chain.state().loadSnapshot(env.root+"/seed",false);
          const uint256_t deadline=boundary==-2?uint256_t(t/1'000'000):
            uint256_t(boundary==-1?t-1:t+uint64_t(boundary));
          const auto [data,value]=env.operation(op,deadline);
          auto expected=env.observe();
          const auto nonce=env.chain.state().getNativeNonce(env.owner);
          const auto body=env.block(env.router,value,data,t);
          const auto outcome=Fixture::execute(env.chain,*body);
          REQUIRE(ContractGlobals::getBlockTimestamp()==t);
          const bool succeeds=boundary>=0;
          CHECK(outcome.success==succeeds);CHECK(outcome.gas>21'000);
          CHECK(env.chain.state().getNativeNonce(env.owner)==nonce+1);
          if(succeeds) env.expected(expected,op);
          expected.native.at(env.owner)-=price*outcome.gas;
          const auto observed=env.observe();
          CHECK(observed.tokens==expected.tokens);CHECK(observed.supply==expected.supply);
          CHECK(observed.native==expected.native);
          const auto events=env.chain.storage().events().getEvents({.blockHash=body->getHash()},100);
          const auto storedTrace=env.chain.storage().getCallTrace(body->getTxs()[0]->hash());
          REQUIRE(storedTrace.has_value());
          CHECK(storedTrace->status==(succeeds?trace::CallStatus::SUCCEEDED:trace::CallStatus::EXECUTION_REVERTED));
          if(succeeds) {
            CHECK(std::count_if(events.begin(),events.end(),[&](const auto& event) {
              return !event.getTopics().empty() && event.getTopics()[0]==transfer;
            })>=2);
          } else {
            CHECK(events.empty());CHECK(storedTrace->calls.empty());
            const std::string expired="EXPIRED";
            CHECK(std::search(storedTrace->output.begin(),storedTrace->output.end(),expired.begin(),expired.end())!=storedTrace->output.end());
          }
          // Representative successful/failed native-output paths: exact full
          // snapshot replay, gross gas, receipt metadata, trace tree and events.
          if(t!=epoch && op==3 && (boundary==-1 || boundary==0)) {
            const auto after=env.root+"/after"+std::to_string(env.serial);
            env.chain.state().saveSnapshot(after);
            const auto replayRoot=SDKTestSuite::createTestDumpPath("deadlineReplay");
            Blockchain replay(SDKTestSuite::getOptionsForTest(replayRoot),replayRoot);
            replay.state().loadSnapshot(env.root+"/seed",false);
            const auto result=Fixture::execute(replay,*body);
            CHECK(result.success==outcome.success);CHECK(result.gas==outcome.gas);
            replay.state().saveSnapshot(replayRoot+"/after");
            CHECK(equalSnapshots(after,replayRoot+"/after"));
            const auto other=replay.storage().getCallTrace(body->getTxs()[0]->hash());
            REQUIRE(other.has_value());CHECK(other->toJson()==storedTrace->toJson());
            const auto replayEvents=replay.storage().events().getEvents({.blockHash=body->getHash()},100);
            REQUIRE(replayEvents.size()==events.size());
            for(size_t i=0;i<events.size();++i)
              CHECK(replayEvents[i].serializeForRPC()==events[i].serializeForRPC());
          }
        }
      }
    }
  }
}

TEST_CASE("An EVM contract adds an offset to block.timestamp for the native router deadline",
          "[regression][dex-deadline][evm-timestamp]") {
  using namespace TDeadline;
  Fixture env;
  // Calldata: a signed 256-bit offset, then the router call. The contract
  // replaces the deadline word (4 + 3 * 32) with TIMESTAMP + offset, forwards
  // its value and calldata to the router, and returns or reverts with its output.
  Bytes runtime{0x60,0x20,0x36,0x03,0x80,0x60,0x20,0x5f,0x37,0x5f,0x35,0x42,0x01,0x60,0x64,0x52,
                0x5f,0x5f,0x82,0x5f,0x34,0x73};
  Utils::appendBytes(runtime,env.router);
  Utils::appendBytes(runtime,Bytes{0x5a,0xf1,0x3d,0x5f,0x5f,0x3e,0x60,0x36,0x57,0x3d,0x5f,0xfd,0x5b,0x3d,0x5f,0xf3});
  REQUIRE(runtime.size()==58);REQUIRE(runtime[0x36]==0x5b);
  Bytes creation{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};
  Utils::appendBytes(creation,runtime);
  const uint64_t t=epoch+123'456;
  const auto nonce=env.chain.state().getNativeNonce(env.owner);
  const TxBlock create(std::nullopt,env.owner,creation,env.options.getChainID(),nonce,uint256_t(0),0,price,2'000'000,env.key,{});
  const auto creationBlock=std::make_shared<FinalizedBlock>(
    Address(Comet::getCometAddressFromPubKey(env.validator)),Hash{},Hash{},t-1,env.chain.state().getHeight()+1,
    std::vector<std::shared_ptr<TxBlock>>{std::make_shared<TxBlock>(create)},Hash(uint256_t(++env.serial)),Hash{});
  REQUIRE(Fixture::execute(env.chain,*creationBlock).success);
  const Address forwarder=generateContractAddress(nonce,env.owner);
  REQUIRE(env.chain.state().getContractCode(forwarder)==runtime);
  env.chain.state().saveSnapshot(env.root+"/forwarder");

  const uint256_t minusOne=std::numeric_limits<uint256_t>::max();
  for(const auto& [offset,succeeds]:std::vector<std::pair<uint256_t,bool>>{
      {minusOne,false},{uint256_t(0),true},{uint256_t(1),true},{uint256_t(60'000'000),true}}) {
    DYNAMIC_SECTION("offset="<<offset) {
      env.chain.state().loadSnapshot(env.root+"/forwarder",false);
      Bytes data=Utils::makeBytes(UintConv::uint256ToBytes(offset));
      Utils::appendBytes(data,input("swapExactNativeForTokens",uint256_t(0),
        std::vector<Address>{env.wrapped,env.a},recipient,uint256_t(0)));
      const auto body=env.block(forwarder,amount,data,t);
      const auto outcome=Fixture::execute(env.chain,*body);
      CHECK(outcome.success==succeeds);
      CHECK(env.query<uint256_t>(env.a,"balanceOf",recipient)==(succeeds?exactInputOutput:uint256_t(0)));
      const auto trace=env.chain.storage().getCallTrace(body->getTxs()[0]->hash());
      REQUIRE(trace.has_value());REQUIRE(trace->calls.size()==1);
      // The router received the block time in microseconds plus the offset.
      const uint256_t deadline=succeeds?uint256_t(t)+offset:uint256_t(t-1);
      const auto word=Utils::makeBytes(UintConv::uint256ToBytes(deadline));
      REQUIRE(trace->calls[0].input.size()>=132);
      CHECK(std::equal(word.begin(),word.end(),trace->calls[0].input.begin()+100));
      if(!succeeds) {
        const std::string expired="EXPIRED";const auto& output=trace->calls[0].output;
        CHECK(std::search(output.begin(),output.end(),expired.begin(),expired.end())!=output.end());
      }
      // eth_call and eth_estimateGas observe the same unit.
      const auto simulate=[&](bool estimate) {
        Gas gas(2'000'000);
        const EncodedCallMessage msg(env.owner,forwarder,gas,amount,data);
        if(estimate) return env.chain.state().estimateGas(msg)>0;
        return !env.chain.state().ethCall(msg).empty();
      };
      for(const bool estimate:{false,true}) {
        CAPTURE(estimate);
        if(succeeds) CHECK(simulate(estimate));
        else CHECK_THROWS(simulate(estimate));
      }
    }
  }
}
