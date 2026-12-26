/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// One JSON-RPC request must not stop the
// node, block its State or get a wrong answer.
//
// No test here starts the node: there is no CometBFT process and no HTTP
// connection. The blocks are given to the node directly, and the request bodies go
// to parseJsonRpcRequest(), the function that writes the body of each HTTP answer.
// Requests that end the process on an older version run in a child process.
#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/common.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "net/http/httpparser.h"
#include "net/http/jsonrpc/call.h"
#include "utils/ecdsa.h"
#include "utils/finalizedblock.h"
#include "utils/tx.h"
#include "../sdktestsuite.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <format>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace RpcRequests {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint64_t legacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t price = 2'500'000'000ULL;
constexpr uint64_t epochSeconds = 1'700'000'000;
constexpr uint64_t blockGas = COMETBFT_BLOCK_PARAM_MAX_GAS;
const std::string hugeGas = "0x7fffffffffffffff"; // The largest value a simulation accepts.
const std::string chainIdAnswer = "0x1f90";       // 8080, the chain ID of the test options.

const PrivKey signerKey(Hash(uint256_t(29)));
const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(signerKey));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();
const Address eoa(Hex::toBytes("0xa0000000000000000000000000000000000000e1"));

// Reverts with Error(string). The string is the single byte 0xff, which is not UTF-8.
const Bytes badText = Hex::toBytes("0x6308c379a060e01b6000526020600452600160245260ff60445360646000fd");
// Returns the gas that is left.
const Bytes gasLeft = Hex::toBytes("0x5a5f5260205ff3");
// Reverts when more than 0x02000000 (33,554,432) gas is left, a little more than a block has.
const Bytes gasGate = Hex::toBytes("0x63020000005a11600b57005b5f5ffd");
// JUMPDEST PUSH0 JUMP: never ends by itself.
const Bytes looper = Hex::toBytes("0x5b5f56");
// Returns the first 32 bytes of its input.
const Bytes echo = Hex::toBytes("0x5f355f5260205ff3");

const std::vector<Bytes> runtimes{badText, gasLeft, gasGate, looper, echo};
const Address badTextAt = generateContractAddress(uint64_t(0), sender);
const Address gasLeftAt = generateContractAddress(uint64_t(1), sender);
const Address gasGateAt = generateContractAddress(uint64_t(2), sender);
const Address looperAt = generateContractAddress(uint64_t(3), sender);
const Address echoAt = generateContractAddress(uint64_t(4), sender);

std::string quantity(uint64_t value) { return std::format("0x{:x}", value); }
std::string hex(const Bytes& data) { return Hex::fromBytes(data, true).get(); }

Bytes deployment(const Bytes& runtime) {
  const auto size = static_cast<uint8_t>(runtime.size());
  Bytes init{0x60, size, 0x60, 0x0a, 0x5f, 0x39, 0x60, size, 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  return init;
}

CometBlock blockAt(uint64_t height, std::vector<Bytes> transactions) {
  transactions.emplace_back(32, 0); // The random number at the end of each block.
  return CometBlock{
    .height = height,
    .timeNanos = epochSeconds * 1'000'000'000 + height * 1'000,
    .proposerAddr = Comet::getCometAddressFromPubKey(validator),
    .txs = std::move(transactions),
    .hash = Hash(uint256_t(height)).asBytes(),
    .prevHash = Hash(uint256_t(height - 1)).asBytes(),
  };
}

Options optionsFor(const std::string& root, IndexingMode mode) {
  const auto base = SDKTestSuite::getOptionsForTest(root);
  return Options(root, base.getWeb3ClientVersion(), base.getVersion(), base.getChainID(),
    base.getChainOwner(), base.getChainOwnerInitialBalance(), base.getHttpPort(), base.getEventBlockCap(),
    base.getEventLogCap(), base.getStateDumpTrigger(), mode, base.getCometBFT());
}

struct Chain final : Blockchain {
  using Blockchain::Blockchain;

  int largeAnswers = 0;

  // Answers with 9 MB, for the size limit of a batch.
  json web3_clientVersion(const json&) override {
    ++largeAnswers;
    return std::string(9'000'000, 'x');
  }

  // CometBFT has stored this block, but the node has not executed it.
  void storeOnly(const CometBlock& body) {
    const auto block = std::make_shared<const FinalizedBlock>(
      FinalizedBlock::fromCometBlock(body, opt().getChainID()));
    fbCache_.insert(block);
    for (size_t i = 0; i < block->getTxs().size(); ++i) {
      putTx(block->getTxs()[i]->hash(), TxCacheValueType{block->getNHeight(), i});
    }
  }

  // Held for writing while the node executes and publishes a block.
  auto& publicationMutex() { return simulationPublicationMutex_; }
};

json request(int id, const std::string& method, json params = json::array()) {
  return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
}
json atLatest(json transaction) { return json::array({std::move(transaction), "latest"}); }

json callTo(const Address& to) {
  return json{{"from", sender.hex(true).get()}, {"to", to.hex(true).get()}};
}
json creationOf(const Bytes& initcode) {
  return json{{"from", sender.hex(true).get()}, {"data", hex(initcode)}};
}

// The error code of an answer, 0 when it is not an error.
int errorCode(const json& answer) {
  if (!answer.is_object() || !answer.contains("error")) return 0;
  return answer.at("error").at("code").get<int>();
}
json resultOf(const json& answer) {
  if (!answer.is_object() || !answer.contains("result")) return "no result";
  return answer.at("result");
}

// What an HTTP client gets for this body. Null: the node could not write any answer.
json post(Chain& chain, const std::string& body) {
  try {
    return json::parse(parseJsonRpcRequest(body, chain));
  } catch (const std::exception&) {
    return nullptr;
  }
}

// Runs `work` in a child process that lives for 10 seconds at most and returns the
// text it produced. Nothing: the child crashed, threw or did not finish.
template <typename Work> std::optional<std::string> inChild(Work work) {
  int fds[2];
  REQUIRE(::pipe(fds) == 0);
  const pid_t child = ::fork();
  if (child == 0) {
    // The test runner reports these signals as its own failures. End quietly instead.
    for (const int number : {SIGABRT, SIGBUS, SIGSEGV, SIGALRM}) ::signal(number, SIG_DFL);
    const rlimit noCoreFile{0, 0};
    ::setrlimit(RLIMIT_CORE, &noCoreFile);
    ::alarm(10);
    ::close(fds[0]);
    try {
      const std::string text = work();
      size_t sent = 0;
      while (sent < text.size()) {
        const ssize_t written = ::write(fds[1], text.data() + sent, text.size() - sent);
        if (written <= 0) ::_exit(2);
        sent += static_cast<size_t>(written);
      }
    } catch (...) {
      ::_exit(1);
    }
    ::_exit(0);
  }
  ::close(fds[1]);
  std::string text;
  char buffer[4096];
  while (child > 0) {
    const ssize_t got = ::read(fds[0], buffer, sizeof(buffer));
    if (got > 0) text.append(buffer, static_cast<size_t>(got));
    else if (got == 0 || errno != EINTR) break;
  }
  ::close(fds[0]);
  REQUIRE(child > 0);
  int status = 0;
  pid_t waited = 0;
  do { waited = ::waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
  REQUIRE(waited == child);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return std::nullopt;
  return text;
}

struct Node {
  const std::string root;
  const Options options;
  Chain chain;

  explicit Node(const std::string& label, IndexingMode mode = IndexingMode::RPC_TRACE)
    : root(SDKTestSuite::createTestDumpPath(label)), options(optionsFor(root, mode)), chain(options, root) {}

  State& state() { return chain.state(); }
  uint64_t nonce() { return state().getNativeNonce(sender); }

  Bytes sign(const std::optional<Address>& to, const Bytes& data, uint64_t nonce, uint64_t gas) const {
    return TxBlock(to, sender, data, options.getChainID(), nonce, 0, 0, price, gas, signerKey, {}).rlpSerialize();
  }
  std::vector<CometExecTxResult> finalize(const CometBlock& block) {
    std::vector<CometExecTxResult> results;
    Bytes appHash;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(block), appHash, results, updates);
    return results;
  }
  void advanceTo(uint64_t height) {
    while (state().getHeight() < height) (void)finalize(blockAt(state().getHeight() + 1, {}));
  }
  // Genesis, one block with the contracts, then empty blocks up to `height`.
  void start(uint64_t height) {
    state().initChain(legacy - 3, epochSeconds, {{validator, 10}});
    state().setBalance(sender, uint256_t("1000000000000000000000"));
    std::vector<Bytes> deployments;
    for (const auto& runtime : runtimes) {
      deployments.push_back(sign(std::nullopt, deployment(runtime), deployments.size(), 1'000'000));
    }
    for (const auto& result : finalize(blockAt(legacy - 2, deployments))) REQUIRE(result.code == 0);
    REQUIRE(state().getContractCode(echoAt) == echo);
    advanceTo(height);
  }
  json rpc(const std::string& method, json params) {
    return jsonrpc::call(request(1, method, std::move(params)), chain);
  }
};

} // namespace RpcRequests

// On the older version the text broke the writer of the answer, outside
// of any handler: the whole node ended.
TEST_CASE("An error text that is not valid UTF-8 still gives a normal answer",
          "[regression][error-text]") {
  using namespace RpcRequests;
  Node node("rpcErrorText");
  node.start(legacy + 1);
  const std::string replacement = "\xEF\xBF\xBD"; // U+FFFD, written in place of a bad byte.
  const std::string revertData = "0x08c379a0" + std::string(62, '0') + "20" + std::string(62, '0') + "01"
    + "ff" + std::string(62, '0');

  for (const std::string method : {"eth_call", "eth_estimateGas"}) {
    INFO(method);
    const json called = post(node.chain, request(5, method, atLatest(callTo(badTextAt))).dump());
    CHECK(errorCode(called) == -32000);
    if (errorCode(called) != 0) {
      CHECK(called.at("jsonrpc") == "2.0");
      CHECK(called.at("id") == 5);
      CHECK(called.at("error").at("message").get<std::string>().find(replacement) != std::string::npos);
      // The exact bytes are still there for a program.
      CHECK(called.at("error").at("data") == revertData);
    }
    // The same without any contract on the chain: the code comes with the request.
    const json created = post(node.chain, request(6, method, atLatest(creationOf(badText))).dump());
    CHECK(errorCode(created) == -32000);
    if (errorCode(created) != 0) {
      CHECK(created.at("error").at("message").get<std::string>().find(replacement) != std::string::npos);
    }
  }

  // The other calls of a batch get their answers.
  const json batch = post(node.chain, json::array({
    request(1, "eth_call", atLatest(callTo(badTextAt))), request(2, "eth_chainId")}).dump());
  CHECK(batch.is_array());
  if (batch.is_array()) {
    REQUIRE(batch.size() == 2);
    CHECK(errorCode(batch.at(0)) == -32000);
    CHECK(resultOf(batch.at(1)) == chainIdAnswer);
  }

  // A body that is not JSON at all: the parser quotes the bad byte in its error.
  CHECK(errorCode(post(node.chain, "\xFF")) == -32700);

  // The trace of a mined transaction holds the same text.
  const Bytes raw = node.sign(badTextAt, {}, node.nonce(), 100'000);
  const auto results = node.finalize(blockAt(legacy + 2, {raw}));
  REQUIRE(results.front().code != 0);
  const json trace = resultOf(post(node.chain, request(7, "debug_traceTransaction",
    json::array({Utils::sha3(raw).hex(true).get(), json::object({{"tracer", "callTracer"}})})).dump()));
  CHECK(trace.is_object());
  if (trace.is_object()) {
    CHECK(trace.at("revertReason").get<std::string>().find(replacement) != std::string::npos);
  }
}

// On the older version the caller chose the gas, so an endless loop
// held the State lock for ever and the node applied no more blocks.
TEST_CASE("A simulation never gets more gas than a block has",
          "[regression][simulation-gas]") {
  using namespace RpcRequests;
  Node node("nodeSimulationGas");
  node.start(legacy - 1);
  // The first height estimates for a legacy block, the second for a new one.
  for (const uint64_t height : {legacy - 1, legacy + 1}) {
    INFO("state height " << height);
    node.advanceTo(height);

    json gate = callTo(gasGateAt);
    gate["gas"] = hugeGas;
    CHECK(resultOf(node.rpc("eth_estimateGas", atLatest(gate))).get<std::string>().starts_with("0x"));

    json left = callTo(gasLeftAt);
    const auto gasSeen = [&](const std::string& gas) {
      left["gas"] = gas;
      const std::string word = resultOf(node.rpc("eth_call", atLatest(left))).get<std::string>();
      REQUIRE(word.size() == 66);
      return std::stoull(word.substr(50), nullptr, 16);
    };
    const uint64_t seen = gasSeen(hugeGas);
    // Stop here without the limit: the loops below would not end.
    REQUIRE(seen <= blockGas);
    CHECK(seen > blockGas - 100'000);
    // A smaller value is used as it is.
    const uint64_t smaller = gasSeen("0x186a0");
    CHECK(smaller < 100'000);
    CHECK(smaller > 70'000);

    json loop = callTo(looperAt);
    loop["gas"] = hugeGas;
    json loopInCreation = creationOf(looper);
    loopInCreation["gas"] = hugeGas;
    for (const std::string method : {"eth_call", "eth_estimateGas"}) {
      INFO(method);
      CHECK(errorCode(node.rpc(method, atLatest(loop))) != 0);
      CHECK(errorCode(node.rpc(method, atLatest(loopInCreation))) != 0);
    }
  }
}

// On the older version the missing field was read from invalid memory: the
// node aborted, or put memory content in the answer.
TEST_CASE("A request without an id gets an error and does not break its batch",
          "[regression][missing-id]") {
  using namespace RpcRequests;
  const std::string root = SDKTestSuite::createTestDumpPath("missingId");
  Chain chain(SDKTestSuite::getOptionsForTest(root), root);
  const std::string withoutId = R"({"jsonrpc":"2.0","method":"eth_chainId"})";

  const auto alone = inChild([&] { return parseJsonRpcRequest(withoutId, chain); });
  CHECK(alone.has_value());
  const json answer = json::parse(alone.value_or("null"), nullptr, false);
  CHECK(errorCode(answer) == -32600);
  CHECK((answer.contains("id") && answer.at("id").is_null()));
  CHECK_FALSE(answer.contains("result"));

  const std::string body = "[" + request(1, "eth_chainId").dump() + "," + withoutId + ","
    + request(3, "eth_chainId").dump() + "]";
  const auto together = inChild([&] { return parseJsonRpcRequest(body, chain); });
  const json batch = json::parse(together.value_or("null"), nullptr, false);
  REQUIRE(batch.is_array());
  REQUIRE(batch.size() == 3);
  CHECK(batch.at(0).at("id") == 1);
  CHECK(resultOf(batch.at(0)) == chainIdAnswer);
  CHECK(errorCode(batch.at(1)) == -32600);
  CHECK((batch.at(1).contains("id") && batch.at(1).at("id").is_null()));
  CHECK(batch.at(2).at("id") == 3);
  CHECK(resultOf(batch.at(2)) == chainIdAnswer);

  // A batch element that is not a request gets a complete error answer too.
  const auto mixed = inChild([&] {
    return parseJsonRpcRequest("[5," + request(6, "eth_chainId").dump() + "]", chain);
  });
  const json answers = json::parse(mixed.value_or("null"), nullptr, false);
  REQUIRE(answers.is_array());
  REQUIRE(answers.size() == 2);
  CHECK(errorCode(answers.at(0)) != 0);
  CHECK(answers.at(0).value("jsonrpc", "") == "2.0");
  CHECK((answers.at(0).contains("id") && answers.at(0).at("id").is_null()));
  CHECK(resultOf(answers.at(1)) == chainIdAnswer);

  // An explicit null is a valid id.
  json null = request(1, "eth_chainId");
  null["id"] = nullptr;
  CHECK(resultOf(post(chain, null.dump())) == chainIdAnswer);
}

// A quarter of a million levels fit in one request. Copying such a value uses
// one stack frame per level and ended the node. The depths here are harmless.
TEST_CASE("JSON that nests deeper than 64 levels is refused",
          "[regression][json-depth]") {
  using namespace RpcRequests;
  const std::string root = SDKTestSuite::createTestDumpPath("jsonDepth");
  Chain chain(SDKTestSuite::getOptionsForTest(root), root);
  const std::string head = R"({"jsonrpc":"2.0","id":7,"method":"eth_chainId","note":)";
  // The request object is the first level.
  const auto nested = [&](size_t levels) {
    return head + std::string(levels - 1, '[') + std::string(levels - 1, ']') + "}";
  };

  CHECK(resultOf(post(chain, nested(64))) == chainIdAnswer);
  for (const size_t levels : {size_t(65), size_t(400)}) {
    INFO(levels << " levels");
    const json refused = post(chain, nested(levels));
    CHECK(errorCode(refused) == -32600);
    CHECK_FALSE(refused.contains("result"));
    // The same inside a batch, which is one more level.
    const json batch = post(chain, "[" + nested(levels - 1) + "]");
    CHECK(errorCode(batch) == -32600);
  }

  // Brackets inside a text are not levels, also after an escaped quote.
  CHECK(resultOf(post(chain, head + "\"" + std::string(500, '[') + "\\\"" + std::string(500, '{') + "\"}"))
        == chainIdAnswer);
  // Values side by side are not levels either.
  std::string wide = head + "[";
  for (int i = 0; i < 500; ++i) wide += "[],{},";
  CHECK(resultOf(post(chain, wide + "[]]}")) == chainIdAnswer);
}

// A batch had no limit, so one request could run thousands of calls and keep
// all their answers in memory.
TEST_CASE("A batch is limited in calls and in answer size",
          "[regression][batch-limits]") {
  using namespace RpcRequests;
  const std::string root = SDKTestSuite::createTestDumpPath("batchLimits");
  Chain chain(SDKTestSuite::getOptionsForTest(root), root);

  json calls = json::array();
  for (int i = 0; i < 1'000; ++i) calls.push_back(request(i, "eth_chainId"));
  const json accepted = post(chain, calls.dump());
  REQUIRE(accepted.is_array());
  REQUIRE(accepted.size() == 1'000);
  int answered = 0;
  for (int i = 0; i < 1'000; ++i) {
    const json& answer = accepted.at(static_cast<size_t>(i));
    if (answer.at("id") == i && resultOf(answer) == chainIdAnswer) ++answered;
  }
  CHECK(answered == 1'000);

  calls.push_back(request(1'000, "eth_chainId"));
  const json refused = post(chain, calls.dump());
  CHECK(refused.is_object()); // One error for the whole batch.
  CHECK(errorCode(refused) == -32600);

  // Three answers of 9 MB pass the limit of 25 MB, so the last two calls do not run.
  json large = json::array();
  for (int i = 1; i <= 5; ++i) large.push_back(request(i, "web3_clientVersion"));
  const json answers = post(chain, large.dump());
  REQUIRE(answers.is_array());
  REQUIRE(answers.size() == 5);
  CHECK(chain.largeAnswers == 3);
  for (size_t i = 0; i < 5; ++i) {
    INFO("call " << i + 1);
    CHECK(answers.at(i).at("jsonrpc") == "2.0");
    CHECK(answers.at(i).at("id") == static_cast<int>(i + 1));
    CHECK(errorCode(answers.at(i)) == (i < 3 ? 0 : -32003));
    CHECK(answers.at(i).contains("result") == (i < 3));
  }
}

// The old patterns accepted a comma as an address digit, and needed quadratic
// time and one stack frame per character for a long number.
TEST_CASE("Addresses and hex quantities are checked strictly and quickly",
          "[regression][hex-parsing]") {
  using namespace RpcRequests;
  const std::string address = "0xabcdefABCDEF0123456789abcdefABCDEF012345";
  CHECK(jsonrpc::parse<Address>(json(address)) == Address(Hex::toBytes(address)));
  for (const size_t position : {size_t(2), size_t(20), address.size() - 1}) {
    INFO("comma at " << position);
    std::string wrong = address;
    wrong[position] = ',';
    CHECK_THROWS_AS(jsonrpc::parse<Address>(json(wrong)), jsonrpc::Error);
  }

  CHECK(jsonrpc::parse<uint256_t>(json("0x" + std::string(64, 'f')))
        == std::numeric_limits<uint256_t>::max());
  CHECK(jsonrpc::parse<uint256_t>(json("0x0")) == uint256_t(0));
  CHECK(jsonrpc::parse<uint64_t>(json("0xaBcDeF0123456789")) == 0xabcdef0123456789ULL);
  for (const std::string wrong : {"", "0", "0x", "0x00", "0x01", "0X1", "x1", "0x1g", "0xg1", "0x1,2", "0x 1", "0x-1"}) {
    INFO("quantity '" << wrong << "'");
    CHECK_THROWS_AS(jsonrpc::parse<uint256_t>(json(wrong)), jsonrpc::Error);
  }

  // Close to the size limit of one HTTP request. The old pattern could need many
  // minutes for the second one, or use up the stack for both.
  const std::string longDigits = "0x" + std::string(400'000, '1');
  const auto refusal = [](const std::string& value) {
    return inChild([&] {
      try {
        (void)jsonrpc::parse<uint64_t>(json(value));
      } catch (const jsonrpc::Error& error) {
        return std::to_string(error.code());
      }
      return std::string("accepted");
    }).value_or("crashed or too slow");
  };
  CHECK(refusal(longDigits) == "-32602");       // A number, but above 64 bits.
  CHECK(refusal(longDigits + "g") == "-32601"); // Not a number.
}

// "input" was ignored: the call ran with empty data and gave a wrong result.
TEST_CASE("Simulations accept the call data as input or as data",
          "[regression][input-field]") {
  using namespace RpcRequests;
  Node node("inputField");
  node.start(legacy + 1);
  const std::string first = "0x" + std::string(62, '0') + "2a";
  const std::string second = "0x" + std::string(62, '0') + "2b";
  const auto call = [&](const std::string& method, const Address& to, const json& input, const json& data) {
    json transaction = callTo(to);
    if (!input.is_discarded()) transaction["input"] = input;
    if (!data.is_discarded()) transaction["data"] = data;
    return node.rpc(method, atLatest(transaction));
  };
  const json absent(json::value_t::discarded);

  CHECK(resultOf(call("eth_call", echoAt, first, absent)) == first);
  CHECK(resultOf(call("eth_call", echoAt, absent, first)) == first);
  CHECK(resultOf(call("eth_call", echoAt, first, first)) == first);
  CHECK(resultOf(call("eth_call", echoAt, first, nullptr)) == first);
  CHECK(resultOf(call("eth_call", echoAt, nullptr, first)) == first);
  CHECK(resultOf(call("eth_call", echoAt, absent, absent)) == "0x" + std::string(64, '0'));
  CHECK(errorCode(call("eth_call", echoAt, first, second)) == -32602);
  CHECK(errorCode(call("eth_estimateGas", echoAt, first, second)) == -32602);
  CHECK(errorCode(call("eth_call", echoAt, "0x123", absent)) != 0); // Half a byte.

  // The sender pays for the call data, so an estimate without it is too low.
  const std::string wide = hex(Bytes(1'000, 0x01));
  const json expected = resultOf(call("eth_estimateGas", eoa, absent, wide));
  CHECK(expected == quantity(61'000)); // 21,000 + 10 x 4 x 1,000
  CHECK(resultOf(call("eth_estimateGas", eoa, wide, absent)) == expected);
}

// Five of these queries showed a block that the node had not executed yet,
// while eth_getBlockByNumber said that it does not exist.
TEST_CASE("No query shows a block before the node has executed it",
          "[regression][future-block]") {
  using namespace RpcRequests;
  Node node("futureBlock");
  node.start(legacy + 1);
  const uint64_t height = legacy + 2;
  const Bytes raw = node.sign(eoa, {}, node.nonce(), 21'000);
  const CometBlock body = blockAt(height, {raw});
  node.chain.storeOnly(body);

  const std::string number = quantity(height);
  const std::string blockHash = Hash(uint256_t(height)).hex(true).get();
  const std::string txHash = Utils::sha3(raw).hex(true).get();
  const std::vector<std::pair<std::string, json>> queries{
    {"eth_getBlockByNumber", json::array({number, false})},
    {"eth_getBlockByHash", json::array({blockHash, false})},
    {"eth_getBlockTransactionCountByNumber", json::array({number})},
    {"eth_getBlockTransactionCountByHash", json::array({blockHash})},
    {"eth_getTransactionByHash", json::array({txHash})},
    {"eth_getTransactionByBlockNumberAndIndex", json::array({number, "0x0"})},
    {"eth_getTransactionByBlockHashAndIndex", json::array({blockHash, "0x0"})},
    {"eth_getTransactionReceipt", json::array({txHash})},
  };
  for (const auto& [method, params] : queries) {
    INFO(method);
    CHECK(resultOf(node.rpc(method, params)).is_null());
  }

  REQUIRE(node.finalize(body).front().code == 0);
  for (const auto& [method, params] : queries) {
    INFO(method);
    const json answer = node.rpc(method, params);
    CHECK(answer.contains("result"));
    CHECK_FALSE(resultOf(answer).is_null());
  }
  CHECK(resultOf(node.rpc("eth_getBlockTransactionCountByNumber", json::array({number}))) == "0x1");
}

// The test holds the lock that the node holds while it executes and
// publishes a block.
TEST_CASE("Log queries and new simulations wait for a block",
          "[regression][publication-lock]") {
  using namespace RpcRequests;
  Node node("nodePublicationLock");
  node.start(legacy + 1);

  SECTION("eth_getLogs does not read the event database while a block is written") {
    // A query that still reads makes the commit of the block fail, and then the node
    // refuses all later blocks.
    std::unique_lock publishing(node.chain.publicationMutex());
    auto logs = std::async(std::launch::async, [&] {
      return node.rpc("eth_getLogs", json::array({json{{"fromBlock", quantity(legacy)}, {"toBlock", "latest"}}}));
    });
    CHECK(logs.wait_for(1s) == std::future_status::timeout);
    publishing.unlock();
    CHECK(resultOf(logs.get()).is_array());
  }

  SECTION("a block that waits goes before later simulations") {
    // One simulation runs. Without this order, others could start one after the other
    // and keep the block out for as long as they come.
    std::shared_lock running(node.chain.publicationMutex());
    auto block = std::async(std::launch::async, [&] { std::unique_lock publishing(node.chain.publicationMutex()); });
    std::future<json> later;
    bool waits = false;
    const auto deadline = Clock::now() + 3s;
    while (!waits && Clock::now() < deadline) {
      // The first ones can still come before the block.
      later = std::async(std::launch::async, [&] { return node.rpc("eth_call", atLatest(callTo(echoAt))); });
      waits = later.wait_for(500ms) == std::future_status::timeout;
      std::this_thread::sleep_for(5ms);
    }
    CHECK(waits);
    CHECK(block.wait_for(0ms) == std::future_status::timeout);
    running.unlock();
    block.get();
    CHECK(resultOf(later.get()) == "0x" + std::string(64, '0'));
  }
}

// eth_getBlockByNumber gave an internal error for these valid blocks.
TEST_CASE("Blocks without gas rows and large old blocks can be shown",
          "[regression][block-gas-sum]") {
  using namespace RpcRequests;

  SECTION("a node with indexing DISABLED shows the declared gas") {
    Node node("noIndex", IndexingMode::DISABLED);
    node.start(legacy - 1);
    for (const uint64_t height : {legacy, legacy + 1}) {
      INFO("height " << height);
      const uint64_t n = node.nonce();
      const auto results = node.finalize(blockAt(height,
        {node.sign(eoa, {}, n, 30'000), node.sign(looperAt, {}, n + 1, 40'000)}));
      REQUIRE(results.size() == 3);
      REQUIRE(results[0].code == 0);
      REQUIRE(results[1].code != 0);
      const json block = resultOf(node.rpc("eth_getBlockByNumber", json::array({quantity(height), true})));
      CHECK(block.is_object());
      if (!block.is_object()) continue;
      CHECK(block.at("gasUsed") == quantity(70'000));
      CHECK(block.at("transactions").size() == 2);
    }
    const json empty = resultOf(node.rpc("eth_getBlockByNumber", json::array({quantity(legacy - 1), false})));
    REQUIRE(empty.is_object());
    CHECK(empty.at("gasUsed") == "0x0");
  }

  SECTION("a block up to the last legacy height can be above today's limit") {
    Node node("oldLargeBlock");
    node.start(legacy + 1);
    const std::vector<Bytes> raws{node.sign(eoa, {}, 100, 20'000'000), node.sign(eoa, {}, 101, 20'000'000)};
    for (const auto& raw : raws) {
      const TxAdditionalData row{
        .hash = Utils::sha3(raw), .gasUsed = 20'000'000, .succeeded = true, .contractAddress = Address{}};
      node.chain.storage().putTxAdditionalData(row);
    }
    // This test chain begins after the old height, so no other block has it.
    const uint64_t old = legacy - 4;
    node.chain.storeOnly(blockAt(old, raws));
    const json block = resultOf(node.rpc("eth_getBlockByNumber", json::array({quantity(old), false})));
    CHECK(block.is_object());
    if (block.is_object()) CHECK(block.at("gasUsed") == quantity(40'000'000));
    const json receipt = resultOf(node.rpc("eth_getTransactionReceipt",
      json::array({Utils::sha3(raws[1]).hex(true).get()})));
    CHECK(receipt.is_object());
    if (receipt.is_object()) {
      CHECK(receipt.at("gasUsed") == quantity(20'000'000));
      CHECK(receipt.at("cumulativeGasUsed") == quantity(40'000'000));
    }

    // A newer block cannot have this sum, so the rows are wrong: still an error.
    node.chain.storeOnly(blockAt(legacy + 1, raws));
    CHECK(errorCode(node.rpc("eth_getBlockByNumber", json::array({quantity(legacy + 1), false}))) != 0);
  }
}
