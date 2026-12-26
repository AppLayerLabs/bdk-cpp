#include "simulatorworker.h"

#include "core/feeprofile.h"

namespace {

bool matchesTransactionHash(const json& value, const Hash& expected) {
  if (!value.is_string()) return false;
  const auto& text = value.get_ref<const std::string&>();
  return text.size() == 2 + 2 * HASH_SIZE && Hex::isValid(text, true) &&
         Hash(Hex::toBytes(text)) == expected;
}

} // namespace

SimulatorWorker::SimulatorWorker(
  const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint,
  const std::vector<SimulatorAccount>& accounts, const uint64_t& chainId, const uint256_t& txNativeBalance
) : client_(httpEndpoint.first.to_string(), std::to_string(httpEndpoint.second)),
    httpEndpoint_(httpEndpoint),
    accounts_(accounts),
    chainId_(chainId),
    txNativeBalance_(txNativeBalance) {}


/// Create a number of transactions based on the number of accounts
std::vector<TxBlock> SimulatorWorker::createTransactions(std::vector<SimulatorAccount>& accounts,
                               const uint256_t& txNativeBalance,
                               const uint64_t& chainId,
                               const Address& to) {
  std::vector<TxBlock> packet;
  packet.reserve(accounts.size());
  for (auto& account : accounts) {
    packet.emplace_back(to, account.address, Bytes{}, chainId, account.nonce, txNativeBalance,
                        0, FeeProfile::price, simulatorTransferGas, account.privKey);
    ++account.nonce;
  }
  return packet;
}

/// Send transactions to the HTTP endpoint
std::vector<std::pair<Hash, bool>> SimulatorWorker::sendTransactions(const std::vector<TxBlock>& packet,
                                                           HTTPSyncClient& client) {
  std::vector<std::pair<Hash, bool>> packetHashes;
  packetHashes.reserve(packet.size());
  for (const auto& tx : packet) {
    const auto request = makeRequestMethod("eth_sendRawTransaction",
      json::array({Hex::fromBytes(tx.rlpSerialize(), true).forRPC()}));
    const auto response = json::parse(client.makeHTTPRequest(request));
    if (response.contains("error")) {
      throw std::runtime_error("Error while sending transactions: " + response.dump());
    }
    const auto result = response.find("result");
    if (result == response.end() || !matchesTransactionHash(*result, tx.hash())) {
      throw std::runtime_error("Submission hash does not match the signed transaction");
    }
    packetHashes.emplace_back(tx.hash(), false);
  }
  return packetHashes;
}

/// Wait for all transactions to be confirmed
void SimulatorWorker::confirmTransactions(std::vector<std::pair<Hash, bool>>& packetHashes,
                                HTTPSyncClient& client) {
  for (auto& [hash, confirmed] : packetHashes) {
    const auto hashText = hash.hex(true).get();
    while (!confirmed) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
      const auto request = makeRequestMethod("eth_getTransactionReceipt", json::array({hashText}));
      const auto response = json::parse(client.makeHTTPRequest(request));
      const auto receipt = response.find("result");
      if (response.contains("error") || receipt == response.end()) {
        throw std::runtime_error("Error while confirming transaction " + hashText + ": " + response.dump());
      }
      if (receipt->is_null()) continue;
      const auto receiptHash = receipt->find("transactionHash");
      const auto status = receipt->find("status");
      if (receiptHash == receipt->end() || !matchesTransactionHash(*receiptHash, hash)) {
        throw std::runtime_error("Receipt hash does not match transaction " + hashText);
      }
      if (status == receipt->end() || *status != "0x1") {
        throw std::runtime_error("Error while confirming transaction " + hashText + ": " + response.dump());
      }
      confirmed = true;
    }
  }
}

void SimulatorWorker::work() {
  while (!this->stop_)
  {
    auto createTxStartTime = std::chrono::high_resolution_clock::now();
    this->packet_ = createTransactions(this->accounts_, this->txNativeBalance_, this->chainId_, this->accounts_[0].address);
    auto createTxEndTime = std::chrono::high_resolution_clock::now();
    this->createTransactionTime_ = std::chrono::duration_cast<std::chrono::milliseconds>(createTxEndTime - createTxStartTime).count();
    auto sendTxStartTime = std::chrono::high_resolution_clock::now();
    this->packetHashes_ = sendTransactions(this->packet_, this->client_);
    auto sendTxEndTime = std::chrono::high_resolution_clock::now();
    this->sendTransactionTime_ = std::chrono::duration_cast<std::chrono::milliseconds>(sendTxEndTime - sendTxStartTime).count();
    auto confirmTxStartTime = std::chrono::high_resolution_clock::now();
    confirmTransactions(this->packetHashes_, this->client_);
    auto confirmTxEndTime = std::chrono::high_resolution_clock::now();
    this->confirmTransactionTime_ = std::chrono::duration_cast<std::chrono::milliseconds>(confirmTxEndTime - confirmTxStartTime).count();
    this->packet_.clear();
    this->packetHashes_.clear();
    ++totalSentPackets_;
  }
}

void SimulatorWorker::stop() {
  this->stop_ = true;
  this->workerThread_.join();
}

void SimulatorWorker::run() {
  this->stop_ = false;
  this->confirmTransactionTime_ = 0;
  this->createTransactionTime_ = 0;
  this->sendTransactionTime_ = 0;
  this->workerThread_ = std::thread(&SimulatorWorker::work, this);
}
