#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/common.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safeuint.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <tuple>
#include <vector>

class NoCodePoisonProbe final : public DynamicContract {
  SafeUint256_t counter_{this};
public:
  using ConstructorArguments=std::tuple<>;
  static inline unsigned entered=0;
  NoCodePoisonProbe(const Address& self,const Address& creator,const uint64_t& chain)
    : DynamicContract("NoCodePoisonProbe",self,creator,chain) { finish(); }
  NoCodePoisonProbe(const Address& self,const DB& db) : DynamicContract(self,db) {
    counter_=std::get<0>(ABI::Decoder::decodeData<uint256_t>(
      db.get(StrConv::stringToBytes("counter_"),getDBPrefix())));finish();
  }
  void fail() {
    ++entered;counter_+=1;
    const uint256_t one=1;
    emitEvent("NoCodeBeforeFailure",std::make_tuple(EventParam<uint256_t,false>(one)));
    throw DynamicException("intentional native failure");
  }
  void caught() {
    try { getHost()->callContractFunction(this,getContractAddress(),uint256_t(0),&NoCodePoisonProbe::fail); }
    catch (const std::exception&) {}
    counter_+=100; // Catching cannot publish this subsequent native mutation.
  }
  uint256_t counter() const { return counter_.get(); }
  static void registerContract() {
    DynamicContract::registerContractMethods<NoCodePoisonProbe>(std::vector<std::string>{},
      std::make_tuple("fail",&NoCodePoisonProbe::fail,FunctionTypes::NonPayable,std::vector<std::string>{}),
      std::make_tuple("caught",&NoCodePoisonProbe::caught,FunctionTypes::NonPayable,std::vector<std::string>{}),
      std::make_tuple("counter",&NoCodePoisonProbe::counter,FunctionTypes::View,std::vector<std::string>{}));
  }
  DBBatch dump() const override {
    auto batch=BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("counter_"),ABI::Encoder::encodeData(counter_.get()),getDBPrefix());
    return batch;
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("fail",&NoCodePoisonProbe::fail,FunctionTypes::NonPayable,this),
      std::make_tuple("caught",&NoCodePoisonProbe::caught,FunctionTypes::NonPayable,this),
      std::make_tuple("counter",&NoCodePoisonProbe::counter,FunctionTypes::View,this));
  }
private:
  void finish() { counter_.commit();counter_.enableRegister();registerContractFunctions(); }
};

namespace TNoCodeCross {
const Address recipient=bytes::hex("0xa460000000000000000000000000000000000001");
Bytes selector(const char* name) {
  const auto encoded=UintConv::uint32ToBytes(ABI::FunctorEncoder::encode<>(name).value);
  return Bytes(encoded.begin(),encoded.end());
}
bool equalRows(const std::vector<DBEntry>& a,const std::vector<DBEntry>& b) {
  return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),
    [](const auto& x,const auto& y){return x.key==y.key && x.value==y.value;});
}
bool equalSnapshots(const std::string& a,const std::string& b) {
  return equalRows(DB(a).getBatch(Bytes{}),DB(b).getBatch(Bytes{}));
}
Bytes durableEvents(const std::string& root) {
  // EventsDB is SQLite, while Storage's general-purpose rows use RocksDB.
  // Read the complete SQLite image only after its owning chain has closed it.
  std::ifstream stream(root+"/newEventsDb/events.db3",std::ios::binary);
  REQUIRE(stream.is_open());
  return Bytes(std::istreambuf_iterator<char>(stream),std::istreambuf_iterator<char>());
}
void install() {
  NoCodePoisonProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{"NoCodePoisonProbe",
    []{NoCodePoisonProbe::registerContract();},
    [](CreateContractFuncsType& funcs){ContractFactory::addAllContractFuncs<std::tuple<NoCodePoisonProbe>>(funcs);},
    [](const Address& address,const DB& db)->std::unique_ptr<BaseContract>{return std::make_unique<NoCodePoisonProbe>(address,db);}});
}
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("noCodeCross");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  const PrivKey key=Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  std::unique_ptr<Blockchain> chain;
  uint64_t height=10;
  Fixture() {
    open();chain->state().initChain(9,1'700'000'000ULL,{{validator,10}});
    chain->state().setBalance(sender,uint256_t("1000000000000000000000"));
  }
  void open() { chain=std::make_unique<Blockchain>(options,root); }
  std::shared_ptr<FinalizedBlock> body(std::optional<Address> target,const Bytes& input) {
    const uint64_t nonce=chain->state().getNativeNonce(sender),number=height++;
    const TxBlock tx(target,sender,input,options.getChainID(),nonce,0,0,2'500'000'000ULL,1'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(),options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
  }
  struct Outcome { bool success;uint64_t used; };
  static Outcome execute(Blockchain& chain,const FinalizedBlock& block) {
    std::vector<bool> ok;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block,ok,used,updates);
    REQUIRE(ok.size()==1);REQUIRE(used.size()==1);
    const auto metadata=chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(metadata.has_value());CHECK(metadata->succeeded==ok[0]);CHECK(metadata->gasUsed==used[0]);
    return {bool(ok[0]),used[0]};
  }
  Address deploy(const Bytes& code) {
    REQUIRE(code.size()<256);
    Bytes init{0x60,uint8_t(code.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(code.size()),0x5f,0xf3};
    init.insert(init.end(),code.begin(),code.end());
    const uint64_t nonce=chain->state().getNativeNonce(sender);
    const auto block=body(std::nullopt,init);REQUIRE(execute(*chain,*block).success);
    return generateContractAddress(nonce,sender);
  }
  Address native() {
    const uint64_t nonce=chain->state().getNativeNonce(sender);
    const auto hash=Utils::sha3(StrConv::stringToBytes("createNewNoCodePoisonProbeContract()"));
    const Bytes input(hash.begin(),hash.begin()+4);
    const auto block=body(ProtocolContractAddresses.at("ContractManager"),input);
    REQUIRE(execute(*chain,*block).success);
    return generateContractAddress(nonce,sender);
  }
};
Bytes outerCode(const Address& first,bool readOnly=false) {
  Bytes code;
  if (!readOnly) {
    code={0x60,0x42,0x5f,0x55,0x5f,0x5f,0xa0, // prior write and LOG0
          0x36,0x5f,0x5f,0x37,0x5f,0x5f,0x36,0x5f,0x5f,0x73};
    code.insert(code.end(),first.begin(),first.end());code.insert(code.end(),{0x5a,0xf1,0x50});
  }
  code.insert(code.end(),{0x60,0xa5,0x5f,0x53,0x5f,0x5f,0x60,1,0x5f});
  if (!readOnly) code.insert(code.end(),{0x60,7});
  code.push_back(0x73);code.insert(code.end(),recipient.begin(),recipient.end());
  code.insert(code.end(),{0x5a,uint8_t(readOnly?0xfa:0xf1)});
  if (!readOnly) code.insert(code.end(),{0x80,0x60,1,0x55});
  code.insert(code.end(),{0x5f,0x52,0x60,0x20,0x5f,0xf3});
  return code;
}
Bytes word(uint64_t n) {
  const auto value=UintConv::uint256ToBytes(uint256_t(n));return Bytes(value.begin(),value.end());
}
Bytes storageWord(const std::string& image,const Address& address,uint64_t slot) {
  return DB(image).get(Utils::makeBytes(bytes::join(address,Hash(uint256_t(slot)))),DBPrefix::vmStorage);
}
}

TEST_CASE("Caught native faults poison no-code continuation while pure EVM faults remain catchable",
          "[regression][no-code-cross-runtime]") {
  using namespace TNoCodeCross;
  install();
  for (unsigned mode=0;mode<3;++mode) {
    DYNAMIC_SECTION("pure EVM=0 native fail=1 native caught=2 mode="<<mode) {
      Fixture env;NoCodePoisonProbe::entered=0;
      const Address native=env.native(),reverter=env.deploy(Bytes{0x5f,0x5f,0xfd});
      const Address caller=env.deploy(outerCode(mode==0?reverter:native));
      env.chain->state().setBalance(caller,7);
      const std::string before=env.root+"/before";env.chain->state().saveSnapshot(before);
      const auto block=env.body(caller,selector(mode==2?"caught":"fail"));
      const auto balance=env.chain->state().getNativeBalance(env.sender);
      const auto nonce=env.chain->state().getNativeNonce(env.sender);
      const auto result=Fixture::execute(*env.chain,*block);
      CHECK(result.success==(mode==0));CHECK(result.used>21'000);
      CHECK(env.chain->state().getNativeBalance(env.sender)==balance-uint256_t(result.used)*2'500'000'000ULL);
      CHECK(env.chain->state().getNativeNonce(env.sender)==nonce+1);
      CHECK(env.chain->state().getNativeBalance(recipient)==uint256_t(mode==0?7:0));
      CHECK(env.chain->state().getNativeBalance(caller)==uint256_t(mode==0?0:7));
      CHECK(NoCodePoisonProbe::entered==unsigned(mode!=0));
      const auto after=env.root+"/after";env.chain->state().saveSnapshot(after);
      CHECK(DB(after).get(recipient,DBPrefix::nativeAccounts).empty()==(mode!=0));
      CHECK(storageWord(after,caller,0)==(mode==0?word(0x42):Bytes{}));
      CHECK(storageWord(after,caller,1)==(mode==0?word(1):Bytes{}));
      const auto input=selector("counter");Gas queryGas(100'000);
      EncodedStaticCallMessage query(env.sender,native,queryGas,input);
      CHECK(env.chain->state().ethCall(query)==word(0));
      const auto events=env.chain->storage().events().getEvents(
        {.fromBlock=block->getNHeight(),.toBlock=block->getNHeight()},100);
      CHECK(events.size()==size_t(mode==0?1:0));
      const auto stored=env.chain->storage().getCallTrace(block->getTxs().front()->hash());
      REQUIRE(stored.has_value());
      CHECK(stored->status==(mode==0?trace::CallStatus::SUCCEEDED:trace::CallStatus::EXECUTION_REVERTED));
      REQUIRE(stored->calls.size()==2);
      CHECK(stored->calls[0].status==trace::CallStatus::EXECUTION_REVERTED);
      CHECK(stored->calls[1].status==(mode==0?trace::CallStatus::SUCCEEDED:trace::CallStatus::EXECUTION_REVERTED));
      const auto replayRoot=SDKTestSuite::createTestDumpPath("noCodeCrossReplay");
      Blockchain replay(SDKTestSuite::getOptionsForTest(replayRoot),replayRoot);
      replay.state().loadSnapshot(before,false);
      const auto replayed=Fixture::execute(replay,*block);
      CHECK(replayed.success==result.success);CHECK(replayed.used==result.used);
      replay.state().saveSnapshot(replayRoot+"/after");
      CHECK(equalSnapshots(after,replayRoot+"/after"));
    }
  }
}

TEST_CASE("No-code RPC simulations leave complete canonical and durable index rows unchanged",
          "[regression][no-code-cross-runtime]") {
  using namespace TNoCodeCross;
  install();
  for (const bool nativeFault:{false,true}) {
    DYNAMIC_SECTION("native fault="<<nativeFault) {
      Fixture env;
      const Address native=env.native(),reverter=env.deploy(Bytes{0x5f,0x5f,0xfd});
      const Address caller=env.deploy(outerCode(nativeFault?native:reverter));
      const Address reader=env.deploy(outerCode(Address{},true));
      env.chain->state().setBalance(caller,7);
      const auto before=env.root+"/before";env.chain->state().saveSnapshot(before);
      const auto evmContracts=env.chain->state().getEvmContracts();
      env.chain.reset();
      const auto blockRows=DB(env.root+"/blocksDb/",DB::OpenMode::ReadOnly).getBatch(Bytes{});
      const auto eventImage=durableEvents(env.root);
      env.open();env.chain->state().loadSnapshot(before,false);
      const auto input=selector("caught");Gas estimated(1'000'000);
      const EncodedCallMessage message(env.sender,caller,estimated,uint256_t(0),input);
      if (nativeFault) CHECK_THROWS(env.chain->state().estimateGas(message));
      else CHECK(env.chain->state().estimateGas(message)>21'000);
      const Bytes empty;Gas staticGas(1'000'000);
      EncodedStaticCallMessage staticMessage(env.sender,caller,staticGas,empty);
      CHECK_THROWS(env.chain->state().ethCall(staticMessage)); // SSTORE is forbidden.
      Gas readGas(100'000);EncodedStaticCallMessage read(env.sender,reader,readGas,empty);
      CHECK(env.chain->state().ethCall(read)==word(1));
      auto afterEvm=env.chain->state().getEvmContracts(),beforeEvm=evmContracts;
      std::sort(afterEvm.begin(),afterEvm.end());std::sort(beforeEvm.begin(),beforeEvm.end());
      CHECK(afterEvm==beforeEvm);
      const auto after=env.root+"/after";env.chain->state().saveSnapshot(after);
      CHECK(equalSnapshots(before,after));
      CHECK(DB(after).get(recipient,DBPrefix::nativeAccounts).empty());
      CHECK(env.chain->storage().events().getEvents({.fromBlock=0,.toBlock=1000},1000).empty());
      env.chain.reset();
      CHECK(equalRows(blockRows,DB(env.root+"/blocksDb/",DB::OpenMode::ReadOnly).getBatch(Bytes{})));
      CHECK(durableEvents(env.root)==eventImage);
    }
  }
}
