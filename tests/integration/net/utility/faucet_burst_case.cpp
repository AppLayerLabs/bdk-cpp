#include "bins/faucet-api/src/faucetmanager.h"
#include "bins/faucet-api/src/httpsession.h"
#include "libs/catch2/catch_amalgamated.hpp"
#include "net/http/httpclient.h"
#include "SQLiteCpp/SQLiteCpp.h"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <set>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

constexpr uint64_t burstChain = 43;
constexpr std::size_t signerCount = 32;

#if defined(__SANITIZE_ADDRESS__)
// The sanitizer keeps freed memory in quarantine, so resident size says nothing here.
constexpr bool memoryIsMeaningful = false;
constexpr std::size_t refusedCalls = 40'000;
#else
constexpr bool memoryIsMeaningful = true;
constexpr std::size_t refusedCalls = 400'000;
#endif

std::string recipientHex(std::size_t number) {
  Bytes bytes(20, 0);
  bytes[0] = 0xbd;
  for (std::size_t i = 0; i < 4; ++i) bytes[19 - i] = static_cast<Byte>(number >> (8 * i));
  return Address(bytes).hex(true).get();
}

std::string dripRequest(std::size_t number) {
  return json{{"jsonrpc", "2.0"}, {"id", number}, {"method", "dripToAddress"},
              {"params", json::array({recipientHex(number)})}}.dump();
}

/// True for an accepted drip, false for a full queue. Any other answer is an error.
bool admitted(const std::string& body, std::size_t number) {
  const auto response = json::parse(body);
  if (response.at("id") != number) throw std::runtime_error("Response has a different identifier: " + body);
  if (response.contains("result") && response.at("result") == "0x1" && !response.contains("error")) return true;
  if (!response.contains("result") && response.at("error").at("code") == -32000) return false;
  throw std::runtime_error("Unexpected faucet response: " + body);
}

std::size_t residentBytes() {
  std::ifstream statm("/proc/self/statm");
  std::size_t total = 0;
  std::size_t resident = 0;
  statm >> total >> resident;
  return resident * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
}

template <typename Condition> bool eventually(std::chrono::seconds limit, Condition condition) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(20ms);
  }
  return true;
}

class BurstDir {
public:
  BurstDir() {
    auto name = (std::filesystem::temp_directory_path() / "bdk-faucet-burst-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) throw std::runtime_error("Could not create faucet test directory");
    path = name;
  }
  ~BurstDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  BurstDir(const BurstDir&) = delete;
  BurstDir& operator=(const BurstDir&) = delete;

  std::filesystem::path path;
};

/// Upstream node on loopback. It accepts every transaction and withholds each receipt until released.
class StalledUpstream {
public:
  struct Payment { std::string sender; std::string recipient; uint64_t nonce; };

  StalledUpstream() {
    net::co_spawn(io_, listen(), net::detached);
    thread_ = std::jthread([this] { io_.run(); });
  }
  ~StalledUpstream() { io_.stop(); }
  StalledUpstream(const StalledUpstream&) = delete;
  StalledUpstream& operator=(const StalledUpstream&) = delete;

  auto endpoint() const { return std::pair{net::ip::address_v4::loopback(), port_}; }
  void release() { released_ = true; }
  std::size_t stalledRequests() const { return stalled_; }
  std::vector<Payment> payments() {
    std::lock_guard lock(mutex_);
    return payments_;
  }

private:
  net::awaitable<void> listen() {
    while (true) {
      auto socket = co_await acceptor_.async_accept(net::use_awaitable);
      net::co_spawn(io_, session(std::move(socket)), net::detached);
    }
  }

  net::awaitable<void> session(tcp::socket socket) {
    beast::flat_buffer buffer;
    while (true) {
      http::request<http::string_body> request;
      co_await http::async_read(socket, buffer, request, net::use_awaitable);
      const auto call = json::parse(request.body());
      if (call.at("method") == "eth_getTransactionReceipt" && !released_) {
        ++stalled_;
        net::steady_timer timer(io_);
        while (!released_) {
          timer.expires_after(10ms);
          co_await timer.async_wait(net::use_awaitable);
        }
      }
      http::response<http::string_body> response{http::status::ok, 11};
      response.set(http::field::content_type, "application/json");
      response.body() = reply(call).dump();
      response.prepare_payload();
      co_await http::async_write(socket, response, net::use_awaitable);
    }
  }

  json reply(const json& call) {
    std::lock_guard lock(mutex_);
    const auto& method = call.at("method");
    const auto parameter = call.at("params").at(0).get<std::string>();
    json response{{"jsonrpc", "2.0"}, {"id", call.at("id")}, {"result", nullptr}};
    if (method == "eth_getTransactionCount") {
      response["result"] = Hex::fromBytes(Utils::uintToBytes(nonces_[parameter]), true).forRPC();
    } else if (method == "eth_sendRawTransaction") {
      const TxBlock tx(Hex::toBytes(parameter), burstChain);
      const auto hash = tx.hash().hex(true).get();
      const auto nonce = static_cast<uint64_t>(tx.getNonce());
      payments_.push_back({tx.getFrom().hex(true).get(), tx.getTo().hex(true).get(), nonce});
      sent_.emplace(hash, std::pair{payments_.back().sender, nonce});
      response["result"] = hash;
    } else if (const auto found = sent_.find(parameter); found != sent_.end()) {
      auto& nonce = nonces_[found->second.first];
      nonce = std::max(nonce, found->second.second + 1);
      response["result"] = {{"transactionHash", parameter}, {"status", "0x1"}};
    }
    return response;
  }

  net::io_context io_;
  tcp::acceptor acceptor_{io_, {net::ip::address_v4::loopback(), 0}};
  const unsigned short port_ = acceptor_.local_endpoint().port();
  std::atomic<bool> released_ = false;
  std::atomic<std::size_t> stalled_ = 0;
  std::mutex mutex_;
  std::map<std::string, uint64_t> nonces_;
  std::map<std::string, std::pair<std::string, uint64_t>> sent_;
  std::vector<Payment> payments_;
  std::jthread thread_;
};

/// The faucet's own HTTP sessions, listening on loopback only.
class FaucetFront {
public:
  explicit FaucetFront(Faucet::Manager& faucet) : faucet_(faucet) {
    accept();
    for (auto& thread : threads_) thread = std::jthread([this] { io_.run(); });
  }
  ~FaucetFront() { io_.stop(); }
  FaucetFront(const FaucetFront&) = delete;
  FaucetFront& operator=(const FaucetFront&) = delete;

  std::string port() const { return std::to_string(port_); }

private:
  void accept() {
    acceptor_.async_accept(net::make_strand(io_), [this](beast::error_code error, tcp::socket socket) {
      if (error) return;
      std::make_shared<Faucet::HTTPSession>(std::move(socket), root_, faucet_)->start();
      accept();
    });
  }

  Faucet::Manager& faucet_;
  net::io_context io_{4};
  tcp::acceptor acceptor_{io_, {net::ip::address_v4::loopback(), 0}};
  const unsigned short port_ = acceptor_.local_endpoint().port();
  const std::shared_ptr<const std::string> root_ = std::make_shared<const std::string>(".");
  std::array<std::jthread, 4> threads_;
};

} // namespace

TEST_CASE("Faucet burst with a stalled receipt stays bounded and pays each accepted drip once", "[faucet-burst]") {
  constexpr std::size_t clients = 4;
  constexpr std::size_t requestsPerClient = 1024;
  constexpr auto capacity = Faucet::DripQueue::maxPending;

  BurstDir temp;
  const auto journal = temp.path / "faucet.sqlite3";
  StalledUpstream upstream;
  std::vector<WorkerAccount> signers;
  for (std::size_t i = 0; i < signerCount; ++i) signers.emplace_back(PrivKey(Hash(uint256_t(1000 + i))));
  Faucet::Manager faucet(signers, burstChain, upstream.endpoint(), 0, journal);
  faucet.setup();
  std::set<std::string> accepted;

  {
    FaucetFront front(faucet);

    // Give every signer a drip before the worker starts, so that all of them
    // are sent before the first receipt stalls it.
    {
      HTTPSyncClient client("127.0.0.1", front.port());
      for (std::size_t number = 0; number < signerCount; ++number) {
        REQUIRE(admitted(client.makeHTTPRequest(dripRequest(number)), number));
        accepted.insert(recipientHex(number));
      }
    }
    Faucet::FaucetWorker worker(faucet, upstream.endpoint());
    worker.start();
    REQUIRE(eventually(60s, [&] {
      return upstream.stalledRequests() == 1 && upstream.payments().size() == signerCount;
    }));

    std::vector<std::future<std::vector<std::size_t>>> bursts;
    for (std::size_t i = 0; i < clients; ++i) {
      bursts.push_back(std::async(std::launch::async, [&front, i] {
        std::vector<std::size_t> taken;
        HTTPSyncClient client("127.0.0.1", front.port());
        for (std::size_t j = 0; j < requestsPerClient; ++j) {
          const auto number = 10'000 * (i + 1) + j;
          if (admitted(client.makeHTTPRequest(dripRequest(number)), number)) taken.push_back(number);
        }
        return taken;
      }));
    }
    for (auto& burst : bursts) {
      for (const auto number : burst.get()) accepted.insert(recipientHex(number));
    }
    CHECK(accepted.size() == capacity);
    CHECK(upstream.payments().size() == signerCount);

    // Keep asking while the receipt is stalled. The first calls warm the allocator.
    std::size_t lateAdmissions = 0;
    std::size_t before = 0;
    for (std::size_t i = 0; i < refusedCalls; ++i) {
      if (i == refusedCalls / 10) before = residentBytes();
      const auto number = 1'000'000 + i;
      if (admitted(Faucet::parseJsonRpcRequest(dripRequest(number), faucet), number)) ++lateAdmissions;
    }
    const auto after = residentBytes();
    const auto growth = after > before ? after - before : 0;
    std::cout << "FAUCET resident before " << before << " after " << after << " refused calls "
              << refusedCalls - lateAdmissions << " late admissions " << lateAdmissions << std::endl;
    CHECK(lateAdmissions == 0);
    if (memoryIsMeaningful) CHECK(growth < 4 * 1024 * 1024);
    // The rest of the test pays every accepted drip, which only ends if admission is bounded.
    REQUIRE(lateAdmissions == 0);
    REQUIRE(accepted.size() == capacity);

    // One retired drip is enough to admit again.
    upstream.release();
    constexpr std::size_t recovered = 5'000'000;
    REQUIRE(eventually(60s, [&] {
      return admitted(Faucet::parseJsonRpcRequest(dripRequest(recovered), faucet), recovered);
    }));
    accepted.insert(recipientHex(recovered));
    REQUIRE(eventually(120s, [&] { return upstream.payments().size() >= accepted.size(); }));

    // The journal row of a drip is cleared just before its place is released.
    REQUIRE(eventually(60s, [&] {
      try {
        SQLite::Database reader(journal.string(), SQLite::OPEN_READONLY);
        return reader.execAndGet("SELECT COUNT(*) FROM inflight").getInt() == 0;
      } catch (const SQLite::Exception&) {
        return false; // The worker is writing.
      }
    }));
  }

  // The worker has joined. Every accepted recipient was paid once and nobody else was.
  std::set<std::string> paid;
  std::map<std::string, std::set<uint64_t>> nonces;
  const auto payments = upstream.payments();
  for (const auto& payment : payments) {
    paid.insert(payment.recipient);
    nonces[payment.sender].insert(payment.nonce);
  }
  CHECK(payments.size() == accepted.size());
  CHECK(paid == accepted);
  for (const auto& [sender, used] : nonces) {
    INFO(sender);
    CHECK(*used.rbegin() + 1 == used.size());
  }

  // The whole capacity is available again, and not one place more.
  std::size_t reopened = 0;
  while (reopened <= capacity && faucet.dripToAddress(Address(Hex::toBytes(recipientHex(reopened))))) ++reopened;
  CHECK(reopened == capacity);
}

// ---------------------------------------------------------------------------
// Edge cases. They reuse the helpers above
// but test different boundaries: concurrent connections at the last free
// places, the queue's exact count under concurrent producers and a completing
// worker, and the place held by each failed or ambiguous upstream send.
// ---------------------------------------------------------------------------

#include <memory>
#include <optional>

namespace {

#if defined(__SANITIZE_ADDRESS__)
constexpr std::size_t edgeAttempts = 4'000;
#else
constexpr std::size_t edgeAttempts = 40'000;
#endif

Address numberedAddress(std::size_t number) { return Address(Hex::toBytes(recipientHex(number))); }

/// Upstream on loopback whose answer to each eth_sendRawTransaction follows a script.
/// A kept transaction gets a receipt at once; a rejected one is never known to it.
class ScriptedUpstream {
public:
  enum class Send { Accept, ErrorButKept, DropButKept, Reject };

  explicit ScriptedUpstream(std::vector<Send> script) : script_(std::move(script)) {
    net::co_spawn(io_, listen(), net::detached);
    thread_ = std::jthread([this] { io_.run(); });
  }
  ~ScriptedUpstream() { io_.stop(); }
  ScriptedUpstream(const ScriptedUpstream&) = delete;
  ScriptedUpstream& operator=(const ScriptedUpstream&) = delete;

  auto endpoint() const { return std::pair{net::ip::address_v4::loopback(), port_}; }

  std::size_t sendAttempts() {
    std::lock_guard lock(mutex_);
    return attempts_;
  }
  std::size_t receiptsServed() {
    std::lock_guard lock(mutex_);
    return served_.size();
  }
  /// Kept transactions per recipient.
  std::map<std::string, std::size_t> keptPerRecipient() {
    std::lock_guard lock(mutex_);
    return keptPerRecipient_;
  }
  std::vector<std::string> attemptedRecipients() {
    std::lock_guard lock(mutex_);
    return attemptedRecipients_;
  }

private:
  net::awaitable<void> listen() {
    while (true) {
      auto socket = co_await acceptor_.async_accept(net::use_awaitable);
      net::co_spawn(io_, session(std::move(socket)), net::detached);
    }
  }

  net::awaitable<void> session(tcp::socket socket) {
    beast::flat_buffer buffer;
    while (true) {
      http::request<http::string_body> request;
      co_await http::async_read(socket, buffer, request, net::use_awaitable);
      const auto answer = reply(json::parse(request.body()));
      if (!answer) co_return; // Drop the connection without an answer.
      http::response<http::string_body> response{http::status::ok, 11};
      response.set(http::field::content_type, "application/json");
      response.body() = answer->dump();
      response.prepare_payload();
      co_await http::async_write(socket, response, net::use_awaitable);
    }
  }

  std::optional<json> reply(const json& call) {
    std::lock_guard lock(mutex_);
    const auto& method = call.at("method");
    const auto parameter = call.at("params").at(0).get<std::string>();
    json response{{"jsonrpc", "2.0"}, {"id", call.at("id")}, {"result", nullptr}};
    if (method == "eth_getTransactionCount") {
      response["result"] = Hex::fromBytes(Utils::uintToBytes(nonces_[parameter]), true).forRPC();
    } else if (method == "eth_sendRawTransaction") {
      const TxBlock tx(Hex::toBytes(parameter), burstChain);
      const auto mode = attempts_ < script_.size() ? script_[attempts_] : Send::Accept;
      ++attempts_;
      const auto hash = tx.hash().hex(true).get();
      const auto recipient = tx.getTo().hex(true).get();
      attemptedRecipients_.push_back(recipient);
      if (mode != Send::Reject) {
        kept_.emplace(hash, std::pair{tx.getFrom().hex(true).get(), static_cast<uint64_t>(tx.getNonce())});
        ++keptPerRecipient_[recipient];
      }
      switch (mode) {
        case Send::Accept: response["result"] = hash; break;
        case Send::DropButKept: return std::nullopt;
        case Send::ErrorButKept:
        case Send::Reject:
          response = json{{"jsonrpc", "2.0"}, {"id", call.at("id")},
                          {"error", {{"code", -32000}, {"message", "scripted refusal"}}}};
          break;
      }
    } else if (const auto found = kept_.find(parameter); found != kept_.end()) {
      auto& nonce = nonces_[found->second.first];
      nonce = std::max(nonce, found->second.second + 1);
      served_.insert(parameter);
      response["result"] = {{"transactionHash", parameter}, {"status", "0x1"}};
    }
    return response;
  }

  const std::vector<Send> script_;
  net::io_context io_;
  tcp::acceptor acceptor_{io_, {net::ip::address_v4::loopback(), 0}};
  const unsigned short port_ = acceptor_.local_endpoint().port();
  std::mutex mutex_;
  std::size_t attempts_ = 0;
  std::map<std::string, uint64_t> nonces_;
  std::map<std::string, std::pair<std::string, uint64_t>> kept_;
  std::set<std::string> served_;
  std::map<std::string, std::size_t> keptPerRecipient_;
  std::vector<std::string> attemptedRecipients_;
  std::jthread thread_;
};

std::size_t journalRows(const std::filesystem::path& journal) {
  SQLite::Database reader(journal.string(), SQLite::OPEN_READONLY);
  return static_cast<std::size_t>(reader.execAndGet("SELECT COUNT(*) FROM inflight").getInt());
}

/// Count how many more drips the faucet admits before it refuses one.
std::size_t freePlaces(Faucet::Manager& faucet, std::size_t firstNumber) {
  std::size_t admittedNow = 0;
  while (admittedNow <= Faucet::DripQueue::maxPending &&
         faucet.dripToAddress(numberedAddress(firstNumber + admittedNow))) ++admittedNow;
  return admittedNow;
}

} // namespace

TEST_CASE("Concurrent HTTP connections at the bound get exactly the free places",
          "[faucet-burst][faucet-edge]") {
  constexpr auto capacity = Faucet::DripQueue::maxPending;
  constexpr std::size_t connections = 64;
  const auto loopback = net::ip::address_v4::loopback();

  // Free places left before a simultaneous wave of one request per connection.
  for (const std::size_t freeBefore : {std::size_t(0), std::size_t(1), std::size_t(2), std::size_t(7), std::size_t(63)}) {
    INFO("free places before the wave: " << freeBefore);
    net::io_context io;
    tcp::acceptor unusedUpstream(io, {loopback, 0});
    Faucet::Manager faucet({}, burstChain, {loopback, unusedUpstream.local_endpoint().port()}, 0);
    for (std::size_t i = 0; i < capacity - freeBefore; ++i) REQUIRE(faucet.dripToAddress(numberedAddress(i)));

    FaucetFront front(faucet);
    for (std::size_t wave = 0; wave < 2; ++wave) {
      std::vector<std::unique_ptr<HTTPSyncClient>> clients;
      for (std::size_t c = 0; c < connections; ++c) {
        clients.push_back(std::make_unique<HTTPSyncClient>("127.0.0.1", front.port()));
      }
      std::atomic<std::size_t> ready = 0;
      std::atomic<bool> go = false;
      std::vector<std::future<bool>> answers;
      for (std::size_t c = 0; c < connections; ++c) {
        answers.push_back(std::async(std::launch::async, [&, c] {
          // Half of the wave asks for one shared recipient: duplicates must
          // neither be merged nor take more than one place each.
          const auto number = 7'000'000 + 1'000 * wave + c;
          const auto recipient = c % 2 == 0 ? recipientHex(6'999'999) : recipientHex(number);
          const auto body = json{{"jsonrpc", "2.0"}, {"id", number}, {"method", "dripToAddress"},
                                 {"params", json::array({recipient})}}.dump();
          ++ready;
          while (!go) std::this_thread::yield();
          return admitted(clients[c]->makeHTTPRequest(body), number);
        }));
      }
      while (ready != connections) std::this_thread::yield();
      go = true;
      std::size_t accepted = 0;
      for (auto& answer : answers) accepted += answer.get() ? 1 : 0;
      INFO("wave " << wave);
      CHECK(accepted == (wave == 0 ? freeBefore : 0));
    }
    // Refused HTTP requests left no place behind.
    CHECK_FALSE(faucet.dripToAddress(numberedAddress(9'000'000)));
  }
}

TEST_CASE("The drip queue keeps an exact FIFO count under concurrent producers and a completing worker",
          "[faucet-burst][faucet-edge]") {
  constexpr auto capacity = Faucet::DripQueue::maxPending;
  constexpr std::size_t producers = 8;
  constexpr std::size_t maxBatch = 4;
  Faucet::DripQueue queue;

  // Each address encodes its producer and sequence number.
  const auto addressOf = [](std::size_t producer, std::size_t sequence) {
    return numberedAddress((producer << 24) | sequence);
  };

  std::atomic<std::size_t> reserved = 0;   // Raised before tryPush, lowered on refusal.
  std::atomic<std::size_t> completed = 0;  // Raised after complete().
  std::atomic<std::size_t> overBound = 0;
  std::atomic<std::size_t> producing = producers;
  std::vector<std::vector<Address>> admittedBy(producers);
  std::vector<Address> taken;

  std::jthread consumer([&] {
    std::size_t round = 0;
    while (producing.load() != 0) {
      const auto batch = queue.takeBatch(1 + round % maxBatch);
      if (batch.size() > maxBatch) ++overBound;
      taken.insert(taken.end(), batch.begin(), batch.end());
      if (round % 3 == 0) std::this_thread::yield(); // Hold the batch in flight for a moment.
      queue.complete(batch.size());
      completed += batch.size();
      ++round;
    }
  });
  {
    std::vector<std::jthread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
      threads.emplace_back([&, p] {
        for (std::size_t s = 0; s < edgeAttempts; ++s) {
          // An upper bound of the real outstanding count: it also includes the
          // pushes in progress and the batch being completed but not yet counted.
          // `reserved` is read first and `completed` only grows, so a pause between
          // the two reads can only lower the difference. It can even turn negative.
          const auto reservedNow = static_cast<std::ptrdiff_t>(++reserved);
          const auto completedNow = static_cast<std::ptrdiff_t>(completed.load());
          if (reservedNow - completedNow > static_cast<std::ptrdiff_t>(capacity + producers + maxBatch)) ++overBound;
          const auto address = addressOf(p, s);
          if (queue.tryPush(address)) {
            admittedBy[p].push_back(address);
          } else {
            --reserved;
          }
        }
        --producing;
      });
    }
  }
  consumer.join();

  // Drain what is left, then check that nothing was lost, duplicated or reordered.
  const auto rest = queue.takeBatch(capacity + 1);
  CHECK(rest.size() <= capacity);
  taken.insert(taken.end(), rest.begin(), rest.end());
  queue.complete(rest.size());

  std::size_t admittedTotal = 0;
  for (const auto& list : admittedBy) admittedTotal += list.size();
  CHECK(overBound == 0);
  CHECK(taken.size() == admittedTotal);
  CHECK(reserved.load() == admittedTotal);
  std::vector<std::size_t> next(producers, 0);
  std::size_t outOfOrder = 0;
  for (const auto& address : taken) {
    const auto bytes = Hex::toBytes(address.hex(true).get());
    const std::size_t number = (std::size_t(bytes[16]) << 24) | (std::size_t(bytes[17]) << 16) |
                               (std::size_t(bytes[18]) << 8) | std::size_t(bytes[19]);
    const auto p = number >> 24;
    REQUIRE(p < producers);
    if (next[p] >= admittedBy[p].size() || admittedBy[p][next[p]] != address) ++outOfOrder;
    ++next[p];
  }
  CHECK(outOfOrder == 0);
  std::cout << "FAUCET-EDGE queue admitted " << admittedTotal << " of " << producers * edgeAttempts
            << " attempts" << std::endl;

  // Every place is free again, and not one more.
  std::size_t refill = 0;
  while (refill <= capacity && queue.tryPush(numberedAddress(refill))) ++refill;
  CHECK(refill == capacity);
  // Refusals took nothing: after one completion exactly one more is admitted.
  std::size_t lateAdmissions = 0;
  for (std::size_t i = 0; i < 1000; ++i) lateAdmissions += queue.tryPush(numberedAddress(i)) ? 1 : 0;
  CHECK(lateAdmissions == 0);
  REQUIRE(queue.takeBatch(1).size() == 1);
  CHECK_FALSE(queue.tryPush(numberedAddress(1)));
  queue.complete(1);
  CHECK(queue.tryPush(numberedAddress(2)));
  CHECK_FALSE(queue.tryPush(numberedAddress(3)));
}

TEST_CASE("Each failed or ambiguous upstream send holds its place until reconciled, and frees it once",
          "[faucet-burst][faucet-edge]") {
  using Send = ScriptedUpstream::Send;
  constexpr auto capacity = Faucet::DripQueue::maxPending;
  BurstDir temp;
  const auto journal = temp.path / "faucet.sqlite3";
  // Signer 0 gets a definite rejection, signer 1 an error reply for a
  // transaction the node did keep, signer 2 a dropped connection for a kept one.
  ScriptedUpstream upstream({Send::Reject, Send::ErrorButKept, Send::DropButKept});
  std::vector<WorkerAccount> signers;
  for (std::size_t i = 0; i < 3; ++i) signers.emplace_back(PrivKey(Hash(uint256_t(2000 + i))));
  constexpr std::size_t drips = 9;

  {
    Faucet::Manager faucet(signers, burstChain, upstream.endpoint(), 0, journal);
    faucet.setup();
    for (std::size_t i = 0; i < drips; ++i) REQUIRE(faucet.dripToAddress(numberedAddress(i)));
    {
      Faucet::FaucetWorker worker(faucet, upstream.endpoint());
      worker.start();
      // Everything except the rejected drip is reconciled; its signer stays blocked.
      REQUIRE(eventually(60s, [&] {
        try {
          return upstream.receiptsServed() == drips - 1 && journalRows(journal) == 1;
        } catch (const SQLite::Exception&) {
          return false; // The worker is writing.
        }
      }));
      // Give the worker time for a few more rounds: nothing is sent again.
      std::this_thread::sleep_for(600ms);
    }
    const auto attempted = upstream.attemptedRecipients();
    CHECK(attempted.size() == drips);
    REQUIRE_FALSE(attempted.empty());
    CHECK(attempted.front() == recipientHex(0));
    const auto kept = upstream.keptPerRecipient();
    CHECK(kept.size() == drips - 1);
    CHECK_FALSE(kept.contains(recipientHex(0)));
    for (std::size_t i = 1; i < drips; ++i) {
      INFO("recipient " << i);
      CHECK(kept.contains(recipientHex(i)));
      if (kept.contains(recipientHex(i))) CHECK(kept.at(recipientHex(i)) == 1);
    }
    {
      SQLite::Database reader(journal.string(), SQLite::OPEN_READONLY);
      SQLite::Statement row(reader, "SELECT sender, recipient FROM inflight");
      REQUIRE(row.executeStep());
      CHECK(row.getColumn(0).getString() == signers[0].address.hex(true).get());
      CHECK(row.getColumn(1).getString() == recipientHex(0));
    }
    // The two ambiguous sends freed their places once; the rejected one still holds one.
    CHECK(freePlaces(faucet, 100) == capacity - 1);
  }

  // The held place survives a restart: the journal restores it as in flight.
  {
    Faucet::Manager faucet(signers, burstChain, upstream.endpoint(), 0, journal);
    faucet.setup();
    CHECK(freePlaces(faucet, 1'000) == capacity - 1);
  }
  CHECK(upstream.sendAttempts() == drips);
}
