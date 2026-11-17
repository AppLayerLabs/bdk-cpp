// Real local sockets, bounded fresh-process lifetime tests. The test-only
// member accessors observe ownership/buffers on the original class definition.
#include "libs/catch2/catch_amalgamated.hpp"
#include "net/abci/abcihandler.h"
#include "net/abci/abcinetserver.h"
#include "net/abci/abcinetsession.h"
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/resource.h>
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

#include "core/comet.h"
#include "utils/options.h"
#include "../sdktestsuite.hpp"
#include <set>
#include <iterator>
namespace CometTesting {json activeAbciPeersForTest(Comet&,int,int=-1);}
namespace TIsolation {
using namespace std::chrono_literals;
namespace abci = tendermint::abci;
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) { return Pointer; }
};
struct Sessions { using Member = std::vector<std::shared_ptr<ABCINetSession>> ABCINetServer::*; friend Member inspect(Sessions); };
struct Mutex { using Member = std::mutex ABCINetServer::*; friend Member inspect(Mutex); };
struct Destroyed { using Member = std::atomic<int> ABCINetServer::*; friend Member inspect(Destroyed); };
struct Buffer { using Member = std::vector<uint8_t> ABCINetSession::*; friend Member inspect(Buffer); };
struct Socket { using Member = boost::asio::local::stream_protocol::socket ABCINetSession::*; friend Member inspect(Socket); };
struct Strand { using Member = boost::asio::strand<boost::asio::any_io_executor> ABCINetSession::*; friend Member inspect(Strand); };
template struct Inspect<Socket, &ABCINetSession::socket_>;
template struct Inspect<Sessions, &ABCINetServer::sessions_>;
template struct Inspect<Mutex, &ABCINetServer::sessionsMutex_>;
template struct Inspect<Destroyed, &ABCINetServer::sessionDestroyed_>;
template struct Inspect<Buffer, &ABCINetSession::databuf_>;
template struct Inspect<Strand, &ABCINetSession::strand_>;

struct Handler final : ABCIHandler {
  std::atomic<int> echoes{0},flushes{0},appFailure{0};
  std::atomic<size_t> proposalBytes{0};
  void echo(const abci::RequestEcho& request, abci::ResponseEcho* response) override {
    ++echoes;
    if(request.message()=="throw-app" && appFailure==1) throw std::runtime_error("secondary application failure");
    if(request.message()=="throw-app" && appFailure==2) throw 102;
  }
  void flush(const abci::RequestFlush&, abci::ResponseFlush*) override {++flushes;}
  void info(const abci::RequestInfo&, abci::ResponseInfo*) override {}
  void init_chain(const abci::RequestInitChain&, abci::ResponseInitChain*) override {}
  void prepare_proposal(const abci::RequestPrepareProposal&, abci::ResponsePrepareProposal*) override {}
  void process_proposal(const abci::RequestProcessProposal& request, abci::ResponseProcessProposal* response) override {
    size_t total=0; for(const auto& tx:request.txs()) total+=tx.size(); proposalBytes=total;
    response->set_status(abci::ResponseProcessProposal::ACCEPT);
  }
  void check_tx(const abci::RequestCheckTx&, abci::ResponseCheckTx*) override {}
  void finalize_block(const abci::RequestFinalizeBlock&, abci::ResponseFinalizeBlock*) override {}
  void query(const abci::RequestQuery&, abci::ResponseQuery*) override {}
  void commit(const abci::RequestCommit&, abci::ResponseCommit*) override {}
  void list_snapshots(const abci::RequestListSnapshots&, abci::ResponseListSnapshots*) override {}
  void offer_snapshot(const abci::RequestOfferSnapshot&, abci::ResponseOfferSnapshot*) override {}
  void load_snapshot_chunk(const abci::RequestLoadSnapshotChunk&, abci::ResponseLoadSnapshotChunk*) override {}
  void apply_snapshot_chunk(const abci::RequestApplySnapshotChunk&, abci::ResponseApplySnapshotChunk*) override {}
  void extend_vote(const abci::RequestExtendVote&, abci::ResponseExtendVote*) override {}
  void verify_vote_extension(const abci::RequestVerifyVoteExtension&, abci::ResponseVerifyVoteExtension*) override {}
};
struct Peer {
  int fd = -1;
  explicit Peer(const std::string& path) {
    fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) throw std::runtime_error("path");
    std::memcpy(address.sun_path, path.c_str(), path.size()+1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) throw std::runtime_error("connect");
  }
  ~Peer() { close(); }
  void close() { if (fd >= 0) { ::close(fd); fd = -1; } }
};
bool waitUntil(auto predicate, std::chrono::milliseconds timeout = 1500ms) {
  const auto deadline = std::chrono::steady_clock::now()+timeout;
  do { if (predicate()) return true; std::this_thread::sleep_for(1ms); }
  while (std::chrono::steady_clock::now() < deadline);
  return predicate();
}
bool ready(int fd) { pollfd p{fd,POLLIN,0}; return ::poll(&p,1,1500)>0; }
bool writeAll(int fd, const std::string& bytes) {
  size_t offset=0;
  while (offset<bytes.size()) {
    const ssize_t n=::send(fd,bytes.data()+offset,bytes.size()-offset,MSG_NOSIGNAL);
    if (n<=0) return false;
    offset+=size_t(n);
  }
  return true;
}
std::string varint(uint64_t value) {
  std::string bytes;
  do { const auto b=uint8_t(value&127); value>>=7; bytes.push_back(char(b|(value?128:0))); } while(value);
  return bytes;
}
bool sendEcho(Peer& peer, const std::string& message) {
  abci::Request request; request.mutable_echo()->set_message(message);
  const auto bytes=request.SerializeAsString();
  return writeAll(peer.fd,varint(bytes.size())+bytes);
}
bool readExact(int fd, char* data, size_t size) {
  while (size) {
    if (!ready(fd)) return false;
    const ssize_t n=::recv(fd,data,size,0);
    if (n<=0) return false;
    data+=n; size-=size_t(n);
  }
  return true;
}
bool readEcho(Peer& peer, const std::string& expected) {
  uint64_t size=0;
  for (int shift=0;shift<35;shift+=7) {
    char byte=0; if (!readExact(peer.fd,&byte,1)) return false;
    size|=uint64_t(uint8_t(byte)&127)<<shift;
    if (!(uint8_t(byte)&128)) {
      if (!size || size>4*1024*1024) return false;
      std::string payload(size,'\0'); abci::Response response;
      return readExact(peer.fd,payload.data(),payload.size()) && response.ParseFromString(payload) &&
        response.has_echo() && response.echo().message()==expected;
    }
  }
  return false;
}
bool eof(Peer& peer) { char b; return ready(peer.fd) && ::recv(peer.fd,&b,1,0)==0; }
struct Fixture {
  Handler handler;
  std::shared_ptr<ABCINetServer> server;
  explicit Fixture(const std::string& path): server(std::make_shared<ABCINetServer>(&handler,path)) {
    if (!server->start()) throw std::runtime_error("server start");
  }
  ~Fixture() {
    server->stop();
  }
  std::vector<std::shared_ptr<ABCINetSession>> sessions() {
    std::lock_guard lock((*server).*inspect(Mutex{}));
    return (*server).*inspect(Sessions{});
  }
  size_t count() { return sessions().size(); }
  int destroyed() { return ((*server).*inspect(Destroyed{})).load(); }
  // Capacity is read on the session strand; no unsynchronized container reads.
  size_t retainedBytes() {
    size_t total=0;
    for (auto session:sessions()) {
      auto answer=std::make_shared<std::promise<size_t>>(); auto result=answer->get_future();
      boost::asio::post((*session).*inspect(Strand{}),[session,answer] {
        answer->set_value(((*session).*inspect(Buffer{})).capacity());
      });
      if (result.wait_for(2s)!=std::future_status::ready) throw std::runtime_error("buffer snapshot timeout");
      total+=result.get();
    }
    return total;
  }
  std::weak_ptr<ABCINetSession> onlyNew(const std::weak_ptr<ABCINetSession>& healthy={}) {
    auto keep=healthy.lock();
    if (!waitUntil([&] { return count()>(keep?1u:0u); })) throw std::runtime_error("accept timeout");
    for (auto session:sessions()) if (session!=keep) return session;
    throw std::runtime_error("session missing");
  }
};


struct SocketIdentity { pid_t pid; uid_t uid; gid_t gid; };
SocketIdentity credentials(std::shared_ptr<ABCINetSession> session) {
  auto answer=std::make_shared<std::promise<SocketIdentity>>(); auto result=answer->get_future();
  boost::asio::post((*session).*inspect(Strand{}),[session,answer] {
    ucred value{}; socklen_t size=sizeof(value);
    if(::getsockopt(((*session).*inspect(Socket{})).native_handle(),SOL_SOCKET,SO_PEERCRED,&value,&size))
      answer->set_exception(std::make_exception_ptr(std::runtime_error("SO_PEERCRED")));
    else answer->set_value({value.pid,value.uid,value.gid});
  });
  if(result.wait_for(2s)!=std::future_status::ready) throw std::runtime_error("credential timeout");
  return result.get();
}
bool response(Peer& peer,abci::Response& parsed) {
  uint64_t size=0;
  for(int shift=0;shift<35;shift+=7) {
    char b=0; if(!readExact(peer.fd,&b,1)) return false;
    size|=uint64_t(uint8_t(b)&127)<<shift;
    if(!(uint8_t(b)&128)) {
      if(!size || size>4096) return false;
      std::string bytes(size,'\0'); return readExact(peer.fd,bytes.data(),bytes.size()) && parsed.ParseFromString(bytes);
    }
  }
  return false;
}

std::string attack(unsigned mode) {
  if(mode==1) return {};
  if(mode==2) return varint(1024)+"partial";
  if(mode==3) return std::string(10,char(0x80));
  if(mode==4) return std::string(1,'\0');
  if(mode==5) return varint(268435457);
  if(mode==6) return std::string("\1\xff",2);
  abci::Request request;request.mutable_flush();const auto flush=request.SerializeAsString();
  if(mode==7) return std::string("\2\x78\0",3)+varint(flush.size())+flush;
  if(mode==8) {if(flush.size()!=2) throw std::runtime_error("flush wire control");
    return std::string(1,char(0x82))+std::string(8,char(0x80))+std::string(1,char(0x02))+flush;}
  request.Clear();request.mutable_echo()->set_message("throw-app");const auto body=request.SerializeAsString();
  return varint(body.size())+body;
}
struct ChildPeer {
  pid_t pid=-1;int triggerFd=-1,readyFd=-1;bool reaped=false;int status=0;
  ChildPeer(const std::string& path,unsigned mode,int inheritedHealthy=-1) {
    const auto bad=attack(mode);std::string expected;
    if(mode==7) {abci::Response response;response.mutable_exception()->set_error("Unknown request type");
      const auto body=response.SerializeAsString();expected=varint(body.size())+body;}
    if(expected.size()>128) throw std::runtime_error("exception response size");
    int gate[2],connected[2];if(::pipe(gate) || ::pipe(connected)) throw std::runtime_error("pipe");
    sockaddr_un address{};address.sun_family=AF_UNIX;
    if(path.size()>=sizeof(address.sun_path)) throw std::runtime_error("path");
    std::memcpy(address.sun_path,path.c_str(),path.size()+1);
    pid=::fork();
    if(pid==0) {
      // Asio threads exist in the parent. Only raw async-signal-safe syscalls
      // and reads of precomputed storage occur before _exit in this child.
      ::close(gate[1]);::close(connected[0]);if(inheritedHealthy>=0) ::close(inheritedHealthy);
      const int fd=::socket(AF_UNIX,SOCK_STREAM,0);
      if(fd<0 || ::connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))) ::_exit(80);
      const char ok='Y';if(::write(connected[1],&ok,1)!=1) ::_exit(81);
      char go=0;if(::read(gate[0],&go,1)!=1) ::_exit(82);
      size_t sent=0;
      while(sent<bad.size()) {const auto n=::send(fd,bad.data()+sent,bad.size()-sent,MSG_NOSIGNAL);
        if(n<0 && errno==EINTR) continue;if(n<=0) ::_exit(83);sent+=size_t(n);}
      ::shutdown(fd,SHUT_WR);
      char received[128];size_t size=0;
      while(size<expected.size()) {pollfd p{fd,POLLIN,0};if(::poll(&p,1,3000)<=0) ::_exit(84);
        const auto n=::recv(fd,received+size,expected.size()-size,0);if(n<=0) ::_exit(85);size+=size_t(n);}
      for(size_t i=0;i<expected.size();++i) if(received[i]!=expected[i]) ::_exit(86);
      pollfd p{fd,POLLIN,0};if(::poll(&p,1,3000)<=0) ::_exit(87);
      char byte=0;const auto n=::recv(fd,&byte,1,0);
      if(n!=0 && !(n<0 && errno==ECONNRESET)) ::_exit(88);
      ::close(fd);::_exit(0);
    }
    ::close(gate[0]);::close(connected[1]);triggerFd=gate[1];readyFd=connected[0];
    if(pid<0) throw std::runtime_error("fork");
  }
  ~ChildPeer() {
    if(triggerFd>=0) ::close(triggerFd);if(readyFd>=0) ::close(readyFd);
    if(pid>0 && !reaped) {::kill(pid,SIGKILL);while(::waitpid(pid,&status,0)<0 && errno==EINTR) {}}
  }
  bool connected() {char b=0;return ready(readyFd) && ::read(readyFd,&b,1)==1 && b=='Y';}
  bool trigger() {const char go='Y';const bool ok=::write(triggerFd,&go,1)==1;::close(triggerFd);triggerFd=-1;return ok;}
  bool join() {pid_t got;do {got=::waitpid(pid,&status,0);} while(got<0 && errno==EINTR);
    reaped=got==pid;return reaped && WIFEXITED(status) && WEXITSTATUS(status)==0;}
};
std::set<int> children() {
  std::set<int> result;
  for(const auto& entry:std::filesystem::directory_iterator("/proc/self/task")) {
    std::ifstream in(entry.path()/"children");int pid;while(in>>pid) result.insert(pid);
  }
  return result;
}
size_t threadCount() {return size_t(std::distance(std::filesystem::directory_iterator("/proc/self/task"),{}));}
int freePort() {boost::asio::io_context io;boost::asio::ip::tcp::acceptor a(io,{boost::asio::ip::address_v4::loopback(),0});return a.local_endpoint().port();}
bool goneOrZombie(int pid) {
  const auto path="/proc/"+std::to_string(pid)+"/status";std::ifstream in(path);
  if(!in) return !std::filesystem::exists(path);
  std::string row;while(std::getline(in,row)) if(row.starts_with("State:")) return row.find('Z')!=std::string::npos;
  return false;
}
int local(const std::string& path,unsigned mode) {
  Fixture f(path);f.handler.appFailure=mode==9?1:mode==10?2:0;
  Peer healthy(path);if(!sendEcho(healthy,"before") || !readEcho(healthy,"before")) return 10;
  auto alive=f.onlyNew();const auto own=credentials(alive.lock());
  ChildPeer child(path,mode,healthy.fd);if(!child.connected()) return 11;
  auto malicious=f.onlyNew(alive);const auto identity=credentials(malicious.lock());
  if(identity.pid!=child.pid || identity.uid!=own.uid || identity.pid==own.pid) return 12;
  if(!child.trigger()) return 13;
  bool ordered=true;
  for(int i=0;i<5;++i) {const auto text="held-"+std::to_string(i);ordered &= sendEcho(healthy,text) && readEcho(healthy,text);}
  const bool closed=child.join(),retired=waitUntil([&] {return malicious.expired() && f.count()==1;});
  const bool expectedRunning=mode<9;
  std::cerr<<"secondary mode="<<mode<<" healthy_pid="<<own.pid<<" pid="<<identity.pid<<" uid="<<identity.uid
    <<" child_status="<<child.status<<" closed="<<closed<<" retired="<<retired<<" ordered="<<ordered
    <<" running="<<f.server->running()<<" expected_running="<<expectedRunning<<" flushes="<<f.handler.flushes<<'\n';
  return closed && retired && ordered && !alive.expired() && f.server->running()==expectedRunning && f.handler.flushes==0?0:14;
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

int live(const std::string& path,bool disconnect,bool storm=false,unsigned cutIndex=0) {
  const auto originalChildren=children();const auto originalThreads=threadCount();
  const std::string root=(std::filesystem::path(path).parent_path()/"node").string();std::filesystem::create_directories(root);
  const int p2p=freePort(),rpc=freePort();if(p2p==rpc) return 30;
  const auto options=SDKTestSuite::getOptionsForTest(root,false,"",p2p,rpc,0,1,{},0,0,"250ms","250ms");
  const json overrides={{"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}};
  Listener listener;bool result=false;
  {
    Comet comet(&listener,"peer-isolation",options,overrides);
    struct Resume {Comet& comet;~Resume() {comet.setPauseState();}} resume{comet};
    comet.setPauseState(CometState::RUNNING);if(!comet.start() || !comet.waitPauseState(20000).empty()) return 31;
    const auto peers=CometTesting::activeAbciPeersForTest(comet,-1);
    if(peers.at("peers").empty() || !peers.at("running_after").get<bool>()) return 32;
    const int goPid=peers.at("peers").front().at("pid").get<int>();
    if(goPid==::getpid() || !children().contains(goPid) || originalChildren.contains(goPid)) return 33;
    for(const auto& peer:peers.at("peers")) if(peer.at("pid")!=goPid || peer.at("uid")!=::geteuid()) return 34;
    if(disconnect) {
      if(peers.at("peers").size()<=cutIndex) return 38;
      const int cutFd=peers.at("peers").at(cutIndex).at("fd").get<int>();
      const auto cut=CometTesting::activeAbciPeersForTest(comet,goPid,cutFd);
      const bool selfExit=cut.at("cut").get<bool>() && waitUntil([&] {return goneOrZombie(goPid);},8000ms);
      const bool stillPaused=comet.getState()==CometState::RUNNING && comet.getPauseState()==CometState::RUNNING;
      std::cerr<<"real_go_channel pid="<<goPid<<" peers="<<peers.dump()<<" cut="<<cut.dump()
        <<" cut_index="<<cutIndex<<" selected_fd="<<cutFd<<" self_exit_before_driver_cleanup="<<selfExit<<" driver_paused="<<stillPaused<<'\n';
      comet.setPauseState();
      const bool terminal=waitUntil([&] {return comet.getState()==CometState::TERMINATED;},15000ms);
      result=selfExit && stillPaused && terminal && !comet.getStatus() && comet.getErrorCode()!=CometError::NONE;
    } else {
      const unsigned first=storm?1:6,last=storm?8:6;
      std::vector<std::unique_ptr<ChildPeer>> hostile;json accepted=json::array();
      for(unsigned mode=first;mode<=last;++mode) {
        auto child=std::make_unique<ChildPeer>(root+"/comet/abci.sock",mode);if(!child->connected()) return 35;
        json withSecondary;
        // Client connect completion does not synchronize Asio's accept callback.
        const bool found=waitUntil([&] {
          withSecondary=CometTesting::activeAbciPeersForTest(comet,-1);
          for(const auto& peer:withSecondary.at("peers"))
            if(peer.value("pid",-1)==child->pid && peer.value("uid",unsigned(-1))==::geteuid()) return true;
          return false;
        });
        if(!found) {std::cerr<<"accept_identity_timeout pid="<<child->pid<<" observed="<<withSecondary.dump()<<'\n';return 36;}
        accepted.push_back({{"mode",mode},{"secondary_pid",child->pid},{"observed",withSecondary}});
        hostile.push_back(std::move(child));
      }
      // Every secondary is accepted/gated while the worker owner is stable.
      // Resume before each attack so actual supervisor/RPC progress is exercised.
      comet.setPauseState();json faults=json::array();bool healthy=true;
      for(size_t i=0;i<hostile.size();++i) {
        auto& child=*hostile[i];const auto before=listener.finalizes.load();
        if(!child.trigger()) {std::cerr<<"trigger_failed pid="<<child.pid<<'\n';return 39;}
        const bool closed=child.join();const auto ticket=comet.rpcAsyncCall("health",json::object());
        const bool progress=ticket && waitUntil([&] {return listener.healthyRPC(ticket) && listener.finalizes>=before+2;},5000ms);
        healthy &= closed && progress && comet.getStatus() && comet.getState()==CometState::RUNNING && !goneOrZombie(goPid);
        faults.push_back({{"mode",first+unsigned(i)},{"secondary_pid",child.pid},{"closed",closed},
          {"rpc_ticket",ticket},{"rpc_healthy",listener.healthyRPC(ticket)},{"before",before},
          {"finalized",listener.finalizes.load()},{"progress",progress},{"state",int(comet.getState())}});
      }
      result=healthy;
      std::cerr<<"malformed_live pid="<<goPid<<" accepted="<<accepted.dump()<<" faults="<<faults.dump()
        <<" healthy="<<healthy<<" state="<<int(comet.getState())<<" status="<<comet.getStatus()<<'\n';
    }
    comet.setPauseState();comet.stop();
  }
  const bool drained=waitUntil([&] {return children()==originalChildren && threadCount()<=originalThreads;},3000ms);
  std::cerr<<"driver_result="<<result<<" drained="<<drained<<" threads="<<threadCount()<<'\n';return result && drained?0:37;
}
int scenario(const std::string& path,int mode) {return mode<=10?local(path,mode):live(path,mode>=12 && mode<=15,mode==16,mode>=13 && mode<=15?unsigned(mode-12):0);}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-isolation-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_ISOLATION_PATH="+path); values.push_back("BDK_ISOLATION_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.abci-isolation-worker]"),nullptr};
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
  std::filesystem::create_directories("peer_isolation-child-evidence");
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
    keepFiles(keepFiles,entry.path(),std::filesystem::path("peer_isolation-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("Secondary EOF leaves a held healthy ABCI peer running", "[regression][abci-secondary-isolation]") {TIsolation::bounded(1);}
TEST_CASE("Secondary truncated body leaves ordered ABCI replies intact", "[regression][abci-secondary-isolation]") {TIsolation::bounded(2);}
TEST_CASE("Secondary overlong varint closes only its session", "[regression][abci-secondary-isolation]") {TIsolation::bounded(3);}
TEST_CASE("Secondary zero length closes only its session", "[regression][abci-secondary-isolation]") {TIsolation::bounded(4);}
TEST_CASE("Secondary oversized declaration preserves owner frame policy", "[regression][abci-secondary-isolation]") {TIsolation::bounded(5);}
TEST_CASE("Secondary malformed protobuf cannot latch global failure", "[regression][abci-secondary-isolation]") {TIsolation::bounded(6);}
TEST_CASE("Secondary unknown request drains only exception and discards Flush", "[regression][abci-secondary-isolation]") {TIsolation::bounded(7);}
TEST_CASE("Secondary overflowing varint cannot alias an accepted short frame", "[regression][abci-secondary-isolation]") {TIsolation::bounded(8);}
TEST_CASE("Standard application callback failure still latches global failure", "[regression][abci-secondary-isolation]") {TIsolation::bounded(9);}
TEST_CASE("Nonstandard application callback failure still latches global failure", "[regression][abci-secondary-isolation]") {TIsolation::bounded(10);}
TEST_CASE("Malformed distinct process leaves real Comet consensus and RPC healthy", "[regression][abci-secondary-isolation]") {TIsolation::bounded(11);}
TEST_CASE("Real Go ABCI channel loss exits child before driver cleanup", "[regression][abci-secondary-isolation]") {TIsolation::bounded(12);}
TEST_CASE("Real Go second observed ABCI channel loss remains fatal", "[regression][abci-secondary-isolation][abci-secondary-edge]") {TIsolation::bounded(13);}
TEST_CASE("Real Go third observed ABCI channel loss remains fatal", "[regression][abci-secondary-isolation][abci-secondary-edge]") {TIsolation::bounded(14);}
TEST_CASE("Real Go fourth observed ABCI channel loss remains fatal", "[regression][abci-secondary-isolation][abci-secondary-edge]") {TIsolation::bounded(15);}
TEST_CASE("Eight accepted gated peers preserve per-fault real Go health and consensus", "[regression][abci-secondary-isolation][abci-secondary-edge]") {TIsolation::bounded(16);}
TEST_CASE("ABCI isolation worker exits with sanitizer diagnostics", "[.abci-isolation-worker]") {
  const char* path=std::getenv("BDK_ISOLATION_PATH");const char* which=std::getenv("BDK_ISOLATION_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(which!=nullptr);const int result=TIsolation::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n';REQUIRE(result==0);
}

TEST_CASE("Peer isolation health oracle rejects delivered errors and duplicate callbacks", "[regression][abci-secondary-isolation][comet-health-oracle]") {
  const json valid={{"result",json::object()}};
  TIsolation::Listener good;good.rpcAsyncCallResult(7,true,valid,"health",json::object());
  REQUIRE(good.healthyRPC(7));REQUIRE_FALSE(good.healthyRPC(8));
  good.rpcAsyncCallResult(7,true,valid,"health",json::object());REQUIRE_FALSE(good.healthyRPC(7));
  TIsolation::Listener error;error.rpcAsyncCallResult(7,false,{{"error","delivered RPC error"}},"health",json::object());
  REQUIRE_FALSE(error.healthyRPC(7));
  TIsolation::Listener mixed;mixed.rpcAsyncCallResult(7,true,{{"result",json::object()},{"error","failure"}},"health",json::object());
  REQUIRE_FALSE(mixed.healthyRPC(7));
  TIsolation::Listener wrong;wrong.rpcAsyncCallResult(7,true,valid,"status",json::object());REQUIRE_FALSE(wrong.healthyRPC(7));
  TIsolation::Listener shape;shape.rpcAsyncCallResult(7,true,{{"result",7}},"health",json::object());REQUIRE_FALSE(shape.healthyRPC(7));
}
