// Disposable full-driver observations against the selected pinned local Comet.
// Fresh processes bound hangs and preserve normal sanitizer shutdown.
#include "libs/catch2/catch_amalgamated.hpp"
#include <boost/asio.hpp>
#include <boost/process.hpp>
#include "utils/options.h"
#include "utils/logger.h"
#include "core/comet.h"
#include "../sdktestsuite.hpp"
#include <sys/socket.h>
#include <time.h>
#include <iterator>
#include <utility>
#include <set>
#include <cctype>
#include <sys/un.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>


#include "core/blockchain.h"
#include "utils/db.h"
#include "utils/uintconv.h"
#include "libs/base64.hpp"
#include <map>
#include <array>

namespace TTimestamp {
using namespace std::chrono_literals;
bool waitUntil(auto predicate,std::chrono::milliseconds timeout=10000ms) {
  const auto deadline=std::chrono::steady_clock::now()+timeout;
  do {if(predicate()) return true;std::this_thread::sleep_for(2ms);} while(std::chrono::steady_clock::now()<deadline);
  return predicate();
}
std::set<int> children() {
  std::set<int> result;
  for(const auto& entry:std::filesystem::directory_iterator("/proc/self/task")) {
    std::ifstream in(entry.path()/"children");int pid;while(in>>pid) result.insert(pid);
  }
  return result;
}
size_t threadCount() { return size_t(std::distance(std::filesystem::directory_iterator("/proc/self/task"),{})); }
int freePort() {
  boost::asio::io_context io;boost::asio::ip::tcp::acceptor acceptor(io,
    {boost::asio::ip::address_v4::loopback(),0});return acceptor.local_endpoint().port();
}
using Rows=std::vector<std::pair<Bytes,Bytes>>;
Rows rows(const std::string& path) {
  DB db(path);Rows result;
  for(const auto& row:db.getBatch(Bytes{})) result.emplace_back(row.key,row.value);
  return result;
}
Options options(const std::string& root,const std::string& time,bool step=false) {
  const int p2p=freePort();int rpc=freePort();while(rpc==p2p) rpc=freePort();
  const json overrides={{"genesis.json",{{"genesis_time",time}}},{"config.toml",{
    {"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}}}};
  return SDKTestSuite::getOptionsForTest(root,step,"",p2p,rpc,0,1,{},0,1,"250ms","250ms",0,{},"","",overrides);
}
struct Chain:Blockchain {
  std::atomic<int> initializations{0},finalized{0},persisted{0};
  uint64_t genesisMicros=0;
  std::mutex mutex;
  std::map<uint64_t,CometBlock> blocks;
  std::map<uint64_t,uint64_t> prepared,processed;
  explicit Chain(const Options& opt):Blockchain(opt,"timestamp-parity") {}
  ~Chain() {comet_.stop();}
  using Blockchain::cacheBlock;
  auto cached(uint64_t height) {return fbCache_.getByHeight(height);}
  void initChain(uint64_t time,const std::string& id,const Bytes& app,uint64_t height,
    const std::vector<CometValidatorUpdate>& vals,Bytes& hash) override {
    ++initializations;Blockchain::initChain(time,id,app,height,vals,hash);
    genesisMicros=state_.getTimeMicros();
  }
  void buildBlockProposal(uint64_t limit,const CometBlock& block,bool& noChange,
    std::vector<size_t>& selected,std::vector<Bytes>& injected) override {
    {std::lock_guard lock(mutex);prepared[block.height]=block.timeNanos;}
    Blockchain::buildBlockProposal(limit,block,noChange,selected,injected);
  }
  void validateBlockProposal(const CometBlock& block,bool& accept) override {
    {std::lock_guard lock(mutex);processed[block.height]=block.timeNanos;}
    Blockchain::validateBlockProposal(block,accept);
  }
  void incomingBlock(std::unique_ptr<CometBlock> block,Bytes& hash,
    std::vector<CometExecTxResult>& result,std::vector<CometValidatorUpdate>& updates) override {
    {std::lock_guard lock(mutex);blocks.insert_or_assign(block->height,*block);}
    Blockchain::incomingBlock(std::move(block),hash,result,updates);++finalized;
  }
  void persistState(uint64_t& retain) override {Blockchain::persistState(retain);++persisted;}
};
// Actual pinned Go process decides two blocks, then its existing fail-test18
// terminates after durable state. The product selector loads snapshot1 and Go
// replays block2. No recreated timestamp is used as the replay oracle.
int live(const std::string& root,int number) {
  Logger::setLogLevel(LogType::XTRACE);
  const std::string time=number==0?"2025-01-15T16:46:34Z":"2025-01-15T16:46:34.326703208Z";
  const uint64_t firstNanos=number==0?1736959594000000000ULL:1736959594326703208ULL;
  std::map<uint64_t,CometBlock> decided;
  std::map<uint64_t,uint64_t> prepared,processed;
  Rows original;
  {
    Chain chain(options(root,time));::setenv("FAIL_TEST_INDEX","18",1);
    const bool started=chain.comet().start();
    const bool terminal=started && waitUntil([&] {return chain.comet().getState()==CometState::TERMINATED;},25000ms);
    ::unsetenv("FAIL_TEST_INDEX");chain.comet().stop();
    if(!terminal || chain.initializations!=1 || chain.finalized!=2 || chain.persisted!=2) return 10;
    if(chain.genesisMicros!=1736959594000000ULL || chain.state().getHeight()!=2) return 11;
    {std::lock_guard lock(chain.mutex);decided=chain.blocks;prepared=chain.prepared;processed=chain.processed;}
    if(decided.size()!=2 || decided.at(1).timeNanos!=firstNanos || decided.at(2).timeNanos<=firstNanos) return 12;
    if(chain.state().getTimeMicros()!=decided.at(2).timeNanos/1000) return 13;
    for(const auto& [height,block]:decided) {
      if(prepared.at(height)!=block.timeNanos || processed.at(height)!=block.timeNanos) return 14;
    }
    chain.state().saveSnapshot(root+"/original");original=rows(root+"/original");
    if(rows(root+"/snapshots/2")!=original) return 15;
  }
  const Rows retainedOne=rows(root+"/snapshots/1"),retainedTwo=rows(root+"/snapshots/2");
  Chain replay(options(root,time,true));replay.comet().setPauseState(CometState::INSPECT_RUNNING);
  if(!replay.comet().start() || !replay.comet().waitPauseState(20000).empty()) return 16;
  for(const auto& [height,block]:decided) {
    json response;
    if(!replay.comet().rpcSyncCall("block",{{"height",std::to_string(height)}},response)) return 17;
    const auto raw=response["result"]["block"]["header"]["time"].get<std::string>();
    const auto parsed=FinalizedBlock::fromRPC(response);
    const auto abci=FinalizedBlock::fromCometBlock(block);
    const auto cached=replay.cacheBlock(response);
    if(Utils::stringToNanos(raw)!=block.timeNanos || parsed.getTimestamp()!=block.timeNanos/1000 ||
       abci.getTimestamp()!=parsed.getTimestamp() || cached->getTimestamp()!=parsed.getTimestamp() ||
       replay.cached(height)!=cached || replay.getBlock(height)!=cached) return 18;
    std::cerr<<"parity height="<<height<<" rpc="<<raw<<" abci_nanos="<<block.timeNanos
      <<" native_micros="<<parsed.getTimestamp()<<'\n';
    // Bad RPC at an already-cached height cannot replace a valid generation.
    auto bad=response;bad["result"]["block"]["header"]["time"]="1969-12-31T23:59:59.999999999Z";
    bool rejected=false;try {replay.cacheBlock(bad);} catch(const std::exception&) {rejected=true;}
    if(!rejected || replay.cached(height)!=cached) return 19;
  }
  replay.comet().setPauseState(CometState::RUNNING);
  if(!replay.comet().waitPauseState(20000).empty()) return 20;
  if(replay.state().getHeight()!=2 || replay.state().getTimeMicros()!=decided.at(2).timeNanos/1000 ||
     replay.finalized!=1 || replay.persisted!=1) return 21;
  replay.state().saveSnapshot(root+"/replayed");
  if(rows(root+"/replayed")!=original || rows(root+"/snapshots/1")!=retainedOne || rows(root+"/snapshots/2")!=retainedTwo) return 22;
  replay.comet().stop();
  Chain restored(options(root+"/restored",time));restored.state().loadSnapshot(root+"/replayed");
  if(restored.state().getHeight()!=2 || restored.state().getTimeMicros()!=decided.at(2).timeNanos/1000) return 23;
  restored.state().saveSnapshot(root+"/restored-copy");
  std::cerr<<"replay finalized="<<replay.finalized<<" commits="<<replay.persisted<<" row_count="<<original.size()
    <<" genesis_seconds_floor_micros="<<1736959594000000ULL<<'\n';
  return rows(root+"/restored-copy")==original?0:24;
}
// Negative/future/overflow/malformed dates traverse the same pinned binary and
// real ABCI listener. Callback counts distinguish BDK rejection from a Go-side
// genesis parse failure; the log retains the exact rejecting layer.
int boundary(const std::string& root,int number) {
  const std::array<std::string,4> times={"1969-12-31T23:59:59Z","2554-07-21T23:34:34Z",
    "2025-01-15T16:46:34.1234567890Z","2025-02-30T00:00:00Z"};
  Chain chain(options(root,times.at(number-2),true));
  chain.comet().setPauseState(CometState::RUNNING);
  if(!chain.comet().start()) return 30;
  const auto ended=[&] {const auto s=chain.comet().getState();return s==CometState::RUNNING || s==CometState::TERMINATED;};
  // The future genesis (3) must still wait 7 s after CometBFT has it. A slow computer needs longer to get there.
  if(number==3) waitUntil([&] {return ended() || (chain.initializations.load()==1 && chain.comet().getState()==CometState::TESTING_COMET);},22000ms);
  const bool settled=waitUntil(ended,number==3?7000ms:22000ms);
  const auto state=chain.comet().getState();
  const int init=chain.initializations.load();
  std::cerr<<"boundary time="<<times.at(number-2)<<" state="<<int(state)<<" init="<<init
    <<" finalized="<<chain.finalized<<" code="<<int(chain.comet().getErrorCode())<<" error="<<chain.comet().getErrorStr()<<'\n';
  if(number==4 && state==CometState::RUNNING) {
    json response;
    if(!chain.comet().rpcSyncCall("genesis",json::object(),response) ||
       response["result"]["genesis"]["genesis_time"]!="2025-01-15T16:46:34.123456789Z") return 35;
    std::cerr<<"normalized_genesis="<<response["result"]["genesis"]["genesis_time"]<<'\n';
  }
  chain.comet().stop();
  const auto logged=[&](const std::string& needle) {return waitUntil([&] {
    std::ifstream in("bdk.log");std::ostringstream out;out<<in.rdbuf();return out.str().find(needle)!=std::string::npos;
  });};
  // Go accepts future genesis into InitChain then sleeps before opening RPC. The
  // driver waits with it until the chain can start (it gave up after 5 s
  // before), and stop() above ended the wait.
  if(settled!=(number!=3) || (number!=4 && chain.finalized!=0)) return 31;
  if(number==3) return state==CometState::TESTING_COMET && init==1 &&
    chain.state().getTimeMicros()==18446744074000000ULL &&
    logged("Genesis time is in the future. Sleeping until then...")?0:32;
  // Go RFC3339 parser truncates excess fractional digits, preserving the
  // first9. Record that boundary as accepted, not an upstream rejection.
  if(number==4) return state==CometState::RUNNING && init==1?0:33;
  if(number==2) return state==CometState::TERMINATED && init==0 &&
    logged("ABCI genesis timestamp has negative seconds: -1")?0:34;
  return state==CometState::TERMINATED && init==0 && logged("day out of range")?0:34;
}
int scenario(const std::string& path,int number) {
  Logger::setLogLevel(LogType::XTRACE);
  const auto root=(std::filesystem::path(path).parent_path()/"node").string();
  std::filesystem::create_directories(root);
  // RocksDB keeps its process-wide background pool after a DB closes. Warm
  // it before measuring lifecycle threads, so the baseline includes that pool.
  rows(root+"/thread-warmup");
  const auto before=children();const size_t threads=threadCount();
  const int result=number<2?live(root,number):boundary(root,number);
  const bool drained=waitUntil([&] {return children()==before && threadCount()<=threads;},2000ms);
  std::cerr<<"cleanup result="<<result<<" drained="<<drained<<" baseline_threads="<<threads
    <<" remaining_threads="<<threadCount()<<" children="<<children().size()<<'\n';
  if(!drained) return 40;
  return result;
}
void bounded(int number) {
  char directory[]="/tmp/bdk-time-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_TIME_PATH="+path); values.push_back("BDK_TIME_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.timestamp-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+70s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("abci_timestamp-child-evidence");
  // A stopped ABCIServer leaves its socket pathname behind. Archive real
  // files/directories, not socket/device nodes; preserve all DB fault evidence.
  const auto keepFiles=[](auto&& self,const std::filesystem::path& from,const std::filesystem::path& to)->void {
    if(std::filesystem::is_directory(from)) {
      std::filesystem::create_directories(to);
      for(const auto& entry:std::filesystem::directory_iterator(from)) self(self,entry.path(),to/entry.path().filename());
    } else if(std::filesystem::is_regular_file(from)) {
      std::filesystem::copy_file(from,to,std::filesystem::copy_options::overwrite_existing);
    }
  };
  for(const auto& entry:std::filesystem::directory_iterator(directory)) {
    keepFiles(keepFiles,entry.path(),std::filesystem::path("abci_timestamp-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}
TEST_CASE("Pinned Comet exact-second timestamp agrees across replay and RPC", "[regression][timestamp-parity]") {TTimestamp::bounded(0);}
TEST_CASE("Pinned Comet subsecond timestamp agrees across replay and RPC", "[regression][timestamp-parity]") {TTimestamp::bounded(1);}
TEST_CASE("Pinned Comet negative genesis reaches BDK signed-range rejection", "[regression][timestamp-boundary]") {TTimestamp::bounded(2);}
TEST_CASE("Pinned Comet oversized future genesis handshake boundary", "[regression][timestamp-boundary]") {TTimestamp::bounded(3);}
TEST_CASE("Pinned Comet excessive genesis fraction parser boundary", "[regression][timestamp-boundary]") {TTimestamp::bounded(4);}
TEST_CASE("Pinned Comet invalid calendar genesis rejects before BDK", "[regression][timestamp-boundary]") {TTimestamp::bounded(5);}
TEST_CASE("Timestamp worker exits normally", "[.timestamp-worker]") {
  const char* path=std::getenv("BDK_TIME_PATH"),*number=std::getenv("BDK_TIME_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(number!=nullptr);
  const int result=TTimestamp::scenario(path,std::stoi(number));std::cerr<<"result="<<result<<'\n';REQUIRE(result==0);
}
