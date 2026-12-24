// SPDX-License-Identifier: MIT
//
// deps/scripts/cometbft.sh builds one exact
// CometBFT commit. v0.38.19-keccak256 is a branch, so a clone by name takes
// whatever the branch points to on that day.
//
// The script runs against a local Git repository that takes the place of the
// GitHub address. No network is used.

#include "libs/catch2/catch_amalgamated.hpp"

#include "../sdktestsuite.hpp"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <spawn.h>
#include <sys/wait.h>

extern char** environ;

TEST_CASE("The CometBFT dependency script uses only the pinned commit",
          "[regression][cometbft-pin]") {
  constexpr const char* fixture = R"BASH(
set -eu
root=$1 script=$2 scenario=$3
export HOME="$root" GIT_CONFIG_GLOBAL="$root/gitconfig" GIT_CONFIG_SYSTEM=/dev/null
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@localhost GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@localhost
upstream="$root/upstream"
git -c init.defaultBranch=main init --quiet "$upstream"
echo pinned > "$upstream/file"
git -C "$upstream" add file
git -C "$upstream" commit --quiet -m pinned
pinned=$(git -C "$upstream" rev-parse HEAD)
echo later > "$upstream/file"
git -C "$upstream" commit --quiet -a -m later
git -C "$upstream" branch v0.38.19-keccak256
git config --file "$root/gitconfig" "url.file://$upstream.insteadOf" https://github.com/applayerlabs/cometbft

DEPS_ROOT="$root" DEPS_SRC="$root/src" DEPS_INSTALL="$root/target"
mkdir -p "$DEPS_SRC"
source "$script"
echo "${COMETBFT_SOURCE_COMMIT:-none}" > "$root/pin"
COMETBFT_SOURCE_COMMIT="$pinned"
make() { mkdir -p build && cp file build/cometbft; }

if [[ $scenario == occupied ]]; then
  mkdir "$COMETBFT_ROOT"
  echo mine > "$COMETBFT_ROOT/keep"
fi
if [[ $scenario == offline ]]; then
  # The first download fails. Later the address answers again.
  mv "$upstream" "$upstream.away"
  if (fetch_cometbft); then echo no-error >> "$root/refused"; fi
  if [[ -e $COMETBFT_ROOT ]]; then echo leftover >> "$root/refused"; fi
  mv "$upstream.away" "$upstream"
fi
if ! (fetch_cometbft); then echo fetch >> "$root/refused"; exit 0; fi
case $scenario in
  another) git -C "$COMETBFT_ROOT" commit --quiet --allow-empty -m another ;;
  modified) echo changed > "$COMETBFT_ROOT/file" ;;
esac
(build_cometbft) || echo build >> "$root/refused"
(install_cometbft) || echo install >> "$root/refused"
)BASH";

  namespace fs = std::filesystem;
  const auto read = [](const fs::path& path) {
    std::ifstream in(path);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
  };
  std::string scenario = GENERATE("moved", "offline", "another", "modified", "occupied");
  CAPTURE(scenario);
  std::string root = fs::absolute(SDKTestSuite::createTestDumpPath("cometPin-" + scenario)).string();
  std::string script = (fs::path(__FILE__).parent_path().parent_path().parent_path() / "deps/scripts/cometbft.sh").string();
  REQUIRE(fs::is_regular_file(script));

  char shell[] = "bash";
  char command[] = "-c";
  char name[] = "cometbft-pin-fixture";
  char* argv[]{shell, command, const_cast<char*>(fixture), name, root.data(), script.data(), scenario.data(), nullptr};
  pid_t child{};
  REQUIRE(posix_spawn(&child, "/bin/bash", nullptr, nullptr, argv, environ) == 0);
  int status{};
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited == -1 && errno == EINTR);
  REQUIRE(waited == child);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);

  CHECK(read(fs::path(root) / "pin") == "681cc457f30c903d9a23a99839c2871eed4e4495\n");
  const fs::path source = fs::path(root) / "src/cometbft";
  const fs::path installed = fs::path(root) / "target/bin/cometbft-bdk";
  const std::string refused = read(fs::path(root) / "refused");
  if (scenario == "moved" || scenario == "offline") {
    // The branch already points to a later commit; the pinned one is built.
    // A failed download leaves nothing behind, so the next run works.
    CHECK(refused.empty());
    CHECK(read(installed) == "pinned\n");
  } else if (scenario == "occupied") {
    CHECK(refused == "fetch\n");
    CHECK(read(source / "keep") == "mine\n");
    CHECK_FALSE(fs::exists(source / ".git"));
  } else {
    CHECK(refused == "build\ninstall\n");
    CHECK_FALSE(fs::exists(source / "build"));
    CHECK_FALSE(fs::exists(installed));
  }
}
