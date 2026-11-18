#include "bins/faucet-api/src/faucetmanager.h"
#include "bins/network-sim/src/httpclient.h"
#include "libs/catch2/catch_amalgamated.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;

namespace {

struct LoopbackListener {
  net::io_context io;
  tcp::acceptor acceptor{io, {net::ip::address_v4::loopback(), 0}};

  auto endpoint() const {
    const auto bound = acceptor.local_endpoint();
    return std::pair{bound.address().to_v4(), bound.port()};
  }
};

void reportTerminateAsChildFailure() {
  std::set_terminate([] { std::_Exit(97); });
}

void checkChild(const char* name) {
  using namespace std::chrono_literals;
  char binary[] = "utility-tests";
  char* argv[]{binary, const_cast<char*>(name), nullptr};
  pid_t child{};
  REQUIRE(posix_spawn(&child, "/proc/self/exe", nullptr, nullptr, argv, environ) == 0);
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  int status{};
  while (std::chrono::steady_clock::now() < deadline) {
    const auto waited = waitpid(child, &status, WNOHANG);
    if (waited == child) {
      CAPTURE(name, status);
      REQUIRE(WIFEXITED(status));
      CHECK(WEXITSTATUS(status) == 0);
      return;
    }
    REQUIRE((waited == 0 || errno == EINTR));
    std::this_thread::sleep_for(10ms);
  }

  kill(child, SIGKILL);
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  FAIL("Cleanup child exceeded its deadline: " << name);
}

} // namespace

TEST_CASE("Utility child destroys an unstarted manager", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  LoopbackListener listener;
  Faucet::Manager manager({}, 1, listener.endpoint(), 0);
}

TEST_CASE("Utility child unwinds an unstarted manager", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  LoopbackListener listener;
  struct SetupError {};
  const auto unwind = [&] {
    Faucet::Manager manager({}, 1, listener.endpoint(), 0);
    throw SetupError{};
  };
  CHECK_THROWS_AS(unwind(), SetupError);
}

TEST_CASE("Utility child handles manager setup connection failure", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  LoopbackListener listener;
  const PrivKey dummy(Hash(uint256_t(7)));
  Faucet::Manager manager({WorkerAccount(dummy)}, 1, listener.endpoint(), 0);
  listener.acceptor.close();
  CHECK_THROWS(manager.setup());
}

TEST_CASE("Utility child joins a started worker during destruction", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  LoopbackListener listener;
  const auto endpoint = listener.endpoint();
  Faucet::Manager manager({}, 1, endpoint, 0);
  Faucet::FaucetWorker worker(manager, endpoint);
  worker.start();
}

TEST_CASE("Utility child observes client close errors outside destruction", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  LoopbackListener listener;
  HTTPSyncClient client("127.0.0.1", std::to_string(listener.endpoint().second));
  CHECK_NOTHROW(client.close());
  CHECK_THROWS(client.close());
}

TEST_CASE("Utility child handles client constructor connection failure", "[.utility-client-child]") {
  reportTerminateAsChildFailure();
  net::io_context io;
  tcp::socket reserved(io, tcp::v4());
  reserved.bind({net::ip::address_v4::loopback(), 0});
  CHECK_THROWS(HTTPSyncClient("127.0.0.1", std::to_string(reserved.local_endpoint().port())));
}

TEST_CASE("Utility client and worker cleanup completes in watched local children",
          "[utility-client-lifetime]") {
  SECTION("never started") { checkChild("Utility child destroys an unstarted manager"); }
  SECTION("unwinding") { checkChild("Utility child unwinds an unstarted manager"); }
  SECTION("failed manager setup") { checkChild("Utility child handles manager setup connection failure"); }
  SECTION("started worker") { checkChild("Utility child joins a started worker during destruction"); }
  SECTION("explicit close") { checkChild("Utility child observes client close errors outside destruction"); }
  SECTION("failed client connect") { checkChild("Utility child handles client constructor connection failure"); }
}
