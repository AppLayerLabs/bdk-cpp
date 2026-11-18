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
#include <deque>
#include <mutex>

/// Helper struct that abstracts a worker account.
struct WorkerAccount {
  const PrivKey privKey;  ///< Private key of the account.
  const Address address;  ///< Address of the account.
  uint256_t nonce;  ///< Current nonce of the account.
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
  // Forward declaration.
  class Manager;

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
    void complete(std::size_t count);
  };

  /**
   * Helper worker class for the faucet.
   * Takes bounded batches from Manager::dripQueue_ and retires them after processing.
   */
  class FaucetWorker {
    private:
      Manager& manager_; ///< Reference to the manager.
      HTTPSyncClient client_; ///< Reference to the HTTP sync client.
      std::future<bool> runFuture_; ///< Future for the run function so we know when it should stop.
      std::atomic<bool> stop_ = false; ///< Flag that tells the worker to stop.
      bool run(); ///< Start the worker loop.

    public:
      /**
       * Constructor.
       * @param manager Reference to the manager.
       * @param httpEndpoint The endpoint to operate on.
       */
      FaucetWorker(Manager& manager, const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint)
        : manager_(manager), client_(httpEndpoint.first.to_string(), std::to_string(httpEndpoint.second)) {}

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
      DripQueue dripQueue_;
      // Join the worker before destroying its queue and account state.
      FaucetWorker faucetWorker_;

    public:

      /**
       * Constructor.
       * @param faucetWorkers List of faucet worker objects.
       * @param chainId Chain ID that the faucet will operate on.
       * @param httpEndpoint Endpoint that the faucet will iterate on.
       * @param port Port that the faucet will operate on.
       */
      Manager(
        const std::vector<WorkerAccount>& faucetWorkers,
        const uint64_t& chainId,
        const std::pair<net::ip::address_v4, uint16_t>& httpEndpoint,
        const uint16_t& port
      ) : faucetWorkers_(faucetWorkers),
          chainId_(chainId),
          server_(port, *this),
          httpEndpoint_(httpEndpoint),
          port_(port),
          faucetWorker_(*this, httpEndpoint) {}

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

      /**
       * Make a new "send" transaction (eth_sendRawTransaction).
       * @param account The account to be used.
       * @param txNativeBalance The transaction native balance to be used.
       * @param chainId The chain ID to be used.
       * @param to The address to send the transaction(s) to.
       * @return The resulting json string of the eth_sendRawTransaction operation.
       */
      static std::string createTransactions(
        WorkerAccount& account, const uint256_t& txNativeBalance,
        const uint64_t& chainId, const Address& to
      );

      void setup(); ///< Setup the faucet.
      void run(); ///< Run the faucet.

      /// Enqueue a recipient and return false if the outstanding-work limit is reached.
      bool dripToAddress(const Address& address);

      friend class FaucetWorker;
  };
};

#endif  // FAUCETMANAGER_H
