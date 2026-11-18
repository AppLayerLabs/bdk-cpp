#include "networksimulator.h"

#include "core/feeprofile.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace {

class ExportDescriptor {
public:
  ExportDescriptor(int fd, const char* error) : fd_(fd) {
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), error);
  }

  ~ExportDescriptor() { if (fd_ >= 0) ::close(fd_); }
  ExportDescriptor(const ExportDescriptor&) = delete;
  ExportDescriptor& operator=(const ExportDescriptor&) = delete;
  int get() const { return fd_; }

  void closeChecked() {
    if (::close(std::exchange(fd_, -1)) != 0) {
      throw std::system_error(errno, std::generic_category(), "Cannot close generated-key output");
    }
  }

private:
  int fd_;
};

void exportWorkerKeys(const std::filesystem::path& output, const std::vector<std::vector<SimulatorAccount>>& accounts) {
  const auto parent = output.has_parent_path() ? output.parent_path() : std::filesystem::path(".");
  const ExportDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC),
                                   "Cannot create generated-key output");
  ExportDescriptor file(::openat(directory.get(), ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600),
                        "Cannot create generated-key output");
  for (const auto& worker : accounts) {
    for (const auto& account : worker) {
      const auto line = account.privKey.hex().get() + '\n';
      std::string_view remaining(line);
      while (!remaining.empty()) {
        const auto written = ::write(file.get(), remaining.data(), remaining.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
          throw std::system_error(written < 0 ? errno : EIO, std::generic_category(), "Cannot write generated keys");
        }
        remaining.remove_prefix(static_cast<std::size_t>(written));
      }
    }
  }
  if (::fsync(file.get()) != 0) throw std::system_error(errno, std::generic_category(), "Cannot flush generated keys");

  // Keep the unnamed inode open across the checked write-handle close.
  // Use the proc descriptor link so publication needs no elevated capability.
  ExportDescriptor publication(::fcntl(file.get(), F_DUPFD_CLOEXEC, 0), "Cannot retain generated-key output");
  file.closeChecked();
  const auto source = "/proc/self/fd/" + std::to_string(publication.get());
  if (::linkat(AT_FDCWD, source.c_str(), directory.get(), output.filename().c_str(), AT_SYMLINK_FOLLOW) != 0) {
    throw std::system_error(errno, std::generic_category(), "Cannot publish generated keys");
  }
  publication.closeChecked();
  if (::fsync(directory.get()) != 0) {
    throw std::system_error(errno, std::generic_category(), "Cannot flush generated-key directory");
  }
}

} // namespace

void NetworkSimulator::validateDimensions(uint64_t packetSize, uint64_t packetCount,
                                          uint64_t workers, const uint256_t& initialBalance) {
  if (packetSize == 0 || packetSize > 100000) {
    throw std::invalid_argument("Packet size must be between 1 and 100000");
  }
  if (packetCount == 0) throw std::invalid_argument("Packet count must be positive");
  if (workers == 0) throw std::invalid_argument("Worker count must be positive");

  const auto maxPackets = std::numeric_limits<uint64_t>::max() / packetSize;
  if (packetCount > maxPackets) throw std::overflow_error("Transaction count exceeds uint64 range");
  if (workers > maxPackets) throw std::overflow_error("Account count exceeds uint64 range");
  if (initialBalance > std::numeric_limits<uint256_t>::max() / (workers * packetSize)) {
    throw std::overflow_error("Initial funding exceeds uint256 range");
  }
}

NetworkSimulator::NetworkSimulator(
  const PrivKey& chainOwnerPrivKey,
  const uint64_t& chainId,
  const uint64_t& packetSize,
  const uint64_t& packetCount,
  const uint256_t& initNativeBalance,
  const uint256_t& txNativeBalance,
  const uint64_t& workerThreads,
  const std::vector<std::pair<net::ip::address_v4, uint16_t>>& httpEndpoints
) : chainOwnerPrivKey_(chainOwnerPrivKey),
    chainId_(chainId),
    packetSize_(packetSize),
    packetCount_(packetCount),
    initNativeBalance_(initNativeBalance),
    txNativeBalance_(txNativeBalance),
    workerThreads_(workerThreads),
    httpEndpoints_([&] {
      validateDimensions(packetSize, packetCount, workerThreads, initNativeBalance);
      if (httpEndpoints.size() != workerThreads) {
        throw std::invalid_argument("Expected one HTTP endpoint for each worker");
      }
      if (std::ranges::any_of(httpEndpoints, [](const auto& endpoint) { return endpoint.second == 0; })) {
        throw std::invalid_argument("HTTP endpoint ports must be positive");
      }
      return httpEndpoints;
    }()) {}


void NetworkSimulator::setup(const std::filesystem::path& keyOutput) {
  auto expected = SetupState::idle;
  if (!setupState_.compare_exchange_strong(expected, SetupState::started)) {
    throw std::logic_error("Simulator setup has already started");
  }
  std::cout << "Setting up the network simulator..." << std::endl;
  std::cout << "Creating accounts for each worker..." << std::endl;
  for (uint64_t i = 0; i < workerThreads_; i++) {
    std::vector<SimulatorAccount> accounts;
    for (uint64_t j = 0; j < packetSize_; j++) {
      Utils::randBytes(32);
      accounts.emplace_back(PrivKey(Utils::randBytes(32)));
    }
    accounts_.emplace_back(accounts);
  }

  std::cout << "Accounts created!" << std::endl;
  if (!keyOutput.empty()) exportWorkerKeys(keyOutput, accounts_);

  std::cout << "Creating the necessary transactions from the chain owner to the workers accounts..." << std::endl;
  std::vector<std::vector<std::string>> packets;

  // Using only the chainOwnerAccount for now is extremely inefficient as only one transaction (one nonce) can be created at a time from each account.
  // We must prepare packets in multiples of 2 using the accounts_ themselves.
  // For this we need to calculate the balance for each packet (initNativeBalance_ * packetSize_ * workerThreads_) and then
  // Half the value for each packet
  // Example:
  // Init balance: 1000000000000000000
  // 100 Total accounts
  // First packet  TxValue:  1000000000000000000:   ChainOwner -> Account001
  // Second Packet TxValue:  500000000000000000:    ChainOwner -> Account002 | Account001 -> Account003
  // Third Packet: TxValue:  250000000000000000:    ChainOwner -> Account004 | Account001 -> Account005 | Account002 -> Account006 | Account003 -> Account007
  // Fourth Packet: TxValue: 125000000000000000:    ChainOwner -> Account008 | Account001 -> Account009 | Account002 -> Account010 | Account003 -> Account011
  //                                             |  Account004 -> Account012 | Account005 -> Account013 | Account006 -> Account014 | Account007 -> Account015
  // And so on... Until we fill all 100 accounts

  {
    // Reference wrapper so we can modify the nonce of the accounts within the accounts_ vector
    // each of the vector inside accounts_ will be passed to a SimulatorWorker instance when run() is called
    std::vector<std::reference_wrapper<SimulatorAccount>> allAccounts;
    for (auto& accounts : accounts_) {
      for (auto& account : accounts) {
        allAccounts.emplace_back(account);
      }
    }
    std::vector<SimulatorAccount> chainOwnerAccount = { SimulatorAccount(this->chainOwnerPrivKey_) };
    uint256_t txValue = initNativeBalance_ * packetSize_ * workerThreads_;
    std::vector<std::reference_wrapper<SimulatorAccount>> createTxAccounts;
    createTxAccounts.emplace_back(chainOwnerAccount[0]);

    uint64_t currentTo = 0;
    while (currentTo < allAccounts.size()) {
      std::vector<std::string> packet;
      auto currentCreateTxAccounts = createTxAccounts;
      for (auto& account : currentCreateTxAccounts) {
        if (currentTo >= allAccounts.size()) {
          break;
        }
        packet.emplace_back(
          makeRequestMethod("eth_sendRawTransaction",
            json::array({Hex::fromBytes(
              TxBlock(
                allAccounts[currentTo].get().address,
                account.get().address,
                {},
                this->chainId_,
                account.get().nonce,
                txValue,
                0,
                FeeProfile::price,
                21000,
                account.get().privKey).rlpSerialize()
              ,true).forRPC()})));
        createTxAccounts.emplace_back(allAccounts[currentTo]);
        ++account.get().nonce;
        ++currentTo;
      }
      txValue = txValue / 2;
      packets.emplace_back(packet);
    }
  }

  std::cout << "Transactions created!" << std::endl;
  std::cout << "Sending the transactions to the HTTP endpoints..." << std::endl;
  HTTPSyncClient client(
    httpEndpoints_[0].first.to_string(),
    std::to_string(httpEndpoints_[0].second)
  );
  uint64_t totalPackets = 0;

  for (const auto& packet : packets) {
    totalPackets += packet.size();
  }

  std::cout << "Sending setup transactions (total of " << totalPackets << " txs)..." << std::endl;
  for (const auto& packet : packets) {
    auto startTime = std::chrono::high_resolution_clock::now();
    std::cout << "Sending " << packet.size() << " txs..." << std::endl;
    auto packetHash = SimulatorWorker::sendTransactions(packet, client);
    std::this_thread::sleep_for(std::chrono::microseconds(500));
    std::cout << "Confirming " << packetHash.size() << " txs..." << std::endl;
    SimulatorWorker::confirmTransactions(packetHash, client);
    auto endTime = std::chrono::high_resolution_clock::now();
    std::cout << "Time taken: " << std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count() << " ms" << std::endl;
  }
  setupState_ = SetupState::ready;
  std::cout << "Setup complete!" << std::endl;
}

void NetworkSimulator::run() {
  if (setupState_ != SetupState::ready) {
    throw std::logic_error("Simulator funding has not completed");
  }
  std::vector<std::unique_ptr<SimulatorWorker>> workers;
  std::cout << "Creating worker threads..." << std::endl;
  for (uint64_t i = 0; i < workerThreads_; i++) {
    workers.emplace_back(std::make_unique<SimulatorWorker>(
        httpEndpoints_[i],
        accounts_[i],
        chainId_,
        txNativeBalance_
        )
    );
  }

  std::cout << "Starting worker threads..." << std::endl;
  for (auto& worker : workers) {
    worker->run();
  }

  uint64_t totalSentPackets = 0;
  const auto maxPackets = std::numeric_limits<uint64_t>::max() / packetSize_;
  while (totalSentPackets < this->packetCount_) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    totalSentPackets = 0;
    uint64_t totalTransactionCreationTime = 0;
    uint64_t totalTransactionSendTime = 0;
    uint64_t totalTransactionConfirmTime = 0;
    for (uint64_t i = 0; i < workerThreads_; i++) {
      std::cout << "Worker " << i << " - Create: " << workers[i]->getCreateTransactionTime() << " ms, Send: " << workers[i]->getSendTransactionTime() << " ms, Confirm: " << workers[i]->getConfirmTransactionTime() << " ms" << std::endl;
      totalTransactionCreationTime += workers[i]->getCreateTransactionTime();
      totalTransactionSendTime += workers[i]->getSendTransactionTime();
      totalTransactionConfirmTime += workers[i]->getConfirmTransactionTime();
      totalSentPackets += std::min(workers[i]->getTotalSentPackets(), maxPackets - totalSentPackets);
    }
    std::cout << "Average - Create: " << totalTransactionCreationTime / workerThreads_ << " ms, Send: " << totalTransactionSendTime / workerThreads_ << " ms, Confirm: " << totalTransactionConfirmTime / workerThreads_ << " ms" << std::endl;
    std::cout << "Total transactions sent: " << totalSentPackets * packetSize_ << std::endl;
  }

  std::cout << "Packet count reached! Stopping worker threads..." << std::endl;
  for (auto& worker : workers) {
    worker->stop();
  }
}
