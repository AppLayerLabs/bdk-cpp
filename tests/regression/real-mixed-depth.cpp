#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "core/blockchain.h"
#include "evmone/evmone.h"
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

namespace RealMixedDepth {

constexpr Address origin = bytes::hex("0x000000000000000000000000000000000000f201");
constexpr Address recursive = bytes::hex("0x000000000000000000000000000000000000f202");
constexpr Address native = bytes::hex("0x000000000000000000000000000000000000f203");
constexpr Address leaf = bytes::hex("0x000000000000000000000000000000000000f204");
constexpr Address sibling = bytes::hex("0x000000000000000000000000000000000000f205");
constexpr rlim_t childStackBytes = 128 * 1024 * 1024;

struct Transcript {
  uint32_t requestedFrames = 0;
  uint32_t nativeVisits = 0;
  int32_t lastNativeDepth = 0;
  bool leafAttempted = false;
  bool leafReturned = false;
  bool nativeCaught = false;
};

struct OfflineChain : Blockchain {
  using Blockchain::Blockchain;
  Storage& storage() { return storage_; }
};

// This native fixture is reached by real evmone CALL opcodes. It chooses only
// the terminal target; every intervening EVM frame is executed by the pinned
// VM, and payTo dispatches the next EVM frame through the production host.
struct NativeBridge : BaseContract {
  Transcript& trace;

  explicit NativeBridge(Transcript& transcript)
    : BaseContract("RealDepthBridge", native, origin, 1), trace(transcript) {}

  Bytes evmEthCall(const evmc_message& message, ContractHost* host) override {
    ++trace.nativeVisits;
    trace.lastNativeDepth = message.depth;
    const uint32_t entered = trace.nativeVisits * 2;
    if (entered < trace.requestedFrames) {
      const bool terminal = entered + 1 == trace.requestedFrames;
      if (terminal) trace.leafAttempted = true;
      try {
        host->payTo(this, terminal ? leaf : recursive, 0);
      } catch (...) {
        trace.nativeCaught = true;
        throw;
      }
      if (terminal) trace.leafReturned = true;
    }
    return {};
  }
};

Bytes recursiveRuntime() {
  // CALL(gas(), native, 0, 0, 0, 0, 0); propagate a rejected child.
  Bytes code{0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x73};
  const auto address = bytes::cast<evmc_address>(native);
  code.insert(code.end(), address.bytes, address.bytes + 20);
  const Bytes tail{0x5a, 0xf1, 0x15, 0x60, 0x21, 0x57, 0x00,
                   0x5b, 0x5f, 0x5f, 0xfd};
  code.insert(code.end(), tail.begin(), tail.end());
  return code;
}

void installEvm(ExecutionContext& context, const Address& at, const Bytes& runtime) {
  auto account = context.createAccount(at);
  account.setNonce(1);
  account.setCode(context.checkEVMContract(Utils::sha3(runtime), runtime), Utils::sha3(runtime));
  account.setContractType(ContractType::EVM);
}

struct Outcome {
  uint32_t requestedFrames = 0;
  uint32_t nativeVisits = 0;
  int32_t lastNativeDepth = 0;
  bool topSucceeded = false;
  bool leafAttempted = false;
  bool leafReturned = false;
  bool nativeCaught = false;
  bool balanceRolledBack = false;
  bool siblingSucceeded = false;
  bool siblingCredited = false;
};

Outcome run(uint64_t height, uint32_t frames, uint64_t gasLimit) {
  const auto path = SDKTestSuite::createTestDumpPath("realMixedDepth");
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
  const auto runtime = recursiveRuntime();
  installEvm(context, recursive, runtime);
  installEvm(context, leaf, Bytes{0x00});
  installEvm(context, sibling, Bytes{0x00});
  context.createAccount(origin).setBalance(2);
  Transcript trace{.requestedFrames = frames};
  context.addContract(native, std::make_unique<NativeBridge>(trace));
  context.commit();

  std::unique_ptr<evmc_vm, void (*)(evmc_vm*)> vm{evmc_create_evmone(), evmc_destroy};
  if (!vm) throw std::runtime_error("Pinned evmone unavailable");
  const Bytes empty;
  Gas rootGas(gasLimit);
  EncodedCallMessage root(origin, recursive, rootGas, uint256_t(1), empty);
  Outcome result{.requestedFrames = frames};
  {
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    try {
      host.execute(root);
      result.topSucceeded = true;
    } catch (const std::exception&) {
      // A failed frame follows the ordinary checked host boundary.
    }
  }
  result.nativeVisits = trace.nativeVisits;
  result.lastNativeDepth = trace.lastNativeDepth;
  result.leafAttempted = trace.leafAttempted;
  result.leafReturned = trace.leafReturned;
  result.nativeCaught = trace.nativeCaught;
  result.balanceRolledBack = context.getAccount(origin).getBalance() == 2 &&
    context.getAccount(recursive).getBalance() == 0;

  // A fresh body must still execute after a declined enclosing frame.
  Gas siblingGas(100'000);
  EncodedCallMessage next(origin, sibling, siblingGas, uint256_t(1), empty);
  {
    ContractHost host(vm.get(), chain.storage(), Hash{}, context);
    try {
      host.execute(next);
      result.siblingSucceeded = true;
    } catch (const std::exception&) {}
  }
  result.siblingCredited = context.getAccount(sibling).getBalance() == 1;
  return result;
}

Outcome runChild(uint64_t height, uint32_t frames, uint64_t gasLimit) {
  int channel[2];
  REQUIRE(pipe(channel) == 0);
  const int log = open("real-depth-child.log", O_CREAT | O_WRONLY | O_APPEND, 0600);
  REQUIRE(log >= 0);

  std::vector<std::string> environment;
  for (char** entry = environ; *entry != nullptr; ++entry) environment.emplace_back(*entry);
  std::ostringstream specification;
  specification << "BDK_REAL_DEPTH=" << channel[1] << ' ' << height << ' '
                << frames << ' ' << gasLimit;
  environment.push_back(specification.str());
  std::vector<char*> env;
  for (auto& entry : environment) env.push_back(entry.data());
  env.push_back(nullptr);
  char name[] = "bdkd-tests";
  char filter[] = "[.real-depth-child]";
  char* args[]{name, filter, nullptr};

  const pid_t child = fork();
  if (child == 0) {
    close(channel[0]);
    if (dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0) _exit(2);
    close(log);
    const rlimit stack{childStackBytes, childStackBytes};
    if (setrlimit(RLIMIT_STACK, &stack) != 0) _exit(5);
    alarm(120);
    execve("/proc/self/exe", args, env.data());
    _exit(3);
  }

  close(log);
  close(channel[1]);
  Outcome report{};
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

} // namespace RealMixedDepth

TEST_CASE("Isolated real pinned VM native frame fixture", "[.real-depth-child]") {
  using namespace RealMixedDepth;
  const char* specification = std::getenv("BDK_REAL_DEPTH");
  REQUIRE(specification != nullptr);
  std::istringstream fields(specification);
  int channel;
  uint64_t height, gasLimit;
  uint32_t frames;
  REQUIRE(static_cast<bool>(fields >> channel >> height >> frames >> gasLimit));
  const Outcome report = run(height, frames, gasLimit);
  REQUIRE(write(channel, &report, sizeof(report)) == static_cast<ssize_t>(sizeof(report)));
  close(channel);
}

TEST_CASE("Real pinned VM and native alternating frames reach the logical limit with an isolated gas budget",
          "[regression][real-mixed-depth]") {
  using namespace RealMixedDepth;
  const auto height = GENERATE(10u, 11u);
  const auto frames = GENERATE(1023u, 1024u, 1025u);
  // The selected block budget cannot forward enough gas through 512 EVM CALLs
  // to reach the frame limit. Keep this direct-host limit probe separate from
  // the selected-budget control below.
  const auto outcome = runChild(height, frames, 1'000'000'000'000);
  CAPTURE(height, frames, outcome.nativeVisits, outcome.lastNativeDepth);
  const bool rejected = height == 11 && frames == 1025;
  CHECK(outcome.requestedFrames == frames);
  CHECK(outcome.nativeVisits == frames / 2);
  CHECK(outcome.lastNativeDepth == (height == 10 ? 0 : static_cast<int32_t>(frames / 2 * 2)));
  CHECK(outcome.leafAttempted == (frames % 2 == 1));
  CHECK(outcome.leafReturned == ((frames % 2 == 1) && !rejected));
  CHECK(outcome.nativeCaught == rejected);
  CHECK(outcome.topSucceeded == !rejected);
  CHECK(outcome.balanceRolledBack == rejected);
  CHECK(outcome.siblingSucceeded);
  CHECK(outcome.siblingCredited);
}

TEST_CASE("Selected block gas expires before real alternating VM frames reach the logical limit",
          "[regression][real-mixed-budget]") {
  using namespace RealMixedDepth;
  for (const auto height : {10u, 11u}) {
    const auto outcome = runChild(height, 1025, 30'000'000);
    CAPTURE(height, outcome.nativeVisits, outcome.lastNativeDepth);
    CHECK(outcome.nativeVisits > 0);
    CHECK(outcome.nativeVisits < 512);
    CHECK_FALSE(outcome.leafAttempted);
    CHECK(outcome.nativeCaught);
    CHECK_FALSE(outcome.topSucceeded);
    CHECK(outcome.balanceRolledBack);
    CHECK(outcome.siblingSucceeded);
    CHECK(outcome.siblingCredited);
  }
}
