#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "bytes/cast.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "contract/contracthost.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <array>
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

class DiscardProbe : public DynamicContract {
  SafeUint256_t number_{this};
  void ready() {
    number_.commit(); number_.enableRegister(); registerContractFunctions();
  }
public:
  using ConstructorArguments=std::tuple<>;
  inline static size_t constructions=0;
  DiscardProbe(const Address& self,const Address& creator,const uint64_t& chain)
    :DynamicContract("DiscardProbe",self,creator,chain) {ready();++constructions;}
  DiscardProbe(const Address& self,const DB& db):DynamicContract(self,db) {
    number_=UintConv::bytesToUint256(db.get(std::string("number"),getDBPrefix()));ready();
  }
  uint256_t read() const {return number_.get();}
  std::tuple<uint256_t,uint256_t,uint256_t> write(const uint256_t& number,const bool& fail) {
    number_=number;
    emitEvent("Written",std::make_tuple(EventParam<uint256_t,false>{number}));
    if(fail) throw DynamicException("discard probe native failure");
    return {number_.get(),getValue(),getBalance(getContractAddress())};
  }
  std::tuple<uint256_t,uint256_t,uint256_t> forward(const Address& target) {
    number_=17;
    return callContractFunction(getValue(),target,&DiscardProbe::write,uint256_t(13),false);
  }
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once,[] {
      DynamicContract::registerContractMethods<DiscardProbe>(std::vector<std::string>{},
        std::make_tuple("read",&DiscardProbe::read,FunctionTypes::View,std::vector<std::string>{}),
        std::make_tuple("write",&DiscardProbe::write,FunctionTypes::Payable,std::vector<std::string>{"number","fail"}),
        std::make_tuple("forward",&DiscardProbe::forward,FunctionTypes::Payable,std::vector<std::string>{"target"}));
    });
  }
  DBBatch dump() const override {
    auto batch=BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("number"),UintConv::uint256ToBytes(number_.get()),getDBPrefix());
    return batch;
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("read",&DiscardProbe::read,FunctionTypes::View,this),
      std::make_tuple("write",&DiscardProbe::write,FunctionTypes::Payable,this),
      std::make_tuple("forward",&DiscardProbe::forward,FunctionTypes::Payable,this));
  }
};

namespace TDiscard {
const PrivKey key(Hash(uint256_t(4)));
const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
Bytes selector(const std::string& signature) {
  const auto hash=Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(hash.begin(),hash.begin()+4);
}
Bytes nativeWrite(bool fail=false,uint64_t number=13) {
  auto input=selector("write(uint256,bool)");
  Utils::appendBytes(input,ABI::Encoder::encodeData(uint256_t(number),fail));
  return input;
}
Bytes init(const Bytes& runtime) {
  REQUIRE(runtime.size()<256);
  Bytes result{0x60,uint8_t(runtime.size()),0x60,0x0a,0x5f,0x39,
               0x60,uint8_t(runtime.size()),0x5f,0xf3};
  Utils::appendBytes(result,runtime);return result;
}
void install() {
  DiscardProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<DiscardProbe>(),[] {DiscardProbe::registerContract();},
    [](CreateContractFuncsType& funcs) {ContractFactory::addAllContractFuncs<std::tuple<DiscardProbe>>(funcs);},
    [](const Address& address,const DB& db)->std::unique_ptr<BaseContract> {return std::make_unique<DiscardProbe>(address,db);}});
}
Options options(const std::string& root,IndexingMode mode) {
  const auto base=SDKTestSuite::getOptionsForTest(root);
  return Options(root,base.getWeb3ClientVersion(),base.getVersion(),base.getChainID(),
    base.getChainOwner(),base.getChainOwnerInitialBalance(),base.getHttpPort(),
    base.getEventBlockCap(),base.getEventLogCap(),base.getStateDumpTrigger(),mode,base.getCometBFT());
}
using Rows=std::vector<std::pair<Bytes,Bytes>>;
Rows rows(const std::string& root) {
  DB db(root,DB::OpenMode::ReadOnly);Rows result;
  for(const auto& row:db.getBatch(Bytes{})) result.emplace_back(row.key,row.value);
  return result;
}
std::vector<std::string> eventRows(const std::string& root) {
  SQLite::Database db(root+"/newEventsDb/events.db3",SQLite::OPEN_READONLY);
  SQLite::Statement query(db,
    "SELECT quote(address)||'|'||quote(event_index)||'|'||quote(block_number)||'|'||quote(block_hash)||'|'||"
    "quote(tx_index)||'|'||quote(tx_hash)||'|'||quote(data)||'|'||quote(topic_0)||'|'||quote(topic_1)||'|'||"
    "quote(topic_2)||'|'||quote(topic_3) FROM events ORDER BY rowid");
  std::vector<std::string> result;
  while(query.executeStep()) result.push_back(query.getColumn(0).getString());
  return result;
}
struct Chain:Blockchain {
  using Blockchain::Blockchain;
  auto head() const {return latest_.load();}
};
struct Fixture {
  const std::string root;
  const Options opt;
  Chain chain;
  uint64_t nonce=0,height=0;
  Hash parent;
  Address native;
  Fixture(const std::string& name,IndexingMode mode)
    :root((install(),SDKTestSuite::createTestDumpPath(name))),opt(options(root,mode)),chain(opt,name) {
    const Bytes validator=Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
    chain.state().initChain(0,1'700'000'000,{{validator,10}});
    chain.state().setBalance(sender,uint256_t("1000000000000000000000"));
    const auto before=chain.state().getCppContracts();
    apply(ProtocolContractAddresses.at("ContractManager"),selector("createNewDiscardProbeContract()"));
    for(const auto& pair:chain.state().getCppContracts())
      if(std::find(before.begin(),before.end(),pair)==before.end()) native=pair.second;
    REQUIRE(native!=Address{});
    apply(native,nativeWrite(false,7));
    REQUIRE(read()==7);
  }
  void apply(std::optional<Address> to,const Bytes& data) {
    TxBlock tx(to,sender,data,opt.getChainID(),uint256_t(nonce++),uint256_t(0),
      FeeProfile::price,FeeProfile::price,uint256_t(2'000'000),key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx)};
    ++height;const Hash hash(uint256_t(height+100));
    const Bytes validator=Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
    FinalizedBlock block(Address(Comet::getCometAddressFromPubKey(validator)),Hash(parent),Hash{},
      1'700'000'000'000'000ULL+height,height,std::move(txs),Hash(hash),Hash{});
    std::vector<bool> success;std::vector<uint64_t> gas;std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block,success,gas,updates);parent=hash;
    REQUIRE(success.size()==1);REQUIRE(success.front());
  }
  Address deploy(const Bytes& runtime) {
    const auto address=generateContractAddress(nonce,sender);apply(std::nullopt,init(runtime));
    REQUIRE(chain.state().getContractCode(address)==runtime);return address;
  }
  uint256_t read() {
    const auto input=selector("read()");Gas gas(1'000'000);
    EncodedStaticCallMessage message(sender,native,gas,input);
    return std::get<0>(ABI::Decoder::decodeData<uint256_t>(chain.state().ethCall(message)));
  }
  json request(std::optional<Address> to,const Bytes& data,uint256_t value=0) {
    json tx={{"from",sender.hex(true).get()},{"gas","0x1e8480"},
             {"value",Hex::fromBytes(UintConv::uint256ToBytes(value),true).forRPC()},
             {"data",Hex::fromBytes(data,true).get()}};
    if(to) tx["to"]=to->hex(true).get();
    return json{{"params",json::array({tx,"latest"})}};
  }
  Bytes call(std::optional<Address> to,const Bytes& data,uint256_t value=0) {
    return Hex::toBytes(chain.eth_call(request(to,data,value)).get<std::string>());
  }
  void estimate(std::optional<Address> to,const Bytes& data,uint256_t value=0) {
    const auto result=chain.eth_estimateGas(request(to,data,value)).get<std::string>();
    CHECK(result!="0x0");CHECK(result!="0x");
  }
  template<class Operation> void unchanged(Operation operation) {
    static size_t sequence=0;const auto base=root+"/before"+std::to_string(++sequence);
    const auto after=root+"/after"+std::to_string(sequence);
    chain.state().saveSnapshot(base);
    const auto expected=rows(base),durable=rows(root+"/blocksDb/");
    const auto events=eventRows(root);
    const auto inventory=chain.state().simulationInventoryForTest();
    const auto nativeList=chain.state().getCppContracts();
    const auto evmList=chain.state().getEvmContracts();
    const auto head=chain.head();const auto balance=chain.state().getNativeBalance(sender);
    const auto counter=chain.state().getNativeNonce(sender);
    operation();
    CHECK(read()==7);
    CHECK(chain.state().simulationInventoryForTest()==inventory);
    CHECK(chain.state().getCppContracts()==nativeList);CHECK(chain.state().getEvmContracts()==evmList);
    CHECK(chain.head()==head);CHECK(chain.state().getNativeBalance(sender)==balance);
    CHECK(chain.state().getNativeNonce(sender)==counter);
    chain.state().saveSnapshot(after);
    CHECK(rows(after)==expected);CHECK(rows(root+"/blocksDb/")==durable);CHECK(eventRows(root)==events);
  }
};
// Write CALLVALUE to storage and LOG0, then return the temporary value, real
// EXTCODEHASH and SELFBALANCE. Reverting variant reaches the same writes first.
Bytes mutator(bool fail=false) {
  Bytes code{0x34,0x5f,0x55,0x34,0x5f,0x52,0x60,0x20,0x5f,0xa0,
             0x30,0x3f,0x60,0x20,0x52,0x47,0x60,0x40,0x52};
  if(fail) Utils::appendBytes(code,Bytes{0x5f,0x5f,0xfd});
  else Utils::appendBytes(code,Bytes{0x60,0x60,0x5f,0xf3});
  return code;
}
Bytes bridge(const Address& target,bool isStatic=false) {
  Bytes code{0x36,0x5f,0x5f,0x37,0x60,0x60,0x5f,0x36,0x5f};
  if(!isStatic) code.push_back(0x5f); // zero forwarded value
  code.push_back(0x73);Utils::appendBytes(code,target);
  Utils::appendBytes(code,Bytes{0x5a,uint8_t(isStatic?0xfa:0xf1),0x50,0x60,0x60,0x5f,0xf3});
  return code;
}
Bytes revertingBridge(const Address& target) {
  // Forward the native selector and arguments, then revert with an independent
  // one-byte outer payload. The native callee's diagnostic must remain visible
  // as the message even though the RPC data belongs to this outer frame.
  Bytes code{0x36,0x5f,0x5f,0x37,0x5f,0x5f,0x36,0x5f,0x5f,0x73};
  const auto raw=bytes::cast<evmc_address>(target);
  code.insert(code.end(),raw.bytes,raw.bytes+20);
  Utils::appendBytes(code,Bytes{0x5a,0xf1,0x50,0x60,0xb2,0x5f,0x53,0x60,0x01,0x5f,0xfd});
  return code;
}
}

TEST_CASE("Mixed native EVM RPC failure reports outer revert bytes and root diagnostic without residue",
          "[regression][evmc-revert-frame]") {
  using namespace TDiscard;
  Fixture env("revertFrame136",IndexingMode::RPC_TRACE);
  const Address wrapper=env.deploy(revertingBridge(env.native));
  while(env.height<11) env.apply(env.native,selector("read()"));
  env.unchanged([&] {
    try {
      env.call(wrapper,nativeWrite(true));
      FAIL("The native failure must poison the mixed body");
    } catch(const VMExecutionError& error) {
      CHECK(error.data()==Bytes{0xb2});
      CHECK(std::string(error.message()).find("discard probe native failure")!=std::string::npos);
    }
  });
}

TEST_CASE("RPC ordinary EVM calls return temporary writes value and code identity without residue",
          "[regression][rpc-discard]") {
  using namespace TDiscard;
  for(auto mode:{IndexingMode::DISABLED,IndexingMode::RPC,IndexingMode::RPC_TRACE}) {
    DYNAMIC_SECTION(mode.toString()) {
      Fixture env("discardEVM"+std::string(mode.toString()),mode);
      const auto code=mutator(),badCode=mutator(true);
      const Address good=env.deploy(code),bad=env.deploy(badCode);
      Bytes expected=ABI::Encoder::encodeData(uint256_t(11));
      Utils::appendBytes(expected,Utils::sha3(code));Utils::appendBytes(expected,UintConv::uint256ToBytes(uint256_t(11)));
      env.unchanged([&] {CHECK(env.call(good,{},11)==expected);});
      env.unchanged([&] {env.estimate(good,{},11);});
      env.unchanged([&] {CHECK_THROWS_AS(env.call(bad,{},11),VMExecutionError);});
      env.unchanged([&] {CHECK_THROWS_AS(env.estimate(bad,{},11),VMExecutionError);});
    }
  }
}
TEST_CASE("RPC native mutable calls return temporary variables value and balance and discard events",
          "[regression][rpc-discard]") {
  using namespace TDiscard;
  for(auto mode:{IndexingMode::DISABLED,IndexingMode::RPC,IndexingMode::RPC_TRACE}) {
    DYNAMIC_SECTION(mode.toString()) {
      Fixture env("discardNative"+std::string(mode.toString()),mode);
      const Bytes expected=ABI::Encoder::encodeData(std::make_tuple(uint256_t(13),uint256_t(11),uint256_t(11)));
      env.unchanged([&] {CHECK(env.call(env.native,nativeWrite(),11)==expected);});
      env.unchanged([&] {env.estimate(env.native,nativeWrite(),11);});
      env.unchanged([&] {CHECK_THROWS_AS(env.call(env.native,nativeWrite(true),11),VMExecutionError);});
      env.unchanged([&] {CHECK_THROWS_AS(env.estimate(env.native,nativeWrite(true),11),VMExecutionError);});
    }
  }
}
TEST_CASE("RPC absent destinations create while explicit zero EOAs and precompiles remain calls",
          "[regression][rpc-discard]") {
  using namespace TDiscard;
  for(auto mode:{IndexingMode::DISABLED,IndexingMode::RPC,IndexingMode::RPC_TRACE}) {
    DYNAMIC_SECTION(mode.toString()) {
      Fixture env("discardTargets"+std::string(mode.toString()),mode);
      const Bytes runtime{0x00},creation=init(runtime),reverting{0x5f,0x5f,0xfd};
      const Address zero{};
      const Address eoa(bytes::hex("0x0000000000000000000000000000000000001234"));
      const Address identity(bytes::hex("0x0000000000000000000000000000000000000004"));
      env.unchanged([&] {CHECK(env.call(std::nullopt,creation,11)==runtime);env.estimate(std::nullopt,creation,11);});
      env.unchanged([&] {CHECK(env.call(zero,creation,11).empty());env.estimate(zero,reverting,11);});
      env.unchanged([&] {CHECK(env.call(eoa,creation,11).empty());env.estimate(eoa,creation,11);});
      env.unchanged([&] {CHECK(env.call(identity,Bytes{0x11,0x22})==Bytes({0x11,0x22}));env.estimate(identity,Bytes{0x11,0x22});});
      env.unchanged([&] {CHECK_THROWS_AS(env.call(std::nullopt,reverting,11),VMExecutionError);});
      const auto makeNative=selector("createNewDiscardProbeContract()");
      env.unchanged([&] {
        const auto before=DiscardProbe::constructions;
        // Native factory calls return void. Count actual construction so an
        // empty result cannot falsely pass by skipping dispatch entirely.
        CHECK(env.call(ProtocolContractAddresses.at("ContractManager"),makeNative).empty());
        CHECK(DiscardProbe::constructions==before+1);
        env.estimate(ProtocolContractAddresses.at("ContractManager"),makeNative);
        CHECK(DiscardProbe::constructions==before+2);
      });
    }
  }
}
TEST_CASE("RPC mixed calls discard native changes while genuine STATICCALL remains restrictive",
          "[regression][rpc-discard]") {
  using namespace TDiscard;
  for(auto mode:{IndexingMode::DISABLED,IndexingMode::RPC,IndexingMode::RPC_TRACE}) {
    DYNAMIC_SECTION(mode.toString()) {
      Fixture env("discardMixed"+std::string(mode.toString()),mode);
      const Address ordinary=env.deploy(bridge(env.native)),restricted=env.deploy(bridge(env.native,true));
      const auto expected=ABI::Encoder::encodeData(std::make_tuple(uint256_t(13),uint256_t(0),uint256_t(0)));
      env.unchanged([&] {CHECK(env.call(ordinary,nativeWrite())==expected);env.estimate(ordinary,nativeWrite());});
      env.unchanged([&] {CHECK_THROWS_AS(env.call(ordinary,nativeWrite(true)),VMExecutionError);});
      env.unchanged([&] {CHECK_THROWS_AS(env.estimate(ordinary,nativeWrite(true)),VMExecutionError);});
      env.unchanged([&] {CHECK_THROWS_AS(env.call(restricted,nativeWrite()),VMExecutionError);});
      env.unchanged([&] {const auto result=env.call(restricted,selector("read()"));
        REQUIRE(result.size()==96);CHECK(Bytes(result.begin(),result.begin()+32)==ABI::Encoder::encodeData(uint256_t(7)));});
      const auto runtime=mutator();
      const Address evm=env.deploy(runtime),badEvm=env.deploy(mutator(true));
      auto forward=selector("forward(address)");
      Utils::appendBytes(forward,ABI::Encoder::encodeData(evm));
      Bytes forwarded=ABI::Encoder::encodeData(uint256_t(11));
      Utils::appendBytes(forwarded,Utils::sha3(runtime));
      Utils::appendBytes(forwarded,UintConv::uint256ToBytes(uint256_t(11)));
      env.unchanged([&] {CHECK(env.call(env.native,forward,11)==forwarded);env.estimate(env.native,forward,11);});
      auto badForward=selector("forward(address)");
      Utils::appendBytes(badForward,ABI::Encoder::encodeData(badEvm));
      env.unchanged([&] {CHECK_THROWS_AS(env.call(env.native,badForward,11),VMExecutionError);
        CHECK_THROWS_AS(env.estimate(env.native,badForward,11),VMExecutionError);});
    }
  }
}

TEST_CASE("Explicit simulation host mode discards even a successful execute entry point",
          "[regression][rpc-discard]") {
  using namespace TDiscard;
  Fixture env("discardHostMode",IndexingMode::RPC_TRACE);
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  const Address recipient(bytes::hex("0x0000000000000000000000000000000000004321"));
  accounts.emplace(sender,NonNullUniquePtr<Account>(uint256_t(100),uint64_t(0)));
  ExecutionContext context=ExecutionContext::Builder{}
    .storage(slots).accounts(accounts).contracts(contracts).evmContracts(code)
    .blockGasLimit(30'000'000).blockNumber(1).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(sender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(8080)).txGasPrice(FeeProfile::price).build();
  {
    ContractHost host(nullptr,env.chain.storage(),Hash{},context,ContractHost::ExecutionMode::Simulation);
    Gas gas(1'000'000);const Bytes input;
    EncodedCallMessage call(sender,recipient,gas,uint256_t(11),input);
    CHECK(host.execute(call).empty());
    CHECK(context.getAccount(recipient).getBalance()==11);
  }
  CHECK(accounts.size()==1);
  CHECK_FALSE(accounts.contains(recipient));
  CHECK(accounts.at(sender)->balance==100);
}
