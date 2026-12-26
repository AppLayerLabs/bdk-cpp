/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "utils/logger.h"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

// Behavioral regression oracle for the rotating logger restart behavior.
//
// The unpatched logger opens "bdk.log" with std::ios::trunc on every process
// start and restarts archive numbering at zero. A second process in the same
// directory therefore erases the diagnostics written by the first one.
//
// The parent case below runs two independent child processes in a disposable
// directory. The child worker is a separate Catch2 case selected by tag; it
// logs a marker plus enough filler lines to force several rotations, waits for
// an asynchronous flush barrier, and exits normally so the Logger destructor
// flushes. The parent then checks that the first process' marker and archives
// survived the second process, that archive bytes were not overwritten, and
// that the configured finite retention still bounds the total file count.
//
// The baseline build fails the marker/archive checks; the fixed build passes.
namespace {

std::string readFileContents(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

std::vector<std::filesystem::path> logFiles(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file()) continue;
    const std::string name = entry.path().filename().string();
    if (name.rfind("bdk.log", 0) != 0) continue;
    files.push_back(entry.path());
  }
  return files;
}

std::string allLogText(const std::filesystem::path& dir) {
  std::string text;
  for (const auto& path : logFiles(dir)) {
    text += readFileContents(path);
    text += "\n";
  }
  return text;
}

bool waitForMarkerInLogs(const std::filesystem::path& dir, const std::string& marker, int timeoutMs) {
  for (int elapsed = 0; elapsed < timeoutMs; elapsed += 50) {
    if (allLogText(dir).find(marker) != std::string::npos) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return allLogText(dir).find(marker) != std::string::npos;
}

std::filesystem::path makeFixtureDir(const std::string& name) {
  const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
  const std::filesystem::path dir = std::filesystem::temp_directory_path()
    / ("bdk-logger-restart-" + name + "-"
       + std::to_string(static_cast<long long>(getpid())) + "-" + std::to_string(stamp));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  std::ofstream sentinel(dir / "fixture.sentinel", std::ios::trunc);
  sentinel << "fixture sentinel\n";
  return dir;
}

// Run one logging process in the fixture directory. The child is a fresh
// /proc/self/exe so it cannot inherit the parent test's logger thread state.
void runLoggingChild(const std::filesystem::path& dir, const std::string& marker,
                     int lineLimit, int fileLimit, int filler) {
  const std::string outputPath = (dir / ("child-" + marker + ".out")).string();
  ::setenv("BDK_LOGGER_RESTART_FIXTURE_DIR", dir.c_str(), 1);
  ::setenv("BDK_LOGGER_RESTART_FIXTURE_MARKER", marker.c_str(), 1);
  ::setenv("BDK_LOGGER_RESTART_FIXTURE_LINE_LIMIT", std::to_string(lineLimit).c_str(), 1);
  ::setenv("BDK_LOGGER_RESTART_FIXTURE_FILE_LIMIT", std::to_string(fileLimit).c_str(), 1);
  ::setenv("BDK_LOGGER_RESTART_FIXTURE_FILLER", std::to_string(filler).c_str(), 1);

  const pid_t pid = fork();
  REQUIRE(pid != -1);
  if (pid == 0) {
    // Reset Catch2's inherited fatal-signal handlers so a crash only kills the
    // child, and capture the child's stdout/stderr for failure diagnostics.
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGINT, SIGTERM}) {
      signal(sig, SIG_DFL);
    }
    const int logFd = open(outputPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (logFd != -1) {
      dup2(logFd, STDOUT_FILENO);
      dup2(logFd, STDERR_FILENO);
      if (logFd > STDERR_FILENO) close(logFd);
    }
    for (int fd = 3; fd < 1024; ++fd) close(fd);
    if (chdir(dir.c_str()) != 0) _exit(126);
    char* const argv[] = {
      const_cast<char*>("/proc/self/exe"),
      const_cast<char*>("[regression-logger-restart-retention-child]"),
      nullptr
    };
    execv("/proc/self/exe", argv);
    _exit(127);
  }

  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  ::unsetenv("BDK_LOGGER_RESTART_FIXTURE_DIR");
  ::unsetenv("BDK_LOGGER_RESTART_FIXTURE_MARKER");
  ::unsetenv("BDK_LOGGER_RESTART_FIXTURE_LINE_LIMIT");
  ::unsetenv("BDK_LOGGER_RESTART_FIXTURE_FILE_LIMIT");
  ::unsetenv("BDK_LOGGER_RESTART_FIXTURE_FILLER");

  const bool exited = WIFEXITED(status);
  const int exitCode = exited ? WEXITSTATUS(status) : -1;
  INFO("logger child '" << marker << "' exit code: " << exitCode);
  INFO("logger child output: " << readFileContents(outputPath));
  REQUIRE(exited);
  REQUIRE(exitCode == 0);
}

} // namespace

// Selected explicitly by the parent through /proc/self/exe. It is a no-op when
// the parent's environment is absent, so an unfiltered suite run is harmless.
TEST_CASE("Logger restart retention child worker", "[regression-logger-restart-retention-child]") {
  const char* dir = std::getenv("BDK_LOGGER_RESTART_FIXTURE_DIR");
  if (dir == nullptr) return;

  const char* markerEnv = std::getenv("BDK_LOGGER_RESTART_FIXTURE_MARKER");
  const char* lineLimitEnv = std::getenv("BDK_LOGGER_RESTART_FIXTURE_LINE_LIMIT");
  const char* fileLimitEnv = std::getenv("BDK_LOGGER_RESTART_FIXTURE_FILE_LIMIT");
  const char* fillerEnv = std::getenv("BDK_LOGGER_RESTART_FIXTURE_FILLER");
  REQUIRE(markerEnv != nullptr);
  REQUIRE(lineLimitEnv != nullptr);
  REQUIRE(fileLimitEnv != nullptr);
  REQUIRE(fillerEnv != nullptr);

  // Proves the parent's chdir() before exec() actually placed the child here.
  REQUIRE(std::filesystem::exists("fixture.sentinel"));

  const std::string marker = markerEnv;
  const int lineLimit = std::stoi(lineLimitEnv);
  const int fileLimit = std::stoi(fileLimitEnv);
  const int filler = std::stoi(fillerEnv);

  Logger::setLogLevel(LogType::INFO);
  Logger::setLogLineLimit(lineLimit);
  Logger::setLogFileLimit(fileLimit);

  // Filler first, then the marker, so the marker is the most recent diagnostic
  // and finite retention cannot legitimately prune it before the parent reads.
  for (int i = 0; i < filler; ++i) {
    GLOGINFO("filler " + marker + " " + std::to_string(i));
  }
  GLOGINFO(std::string(marker));

  // The logger queue is asynchronous; wait until the barrier is actually on
  // disk so every preceding rotation has completed before the process exits.
  const std::string barrier = marker + "-barrier";
  GLOGINFO(std::string(barrier));
  REQUIRE(waitForMarkerInLogs(std::filesystem::current_path(), barrier, 30000));

  // Drop listener shutdown chatter so it cannot rotate or prune after the
  // barrier has been observed.
  Logger::setLogLevel(LogType::NONE);
}

TEST_CASE("Logger restart preserves surviving log diagnostics", "[regression-logger-restart-retention]") {
  SECTION("unlimited retention keeps the previous run's marker and archives") {
    const std::filesystem::path dir = makeFixtureDir("unlimited");

    runLoggingChild(dir, "MARKER_A", 10, 0, 200);

    std::map<std::string, std::string> phaseOneArchives;
    for (const auto& path : logFiles(dir)) {
      const std::string name = path.filename().string();
      if (name.rfind("bdk.log.", 0) == 0) {
        phaseOneArchives[name] = readFileContents(path);
      }
    }
    REQUIRE(!logFiles(dir).empty());
    REQUIRE(allLogText(dir).find("MARKER_A") != std::string::npos);
    REQUIRE(phaseOneArchives.size() >= 2);

    runLoggingChild(dir, "MARKER_B", 10, 0, 240);

    const std::string logs = allLogText(dir);
    // Baseline truncates bdk.log and restarts archive numbering at .0, so both
    // of these fail there; the fixed build appends and continues numbering.
    CHECK(logs.find("MARKER_A") != std::string::npos);
    CHECK(logs.find("MARKER_B") != std::string::npos);
    for (const auto& [name, contents] : phaseOneArchives) {
      const std::filesystem::path archive = dir / name;
      CHECK(std::filesystem::exists(archive));
      CHECK(readFileContents(archive) == contents);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  SECTION("finite retention still bounds the total file count") {
    const std::filesystem::path dir = makeFixtureDir("finite");

    runLoggingChild(dir, "MARKER_C", 10, 3, 200);
    runLoggingChild(dir, "MARKER_D", 10, 3, 100);

    const std::string logs = allLogText(dir);
    CHECK(logs.find("MARKER_D") != std::string::npos);
    CHECK(logFiles(dir).size() <= 3);
    CHECK(logFiles(dir).size() >= 1);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
}
