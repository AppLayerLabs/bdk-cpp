/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httpclient.h"

#include "../utils/dynamicexception.h"

HTTPSyncClient::HTTPSyncClient(const std::string& host, const std::string& port)
  : host(host), port(port), resolver(ioc), stream(ioc) { this->connect(); }

HTTPSyncClient::HTTPSyncClient(const tcp::endpoint& endpoint, std::chrono::milliseconds connectTimeout)
  : host(endpoint.address().to_string()), port(std::to_string(endpoint.port())), resolver(ioc), stream(ioc) {
  boost::system::error_code result;
  stream.expires_after(connectTimeout);
  stream.async_connect(endpoint, [&result](boost::system::error_code error) { result = error; });
  ioc.run();
  ioc.restart();
  stream.expires_never();
  if (result) throw DynamicException("Error while connecting the HTTP Client: " + result.message());
}

// The destructor is declared noexcept, so a shutdown error must never escape
// it: shutdown() fails after a rejected connect, a peer reset or an earlier
// explicit close(), and an exception leaving a noexcept destructor calls
// std::terminate(). close() intentionally keeps throwing so explicit callers
// still receive the error report they request; destruction has no caller to
// report to, so the error is deliberately discarded here.
HTTPSyncClient::~HTTPSyncClient() noexcept {
  try {
    this->close();
  } catch (...) {
    // Intentionally ignored; see the comment above.
  }
}

void HTTPSyncClient::connect() {
  boost::system::error_code ec;
  auto const results = resolver.resolve(host, port, ec);
  if (ec) throw DynamicException("Error while resolving the HTTP Client: " + ec.message());
  stream.connect(results, ec);
  if (ec) throw DynamicException("Error while connecting the HTTP Client: " + ec.message());
}

void HTTPSyncClient::interrupt() noexcept {
  // Synchronous shutdown can run alongside socket I/O. The owner closes the
  // descriptor after its worker has stopped using the stream.
  boost::system::error_code ec;
  stream.socket().shutdown(tcp::socket::shutdown_both, ec);
}

void HTTPSyncClient::close() {
  boost::system::error_code ec;
  // Report a repeated close deterministically instead of silently succeeding:
  // Linux permits shutdown() on an already shut-down socket to return success.
  if (!stream.socket().is_open())
    throw DynamicException("Error while closing the HTTP Client: socket is already closed");
  stream.socket().shutdown(tcp::socket::shutdown_both, ec);
  if (ec) throw DynamicException("Error while closing the HTTP Client: " + ec.message());
  // Release the descriptor so an explicit close() is final. Destruction still
  // never propagates a shutdown/close error (see the noexcept destructor).
  stream.socket().close(ec);
  if (ec) throw DynamicException("Error while closing the HTTP Client: " + ec.message());
}

std::string HTTPSyncClient::makeHTTPRequest(const std::string& reqBody) {
  namespace http = boost::beast::http;    // from <boost/beast/http.hpp>

  boost::system::error_code ec;
  // Set up an HTTP POST/GET request message
  http::request<http::string_body> req{ http::verb::post , "/", 11};

  req.set(http::field::host, host);
  req.set(http::field::user_agent, BOOST_BEAST_VERSION_STRING);
  req.set(http::field::accept, "application/json");
  req.set(http::field::content_type, "application/json");
  req.body() = reqBody;
  req.prepare_payload();

  // Send the HTTP request to the remote host
  http::write(stream, req, ec);
  if (ec) throw DynamicException("Error while writing the HTTP request: " + ec.message());

  boost::beast::flat_buffer buffer;
  // Declare a container to hold the response
  http::response<http::dynamic_body> res;

  // Receive the HTTP response
  http::read(stream, buffer, res, ec);
  if (ec) throw DynamicException("Error while reading the HTTP response: " + ec.message() + " " + std::to_string(ec.value()));

  // Write only the body answer to output
  return {
    boost::asio::buffers_begin(res.body().data()),
    boost::asio::buffers_end(res.body().data())
  };
}

