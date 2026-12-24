/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "src/bins/daemon-stop-signals.h"
#include "src/core/blockchain.h"
#include "src/utils/clargs.h"

#include <cstdlib>
#include <iostream>

int main(int argc, char* argv[]) try {
  bdk::DaemonStopSignals signals;
  const auto signalExit = [&signals] {
    const int received = signals.code();
    return received > 0 ? received : EXIT_FAILURE;
  };
  Log::logToCout = true;
  SLOGINFOP("bdkd-discovery: Blockchain Development Kit discovery node daemon");

  // Parse command-line options
  ProcessOptions opt = parseCommandLineArgs(argc, argv, BDKTool::DISCOVERY_NODE);

  // Set defaults for this program in case the option is not specified
  if (opt.logLevel == "") opt.logLevel = "INFO";
  if (opt.rootPath == "") opt.rootPath = "discoveryNode";

  // Apply selected process options
  if (!applyProcessOptions(opt)) return 1;
  if (signals.code() != 0) return signalExit();

  try {
    Comet::checkCometBFT();
  } catch (const std::exception& error) {
    std::cerr << "CometBFT precheck failed. " << error.what() << '\n';
    return signalExit();
  }
  if (signals.code() != 0) return signalExit();

  std::unique_ptr<Blockchain> blockchain;
  try {
    const auto blockchainPath = std::filesystem::current_path().string() + "/" + opt.rootPath;
    SLOGINFOP("Main thread creating blockchain");
    SLOGINFOP("RootPath: " + blockchainPath);
    blockchain = std::make_unique<Blockchain>(blockchainPath, "", true); // Force CometBFT option p2p.seed_mode = true
  } catch (const std::exception& error) {
    std::cerr << "Blockchain construction failed. " << error.what() << '\n';
    return signalExit();
  }
  if (signals.code() != 0) return signalExit();

  // Start Blockchain
  try {
    SLOGINFOP("Starting blockchain...");
    blockchain->start(signals.token());
  } catch (const std::exception& error) {
    std::cerr << "Blockchain start failed. " << error.what() << '\n';
    blockchain.reset();
    return signalExit();
  }

  // Without its consensus driver the node cannot apply blocks any more. Stop with
  // an error code, so that a service manager can restart it.
  blockchain->setConsensusFailureHandler([] { bdk::DaemonStopSignals::requestStop(); });

  SLOGINFOP("Main thread waiting for interrupt signal...");
  const int received = signals.wait();
  if (received > 0) {
    SLOGINFOP("Main thread stopping due to interrupt signal: " + Utils::getSignalName(received));
  } else {
    SLOGERRORP("Main thread stopping because the consensus driver failed.");
  }

  // Shut down the node
  SLOGINFOP("Main thread stopping blockchain...");
  blockchain->stop();
  SLOGINFOP("Main thread shutting down...");
  blockchain.reset(); // Destroy the blockchain object, calling the destructor of every module and dumping to DB.

  const int exitCode = signalExit();
  SLOGINFOP("Main thread exiting with code " + std::to_string(exitCode) + ".");
  return exitCode;
} catch (const std::exception& error) {
  std::cerr << "Daemon failed. " << error.what() << '\n';
  return EXIT_FAILURE;
}
