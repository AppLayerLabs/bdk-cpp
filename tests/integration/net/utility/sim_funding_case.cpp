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
const uint256_t fundingFee = 21'000 * FeeProfile::price;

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

void verifyFunding(uint64_t packetSize, uint64_t workers, const uint256_t& initialBalance) {
  TempDir temp;
  const PrivKey ownerKey(Hash(uint256_t(7)));
  const auto owner = Secp256k1::toAddress(Secp256k1::toUPub(ownerKey));
  utility_test::SimulatorRpcStub upstream(fixtureChain, owner);
  const std::vector endpoints(workers, upstream.endpoint());
  NetworkSimulator simulator(ownerKey, fixtureChain, packetSize, 1, initialBalance, 1, workers, endpoints);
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
  for (const auto& address : expected) CHECK(upstream.balance(address) == initialBalance);
  CHECK(upstream.balance(owner.hex(true).get()) ==
        std::numeric_limits<uint256_t>::max() - count * (initialBalance + fundingFee));
}

} // namespace

TEST_CASE("Simulator confirms funding for every generated recipient", "[sim-funding-coverage]") {
  const uint256_t initialBalance = 1'000'000'000'000'000'000ULL;
  SECTION("one account") { verifyFunding(1, 1, initialBalance); }
  SECTION("two accounts") { verifyFunding(2, 1, initialBalance); }
  SECTION("three accounts") { verifyFunding(3, 1, initialBalance); }
  SECTION("one account across each of two workers") { verifyFunding(1, 2, initialBalance); }
  SECTION("two accounts across each of two workers") { verifyFunding(2, 2, initialBalance); }
  SECTION("multi-hop forwarding leaves the requested one wei at every account") { verifyFunding(3, 3, 1); }
}

TEST_CASE("Simulator rejects a funding budget exceeding uint256 including fees", "[sim-funding-coverage]") {
  const auto initialBalance = std::numeric_limits<uint256_t>::max() / 2 - fundingFee + 1;
  CHECK_THROWS_AS(NetworkSimulator::validateDimensions(2, 1, 1, initialBalance), std::overflow_error);
}

TEST_CASE("Simulator funding requires RPC hashes that identify the signed transaction", "[sim-funding-coverage]") {
  using Reply = utility_test::SimulatorRpcStub::Reply;
  const PrivKey ownerKey(Hash(uint256_t(7)));
  utility_test::SimulatorRpcStub upstream(fixtureChain, Secp256k1::toAddress(Secp256k1::toUPub(ownerKey)));
  NetworkSimulator simulator(ownerKey, fixtureChain, 1, 1, 1, 1, 1, {upstream.endpoint()});
  bool submittedHashMatches = true;
  SECTION("submission hash differs") {
    upstream.setReply(Reply::wrongSubmissionHash);
    submittedHashMatches = false;
  }
  SECTION("successful receipt hash differs") { upstream.setReply(Reply::wrongReceiptHash); }
  SECTION("successful receipt omits the hash") { upstream.setReply(Reply::missingReceiptHash); }
  REQUIRE_THROWS_AS(simulator.setup(), std::runtime_error);
  CHECK(upstream.submissions().size() == 1);
  CHECK(upstream.confirmations().size() == (submittedHashMatches ? 1 : 0));
  CHECK_THROWS_AS(simulator.run(), std::logic_error);
}
