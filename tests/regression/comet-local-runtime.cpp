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


namespace TCometRuntime {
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
    badRPC|=!success || method!="health" || !result.contains("result");++rpcDeliveries;
  }
  bool received(uint64_t id) {std::lock_guard lock(mutex);return delivered.contains(id);}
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
  const int p2p=freePort(),rpc=freePort();
  if(p2p==rpc) return 10;
  const auto options=SDKTestSuite::getOptionsForTest(root,number!=4,"",p2p,rpc,0,1,{},0,0,"250ms","250ms");
  const json overrides={{"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}};
  Listener listener;
  {
    Comet comet(&listener,"local-runtime",options,overrides);
    std::atomic<bool> stopReaders{false};std::atomic<unsigned> reads{0},badIDs{0};
    std::vector<std::thread> readers;
    if(number==2) for(int i=0;i<4;++i) readers.emplace_back([&] {
      while(!stopReaders) {
        const auto id=comet.getNodeID();++reads;
        if(!id.empty() && (id.size()!=40 || !std::all_of(id.begin(),id.end(),[](unsigned char c) {return std::isxdigit(c);}))) ++badIDs;
        std::this_thread::sleep_for(1ms);
      }
    });
    // Always join independent readers, including timeout/error exits.
    struct ReaderGuard {
      std::atomic<bool>& stop;std::vector<std::thread>& threads;
      ~ReaderGuard() {stop=true;for(auto& t:threads) if(t.joinable()) t.join();}
    } guard{stopReaders,readers};
    const int cycles=number==1?3:(number==2?2:1);
    for(int cycle=0;cycle<cycles;++cycle) {
      comet.setPauseState(number==3?CometState::CONFIGURED:CometState::RUNNING);
      if(!comet.start()) return 11;
      const auto wait=comet.waitPauseState(20000);
      if(!wait.empty()) {
        std::cerr<<"driver_start_failure cycle="<<cycle<<" state="<<int(comet.getState())<<" error="<<wait<<'\n';return 12;
      }
      if(number==3) {
        std::lock_guard lock(listener.mutex);
        if(listener.transitions.empty() || listener.transitions.front()!=std::pair{CometState::STARTED,CometState::STARTED}) return 13;
        std::cerr<<"transition_observation first_new="<<int(listener.transitions.front().first)
          <<" first_old="<<int(listener.transitions.front().second)<<" expected_previous=0 known_defect=true\n";
      } else {
        if(comet.getNodeID().size()!=40 || children()==originalChildren) return 14;
        std::cerr<<"running cycle="<<cycle<<" state="<<int(comet.getState())<<" child_pids=";
        for(int pid:children()) std::cerr<<pid<<',';std::cerr<<'\n';
        comet.setPauseState();
        if(number==4) {
          listener.failPersist=true;
          if(!waitUntil([&] {return comet.getState()==CometState::TERMINATED;},15000ms)) return 15;
          std::cerr<<"driver_commit_failure state="<<int(comet.getState())<<" status="<<comet.getStatus()
            <<" error_code="<<int(comet.getErrorCode())<<" commits="<<listener.commits<<'\n';
          if(comet.getStatus() || comet.getErrorCode()==CometError::NONE || comet.getErrorStr().empty()) return 16;
        } else {
          const auto begin=cpuNanos();std::this_thread::sleep_for(300ms);const auto cost=cpuNanos()-begin;
          const auto ticket=comet.rpcAsyncCall("health",json::object());
          if(!ticket) return 17;
          const bool delivered=waitUntil([&] {return listener.received(ticket);},1500ms);
          std::cerr<<"idle_and_delivery cycle="<<cycle<<" process_cpu_ns_300ms="<<cost
            <<" ticket="<<ticket<<" delivered="<<delivered<<" finalize_count="<<listener.finalizes
            <<" literal_poll_count=none\n";
          // First-start delivery is the control. Restart non-delivery
          // or elevated CPU is reported, not ignored.
          if(cycle==0 && !delivered) return 18;
        }
      }
      const auto start=std::chrono::steady_clock::now();if(!comet.stop()) return 19;
      const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
      const bool noChildren=waitUntil([&] {return children()==originalChildren;},2000ms);
      const bool closed=refused(root+"/comet/abci.sock");
      std::cerr<<"stopped cycle="<<cycle<<" ms="<<ms<<" state="<<int(comet.getState())
        <<" no_children="<<noChildren<<" socket_refused="<<closed<<" current_threads="<<threadCount()<<'\n';
      if(ms>8000 || comet.getState()!=CometState::STOPPED || !noChildren || !closed || comet.stop()) return 20;
    }
    if(number==2 && (reads==0 || badIDs!=0)) return 21;
    std::cerr<<"concurrent_node_reads="<<reads<<" bad_node_ids="<<badIDs<<'\n';
    {std::lock_guard lock(listener.mutex);if(listener.badRPC || listener.duplicateRPC) return 22;}
  }
  const bool drained=waitUntil([&] {return threadCount()<=originalThreads && children()==originalChildren;},2000ms);
  std::cerr<<"drained="<<drained<<" baseline_threads="<<originalThreads<<" remaining_threads="<<threadCount()<<'\n';
  return drained?0:23;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-runtime-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_RUNTIME_PATH="+path); values.push_back("BDK_RUNTIME_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.comet-runtime-worker]"),nullptr};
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
  std::filesystem::create_directories("comet_runtime-child-evidence");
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
    keepFiles(keepFiles,entry.path(),std::filesystem::path("comet_runtime-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("Pinned Comet same object lifecycle records idle CPU and real async delivery", "[regression][comet-runtime]") { TCometRuntime::bounded(1); }
TEST_CASE("Pinned Comet concurrent node ID reads overlap disposable restart", "[regression][comet-runtime]") { TCometRuntime::bounded(2); }
TEST_CASE("Comet state transition callback characterizes its old state argument", "[regression][comet-runtime]") { TCometRuntime::bounded(3); }
TEST_CASE("Pinned Comet driver Commit exception becomes terminal and reaps child", "[regression][comet-runtime]") { TCometRuntime::bounded(4); }
TEST_CASE("Comet runtime child executes with sanitizer shutdown", "[.comet-runtime-worker]") {
  const char* path=std::getenv("BDK_RUNTIME_PATH"); const char* which=std::getenv("BDK_RUNTIME_SCENARIO");
  REQUIRE(path!=nullptr); REQUIRE(which!=nullptr);
  const int result=TCometRuntime::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n'; REQUIRE(result==0);
}
