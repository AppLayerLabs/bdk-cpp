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

#include <algorithm>
#include <cstring>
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
  registerContractFunctions();
}

StaticCapabilityProbe::StaticCapabilityProbe(const Address& self, const DB& db)
  : DynamicContract(self, db) {
  enrolled_ = UintConv::bytesToUint256(db.get(std::string("enrolled_"), getDBPrefix()));
  enrolled_.commit();
  enrolled_.enableRegister();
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
                      std::vector<std::string>{}));
  });
}

uint256_t StaticCapabilityProbe::enrolled() const { return enrolled_.get(); }

void StaticCapabilityProbe::enroll() { enrolled_ += uint256_t(1); }

DBBatch StaticCapabilityProbe::dump() const {
  DBBatch batch = BaseContract::dump();
  batch.push_back(StrConv::stringToBytes("enrolled_"),
                  UintConv::uint256ToBytes(enrolled_.get()), getDBPrefix());
  return batch;
}

void StaticCapabilityProbe::registerContractFunctions() {
  registerMemberFunctions(
    std::make_tuple("enroll", &StaticCapabilityProbe::enroll, FunctionTypes::NonPayable, this),
    std::make_tuple("enrolled", &StaticCapabilityProbe::enrolled, FunctionTypes::View, this));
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
}

// ---------------------------------------------------------------------------
// Bootstrap smoke: deploy and execute the native fixture in the test target.
// ---------------------------------------------------------------------------
TEST_CASE("Native fixture deploys and executes in the test target",
          "[integration][native-fixture-bootstrap]") {
  // Explicit install also exercises the seam directly; the State weak hook
  // performs the same idempotent install when the environment is constructed.
  installStaticCapabilityProbeFixture();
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
  const std::filesystem::path daemon = locateProductionDaemon(self);
  const std::filesystem::path library = locateProductionLibrary(self);
  REQUIRE((!daemon.empty() || !library.empty()));

  const std::vector<std::string> needles = {
    "StaticCapabilityProbe",
    "bdk_static_capability_probe_install",
    "installNativeContractFixture",
    "NativeContractFixture"
  };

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
}
