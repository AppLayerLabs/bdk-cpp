#include "faucetmanager.h"

#include "core/feeprofile.h"
#include "SQLiteCpp/SQLiteCpp.h"

#include <cassert>
#include <charconv>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sys/file.h>
#include <unistd.h>

namespace {

constexpr uint64_t dripAmount = 1'000'000'000'000'000'000;

template <typename T>
std::string makeRequestMethod(const std::string& method, const T& params) {
  return json({
    {"jsonrpc", "2.0"},
    {"id", 1},
    {"method", method},
    {"params", params}
  }).dump();
}

json rpcResult(const std::string& body) {
  const auto response = json::parse(body, nullptr, false);
  if (!response.is_object() || response.value("id", json()) != 1 ||
      response.contains("error") || !response.contains("result")) {
    throw std::runtime_error("Upstream RPC did not return a result");
  }
  return response.at("result");
}

uint64_t readNonce(const json& quantity) {
  const auto& hex = quantity.get_ref<const std::string&>();
  uint64_t nonce = 0;
  if (!hex.starts_with("0x") || hex.size() == 2) throw std::runtime_error("Invalid upstream nonce");
  const auto [end, error] = std::from_chars(hex.data() + 2, hex.data() + hex.size(), nonce, 16);
  if (error != std::errc() || end != hex.data() + hex.size()) throw std::runtime_error("Invalid upstream nonce");
  return nonce;
}

Hash readHash(const json& result) {
  const auto& hex = result.get_ref<const std::string&>();
  if (hex.size() != 66 || !hex.starts_with("0x") || !Hex::isValid(hex, true)) {
    throw std::runtime_error("Invalid upstream transaction hash");
  }
  return Hash(Hex::toBytes(hex));
}

std::string nonceRequest(const Address& account) {
  return makeRequestMethod("eth_getTransactionCount", json::array({account.hex(true).get(), "latest"}));
}

class JournalLock {
public:
  explicit JournalLock(const std::filesystem::path& path)
    : fd_(::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)) {
    if (fd_ < 0) throw std::runtime_error("Cannot open faucet nonce journal");
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      ::close(fd_);
      throw std::runtime_error("Cannot lock faucet nonce journal");
    }
  }

  ~JournalLock() { ::close(fd_); }
  JournalLock(const JournalLock&) = delete;
  JournalLock& operator=(const JournalLock&) = delete;

private:
  int fd_;
};

} // namespace

namespace Faucet {
  class NonceJournal {
  public:
    NonceJournal(const std::filesystem::path& path, uint64_t chainId)
      : lock_(path), database_(path.string(), SQLite::OPEN_READWRITE), chainId_(std::to_string(chainId)) {
      {
        SQLite::Statement mode(database_, "PRAGMA journal_mode=DELETE");
        if (!mode.executeStep() || mode.getColumn(0).getString() != "delete") {
          throw std::runtime_error("Cannot enable rollback-journal mode for faucet nonces");
        }
      }
      // EXTRA also syncs the directory after deleting the rollback journal.
      // A send can start only after its nonce reservation reaches that commit.
      database_.exec("PRAGMA synchronous=EXTRA");
      {
        SQLite::Statement sync(database_, "PRAGMA synchronous");
        if (!sync.executeStep() || sync.getColumn(0).getInt() != 3) {
          throw std::runtime_error("Cannot enable durable faucet nonce commits");
        }
      }
      database_.exec("CREATE TABLE IF NOT EXISTS inflight ("
                     "chain TEXT NOT NULL, sender TEXT NOT NULL, nonce TEXT NOT NULL, "
                     "recipient TEXT NOT NULL, hash TEXT NOT NULL, PRIMARY KEY (chain, sender))");
    }

    bool restore(WorkerAccount& account) {
      SQLite::Statement query(database_, "SELECT nonce, recipient, hash FROM inflight WHERE chain = ? AND sender = ?");
      query.bind(1, chainId_);
      query.bind(2, account.address.hex(true).get());
      if (!query.executeStep()) return false;
      account.nonce = readNonce(json(query.getColumn(0).getString()));
      account.drip.emplace(WorkerAccount::Drip{
        Address(Hex::toBytes(query.getColumn(1).getString())),
        Hash(Hex::toBytes(query.getColumn(2).getString()))
      });
      return true;
    }

    void record(const WorkerAccount& account, const Address& recipient, const Hash& hash) {
      SQLite::Statement insert(database_, "INSERT INTO inflight (chain, sender, nonce, recipient, hash) VALUES (?, ?, ?, ?, ?)");
      insert.bind(1, chainId_);
      insert.bind(2, account.address.hex(true).get());
      insert.bind(3, Hex::fromBytes(Utils::uintToBytes(account.nonce), true).forRPC());
      insert.bind(4, recipient.hex(true).get());
      insert.bind(5, hash.hex(true).get());
      insert.exec();
    }

    void clear(const Address& sender, const Hash& hash) {
      SQLite::Statement erase(database_, "DELETE FROM inflight WHERE chain = ? AND sender = ? AND hash = ?");
      erase.bind(1, chainId_);
      erase.bind(2, sender.hex(true).get());
      erase.bind(3, hash.hex(true).get());
      if (erase.exec() != 1) throw std::runtime_error("Outstanding faucet nonce record is missing");
    }

  private:
    JournalLock lock_;
    SQLite::Database database_;
    const std::string chainId_;
  };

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

  void DripQueue::restoreInFlight(std::size_t count) {
    std::lock_guard lock(mutex_);
    if (count > maxPending - pending_.size() - inFlight_) {
      throw std::runtime_error("Faucet nonce journal exceeds the outstanding-work limit");
    }
    inFlight_ += count;
  }

  void DripQueue::complete(std::size_t count) {
    std::lock_guard lock(mutex_);
    assert(count <= inFlight_);
    inFlight_ -= count;
  }

  FaucetWorker::~FaucetWorker() noexcept {
    if (!this->runFuture_.valid()) return;
    this->interrupt();
    this->runFuture_.wait();
  }

  void FaucetWorker::interrupt() noexcept {
    this->stop_ = true;
    std::lock_guard lock(this->clientMutex_);
    if (this->client_) this->client_->interrupt();
  }

  json FaucetWorker::request(const std::string& body) {
    std::shared_ptr<HTTPSyncClient> client;
    {
      std::lock_guard lock(this->clientMutex_);
      if (this->stop_) throw std::runtime_error("Faucet worker is stopping");
      client = this->client_;
    }
    if (!client) {
      client = std::make_shared<HTTPSyncClient>(
        tcp::endpoint(this->endpoint_.first, this->endpoint_.second), connectTimeout_);
      std::lock_guard lock(this->clientMutex_);
      if (this->stop_) throw std::runtime_error("Faucet worker is stopping");
      this->client_ = client;
    }

    std::string response;
    try {
      response = client->makeHTTPRequest(body);
    } catch (...) {
      std::lock_guard lock(this->clientMutex_);
      this->client_.reset();
      throw;
    }
    return rpcResult(response);
  }

  void FaucetWorker::advance(WorkerAccount& account) {
    if (!account.drip) {
      const auto batch = this->manager_.dripQueue_.takeBatch(1);
      if (batch.empty()) return;
      account.drip.emplace(WorkerAccount::Drip{batch.front(), std::nullopt});
    }

    auto& drip = *account.drip;
    if (!drip.hash) {
      if (account.nonce == std::numeric_limits<uint64_t>::max()) {
        throw std::runtime_error("Faucet signing account nonce is exhausted");
      }
      const TxBlock tx(std::optional<Address>(drip.recipient), account.address, {}, this->manager_.chainId_,
                       account.nonce, dripAmount, 0, FeeProfile::price, 21'000, account.privKey);
      const auto packet = makeRequestMethod("eth_sendRawTransaction",
        json::array({Hex::fromBytes(tx.rlpSerialize(), true).get()}));

      // Record the expected hash before the request can reach the node. A lost
      // response or a restart leaves the same signer assigned to this hash.
      this->manager_.journal_->record(account, drip.recipient, tx.hash());
      drip.hash = tx.hash();
      const auto reply = this->request(packet);
      if (readHash(reply) != *drip.hash) {
        throw std::runtime_error("Faucet submission acknowledged a different transaction");
      }
      drip.sendAcknowledged = true;
      LOGINFO("Faucet drip pending for recipient " + drip.recipient.hex(true).get() +
              " with transaction " + drip.hash->hex(true).get());
      return;
    }

    const auto receipt = this->request(makeRequestMethod("eth_getTransactionReceipt",
      json::array({drip.hash->hex(true).get()})));
    if (receipt.is_null()) return;
    if (readHash(receipt.at("transactionHash")) != *drip.hash) {
      throw std::runtime_error("Faucet receipt has a different transaction hash");
    }
    const auto status = receipt.at("status").get<std::string>();
    if (status != "0x1" && status != "0x0") throw std::runtime_error("Invalid faucet receipt status");
    const auto nonce = readNonce(this->request(nonceRequest(account.address)));
    if (nonce <= account.nonce) throw std::runtime_error("Faucet receipt nonce has not advanced");

    const auto description = "Faucet drip to " + drip.recipient.hex(true).get() +
      " with transaction " + drip.hash->hex(true).get();
    this->manager_.journal_->clear(account.address, *drip.hash);
    account.nonce = nonce;
    account.drip.reset();
    this->manager_.dripQueue_.complete(1);
    if (status == "0x0") {
      LOGERRORP(description + " failed");
    } else {
      LOGINFO(description + " confirmed");
    }
  }

  bool FaucetWorker::run() {
    while (!this->stop_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (!this->manager_.journal_) continue;
      for (auto& account : this->manager_.faucetWorkers_) {
        if (this->stop_) break;
        try {
          this->advance(account);
        } catch (const std::exception& error) {
          if (this->stop_ || (account.drip && account.drip->errorReported)) continue;
          if (account.drip) account.drip->errorReported = true;
          const auto phase = !account.drip || !account.drip->hash ? "preparing drip"
            : account.drip->sendAcknowledged ? "reconciling acknowledged transaction" : "reconciling uncertain submission";
          auto description = std::string("Faucet ") + phase + " for signer " + account.address.hex(true).get();
          if (account.drip) {
            description += " and recipient " + account.drip->recipient.hex(true).get();
            if (account.drip->hash) description += " with transaction " + account.drip->hash->hex(true).get();
          }
          LOGERRORP(description + ". " + error.what());
        }
      }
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
    this->interrupt();
    this->runFuture_.get();
    std::lock_guard lock(this->clientMutex_);
    this->client_.reset();
  }

  Manager::Manager(const std::vector<WorkerAccount>& faucetWorkers, const uint64_t& chainId,
                   const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint, const uint16_t& port,
                   std::filesystem::path nonceJournalPath)
    : faucetWorkers_(faucetWorkers),
      chainId_(chainId),
      server_(port, *this),
      httpEndpoint_(httpEndpoint),
      port_(port),
      nonceJournalPath_(std::move(nonceJournalPath)),
      faucetWorker_(*this, httpEndpoint) {}

  Manager::~Manager() = default;

  std::string Manager::makeDripToAddress(const Address& address) {
    return makeRequestMethod("dripToAddress", json::array({address.hex(true).get()}));
  }

  void Manager::setup() {
    if (this->journal_) throw std::runtime_error("Faucet manager is already set up");
    auto journal = std::make_unique<NonceJournal>(this->nonceJournalPath_, this->chainId_);
    auto workers = this->faucetWorkers_;
    std::set<std::string> signers;
    std::optional<HTTPSyncClient> client;
    std::size_t restored = 0;
    for (auto& worker : workers) {
      const auto address = worker.address.hex(true).get();
      if (!signers.insert(address).second) throw std::runtime_error("Duplicate faucet signing account");
      if (journal->restore(worker)) {
        ++restored;
        Utils::safePrint("Reconciling faucet transaction " + worker.drip->hash->hex(true).get() +
                         " for signer " + address + " and recipient " + worker.drip->recipient.hex(true).get());
        continue;
      }
      if (!client) client.emplace(this->httpEndpoint_.first.to_string(), std::to_string(this->httpEndpoint_.second));
      worker.nonce = readNonce(rpcResult(client->makeHTTPRequest(nonceRequest(worker.address))));
    }
    this->dripQueue_.restoreInFlight(restored);
    this->faucetWorkers_ = std::move(workers);
    this->journal_ = std::move(journal);
  }

  void Manager::run() {
    if (!this->journal_) throw std::runtime_error("Faucet manager must be set up before starting");
    std::cout << "Running faucet service. Acknowledgement queues work for this process." << std::endl;
    std::cout << "Reserve the signing keys for this faucet and reuse this journal on restart: "
              << this->nonceJournalPath_ << std::endl;
    this->faucetWorker_.start();
    this->server_.run();
  }

  bool Manager::dripToAddress(const Address& address) {
    return this->dripQueue_.tryPush(address);
  }
}
