/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// The node's own list of waiting transactions, the
// selection of transactions for a block, and what the node does with CometBFT.
//
//   * a transaction that CometBFT did not take stayed in the list for ever.
//   * a transaction refused at a recheck could stay in the list as valid.
//   * one transaction that did not fit kept all later accounts out of a block.
//   * the first block after a restart from a snapshot had parent hash zero.
//   * output of a short cometbft run was lost after its first empty line.
//   * a request for /abci_info on the CometBFT RPC port stopped the node.
//   * looking up the random value of a block as a transaction was an error.
//   * a node that needed more than 5 s to replay old blocks never started.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "core/state.h"
#include "net/http/jsonrpc/call.h"
#include "utils/ecdsa.h"
#include "utils/tx.h"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace mempool_and_blocks {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr uint64_t kLegacy = static_cast<uint64_t>(ContractActivation::lastLegacyHeight);
constexpr uint64_t kPrice = 2'500'000'000;
constexpr uint64_t kEpochSeconds = 1'700'000'000;
constexpr uint64_t kTransfer = 21'000;
constexpr uint64_t kLargeGas = 16'000'000; // two of these do not fit in one block

const uint256_t kRich("1000000000000000000000");
const Address receiver(Hex::toBytes("0x00000000000000000000000000000000000007f1"));
const Bytes validator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

struct Signer {
  PrivKey key;
  Address address;
  explicit Signer(uint64_t seed)
    : key(Hash(uint256_t(seed))), address(Secp256k1::toAddress(Secp256k1::toUPub(key))) {}
};

// The list of waiting transactions is private. An explicit instantiation may name
// an inaccessible member; the product code is unchanged.
template <class Tag, typename Tag::Member Pointer> struct Grant {
  friend typename Tag::Member reveal(Tag) { return Pointer; }
};
struct ModelTag {
  using Member = MempoolModel State::*;
  friend Member reveal(ModelTag);
};
template struct Grant<ModelTag, &State::mempoolModel_>;

// getTxRPC() is protected. This class is never created.
struct TxLookup : Blockchain {
  using Blockchain::getTxRPC;
};

json rpc(Blockchain& chain, const std::string& method, json params) {
  return jsonrpc::call(json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", std::move(params)}}, chain);
}

// A node without CometBFT that is past the last legacy height.
struct Node {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit Node(const std::string& label)
    : root(SDKTestSuite::createTestDumpPath(label)), options(SDKTestSuite::getOptionsForTest(root)),
      chain(options, root) {}

  Node& begin(const std::vector<Signer>& accounts) {
    state().initChain(kLegacy - 1, kEpochSeconds, {{validator, 10}});
    for (const auto& account : accounts) state().setBalance(account.address, kRich);
    while (height() <= kLegacy) block({});
    return *this;
  }

  State& state() { return chain.state(); }
  uint64_t height() { return state().getHeight(); }
  static Hash hashOf(uint64_t height) { return Hash(uint256_t(0xb10c0000 + height)); }

  void block(std::vector<Bytes> txs, bool withParent = true) {
    const uint64_t next = height() + 1;
    txs.emplace_back(32, 0);
    CometBlock body{
      .height = next,
      .timeNanos = kEpochSeconds * 1'000'000'000 + next * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator),
      .txs = std::move(txs),
      .hash = hashOf(next).asBytes(),
      .prevHash = withParent ? hashOf(next - 1).asBytes() : Bytes{},
    };
    Bytes appHash;
    std::vector<CometExecTxResult> results;
    std::vector<CometValidatorUpdate> updates;
    chain.incomingBlock(std::make_unique<CometBlock>(std::move(body)), appHash, results, updates);
    REQUIRE(height() == next);
  }

  Bytes tx(const Signer& from, uint64_t nonce, uint64_t gas = kTransfer, const uint256_t& value = 0,
           const Bytes& data = {}) {
    return TxBlock(receiver, from.address, data, options.getChainID(), nonce, value, 0, kPrice, gas, from.key, {})
      .rlpSerialize();
  }
  TxBlock parse(const Bytes& raw) { return TxBlock(raw, options.getChainID()); }

  // CometBFT asks whether a transaction is good for its mempool.
  bool check(const Bytes& raw, bool recheck = false) {
    int64_t gasWanted = 0;
    bool accept = false;
    chain.checkTx(raw, recheck, gasWanted, accept);
    return accept;
  }

  // The error text of eth_sendRawTransaction. Without CometBFT it always fails.
  std::string sendError(const Bytes& raw) {
    const json answer = rpc(chain, "eth_sendRawTransaction", json::array({Hex::fromBytes(raw, true).get()}));
    REQUIRE(answer.contains("error"));
    return answer.at("error").at("message").get<std::string>();
  }

  // The indices of the transactions this node would put in its next block.
  std::vector<size_t> propose(const std::vector<Bytes>& waiting, uint64_t maxTxBytes) {
    CometBlock body{
      .height = height() + 1,
      .timeNanos = kEpochSeconds * 1'000'000'000 + (height() + 1) * 1'000,
      .proposerAddr = Comet::getCometAddressFromPubKey(validator),
      .txs = waiting,
      .hash = {},
      .prevHash = {},
    };
    bool noChange = true;
    std::vector<size_t> selected;
    std::vector<Bytes> injected;
    chain.buildBlockProposal(maxTxBytes, body, noChange, selected, injected);
    std::sort(selected.begin(), selected.end());
    return selected;
  }
};

constexpr const char* kNotRelayed = "Error relaying transaction via CometBFT";
constexpr const char* kInvalid = "Invalid transaction";

std::string withoutTrailingNewlines(std::string text) {
  while (!text.empty() && text.back() == '\n') text.pop_back();
  return text;
}

// The CometBFT process that a node in this process has started, or 0.
pid_t cometProcess() {
  for (const auto& task : fs::directory_iterator("/proc/self/task")) {
    std::ifstream children(task.path() / "children");
    for (pid_t child = 0; children >> child;) {
      std::ifstream command("/proc/" + std::to_string(child) + "/comm");
      std::string name;
      if (std::getline(command, name) && name == "cometbft-bdk") return child;
    }
  }
  return 0;
}

// A real node. It has no snapshot, so at each start CometBFT sends it all old
// blocks again, and opens its RPC port only after that. Something can happen
// while the node applies the first of them.
class ReplayingNode : public Blockchain {
  public:
    enum class Incident { None, SlowBlock, CometDies, Interrupt };

    ReplayingNode(const Options& options, Incident incident) : Blockchain(options), incident_(incident) {}
    ~ReplayingNode() override { stop(); }

    // The error of the start, or an empty string. Gives up after 40 s.
    std::string tryStart() {
      const std::jthread limit([this](std::stop_token done) {
        for (int i = 0; i < 400 && !done.stop_requested(); ++i) std::this_thread::sleep_for(100ms);
        if (!done.stop_requested()) {
          gaveUp = true;
          interrupt_.request_stop();
        }
      });
      try {
        start(interrupt_.get_token());
      } catch (const std::exception& error) {
        return error.what();
      }
      return "";
    }

    void incomingBlock(
      std::unique_ptr<CometBlock> block, Bytes& appHash,
      std::vector<CometExecTxResult>& txResults, std::vector<CometValidatorUpdate>& validatorUpdates
    ) override {
      const Incident incident = incident_.exchange(Incident::None);
      if (incident != Incident::None) {
        heldHeight = block->height;
        heldAt = std::chrono::steady_clock::now();
        const pid_t comet = cometProcess();
        cometFound = comet != 0;
        if (incident == Incident::SlowBlock) {
          std::this_thread::sleep_for(7s);
        } else if (incident == Incident::CometDies) {
          if (cometFound) ::kill(comet, SIGKILL);
        } else {
          interrupt_.request_stop();
          // The node must end CometBFT now and not wait for this block.
          const fs::path process = "/proc/" + std::to_string(comet);
          for (int i = 0; i < 100 && fs::exists(process); ++i) std::this_thread::sleep_for(100ms);
          cometEnded = !fs::exists(process);
        }
      }
      Blockchain::incomingBlock(std::move(block), appHash, txResults, validatorUpdates);
    }

    // What happened at the incident. Complete when a failed start returns.
    std::atomic<uint64_t> heldHeight = 0;
    std::chrono::steady_clock::time_point heldAt;
    bool cometFound = false;
    bool cometEnded = false;
    std::atomic<bool> gaveUp = false;

  private:
    std::atomic<Incident> incident_;
    std::stop_source interrupt_;
};

} // namespace mempool_and_blocks

TEST_CASE("A transaction that CometBFT did not take can be sent again",
          "[regression][mempool]") {
  using namespace mempool_and_blocks;
  const Signer account(0x5134);
  const Signer other(0x5135);
  Node node("nodeMempool");
  node.begin({account, other});
  const auto model = [&](const Address& who) { return (node.state().*reveal(ModelTag{})).contains(who); };

  // The node could not hand it to CometBFT, and the caller got an error.
  const Bytes first = node.tx(account, 0);
  CHECK(node.sendError(first) == kNotRelayed);
  CHECK_FALSE(model(account.address));
  // The caller tries again at a bad moment, and then again with enough balance.
  node.state().setBalance(account.address, 0);
  CHECK(node.sendError(first) == kInvalid);
  node.state().setBalance(account.address, kRich);
  CHECK(node.sendError(first) == kNotRelayed);

  // CometBFT refuses a transaction after the RPC check, because its mempool is full.
  const Bytes second = node.tx(other, 0);
  const Bytes third = node.tx(other, 1);
  const auto answer = [](const std::string& reason) {
    return json{{"jsonrpc", "2.0"}, {"id", 1},
                {"error", {{"code", -32603}, {"message", "Internal error"}, {"data", reason}}}};
  };
  REQUIRE(node.state().validateTransaction(node.parse(second), false));
  node.chain.sendTransactionResult(1, false, answer("mempool is full: number of txs 5000 (max: 5000)"), "", second);
  CHECK_FALSE(model(other.address));
  CHECK_FALSE(node.check(third)); // nonce 0 is nowhere, so nonce 1 can never run
  CHECK(node.check(second));
  CHECK(node.check(third));

  // It is refused as well when CometBFT already has it. Then it stays.
  node.chain.sendTransactionResult(2, false, answer("tx already exists in cache"), "", second);
  node.chain.sendTransactionResult(3, true, json{{"result", {{"code", 0}}}}, "", third);
  CHECK(node.check(node.tx(other, 2)));
}

TEST_CASE("Replaced transactions leave the list when their nonce is used",
          "[regression][mempool]") {
  using namespace mempool_and_blocks;
  const Signer account(0x5136);
  Node node("nodeReplaced");
  node.begin({account});
  const MempoolModel& model = node.state().*reveal(ModelTag{});

  const Bytes cheap = node.tx(account, 0);
  const Bytes replacement = node.tx(account, 0, kTransfer, 5);
  const Bytes next = node.tx(account, 1);
  for (const auto& raw : {cheap, replacement, next}) REQUIRE(node.check(raw));
  REQUIRE(model.at(account.address).size() == 2);
  REQUIRE(model.at(account.address).at(0).size() == 2);

  node.block({replacement});
  REQUIRE(node.state().getNativeNonce(account.address) == 1);
  REQUIRE(model.contains(account.address));
  CHECK_FALSE(model.at(account.address).contains(0));
  CHECK(model.at(account.address).contains(1)); // still waiting
  CHECK(node.check(next, true));

  node.block({next});
  CHECK_FALSE(model.contains(account.address));
}

TEST_CASE("A transaction refused at a recheck does not carry later ones",
          "[regression][mempool]") {
  using namespace mempool_and_blocks;
  const Signer account(0x5137);
  Node node("nodeRecheck");
  node.begin({account});
  const Bytes first = node.tx(account, 0);
  const Bytes second = node.tx(account, 1);
  const Bytes expensive = node.tx(account, 0, kTransfer, uint256_t("1000000000000000000"));
  const Bytes third = node.tx(account, 2);
  for (const auto& raw : {first, second, expensive}) REQUIRE(node.check(raw));

  // The balance still pays for the cheap ones, but no longer for the expensive one.
  // CometBFT rechecks in the order of arrival and drops what is refused.
  node.state().setBalance(account.address, uint256_t("1000000000000000"));
  CHECK(node.check(first, true));
  REQUIRE_FALSE(node.check(second, true));
  REQUIRE_FALSE(node.check(expensive, true));

  CHECK_FALSE(node.check(third)); // nonce 1 is gone, so nonce 2 can never run
  CHECK(node.check(second));
  CHECK(node.check(third));
}

TEST_CASE("A transaction that does not fit in a block only holds back its own account",
          "[regression][proposal]") {
  using namespace mempool_and_blocks;
  // The proposal goes through the accounts in address order.
  std::vector<Signer> accounts{Signer(0x5138), Signer(0x5139), Signer(0x513a)};
  std::sort(accounts.begin(), accounts.end(),
            [](const Signer& a, const Signer& b) { return a.address < b.address; });
  Node node("nodeProposal");
  node.begin(accounts);

  SECTION("by its gas limit") {
    const std::vector<Bytes> waiting{
      node.tx(accounts[0], 0, kLargeGas), node.tx(accounts[1], 0, kLargeGas), node.tx(accounts[1], 1),
      node.tx(accounts[2], 0), node.tx(accounts[2], 1)};
    CHECK(node.propose(waiting, 1'000'000) == std::vector<size_t>{0, 3, 4});
  }
  SECTION("by its size") {
    const std::vector<Bytes> waiting{
      node.tx(accounts[0], 0), node.tx(accounts[1], 0, 200'000, 0, Bytes(2'000, 0x01)), node.tx(accounts[1], 1),
      node.tx(accounts[2], 0)};
    const uint64_t room = 32 + waiting[0].size() + waiting[3].size();
    CHECK(node.propose(waiting, room) == std::vector<size_t>{0, 3});
  }
}

TEST_CASE("The first block after a snapshot shows its parent hash",
          "[regression][parent-hash]") {
  using namespace mempool_and_blocks;
  const Signer account(0x513b);
  Node before("nodeParentBefore");
  before.begin({account});
  const uint64_t height = before.height();
  const std::string snapshot = before.root + "/saved";
  before.state().saveSnapshot(snapshot);

  Node after("parentAfter");
  after.state().loadSnapshot(snapshot, false);
  REQUIRE(after.height() == height);
  // CometBFT delivers the next block again. The driver does not know its parent yet.
  after.block({}, false);
  after.block({});
  for (uint64_t number = height + 1; number <= height + 2; ++number) {
    CAPTURE(number);
    const auto block = after.chain.getBlock(number);
    REQUIRE(block != nullptr);
    CHECK(block->getPrevBlockHash() == Node::hashOf(number - 1));
    const json answer = rpc(after.chain, "eth_getBlockByNumber", json::array({std::format("0x{:x}", number), false}));
    REQUIRE(answer.contains("result"));
    CHECK(answer.at("result").at("parentHash").get<std::string>() == Node::hashOf(number - 1).hex(true).get());
  }
}

TEST_CASE("The whole output of a short cometbft run is read",
          "[regression][comet-output]") {
  using namespace mempool_and_blocks;
  const fs::path directory = fs::absolute(SDKTestSuite::createTestDumpPath("cometOutput"));
  const fs::path program = directory / "cometbft-bdk"; // the driver looks in its own directory first
  {
    std::ofstream script(program);
    script << "#!/bin/sh\n"
              "printf 'first\\n\\nsecond\\n'\n"
              "printf 'warning\\n\\nerror\\n' >&2\n";
    REQUIRE(script.good());
  }
  fs::permissions(program, fs::perms::owner_all);

  // In a child process, because the directory of the whole process changes.
  const pid_t child = fork();
  REQUIRE(child != -1);
  if (child == 0) {
    alarm(30);
    // The threads that read the output may still use these after a return.
    static std::string out;
    static std::string err;
    if (chdir(directory.c_str()) != 0) _exit(16);
    try {
      Comet::runCometBFT({"version"}, &out, &err);
      // Without the fix nothing waits for the thread that reads the errors.
      std::this_thread::sleep_for(500ms);
    } catch (...) {
      _exit(32);
    }
    int problems = 0;
    if (!out.starts_with("first")) problems |= 1;
    if (withoutTrailingNewlines(out) != "first\n\nsecond") problems |= 2;
    if (!err.starts_with("warning")) problems |= 4;
    if (withoutTrailingNewlines(err) != "warning\n\nerror") problems |= 8;
    _exit(problems);
  }
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  const int problems = WEXITSTATUS(status);
  CAPTURE(problems);
  REQUIRE(problems < 16);
  CHECK((problems & 1) == 0);
  CHECK((problems & 2) == 0); // everything after the empty line was lost
  CHECK((problems & 4) == 0);
  CHECK((problems & 8) == 0);
}

TEST_CASE("Public requests do not disturb a running node",
          "[regression][running-node]") {
  using namespace mempool_and_blocks;
  SDKTestSuite node = SDKTestSuite::createNewEnvironment("testRunningNode");
  node.advanceChain();
  const auto block = node.latest();
  REQUIRE(block != nullptr);

  // CometBFT stores the random value of each block like a transaction.
  const Hash random = Utils::sha3(block->getRandomness().asBytes());
  json stored;
  bool found = false;
  const auto lookup = &TxLookup::getTxRPC;
  for (int i = 0; i < 100 && !found; ++i) {
    found = (node.*lookup)(random, stored);
    if (!found) std::this_thread::sleep_for(100ms); // it is indexed a moment after the block
  }
  INFO(stored.dump());
  REQUIRE(found);
  const json answer = rpc(node, "eth_getTransactionByHash", json::array({random.hex(true).get()}));
  INFO(answer.dump());
  CHECK_FALSE(answer.contains("error"));
  CHECK((answer.contains("result") && answer.at("result").is_null()));

  // Anyone who can reach the CometBFT RPC port can ask for this.
  json info;
  const bool answered = node.getComet().rpcSyncCall("abci_info", json::object(), info);
  INFO(info.dump());
  CHECK(answered);
  bool running = true;
  for (int i = 0; i < 20 && running; ++i) {
    std::this_thread::sleep_for(100ms);
    running = node.getComet().getState() == CometState::RUNNING;
  }
  CHECK(running);
  CHECK_NOTHROW(node.advanceChainWithStatus({}, 5'000));
}

TEST_CASE("A node starts however long it takes to replay its old blocks",
          "[regression][long-replay]") {
  using namespace mempool_and_blocks;
  using Catch::Matchers::ContainsSubstring;
  using Incident = ReplayingNode::Incident;
  const std::string root = SDKTestSuite::createTestDumpPath("testLongReplay");
  const Options options = SDKTestSuite::getOptionsForTest(root);

  uint64_t height = 0;
  {
    ReplayingNode node(options, Incident::None);
    REQUIRE(node.tryStart() == "");
    for (int i = 0; i < 300 && height < 3; ++i) {
      std::this_thread::sleep_for(100ms);
      height = node.state().getHeight();
    }
    REQUIRE(height >= 3);
  }
  {
    // The node does not wait for a CometBFT that is gone.
    ReplayingNode node(options, Incident::CometDies);
    const std::string error = node.tryStart();
    const auto waited = std::chrono::steady_clock::now() - node.heldAt;
    INFO(error);
    REQUIRE(node.heldHeight.load() == 1);
    REQUIRE(node.cometFound);
    CHECK_FALSE(node.gaveUp.load());
    CHECK_THAT(error, ContainsSubstring("Can't connect to the cometbft RPC port"));
    CHECK(static_cast<bool>(waited < 15s));
  }
  {
    // The operator stops the node during the replay.
    ReplayingNode node(options, Incident::Interrupt);
    const std::string error = node.tryStart();
    INFO(error);
    REQUIRE(node.heldHeight.load() == 1);
    REQUIRE(node.cometFound);
    CHECK_FALSE(node.gaveUp.load());
    CHECK_THAT(error, ContainsSubstring("Blockchain startup interrupted"));
    CHECK(node.cometEnded);
  }
  {
    // Without the fix: "Can't connect to the cometbft RPC port" after 5 s, at each start.
    ReplayingNode node(options, Incident::SlowBlock);
    const std::string error = node.tryStart();
    REQUIRE(node.heldHeight.load() == 1);
    CHECK(error == "");
    if (error.empty()) CHECK(node.state().getHeight() >= height);
  }
}
