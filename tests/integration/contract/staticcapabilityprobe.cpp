/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "staticcapabilityprobe.h"

#include "../../src/libs/catch2/catch_amalgamated.hpp"
#include "../../sdktestsuite.hpp"
#include "core/state.h"
#include "contract/contractfactory.h"
#include "utils/strconv.h"
#include "utils/uintconv.h"
#include "utils/utils.h"
#include "libs/json.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

// ---------------------------------------------------------------------------
// Fixture registration/deployment seam.
//
// `State` declares bdk_static_capability_probe_install() weakly. Only
// executables that link this translation unit define it strongly, so the
// fixture registry is empty in production daemon binaries and the production
// native surface is unchanged. The seam is confined to the bdkd-tests target.
// ---------------------------------------------------------------------------
void installStaticCapabilityProbeFixture() {
  State::installNativeContractFixture(NativeContractFixture{
    Utils::getRealTypeName<StaticCapabilityProbe>(),
    []() { StaticCapabilityProbe::registerContract(); },
    [](CreateContractFuncsType& funcs) {
      ContractFactory::addAllContractFuncs<std::tuple<StaticCapabilityProbe>>(funcs);
    },
    [](const Address& address, const DB& db) -> std::unique_ptr<BaseContract> {
      return std::make_unique<StaticCapabilityProbe>(address, db);
    }
  });
}

extern "C" void bdk_static_capability_probe_install() {
  installStaticCapabilityProbeFixture();
}

// ---------------------------------------------------------------------------
// Probe implementation.
// ---------------------------------------------------------------------------
StaticCapabilityProbe::StaticCapabilityProbe(
  const Address& self, const Address& creator, const uint64_t& chainId
) : DynamicContract("StaticCapabilityProbe", self, creator, chainId) {
  enrolled_.commit();
  enrolled_.enableRegister();
  disabled_.commit(); // Deliberately leave shouldRegister_ false.
  registerContractFunctions();
}

StaticCapabilityProbe::StaticCapabilityProbe(const Address& self, const DB& db)
  : DynamicContract(self, db) {
  enrolled_ = UintConv::bytesToUint256(db.get(std::string("enrolled_"), getDBPrefix()));
  disabled_ = UintConv::bytesToUint256(db.get(std::string("disabled_"), getDBPrefix()));
  enrolled_.commit();
  enrolled_.enableRegister();
  disabled_.commit();
  registerContractFunctions();
}

void StaticCapabilityProbe::registerContract() {
  static std::once_flag once;
  std::call_once(once, []() {
    DynamicContract::registerContractMethods<StaticCapabilityProbe>(
      std::vector<std::string>{},
      std::make_tuple("enroll", &StaticCapabilityProbe::enroll, FunctionTypes::NonPayable,
                      std::vector<std::string>{}),
      std::make_tuple("enrolled", &StaticCapabilityProbe::enrolled, FunctionTypes::View,
                      std::vector<std::string>{}),
      std::make_tuple("disabled", &StaticCapabilityProbe::disabled, FunctionTypes::View,
                      std::vector<std::string>{}),
      std::make_tuple("registrationFlags", &StaticCapabilityProbe::registrationFlags,
                      FunctionTypes::View, std::vector<std::string>{}),
      std::make_tuple("attackCommit", &StaticCapabilityProbe::attackCommit, FunctionTypes::View,
                      std::vector<std::string>{}),
      std::make_tuple("attackRevert", &StaticCapabilityProbe::attackRevert, FunctionTypes::View,
                      std::vector<std::string>{}),
      std::make_tuple("attackEnableRegister", &StaticCapabilityProbe::attackEnableRegister,
                      FunctionTypes::View, std::vector<std::string>{}),
      std::make_tuple("visited", &StaticCapabilityProbe::visited, FunctionTypes::View,
                      std::vector<std::string>{}),
      std::make_tuple("visitOther", &StaticCapabilityProbe::visitOther, FunctionTypes::View,
                      std::vector<std::string>{"target"}),
      std::make_tuple("visitOtherFails", &StaticCapabilityProbe::visitOtherFails,
                      FunctionTypes::View, std::vector<std::string>{"target"}),
      std::make_tuple("readOther", &StaticCapabilityProbe::readOther, FunctionTypes::View,
                      std::vector<std::string>{"target"}));
  });
}

uint256_t StaticCapabilityProbe::enrolled() const { return enrolled_.get(); }

uint256_t StaticCapabilityProbe::disabled() const { return disabled_.get(); }

uint256_t StaticCapabilityProbe::registrationFlags() const {
  return uint256_t(disabled_.registrationEnabled() ? 1 : 0);
}

void StaticCapabilityProbe::enroll() { enrolled_ += uint256_t(1); }

uint256_t StaticCapabilityProbe::attackCommit() const {
  const_cast<InspectedUint&>(enrolled_).commit();
  return enrolled_.get();
}

uint256_t StaticCapabilityProbe::attackRevert() const {
  const_cast<InspectedUint&>(enrolled_).revert();
  return enrolled_.get();
}

uint256_t StaticCapabilityProbe::attackEnableRegister() const {
  const_cast<InspectedUint&>(disabled_).enableRegister();
  return disabled_.get();
}

void StaticCapabilityProbe::visited() const {}

void StaticCapabilityProbe::visitOther(const Address& target) const {
  callContractViewFunction(target, &StaticCapabilityProbe::visited);
}

bool StaticCapabilityProbe::visitOtherFails(const Address& target) const {
  try {
    callContractViewFunction(target, &StaticCapabilityProbe::visited);
  } catch (const std::exception&) {
    return true;
  }
  return false;
}

uint256_t StaticCapabilityProbe::readOther(const Address& target) const {
  return callContractViewFunction(target, &StaticCapabilityProbe::enrolled);
}

DBBatch StaticCapabilityProbe::dump() const {
  DBBatch batch = BaseContract::dump();
  batch.push_back(StrConv::stringToBytes("enrolled_"),
                  UintConv::uint256ToBytes(enrolled_.get()), getDBPrefix());
  batch.push_back(StrConv::stringToBytes("disabled_"),
                  UintConv::uint256ToBytes(disabled_.get()), getDBPrefix());
  return batch;
}

void StaticCapabilityProbe::registerContractFunctions() {
  registerMemberFunctions(
    std::make_tuple("enroll", &StaticCapabilityProbe::enroll, FunctionTypes::NonPayable, this),
    std::make_tuple("enrolled", &StaticCapabilityProbe::enrolled, FunctionTypes::View, this),
    std::make_tuple("disabled", &StaticCapabilityProbe::disabled, FunctionTypes::View, this),
    std::make_tuple("registrationFlags", &StaticCapabilityProbe::registrationFlags,
                    FunctionTypes::View, this),
    std::make_tuple("attackCommit", &StaticCapabilityProbe::attackCommit, FunctionTypes::View,
                    this),
    std::make_tuple("attackRevert", &StaticCapabilityProbe::attackRevert, FunctionTypes::View,
                    this),
    std::make_tuple("attackEnableRegister", &StaticCapabilityProbe::attackEnableRegister,
                    FunctionTypes::View, this),
    std::make_tuple("visited", &StaticCapabilityProbe::visited, FunctionTypes::View, this),
    std::make_tuple("visitOther", &StaticCapabilityProbe::visitOther, FunctionTypes::View, this),
    std::make_tuple("visitOtherFails", &StaticCapabilityProbe::visitOtherFails,
                    FunctionTypes::View, this),
    std::make_tuple("readOther", &StaticCapabilityProbe::readOther, FunctionTypes::View, this));
}

// ---------------------------------------------------------------------------
// Production-binary isolation helpers.
// ---------------------------------------------------------------------------
namespace {
  struct NeedleScanResult {
    bool ok = false;
    std::vector<bool> found;
  };

  constexpr std::size_t kNeedleScanChunkSize = 1u << 20; // 1 MiB

  // Bounded, single-pass multi-needle scanner. A needle that straddles a chunk
  // boundary is still matched by carrying the last (longest needle - 1) bytes
  // into the next chunk. I/O failure is reported explicitly so the oracle fails
  // closed instead of treating an unreadable artifact as "clean".
  NeedleScanResult scanStreamForNeedles(std::istream& in,
                                        const std::vector<std::string>& needles) {
    NeedleScanResult result;
    result.found.assign(needles.size(), false);
    std::size_t remaining = needles.size();
    std::size_t longest = 0;
    for (std::size_t i = 0; i < needles.size(); ++i) {
      if (needles[i].empty()) {
        result.found[i] = true;
        --remaining;
      } else {
        longest = std::max(longest, needles[i].size());
      }
    }
    if (remaining == 0) {
      result.ok = true;
      return result;
    }
    const std::size_t carryLimit = longest - 1;
    std::vector<char> buffer(kNeedleScanChunkSize + carryLimit);
    std::size_t carried = 0;
    for (;;) {
      in.read(buffer.data() + carried,
              static_cast<std::streamsize>(kNeedleScanChunkSize));
      const std::streamsize got = in.gcount();
      if (got < 0) return result;
      const std::size_t total = carried + static_cast<std::size_t>(got);
      const char* begin = buffer.data();
      const char* end = begin + total;
      for (std::size_t i = 0; i < needles.size() && remaining > 0; ++i) {
        if (result.found[i]) continue;
        const std::string& needle = needles[i];
        if (std::search(begin, end, needle.begin(), needle.end()) != end) {
          result.found[i] = true;
          --remaining;
        }
      }
      if (remaining == 0) {
        result.ok = true;
        return result;
      }
      if (in.bad()) return result;
      if (in.eof()) {
        result.ok = true;
        return result;
      }
      if (in.fail()) return result;
      if (got == 0) return result;
      carried = std::min(total, carryLimit);
      std::memmove(buffer.data(), end - carried, carried);
    }
  }

  NeedleScanResult scanFileForNeedles(const std::filesystem::path& path,
                                      const std::vector<std::string>& needles) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return NeedleScanResult{};
    return scanStreamForNeedles(in, needles);
  }

  // The test binary lives at <build>/src/bins/bdkd-tests/bdkd-tests and the
  // production daemon at <build>/src/bins/bdkd/bdkd.
  std::filesystem::path locateProductionDaemon(const std::filesystem::path& self) {
    std::error_code ec;
    const auto candidate = self.parent_path().parent_path() / "bdkd" / "bdkd";
    if (std::filesystem::is_regular_file(candidate, ec) && candidate != self) {
      return candidate;
    }
    return {};
  }

  // Fallback for build trees where the daemon target was not built: scan the
  // production static library that the daemon links. The fixture translation
  // unit is part of the test target only, so the fixture strings must be absent
  // from the library image as well.
  std::filesystem::path locateProductionLibrary(const std::filesystem::path& self) {
    std::error_code ec;
    auto root = self.parent_path();
    bool foundRoot = false;
    for (int i = 0; i < 6 && !root.empty(); ++i) {
      if (std::filesystem::exists(root / "CMakeCache.txt", ec)) {
        foundRoot = true;
        break;
      }
      root = root.parent_path();
    }
    if (!foundRoot) return {};
    for (auto it = std::filesystem::recursive_directory_iterator(
           root, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (it.depth() > 6) {
        it.disable_recursion_pending();
        continue;
      }
      if (it->is_regular_file(ec) && it->path().filename() == "libbdk_lib.a") {
        return it->path();
      }
    }
    return {};
  }

  bool endsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
  }

  // Locate the build's exported compilation database by walking up from the
  // working directory and from the running test executable.
  std::filesystem::path locateCompileCommands(const std::filesystem::path& self) {
    std::error_code ec;
    std::vector<std::filesystem::path> starts;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec) starts.push_back(cwd);
    starts.push_back(self.parent_path());
    for (const auto& start : starts) {
      std::filesystem::path dir = start;
      for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
        const std::filesystem::path candidate = dir / "compile_commands.json";
        if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
        const std::filesystem::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
      }
    }
    return {};
  }

  struct StateCompileEntry {
    bool hasBuildTests = false;
    std::string command;
  };

  // Collect every compilation-database entry for src/core/state.cpp whose
  // output/command belongs to the target identified by `objectMarker`.
  std::vector<StateCompileEntry> findStateCompileEntries(
      const nlohmann::json& database, const std::string& objectMarker) {
    std::vector<StateCompileEntry> entries;
    for (const auto& item : database) {
      if (!item.is_object()) continue;
      const std::string file = item.value("file", std::string{});
      if (!endsWith(file, "src/core/state.cpp")) continue;
      std::string command = item.value("command", std::string{});
      if (command.empty() && item.contains("arguments") && item.at("arguments").is_array()) {
        for (const auto& argument : item.at("arguments")) {
          if (!argument.is_string()) continue;
          if (!command.empty()) command += ' ';
          command += argument.get<std::string>();
        }
      }
      const std::string output = item.value("output", std::string{});
      if ((output + " " + command).find(objectMarker) == std::string::npos) continue;
      entries.push_back(StateCompileEntry{
        command.find("-DBUILD_TESTS") != std::string::npos, command});
    }
    return entries;
  }
}

// ---------------------------------------------------------------------------
// Bootstrap smoke: deploy and execute the native fixture in the test target.
// ---------------------------------------------------------------------------
TEST_CASE("Native fixture deploys and executes in the test target",
          "[integration][native-fixture-bootstrap]") {
  // The explicit installer is deliberately NOT called here. The environment
  // below must acquire the fixture solely through State's weak
  // bdk_static_capability_probe_install() hook, so a successful deployment
  // proves the hook is defined, non-null and actually invoked in this test
  // executable. (deployContract() registers reflection metadata itself.)
  void (*volatile weakHook)() = &bdk_static_capability_probe_install;
  REQUIRE(weakHook != nullptr);
  SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("nativeFixtureBootstrap");
  const Address probe = sdk.deployContract<StaticCapabilityProbe>();
  REQUIRE(probe != Address());
  CHECK(sdk.callViewFunction<uint256_t>(probe, &StaticCapabilityProbe::enrolled) == 0);
  sdk.callFunction(probe, &StaticCapabilityProbe::enroll);
  CHECK(sdk.callViewFunction<uint256_t>(probe, &StaticCapabilityProbe::enrolled) == 1);
  sdk.callFunction(probe, &StaticCapabilityProbe::enroll);
  CHECK(sdk.callViewFunction<uint256_t>(probe, &StaticCapabilityProbe::enrolled) == 2);
}

// ---------------------------------------------------------------------------
// Production isolation oracle: the fixture seam must not leak into production.
// ---------------------------------------------------------------------------
TEST_CASE("Production binaries do not acquire the native fixture",
          "[integration][native-fixture-bootstrap]") {
  std::error_code ec;
  const std::filesystem::path self = std::filesystem::canonical("/proc/self/exe", ec);
  REQUIRE_FALSE(ec);

  const std::vector<std::string> needles = {
    "StaticCapabilityProbe",
    "bdk_static_capability_probe_install",
    "installNativeContractFixture",
    "NativeContractFixture"
  };

  // Positive control: the same scanner and needle set must detect the fixture
  // in a known-positive artifact (this test executable, which links the fixture
  // translation unit). Without this control the absence checks below could pass
  // vacuously if the scanner or the needle encoding were wrong.
  {
    const NeedleScanResult control = scanFileForNeedles(self, needles);
    REQUIRE(control.ok);
    for (std::size_t i = 0; i < needles.size(); ++i) {
      CAPTURE(needles[i]);
      CHECK(control.found[i]);
    }
  }

  const std::filesystem::path daemon = locateProductionDaemon(self);
  const std::filesystem::path library = locateProductionLibrary(self);
  REQUIRE((!daemon.empty() || !library.empty()));

  const auto checkArtifact = [&needles](const std::filesystem::path& artifact) {
    CAPTURE(artifact.string());
    const NeedleScanResult scan = scanFileForNeedles(artifact, needles);
    REQUIRE(scan.ok);
    for (std::size_t i = 0; i < needles.size(); ++i) {
      CAPTURE(needles[i]);
      CHECK_FALSE(scan.found[i]);
    }
  };

  if (!daemon.empty()) checkArtifact(daemon);
  if (!library.empty()) checkArtifact(library);

  // Compilation-flag isolation: the production archive's State translation unit
  // must be compiled without BUILD_TESTS, while the test-only State object must
  // have it. The binary scan above cannot establish the build-target boundary,
  // so assert it on the build's exported compilation database (the required
  // profiles enable CMAKE_EXPORT_COMPILE_COMMANDS).
  std::filesystem::path compileCommands = locateCompileCommands(self);
  if (compileCommands.empty() && !daemon.empty()) {
    compileCommands = locateCompileCommands(daemon);
  }
  if (compileCommands.empty() && !library.empty()) {
    compileCommands = locateCompileCommands(library);
  }
  REQUIRE_FALSE(compileCommands.empty());
  CAPTURE(compileCommands.string());

  bool parsed = false;
  nlohmann::json database;
  try {
    std::ifstream in(compileCommands);
    if (in.good()) {
      in >> database;
      parsed = true;
    }
  } catch (const std::exception&) {
    parsed = false;
  }
  REQUIRE(parsed);
  REQUIRE(database.is_array());

  const std::vector<StateCompileEntry> testState =
    findStateCompileEntries(database, "bdk_test_native_state");
  const std::vector<StateCompileEntry> productionState =
    findStateCompileEntries(database, "bdk_lib.dir");
  REQUIRE_FALSE(testState.empty());
  REQUIRE_FALSE(productionState.empty());
  for (const auto& entry : testState) {
    CAPTURE(entry.command);
    CHECK(entry.hasBuildTests);
  }
  for (const auto& entry : productionState) {
    CAPTURE(entry.command);
    CHECK_FALSE(entry.hasBuildTests);
  }
}
