#include "bins/faucet-api/src/jsonrpc/encoding.h"
#include "bins/network-sim/src/httpclient.h"
#include "libs/catch2/catch_amalgamated.hpp"

#include <chrono>
#include <future>
#include <thread>

namespace {

class LoopbackSpy {
public:
  LoopbackSpy()
    : acceptor_(io_, {net::ip::address_v4::loopback(), 0}),
      port_(acceptor_.local_endpoint().port()),
      deadline_(io_, std::chrono::seconds(10)) {
    deadline_.async_wait([this](const boost::system::error_code& error) {
      if (error) return;
      boost::system::error_code ignored;
      acceptor_.close(ignored);
      socket_.close(ignored);
    });
    request_ = net::co_spawn(io_, exchange(), net::use_future);
    thread_ = std::jthread([this] { io_.run(); });
  }

  ~LoopbackSpy() { io_.stop(); }

  unsigned short port() const { return port_; }
  http::request<http::string_body> request() { return request_.get(); }

private:
  net::awaitable<http::request<http::string_body>> exchange() {
    co_await acceptor_.async_accept(socket_, net::use_awaitable);
    beast::flat_buffer buffer;
    http::request_parser<http::string_body> parser;
    parser.body_limit(4096);
    co_await http::async_read(socket_, buffer, parser, net::use_awaitable);

    http::response<http::string_body> response{http::status::ok, 11};
    response.set(http::field::content_type, "application/json");
    response.body() = Faucet::JsonRPC::Encoding::dripToAddress().dump();
    response.prepare_payload();
    co_await http::async_write(socket_, response, net::use_awaitable);
    deadline_.cancel();
    co_return parser.release();
  }

  net::io_context io_;
  tcp::acceptor acceptor_;
  const unsigned short port_;
  tcp::socket socket_{io_};
  net::steady_timer deadline_;
  std::future<http::request<http::string_body>> request_;
  std::jthread thread_;
};

} // namespace

TEST_CASE("Guarded utility libraries exchange a loopback HTTP request", "[utility-smoke]") {
  LoopbackSpy spy;
  const json payload = {
    {"jsonrpc", "2.0"},
    {"id", 1},
    {"method", "dripToAddress"},
    {"params", json::array({"0x0000000000000000000000000000000000000001"})}
  };
  json response;
  {
    HTTPSyncClient client("127.0.0.1", std::to_string(spy.port()));
    response = json::parse(client.makeHTTPRequest(payload.dump()));
  }

  const auto received = spy.request();
  CHECK(received.method() == http::verb::post);
  CHECK(received.target() == "/");
  CHECK(received[http::field::host] == "127.0.0.1");
  CHECK(received[http::field::content_type] == "application/json");
  CHECK(json::parse(received.body()) == payload);
  CHECK(response.at("result") == "0x1");
}
