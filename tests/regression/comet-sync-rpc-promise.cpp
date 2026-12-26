// Disposable full-driver observations against the selected pinned local Comet.
// Fresh processes bound hangs and preserve normal sanitizer shutdown.
#include "libs/catch2/catch_amalgamated.hpp"
#include <boost/asio.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/core.hpp>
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


namespace CometTesting {
  json syncRPCPeerProbe(int port,unsigned mode);
  json resetRearmPeerProbe(int port,bool asynchronous,bool drainFailure=false);
  json streamLifetimePeerProbe(int port);
  void beginSyncTraceForTest();
  json endSyncTraceForTest();
}
namespace TCometSync {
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
class Peer {
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  const uint16_t port_;
  unsigned mode_;
  std::atomic<bool> stopping_{false};
  std::mutex fdMutex_,requestMutex_;
  int fd_=-1;
  json requests_=json::array();
  std::thread worker_;
  void run() {
    while(!stopping_) {
      boost::asio::ip::tcp::socket socket(io_);boost::system::error_code ec;
      acceptor_.accept(socket,ec);if(ec || stopping_) break;
      boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws(std::move(socket));
      {std::lock_guard lock(fdMutex_);fd_=ws.next_layer().native_handle();}
      try {
        ws.accept();
        std::vector<json> batch;
        while(!stopping_) {
          boost::beast::flat_buffer buffer;ws.read(buffer);
          const auto request=json::parse(boost::beast::buffers_to_string(buffer.data()));
          size_t count;
          {std::lock_guard lock(requestMutex_);requests_.push_back(request);count=requests_.size();}
          if(mode_==4 && count==1) break; // genuine EOF; next connection remains available
          if(mode_==5 || mode_==6) continue; // true pending request, no fabricated response
          if(mode_==10) {
            batch.push_back(request);if(batch.size()<8) continue;
            for(auto it=batch.rbegin();it!=batch.rend();++it) {
              const auto id=it->at("id").get<uint64_t>();
              const json response={{"jsonrpc","2.0"},{"id",id},{"result",{{"echo_method",it->at("method")},{"token",9000+id}}}};
              const auto bytes=response.dump();ws.text(true);ws.write(boost::asio::buffer(bytes));
            }
            continue;
          }
          const auto id=request.at("id").get<uint64_t>();
          if(mode_!=0) std::this_thread::sleep_for(50ms);
          json response={{"jsonrpc","2.0"},{"id",id},{"result",{{"echo_method",request.at("method")},{"token",9000+id}}}};
          if(mode_==2 && id%2) {
            response.erase("result");response["error"]={{"code",-32075},{"message","controlled-peer-error"}};
          }
          ws.text(true);const auto bytes=response.dump();ws.write(boost::asio::buffer(bytes));
          if(mode_==3 && id%2) {
            response["result"]["token"]=-1;const auto duplicate=response.dump();ws.write(boost::asio::buffer(duplicate));
          }
        }
      } catch(const std::exception&) { /* EOF/close/write fault are explicit controls. */ }
      {std::lock_guard lock(fdMutex_);fd_=-1;}
    }
  }
public:
  explicit Peer(unsigned mode):acceptor_(io_,{boost::asio::ip::address_v4::loopback(),0}),
    port_(acceptor_.local_endpoint().port()),mode_(mode),worker_([this] {run();}) {}
  uint16_t port() const {return port_;}
  json requests() {std::lock_guard lock(requestMutex_);return requests_;}
  ~Peer() {
    stopping_=true;
    {std::lock_guard lock(fdMutex_);if(fd_>=0) ::shutdown(fd_,SHUT_RDWR);}
    // Wake a synchronous accept without mutating its Asio object from another thread.
    boost::asio::io_context wake;boost::asio::ip::tcp::socket socket(wake);boost::system::error_code ec;
    socket.connect({boost::asio::ip::address_v4::loopback(),port_},ec);
    if(worker_.joinable()) worker_.join();
  }
};
int localPeer(unsigned mode) {
  Peer server(mode);
  if(mode==13) {
    const auto result=CometTesting::streamLifetimePeerProbe(server.port());
    std::cerr<<"stream_lifetime result="<<result.dump()<<" requests="<<server.requests().dump()<<'\n';
    if(!result.at("connected").get<bool>() || !result.at("success").get<bool>() || !result.at("reconnected").get<bool>() ||
      !result.at("reconnect_success").get<bool>() || result.at("before_stop_reads")!=1 || result.at("after_stop_reads")!=0 ||
      result.at("final_reads")!=0 || result.at("destroy_reads")!=json::array({0,0}) ||
      result.at("response").at("result").at("token")!=9001 || result.at("reconnect_response").at("result").at("token")!=9003) return 63;
    return 0;
  }
  if(mode>=11) {
    const auto result=CometTesting::resetRearmPeerProbe(server.port(),mode==12,mode==14);
    std::cerr<<"reset_rearm_mode="<<mode<<" result="<<result.dump()<<" requests="<<server.requests().dump()<<'\n';
    for(const char* field:{"connected","read_paused","pending_published","join_entered","restart_waited","reconnected","first_success","reconnect_success"})
      if(!result.value(field,false)) return 60;
    const auto firstId=mode==12?2:1;const auto lastId=mode==14?7:5;
    const auto requests=server.requests();
    if(requests.size()!=2 || requests[0].at("id")!=firstId || requests[1].at("id")!=lastId ||
       result.at("cancelled_response").at("error").at("message")!="RPC_CONNECTION_CLOSED") return 64;
    if(mode==14 && (!result.at("both_published").get<bool>() || result.at("drain_injections").get<unsigned>()<1 ||
       result.at("second_success")!=false || result.at("second_response").at("error").at("message")!="RPC_CONNECTION_CLOSED")) return 65;
    if(result.at("first_id")!=firstId || result.at("first_response").at("result").at("token")!=9000+firstId ||
      (mode==12 && result.at("first_metadata")!=55)) return 61;
    if(result.at("cancelled_success")!=false || !result.at("cancelled_response").contains("error") ||
      result.at("reconnect_response").at("id")!=lastId || result.at("reconnect_response").at("result").at("token")!=9000+lastId ||
      result.at("stop_after_release_ms").get<int64_t>()>2000 || result.at("pending_after_reset")!=0 ||
      result.at("pending")!=0 || result.at("pending_after_stop")!=0) return 62;
    return 0;
  }
  const auto result=CometTesting::syncRPCPeerProbe(server.port(),mode);
  const auto requests=server.requests();
  std::cerr<<"peer_mode="<<mode<<" result="<<result.dump()<<" requests="<<requests.dump()<<'\n';
  if(!result.at("connected").get<bool>() || result.at("pending")!=0 || result.at("pending_after_stop")!=0) return 30;
  if(mode==10) {
    if(requests.size()!=8 || result.at("concurrent").size()!=8) return 43;
    std::set<uint64_t> ids;
    for(const auto& call:result.at("concurrent")) {
      if(!call.at("success").get<bool>()) return 44;
      const auto& response=call.at("response");const auto id=response.at("id").get<uint64_t>();
      if(!ids.insert(id).second || id%2!=1 || response.at("result").at("token")!=9000+id ||
         response.at("result").at("echo_method")!=call.at("method")) return 45;
    }
    return ids==std::set<uint64_t>{1,3,5,7,9,11,13,15}?0:46;
  }
  const bool success=result.at("success").get<bool>();
  if(mode<=1 || mode==3) {
    if(!success || result.at("response").at("id")!=1 || result.at("response").at("result").at("token")!=9001 ||
       result.at("elapsed_ms").get<int64_t>()>2000) return 31;
  } else if(success || !result.at("response").contains("error")) return 32;
  if(mode==0 && (!result.at("barrier_observed").get<bool>() || result.at("observations").empty() ||
      result.at("observations").front()!=json::array({1,true}))) return 33;
  if(mode==2 && (result.at("response").at("error").at("code")!=-32075 || result.at("response").at("id")!=1)) return 34;
  if(mode<=3 && (result.at("async_id")!=2 || result.at("async_received")!=2 || result.at("async_data")!=99 ||
      result.at("async_response").at("id")!=2 || result.at("async_response").at("result").at("token")!=9002)) return 35;
  if(mode==3) {
    const auto& seen=result.at("observations");
    if(seen.size()<2 || seen[0]!=json::array({1,true}) || seen[1]!=json::array({1,false})) return 36;
  }
  if(mode==4 && (!result.at("reconnected").get<bool>() || !result.at("reconnect_success").get<bool>() ||
      result.at("reconnect_response").at("id")!=3 || result.at("reconnect_response").at("result").at("token")!=9003 ||
      result.at("pending_reconnect")!=0 || requests.size()!=2)) return 37;
  if(mode==5 && (result.at("elapsed_ms").get<int64_t>()<9000 || result.at("elapsed_ms").get<int64_t>()>13000)) return 38;
  if(mode==6 && (!result.at("published").get<bool>() || result.at("stop_ms").get<int64_t>()>2000)) return 39;
  if(mode==7 && !requests.empty()) return 40;
  if(mode==8 && !result.at("write_fault").get<bool>()) return 41;
  for(const auto& request:requests) {
    if(request.at("jsonrpc")!="2.0" || !request.at("params").is_object() || request.at("id")==0) return 42;
  }
  return 0;
}
int pinned(const std::string& path) {
  const auto originalChildren=children();const auto originalThreads=threadCount();
  const auto root=(std::filesystem::path(path).parent_path()/"node").string();std::filesystem::create_directories(root);
  const int p2p=freePort(),rpc=freePort();if(p2p==rpc) return 10;
  const auto options=SDKTestSuite::getOptionsForTest(root,true,"",p2p,rpc,0,1,{},0,0,"250ms","250ms");
  const json overrides={{"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}};
  struct BlockListener:CometListener {
    std::atomic<uint64_t> height{0},received{0};std::mutex mutex;json async;
    void incomingBlock(std::unique_ptr<CometBlock> block,Bytes& hash,std::vector<CometExecTxResult>& results,
      std::vector<CometValidatorUpdate>& updates) override {height=block->height;hash.clear();results.resize(block->txs.size());updates.clear();}
    void getCurrentState(uint64_t& out,Bytes& hash,std::string& version,uint64_t& appVersion) override {
      out=height;hash.clear();version="0.38.19";appVersion=0;
    }
    void getBlockResult(uint64_t id,bool success,const json& response,uint64_t requestedHeight) override {
      std::lock_guard lock(mutex);async=response;
      if(!success || requestedHeight!=1) async["unexpected_callback"]=true;received=id;
    }
  } listener;
  json trace;
  {
    CometTesting::beginSyncTraceForTest();Comet comet(&listener,"sync-pinned",options,overrides);
    comet.setPauseState(CometState::RUNNING);if(!comet.start()) return 50;
    const auto error=comet.waitPauseState(20000);if(!error.empty()) {std::cerr<<error<<'\n';return 51;}
    comet.setPauseState();if(!waitUntil([&] {return listener.height>=1;},5000ms)) return 52;
    json health,header,block;
    if(!comet.rpcSyncCall("health",json::object(),health) || !comet.rpcSyncCall("header",{{"height","1"}},header) ||
       !comet.rpcSyncCall("block",{{"height","1"}},block)) return 53;
    const auto ticket=comet.getBlock(1);
    if(!ticket || !waitUntil([&] {return listener.received==ticket;},2500ms)) return 54;
    {std::lock_guard lock(listener.mutex);if(listener.async.contains("unexpected_callback") || listener.async.at("id")!=ticket) return 55;}
    if(health.at("id")!=5 || header.at("id")!=7 || block.at("id")!=9 || ticket!=10 ||
       block.at("result").at("block").at("header").at("height")!="1") return 56;
    comet.stop();trace=CometTesting::endSyncTraceForTest();
  }
  std::cerr<<"pinned_rpc_trace="<<trace.dump()<<'\n';
  const std::vector<std::string> methods{"header","health","health","header","block","block"};
  const std::vector<uint64_t> ids{1,3,5,7,9,10};
  if(trace.size()!=methods.size()) return 57;
  for(size_t i=0;i<methods.size();++i) if(trace[i].at("method")!=methods[i] || trace[i].at("id")!=ids[i]) return 58;
  return waitUntil([&] {return children()==originalChildren && threadCount()<=originalThreads;},2000ms) &&
    refused(root+"/comet/abci.sock")?0:59;
}
int scenario(const std::string& path,int number) {return number==9?pinned(path):localPeer(unsigned(number));}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-sync-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_SYNC_PATH="+path); values.push_back("BDK_SYNC_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.comet-sync-worker]"),nullptr};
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
  std::filesystem::create_directories("comet_sync-child-evidence");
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
    keepFiles(keepFiles,entry.path(),std::filesystem::path("comet_sync-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("Immediate valid websocket reply resolves its prepublished promise", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(0); }
TEST_CASE("Delayed valid websocket reply retains odd ID and even async routing", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(1); }
TEST_CASE("Websocket RPC error resolves and removes one promise", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(2); }
TEST_CASE("Duplicate websocket reply resolves a promise only once", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(3); }
TEST_CASE("Websocket disconnect cleans promises across same-client reconnect", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(4); }
TEST_CASE("Websocket timeout removes its promise after ten seconds", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(5); }
TEST_CASE("Stopping a pending synchronous call is bounded and cleans its promise", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(6); }
TEST_CASE("Websocket post allocation failure leaves no promise", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(7); }
TEST_CASE("Actual websocket write failure leaves no promise", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(8); }
TEST_CASE("Pinned Comet startup health header and block IDs keep sync async routing", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(9); }
TEST_CASE("Concurrent synchronous requests resolve reverse wire responses independently", "[regression][comet-sync-rpc-promise-behavioral]") { TCometSync::bounded(10); }
TEST_CASE("Comet sync peer child executes with sanitizer shutdown", "[.comet-sync-worker]") {
  const char* path=std::getenv("BDK_SYNC_PATH");const char* which=std::getenv("BDK_SYNC_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(which!=nullptr);
  const int result=TCometSync::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n';REQUIRE(result==0);
}

TEST_CASE("Successful sync read rearm overlaps reset and serialized reconnect", "[regression][rpc-reset-rearm]") {TCometSync::bounded(11);}
TEST_CASE("Successful async read rearm overlaps reset and serialized reconnect", "[regression][rpc-reset-rearm]") {TCometSync::bounded(12);}

TEST_CASE("Websocket stream outlives every pending asynchronous read", "[regression][rpc-stream-lifetime]") {TCometSync::bounded(13);}
TEST_CASE("Throwing stopped writer cannot cross into a reconnected websocket", "[regression][rpc-drain-failure]") {TCometSync::bounded(14);}
