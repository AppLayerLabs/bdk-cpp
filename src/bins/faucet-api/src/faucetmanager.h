/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef FAUCETMANAGER_H
#define FAUCETMANAGER_H

#include "httpserver.h"
#include "net/http/httpclient.h"
#include "utils/utils.h"
#include "utils/tx.h"
#include <boost/algorithm/string.hpp>
#include <atomic>
#include <deque>
#include <filesystem>
#include <mutex>

/// Helper struct that abstracts a worker account.
struct WorkerAccount {
  struct Drip {
    Address recipient;
    std::optional<Hash> hash;
    bool sendAcknowledged = false;
    bool errorReported = false;
  };

  const PrivKey privKey;  ///< Private key of the account.
  const Address address;  ///< Address of the account.
  uint64_t nonce;  ///< Nonce reserved by the current drip, or the next confirmed nonce.
  std::optional<Drip> drip; ///< Work assigned to this key until its receipt is reconciled.
  std::mutex inUse_;  ///< Mutex for when the account is in use.

  /**
   * Constructor.
   * @param privKey Private key of the account.
   */
  explicit WorkerAccount (const PrivKey& privKey) : privKey(privKey), address(Secp256k1::toAddress(Secp256k1::toUPub(privKey))), nonce(0) {}

  /// Copy constructor.
  WorkerAccount(const WorkerAccount& other) : privKey(other.privKey), address(other.address), nonce(other.nonce) {}
};

/// Namespace for faucet-related functionalities.
namespace Faucet {
  class Manager;
  class NonceJournal;

  /// FIFO admission and in-flight accounting for a single faucet worker.
  class DripQueue {
    std::mutex mutex_;
    std::deque<Address> pending_;
    std::size_t inFlight_ = 0;

  public:
    // 256 recipients hold 5 KiB of address payload. The same budget also
    // bounds the batch of signed requests and receipts owned by the worker.
    static constexpr std::size_t maxPending = 256;

    bool tryPush(const Address& address);
    std::vector<Address> takeBatch(std::size_t limit);
    void restoreInFlight(std::size_t count);
    void complete(std::size_t count);
  };

  /**
   * Helper worker class for the faucet.
   * Takes bounded batches from Manager::dripQueue_ and retires them after processing.
   */
  class FaucetWorker {
    private:
      static constexpr auto connectTimeout_ = std::chrono::seconds(1);
      Manager& manager_; ///< Reference to the manager.
      const std::pair<net::ip::address_v4, uint16_t> endpoint_;
      std::mutex clientMutex_; ///< Protects publication of the connection across shutdown.
      std::shared_ptr<HTTPSyncClient> client_;
      std::future<bool> runFuture_; ///< Future for the run function so we know when it should stop.
      std::atomic<bool> stop_ = false; ///< Flag that tells the worker to stop.
      bool run(); ///< Start the worker loop.
      void advance(WorkerAccount& account);
      json request(const std::string& body);
      void interrupt() noexcept;

    public:
      /**
       * Constructor.
       * @param manager Reference to the manager.
       * @param httpEndpoint The endpoint to operate on.
       */
      FaucetWorker(Manager& manager, const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint)
        : manager_(manager), endpoint_(httpEndpoint),
          client_(std::make_shared<HTTPSyncClient>(tcp::endpoint(httpEndpoint.first, httpEndpoint.second), connectTimeout_)) {}

      /// Destructor.
      ~FaucetWorker() noexcept;

      FaucetWorker(const FaucetWorker& other) = delete; ///< Copy constructor (deleted, Rule of Zero).
      FaucetWorker& operator=(const FaucetWorker& other) = delete; ///< Copy assignment operator (deleted, Rule of Zero).
      FaucetWorker(FaucetWorker&& other) = delete; ///< Move constructor (deleted, Rule of Zero).
      FaucetWorker& operator=(FaucetWorker&& other) = delete; ///< Move assignment operator (deleted, Rule of Zero).

      void start(); ///< Start the worker.
      void stop(); ///< Stop the worker.
  };

  /// Faucet manager class.
  class Manager {
    private:
      std::vector<WorkerAccount> faucetWorkers_;  ///< List of worker objects.
      const uint64_t chainId_;  ///<  CHain ID that the faucet is operating on.
      HTTPServer server_; ///< HTTP server object.
      const std::pair<net::ip::address_v4, uint16_t> httpEndpoint_; ///< HTTP endpoint to be used for the client
      const uint16_t port_; ///< Port to be used for the server
      const std::filesystem::path nonceJournalPath_;
      DripQueue dripQueue_;
      std::unique_ptr<NonceJournal> journal_;
      // Join the worker before destroying its queue and account state.
      FaucetWorker faucetWorker_;

    public:

      /**
       * Constructor.
       * @param faucetWorkers List of faucet worker objects.
       * @param chainId Chain ID that the faucet will operate on.
       * @param httpEndpoint Endpoint that the faucet will iterate on.
       * @param port Port that the faucet will operate on.
       * @param nonceJournalPath Local state for exclusive signer keys. Reopen the same journal on restart.
       */
      Manager(
        const std::vector<WorkerAccount>& faucetWorkers,
        const uint64_t& chainId,
        const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint,
        const uint16_t& port,
        std::filesystem::path nonceJournalPath = "faucet-inflight.sqlite3"
      );
      ~Manager();

      Manager(const Manager& other) = delete; ///< Copy constructor (deleted, Rule of Zero).
      Manager& operator=(const Manager& other) = delete; ///< Copy assignment operator (deleted, Rule of Zero).
      Manager(Manager&& other) = delete; ///< Move constructor (deleted, Rule of Zero).
      Manager& operator=(Manager&& other) = delete; ///< Move assignment operator (deleted, Rule of Zero).

      /**
       * Request a drip to a given address.
       * @param address The address to drip into.
       * @return A string containing the result of the drip request.
       */
      static std::string makeDripToAddress(const Address& address);

      void setup(); ///< Setup the faucet.
      void run(); ///< Run the faucet.

      /// Admit to the current process queue. Unsent acknowledgements expire on process exit.
      /// Return false if the outstanding-work limit is reached.
      bool dripToAddress(const Address& address);

      friend class FaucetWorker;
  };
};

#endif  // FAUCETMANAGER_H
