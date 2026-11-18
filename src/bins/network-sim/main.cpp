#include "src/networksimulator.h"
#include <boost/algorithm/string.hpp>

#include <array>
#include <fstream>
#include <optional>

/**
 *  BDK Network Simulator
 *  Built to stress and test the capabilities of the BDK network
 *  It requires a running instance BDK network to connect to (AIO-setup.sh is recommended for local instances)
 *  It works as following:
 *  1. The simulator will setup a given number of accounts (Packet size * Worker size)
 *     with a given amount of native tokens using the chain owner private key.
 *  2. The simulator will then create X workers where each worker
 *     will send a "packet" containing one transaction from each account to the chain owner, given that worker HTTP port
 *     containing a given amount of native tokens.
 *  3. Each worker will follow the following cycle:
 *    - Create a packet containing a transaction from each account to the chain owner
 *    - Send the packet containing the transactions through the respective worker HTTP port
 *    - Wait for the packet to be confirmed by the network
 *
 *  4. The simulator will count and print the following
 *     - Packet creation time
 *     - Packet send time
 *     - Packet confirmation time
 *     - Total time
 *
 * When executing the simulator, it will ask for the following parameters:
 * 1. Owner key file: A local file containing one hex-encoded private key
 * 2. Chain ID: The ID of the chain to connect to (for transactions)
 * 3. Packet size: The number of transactions to send in each packet (also the number of accounts to create)
 * 4. Packet count: The number of packets to send
 * 5. Init Native balance (wei): The amount of native tokens to send to each account
 * 6. Tx Native balance (wei): The amount of native tokens to send in each transaction
 * 7. Worker threads: The number of worker threads to use to create/send the packets
 * 8. HTTP IP:PORT: The IP and port of each worker HTTP server
 * 9. Generated-key output: An optional new local file for generated worker keys
 *
 */

namespace {

std::optional<PrivKey> readOwnerKey(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return std::nullopt;
  std::array<char, 69> buffer{};
  file.read(buffer.data(), buffer.size());
  if (file.bad() || file.gcount() >= static_cast<std::streamsize>(buffer.size())) return std::nullopt;
  std::string_view encoded(buffer.data(), static_cast<std::size_t>(file.gcount()));
  if (encoded.ends_with('\n')) encoded.remove_suffix(1);
  if (encoded.ends_with('\r')) encoded.remove_suffix(1);
  if (encoded.size() != 66 || !Hex::isValid(encoded, true)) return std::nullopt;
  PrivKey key(Hex::toBytes(encoded));
  if (Secp256k1::toUPub(key) == UPubKey()) return std::nullopt;
  return key;
}

} // namespace

int main() {
  /// Initial params.
  uint64_t chainId = 808080;
  uint64_t packetSize = 5000;
  uint64_t packetCount = 10000;
  uint256_t initNativeBalance = uint256_t("100000000000000000000000"); // (100000.00)
  uint256_t txNativeBalance = uint256_t("1000000000000");              // (0.000001)
  uint64_t workerThreads = 1;
  std::vector<std::pair<net::ip::address_v4, uint16_t>> httpEndpoints {  };

  std::cout << "Welcome to the BDK Network Simulator" << std::endl;
  std::cout << "This simulator is designed to test and stress the live network capabilities of BDK" << std::endl;
  std::cout << "Please see the source code comments for more information on how configure and use this simulator" << std::endl;

  std::cout << "Enter the path to the chain owner private key file" << std::endl;
  std::string ownerKeyFile;
  if (!std::getline(std::cin, ownerKeyFile) || ownerKeyFile.empty()) {
    std::cerr << "An owner key file is required" << std::endl;
    return 1;
  }
  const auto chainOwnerPrivKey = readOwnerKey(ownerKeyFile);
  if (!chainOwnerPrivKey) {
    std::cerr << "Invalid owner key file" << std::endl;
    return 1;
  }

  std::cout << "Please provide the chain Id: nothing for default (808080)" << std::endl;
  std::string chainIdStr;
  std::getline(std::cin, chainIdStr);
  if (!chainIdStr.empty())
  {
    for (const auto& c : chainIdStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid chain Id" << std::endl;
        return 1;
      }
    }
    chainId = std::stoull(chainIdStr);
  }

  std::cout << "Please provide the packet size: nothing for default (5000)" << std::endl;
  std::string packetSizeStr;
  std::getline(std::cin, packetSizeStr);
  if (!packetSizeStr.empty())
  {
    for (const auto& c : packetSizeStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid packet size" << std::endl;
        return 1;
      }
    }
    packetSize = std::stoull(packetSizeStr);
    if (packetSize > 100000) {
      std::cout << "Packet size is too large" << std::endl;
      return 1;
    }
  }

  std::cout << "Please provide a packet count: nothing for default (10000)" << std::endl;
  std::string packetCountStr;
  std::getline(std::cin, packetCountStr);
  if (!packetCountStr.empty())
  {
    for (const auto& c : packetCountStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid packet count" << std::endl;
        return 1;
      }
    }
    packetCount = std::stoull(packetCountStr);
  }


  std::cout << "Please provide the initial native balance (wei): nothing for default (100000000000000000000000)" << std::endl;;
  std::string initNativeBalanceStr;
  std::getline(std::cin, initNativeBalanceStr);
  if (!initNativeBalanceStr.empty())
  {
    for (const auto& c : initNativeBalanceStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid initial native balance" << std::endl;
        return 1;
      }
    }
    initNativeBalance = uint256_t(initNativeBalanceStr);
  }

  std::cout << "Please provide the transaction native balance (wei): nothing for default (1000000000000)" << std::endl;;
  std::string txNativeBalanceStr;
  std::getline(std::cin, txNativeBalanceStr);
  // Check if txNativeBalanceStr is a number
  if (!txNativeBalanceStr.empty())
  {
    for (const auto& c : txNativeBalanceStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid transaction native balance" << std::endl;
        return 1;
      }
    }
    txNativeBalance = uint256_t(txNativeBalanceStr);
  }

  std::cout << "Please provide the number of worker threads: nothing for default (1)" << std::endl;
  std::string workerThreadsStr;
  std::getline(std::cin, workerThreadsStr);
  if (!workerThreadsStr.empty())
  {
    for (const auto& c : workerThreadsStr) {
      if (!std::isdigit(c)) {
        std::cout << "Invalid worker threads" << std::endl;
        return 1;
      }
    }
    workerThreads = std::stoull(workerThreadsStr);
  }

  for (uint64_t i = 0; i < workerThreads; i++) {
    std::cout << "Please provide the HTTP IP:PORT for worker " << i << ": (format: \"IP:PORT\", nothing for default (127.0.0.1, 8090))" << std::endl;
    std::string httpEndpointStr;
    std::getline(std::cin, httpEndpointStr);
    if (httpEndpointStr.empty()) {
      httpEndpoints.push_back(std::make_pair(net::ip::address_v4::from_string("127.0.0.1"), 8090));
    } else {
      std::vector<std::string> parts;
      boost::split(parts, httpEndpointStr, boost::is_any_of(":"));
      if (parts.size() != 2) {
        std::cout << "Invalid HTTP endpoint" << std::endl;
        return 1;
      }
      boost::system::error_code ec;
      auto ip = net::ip::address_v4::from_string(parts[0], ec);
      if (ec) {
        throw std::string("Invalid IP address: " + ec.message());
      }

      for (const char& c : parts[1]) {
        if (!std::isdigit(c)) {
          std::cout << "Invalid port" << std::endl;
          return 1;
        }
      }

      uint64_t port = std::stoull(parts[1]);
      if (port > 65535) {
        std::cout << "Invalid port" << std::endl;
        return 1;
      }
      httpEndpoints.emplace_back(ip, port);
    }
  }


  std::cout << "Enter a new file path to export generated worker keys, or press Enter to skip" << std::endl;
  std::string keyOutput;
  std::getline(std::cin, keyOutput);

  std::cout << std::endl << std::endl << std::endl;
  std::cout << "Starting the BDK Network Simulator" << std::endl;
  std::cout << "Chain ID: " << chainId << std::endl;
  std::cout << "Packet size: " << packetSize << std::endl;
  std::cout << "Packet count: " << packetCount << std::endl;
  std::cout << "Initial native balance (wei): " << initNativeBalance.str() << std::endl;
  std::cout << "Transaction native balance (wei): " << txNativeBalance.str() << std::endl;
  std::cout << "Worker threads: " << workerThreads << std::endl;
  std::cout << "HTTP endpoints: " << std::endl;
  for (const auto& endpoint : httpEndpoints) {
    std::cout << "  " << std::get<0>(endpoint).to_string() << ":" << std::get<1>(endpoint) << std::endl;
  }

  try {
    NetworkSimulator simulator(
      *chainOwnerPrivKey,
      chainId,
      packetSize,
      packetCount,
      initNativeBalance,
      txNativeBalance,
      workerThreads,
      httpEndpoints
    );

    simulator.setup(keyOutput);
    std::cout << "Press anything to start the simulation..." << std::endl;
    if (std::cin.get() == std::char_traits<char>::eof()) return 0;
    simulator.run();
  } catch (const std::system_error& error) {
    std::cerr << error.what() << std::endl;
    return 1;
  } catch (const std::exception&) {
    std::cerr << "Network simulator setup or execution failed" << std::endl;
    return 1;
  }

  return 0;
}
