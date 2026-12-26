# Blockchain Development Kit (BDK)

</p>
<p align="center">
    <a href="https://github.com/AppLayer/bdk-cpp/graphs/contributors" alt="Contributors">
        <img src="https://img.shields.io/github/contributors/AppLayer/bdk-cpp" /></a>
    <a href="https://github.com/AppLayer/bdk-cpp/pulse" alt="Activity">
        <img src="https://img.shields.io/github/commit-activity/m/AppLayer/bdk-cpp" /></a>
    <a href="https://github.com/AppLayer/bdk-cpp/actions/workflows/c-cpp.yml/badge.svg?branch=main">
        <img src="https://github.com/AppLayer/bdk-cpp/actions/workflows/c-cpp.yml/badge.svg?branch=main" alt="build status"></a>
    <a href="https://discord.com/channels/1072297918897340506/1085807995595788378">
        <img src="https://img.shields.io/discord/308323056592486420?logo=discord"
            alt="chat on Discord"></a>
    <a href="https://twitter.com/intent/follow?screen_name=SparqNet">
        <img src="https://img.shields.io/twitter/follow/SparqNet?style=social&logo=twitter"
            alt="follow on Twitter"></a>
  <!-- link for telegram -->
    <a href="https://t.me/SparqOfficial">
        <img src="https://img.shields.io/badge/chat-on%20telegram-blue.svg"
            alt="chat on Telegram"></a>
</p>

AppLayer's BDK source code. [See the docs](https://docs.applayer.com) for a more thorough look at the project and its structure.

If you are a developer, fill this form out for free support and additional incentives: https://forms.gle/m83ceG3XoJY3fpwU9

## Documentation

We use [Doxygen](https://www.doxygen.nl/index.html) to generate documentation over the current source code. Run `doxygen` inside the project's root folder. Docs should be inside `docs/html`.

You should do this after the CMake configuration step (see below), as some header files need to be generated first.

## Environment setup

The only hard requirements for this project are **GCC with support for C++23** or higher, and **CMake 3.19** or higher. You will also need **make**, **git**, **tmux**, **python3** and **pgrep** (part of `procps`; all three for deploying the network) and **setpriv** (part of `util-linux`, for running CometBFT-related tests).

The following distros may serve as a baseline for meeting those requirements (check the repos to be sure):

* **Debian 13 (Trixie)**
* **Ubuntu 24.04 LTS (Noble Numbat)**
* **Linux Mint 22 (Wilma)**
* **Fedora 40**
* Any rolling release distro from around **May 2024** onwards

Optionally you can also install:

* **doxygen** (for generating documentation)
* **ninja** (if you prefer it over make)
* **mold** (if you prefer it over the default linker)
* **clang-tidy** (for linting)

Most of the other dependencies are compiled alongside the project or do not need strict versioning. Check the `deps` subfolder for more information.

The static library of LZ4 (`liblz4.a`) must be installed too, otherwise the build stops at its last step. On Debian and Ubuntu it is in the package `liblz4-dev`. Arch Linux and its variants only ship the shared library, so there you have to build the static one yourself.

### Docker

We have a Dockerfile at the root of the repository, for building the project and deploying the network inside a container.

First, install Docker on your machine. Follow the instructions based on your operating system: [**Windows**](https://docs.docker.com/docker-for-windows/install/), [**MacOS**](https://docs.docker.com/docker-for-mac/install/), or [**Linux**](https://docs.docker.com/desktop/install/linux-install/).

Then, build the image locally: `docker build -t bdk-cpp-dev:latest .`. This will build the image and tag it as `bdk-cpp-dev:latest` - you can change the tag to whatever you want, but remember to change it on the next step.

Finally, run the container with the following command:

* **For Linux/Mac**: `docker run -it --name bdk-cpp -v $(pwd):/bdk-volume -p 8090-8100:8090-8100 -p 9999:9999 bdk-cpp-dev:latest`
* **For Windows**: `docker run -it --name bdk-cpp -v %cd%:/bdk-volume -p 8090-8100:8090-8100 -p 9999:9999 bdk-cpp-dev:latest`

You will enter the container as root. The image also contains tmux, vim and other tools for convenience. Remember that we are using our local repo as a volume, so every change in the local folder will be reflected to the container in real time, and vice-versa.

Also, you can integrate the container with your favorite IDE or editor, e.g. [VSCode + Docker extension](https://marketplace.visualstudio.com/items?itemName=ms-azuretools.vscode-docker).

## Compiling

First, clone the project: `git clone https://github.com/AppLayer/bdk-cpp`. Then go to its root folder and follow the steps:

* Go to the `deps` folder and build the required dependencies. Check the included README for more information
* Go back to the root folder, create a "build" folder, change to it and run `cmake ..` - it should pick up the built dependencies on the `deps` folder (check the output for confirmation). You can set the following parameters in CMake:
  * `-DCMAKE_BUILD_TYPE={Debug,RelWithDebInfo,Release}` (Debug by default) sets the respective build type
  * `-DDEBUG=OFF` (ON by default) builds without debug flags
  * `-DUSE_LINT=ON` (OFF by default) runs `clang-tidy` (if installed) along the build - THIS WILL TAKE SIGNIFICANTLY LONGER TO COMPILE
  * Check the `CMakeLists.txt` file for more available options
* If you want, also run `doxygen` here to generate the project's documentation
* Run `cmake --build . -- -j$(nproc)` to build the project (adjust `-j$(nproc)` accordingly if needed)
  * If using the linter, pipe stderr to a file (e.g. `cmake --build . -- -j$(nproc) 2> log.txt`)
* If you need to clean up the build, use `cmake --build . --target clean`
  * This also cleans stale `.pb.*` files in the `proto` folder (useful for if/when Protobuf gets updated)

## Configuring

Before deploying, go to the `nodeopts` directory in the project's root folder - you'll find a `defaults.json` file which is the template for a node's configuration. The template has sane default values, but if you wish, you can copy it to an `options.json` file and customize it to your liking. The deploy script (see below) will use your custom config over the default one if it exists in the folder. Only the ports, the peers, the node keys, the validator keys, the validator list and the indexing mode always come from the script (see [Testnet defaults](#testnet-defaults)). The first two validators use the indexing mode `RPC_TRACE`, so ask them for `debug_traceTransaction`. The other nodes use `RPC`.

NOTE: if you're deploying nodes manually for some reason (as in NOT using the deploy script), keep in mind you'll have to create and configure one `options.json` file for EACH different node you want to run. If that's the case, make sure that things like HTTP ports and the like are not conflicting with each other.

## Deploying

Go back to the project's root directory and run `./scripts/AIO-setup.sh`. The script will deploy a local testnet with 5 Validator nodes, 6 normal nodes and 1 discovery node, and wait until all of them have the first block. Run the script again to re-deploy (this deletes the old local testnet), or call `./scripts/AIO-setup.sh --stop` to stop it entirely.

You can use the following flags on the script to customize deployment:

| Flag | Description | Default Value |
|------|-------------|---------------|
| --clean | Clean the build folder before building | false |
| --no-deploy | Only build the project, don't deploy the network | false |
| --only-deploy | Only deploy the network, with the programs of the last build | false |
| --stop | Only stop the nodes of the local testnet | false |
| --debug=\<bool\> | Build in debug mode | false |
| --cores=\<int\> | Number of cores to use for building | Maximum available |

Example: `./scripts/AIO-setup.sh --clean --no-deploy --debug=false --cores=4` will clean the build folder, only build the project, build in release mode and use 4 cores for building. Remember that GCC uses around 1.5GB of RAM per core, so, for stability, it is recommended to adjust the number of cores to the available RAM on your system.

Once deployed, you can connect any Web3 client to it (we recommend [Metamask](https://metamask.io)). See below for details.

Note that, when re-deploying, if your wallet or RPC client keeps track of account nonce data, you must reset it as a network reset would set back their nonces to 0. [Here's how to do it in MetaMask, for example](https://support.metamask.io/hc/en-us/articles/360015488891-How-to-clear-your-account-activity-reset-account).

## Random numbers in `eth_call` and `eth_estimateGas`

A contract can ask the chain for a random number. In a block, every node uses the same seed, so all nodes get the same number.

`eth_call` and `eth_estimateGas` only simulate a transaction. Each simulation uses a new random seed. So, for a contract that uses random numbers:

* The same `eth_call` can return a different value each time.
* The result is not a prediction of what the real transaction will do.
* `eth_estimateGas` can also change when the random number decides how much work the contract does. Send the transaction with some extra gas.

## Public RPC nodes

The RPC server of a node accepts at most 64 connections at the same time, and it does not limit how much one client can use. Do not open it to the internet directly. Put a reverse proxy (for example nginx) in front of it, with a connection limit and a request limit per client address.

Limits of one request:

* A batch can hold at most 1000 calls. When the answers pass 25 MB, the remaining calls get an error.
* One JSON object can hold at most 1000 keys, and the JSON can nest at most 64 levels deep.
* `debug_traceTransaction` returns `null` for a transaction whose trace would need more than 16 MB. The transaction itself is not affected.

A client can send several requests on one connection without waiting. While 1 MB or more of answers wait to be sent, the node does not read the next request of that connection. It continues when the client reads the answers. If a client does not take an answer within 10 seconds, the node closes the connection.

## Validator changes that stop the chain

The `SystemContract` sends validator changes to CometBFT. CometBFT refuses three kinds of change, and then **every node stops**. The contract does not prevent them:

* **The last validator leaves.** CometBFT must always keep at least one validator. Never undelegate everything from the last validator that has votes, and do not remove the last genesis validator while no other validator has votes. Example: on a network with one validator, first add a second one.
* **A genesis validator is removed twice.** This is only possible for a genesis validator that CometBFT already removed in the first 10 blocks, for example because it lost its slot. Before the contract creator undelegates from a genesis validator, look for its key in the answer of the CometBFT `validators` RPC call. If the key is not there, do not undelegate. The call shows 30 validators per page, and it writes the keys in base64, not in hex.
* **Too many votes together.** The elected validators together can have at most about 1.15 billion coins delegated to them (a limit of CometBFT).

## Who can become a validator

The **contract creator** of the `SystemContract` decides who can become a validator. This is the account in `chainOwner` in `options.json`. Use your own account there on a real network: the private key of the default one is public (see "Testnet defaults" below), so anybody could approve validators with it.

After block 10, a new validator joins in two steps:

1. The contract creator stakes coins and delegates to the validator key of the new node. A very small amount is enough. This approves the key.
2. The account of the new node stakes coins and delegates to its own validator key.

Example: the new node B has its own validator key. If B delegates to itself first, the transaction fails with "Validator not approved by the contract creator". After the contract creator delegated 0.000000001 coins to the key of B, the same transaction works.

Good to know:

* The approval is already a vote. If there is a free slot, or a validator with fewer votes, the new node becomes a validator at once. Start the node before you approve it.
* The validators from the genesis file are approved from the start.
* Other accounts can delegate to a validator after it delegated to itself.
* When the contract creator undelegates everything from a key, the approval is gone. A validator that already delegated to itself stays a validator. The contract creator cannot remove it.
* `chainOwner` must be the same on every node. Never change it later: the changed node can get other results than the other nodes, and then it no longer follows the chain. The right to approve stays with the first account. Keep its private key safe: without it no new validator can join.
* **In the first 10 blocks there is no such check.** Any account that has coins can become a validator then, and it can stay one without an approval. If the chain starts with the balances of an old chain, many accounts have coins from the first block.

So start a new network like this:

1. Create your own keys (see [Your own keys](#your-own-keys)). Everybody knows the default ones.
2. Close the P2P port and both RPC ports (BDK and CometBFT) to other people until step 4 is done, and send no coins to them.
3. Wait for block 11. The first 10 blocks take only some seconds, and in them only the account of a validator itself can be the first to delegate to it. Then delegate coins from the contract creator to all your own validators, at about the same time. If only one of them has votes and it stops, the whole chain stops.
4. Wait for two more blocks. Then look at the answer of the CometBFT `validators` RPC call and at the transactions in blocks 1 to 10 (`eth_getBlockByNumber` with `true` as the second value shows them). Open the network only if you know every validator and every transaction. The `validators` call does not show an account that delegated to itself in the first 10 blocks but has no slot yet.

The voting power is the number of delegated coins times 1,000,000,000. A genesis validator starts with 0 votes, and until somebody delegates to it, it normally keeps the small power from the genesis file (usually 10). So **the first validator that gets 1 coin can have more than 2/3 of the voting power**, and then it controls the chain. Delegate enough coins to your own validators before you approve somebody else, and make sure that no approved validator can collect too many votes.

## Your own keys

**The private keys in `nodeopts/defaults.json` and in the next section are public. Use them only for tests on your own machine.** With the default validator key, anybody can sign blocks as the only validator of your network. With the default chain owner key, anybody can use the coins of the chain owner and approve validators.

`AIO-setup.sh` is only for tests on one machine. It always uses the public validator keys from the next section, also with your own `nodeopts/options.json`. Start the nodes of a real network without it.

Before you start a real network, change these values in the `options.json` file of each node:

* `chainID`: your own number, the same on every node. If two networks have the same number, a transaction from one of them can be repeated on the other one.
* `chainOwner`: the address of an account that only you control. It must be the same on every node.
* `priv_validator_key.json`: a different key for each validator. Never run two nodes with the same key, and remove this entry on every node that will not be a validator. Its private key is also the key of the account of the validator, so keep it secret. The commands of CometBFT create a type of key that the BDK does not use. Create one like this:

```bash
openssl ecparam -name secp256k1 -genkey -noout -outform DER -out validator.der
echo "priv_key value: $(tail -c +8 validator.der | head -c 32 | base64)"
echo "pub_key value: $(openssl ec -inform DER -in validator.der -pubout -conv_form compressed -outform DER 2>/dev/null | tail -c 33 | base64)"
```

* `genesis.json`: the list `validators` must have the `pub_key` of each of your first validators, and not the default one. The file must be the same on every node.
* `node_key.json`: remove it. CometBFT then creates a new one at the first start.
* `persistent_peers` (in `config.toml`, `p2p`): the other nodes, as `<node ID>@<IP address>:<P2P port>` with commas between them. After the first start of a node, `./cometbft-bdk show-node-id --home blockchain/comet` shows its ID.

Leave out the `address` in `priv_validator_key.json` and in `validators`. CometBFT calculates it.

The file `validator.der` contains the private key too. Keep it in a safe place, or delete it. Use a new data folder for the first start with your own keys, because a node that already ran keeps its old node key. Keep that folder afterwards: with another new folder the node also gets a new ID, and the other nodes do not find it.

## Testnet defaults

The deployed chain will have the following information by default. If you want something different from this, create your own `options.json` file as stated above:

* ChainID: **808080**
* Chain Owner: **0x00dead00665771855a34155f5e7405489df2c3c6**
* Chain Owner Private Key: **0xe89ef6409c467285bcae9f80ab1cfeb3487cfe61ab28fb7d36443e1daa0c2867**
* Chain Owner Initial Balance: **10000000000000000000000 wei**
* ContractManager Address: **0x0001cb47ea6d8b55fe44fdd6b1bdb579efb43e61**
* Default RPC URL: **http://127.0.0.1:8090**

Nodes are all deployed on the same machine, under the following ports and tmux sessions. Only the HTTP ports can be reached from other machines:

| Session Name             | Node Type | P2P Port | CometBFT RPC Port | HTTP Port | Validator Key                                                      |
|--------------------------|-----------|----------|-------------------|-----------|--------------------------------------------------------------------|
| local_testnet_discovery  | Discovery | 8080     | 8120              | 9999      | XXXX                                                               |
| local_testnet_validator1 | Validator | 8081     | 8121              | 8090      | 0xba5e6e9dd9cbd263969b94ee385d885c2d303dfc181db2a09f6bf19a7ba26759 |
| local_testnet_validator2 | Validator | 8082     | 8122              | 8091      | 0xfd84d99aa18b474bf383e10925d82194f1b0ca268e7a339032679d6e3a201ad4 |
| local_testnet_validator3 | Validator | 8083     | 8123              | 8092      | 0x66ce71abe0b8acd92cfd3965d6f9d80122aed9b0e9bdd3dbe018230bafde5751 |
| local_testnet_validator4 | Validator | 8084     | 8124              | 8093      | 0x856aeb3b9c20a80d1520a2406875f405d336e09475f43c478eb4f0dafb765fe7 |
| local_testnet_validator5 | Validator | 8085     | 8125              | 8094      | 0x81f288dd776f4edfe256d34af1f7d719f511559f19115af3e3d692e741faadc6 |
| local_testnet_normal1    | Normal    | 8086     | 8126              | 8095      | XXXX                                                               |
| local_testnet_normal2    | Normal    | 8087     | 8127              | 8096      | XXXX                                                               |
| local_testnet_normal3    | Normal    | 8088     | 8128              | 8097      | XXXX                                                               |
| local_testnet_normal4    | Normal    | 8089     | 8129              | 8098      | XXXX                                                               |
| local_testnet_normal5    | Normal    | 8110     | 8130              | 8099      | XXXX                                                               |
| local_testnet_normal6    | Normal    | 8111     | 8131              | 8100      | XXXX                                                               |
