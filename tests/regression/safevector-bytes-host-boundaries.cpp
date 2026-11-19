#include "libs/catch2/catch_amalgamated.hpp"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/variables/safebytes.h"
#include "contract/variables/safevector.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/feeprofile.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

// Test-only admitted native fixture, not a production contract or evidence of
// production reachability of a single-pass C++ iterator API.
class VectorHostProbe : public DynamicContract {
  SafeBytes bytes_{this,Bytes{1,2,3}};
  SafeVector<uint256_t> elements_{this,std::vector<uint256_t>{7,8,9}};
  void ready() {
    bytes_.commit();elements_.commit();
    bytes_.enableRegister();elements_.enableRegister();registerContractFunctions();
  }
public:
  using ConstructorArguments=std::tuple<>;
  VectorHostProbe(const Address& self,const Address& creator,const uint64_t& chain)
    :DynamicContract("VectorHostProbe",self,creator,chain) {ready();}
  VectorHostProbe(const Address& self,const DB& db):DynamicContract(self,db) {
    const Bytes body=db.get(std::string("body"),getDBPrefix());
    const auto decoded=std::get<0>(ABI::Decoder::decodeData<std::tuple<Bytes,std::vector<uint256_t>>>(body));
    bytes_.assign(std::get<0>(decoded).begin(),std::get<0>(decoded).end());
    elements_.assign(std::get<1>(decoded).begin(),std::get<1>(decoded).end());ready();
  }
  std::tuple<Bytes,std::vector<uint256_t>> read() const {return {bytes_.get(),elements_.get()};}
  std::tuple<Bytes,std::vector<uint256_t>> mutate(const uint256_t& kind) {
    bytes_.push_back(4);elements_.push_back(uint256_t(10));
    std::istringstream byteInput("16 32"),elementInput("70 80");
    bytes_.insert(bytes_.cbegin()+1,std::istream_iterator<unsigned>(byteInput),std::istream_iterator<unsigned>());
    elements_.insert(elements_.cbegin()+2,std::istream_iterator<uint64_t>(elementInput),std::istream_iterator<uint64_t>());
    emitEvent("Mutated",std::make_tuple(EventParam<Bytes,false>{bytes_.get()}));
    // max_size()+1 is rejected by std::vector before any allocation attempt.
    if(kind==1) elements_.resize(elements_.max_size()+1);
    if(kind==2) bytes_.resize(bytes_.max_size()+1);
    if(kind==3) throw DynamicException("vector host explicit body failure");
    if(kind==4) {
      bool rejected=false;
      try {elements_.resize(elements_.max_size()+1);} catch(const std::length_error&) {rejected=true;}
      if(!rejected) throw DynamicException("missing vector length rejection");
      rejected=false;
      try {bytes_.resize(bytes_.max_size()+1);} catch(const std::length_error&) {rejected=true;}
      if(!rejected) throw DynamicException("missing bytes length rejection");
    }
    return read();
  }
  static void registerContract() {
    static std::once_flag once;
    std::call_once(once,[] {
      DynamicContract::registerContractMethods<VectorHostProbe>(std::vector<std::string>{},
        std::make_tuple("read",&VectorHostProbe::read,FunctionTypes::View,std::vector<std::string>{}),
        std::make_tuple("mutate",&VectorHostProbe::mutate,FunctionTypes::Payable,std::vector<std::string>{"kind"}));
    });
  }
  DBBatch dump() const override {
    auto batch=BaseContract::dump();
    batch.push_back(StrConv::stringToBytes("body"),ABI::Encoder::encodeData(read()),getDBPrefix());return batch;
  }
protected:
  void registerContractFunctions() override {
    registerMemberFunctions(std::make_tuple("read",&VectorHostProbe::read,FunctionTypes::View,this),
      std::make_tuple("mutate",&VectorHostProbe::mutate,FunctionTypes::Payable,this));
  }
};

namespace TVectorHost {
const PrivKey key(Hash(uint256_t(4)));
const Address sender=Secp256k1::toAddress(Secp256k1::toUPub(key));
const Bytes validator=Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
using Model=std::tuple<Bytes,std::vector<uint256_t>>;
Model initial() {return {Bytes{1,2,3},std::vector<uint256_t>{7,8,9}};}
Model next(Model model) {
  auto& [bytes,elements]=model;
  bytes.push_back(4);elements.push_back(10);
  bytes.insert(bytes.begin()+1,{16,32});elements.insert(elements.begin()+2,{70,80});return model;
}
Bytes selector(const std::string& name) {
  const auto hash=Utils::sha3(StrConv::stringToBytes(name));return Bytes(hash.begin(),hash.begin()+4);
}
Bytes input(uint64_t kind) {
  auto data=selector("mutate(uint256)");Utils::appendBytes(data,ABI::Encoder::encodeData(uint256_t(kind)));return data;
}
void install() {
  VectorHostProbe::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<VectorHostProbe>(),[] {VectorHostProbe::registerContract();},
    [](CreateContractFuncsType& funcs) {ContractFactory::addAllContractFuncs<std::tuple<VectorHostProbe>>(funcs);},
    [](const Address& address,const DB& db)->std::unique_ptr<BaseContract> {return std::make_unique<VectorHostProbe>(address,db);}});
}
Options options(const std::string& root) {
  const auto base=SDKTestSuite::getOptionsForTest(root);
  return Options(root,base.getWeb3ClientVersion(),base.getVersion(),base.getChainID(),
    base.getChainOwner(),base.getChainOwnerInitialBalance(),base.getHttpPort(),base.getEventBlockCap(),
    base.getEventLogCap(),base.getStateDumpTrigger(),IndexingMode::RPC_TRACE,base.getCometBFT());
}
using Rows=std::map<Bytes,Bytes>;
Rows rows(const std::string& path) {
  DB db(path,DB::OpenMode::ReadOnly);Rows result;
  for(const auto& row:db.getBatch(Bytes{})) result.emplace(row.key,row.value);return result;
}
Bytes fullKey(const Bytes& prefix,const auto& key) {auto result=prefix;Utils::appendBytes(result,key);return result;}
std::vector<std::string> events(const std::string& root) {
  SQLite::Database db(root+"/newEventsDb/events.db3",SQLite::OPEN_READONLY);
  SQLite::Statement q(db,"SELECT quote(address)||'|'||quote(event_index)||'|'||quote(block_number)||'|'||quote(block_hash)||'|'||quote(tx_index)||'|'||quote(tx_hash)||'|'||quote(data)||'|'||quote(topic_0)||'|'||quote(topic_1)||'|'||quote(topic_2)||'|'||quote(topic_3) FROM events ORDER BY rowid");
  std::vector<std::string> result;while(q.executeStep()) result.push_back(q.getColumn(0).getString());return result;
}
struct Fixture {
  const std::string root;
  const Options opt;
  Blockchain chain;
  Address native=generateContractAddress(uint64_t(0),sender);
  explicit Fixture(const std::string& name,const std::optional<std::string>& snapshot=std::nullopt)
    :root((install(),SDKTestSuite::createTestDumpPath(name))),opt(options(root)),chain(opt,name) {
    if(snapshot) chain.state().loadSnapshot(*snapshot,false);
    else {
      chain.state().initChain(0,1'700'000'000ULL,{{validator,10}});
      chain.state().setBalance(sender,uint256_t("1000000000000000000000"));
      auto block=makeBlock(selector("createNewVectorHostProbeContract()"),0,ProtocolContractAddresses.at("ContractManager"));
      REQUIRE(apply(chain,*block));
    }
    REQUIRE(chain.state().getContractCode(native).size()>0);
  }
  std::shared_ptr<FinalizedBlock> makeBlock(const Bytes& data,uint256_t value=11,std::optional<Address> to=std::nullopt) {
    const uint64_t height=chain.state().getHeight()+1,nonce=chain.state().getNativeNonce(sender);
    TxBlock tx(to.value_or(native),sender,data,opt.getChainID(),nonce,value,FeeProfile::price,FeeProfile::price,2'000'000,key,{});
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx.rlpSerialize(),opt.getChainID())};
    return std::make_shared<FinalizedBlock>(Address(Comet::getCometAddressFromPubKey(validator)),
      height>1?Hash(uint256_t(height+199)):Hash{},Hash{},1'700'000'000'000'000ULL+height,
      height,std::move(txs),Hash(uint256_t(height+200)),Hash{});
  }
  static bool apply(Blockchain& node,const FinalizedBlock& block) {
    std::vector<bool> ok;std::vector<uint64_t> gas;std::vector<CometValidatorUpdate> updates;
    node.state().processBlock(block,ok,gas,updates);REQUIRE(ok.size()==1);REQUIRE(gas.size()==1);
    auto data=node.storage().getTxAdditionalData(block.getTxs().front()->hash());
    REQUIRE(data.has_value());CHECK(data->hash==block.getTxs().front()->hash());
    CHECK(data->succeeded==ok.front());CHECK(data->gasUsed==gas.front());CHECK(gas.front()>0);
    return ok.front();
  }
  json request(const Bytes& data,uint256_t value=0) {
    return json{{"params",json::array({json{{"from",sender.hex(true).get()},{"to",native.hex(true).get()},
      {"data",Hex::fromBytes(data,true).get()},{"value",Hex::fromBytes(UintConv::uint256ToBytes(value),true).forRPC()},
      {"gas","0x1e8480"}},"latest"})}};
  }
  Bytes call(const Bytes& data,uint256_t value=0) {return Hex::toBytes(chain.eth_call(request(data,value)).get<std::string>());}
  void check(const Model& model) {
    const Bytes expected=ABI::Encoder::encodeData(model),actual=call(selector("read()"));
    CHECK(actual==expected);CHECK(Utils::sha3(actual)==Utils::sha3(expected));
  }
  template<class Operation> void discarded(Operation op) {
    static size_t sequence=0;const auto stem=root+"/discard"+std::to_string(++sequence);
    chain.state().saveSnapshot(stem+"before");
    const auto before=rows(stem+"before"),db=rows(root+"/blocksDb/");
    const auto ev=events(root);const auto memory=chain.state().simulationInventoryForTest();
    op();chain.state().saveSnapshot(stem+"after");
    CHECK(rows(stem+"after")==before);CHECK(rows(root+"/blocksDb/")==db);CHECK(events(root)==ev);
    CHECK(chain.state().simulationInventoryForTest()==memory);
  }
};
void freshProcess(Fixture& fixture,const Model& expected) {
  const auto snapshot=fixture.root+"/fresh-snapshot";fixture.chain.state().saveSnapshot(snapshot);
  const auto metadata=fixture.root+"/fresh.json";
  {std::ofstream out(metadata);REQUIRE(out.good());out<<json{{"snapshot",snapshot},
    {"expected",Hex::fromBytes(ABI::Encoder::encodeData(expected),true).get()}};}
  REQUIRE(::setenv("BDK_VECTOR_RESTORE",metadata.c_str(),1)==0);
  const std::string report=fixture.root+"/fresh-child.junit.xml";
  const pid_t pid=::fork();REQUIRE(pid>=0);
  if(pid==0) {
    ::execl("/proc/self/exe","bdkd-tests","[vector-host-child]","--reporter","junit","--out",report.c_str(),static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status=0;const pid_t waited=::waitpid(pid,&status,0);::unsetenv("BDK_VECTOR_RESTORE");
  REQUIRE(waited==pid);REQUIRE(WIFEXITED(status));CHECK(WEXITSTATUS(status)==0);
  REQUIRE(std::filesystem::exists(report));
  std::ifstream childReport(report);
  const std::string xml((std::istreambuf_iterator<char>(childReport)),std::istreambuf_iterator<char>());
  CHECK(xml.find("Fresh process vector snapshot child")!=std::string::npos);
  CHECK(xml.find("failures=\"0\"")!=std::string::npos);
}
}

TEST_CASE("Owner backed vector failures retain only outer settlement and match no-call and replay state",
          "[regression][vector-host]") {
  using namespace TVectorHost;
  for(uint64_t kind:{1,2,3}) {
    DYNAMIC_SECTION("failure "<<kind) {
      Fixture env("vectorFailure"+std::to_string(kind));env.check(initial());
      const auto before=env.root+"/before";env.chain.state().saveSnapshot(before);
      const auto durable=rows(env.root+"/blocksDb/");const auto ev=events(env.root);
      const auto balance=env.chain.state().getNativeBalance(sender);
      const auto nonce=env.chain.state().getNativeNonce(sender);
      auto block=env.makeBlock(input(kind));REQUIRE_FALSE(Fixture::apply(env.chain,*block));env.check(initial());
      auto receipt=env.chain.storage().getTxAdditionalData(block->getTxs().front()->hash());REQUIRE(receipt.has_value());
      CHECK(env.chain.state().getNativeNonce(sender)==nonce+1);
      CHECK(env.chain.state().getNativeBalance(sender)==balance-uint256_t(receipt->gasUsed)*FeeProfile::price);
      CHECK(env.chain.state().getNativeBalance(env.native)==0);CHECK(events(env.root)==ev);
      auto storedTrace=env.chain.storage().getCallTrace(receipt->hash);REQUIRE(storedTrace.has_value());
      CHECK(storedTrace->status==trace::CallStatus::EXECUTION_REVERTED);
      auto afterDb = rows(env.root + "/blocksDb/");
      auto receiptRow = afterDb.extract(fullKey(DBPrefix::txToAdditionalData, receipt->hash));
      auto traceRow = afterDb.extract(fullKey(DBPrefix::txToCallTrace, receipt->hash));
      auto provenanceRow = afterDb.extract(fullKey(DBPrefix::txToTraceBlock,
        block->getTxs().front()->hash()));
      REQUIRE_FALSE(receiptRow.empty());
      REQUIRE_FALSE(traceRow.empty());
      REQUIRE_FALSE(provenanceRow.empty());
      auto expectedIdentity = Utils::makeBytes(UintConv::uint64ToBytes(block->getNHeight()));
      Utils::appendBytes(expectedIdentity, block->getHash());
      CHECK(provenanceRow.mapped() == expectedIdentity);
      CHECK(afterDb == durable);
      Fixture control("vectorNoCall"+std::to_string(kind),before);
      // No contract body: a zero-value, empty EOA call advances the outer
      // nonce in the same block. Normalize only its independently checked fee
      // difference; then every snapshot row, including the certificate, must
      // agree without excluding account or digest rows.
      TxBlock noCall(Address{},sender,Bytes{},control.opt.getChainID(),nonce,0,
        FeeProfile::price,FeeProfile::price,2'000'000,key,{});
      std::vector<std::shared_ptr<TxBlock>> controls{std::make_shared<TxBlock>(noCall)};
      FinalizedBlock empty(Address(block->getProposerAddr()),Hash(block->getPrevBlockHash()),Hash{},
        block->getTimestamp(),block->getNHeight(),std::move(controls),Hash(block->getHash()),Hash{});
      REQUIRE(Fixture::apply(control.chain,empty));
      control.chain.state().setBalance(sender,balance-uint256_t(receipt->gasUsed)*FeeProfile::price);
      const auto actualPath=env.root+"/after",controlPath=control.root+"/after";
      env.chain.state().saveSnapshot(actualPath);control.chain.state().saveSnapshot(controlPath);
      CHECK(rows(actualPath)==rows(controlPath));
      CHECK(env.chain.state().simulationInventoryForTest()==control.chain.state().simulationInventoryForTest());
      Fixture replay("vectorReplay"+std::to_string(kind),before);
      auto expectedReplay = rows(replay.root + "/blocksDb/");
      REQUIRE(expectedReplay.insert(std::move(receiptRow)).inserted);
      REQUIRE(expectedReplay.insert(std::move(traceRow)).inserted);
      REQUIRE(expectedReplay.emplace(provenanceRow.key(), expectedIdentity).second);
      REQUIRE_FALSE(Fixture::apply(replay.chain,*block));replay.check(initial());
      CHECK(rows(replay.root + "/blocksDb/") == expectedReplay);
      const auto replayPath=replay.root+"/after";replay.chain.state().saveSnapshot(replayPath);
      CHECK(rows(replayPath)==rows(actualPath));
    }
  }
}

TEST_CASE("Vector temporary stream writes and failed operations are discarded by both RPCs",
          "[regression][vector-host]") {
  using namespace TVectorHost;
  Fixture env("vectorRPC");
  for(uint64_t kind:{0,1,2,3,4}) {
    CAPTURE(kind);
    env.discarded([&] {
      if(kind==0 || kind==4) CHECK(env.call(input(kind),11)==ABI::Encoder::encodeData(next(initial())));
      else CHECK_THROWS_AS(env.call(input(kind),11),VMExecutionError);
    });
    env.discarded([&] {
      if(kind==0 || kind==4) CHECK_NOTHROW(env.chain.eth_estimateGas(env.request(input(kind),11)));
      else CHECK_THROWS_AS(env.chain.eth_estimateGas(env.request(input(kind),11)),VMExecutionError);
    });
    env.check(initial());
  }
}

TEST_CASE("Committed vector sequence replays restores in a fresh process and retains subsequent rollback",
          "[regression][vector-host]") {
  using namespace TVectorHost;
  Fixture env("vectorCommit");
  const auto before=env.root+"/before";env.chain.state().saveSnapshot(before);
  const auto beforeEvents=events(env.root).size();
  const auto first=env.makeBlock(input(4));REQUIRE(Fixture::apply(env.chain,*first));env.check(next(initial()));
  CHECK(events(env.root).size()==beforeEvents+1);
  const auto failed=env.makeBlock(input(1));REQUIRE_FALSE(Fixture::apply(env.chain,*failed));env.check(next(initial()));
  const auto second=env.makeBlock(input(0));REQUIRE(Fixture::apply(env.chain,*second));env.check(next(next(initial())));
  Fixture replay("vectorCommitReplay",before);
  REQUIRE(Fixture::apply(replay.chain,*first));REQUIRE_FALSE(Fixture::apply(replay.chain,*failed));REQUIRE(Fixture::apply(replay.chain,*second));
  replay.check(next(next(initial())));
  const auto a=env.root+"/final",b=replay.root+"/final";env.chain.state().saveSnapshot(a);replay.chain.state().saveSnapshot(b);
  CHECK(rows(a)==rows(b));freshProcess(env,next(next(initial())));
}

TEST_CASE("Fresh process vector snapshot child", "[.][vector-host-child]") {
  using namespace TVectorHost;
  const char* path=std::getenv("BDK_VECTOR_RESTORE");REQUIRE(path!=nullptr);
  std::ifstream in(path);REQUIRE(in.good());json data;in>>data;
  Fixture restored("vectorFreshChild",data.at("snapshot").get<std::string>());
  const Bytes expected=Hex::toBytes(data.at("expected").get<std::string>());
  const auto decoded=std::get<0>(ABI::Decoder::decodeData<Model>(expected));
  const Model model{std::get<0>(decoded),std::get<1>(decoded)};restored.check(model);
  const auto fail=restored.makeBlock(input(2));REQUIRE_FALSE(Fixture::apply(restored.chain,*fail));restored.check(model);
  const auto good=restored.makeBlock(input(4));REQUIRE(Fixture::apply(restored.chain,*good));restored.check(next(model));
}
