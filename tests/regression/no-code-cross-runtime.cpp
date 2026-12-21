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
#include <barrier>
#include <fstream>
#include <future>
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
struct ReplayChain : Blockchain {
  using Blockchain::Blockchain;

  void remember(const std::shared_ptr<const FinalizedBlock>& block) {
    fbCache_.insert(block);
    blockHeightToHashCache_.put(block->getNHeight(), block->getHash());
    for (size_t index = 0; index < block->getTxs().size(); ++index) {
      txCache_.put(block->getTxs()[index]->hash(), TxCacheValueType{block->getNHeight(), index});
    }
  }
};
// From height 11 gasUsed is the declared limit and the
// really used gas is a separate field.
template<class Row>
uint64_t executedGas(const Row& row) {
  if constexpr (requires { row.executionGasUsed; }) return row.executionGasUsed.value_or(row.gasUsed);
  else return row.gasUsed;
}
struct Fixture {
  const std::string root=SDKTestSuite::createTestDumpPath("noCodeCross");
  const Options options=SDKTestSuite::getOptionsForTest(root);
  const PrivKey key=Hash(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000004"));
  const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Bytes validator=Secp256k1::toPub(PrivKey(bytes::hex(
    "0x0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  std::unique_ptr<ReplayChain> chain;
  uint64_t height;
  explicit Fixture(uint64_t initialHeight = 9) : height(initialHeight + 1) {
    open();chain->state().initChain(initialHeight,1'700'000'000ULL,{{validator,10}});
    chain->state().setBalance(sender,uint256_t("1000000000000000000000"));
  }
  void open() { chain=std::make_unique<ReplayChain>(options,root); }
  std::shared_ptr<FinalizedBlock> body(std::optional<Address> target,const Bytes& input,uint64_t value=0) {
    const uint64_t nonce=chain->state().getNativeNonce(sender),number=height++;
    const TxBlock tx(target,sender,input,options.getChainID(),nonce,value,0,2'500'000'000ULL,1'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(),options.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      Hash{},Hash{},1'700'000'000'000'000ULL+number,number,std::move(txs),Hash(uint256_t(number)),Hash{});
  }
  struct Outcome { bool success;uint64_t used;uint64_t executed; };
  static Outcome execute(Blockchain& chain,const FinalizedBlock& block) {
    std::vector<bool> ok;std::vector<uint64_t> used;std::vector<CometValidatorUpdate> updates;
    chain.state().processBlock(block,ok,used,updates);
    REQUIRE(ok.size()==1);REQUIRE(used.size()==1);
    const auto metadata=chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(metadata.has_value());CHECK(metadata->succeeded==ok[0]);CHECK(metadata->gasUsed==used[0]);
    return {bool(ok[0]),used[0],executedGas(*metadata)};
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
      // The compatibility overload now runs ordinary eth_call simulation.
      // The body may store and emit before all effects are discarded below.
      Gas callGas(1'000'000);
      EncodedStaticCallMessage call(env.sender,caller,callGas,input);
      if (nativeFault) CHECK_THROWS_AS(env.chain->state().ethCall(call), VMExecutionError);
      else CHECK(env.chain->state().ethCall(call) == word(1));
      const Bytes empty;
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

TEST_CASE("Selected precompile routing and no-code effects survive snapshot reload and replay",
          "[nocode-replay-routing]") {
  using namespace TNoCodeCross;
  Fixture env(6);
  const Address reverter = env.deploy(Bytes{0x5f, 0x5f, 0xfd});
  const Address router = env.deploy(outerCode(reverter));
  env.chain->state().setBalance(router, 7);
  const auto initial = env.root + "/routing-height-8";
  env.chain->state().saveSnapshot(initial);

  const Address bls = bytes::hex("0x000000000000000000000000000000000000000b");
  const Bytes points(256, 0);
  struct Step {
    Address target;
    Bytes input;
    uint64_t value;
    std::optional<uint64_t> gas;
  };
  // Steps run at heights 9 to 13. `gas` is the really used gas. From height 11
  // the type-2 calldata intrinsic is taken once, and here the
  // EIP-7623 floor is higher in both pinned steps: 256 zero bytes add
  // 2560 (intrinsic 1024 + 375 of work), one nonzero byte adds 40 (intrinsic 16).
  const Step steps[] = {
    {Address{}, {0xab}, 0, 21'000},
    {bls, points, 0, 21'000},
    {bls, points, 0, 23'560},
    {router, {}, 0, std::nullopt},
    {Address{}, {0xcd}, 7, 21'040},
  };
  std::vector<std::shared_ptr<FinalizedBlock>> history;
  std::vector<Fixture::Outcome> uninterrupted;
  for (const auto& step : steps) {
    const auto block = env.body(step.target, step.input, step.value);
    const auto height = block->getNHeight();
    CAPTURE(height);
    const auto balance = env.chain->state().getNativeBalance(env.sender);
    const auto nonce = env.chain->state().getNativeNonce(env.sender);
    const auto result = [&] {
      if (height != 11) return Fixture::execute(*env.chain, *block);
      // Both simulations and block execution enter the State lock. A read
      // racing the block sees one complete profile, and the estimate discards
      // the router's writes, event and value transfer.
      std::barrier<> start(3);
      auto query = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        Gas gas(1'000'000);
        EncodedStaticCallMessage call(env.sender, bls, gas, points);
        auto output = env.chain->state().ethCall(call);
        return std::pair(std::move(output), 1'000'000 - uint64_t(gas));
      });
      auto estimate = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        Gas gas(1'000'000);
        const Bytes input;
        EncodedCallMessage call(env.sender, router, gas, uint256_t(0), input);
        return env.chain->state().estimateGas(call);
      });
      start.arrive_and_wait();
      const auto executed = Fixture::execute(*env.chain, *block);
      const auto [output, used] = query.get();
      CHECK(used == (output.empty() ? 21'000 : 21'375));
      if (!output.empty()) CHECK(output == Bytes(128, 0));
      CHECK(estimate.get() > 21'000);
      CHECK(env.chain->state().getNativeBalance(router) == 7);
      CHECK(env.chain->state().getNativeBalance(recipient) == 0);
      CHECK(env.chain->storage().events().getEvents({}, 10).empty());
      return executed;
    }();
    CHECK(result.success);
    if (step.gas) CHECK(result.executed == *step.gas);
    CHECK(result.used == (height > 10 ? 1'000'000 : result.executed));
    CHECK(env.chain->state().getNativeNonce(env.sender) == nonce + 1);
    CHECK(env.chain->state().getNativeBalance(env.sender) ==
      balance - uint256_t(result.used) * 2'500'000'000ULL - step.value);
    const auto trace = env.chain->storage().getCallTrace(block->getTxs().front()->hash());
    REQUIRE(trace.has_value());
    CHECK(trace->status == trace::CallStatus::SUCCEEDED);
    CHECK(trace->to == step.target);
    const Bytes output = height == 11 ? Bytes(128, 0) : height == 12 ? word(1) : Bytes{};
    CHECK(trace->output == output);
    if (height == 11) {
      const auto snapshot = env.root + "/routing-height-11";
      env.chain->state().saveSnapshot(snapshot);
      const DB image(snapshot);
      CHECK(image.get(Address{}, DBPrefix::nativeAccounts).empty());
      CHECK(image.get(bls, DBPrefix::nativeAccounts).empty());
      CHECK(image.get(recipient, DBPrefix::nativeAccounts).empty());
      CHECK(image.get(Utils::makeBytes(bytes::join(router, Hash{})), DBPrefix::vmStorage).empty());
    }
    env.chain->remember(block);
    history.push_back(block);
    uninterrupted.push_back(result);
  }

  const auto replayRoot = SDKTestSuite::createTestDumpPath("routingReplay");
  const auto options = SDKTestSuite::getOptionsForTest(replayRoot);
  auto replay = std::make_unique<ReplayChain>(options, replayRoot);
  replay->state().loadSnapshot(initial, false);
  for (size_t index = 0; index < history.size(); ++index) {
    const auto& block = history[index];
    const auto repeated = Fixture::execute(*replay, *block);
    CHECK(repeated.used == uninterrupted[index].used);
    CHECK(repeated.executed == uninterrupted[index].executed);
    CHECK(repeated.success == uninterrupted[index].success);
    if (block->getNHeight() == 11) {
      const auto restartImage = replayRoot + "/restart-at-11";
      replay->state().saveSnapshot(restartImage);
      replay.reset();
      replay = std::make_unique<ReplayChain>(options, replayRoot);
      replay->state().loadSnapshot(restartImage, false);
    }
  }
  for (const auto& block : history) {
    replay->remember(block);
    const auto txHash = block->getTxs().front()->hash();
    const json request{{"params", json::array({txHash.hex(true).get()})}};
    const auto expected = env.chain->eth_getTransactionReceipt(request);
    REQUIRE(expected.is_object());
    CHECK(expected["status"] == "0x1");
    CHECK(expected["logs"].size() == (block->getNHeight() == 12 ? 1 : 0));
    CHECK(replay->eth_getTransactionReceipt(request) == expected);
    const auto originalTrace = env.chain->storage().getCallTrace(txHash);
    const auto repeatedTrace = replay->storage().getCallTrace(txHash);
    REQUIRE(originalTrace.has_value());
    REQUIRE(repeatedTrace.has_value());
    CHECK(repeatedTrace->toJson() == originalTrace->toJson());
  }
  const auto expected = env.root + "/routing-after";
  const auto actual = replayRoot + "/routing-after";
  env.chain->state().saveSnapshot(expected);
  replay->state().saveSnapshot(actual);
  CHECK(equalSnapshots(expected, actual));
  CHECK(replay->state().getNativeBalance(Address{}) == 7);
  CHECK(replay->state().getNativeBalance(recipient) == 7);
  CHECK(replay->state().getNativeBalance(router) == 0);
  CHECK(replay->state().getNativeBalance(bls) == 0);
}
