/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Small shared parts, each tested alone.
//
// The two HTTP tests at the end open loopback sockets. They have their own tag, so
// that a run without network can leave them out.
#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/executioncontext.h"
#include "contract/variables/safetuple.h"
#include "core/blockchain.h"
#include "net/http/httpclient.h"
#include "net/http/httplistener.h"
#include "net/http/httpserver.h"
#include "utils/options.h"
#include "utils/utils.h"
#include "../sdktestsuite.hpp"

#if __has_include("utils/writerprioritymutex.h")
#include "utils/writerprioritymutex.h"
#endif

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace Utilities {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// The lock between new blocks and simulations. An older version has the standard
// mutex at that place.
#if __has_include("utils/writerprioritymutex.h")
using PublicationMutex = WriterPriorityMutex;
#else
using PublicationMutex = std::shared_mutex;
#endif

// Waits until `done` is true, for `limit` at most.
template <typename Condition> bool waitFor(Condition done, std::chrono::milliseconds limit) {
  const auto deadline = Clock::now() + limit;
  while (!done()) {
    if (Clock::now() >= deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

// One thread that runs the network handlers. Stops at the end of the scope.
struct NetworkThread {
  net::io_context& context;
  std::thread thread;

  explicit NetworkThread(net::io_context& ioc) : context(ioc), thread([&ioc] { ioc.run(); }) {}
  ~NetworkThread() {
    context.stop();
    thread.join();
  }
  NetworkThread(const NetworkThread&) = delete;
  NetworkThread& operator=(const NetworkThread&) = delete;
};

tcp::endpoint loopback(uint16_t port) { return {net::ip::make_address("127.0.0.1"), port}; }

} // namespace Utilities

// With the standard mutex, eth_call requests that overlap could keep a new
// block out for as long as they came.
TEST_CASE("A writer that waits goes before later readers",
          "[regression][writer-priority]") {
  using namespace Utilities;
  PublicationMutex mutex;

  SECTION("readers share the lock") {
    std::shared_lock first(mutex);
    auto second = std::async(std::launch::async, [&] { std::shared_lock lock(mutex); });
    CHECK(second.wait_for(5s) == std::future_status::ready);
    first.unlock();
    second.get();
  }

  SECTION("readers that follow each other without a gap do not keep a writer out") {
    std::atomic<unsigned> entries{0};
    std::atomic<bool> stop{false};
    const auto read = [&] {
      while (!stop) {
        std::shared_lock lock(mutex);
        // Leave only after another reader came in, so the lock is never free. After
        // 200 ms nobody can come in, because a writer waits.
        const unsigned mine = ++entries;
        (void)waitFor([&] { return stop || entries != mine; }, 200ms);
      }
    };
    std::thread one(read);
    std::thread two(read);
    const bool overlapping = waitFor([&] { return entries >= 10; }, 10s);
    auto writer = std::async(std::launch::async, [&] { std::unique_lock lock(mutex); });
    const auto result = writer.wait_for(3s);
    stop = true;
    one.join();
    two.join();
    writer.get();
    CHECK(overlapping);
    CHECK(result == std::future_status::ready);
  }

  SECTION("a writer is alone") {
    std::unique_lock writing(mutex);
    auto reader = std::async(std::launch::async, [&] { std::shared_lock lock(mutex); });
    auto writer = std::async(std::launch::async, [&] { std::unique_lock lock(mutex); });
    CHECK(reader.wait_for(100ms) == std::future_status::timeout);
    CHECK(writer.wait_for(100ms) == std::future_status::timeout);
    writing.unlock();
    CHECK(reader.wait_for(5s) == std::future_status::ready);
    CHECK(writer.wait_for(5s) == std::future_status::ready);
  }
}

// 70000 became port 4464 and 0 became a random port, without any message.
TEST_CASE("An HTTP port outside 1 to 65535 is refused at startup",
          "[regression][http-port]") {
  using namespace Utilities;
  const std::string root = SDKTestSuite::createTestDumpPath("nodeHttpPort");
  REQUIRE(SDKTestSuite::getOptionsForTest(root).toFile());
  const std::string path = root + "/options.json";
  const json original = Utils::readJson(path);
  const auto writePort = [&](uint64_t port) {
    json changed = original;
    changed["httpPort"] = port;
    std::ofstream(path) << changed.dump(2);
  };

  for (const uint64_t port : {uint64_t(0), uint64_t(65'536), uint64_t(70'000), uint64_t(4'294'975'376)}) {
    INFO("port " << port);
    writePort(port);
    CHECK_THROWS_WITH(Options::fromFile(root), Catch::Matchers::ContainsSubstring("httpPort")
      && Catch::Matchers::ContainsSubstring(std::to_string(port)));
  }
  for (const uint64_t port : {uint64_t(1), uint64_t(65'535)}) {
    INFO("port " << port);
    writePort(port);
    const Options loaded = Options::fromFile(root);
    CHECK(uint64_t(loaded.getHttpPort()) == port);
  }
}

// systemd stops a service with SIGTERM. The log called it an unknown signal.
TEST_CASE("The log names the normal stop signal",
          "[regression][signal-name]") {
  CHECK(Utils::getSignalName(SIGTERM) == "SIGTERM (15)");
  CHECK(Utils::getSignalName(SIGINT) == "SIGINT (2)");
}

// After a failed transaction the source of the move stayed empty, so the
// contract lost a value that the transaction must not change.
TEST_CASE("A reverted SafeTuple move gives the source its value back",
          "[regression][safetuple-move]") {
  // Long enough to be moved, not copied.
  const std::string sourceText = "the text of the source, much longer than a short string";
  const std::string targetText = "the text of the target, much longer than a short string";
  SafeTuple<std::string, uint256_t> source(std::make_tuple(sourceText, uint256_t(7)));
  SafeTuple<std::string, uint256_t> target(std::make_tuple(targetText, uint256_t(9)));

  target = std::move(source);
  CHECK(std::get<0>(target.raw()) == sourceText);
  CHECK(std::get<1>(target.raw()) == uint256_t(7));

  SECTION("revert") {
    source.revert();
    target.revert();
    CHECK(std::get<0>(source.raw()) == sourceText);
    CHECK(std::get<1>(source.raw()) == uint256_t(7));
    CHECK(std::get<0>(target.raw()) == targetText);
    CHECK(std::get<1>(target.raw()) == uint256_t(9));
  }

  SECTION("commit") {
    source.commit();
    target.commit();
    // Nothing is left to restore.
    target.revert();
    CHECK(std::get<0>(target.raw()) == sourceText);
    CHECK(std::get<1>(target.raw()) == uint256_t(7));
  }
}

// The flag was the wrong way round. For a log without topics, reading its
// selector then used memory after the end of the empty list.
TEST_CASE("Only an EVM log without topics is anonymous",
          "[regression][anonymous-log]") {
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto context = ExecutionContext::Builder()
    .accounts(accounts).storage(storage).contracts(contracts).evmContracts(code)
    .blockGasLimit(0).blockNumber(0).blockTimestamp(0).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(0)).txGasPrice(uint256_t(0)).build();
  const Address emitter(Hex::toBytes("0xa0000000000000000000000000000000000000e2"));
  const Bytes data{0x01, 0x02};
  const Hash topic(uint256_t(77));

  context.addEvent(emitter, View<Bytes>(data), std::vector<Hash>{});
  context.addEvent(emitter, View<Bytes>(data), std::vector<Hash>{topic});
  REQUIRE(context.getEvents().size() == 2);
  const Event& withoutTopics = context.getEvents()[0];
  const Event& withTopic = context.getEvents()[1];

  CHECK_FALSE(withTopic.isAnonymous());
  CHECK(withTopic.getSelector() == topic);
  REQUIRE(withoutTopics.isAnonymous()); // Without the flag the next call is not safe.
  CHECK(withoutTopics.getSelector() == Hash());
}

// The acceptor was closed while another thread could still use it. That race
// has no fixed result, so only a ThreadSanitizer build can show the old error. This
// test keeps the new order of the stop steps working.
TEST_CASE("The HTTP server stops quickly and starts again with clients connected",
          "[regression][http-server]") {
  using namespace Utilities;
  const std::string root = SDKTestSuite::createTestDumpPath("httpStop");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root); // Not started: only its HTTP server runs.
  const auto endpoint = loopback(options.getHttpPort());
  const std::string request = R"({"jsonrpc":"2.0","id":1,"method":"eth_chainId","params":[]})";

  for (int round = 1; round <= 3; ++round) {
    INFO("round " << round);
    REQUIRE(chain.http().start());
    HTTPSyncClient idle(endpoint, 2s); // Connected, but never sends a request.
    HTTPSyncClient client(endpoint, 2s);
    CHECK(json::parse(client.makeHTTPRequest(request)).at("result") == "0x1f90");

    // New clients arrive all the time, also during the stop.
    std::atomic<bool> finished{false};
    std::atomic<unsigned> arrived{0};
    std::thread arriving([&] {
      while (!finished) {
        try {
          HTTPSyncClient visitor(endpoint, 200ms);
          ++arrived;
        } catch (const std::exception&) {
          // Refused, because the server has stopped.
        }
        std::this_thread::sleep_for(1ms);
      }
    });
    const bool someArrived = waitFor([&] { return arrived >= 5; }, 5s);
    const auto begin = Clock::now();
    chain.http().stop();
    const auto took = Clock::now() - begin;
    finished = true;
    arriving.join();
    CHECK(someArrived);
    CHECK(took < 5s); // An idle client may stay connected for much longer.
    CHECK_FALSE(chain.http().running());
  }
}

// The pause after an error grew with all errors since the start of the node.
// After five of them, each later error closed the port for 1.6 seconds.
TEST_CASE("An accepted connection resets the pause after accept errors",
          "[regression][http-server]") {
  using namespace Utilities;
  const std::string root = SDKTestSuite::createTestDumpPath("acceptPause");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain(options, root);
  const auto endpoint = loopback(options.getHttpPort());

  net::io_context ioc;
  const auto listener = std::make_shared<HTTPListener>(
    ioc, endpoint, std::make_shared<const std::string>("."), chain);
  REQUIRE(listener->setupOk());
  listener->start();
  {
    const NetworkThread network(ioc);
    // Runs `errors` failed accepts on the network thread. Returns the number of
    // accept calls that the listener had made until then.
    const auto failAccepts = [&](int errors) {
      const auto work = std::make_shared<std::packaged_task<unsigned()>>([&listener, errors] {
        for (int i = 0; i < errors; ++i) listener->injectAcceptErrorForTest(net::error::connection_reset);
        return listener->acceptArmCount();
      });
      auto calls = work->get_future();
      net::post(ioc, [work] { (*work)(); });
      return calls.get();
    };

    const unsigned afterFive = failAccepts(5);
    // The first accept call still waits, so a client can connect at once.
    HTTPSyncClient client(endpoint, 2s);
    CHECK(waitFor([&] { return listener->acceptArmCount() > afterFive; }, 1s));

    const unsigned afterOneMore = failAccepts(1);
    // The pause is 100 ms again.
    CHECK(waitFor([&] { return listener->acceptArmCount() > afterOneMore; }, 1s));
  }
  listener->stop();
}
