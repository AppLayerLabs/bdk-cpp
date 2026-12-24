/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// When the consensus driver of a node
// fails for good, the daemon must stop with an error code. It kept running: it
// answered RPC requests from its last state, applied no more blocks, and no
// service manager could see that it had to be restarted.
//
// The daemon registers a handler at the node. The handler asks the daemon's
// signal receiver for a stop, and the daemon then exits with an error code.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/blockchain.h"
#include "core/comet.h"

#include "../sdktestsuite.hpp"
#include "src/bins/daemon-stop-signals.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#include <sys/wait.h>
#include <unistd.h>

namespace consensus_stop {

using namespace std::chrono_literals;

// Both functions are new, so the test must also compile without them.
template <typename Chain> void setHandler(Chain& chain, std::function<void()> handler) {
  if constexpr (requires { chain.setConsensusFailureHandler(handler); }) {
    chain.setConsensusFailureHandler(std::move(handler));
  } else {
    FAIL("the node tells nobody that its consensus driver has failed");
  }
}

template <typename Signals> constexpr bool canRequestStop = requires { Signals::requestStop(); };

template <typename Signals> void requestStop() {
  if constexpr (canRequestStop<Signals>) Signals::requestStop();
}

template <typename Condition> bool waitFor(Condition condition) {
  for (int i = 0; i < 1'000; ++i) {
    if (condition()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

// Runs `body` in a child process with a time limit and returns its exit code.
template <typename Body> int inChild(Body body) {
  const pid_t child = fork();
  REQUIRE(child != -1);
  if (child == 0) {
    alarm(20);
    try {
      _exit(body());
    } catch (...) {
      _exit(100);
    }
  }
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  return WEXITSTATUS(status);
}

} // namespace consensus_stop

TEST_CASE("The daemon is told once that the consensus driver has failed",
          "[regression][consensus-stop]") {
  using namespace consensus_stop;
  std::atomic<int> calls = 0;
  std::atomic<int> lateCalls = 0;
  const std::string root = SDKTestSuite::createTestDumpPath("consensusFailed");
  // The driver cannot use this port, so it ends with an error before it starts CometBFT.
  const Options options = SDKTestSuite::getOptionsForTest(
    root, false, "", -1, -1, 0, 1, {}, 0, 1000, "1s", "0s", -1, {}, "", "",
    json{{"config.toml", {{"p2p", {{"laddr", "tcp://0.0.0.0:bad"}}}}}});
  Blockchain chain(options, root);
  setHandler(chain, [&calls] { ++calls; });
  CHECK(calls.load() == 0);

  REQUIRE(chain.comet().start());
  const bool failed = waitFor([&] { return chain.comet().getState() == CometState::TERMINATED; });
  REQUIRE(failed);
  const bool told = waitFor([&] { return calls.load() != 0; });
  CHECK(told);

  // The driver can fail before the daemon registers its handler.
  setHandler(chain, [&lateCalls] { ++lateCalls; });
  CHECK(lateCalls.load() == 1);

  // Stopping the failed node is not one more failure.
  CHECK(chain.comet().stop());
  CHECK(chain.comet().getState() == CometState::STOPPED);
  setHandler(chain, [&lateCalls] { ++lateCalls; });
  CHECK(calls.load() == 1);
  CHECK(lateCalls.load() == 1);
}

TEST_CASE("A normal stop is not reported as a consensus failure",
          "[regression][consensus-stop]") {
  using namespace consensus_stop;
  std::atomic<int> calls = 0;
  const std::string root = SDKTestSuite::createTestDumpPath("consensusStopped");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  setHandler(chain, [&calls] { ++calls; });

  chain.comet().setPauseState(CometState::CONFIGURED);
  REQUIRE(chain.comet().start());
  REQUIRE(chain.comet().waitPauseState(20'000).empty());
  CHECK(chain.comet().stop());
  CHECK(chain.comet().getState() == CometState::STOPPED);
  CHECK(calls.load() == 0);

  // Every other step of the driver is silent as well.
  for (int state = 0; state < static_cast<int>(CometState::TERMINATED); ++state) {
    chain.cometStateTransition(static_cast<CometState>(state), CometState::RUNNING);
  }
  CHECK(calls.load() == 0);
  chain.cometStateTransition(CometState::TERMINATED, CometState::RUNNING);
  CHECK(calls.load() == 1);
}

TEST_CASE("The daemon can stop itself with an error code",
          "[regression][consensus-stop]") {
  using namespace consensus_stop;
  using Signals = bdk::DaemonStopSignals;
  if (!canRequestStop<Signals>) FAIL("the daemon can only be stopped by a signal from outside");

  // The receiver takes over the signals of its process, so use child processes.
  // A request from another thread, like the consensus driver makes it.
  const int fromThread = inChild([] {
    Signals signals;
    if (signals.code() != 0 || signals.token().stop_requested()) return 1;
    std::thread driver([] { requestStop<Signals>(); });
    const int received = signals.wait();
    driver.join();
    if (received >= 0) return 2;
    if (signals.code() >= 0) return 3;
    // Work that is still starting is cancelled too.
    return waitFor([&] { return signals.token().stop_requested(); }) ? 0 : 4;
  });
  CHECK(fromThread == 0);

  // A request before the daemon waits is not lost, and a second one changes nothing.
  const int early = inChild([] {
    Signals signals;
    requestStop<Signals>();
    requestStop<Signals>();
    if (!waitFor([&] { return signals.code() != 0; })) return 1;
    return signals.wait() < 0 ? 0 : 2;
  });
  CHECK(early == 0);

  // A signal of the operator is still reported as that signal.
  const int operatorStop = inChild([] {
    Signals signals;
    if (raise(SIGTERM) != 0) return 1;
    return signals.wait() == SIGTERM ? 0 : 2;
  });
  CHECK(operatorStop == 0);
}
