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

namespace TAbciFrame {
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
bool ready(int fd) { pollfd p{fd,POLLIN,0}; return ::poll(&p,1,5000)>0; }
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
bool eof(Peer& peer) {
  char b;if(!ready(peer.fd)) return false;
  const auto n=::recv(peer.fd,&b,1,0);
  // Closing on the first prefix byte may leave unread bytes in the kernel;
  // Linux reports that terminal socket as ECONNRESET rather than a FIN/EOF.
  return n==0 || (n<0 && errno==ECONNRESET);
}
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
  constexpr size_t cap=256ull*1024*1024;
  Fixture f(path); Peer healthy(path);
  if(!sendEcho(healthy,"before") || !readEcho(healthy,"before")) return 10;
  auto healthyWeak=f.onlyNew();
  if(number==3 || number==4) {
    if(number==4) {
      abci::Request request;request.mutable_process_proposal()->add_txs(std::string(100*1024*1024,'b'));
      request.mutable_process_proposal()->set_height(1);const auto payload=request.SerializeAsString();
      if(!writeAll(healthy.fd,varint(payload.size())) || !writeAll(healthy.fd,payload)) return 30;
      abci::Response result;
      if(!response(healthy,result) || !result.has_process_proposal() || result.process_proposal().status()!=abci::ResponseProcessProposal::ACCEPT ||
         f.handler.proposalBytes!=100*1024*1024) return 31;
      std::cerr<<"valid_proposal_bytes="<<payload.size()<<'\n';
    } else {
      // Valid RequestFlush with one opaque unknown length-delimited field. The
      // literal total is the owner ceiling; no enormous client-side payload.
      abci::Request request;request.mutable_flush();
      const auto prefix=request.SerializeAsString()+varint((127u<<3)|2u);
      size_t padding=cap-prefix.size()-4;
      if(prefix.size()+varint(padding).size()+padding!=cap) return 32;
      if(!writeAll(healthy.fd,varint(cap)+prefix+varint(padding))) return 33;
      const std::string chunk(64*1024,'x');
      for(size_t sent=0;sent<padding;) {const size_t n=std::min(chunk.size(),padding-sent);
        if(!writeAll(healthy.fd,chunk.substr(0,n))) return 34;sent+=n;}
      abci::Response result;if(!response(healthy,result) || !result.has_flush()) return 35;
      std::cerr<<"accepted_exact_frame="<<cap<<'\n';
    }
    if(!sendEcho(healthy,"after-large") || !readEcho(healthy,"after-large")) return 36;
    const auto retained=f.retainedBytes();std::cerr<<"retained_after_large="<<retained<<'\n';
    return f.server->running() && retained<64*1024?0:37;
  }
  if(number==7) {
    // Eight unfinished frames permit two full four-connection Comet groups;
    // admission must reject the ninth before it owns a declared body.
    std::vector<std::unique_ptr<Peer>> held;
    for(int i=0;i<8;++i) {held.push_back(std::make_unique<Peer>(path));
      if(!writeAll(held.back()->fd,varint(1024*1024))) return 70;}
    if(!waitUntil([&] {return f.count()==9;})) return 71;
    std::this_thread::sleep_for(100ms);
    (void)f.retainedBytes(); // strand round-trip after every accepted declaration
    Peer excess(path);if(!writeAll(excess.fd,varint(1024*1024))) return 72;
    const bool rejected=eof(excess);const auto retained=f.retainedBytes();
    std::cerr<<"saturation rejected="<<rejected<<" retained="<<retained<<" sessions="<<f.count()<<'\n';
    // Drain held peers through stop rather than characterize the separate
    // pre-existing global EOF latch (see abci-secondary-peer-isolation.cpp).
    f.server->stop();return rejected && retained<1024*1024?0:73;
  }
  Peer partial(path);auto weak=f.onlyNew(healthyWeak);
  if(number==8) {
#if !defined(__SANITIZE_ADDRESS__)
    // Bound extra virtual memory, retaining the actual process/toolchain base.
    std::ifstream in("/proc/self/statm");uint64_t pages=0;in>>pages;
    if(!pages) return 80;const rlim_t limit=pages*uint64_t(::sysconf(_SC_PAGESIZE))+128ull*1024*1024;
    rlimit limits{limit,limit};if(::setrlimit(RLIMIT_AS,&limits)) return 81;
    std::cerr<<"virtual_headroom=134217728 limit="<<limit<<'\n';
#else
    std::cerr<<"ASan virtual shadow excludes RLIMIT_AS; allocation oracle retained\n";
#endif
  }
  if(number==0 || number==8) {
    const size_t declared=number==0?cap+1:512ull*1024*1024;
    if(!writeAll(partial.fd,varint(declared))) return 11;
    const bool rejected=eof(partial);const auto retained=f.retainedBytes();
    std::cerr<<"oversize declared="<<declared<<" rejected="<<rejected<<" retained="<<retained<<'\n';
    const bool healthyOK=sendEcho(healthy,"after-reject") && readEcho(healthy,"after-reject");
    return rejected && retained<64*1024 && healthyOK && f.server->running() && waitUntil([&] {return weak.expired();})?0:12;
  }
  const bool prefixOnly=number==5;
  if(!writeAll(partial.fd,prefixOnly?std::string(1,char(0x80)):varint(cap))) return 13;
  // Give a declaration-only baseline enough time to make its eager resize;
  // final is observed via the same strand snapshots, no new test seam.
  std::this_thread::sleep_for(100ms);
  if(number==1 || number==2) {
    size_t actual=0;
    if(number==2) {actual=128*1024;if(!writeAll(partial.fd,std::string(actual,'p'))) return 20;std::this_thread::sleep_for(100ms);}
    const auto retained=f.retainedBytes();
    std::cerr<<"declared="<<cap<<" actual="<<actual<<" retained="<<retained<<'\n';
    const bool bounded=retained<=2*actual+64*1024;
    partial.close();const bool released=waitUntil([&] {return weak.expired() && f.count()==1;});
    const auto remaining=f.retainedBytes();
    return bounded && released && remaining<64*1024?0:21;
  }
  if(number==5 || number==6) {
    // An absolute30s deadline includes partial varints and does not extend
    // when the body trickles. Real wall clock; callback-only timer tests cannot
    // establish socket cancellation or resource retirement.
    const auto begin=std::chrono::steady_clock::now();bool closed=false;
    auto nextByte=begin;
    while(std::chrono::steady_clock::now()-begin<35s) {
      pollfd p{partial.fd,POLLIN,0};if(::poll(&p,1,100)>0) {char b;closed=::recv(partial.fd,&b,1,0)==0;break;}
      if(number==6 && std::chrono::steady_clock::now()>=nextByte) {if(!writeAll(partial.fd,"t")) break;nextByte+=1s;}
    }
    const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count();
    std::cerr<<"deadline prefix_only="<<prefixOnly<<" closed="<<closed<<" elapsed_ms="<<elapsed<<'\n';
    return closed && elapsed>=28000 && elapsed<34000 && waitUntil([&] {return weak.expired();}) &&
      f.server->running() && sendEcho(healthy,"after-timeout") && readEcho(healthy,"after-timeout")?0:51;
  }
  return 99;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-frame-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_FRAME_PATH="+path); values.push_back("BDK_FRAME_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.abci-frame-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+50s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("accepted_frame-child-evidence");
  for(const auto& entry:std::filesystem::directory_iterator(directory)) if(entry.is_regular_file()) {
    std::filesystem::copy_file(entry.path(),std::filesystem::path("accepted_frame-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()),std::filesystem::copy_options::overwrite_existing);
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("ABCI owner ceiling rejects256MiB plus one before body allocation", "[regression][abci-frame-bound]") {TAbciFrame::bounded(0);}
TEST_CASE("ABCI accepted256MiB declaration reserves no unseen body", "[regression][abci-frame-bound]") {TAbciFrame::bounded(1);}
TEST_CASE("ABCI partial body allocation follows actual bytes and releases on EOF", "[regression][abci-frame-bound]") {TAbciFrame::bounded(2);}
TEST_CASE("ABCI exact256MiB complete valid request is accepted and released", "[regression][abci-frame-bound]") {TAbciFrame::bounded(3);}
TEST_CASE("ABCI valid100MiB ProcessProposal remains accepted", "[regression][abci-frame-bound]") {TAbciFrame::bounded(4);}
TEST_CASE("ABCI unfinished varint has absolute bounded lifetime", "[regression][abci-frame-bound]") {TAbciFrame::bounded(5);}
TEST_CASE("ABCI trickled incomplete body cannot extend its frame deadline", "[regression][abci-frame-bound]") {TAbciFrame::bounded(6);}
TEST_CASE("ABCI aggregate unfinished frame admission rejects a ninth body", "[regression][abci-frame-bound]") {TAbciFrame::bounded(7);}
TEST_CASE("ABCI oversized declaration rejects under128MiB memory headroom", "[regression][abci-frame-bound]") {TAbciFrame::bounded(8);}
TEST_CASE("ABCI frame worker exits with sanitizer diagnostics", "[.abci-frame-worker]") {
  const char* path=std::getenv("BDK_FRAME_PATH");const char* which=std::getenv("BDK_FRAME_SCENARIO");
  REQUIRE(path!=nullptr);REQUIRE(which!=nullptr);const int result=TAbciFrame::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n';REQUIRE(result==0);
}
