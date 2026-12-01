#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contracthost.h"
#include "contract/contractfactory.h"
#include "contract/dynamiccontract.h"
#include "contract/outofgas.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "evmone/evmone.h"
#include "utils/db.h"
#include "utils/finalizedblock.h"
#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace RealMixedDepth {

constexpr Address origin = bytes::hex("0x000000000000000000000000000000000000f201");
constexpr Address recursive = bytes::hex("0x000000000000000000000000000000000000f202");
constexpr Address native = bytes::hex("0x000000000000000000000000000000000000f203");
constexpr Address leaf = bytes::hex("0x000000000000000000000000000000000000f204");
constexpr Address sibling = bytes::hex("0x000000000000000000000000000000000000f205");
constexpr Address joinedLeaf = bytes::hex("0x000000000000000000000000000000000000f206");
constexpr rlim_t childStackBytes = 128 * 1024 * 1024;

struct Transcript {
  uint32_t requestedFrames = 0;
  uint32_t nativeVisits = 0;
  int32_t lastNativeDepth = 0;
  bool leafAttempted = false;
  bool leafReturned = false;
  bool nativeCaught = false;
  bool joined = false;
  uint32_t firstDeclineFrame = 0;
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
        host->payTo(this, terminal ? (trace.joined ? joinedLeaf : leaf) : recursive, 0);
      } catch (...) {
        trace.nativeCaught = true;
        if (trace.firstDeclineFrame == 0) trace.firstDeclineFrame = entered + 1;
        throw;
      }
      if (terminal) trace.leafReturned = true;
    }
    return {};
  }
};

Bytes recursiveRuntime(const Address& target = native) {
  // CALL(gas(), native, 0, 0, 0, 0, 0); propagate a rejected child.
  Bytes code{0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x73};
  const auto address = bytes::cast<evmc_address>(target);
  code.insert(code.end(), address.bytes, address.bytes + 20);
  const Bytes tail{0x5a, 0xf1, 0x15, 0x60, 0x21, 0x57, 0x00,
                   0x5b, 0x5f, 0x5f, 0xfd};
  code.insert(code.end(), tail.begin(), tail.end());
  return code;
}

Bytes joinedRuntime() {
  // One-byte STOP initcode at zeroed memory[0]. CREATE and CREATE2 each return
  // an address, which is stored under a distinct persistent slot. Identity
  // precompile copies the literal deadbeef input to memory[64..67]. Its
  // success flag, output and a LOG0 are observable after the enclosing call.
  return Bytes{
    0x60,0x01,0x5f,0x5f,0xf0,0x60,0x01,0x55,
    0x60,0x77,0x60,0x01,0x5f,0x5f,0xf5,0x60,0x02,0x55,
    0x63,0xde,0xad,0xbe,0xef,0x60,0x20,0x52,
    0x60,0x04,0x60,0x40,0x60,0x04,0x60,0x3c,
    0x5f,0x60,0x04,0x62,0x01,0x86,0xa0,0xf1,
    0x60,0x03,0x55,
    0x60,0x40,0x51,0x60,0x04,0x55,
    0x60,0x04,0x60,0x3c,0xa0,0x00
  };
}

// Build the fixed RLP and CREATE2 preimages directly. This deliberately does
// not call the product address-generation helpers under test.
Address expectedCreateAddress() {
  Bytes preimage{0xd6, 0x94}; // RLP([20-byte address, nonce 1]).
  preimage.insert(preimage.end(), joinedLeaf.begin(), joinedLeaf.end());
  preimage.push_back(0x01);
  const Hash digest = Utils::sha3(preimage);
  return Address(Bytes(digest.begin() + 12, digest.end()));
}

Address expectedCreate2Address() {
  const Hash initHash = Utils::sha3(Bytes{0x00});
  Bytes preimage{0xff};
  preimage.insert(preimage.end(), joinedLeaf.begin(), joinedLeaf.end());
  preimage.insert(preimage.end(), 31, 0x00);
  preimage.push_back(0x77);
  preimage.insert(preimage.end(), initHash.begin(), initHash.end());
  const Hash digest = Utils::sha3(preimage);
  return Address(Bytes(digest.begin() + 12, digest.end()));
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
  bool joinedCreated = false;
  bool joinedAddressBytes = false;
  bool joinedPrecompileOutput = false;
  bool joinedEvent = false;
  bool joinedRolledBack = false;
  uint64_t gasSpent = 0;
};

Outcome run(uint64_t height, uint32_t frames, uint64_t gasLimit, bool joined = false) {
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
  installEvm(context, joinedLeaf, joinedRuntime());
  context.createAccount(origin).setBalance(2);
  Transcript trace{.requestedFrames = frames, .joined = joined};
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
    if (joined) {
      try {
        host.stage(root);
        const auto& events = context.getEvents();
        result.joinedEvent = events.size() == 1 &&
          events.front().getAddress() == joinedLeaf &&
          events.front().getData() == Bytes{0xde,0xad,0xbe,0xef};
        host.finalize(ContractHost::Outcome::Success);
        result.topSucceeded = true;
      } catch (const std::exception&) {
        host.finalize(ContractHost::Outcome::Failure);
      }
    } else {
      try {
        host.execute(root);
        result.topSucceeded = true;
      } catch (const std::exception&) {
        // A failed frame follows the ordinary checked host boundary.
      }
    }
  }
  result.nativeVisits = trace.nativeVisits;
  result.lastNativeDepth = trace.lastNativeDepth;
  result.leafAttempted = trace.leafAttempted;
  result.leafReturned = trace.leafReturned;
  result.nativeCaught = trace.nativeCaught;
  result.balanceRolledBack = context.getAccount(origin).getBalance() == 2 &&
    context.getAccount(recursive).getBalance() == 0;
  result.gasSpent = gasLimit - static_cast<uint64_t>(rootGas);
  if (joined) {
    const auto firstWord = context.retrieve(joinedLeaf, Hash(uint256_t(1)));
    const auto secondWord = context.retrieve(joinedLeaf, Hash(uint256_t(2)));
    const Address first(Bytes(firstWord.begin()+12, firstWord.begin()+32));
    const Address second(Bytes(secondWord.begin()+12, secondWord.begin()+32));
    result.joinedCreated = first != Address{} && second != Address{} && first != second &&
      context.accountExists(first) && context.accountExists(second) &&
      context.getAccount(joinedLeaf).getNonce() == 3;
    result.joinedAddressBytes =
      first == expectedCreateAddress() && second == expectedCreate2Address();
    Bytes expectedOutput(32,0);
    std::copy_n(Bytes{0xde,0xad,0xbe,0xef}.begin(),4,expectedOutput.begin());
    result.joinedPrecompileOutput =
      context.retrieve(joinedLeaf, Hash(uint256_t(3))) == Hash(uint256_t(1)) &&
      context.retrieve(joinedLeaf, Hash(uint256_t(4))) == Hash(expectedOutput);
    result.joinedRolledBack = firstWord == Hash{} && secondWord == Hash{} &&
      context.retrieve(joinedLeaf, Hash(uint256_t(3))) == Hash{} &&
      context.retrieve(joinedLeaf, Hash(uint256_t(4))) == Hash{} &&
      context.getAccount(joinedLeaf).getNonce() == 1 && context.getEvents().empty();
  }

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

Outcome runChild(uint64_t height, uint32_t frames, uint64_t gasLimit, bool joined = false) {
  int channel[2];
  REQUIRE(pipe(channel) == 0);
  const int log = open("real-depth-child.log", O_CREAT | O_WRONLY | O_APPEND, 0600);
  REQUIRE(log >= 0);

  std::vector<std::string> environment;
  for (char** entry = environ; *entry != nullptr; ++entry) environment.emplace_back(*entry);
  std::ostringstream specification;
  specification << "BDK_REAL_DEPTH=" << channel[1] << ' ' << height << ' '
                << frames << ' ' << gasLimit << ' ' << joined;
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

// The signed fixture uses the same pinned EVM CALL/native alternation as the
// direct-host case above, but enters through State::processBlock. Its only
// process-global state is the test transcript and the deterministic EVM target.
Address signedRecursive;
Transcript* signedTrace = nullptr;

class SignedDepthBridge final : public DynamicContract {
public:
  using ConstructorArguments = std::tuple<>;

  SignedDepthBridge(const Address& self, const Address& creator, const uint64_t& chain)
    : DynamicContract("SignedDepthBridge", self, creator, chain) {
    registerContractFunctions();
  }

  SignedDepthBridge(const Address& self, const DB& db) : DynamicContract(self, db) {
    registerContractFunctions();
  }

  void receive(const evmc_message& message) override {
    if (signedTrace == nullptr) throw DynamicException("missing signed depth transcript");
    auto& trace = *signedTrace;
    ++trace.nativeVisits;
    trace.lastNativeDepth = message.depth;
    const uint32_t entered = trace.nativeVisits * 2;
    if (entered < trace.requestedFrames) {
      try {
        getHost()->payTo(this, signedRecursive, 0);
      } catch (const OutOfGas&) {
        trace.nativeCaught = true;
        if (trace.firstDeclineFrame == 0) trace.firstDeclineFrame = entered + 1;
        throw;
      }
    }
  }

  static void registerContract() {
    static std::once_flag once;
    std::call_once(once, [] {
      DynamicContract::registerContractMethods<SignedDepthBridge>(std::vector<std::string>{});
    });
  }

protected:
  void registerContractFunctions() override { registerMemberFunctions(); }
};

void installSignedBridge() {
  SignedDepthBridge::registerContract();
  State::installNativeContractFixture(NativeContractFixture{
    "SignedDepthBridge",
    &SignedDepthBridge::registerContract,
    [](CreateContractFuncsType& functions) {
      ContractFactory::addAllContractFuncs<std::tuple<SignedDepthBridge>>(functions);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<SignedDepthBridge>(address, db);
    }
  });
}

const PrivKey signedKey(Hash(uint256_t(4)));
const Address signedSender = Secp256k1::toAddress(Secp256k1::toUPub(signedKey));
const Bytes signedValidator = Secp256k1::toPub(PrivKey(Hash(uint256_t(2)))).asBytes();

Bytes selector(const std::string& signature) {
  const auto digest = Utils::sha3(StrConv::stringToBytes(signature));
  return Bytes(digest.begin(), digest.begin() + 4);
}

std::map<Bytes, Bytes> snapshotRows(const std::string& path) {
  DB db(path, DB::OpenMode::ReadOnly);
  std::map<Bytes, Bytes> result;
  for (const auto& row : db.getBatch(Bytes{})) result.emplace(row.key, row.value);
  return result;
}

struct SignedChain {
  const std::string root;
  const Options options;
  Blockchain chain;

  explicit SignedChain(const std::string& label)
    : root((installSignedBridge(), SDKTestSuite::createTestDumpPath(label))),
      options(SDKTestSuite::getOptionsForTest(root)), chain(options, root) {}

  TxBlock tx(const std::optional<Address>& target, const Bytes& input, uint64_t gasLimit) {
    const uint64_t nonce = chain.state().getNativeNonce(signedSender);
    const TxBlock signedTx(target, signedSender, input, options.getChainID(), nonce,
                           0, 0, 2'500'000'000ULL, gasLimit, signedKey, {});
    return TxBlock(signedTx.rlpSerialize(), options.getChainID());
  }

  std::shared_ptr<FinalizedBlock> block(const TxBlock& tx) {
    const uint64_t height = chain.state().getHeight() + 1;
    std::vector<std::shared_ptr<TxBlock>> txs{std::make_shared<TxBlock>(tx)};
    return std::make_shared<FinalizedBlock>(
      Address(Comet::getCometAddressFromPubKey(signedValidator)),
      Hash(uint256_t(height - 1)), Hash{}, 1'700'000'000'000'000ULL + height,
      height, std::move(txs), Hash(uint256_t(height)), Hash{});
  }

  std::string snapshot(const std::string& label) {
    const auto path = root + "/" + label;
    chain.state().saveSnapshot(path);
    return path;
  }
};

struct SignedBlockRun {
  State& state;
  const FinalizedBlock& block;
  std::vector<bool>& succeeded;
  std::vector<uint64_t>& gas;
  std::vector<CometValidatorUpdate>& updates;
  std::exception_ptr error;
};

void* processSignedBlock(void* argument) noexcept {
  auto& run = *static_cast<SignedBlockRun*>(argument);
  try {
    run.state.processBlock(run.block, run.succeeded, run.gas, run.updates);
  } catch (...) {
    run.error = std::current_exception();
  }
  return nullptr;
}

void applySignedBlock(SignedChain& fixture, const FinalizedBlock& block,
                      std::vector<bool>& succeeded, std::vector<uint64_t>& gas) {
  std::vector<CometValidatorUpdate> updates;
  SignedBlockRun run{fixture.chain.state(), block, succeeded, gas, updates, {}};
  pthread_attr_t attributes;
  REQUIRE(pthread_attr_init(&attributes) == 0);
  REQUIRE(pthread_attr_setstacksize(&attributes, 128 * 1024 * 1024) == 0);
  pthread_t worker;
  const int created = pthread_create(&worker, &attributes, processSignedBlock, &run);
  pthread_attr_destroy(&attributes);
  REQUIRE(created == 0);
  REQUIRE(pthread_join(worker, nullptr) == 0);
  if (run.error) std::rethrow_exception(run.error);
  REQUIRE(succeeded.size() == 1);
  REQUIRE(gas.size() == 1);
  const auto receipt = fixture.chain.storage().getTxAdditionalData(block.getTxs().front()->hash());
  REQUIRE(receipt.has_value());
  CHECK(receipt->succeeded == succeeded.front());
  CHECK(receipt->gasUsed == gas.front());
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
  bool joined;
  REQUIRE(static_cast<bool>(fields >> channel >> height >> frames >> gasLimit >> joined));
  const Outcome report = run(height, frames, gasLimit, joined);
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

TEST_CASE("Selected thirty-million gas bounds each real mixed depth target before the first decline",
          "[regression][selected-mixed-depth]") {
  using namespace RealMixedDepth;
  for (const auto height : {10u, 11u}) {
    for (const auto frames : {1023u, 1024u, 1025u}) {
      const auto outcome = runChild(height, frames, 30'000'000);
      CAPTURE(height, frames, outcome.nativeVisits, outcome.lastNativeDepth,
              outcome.gasSpent);
      CHECK(outcome.requestedFrames == frames);
      CHECK(outcome.nativeVisits == 383);
      CHECK(outcome.nativeVisits * 2 == 766);
      CHECK_FALSE(outcome.leafAttempted);
      CHECK(outcome.nativeCaught);
      CHECK_FALSE(outcome.topSucceeded);
      CHECK(outcome.balanceRolledBack);
      CHECK(outcome.gasSpent <= 30'000'000);
      CHECK(outcome.siblingSucceeded);
      CHECK(outcome.siblingCredited);
    }
  }
}

TEST_CASE("Real mixed boundary joins CREATE CREATE2 and identity precompile with selected-height repeats",
          "[regression][evmc-joined]") {
  using namespace RealMixedDepth;
  for (uint64_t height : {10u,11u}) for (uint32_t frames : {1023u,1025u}) {
    const auto first = runChild(height,frames,1'000'000'000'000,true);
    const auto second = runChild(height,frames,1'000'000'000'000,true);
    CAPTURE(height,frames,first.nativeVisits,first.lastNativeDepth,first.gasSpent);
    const bool admitted = height == 10 || frames == 1023;
    CHECK(first.nativeVisits == frames / 2);
    CHECK(first.leafAttempted);
    CHECK(first.leafReturned == admitted);
    CHECK(first.topSucceeded == admitted);
    CHECK(first.balanceRolledBack == !admitted);
    CHECK(first.joinedCreated == admitted);
    CHECK(first.joinedAddressBytes == admitted);
    CHECK(first.joinedPrecompileOutput == admitted);
    CHECK(first.joinedEvent == admitted);
    CHECK(first.joinedRolledBack == !admitted);
    CHECK(first.gasSpent > 0);
    CHECK(first.siblingSucceeded);
    CHECK(first.siblingCredited);
    CHECK(first.nativeVisits == second.nativeVisits);
    CHECK(first.lastNativeDepth == second.lastNativeDepth);
    CHECK(first.topSucceeded == second.topSucceeded);
    CHECK(first.joinedCreated == second.joinedCreated);
    CHECK(first.joinedAddressBytes == second.joinedAddressBytes);
    CHECK(first.joinedPrecompileOutput == second.joinedPrecompileOutput);
    CHECK(first.joinedEvent == second.joinedEvent);
    CHECK(first.joinedRolledBack == second.joinedRolledBack);
    CHECK(first.gasSpent == second.gasSpent);
  }
}

TEST_CASE("Selected gas real VM terminal creation and precompile retain exact address bytes and rollback",
          "[regression][selected-mixed-terminal]") {
  using namespace RealMixedDepth;
  for (const auto height : {10u, 11u}) {
    for (const auto frames : {3u, 1025u}) {
      const auto outcome = runChild(height, frames, 30'000'000, true);
      const bool terminalReached = frames == 3;
      CAPTURE(height, frames, outcome.nativeVisits, outcome.gasSpent);
      CHECK(outcome.leafAttempted == terminalReached);
      CHECK(outcome.topSucceeded == terminalReached);
      CHECK(outcome.joinedCreated == terminalReached);
      CHECK(outcome.joinedAddressBytes == terminalReached);
      CHECK(outcome.joinedPrecompileOutput == terminalReached);
      CHECK(outcome.joinedEvent == terminalReached);
      CHECK(outcome.joinedRolledBack == !terminalReached);
      CHECK(outcome.gasSpent > 0);
      CHECK(outcome.gasSpent <= 30'000'000);
      CHECK(outcome.siblingSucceeded);
      CHECK(outcome.siblingCredited);
    }
  }
}

TEST_CASE("Signed included mixed VM native gas-first decline retains receipt and persisted replay",
          "[regression][signed-mixed-depth]") {
  using namespace RealMixedDepth;
  SignedChain original("signedMixedDepthOriginal");
  original.chain.state().initChain(7, 1'700'000'000ULL, {{signedValidator, 10}});
  original.chain.state().setBalance(signedSender, uint256_t("1000000000000000000000"));

  const Address signedNative = generateContractAddress(uint64_t(0), signedSender);
  signedRecursive = generateContractAddress(uint64_t(1), signedSender);
  const auto createSignature = "createNew" + Utils::getRealTypeName<SignedDepthBridge>() + "Contract()";
  const auto nativeCreation = original.block(original.tx(
    ProtocolContractAddresses.at("ContractManager"),
    selector(createSignature), 1'000'000));
  std::vector<bool> succeeded;
  std::vector<uint64_t> used;
  applySignedBlock(original, *nativeCreation, succeeded, used);
  REQUIRE(succeeded == std::vector<bool>{true});
  REQUIRE(original.chain.state().getContractCode(signedNative).size() > 0);

  const Bytes runtime = recursiveRuntime(signedNative);
  REQUIRE(runtime.size() < 256);
  Bytes init{0x60, uint8_t(runtime.size()), 0x60, 0x0a, 0x5f, 0x39,
             0x60, uint8_t(runtime.size()), 0x5f, 0xf3};
  init.insert(init.end(), runtime.begin(), runtime.end());
  const auto evmCreation = original.block(original.tx(std::nullopt, init, 1'000'000));
  succeeded.clear(); used.clear();
  applySignedBlock(original, *evmCreation, succeeded, used);
  REQUIRE(succeeded == std::vector<bool>{true});
  REQUIRE(original.chain.state().getContractCode(signedRecursive) == runtime);

  for (const auto [height, gasLimit] : {
         std::pair<uint64_t, uint64_t>{10, 30'000'000}, {11, 16'777'216}}) {
    REQUIRE(original.chain.state().getHeight() + 1 == height);
    const auto before = original.snapshot("before-" + std::to_string(height));
    const auto call = original.block(original.tx(signedRecursive, {}, gasLimit));
    Transcript first{.requestedFrames = 1025};
    signedTrace = &first;
    succeeded.clear(); used.clear();
    applySignedBlock(original, *call, succeeded, used);
    signedTrace = nullptr;
    CAPTURE(height, gasLimit, first.nativeVisits, first.lastNativeDepth,
            first.firstDeclineFrame, used.front());
    REQUIRE(succeeded == std::vector<bool>{false});
    CHECK(first.nativeVisits > 0);
    CHECK(first.nativeVisits < 512);
    CHECK(first.firstDeclineFrame == first.nativeVisits * 2 + 1);
    CHECK_FALSE(first.leafAttempted);
    CHECK(first.nativeCaught);
    CHECK(used.front() > 21'000);
    CHECK(used.front() <= gasLimit);
    const auto committed = original.snapshot("after-" + std::to_string(height));
    const auto committedRows = snapshotRows(committed);

    SignedChain replay("signedMixedDepthReplay" + std::to_string(height));
    replay.chain.state().loadSnapshot(before, false);
    REQUIRE(replay.chain.state().getHeight() + 1 == height);
    Transcript second{.requestedFrames = 1025};
    signedTrace = &second;
    std::vector<bool> replaySucceeded;
    std::vector<uint64_t> replayGas;
    applySignedBlock(replay, *call, replaySucceeded, replayGas);
    signedTrace = nullptr;
    CHECK(replaySucceeded == succeeded);
    CHECK(replayGas == used);
    CHECK(second.nativeVisits == first.nativeVisits);
    CHECK(second.firstDeclineFrame == first.firstDeclineFrame);
    CHECK(second.lastNativeDepth == first.lastNativeDepth);
    CHECK(snapshotRows(replay.snapshot("after-replay")) == committedRows);
  }
}
