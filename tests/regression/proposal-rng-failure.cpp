#include "libs/catch2/catch_amalgamated.hpp"

// Match the existing direct CometImpl callback oracle in integration/core/comet.cpp.
// Preload dependencies so only Comet's private implementation pointer is exposed.
#include <boost/process.hpp>
#include "utils/options.h"
#include "utils/logger.h"
#define private public
#include "core/comet.h"
#undef private
#include "core/blockchain.h"
#include "net/abci/abcihandler.h"
#include "net/abci/abciserver.h"
#include "utils/db.h"
#include "../sdktestsuite.hpp"

#include <openssl/rand.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>

namespace ProposalRng {
using namespace std::chrono_literals;
namespace abci = tendermint::abci;

// OpenSSL's legacy method dispatch is used only inside a fresh exec child.
// No production hook, provider change, or process-global fault in other tests.
std::atomic<int> entropyResult{1}, entropyCalls{0}, entropyWidth{0};
std::atomic<bool> partialFailure{false};
int entropyBytes(unsigned char* output, int size) {
  ++entropyCalls;
  entropyWidth = size;
  const int result = entropyResult.load();
  if (size > 0 && (result == 1 || partialFailure)) {
    for (int i = 0; i < size; ++i) output[i] = static_cast<unsigned char>(0x31 + 13 * i);
  }
  return result;
}
int entropyReady() { return 1; }
const RAND_METHOD deterministicEntropy{nullptr, entropyBytes, nullptr, nullptr, entropyBytes, entropyReady};
struct EntropyScope {
  const RAND_METHOD* previous = RAND_get_rand_method();
  EntropyScope() { REQUIRE(RAND_set_rand_method(&deterministicEntropy) == 1); }
  ~EntropyScope() { RAND_set_rand_method(previous); }
  void set(int result, bool partial = false) {
    entropyResult = result; partialFailure = partial; entropyCalls = 0; entropyWidth = 0;
  }
};
Bytes expectedEntropy() {
  return Hex::toBytes("313e4b5865727f8c99a6b3c0cddae7f4010e1b2835424f5c697683909daab7c4");
}

struct Fixture {
  const std::string root = SDKTestSuite::createTestDumpPath("proposalRng");
  const Options options = SDKTestSuite::getOptionsForTest(root);
  Blockchain chain{options, "proposal-rng"};
  const PrivKey key{Hex::toBytes("0000000000000000000000000000000000000000000000000000000000000004")};
  const Address sender = Secp256k1::toAddress(Secp256k1::toUPub(key));
  const Address recipient{Hex::toBytes("1234567890123456789012345678901234567890")};
  const Bytes validator = Secp256k1::toPub(PrivKey(Hex::toBytes(
    "0000000000000000000000000000000000000000000000000000000000000002"))).asBytes();
  std::vector<Bytes> txs;
  Fixture() {
    chain.state().initChain(10, 1'700'000'000ULL, {{validator, 10}});
    chain.state().setBalance(sender, uint256_t("1000000000000000000"));
    auto raw = [&](uint64_t nonce) {
      return TxBlock(recipient, sender, Bytes{}, options.getChainID(), nonce, uint256_t(0),
        uint256_t(0), uint256_t(2'500'000'000ULL), uint256_t(30'000), key).rlpSerialize();
    };
    txs = {raw(1), Bytes{0xc0}, raw(0)};
  }
  CometBlock block() const {
    CometBlock result;
    result.height = 11; result.timeNanos = 1'700'000'001'000'000'000ULL;
    result.proposerAddr = Comet::getCometAddressFromPubKey(validator); result.txs = txs;
    return result;
  }
  abci::RequestPrepareProposal request() const {
    abci::RequestPrepareProposal req;
    req.set_height(11); req.set_max_tx_bytes(1'000'000);
    req.mutable_time()->set_seconds(1'700'000'001);
    const auto proposer = Comet::getCometAddressFromPubKey(validator);
    req.set_proposer_address(std::string(proposer.begin(), proposer.end()));
    for (const auto& tx : txs) req.add_txs(std::string(tx.begin(), tx.end()));
    return req;
  }
  std::vector<std::pair<Bytes, Bytes>> snapshot(const std::string& name) {
    const auto path = root + "/" + name;
    chain.state().saveSnapshot(path);
    DB db(path);
    std::vector<std::pair<Bytes, Bytes>> rows;
    for (const auto& row : db.getBatch(Bytes{})) rows.emplace_back(row.key, row.value);
    REQUIRE_FALSE(rows.empty());
    return rows;
  }
  void checkCanonical() {
    CHECK(chain.state().getHeight() == 10);
    CHECK(chain.state().getNativeNonce(sender) == 0);
    CHECK(chain.state().getNativeBalance(sender) == uint256_t("1000000000000000000"));
    CHECK(chain.state().getNativeBalance(recipient) == 0);
  }
  void checkResponse(const abci::ResponsePrepareProposal& response) {
    REQUIRE(response.txs_size() == 3);
    CHECK(response.txs(0) == std::string(txs[2].begin(), txs[2].end()));
    CHECK(response.txs(1) == std::string(txs[0].begin(), txs[0].end()));
    const auto expected = expectedEntropy();
    CHECK(response.txs(2) == std::string(expected.begin(), expected.end()));
  }
};

void utilityChecks() {
  EntropyScope entropy;
  for (int result : {0, -1, 2}) {
    for (bool partial : {false, true}) {
      entropy.set(result, partial);
      bool threw = false; Bytes output;
      try { output = Utils::randBytes(32); } catch (const DynamicException&) { threw = true; }
      std::cerr << "entropy result=" << result << " partial=" << partial << " returned-width="
                << output.size() << " all-zero="
                << std::all_of(output.begin(), output.end(), [](auto byte) { return byte == 0; }) << '\n';
      CHECK(entropyCalls == 1); CHECK(entropyWidth == 32); CHECK(threw); CHECK(output.empty());
    }
  }
  entropy.set(1);
  CHECK(Utils::randBytes(32) == expectedEntropy());
  CHECK(entropyCalls == 1); CHECK(entropyWidth == 32);
  entropy.set(0);
  CHECK_THROWS_AS(Utils::randBytes(-1), DynamicException);
  CHECK(entropyCalls == 0);
  CHECK(Utils::randBytes(0).empty());
  CHECK(entropyCalls == 0);
}

void proposalChecks() {
  Fixture fixture;
  const auto before = fixture.snapshot("before");
  const auto proposal = fixture.block();
  EntropyScope entropy;
  for (int result : {0, -1, 0}) {
    entropy.set(result);
    bool noChange = true;
    std::vector<size_t> ids{77};
    std::vector<Bytes> injected{Bytes{0xa5, 0x5a}};
    const auto originalIds = ids; const auto originalInjected = injected;
    CHECK_THROWS_AS(fixture.chain.buildBlockProposal(1'000'000, proposal, noChange, ids, injected), DynamicException);
    CHECK(entropyCalls == 1); CHECK(entropyWidth == 32);
    CHECK(noChange); CHECK(ids == originalIds); CHECK(injected == originalInjected);
    fixture.checkCanonical();
  }
  entropy.set(1);
  bool noChange = true; std::vector<size_t> ids; std::vector<Bytes> injected;
  REQUIRE_NOTHROW(fixture.chain.buildBlockProposal(1'000'000, proposal, noChange, ids, injected));
  CHECK_FALSE(noChange); CHECK((ids == std::vector<size_t>{2, 0}));
  REQUIRE(injected.size() == 1); CHECK(injected[0] == expectedEntropy());
  CometBlock decided = proposal;
  decided.txs = {fixture.txs[2], fixture.txs[0], injected[0]};
  bool accepted = false; fixture.chain.validateBlockProposal(decided, accepted); CHECK(accepted);
  fixture.checkCanonical();
  CHECK(fixture.snapshot("after") == before);
}

void callbackChecks() {
  Fixture fixture;
  const auto before = fixture.snapshot("before");
  Comet comet(&fixture.chain, "rng-callback", fixture.options);
  auto* handler = reinterpret_cast<ABCIHandler*>(comet.impl_.get());
  REQUIRE(handler != nullptr);
  const auto request = fixture.request();
  EntropyScope entropy;
  for (int result : {0, -1, 0}) {
    entropy.set(result);
    abci::ResponsePrepareProposal response;
    response.add_txs("unchanged-response-marker");
    const auto beforeResponse = response.SerializeAsString();
    CHECK_THROWS_AS(handler->prepare_proposal(request, &response), DynamicException);
    CHECK(response.SerializeAsString() == beforeResponse);
    CHECK(entropyCalls == 1);
  }
  entropy.set(1);
  abci::ResponsePrepareProposal response;
  REQUIRE_NOTHROW(handler->prepare_proposal(request, &response));
  fixture.checkResponse(response);
  fixture.checkCanonical(); CHECK(fixture.snapshot("after") == before);
}

int connectPeer(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_un address{}; address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) { ::close(fd); return -1; }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(fd); return -1;
  }
  return fd;
}
bool readable(int fd, int milliseconds) {
  pollfd descriptor{fd, POLLIN, 0};
  return ::poll(&descriptor, 1, milliseconds) > 0;
}
bool sendRequest(int fd, const abci::Request& request) {
  const auto bytes = request.SerializeAsString();
  uint64_t size = bytes.size(); Bytes frame;
  do { auto byte = static_cast<uint8_t>(size & 0x7f); size >>= 7;
       frame.push_back(byte | (size ? 0x80 : 0)); } while (size);
  frame.insert(frame.end(), bytes.begin(), bytes.end());
  size_t sent = 0;
  while (sent < frame.size()) {
    const auto count = ::send(fd, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL);
    if (count <= 0) return false;
    sent += static_cast<size_t>(count);
  }
  return true;
}
bool readResponse(int fd, abci::Response& response) {
  auto byte = [&](uint8_t& value) { return readable(fd, 1000) && ::recv(fd, &value, 1, 0) == 1; };
  size_t size = 0;
  for (int shift = 0; shift < 35; shift += 7) {
    uint8_t value; if (!byte(value)) return false;
    size |= static_cast<size_t>(value & 0x7f) << shift;
    if (!(value & 0x80)) {
      if (size == 0 || size > 4096) return false;
      Bytes data(size);
      for (auto& item : data) if (!byte(item)) return false;
      return response.ParseFromArray(data.data(), static_cast<int>(size));
    }
  }
  return false;
}

void transportChecks() {
  Fixture fixture;
  const auto before = fixture.snapshot("before");
  Comet comet(&fixture.chain, "rng-transport", fixture.options);
  auto* handler = reinterpret_cast<ABCIHandler*>(comet.impl_.get());
  const auto socketPath = (std::filesystem::current_path() / "rng.sock").string();
  ABCIServer server(handler, socketPath);
  abci::Request request; *request.mutable_prepare_proposal() = fixture.request();
  EntropyScope entropy;
  for (int attempt = 0; attempt < 2; ++attempt) {
    entropy.set(0, attempt != 0);
    REQUIRE(server.start());
    const int peer = connectPeer(socketPath); REQUIRE(peer >= 0);
    REQUIRE(sendRequest(peer, request));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.running() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    const bool failed = !server.running();
    CHECK(failed); CHECK(entropyCalls == 1);
    uint8_t data = 0;
    const auto peek = ::recv(peer, &data, 1, MSG_PEEK | MSG_DONTWAIT);
    const auto peekError = errno;
    CHECK(peek <= 0);
    if (peek < 0) CHECK((peekError == EAGAIN || peekError == EWOULDBLOCK));
    const auto stopBegin = std::chrono::steady_clock::now();
    REQUIRE(server.stop());
    const auto stopElapsed = std::chrono::steady_clock::now() - stopBegin;
    CHECK(stopElapsed < 2s);
    REQUIRE(readable(peer, 1000)); CHECK(::recv(peer, &data, 1, 0) == 0); ::close(peer);
    std::cerr << "ABCI entropy failed=" << failed << " response-peek=" << peek
              << " stop-ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(stopElapsed).count()
              << "; explicit restart next\n";

    entropy.set(1);
    REQUIRE(server.start());
    const int retryPeer = connectPeer(socketPath); REQUIRE(retryPeer >= 0);
    REQUIRE(sendRequest(retryPeer, request));
    abci::Response response; REQUIRE(readResponse(retryPeer, response));
    REQUIRE(response.has_prepare_proposal()); fixture.checkResponse(response.prepare_proposal());
    CHECK(server.running()); CHECK(entropyCalls == 1);
    REQUIRE(server.stop()); ::close(retryPeer);
  }
  fixture.checkCanonical(); CHECK(fixture.snapshot("after") == before);
}

void runIsolated(int scenario) {
  char directory[] = "/tmp/bdk-rng-test-XXXXXX"; REQUIRE(::mkdtemp(directory) != nullptr);
  const std::string output = std::string(directory) + "/child.log";
  const int outputFd = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600); REQUIRE(outputFd >= 0);
  std::vector<std::string> environmentStrings;
  for (char** value = ::environ; *value; ++value) environmentStrings.emplace_back(*value);
  environmentStrings.push_back("BDK_PROPOSAL_RNG_CHILD=" + std::to_string(scenario));
  std::vector<char*> environment;
  for (auto& value : environmentStrings) environment.push_back(value.data());
  environment.push_back(nullptr);
  char* const arguments[]{const_cast<char*>("/proc/self/exe"), const_cast<char*>("[.proposal-rng-worker]"), nullptr};
  const pid_t child = ::fork();
  if (child == 0) {
    ::dup2(outputFd, STDOUT_FILENO); ::dup2(outputFd, STDERR_FILENO);
    if (::chdir(directory) != 0) ::_exit(126);
    for (int fd = 3; fd < 1024; ++fd) ::close(fd);
    ::execve("/proc/self/exe", arguments, environment.data()); ::_exit(127);
  }
  ::close(outputFd); REQUIRE(child > 0);
  int status = 0; bool completed = false;
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto result = ::waitpid(child, &status, WNOHANG);
    if (result == child) { completed = true; break; }
    if (result < 0 && errno != EINTR) break;
    std::this_thread::sleep_for(10ms);
  }
  if (!completed) { ::kill(child, SIGKILL); while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {} }
  std::ifstream log(output); std::ostringstream text; text << log.rdbuf();
  const auto evidence = std::filesystem::path("proposal_rng-child-evidence"); std::filesystem::create_directories(evidence);
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.is_regular_file()) std::filesystem::copy_file(entry.path(), evidence /
      ("scenario-" + std::to_string(scenario) + "-" + entry.path().filename().string()),
      std::filesystem::copy_options::overwrite_existing);
  }
  std::filesystem::remove_all(directory);
  // Catch's child diagnostics may print Bytes as raw chars. Keep raw logs as
  // evidence, but make the parent's JUnit payload valid ASCII/XML even on red.
  std::string printable;
  constexpr char digits[] = "0123456789abcdef";
  for (unsigned char byte : text.str()) {
    if ((byte >= 0x20 && byte <= 0x7e) || byte == '\n' || byte == '\t') printable += byte;
    else { printable += "\\x"; printable += digits[byte >> 4]; printable += digits[byte & 15]; }
  }
  INFO("isolated scenario=" << scenario << " status=" << status << "\n" << printable);
  REQUIRE(completed); REQUIRE(WIFEXITED(status)); REQUIRE(WEXITSTATUS(status) == 0);
}
} // namespace ProposalRng

TEST_CASE("Entropy helper rejects failed and partial RAND_bytes results", "[regression][proposal-rng]") {
  ProposalRng::runIsolated(1);
}
TEST_CASE("Proposal entropy fail retry keeps outputs and canonical snapshot intact", "[regression][proposal-rng]") {
  ProposalRng::runIsolated(2);
}
TEST_CASE("PrepareProposal entropy failure propagates before wire response append", "[regression][proposal-rng]") {
  ProposalRng::runIsolated(3);
}
TEST_CASE("ABCI entropy callback failure stops and explicitly retries without fabricated success", "[regression][proposal-rng]") {
  ProposalRng::runIsolated(4);
}
TEST_CASE("Proposal entropy isolated worker", "[.proposal-rng-worker]") {
  const auto* scenario = std::getenv("BDK_PROPOSAL_RNG_CHILD"); REQUIRE(scenario != nullptr);
  switch (std::stoi(scenario)) {
    case 1: ProposalRng::utilityChecks(); break;
    case 2: ProposalRng::proposalChecks(); break;
    case 3: ProposalRng::callbackChecks(); break;
    case 4: ProposalRng::transportChecks(); break;
    default: FAIL("Unknown isolated entropy scenario");
  }
}
