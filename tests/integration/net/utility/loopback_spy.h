#pragma once

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <utility>

namespace utility_test {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

class LoopbackSpy {
  using Request = http::request<http::string_body>;
  using Handler = std::function<std::string(const Request&)>;

public:
  explicit LoopbackSpy(Handler handler)
    : handler_(std::move(handler)),
      acceptor_(io_, {net::ip::address_v4::loopback(), 0}),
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
  Request request() { return request_.get(); }

private:
  net::awaitable<Request> exchange() {
    co_await acceptor_.async_accept(socket_, net::use_awaitable);
    beast::flat_buffer buffer;
    http::request_parser<http::string_body> parser;
    parser.body_limit(4096);
    co_await http::async_read(socket_, buffer, parser, net::use_awaitable);

    http::response<http::string_body> response{http::status::ok, 11};
    response.set(http::field::content_type, "application/json");
    response.body() = handler_(parser.get());
    response.prepare_payload();
    co_await http::async_write(socket_, response, net::use_awaitable);
    deadline_.cancel();
    co_return parser.release();
  }

  Handler handler_;
  net::io_context io_;
  tcp::acceptor acceptor_;
  const unsigned short port_;
  tcp::socket socket_{io_};
  net::steady_timer deadline_;
  std::future<Request> request_;
  std::jthread thread_;
};

} // namespace utility_test
