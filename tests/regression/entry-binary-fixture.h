#pragma once

#include "libs/catch2/catch_amalgamated.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace entry_test {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class TemporaryRoot {
public:
  TemporaryRoot() {
    auto name = (fs::temp_directory_path() / "bdk-entry-XXXXXX").string();
    REQUIRE(::mkdtemp(name.data()) != nullptr);
    path = std::move(name);
  }

  ~TemporaryRoot() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }

  TemporaryRoot(const TemporaryRoot&) = delete;
  TemporaryRoot& operator=(const TemporaryRoot&) = delete;

  fs::path path;
};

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

inline fs::path entryExecutable(const std::string& name) {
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

inline ChildResult runProcess(const fs::path& program, const fs::path& directory,
                              std::vector<std::string> arguments,
                              std::chrono::milliseconds timeout,
                              const std::function<void(pid_t)>& observe = {}) {
  auto executable = program.string();
  const auto log = directory / "console.txt";
  CAPTURE(program, directory);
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

  const auto deadline = std::chrono::steady_clock::now() + timeout;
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
    if (observe) observe(child);
    std::this_thread::sleep_for(10ms);
  }

  // Keep the child PID reserved until the owned process group is cleaned up.
  ::kill(-child, SIGKILL);
  int status = 0;
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(waitError == 0);

  REQUIRE(fs::file_size(log) <= 64 * 1024);
  std::ifstream console(log);
  REQUIRE(console.good());
  std::string output(std::istreambuf_iterator<char>(console), std::istreambuf_iterator<char>{});
  INFO(output);
  CAPTURE(status, timeout.count());
  errno = 0;
  const int group = ::kill(-child, 0);
  const int groupError = errno;
  REQUIRE(group == -1);
  CHECK(groupError == ESRCH);
  REQUIRE(exited);
  REQUIRE(WIFEXITED(status));
  return {WEXITSTATUS(status), std::move(output)};
}

inline ChildResult runEntry(const std::string& name, const fs::path& directory,
                            std::vector<std::string> arguments = {},
                            std::chrono::milliseconds timeout = 10s,
                            const std::function<void(pid_t)>& observe = {}) {
  return runProcess(entryExecutable(name), directory, std::move(arguments), timeout, observe);
}

} // namespace entry_test
