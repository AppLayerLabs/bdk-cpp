#include "entry-binary-fixture.h"

#include "../sdktestsuite.hpp"

#include <algorithm>

namespace {

namespace fs = std::filesystem;
using entry_test::runEntry;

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
