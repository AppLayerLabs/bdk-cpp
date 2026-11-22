// Real local sockets, bounded fresh-process lifetime tests. The test-only
// member accessors observe ownership/buffers on the original class definition.
#include "libs/catch2/catch_amalgamated.hpp"
#include "net/abci/abcihandler.h"
#include "net/abci/abcinetserver.h"
#include "net/abci/abcinetsession.h"
#include <sys/socket.h>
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
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace TAbciRetirement {
using namespace std::chrono_literals;
namespace abci = tendermint::abci;
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) { return Pointer; }
};
struct Sessions { using Member = std::vector<std::shared_ptr<ABCINetSession>> ABCINetServer::*; friend Member inspect(Sessions); };
struct Mutex { using Member = std::mutex ABCINetServer::*; friend Member inspect(Mutex); };
struct Destroyed { using Member = std::atomic<int> ABCINetServer::*; friend Member inspect(Destroyed); };
struct Buffer { using Member = std::vector<uint8_t> ABCINetSession::*; friend Member inspect(Buffer); };
struct Strand { using Member = boost::asio::strand<boost::asio::any_io_executor> ABCINetSession::*; friend Member inspect(Strand); };
template struct Inspect<Sessions, &ABCINetServer::sessions_>;
template struct Inspect<Mutex, &ABCINetServer::sessionsMutex_>;
template struct Inspect<Destroyed, &ABCINetServer::sessionDestroyed_>;
template struct Inspect<Buffer, &ABCINetSession::databuf_>;
template struct Inspect<Strand, &ABCINetSession::strand_>;

struct Handler final : ABCIHandler {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false, release = false;
  std::atomic<int> mode{0}; // 1 blocked Echo, 2 throws, 3 large response.
  std::atomic<int> echoes{0};
  void echo(const abci::RequestEcho&, abci::ResponseEcho* response) override {
    ++echoes;
    if (mode == 1) {
      std::unique_lock lock(mutex); entered = true; cv.notify_all();
      cv.wait(lock, [&] { return release; });
    }
    if (mode == 2) throw std::runtime_error("retirement failure");
    if (mode == 3) response->set_message(std::string(2 * 1024 * 1024, 'r'));
  }
  void flush(const abci::RequestFlush&, abci::ResponseFlush*) override {}
  void info(const abci::RequestInfo&, abci::ResponseInfo*) override {}
  void init_chain(const abci::RequestInitChain&, abci::ResponseInitChain*) override {}
  void prepare_proposal(const abci::RequestPrepareProposal&, abci::ResponsePrepareProposal*) override {}
  void process_proposal(const abci::RequestProcessProposal&, abci::ResponseProcessProposal*) override {}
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
using Clock = std::chrono::steady_clock;
using Deadline = std::optional<Clock::time_point>;

bool ready(int fd, Deadline deadline = {}) {
  const auto timeout = deadline ? std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now()) : 1500ms;
  if (timeout <= 0ms) return false;
  pollfd descriptor{fd, POLLIN, 0};
  return ::poll(&descriptor, 1, static_cast<int>(timeout.count())) > 0
    && (!deadline || Clock::now() < *deadline);
}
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
bool readExact(int fd, char* data, size_t size, Deadline deadline) {
  while (size) {
    if (!ready(fd, deadline)) return false;
    const ssize_t n=::recv(fd,data,size,deadline ? MSG_DONTWAIT : 0);
    if (n<=0) return false;
    data+=n; size-=size_t(n);
  }
  return true;
}
bool readEcho(Peer& peer, const std::string& expected, Deadline deadline = {}) {
  uint64_t size=0;
  for (int shift=0;shift<35;shift+=7) {
    char byte=0; if (!readExact(peer.fd,&byte,1,deadline)) return false;
    size|=uint64_t(uint8_t(byte)&127)<<shift;
    if (!(uint8_t(byte)&128)) {
      if (!size || size>4*1024*1024) return false;
      std::string payload(size,'\0'); abci::Response response;
      return readExact(peer.fd,payload.data(),payload.size(),deadline) && response.ParseFromString(payload) &&
        response.has_echo() && response.echo().message()==expected;
    }
  }
  return false;
}
bool eof(Peer& peer) { char b; return ready(peer.fd) && ::recv(peer.fd,&b,1,0)==0; }
bool eofNow(Peer& peer) {
  char byte;
  return ::recv(peer.fd, &byte, 1, MSG_DONTWAIT | MSG_PEEK) == 0;
}
struct Fixture {
  Handler handler;
  std::shared_ptr<ABCINetServer> server;
  explicit Fixture(const std::string& path): server(std::make_shared<ABCINetServer>(&handler,path)) {
    if (!server->start()) throw std::runtime_error("server start");
  }
  ~Fixture() {
    { std::lock_guard lock(handler.mutex); handler.release=true; } handler.cv.notify_all();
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

int scenario(const std::string& path,int number) {
  Fixture f(path);
  if (number==1 || number==2) {
    Peer healthy(path); if (!sendEcho(healthy,"persistent") || !readEcho(healthy,"persistent")) return 10;
    auto alive=f.onlyNew(); const size_t initial=f.retainedBytes();
    bool allExpired=true;
    // Both small churn and repeated 256 KiB buffers; lifetime, not RSS, is the
    // deterministic memory oracle (allocator caches may keep freed RSS pages).
    for(int i=0;i<32;++i) {
      Peer peer(path); auto weak=f.onlyNew(alive);
      if (number==2) {
        const std::string message(i%2?256*1024:8,'x');
        if (!sendEcho(peer,message) || !readEcho(peer,message)) return 11;
      }
      peer.close();
      if (i==0) allExpired=waitUntil([&] { return weak.expired(); },250ms);
      else if (!waitUntil([&] { return f.destroyed()>=i+1; },allExpired?1500ms:2ms)) allExpired=false;
      if (!sendEcho(healthy,"still-live") || !readEcho(healthy,"still-live")) return 12;
    }
    const auto count=f.count(), retained=f.retainedBytes();
    std::cerr<<"before-stop accepted=33 retained_sessions="<<count<<" destroyed="<<f.destroyed()
             <<" retained_bytes="<<retained<<" healthy_initial="<<initial<<'\n';
    if (alive.expired()) return 13;
    if (!allExpired || count!=1 || f.destroyed()!=32 || retained>initial+32) return 14;
    healthy.close();
    return waitUntil([&] { return alive.expired() && f.count()==0 && f.destroyed()==33; })?0:15;
  }
  Peer peer(path); auto weak=f.onlyNew();
  if (number>=3 && number<=8) {
    if (number==3) { // truncated payload after a sizable valid declaration
      if (!writeAll(peer.fd,varint(256*1024)+"partial")) return 20;
      ::shutdown(peer.fd,SHUT_WR);
    } else if (number==4) {
      if (!writeAll(peer.fd,std::string("\1\xff",2))) return 21;
    } else if (number==5) {
      if (!writeAll(peer.fd,std::string(10,char(0x80)))) return 22;
    } else if (number==6) {
      if (!writeAll(peer.fd,std::string(1,'\0'))) return 23;
    } else if (number==7) {
      if (!writeAll(peer.fd,varint(1'000'000'001))) return 24;
    } else {
      // Well-formed protobuf with only an unknown field: exception response
      // must drain, then its terminal session must be retired.
      if (!writeAll(peer.fd,std::string("\2\x78\0",3))) return 25;
      uint8_t b=0; if (!ready(peer.fd) || ::recv(peer.fd,&b,1,0)!=1 || b!=24) return 26;
      std::string payload(24,'\0'); abci::Response response;
      if (!readExact(peer.fd,payload.data(),payload.size(),deadline) || !response.ParseFromString(payload) ||
          !response.has_exception() || response.exception().error()!="Unknown request type") return 27;
    }
    const bool closed=eof(peer);
    // A weak pointer can expire before the destructor records completion.
    const bool terminalComplete=waitUntil([&] {
      return weak.expired() && f.count()==0 && f.destroyed()==1;
    },250ms);
    const bool retired=weak.expired() && f.count()==0;
    std::cerr<<"terminal="<<number<<" peer_eof="<<closed<<" retired="<<retired<<" destroyed="<<f.destroyed()<<'\n';
    // Transport/protocol failures stay isolated to their peer; the frame ceilings remain.
    const bool expectedRunning=true;
    return closed && terminalComplete && f.server->running()==expectedRunning?0:28;
  }
  if(number==9) { // failure writing a real response to a nonreading peer
    f.handler.mode=3;
    if(!sendEcho(peer,"large-response") || !ready(peer.fd)) return 30;
    peer.close();
    const bool retired=waitUntil([&] { return weak.expired() && f.count()==0; },500ms);
    return retired && f.destroyed()==1 && f.server->running()?0:31;
  }
  if(number==10) { // throwing application callback must release session too
    f.handler.mode=2;
    if(!sendEcho(peer,"throw")) return 40;
    // The session can retire before the worker publishes the failure latch.
    // Observe all three terminal effects within the original 500 ms bound.
    const bool terminal=waitUntil([&] {
      return weak.expired() && f.count()==0 && eofNow(peer) && !f.server->running();
    },500ms);
    if (!terminal) {
      std::cerr << "throwing terminal: retired=" << (weak.expired() && f.count()==0)
                << " eof=" << eofNow(peer) << " running=" << f.server->running() << '\n';
    }
    return terminal?0:41;
  }
  if(number==11) { // close() races peer EOF repeatedly on the session strand
    auto session=weak.lock(); if(!session) return 50;
    std::thread close([session] { for(int n=0;n<64;++n) session->close(); });
    ::shutdown(peer.fd,SHUT_WR); close.join(); session.reset();
    return waitUntil([&] { return weak.expired() && f.count()==0; }) && eof(peer)?0:51;
  }
  if(number==12 || number==13) {
    f.handler.mode=1; if(!sendEcho(peer,"released-response")) return 60;
    { std::unique_lock lock(f.handler.mutex);
      if(!f.handler.cv.wait_for(lock,1500ms,[&] { return f.handler.entered; })) return 61; }
    std::atomic<bool> stopped{false};
    std::thread stop;
    auto session=weak.lock();
    if(number==12) { session->close(); session->close(); }
    else stop=std::thread([&] { f.server->stop(); stopped=true; });
    if(number==13) waitUntil([&] { return !f.server->running(); });
    std::this_thread::sleep_for(10ms);
    const bool premature=weak.expired() || (number==13 && stopped);
    // One deadline covers receipt of the response and every terminal observation.
    const Deadline deadline = number == 12 ? Deadline(Clock::now() + 1500ms) : std::nullopt;
    { std::lock_guard lock(f.handler.mutex); f.handler.release=true; } f.handler.cv.notify_all();
    const bool response=readEcho(peer,"released-response",deadline);
    if(stop.joinable()) stop.join();
    session.reset();
    if (deadline) {
      if (premature || !response) return 62;
      while (Clock::now() < *deadline) {
        if (eofNow(peer) && weak.expired() && f.count() == 0 && f.destroyed() == 1) {
          return Clock::now() < *deadline ? 0 : 62;
        }
        std::this_thread::sleep_until(std::min(*deadline, Clock::now() + 1ms));
      }
      std::cerr << "explicit retirement deadline: eof=" << eofNow(peer)
                << " expired=" << weak.expired() << " sessions=" << f.count()
                << " destroyed=" << f.destroyed() << '\n';
      return 62;
    }
    const bool retired=waitUntil([&] { return weak.expired() && f.count()==0; });
    return !premature && response && retired && eof(peer) && f.destroyed()==1?0:62;
  }
  if(number==14) {
    std::vector<std::unique_ptr<Peer>> peers;
    for(int i=0;i<48;++i) peers.push_back(std::make_unique<Peer>(path));
    if(!waitUntil([&] { return f.count()==49; })) return 70;
    std::vector<std::weak_ptr<ABCINetSession>> observed;
    for(auto session:f.sessions()) observed.push_back(session);
    std::atomic<bool> go{false};
    std::thread closing([&] {
      while(!go) std::this_thread::yield();
      for(auto& p:peers) p->close(); peer.close();
    });
    std::thread stopping([&] {
      while(!go) std::this_thread::yield();
      f.server->stop();
    });
    go=true; closing.join(); stopping.join();
    return f.count()==0 && f.destroyed()==49 &&
      std::all_of(observed.begin(),observed.end(),[](const auto& w) { return w.expired(); })?0:71;
  }
  return 99;
}

// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-retire-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_RETIRE_PATH="+path); values.push_back("BDK_RETIRE_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.abci-retirement-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+12s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("session_retirement-child-evidence");
  for(const auto& entry:std::filesystem::directory_iterator(directory)) if(entry.is_regular_file()) {
    std::filesystem::copy_file(entry.path(),std::filesystem::path("session_retirement-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()),std::filesystem::copy_options::overwrite_existing);
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("ABCI normal service retires silent EOF sessions beside persistent Echo", "[regression][abci-retirement]") { TAbciRetirement::bounded(1); }
TEST_CASE("ABCI normal service releases repeated Echo buffers before stop", "[regression][abci-retirement]") { TAbciRetirement::bounded(2); }
TEST_CASE("ABCI retires a truncated payload and its buffer", "[regression][abci-retirement]") { TAbciRetirement::bounded(3); }
TEST_CASE("ABCI retires a protobuf parse failure", "[regression][abci-retirement]") { TAbciRetirement::bounded(4); }
TEST_CASE("ABCI retires an overlong varint", "[regression][abci-retirement]") { TAbciRetirement::bounded(5); }
TEST_CASE("ABCI retires a zero length declaration", "[regression][abci-retirement]") { TAbciRetirement::bounded(6); }
TEST_CASE("ABCI retires a rejected size declaration", "[regression][abci-retirement]") { TAbciRetirement::bounded(7); }
TEST_CASE("ABCI retires an unknown request after its exception response", "[regression][abci-retirement]") { TAbciRetirement::bounded(8); }
TEST_CASE("ABCI retires a failed response write", "[regression][abci-retirement]") { TAbciRetirement::bounded(9); }
TEST_CASE("ABCI retires a throwing handler without stranding workers", "[regression][abci-retirement]") { TAbciRetirement::bounded(10); }
TEST_CASE("ABCI retirement tolerates concurrent close and EOF", "[regression][abci-retirement]") { TAbciRetirement::bounded(11); }
TEST_CASE("ABCI explicit retirement preserves an executing handler response", "[regression][abci-retirement]") { TAbciRetirement::bounded(12); }
TEST_CASE("ABCI explicit retirement publishes all terminal effects across repeated runs",
          "[.][abci-retirement]") {
  for (int attempt = 1; attempt <= 128; ++attempt) {
    INFO("scenario 12 attempt=" << attempt);
    TAbciRetirement::bounded(12);
  }
}
TEST_CASE("ABCI retirement and stop drain a controlled handler", "[regression][abci-retirement]") { TAbciRetirement::bounded(13); }
TEST_CASE("ABCI mass EOF retirement races the stop walk", "[regression][abci-retirement]") { TAbciRetirement::bounded(14); }
TEST_CASE("ABCI retirement child executes with sanitizer shutdown", "[.abci-retirement-worker]") {
  const char* path=std::getenv("BDK_RETIRE_PATH"); const char* which=std::getenv("BDK_RETIRE_SCENARIO");
  REQUIRE(path!=nullptr); REQUIRE(which!=nullptr);
  const int result=TAbciRetirement::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n'; REQUIRE(result==0);
}
