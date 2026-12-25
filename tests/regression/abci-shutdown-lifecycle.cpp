/*
 * Local ABCI shutdown tests. Each case runs in a disposable child so a
 * deadlocked stop cannot leave the test runner or the shared builder hung.
 */
#include "libs/catch2/catch_amalgamated.hpp"

#include "net/abci/abcihandler.h"
#include "net/abci/abcinetserver.h"
#include "net/abci/abcinetsession.h"
#include "net/abci/abciserver.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <poll.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>

#include <chrono>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace abci = tendermint::abci;

// All unused callbacks remain inert; Echo and Commit give positive controls.
class ProbeHandler final : public ABCIHandler {
 public:
  std::mutex mutex;
  std::condition_variable cv;
  bool block_commit = false;
  bool entered_commit = false;
  bool release_commit = false;
  int commit_count = 0;
  bool large_query = false;
  bool throw_echo = false;
  int echo_entered = 0;
  bool release_echo = false;

  void echo(const abci::RequestEcho&, abci::ResponseEcho*) override {
    if (!throw_echo) return;
    std::unique_lock lock(mutex);
    ++echo_entered;
    cv.notify_all();
    cv.wait(lock, [&] { return release_echo; });
    throw std::runtime_error("ABCI test handler exception");
  }
  void flush(const abci::RequestFlush&, abci::ResponseFlush*) override {}
  void info(const abci::RequestInfo&, abci::ResponseInfo*) override {}
  void init_chain(const abci::RequestInitChain&, abci::ResponseInitChain*) override {}
  void prepare_proposal(const abci::RequestPrepareProposal&, abci::ResponsePrepareProposal*) override {}
  void process_proposal(const abci::RequestProcessProposal&, abci::ResponseProcessProposal*) override {}
  void check_tx(const abci::RequestCheckTx&, abci::ResponseCheckTx*) override {}
  void finalize_block(const abci::RequestFinalizeBlock&, abci::ResponseFinalizeBlock*) override {}
  void query(const abci::RequestQuery&, abci::ResponseQuery* response) override {
    if (large_query) response->set_value(std::string(8 * 1024 * 1024, 'q'));
  }
  void list_snapshots(const abci::RequestListSnapshots&, abci::ResponseListSnapshots*) override {}
  void offer_snapshot(const abci::RequestOfferSnapshot&, abci::ResponseOfferSnapshot*) override {}
  void load_snapshot_chunk(const abci::RequestLoadSnapshotChunk&, abci::ResponseLoadSnapshotChunk*) override {}
  void apply_snapshot_chunk(const abci::RequestApplySnapshotChunk&, abci::ResponseApplySnapshotChunk*) override {}
  void extend_vote(const abci::RequestExtendVote&, abci::ResponseExtendVote*) override {}
  void verify_vote_extension(const abci::RequestVerifyVoteExtension&, abci::ResponseVerifyVoteExtension*) override {}

  void commit(const abci::RequestCommit&, abci::ResponseCommit* response) override {
    std::unique_lock lock(mutex);
    ++commit_count;
    entered_commit = true;
    cv.notify_all();
    if (block_commit) cv.wait(lock, [&] { return release_commit; });
    response->set_retain_height(771);
  }
};

bool wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline) {
  while (std::chrono::steady_clock::now() < deadline) {
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    pollfd pfd{fd, events, 0};
    int ret = ::poll(&pfd, 1, static_cast<int>(std::max(1L, remaining.count())));
    if (ret > 0) return (pfd.revents & (events | POLLHUP | POLLERR)) != 0;
    if (ret < 0 && errno != EINTR) return false;
  }
  return false;
}

bool write_all(int fd, const uint8_t* bytes, size_t count) {
  while (count) {
    ssize_t n = ::send(fd, bytes, count, MSG_NOSIGNAL);
    if (n <= 0) return false;
    bytes += n;
    count -= static_cast<size_t>(n);
  }
  return true;
}

bool read_exact(int fd, uint8_t* bytes, size_t count) {
  auto deadline = std::chrono::steady_clock::now() + 1s;
  while (count) {
    if (!wait_fd(fd, POLLIN, deadline)) return false;
    ssize_t n = ::recv(fd, bytes, count, 0);
    if (n <= 0) return false;
    bytes += n;
    count -= static_cast<size_t>(n);
  }
  return true;
}

bool send_request(int fd, const abci::Request& request) {
  std::string data;
  if (!request.SerializeToString(&data) || data.empty()) return false;
  std::vector<uint8_t> frame;
  uint64_t len = data.size();
  do {
    uint8_t byte = static_cast<uint8_t>(len & 0x7f);
    len >>= 7;
    frame.push_back(byte | (len ? 0x80 : 0));
  } while (len);
  frame.insert(frame.end(), data.begin(), data.end());
  return write_all(fd, frame.data(), frame.size());
}

bool read_response(int fd, abci::Response& response) {
  uint64_t len = 0;
  for (int shift = 0; shift < 35; shift += 7) {
    uint8_t byte = 0;
    if (!read_exact(fd, &byte, 1)) return false;
    len |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if (!(byte & 0x80)) {
      if (len == 0 || len > 4096) return false;
      std::vector<uint8_t> data(len);
      return read_exact(fd, data.data(), data.size()) &&
             response.ParseFromArray(data.data(), static_cast<int>(data.size()));
    }
  }
  return false;
}

bool peer_eof(int fd) {
  if (!wait_fd(fd, POLLIN, std::chrono::steady_clock::now() + 1s)) return false;
  uint8_t byte = 0;
  return ::recv(fd, &byte, 1, 0) == 0;
}

int connect_peer(const std::string& path) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) { ::close(fd); return -1; }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Return a connected fd, or a negative errno captured before close().
int probe_connect(const std::string& path) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -errno;
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) { ::close(fd); return -ENAMETOOLONG; }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    const int error = errno;
    ::close(fd);
    return -error;
  }
  return fd;
}

size_t thread_count() {
  size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
    (void)entry;
    ++count;
  }
  return count;
}

// A joined thread can stay in /proc/self/task for a moment when the machine is busy.
bool threads_back_to(size_t before) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (thread_count() != before) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

int run_direct_close_child(const std::string& path) {
  ProbeHandler handler;
  boost::asio::io_context io;
  boost::asio::local::stream_protocol::acceptor acceptor(
      io, boost::asio::local::stream_protocol::endpoint(path));
  int peer = connect_peer(path);
  if (peer < 0) return 30;
  boost::asio::local::stream_protocol::socket accepted(io);
  acceptor.accept(accepted);

  // The net server supplies the real session lifetime callback; only this
  // test's accepted socket and io_context perform transport work.
  auto server = std::make_shared<ABCINetServer>(&handler, path);
  std::weak_ptr<ABCINetServer> weak_server = server;
  auto session = std::make_shared<ABCINetSession>(&handler, std::move(accepted), server);
  std::weak_ptr<ABCINetSession> weak_session = session;
  auto work = boost::asio::make_work_guard(io);
  session->start();
  std::thread io_thread([&] { io.run(); });

  abci::Request echo;
  echo.mutable_echo()->set_message("direct-session-ready");
  abci::Response response;
  if (!send_request(peer, echo) || !read_response(peer, response) ||
      !response.has_echo() || response.echo().message() != "direct-session-ready") {
    ::close(peer);
    io.stop();
    io_thread.join();
    return 31;
  }

  // Two callers contend on close() while a fresh read is pending. The
  // response above proves the session had reached its live I/O path.
  std::thread first([&] { for (int i = 0; i < 16; ++i) session->close(); });
  std::thread second([&] { for (int i = 0; i < 16; ++i) session->close(); });
  first.join();
  second.join();
  const bool eof = peer_eof(peer);
  ::close(peer);
  if (!eof) io.stop();
  session.reset();
  work.reset();
  io_thread.join();
  if (!eof) return 32;
  if (!weak_session.expired()) return 33;
  server.reset();
  // The three threads this fixture owns have all been joined. Check the
  // server it owns rather than unrelated process threads (e.g. sanitizer).
  return weak_server.expired() ? 0 : 34;
}

// 40 = complete frame, 41 = cutoff frame; 42+ indicate a broken fixture or
// failure to stop/close. The outcome is printed by the parent test.
int run_stalled_response_child(const std::string& path) {
  std::cerr<<"phase stalled-start\n"<<std::flush;
  ProbeHandler handler;
  handler.large_query = true;
  ABCIServer server(&handler, path);
  if (!server.start()) return 42;
  int peer = connect_peer(path);
  if (peer < 0) return 43;
  int receive_buffer = 4096;
  if (::setsockopt(peer, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer)) != 0) return 44;

  abci::Request request;
  request.mutable_query();
  if (!send_request(peer, request)) return 45;
  if (!wait_fd(peer, POLLIN, std::chrono::steady_clock::now() + 1s)) return 46;
  uint8_t first = 0;
  if (::recv(peer, &first, 1, MSG_PEEK | MSG_DONTWAIT) != 1) return 47;

  std::cerr<<"phase response-readable\n"<<std::flush;
  std::atomic<bool> stop_invoked{false};
  bool stopped = false;
  std::chrono::steady_clock::duration stop_elapsed{};
  std::thread stopper([&] {
    const auto begin = std::chrono::steady_clock::now();
    std::cerr<<"phase stopper-entered\n"<<std::flush;
    stop_invoked = true;
    stopped = server.stop();
    stop_elapsed = std::chrono::steady_clock::now() - begin;
  });
  auto invoked_deadline = std::chrono::steady_clock::now() + 1s;
  while (!stop_invoked && std::chrono::steady_clock::now() < invoked_deadline) {
    std::this_thread::sleep_for(1ms);
  }
  std::vector<int> probes;
  bool acceptor_closed = false;
  const auto close_deadline = std::chrono::steady_clock::now() + 1s;
  while (std::chrono::steady_clock::now() < close_deadline && probes.size() < 8) {
    int result = probe_connect(path);
    if (result == -ECONNREFUSED) { acceptor_closed = true; break; }
    if (result >= 0) probes.push_back(result);
    std::this_thread::sleep_for(10ms);
  }
  // The client deliberately withholds reads beyond the two-second drain timer.
  std::this_thread::sleep_for(2300ms);
  std::cerr<<"phase joining-stopper\n"<<std::flush;
  stopper.join();
  std::cerr<<"phase stopper-joined ms="<<std::chrono::duration_cast<std::chrono::milliseconds>(stop_elapsed).count()<<"\n"<<std::flush;
  for (int fd : probes) ::close(fd);
  if (!stopped) return 48;
  if (!acceptor_closed) return 54;
  // Bound the shutdown itself separately from the fixture's waits and the
  // post-stop read used to classify a complete versus cut-off response.
  if (stop_elapsed > 4s) return 55;

  std::vector<uint8_t> bytes;
  bytes.reserve(256 * 1024);
  const auto read_deadline = std::chrono::steady_clock::now() + 2s;
  bool saw_eof = false;
  while (std::chrono::steady_clock::now() < read_deadline && bytes.size() < 16 * 1024 * 1024) {
    if (!wait_fd(peer, POLLIN, read_deadline)) break;
    uint8_t chunk[65536];
    ssize_t n = ::recv(peer, chunk, sizeof(chunk), 0);
    if (n == 0) { saw_eof = true; break; }
    if (n < 0) return 49;
    bytes.insert(bytes.end(), chunk, chunk + n);
  }
  ::close(peer);
  if (!saw_eof) return 50;

  uint64_t declared = 0;
  size_t prefix = 0;
  bool prefix_done = false;
  for (int shift = 0; shift < 35 && prefix < bytes.size(); shift += 7) {
    uint8_t byte = bytes[prefix++];
    declared |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if (!(byte & 0x80)) { prefix_done = true; break; }
  }
  if (!prefix_done) return 41;
  if (declared < 8 * 1024 * 1024 || declared > 16 * 1024 * 1024) return 51;
  if (bytes.size() - prefix < declared) return 41;
  if (bytes.size() - prefix != declared) return 52;
  abci::Response response;
  if (!response.ParseFromArray(bytes.data() + prefix, static_cast<int>(declared)) ||
      !response.has_query() || response.query().value().size() != 8 * 1024 * 1024) return 53;
  return 40;
}

int run_blocked_commit_handshake_child(const std::string& path) {
  ProbeHandler handler;
  handler.block_commit = true;
  ABCIServer server(&handler, path);
  if (!server.start()) return 60;
  int peer = connect_peer(path);
  if (peer < 0) return 61;
  abci::Request echo;
  echo.mutable_echo()->set_message("overlap-ready");
  abci::Response echo_response;
  if (!send_request(peer, echo) || !read_response(peer, echo_response) ||
      !echo_response.has_echo() || echo_response.echo().message() != "overlap-ready") return 62;

  abci::Request commit;
  commit.mutable_commit();
  if (!send_request(peer, commit)) return 63;
  {
    std::unique_lock lock(handler.mutex);
    if (!handler.cv.wait_for(lock, 1s, [&] { return handler.entered_commit; })) return 64;
  }

  std::thread stopper([&] { server.stop(); });
  std::vector<int> probes;
  bool acceptor_closed = false;
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (std::chrono::steady_clock::now() < deadline && probes.size() < 8) {
    int result = probe_connect(path);
    if (result == -ECONNREFUSED) { acceptor_closed = true; break; }
    if (result >= 0) probes.push_back(result);
    std::this_thread::sleep_for(10ms);
  }
  // Release on every path so a failed handshake cannot strand the stopper.
  {
    std::lock_guard lock(handler.mutex);
    handler.release_commit = true;
  }
  handler.cv.notify_all();
  abci::Response committed;
  const bool response_ok = read_response(peer, committed) && committed.has_commit() &&
                           committed.commit().retain_height() == 771;
  stopper.join();
  for (int fd : probes) ::close(fd);
  const bool eof = peer_eof(peer);
  ::close(peer);
  if (!acceptor_closed) return 65;
  if (!response_ok) return 66;
  if (!eof || handler.commit_count != 1 || server.running() || server.stop()) return 67;
  return 0;
}

// Four callbacks hold every posted io_context::run() worker until released.
// Each then throws through process_request(). Stop must still run posted close
// callbacks, yield EOF, and release the net server after caller ownership drops.
int run_throwing_handlers_child(const std::string& path) {
  ProbeHandler handler;
  handler.throw_echo = true;
  auto server = std::make_shared<ABCINetServer>(&handler, path);
  std::weak_ptr<ABCINetServer> weak_server = server;
  if (!server->start()) ::_exit(70);

  std::vector<int> peers;
  for (int i = 0; i < 4; ++i) {
    int fd = connect_peer(path);
    if (fd < 0) ::_exit(71);
    peers.push_back(fd);
    abci::Request request;
    request.mutable_echo()->set_message("throwing-worker-" + std::to_string(i));
    if (!send_request(fd, request)) ::_exit(72);
  }
  {
    std::unique_lock lock(handler.mutex);
    if (!handler.cv.wait_for(lock, 1s, [&] { return handler.echo_entered == 4; })) {
      // This is a fixture failure: no claim that the four-worker path ran.
      ::_exit(73);
    }
    handler.release_echo = true;
  }
  handler.cv.notify_all();

  const auto failed_deadline = std::chrono::steady_clock::now() + 1s;
  while (server->running() && std::chrono::steady_clock::now() < failed_deadline) {
    std::this_thread::sleep_for(1ms);
  }
  // Capture failure state before stop(), which itself makes running() false.
  const bool failure_latched = !server->running();
  server->stop();
  server.reset();
  const bool expired = weak_server.expired();
  bool all_eof = true;
  for (int fd : peers) {
    if (!peer_eof(fd)) { all_eof = false; break; }
  }
  for (int fd : peers) ::close(fd);
  // 81: no failure latch, 82: retained server, 84: peer remained open.
  // Combinations preserve all observed failures in a single child status.
  const int failures = (failure_latched ? 0 : 1) |
                       (expired ? 0 : 2) |
                       (all_eof ? 0 : 4);
  return failures ? 80 + failures : 0;
}

int run_truly_silent_child(const std::string& path) {
  ProbeHandler handler;auto server=std::make_shared<ABCINetServer>(&handler,path);
  const std::weak_ptr<ABCINetServer> weak=server;
  if(!server->start()) return 101;
  const int silent=connect_peer(path),control=connect_peer(path);
  if(silent<0 || control<0) return 102;
  abci::Request request;request.mutable_echo()->set_message("accepted-after-silent");
  abci::Response response;
  if(!send_request(control,request) || !read_response(control,response) ||
     !response.has_echo() || response.echo().message()!="accepted-after-silent") return 103;
  std::cerr<<"phase truly-silent-accepted\n"<<std::flush;
  const auto begin=std::chrono::steady_clock::now();server->stop();
  const auto elapsed=std::chrono::steady_clock::now()-begin;
  const bool closed=peer_eof(silent) && peer_eof(control);
  ::close(silent);::close(control);
  if(!closed || server->running()) return 105;
  server->stop();server.reset();
  if(elapsed>2s || !weak.expired()) return 106;
  std::cerr<<"phase truly-silent-stopped\n"<<std::flush;return 0;
}

int run_concurrent_stop_child(const std::string& path) {
  ProbeHandler handler;handler.block_commit=true;
  auto server=std::make_shared<ABCINetServer>(&handler,path);
  if(!server->start()) return 111;
  const int peer=connect_peer(path);if(peer<0) return 112;
  abci::Request request;request.mutable_commit();if(!send_request(peer,request)) return 113;
  {std::unique_lock lock(handler.mutex);
   if(!handler.cv.wait_for(lock,1s,[&]{return handler.entered_commit;})) return 114;}
  std::atomic<bool> firstDone=false,secondDone=false;
  std::thread first([&]{server->stop();firstDone=true;});
  const auto deadline=std::chrono::steady_clock::now()+1s;
  while(server->running() && std::chrono::steady_clock::now()<deadline) std::this_thread::sleep_for(1ms);
  std::thread second([&]{server->stop();secondDone=true;});
  std::this_thread::sleep_for(30ms);
  const bool returnedEarly=firstDone || secondDone;
  {std::lock_guard lock(handler.mutex);handler.release_commit=true;}handler.cv.notify_all();
  abci::Response response;const bool received=read_response(peer,response) &&
    response.has_commit() && response.commit().retain_height()==771;
  first.join();second.join();const bool closed=peer_eof(peer);::close(peer);
  const std::weak_ptr<ABCINetServer> weak=server;server.reset();
  if(returnedEarly) return 115;
  if(!received || !closed || !firstDone || !secondDone || !weak.expired()) return 116;
  return 0;
}

// Child return values distinguish fixture/setup failures from an actual stop failure.
// The parent alone enforces the wall-clock watchdog and always reaps the child.
int run_child(const std::string& path, int scenario) {
  if (scenario == 5) return run_direct_close_child(path);
  if (scenario == 6) return run_stalled_response_child(path);
  if (scenario == 7) return run_blocked_commit_handshake_child(path);
  if (scenario == 8) return run_throwing_handlers_child(path);
  if (scenario == 9) return run_truly_silent_child(path);
  if (scenario == 10) return run_concurrent_stop_child(path);
  const size_t threads_before = thread_count();
  ProbeHandler handler;
  ABCIServer server(&handler, path);
  if (!server.start()) return 11;
  int fd = connect_peer(path);
  if (fd < 0) return 12;

  abci::Request echo;
  echo.mutable_echo()->set_message("accepted-before-stop");
  abci::Response answer;
  if (!send_request(fd, echo) || !read_response(fd, answer) ||
      !answer.has_echo() || answer.echo().message() != "accepted-before-stop") return 13;

  if (scenario == 2) {
    ::shutdown(fd, SHUT_WR);
    // The peer may observe EOF only after server.stop(); EOF on the inbound
    // half alone is not a requirement for this server to close its socket.
  }

  if (scenario == 3 || scenario == 4) {
    handler.block_commit = true;
    abci::Request commit;
    commit.mutable_commit();
    if (!send_request(fd, commit)) return 15;
    {
      std::unique_lock lock(handler.mutex);
      if (!handler.cv.wait_for(lock, 1s, [&] { return handler.entered_commit; })) return 16;
    }
    if (scenario == 3) {
      // A healthy Commit response is observed before shutdown can cancel I/O.
      {
        std::lock_guard lock(handler.mutex);
        handler.release_commit = true;
      }
      handler.cv.notify_all();
      abci::Response committed;
      if (!read_response(fd, committed) || !committed.has_commit() ||
          committed.commit().retain_height() != 771) return 17;
    } else {
      // Stop waits for the handler's real Commit response before closing I/O.
      std::thread stopper([&] { server.stop(); });
      std::this_thread::sleep_for(50ms);
      {
        std::lock_guard lock(handler.mutex);
        handler.release_commit = true;
      }
      handler.cv.notify_all();
      abci::Response committed;
      const bool response_ok = read_response(fd, committed) && committed.has_commit() &&
                               committed.commit().retain_height() == 771;
      stopper.join();
      if (!response_ok || handler.commit_count != 1 || !peer_eof(fd)) return 18;
      ::close(fd);
      return server.running() || server.stop() || !threads_back_to(threads_before) ? 19 : 0;
    }
  }

  if (!server.stop()) return 20;
  if (!peer_eof(fd)) return 21;
  if (server.running() || server.stop() || !threads_back_to(threads_before)) return 22;
  ::close(fd);
  return 0;
}

struct ChildResult { bool timed_out; int status; };

ChildResult run_bounded(int scenario, std::chrono::steady_clock::duration timeout = 6s) {
  char directory[] = "/tmp/bdk-abci-test-XXXXXX";
  if (!::mkdtemp(directory)) return {false,90};
  const std::string path=std::string(directory)+"/abci.sock";
  const std::string output=std::string(directory)+"/child.log";
  const std::string statusPath=std::string(directory)+"/status";
  const int outputFd=::open(output.c_str(),O_CREAT|O_WRONLY|O_TRUNC,0600);
  if(outputFd<0) return {false,94};
  std::vector<std::string> envStrings;
  for(char** entry=::environ;*entry;++entry) envStrings.emplace_back(*entry);
  envStrings.push_back("BDK_ABCI_SCENARIO="+std::to_string(scenario));
  envStrings.push_back("BDK_ABCI_PATH="+path);
  std::vector<char*> environment;
  for(auto& value:envStrings) environment.push_back(value.data());
  environment.push_back(nullptr);
  char* const arguments[]={const_cast<char*>("/proc/self/exe"),
    const_cast<char*>("[.abci-shutdown-worker]"),nullptr};
  const pid_t pid=::fork();
  if(pid==0) {
    ::dup2(outputFd,STDOUT_FILENO);::dup2(outputFd,STDERR_FILENO);
    if(::chdir(directory)!=0) ::_exit(126);
    for(int fd=3;fd<1024;++fd) ::close(fd);
    ::execve("/proc/self/exe",arguments,environment.data());
    ::_exit(127);
  }
  ::close(outputFd);
  if(pid<0) {std::filesystem::remove_all(directory);return {false,91};}
  int status=0;bool timedOut=true;
  const auto deadline=std::chrono::steady_clock::now()+timeout;
  while(std::chrono::steady_clock::now()<deadline) {
    const pid_t got=::waitpid(pid,&status,WNOHANG);
    if(got==pid) {timedOut=false;break;}
    if(got<0 && errno!=EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if(timedOut) {
    ::kill(pid,SIGKILL);
    while(::waitpid(pid,&status,0)<0 && errno==EINTR) {}
  }
  std::ifstream log(output);std::ostringstream text;text<<log.rdbuf();
  std::filesystem::create_directories("abci_shutdown-child-evidence");
  std::ofstream saved("abci_shutdown-child-evidence/scenario-"+std::to_string(scenario)+".log");
  saved<<text.str();saved.close();
  // Retain server diagnostics and the worker's outcome before cleaning its
  // disposable home, including watchdog and sanitizer failure paths.
  for(const auto& entry:std::filesystem::directory_iterator(directory)) {
    const auto name=entry.path().filename().string();
    if(entry.is_regular_file() && (name.starts_with("bdk.log") || name=="status")) {
      std::filesystem::copy_file(entry.path(),std::filesystem::path("abci_shutdown-child-evidence")/
        ("scenario-"+std::to_string(scenario)+"-"+name),std::filesystem::copy_options::overwrite_existing);
    }
  }
  INFO("child phase log: "<<text.str());
  int result=92;
  if(timedOut) result=93;
  else if(WIFEXITED(status) && WEXITSTATUS(status)==0) {
    std::ifstream receipt(statusPath);if(!(receipt>>result)) result=95;
  }
  std::filesystem::remove_all(directory);
  return {timedOut,result};
}

} // namespace

TEST_CASE("ABCI shutdown closes a silent accepted peer", "[unit][net][abci-shutdown]") {
  const auto result = run_bounded(1);
  INFO("silent-peer child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI shutdown after peer EOF", "[unit][net][abci-shutdown]") {
  const auto result = run_bounded(2);
  INFO("peer-EOF child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI Commit response survives controlled handler release", "[unit][net][abci-shutdown]") {
  const auto result = run_bounded(3);
  INFO("Commit child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI shutdown drains a released in-flight handler", "[unit][net][abci-shutdown]") {
  const auto result = run_bounded(4);
  INFO("in-flight child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI session concurrent close releases a silent peer", "[unit][net][abci-shutdown]") {
  const auto result = run_bounded(5);
  INFO("direct-close child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI stalled response has bounded shutdown", "[unit][net][abci-drain][abci-active][abci-shutdown]") {
  const auto result = run_bounded(6, 10s);
  std::cerr << "ABCI stalled response outcome: status=" << result.status
            << " watchdog=" << result.timed_out << " (40=complete, 41=cutoff)\n";
  REQUIRE_FALSE(result.timed_out);
  REQUIRE((result.status == 40 || result.status == 41));
}

TEST_CASE("ABCI Commit completes after stop closes acceptor", "[unit][net][abci-overlap][abci-active][abci-shutdown]") {
  const auto result = run_bounded(7, 6s);
  INFO("acceptor-close handshake child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI shutdown drains four throwing handlers", "[unit][net][abci-throw][abci-active][abci-shutdown]") {
  const auto result = run_bounded(8, 6s);
  INFO("four-throw child status=" << result.status << ", watchdog=" << result.timed_out);
  REQUIRE_FALSE(result.timed_out);
  REQUIRE(result.status == 0);
}

TEST_CASE("ABCI shutdown worker uses a fresh process and normal sanitizer exit", "[.abci-shutdown-worker]") {
  const char* scenario=std::getenv("BDK_ABCI_SCENARIO");
  const char* path=std::getenv("BDK_ABCI_PATH");
  REQUIRE(scenario!=nullptr);REQUIRE(path!=nullptr);
  const int number=std::stoi(scenario);
  std::cerr<<"phase worker-start scenario="<<number<<"\n"<<std::flush;
  const int result=run_child(path,number);
  std::cerr<<"phase worker-finished result="<<result<<"\n"<<std::flush;
  {std::ofstream receipt(std::filesystem::path(path).parent_path()/"status");
   receipt<<result<<'\n';receipt.flush();REQUIRE(receipt.good());}
  REQUIRE((result==0 || (number==6 && (result==40 || result==41))));
}

TEST_CASE("ABCI shutdown cancels a peer that never sends any bytes", "[regression][abci-shutdown]") {
  const auto result=run_bounded(9);
  INFO("no-byte peer status="<<result.status<<", watchdog="<<result.timed_out);
  REQUIRE_FALSE(result.timed_out);REQUIRE(result.status==0);
}

TEST_CASE("Concurrent ABCI stop callers both await controlled handler drain", "[regression][abci-shutdown]") {
  const auto result=run_bounded(10);
  INFO("concurrent-stop status="<<result.status<<", watchdog="<<result.timed_out);
  REQUIRE_FALSE(result.timed_out);REQUIRE(result.status==0);
}
