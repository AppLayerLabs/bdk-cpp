// SPDX-License-Identifier: MIT
//
// node_key.json, priv_validator_key.json and
// genesis.json are replaced like config.toml: a complete new file or the old
// one, never an empty or cut one.
//
// A forked child runs the configuration step with a file size limit below the
// size of each file, so the write of the first changed file fails half way. No
// run starts CometBFT, RPC or P2P: all of them pause at CONFIGURED.

#include "libs/catch2/catch_amalgamated.hpp"

#include "core/comet.h"

#include "../sdktestsuite.hpp"

#include <csignal>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace comet_files {

namespace fs = std::filesystem;
using Contents = std::map<std::string, std::string>;

const std::vector<std::string> kFiles{"node_key.json", "priv_validator_key.json", "genesis.json", "config.toml"};
constexpr rlim_t kLimit = 64;

std::string read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

struct Home {
  const std::string root = SDKTestSuite::createTestDumpPath("cometFiles");
  const int p2pPort = SDKTestSuite::getTestPort();
  const int rpcPort = SDKTestSuite::getTestPort();

  // The saved result folder of a test run must not contain links.
  ~Home() {
    std::error_code error;
    std::vector<fs::path> links;
    for (fs::recursive_directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
      if (fs::is_symlink(it->symlink_status(error))) links.push_back(it->path());
    }
    for (const auto& link : links) fs::remove(link, error);
  }

  Options options(const std::string& nodeKey, const std::string& validatorKey, const std::string& appHash) const {
    return SDKTestSuite::getOptionsForTest(root, false, appHash, p2pPort, rpcPort, 0, 1, {}, 0, 1000,
                                           "1s", "0s", -1, {}, nodeKey, validatorKey);
  }
  fs::path config() const { return fs::path(options("a", "a", "a").getRootPath()) / "comet/config"; }
  Contents contents() const {
    Contents out;
    for (const auto& name : kFiles) out[name] = read(config() / name);
    return out;
  }
  bool hasStagingFile() const {
    for (const auto& entry : fs::directory_iterator(config())) {
      if (entry.path().extension() == ".bdk-tmp") return true;
    }
    return false;
  }
};

// The error of the configuration step, or an empty string.
std::string configure(const Options& options) {
  CometListener listener;
  Comet comet(&listener, "", options);
  comet.setPauseState(CometState::CONFIGURED);
  if (!comet.start()) return "not started";
  const std::string error = comet.waitPauseState(20000);
  comet.stop();
  return error;
}

// Runs the step in a child that cannot write more than kLimit bytes to a file.
// Exit code 0: the step failed and named `file`.
int configureWithoutSpace(const Options& options, const std::string& file) {
  const pid_t pid = fork();
  REQUIRE(pid != -1);
  if (pid == 0) {
    alarm(120); // A child that hangs must not stop the whole test run.
    signal(SIGXFSZ, SIG_IGN);
    const rlimit limit{kLimit, kLimit};
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) _exit(4);
    try {
      const std::string error = configure(options);
      _exit(error.empty() ? 3 : (error.find(file) == std::string::npos ? 6 : 0));
    } catch (...) {
      _exit(7);
    }
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  return WEXITSTATUS(status);
}

} // namespace comet_files

TEST_CASE("A failed write leaves the earlier CometBFT key and genesis files complete",
          "[regression][comet-files]") {
  using namespace comet_files;
  const Home home;
  REQUIRE(configure(home.options("NODE_OLD", "VALIDATOR_OLD", "GENESIS_OLD")).empty());
  const Contents before = home.contents();
  for (const auto& name : kFiles) REQUIRE(before.at(name).size() > kLimit);

  struct Case { std::string file; Options options; std::string marker; };
  const std::vector<Case> cases{
    {"node_key.json", home.options("NODE_NEW", "VALIDATOR_OLD", "GENESIS_OLD"), "NODE_NEW"},
    {"priv_validator_key.json", home.options("NODE_OLD", "VALIDATOR_NEW", "GENESIS_OLD"), "VALIDATOR_NEW"},
    {"genesis.json", home.options("NODE_OLD", "VALIDATOR_OLD", "GENESIS_NEW"), "GENESIS_NEW"},
  };
  for (const auto& c : cases) {
    INFO(c.file);
    CHECK(configureWithoutSpace(c.options, c.file) == 0);
    for (const auto& [name, content] : before) {
      INFO(name);
      CHECK(static_cast<bool>(read(home.config() / name) == content));
    }
    CHECK_FALSE(home.hasStagingFile());
  }
  // With space, only the changed file changes; a leftover of a killed run is removed.
  for (const auto& c : cases) {
    INFO(c.file);
    REQUIRE(configure(home.options("NODE_OLD", "VALIDATOR_OLD", "GENESIS_OLD")).empty());
    const auto permissions = fs::status(home.config() / c.file).permissions();
    std::ofstream(home.config() / (c.file + ".bdk-tmp")) << "{\"half\":";
    REQUIRE(configure(c.options).empty());
    for (const auto& [name, content] : before) {
      INFO(name);
      const std::string now = read(home.config() / name);
      CHECK(static_cast<bool>(now == content) == (name != c.file));
      if (name == c.file) CHECK(now.find(c.marker) != std::string::npos);
    }
    CHECK(fs::status(home.config() / c.file).permissions() == permissions);
    CHECK_FALSE(home.hasStagingFile());
  }
}

TEST_CASE("A new CometBFT key file is private and a linked one stays a link",
          "[regression][comet-files]") {
  using namespace comet_files;
  const Home home;
  REQUIRE(configure(home.options("NODE_OLD", "VALIDATOR_OLD", "GENESIS_OLD")).empty());
  const fs::path nodeKey = home.config() / "node_key.json";
  const fs::path validatorKey = home.config() / "priv_validator_key.json";
  const fs::path kept = fs::path(home.root) / "secret.json";

  REQUIRE(fs::remove(nodeKey));
  fs::rename(validatorKey, kept);
  fs::create_symlink(fs::absolute(kept), validatorKey);
  REQUIRE(configure(home.options("NODE_NEW", "VALIDATOR_NEW", "GENESIS_OLD")).empty());

  CHECK(read(nodeKey).find("NODE_NEW") != std::string::npos);
  CHECK(fs::status(nodeKey).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
  CHECK(fs::is_symlink(validatorKey));
  CHECK(read(kept).find("VALIDATOR_NEW") != std::string::npos);
  CHECK_FALSE(home.hasStagingFile());
  CHECK_FALSE(fs::exists(kept.string() + ".bdk-tmp"));
}

// An operator can prepare the links before the keys exist, for example into a
// protected directory. The new key must arrive there and nowhere else.
TEST_CASE("A link to a key file that does not exist yet stays a link",
          "[regression][comet-files]") {
  using namespace comet_files;
  const Home home;
  REQUIRE(configure(home.options("NODE_OLD", "VALIDATOR_OLD", "GENESIS_OLD")).empty());
  const fs::path nodeKey = home.config() / "node_key.json";
  const fs::path validatorKey = home.config() / "priv_validator_key.json";
  const fs::path secret = home.config().parent_path() / "secret";
  REQUIRE(fs::create_directory(secret));
  REQUIRE(fs::remove(nodeKey));
  REQUIRE(fs::remove(validatorKey));
  fs::create_symlink(fs::absolute(secret / "node.json"), nodeKey);
  // Relative to the directory of the link, and through a second link.
  fs::create_symlink("../secret/current.json", validatorKey);
  fs::create_symlink("validator.json", secret / "current.json");

  REQUIRE(configure(home.options("NODE_NEW", "VALIDATOR_NEW", "GENESIS_OLD")).empty());

  CHECK(fs::is_symlink(nodeKey));
  CHECK(fs::is_symlink(validatorKey));
  CHECK(fs::is_symlink(secret / "current.json"));
  const std::vector<std::pair<std::string, std::string>> created{
    {"node.json", "NODE_NEW"}, {"validator.json", "VALIDATOR_NEW"}
  };
  for (const auto& [name, marker] : created) {
    INFO(name);
    const fs::path file = secret / name;
    REQUIRE(fs::is_regular_file(fs::symlink_status(file)));
    CHECK(read(file).find(marker) != std::string::npos);
    // Older versions created these private keys readable by everyone.
    CHECK(fs::status(file).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    CHECK_FALSE(fs::exists(file.string() + ".bdk-tmp"));
  }
  CHECK_FALSE(home.hasStagingFile());
}

// The child above logs. A child has no log thread, so it must never need the lock of the log
// queue: the log thread of the test program may have held it when the child was made.
TEST_CASE("A forked child of the test program never waits for its log",
          "[regression][fork-logging]") {
  REQUIRE(Logger::getLogLevel() <= LogType::DEBUG); // The lines below must reach the log thread.
  int stuck = 0;
  for (int i = 0; i < 200 && stuck == 0; ++i) {
    // Keep the log thread busy during the fork: it takes the lock once for each line.
    for (int line = 0; line < 200; ++line) GLOGDEBUG("A line before a fork");
    const pid_t pid = fork();
    REQUIRE(pid != -1);
    if (pid == 0) {
      signal(SIGALRM, SIG_DFL);
      alarm(20);
      GLOGDEBUG("A line of a child");
      _exit(0);
    }
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++stuck;
  }
  CHECK(stuck == 0);
}
