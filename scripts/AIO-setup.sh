#!/bin/bash
# Copyright (c) [2023-2024] [AppLayer Developers]
# This software is distributed under the MIT License.
# See the LICENSE.txt file in the project root for more information.

# Main deploy script for the BDK project.
# Starts a local testnet of 5 Validators, 6 Normal Nodes and 1 Discovery Node on this machine.
# The script MUST be called from the project's root directory for paths to work.

# The script does the following:
# - Build the project inside a folder called "build_local_testnet"
# - Create a new folder with one subfolder for each node (Discovery, Normal and Validator)
# - Copy the required stuff to that folder (bdkd, bdkd-discovery, cometbft-bdk) and write an options.json
#   for each node (see local-testnet-options.py) based on what was configured in the nodeopts folder
# - Stop the local testnet of a previous run and replace its folder "local_testnet" with the new one
# - Launch each node in a separate tmux session in a given order (Discovery, then Validator, then Normal)
# - Wait until every node has the first block
# TODO: deploy script shouldn't build the project, it should reuse the already existing build in the build folder

# ============================================================================

set -euo pipefail

NODES=(local_testnet_discovery local_testnet_validator{1..5} local_testnet_normal{1..6})

fail() {
  echo "$1" >&2
  exit 1
}

# Stop the nodes of a previous run and wait until they have saved their data.
# Only the sessions of the local testnet are closed. Other tmux sessions are left alone.
stop_nodes() {
  local node pane pid pids=()
  SESSIONS=0
  for node in "${NODES[@]}"; do
    tmux has-session -t "=$node" 2>/dev/null || continue
    SESSIONS=$((SESSIONS + 1))
    for pane in $(tmux list-panes -s -t "=$node" -F '#{pane_pid}' 2>/dev/null); do
      pids+=($(pgrep -P "$pane" -x 'bdkd|bdkd-discovery')) || true
    done
  done
  for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
  for pid in "${pids[@]}"; do
    for _ in {1..600}; do
      kill -0 "$pid" 2>/dev/null || continue 2
      sleep 0.1
    done
    fail "The node with process ID $pid does not stop. Nothing was deleted."
  done
  for node in "${NODES[@]}"; do tmux kill-session -t "=$node" 2>/dev/null || true; done
}

# Wait until every node answers and has at least the first block.
wait_for_nodes() {
  python3 - local_testnet/*/*/options.json <<'PYTHON'
import http.client, json, sys, time, urllib.request
node = urllib.request.build_opener(urllib.request.ProxyHandler({}))  # Never ask a proxy for 127.0.0.1
waiting = {name.split("/")[1]: json.load(open(name))["httpPort"] for name in sys.argv[1:]}
request = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "eth_blockNumber", "params": []}).encode()
deadline = time.monotonic() + 120
while waiting and time.monotonic() < deadline:
  for name, port in list(waiting.items()):
    try:
      with node.open(f"http://127.0.0.1:{port}", request, timeout=2) as answer:
        if int(json.load(answer)["result"], 16) >= 1: del waiting[name]
    except (OSError, ValueError, KeyError, TypeError, http.client.HTTPException): pass
  time.sleep(0.5)
for name in waiting: print(f"{name} has no block after 120 seconds. Its log: tmux a -t {name}", file=sys.stderr)
sys.exit(bool(waiting))
PYTHON
}

# ============================================================================

# Set default values
CLEAN=false # Clean the build folder
DEPLOY=true # Deploy the executables to the local_testnet folder
ONLY_DEPLOY=false # Only deploy, do not build
STOP=false # Only stop the nodes
DEBUG=OFF # Build the project in debug mode
CORES=$(grep -c ^processor /proc/cpuinfo) # Number of cores for parallel build

for arg in "$@"; do
  case $arg in
    --clean) CLEAN=true ;;
    --no-deploy) DEPLOY=false ;;
    --only-deploy) ONLY_DEPLOY=true ;;
    --stop) STOP=true ;;
    --debug=*) DEBUG="${arg#*=}" ;;
    --cores=*) CORES="${arg#*=}" ;;
    *) fail "Unknown option: $arg" ;;
  esac
done

if [ "$DEPLOY" = false ] && [ "$ONLY_DEPLOY" = true ]; then
  fail "Please run this script with either the --no-deploy flag or the --only-deploy flag"
fi

# Check if the user is running this script from the main directory of the project
if [ ! -f "scripts/AIO-setup.sh" ]; then
  fail "Please run this script from the main directory of the project"
fi

if [ "$STOP" = true ] || [ "$DEPLOY" = true ]; then
  for tool in tmux python3 pgrep; do
    command -v $tool >/dev/null || fail "Please install $tool, the local testnet needs it"
  done
fi

if [ "$STOP" = true ]; then
  stop_nodes
  if [ "$SESSIONS" = 0 ]; then
    echo "No tmux session of the local testnet was found"
  else
    echo "The local testnet is stopped"
  fi
  exit 0
fi

if [ "$ONLY_DEPLOY" = true ] && [ ! -d "build_local_testnet" ]; then
  fail "Please run this script with the --only-deploy flag after compiling the project"
fi

if [ "$ONLY_DEPLOY" = false ]; then
  # Clean the build folder if the user specified the --clean flag
  if [ "$CLEAN" = true ]; then
    echo "Running a clean build"
    rm -rf build_local_testnet
  fi
  # Build the project
  mkdir -p build_local_testnet
  (
    cd build_local_testnet
    cmake -DDEBUG="$DEBUG" -DBUILD_TESTS=OFF ..
    make -j"$CORES"
  )
fi

if [ "$DEPLOY" = true ]; then
  # Prepare the new local testnet first. If something is missing or wrong, a running one is left alone.
  new=build_local_testnet/new_local_testnet
  rm -rf "$new"
  mkdir "$new"

  # Copy the executables. CMake knows where it found CometBFT.
  cometbft=$(sed -n 's/^COMETBFT_EXEC:[A-Z]*=//p' build_local_testnet/CMakeCache.txt)
  cp build_local_testnet/src/bins/bdkd/bdkd build_local_testnet/src/bins/bdkd-discovery/bdkd-discovery "$new"
  cp "$cometbft" "$new/cometbft-bdk"

  # Create the folder and the options.json of each node.
  # Use the user-defined options.json, or defaults.json if the former does not exist.
  options=nodeopts/options.json
  [ -f "$options" ] || options=nodeopts/defaults.json
  python3 scripts/local-testnet-options.py "$options" "$new"

  # Nodes of a previous run must be stopped before their folders are replaced
  stop_nodes
  python3 scripts/local-testnet-options.py --check-ports
  rm -rf local_testnet
  mv "$new" local_testnet

  # Launch each node in sequence through tmux - Discovery, then Validators, then Normals.
  # Last part of the command string ensures the session won't exit when the node stops
  for node in "${NODES[@]}"; do
    daemon=bdkd
    [ "$node" != local_testnet_discovery ] || daemon=bdkd-discovery
    ln -s "../$daemon" ../cometbft-bdk "local_testnet/$node"
    echo "Launching $node"
    tmux new-session -d -s "$node" -c "$PWD/local_testnet/$node" "./$daemon; exec bash"
  done

  echo "Waiting for the first block"
  wait_for_nodes || fail "The local testnet does not work. \"$0 --stop\" stops the nodes."

  # Finish deploying
  GREEN=$'\e[0;32m'
  NC=$'\e[0m'
  echo "${GREEN}Success! All nodes are running${NC}"
  echo "You can now access your local testnet at http://127.0.0.1 through your favorite Web3 client:"
  awk '/httpPort/ || /chainID/' local_testnet/local_testnet_validator1/blockchain/options.json
  echo "You can also attach your terminal to the tmux session to see the logs related to transactions and blocks being processed:"
  echo "\"tmux ls\" to list all sessions, then \"tmux a -t session_name\" to attach"
  echo "e.g. \"tmux a -t local_testnet_validator1\" to attach to the first Validator's session"
  echo "OR (CTRL+B, S) inside \"tmux\" (no params) to do it all interactively"
  echo "\"$0 --stop\" to bring the nodes down if required. Run the script again to replace them with a new local testnet"
fi
