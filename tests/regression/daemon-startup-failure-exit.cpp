#include "entry-binary-fixture.h"

#include "../sdktestsuite.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

void createCompanion(const fs::path& root, bool compatible) {
  const auto path = root / "cometbft-bdk";
  std::ofstream script(path);
  script << "#!/bin/sh\n"
            "case \"$1\" in\n"
            "  version) printf '%s\\n' '" << (compatible ? "0.38.19+local-test" : "incompatible") << "';;\n"
            "  init) printf '%s\\n' \"$2\" >> init-attempts.txt; exit 42;;\n"
            "  *) exit 43;;\n"
            "esac\n";
  script.close();
  REQUIRE(script.good());
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
}

std::string readFile(const fs::path& path) {
  std::ifstream input(path);
  REQUIRE(input.good());
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{}};
}

} // namespace

TEST_CASE("Both daemons exit after a controlled failure inside Blockchain::start",
          "[.][daemon-startup-failure]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  CAPTURE(name);
  const entry_test::TemporaryRoot root;
  const auto node = root.path / "node";
  auto options = SDKTestSuite::getOptionsForTest(node.string(), true, "", 0, 0);
  REQUIRE(options.toFile());
  const auto originalOptions = readFile(node / "options.json");
  createCompanion(root.path, true);

  for (int attempt = 1; attempt <= 2; ++attempt) {
    CAPTURE(attempt);
    const auto result = entry_test::runEntry(name, root.path, {"--rootpath", "node"}, 5s);
    INFO(result.output);
    CHECK(result.exitCode != 0);
    CHECK(result.output.find("Blockchain start failed") != std::string::npos);
    CHECK(result.output.find("Could not create cometbft home directory") != std::string::npos);
    CHECK(result.output.find("waiting for interrupt signal") == std::string::npos);
    CHECK(readFile(node / "options.json") == originalOptions);
    CHECK_FALSE(fs::exists(node / "comet"));
  }
  const auto attempts = readFile(root.path / "init-attempts.txt");
  const auto expected = "--home=" + node.string() + "/comet/\n";
  CHECK(attempts == expected + expected);
}

TEST_CASE("Both daemons report a Comet precheck failure before constructing the chain",
          "[.][daemon-startup-failure]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  CAPTURE(name);
  const entry_test::TemporaryRoot root;
  createCompanion(root.path, false);
  const auto result = entry_test::runEntry(name, root.path, {"--rootpath", "node"}, 5s);
  INFO(result.output);
  CHECK(result.exitCode != 0);
  CHECK(result.output.find("Expected version prefix") != std::string::npos);
  CHECK(result.output.find("Starting blockchain") == std::string::npos);
  CHECK_FALSE(fs::exists(root.path / "node"));
  CHECK_FALSE(fs::exists(root.path / "init-attempts.txt"));
}

TEST_CASE("A completed Blockchain::start still allows orderly stop and restart",
          "[daemon-startup-control]") {
  const bool discovery = GENERATE(false, true);
  const entry_test::TemporaryRoot root;
  auto options = SDKTestSuite::getOptionsForTest(root.path.string(), true, "", 0, 0);
  unsigned starts = 0;
  Blockchain chain(options, "local-daemon-control", discovery, [&] {
    ++starts;
    return true;
  });
  for (unsigned attempt = 1; attempt <= 2; ++attempt) {
    CHECK_FALSE(chain.started());
    REQUIRE_NOTHROW(chain.start());
    CHECK(chain.started());
    CHECK(starts == attempt);
    REQUIRE_NOTHROW(chain.stop());
    CHECK_FALSE(chain.started());
  }
}
