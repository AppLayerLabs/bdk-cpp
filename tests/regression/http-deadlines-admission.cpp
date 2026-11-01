/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Regression oracle for HTTP deadlines and connection admission.
//
// Before the fix, HTTPSession called stream_.expires_never(), so a peer that
// connected and then stopped talking (or stopped in the middle of a request
// line or body) pinned a server worker forever. A peer that stopped reading a
// large response also pinned the write forever, and the listener admitted every
// accepted socket unconditionally, so an unbounded number of such peers could
// exhaust worker threads and file descriptors.
//
// The oracles below use only APIs that already existed before the fix
// (HTTPServer + NodeRPCInterface), so this translation unit compiles against
// the old code as well. Every failing case fails behaviorally on the
// old code: peers are never disconnected (read or write direction), no
// connection is refused, and the empty-body OPTIONS response omits
// Content-Length so the connection closes before the pipelined GET is answered.
//
// The positive controls (ordinary POST, keep-alive, pipelining order and the
// request body limit) pass on both trees: they guard against the deadline and
// admission work accidentally breaking normal request handling.
//
// Every scenario uses loopback TCP sockets, so this translation unit must be
// selected as its own network-related serial check, never on the socket-free
// parallel run.

#include "libs/catch2/catch_amalgamated.hpp"

#include "net/http/httpserver.h"
#include "net/http/noderpcinterface.h"

#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace net = boost::asio;
using tcp = net::ip::tcp;
using Clock = std::chrono::steady_clock;

// Minimal RPC implementor. Most methods return an empty object; the one method
// used by the stalled-response-read case returns a multi-megabyte string so the
// server's async_write cannot be absorbed by the kernel send buffer while the
// peer refuses to read.
class StubRPC final : public NodeRPCInterface {
  public:
    /// Response size used to keep a write pending until the write deadline.
    static constexpr std::size_t LARGE_RESULT_BYTES = 16 * 1024 * 1024;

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
    json eth_blockNumber(const json&) override {
      return json(std::string(LARGE_RESULT_BYTES, 'x'));
    }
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

// Owns a running server on a private loopback port for one test case.
struct ServerFixture {
  StubRPC rpc;
  unsigned short port;
  HTTPServer server;

  ServerFixture()
    : port(pickFreePort()), server(port, rpc, "regression-http-deadlines") {
    this->server.start();
  }

  ~ServerFixture() { this->server.stop(); }

  // Polls until the listener is bound, because start() is asynchronous.
  void waitReady() {
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (Clock::now() < deadline) {
      net::io_context ioc;
      tcp::socket probe(ioc);
      boost::system::error_code ec;
      probe.connect(
        tcp::endpoint(net::ip::make_address("127.0.0.1"), this->port), ec
      );
      if (!ec) {
        probe.close(ec);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    FAIL("HTTP server did not start listening on the selected port");
  }
};

// A connected non-blocking loopback client. A positive receive buffer shrinks
// the advertised TCP window so a large response cannot be fully buffered.
struct Client {
  net::io_context ioc;
  tcp::socket sock;

  explicit Client(unsigned short port, int receiveBuffer = 0) : sock(ioc) {
    boost::system::error_code ec;
    if (receiveBuffer > 0) {
      this->sock.open(tcp::v4(), ec);
      REQUIRE_FALSE(ec);
      this->sock.set_option(
        net::socket_base::receive_buffer_size(receiveBuffer), ec
      );
      REQUIRE_FALSE(ec);
    }
    this->sock.connect(
      tcp::endpoint(net::ip::make_address("127.0.0.1"), port), ec
    );
    REQUIRE_FALSE(ec);
    this->sock.non_blocking(true, ec);
    REQUIRE_FALSE(ec);
  }
};

void sendAll(tcp::socket& sock, const std::string& data) {
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  std::size_t sent = 0;
  while (sent < data.size()) {
    boost::system::error_code ec;
    const std::size_t n = sock.write_some(
      net::buffer(data.data() + sent, data.size() - sent), ec
    );
    if (ec == net::error::would_block || ec == net::error::try_again) {
      REQUIRE(Clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    REQUIRE_FALSE(ec);
    sent += n;
  }
}

// Best-effort write for cases where the server is expected to close the
// connection (and therefore the write may legitimately fail) mid-transfer.
void sendBestEffort(tcp::socket& sock, const std::string& data) {
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  std::size_t sent = 0;
  while (sent < data.size() && Clock::now() < deadline) {
    boost::system::error_code ec;
    const std::size_t n = sock.write_some(
      net::buffer(data.data() + sent, data.size() - sent), ec
    );
    if (n > 0) {
      sent += n;
      continue;
    }
    if (ec == net::error::would_block || ec == net::error::try_again) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    if (ec) return;  // The peer closed early: the expected outcome here.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

std::string readUntil(
  tcp::socket& sock, Clock::time_point deadline,
  const std::function<bool(const std::string&)>& done
) {
  std::string out;
  std::array<char, 4096> buf{};
  while (Clock::now() < deadline) {
    boost::system::error_code ec;
    const std::size_t n = sock.read_some(net::buffer(buf), ec);
    if (n > 0) out.append(buf.data(), n);
    if (done(out)) break;
    if (
      ec == net::error::eof || ec == net::error::connection_reset ||
      ec == net::error::not_connected
    ) break;
    if (ec && ec != net::error::would_block && ec != net::error::try_again) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return out;
}

// Returns true only if the peer closed (or reset) the connection before the
// deadline. Data that arrives is ignored: a stalled peer sends nothing.
bool waitClosed(tcp::socket& sock, Clock::time_point deadline) {
  std::array<char, 4096> buf{};
  while (Clock::now() < deadline) {
    boost::system::error_code ec;
    sock.read_some(net::buffer(buf), ec);
    if (!ec) continue;
    if (ec == net::error::would_block || ec == net::error::try_again) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    return true;
  }
  return false;
}

// Drains whatever the peer already sent and returns true once the connection
// closes (EOF/reset) before the deadline. Used when data is expected first and
// only the eventual close is under test.
bool drainUntilClosed(
  tcp::socket& sock, Clock::time_point deadline, std::string* out = nullptr
) {
  std::array<char, 65536> buf{};
  while (Clock::now() < deadline) {
    boost::system::error_code ec;
    const std::size_t n = sock.read_some(net::buffer(buf), ec);
    if (n > 0) {
      if (out != nullptr) out->append(buf.data(), n);
      continue;
    }
    if (
      ec == net::error::eof || ec == net::error::connection_reset ||
      ec == net::error::not_connected
    ) return true;
    if (ec && ec != net::error::would_block && ec != net::error::try_again) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

std::size_t countOccurrences(const std::string& haystack, const std::string& needle) {
  std::size_t count = 0;
  std::size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

}  // namespace

// Pipelined OPTIONS (200) followed by an unsupported GET (400) must be answered
// in order, with the connection kept alive between the two responses. Unfixed:
// the OPTIONS response has no Content-Length, so Beast closes the connection
// after it and the GET is never answered.
TEST_CASE(
  "HTTP listener answers pipelined OPTIONS then rejects GET",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();
  Client client(fixture.port);

  sendAll(
    client.sock,
    "OPTIONS / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
  );

  const std::string response = readUntil(
    client.sock, Clock::now() + std::chrono::seconds(10),
    [](const std::string& text) {
      return text.find("HTTP/1.1 400") != std::string::npos;
    }
  );

  const std::size_t ok = response.find("HTTP/1.1 200");
  const std::size_t bad = response.find("HTTP/1.1 400");
  REQUIRE(ok != std::string::npos);
  REQUIRE(bad != std::string::npos);
  REQUIRE(ok < bad);
}

// A peer that never sends a byte, a peer that stalls mid-body and a peer that
// stalls in the middle of the request line must all be disconnected by the
// finite read deadline. Unfixed: none of them ever closes.
TEST_CASE(
  "Stalled HTTP peers are disconnected by a finite deadline",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();

  Client silent(fixture.port);
  Client partialBody(fixture.port);
  Client partialHeader(fixture.port);
  sendAll(
    partialBody.sock,
    "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
    "Content-Length: 64\r\n\r\n{\"jsonrpc\":"
  );
  // Request line and one header, but no terminating blank line: the parser is
  // still waiting for the end of the head.
  sendAll(
    partialHeader.sock,
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
  );

  const auto deadline = Clock::now() + std::chrono::seconds(20);
  const bool silentClosed = waitClosed(silent.sock, deadline);
  const bool partialBodyClosed = waitClosed(partialBody.sock, deadline);
  const bool partialHeaderClosed = waitClosed(partialHeader.sock, deadline);

  REQUIRE(silentClosed);
  REQUIRE(partialBodyClosed);
  REQUIRE(partialHeaderClosed);
}

// A peer that requests a large response and then stops reading must be
// disconnected by the finite write deadline. Unfixed: expires_never() leaves
// the pending async_write (and therefore the session) alive forever.
TEST_CASE(
  "Stalled HTTP response readers are disconnected by the write deadline",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();

  // Tiny receive window: the multi-megabyte response cannot be buffered, so the
  // server write remains pending when the write deadline expires.
  Client client(fixture.port, 4096);
  const std::string body =
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\","
    "\"params\":[]}";
  sendAll(
    client.sock,
    "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
    "Content-Type: application/json\r\nContent-Length: " +
    std::to_string(body.size()) + "\r\n\r\n" + body
  );

  // Refuse to read past the documented 10s write deadline.
  std::this_thread::sleep_for(std::chrono::seconds(12));

  // Whatever the server managed to buffer must be followed by a close.
  REQUIRE(drainUntilClosed(client.sock, Clock::now() + std::chrono::seconds(10)));
}

// Aggregate admission must be bounded: with 80 simultaneous stalled peers and
// a documented bound of 64 sessions, at least 16 sockets must be refused and
// closed promptly, leaving at most 64 sessions active. Unfixed: every socket is
// admitted and none closes.
TEST_CASE(
  "Concurrent HTTP sessions are bounded",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();

  constexpr std::size_t kConnections = 80;
  constexpr std::size_t kCapacity = 64;
  constexpr std::size_t kExpectedRejected = kConnections - kCapacity;

  std::vector<std::unique_ptr<Client>> clients;
  clients.reserve(kConnections);
  for (std::size_t i = 0; i < kConnections; ++i) {
    clients.push_back(std::make_unique<Client>(fixture.port));
  }

  // Poll every socket in one shared window: an admitted peer stays open, so a
  // per-socket blocking wait would consume the whole window before the
  // rejected sockets are inspected.
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  std::vector<bool> closed(kConnections, false);
  std::size_t closedCount = 0;
  while (Clock::now() < deadline && closedCount < kExpectedRejected) {
    for (std::size_t i = 0; i < clients.size(); ++i) {
      if (closed[i]) continue;
      std::array<char, 256> buf{};
      boost::system::error_code ec;
      clients[i]->sock.read_some(net::buffer(buf), ec);
      if (
        ec && ec != net::error::would_block && ec != net::error::try_again
      ) {
        closed[i] = true;
        ++closedCount;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  const std::size_t activeCount = kConnections - closedCount;
  REQUIRE(closedCount >= kExpectedRejected);
  REQUIRE(activeCount <= kCapacity);
}

// Positive controls: ordinary POST, keep-alive, pipelining order and the
// request body limit must keep working with the deadlines and admission gate in
// place. These pass in the old code too; they exist to catch collateral
// damage.
TEST_CASE(
  "HTTP positive controls: POST, keep-alive and pipelined order",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();

  const auto post = [](int id) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
      ",\"method\":\"web3_clientVersion\",\"params\":[]}";
  };
  const auto request = [&post](int id) {
    const std::string body = post(id);
    return "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
      "Content-Type: application/json\r\nContent-Length: " +
      std::to_string(body.size()) + "\r\n\r\n" + body;
  };

  // Ordinary POST followed by a second request on the same kept-alive socket.
  {
    Client client(fixture.port);
    sendAll(client.sock, request(1));
    const std::string first = readUntil(
      client.sock, Clock::now() + std::chrono::seconds(10),
      [](const std::string& text) {
        return text.find("\"id\":1") != std::string::npos;
      }
    );
    REQUIRE(first.find("HTTP/1.1 200") != std::string::npos);
    REQUIRE(first.find("\"id\":1") != std::string::npos);

    sendAll(client.sock, request(2));
    const std::string second = readUntil(
      client.sock, Clock::now() + std::chrono::seconds(10),
      [](const std::string& text) {
        return text.find("\"id\":2") != std::string::npos;
      }
    );
    REQUIRE(second.find("HTTP/1.1 200") != std::string::npos);
    REQUIRE(second.find("\"id\":2") != std::string::npos);
  }

  // Three pipelined POSTs must be answered in submission order.
  {
    Client client(fixture.port);
    sendAll(
      client.sock, request(10) + request(11) + request(12)
    );
    const std::string response = readUntil(
      client.sock, Clock::now() + std::chrono::seconds(10),
      [](const std::string& text) {
        return countOccurrences(text, "HTTP/1.1 200") >= 3 &&
          text.find("\"id\":12") != std::string::npos;
      }
    );
    REQUIRE(countOccurrences(response, "HTTP/1.1 200") >= 3);
    const std::size_t id10 = response.find("\"id\":10");
    const std::size_t id11 = response.find("\"id\":11");
    const std::size_t id12 = response.find("\"id\":12");
    REQUIRE(id10 != std::string::npos);
    REQUIRE(id11 != std::string::npos);
    REQUIRE(id12 != std::string::npos);
    REQUIRE(id10 < id11);
    REQUIRE(id11 < id12);
  }
}

// The 512000-byte request body limit must still reject an oversized body
// without producing a 200 response. Passes on both trees.
TEST_CASE(
  "HTTP positive control: request body limit is enforced",
  "[regression-http-deadlines-admission]"
) {
  ServerFixture fixture;
  fixture.waitReady();

  Client client(fixture.port);
  const std::string body(520000, 'a');
  sendBestEffort(
    client.sock,
    "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\n"
    "Content-Type: application/json\r\nContent-Length: " +
    std::to_string(body.size()) + "\r\n\r\n" + body
  );

  std::string response;
  REQUIRE(drainUntilClosed(
    client.sock, Clock::now() + std::chrono::seconds(10), &response
  ));
  REQUIRE(response.find("HTTP/1.1 200") == std::string::npos);
}
