#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/gas.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <iostream>
#include <limits>
#include <thread>

class SimulationContextProbe : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;
  SimulationContextProbe(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("SimulationContextProbe", self, creator, chain) { registerContractFunctions(); }
  SimulationContextProbe(const Address& self, const DB& db) : DynamicContract(self, db) { registerContractFunctions(); }
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<SimulationContextProbe>(std::vector<std::string>{},
        std::make_tuple("check", &SimulationContextProbe::check, FunctionTypes::View, std::vector<std::string>{"expected"}),
        std::make_tuple("diagnostic", &SimulationContextProbe::diagnostic, FunctionTypes::View,
                        std::vector<std::string>{"mode"}));
    });
  }
  Bytes check(const Bytes& expected) const {
    Bytes actual = Utils::makeBytes(UintConv::uint256ToBytes(uint256_t(getBlockHeight())));
    Utils::appendBytes(actual, UintConv::uint256ToBytes(uint256_t(getBlockTimestamp())));
    Utils::appendBytes(actual, Bytes(12, 0));
    Utils::appendBytes(actual, getCoinbase());
    Utils::appendBytes(actual, getBlockHash());
    if (!expected.empty() && actual != expected) throw DynamicException("native block context mismatch");
    return actual;
  }
  uint64_t diagnostic(const uint64_t& mode) const {
    if (mode == 1) {
      throw VMExecutionError(-32000, "first fixture diagnostic", ABI::Encoder::encodeError("first fixture diagnostic"));
    }
    if (mode == 2) {
      throw VMExecutionError(-32000, "second fixture diagnostic", ABI::Encoder::encodeError("second fixture diagnostic"));
    }
    return 42;
  }

protected:
  void registerContractFunctions() override {
    registerMemberFunctions(
      std::make_tuple("check", &SimulationContextProbe::check, FunctionTypes::View, this),
      std::make_tuple("diagnostic", &SimulationContextProbe::diagnostic, FunctionTypes::View, this));
  }
};

namespace TSimulation {
const uint256_t price = 2'500'000'000ULL;
const PrivKey signerKey(bytes::hex("0x0000000000000000000000000000000000000000000000000000000000000004"));
const Address signer = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
Hash blockId(uint64_t height, uint64_t identity) {
  return Utils::sha3(StrConv::stringToBytes("context-block/" + std::to_string(identity) + "/" + std::to_string(height)));
}
Bytes selector(const std::string& signature) {
  Bytes result = Utils::makeBytes(Utils::sha3(StrConv::stringToBytes(signature)));
  result.resize(4);
  return result;
}
void word(Bytes& data, uint64_t number) { Utils::appendBytes(data, UintConv::uint256ToBytes(uint256_t(number))); }
Bytes runtime() {
  // Independently verify each environmental word against calldata before
  // returning it. The same code executes as an included tx and in both RPCs.
  Bytes code;
  std::vector<size_t> jumps;
  for (size_t index = 0; index < 6; ++index) {
    if (index < 5) code.push_back(std::array<uint8_t,5>{0x43,0x42,0x41,0x44,0x48}[index]);
    else Utils::appendBytes(code, Bytes{0x5f,0x35,0x40});
    Utils::appendBytes(code, Bytes{0x80,0x60,uint8_t(index*32),0x52,0x60,uint8_t(index*32+32),0x35,0x14,0x15,0x61});
    jumps.push_back(code.size());
    Utils::appendBytes(code, Bytes{0,0,0x57});
  }
  Utils::appendBytes(code, Bytes{0x60,0xc0,0x5f,0xf3});
  const size_t failure = code.size();
  Utils::appendBytes(code, Bytes{0x5b,0x5f,0x5f,0xfd});
  for (size_t jump : jumps) { code[jump] = uint8_t(failure >> 8); code[jump+1] = uint8_t(failure); }
  return code;
}
void installFixture() {
  SimulationContextProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<SimulationContextProbe>(),
    [] { SimulationContextProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) { ContractFactory::addAllContractFuncs<std::tuple<SimulationContextProbe>>(funcs); },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<SimulationContextProbe>(address, db);
    }});
}
struct Chain : Blockchain {
  using Blockchain::Blockchain;
  bool cached(const Hash& hash) { return fbCache_.getByHash(hash) != nullptr; }
};
struct Fixture {
  const std::string root;
  const uint64_t identity;
  const uint64_t timeBase;
  const Options options = (installFixture(), SDKTestSuite::getOptionsForTest(root));
  const PrivKey validatorKey;
  const Bytes validator = Secp256k1::toPub(validatorKey).asBytes();
  const Address coinbase = Secp256k1::toAddress(Secp256k1::toUPub(validatorKey));
  Chain chain{options,root};
  Address native, evm;
  Fixture(const std::string& name, uint8_t id)
    : root(SDKTestSuite::createTestDumpPath(name)), identity(id),
      timeBase(1'700'000'000'000'000ULL + uint64_t(id)*10'000'000),
      validatorKey(Hash(uint256_t(id))) {
    chain.state().initChain(0,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(signer,uint256_t("1000000000000000000000"));
    const auto before = chain.state().getCppContracts();
    apply(1,{tx(ProtocolContractAddresses.at("ContractManager"), selector("createNewSimulationContextProbeContract()"),0)});
    for (const auto& contract : chain.state().getCppContracts())
      if (std::find(before.begin(),before.end(),contract)==before.end()) native=contract.second;
    REQUIRE(native != Address{});
    evm = generateContractAddress(chain.state().getNativeNonce(signer),signer);
    const Bytes code=runtime();
    REQUIRE(code.size()<256);
    Bytes init{0x60,uint8_t(code.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(code.size()),0x5f,0xf3};
    Utils::appendBytes(init,code);
    apply(2,{tx(std::nullopt,init,chain.state().getNativeNonce(signer))});
    const uint64_t nonce=chain.state().getNativeNonce(signer);
    apply(3,{tx(evm,evmInput(3,2),nonce),tx(native,nativeInput(3),nonce+1)});
  }
  TxBlock tx(std::optional<Address> to,const Bytes& data,uint64_t nonce) const {
    return TxBlock(to,signer,data,options.getChainID(),nonce,uint256_t(0),uint256_t(0),price,1'000'000,signerKey,{});
  }
  std::unique_ptr<CometBlock> block(uint64_t height,const std::vector<TxBlock>& transactions={}, bool wrongHash=false) const {
    auto body=std::make_unique<CometBlock>();
    body->height=height;
    body->timeNanos=(timeBase+height)*1000;
    body->proposerAddr=Comet::getCometAddressFromPubKey(validator);
    body->hash=Utils::makeBytes(blockId(height,wrongHash?identity+100:identity));
    if(height>1) body->prevHash=Utils::makeBytes(blockId(height-1,identity));
    for(const auto& transaction:transactions) body->txs.push_back(transaction.rlpSerialize());
    body->txs.push_back(Bytes(32,0x42));
    return body;
  }
  void apply(uint64_t height,const std::vector<TxBlock>& transactions={}) {
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> validators;
    chain.incomingBlock(block(height,transactions),appHash,results,validators);
    REQUIRE(results.size()==transactions.size()+1);
    for(const auto& result:results) REQUIRE(result.code==0);
    REQUIRE(chain.state().getHeight()==height);
    REQUIRE(chain.latest()!=nullptr);
    REQUIRE(chain.latest()->getHash()==blockId(height,identity));
  }
  Bytes nativeExpected(uint64_t height) const {
    Bytes result;
    word(result,height); word(result,timeBase+height);
    Utils::appendBytes(result,Bytes(12,0)); Utils::appendBytes(result,coinbase);
    Utils::appendBytes(result,blockId(height,identity));
    return result;
  }
  Bytes nativeInput(uint64_t height) const {
    Bytes result=selector("check(bytes)");
    Utils::appendBytes(result,ABI::Encoder::encodeData(nativeExpected(height)));
    return result;
  }
  Bytes evmExpected(uint64_t height,uint64_t ancestor) const {
    Bytes result;
    word(result,height); word(result,timeBase+height);
    Utils::appendBytes(result,Bytes(12,0)); Utils::appendBytes(result,coinbase);
    word(result,0); word(result,2'500'000'000ULL);
    const Hash hash=ancestor>0 && ancestor<height && height-ancestor<=256 ? blockId(ancestor,identity) : Hash{};
    Utils::appendBytes(result,hash);
    return result;
  }
  Bytes evmInput(uint64_t height,uint64_t ancestor) const {
    Bytes result;word(result,ancestor);Utils::appendBytes(result,evmExpected(height,ancestor));return result;
  }
  bool simulate(uint64_t height,bool isNative=false,uint64_t ancestor=2) {
    const Address target=isNative?native:evm;
    const Bytes data=isNative?nativeInput(height):evmInput(height,ancestor);
    Gas callGas(1'000'000);
    EncodedStaticCallMessage call(signer,target,callGas,data);
    const Bytes expected=isNative?ABI::Encoder::encodeData(nativeExpected(height)):evmExpected(height,ancestor);
    if(chain.state().ethCall(call)!=expected) return false;
    Gas estimateGas(1'000'000);
    return chain.state().estimateGas(EncodedCallMessage(signer,target,estimateGas,uint256_t(0),data))>0;
  }
  json request(const json& tag) const {
    return json{{"params",json::array({json{{"from",signer.hex(true).get()},{"to",evm.hex(true).get()},
      {"data",Hex::fromBytes(evmInput(3,2),true).get()}},tag})}};
  }
};
template<class Operation> void checkSuccess(Operation operation) {
  bool result=false; CHECK_NOTHROW(result=operation()); CHECK(result);
}
bool sameRows(const std::string& left,const std::string& right) {
  const auto a=DB(left).getBatch(Bytes{}),b=DB(right).getBatch(Bytes{});
  return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const auto& x,const auto& y){return x.key==y.key && x.value==y.value;});
}
}

TEST_CASE("Committed native and EVM contexts match both simulations after restart and State overlap",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture first("contextFirst",2),second("contextSecond",3);
  const auto before=first.root+"/before",after=first.root+"/after";
  first.chain.state().saveSnapshot(before);
  checkSuccess([&] { return first.simulate(3); });
  checkSuccess([&] { return first.simulate(3,true); });
  checkSuccess([&] { return second.simulate(3); });
  Fixture restart("contextRestart",5);
  restart.chain.state().loadSnapshot(before,false);
  // Use the first node's expected metadata against the separately restored State.
  auto checkRestored=[&](bool native) {
    const Bytes data=native?first.nativeInput(3):first.evmInput(3,2);
    Gas gas(1'000'000);
    EncodedStaticCallMessage call(signer,native?first.native:first.evm,gas,data);
    return restart.chain.state().ethCall(call);
  };
  checkSuccess([&] { return checkRestored(false)==first.evmExpected(3,2); });
  checkSuccess([&] { return checkRestored(true)==ABI::Encoder::encodeData(first.nativeExpected(3)); });
  std::barrier start(5);
  std::atomic<size_t> failures=0;
  std::vector<std::thread> readers;
  for(size_t index=0;index<4;++index) readers.emplace_back([&,index] {
    start.arrive_and_wait();
    for(size_t repeat=0;repeat<32;++repeat) try {
      if(!(index<2?first:second).simulate(3,repeat%2!=0)) ++failures;
    } catch(...) {++failures;}
  });
  start.arrive_and_wait();
  for(auto& reader:readers) reader.join();
  CHECK(failures==0);
  first.chain.state().saveSnapshot(after);
  CHECK(sameRows(before,after));
  CHECK(first.chain.state().getNativeNonce(signer)==4);
  CHECK(first.chain.latest()->getHash()==blockId(3,first.identity));
}

TEST_CASE("Simulation selectors are checked against the captured State height",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture env("contextSelectors",2);
  for(const json& selector:std::vector<json>{"latest","0x3"}) {
    CHECK_NOTHROW(env.chain.eth_call(env.request(selector)));
    CHECK_NOTHROW(env.chain.eth_estimateGas(env.request(selector)));
  }
  for(const json& selector:std::vector<json>{"earliest","pending","0x2","0x4",json::object(),json::array()}) {
    CHECK_THROWS(env.chain.eth_call(env.request(selector)));
    CHECK_THROWS(env.chain.eth_estimateGas(env.request(selector)));
  }
  auto extra=env.request("latest");extra["params"].push_back("ignored");
  CHECK_THROWS(env.chain.eth_call(extra));
  CHECK_THROWS(env.chain.eth_estimateGas(extra));
}

TEST_CASE("Rejected block application preserves State and finalized publication identity",
          "[regression][simulation-context][simulation-context-failure]") {
  using namespace TSimulation;
  Fixture env("contextPublication",2);
  const auto previous=env.chain.latest();
  Bytes appHash;
  std::vector<CometExecTxResult> results;
  std::vector<CometValidatorUpdate> validators;
  CHECK_THROWS(env.chain.incomingBlock(env.block(3,{},true),appHash,results,validators));
  CHECK(env.chain.latest()==previous);
  CHECK_FALSE(env.chain.cached(blockId(3,102)));
  CHECK(env.chain.state().getHeight()==3);
  CHECK(results.empty());
  checkSuccess([&] { return env.simulate(3,true); });
}

TEST_CASE("Late block failure refuses simulations snapshots and further blocks until fresh recovery",
          "[regression][simulation-context][simulation-context-failure]") {
  using namespace TSimulation;
  Fixture env("contextLateFailure",2);
  const auto healthy=env.root+"/healthy";
  env.chain.state().saveSnapshot(healthy);
  const auto previous=env.chain.latest();
  const auto nonce=env.chain.state().getNativeNonce(signer);
  const auto balance=env.chain.state().getNativeBalance(signer);
  const Address recipient(bytes::hex("0x1234567890123456789012345678901234567890"));
  const auto prefix=env.tx(recipient,Bytes{},nonce);
  const auto late=env.tx(recipient,Bytes{0x01},nonce); // distinct hash, same conflicting nonce
  CHECK_FALSE(env.chain.storage().getTxAdditionalData(prefix.hash()).has_value());
  CHECK_FALSE(env.chain.storage().getTxAdditionalData(late.hash()).has_value());
  Bytes appHash;
  std::vector<CometExecTxResult> results;
  std::vector<CometValidatorUpdate> validators;
  // The receipt confirms settlement of the first transaction before the repeated
  // nonce fails, without reading the partially applied in-memory account.
  CHECK_THROWS_WITH(env.chain.incomingBlock(env.block(4,{prefix,late}),appHash,results,validators),
    Catch::Matchers::ContainsSubstring("Transaction nonce mismatch"));
  const auto prefixReceipt=env.chain.storage().getTxAdditionalData(prefix.hash());
  REQUIRE(prefixReceipt.has_value());
  CHECK(prefixReceipt->hash==prefix.hash());
  CHECK(prefixReceipt->succeeded);
  CHECK(prefixReceipt->gasUsed>0);
  CHECK_FALSE(env.chain.storage().getTxAdditionalData(late.hash()).has_value());
  CHECK(results.empty());
  CHECK(validators.empty());
  CHECK(env.chain.state().getHeight()==3);
  CHECK(env.chain.latest()==previous);
  CHECK_FALSE(env.chain.cached(blockId(4,env.identity)));

  const auto accountReadsRefused=[&] {
    const auto recovery=Catch::Matchers::ContainsSubstring("State requires recovery after failed execution");
    CHECK_THROWS_WITH(env.chain.state().getNativeNonce(signer),recovery);
    CHECK_THROWS_WITH(env.chain.state().getNativeBalance(signer),recovery);
  };
  const auto refused=[&] {
    accountReadsRefused();
    for(bool native:{false,true}) {
      const auto data=native?env.nativeInput(3):env.evmInput(3,2);
      const auto target=native?env.native:env.evm;
      Gas callGas(1'000'000),estimateGas(1'000'000);
      EncodedStaticCallMessage call(signer,target,callGas,data);
      CHECK_THROWS_AS(env.chain.state().ethCall(call),VMExecutionError);
      CHECK_THROWS_AS(env.chain.state().estimateGas(
        EncodedCallMessage(signer,target,estimateGas,uint256_t(0),data)),VMExecutionError);
    }
    CHECK_THROWS_AS(env.chain.eth_call(env.request("latest")),VMExecutionError);
    CHECK_THROWS_AS(env.chain.eth_estimateGas(env.request("latest")),VMExecutionError);
  };
  refused();
  const auto partial=env.root+"/must-not-publish";
  CHECK_THROWS_AS(env.chain.state().saveSnapshot(partial),DynamicException);
  CHECK_FALSE(std::filesystem::exists(partial));
  const auto numeric=env.root+"/must-not-publish-numeric";
  CHECK_THROWS_AS(env.chain.state().saveSnapshotForCurrentHeight(
    [&](uint64_t) {return numeric;}),DynamicException);
  CHECK_FALSE(std::filesystem::exists(numeric));
  CHECK_THROWS_WITH(env.chain.incomingBlock(env.block(4,{env.tx(recipient,Bytes{},nonce+1)}),
    appHash,results,validators), Catch::Matchers::ContainsSubstring("reconstruct and recover State"));
  accountReadsRefused();
  CHECK(results.empty());
  CHECK(env.chain.latest()==previous);

  // Restoring only RAM cannot retract persistent indexing from the failed body.
  // The failed instance remains latched even if a caller loads healthy State rows.
  env.chain.state().loadSnapshot(healthy,false);
  refused();
  CHECK(env.chain.storage().getTxAdditionalData(prefix.hash()).has_value());
  CHECK_THROWS_AS(env.chain.state().saveSnapshot(env.root+"/still-failed"),DynamicException);

  // Explicit recovery reconstructs Blockchain/storage, restores the healthy
  // snapshot, then replays a valid contiguous body into that fresh instance.
  Fixture recovered("contextLateFailureRecovery",2);
  recovered.chain.state().loadSnapshot(healthy,false);
  recovered.chain.state().saveSnapshot(recovered.root+"/restored");
  CHECK(sameRows(healthy,recovered.root+"/restored"));
  CHECK(recovered.chain.state().getNativeNonce(signer)==nonce);
  CHECK(recovered.chain.state().getNativeBalance(signer)==balance);
  CHECK_FALSE(recovered.chain.storage().getTxAdditionalData(prefix.hash()).has_value());
  checkSuccess([&] {return recovered.simulate(3);});
  const auto next=recovered.tx(recipient,Bytes{},nonce+1);
  recovered.apply(4,{prefix,next});
  CHECK(recovered.chain.state().getNativeNonce(signer)==nonce+2);
  const auto replayedPrefix=recovered.chain.storage().getTxAdditionalData(prefix.hash());
  const auto replayedNext=recovered.chain.storage().getTxAdditionalData(next.hash());
  REQUIRE(replayedPrefix.has_value());
  REQUIRE(replayedNext.has_value());
  CHECK(replayedPrefix->succeeded);
  CHECK(replayedNext->succeeded);
  CHECK(replayedPrefix->gasUsed==prefixReceipt->gasUsed);
  CHECK(recovered.chain.state().getNativeBalance(signer)==
    balance-price*(uint256_t(replayedPrefix->gasUsed)+replayedNext->gasUsed));
  checkSuccess([&] {return recovered.simulate(4);});
  checkSuccess([&] {return recovered.simulate(4,true);});
  CHECK_NOTHROW(recovered.chain.state().saveSnapshot(recovered.root+"/replayed"));
}

TEST_CASE("Undefined reset State rejects simulation with a stable context error",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture env("contextNotReady",2);
  env.chain.state().resetState(3,env.timeBase+3);
  for(bool estimate:{false,true}) {
    bool rejected=false;
    try {
      if(estimate) env.chain.eth_estimateGas(env.request("latest"));
      else env.chain.eth_call(env.request("latest"));
    } catch(const VMExecutionError& error) {
      rejected=true;
      CHECK(error.code()==-32603);
      CHECK(std::string(error.message()).find("not ready")!=std::string::npos);
    }
    CHECK(rejected);
  }
}

TEST_CASE("Committed and simulated contexts retain exact BLOCKHASH eligibility at the full window",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture env("contextWindow",2);
  for(uint64_t height=4;height<=258;++height) {
    if(height<256) {env.apply(height);continue;}
    const uint64_t oldest=height>256?height-256:1;
    const std::vector<uint64_t> ancestors{oldest,oldest-1,height-1,height,height+1};
    uint64_t nonce=env.chain.state().getNativeNonce(signer);
    std::vector<TxBlock> transactions;
    for(uint64_t ancestor:ancestors) transactions.push_back(env.tx(env.evm,env.evmInput(height,ancestor),nonce++));
    transactions.push_back(env.tx(env.native,env.nativeInput(height),nonce));
    env.apply(height,transactions); // Inclusion success proves every expected opcode/native word.
    for(uint64_t ancestor:ancestors)
      checkSuccess([&] {return env.simulate(height,false,ancestor);});
    checkSuccess([&] {return env.simulate(height,true);});
  }
}

TEST_CASE("Live two-node context simulation survives follower snapshot restart without contamination",
          "[regression][simulation-context-live]") {
  using namespace TSimulation;
  // Keep the real child handshake/consensus diagnostics when the bounded live
  // probe fails; restore verbosity only after both SDK nodes have stopped.
  struct TraceScope {
    const LogType previous = Logger::getLogLevel();
    TraceScope() { Logger::setLogLevel(LogType::XTRACE); }
    ~TraceScope() { Logger::setLogLevel(previous); }
  } traceScope;
  installFixture();
  const auto ports=SDKTestSuite::generateCometTestPorts(2);
  const auto firstRoot=SDKTestSuite::createTestDumpPath("contextLiveValidator");
  const auto secondRoot=SDKTestSuite::createTestDumpPath("contextLiveFollower");
  // Maintained topology: one validator and one nonvalidator on loopback only.
  auto peerOptions=[&](const std::string& root,int peer) {
    json local;
    local["config.toml"]["p2p"]["laddr"]="tcp://127.0.0.1:"+std::to_string(ports[peer].p2p);
    // The SDK default uses localhost, which can resolve to ::1 although this
    // fixture intentionally binds IPv4. Keep the maintained peers on one family.
    local["config.toml"]["p2p"]["persistent_peers"]=cometTestKeys[1-peer].node_id+
      "@127.0.0.1:"+std::to_string(ports[1-peer].p2p);
    local["config.toml"]["p2p"]["pex"]=false;
    local["config.toml"]["p2p"]["seeds"]="";
    local["config.toml"]["rpc"]["laddr"]="tcp://127.0.0.1:"+std::to_string(ports[peer].rpc);
    // Keep this bounded context probe below the unrelated epoch/snapshot work
    // exercised by an unpaced empty-block chain. Snapshot the follower explicitly.
    local["config.toml"]["consensus"]["create_empty_blocks_interval"]="100ms";
    return SDKTestSuite::getOptionsForTest(root,false,"",ports[peer].p2p,ports[peer].rpc,peer,2,ports,1,
      0,"1s","100ms",-1,json::object(),"","",local);
  };
  const Options firstOptions=peerOptions(firstRoot,0);
  const Options secondOptions=peerOptions(secondRoot,1);
  SDKTestSuite first(firstOptions,"context-validator");
  auto second=std::make_unique<SDKTestSuite>(secondOptions,"context-follower");
  first.advanceChain();
  const Address native=first.deployContract<SimulationContextProbe>();
  REQUIRE(native!=Address{});
  // An observing opcode probe; committed-versus-simulation checks use the
  // independently verifying bytecode in the offline cases above.
  Bytes code;
  for(size_t index=0;index<5;++index) {
    code.push_back(std::array<uint8_t,5>{0x43,0x42,0x41,0x44,0x48}[index]);
    Utils::appendBytes(code,Bytes{0x60,uint8_t(index*32),0x52});
  }
  Utils::appendBytes(code,Bytes{0x60,0x01,0x40,0x60,0xa0,0x52,0x60,0xc0,0x5f,0xf3});
  Bytes init{0x60,uint8_t(code.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(code.size()),0x5f,0xf3};
  Utils::appendBytes(init,code);
  const Address evm=first.deployBytecode(init);
  second->advanceChain();
  // One follower block does not establish that it has replayed the validator's
  // deployments. Snapshot and read only after that real decided prefix arrives.
  const uint64_t deploymentHeight=first.state().getHeight();
  const auto caughtUpDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(15);
  while(second->state().getHeight()<deploymentHeight && std::chrono::steady_clock::now()<caughtUpDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  REQUIRE(second->state().getHeight()>=deploymentHeight);
  const auto saved=second->saveSnapshot();
  REQUIRE(saved>0);
  first.advanceChain();
  first.advanceChain();
  second.reset();
  second=std::make_unique<SDKTestSuite>(secondOptions,"context-follower-restarted");
  REQUIRE(second->getSnapshotSelection().selected);
  CHECK(second->getSnapshotSelection().height==saved);
  REQUIRE(second->state().getHeight()>=deploymentHeight);
  REQUIRE(&first.getState()!=&second->getState());
  std::cout << "Context topology validator=" << firstRoot << " State=" << &first.getState()
            << " follower=" << secondRoot << " State=" << &second->getState()
            << " restoredSnapshot=" << saved << '\n';
  const Address expectedCoinbase=Secp256k1::toAddress(PubKey(first.getComet().getValidatorPubKey()));
  const Hash firstHash=first.getBlockHash(1,true); // Real forced custom-Comet header identity.
  REQUIRE(firstHash!=Hash{});
  const auto owner=SDKTestSuite::chainOwnerAccount();
  Bytes nativeInput=selector("check(bytes)");
  Utils::appendBytes(nativeInput,ABI::Encoder::encodeData(Bytes{}));
  std::atomic<size_t> failures=0;
  std::array<std::string,4> diagnostics;
  std::barrier start(5);
  std::vector<std::thread> readers;
  for(size_t reader=0;reader<4;++reader) readers.emplace_back([&,reader] {
    SDKTestSuite& node=reader<2?first:*second;
    start.arrive_and_wait();
    for(size_t iteration=0;iteration<8;++iteration) try {
      const bool isNative=iteration%2!=0;
      const Bytes data=isNative?nativeInput:Bytes{};
      const Address target=isNative?native:evm;
      const uint64_t before=node.state().getHeight();
      Gas gas(1'000'000);
      EncodedStaticCallMessage call(owner.address,target,gas,data);
      const Bytes raw=node.state().ethCall(call);
      const Bytes output=isNative?std::get<0>(ABI::Decoder::decodeData<Bytes>(raw)):raw;
      const uint64_t after=node.state().getHeight();
      if(output.size()!=(isNative?128:192)) {
        diagnostics[reader]+=" size="+std::to_string(output.size())+" native="+std::to_string(isNative);
        ++failures;continue;
      }
      const uint64_t height=static_cast<uint64_t>(uint256_t(Hash(Bytes(output.begin(),output.begin()+32))));
      if(height<before || height>after) {++failures;continue;}
      json rpc;
      const auto header=node.getBlock(height,&rpc); // Force live RPC despite any cache hit.
      if(!header) {++failures;continue;}
      const auto decoded=FinalizedBlock::fromRPC(rpc,node.getOptions().getChainID());
      Bytes expected;
      word(expected,height);word(expected,decoded.getTimestamp());
      Utils::appendBytes(expected,Bytes(12,0));Utils::appendBytes(expected,expectedCoinbase);
      if(isNative) Utils::appendBytes(expected,decoded.getHash());
      else {word(expected,0);word(expected,2'500'000'000ULL);Utils::appendBytes(expected,height>1 && height<=257?firstHash:Hash{});}
      if(output!=expected || decoded.getHash()!=header->getHash()) {
        diagnostics[reader]+=" native="+std::to_string(isNative)+" height="+std::to_string(height)+
          " actual="+Hex::fromBytes(output,true).get()+" expected="+Hex::fromBytes(expected,true).get();
        ++failures;
      }
      Gas estimate(1'000'000);
      if(node.state().estimateGas(EncodedCallMessage(owner.address,target,estimate,uint256_t(0),data))<=0) ++failures;
    } catch(const std::exception& error) {diagnostics[reader]+=" exception="+std::string(error.what());++failures;}
      catch(...) {diagnostics[reader]+=" nonstandard exception";++failures;}
  });
  start.arrive_and_wait();
  for(auto& reader:readers) reader.join();
  for(size_t reader=0;reader<diagnostics.size();++reader) {
    INFO("reader=" << reader << " deploymentHeight=" << deploymentHeight << " " << diagnostics[reader]);
    CHECK(diagnostics[reader].empty());
  }
  CHECK(failures==0);
}

TEST_CASE("PREVRANDAO stays zero on both sides of the fork and in replay",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture original("a3RandaoOriginal", 2);
  Fixture replay("a3RandaoReplay", 2);
  for (uint64_t height = 4; height < 10; ++height) {
    original.apply(height);
    replay.apply(height);
  }
  const auto snapshot = original.root + "/before-fork";
  original.chain.state().saveSnapshot(snapshot);
  replay.chain.state().loadSnapshot(snapshot, false);

  for (uint64_t height : {10, 11, 12}) {
    CAPTURE(height);
    const auto nonce = original.chain.state().getNativeNonce(signer);
    const auto tx = original.tx(original.evm, original.evmInput(height, height - 1), nonce);
    original.apply(height, {tx});
    replay.apply(height, {tx});

    auto inspect = [&](Fixture& fixture) {
      auto receipt = fixture.chain.storage().getTxAdditionalData(tx.hash());
      REQUIRE(receipt.has_value());
      REQUIRE(receipt->succeeded);
      Gas gas(1'000'000);
      const auto input = original.evmInput(height, height - 1);
      EncodedStaticCallMessage call(signer, original.evm, gas, input);
      const auto output = fixture.chain.state().ethCall(call);
      REQUIRE(output.size() == 192);
      CHECK(Bytes(output.begin() + 96, output.begin() + 128) == Bytes(32, 0));
      return receipt->gasUsed;
    };
    CHECK(inspect(original) == inspect(replay));
  }
}

TEST_CASE("Signed zero-address call and absent-target creation persist distinct results",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture env("a3TargetPresence", 2);
  const auto nonce = env.chain.state().getNativeNonce(signer);
  const auto destination = generateContractAddress(nonce, signer);
  const auto zeroBefore = env.chain.state().getNativeBalance(Address{});

  // The new contract's runtime returns 42. The other transaction transfers
  // through the ordinary no-code call path to the present zero address.
  const Bytes init{0x60, 0x08, 0x60, 0x0a, 0x5f, 0x39, 0x60, 0x08, 0x5f, 0xf3,
                   0x60, 0x2a, 0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  const auto create = env.tx(std::nullopt, init, nonce);
  const uint256_t value = 19;
  const TxBlock zeroCall(Address{}, signer, Bytes{}, env.options.getChainID(),
                         nonce + 1, value, uint256_t(0), price, 1'000'000, signerKey, {});
  env.apply(4, {create, zeroCall});

  const Bytes expected(init.begin() + 10, init.end());
  CHECK(env.chain.state().getContractCode(destination) == expected);
  CHECK(env.chain.state().getContractCode(Address{}).empty());
  CHECK(env.chain.state().getNativeBalance(Address{}) == zeroBefore + value);
  CHECK(env.chain.state().getNativeNonce(signer) == nonce + 2);
  for (const auto& tx : {create, zeroCall}) {
    const auto receipt = env.chain.storage().getTxAdditionalData(tx.hash());
    REQUIRE(receipt.has_value());
    CHECK(receipt->succeeded);
  }
}

TEST_CASE("Independent RPC calls return their own diagnostics and success",
          "[regression][simulation-context]") {
  using namespace TSimulation;
  Fixture env("a3FreshDiagnostics", 2);
  auto request = [&](uint64_t mode) {
    auto input = selector("diagnostic(uint64)");
    Utils::appendBytes(input, ABI::Encoder::encodeData(mode));
    return json{{"params", json::array({
      json{{"from", signer.hex(true).get()}, {"to", env.native.hex(true).get()},
           {"data", Hex::fromBytes(input, true).get()}}, "latest"})}};
  };

  for (const auto& [mode, expected] : std::vector<std::pair<uint64_t, std::string>>{
         {1, "first fixture diagnostic"}, {2, "second fixture diagnostic"}}) {
    CAPTURE(mode);
    try {
      env.chain.eth_call(request(mode));
      FAIL("Expected configured fixture diagnostic");
    } catch (const VMExecutionError& error) {
      CHECK(error.code() == -32000);
      CHECK(error.message() == expected);
      CHECK(error.data() == ABI::Encoder::encodeError(expected));
    }
  }
  const auto result = env.chain.eth_call(request(0)).get<std::string>();
  CHECK(Hex::toBytes(result) == ABI::Encoder::encodeData(uint64_t(42)));
}

TEST_CASE("Independent mixed EVM native RPC requests retain their own diagnostic bytes",
          "[regression][rpc-fresh-diagnostic]") {
  using namespace TSimulation;
  Fixture env("j4MixedFreshDiagnostics", 6);
  const auto proxy = generateContractAddress(env.chain.state().getNativeNonce(signer), signer);
  Bytes runtime{
    0x36, 0x5f, 0x5f, 0x37, // Copy the complete request calldata.
    0x5f, 0x5f, 0x36, 0x5f, 0x5f, 0x73 // CALL output, input, value and PUSH20.
  };
  Utils::appendBytes(runtime, env.native);
  Utils::appendBytes(runtime, Bytes{
    0x5a, 0xf1,             // GAS; CALL native diagnostic selector.
    0x3d, 0x5f, 0x5f, 0x3e, // Copy the native result or revert bytes.
    0x60, 0x2a, 0x57,       // Jump over REVERT on success.
    0x3d, 0x5f, 0xfd,       // REVERT with the child's exact bytes.
    0x5b, 0x3d, 0x5f, 0xf3 // RETURN the child's exact bytes.
  });
  REQUIRE(runtime.size() < 256);
  Bytes init{0x60, uint8_t(runtime.size()), 0x60, 0x0a, 0x5f, 0x39,
             0x60, uint8_t(runtime.size()), 0x5f, 0xf3};
  Utils::appendBytes(init, runtime);
  env.apply(4, {env.tx(std::nullopt, init, env.chain.state().getNativeNonce(signer))});
  REQUIRE(env.chain.state().getContractCode(proxy) == runtime);
  const auto nonce = env.chain.state().getNativeNonce(signer);

  auto request = [&](uint64_t mode) {
    auto data = selector("diagnostic(uint64)");
    Utils::appendBytes(data, ABI::Encoder::encodeData(mode));
    return json{{"params", json::array({
      json{{"from", signer.hex(true).get()}, {"to", proxy.hex(true).get()},
           {"data", Hex::fromBytes(data, true).get()}}, "latest"})}};
  };
  for (const auto& [mode, expected] : std::vector<std::pair<uint64_t, std::string>>{
         {1, "first fixture diagnostic"}, {2, "second fixture diagnostic"}}) {
    CAPTURE(mode);
    try {
      env.chain.eth_call(request(mode));
      FAIL("Expected the native child to fail through the EVM proxy");
    } catch (const VMExecutionError& error) {
      CHECK(error.code() == -32000);
      CHECK(error.message() == expected);
      CHECK(error.data() == ABI::Encoder::encodeError(expected));
    }
  }
  CHECK(Hex::toBytes(env.chain.eth_call(request(0)).get<std::string>()) ==
        ABI::Encoder::encodeData(uint64_t(42)));
  CHECK(env.chain.state().getNativeNonce(signer) == nonce);
  CHECK(env.chain.state().getContractCode(proxy) == runtime);
}


TEST_CASE("Estimate rejects unsigned gas before VM execution and preserves simulations",
          "[regression][rpc-estimate-and-event-indexes]") {
  using namespace TSimulation;
  Fixture env("estimateSignedBoundary", 7);
  const auto before = env.root + "/gas-before";
  const auto after = env.root + "/gas-after";
  env.chain.state().saveSnapshot(before);
  const auto nonce = env.chain.state().getNativeNonce(signer);
  const Bytes create{0x60, 0x00, 0x60, 0x00, 0xf3};
  for (const bool isCreate : {false, true}) {
    CAPTURE(isCreate);
    json call{{"from", signer.hex(true).get()},
              {"data", Hex::fromBytes(isCreate ? create : env.evmInput(3, 2), true).get()}};
    if (!isCreate) call["to"] = env.evm.hex(true).get();
    for (const auto& gas : {"0x8000000000000000", "0xffffffffffffffff"}) {
      CAPTURE(gas);
      call["gas"] = gas;
      const json request{{"params", json::array({call, "latest"})}};
      try {
        env.chain.eth_estimateGas(request);
        FAIL("Gas above INT64_MAX must be rejected before the VM");
      } catch (const VMExecutionError& error) {
        CHECK(error.code() == -32602);
        CHECK(error.message() == "Gas limit exceeds signed execution domain");
        CHECK(error.data().empty());
      }
      CHECK(env.chain.state().getNativeNonce(signer) == nonce);
    }
    call["gas"] = "0x7fffffffffffffff";
    const json request{{"params", json::array({call, "latest"})}};
    const auto result = env.chain.eth_estimateGas(request).get<std::string>();
    REQUIRE(result.starts_with("0x"));
    const auto value = std::stoull(result.substr(2), nullptr, 16);
    CHECK(value > 0);
    CHECK(value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
  }
  env.chain.state().saveSnapshot(after);
  CHECK(sameRows(before, after));
}

namespace TEstimateEvents {
using namespace TSimulation;
// Called with empty calldata, this runtime calls itself with one byte of
// calldata and forwards all remaining gas (63/64 under EIP-150). The inner
// frame jumps to INVALID and consumes its whole allowance, and the outer frame
// then stops successfully. Used gas is therefore about 63/64 of the request.
Bytes burnerRuntime() {
  return Bytes{0x36,0x60,0x0e,0x57,0x5f,0x5f,0x60,0x01,0x5f,0x5f,0x30,0x5a,0xf1,0x00,0x5b,0xfe};
}
// Creation code that makes the same all-gas inner call to `burner`, then
// deploys empty code.
Bytes burnerCreation(const Address& burner) {
  Bytes code{0x5f,0x5f,0x60,0x01,0x5f,0x5f,0x73};
  Utils::appendBytes(code, burner);
  code.insert(code.end(), {0x5a,0xf1,0x00});
  return code;
}
// Write one marker byte to memory, emit one LOG1 per topic over it, and
// either stop or revert.
Bytes emitter(std::initializer_list<uint8_t> topics, bool revert) {
  Bytes code{0x60,0xaa,0x5f,0x53};
  for (const auto topic : topics) code.insert(code.end(), {0x60,topic,0x60,0x01,0x5f,0xa1});
  if (revert) code.insert(code.end(), {0x5f,0x5f,0xfd}); else code.push_back(0x00);
  return code;
}
Bytes deployment(const Bytes& code) {
  REQUIRE(code.size() < 256);
  Bytes init{0x60,uint8_t(code.size()),0x60,0x0a,0x5f,0x39,0x60,uint8_t(code.size()),0x5f,0xf3};
  Utils::appendBytes(init, code);
  return init;
}
std::vector<bool> applyMixed(Fixture& env, uint64_t height, const std::vector<TxBlock>& transactions) {
  Bytes appHash;
  std::vector<CometExecTxResult> results;
  std::vector<CometValidatorUpdate> validators;
  env.chain.incomingBlock(env.block(height, transactions), appHash, results, validators);
  REQUIRE(results.size() == transactions.size() + 1);
  CHECK(results.back().code == 0);
  REQUIRE(env.chain.state().getHeight() == height);
  std::vector<bool> succeeded;
  for (size_t i = 0; i < transactions.size(); ++i) succeeded.push_back(results[i].code == 0);
  return succeeded;
}
json logsRequest(uint64_t height) {
  const auto tag = Hex::fromBytes(Utils::uintToBytes(height), true).forRPC();
  return json{{"method", "eth_getLogs"}, {"params", json::array({json{{"fromBlock", tag}, {"toBlock", tag}}})}};
}
json receiptRequest(const TxBlock& transaction) {
  return json{{"params", json::array({transaction.hash().hex(true).get()})}};
}
size_t eventCount(Blockchain& chain) {
  return chain.storage().events().getEvents({.fromBlock = 0, .toBlock = 1'000'000}, 1'000).size();
}
}

TEST_CASE("Estimate saturates near-limit used gas for calls and creates without state change",
          "[regression][rpc-estimate-events]") {
  using namespace TSimulation;
  using namespace TEstimateEvents;
  Fixture env("estimateNearLimit", 8);
  const Address burner = generateContractAddress(env.chain.state().getNativeNonce(signer), signer);
  env.apply(4, {env.tx(std::nullopt, deployment(burnerRuntime()), env.chain.state().getNativeNonce(signer))});
  REQUIRE(env.chain.state().getContractCode(burner) == burnerRuntime());
  const Bytes creation = burnerCreation(burner);
  const auto before = env.root + "/estimate-before";
  const auto after = env.root + "/estimate-after";
  env.chain.state().saveSnapshot(before);
  const auto nonce = env.chain.state().getNativeNonce(signer);
  constexpr int64_t limit = std::numeric_limits<int64_t>::max();
  for (const bool isCreate : {false, true}) {
    CAPTURE(isCreate);
    // The RPC method runs a request with at most the gas of one block,
    // so this contract uses about 63/64 of that and the answer adds the 15% margin.
    // Without the RPC limit, used gas is about 63/64 of INT64_MAX: the margin exceeds
    // the signed domain and must saturate at INT64_MAX exactly.
    json call{{"from", signer.hex(true).get()}, {"gas", "0x7fffffffffffffff"}};
    if (isCreate) call["data"] = Hex::fromBytes(creation, true).get();
    else call["to"] = burner.hex(true).get();
    const json request{{"params", json::array({call, "latest"})}};
    std::string result;
    REQUIRE_NOTHROW(result = env.chain.eth_estimateGas(request).get<std::string>());
    constexpr uint64_t blockGas = COMETBFT_BLOCK_PARAM_MAX_GAS;
    const uint64_t capped = std::stoull(result.substr(2), nullptr, 16);
    CHECK(capped > blockGas);
    CHECK(capped < blockGas + blockGas / 5);

    Gas gas{uint256_t(limit)};
    int64_t direct = 0;
    if (isCreate) {
      REQUIRE_NOTHROW(direct = env.chain.state().estimateGas(EncodedCreateMessage(signer, gas, uint256_t(0), creation)));
    } else {
      REQUIRE_NOTHROW(direct = env.chain.state().estimateGas(EncodedCallMessage(signer, burner, gas, uint256_t(0), Bytes{})));
    }
    CHECK(direct == limit);

    // Below saturation the estimate stays finite, covers the used gas, and is
    // still at most the signed limit.
    const uint64_t quarter = uint64_t(1) << 62;
    call["gas"] = Hex::fromBytes(Utils::uintToBytes(quarter), true).forRPC();
    const json lower{{"params", json::array({call, "latest"})}};
    REQUIRE_NOTHROW(result = env.chain.eth_estimateGas(lower).get<std::string>());
    REQUIRE(result.starts_with("0x"));
    const auto value = std::stoull(result.substr(2), nullptr, 16);
    CHECK(value == capped);
    CHECK(env.chain.state().getNativeNonce(signer) == nonce);
  }
  env.chain.state().saveSnapshot(after);
  CHECK(sameRows(before, after));
}

TEST_CASE("Signed block event indexes match receipts, logs and replay across failed and discarded transactions",
          "[regression][rpc-estimate-events]") {
  using namespace TSimulation;
  using namespace TEstimateEvents;
  auto env = std::make_unique<Fixture>("eventsPrimary", 9);
  const Options options = env->options;
  const std::string root = env->root;
  const uint64_t nonce = env->chain.state().getNativeNonce(signer);
  const Address two = generateContractAddress(nonce, signer);
  const Address reverting = generateContractAddress(nonce + 1, signer);
  const Address one = generateContractAddress(nonce + 2, signer);
  const std::vector<TxBlock> deploys{
    env->tx(std::nullopt, deployment(emitter({1, 2}, false)), nonce),
    env->tx(std::nullopt, deployment(emitter({3}, true)), nonce + 1),
    env->tx(std::nullopt, deployment(emitter({4}, false)), nonce + 2)};
  env->apply(4, deploys);
  REQUIRE(env->chain.state().getContractCode(two) == emitter({1, 2}, false));
  REQUIRE(env->chain.state().getContractCode(reverting) == emitter({3}, true));
  REQUIRE(env->chain.state().getContractCode(one) == emitter({4}, false));
  const std::string snapshot4 = root + "/height-4";
  env->chain.state().saveSnapshot(snapshot4);

  // Discarded simulations, before and after the block, never write events.
  const auto simulateAll = [&](Fixture& node) {
    const size_t count = eventCount(node.chain);
    for (const auto& target : {two, one}) {
      Gas gas(1'000'000);
      CHECK_NOTHROW(node.chain.state().estimateGas(EncodedCallMessage(signer, target, gas, uint256_t(0), Bytes{})));
    }
    Gas gas(1'000'000);
    CHECK_THROWS(node.chain.state().estimateGas(EncodedCallMessage(signer, reverting, gas, uint256_t(0), Bytes{})));
    CHECK(eventCount(node.chain) == count);
  };
  simulateAll(*env);

  const std::vector<TxBlock> txs{env->tx(two, Bytes{}, nonce + 3), env->tx(reverting, Bytes{}, nonce + 4),
                                 env->tx(one, Bytes{}, nonce + 5)};
  CHECK((applyMixed(*env, 5, txs) == std::vector<bool>{true, false, true}));
  const auto block5 = env->chain.latest();
  REQUIRE(block5 != nullptr);
  REQUIRE(block5->getNHeight() == 5);
  simulateAll(*env);

  // Block-wide indexes skip the failed transaction's reverted log.
  const auto rows = env->chain.storage().events().getEvents({.fromBlock = 5, .toBlock = 5}, 20);
  REQUIRE(rows.size() == 3);
  const std::vector<uint64_t> txIndexes{0, 0, 2};
  const std::vector<uint8_t> topics{1, 2, 4};
  const std::vector<Address> addresses{two, two, one};
  for (size_t i = 0; i < rows.size(); ++i) {
    CAPTURE(i);
    CHECK(rows[i].getLogIndex() == i);
    CHECK(rows[i].getTxIndex() == txIndexes[i]);
    CHECK(rows[i].getTxHash() == txs[txIndexes[i]].hash());
    CHECK(rows[i].getBlockHash() == block5->getHash());
    CHECK(rows[i].getBlockIndex() == 5);
    CHECK(rows[i].getAddress() == addresses[i]);
    CHECK(rows[i].getData() == Bytes{0xaa});
    CHECK(rows[i].getTopics() == std::vector<Hash>{Hash(uint256_t(topics[i]))});
  }

  // Normal RPC: eth_getLogs and every receipt expose exactly these rows.
  const json logs = env->chain.eth_getLogs(logsRequest(5));
  REQUIRE(logs.is_array());
  REQUIRE(logs.size() == 3);
  for (size_t i = 0; i < rows.size(); ++i) CHECK(logs.at(i) == rows[i].serializeForRPC());
  std::vector<json> receipts;
  for (const auto& transaction : txs) receipts.push_back(env->chain.eth_getTransactionReceipt(receiptRequest(transaction)));
  REQUIRE(receipts[0].at("status") == "0x1");
  REQUIRE(receipts[1].at("status") == "0x0");
  REQUIRE(receipts[2].at("status") == "0x1");
  CHECK(receipts[0].at("logs") == json::array({logs.at(0), logs.at(1)}));
  CHECK(receipts[1].at("logs") == json::array());
  CHECK(receipts[2].at("logs") == json::array({logs.at(2)}));
  const json blockRequest{{"params", json::array({"0x5", false})}};
  const json blockJson = env->chain.eth_getBlockByNumber(blockRequest);
  const std::string bloom = blockJson.at("logsBloom").get<std::string>();
  REQUIRE(bloom.starts_with("0x"));
  CHECK(bloom.find_first_not_of('0', 2) != std::string::npos);

  // An independent node replaying the same signed blocks publishes the same
  // rows, logs, receipts and bloom.
  {
    Fixture replica("eventsReplica", 9);
    replica.apply(4, deploys);
    CHECK((applyMixed(replica, 5, txs) == std::vector<bool>{true, false, true}));
    const auto replicaRows = replica.chain.storage().events().getEvents({.fromBlock = 5, .toBlock = 5}, 20);
    REQUIRE(replicaRows.size() == rows.size());
    for (size_t i = 0; i < rows.size(); ++i) CHECK(replicaRows[i].serializeForRPC() == rows[i].serializeForRPC());
    CHECK(replica.chain.eth_getLogs(logsRequest(5)) == logs);
    for (size_t i = 0; i < txs.size(); ++i) {
      CAPTURE(i);
      CHECK(replica.chain.eth_getTransactionReceipt(receiptRequest(txs[i])) == receipts[i]);
    }
    CHECK(replica.chain.eth_getBlockByNumber(blockRequest).at("logsBloom") == blockJson.at("logsBloom"));
  }

  // Durable replay over the persisted index: restart from the height-4
  // snapshot and re-execute block 5 on the same root. The block writer
  // replaces the block's rows instead of appending after them.
  env.reset();
  {
    Chain replay(options, root);
    replay.state().loadSnapshot(snapshot4, false);
    REQUIRE(replay.state().getHeight() == 4);
    const auto persisted = replay.storage().events().getEvents({.fromBlock = 5, .toBlock = 5}, 20);
    REQUIRE(persisted.size() == rows.size());
    for (size_t i = 0; i < rows.size(); ++i) CHECK(persisted[i].serializeForRPC() == rows[i].serializeForRPC());
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    replay.state().processBlock(*block5, succeeded, gasUsed, validatorUpdates);
    CHECK((succeeded == std::vector<bool>{true, false, true}));
    REQUIRE(replay.state().getHeight() == 5);
    const auto replayed = replay.storage().events().getEvents({.fromBlock = 5, .toBlock = 5}, 20);
    REQUIRE(replayed.size() == rows.size());
    for (size_t i = 0; i < rows.size(); ++i) CHECK(replayed[i].serializeForRPC() == rows[i].serializeForRPC());
    CHECK(replay.eth_getLogs(logsRequest(5)) == logs);
    CHECK(eventCount(replay) == 3);
  }
}
