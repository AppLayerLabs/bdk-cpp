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


namespace TNodeId {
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
long long cpuNanos() { timespec value{};if(::clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&value)) throw std::runtime_error("CPU clock");return value.tv_sec*1'000'000'000LL+value.tv_nsec; }
int freePort() {
  boost::asio::io_context io;boost::asio::ip::tcp::acceptor acceptor(io,
    {boost::asio::ip::address_v4::loopback(),0});return acceptor.local_endpoint().port();
}
struct Listener final:CometListener {
  std::atomic<uint64_t> height{0};
  std::atomic<int> finalizes{0},commits{0},rpcDeliveries{0};
  std::atomic<bool> failPersist{false};
  std::mutex mutex;
  std::vector<std::pair<CometState,CometState>> transitions;
  std::set<uint64_t> delivered;
  bool badRPC=false,duplicateRPC=false;
  void incomingBlock(std::unique_ptr<CometBlock> block,Bytes& hash,
    std::vector<CometExecTxResult>& results,std::vector<CometValidatorUpdate>& updates) override {
    ++finalizes;height=block->height;hash.clear();results.resize(block->txs.size());updates.clear();
  }
  void getCurrentState(uint64_t& out,Bytes& hash,std::string& version,uint64_t& appVersion) override {
    out=height.load();hash.clear();version="0.38.19";appVersion=0;
  }
  void persistState(uint64_t& retain) override {++commits;retain=0;if(failPersist) throw std::runtime_error("driver Commit failure");}
  void cometStateTransition(CometState next,CometState old) override {
    std::lock_guard lock(mutex);transitions.emplace_back(next,old);
  }
  void rpcAsyncCallResult(uint64_t id,bool success,const json& result,const std::string& method,const json&) override {
    std::lock_guard lock(mutex);duplicateRPC|=!delivered.insert(id).second;
    badRPC|=!success || method!="health" || result.contains("error") || !result.contains("result") ||
      !result.at("result").is_object() || !result.at("result").empty();++rpcDeliveries;
  }
  bool healthyRPC(uint64_t id) {std::lock_guard lock(mutex);
    return delivered.contains(id) && !badRPC && !duplicateRPC && rpcDeliveries.load()==int(delivered.size());}
};
bool refused(const std::string& path) {
  const int fd=::socket(AF_UNIX,SOCK_STREAM,0);if(fd<0) return false;
  sockaddr_un address{};address.sun_family=AF_UNIX;
  if(path.size()>=sizeof(address.sun_path)) {::close(fd);return false;}
  std::memcpy(address.sun_path,path.c_str(),path.size()+1);
  const int result=::connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address));
  const int error=errno;::close(fd);return result<0 && (error==ECONNREFUSED || error==ENOENT);
}
struct Gate {
  std::mutex mutex;std::condition_variable cv;
  bool before=false,after=false,releaseBefore=false,releaseAfter=false;
  bool ownsBefore=false,ownsAfter=false;unsigned calls=0;
  void unblock() {std::lock_guard lock(mutex);releaseBefore=releaseAfter=true;cv.notify_all();}
  void reset() {std::lock_guard lock(mutex);before=after=releaseBefore=releaseAfter=false;ownsBefore=ownsAfter=false;calls=0;}
  bool wait(bool Gate::*field) {std::unique_lock lock(mutex);return cv.wait_for(lock,5s,[&] {return this->*field;});}
};
int scenario(const std::string& path,int number) {
  const auto originalChildren=children();const auto originalThreads=threadCount();
  const std::string root=(std::filesystem::path(path).parent_path()/"node").string();std::filesystem::create_directories(root);
  const int p2p=freePort(),rpc=freePort();if(p2p==rpc) return 10;
  const auto options=SDKTestSuite::getOptionsForTest(root,true,"",p2p,rpc,0,1,{},0,0,"250ms","250ms");
  const json overrides={{"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}};
  Listener listener;Gate gate;unsigned violations=0;
  {
    Comet comet(&listener,"node-id-lock",options,overrides);
    struct Release {Gate& gate;~Release() {gate.unblock();}} release{gate};
    comet.setNodeIdProbeForTest([&](unsigned phase,bool owns) {
      std::unique_lock lock(gate.mutex);++gate.calls;
      if(number==3) return;
      if(phase==0) {gate.ownsBefore=owns;gate.before=true;gate.cv.notify_all();gate.cv.wait(lock,[&] {return gate.releaseBefore;});}
      else {gate.ownsAfter=owns;gate.after=true;gate.cv.notify_all();gate.cv.wait(lock,[&] {return gate.releaseAfter;});}
    });
    if(number==3) {
      comet.setPauseState(CometState::CONFIGURED);if(!comet.start() || !comet.waitPauseState(15000).empty()) return 30;
      // Actual pinned Go show-node-id must reject a disposable corrupt key.
      {std::ofstream out(root+"/comet/config/node_key.json",std::ios::trunc);out<<"{invalid-node-key";if(!out) return 31;}
      comet.setPauseState();
      if(!waitUntil([&] {return comet.getState()==CometState::TERMINATED;},15000ms)) return 32;
      const bool failed=!comet.getStatus() && comet.getErrorCode()==CometError::FAIL && comet.getErrorStr().find("node-id of unexpected size")!=std::string::npos;
      std::cerr<<"failed_show_node_id status="<<comet.getStatus()<<" code="<<int(comet.getErrorCode())
        <<" publication_calls="<<gate.calls<<" error="<<comet.getErrorStr()<<'\n';
      if(!failed || gate.calls || !comet.getNodeID().empty() || !comet.stop()) return 33;
    } else {
      for(int cycle=0;cycle<(number==2?2:1);++cycle) {
        gate.reset();comet.setPauseState(CometState::RUNNING);if(!comet.start() || !gate.wait(&Gate::before)) return 11;
        // Calls start while the actual publisher owns nodeIdMutex_, before
        // assigning any ID. Every read must stay pending until publication.
        std::vector<std::future<std::string>> readers;
        for(int i=0;i<4;++i) readers.push_back(std::async(std::launch::async,[&] {return comet.getNodeID();}));
        bool allBlocked=true;for(auto& reader:readers) allBlocked &= reader.wait_for(50ms)==std::future_status::timeout;
        {std::lock_guard lock(gate.mutex);gate.releaseBefore=true;gate.cv.notify_all();}
        if(!gate.wait(&Gate::after)) {gate.unblock();return 12;}
        bool complete=allBlocked;std::string identity;
        for(auto& reader:readers) {
          if(reader.wait_for(2s)!=std::future_status::ready) {gate.unblock();return 13;}
          const auto id=reader.get();if(identity.empty()) identity=id;
          complete &= id==identity && id.size()==40 && std::all_of(id.begin(),id.end(),[](unsigned char c) {return std::isxdigit(c);});
        }
        bool ownsBefore,ownsAfter;unsigned calls;
        {std::lock_guard lock(gate.mutex);ownsBefore=gate.ownsBefore;ownsAfter=gate.ownsAfter;calls=gate.calls;
          gate.releaseAfter=true;gate.cv.notify_all();}
        violations+=ownsAfter?1:0;
        if(!comet.waitPauseState(20000).empty()) return 14;
        std::cerr<<"publication cycle="<<cycle<<" calls="<<calls<<" owns_before="<<ownsBefore<<" owns_after="<<ownsAfter
          <<" readers_blocked="<<allBlocked<<" complete_ids="<<complete<<" id="<<identity<<" state="<<int(comet.getState())<<'\n';
        if(!ownsBefore || !complete || calls!=2 || comet.getNodeID()!=identity || comet.getState()!=CometState::RUNNING) return 15;
        comet.setPauseState();const auto ticket=comet.rpcAsyncCall("health",json::object());
        if(!ticket || !waitUntil([&] {return listener.healthyRPC(ticket);},1500ms)) return 16;
        const auto begin=std::chrono::steady_clock::now();if(!comet.stop()) return 17;
        const auto millis=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count();
        if(millis>8000 || !comet.getNodeID().empty() || !waitUntil([&] {return children()==originalChildren;},2000ms)) return 18;
      }
    }
  }
  const bool drained=waitUntil([&] {return threadCount()<=originalThreads && children()==originalChildren;},2000ms);
  std::cerr<<"ownership_violations="<<violations<<" drained="<<drained<<" remaining_threads="<<threadCount()<<'\n';
  return drained && violations==0?0:20;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-nodeid-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_NODEID_PATH="+path); values.push_back("BDK_NODEID_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.comet-nodeid-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+100s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("comet_node_id-child-evidence");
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
    keepFiles(keepFiles,entry.path(),std::filesystem::path("comet_node_id-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("Actual node ID publisher releases its owning lock before readers return", "[regression][node-id-lock]") {TNodeId::bounded(1);}
TEST_CASE("Same-object restart preserves complete node IDs and one lock release", "[regression][node-id-lock]") {TNodeId::bounded(2);}
TEST_CASE("Pinned show-node-id failure preserves startup refusal and cleanup", "[regression][node-id-lock]") {TNodeId::bounded(3);}
TEST_CASE("Node ID worker exits with sanitizer diagnostics", "[.comet-nodeid-worker]") {
  const char* path=std::getenv("BDK_NODEID_PATH");const char* which=std::getenv("BDK_NODEID_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(which!=nullptr);const int result=TNodeId::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n';REQUIRE(result==0);
}

TEST_CASE("Node ID lock health oracle rejects delivered errors and duplicate callbacks", "[regression][node-id-lock][comet-health-oracle]") {
  const json valid={{"result",json::object()}};
  TNodeId::Listener good;good.rpcAsyncCallResult(7,true,valid,"health",json::object());
  REQUIRE(good.healthyRPC(7));REQUIRE_FALSE(good.healthyRPC(8));
  good.rpcAsyncCallResult(7,true,valid,"health",json::object());REQUIRE_FALSE(good.healthyRPC(7));
  TNodeId::Listener error;error.rpcAsyncCallResult(7,false,{{"error","delivered RPC error"}},"health",json::object());
  REQUIRE_FALSE(error.healthyRPC(7));
  TNodeId::Listener mixed;mixed.rpcAsyncCallResult(7,true,{{"result",json::object()},{"error","failure"}},"health",json::object());
  REQUIRE_FALSE(mixed.healthyRPC(7));
  TNodeId::Listener wrong;wrong.rpcAsyncCallResult(7,true,valid,"status",json::object());REQUIRE_FALSE(wrong.healthyRPC(7));
  TNodeId::Listener shape;shape.rpcAsyncCallResult(7,true,{{"result",7}},"health",json::object());REQUIRE_FALSE(shape.healthyRPC(7));
}
