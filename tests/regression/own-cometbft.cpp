// SPDX-License-Identifier: MIT
//
// When two
// nodes on one machine use the same CometBFT RPC port, the CometBFT of the second node
// ends at once. The second node did not see it, because the CometBFT of the first node
// answered on the port: it took over the block height of the other node and kept
// running without ever getting a block.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/blockchain.h"
#include "core/comet.h"

#include "../sdktestsuite.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <unistd.h>

namespace OwnCometBFT {

using namespace std::chrono_literals;

struct Node : Blockchain {
  std::atomic<int> heightsOfCometBFT = 0;
  std::atomic<int> errors = 0;

  Node(const std::string& name, int rpcPort, int p2pPort)
    : Blockchain(SDKTestSuite::getOptionsForTest(SDKTestSuite::createTestDumpPath(name), false, "", p2pPort, rpcPort,
                                                 0, 1, {}, 0, 1000, "250ms", "250ms"), name) {}
  ~Node() override { comet_.stop(); }

  void currentCometBFTHeight(const uint64_t height, const json& lastBlock) override {
    ++heightsOfCometBFT;
    Blockchain::currentCometBFTHeight(height, lastBlock);
  }

  void cometStateTransition(const CometState newState, const CometState oldState) override {
    if (newState == CometState::TERMINATED) ++errors;
    Blockchain::cometStateTransition(newState, oldState);
  }
};

template <typename Condition> bool waitFor(Condition condition) {
  for (int i = 0; i < 6'000; ++i) {
    if (condition()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

// The node has done everything before the start of its first CometBFT, so it waits for the port now.
void requireWaitingForPort(Node& node) {
  const bool hasNodeId = waitFor([&] { return !node.comet().getNodeID().empty(); });
  REQUIRE(hasNodeId);
  std::this_thread::sleep_for(2s);
  REQUIRE(node.comet().getState() == CometState::INSPECTING_COMET);
}

// The first node still builds blocks.
void requireNewBlocks(Node& node) {
  const auto before = node.state().getHeight();
  const bool more = waitFor([&] { return node.state().getHeight() >= before + 2; });
  REQUIRE(more);
  const bool running = waitFor([&] { return node.comet().getState() == CometState::RUNNING; });
  CHECK(running);
}

void checkStopped(Node& node, CometError code, const std::string& reason) {
  const bool stopped = waitFor([&] { return node.comet().getState() == CometState::TERMINATED; });
  REQUIRE(stopped);
  INFO(node.comet().getErrorStr());
  CHECK_FALSE(node.comet().getStatus());
  CHECK(node.comet().getErrorCode() == code);
  CHECK(node.comet().getErrorStr().find(reason) != std::string::npos);
}

std::string portInUse(int port) { return "already uses the cometbft RPC port " + std::to_string(port); }

// The process of the CometBFT that this test program started for a node.
pid_t cometBFTOf(const std::string& name) {
  for (const auto& entry : std::filesystem::directory_iterator("/proc")) {
    std::ifstream stat(entry.path() / "stat"), arguments(entry.path() / "cmdline");
    std::string pid, program, state, parent;
    stat >> pid >> program >> state >> parent;
    const std::string line((std::istreambuf_iterator<char>(arguments)), {});
    if (parent == std::to_string(::getpid()) && line.find("/" + name + "/comet") != std::string::npos) return std::stoi(pid);
  }
  return 0;
}

} // namespace OwnCometBFT

TEST_CASE("A node ends when another node already uses its CometBFT RPC port",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  Node first("portFirst", port, -1);
  REQUIRE(first.comet().start());
  requireNewBlocks(first);

  Node second("portSecond", port, -1);
  REQUIRE(second.comet().start());
  checkStopped(second, CometError::RUN, portInUse(port));
  // It did not ask the other node for its blocks.
  CHECK(second.heightsOfCometBFT == 0);
  requireNewBlocks(first);
}

TEST_CASE("A node ends when another node takes its CometBFT RPC port during the start",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  // The second node has looked at its own blocks and has not started its CometBFT yet.
  Node second("startSecond", port, -1);
  second.comet().setPauseState(CometState::INSPECTED_COMET);
  REQUIRE(second.comet().start());
  REQUIRE(second.comet().waitPauseState(20'000).empty());

  Node first("startFirst", port, -1);
  REQUIRE(first.comet().start());
  requireNewBlocks(first);

  second.comet().setPauseState();
  checkStopped(second, CometError::RUN, portInUse(port));
  requireNewBlocks(first);
}

TEST_CASE("A node ends when its CometBFT dies and another node takes the RPC port",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  Node second("deadSecond", port, -1);
  second.comet().setPauseState(CometState::TESTED_COMET);
  REQUIRE(second.comet().start());
  REQUIRE(second.comet().waitPauseState(20'000).empty());
  const pid_t cometBFT = cometBFTOf("deadSecond");
  REQUIRE(cometBFT > 0);
  REQUIRE(::kill(cometBFT, SIGKILL) == 0);

  Node first("deadFirst", port, -1);
  const bool portIsFree = waitFor([&] {
    boost::asio::io_context context;
    boost::asio::ip::tcp::socket socket(context);
    boost::system::error_code ec;
    socket.connect({boost::asio::ip::address_v4::loopback(), static_cast<uint16_t>(port)}, ec);
    return bool(ec);
  });
  REQUIRE(portIsFree);
  REQUIRE(first.comet().start());
  requireNewBlocks(first);

  second.comet().setPauseState();
  checkStopped(second, CometError::RPC_TIMEOUT, "cometbft has stopped");
  requireNewBlocks(first);
}

TEST_CASE("Only one of two nodes that start together gets the CometBFT RPC port",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  Node one("togetherOne", port, -1), two("togetherTwo", port, -1);
  REQUIRE(one.comet().start());
  REQUIRE(two.comet().start());
  const auto ended = [](Node& node) { return node.comet().getState() == CometState::TERMINATED; };
  const bool oneOfThem = waitFor([&] { return ended(one) || ended(two); });
  REQUIRE(oneOfThem);
  requireNewBlocks(ended(one) ? two : one);
  CHECK(ended(one) != ended(two));
}

TEST_CASE("A node waits for a CometBFT RPC port that is just being closed",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  boost::asio::io_context context;
  boost::asio::ip::tcp::acceptor closing(context, {boost::asio::ip::address_v4::loopback(), static_cast<uint16_t>(port)});
  Node node("cometPortClosing", port, -1);
  REQUIRE(node.comet().start());
  requireWaitingForPort(node);
  closing.close();
  requireNewBlocks(node);
}

TEST_CASE("A node that waits for its CometBFT RPC port can be stopped",
          "[regression][own-cometbft]") {
  using namespace OwnCometBFT;
  const int port = SDKTestSuite::getTestPort();
  boost::asio::io_context context;
  boost::asio::ip::tcp::acceptor other(context, {boost::asio::ip::address_v4::loopback(), static_cast<uint16_t>(port)});
  Node node("stopWaiting", port, -1);
  REQUIRE(node.comet().start());
  requireWaitingForPort(node);
  const auto begin = std::chrono::steady_clock::now();
  CHECK(node.comet().stop());
  CHECK(std::chrono::steady_clock::now() - begin < 5s);
  CHECK(node.comet().getState() == CometState::STOPPED);
  CHECK(node.errors == 0);
}
