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

namespace TAbciBoundary {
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
  std::atomic<int> echoes{0};
  std::atomic<size_t> proposalBytes{0};
  void echo(const abci::RequestEcho&, abci::ResponseEcho* response) override {
    ++echoes;
  }
  void flush(const abci::RequestFlush&, abci::ResponseFlush*) override {}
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
int scenario(const std::string& path,int number) {
  // Explicit fixture permissions, never the user's global process umask.
  const auto prior=::umask(0022);
  Fixture f(path); ::umask(prior);
  struct stat directory{},socket{};
  if(::stat(std::filesystem::path(path).parent_path().c_str(),&directory) || ::stat(path.c_str(),&socket)) return 10;
  std::cerr<<"authority fixture_uid="<<::geteuid()<<" fixture_gid="<<::getegid()
    <<" parent_mode="<<std::oct<<(directory.st_mode&0777)<<" socket_mode="<<(socket.st_mode&0777)
    <<std::dec<<" socket_uid="<<socket.st_uid<<" fixture_umask=0022\n";
  if((directory.st_mode&0777)!=0700 || (socket.st_mode&0777)!=0755 || socket.st_uid!=::geteuid()) return 11;
  Peer healthy(path);
  if(!sendEcho(healthy,"healthy-before") || !readEcho(healthy,"healthy-before")) return 12;
  auto healthyWeak=f.onlyNew();
  const auto own=credentials(healthyWeak.lock());
  if(own.pid!=::getpid() || own.uid!=::geteuid()) return 13;
  if(number>=1 && number<=3) {
    int gate[2],connected[2]; if(::pipe(gate) || ::pipe(connected)) return 20;
    sockaddr_un address{}; address.sun_family=AF_UNIX; std::memcpy(address.sun_path,path.c_str(),path.size()+1);
    const std::string bad=number==1?std::string{}:(number==2?std::string(10,char(0x80)):std::string("\1\xff",2));
    const pid_t child=::fork();
    if(child==0) {
      // Only async-signal-safe syscalls between fork and _exit: parent has
      // active Asio threads. Gate keeps the distinct peer observable.
      ::close(gate[1]); ::close(connected[0]); ::close(healthy.fd);
      const int fd=::socket(AF_UNIX,SOCK_STREAM,0);
      if(fd<0 || ::connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))) ::_exit(80);
      const char ok='Y'; if(::write(connected[1],&ok,1)!=1) ::_exit(81);
      char go=0; if(::read(gate[0],&go,1)!=1) ::_exit(82);
      if(!bad.empty() && ::send(fd,bad.data(),bad.size(),MSG_NOSIGNAL)!=ssize_t(bad.size())) ::_exit(83);
      ::close(fd); ::_exit(0);
    }
    ::close(gate[0]); ::close(connected[1]);
    if(child<0) return 21;
    char readyByte=0; if(!ready(connected[0]) || ::read(connected[0],&readyByte,1)!=1 || readyByte!='Y') return 22;
    ::close(connected[0]);
    auto malicious=f.onlyNew(healthyWeak); auto identity=credentials(malicious.lock());
    if(identity.pid!=child || identity.uid!=own.uid || identity.pid==own.pid) return 23;
    std::cerr<<"peers healthy_pid="<<own.pid<<" secondary_pid="<<identity.pid
      <<" uid="<<identity.uid<<" scenario="<<number<<" authenticated_by_server=false\n";
    const char go='Y'; if(::write(gate[1],&go,1)!=1) return 24; ::close(gate[1]);
    int status=0; if(::waitpid(child,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status)) return 25;
    if(!waitUntil([&] { return f.server->running() && malicious.expired(); })) return 26;
    const bool continuity=sendEcho(healthy,"healthy-after") && readEcho(healthy,"healthy-after");
    std::cerr<<"secondary_retired global_running="<<f.server->running()<<" healthy_callback_continues="<<continuity
      <<" echoes="<<f.handler.echoes<<" retained_sessions="<<f.count()<<'\n';
    // Only the unrelated peer is retired.
    // Older versions latched a global failure here instead.
    return continuity && f.server->running() && f.handler.echoes==2 && f.count()==1?0:27;
  }
  if(number==4) {
    // Complete valid Echo frames straddle varint and 1 MiB transaction-size
    // boundaries. This tests transport only, not consensus validity.
    const std::vector<size_t> sizes{1,123,124,125,126,127,128,16378,16379,16383,16384,1048576};
    for(auto size:sizes) {
      const std::string message(size,'v');
      if(!sendEcho(healthy,message) || !readEcho(healthy,message)) return 30;
    }
    std::cerr<<"valid_edge_echo_frames="<<sizes.size()<<" max_payload=1048576 retained_bytes="<<f.retainedBytes()<<'\n';
    return f.server->running() && f.handler.echoes==int(sizes.size()+1)?0:31;
  }
  if(number==5) {
    // A protobuf ProcessProposal carrying 100 MiB of transaction data is
    // slightly larger than the consensus block byte limit. The inert handler
    // accepts only for transport observation: no real chain or tx validity claim.
    abci::Request request; request.mutable_process_proposal()->add_txs(std::string(104857600,'b'));
    request.mutable_process_proposal()->set_height(1);
    const auto payload=request.SerializeAsString();
    const auto size=payload.size(); request.Clear();
    if(!writeAll(healthy.fd,varint(size)+payload)) return 40;
    abci::Response result; if(!response(healthy,result) || !result.has_process_proposal() ||
      result.process_proposal().status()!=abci::ResponseProcessProposal::ACCEPT || f.handler.proposalBytes!=104857600) return 41;
    if(!sendEcho(healthy,"after-block") || !readEcho(healthy,"after-block")) return 42;
    std::cerr<<"block_sized_proposal tx_bytes=104857600 protobuf_bytes="<<size<<" retained_bytes="<<f.retainedBytes()<<'\n';
    return f.server->running() && size>104857600?0:43;
  }
  if(number==6) {
    constexpr size_t declared=256*1024*1024;
    Peer incomplete(path); auto weak=f.onlyNew(healthyWeak);
    const auto before=f.retainedBytes();
    if(!writeAll(incomplete.fd,varint(declared))) return 50;
    std::this_thread::sleep_for(100ms);
    if(f.retainedBytes()>=64*1024) return 51; // a declaration alone reserves no body
    const auto after=f.retainedBytes();
    if(f.handler.echoes!=1 || !f.server->running() || !sendEcho(healthy,"during-incomplete") ||
       !readEcho(healthy,"during-incomplete")) return 52;
    incomplete.close(); if(!waitUntil([&] { return weak.expired() && f.count()==1; })) return 53;
    const auto released=f.retainedBytes(); struct rusage use{}; if(::getrusage(RUSAGE_SELF,&use)) return 54;
    std::cerr<<"incomplete_frame declared="<<declared<<" body_bytes=0 before_bytes="<<before<<" allocated_bytes="<<after
      <<" after_eof_bytes="<<released<<" peak_rss_kib="<<use.ru_maxrss<<'\n';
    return after<64*1024 && released<1024?0:55;
  }
  if(number==7) {
    Peer incomplete(path); auto weak=f.onlyNew(healthyWeak);
    if(!writeAll(incomplete.fd,varint(1'000'000'001))) return 60;
    const bool rejected=eof(incomplete) && waitUntil([&] { return weak.expired(); });
    std::cerr<<"oversize_declaration rejected="<<rejected<<" retained_bytes="<<f.retainedBytes()<<'\n';
    return rejected && f.retainedBytes()<1024 && f.server->running()?0:61;
  }
  if(number==8) {
    Peer incomplete(path); auto weak=f.onlyNew(healthyWeak);
    if(!writeAll(incomplete.fd,varint(16*1024*1024))) return 70;
    std::this_thread::sleep_for(100ms);
    if(f.retainedBytes()>=64*1024) return 71;
    const auto begin=std::chrono::steady_clock::now();f.server->stop();
    const auto millis=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count();
    std::cerr<<"incomplete_frame_stop_ms="<<millis<<" destroyed="<<f.destroyed()<<'\n';
    return millis<2000 && eof(healthy) && eof(incomplete) && weak.expired() && healthyWeak.expired() && f.destroyed()==2?0:72;
  }
  return 99;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-boundary-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_BOUNDARY_PATH="+path); values.push_back("BDK_BOUNDARY_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.abci-boundary-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+30s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("frame_boundary-child-evidence");
  for(const auto& entry:std::filesystem::directory_iterator(directory)) if(entry.is_regular_file()) {
    std::filesystem::copy_file(entry.path(),std::filesystem::path("frame_boundary-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()),std::filesystem::copy_options::overwrite_existing);
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("Separate local EOF peer retires while healthy callbacks continue", "[regression][abci-boundary]") { TAbciBoundary::bounded(1); }
TEST_CASE("Separate local malformed varint peer retires while healthy callbacks continue", "[regression][abci-boundary]") { TAbciBoundary::bounded(2); }
TEST_CASE("Separate local malformed protobuf peer retires while healthy callbacks continue", "[regression][abci-boundary]") { TAbciBoundary::bounded(3); }
TEST_CASE("ABCI complete valid frames straddle varint and transaction size edges", "[regression][abci-boundary]") { TAbciBoundary::bounded(4); }
TEST_CASE("ABCI block sized protobuf exceeds the block byte budget without transport truncation", "[regression][abci-boundary]") { TAbciBoundary::bounded(5); }
TEST_CASE("ABCI accepted incomplete declaration defers body allocation until receipt", "[regression][abci-boundary]") { TAbciBoundary::bounded(6); }
TEST_CASE("ABCI above ceiling declaration is rejected without a body allocation", "[regression][abci-boundary]") { TAbciBoundary::bounded(7); }
TEST_CASE("ABCI stop cancels incomplete frame reads and drains callbacks", "[regression][abci-boundary]") { TAbciBoundary::bounded(8); }
TEST_CASE("ABCI peer boundary child executes with sanitizer shutdown", "[.abci-boundary-worker]") {
  const char* path=std::getenv("BDK_BOUNDARY_PATH"); const char* which=std::getenv("BDK_BOUNDARY_SCENARIO");
  REQUIRE(path!=nullptr); REQUIRE(which!=nullptr);
  const int result=TAbciBoundary::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n'; REQUIRE(result==0);
}
