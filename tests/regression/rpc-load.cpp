/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// One client must not be able to keep the
// RPC threads busy with one request, or fill the memory with answers it never reads.
//
// The first tests give request bodies directly to parseJsonRpcRequest(), the function
// that writes the body of each HTTP answer. The last ones use a real HTTP server on a
// local port. No test starts a node.
#include "libs/catch2/catch_amalgamated.hpp"

#include "net/http/httpparser.h"
#include "net/http/httpserver.h"
#include "net/http/noderpcinterface.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace RpcLoad {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

const std::string smallAnswer = "0x1f90";
constexpr size_t largeBytes = 16 * 1024 * 1024; // More than the socket buffers can hold.

// eth_chainId gives a small answer, web3_clientVersion a large one. Both are counted.
struct Rpc final : NodeRPCInterface {
  std::atomic<int> small{0};
  std::atomic<int> large{0};

  json eth_chainId(const json&) override { ++small; return smallAnswer; }
  json web3_clientVersion(const json&) override { ++large; return std::string(largeBytes, 'x'); }

  json web3_sha3(const json&) override { return nullptr; }
  json net_version(const json&) override { return nullptr; }
  json net_listening(const json&) override { return nullptr; }
  json eth_protocolVersion(const json&) override { return nullptr; }
  json net_peerCount(const json&) override { return nullptr; }
  json eth_getBlockByHash(const json&) override { return nullptr; }
  json eth_getBlockByNumber(const json&) override { return nullptr; }
  json eth_getBlockTransactionCountByHash(const json&) override { return nullptr; }
  json eth_getBlockTransactionCountByNumber(const json&) override { return nullptr; }
  json eth_syncing(const json&) override { return nullptr; }
  json eth_coinbase(const json&) override { return nullptr; }
  json eth_blockNumber(const json&) override { return nullptr; }
  json eth_call(const json&) override { return nullptr; }
  json eth_estimateGas(const json&) override { return nullptr; }
  json eth_gasPrice(const json&) override { return nullptr; }
  json eth_feeHistory(const json&) override { return nullptr; }
  json eth_getLogs(const json&) override { return nullptr; }
  json eth_getBalance(const json&) override { return nullptr; }
  json eth_getTransactionCount(const json&) override { return nullptr; }
  json eth_getCode(const json&) override { return nullptr; }
  json eth_sendRawTransaction(const json&) override { return nullptr; }
  json eth_getTransactionByHash(const json&) override { return nullptr; }
  json eth_getTransactionByBlockHashAndIndex(const json&) override { return nullptr; }
  json eth_getTransactionByBlockNumberAndIndex(const json&) override { return nullptr; }
  json eth_getTransactionReceipt(const json&) override { return nullptr; }
  json eth_getUncleByBlockHashAndIndex(const json&) override { return nullptr; }
  json eth_maxPriorityFeePerGas(const json&) override { return nullptr; }
  json debug_traceBlockByNumber(const json&) override { return nullptr; }
  json debug_traceTransaction(const json&) override { return nullptr; }
  json txpool_content(const json&) override { return nullptr; }
};

std::string call(int id, const std::string& method) {
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":")" + method + R"(","params":[]})";
}

// `count` keys that are all different: "k0":0,"k1":0, ...
std::string keys(size_t count, const std::string& prefix = "k") {
  std::string ret;
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) ret += ',';
    ret += '"' + prefix + std::to_string(i) + "\":0";
  }
  return ret;
}

json answerTo(Rpc& rpc, const std::string& body) { return json::parse(parseJsonRpcRequest(body, rpc)); }

bool accepted(const json& answer) {
  return answer.is_object() && answer.contains("result") && answer.at("result") == smallAnswer;
}

// One error for the whole request: an object with this code and the id null.
bool refusedWith(const json& answer, int code) {
  return answer.is_object() && !answer.contains("result") && answer.contains("id") && answer.at("id").is_null()
    && answer.contains("error") && answer.at("error").at("code") == code;
}

struct Server {
  Rpc rpc;
  unsigned short port;
  HTTPServer http;

  static unsigned short freePort() {
    net::io_context context;
    tcp::acceptor acceptor(context, tcp::endpoint(tcp::v4(), 0));
    return acceptor.local_endpoint().port();
  }
  Server() : port(freePort()), http(port, rpc, "rpc-load") { REQUIRE(http.start()); }
  ~Server() { http.stop(); }
};

// A client that sends requests at once and reads the answers later.
struct Client {
  net::io_context context;
  tcp::socket socket{context};
  beast::flat_buffer buffer;

  explicit Client(const Server& server) {
    socket.open(tcp::v4());
    // Fixed, so that the system does not make it large enough for a whole answer.
    socket.set_option(net::socket_base::receive_buffer_size(1024 * 1024));
    socket.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), server.port));
  }
  void send(const std::vector<std::string>& bodies) {
    std::string text;
    for (const auto& body : bodies) {
      text += "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    net::write(socket, net::buffer(text));
  }
  // The next answer, or a text with the problem. Never waits longer than 30 seconds.
  json read() {
    http::response_parser<http::string_body> parser;
    parser.body_limit(2 * largeBytes);
    parser.eager(true);
    socket.non_blocking(true);
    const auto end = Clock::now() + 30s;
    while (!parser.is_done()) {
      beast::error_code error;
      http::read_some(socket, buffer, parser, error);
      if (error == net::error::would_block) {
        if (Clock::now() > end) return "no answer within 30 seconds";
        std::this_thread::sleep_for(1ms);
      } else if (error) {
        return error.message();
      }
    }
    return json::parse(parser.get().body());
  }
};

// Waits until `value` is at least `wanted`.
bool reaches(const std::atomic<int>& value, int wanted, Clock::duration limit) {
  const auto end = Clock::now() + limit;
  while (value < wanted && Clock::now() < end) std::this_thread::sleep_for(10ms);
  return value >= wanted;
}

} // namespace RpcLoad

// Each new key is compared with all earlier keys of its object.
TEST_CASE("A JSON object with more than 1000 keys is refused",
          "[regression][json-keys]") {
  using namespace RpcLoad;
  Rpc rpc;
  const std::string head = R"({"jsonrpc":"2.0","id":7,"method":"eth_chainId","params":[],"note":)";
  const auto noted = [&](const std::string& note) { return answerTo(rpc, head + note + "}"); };

  CHECK(accepted(noted("{" + keys(1'000) + "}")));
  CHECK(refusedWith(noted("{" + keys(1'001) + "}"), -32600));
  // The request object has five keys of its own.
  CHECK(accepted(answerTo(rpc, head + "0," + keys(995) + "}")));
  CHECK(refusedWith(answerTo(rpc, head + "0," + keys(996) + "}"), -32600));

  // Each object counts for itself: side by side, and one inside the other.
  std::string wide = "[";
  for (int i = 0; i < 10; ++i) wide += "{" + keys(1'000) + "},";
  CHECK(accepted(noted(wide + "0]")));
  const std::string inner = "\"inner\":{" + keys(1'000) + "},";
  CHECK(accepted(noted("{" + keys(500, "a") + "," + inner + keys(499, "b") + "}")));
  CHECK(refusedWith(noted("{" + keys(500, "a") + "," + inner + keys(500, "b") + "}"), -32600));

  // A colon inside a text is not a key, also after an escaped quote.
  const std::string colons(2'000, ':');
  CHECK(accepted(noted("\"" + colons + "\\\"" + colons + "\"")));

  // In a batch, the whole request is refused and no call runs.
  const int before = rpc.small;
  CHECK(refusedWith(answerTo(rpc, "[" + call(1, "eth_chainId") + "," + head + "{" + keys(1'001) + "}}]"), -32600));
  CHECK(rpc.small == before);
}

// The largest number of different keys that fits in one HTTP request. The older
// version needed about 2 billion comparisons for it.
TEST_CASE("A body full of different keys is refused before it is parsed",
          "[regression][json-keys-large]") {
  using namespace RpcLoad;
  Rpc rpc;
  const std::string digits = "!#$%&'()*+-./0123456789;<=>?@ABCDEFGHIJKLMNOP";
  REQUIRE(digits.size() * digits.size() * digits.size() > 63'999);
  std::string body = "{";
  size_t count = 0;
  for (const char a : digits) for (const char b : digits) for (const char c : digits) {
    if (count == 63'999) break;
    if (count++ > 0) body += ',';
    body += std::string("\"") + a + b + c + "\":0";
  }
  body += '}';
  REQUIRE(count == 63'999);
  REQUIRE(body.size() <= 512'000);

  const auto start = Clock::now();
  const json answer = answerTo(rpc, body);
  const auto needed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
  WARN("A request with 63,999 keys needed " << needed.count() << " ms");
  CHECK(refusedWith(answer, -32600));
  CHECK(answer.at("error").at("message").get<std::string>().find("too many keys") != std::string::npos);
}

// The codes are the ones of the JSON-RPC 2.0 specification.
TEST_CASE("An empty batch and a body that is not JSON get the standard error codes",
          "[regression][error-codes]") {
  using namespace RpcLoad;
  Rpc rpc;
  for (const std::string body : {"[]", " [ ] "}) {
    INFO("body '" << body << "'");
    CHECK(refusedWith(answerTo(rpc, body), -32600));
  }
  for (const std::string body : {"", "{", "[", "nul", "{\"a\":}", "[1,]", "{} {}", "\xFF", "[1e999]"}) {
    INFO("body '" << body << "'");
    CHECK(refusedWith(answerTo(rpc, body), -32700));
  }
  // Valid JSON that is not a request keeps its own error.
  for (const std::string body : {"5", "\"text\"", "null", "{}"}) {
    INFO("body '" << body << "'");
    const json answer = answerTo(rpc, body);
    CHECK(answer.contains("error"));
    CHECK_FALSE(refusedWith(answer, -32700));
  }
  CHECK(accepted(answerTo(rpc, call(1, "eth_chainId"))));
}

// The older version ran all requests and kept up to 8 answers of 25 MB for one
// connection whose client never read them.
TEST_CASE("The node reads no further request while large answers wait to be sent",
          "[regression][waiting-answers]") {
  using namespace RpcLoad;
  Server server;
  Client client(server);
  client.send({call(1, "web3_clientVersion"), call(2, "web3_clientVersion"), call(3, "web3_clientVersion"),
    call(4, "web3_clientVersion")});
  REQUIRE(reaches(server.rpc.large, 1, 30s));
  // The first answer does not fit in the socket buffers, so the others must wait.
  CHECK_FALSE(reaches(server.rpc.large, 2, 2s));

  // Nothing is lost: the client reads, and every request gets its answer in order.
  for (int id = 1; id <= 4; ++id) {
    INFO("answer " << id);
    const json answer = client.read();
    REQUIRE(answer.is_object());
    CHECK(answer.at("id") == id);
    CHECK(answer.at("result").get_ref<const std::string&>().size() == largeBytes);
  }
  CHECK(server.rpc.large == 4);
}

// The limit in bytes must not change small requests, and reading must go on after
// each of the two limits.
TEST_CASE("Pipelined requests of all sizes are answered in order",
          "[regression][pipelining]") {
  using namespace RpcLoad;
  Server server;

  SECTION("many small ones") {
    Client client(server);
    std::vector<std::string> bodies;
    for (int id = 1; id <= 40; ++id) bodies.push_back(call(id, "eth_chainId"));
    client.send(bodies);
    for (int id = 1; id <= 40; ++id) {
      INFO("answer " << id);
      const json answer = client.read();
      REQUIRE(answer.is_object());
      CHECK(answer.at("id") == id);
      CHECK(accepted(answer));
    }
  }
  SECTION("small and large ones mixed") {
    Client client(server);
    std::vector<std::string> bodies;
    for (int id = 1; id <= 24; ++id) bodies.push_back(call(id, id % 8 == 3 ? "web3_clientVersion" : "eth_chainId"));
    client.send(bodies);
    for (int id = 1; id <= 24; ++id) {
      INFO("answer " << id);
      const json answer = client.read();
      REQUIRE(answer.is_object());
      CHECK(answer.at("id") == id);
      const size_t expected = id % 8 == 3 ? largeBytes : smallAnswer.size();
      CHECK(answer.at("result").get_ref<const std::string&>().size() == expected);
    }
    CHECK(server.rpc.large == 3);
    CHECK(server.rpc.small == 21);
  }
  SECTION("another client is served while one does not read") {
    Client silent(server);
    silent.send({call(1, "web3_clientVersion"), call(2, "web3_clientVersion")});
    REQUIRE(reaches(server.rpc.large, 1, 30s));
    Client other(server);
    other.send({call(5, "eth_chainId")});
    const json answer = other.read();
    REQUIRE(answer.is_object());
    CHECK(answer.at("id") == 5);
    CHECK(accepted(answer));
  }
}
