#include "bins/faucet-api/src/faucetmanager.h"
#include "libs/BS_thread_pool_light.hpp"
#include "libs/catch2/catch_amalgamated.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <vector>

namespace {

Address fixtureRecipient(std::size_t number) {
  Bytes bytes(20, 0);
  bytes[18] = static_cast<Byte>(number >> 8);
  bytes[19] = static_cast<Byte>(number);
  return Address(bytes);
}

} // namespace

TEST_CASE("Faucet queue retains each admitted recipient through completion", "[faucet-admission]") {
  Faucet::DripQueue queue;
  constexpr std::size_t capacity = 256;
  static_assert(Faucet::DripQueue::maxPending == capacity);
  std::vector<Address> accepted;
  for (std::size_t i = 0; i < capacity; ++i) {
    auto recipient = fixtureRecipient(i + 1);
    REQUIRE(queue.tryPush(recipient));
    accepted.push_back(recipient);
  }

  const auto next = fixtureRecipient(capacity + 1);
  CHECK_FALSE(queue.tryPush(next));
  const auto active = queue.takeBatch(2);
  REQUIRE((active == std::vector<Address>{accepted[0], accepted[1]}));
  CHECK_FALSE(queue.tryPush(next));
  queue.complete(1);
  REQUIRE(queue.tryPush(next));
  CHECK_FALSE(queue.tryPush(fixtureRecipient(capacity + 2)));
  queue.complete(1);

  accepted.erase(accepted.begin(), accepted.begin() + 2);
  accepted.push_back(next);
  const auto remainder = queue.takeBatch(capacity);
  REQUIRE(remainder == accepted);
  queue.complete(remainder.size());
  CHECK(queue.takeBatch(1).empty());
  CHECK(queue.tryPush(next));
}

TEST_CASE("Faucet RPC reports queue saturation with its request identifier", "[faucet-admission]") {
  net::io_context io;
  const auto loopback = net::ip::address_v4::loopback();
  tcp::acceptor upstream(io, {loopback, 0});
  Faucet::Manager faucet({}, 1, {loopback, upstream.local_endpoint().port()}, 0);
  json request = {
    {"jsonrpc", "2.0"},
    {"id", "capacity-check"},
    {"method", "dripToAddress"},
    {"params", json::array({fixtureRecipient(1).hex(true).get()})}
  };
  const auto first = json::parse(Faucet::parseJsonRpcRequest(request.dump(), faucet));
  REQUIRE(first.at("result") == "0x1");
  for (std::size_t i = 1; i < Faucet::DripQueue::maxPending; ++i) {
    REQUIRE(faucet.dripToAddress(fixtureRecipient(i + 1)));
  }

  request["params"] = json::array({fixtureRecipient(Faucet::DripQueue::maxPending + 1).hex(true).get()});
  const auto response = json::parse(Faucet::parseJsonRpcRequest(request.dump(), faucet));
  CHECK(response.at("id") == "capacity-check");
  CHECK(response.at("error").at("code") == -32000);
  CHECK_FALSE(response.contains("result"));
}

TEST_CASE("Thread pool waits for queued work and joins completed tasks", "[faucet-admission]") {
  using namespace std::chrono_literals;
  std::atomic<unsigned> completed = 0;
  {
    BS::thread_pool_light pool(1);
    std::promise<void> firstStarted;
    std::promise<void> finishFirst;
    auto started = firstStarted.get_future();
    auto finish = finishFirst.get_future();
    pool.push_task([&] {
      firstStarted.set_value();
      finish.wait();
      ++completed;
    });
    const auto firstStatus = started.wait_for(2s);

    pool.push_task([&] { ++completed; });
    auto waiter = std::async(std::launch::async, [&] {
      pool.wait_for_tasks();
      return completed.load();
    });
    const auto pendingStatus = waiter.wait_for(0ms);
    finishFirst.set_value();

    CHECK(firstStatus == std::future_status::ready);
    CHECK(pendingStatus == std::future_status::timeout);
    CHECK(waiter.get() == 2);
    pool.push_task([&] { ++completed; });
  }
  CHECK(completed.load() == 3);
}
