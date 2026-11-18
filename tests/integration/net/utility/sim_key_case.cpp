#include "bins/network-sim/src/networksimulator.h"
#include "libs/catch2/catch_amalgamated.hpp"
#include "sim_rpc_stub.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

class SimFixture {
public:
  SimFixture() {
    auto name = (fs::temp_directory_path() / "bdk-sim-key-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) throw std::runtime_error("Cannot create simulator fixture directory");
    directory = name;
    std::ofstream(directory / "owner.key") << dummyKey << '\n';
  }

  ~SimFixture() {
    std::error_code ignored;
    fs::remove_all(directory, ignored);
  }

  const std::string dummyKey = PrivKey(Hash(uint256_t(7))).hex(true).get();
  fs::path directory;
};

struct ChildResult {
  int status;
  std::string console;
};

ChildResult runSimulator(const fs::path& directory, const std::string& input) {
  const auto executable = fs::read_symlink("/proc/self/exe").parent_path() / "src/bins/network-sim/network-sim";
  const auto stdinPath = directory / "stdin.txt";
  const auto outputPath = directory / "console.txt";
  std::ofstream(stdinPath) << input;

  posix_spawn_file_actions_t files;
  REQUIRE(posix_spawn_file_actions_init(&files) == 0);
  REQUIRE(posix_spawn_file_actions_addchdir_np(&files, directory.c_str()) == 0);
  REQUIRE(posix_spawn_file_actions_addopen(&files, STDIN_FILENO, stdinPath.c_str(), O_RDONLY, 0) == 0);
  REQUIRE(posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, outputPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0);
  REQUIRE(posix_spawn_file_actions_adddup2(&files, STDOUT_FILENO, STDERR_FILENO) == 0);
  auto path = executable.string();
  char* args[]{path.data(), nullptr};
  pid_t child{};
  const auto spawned = posix_spawn(&child, path.c_str(), &files, nullptr, args, environ);
  posix_spawn_file_actions_destroy(&files);
  REQUIRE(spawned == 0);

  int status{};
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto waited = waitpid(child, &status, WNOHANG);
    if (waited == child) {
      REQUIRE(WIFEXITED(status));
      std::ifstream console(outputPath);
      return {WEXITSTATUS(status), std::string(std::istreambuf_iterator<char>(console), std::istreambuf_iterator<char>())};
    }
    REQUIRE((waited == 0 || errno == EINTR));
    std::this_thread::sleep_for(10ms);
  }
  kill(child, SIGKILL);
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  FAIL("Simulator did not exit at the local setup boundary");
  return {};
}

std::string setupInput(unsigned short port, const std::string& exportPath, const std::string& packetSize = "1",
                       const std::string& packetCount = "1", const std::string& workers = "1") {
  return "owner.key\n42\n" + packetSize + "\n" + packetCount + "\n1\n1\n" + workers +
    "\n127.0.0.1:" + std::to_string(port) + "\n" + exportPath + "\n";
}

} // namespace

TEST_CASE("Simulator requires an explicit owner key file", "[sim-key-handling]") {
  SimFixture fixture;
  const auto result = runSimulator(fixture.directory, "\n");
  CHECK(result.status == 1);
  CHECK(result.console.find("An owner key file is required") != std::string::npos);
  CHECK(result.console.find("Setting up the network simulator") == std::string::npos);
  CHECK_FALSE(fs::exists(fixture.directory / "privkeys.txt"));
}

TEST_CASE("Simulator rejects invalid CLI dimensions before exporting keys or connecting", "[sim-dimensions-cli]") {
  SimFixture fixture;
  net::io_context io;
  tcp::acceptor upstream(io, {net::ip::address_v4::loopback(), 0});
  upstream.non_blocking(true);
  const auto port = upstream.local_endpoint().port();
  const std::string exportPath = "invalid.keys";
  const std::vector<std::string> invalidInputs{
    setupInput(port, exportPath, "0"),
    setupInput(port, exportPath, "1", "0"),
    setupInput(port, exportPath, "1", "1", "0"),
    setupInput(port, exportPath, "100001"),
    setupInput(port, exportPath, "2", "18446744073709551615"),
    setupInput(port, exportPath, "1", "18446744073709551616"),
    setupInput(port, exportPath, "2", "1", "18446744073709551615"),
    "owner.key\n42\n1\n1\n1\n1\n1\n"
  };
  for (const auto& input : invalidInputs) {
    const auto result = runSimulator(fixture.directory, input);
    CHECK(result.status == 1);
    CHECK(result.console.find("Setting up the network simulator") == std::string::npos);
    CHECK_FALSE(fs::exists(fixture.directory / exportPath));
    tcp::socket incoming(io);
    boost::system::error_code error;
    upstream.accept(incoming, error);
    CHECK((error == net::error::would_block || error == net::error::try_again));
  }

  const PrivKey ownerKey(Hash(uint256_t(7)));
  utility_test::SimulatorRpcStub healthy(42, Secp256k1::toAddress(Secp256k1::toUPub(ownerKey)));
  const auto tiny = runSimulator(fixture.directory, setupInput(healthy.endpoint().second, ""));
  CHECK(tiny.status == 0);
  CHECK(tiny.console.find("Setup complete!") != std::string::npos);
  CHECK(healthy.submissions().size() == 1);
  CHECK(healthy.confirmations().size() == 1);
}

TEST_CASE("Simulator rejects malformed owner key files without echoing content", "[sim-key-handling]") {
  SimFixture fixture;
  std::ofstream(fixture.directory / "owner.key") << fixture.dummyKey << '\n' << "unexpected second line\n";
  const auto result = runSimulator(fixture.directory, "owner.key\n");
  CHECK(result.status == 1);
  CHECK(result.console.find("Invalid owner key file") != std::string::npos);
  CHECK(result.console.find(fixture.dummyKey) == std::string::npos);
  CHECK(result.console.find("unexpected second line") == std::string::npos);
}

TEST_CASE("Simulator exports generated keys only to an explicit new owner-only file", "[sim-key-handling]") {
  SimFixture fixture;
  net::io_context io;
  tcp::socket reserved(io, tcp::v4());
  reserved.bind({net::ip::address_v4::loopback(), 0});
  const auto port = reserved.local_endpoint().port();
  const auto result = runSimulator(fixture.directory, setupInput(port, "generated.keys"));
  CHECK(result.status == 1);
  CHECK(result.console.find("Starting the BDK Network Simulator") != std::string::npos);
  CHECK(result.console.find(fixture.dummyKey) == std::string::npos);

  const auto path = fixture.directory / "generated.keys";
  struct stat details{};
  REQUIRE(stat(path.c_str(), &details) == 0);
  CHECK((details.st_mode & 0777) == 0600);
  std::ifstream keyFile(path);
  std::string line;
  REQUIRE(static_cast<bool>(std::getline(keyFile, line)));
  CHECK(line.size() == 64);
  CHECK(Hex::isValid(line));
  const bool generated = line != fixture.dummyKey.substr(2);
  CHECK(generated);
  const auto firstKey = line;
  CHECK(result.console.find(firstKey) == std::string::npos);
  CHECK_FALSE(static_cast<bool>(std::getline(keyFile, line)));
  CHECK_FALSE(fs::exists(fixture.directory / "privkeys.txt"));

  tcp::acceptor upstream(io, {net::ip::address_v4::loopback(), 0});
  upstream.non_blocking(true);
  const auto upstreamPort = upstream.local_endpoint().port();
  const auto checkNoUpstreamConnection = [&] {
    tcp::socket incoming(io);
    boost::system::error_code error;
    upstream.accept(incoming, error);
    CHECK((error == net::error::would_block || error == net::error::try_again));
  };

  const auto existing = runSimulator(fixture.directory, setupInput(upstreamPort, "generated.keys"));
  CHECK(existing.status == 1);
  CHECK(existing.console.find("Cannot publish generated keys") != std::string::npos);
  std::ifstream retained(path);
  CHECK(static_cast<bool>(std::getline(retained, line)));
  const bool unchanged = line == firstKey;
  CHECK(unchanged);
  CHECK_FALSE(static_cast<bool>(std::getline(retained, line)));
  checkNoUpstreamConnection();

  const auto missingParent = runSimulator(fixture.directory, setupInput(upstreamPort, "missing/key"));
  CHECK(missingParent.status == 1);
  CHECK(missingParent.console.find("Cannot create generated-key output") != std::string::npos);
  CHECK_FALSE(fs::exists(fixture.directory / "missing"));
  checkNoUpstreamConnection();
  const auto skipped = runSimulator(fixture.directory, setupInput(port, ""));
  CHECK(skipped.status == 1);
  CHECK(skipped.console.find(fixture.dummyKey) == std::string::npos);
  CHECK_FALSE(fs::exists(fixture.directory / "privkeys.txt"));
}

TEST_CASE("Simulator prevents worker start when funding receipts fail", "[sim-funding-guard]") {
  const PrivKey ownerKey(Hash(uint256_t(7)));
  utility_test::SimulatorRpcStub upstream(42, Secp256k1::toAddress(Secp256k1::toUPub(ownerKey)));
  NetworkSimulator simulator(ownerKey, 42, 1, 1, uint256_t(1'000'000'000'000'000'000),
                             1, 1, {upstream.endpoint()});
  CHECK_THROWS_AS(simulator.run(), std::logic_error);
  CHECK(upstream.submissions().empty());
  upstream.rejectReceipts();
  CHECK_THROWS_AS(simulator.setup(), std::runtime_error);
  REQUIRE(upstream.submissions().size() == 1);
  CHECK(upstream.confirmations().empty());
  CHECK_THROWS_AS(simulator.run(), std::logic_error);
  CHECK_THROWS_AS(simulator.setup(), std::logic_error);
  CHECK(upstream.submissions().size() == 1);
}

TEST_CASE("Simulator worker packets use the configured chain and fixed fee cap", "[sim-funding-guard]") {
  std::vector<SimulatorAccount> accounts{SimulatorAccount(PrivKey(Hash(uint256_t(7))))};
  const auto recipient = Secp256k1::toAddress(Secp256k1::toUPub(PrivKey(Hash(uint256_t(8)))));
  const auto packet = SimulatorWorker::createTransactions(accounts, 1, 42, recipient);
  REQUIRE(packet.size() == 1);
  const auto raw = json::parse(packet.front()).at("params").at(0).get<std::string>();
  const TxBlock tx(Hex::toBytes(raw), 42);
  CHECK(tx.getTo() == recipient);
  CHECK(tx.getNonce() == 0);
  CHECK(FeeProfile::checkAdmission(tx).has_value());
}
