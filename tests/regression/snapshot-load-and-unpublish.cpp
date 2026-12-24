/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

// Loading and unpublishing snapshots in src/core/state.cpp.
//
// State::loadSnapshot() reads a snapshot. It must open existing data only.
// Before, it opened the directory in the creating mode, so loading an
// existing empty directory left a new database in it, and loading a missing
// path created the directory. State::loadOldSnapshot(), which imports the
// accounts of the old non-CometBFT chain, had the same defect with a worse
// result: an empty directory was accepted as an old chain without accounts.
//
// When a publication fails after its certificate was renamed into place,
// the writer removes the certificate and then renames the generation away. The
// generation directory must be fsynced between the two steps. Otherwise a
// certificate that already reached the disk can come back after a power loss.
//
// The fsync cases observe the real fsync(2) calls: a seccomp filter on the
// writer's own thread turns each one into SIGSYS, and the handler records the
// directory and whether the certificate was still there. No power loss is
// simulated. No socket, HTTP, P2P or CometBFT facility is used.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"
#include "bytes/hex.h"
#include "core/blockchain.h"
#include "core/comet.h"
#include "libs/base64.hpp"
#include "utils/dynamicexception.h"
#include "utils/ecdsa.h"
#include "utils/utils.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

namespace {
  constexpr const char* snapCertificate = ".publication-certified-v1";
  constexpr const char* heightRefusal = "Refusing to start: cannot load the old chain snapshot";

  Address snapAccount() { return bytes::hex("0x5032000000000000000000000000000000000012"); }
  uint256_t snapBalance() { return uint256_t(12'000'012); }

  Bytes snapValidatorPubKey() {
    const Bytes keyBytes = base64::decode_into<Bytes>(cometTestKeys[0].priv_key);
    return Secp256k1::toPub(PrivKey(keyBytes)).asBytes();
  }

  void snapInitChain(Blockchain& chain, uint64_t height, uint64_t timeSeconds) {
    chain.state().initChain(height, timeSeconds, {{snapValidatorPubKey(), 10}});
    chain.state().setBalance(snapAccount(), snapBalance());
  }

  void p2ProcessEmptyBlock(State& state, uint64_t height, uint64_t timestamp) {
    FinalizedBlock block(
      Address(Comet::getCometAddressFromPubKey(snapValidatorPubKey())), Hash(), Hash(), timestamp, height,
      std::vector<std::shared_ptr<TxBlock>>(), Hash(), Hash()
    );
    std::vector<bool> succeeded;
    std::vector<uint64_t> gasUsed;
    std::vector<CometValidatorUpdate> validatorUpdates;
    state.processBlock(block, succeeded, gasUsed, validatorUpdates);
  }

  std::vector<std::string> snapNames(const std::filesystem::path& dir) {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      names.push_back(entry.path().filename().string());
    }
    return names;
  }

  // Values of Blockchain::SnapshotSelection::Source.
  constexpr int snapSourceDirectory = 2;
  constexpr int snapSourceReplayBaseline = 4;

  // The first start of a node, up to the point where the State is chosen. The
  // block height is 0, so no block is looked up and no network is used.
  void snapStart(Blockchain& chain, int expectedSource) {
    chain.currentCometBFTHeight(0, json::object());
    CHECK(static_cast<int>(chain.getSnapshotSelection().source) == expectedSource);
    CHECK(chain.getSnapshotSelection().height == 0);
    CHECK(chain.state().getHeight() == 0);
  }

  std::map<Bytes, Bytes> snapRows(const DB& db, const Bytes& prefix) {
    std::map<Bytes, Bytes> rows;
    for (const DBEntry& row : db.getBatch(prefix)) rows.emplace(row.key, row.value);
    return rows;
  }

  // One fsync(2) made by the writer after the certificate rename. Fixed storage:
  // the signal handler must not allocate.
  struct SnapFsync {
    std::array<char, 1024> path{};
    bool certificatePresent = false;
  };
  std::array<SnapFsync, 16> snapFsyncs;
  volatile std::sig_atomic_t snapFsyncCount = 0;
  volatile std::sig_atomic_t snapFailGenerationFsync = 0;

  void snapOnFsync(int, siginfo_t*, void* raw) {
    auto* context = static_cast<ucontext_t*>(raw);
    const int savedErrno = errno;
    const int fd = static_cast<int>(context->uc_mcontext.gregs[REG_RDI]);
    long result = 0;
    const int index = snapFsyncCount;
    if (index < static_cast<int>(snapFsyncs.size())) {
      SnapFsync& seen = snapFsyncs[static_cast<size_t>(index)];
      char link[64];
      std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
      const ssize_t size = ::readlink(link, seen.path.data(), seen.path.size() - 1);
      seen.path[size < 0 ? 0 : static_cast<size_t>(size)] = '\0';
      seen.certificatePresent = ::faccessat(fd, snapCertificate, F_OK, 0) == 0;
      const std::string_view path(seen.path.data());
      if (snapFailGenerationFsync != 0 && path.ends_with("/snapshots/72")) result = -EIO;
      snapFsyncCount = index + 1;
    }
    context->uc_mcontext.gregs[REG_RAX] = result;
    errno = savedErrno;
  }

  // Send every later fsync(2) of the calling thread, and only of it, to snapOnFsync.
  bool snapTrapFsync() {
    sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_fsync, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
    sock_fprog program{static_cast<unsigned short>(std::size(instructions)), instructions};
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0
      && ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
  }

  // Fail the publication right after the certificate became visible.
  void snapFailAfterCertificateRename(const char* milestone) {
    if (std::string_view(milestone) != "postcertrename") return;
    if (!snapTrapFsync()) throw DynamicException("fsync trap unavailable");
    throw DynamicException("injected failure after the certificate rename");
  }

  struct SnapFsyncProbe {
    struct sigaction previous{};
    explicit SnapFsyncProbe(bool failGenerationFsync) {
      snapFsyncs = {};
      snapFsyncCount = 0;
      snapFailGenerationFsync = failGenerationFsync ? 1 : 0;
      struct sigaction action{};
      action.sa_sigaction = &snapOnFsync;
      action.sa_flags = SA_SIGINFO;
      ::sigemptyset(&action.sa_mask);
      REQUIRE(::sigaction(SIGSYS, &action, &previous) == 0);
      State::setSnapshotPublicationMilestoneHookForTest(&snapFailAfterCertificateRename);
    }
    ~SnapFsyncProbe() {
      State::clearSnapshotPublicationMilestoneHookForTest();
      ::sigaction(SIGSYS, &previous, nullptr);
    }
    SnapFsyncProbe(const SnapFsyncProbe&) = delete;
    SnapFsyncProbe& operator=(const SnapFsyncProbe&) = delete;
  };

  // Publish 71, then fail the publication of 72 after its certificate rename.
  std::filesystem::path snapFailPublicationOf72(const std::string& label, bool failGenerationFsync) {
    // Canonical, because the probe compares it with /proc/self/fd paths.
    const std::string path = std::filesystem::canonical(SDKTestSuite::createTestDumpPath(label)).string();
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain chain(options, path);
    snapInitChain(chain, 71, 710);
    REQUIRE(chain.saveSnapshot() == 71);
    p2ProcessEmptyBlock(chain.state(), 72, 720);
    std::string error;
    {
      SnapFsyncProbe probe(failGenerationFsync);
      // The filter cannot be removed from a thread, so the writer gets its own.
      std::thread writer([&] {
        try {
          chain.saveSnapshot();
        } catch (const std::exception& e) {
          error = e.what();
        }
      });
      writer.join();
    }
    REQUIRE(error.find("injected failure after the certificate rename") != std::string::npos);
    return std::filesystem::path(path) / "snapshots";
  }

  void snapCheckUnpublished(const std::filesystem::path& snapshots) {
    CHECK_FALSE(std::filesystem::exists(snapshots / "72"));
    CHECK(std::filesystem::exists(snapshots / "71" / snapCertificate));
    size_t evidence = 0;
    for (const std::string& name : snapNames(snapshots)) {
      if (!name.starts_with("72.incomplete.")) continue;
      ++evidence;
      CHECK_FALSE(std::filesystem::exists(snapshots / name / snapCertificate));
    }
    CHECK(evidence == 1);
  }
}

TEST_CASE("Loading a directory without a snapshot creates nothing",
          "[regression][load-existing][regression-snapshot-load-and-unpublish]") {
  const std::string path = SDKTestSuite::createTestDumpPath("loadExisting");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain chain(options, path);
  snapInitChain(chain, 7, 70);
  State& state = chain.state();

  const std::string saved = path + "/saved";
  state.saveSnapshot(saved);

  const bool genesis = GENERATE(false, true);
  DYNAMIC_SECTION((genesis ? "genesis" : "recovery") << " load of an existing empty directory") {
    const std::string empty = path + "/empty";
    REQUIRE(std::filesystem::create_directory(empty));
    CHECK_THROWS_AS(state.loadSnapshot(empty, genesis, 5, 5), DynamicException);
    CHECK(snapNames(empty).empty());
    // A second attempt sees the same empty directory, not a new database.
    CHECK_THROWS_AS(state.loadSnapshot(empty, genesis, 5, 5), DynamicException);
    CHECK(snapNames(empty).empty());
  }
  DYNAMIC_SECTION((genesis ? "genesis" : "recovery") << " load of a missing path") {
    const std::string missing = path + "/missing";
    CHECK_THROWS_AS(state.loadSnapshot(missing, genesis, 5, 5), DynamicException);
    CHECK_FALSE(std::filesystem::exists(missing));
  }

  // The refused load changed nothing, and a real snapshot still loads.
  CHECK(state.getHeight() == 7);
  CHECK(state.getNativeBalance(snapAccount()) == snapBalance());
  state.setBalance(snapAccount(), uint256_t(1));
  state.loadSnapshot(saved, false);
  CHECK(state.getHeight() == 7);
  CHECK(state.getNativeBalance(snapAccount()) == snapBalance());
}

TEST_CASE("An old-chain directory without a database is refused and stays empty",
          "[regression][old-chain][regression-snapshot-load-and-unpublish]") {
  SECTION("a direct load throws and leaves the live State alone") {
    const std::string path = SDKTestSuite::createTestDumpPath("oldChainDirect");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    Blockchain chain(options, path);
    snapInitChain(chain, 7, 70);

    const std::string empty = path + "/old_chain_snapshot/";
    REQUIRE(std::filesystem::create_directory(empty));
    CHECK_THROWS_AS(chain.state().loadOldSnapshot(empty), DynamicException);
    CHECK(snapNames(empty).empty());

    const std::string missing = path + "/missing";
    CHECK_THROWS_AS(chain.state().loadOldSnapshot(missing), DynamicException);
    CHECK_FALSE(std::filesystem::exists(missing));

    CHECK(chain.state().getHeight() == 7);
    CHECK(chain.state().getNativeBalance(snapAccount()) == snapBalance());
  }
  // Before, startup logged the error and went on
  // without the old balances.
  SECTION("startup refuses an empty directory") {
    const std::string path = SDKTestSuite::createTestDumpPath("oldChainEmptyStart");
    const Options options = SDKTestSuite::getOptionsForTest(path);
    const std::string empty = path + "/old_chain_snapshot";
    REQUIRE(std::filesystem::create_directory(empty));
    Blockchain chain(options, path);
    CHECK_THROWS_WITH(chain.currentCometBFTHeight(0, json::object()), Catch::Matchers::ContainsSubstring(heightRefusal));
    CHECK(snapNames(empty).empty());
  }
}

TEST_CASE("Startup refuses every old-chain snapshot that it cannot read completely",
          "[regression][old-chain]") {
  namespace fs = std::filesystem;
  const std::string path = SDKTestSuite::createTestDumpPath("nodeOldChain");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  const fs::path folder = fs::path(path) / "old_chain_snapshot";
  const auto writeAccounts = [&](const fs::path& where) {
    DB db(where);
    DBBatch batch;
    for (uint64_t i = 1; i <= 200; ++i) {
      Bytes key(20, 0x51);
      key.back() = static_cast<uint8_t>(i);
      batch.push_back(key, Account(uint256_t(i), i).serialize(), DBPrefix::nativeAccounts);
    }
    REQUIRE(db.putBatch(batch));
  };
  const auto files = [&](const std::string& extension) {
    std::vector<fs::path> found;
    for (const auto& entry : fs::directory_iterator(folder)) {
      if (entry.path().extension() == extension) found.push_back(entry.path());
    }
    return found;
  };
  std::string reason;
  SECTION("a plain file") {
    std::ofstream(folder) << "not a folder";
  }
  SECTION("a link to a folder that is not there") {
    fs::create_directory_symlink(fs::path(path) / "gone", folder);
  }
  SECTION("a folder with other files only") {
    REQUIRE(fs::create_directory(folder));
    std::ofstream(folder / "readme.txt") << "copy failed";
  }
  SECTION("a database whose last rows were not copied") {
    writeAccounts(folder);
    const auto logs = files(".log");
    REQUIRE_FALSE(logs.empty());
    for (const auto& log : logs) fs::resize_file(log, 0);
    reason = "it has no accounts";
  }
  // Most accounts are there, so before, the node started without the last ones.
  SECTION("a database whose last log was cut while it was copied") {
    writeAccounts(folder);
    {
      DB reopened(folder, DB::OpenMode::OpenExisting); // moves the rows from the log to a table
      DBBatch batch;
      batch.push_back(Bytes(20, 0x52), Account(uint256_t(7), 7).serialize(), DBPrefix::nativeAccounts);
      REQUIRE(reopened.putBatch(batch));
    }
    REQUIRE_FALSE(files(".sst").empty());
    const auto logs = files(".log");
    REQUIRE_FALSE(logs.empty());
    const fs::path last = *std::max_element(logs.begin(), logs.end()); // the names are ordered numbers
    const auto size = fs::file_size(last);
    REQUIRE(size > 40);
    fs::resize_file(last, size - 20); // in the middle of the new account
    reason = "Corruption";
  }
  SECTION("a database with a damaged table") {
    writeAccounts(folder);
    { const DB reopened(folder, DB::OpenMode::OpenExisting); } // moves the rows from the log to a table
    const auto tables = files(".sst");
    REQUIRE_FALSE(tables.empty());
    for (const auto& table : tables) {
      std::fstream bytes(table, std::ios::in | std::ios::out | std::ios::binary);
      bytes.seekp(64);
      bytes << std::string(64, '\x7f');
      REQUIRE(bytes.good());
    }
  }
  {
    Blockchain chain(options, path);
    CHECK_THROWS_WITH(chain.currentCometBFTHeight(0, json::object()),
                      Catch::Matchers::ContainsSubstring(heightRefusal) && Catch::Matchers::ContainsSubstring(reason));
  } // Close its database before the next one opens the same folder.

  // After the folder is repaired the same program starts with the old balances.
  fs::remove_all(folder);
  writeAccounts(folder);
  Blockchain repaired(options, path);
  snapStart(repaired, snapSourceDirectory);
  Bytes last(20, 0x51);
  last.back() = 200;
  CHECK(repaired.state().getNativeBalance(Address(last)) == uint256_t(200));
}

// These two pin behaviour that the stricter loading must not change: they pass before
// and after it.
TEST_CASE("Startup without an old-chain directory begins from genesis and creates none",
          "[regression][old-chain][regression-snapshot-load-and-unpublish]") {
  const std::string path = SDKTestSuite::createTestDumpPath("oldChainMissingStart");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  Blockchain chain(options, path);
  snapStart(chain, snapSourceReplayBaseline);
  CHECK_FALSE(std::filesystem::exists(path + "/old_chain_snapshot"));
  CHECK(chain.state().getNativeBalance(snapAccount()) == uint256_t(0));
}

TEST_CASE("A valid old-chain snapshot loads every account, code and storage row",
          "[regression][old-chain][regression-snapshot-load-and-unpublish]") {
  const std::string path = SDKTestSuite::createTestDumpPath("oldChainValid");
  const Options options = SDKTestSuite::getOptionsForTest(path);
  const Address contract = bytes::hex("0x5032000000000000000000000000000000000013");
  const Address manager = ProtocolContractAddresses.at("ContractManager");
  const Bytes code{0x60, 0x00, 0x60, 0x00, 0xf3};
  const Hash codeHash = Utils::sha3(code);

  Account user(snapBalance(), 4);
  Account evm(uint256_t(5), 1);
  evm.codeHash = codeHash;
  evm.contractType = ContractType::EVM;
  std::map<Bytes, Bytes> accounts{
    {Utils::makeBytes(snapAccount()), user.serialize()}, {Utils::makeBytes(contract), evm.serialize()}
  };
  const std::map<Bytes, Bytes> codes{{Utils::makeBytes(codeHash), code}};
  const std::map<Bytes, Bytes> storage{
    {Utils::makeBytes(bytes::join(contract, Hash(uint256_t(3)))), Utils::makeBytes(Hash(uint256_t(9)))}
  };
  {
    DB db(path + "/old_chain_snapshot");
    DBBatch batch;
    for (const auto& [key, value] : accounts) batch.push_back(key, value, DBPrefix::nativeAccounts);
    for (const auto& [key, value] : codes) batch.push_back(key, value, DBPrefix::evmContracts);
    for (const auto& [key, value] : storage) batch.push_back(key, value, DBPrefix::vmStorage);
    REQUIRE(db.putBatch(batch));
  }

  Blockchain chain(options, path);
  snapStart(chain, snapSourceDirectory);
  CHECK(chain.state().getNativeBalance(snapAccount()) == snapBalance());
  CHECK(chain.state().getNativeNonce(snapAccount()) == 4);
  CHECK(chain.state().getNativeBalance(contract) == uint256_t(5));

  // Saved again, the State holds exactly the old rows. The loader adds one
  // account, the ContractManager with nonce 1.
  Account managerAccount(uint256_t(0), 1);
  managerAccount.contractType = ContractType::CPP;
  accounts.emplace(Utils::makeBytes(manager), managerAccount.serialize());
  const std::string resaved = path + "/resaved";
  chain.state().saveSnapshot(resaved);
  const DB db(resaved, DB::OpenMode::ReadOnly);
  CHECK(snapRows(db, DBPrefix::nativeAccounts) == accounts);
  CHECK(snapRows(db, DBPrefix::evmContracts) == codes);
  CHECK(snapRows(db, DBPrefix::vmStorage) == storage);
}

TEST_CASE("A failed publication syncs the certificate removal before the generation is renamed",
          "[regression][unpublish-sync][regression-snapshot-load-and-unpublish]") {
  SECTION("the generation directory is synced first, then the snapshots directory") {
    const auto snapshots = snapFailPublicationOf72("unpublishSync", false);
    snapCheckUnpublished(snapshots);
    REQUIRE(snapFsyncCount == 2);
    // Still under its numeric name, with the certificate already removed.
    CHECK(std::string(snapFsyncs[0].path.data()) == (snapshots / "72").string());
    CHECK_FALSE(snapFsyncs[0].certificatePresent);
    CHECK(std::string(snapFsyncs[1].path.data()) == snapshots.string());
  }
  SECTION("a failed sync of the generation directory does not stop the unpublish") {
    const auto snapshots = snapFailPublicationOf72("unpublishSyncFails", true);
    snapCheckUnpublished(snapshots);
    REQUIRE(snapFsyncCount == 2);
    CHECK(std::string(snapFsyncs[1].path.data()) == snapshots.string());
  }
}
