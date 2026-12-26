// SPDX-License-Identifier: MIT
//
// scripts/AIO-setup.sh starts a local testnet of 12 nodes
// that works, and the README shows its real ports and keys and how to create own keys.
//
// The tests with real nodes run in a sandbox (bwrap) with its own network, processes
// and /tmp. So they cannot meet other programs, ports or tmux sessions of the machine.

#include "entry-binary-fixture.h"

#include "../sdktestsuite.hpp"

#include "src/libs/base64.hpp"

#include <iomanip>
#include <set>
#include <sstream>

namespace LocalTestnetScript {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

const std::vector<std::string> nodeNames = {
  "local_testnet_discovery",
  "local_testnet_validator1", "local_testnet_validator2", "local_testnet_validator3",
  "local_testnet_validator4", "local_testnet_validator5",
  "local_testnet_normal1", "local_testnet_normal2", "local_testnet_normal3",
  "local_testnet_normal4", "local_testnet_normal5", "local_testnet_normal6"
};

fs::path source() { return fs::path(__FILE__).parent_path().parent_path().parent_path(); }

std::string readText(const fs::path& file) {
  CAPTURE(file);
  std::ifstream stream(file);
  REQUIRE(stream.good());
  return {std::istreambuf_iterator<char>(stream), {}};
}

void writeText(const fs::path& file, const std::string& text) {
  std::ofstream stream(file);
  stream << text;
  stream.close();
  REQUIRE(stream.good());
}

fs::path testBinaryFolder() { return fs::read_symlink("/proc/self/exe").parent_path(); }

// A copy of the parts of the project that the script needs, with the programs of this build.
void createProject(const fs::path& project) {
  const auto build = testBinaryFolder().parent_path().parent_path().parent_path();
  REQUIRE(fs::create_directories(project / "build_local_testnet"));
  fs::copy(source() / "scripts", project / "scripts");
  fs::copy(source() / "nodeopts", project / "nodeopts");
  fs::create_symlink(build / "src", project / "build_local_testnet/src");
  writeText(project / "build_local_testnet/CMakeCache.txt",
    "CMAKE_BUILD_TYPE:STRING=\nCOMETBFT_EXEC:FILEPATH=" + (testBinaryFolder() / "cometbft-bdk").string() + "\n");
}

entry_test::ChildResult runInSandbox(const fs::path& root, std::vector<std::string> command,
                                     std::chrono::milliseconds timeout) {
  std::vector<std::string> arguments = {
    "--unshare-net", "--unshare-pid", "--new-session", "--die-with-parent", "--ro-bind", "/", "/",
    "--dev", "/dev", "--proc", "/proc", "--bind", root.string(), "/tmp",
    "--tmpfs", "/run", "--tmpfs", "/var", "--chdir", "/tmp/project",
    "--setenv", "HOME", "/tmp", "--setenv", "TMPDIR", "/tmp", "--setenv", "SHELL", "/bin/sh",
    "--unsetenv", "TMUX", "--unsetenv", "TMUX_TMPDIR", "--"
  };
  arguments.insert(arguments.end(), command.begin(), command.end());
  return entry_test::runProcess("/usr/bin/bwrap", root, arguments, timeout);
}

// The functions that the controllers of both tests with real nodes use.
constexpr const char* controllerHead = R"PYTHON(
import json, os, subprocess, sys, time, urllib.request

def rpc(port, method, *params):
  request = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode()
  with urllib.request.urlopen(f"http://127.0.0.1:{port}", request, timeout=5) as answer:
    return json.load(answer)["result"]

def comet(port, method):
  with urllib.request.urlopen(f"http://127.0.0.1:{port}/{method}", timeout=5) as answer:
    return json.load(answer)["result"]

def wait(what, condition, seconds=60):
  deadline = time.monotonic() + seconds
  while True:
    try:
      if condition(): return
    except (OSError, KeyError, TypeError): pass
    if time.monotonic() > deadline: raise SystemExit("Timeout: " + what)
    time.sleep(0.2)

def height(port): return int(rpc(port, "eth_blockNumber"), 16)
)PYTHON";

} // namespace LocalTestnetScript

// The files that the script writes, for all nodes. No node is started.
TEST_CASE("Every node of the local testnet gets its own ports and keys",
          "[regression][testnet-options]") {
  using namespace LocalTestnetScript;
  const entry_test::TemporaryRoot root;
  const auto testnet = root.path / "local_testnet";
  REQUIRE(fs::create_directory(testnet));
  fs::copy_file(testBinaryFolder() / "cometbft-bdk", testnet / "cometbft-bdk");

  // An options file of the user. Its other values must reach every node.
  json base = json::parse(readText(source() / "nodeopts/defaults.json"));
  base["chainID"] = 4242;
  base["cometBFT"]["config.toml"]["consensus"]["timeout_commit"] = "2s";
  base["cometBFT"]["config.toml"]["p2p"]["pex"] = true;
  writeText(root.path / "options.json", base.dump());

  const auto result = entry_test::runProcess("/usr/bin/python3", root.path,
    {(source() / "scripts/local-testnet-options.py").string(), "options.json", "local_testnet"}, 20s);
  INFO(result.output);
  REQUIRE(result.exitCode == 0);

  const std::string readme = readText(source() / "README.md");
  std::set<std::string> ports, nodeKeys, validatorKeys;
  json genesis;
  std::string discoveryPeer;
  for (const auto& name : nodeNames) {
    CAPTURE(name);
    const bool discovery = name == nodeNames.front();
    const bool validator = name.starts_with("local_testnet_validator");
    const std::string rootPath = discovery ? "discoveryNode" : "blockchain";
    const json options = json::parse(readText(testnet / name / rootPath / "options.json"));
    CHECK(options["rootPath"] == rootPath);
    CHECK(options["chainID"] == 4242);
    CHECK(options["chainOwner"] == base["chainOwner"]);
    const json& comet = options["cometBFT"];
    const json& config = comet["config.toml"];
    CHECK(config["consensus"]["timeout_commit"] == "2s");
    CHECK(config["p2p"]["pex"] == true);

    // The node itself accepts the file.
    REQUIRE_NOTHROW(Options::fromFile((testnet / name / rootPath).string()));

    // Different ports, and only this machine can reach P2P and the CometBFT RPC.
    const std::string local = "tcp://127.0.0.1:";
    const std::string p2p = config["p2p"]["laddr"], cometRpc = config["rpc"]["laddr"];
    REQUIRE(p2p.starts_with(local));
    REQUIRE(cometRpc.starts_with(local));
    const std::string http = std::to_string(options["httpPort"].get<int>());
    for (const auto& port : {p2p.substr(local.size()), cometRpc.substr(local.size()), http}) {
      INFO("port " << port);
      CHECK(ports.insert(port).second);
    }

    // The same genesis file everywhere, a different node key everywhere.
    if (genesis.is_null()) genesis = comet["genesis.json"];
    CHECK(comet["genesis.json"] == genesis);
    CHECK(nodeKeys.insert(comet["node_key.json"]["priv_key"]["value"]).second);
    CHECK(comet["node_key.json"] != base["cometBFT"]["node_key.json"]);

    // Everybody knows the five validators and the discovery node.
    const std::string peers = config["p2p"]["persistent_peers"], seeds = config["p2p"]["seeds"];
    CHECK(std::ranges::count(peers, '@') == (validator ? 4 : 5));
    CHECK(peers.find("@127.0.0.1:" + p2p.substr(local.size())) == std::string::npos);
    CHECK(seeds.empty() == discovery);
    if (!discovery) {
      if (discoveryPeer.empty()) discoveryPeer = seeds;
      CHECK(seeds == discoveryPeer);
      CHECK(seeds.ends_with("@127.0.0.1:8080"));
    }

    // Each validator has its own key, which is in the genesis file. The others have none.
    std::string readmeKey = "XXXX";
    CHECK(comet.contains("priv_validator_key.json") == validator);
    if (validator) {
      const json& key = comet["priv_validator_key.json"];
      const PrivKey privateKey(base64::decode_into<Bytes>(key["priv_key"]["value"].get<std::string>()));
      const PubKey publicKey = Secp256k1::toPub(privateKey);
      const Bytes publicBytes(publicKey.cbegin(), publicKey.cend());
      CHECK(key["pub_key"]["value"] == base64::encode_into<std::string>(publicBytes.begin(), publicBytes.end()));
      std::string address = Hex::fromBytes(Comet::getCometAddressFromPubKey(publicBytes)).get();
      std::ranges::transform(address, address.begin(), [](unsigned char c) { return char(std::toupper(c)); });
      CHECK(key["address"] == address);
      const json& entry = genesis["validators"].at(validatorKeys.size());
      CHECK(entry["address"] == key["address"]);
      CHECK(entry["pub_key"] == key["pub_key"]);
      CHECK(validatorKeys.insert(key["priv_key"]["value"]).second);
      readmeKey = "0x" + Hex::fromBytes(privateKey).get();
    }

    // The table in the README shows the same values.
    std::ostringstream row;
    row << std::left << "| " << std::setw(24) << name << " | " << std::setw(9)
        << (discovery ? "Discovery" : validator ? "Validator" : "Normal") << " | "
        << std::setw(8) << p2p.substr(local.size()) << " | " << std::setw(17) << cometRpc.substr(local.size())
        << " | " << std::setw(9) << http << " | " << std::setw(66) << readmeKey << " |\n";
    INFO("README row expected: " << row.str());
    CHECK(readme.find(row.str()) != std::string::npos);
  }
  CHECK(ports.size() == 36);
  CHECK(genesis["validators"].size() == 5);

  // Only the validator list of the genesis file changed.
  json expected = base["cometBFT"]["genesis.json"];
  expected["validators"] = genesis["validators"];
  CHECK(genesis == expected);
}

// The build part of the script, with programs that only write down how they are called.
TEST_CASE("The local testnet script stops at the first error",
          "[regression][testnet-script]") {
  using namespace LocalTestnetScript;
  const entry_test::TemporaryRoot root;
  const auto project = root.path / "project";
  REQUIRE(fs::create_directories(project / "stubs"));
  fs::copy(source() / "scripts", project / "scripts");
  for (const std::string tool : {"cmake", "make", "tmux"}) {
    const auto stub = project / "stubs" / tool;
    writeText(stub, "#!/bin/sh\necho \"" + tool + " $*\" >> /tmp/project/calls\n[ \"$FAILING\" != " + tool + " ]\n");
    fs::permissions(stub, fs::perms::owner_all);
  }
  const auto run = [&](const std::string& failing, const std::string& arguments) {
    fs::remove(project / "calls");
    return runInSandbox(root.path, {"/bin/sh", "-c",
      "FAILING=" + failing + " PATH=/tmp/project/stubs:$PATH ./scripts/AIO-setup.sh " + arguments}, 20s);
  };
  const auto calls = [&] { return fs::exists(project / "calls") ? readText(project / "calls") : std::string(); };

  // Only the build. No tmux session and no running testnet is touched.
  fs::create_directories(project / "local_testnet/keep");
  auto result = run("none", "--no-deploy --clean --debug=ON --cores=3");
  INFO(result.output);
  CHECK(result.exitCode == 0);
  CHECK(calls() == "cmake -DDEBUG=ON -DBUILD_TESTS=OFF ..\nmake -j3\n");
  CHECK(fs::exists(project / "local_testnet/keep"));

  // The names of the settings exist in CMake.
  const std::string cmake = readText(source() / "CMakeLists.txt");
  CHECK(cmake.find("set(DEBUG ") != std::string::npos);
  CHECK(cmake.find("set(BUILD_TESTS ") != std::string::npos);
  CHECK(cmake.find("set(BUILD_DISCOVERY ON ") != std::string::npos);

  // A failed build is an error, and nothing is deployed.
  result = run("cmake", "--cores=1");
  CHECK(result.exitCode != 0);
  CHECK(calls() == "cmake -DDEBUG=OFF -DBUILD_TESTS=OFF ..\n");
  result = run("make", "--cores=1");
  CHECK(result.exitCode != 0);
  CHECK(calls() == "cmake -DDEBUG=OFF -DBUILD_TESTS=OFF ..\nmake -j1\n");
  CHECK(fs::exists(project / "local_testnet/keep"));

  // A wrong option is not ignored.
  result = run("none", "--only-deply");
  CHECK(result.exitCode != 0);
  CHECK(result.output.find("Unknown option: --only-deply") != std::string::npos);
  CHECK(calls().empty());
}

// The real thing: 12 nodes, started by the script.
TEST_CASE("The local testnet script starts 12 nodes that build one chain",
          "[.][testnet-run]") {
  using namespace LocalTestnetScript;
  const entry_test::TemporaryRoot root;
  createProject(root.path / "project");

  // The chain owner of the default options, with the key from the README.
  const std::string readme = readText(source() / "README.md");
  const std::string label = "* Chain Owner Private Key: **0x";
  REQUIRE(readme.find(label) != std::string::npos);
  const PrivKey owner(Hex::toBytes(readme.substr(readme.find(label) + label.size(), 64)));
  const Address receiver(Hex::toBytes("0x00000000000000000000000000000000000000a3"));
  const TxBlock transfer(receiver, Secp256k1::toAddress(Secp256k1::toUPub(owner)), {}, 808080, uint256_t(0),
    uint256_t(12345), uint256_t(1'000'000'000), uint256_t(2'500'000'000), uint256_t(21'000), owner);

  writeText(root.path / "controller.py", std::string(controllerHead) + R"PYTHON(
transaction = sys.argv[1]
deployer = sys.argv[2]
http = [9999] + list(range(8090, 8101))
script = "./scripts/AIO-setup.sh"

def processes(name): return int(subprocess.run(["pgrep", "-c", name], stdout=subprocess.PIPE, text=True).stdout)
def sessions(): return subprocess.check_output(["tmux", "list-sessions", "-F", "#{session_name}"], text=True).split()

# A session of the user, which the script must not touch.
subprocess.check_call(["tmux", "new-session", "-d", "-s", "mine", "exec sleep 1000"])

subprocess.check_call([script, "--only-deploy"])
assert len(sessions()) == 13 and "mine" in sessions(), sessions()
assert processes("bdkd") == 12, processes("bdkd")
assert processes("cometbft-bdk") == 12, processes("cometbft-bdk")

# All five validators take part, and every node knows them.
for port in range(8120, 8132):
  validators = comet(port, "validators")["validators"]
  assert len(validators) == 5 and {v["voting_power"] for v in validators} == {"10"}, validators

# The last normal node gets a transaction. Another node proposes the block, so CometBFT passed it on.
assert rpc(8100, "eth_getBalance", "0x00000000000000000000000000000000000000a3", "latest") == "0x0"
tx_hash = rpc(8100, "eth_sendRawTransaction", transaction)
for port in http:
  wait(f"transaction on {port}", lambda: rpc(port, "eth_getTransactionReceipt", tx_hash)["status"] == "0x1")
  assert rpc(port, "eth_getBalance", "0x00000000000000000000000000000000000000a3", "latest") == hex(12345)

# Every node has the same blocks, also after the first 10. Different validators proposed them.
wait("block 16 on every node", lambda: min(height(port) for port in http) >= 16)
for number in range(1, 17):
  hashes = {rpc(port, "eth_getBlockByNumber", hex(number), False)["hash"] for port in http}
  assert len(hashes) == 1, (number, hashes)
proposers = {comet(8131, f"block?height={number}")["block"]["header"]["proposer_address"] for number in range(1, 17)}
assert len(proposers) == 5, proposers

# Stop: every process ends, and the session of the user stays.
subprocess.check_call([script, "--stop"])
assert sessions() == ["mine"], sessions()
wait("the end of every process", lambda: processes("bdkd") + processes("cometbft-bdk") == 0, 10)

# Start it again through the network deployer, and then once more while it runs.
for start in range(2):
  subprocess.check_call([deployer])
  assert processes("bdkd") == 12, processes("bdkd")
  assert min(height(port) for port in http) >= 1
  assert rpc(8100, "eth_getTransactionReceipt", tx_hash) is None

# A node that cannot start is an error. The port of normal node 3 is taken.
subprocess.check_call([script, "--stop"])
import socket
taken = socket.create_server(("0.0.0.0", 8097))
failed = subprocess.run(["timeout", "200", script, "--only-deploy"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
assert failed.returncode == 1 and "Success" not in failed.stdout, failed
assert "local_testnet_normal3 has no block" in failed.stderr and failed.stderr.count("has no block") == 1, failed.stderr
subprocess.check_call([script, "--stop"])
print("The local testnet works")
)PYTHON");

  const auto result = runInSandbox(root.path, {"/usr/bin/python3", "/tmp/controller.py",
    "0x" + Hex::fromBytes(transfer.rlpSerialize()).get(), entry_test::entryExecutable("networkdeployer").string()}, 280s);
  INFO(result.output);
  REQUIRE(result.exitCode == 0);
  CHECK(result.output.find("The local testnet works") != std::string::npos);
}

// The steps of the README for own keys, with a real node.
TEST_CASE("A node runs with a validator key created like the README says",
          "[.][own-keys]") {
  using namespace LocalTestnetScript;
  const entry_test::TemporaryRoot root;
  createProject(root.path / "project");

  const std::string readme = readText(source() / "README.md");
  const std::string fence = "```bash\n";
  const auto begin = readme.find(fence, readme.find("\n## Your own keys\n"));
  REQUIRE(begin != std::string::npos);
  const auto end = readme.find("```", begin + fence.size());
  writeText(root.path / "commands.sh", readme.substr(begin + fence.size(), end - begin - fence.size()));

  writeText(root.path / "controller.py", std::string(controllerHead) + R"PYTHON(
output = subprocess.check_output(["bash", "-e", "/tmp/commands.sh"], text=True)
values = dict(line.split(" value: ") for line in output.splitlines())
assert set(values) == {"priv_key", "pub_key"}, output

options = json.load(open("nodeopts/defaults.json"))
files = options["cometBFT"]
default = files["priv_validator_key.json"]
public = {"type": default["pub_key"]["type"], "value": values["pub_key"]}
assert public != default["pub_key"]
files["priv_validator_key.json"] = {"pub_key": public, "priv_key": {"type": default["priv_key"]["type"], "value": values["priv_key"]}}
files["genesis.json"]["validators"] = [{"pub_key": public, "power": "10", "name": "mine"}]
del files["node_key.json"]
os.makedirs("node/blockchain")
json.dump(options, open("node/blockchain/options.json", "w"))
os.symlink(sys.argv[2], "node/cometbft-bdk")

node = subprocess.Popen([sys.argv[1]], cwd="node")
wait("block 12", lambda: height(8081) >= 12)
validators = comet(20002, "validators")["validators"]
assert [v["pub_key"]["value"] for v in validators] == [values["pub_key"]], validators
node.terminate()
assert node.wait(20) == 15, node.returncode
print("The own key works")
)PYTHON");
  const auto result = runInSandbox(root.path, {"/usr/bin/python3", "/tmp/controller.py",
    entry_test::entryExecutable("bdkd").string(), (testBinaryFolder() / "cometbft-bdk").string()}, 90s);
  INFO(result.output);
  REQUIRE(result.exitCode == 0);
  CHECK(result.output.find("The own key works") != std::string::npos);
}
