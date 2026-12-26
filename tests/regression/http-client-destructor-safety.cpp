/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the safety of the HTTP client destructor.
//
// HTTPSyncClient::close() reports shutdown errors by throwing, while the class
// destructor is noexcept and historically called close() directly. A repeated
// shutdown (prior explicit close), a peer reset, or an earlier request error
// therefore lets an exception escape the noexcept destructor, which calls
// std::terminate().
//
// The failure is observed in-process: a terminate handler longjmps back to the
// scenario that armed it. This deliberately avoids forking or exiting inside
// Catch2 (a forked child inherits the reporter and duplicated the JUnit
// document in an earlier attempt). After the first observed termination the
// process still has an exception in flight that was never unwound, so the test
// records the failure and stops instead of touching more clients.
//
// Every scenario uses loopback TCP sockets, so this translation unit must be
// selected as its own network-related serial check, never on the socket-free
// parallel run.

#include "libs/catch2/catch_amalgamated.hpp"

#include "net/http/httpclient.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

std::jmp_buf g_terminateJump;
bool g_terminateArmed = false;
std::terminate_handler g_previousHandler = nullptr;

// Terminate handler used by completedWithoutTerminate(). It only ever jumps
// back to the frame that armed it; an unexpected termination still aborts.
[[noreturn]] void onTerminate() {
  if (g_terminateArmed) {
    g_terminateArmed = false;
    std::longjmp(g_terminateJump, 1);
  }
  std::abort();
}

// Runs scenario() with a terminate handler installed. Returns true when the
// scenario finished without reaching std::terminate(); false when the handler
// jumped back here, i.e. the baseline destructor bug was reproduced.
bool completedWithoutTerminate(const std::function<void()>& scenario) {
  g_previousHandler = std::set_terminate(&onTerminate);
  g_terminateArmed = true;
  if (setjmp(g_terminateJump) == 0) {
    try {
      scenario();
    } catch (...) {
      // Do not leave the handler armed for an unwinding caller.
      g_terminateArmed = false;
      std::set_terminate(g_previousHandler);
      throw;
    }
    g_terminateArmed = false;
    std::set_terminate(g_previousHandler);
    return true;
  }
  // std::terminate() was reached and onTerminate() jumped back to this frame.
  g_terminateArmed = false;
  std::set_terminate(g_previousHandler);
  return false;
}

enum class ServerMode {
  ServeOneRequest,  // answer one POST with "ok" and keep the socket open
  AcceptAndHold,    // accept and hold the connection open
  AcceptThenReset,  // accept, then close with SO_LINGER{1,0} (TCP RST)
};

int makeListener(std::uint16_t& port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  const int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  // Bound accept() so a stuck fixture cannot hang the suite.
  timeval acceptTimeout{5, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &acceptTimeout, sizeof(acceptTimeout));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  if (::listen(fd, 4) != 0) {
    ::close(fd);
    return -1;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return -1;
  }
  port = ntohs(addr.sin_port);
  return fd;
}

void serve(int listener, ServerMode mode) {
  const int conn = ::accept(listener, nullptr, nullptr);
  if (conn < 0) {
    ::close(listener);
    return;
  }
  // Accepted sockets do not reliably inherit SO_RCVTIMEO; bound the drain.
  timeval connTimeout{3, 0};
  ::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &connTimeout, sizeof(connTimeout));
  char buf[256];
  if (mode == ServerMode::ServeOneRequest) {
    std::string received;
    while (received.find("\r\n\r\n") == std::string::npos) {
      const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
      if (n <= 0) break;
      received.append(buf, static_cast<std::size_t>(n));
    }
    static const char response[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Length: 2\r\n"
      "Connection: keep-alive\r\n"
      "\r\n"
      "ok";
    (void)::send(conn, response, sizeof(response) - 1, MSG_NOSIGNAL);
    // Drain until the client's destructor closes the socket.
    while (::recv(conn, buf, sizeof(buf), 0) > 0) {}
    ::close(conn);
  } else if (mode == ServerMode::AcceptAndHold) {
    while (::recv(conn, buf, sizeof(buf), 0) > 0) {}
    ::close(conn);
  } else {
    const linger resetOnClose{1, 0};  // close() sends RST instead of FIN
    ::setsockopt(conn, SOL_SOCKET, SO_LINGER, &resetOnClose, sizeof(resetOnClose));
    ::close(conn);
  }
  ::close(listener);
}

struct ThreadJoiner {
  explicit ThreadJoiner(std::thread& t) : thread(t) {}
  ~ThreadJoiner() {
    if (thread.joinable()) thread.join();
  }
  std::thread& thread;
};

}  // namespace

TEST_CASE("HTTP sync client destruction is noexcept on shutdown errors",
          "[regression-http-client-destructor-safety]") {
  using Scenario = std::function<bool(std::uint16_t)>;

  auto withServer = [](ServerMode mode, const Scenario& body) {
    std::uint16_t port = 0;
    const int listener = makeListener(port);
    REQUIRE(listener >= 0);
    std::thread server(serve, listener, mode);
    ThreadJoiner joiner(server);
    const bool completed = body(port);
    server.join();
    return completed;
  };

  // Positive control: a healthy request and a normal destruction still work.
  const bool healthyOk = withServer(ServerMode::ServeOneRequest,
    [](std::uint16_t port) {
      return completedWithoutTerminate([port] {
        HTTPSyncClient client("127.0.0.1", std::to_string(port));
        CHECK(client.makeHTTPRequest("{}") == "ok");
      });
    });
  CHECK(healthyOk);

  // Explicit close() still reports the repeated-shutdown error, and the
  // destructor then repeats that shutdown without terminating.
  bool firstCloseSucceeded = false;
  bool secondCloseThrew = false;
  const bool repeatedCloseOk = withServer(ServerMode::AcceptAndHold,
    [&](std::uint16_t port) {
      return completedWithoutTerminate([&] {
        HTTPSyncClient client("127.0.0.1", std::to_string(port));
        try {
          client.close();
          firstCloseSucceeded = true;
        } catch (...) {
        }
        try {
          client.close();
        } catch (...) {
          secondCloseThrew = true;
        }
      });
    });
  CHECK(firstCloseSucceeded);
  CHECK(secondCloseThrew);
  CHECK(repeatedCloseOk);
  if (!repeatedCloseOk) return;

  // Destructor repeats a shutdown that an explicit close() already performed.
  const bool priorCloseOk = withServer(ServerMode::AcceptAndHold,
    [](std::uint16_t port) {
      return completedWithoutTerminate([port] {
        HTTPSyncClient client("127.0.0.1", std::to_string(port));
        client.close();
      });
    });
  CHECK(priorCloseOk);
  if (!priorCloseOk) return;

  // Destructor runs after the peer reset the connection.
  const bool peerResetOk = withServer(ServerMode::AcceptThenReset,
    [](std::uint16_t port) {
      return completedWithoutTerminate([port] {
        HTTPSyncClient client("127.0.0.1", std::to_string(port));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
      });
    });
  CHECK(peerResetOk);
  if (!peerResetOk) return;

  // Destructor runs while another exception unwinds the stack.
  bool unwound = false;
  const bool unwindOk = withServer(ServerMode::AcceptAndHold,
    [&](std::uint16_t port) {
      return completedWithoutTerminate([&] {
        try {
          HTTPSyncClient client("127.0.0.1", std::to_string(port));
          client.close();
          throw std::runtime_error("unwind");
        } catch (const std::runtime_error&) {
          unwound = true;
        }
      });
    });
  CHECK(unwindOk);
  CHECK(unwound);
}
