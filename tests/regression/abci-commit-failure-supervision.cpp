// Real local sockets, bounded fresh-process lifetime tests. The test-only
// member accessors observe ownership/buffers on the original class definition.
#include "libs/catch2/catch_amalgamated.hpp"
#include <boost/process.hpp>
#include <boost/asio.hpp>
#include <map>
#include "utils/options.h"
#include "utils/logger.h"
#define private public
#include "core/comet.h"
#undef private
#include "core/blockchain.h"
#include "utils/db.h"
#include "../sdktestsuite.hpp"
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
#include <sstream>
#include <stdexcept>
#include <thread>

namespace TCommitFailure {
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
  std::atomic<int> commits{0}, flushes{0};
  void echo(const abci::RequestEcho&, abci::ResponseEcho* response) override {
    ++echoes;
    if (mode == 1) {
      std::unique_lock lock(mutex); entered = true; cv.notify_all();
      cv.wait(lock, [&] { return release; });
    }
    if (mode == 2) throw std::runtime_error("retirement failure");
    if (mode == 3) response->set_message(std::string(2 * 1024 * 1024, 'r'));
  }
  void flush(const abci::RequestFlush&, abci::ResponseFlush*) override { ++flushes; }
  void info(const abci::RequestInfo&, abci::ResponseInfo*) override {}
  void init_chain(const abci::RequestInitChain&, abci::ResponseInitChain*) override {}
  void prepare_proposal(const abci::RequestPrepareProposal&, abci::ResponsePrepareProposal*) override {}
  void process_proposal(const abci::RequestProcessProposal&, abci::ResponseProcessProposal*) override {}
  void check_tx(const abci::RequestCheckTx&, abci::ResponseCheckTx*) override {}
  void finalize_block(const abci::RequestFinalizeBlock&, abci::ResponseFinalizeBlock*) override {}
  void query(const abci::RequestQuery&, abci::ResponseQuery*) override {}
  void commit(const abci::RequestCommit&, abci::ResponseCommit* result) override {
    ++commits;
    if(mode==4) throw std::runtime_error("persist-private-detail-must-stay-in-server-log");
    if(mode==5) throw 73;
    result->set_retain_height(41);
  }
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


std::string frame(const abci::Request& request) {
  const auto bytes=request.SerializeAsString(); return varint(bytes.size())+bytes;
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
bool terminalException(Peer& peer) {
  abci::Response result;
  const bool decoded=response(peer,result);
  bool closed=false; ssize_t terminal=1;int terminalError=0;
  if(decoded && ready(peer.fd)) {
    char b=0;terminal=::recv(peer.fd,&b,1,0);terminalError=errno;
    closed=terminal==0 || (terminal<0 && terminalError==ECONNRESET);
  }
  std::cerr<<"terminal_response decoded="<<decoded<<" exception="<<result.has_exception()
    <<" commit="<<result.has_commit()<<" error="<<result.exception().error()
    <<" close_result="<<terminal<<" errno="<<terminalError<<'\n';
  // Linux may reset a stream closed with unread pipelined request bytes.
  // Only a decoded explicit exception can satisfy this oracle; raw EOF/RST,
  // a successful Commit, or any later response still fails.
  return decoded && result.has_exception() && !result.has_commit() &&
    result.exception().error()=="ABCI Commit failed" && closed;
}
using Rows=std::vector<std::pair<Bytes,Bytes>>;
Rows rows(const std::string& path) {
  DB db(path); Rows result;
  for(const auto& row:db.getBatch(Bytes{})) result.emplace_back(row.key,row.value);
  return result;
}
int snapshotFailure(const std::string& path) {
  const auto root=(std::filesystem::path(path).parent_path()/"chain").string();
  const Options options=SDKTestSuite::getOptionsForTest(root,false,"",-1,-1,0,1,{},0,1);
  const Bytes validator=Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  const Address account=options.getChainOwner();
  const std::string saved=root+"/known-good";
  {
    Blockchain chain(options,"commit-failure");
    chain.state().initChain(7,1'700'000'000ULL,{{validator,10}});
    chain.state().setBalance(account,uint256_t(123456789));
    chain.state().saveSnapshot(saved);
    const auto before=rows(saved); if(before.empty()) return 30;
    // Deterministic ENOTDIR/EEXIST path; no permissions, DB, snapshot or
    // production-state destruction. The obstructing file stays as evidence.
    { std::ofstream blocker(root+"/snapshots"); blocker<<"preserve-snapshot-failure-evidence\n"; }
    Comet comet(&chain,"commit-failure",options);
    auto* handler=reinterpret_cast<ABCIHandler*>(comet.impl_.get());
    auto server=std::make_shared<ABCINetServer>(handler,path);
    if(!server->start()) return 31;
    Peer peer(path); abci::Request commit; commit.mutable_commit();
    abci::Request flush; flush.mutable_flush();
    if(!writeAll(peer.fd,frame(commit)+frame(flush))) { server->stop(); return 32; }
    const bool definedFailure=terminalException(peer);
    const bool failed=waitUntil([&] { return !server->running(); }); server->stop();
    if(!definedFailure || !failed) return 33;
    if(!std::filesystem::is_regular_file(root+"/snapshots") || chain.state().getHeight()!=7 ||
       chain.state().getNativeBalance(account)!=uint256_t(123456789)) return 34;
    chain.state().saveSnapshot(root+"/after-failure");
    if(rows(root+"/after-failure")!=before) return 35;
    std::cerr<<"real_snapshot_fault height=7 false_success=0 retained_rows="<<before.size()<<'\n';
  }
  // Fresh State reconstruction from the retained complete snapshot verifies
  // logical/durable equality; automatic Comet replay is tested separately.
  const Options restoredOptions=SDKTestSuite::getOptionsForTest(root+"/fresh");
  Blockchain recovered(restoredOptions,"commit-recovery");
  recovered.state().loadSnapshot(saved);
  if(recovered.state().getHeight()!=7 || recovered.state().getNativeBalance(account)!=uint256_t(123456789)) return 36;
  recovered.state().saveSnapshot(root+"/restored");
  return rows(root+"/restored")==rows(saved)?0:37;
}

// The exact pinned binary is launched only by this fixture. It
// listens on loopback ephemeral ports, disables peer discovery, and has no
// configured peers. It is never replaced by a fake subprocess.
struct Process {
  pid_t pid=-1;
  bool reaped=false;
  int status=0;
  Process(const std::filesystem::path& binary,const std::vector<std::string>& arguments,const std::string& log) {
    const int out=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600);
    if(out<0) throw std::runtime_error("comet log");
    std::vector<std::string> strings{binary.string()}; strings.insert(strings.end(),arguments.begin(),arguments.end());
    std::vector<char*> args; for(auto& value:strings) args.push_back(value.data());args.push_back(nullptr);
    pid=::fork();
    if(pid==0) {
      ::dup2(out,STDOUT_FILENO);::dup2(out,STDERR_FILENO);
      for(int fd=3;fd<1024;++fd) ::close(fd);
      ::execv(args[0],args.data());::_exit(127);
    }
    ::close(out); if(pid<0) throw std::runtime_error("comet fork");
  }
  bool done() {
    if(reaped) return true;
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) reaped=true;
    return reaped;
  }
  ~Process() {
    if(!done()) {
      ::kill(pid,SIGTERM);
      if(!waitUntil([&] {return done();},1500ms)) {
        ::kill(pid,SIGKILL);while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} reaped=true;
      }
    }
  }
};
struct LiveHandler final: ABCIHandler {
  std::atomic<int> commits{0},finalizes{0},infos{0};
  std::atomic<int64_t> height{0};
  std::atomic<bool> fail{true};
  void echo(const abci::RequestEcho&,abci::ResponseEcho*) override {}
  void flush(const abci::RequestFlush&,abci::ResponseFlush*) override {}
  void info(const abci::RequestInfo&,abci::ResponseInfo* result) override {++infos;result->set_last_block_height(height);result->set_version("0.38.19");}
  void init_chain(const abci::RequestInitChain&,abci::ResponseInitChain*) override {}
  void prepare_proposal(const abci::RequestPrepareProposal& request,abci::ResponsePrepareProposal* result) override {
    for(const auto& tx:request.txs()) result->add_txs(tx);
  }
  void process_proposal(const abci::RequestProcessProposal&,abci::ResponseProcessProposal* result) override {result->set_status(abci::ResponseProcessProposal::ACCEPT);}
  void check_tx(const abci::RequestCheckTx&,abci::ResponseCheckTx*) override {}
  void finalize_block(const abci::RequestFinalizeBlock& request,abci::ResponseFinalizeBlock* result) override {
    ++finalizes;height=request.height();for(int i=0;i<request.txs_size();++i) result->add_tx_results();
  }
  void query(const abci::RequestQuery&,abci::ResponseQuery*) override {}
  void commit(const abci::RequestCommit&,abci::ResponseCommit*) override {++commits;if(fail) throw std::runtime_error("live pinned Comet persist failure");}
  void list_snapshots(const abci::RequestListSnapshots&,abci::ResponseListSnapshots*) override {}
  void offer_snapshot(const abci::RequestOfferSnapshot&,abci::ResponseOfferSnapshot*) override {}
  void load_snapshot_chunk(const abci::RequestLoadSnapshotChunk&,abci::ResponseLoadSnapshotChunk*) override {}
  void apply_snapshot_chunk(const abci::RequestApplySnapshotChunk&,abci::ResponseApplySnapshotChunk*) override {}
  void extend_vote(const abci::RequestExtendVote&,abci::ResponseExtendVote*) override {}
  void verify_vote_extension(const abci::RequestVerifyVoteExtension&,abci::ResponseVerifyVoteExtension*) override {}
};
int live(const std::string& path,bool replay) {
  const auto binary=std::filesystem::read_symlink("/proc/self/exe").parent_path()/"cometbft-bdk";
  if(!std::filesystem::is_regular_file(binary)) return 40;
  const auto home=(std::filesystem::path(path).parent_path()/"comet-home").string();
  {
    Process init(binary,{"init","--home="+home},"comet-init.log");
    if(!waitUntil([&] {return init.done();},5000ms) || !WIFEXITED(init.status) || WEXITSTATUS(init.status)) return 41;
  }
  const std::vector<std::string> args{"start","--home="+home,"--proxy_app=unix://"+path,"--abci=socket",
    "--rpc.laddr=tcp://127.0.0.1:0","--p2p.laddr=tcp://127.0.0.1:0","--p2p.pex=false",
    "--p2p.seeds=","--p2p.persistent_peers=","--consensus.create_empty_blocks=true",
    "--consensus.create_empty_blocks_interval=100ms"};
  LiveHandler handler;
  if(replay) {
    handler.fail=false;
    auto server=std::make_shared<ABCINetServer>(&handler,path);if(!server->start()) return 42;
    { Process child(binary,args,"comet-control.log");
      if(!waitUntil([&] {return handler.commits>=2 || child.done();},12000ms) || handler.commits<2) {server->stop();return 43;}
    }
    server->stop();server.reset();::unlink(path.c_str());
    // Restore application genesis while retaining the real Comet block/state
    // stores, forcing its genuine replay branch rather than a mocked callback.
    handler.height=0;handler.commits=0;handler.finalizes=0;handler.infos=0;handler.fail=true;
  }
  auto server=std::make_shared<ABCINetServer>(&handler,path);if(!server->start()) return 44;
  bool observed=false,exited=false; int status=0;
  {
    Process child(binary,args,replay?"comet-replay-failure.log":"comet-live-failure.log");
    observed=waitUntil([&] {return handler.commits>0 || child.done();},12000ms) && handler.commits>0;
    exited=waitUntil([&] {return child.done();},5000ms);status=child.status;
    std::cerr<<"real_comet replay="<<replay<<" pid="<<child.pid<<" commits="<<handler.commits
      <<" finalizes="<<handler.finalizes<<" reaped="<<exited<<" status="<<status<<" running="<<server->running()<<'\n';
  }
  const bool failed=!server->running();server->stop();
  std::ifstream log(replay?"comet-replay-failure.log":"comet-live-failure.log");std::ostringstream text;text<<log.rdbuf();
  return observed && exited && failed && handler.commits==1 && handler.finalizes==1 &&
    text.str().find("ABCI Commit failed")!=std::string::npos?0:45;
}

// Existing pinned Comet FAIL_TEST_INDEX hooks crash the real child after
// FinalizeBlock, app Commit and Comet state persistence. These cases use the
// actual Blockchain, a signed transfer, retained snapshots and real recovery.
const PrivKey recoveryKey(Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000004"));
const Address recoverySender=Secp256k1::toAddress(Secp256k1::toUPub(recoveryKey));
const Address recoveryRecipient(Hex::toBytes("0000000000000000000000000000000000000075"));
int recoveryPort() {
  boost::asio::io_context io;
  boost::asio::ip::tcp::acceptor acceptor(io,{boost::asio::ip::address_v4::loopback(),0});
  return acceptor.local_endpoint().port();
}
Options recoveryOptions(const std::string& root,bool step=true) {
  const int p2p=recoveryPort();int rpc=recoveryPort();while(rpc==p2p) rpc=recoveryPort();
  const json override={{"config.toml",{
    {"p2p",{{"laddr","tcp://127.0.0.1:"+std::to_string(p2p)},{"pex",false},{"seeds",""},{"persistent_peers",""}}},
    {"rpc",{{"laddr","tcp://127.0.0.1:"+std::to_string(rpc)}}}}}};
  return SDKTestSuite::getOptionsForTest(root,step,"",p2p,rpc,0,1,{},0,1,"250ms","250ms",0,{},"","",override);
}
struct RecoveryChain: Blockchain {
  int fault=0;
  bool explicitTip=false,explicitGenesis=false;
  uint64_t target=1;
  std::atomic<int> finalized{0},persisted{0};
  std::map<uint64_t,CometBlock> observedBlocks;
  std::mutex observedMutex;
  explicit RecoveryChain(const Options& options,int injection=0,bool tip=false,uint64_t last=1,bool genesis=false)
    :Blockchain(options,"commit-cutpoint"),fault(injection),explicitTip(tip),explicitGenesis(genesis),target(last) {}
  ~RecoveryChain() { comet_.stop(); }
  void initChain(uint64_t time,const std::string& id,const Bytes& app,uint64_t height,
    const std::vector<CometValidatorUpdate>& validators,Bytes& hash) override {
    Blockchain::initChain(time,id,app,height,validators,hash);
    state_.setBalance(recoverySender,uint256_t("1000000000000000000"));
    const auto zero=options_.getRootPath()+"/pre-application";
    if(!std::filesystem::exists(zero)) state_.saveSnapshot(zero);
  }
  void buildBlockProposal(uint64_t limit,const CometBlock& block,bool& noChange,
    std::vector<size_t>& selected,std::vector<Bytes>& injected) override {
    Blockchain::buildBlockProposal(limit,block,noChange,selected,injected);
    if(block.height>=1 && block.height<=target) {
      const TxBlock tx(recoveryRecipient,recoverySender,{},options_.getChainID(),uint256_t(block.height-1),uint256_t(123),
        uint256_t(0),uint256_t(2'500'000'000ULL),50'000,recoveryKey,{});
      injected.insert(injected.begin(),tx.rlpSerialize()); // mandatory randomness remains last
    }
  }
  void incomingBlock(std::unique_ptr<CometBlock> block,Bytes& hash,
    std::vector<CometExecTxResult>& result,std::vector<CometValidatorUpdate>& updates) override {
    {std::lock_guard lock(observedMutex);observedBlocks.insert_or_assign(block->height,*block);}
    if(fault==-1) throw std::runtime_error("cutpoint before FinalizeBlock application");
    Blockchain::incomingBlock(std::move(block),hash,result,updates);++finalized;
    if(fault==-2) throw std::runtime_error("cutpoint after FinalizeBlock application");
  }
  void persistState(uint64_t& retain) override {
    if(fault==-3) throw std::runtime_error("cutpoint before snapshot publication");
    Blockchain::persistState(retain);++persisted;
    if(fault==-4) throw std::runtime_error("cutpoint after snapshot publication");
  }
  void currentCometBFTHeight(uint64_t height,const json& block) override {
    Blockchain::currentCometBFTHeight(height,block);
    // The production selector currently excludes equal-height generations.
    // This explicitly selected variant tests real/mock handshake branches,
    // not an automatic production selection policy.
    if(explicitTip) state_.loadSnapshot(options_.getRootPath()+"/snapshots/1");
    if(explicitGenesis) state_.loadSnapshot(options_.getRootPath()+"/pre-application");
  }
  std::map<uint64_t,CometBlock> recorded() {
    std::lock_guard lock(observedMutex);return observedBlocks;
  }
};
int recoverCutpoint(const std::string& path,int number) {
  Logger::setLogLevel(LogType::XTRACE); // retain the pinned child's fail-test marker
  const auto root=(std::filesystem::path(path).parent_path()/"recovery").string();
  const int fault=number<=10?-(number-6):0;
  const bool multi=number==18;const uint64_t target=multi?2:1;
  const int index=multi?18:(number>=16?number-9:number-7); // 11..15 -> hooks4..8;16/17 ->7/8
  const bool builtin=number>=11,tip=number==16 || number==17;
  const auto options=recoveryOptions(root,!multi);
  std::map<uint64_t,CometBlock> blocks;
  int beforeFinalized=0,beforePersisted=0;
  {
    RecoveryChain chain(options,fault,false,target);
    if(builtin) ::setenv("FAIL_TEST_INDEX",std::to_string(index).c_str(),1);
    const bool started=chain.comet().start();
    const bool terminal=started && waitUntil([&] {return chain.comet().getState()==CometState::TERMINATED;},25000ms);
    if(builtin) ::unsetenv("FAIL_TEST_INDEX");
    std::cerr<<"cutpoint="<<number<<" hook="<<(builtin?index:-1)<<" terminal="<<terminal
      <<" driver_state="<<int(chain.comet().getState())<<" error="<<int(chain.comet().getErrorCode())
      <<" applied="<<chain.finalized<<" commits="<<chain.persisted<<'\n';
    if(!terminal || chain.comet().getStatus() || chain.comet().getErrorCode()==CometError::NONE) return 60;
    chain.comet().stop();blocks=chain.recorded();beforeFinalized=chain.finalized;beforePersisted=chain.persisted;
  }
  if(builtin) {
    if(!waitUntil([&] {
      std::ifstream log("bdk.log");std::ostringstream text;text<<log.rdbuf();
      return text.str().find("*** fail-test "+std::to_string(index)+" ***")!=std::string::npos;
    })) return 61;
    if(beforeFinalized!=(multi?2:(index>=5?1:0)) || beforePersisted!=(multi?2:(index>=7?1:0))) return 62;
  } else if(beforeFinalized!=(fault==-1?0:1) || beforePersisted!=(fault==-4?1:0)) return 63;
  const auto generation=root+"/snapshots/"+std::to_string(target);
  const bool published=std::filesystem::is_directory(generation);
  if(published!=(builtin?index>=7:fault==-4)) return 64;
  const Rows retained=published?rows(generation):Rows{};
  const Rows earlier=multi?rows(root+"/snapshots/1"):Rows{};
  Rows recoveredRows;
  {
    const auto restartOptions=recoveryOptions(root);
    RecoveryChain recovered(restartOptions,0,tip,target,multi);
    recovered.comet().setPauseState(CometState::RUNNING);
    if(!recovered.comet().start()) return 65;
    const auto error=recovered.comet().waitPauseState(20000);
    if(!error.empty()) {std::cerr<<"recovery_error="<<error<<'\n';return 66;}
    // RUNNING is reached only after the exact custom Comet handshake/replay.
    if(recovered.state().getHeight()!=target || recovered.state().getNativeNonce(recoverySender)!=target ||
       recovered.state().getNativeBalance(recoveryRecipient)!=uint256_t(123*target)) return 67;
    const int expectedReplay=tip?0:int(target);
    if(recovered.finalized!=expectedReplay || recovered.persisted!=expectedReplay) return 68;
    if(blocks.empty()) blocks=recovered.recorded();
    recovered.state().saveSnapshot(root+"/recovered-state");recoveredRows=rows(root+"/recovered-state");
    recovered.comet().stop();
    std::cerr<<"recovered cutpoint="<<number<<" explicit_app_tip="<<tip<<" replay_applied="<<recovered.finalized
      <<" real_commits="<<recovered.persisted<<" height="<<recovered.state().getHeight()<<" rows="<<recoveredRows.size()<<'\n';
  }
  if(published && rows(generation)!=retained) return 69; // preserve completed generation exactly
  if(multi && rows(root+"/snapshots/1")!=earlier) return 69;
  if(tip || multi) {
    const auto stateField=std::string("stateHeight=")+(index==7?"0":"1");
    const auto appField=std::string("appHeight=")+(multi?"0":"1");
    const auto storeField="storeHeight="+std::to_string(target);
    if(!waitUntil([&] {
      std::ifstream log("bdk.log");std::string line;bool branch=false,mock=false;
      while(std::getline(log,line)) {
        branch|=line.find("ABCI Replay Blocks")!=std::string::npos &&
          line.find(appField)!=std::string::npos && line.find(storeField)!=std::string::npos &&
          line.find(stateField)!=std::string::npos;
        mock|=line.find("Replay last block using mock app")!=std::string::npos;
      }
      return branch && (mock==(index==7));
    })) return 73;
  }
  if(blocks.size()!=target) return 70;
  // Independent uninterrupted application of the exact decided block, starting
  // from the retained pre-application genesis rows, not reconstructed expected balances.
  const auto oracleOptions=recoveryOptions(root+"/oracle");
  RecoveryChain oracle(oracleOptions);
  oracle.state().loadSnapshot(root+"/pre-application");
  Bytes hash;std::vector<CometExecTxResult> results;std::vector<CometValidatorUpdate> updates;
  for(const auto& [height,block]:blocks) {
    if(block.height!=height || block.txs.size()!=2) return 70;
    results.clear();updates.clear();
    oracle.incomingBlock(std::make_unique<CometBlock>(block),hash,results,updates);
    if(results.size()!=2 || results.front().code!=0) return 71;
  }
  if(oracle.finalized!=int(target)) return 71;
  oracle.state().saveSnapshot(root+"/uninterrupted-state");
  return rows(root+"/uninterrupted-state")==recoveredRows?0:72;
}

int scenario(const std::string& path,int number) {
  if(number>=7) return recoverCutpoint(path,number);
  if(number==3) return snapshotFailure(path);
  if(number==5 || number==6) return live(path,number==6);
  Fixture f(path); Peer peer(path);auto weak=f.onlyNew();
  f.handler.mode=number==1?4:(number==2?5:0);
  abci::Request commit;commit.mutable_commit();abci::Request flush;flush.mutable_flush();
  if(!writeAll(peer.fd,frame(commit)+frame(flush))) return 10;
  if(number==1 || number==2) {
    const bool definedFailure=terminalException(peer);
    if(!waitUntil([&] {return weak.expired() && !f.server->running();})) return 11;
    return definedFailure && f.handler.commits==1 && f.handler.flushes==0?0:12;
  }
  abci::Response first,second;
  if(!response(peer,first) || !first.has_commit() || first.commit().retain_height()!=41 ||
     !response(peer,second) || !second.has_flush()) return 20;
  return f.server->running() && f.handler.commits==1 && f.handler.flushes==1?0:21;
}
// A normal exec/exit preserves sanitizer exit diagnostics; watchdog bounds
// hangs/UAF crashes without abandoning the test runner or builder lock.
void bounded(int number) {
  char directory[]="/tmp/bdk-commit-XXXXXX"; REQUIRE(::mkdtemp(directory)!=nullptr);
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string log=std::string(directory)+"/child.log";
  const int output=::open(log.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600); REQUIRE(output>=0);
  std::vector<std::string> values;
  for(char** p=::environ;*p;++p) values.emplace_back(*p);
  values.push_back("BDK_COMMIT_PATH="+path); values.push_back("BDK_COMMIT_SCENARIO="+std::to_string(number));
  std::vector<char*> env; for(auto& value:values) env.push_back(value.data()); env.push_back(nullptr);
  char* const args[]={const_cast<char*>("/proc/self/exe"),const_cast<char*>("[.abci-commit-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(output,STDOUT_FILENO); ::dup2(output,STDERR_FILENO);
    if(::chdir(directory)) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",args,env.data()); ::_exit(127);
  }
  ::close(output); REQUIRE(pid>0);
  int status=0; bool exited=false;
  const auto deadline=std::chrono::steady_clock::now()+60s;
  while(std::chrono::steady_clock::now()<deadline) {
    const auto got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) { exited=true; break; }
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(!exited) { ::kill(pid,SIGKILL); while(::waitpid(pid,&status,0)<0 && errno==EINTR) {} }
  std::ifstream in(log); std::ostringstream message; message<<in.rdbuf();
  std::filesystem::create_directories("commit_failure-child-evidence");
  const auto keepFiles=[](auto&& self,const std::filesystem::path& from,const std::filesystem::path& to)->void {
    if(std::filesystem::is_directory(from)) {
      std::filesystem::create_directories(to);
      for(const auto& entry:std::filesystem::directory_iterator(from)) self(self,entry.path(),to/entry.path().filename());
    } else if(std::filesystem::is_regular_file(from)) std::filesystem::copy_file(from,to,std::filesystem::copy_options::overwrite_existing);
  };
  for(const auto& entry:std::filesystem::directory_iterator(directory)) {
    keepFiles(keepFiles,entry.path(),std::filesystem::path("commit_failure-child-evidence")/
      (std::to_string(number)+"-"+entry.path().filename().string()));
  }
  std::filesystem::remove_all(directory);
  INFO("scenario="<<number<<" exited="<<exited<<" wait_status="<<status<<"\n"<<message.str());
  REQUIRE(exited); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status)==0);
}
}

TEST_CASE("ABCI standard Commit exception produces a terminal exception and discards pipelined Flush", "[regression][abci-commit-failure]") { TCommitFailure::bounded(1); }
TEST_CASE("ABCI nonstandard Commit exception produces a terminal exception and discards pipelined Flush", "[regression][abci-commit-failure]") { TCommitFailure::bounded(2); }
TEST_CASE("Actual Blockchain snapshot publication failure never returns successful Commit", "[regression][abci-commit-failure]") { TCommitFailure::bounded(3); }
TEST_CASE("Healthy ABCI Commit and Flush preserve ordered responses", "[regression][abci-commit-failure]") { TCommitFailure::bounded(4); }
TEST_CASE("Pinned custom Comet live Commit failure closes and reaps without false success", "[regression][abci-commit-failure]") { TCommitFailure::bounded(5); }
TEST_CASE("Pinned custom Comet replay Commit failure closes and reaps without false success", "[regression][abci-commit-failure]") { TCommitFailure::bounded(6); }
TEST_CASE("Real Blockchain recovery before FinalizeBlock", "[regression][abci-cutpoint-callback]") { TCommitFailure::bounded(7); }
TEST_CASE("Real Blockchain recovery after FinalizeBlock", "[regression][abci-cutpoint-callback]") { TCommitFailure::bounded(8); }
TEST_CASE("Real Blockchain recovery before snapshot publication", "[regression][abci-cutpoint-callback]") { TCommitFailure::bounded(9); }
TEST_CASE("Real Blockchain recovery after snapshot publication", "[regression][abci-cutpoint-callback]") { TCommitFailure::bounded(10); }
TEST_CASE("Real Blockchain recovery before FinalizeBlock real child crash", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(11); }
TEST_CASE("Real Blockchain recovery after FinalizeBlock real child crash", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(12); }
TEST_CASE("Real Blockchain recovery after FinalizeBlock response save", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(13); }
TEST_CASE("Real Blockchain recovery after app Commit before Comet state save", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(14); }
TEST_CASE("Real Blockchain recovery after Comet state save", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(15); }
TEST_CASE("Real Blockchain recovery app at tip with mock last block replay", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(16); }
TEST_CASE("Real Blockchain recovery app at tip with synchronized Comet state", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(17); }
TEST_CASE("Real Blockchain recovery replays earlier blocks then applies the stored last block", "[regression][abci-cutpoint-store]") { TCommitFailure::bounded(18); }
TEST_CASE("ABCI Commit failure child executes with sanitizer shutdown", "[.abci-commit-worker]") {
  const char* path=std::getenv("BDK_COMMIT_PATH"); const char* which=std::getenv("BDK_COMMIT_SCENARIO");
  REQUIRE(path!=nullptr); REQUIRE(which!=nullptr);
  const int result=TCommitFailure::scenario(path,std::stoi(which));
  std::cerr<<"scenario="<<which<<" result="<<result<<'\n'; REQUIRE(result==0);
}
