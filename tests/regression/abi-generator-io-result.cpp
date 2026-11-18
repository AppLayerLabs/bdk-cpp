#include "entry-binary-fixture.h"
#include "libs/json.hpp"

#include <algorithm>
#include <cstdlib>

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

class AbiOutputRoot {
public:
  AbiOutputRoot() {
    auto name = (fs::temp_directory_path() / "bdk-abi-output-XXXXXX").string();
    REQUIRE(::mkdtemp(name.data()) != nullptr);
    path = std::move(name);
  }

  ~AbiOutputRoot() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }

  fs::path path;
};

json readAbi(const fs::path& file) {
  CAPTURE(file);
  std::ifstream input(file);
  REQUIRE(input.good());
  auto entries = json::parse(input);
  REQUIRE(entries.is_array());
  return entries;
}

void checkOutputFailure(const fs::path& root, const fs::path& blocked) {
  const auto result = entry_test::runEntry("contractabigenerator", root);
  CAPTURE(result.output, blocked);
  CHECK(result.exitCode != 0);
  CHECK(result.output.find(blocked.string()) != std::string::npos);
}

} // namespace

TEST_CASE("ABI generator emits the existing ERC20 and manager descriptors", "[.][abi-generator-io]") {
  const AbiOutputRoot root;
  const auto result = entry_test::runEntry("contractabigenerator", root.path);
  INFO(result.output);
  REQUIRE(result.exitCode == 0);
  const auto erc20 = readAbi(root.path / "ABI/ERC20.json");
  const json transfer = {
    {"type", "function"}, {"name", "transfer"}, {"stateMutability", "nonpayable"},
    {"inputs", {{{"internalType", "address"}, {"name", "to"}, {"type", "address"}},
                {{"internalType", "uint256"}, {"name", "value"}, {"type", "uint256"}}}},
    {"outputs", {{{"internalType", "bool"}, {"name", ""}, {"type", "bool"}}}}
  };
  CHECK(std::ranges::find(erc20, transfer) != erc20.end());
  const auto manager = readAbi(root.path / "ABI/ContractManager.json");
  CHECK(std::ranges::any_of(manager, [](const json& entry) {
    return entry.at("name") == "createNewERC20Contract" && entry.at("type") == "function";
  }));
}

TEST_CASE("ABI generator reports filesystem failures for contract and manager output", "[.][abi-generator-io]") {
  const AbiOutputRoot root;
  SECTION("ABI directory path occupied by a file") {
    const auto path = root.path / "ABI";
    std::ofstream(path) << "keep\n";
    REQUIRE(fs::is_regular_file(path));
    checkOutputFailure(root.path, "ABI");
    CHECK(fs::file_size(path) == 5);
  }
  SECTION("contract output path occupied by a directory") {
    const fs::path blocked = "ABI/ERC20.json";
    REQUIRE(fs::create_directories(root.path / blocked));
    checkOutputFailure(root.path, blocked);
    CHECK(fs::is_directory(root.path / blocked));
  }
  SECTION("manager output path occupied by a directory") {
    const fs::path blocked = "ABI/ContractManager.json";
    REQUIRE(fs::create_directories(root.path / blocked));
    checkOutputFailure(root.path, blocked);
    CHECK(fs::is_directory(root.path / blocked));
  }
  SECTION("manager output opens but refuses writes") {
    const fs::path blocked = "ABI/ContractManager.json";
    REQUIRE(fs::create_directory(root.path / "ABI"));
    REQUIRE(fs::exists("/dev/full"));
    fs::create_symlink("/dev/full", root.path / blocked);
    checkOutputFailure(root.path, blocked);
    CHECK(fs::is_symlink(root.path / blocked));
  }
}
