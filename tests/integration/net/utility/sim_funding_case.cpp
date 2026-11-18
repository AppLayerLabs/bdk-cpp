#include "bins/network-sim/src/networksimulator.h"
#include "libs/catch2/catch_amalgamated.hpp"
#include "sim_rpc_stub.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

namespace {

constexpr uint64_t fixtureChain = 42;

class TempDir {
public:
  TempDir() {
    auto name = (std::filesystem::temp_directory_path() / "bdk-sim-funding-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) throw std::runtime_error("Cannot create funding fixture directory");
    path = name;
  }

  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

void verifyFunding(uint64_t packetSize, uint64_t workers) {
  TempDir temp;
  const PrivKey ownerKey(Hash(uint256_t(7)));
  utility_test::SimulatorRpcStub upstream(fixtureChain, Secp256k1::toAddress(Secp256k1::toUPub(ownerKey)));
  const std::vector endpoints(workers, upstream.endpoint());
  NetworkSimulator simulator(ownerKey, fixtureChain, packetSize, 1, uint256_t(1'000'000'000'000'000'000),
                             1, workers, endpoints);
  const auto exportPath = temp.path / "generated.keys";
  simulator.setup(exportPath);

  std::ifstream keys(exportPath);
  REQUIRE(keys.is_open());
  std::set<std::string> expected;
  for (std::string line; std::getline(keys, line);) {
    const PrivKey key(Hex::toBytes(line));
    expected.insert(Secp256k1::toAddress(Secp256k1::toUPub(key)).hex(true).get());
  }
  const auto count = packetSize * workers;
  REQUIRE(expected.size() == count);
  const auto submissions = upstream.submissions();
  const auto receipts = upstream.confirmations();
  CHECK(submissions.size() == count);
  CHECK(receipts.size() == count);

  std::set<std::string> recipients;
  std::map<std::string, uint64_t> nextNonce;
  std::vector<Hash> submittedHashes;
  for (const auto& tx : submissions) {
    recipients.insert(tx.recipient.hex(true).get());
    CHECK(tx.senderFunded);
    CHECK(tx.feeAdmitted);
    CHECK(tx.nonce == nextNonce[tx.sender.hex(true).get()]++);
    submittedHashes.push_back(tx.hash);
  }
  CHECK(recipients == expected);
  CHECK(receipts == submittedHashes);
}

} // namespace

TEST_CASE("Simulator confirms funding for every generated recipient", "[sim-funding-coverage]") {
  SECTION("one account") { verifyFunding(1, 1); }
  SECTION("two accounts") { verifyFunding(2, 1); }
  SECTION("three accounts") { verifyFunding(3, 1); }
  SECTION("one account across each of two workers") { verifyFunding(1, 2); }
  SECTION("two accounts across each of two workers") { verifyFunding(2, 2); }
}
