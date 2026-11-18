#include "bins/faucet-api/src/faucetmanager.h"
#include "core/feeprofile.h"
#include "libs/catch2/catch_amalgamated.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <thread>

namespace {

using namespace std::chrono_literals;
constexpr uint64_t fixtureChain = 42;

Address recipient(Byte marker) {
  BytesArr<20> bytes{};
  bytes.back() = marker;
  return Address(bytes);
}

class TempDir {
public:
  TempDir() {
    auto name = (std::filesystem::temp_directory_path() / "bdk-faucet-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) throw std::runtime_error("Could not create faucet test directory");
    path = name;
  }

  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

class FaucetRpcStub {
public:
  struct Submission {
    Address sender;
    Address recipient;
    uint64_t nonce;
    Hash hash;
    bool feeAdmitted;
    uint256_t value;
  };

  FaucetRpcStub() {
    net::co_spawn(io_, listen(), net::detached);
    thread_ = std::jthread([this] { io_.run(); });
  }

  ~FaucetRpcStub() { io_.stop(); }

  auto endpoint() const {
    return std::pair{net::ip::address_v4::loopback(), port_};
  }

  bool waitForSubmissions(std::size_t count) {
    std::unique_lock lock(mutex_);
    return ready_.wait_for(lock, 5s, [&] { return sent_.size() >= count; });
  }

  std::vector<Submission> submissions() {
    std::lock_guard lock(mutex_);
    return sent_;
  }

  void releaseHeldReceipts() {
    std::lock_guard lock(mutex_);
    heldReceiptsReady_ = true;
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
      http::request_parser<http::string_body> parser;
      parser.body_limit(4096);
      co_await http::async_read(socket, buffer, parser, net::use_awaitable);
      const auto result = reply(json::parse(parser.get().body()));
      if (!result) co_return;
      http::response<http::string_body> response{http::status::ok, 11};
      response.set(http::field::content_type, "application/json");
      response.body() = result->dump();
      response.prepare_payload();
      co_await http::async_write(socket, response, net::use_awaitable);
    }
  }

  std::optional<json> reply(const json& request) {
    std::lock_guard lock(mutex_);
    json response{{"jsonrpc", "2.0"}, {"id", request.at("id")}};
    const auto& method = request.at("method");
    const auto parameter = request.at("params").at(0).get<std::string>();
    if (method == "eth_getTransactionCount") {
      response["result"] = Hex::fromBytes(Utils::uintToBytes(nonces_[parameter]), true).forRPC();
    } else if (method == "eth_sendRawTransaction") {
      const TxBlock tx(Hex::toBytes(parameter), fixtureChain);
      sent_.push_back({tx.getFrom(), tx.getTo(), static_cast<uint64_t>(tx.getNonce()), tx.hash(),
                       FeeProfile::checkAdmission(tx).has_value(), tx.getValue()});
      ready_.notify_all();
      if (sent_.size() == 2) return std::nullopt;
      response["result"] = tx.hash().hex(true).get();
    } else if (method == "eth_getTransactionReceipt") {
      response["result"] = nullptr;
      for (std::size_t i = 0; i < sent_.size(); ++i) {
        const auto& tx = sent_[i];
        if (tx.hash.hex(true).get() != parameter || ((i == 1 || i == 2) && !heldReceiptsReady_)) continue;
        auto& nonce = nonces_[tx.sender.hex(true).get()];
        nonce = std::max(nonce, tx.nonce + 1);
        response["result"] = {{"transactionHash", parameter}, {"status", "0x1"}};
        break;
      }
    }
    return response;
  }

  net::io_context io_;
  tcp::acceptor acceptor_{io_, {net::ip::address_v4::loopback(), 0}};
  const unsigned short port_ = acceptor_.local_endpoint().port();
  std::mutex mutex_;
  std::condition_variable ready_;
  std::map<std::string, uint64_t> nonces_;
  std::vector<Submission> sent_;
  bool heldReceiptsReady_ = false;
  std::jthread thread_;
};

} // namespace

TEST_CASE("Faucet retains each signing decision through ambiguous delivery and reopen", "[faucet-recovery]") {
  TempDir temp;
  FaucetRpcStub upstream;
  const auto endpoint = upstream.endpoint();
  const auto journal = temp.path / "faucet.sqlite3";
  const std::vector<WorkerAccount> signers{
    WorkerAccount(PrivKey(Hash(uint256_t(7)))),
    WorkerAccount(PrivKey(Hash(uint256_t(8))))
  };

  {
    Faucet::Manager faucet(signers, fixtureChain, endpoint, 0, journal);
    faucet.setup();
    Faucet::Manager secondManager(signers, fixtureChain, endpoint, 0, journal);
    CHECK_THROWS_WITH(secondManager.setup(), "Cannot lock faucet nonce journal");
    REQUIRE(faucet.dripToAddress(recipient(1)));
    REQUIRE(faucet.dripToAddress(recipient(2)));
    REQUIRE(faucet.dripToAddress(recipient(3)));
    {
      Faucet::FaucetWorker worker(faucet, endpoint);
      worker.start();
      REQUIRE(upstream.waitForSubmissions(3));
    }
    REQUIRE(faucet.dripToAddress(recipient(9)));
  }

  const auto before = upstream.submissions();
  REQUIRE(before.size() == 3);
  CHECK(before[0].sender == signers[0].address);
  CHECK(before[0].recipient == recipient(1));
  CHECK(before[0].nonce == 0);
  CHECK(before[1].sender == signers[1].address);
  CHECK(before[1].recipient == recipient(2));
  CHECK(before[1].nonce == 0);
  CHECK(before[2].sender == signers[0].address);
  CHECK(before[2].recipient == recipient(3));
  CHECK(before[2].nonce == 1);

  {
    Faucet::Manager faucet(signers, fixtureChain, endpoint, 0, journal);
    faucet.setup();
    const auto available = Faucet::DripQueue::maxPending - 2;
    for (std::size_t i = 0; i < available; ++i) {
      REQUIRE(faucet.dripToAddress(recipient(9)));
    }
    CHECK_FALSE(faucet.dripToAddress(recipient(9)));
  }
  upstream.releaseHeldReceipts();
  {
    Faucet::Manager faucet(signers, fixtureChain, endpoint, 0, journal);
    faucet.setup();
    REQUIRE(faucet.dripToAddress(recipient(2)));
    REQUIRE(faucet.dripToAddress(recipient(5)));
    Faucet::FaucetWorker worker(faucet, endpoint);
    worker.start();
    REQUIRE(upstream.waitForSubmissions(5));
  }

  const auto after = upstream.submissions();
  REQUIRE(after.size() == 5);
  for (const auto& tx : after) {
    CHECK(tx.feeAdmitted);
    CHECK(tx.value == uint256_t(1'000'000'000'000'000'000));
  }
  CHECK(after[3].recipient == recipient(2));
  CHECK(after[4].recipient == recipient(5));
  for (std::size_t i = 3; i < after.size(); ++i) {
    const auto prior = after[i].sender == signers[0].address ? before[2] : before[1];
    CHECK(after[i].nonce == prior.nonce + 1);
    CHECK(after[i].hash != prior.hash);
  }
  CHECK(after[3].sender != after[4].sender);
}
