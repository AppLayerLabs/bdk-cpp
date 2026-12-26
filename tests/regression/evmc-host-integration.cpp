#include "libs/catch2/catch_amalgamated.hpp"
#include "bytes/hex.h"
#include "contract/evmcontractexecutor.h"
#include <evmc/evmc.hpp>
#include <evmone/evmone.h>

#include <cerrno>
#include <filesystem>
#include <limits>
#include <memory>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>

extern char** environ;

TEST_CASE("The linked evmone VM implements the pinned EVMC ABI",
          "[evmone-024-host]") {
  const evmc::VM vm{evmc_create_evmone()};
  REQUIRE(static_cast<bool>(vm));
  CHECK(vm.is_abi_compatible());
  CHECK(std::string_view{vm.version()} == "0.24.0");
  CHECK(EVMC_ABI_VERSION == 19);
}

TEST_CASE("Legacy evmone installation preserves the expected source and ABI boundary",
          "[evmone-024-legacy-install]") {
  constexpr char fixture[] = R"BASH(
set -euo pipefail
DEPS_ROOT=$1
DEPS_SRC=$DEPS_ROOT/src
DEPS_INSTALL=$DEPS_ROOT/target
source "$2"
mkdir -p "$EVMONE_ROOT/build" "$EVMONE_ROOT/evmc/include/evmc" \
  "$DEPS_INSTALL/include/evmc" "$DEPS_INSTALL/lib/cmake/evmc"
mkdir -p "$EVMONE_ROOT/lib/evmone_precompiles" "$EVMONE_ROOT/build/deps/src/blst" \
  "$DEPS_ROOT/intx/lib/cmake/intx" "$DEPS_ROOT/intx/include/intx"
printf 'intx_DIR:PATH=%s/intx/lib/cmake/intx\n' "$DEPS_ROOT" > "$EVMONE_ROOT/build/CMakeCache.txt"
printf 'header\n' > "$DEPS_ROOT/intx/include/intx/intx.hpp"
printf 'source archive\n' > "$EVMONE_ROOT/build/deps/src/v0.3.17.tar.gz"
printf 'static runtime\n' > "$EVMONE_ROOT/build/deps/src/blst/libblst.a"
printf 'declaration\n' > "$EVMONE_ROOT/lib/evmone_precompiles/bls.hpp"
printf 'enum { EVMC_ABI_VERSION = %s };\n' "$4" > "$EVMONE_ROOT/evmc/include/evmc/evmc.h"
touch "$DEPS_INSTALL/include/evmc/"{instructions.h,loader.h,tooling.hpp} \
  "$DEPS_INSTALL/lib/libevmc-instructions.a" "$DEPS_INSTALL/lib/cmake/evmc/evmcConfig.cmake" \
  "$DEPS_INSTALL/lib/libkeccak.a"

git() {
  [[ $# -ge 4 && $1 == -C && $2 == "$EVMONE_ROOT" ]] || return 90
  shift 2
  case "$*" in
    'rev-parse HEAD')
      printf '%s\n' "$fixture_revision"
      ;;
    'status --porcelain=v1 --untracked-files=no --ignore-submodules=none')
      if [[ $fixture_state == tracked-change ]]; then
        printf ' M lib/evmone/evmone.cpp\n'
      fi
      ;;
    'submodule status --recursive')
      if [[ $fixture_state == recursive-mismatch ]]; then
        printf '+0000000000000000000000000000000000000000 evmc/nested\n'
      else
        printf ' 1111111111111111111111111111111111111111 evmc\n'
      fi
      ;;
    'ls-files -- lib/evmone_precompiles')
      printf 'lib/evmone_precompiles/bls.hpp\n'
      ;;
    *) return 90 ;;
  esac
}
sha256sum() {
  [[ "$*" == '--check --status' ]]
  local intx_sum blst_sum intx_header blst_archive
  read -r intx_sum intx_header
  read -r blst_sum blst_archive
  [[ "$intx_sum" == 1326cfff3c13b5498d2b41e49411f81834918af80c4f6798bcc845de4727a5f3 ]]
  [[ "$blst_sum" == c3fef37b566b67419703b2bbb648e15176276af9a880c22aa8f5f2e8cecc2e4d ]]
  [[ -s "$intx_header" && -s "$blst_archive" && "$fixture_state" != bad-osaka-pin ]]
}
cmake() {
  [[ $# == 2 && $1 == --install && $2 == . && $PWD == "$EVMONE_ROOT/build" ]] || return 91
  touch "$DEPS_ROOT/install-started"
  printf 'core\n' > "$DEPS_INSTALL/lib/libevmone.a"
  printf 'standalone\n' > "$DEPS_INSTALL/lib/libevmone-standalone.a"
}
fixture_revision=$3
fixture_state=$5
install_evmone
)BASH";

  const auto pinned = "2a4decd05b7e088b2da0e1f1924f8968e14e3586";
  std::string revision = pinned;
  std::string abi = "19";
  std::string sourceState = "clean";
  SECTION("expected checkout replaces obsolete EVMC files") {}
  SECTION("another checkout cannot install") { revision = std::string(40, '0'); }
  SECTION("an incompatible vendored header cannot install") { abi = "12"; }
  SECTION("modified tracked files at the pinned commit cannot install") { sourceState = "tracked-change"; }
  SECTION("a mismatched recursive submodule cannot install") { sourceState = "recursive-mismatch"; }
  SECTION("an unpinned Osaka dependency cannot install") { sourceState = "bad-osaka-pin"; }

  namespace fs = std::filesystem;
  auto root = (fs::current_path() / ("legacy-evmone-" + revision + "-" + abi + "-" + sourceState)).string();
  auto script = (fs::path(__FILE__).parent_path().parent_path().parent_path() / "deps/scripts/evmone.sh").string();
  REQUIRE(fs::is_regular_file(script));
  char shell[] = "bash";
  char command[] = "-c";
  char name[] = "evmone-install-fixture";
  char* argv[]{shell, command, const_cast<char*>(fixture), name, root.data(), script.data(),
               revision.data(), abi.data(), sourceState.data(), nullptr};
  pid_t child{};
  REQUIRE(posix_spawn(&child, "/bin/bash", nullptr, nullptr, argv, environ) == 0);
  int status{};
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited == -1 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));

  const auto prefix = fs::path(root) / "target";
  CHECK(fs::is_regular_file(prefix / "lib/libkeccak.a"));
  if (revision != pinned || abi != "19" || sourceState != "clean") {
    CHECK(WEXITSTATUS(status) == 1);
    CHECK_FALSE(fs::exists(fs::path(root) / "install-started"));
    CHECK(fs::is_regular_file(prefix / "include/evmc/instructions.h"));
    CHECK_FALSE(fs::exists(prefix / "lib/libblst.a"));
    return;
  }

  REQUIRE(WEXITSTATUS(status) == 0);
  CHECK(fs::is_regular_file(prefix / "include/evmc/evmc.h"));
  CHECK(fs::is_regular_file(prefix / "lib/libevmone-core.a"));
  CHECK(fs::is_regular_file(prefix / "lib/libevmone-standalone.a"));
  CHECK(fs::is_regular_file(prefix / "lib/libblst.a"));
  CHECK(fs::is_regular_file(prefix / "include/intx/intx.hpp"));
  CHECK(fs::is_regular_file(prefix / "include/evmone_precompiles/bls.hpp"));
  CHECK_FALSE(fs::exists(prefix / "include/evmc/instructions.h"));
  CHECK_FALSE(fs::exists(prefix / "include/evmc/loader.h"));
  CHECK_FALSE(fs::exists(prefix / "include/evmc/tooling.hpp"));
  CHECK_FALSE(fs::exists(prefix / "lib/libevmc-instructions.a"));
  CHECK_FALSE(fs::exists(prefix / "lib/cmake/evmc/evmcConfig.cmake"));
}

namespace {
struct PragueCreationFixture {
  const int64_t height = 1;
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage storage;
  ExecutionContext::StorageOccupancy occupancy;
  ExecutionContext::Contracts nativeContracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context = ExecutionContext::Builder()
    .accounts(accounts).storage(storage).storageOccupancy(occupancy)
    .contracts(nativeContracts).evmContracts(evmContracts).blockGasLimit(1'000'000)
    .blockNumber(height).blockTimestamp(0).txIndex(0).blockCoinbase(Address{}).txOrigin(Address{})
    .blockHash(Hash{}).txHash(Hash{}).chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();
  EvmContractExecutor executor{
    AnyEncodedMessageHandler::from(*this), context, vm.get(), IndexingMode::RPC_TRACE};

  template<concepts::CreateMessage M>
  Address onMessage(M& message) { return executor.execute(message); }

  template<concepts::CallMessage M>
  Bytes onMessage(M& message) { return executor.execute(message); }
};

Bytes createAndReturnAddress(bool salted) {
  // Write a single STOP byte as the initcode, then pass size 1 and zero offset
  // and value. Both constructors return an empty runtime.
  Bytes parent{0x5f, 0x5f, 0x53};
  if (salted) {
    parent.push_back(0x5f);
  }
  const Bytes invoke{0x60, 0x01, 0x5f, 0x5f, uint8_t(salted ? 0xf5 : 0xf0)};
  parent.insert(parent.end(), invoke.begin(), invoke.end());
  const Bytes returnAddress{0x5f, 0x52, 0x60, 0x20, 0x5f, 0xf3};
  parent.insert(parent.end(), returnAddress.begin(), returnAddress.end());
  return parent;
}
}

TEST_CASE("Prague CREATE opcodes preserve address, nonce and gross gas across evmone versions",
          "[evmone-024-prague-parity]") {
  PragueCreationFixture fixture;
  REQUIRE(fixture.vm);
  const Address creator{};
  bool salted = false;
  SECTION("CREATE") {}
  SECTION("CREATE2 with zero salt") { salted = true; }
  const auto parent = createAndReturnAddress(salted);

  const auto hash = Utils::sha3(parent);
  auto account = fixture.context.createAccount(creator);
  account.setNonce(1);
  account.setCode(fixture.context.checkEVMContract(hash, parent), hash);
  account.setContractType(ContractType::EVM);
  fixture.context.commit();

  // Keccak of RLP([zero address, 1]) and the EIP-1014 zero salt, STOP vector.
  const Address expected = salted ? bytes::hex("0x4d1a2e2bb4f88f0250f26ffff098b0b30b26bf38") :
    bytes::hex("0x5a443704dd4b594b382c22a083e2bd3090a6fef3");
  Bytes expectedOutput(12, 0);
  expectedOutput.insert(expectedOutput.end(), expected.begin(), expected.end());
  Gas gas(1'000'000);
  const Address sender = bytes::hex("0xba00000000000000000000000000000000000001");
  EncodedCallMessage message(sender, creator, gas, uint256_t(0), View<Bytes>{});
  CHECK(fixture.executor.execute(message) == expectedOutput);
  CHECK(static_cast<uint64_t>(gas) == (salted ? 867'963 : 867'971));
  CHECK(fixture.context.getAccount(creator).getNonce() == 2);
  REQUIRE(fixture.context.accountExists(expected));
  CHECK(fixture.context.getAccount(expected).getNonce() == 1);
  CHECK(fixture.context.getAccount(expected).getCode().empty());
}

TEST_CASE("Prague terminal creator nonce preserves the height-ten gas boundary",
          "[evmone-024-terminal-nonce]") {
  const int64_t height = GENERATE(10, 11);
  const bool salted = GENERATE(false, true);
  CAPTURE(height, salted);
  PragueCreationFixture fixture{.height = height};
  REQUIRE(fixture.vm);

  constexpr auto terminal = std::numeric_limits<uint64_t>::max();
  constexpr uint64_t initialGas = 1'000'000;
  const Address creator{};
  const Address sender = bytes::hex("0xba00000000000000000000000000000000000001");
  const auto parent = createAndReturnAddress(salted);
  const auto hash = Utils::sha3(parent);
  auto account = fixture.context.createAccount(creator);
  account.setNonce(terminal);
  account.setCode(fixture.context.checkEVMContract(hash, parent), hash);
  account.setContractType(ContractType::EVM);
  fixture.context.commit();

  const auto accountCount = fixture.accounts.size();
  Gas gas(initialGas);
  EncodedCallMessage message(sender, creator, gas, uint256_t(0), View<Bytes>{});
  CHECK(fixture.executor.execute(message) == Bytes(32, 0));
  // CREATE starts after 19 gas of setup and initcode metering plus its
  // 32,000 base charge. CREATE2 adds 8 for salt and hashing. The two
  // paths then spend 10 returning the zero result.
  const uint64_t afterCreateCharge = initialGas - (salted ? 32'027 : 32'019);
  const uint64_t expectedGas = (height == 10 ? afterCreateCharge / 64 : afterCreateCharge) - 10;
  CHECK(static_cast<uint64_t>(gas) == expectedGas);
  CHECK(fixture.context.getAccount(creator).getNonce() == terminal);
  CHECK(fixture.accounts.size() == accountCount);
  CHECK_FALSE(fixture.executor.hasBodyAbort());
}
