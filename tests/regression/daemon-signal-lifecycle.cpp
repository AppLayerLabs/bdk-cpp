#include "entry-binary-fixture.h"

#include "../sdktestsuite.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

void createStartupCompanion(const fs::path& root) {
  const auto path = root / "cometbft-bdk";
  std::ofstream script(path);
  script << "#!/bin/sh\n"
            "case \"$1\" in\n"
            "  version) printf '%s\\n' '0.38.19+signal-test';;\n"
            "  init) : > init-started; sleep 0.5; exit 42;;\n"
            "  *) exit 43;;\n"
            "esac\n";
  script.close();
  REQUIRE(script.good());
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
}

} // namespace

TEST_CASE("Both daemons exit normally when an operator stops startup",
          "[.][daemon-signal-lifecycle]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  const int signal = GENERATE(SIGINT, SIGHUP, SIGTERM);
  CAPTURE(name, signal);
  const entry_test::TemporaryRoot root;
  const auto node = root.path / "node";
  auto options = SDKTestSuite::getOptionsForTest(node.string(), true, "", 0, 0);
  REQUIRE(options.toFile());
  createStartupCompanion(root.path);

  bool sent = false;
  int first = -1;
  int repeated = -1;
  const auto observe = [&](pid_t child) {
    if (sent) return;
    std::error_code error;
    if (!fs::exists(root.path / "init-started", error)) return;
    first = ::kill(child, signal);
    repeated = ::kill(child, signal);
    sent = true;
  };
  const auto result = entry_test::runEntry(name, root.path, {"--rootpath", "node"}, 8s, observe);
  INFO(result.output);
  REQUIRE(sent);
  CHECK(first == 0);
  CHECK(repeated == 0);
  CHECK(result.exitCode == signal);
  CHECK(result.output.find("startup interrupted") != std::string::npos);
  CHECK(result.output.find("waiting for interrupt signal") == std::string::npos);
  CHECK(fs::is_regular_file(node / "options.json"));
  CHECK_FALSE(fs::exists(node / "comet"));
}
