#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/calltracer.h"
#include "contract/encodedmessages.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <chrono>
#include <functional>
#include <thread>

// Existing loopback HTTP transport shared by the integration test target.
std::string makeHTTPRequest(const std::string&,const std::string&,const std::string&,
                            const std::string&,const std::string&,const std::string&);

namespace TTraceParity {
Options indexing(const Options& base,IndexingMode mode) {
  return Options(base.getRootPath(),base.getWeb3ClientVersion(),base.getVersion(),base.getChainID(),
    base.getChainOwner(),base.getChainOwnerInitialBalance(),base.getHttpPort(),base.getEventBlockCap(),
    base.getEventLogCap(),base.getStateDumpTrigger(),mode,base.getCometBFT());
}
Bytes word(uint64_t number) {
  Bytes result(32,0);for(unsigned i=0;i<8;++i)result[31-i]=uint8_t(number>>(i*8));return result;
}
Address addr(uint8_t number) {Bytes result(20,0);result.back()=number;return Address(result);}
bool sameJson(const json& left,const json& right) {return nlohmann::json(left)==nlohmann::json(right);}
struct VoidTarget {void touch() {}};
struct VoidMessage : BaseMessage<FromField,ToField,GasField,ValueField,ArgsField<>> {
  using BaseMessage<FromField,ToField,GasField,ValueField,ArgsField<>>::BaseMessage;
  auto method() const {return &VoidTarget::touch;}
};
struct Handler {
  std::function<Bytes(EncodedCallMessage&)> call;
  std::function<Address(EncodedCreateMessage&)> create;
  Bytes onMessage(EncodedCallMessage message) {return call(message);}
  Address onMessage(EncodedCreateMessage message) {return create(message);}
  void onMessage(VoidMessage message) {message.gas().use(5);}
};
json expectedFrame(const std::string& type,const Address& from,const Address& to,
                   const std::string& gas,const std::string& used,const std::string& input) {
  return json{{"type",type},{"from",from.hex(true).get()},{"to",to.hex(true).get()},
              {"value","0x0"},{"gas",gas},{"gasUsed",used},{"input",input}};
}
std::pair<trace::Call,json> generated(bool failed) {
  Handler handler;CallTracer<Handler> tracer(handler,IndexingMode::RPC_TRACE);
  const Address owner=addr(0xa1),root=addr(0xb1),first=addr(0xc1),created=addr(0xd1);
  const Address nestedTarget=addr(0xe1),voidFirst=addr(0xf1),voidSecond=addr(0xf2);
  tracer.handler().create=[&](EncodedCreateMessage& message) {message.gas().use(13);return created;};
  tracer.handler().call=[&](EncodedCallMessage& message)->Bytes {
    if(Address(message.to())==nestedTarget) {message.gas().use(3);return Bytes{0x55};}
    if(Address(message.to())==first) {
      Gas nestedGas(50);const Bytes nestedInput{0x66};
      (void)tracer.onMessage(EncodedCallMessage(first,nestedTarget,nestedGas,uint256_t(0),nestedInput));
      message.gas().use(7);return Bytes{0x22};
    }
    Gas firstGas(100);const Bytes input{0x11};
    (void)tracer.onMessage(EncodedCallMessage(root,first,firstGas,uint256_t(0),input));
    Gas voidGas1(80),voidGas2(70);
    tracer.onMessage(VoidMessage(root,voidFirst,voidGas1,uint256_t(0)));
    tracer.onMessage(VoidMessage(root,voidSecond,voidGas2,uint256_t(0)));
    Gas createGas(200);const Bytes code{0x00};
    CHECK(tracer.onMessage(EncodedCreateMessage(root,createGas,uint256_t(0),code))==created);
    message.gas().use(29);
    if(failed)throw std::runtime_error("bounded trace failure");
    return Bytes{0x33};
  };
  Gas gas(1000);const Bytes input{0x44};
  auto message=EncodedCallMessage(owner,root,gas,uint256_t(0),input);
  if(failed)CHECK_THROWS_AS(tracer.onMessage(message),std::runtime_error);
  else CHECK(tracer.onMessage(message)==Bytes{0x33});
  json expected=expectedFrame("CALL",owner,root,"0x3e8","0x1d","0x44");
  auto child=expectedFrame("CALL",root,first,"0x64","0x7","0x11");child["output"]="0x22";
  auto nested=expectedFrame("CALL",first,addr(0xe1),"0x32","0x3","0x66");nested["output"]="0x55";
  child["calls"]=json::array({nested});
  auto void1=expectedFrame("CALL",root,addr(0xf1),"0x50","0x5","0x");
  auto void2=expectedFrame("CALL",root,addr(0xf2),"0x46","0x5","0x");
  auto creation=expectedFrame("CREATE",root,created,"0xc8","0xd","0x00");
  expected["calls"]=json::array({child,void1,void2,creation});
  if(failed) {
    expected["error"]="execution reverted";expected["revertReason"]="bounded trace failure";
    // Literal ABI Error(string) frame: selector,offset,length,ASCII+zero padding.
    Bytes output=Hex::toBytes("08c379a0");Utils::appendBytes(output,word(32));
    Utils::appendBytes(output,word(21));Bytes text{'b','o','u','n','d','e','d',' ','t','r','a','c','e',' ','f','a','i','l','u','r','e'};
    text.resize(32,0);Utils::appendBytes(output,text);expected["output"]=Hex::fromBytes(output,true).get();
  } else expected["output"]="0x33";
  REQUIRE(sameJson(tracer.getCallTrace().toJson(),expected));
  return {tracer.getCallTrace(),expected};
}
json request(Blockchain& chain,const std::string& method,const json& params) {
  const json envelope{{"jsonrpc","2.0"},{"id",1},{"method",method},{"params",params}};
  return json::parse(makeHTTPRequest(envelope.dump(),"127.0.0.1",std::to_string(chain.opt().getHttpPort()),"/","POST","application/json"));
}
void ready(Blockchain& chain) {
  chain.http().start();const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(10);
  while(std::chrono::steady_clock::now()<until) {
    try {if(request(chain,"eth_blockNumber",json::array()).contains("jsonrpc"))return;}catch(...) {}
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  FAIL("Bounded loopback trace HTTP endpoint did not start");
}
// Independent historical ten-field schema: old enum integers, no current
// trace::Call serializer or toJson used to manufacture this stored record.
struct Legacy {
  using serialize=zpp::bits::members<10>;
  int type=0,status=0;Address from,to;FixedBytes<32> value;
  uint64_t gas=100,gasUsed=7;Bytes input{0xaa},output{0xbb};std::vector<Legacy> calls;
};
}

TEST_CASE("Generated trace trees and historical records agree through Storage restart and HTTP",
          "[regression][calltracer-rpc-parity]") {
  using namespace TTraceParity;
  const auto root=SDKTestSuite::createTestDumpPath("traceStoredParity");
  const auto options=indexing(SDKTestSuite::getOptionsForTest(root),IndexingMode::RPC_TRACE);
  const Hash successHash(uint256_t(71)),failureHash(uint256_t(72)),legacyHash(uint256_t(73)),missing(uint256_t(74));
  const auto success=generated(false),failure=generated(true);
  {
    Blockchain chain(options,root);chain.storage().putCallTrace(successHash,success.first);
    chain.storage().putCallTrace(failureHash,failure.first);
    const auto storedSuccess=chain.storage().getCallTrace(successHash),storedFailure=chain.storage().getCallTrace(failureHash);
    REQUIRE(storedSuccess);REQUIRE(storedFailure);
    CHECK(sameJson(storedSuccess->toJson(),success.second));CHECK(sameJson(storedFailure->toJson(),failure.second));
    CHECK_FALSE(chain.storage().getCallTrace(missing).has_value());
  }
  {
    Legacy legacy;legacy.from=addr(0xa1);legacy.to=addr(0xb1);
    Legacy child;child.type=1;child.from=legacy.to;child.to=addr(0xc1);legacy.calls.push_back(child);
    child.type=2;child.to=addr(0xc2);legacy.calls.push_back(child);
    Bytes blob;zpp::bits::out out(blob);out(legacy).or_throw();
    DB db(root+"/blocksDb/");REQUIRE(db.put(legacyHash,blob,DBPrefix::txToCallTrace));
  }
  Blockchain loaded(options,root);
  const auto old=loaded.storage().getCallTrace(legacyHash);REQUIRE(old);
  auto oldExpected=expectedFrame("CALL",addr(0xa1),addr(0xb1),"0x64","0x7","0xaa");oldExpected["output"]="0xbb";
  auto childExpected=expectedFrame("STATICCALL",addr(0xb1),addr(0xc1),"0x64","0x7","0xaa");childExpected["output"]="0xbb";
  auto delegateExpected=expectedFrame("DELEGATECALL",addr(0xb1),addr(0xc2),"0x64","0x7","0xaa");delegateExpected["output"]="0xbb";
  oldExpected["calls"]=json::array({childExpected,delegateExpected});CHECK(sameJson(old->toJson(),oldExpected));
  ready(loaded);const json tracer{{"tracer","callTracer"}};
  for(const auto& pair:std::vector<std::pair<Hash,json>>{{successHash,success.second},{failureHash,failure.second},{legacyHash,oldExpected}}) {
    CAPTURE(pair.first.hex().get());const auto direct=loaded.storage().getCallTrace(pair.first);REQUIRE(direct);
    CHECK(sameJson(direct->toJson(),pair.second));
    const auto response=request(loaded,"debug_traceTransaction",json::array({pair.first.hex(true).get(),tracer}));
    REQUIRE_FALSE(response.contains("error"));CHECK(sameJson(response.at("result"),pair.second));
  }
  CHECK(request(loaded,"debug_traceTransaction",json::array({missing.hex(true).get(),tracer})).at("result").is_null());
  CHECK(request(loaded,"eth_getUncleByBlockHashAndIndex",json::array({missing.hex(true).get(),"0x0"})).at("result").is_null());
  loaded.http().stop();
}

namespace TTraceParity {
struct Chain : Blockchain {using Blockchain::Blockchain;void cache(const std::shared_ptr<const FinalizedBlock>& block){fbCache_.insert(block);}};
struct ExecutionResult {std::vector<uint64_t> gas;std::vector<bool> success;std::vector<Hash> topics;std::vector<Bytes> data;};
ExecutionResult workload(IndexingMode mode,const std::string& name) {
  const auto root=SDKTestSuite::createTestDumpPath(name);
  const auto options=indexing(SDKTestSuite::getOptionsForTest(root),mode);
  Chain chain(options,root);
  const PrivKey key(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  const uint256_t initial("1000000000000000000000"),price=2'500'000'000ULL;
  chain.state().initChain(0,1'700'000'000ULL,{{validator,10}});chain.state().setBalance(sender,initial);
  // Store calldata; emit topic1/data1; zero calldata reverts, otherwise return1.
  const Bytes runtime=Hex::toBytes("6000356000556001600052600160206000a160003515601e5760206000f35b5f5ffd");
  Bytes init{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(runtime.size()),0x5f,0xf3};Utils::appendBytes(init,runtime);
  const Address target=generateContractAddress(uint64_t(0),sender);
  ExecutionResult result;uint256_t totalFees=0;
  for(uint64_t nonce=0;nonce<3;++nonce) {
    CAPTURE(mode,nonce);
    const Bytes data=nonce==0?init:word(nonce==1?7:0);
    const uint256_t value=nonce==1?11:nonce==2?13:0;
    const TxBlock tx(nonce==0?std::optional<Address>{}:std::optional<Address>{target},sender,data,
      options.getChainID(),nonce,value,uint256_t(0),price,500'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> transactions{std::make_shared<TxBlock>(tx)};
    auto block=std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+nonce+1,nonce+1,std::move(transactions),Hash(uint256_t(nonce+1)),Hash{});
    std::vector<bool> succeeded;std::vector<uint64_t> gas;std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(*block,succeeded,gas,updates);chain.cache(block);
    REQUIRE(succeeded.size()==1);REQUIRE(gas.size()==1);CHECK(bool(succeeded[0])==(nonce!=2));CHECK(gas[0]>0);
    result.success.push_back(succeeded[0]);result.gas.push_back(gas[0]);totalFees+=price*gas[0];
    const auto receipt=chain.storage().getTxAdditionalData(tx.hash());
    if(mode==IndexingMode::DISABLED)CHECK_FALSE(receipt);
    else {REQUIRE(receipt);CHECK(receipt->succeeded==(nonce!=2));CHECK(receipt->gasUsed==gas[0]);}
    const auto trace=chain.storage().getCallTrace(tx.hash());
    if(mode!=IndexingMode::RPC_TRACE)CHECK_FALSE(trace);
    else {
      REQUIRE(trace);CHECK(trace->from==sender);CHECK(trace->to==target);
      CHECK(trace->type==(nonce==0?trace::CallType::CREATE:trace::CallType::CALL));
      CHECK(trace->status==(nonce==2?trace::CallStatus::EXECUTION_REVERTED:trace::CallStatus::SUCCEEDED));
      CHECK(trace->gasUsed>0);CHECK(trace->gasUsed<=gas[0]);
      if(nonce==1)CHECK(trace->output==word(1));
    }
    CHECK(chain.state().getNativeNonce(sender)==nonce+1);
    CHECK(chain.state().getNativeBalance(sender)==initial-totalFees-(nonce==0?0:11));
    CHECK(chain.state().getNativeBalance(target)==(nonce==0?0:11));
  }
  const auto snapshot=root+"/canonical";chain.state().saveSnapshot(snapshot);
  {const DB db(snapshot);Bytes key=target.asBytes();Utils::appendBytes(key,Hash{});
   CHECK(db.get(key,DBPrefix::vmStorage)==word(7));}
  EventsDB::Filters filters;filters.fromBlock=0;filters.toBlock=3;filters.address=target;
  const auto events=chain.storage().events().getEvents(filters,10);
  // DISABLED intentionally publishes no new durable event rows. Ordinary RPC
  // must retain the same successful event as RPC_TRACE, independently of traces.
  if(mode==IndexingMode::DISABLED) {CHECK(events.empty());return result;}
  CHECK(events.size()==1);if(events.size()!=1)return result;
  CHECK(events[0].getBlockIndex()==2);CHECK(events[0].getData()==word(1));
  REQUIRE(events[0].getTopics().size()==1);CHECK(events[0].getTopics()[0].asBytes()==word(1));
  result.topics=events[0].getTopics();result.data.push_back(events[0].getData());return result;
}
}

TEST_CASE("Trace indexing preserves successful and failed canonical block execution",
          "[regression][calltracer-rpc-parity]") {
  using namespace TTraceParity;
  const auto traced=workload(IndexingMode::RPC_TRACE,"traceExecution");
  const auto rpc=workload(IndexingMode::RPC,"rpcExecution");
  const auto disabled=workload(IndexingMode::DISABLED,"disabledExecution");
  CHECK(traced.gas==rpc.gas);CHECK(traced.gas==disabled.gas);
  CHECK(traced.success==rpc.success);CHECK(traced.success==disabled.success);
  CHECK(traced.topics==rpc.topics);CHECK(disabled.topics.empty());
  CHECK(traced.data==rpc.data);CHECK(disabled.data.empty());
}
