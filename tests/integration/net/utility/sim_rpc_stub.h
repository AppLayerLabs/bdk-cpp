#pragma once

#include "bins/network-sim/src/common.h"
#include "core/feeprofile.h"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <mutex>
#include <set>
#include <thread>

namespace utility_test {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

class SimulatorRpcStub {
public:
  struct Submission {
    Address sender;
    Address recipient;
    uint64_t nonce;
    Hash hash;
    bool senderFunded;
    bool feeAdmitted;
  };

  SimulatorRpcStub(uint64_t chain, Address owner)
    : chain_(chain), owner_(owner) {
    net::co_spawn(io_, listen(), net::detached);
    thread_ = std::jthread([this] { io_.run(); });
  }

  ~SimulatorRpcStub() { io_.stop(); }

  auto endpoint() const { return std::pair{net::ip::address_v4::loopback(), port_}; }

  std::vector<Submission> submissions() {
    std::lock_guard lock(mutex_);
    return submissions_;
  }

  std::vector<Hash> confirmations() {
    std::lock_guard lock(mutex_);
    return confirmations_;
  }

  void rejectReceipts() {
    std::lock_guard lock(mutex_);
    rejectReceipts_ = true;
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
      http::response<http::string_body> response{http::status::ok, 11};
      response.set(http::field::content_type, "application/json");
      response.body() = reply(json::parse(parser.get().body())).dump();
      response.prepare_payload();
      co_await http::async_write(socket, response, net::use_awaitable);
    }
  }

  json reply(const json& request) {
    std::lock_guard lock(mutex_);
    json response{{"jsonrpc", "2.0"}, {"id", request.at("id")}};
    const auto& method = request.at("method");
    const auto parameter = request.at("params").at(0).get<std::string>();
    if (method == "eth_sendRawTransaction") {
      const TxBlock tx(Hex::toBytes(parameter), chain_);
      const auto sender = tx.getFrom();
      submissions_.push_back({sender, tx.getTo(), static_cast<uint64_t>(tx.getNonce()), tx.hash(),
                              sender == owner_ || funded_.contains(sender.hex(true).get()),
                              FeeProfile::checkAdmission(tx).has_value()});
      response["result"] = tx.hash().hex(true).get();
    } else if (method == "eth_getTransactionReceipt") {
      response["result"] = nullptr;
      for (const auto& tx : submissions_) {
        if (tx.hash.hex(true).get() != parameter) continue;
        if (!rejectReceipts_) {
          funded_.insert(tx.recipient.hex(true).get());
          confirmations_.push_back(tx.hash);
        }
        response["result"] = {{"transactionHash", parameter}, {"status", rejectReceipts_ ? "0x0" : "0x1"}};
        break;
      }
    } else {
      response["error"] = {{"code", -32601}, {"message", "Unsupported fixture method"}};
    }
    return response;
  }

  const uint64_t chain_;
  const Address owner_;
  net::io_context io_;
  tcp::acceptor acceptor_{io_, {net::ip::address_v4::loopback(), 0}};
  const unsigned short port_ = acceptor_.local_endpoint().port();
  std::mutex mutex_;
  std::vector<Submission> submissions_;
  std::vector<Hash> confirmations_;
  std::set<std::string> funded_;
  bool rejectReceipts_ = false;
  std::jthread thread_;
};

} // namespace utility_test
