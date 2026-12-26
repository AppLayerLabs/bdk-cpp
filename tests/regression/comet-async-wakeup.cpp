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


namespace TCometWakeup {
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
  std::set<uint64_t> delivered,successful;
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
    if(success) successful.insert(id);
    badRPC|=method!="health" || (success?!result.contains("result"):!result.contains("error"));++rpcDeliveries;
  }
  bool received(uint64_t id) {std::lock_guard lock(mutex);return delivered.contains(id);}
  bool succeeded(uint64_t id) {std::lock_guard lock(mutex);return successful.contains(id);}
};
bool refused(const std::string& path) {
  const int fd=::socket(AF_UNIX,SOCK_STREAM,0);if(fd<0) return false;
  sockaddr_un address{};address.sun_family=AF_UNIX;
  if(path.size()>=sizeof(address.sun_path)) {::close(fd);return false;}
  std::memcpy(address.sun_path,path.c_str(),path.size()+1);
  const int result=::connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address));
  const int error=errno;::close(fd);return result<0 && (error==ECONNREFUSED || error==ENOENT);
}
int scenario(const std::string& path,int number) {
  const size_t originalThreads=threadCount();const auto originalChildren=children();
  const std::string root=(std::filesystem::path(path).parent_path()/"node").string();
  std::filesystem::create_directories(root);
  const int p2p=freePort(),rpc=freePort();if(p2p==rpc) return 10;
  const auto options=SDKTestSuite::getOptionsForTest(root,true,"",p2p,rpc,0,1,{},0,0,"250ms","250ms");
  const json overrides={{"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}};
  Listener listener;
  {
    Comet comet(&listener,"async-wakeup",options,overrides);
    const auto start=[&] {
      comet.setPauseState(CometState::RUNNING);
      if(!comet.start()) return false;
      const auto error=comet.waitPauseState(20000);
      if(!error.empty()) std::cerr<<"start_error="<<error<<'\n';
      return error.empty();
    };
    const auto stop=[&] {
      const auto began=std::chrono::steady_clock::now();const bool result=comet.stop();
      const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-began).count();
      const bool noChildren=waitUntil([&] {return children()==originalChildren;},2000ms);
      const bool closed=refused(root+"/comet/abci.sock");
      std::cerr<<"stopped ms="<<ms<<" no_children="<<noChildren<<" socket_refused="<<closed
        <<" queued="<<comet.asyncResponseCountsForTest().first<<'\n';
      return result && ms<=8000 && comet.getState()==CometState::STOPPED && noChildren && closed;
    };
    if(number==3) for(int i=0;i<5;++i) {
      if(!comet.start() || !stop()) return 11;
    }
    const int cycles=number==1?4:(number==2?3:1);
    for(int cycle=0;cycle<cycles;++cycle) {
      if(!start()) return 12;
      if(number==2) {
        // Worker is paused at RUNNING, while the websocket read thread is live.
        // Queue actual replies, then stop before callback dispatch can run.
        std::vector<uint64_t> tickets;
        for(int i=0;i<12;++i) {
          const auto ticket=comet.rpcAsyncCall("health",json::object());
          if(!ticket || ticket%2) return 13;tickets.push_back(ticket);
        }
        std::atomic<int> stopped{0};
        std::thread first([&] {if(comet.stop()) ++stopped;});
        std::thread second([&] {if(comet.stop()) ++stopped;});
        first.join();second.join();
        if(stopped!=1 || children()!=originalChildren || !refused(root+"/comet/abci.sock")) return 14;
        if(!start()) return 15;
        comet.setPauseState();
        if(!waitUntil([&] {return std::all_of(tickets.begin(),tickets.end(),[&](auto id) {return listener.received(id);});},2500ms)) return 16;
        std::cerr<<"pending_delivery cycle="<<cycle<<" exactly_once="<<tickets.size()<<'\n';
      } else comet.setPauseState();
      const auto ticket=comet.rpcAsyncCall("health",json::object());
      if(!ticket || ticket%2 || !waitUntil([&] {return listener.succeeded(ticket);},2500ms)) return 17;
      // This same map observation and CPU window runs before and after the fix.
      waitUntil([&] {return comet.asyncResponseCountsForTest().first==0;},500ms);
      const auto begin=cpuNanos();std::this_thread::sleep_for(300ms);const auto cost=cpuNanos()-begin;
      const auto counts=comet.asyncResponseCountsForTest();
      std::cerr<<"idle cycle="<<cycle<<" process_cpu_ns_300ms="<<cost<<" queued="<<counts.first
        <<" dummies="<<counts.second<<" live_ticket="<<ticket<<'\n';
      if(counts.first || counts.second || cost>120'000'000LL) return 18;
      if(!stop()) return 19;
      {std::lock_guard lock(listener.mutex);if(listener.badRPC || listener.duplicateRPC) return 20;}
    }
  }
  const bool drained=waitUntil([&] {return threadCount()<=originalThreads && children()==originalChildren;},2000ms);
  std::cerr<<"drained="<<drained<<" baseline_threads="<<originalThreads<<" remaining_threads="<<threadCount()<<'\n';
  return drained?0:21;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-wakeup-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_WAKEUP_PATH="+path); values.push_back("BDK_WAKEUP_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.comet-wakeup-worker]"),nullptr};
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
  std::filesystem::create_directories("comet_wakeup-child-evidence");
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
    keepFiles(keepFiles,entry.path(),std::filesystem::path("comet_wakeup-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("RPC wakeup queue retires dummies and preserves real response ownership", "[regression][comet-wakeup]") {
  for(unsigned layout=0;layout<4;++layout) for(unsigned dummies:{1U,3U,17U}) for(unsigned mode:{0U,1U,2U}) {
    DYNAMIC_SECTION("layout="<<layout<<" dummies="<<dummies<<" mode="<<mode) {
      const auto result=CometTesting::asyncWakeupQueueProbe(layout,dummies,mode);
      INFO(result.dump());
      CHECK(result.at("preserved").get<bool>());
      CHECK(result.at("remaining")==0);CHECK(result.at("dummies")==0);CHECK(result.at("pending")==0);
      CHECK(result.at("idle_id")==0);CHECK(result.at("idle_ms").get<int64_t>()>=60);
      std::set<uint64_t> ids;
      for(const auto& entry:result.at("delivered")) {
        const auto id=entry.at("id").get<uint64_t>();
        CHECK(ids.insert(id).second);CHECK(id%2==0);
        CHECK(entry.at("data")==id+100);CHECK(entry.at("response").at("result")==id);
      }
      CHECK((ids==std::set<uint64_t>{2,4,6,8,10,12}));
    }
  }
}
TEST_CASE("Pinned Comet restart retires wakeup entries and waits idle", "[regression][comet-wakeup]") { TCometWakeup::bounded(1); }
TEST_CASE("Pinned Comet pending replies survive concurrent stop and restart exactly once", "[regression][comet-wakeup]") { TCometWakeup::bounded(2); }
TEST_CASE("Pinned Comet immediate stop cycles leave a bounded restart queue", "[regression][comet-wakeup]") { TCometWakeup::bounded(3); }
TEST_CASE("Comet wakeup child executes with sanitizer shutdown", "[.comet-wakeup-worker]") {
  const char* path=std::getenv("BDK_WAKEUP_PATH");const char* which=std::getenv("BDK_WAKEUP_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(which!=nullptr);
  const int result=TCometWakeup::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n';REQUIRE(result==0);
}
