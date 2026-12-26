#!/usr/bin/env python3
# Copyright (c) [2023-2024] [AppLayer Developers]
# This software is distributed under the MIT License.
# See the LICENSE.txt file in the project root for more information.

# Writes the options.json file of every node of the local testnet. Called by AIO-setup.sh.
# Usage: local-testnet-options.py <base options file> <local_testnet folder>
#        local-testnet-options.py --check-ports
# The folder must contain cometbft-bdk, which creates the P2P key of every node.
# The second form waits until all ports are free, or ends with an error after 30 seconds.
#
# Everything comes from the base options file, except what must differ between the nodes
# (ports, keys, peers, indexing mode) and the validator list of the genesis file.

import base64
import json
import pathlib
import shutil
import socket
import subprocess
import sys
import time

# These keys are public (see "Testnet defaults" in the README). Use them ONLY for the local testnet.
# Private key, compressed public key (base64), CometBFT address.
VALIDATORS = [
  ("ba5e6e9dd9cbd263969b94ee385d885c2d303dfc181db2a09f6bf19a7ba26759",
   "Axbnb/HzyI3mvnk9HxRF1WHXyG75twcxRsopFfpDSic9", "CF70D0EC7D8972B6E0884126D3E8A7CDCCF7DAAC"),
  ("fd84d99aa18b474bf383e10925d82194f1b0ca268e7a339032679d6e3a201ad4",
   "Ax+Z3NGUI6GTPEV06D4EA7IzMWAD7JfCPsJ0K7I3efCK", "BDD5C721BB0397A622BD2EA0BBA7D3284C63E70E"),
  ("66ce71abe0b8acd92cfd3965d6f9d80122aed9b0e9bdd3dbe018230bafde5751",
   "AiyJAVmHPcbd9xlBwRoE4F7/+7yotT75syVkvb02S9w2", "35103948B887C97893BEFE007B5020C4CA3251CE"),
  ("856aeb3b9c20a80d1520a2406875f405d336e09475f43c478eb4f0dafb765fe7",
   "AzIFwnIOeMVQsFPTh7EP1QNwW3eKr+UiduDHXD8ISRQF", "F8D7A207BCC04536ED51A09D3B169159325AA016"),
  ("81f288dd776f4edfe256d34af1f7d719f511559f19115af3e3d692e741faadc6",
   "ApSK5zsbb/Am97hiwA/JucZboipGmL+gnx0yfaxiPJx9", "964680D34D628AB0FF3D2B56E4343DEDCB6F56FC"),
]

# Session name, root path, P2P port, CometBFT RPC port, HTTP port, indexing mode. The README lists them too.
NODES = [("local_testnet_discovery", "discoveryNode", 8080, 8120, 9999, "RPC")]
NODES += [(f"local_testnet_validator{i}", "blockchain", 8080 + i, 8120 + i, 8089 + i,
           "RPC_TRACE" if i <= 2 else "RPC") for i in range(1, 6)]
NODES += [(f"local_testnet_normal{i}", "blockchain", 8085 + i if i <= 4 else 8105 + i, 8125 + i, 8094 + i, "RPC")
          for i in range(1, 7)]


def public_key(value):
  return {"type": "tendermint/PubKeySecp256k1", "value": value}


def check_ports():
  deadline = time.monotonic() + 30
  while True:
    used = []
    for name, _, *ports, _ in NODES:
      for port in ports:
        try:
          socket.create_server(("0.0.0.0", port)).close()
        except OSError:
          used.append(f"Another program uses port {port}, which {name} needs")
    if not used or time.monotonic() > deadline:
      sys.exit("\n".join(used) or 0)
    time.sleep(0.5)


def main(base_file, testnet):
  base = json.loads(pathlib.Path(base_file).read_text())
  testnet = pathlib.Path(testnet).resolve()

  # Every node gets a new P2P key. Its ID is part of the address the other nodes connect to.
  node_ids, node_keys = {}, {}
  for name, root_path, *_ in NODES:
    home = testnet / name / "node-key"
    (testnet / name / root_path).mkdir(parents=True)
    result = subprocess.run([testnet / "cometbft-bdk", "gen-node-key", "--home", home],
                            check=True, stdout=subprocess.PIPE, text=True)
    node_ids[name] = result.stdout.split()[-1]
    node_keys[name] = json.loads((home / "config/node_key.json").read_text())
    shutil.rmtree(home)

  def address(node):
    return f"{node_ids[node[0]]}@127.0.0.1:{node[2]}"

  base["cometBFT"]["genesis.json"]["validators"] = [
    {"address": comet_address, "pub_key": public_key(public), "power": "10", "name": f"validator{i}"}
    for i, (_, public, comet_address) in enumerate(VALIDATORS, 1)
  ]
  for node in NODES:
    name, root_path, p2p_port, comet_port, http_port, indexing_mode = node
    options = json.loads(json.dumps(base))
    options.update(rootPath=root_path, httpPort=http_port, indexingMode=indexing_mode)
    comet = options["cometBFT"]
    comet["node_key.json"] = node_keys[name]
    if name.startswith("local_testnet_validator"):
      private, public, comet_address = VALIDATORS[int(name[-1]) - 1]
      comet["priv_validator_key.json"] = {
        "address": comet_address,
        "pub_key": public_key(public),
        "priv_key": {"type": "tendermint/PrivKeySecp256k1", "value": base64.b64encode(bytes.fromhex(private)).decode()},
      }
    else:
      comet.pop("priv_validator_key.json", None)  # CometBFT creates one that is not in the validator list

    # Only this machine can connect to the P2P and CometBFT RPC ports, because the validator keys are public.
    config = comet.setdefault("config.toml", {})
    config.setdefault("p2p", {}).update(
      laddr=f"tcp://127.0.0.1:{p2p_port}", allow_duplicate_ip=True, addr_book_strict=False,
      seeds="" if node is NODES[0] else address(NODES[0]),
      persistent_peers=",".join(address(peer) for peer in NODES[1:6] if peer is not node))
    config.setdefault("rpc", {})["laddr"] = f"tcp://127.0.0.1:{comet_port}"
    (testnet / name / root_path / "options.json").write_text(json.dumps(options, indent=4) + "\n")


if __name__ == "__main__":
  if sys.argv[1:] == ["--check-ports"]:
    check_ports()
  else:
    main(*sys.argv[1:])
