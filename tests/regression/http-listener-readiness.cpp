/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for the readiness of the HTTP listener.
//
// Before the fix, HTTPServer::start() returned void and launched an async run()
// that constructed the listener. open/set_option/bind/listen errors only logged,
// the accept loop re-armed on every error (including permanent errors such as
// bad_descriptor from a closed acceptor), and running() reported future validity
// alone. A node therefore advertised itself as started even when its HTTP port
// was unusable, and an occupied loopback port produced an accept spin / log
// flood.
//
// The oracles below exercise real product code paths:
//   * the listener factory seam forces each of open/set_option/bind/listen to
//     fail and checks HTTPServer::start() reports the failure;
//   * the listener accept-failure handling is driven directly and observed via
//     the accept-arm counter (permanent error => no re-arm, transient => retry,
//     normal stop => no failure);
//   * a real occupied loopback port must fail promptly with running() == false;
//   * a fresh HTTPServer on the freed port must serve a real HTTP request;
//   * Blockchain::start() with an injected failing HTTP starter must roll the
//     started_ flag back and throw DynamicException within a bounded timeout.
//
// The translation unit also compiles against the old code: the new APIs are
// reached through compile-time feature detection and every failing case falls
// back to a real occupied-port scenario that fails behaviorally on the unfixed
// tree because running() there reports future validity alone.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/blockchain.h"
#include "net/http/httpserver.h"
#include "net/http/httplistener.h"
#include "net/http/noderpcinterface.h"
#include "utils/dynamicexception.h"

#include "../sdktestsuite.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>

namespace {

namespace net = boost::asio;
using tcp = net::ip::tcp;
using Clock = std::chrono::steady_clock;

// Minimal RPC implementor: the readiness oracles never need a real method body.
class StubRPC final : public NodeRPCInterface {
  public:
    json web3_clientVersion(const json&) override { return json::object(); }
    json web3_sha3(const json&) override { return json::object(); }
    json net_version(const json&) override { return json::object(); }
    json net_listening(const json&) override { return json::object(); }
    json eth_protocolVersion(const json&) override { return json::object(); }
    json net_peerCount(const json&) override { return json::object(); }
    json eth_getBlockByHash(const json&) override { return json::object(); }
    json eth_getBlockByNumber(const json&) override { return json::object(); }
    json eth_getBlockTransactionCountByHash(const json&) override { return json::object(); }
    json eth_getBlockTransactionCountByNumber(const json&) override { return json::object(); }
    json eth_chainId(const json&) override { return json::object(); }
    json eth_syncing(const json&) override { return json::object(); }
    json eth_coinbase(const json&) override { return json::object(); }
    json eth_blockNumber(const json&) override { return json::object(); }
    json eth_call(const json&) override { return json::object(); }
    json eth_estimateGas(const json&) override { return json::object(); }
    json eth_gasPrice(const json&) override { return json::object(); }
    json eth_feeHistory(const json&) override { return json::object(); }
    json eth_getLogs(const json&) override { return json::object(); }
    json eth_getBalance(const json&) override { return json::object(); }
    json eth_getTransactionCount(const json&) override { return json::object(); }
    json eth_getCode(const json&) override { return json::object(); }
    json eth_sendRawTransaction(const json&) override { return json::object(); }
    json eth_getTransactionByHash(const json&) override { return json::object(); }
    json eth_getTransactionByBlockHashAndIndex(const json&) override { return json::object(); }
    json eth_getTransactionByBlockNumberAndIndex(const json&) override { return json::object(); }
    json eth_getTransactionReceipt(const json&) override { return json::object(); }
    json eth_getUncleByBlockHashAndIndex(const json&) override { return json::object(); }
    json eth_maxPriorityFeePerGas(const json&) override { return json::object(); }
    json debug_traceBlockByNumber(const json&) override { return json::object(); }
    json debug_traceTransaction(const json&) override { return json::object(); }
    json txpool_content(const json&) override { return json::object(); }
};

unsigned short pickFreePort() {
  net::io_context ioc;
  tcp::acceptor acceptor(ioc, tcp::endpoint(tcp::v4(), 0));
  const unsigned short port = acceptor.local_endpoint().port();
  boost::system::error_code ec;
  acceptor.close(ec);
  return port;
}

/// The exact factory type added to HTTPServer (fixed tree only).
using ListenerFactory = std::function<std::shared_ptr<HTTPListener>(
  net::io_context&, const tcp::endpoint&,
  const std::shared_ptr<const std::string>&, NodeRPCInterface&
)>;

// ------------------------------------------------------------------
// Compile-time feature detection: this TU builds against both trees.
// ------------------------------------------------------------------

template <class T>
concept HasListenerFactory = requires(
  unsigned short port, StubRPC& rpc, ListenerFactory factory
) {
  T(port, rpc, std::string("id"), factory);
};

template <class T>
concept HasBoolStart = requires(T& server) {
  { server.start() } -> std::same_as<bool>;
};

template <class T>
concept HasStarted = requires(const T& chain) {
  { chain.started() } -> std::convertible_to<bool>;
};

template <class T>
concept HasHttpStartFn = requires(const Options& options, std::function<bool()> fn) {
  T(options, std::string("id"), false, fn);
};

template <class T>
concept HasSetupStageCtor = requires(
  net::io_context& ioc, const tcp::endpoint& ep,
  const std::shared_ptr<const std::string>& docroot, NodeRPCInterface& rpc
) {
  T(ioc, ep, docroot, rpc, 1);
};

template <class T>
concept HasListenerObservability = requires(T& listener, const T& constListener, boost::system::error_code ec) {
  { constListener.setupOk() } -> std::convertible_to<bool>;
  { constListener.failed() } -> std::convertible_to<bool>;
  { constListener.listening() } -> std::convertible_to<bool>;
  { constListener.acceptArmCount() } -> std::convertible_to<unsigned>;
  { constListener.transientAcceptErrors() } -> std::convertible_to<unsigned>;
  listener.injectAcceptErrorForTest(ec);
};

// ------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------

/// Start a server, reporting the real bounded result when the tree has one.
/// The unfixed fallback reports future validity alone, which is the defect.
template <class ServerT>
bool startServer(ServerT& server) {
  if constexpr (HasBoolStart<ServerT>) {
    return server.start();
  } else {
    server.start();
    return server.running();
  }
}

/// Fallback used when the fixed-tree seams are absent. Exercises the same
/// defect through a real bind failure on an occupied loopback port: the
/// unfixed server advertises running() although the listener cannot bind.
void runBaselineHttpFallback() {
  StubRPC rpc;
  net::io_context ioc;
  tcp::acceptor blocker(ioc, tcp::endpoint(tcp::v4(), 0));
  const unsigned short port = blocker.local_endpoint().port();
  HTTPServer server(port, rpc, "baseline-fallback");
  const bool started = startServer(server);
  CHECK_FALSE(started);
  CHECK_FALSE(server.running());
  server.stop();
}

/// Build a listener factory that forces a setup stage failure (1=open,
/// 2=set_option, 3=bind, 4=listen) through the production listener path.
template <class ListenerT>
ListenerFactory makeForcingFactory(int stage) {
  if constexpr (HasSetupStageCtor<ListenerT>) {
    return [stage](
      net::io_context& ioc, const tcp::endpoint& ep,
      const std::shared_ptr<const std::string>& docroot, NodeRPCInterface& rpc
    ) -> std::shared_ptr<HTTPListener> {
      return std::make_shared<ListenerT>(ioc, ep, docroot, rpc, stage);
    };
  } else {
    (void)stage;
    return {};
  }
}

/// POST a JSON-RPC body over loopback, returning the raw HTTP response.
/// Returns an empty string if the server never answers within the deadline.
std::string httpPost(unsigned short port, const std::string& body) {
  net::io_context ioc;
  tcp::socket sock(ioc);
  boost::system::error_code ec;
  const auto connectDeadline = Clock::now() + std::chrono::seconds(10);
  while (true) {
    sock.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port), ec);
    if (!ec) break;
    if (Clock::now() >= connectDeadline) return std::string();
    sock.close(ec);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  const std::string request =
    "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
    "Connection: close\r\nContent-Length: " + std::to_string(body.size()) +
    "\r\n\r\n" + body;
  net::write(sock, net::buffer(request), ec);
  if (ec) return std::string();

  sock.non_blocking(true, ec);
  std::string response;
  std::array<char, 4096> buf{};
  const auto readDeadline = Clock::now() + std::chrono::seconds(10);
  while (Clock::now() < readDeadline) {
    const std::size_t n = sock.read_some(net::buffer(buf), ec);
    if (n > 0) response.append(buf.data(), n);
    if (ec == net::error::eof) break;
    if (ec == net::error::would_block || ec == net::error::try_again) {
      ec.clear();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    if (ec) break;
  }
  return response;
}

/// Drive one server through every forced listener setup stage.
template <class ServerT, class ListenerT>
void runStageOracle() {
  if constexpr (HasListenerFactory<ServerT> && HasBoolStart<ServerT> && HasSetupStageCtor<ListenerT>) {
    for (int stage = 1; stage <= 4; ++stage) {
      StubRPC rpc;
      const unsigned short port = pickFreePort();
      ServerT server(port, rpc, "setup-stage", makeForcingFactory<ListenerT>(stage));
      CHECK_FALSE(server.start());
      CHECK_FALSE(server.running());
      server.stop();
    }
  } else {
    runBaselineHttpFallback();
  }
}

/// Observe permanent/transient/normal-stop accept error handling.
template <class ListenerT>
void runListenerClassifierOracle() {
  if constexpr (HasListenerObservability<ListenerT>) {
    StubRPC rpc;
    const auto docroot = std::make_shared<const std::string>(".");

    // Permanent error: the listener must stop re-arming and flag the failure.
    {
      net::io_context ioc;
      auto listener = std::make_shared<ListenerT>(
        ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), pickFreePort()), docroot, rpc
      );
      REQUIRE(listener->setupOk());
      listener->start();
      REQUIRE(listener->listening());
      const unsigned arms = listener->acceptArmCount();
      listener->injectAcceptErrorForTest(net::error::bad_descriptor);
      CHECK(listener->failed());
      CHECK_FALSE(listener->listening());
      std::thread pump([&ioc] { ioc.run(); });
      std::this_thread::sleep_for(std::chrono::milliseconds(400));
      ioc.stop();
      pump.join();
      CHECK(listener->acceptArmCount() == arms);
      listener->stop();
    }

    // Transient error: the bounded retry must re-arm without failing.
    {
      net::io_context ioc;
      auto listener = std::make_shared<ListenerT>(
        ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), pickFreePort()), docroot, rpc
      );
      REQUIRE(listener->setupOk());
      listener->start();
      const unsigned arms = listener->acceptArmCount();
      listener->injectAcceptErrorForTest(net::error::connection_reset);
      CHECK_FALSE(listener->failed());
      CHECK(listener->transientAcceptErrors() == 1u);
      std::thread pump([&ioc] { ioc.run(); });
      const auto deadline = Clock::now() + std::chrono::seconds(5);
      while (listener->acceptArmCount() <= arms && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      CHECK(listener->acceptArmCount() > arms);
      CHECK_FALSE(listener->failed());
      ioc.stop();
      pump.join();
      listener->stop();
    }

    // Normal stop: a cancelled accept on a live listener is neither a failure
    // nor a re-arm. A fresh listener is used so stopped_ does not short-circuit
    // the operation_aborted branch of the production classifier.
    {
      net::io_context ioc;
      auto listener = std::make_shared<ListenerT>(
        ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), pickFreePort()), docroot, rpc
      );
      REQUIRE(listener->setupOk());
      listener->start();
      REQUIRE(listener->listening());
      const unsigned stoppedArms = listener->acceptArmCount();
      listener->injectAcceptErrorForTest(net::error::operation_aborted);
      CHECK_FALSE(listener->failed());
      CHECK(listener->acceptArmCount() == stoppedArms);
      listener->stop();
    }
  } else {
    runBaselineHttpFallback();
  }
}

std::string makeTestDir(const std::string& name) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::temp_directory_path() /
    ("bdk-http-listener-" + name + "-" + std::to_string(stamp));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

/// A failing HTTP start must abort Blockchain::start() and roll started_ back.
template <class ChainT, class HttpServerT>
void runBlockchainRollbackOracle() {
  if constexpr (HasHttpStartFn<ChainT> && HasStarted<ChainT> && HasSetupStageCtor<HTTPListener>) {
    const std::string dir = makeTestDir("blockchain-rollback");
    const int p2pPort = SDKTestSuite::getTestPort();
    const int rpcPort = SDKTestSuite::getTestPort();
    const Options options = SDKTestSuite::getOptionsForTest(
      dir, false, "", p2pPort, rpcPort, 0, 1, {}, 0
    );

    StubRPC rpc;
    net::io_context ioc;
    tcp::acceptor blocker(ioc, tcp::endpoint(tcp::v4(), 0));
    const unsigned short httpPort = blocker.local_endpoint().port();
    // Real HTTPServer whose listener bind is forced to fail (stage 3).
    // HttpServerT is a template parameter so this translation unit also compiles
    // against the old code (whose HTTPServer has no factory constructor and
    // whose start() returns void); the fixed-tree instantiation uses HTTPServer.
    HttpServerT http(httpPort, rpc, "blockchain-rollback", makeForcingFactory<HTTPListener>(3));

    std::atomic<bool> starterCalled{false};
    ChainT chain(options, dir, false, [&http, &starterCalled]() -> bool {
      starterCalled.store(true);
      return startServer(http);
    });
    CHECK_FALSE(chain.started());

    auto fut = std::async(std::launch::async, [&chain] { chain.start(); });
    const bool bounded = fut.wait_for(std::chrono::seconds(15)) == std::future_status::ready;
    REQUIRE(bounded);
    CHECK(starterCalled.load());

    bool threw = false;
    try {
      fut.get();
    } catch (const DynamicException&) {
      threw = true;
    }
    CHECK(threw);
    CHECK_FALSE(chain.started());
  } else {
    runBaselineHttpFallback();
  }
}

}  // namespace

TEST_CASE(
  "HTTP listener setup failures propagate through HTTPServer::start()",
  "[http-listener-readiness][http-listener-setup-stages]"
) {
  runStageOracle<HTTPServer, HTTPListener>();
}

TEST_CASE(
  "HTTP listener permanent accept errors stop rearming while transients recover",
  "[http-listener-readiness][http-listener-accept-classifier]"
) {
  runListenerClassifierOracle<HTTPListener>();
}

TEST_CASE(
  "Occupied loopback port fails HTTP startup promptly",
  "[http-listener-readiness][http-listener-occupied-port]"
) {
  StubRPC rpc;
  net::io_context ioc;
  tcp::acceptor blocker(ioc, tcp::endpoint(tcp::v4(), 0));
  const unsigned short port = blocker.local_endpoint().port();

  HTTPServer server(port, rpc, "occupied-port");
  const auto begin = Clock::now();
  const bool started = startServer(server);
  const auto elapsed = Clock::now() - begin;

  CHECK_FALSE(started);
  CHECK_FALSE(server.running());
  CHECK(elapsed < std::chrono::seconds(5));
  server.stop();
}

TEST_CASE(
  "Freed loopback port is served by a fresh HTTPServer instance",
  "[http-listener-readiness][http-listener-fresh-port]"
) {
  StubRPC rpc;
  unsigned short port = 0;
  {
    net::io_context ioc;
    tcp::acceptor blocker(ioc, tcp::endpoint(tcp::v4(), 0));
    port = blocker.local_endpoint().port();

    HTTPServer occupied(port, rpc, "occupied-then-freed");
    CHECK_FALSE(startServer(occupied));
    CHECK_FALSE(occupied.running());
    occupied.stop();
  }

  HTTPServer fresh(port, rpc, "fresh-after-release");
  REQUIRE(startServer(fresh));
  REQUIRE(fresh.running());

  const std::string body =
    R"({"jsonrpc":"2.0","id":1,"method":"web3_clientVersion","params":[]})";
  const std::string response = httpPost(port, body);
  REQUIRE_FALSE(response.empty());
  CHECK(response.find("\"jsonrpc\"") != std::string::npos);

  fresh.stop();
  CHECK_FALSE(fresh.running());
}

TEST_CASE(
  "HTTPServer::start() reports bounded readiness",
  "[http-listener-readiness][http-listener-start-return]"
) {
  StubRPC rpc;
  const unsigned short port = pickFreePort();
  HTTPServer server(port, rpc, "start-return");
  const bool started = startServer(server);
  CHECK(started);
  CHECK(server.running());
  server.stop();
  CHECK_FALSE(server.running());
}

TEST_CASE(
  "Blockchain::start() rolls back when HTTP startup fails",
  "[http-listener-readiness][http-listener-blockchain-rollback]"
) {
  runBlockchainRollbackOracle<Blockchain, HTTPServer>();
}
