#include "entry-binary-fixture.h"

namespace {

namespace fs = std::filesystem;

void createSetupStub(const fs::path& root, int exitCode, bool hasInterpreter = true) {
  REQUIRE(fs::create_directories(root / "scripts"));
  const auto path = root / "scripts/AIO-setup.sh";
  std::ofstream script(path);
  if (hasInterpreter) script << "#!/bin/sh\n";
  script << "[ \"$#\" -eq 1 ] && [ \"$1\" = --only-deploy ] || exit 41\n"
            "printf '%s\\n' \"$1\" > stub-arguments.txt\n"
            "exit " << exitCode << '\n';
  script.close();
  REQUIRE(script.good());
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
}

void checkStubRan(const fs::path& root) {
  std::ifstream marker(root / "stub-arguments.txt");
  std::string argument;
  REQUIRE(static_cast<bool>(std::getline(marker, argument)));
  CHECK(argument == "--only-deploy");
  CHECK_FALSE(static_cast<bool>(std::getline(marker, argument)));
}

} // namespace

TEST_CASE("Network deployer reports the setup program's result", "[.][networkdeployer-exit-path]") {
  const entry_test::TemporaryRoot root;
  SECTION("successful setup") {
    createSetupStub(root.path, 0);
    const auto result = entry_test::runEntry("networkdeployer", root.path);
    INFO(result.output);
    CHECK(result.exitCode == 0);
    checkStubRan(root.path);
  }
  SECTION("setup failure") {
    createSetupStub(root.path, 7);
    const auto result = entry_test::runEntry("networkdeployer", root.path);
    INFO(result.output);
    CHECK(result.exitCode == 7);
    checkStubRan(root.path);
  }
  SECTION("missing setup") {
    const auto result = entry_test::runEntry("networkdeployer", root.path);
    INFO(result.output);
    CHECK(result.exitCode != 0);
    CHECK(result.output.find("AIO-setup.sh") != std::string::npos);
  }
  SECTION("local directory with spaces and brackets") {
    const auto directory = root.path / "Release [staging]";
    createSetupStub(directory, 0);
    const auto result = entry_test::runEntry("networkdeployer", directory);
    INFO(result.output);
    CHECK(result.exitCode == 0);
    checkStubRan(directory);
  }
}

TEST_CASE("Network deployer accepts an executable script with no interpreter line", "[.][networkdeployer-exit-path]") {
  const entry_test::TemporaryRoot root;
  createSetupStub(root.path, 7, false);
  const auto result = entry_test::runEntry("networkdeployer", root.path);
  INFO(result.output);
  CHECK(result.exitCode == 7);
  checkStubRan(root.path);
}
