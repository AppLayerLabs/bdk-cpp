#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class SpawnOptions {
public:
  SpawnOptions() {
    REQUIRE(posix_spawn_file_actions_init(&files) == 0);
    const int result = posix_spawnattr_init(&attributes);
    if (result != 0) posix_spawn_file_actions_destroy(&files);
    REQUIRE(result == 0);
  }

  ~SpawnOptions() {
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&files);
  }

  SpawnOptions(const SpawnOptions&) = delete;
  SpawnOptions& operator=(const SpawnOptions&) = delete;

  posix_spawn_file_actions_t files;
  posix_spawnattr_t attributes;
};

fs::path entryExecutable(const std::string& name) {
  const auto testExecutable = fs::read_symlink("/proc/self/exe");
  REQUIRE(testExecutable.filename() == "bdkd-tests");
  const auto executable = testExecutable.parent_path().parent_path() / name / name;
  CAPTURE(executable);
  REQUIRE(fs::is_regular_file(executable));
  REQUIRE(::access(executable.c_str(), X_OK) == 0);
  return executable;
}

struct ChildResult {
  int exitCode;
  std::string output;
};

ChildResult runEntry(const std::string& name, const fs::path& directory,
                     std::vector<std::string> arguments = {}) {
  auto executable = entryExecutable(name).string();
  const auto log = directory / "console.txt";
  CAPTURE(name, directory);
  SpawnOptions spawn;
  REQUIRE(posix_spawn_file_actions_addchdir_np(&spawn.files, directory.c_str()) == 0);
  REQUIRE(posix_spawn_file_actions_addopen(&spawn.files, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0);
  REQUIRE(posix_spawn_file_actions_addopen(&spawn.files, STDOUT_FILENO, log.c_str(),
                                          O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0);
  REQUIRE(posix_spawn_file_actions_adddup2(&spawn.files, STDOUT_FILENO, STDERR_FILENO) == 0);
  REQUIRE(posix_spawnattr_setpgroup(&spawn.attributes, 0) == 0);
  REQUIRE(posix_spawnattr_setflags(&spawn.attributes, POSIX_SPAWN_SETPGROUP) == 0);

  std::vector<char*> argv{executable.data()};
  for (auto& argument : arguments) argv.push_back(argument.data());
  argv.push_back(nullptr);
  pid_t child = 0;
  REQUIRE(posix_spawn(&child, executable.c_str(), &spawn.files, &spawn.attributes, argv.data(), environ) == 0);

  const auto deadline = std::chrono::steady_clock::now() + 10s;
  bool exited = false;
  int waitError = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    siginfo_t status{};
    if (waitid(P_PID, child, &status, WEXITED | WNOHANG | WNOWAIT) == 0) {
      if (status.si_pid == child) {
        exited = true;
        break;
      }
    } else if (errno != EINTR) {
      waitError = errno;
      break;
    }
    std::this_thread::sleep_for(10ms);
  }

  // Keep the child PID reserved until the owned process group is cleaned up.
  ::kill(-child, SIGKILL);
  int status = 0;
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(waitError == 0);
  REQUIRE(exited);
  REQUIRE(WIFEXITED(status));
  errno = 0;
  REQUIRE(::kill(-child, 0) == -1);
  CHECK(errno == ESRCH);

  REQUIRE(fs::file_size(log) <= 64 * 1024);
  std::ifstream console(log);
  REQUIRE(console.good());
  std::string output(std::istreambuf_iterator<char>(console), std::istreambuf_iterator<char>{});
  return {WEXITSTATUS(status), std::move(output)};
}

json readAbi(const fs::path& filename) {
  CAPTURE(filename);
  std::ifstream stream(filename);
  REQUIRE(stream.good());
  json abi;
  stream >> abi;
  REQUIRE(abi.is_array());
  return abi;
}

bool hasFunction(const json& abi, const char* name) {
  return std::ranges::any_of(abi, [=](const json& entry) {
    return entry.at("type") == "function" && entry.at("name") == name;
  });
}

} // namespace

TEST_CASE("The daemon and discovery entry binaries expose CLI help in a disposable root",
          "[.][regression][entry-binary-smoke]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  const auto root = fs::absolute(SDKTestSuite::createTestDumpPath("entry-binary-" + name));
  const auto result = runEntry(name, root, {"--help"});
  INFO(result.output);
  CHECK(result.exitCode == 0);
  CHECK(result.output.find("Allowed options") != std::string::npos);
  CHECK(result.output.find("--rootpath") != std::string::npos);
  CHECK_FALSE(fs::exists(root / "blockchain"));
}

TEST_CASE("The deployment entry binary reaches only the disposable setup stub",
          "[.][regression][entry-binary-smoke]") {
  const auto root = fs::absolute(SDKTestSuite::createTestDumpPath("entry-binary-deployer"));
  fs::create_directory(root / "scripts");
  const auto stub = root / "scripts/AIO-setup.sh";
  {
    std::ofstream script(stub);
    script << "#!/bin/sh\n"
              "[ \"$#\" -eq 1 ] && [ \"$1\" = --only-deploy ] || exit 41\n"
              "printf '%s\\n' \"$1\" > stub-arguments.txt\n"
              "printf '%s\\n' 'local entry smoke stub'\n";
    REQUIRE(script.good());
  }
  fs::permissions(stub, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
  const auto result = runEntry("networkdeployer", root);
  INFO(result.output);
  CHECK(result.exitCode == 0);
  CHECK(result.output.find("local entry smoke stub") != std::string::npos);
  std::ifstream marker(root / "stub-arguments.txt");
  std::string argument;
  REQUIRE(static_cast<bool>(std::getline(marker, argument)));
  CHECK(argument == "--only-deploy");
  CHECK_FALSE(static_cast<bool>(std::getline(marker, argument)));
}

TEST_CASE("The ABI generator writes parseable native ABIs in its disposable root",
          "[.][regression][entry-binary-smoke]") {
  const auto root = fs::absolute(SDKTestSuite::createTestDumpPath("entry-binary-abi"));
  const auto result = runEntry("contractabigenerator", root);
  INFO(result.output);
  REQUIRE(result.exitCode == 0);
  CHECK(hasFunction(readAbi(root / "ABI/ERC20.json"), "transfer"));
  CHECK(hasFunction(readAbi(root / "ABI/ContractManager.json"), "createNewERC20Contract"));
}

TEST_CASE("Entry binary smoke cases require an explicit Catch2 selection",
          "[entry-binary-selection]") {
  bool found = false;
  for (const auto* test : Catch::getRegistryHub().getTestCaseRegistry().getAllInfos()) {
    if (std::ranges::find(test->tags, Catch::Tag("entry-binary-smoke")) == test->tags.end()) continue;
    CAPTURE(test->name);
    CHECK(test->isHidden());
    found = true;
  }
  CHECK(found);
}
