#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "core/blockchain.h"
#include "utils/evmcconv.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <sstream>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr Address origin = bytes::hex("0x000000000000000000000000000000000000d601");
constexpr Address evm = bytes::hex("0x000000000000000000000000000000000000d602");
constexpr Address native = bytes::hex("0x000000000000000000000000000000000000d603");
constexpr Address identity = bytes::hex("0x0000000000000000000000000000000000000004");
constexpr Address created = bytes::hex("0x000000000000000000000000000000000000d604");
constexpr unsigned maxFrames = 1024;
constexpr rlim_t childStackBytes = 64 * 1024 * 1024;

enum class Route { Evm, Mixed };
enum class Leaf { Call, Create, Precompile };

struct Transcript {
  unsigned frames;
  Route route;
  Leaf leaf;
  unsigned entered = 0;
  unsigned depthDifferences = 0;
  unsigned nativeEntries = 0;
  evmc_status_code terminalStatus = EVMC_FAILURE;
  bool unusedChildGasReturned = false;

  unsigned enter(int32_t depth, bool isNative) noexcept {
    ++entered;
    nativeEntries += isNative;
    depthDifferences += depth != static_cast<int32_t>(entered);
    return entered;
  }

  bool nextIsLeaf() const noexcept { return entered + 1 == frames; }
};

struct OfflineChain : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

// This in-process VM test double issues a finite list of ordinary host calls.
// It keeps gas forwarding independent of the engine's own stack limit so the
// test can exercise BDK's dispatcher and the host's defensive callback.
struct ScriptedVm : evmc_vm {
  Transcript& trace;

  explicit ScriptedVm(Transcript& trace) : evmc_vm{}, trace(trace) {
    execute = [](evmc_vm* raw, const evmc_host_interface* host,
                 evmc_host_context* context, evmc_revision,
                 const evmc_message* message, const uint8_t*, size_t) noexcept {
      auto& trace = static_cast<ScriptedVm*>(raw)->trace;
      if (trace.enter(message->depth, false) == trace.frames) {
        return evmc_result{.status_code = EVMC_SUCCESS, .gas_left = message->gas};
      }

      const bool terminal = trace.nextIsLeaf();
      const auto kind = terminal && trace.leaf == Leaf::Create ? EVMC_CREATE : EVMC_CALL;
      const Address& target = terminal && trace.leaf == Leaf::Precompile ? identity :
        kind == EVMC_CREATE ? created : trace.route == Route::Mixed ? native : evm;
      const uint8_t input = 0;
      const evmc_message child{
        .kind = kind,
        .depth = message->depth + 1,
        .gas = message->gas,
        .recipient = bytes::cast<evmc_address>(target),
        .sender = message->recipient,
        .input_data = &input,
        .input_size = 1,
        .code_address = bytes::cast<evmc_address>(target)
      };
      auto result = host->call(context, &child);
      if (terminal) {
        trace.terminalStatus = result.status_code;
        trace.unusedChildGasReturned = result.gas_left == child.gas;
      }
      return result;
    };
  }
};

// This contract is installed only in the test's in-memory registry.
struct NativeBridge : BaseContract {
  Transcript& trace;

  explicit NativeBridge(Transcript& trace)
    : BaseContract("DepthTestNativeBridge", native, origin, 1), trace(trace) {}

  Bytes evmEthCall(const evmc_message& message, ContractHost* host) override {
    if (trace.enter(message.depth, true) < trace.frames) {
      const auto& target = trace.nextIsLeaf() && trace.leaf == Leaf::Precompile ? identity : evm;
      host->payTo(this, target, 0);
    }
    return {};
  }
};

struct Result {
  bool succeeded = false;
  bool rolledBack = false;
  bool createdAccount = false;
  bool creatorNonceUnchanged = false;
};

Result run(int64_t height, Transcript& trace, const Address& root = evm) {
  const auto path = SDKTestSuite::createTestDumpPath("mixedFrameDepth");
  OfflineChain chain(SDKTestSuite::getOptionsForTest(path), path);
  ExecutionContext::Storage slots;
  ExecutionContext::Accounts accounts;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts code;
  auto context = ExecutionContext::Builder().storage(slots).accounts(accounts)
    .contracts(contracts).evmContracts(code).blockGasLimit(30'000'000)
    .blockNumber(height).blockTimestamp(0).txIndex(0).blockCoinbase(Address{})
    .txOrigin(origin).blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1))
    .txGasPrice(uint256_t(2'500'000'000)).build();

  const auto program = std::make_shared<Bytes>(Bytes{0});
  auto account = context.createAccount(evm);
  account.setNonce(1);
  account.setCode(program, Utils::sha3(*program));
  account.setContractType(ContractType::EVM);
  context.createAccount(origin).setBalance(2);
  context.addContract(native, std::make_unique<NativeBridge>(trace));
  context.commit();

  Result result;
  ScriptedVm vm(trace);
  Gas gas(30'000'000);
  const Bytes input{0};
  EncodedCallMessage message(origin, root, gas, uint256_t(1), input);
  {
    ContractHost host(&vm, chain.storage(), Hash{}, context);
    try {
      host.execute(message);
      result.succeeded = true;
    } catch (const std::exception&) {
      // A rejected frame must surface through the normal execution path.
    }
  }
  result.rolledBack = context.getAccount(origin).getBalance() == 2 &&
    context.getAccount(root).getBalance() == 0;
  result.createdAccount = context.accountExists(created);
  result.creatorNonceUnchanged = context.getAccount(evm).getNonce() == 1;
  return result;
}

struct BoundaryResult {
  Result result;
  Transcript trace;
};

// Keep the reporter's descriptors out of the bounded stack check. Diagnostics
// from an instrumented child belong in a separate file.
BoundaryResult runChild(int64_t height, Transcript trace, const Address& root) {
  int channel[2];
  REQUIRE(pipe(channel) == 0);
  const int log = open("frame-depth-child.log", O_CREAT | O_WRONLY | O_APPEND, 0600);
  REQUIRE(log >= 0);

  std::vector<std::string> environment;
  for (char** entry = environ; *entry != nullptr; ++entry) {
    environment.emplace_back(*entry);
  }
  std::ostringstream specification;
  specification << "BDK_DEPTH_FIXTURE=" << channel[1] << ' ' << height << ' '
                << trace.frames << ' ' << static_cast<int>(trace.route) << ' '
                << static_cast<int>(trace.leaf) << ' ' << (root == native);
  environment.push_back(specification.str());
  std::vector<char*> env;
  for (auto& entry : environment) env.push_back(entry.data());
  env.push_back(nullptr);
  char name[] = "bdkd-tests";
  char filter[] = "[.depth-fixture-child]";
  char* args[]{name, filter, nullptr};

  const pid_t child = fork();
  if (child == 0) {
    close(channel[0]);
    if (dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0) _exit(2);
    close(log);
    // ASan expands each instrumented native frame. Keep the 1024-frame stack
    // check finite and explicit rather than inheriting the host's 8 MiB cap.
    const rlimit stack{childStackBytes, childStackBytes};
    if (setrlimit(RLIMIT_STACK, &stack) != 0) _exit(5);
    alarm(20);
    execve("/proc/self/exe", args, env.data());
    _exit(3);
  }

  close(log);
  close(channel[1]);
  BoundaryResult report{};
  ssize_t size;
  do { size = read(channel[0], &report, sizeof(report)); } while (size < 0 && errno == EINTR);
  close(channel[0]);
  REQUIRE(child > 0);
  int status;
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  REQUIRE(size == static_cast<ssize_t>(sizeof(report)));
  return report;
}

} // namespace

TEST_CASE("Isolated frame depth fixture", "[.depth-fixture-child]") {
  rlimit stack{};
  REQUIRE(getrlimit(RLIMIT_STACK, &stack) == 0);
  REQUIRE(stack.rlim_cur == childStackBytes);
  REQUIRE(stack.rlim_max == childStackBytes);
  const char* specification = std::getenv("BDK_DEPTH_FIXTURE");
  REQUIRE(specification != nullptr);
  std::istringstream fields(specification);
  int channel, route, leaf;
  bool nativeRoot;
  int64_t height;
  unsigned frames;
  REQUIRE(static_cast<bool>(fields >> channel >> height >> frames >> route >> leaf >> nativeRoot));
  Transcript transcript{frames, static_cast<Route>(route), static_cast<Leaf>(leaf)};
  const auto result = run(height, transcript, nativeRoot ? native : evm);
  const BoundaryResult report{result, transcript};
  REQUIRE(write(channel, &report, sizeof(report)) == static_cast<ssize_t>(sizeof(report)));
  close(channel);
}

TEST_CASE("Native and VM frames expose one depth after the activation height",
          "[regression][mixed-runtime-depth]") {
  Transcript historical{4, Route::Mixed, Leaf::Call};
  REQUIRE(run(10, historical, native).succeeded);
  REQUIRE(historical.entered == 4);
  CHECK(historical.nativeEntries == 2);
  CHECK(historical.depthDifferences == 4);

  Transcript activated{4, Route::Mixed, Leaf::Call};
  REQUIRE(run(11, activated, native).succeeded);
  REQUIRE(activated.entered == 4);
  CHECK(activated.nativeEntries == 2);
  CHECK(activated.depthDifferences == 0);
}

TEST_CASE("The shared frame budget admits the limit and rejects the next frame",
          "[regression][mixed-runtime-depth]") {
  const auto height = GENERATE(10, 11);
  const auto frames = GENERATE(maxFrames - 1, maxFrames, maxFrames + 1);
  const auto leaf = GENERATE(Leaf::Call, Leaf::Create, Leaf::Precompile);
  const auto route = leaf == Leaf::Create ? Route::Evm : Route::Mixed;
  const auto& root = leaf == Leaf::Precompile ? native : evm;
  CAPTURE(height, frames, static_cast<int>(leaf));
  const auto [result, trace] = runChild(height, {frames, route, leaf}, root);
  const bool rejected = height == 11 && frames == maxFrames + 1;
  CHECK(result.succeeded == !rejected);
  CHECK(result.rolledBack == rejected);
  const unsigned visibleFrames = frames - (leaf == Leaf::Precompile ? 1 : 0);
  CHECK(trace.entered == std::min(maxFrames + (height == 10), visibleFrames));
  if (height == 11) CHECK(trace.depthDifferences == 0);
  if (leaf == Leaf::Create) {
    CHECK(result.createdAccount == !rejected);
    CHECK(result.creatorNonceUnchanged == rejected);
  }
  if (rejected && (leaf == Leaf::Create || leaf == Leaf::Precompile)) {
    CHECK(trace.terminalStatus == EVMC_REVERT);
    CHECK(trace.unusedChildGasReturned);
  }
}
