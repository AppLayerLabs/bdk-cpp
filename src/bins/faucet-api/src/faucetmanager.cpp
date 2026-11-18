#include "faucetmanager.h"

#include <cassert>

template <typename T>
std::string makeRequestMethod(const std::string& method, const T& params) {
  return json({
    {"jsonrpc", "2.0"},
    {"id", 1},
    {"method", method},
    {"params", params}
  }).dump();
}


namespace Faucet {
  bool DripQueue::tryPush(const Address& address) {
    std::lock_guard lock(mutex_);
    if (pending_.size() + inFlight_ >= maxPending) return false;
    pending_.push_back(address);
    return true;
  }

  std::vector<Address> DripQueue::takeBatch(std::size_t limit) {
    std::lock_guard lock(mutex_);
    const auto count = std::min(limit, pending_.size());
    const auto end = pending_.begin() + static_cast<std::ptrdiff_t>(count);
    std::vector<Address> batch(pending_.begin(), end);
    pending_.erase(pending_.begin(), end);
    inFlight_ += count;
    return batch;
  }

  void DripQueue::complete(std::size_t count) {
    std::lock_guard lock(mutex_);
    assert(count <= inFlight_);
    inFlight_ -= count;
  }

  FaucetWorker::~FaucetWorker() noexcept {
    if (!this->runFuture_.valid()) return;
    this->stop_ = true;
    this->client_.interrupt();
    this->runFuture_.wait();
  }

  bool FaucetWorker::run() {
    bool log = true;
    while(!this->stop_) {
      std::size_t outstanding = 0;
      try {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (this->stop_) break;
        const auto batch = this->manager_.dripQueue_.takeBatch(this->manager_.faucetWorkers_.size());
        if (batch.empty()) {
          if (log) {
            Utils::safePrint("No more addresses to drip to, sleeping for 100ms");
            log = false;
          }
          continue;
        }
        outstanding = batch.size();
        log = true;
        Utils::safePrint("Dripping to " + std::to_string(batch.size()) + " addresses");

        std::vector<std::string> sendTxPackets;
        std::vector<std::pair<Hash, bool>> sendTxHashes;
        for (std::size_t i = 0; i < batch.size(); ++i) {
          const auto& address = batch[i];
          Utils::safePrint("Dripping to address: " + address.hex(true).get());
          sendTxPackets.emplace_back(this->manager_.createTransactions(
            this->manager_.faucetWorkers_[i],
            1000000000000000000,
            this->manager_.chainId_,
            address
          ));

        }

        Utils::safePrint("Sending " + std::to_string(sendTxPackets.size()) + " faucet transactions to the network");

        for (auto& tx : sendTxPackets) {
          if (this->stop_) break;
          std::this_thread::sleep_for(std::chrono::microseconds(3));
          auto response = this->client_.makeHTTPRequest(tx);
          auto json = json::parse(response);
          if (json.contains("error")) {
            throw std::runtime_error("Error while sending transactions: sent: " + tx + " received: " + json.dump());
          }
          sendTxHashes.emplace_back(Hex::toBytes(json["result"].get<std::string>()), false);
        }

        Utils::safePrint("Confirming " + std::to_string(sendTxHashes.size()) + " faucet transactions to the network");

        for (std::size_t i = 0; i < sendTxHashes.size() && !this->stop_; ++i) {
          while (!sendTxHashes[i].second && !this->stop_) {
            std::this_thread::sleep_for(std::chrono::microseconds(3));
            auto response = this->client_.makeHTTPRequest(makeRequestMethod("eth_getTransactionReceipt", json::array({sendTxHashes[i].first.hex(true).get()})));
            auto json = json::parse(response);
            if (json.contains("error")) {
              throw std::runtime_error("Error while confirming transactions: sent: " + sendTxHashes[i].first.hex(true).get() + " received: " + json.dump());
            }
            if (json["result"].is_null()) {
              continue;
            }
            sendTxHashes[i].second = true;
            this->manager_.faucetWorkers_[i].nonce += 1;
            this->manager_.dripQueue_.complete(1);
            --outstanding;
          }
        }
        // Update nonce
      } catch (const std::exception& e) {
        this->manager_.dripQueue_.complete(outstanding);
        LOGERRORP(std::string("Error while processing dripToAddress: ") + e.what());
        continue;
      }
      if (outstanding != 0) this->manager_.dripQueue_.complete(outstanding);
    }
    return true;
  }

  void FaucetWorker::start() {
    if (this->runFuture_.valid()) {
      throw std::runtime_error("FaucetWorker already running");
    }
    this->stop_ = false;
    this->runFuture_ = std::async(std::launch::async, &FaucetWorker::run, this);
  }

  void FaucetWorker::stop() {
    if (!this->runFuture_.valid()) {
      throw std::runtime_error("FaucetWorker not running");
    }
    this->stop_ = true;
    this->runFuture_.get();
  }



  std::string Manager::makeDripToAddress(const Address& address) {
    return makeRequestMethod("dripToAddress", json::array({address.hex(true).get()}));
  }

  void Manager::setup() {
    std::cout << "Setting up the faucet manager" << std::endl;
    std::cout << "Requesting nonces from the network" << std::endl;

    for (auto& worker : this->faucetWorkers_) {
      HTTPSyncClient client(this->httpEndpoint_.first.to_string(), std::to_string(this->httpEndpoint_.second));
      auto response = client.makeHTTPRequest(makeRequestMethod("eth_getTransactionCount", json::array({worker.address.hex(true).get(), "latest"})));
      auto json = json::parse(response);
      if (json.contains("error")) {
        throw std::runtime_error("Error while getting nonce: " + response);
      }
      worker.nonce = Hex(json["result"].get<std::string>()).getUint();
    }
    std::cout << "Nonces received!" << std::endl;
  }

  void Manager::run() {
    std::cout << "Running faucet service..." << std::endl;
    this->faucetWorker_.start();
    this->server_.run();
  }


  std::string Manager::createTransactions(WorkerAccount& account,
                               const uint256_t& txNativeBalance,
                               const uint64_t& chainId,
                               const Address& to) {
      return makeRequestMethod("eth_sendRawTransaction",
          json::array({Hex::fromBytes(
            TxBlock(
              to,
              account.address,
              {},
              chainId,
              account.nonce,
              txNativeBalance,
              1000000000,
              1000000000,
              21000,
              account.privKey).rlpSerialize()
            ,true).forRPC()}));
  }

  bool Manager::dripToAddress(const Address& address) {
    return this->dripQueue_.tryPush(address);
  }
}
