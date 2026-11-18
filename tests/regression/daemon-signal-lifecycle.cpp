#include "entry-binary-fixture.h"

#include "../sdktestsuite.hpp"
#include "src/core/comet-rpc-deadline.h"

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_future.hpp>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

void createStartupCompanion(const fs::path& root) {
  const auto path = root / "cometbft-bdk";
  std::ofstream script(path);
  script << "#!/bin/sh\n"
            "case \"$1\" in\n"
            "  version) printf '%s\\n' '0.38.19+signal-test';;\n"
            "  init) : > init-started; sleep 0.5; exit 42;;\n"
            "  *) exit 43;;\n"
            "esac\n";
  script.close();
  REQUIRE(script.good());
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
}

void prepareHealthyRoot(const fs::path& root) {
  const auto test = fs::read_symlink("/proc/self/exe");
  REQUIRE(fs::copy_file(test.parent_path() / "cometbft-bdk", root / "cometbft-bdk"));
  REQUIRE(::access((root / "cometbft-bdk").c_str(), X_OK) == 0);
  const json comet = {{"config.toml", {
    {"p2p", {{"laddr", "tcp://127.0.0.1:12656"}, {"seeds", ""},
             {"persistent_peers", ""}, {"pex", false}}},
    {"rpc", {{"laddr", "tcp://127.0.0.1:12657"}}}
  }}};
  const auto node = root / "node";
  auto options = SDKTestSuite::getOptionsForTest(node.string(), true, "", 12656, 12657,
    0, 1, {}, 0, 0, "250ms", "250ms", 12658, {}, "", "", comet);
  REQUIRE(options.toFile());
  const auto optionsPath = node / "options.json";
  json config;
  {
    std::ifstream input(optionsPath);
    REQUIRE(input.good());
    input >> config;
  }
  config["rootPath"] = "/tmp/node";
  std::ofstream output(optionsPath);
  output << config;
  output.close();
  REQUIRE(output.good());

  std::ofstream controller(root / "controller.sh");
  controller << R"SCRIPT(
set -eu
awk 'NR > 2 && $1 != "lo:" {exit 1}' /proc/net/dev
tcp_listening() {
  awk '$2 ~ /:3172$/ && $4 == "0A" {found=1} END {exit !found}' /proc/net/tcp
}
abci_listening() {
  awk '$4 == "00010000" && $8 == "/tmp/node/comet/abci.sock" {found=1} END {exit !found}' /proc/net/unix
}
"$1" --rootpath node > daemon-console.txt 2>&1 &
child=$!
attempt=0
while ! grep -Fq 'Main thread waiting for interrupt signal' daemon-console.txt; do
  if ! kill -0 "$child" 2>/dev/null || [ "$attempt" -ge 300 ]; then
    cat daemon-console.txt
    exit 40
  fi
  attempt=$((attempt+1))
  sleep 0.05
done
if ! tcp_listening || ! abci_listening; then
  cat daemon-console.txt
  echo "HTTP or ABCI was not listening at readiness"
  exit 41
fi
kill -s TERM "$child"
kill -s TERM "$child" 2>/dev/null || :
status=0
wait "$child" || status=$?
cat daemon-console.txt
if tcp_listening || abci_listening; then
  echo "HTTP or ABCI still listening after daemon exit"
  exit 42
fi
echo "Private HTTP and ABCI listeners closed"
exit "$status"
)SCRIPT";
  controller.close();
  REQUIRE(controller.good());
}

} // namespace

TEST_CASE("Comet RPC deadline permits cancellation and I/O context reuse",
          "[daemon-rpc-startup-deadline]") {
  using Clock = std::chrono::steady_clock;
  boost::asio::io_context context;
  const auto deadline = Clock::now() + 50ms;
  boost::asio::steady_timer completed(context, Clock::now());
  REQUIRE_NOTHROW(bdk::completeCometRpcOperation(context, deadline,
    completed.async_wait(boost::asio::use_future)));

  boost::asio::steady_timer pending(context, deadline + 5s);
  try {
    bdk::completeCometRpcOperation(context, deadline, pending.async_wait(boost::asio::use_future));
    FAIL("Pending I/O completed beyond its deadline");
  } catch (const std::system_error& error) {
    CHECK(error.code() == std::errc::timed_out);
  }
  REQUIRE(pending.cancel() == 1);
  context.run();
  context.restart();

  boost::asio::steady_timer retry(context, Clock::now());
  REQUIRE_NOTHROW(bdk::completeCometRpcOperation(context, Clock::now() + 2s,
    retry.async_wait(boost::asio::use_future)));
}

TEST_CASE("Both daemons exit normally when an operator stops startup",
          "[.][daemon-signal-lifecycle]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  const int signal = GENERATE(SIGINT, SIGHUP, SIGTERM);
  CAPTURE(name, signal);
  const entry_test::TemporaryRoot root;
  const auto node = root.path / "node";
  auto options = SDKTestSuite::getOptionsForTest(node.string(), true, "", 0, 0);
  REQUIRE(options.toFile());
  createStartupCompanion(root.path);

  bool sent = false;
  int first = -1;
  int repeated = -1;
  const auto observe = [&](pid_t child) {
    if (sent) return;
    std::error_code error;
    if (!fs::exists(root.path / "init-started", error)) return;
    first = ::kill(child, signal);
    repeated = ::kill(child, signal);
    sent = true;
  };
  const auto result = entry_test::runEntry(name, root.path, {"--rootpath", "node"}, 8s, observe);
  INFO(result.output);
  REQUIRE(sent);
  CHECK(first == 0);
  CHECK(repeated == 0);
  CHECK(result.exitCode == signal);
  CHECK(result.output.find("startup interrupted") != std::string::npos);
  CHECK(result.output.find("waiting for interrupt signal") == std::string::npos);
  CHECK(fs::is_regular_file(node / "options.json"));
  CHECK_FALSE(fs::exists(node / "comet"));
}

TEST_CASE("Both healthy daemons close HTTP and ABCI on SIGTERM and restart",
          "[.][daemon-signal-running]") {
  const std::string name = GENERATE(std::string("bdkd"), std::string("bdkd-discovery"));
  const entry_test::TemporaryRoot root;
  prepareHealthyRoot(root.path);
  const auto daemon = entry_test::entryExecutable(name);

  for (int attempt = 1; attempt <= 2; ++attempt) {
    CAPTURE(name, attempt);
    const auto result = entry_test::runProcess("/usr/bin/bwrap", root.path,
      {"--unshare-net", "--unshare-pid", "--new-session", "--die-with-parent", "--ro-bind", "/", "/",
       "--dev", "/dev", "--proc", "/proc", "--bind", root.path.string(), "/tmp",
       "--tmpfs", "/run", "--tmpfs", "/var", "--chdir", "/tmp", "--setenv", "HOME", "/tmp",
       "--setenv", "TMPDIR", "/tmp", "--", "/bin/sh", "/tmp/controller.sh", daemon.string()},
      22s);
    INFO(result.output);
    REQUIRE(result.exitCode == SIGTERM);
    CHECK(result.output.find("Main thread stopping due to interrupt signal") != std::string::npos);
    CHECK(result.output.find("Private HTTP and ABCI listeners closed") != std::string::npos);
    CHECK(fs::is_regular_file(root.path / "node/comet/config/genesis.json"));
  }
}
