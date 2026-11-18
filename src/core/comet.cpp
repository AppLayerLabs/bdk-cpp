#include <sys/socket.h>
#include <optional>
/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "comet.h"

#include "../libs/toml.hpp"
#include "../libs/base64.hpp"

#include "../utils/utils.h"
#include "../utils/dynamicexception.h"

#include "../net/abci/abciserver.h"
#include "../net/abci/abcihandler.h"
#if defined(BUILD_TESTS)
#include "../net/abci/abcinetserver.h"
#include "../net/abci/abcinetsession.h"
#endif

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/beast/websocket.hpp>

#include <cryptopp/sha.h>
#include <cryptopp/ripemd.h>
#include <cryptopp/cryptlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/*
  NOTE: CometBFT keys

  There is only one public key type for validators and it is hard-coded in the Comet driver.
  The cometbft genesis.json file should have "tendermint/PubKeySecp256k1" as the only public
  key type for validators, whose equivalent in ABCI parlance is the "secp256k1" string below.
  Node keys (for network P2P-node IDs) are still Ed25519.

  NOTE: CometBFT addresses

  We cannot use CometBFT addresses (like the proposer address) as drop-in to Eth addresses.
  Although they are both using a Secp256k1 public key as the starting point, the address
  derivation scheme for CometBFT and Eth differs.

  In some docs it says the CometBFT address is just sha256(pubkey) truncated to 20 bytes,
  but it's actually:
    address = RIPEMD160(SHA256(pubkey))
  as verified by the CometBootTest unit test.
*/
#define COMET_PUB_KEY_TYPE "secp256k1"

/// Use our modified version of cometbft that uses sha3 for Tx hash and TxKey
#define COMETBFT_EXECUTABLE "cometbft-bdk"

// ---------------------------------------------------------------------------------------
// WebsocketRPCConnection class
// ---------------------------------------------------------------------------------------

/**
 * Create a compliant JSON-RPC object with the given error message.
 * @param message The error message.
 */
json rpcMakeInternalError(const std::string& message) {
  return {
    {"jsonrpc", "2.0"},
    {"error",
      {
        {"code", 1000},
        {"message", message}
      }
    },
    {"id", nullptr}
  };
}

/**
 * One reusable websocket JSON-RPC connection to a cometbft process. Keeps track of JSON-RPC requests and responses.
 * NOTE: This class is thread-safe.
 * NOTE: This uses the same io_context for multiple RPC connections; as usual with ASIO, this can cause (i) completion handler
 * cancellation from the previous connection to overlap with the new connection, and (ii) pending completion handlers to revive
 * in the new connection. For (i) we just drop the only handler that matters -- the read handler -- when the operation is
 * cancelled, since the new connection will post a new one. For (ii) we do not care at all since it's the same connection with
 * the same process always, and we can safely assume that the handlers that matter -- calls to 'cometbft start' -- will always
 * land in the same process and run mode -- 'cometbft start'. Calls to 'cometbft inspect' should all be synchronous anyway
 * (since that's a diagnostic mode) and won't result in cancelled/leftover handlers upon close of the inspect RPC conection.
 * NOTE: Even (2,4,6,..) JSON-RPC request IDs are used for async RPC calls, and odd IDs (1,3,5,..) are used for sync calls.
 * This allows the RPC response read handler to know whether it should place the response in rpcAsyncResponseMap_ or
 * rpcSyncResponseMap_, which is needed because sync responses don't pair with rpcAsyncSent_ elements. Splitting the request ID
 * space at say 2^64/2 would just generate large IDs that are unreadable and use more space in plaintext.
 * @tparam T Type of the custom data element stored with every in-flight JSON-RPC request (a std::variant is useful here).
 *
 * FIXME: Need to fix utils/logger.h instance logging macros (LOGxxx) to work in template classes like WebsocketRPCConnection.
 *        (Or replace the current logger macros with something better).
 */
#if defined(BUILD_TESTS)
namespace CometTesting {
  std::mutex syncTraceMutex;
  bool syncTraceEnabled=false;
  json syncTrace=json::array();
  void beginSyncTraceForTest() {std::lock_guard lock(syncTraceMutex);syncTrace=json::array();syncTraceEnabled=true;}
  json endSyncTraceForTest() {std::lock_guard lock(syncTraceMutex);syncTraceEnabled=false;return syncTrace;}
}
#endif

template <typename T>
class WebsocketRPCConnection : public Log::LogicalLocationProvider {
  protected:
    const std::string instanceIdStr_; ///< Identifier for logging
    std::atomic<int> rpcServerPort_ = 0; ///< Configured localhost RPC port to connect to.
    std::atomic<uint64_t> rpcRequestIdCounter_ = 0; ///< JSON-RPC request ID generator.

    std::mutex rpcStopMutex_; ///< Mutex for rpcStop_
    bool rpcStop_ = false; ///< Flag used to temporarily hold RPC calls so pending request responses can be flushed before stopping/rebooting the connection

    std::mutex rpcStateMutex_; ///< Mutex that serializes all method calls involving communication.
    bool rpcRunning_ = false; ///< Flag to manage the RPC connection lifecycle (access only while holding rpcStateMutex_).
    std::atomic<bool> rpcFailed_ = false; ///< Error flag raised by failures in I/O handlers (must be atomic since it is set in the read handler).

    std::unique_ptr<boost::beast::websocket::stream<boost::asio::ip::tcp::socket>> rpcWs_; ///< RPC websocket connection (guarantees async_read whole messages).
    boost::asio::io_context rpcIoc_; ///< io_context for the websocket connection.
    boost::asio::strand<boost::asio::io_context::executor_type> rpcStrand_{rpcIoc_.get_executor()}; ///< Strand to serialize read/write operations.
    std::thread rpcThread_; ///< Thread for rpcIoc_.run() (async RPC responses read loop).
    boost::beast::flat_buffer rpcReadBuffer_; ///< Buffer for reading all RPC responses (serialized/protected by rpcStrand_), retains size of largest message.

    std::mutex rpcAsyncSentMutex_; ///< mutex to protect rpcAsyncSent_.
    std::map<uint64_t, T> rpcAsyncSent_; ///< Map of JSON-RPC request id to application object that models the request.
    std::mutex rpcAsyncResponseMapMutex_; ///< Mutex to protect all access to rpcAsyncResponseMap_.
    std::unordered_map<uint64_t, json> rpcAsyncResponseMap_; ///< Map of request ID to response object, if any received, for rpc async calls
    std::condition_variable rpcAsyncResponseCv_; ///< Condition variable to notify client of incoming async response.

    std::mutex rpcSyncResponseMapMutex_; ///< Mutex to protect all access to rpcSyncResponseMap_.
    std::unordered_map<uint64_t, std::promise<json>> rpcSyncResponseMap_; ///< Map of request ID to promise of response object for rpc sync calls.

    static constexpr uint64_t FIRST_DUMMY_REQUEST_ID = 0xFFFFFFFF00000000; ///< Large async request ID range for dummy async requests.
    uint64_t dummyRequestIdGenerator_ = FIRST_DUMMY_REQUEST_ID; ///< Dummy request ID generator.
#if defined(BUILD_TESTS)
    std::function<void(uint64_t)> syncPublishedForTest_;
    std::function<void(uint64_t,bool)> syncObservedForTest_;
    std::function<void()> beforePostForTest_,beforeWriteForTest_;
    std::function<void()> beforeRearmForTest_,beforeResetJoinForTest_;
    std::function<void()> beforeStoppedWriteForTest_,beforeStreamDestroyForTest_;
    std::atomic<unsigned> pendingReadsForTest_{0};
#endif


    /**
     * Helper to set a JSON-RPC response to the correct map.
     * @param requestId ID of the request (even=async, odd=sync).
     * @param response The JSON-RPC response to the request.
     */
    void rpcSetResponse(const uint64_t requestId, const json& response);

    /**
     * Schedule a read task.
     * NOTE: The caller must have locked rpcStateMutex_.
     */
    void rpcAsyncRead();

    /**
     * Handle a read message and schedule the next read task if no error.
     */
    void rpcHandleAsyncRead(boost::system::error_code ec, std::size_t);

    /**
     * Cancel all rpcAsyncCall() JSON-RPC requests in flight by assigning them
     * a JSON-RPC response with the given error message.
     * @param errorMessage The JSON-RPC error message to use for the cancelled RPCs.
     */
    void rpcCancelAllAsyncRequests(const std::string& errorMessage);
    void rpcCancelAllSyncRequests(const std::string& errorMessage);

    /**
     * Start the persisted rpcSocket_ connection to the cometbft process_.
     * NOTE: Caller owns stateLock and the lifecycle gate (rpcStopMutex_).
     * @param port Localhost TCP listen port to connect to (-1 to use previously given port number).
     * @return `true` if the connection was established or is already established, `false` if failed to
     * connect or can't connect (e.g. RPC port number is not yet known).
     */
    bool rpcDoStart(std::unique_lock<std::mutex>& stateLock, int rpcPort = -1);

    /**
     * Stop the websocket connection to the cometbft process_ (if there is one).
     * NOTE: Caller owns stateLock and the lifecycle gate.
     */
    void rpcDoStop(std::unique_lock<std::mutex>& stateLock);

    /**
     * Actually stops the websocket (called by rpcDoStop() and rpcDoStart()).
     * NOTE: Caller owns stateLock and the lifecycle gate; reset temporarily unlocks stateLock.
     */
    void rpcDoReset(std::unique_lock<std::mutex>& stateLock);

    /**
     * Back-end to rpcAsyncCall() and rpcSyncCall(). Generates an odd or even JSON-RPC request ID depending
     * on what the caller is (sync vs async).
     * NOTE: The caller must have locked rpcStateMutex_.
     * @param method RPC method name to call.
     * @param params Parameters to pass to the RPC method.
     * @param requestData If an async RPC call, the application data that is needed to generate the json
     * rpc request call and that the application may want to return to its own client layer in its own
     * RPC call-result callback (*must not* be T{}). If a sync call, this *must be* T{}.
     * @return The requestId (can be passed to rpcGetSyncResponse() later) if successful, or 0 on error.
     */
    uint64_t rpcDoCall(const std::string& method, const json& params, const T& requestData, std::future<json>* syncFuture = nullptr);

  public:

    std::string getLogicalLocation() const override { return instanceIdStr_; } ///< Log instance

    WebsocketRPCConnection(std::string instanceIdStr) : instanceIdStr_(instanceIdStr) {} ///< Constructor
#if defined(BUILD_TESTS)
    std::pair<size_t,size_t> asyncResponseCountsForTest() {
      std::lock_guard lock(rpcAsyncResponseMapMutex_);size_t dummy=0;
      for(const auto& [id,response]:rpcAsyncResponseMap_) if(id>=FIRST_DUMMY_REQUEST_ID) ++dummy;
      return {rpcAsyncResponseMap_.size(),dummy};
    }
#endif


    /**
     * Start the persisted rpcSocket_ connection to the cometbft process_.
     * @param port Localhost TCP listen port to connect to (-1 to use previously given port number).
     * @return `true` if the connection was established or is already established, `false` if failed to
     * connect or can't connect (e.g. RPC port number is not yet known).
     */
    bool rpcStartConnection(int rpcPort = -1);

    /**
     * Stop the websocket connection to the cometbft process_ (if there is one).
     * NOTE: Will invoke rpcConnectionResetCallback_() if the connection was previously open.
     */
    void rpcStopConnection();

    /**
     * Check if the RPC connection is alive and not in a failed state.
     * @return `true` if the connection is alive and not flagged as failed, `false` otherwise.
     */
    bool rpcCheckConnection();

    /**
     * Pops a response to an async request, if any is available.
     * @param outResult Outparam set to the json response to the request.
     * @param outRequestData Outparam set to the client request data object passed into the original RPC call request.
     * @param waitMillis Time to wait for one async response, in milliseconds (default: 0).
     * @return ID of the request, or 0 if there weren't any responses stored (outparams are unmodified).
     */
    uint64_t rpcGetNextAsyncResponse(json& outResponse, T& outRequestData, uint64_t waitMillis = 0);

    /**
     * Signals an rpcGetNextAsyncResponse() async call on another thread to stop waiting.
     */
    void rpcInterruptGetNextAsyncResponse();

    /**
     * Get the number of pending async RPC requests for which we are waiting cometbft to respond.
     * @return Number of pending async RPC requests.
     */
    uint64_t rpcGetPendingAsyncCount();

    /**
     * Make an asynchronous (non-blocking) JSON-RPC call.
     * NOTE: If this method returns `0`, you *MUST* folow up with a call to `rpcStopConnection()` at some
     * point, since this method cannot stop the connection on its own (otherwise it would invoke the
     * rpcConnectionResetCallback_(), which might impede your implementation of that callback from acquiring
     * a mutex that you happen to need to register RPC request IDs that are pending.
     * @param method RPC method name to call.
     * @param params Parameters to pass to the RPC method.
     * @param requestData Application data that is needed to generate the json rpc request call and that
     * the application may want to return to its own client layer in its own RPC call-result callback.
     * @return The requestId if successful, or 0 on error.
     */
    uint64_t rpcAsyncCall(const std::string& method, const json& params, const T& requestData);

    /**
     * Make a synchronous (blocking) RPC call.
     * @param method RPC method name to call.
     * @param params Parameters to pass to the RPC method.
     * @param outResult Outparam set to the json response to the request.
     * @return `true` if call is successful, `false` on any error (e.g. connection fails while waiting).
     */
    bool rpcSyncCall(const std::string& method, const json& params, json& outResult);
};

template <typename T>
void WebsocketRPCConnection<T>::rpcSetResponse(const uint64_t requestId, const json& response) {
  if (requestId % 2 == 0) {
    {
      std::scoped_lock lock(rpcAsyncResponseMapMutex_);
      rpcAsyncResponseMap_[requestId] = response;
    }
    rpcAsyncResponseCv_.notify_one();
  } else {
    std::optional<std::promise<json>> promise;
    {
      std::lock_guard lock(rpcSyncResponseMapMutex_);
      auto it = rpcSyncResponseMap_.find(requestId);
      if (it != rpcSyncResponseMap_.end()) {
        promise.emplace(std::move(it->second));
        rpcSyncResponseMap_.erase(it);
      }
    }
    const bool known = promise.has_value();
    if (known) {
      // Remove ownership before fulfillment: duplicates cannot set this promise twice.
      promise->set_value(response);
    } else {
      SLOGWARNING("WebsocketRPCConnection::rpcSetResponse(): got an unexpected response: " + response.dump());
    }
#if defined(BUILD_TESTS)
    if(syncObservedForTest_) syncObservedForTest_(requestId,known);
#endif
  }
}

template <typename T>
void WebsocketRPCConnection<T>::rpcAsyncRead() {
  // - Caller *must* be holding the rpcStateMutex_ here.
  // - Checking !rpcRunning_ *must* substitute for checking !rpcWs_
  // - Do NOT return if rpcFailed_ == true here because the entire point of the rpcStop_ feature is for us to
  //   be able to pump messages out of an otherwise valid connection *before* we close it (i.e. before we make
  //   rpcRunning_ = false -- i.e. actually closing the connection -- by reacting to rpcFailed == true).
  if (!rpcRunning_) {
    // async_read without checking that we actually have an rpcWs_ / connection here will cause:
    // Assertion `! impl.rd_close' failed.
    return;
  }
  // Post handler for the next read of a complete message (websocket/JSON-RPC).
#if defined(BUILD_TESTS)
  ++pendingReadsForTest_;
#endif
  try {
  rpcWs_->async_read(
    rpcReadBuffer_,
    boost::asio::bind_executor(
      rpcStrand_,
      std::bind(&WebsocketRPCConnection::rpcHandleAsyncRead, this, std::placeholders::_1, std::placeholders::_2)
    )
  );
  } catch (...) {
#if defined(BUILD_TESTS)
    --pendingReadsForTest_;
#endif
    throw;
  }
}

template <typename T>
void WebsocketRPCConnection<T>::rpcHandleAsyncRead(boost::system::error_code ec, std::size_t) {
#if defined(BUILD_TESTS)
  --pendingReadsForTest_;
#endif
  // If the handler knows it is cancelled, then just skip it
  if (ec == boost::asio::error::operation_aborted) {
    SLOGXTRACE("Read operation aborted; ignoring.");
    // Don't repost the handler; if the operation is cancelled, it means one connection
    // stopped, and when it is revived in a new connection, another read task will be posted.
    // This should work better now that we wait a bit for RPC tasks (rpcStop_ feature) before we
    // will issue an rpcIoc_.stop(), which is what can cause an aborted read handler, which causes
    // us to stop reading any potential RPC requests that could follow (and since we do wait now,
    // the odds that we will get everything are increased).
    return;
  } else if (ec) {
    SLOGXTRACE("RPC failed (ec): " + ec.message());
    // In case of connection failures, flag it so that code outside this handler can read the flag and
    // stop the RPC connection.
    rpcFailed_ = true;
    // Any network error likely means there's no RPC messages to read anyway (the connection should be dead)
    // so we don't need to post a new read handler in any case.
    return;
  } else try {
    // Get a const char* and size_t to the current first byte of the flat_buffer
    // (fully reading and processing one RPC response at a time, so message is always at the start)
    auto bufData = rpcReadBuffer_.data();
    auto itBuf = boost::asio::buffer_sequence_begin(bufData);
    const char* dataPtr = static_cast<const char*>(itBuf->data());
    std::size_t dataSize = itBuf->size();
    // Parse the JSON directly from the (const char*, size_t) memory area owned by rpcReadBuffer_
    auto jsonResponse = json::parse(std::string_view(dataPtr, dataSize));
    // Discard the data in rpcReadBuffer_ after use
    rpcReadBuffer_.consume(dataSize);
    // Process the JSON-RPC response
    if (jsonResponse.contains("id")) {
      uint64_t requestId = jsonResponse["id"];
      // If you have a response (rpcAsyncResponseMap_ entry) then you necessarily have a T in rpcAsyncSent_.
      // So if we just got a response that doesn't have a matching rpcAsyncSent_, when we just DROP it:
      // it means the user already collected another response in its place -- probably a
      // rpcMakeInternalError("RPC_CONNECTION_CLOSED").
      // (could be a stale response from a previous connection cycle, for example, since we
      // aren't currently preventing that)
      bool keepRequest = true;
      if (requestId % 2 == 0) {
        // rpcAsync only
        std::scoped_lock lock(rpcAsyncSentMutex_);
        auto it = rpcAsyncSent_.find(requestId);
        if (it == rpcAsyncSent_.end()) {
          keepRequest = false;
          SLOGDEBUG("RPC dropping orphan response to request ID = " + std::to_string(requestId) + " : " + jsonResponse.dump());
        }
      }
      // REVIEW: Protect against storing stale sync responses as well.
      // Keeping eventual stale sync responses is mostly harmless:
      // - Should be actually pretty rare for the RPC localhost connection to be continually reset and for that to cause aborted RPC calls.
      // - rpcGetSyncResponse() does not loop over a structure like rpcGetNextAsyncResponse() does so it doesn't lose any time anyways.
      // Would require a rpcSyncSent_ structure that's just a set of uint64_t.
      if (keepRequest) {
        rpcSetResponse(requestId, jsonResponse);
      }
      // Continue to post next read handler
    } else {
      SLOGDEBUG("RPC failed (bad JSON-RPC with no 'id'): " + jsonResponse.dump());
      rpcFailed_ = true;
      // Continue to post next read handler
      // A message format failure (which is unlikely) would not necessarily mean a failure of the connection itself
    }
  } catch (const std::exception& ex) {
    SLOGDEBUG("RPC failed (exception): " + std::string(ex.what()));
    rpcFailed_ = true;
    // Continue to post next read handler
    // This could be a json parse error. Probably nothing else.
    // A message format failure (which is unlikely) would not necessarily mean a failure of the connection itself
  }
  // Post the next read handler
#if defined(BUILD_TESTS)
  if(beforeRearmForTest_) beforeRearmForTest_();
#endif
  std::scoped_lock stateLock(rpcStateMutex_);
  rpcAsyncRead();
}

template <typename T>
void WebsocketRPCConnection<T>::rpcCancelAllSyncRequests(const std::string& errorMessage) {
  decltype(rpcSyncResponseMap_) cancelled;
  {
    std::lock_guard lock(rpcSyncResponseMapMutex_);
    cancelled.swap(rpcSyncResponseMap_);
  }
  if (cancelled.empty()) return;
  const auto response = rpcMakeInternalError(errorMessage);
  for (auto& [id, promise] : cancelled) {
    try { promise.set_value(response); }
    catch (const std::exception&) { /* Destruction still wakes an unfulfilled future. */ }
  }
}

template <typename T>
void WebsocketRPCConnection<T>::rpcCancelAllAsyncRequests(const std::string& errorMessage) {
  // Whenever the websocket RPC connection is reset, the RPC request IDs that
  //   we have in flight become meaningless, since they won't be answered in
  //   a new connection that we happen to make (or we don't expect them to be
  //   answered--in any case, we won't ever be reusing these request IDs as
  //   the local JSON-RPC request ID generator is not reset to 1).
  // So we need to iterate over every txSent_ entry we have with a requestID
  //   waiting for an RPC response and generate local failure responses.
  //
  // Sync promises are cancelled separately by rpcDoReset().
  json rpcClosedResponse = rpcMakeInternalError(errorMessage);
  // The rpcAsyncSent_ map is what gets filled in with pending requestIDs, so
  // we need to collect all those IDs
  std::vector<uint64_t> requestIds;
  requestIds.reserve(rpcAsyncSent_.size());
  std::unique_lock<std::mutex> sentLock(rpcAsyncSentMutex_);
  for (const auto& kv : rpcAsyncSent_) {
    const uint64_t& requestId = kv.first;
    requestIds.push_back(requestId);
  }
  // Don't need and should not erase rpcAsyncSent_ elements here because the user has
  // to "manually" collect both the rpcAsyncSent_ and the rpcAsyncResponseMap_ entries now
  // via some rpcGetXX() method.
  sentLock.unlock();
  // Manufacture erroneous JSON-RPC responses for all requests that were pending
  {
    std::scoped_lock reqLock(rpcAsyncResponseMapMutex_);
    for (uint64_t requestId : requestIds) {
      rpcAsyncResponseMap_[requestId] = rpcClosedResponse;
    }
  }
  rpcAsyncResponseCv_.notify_one();
}

template <typename T>
bool WebsocketRPCConnection<T>::rpcDoStart(std::unique_lock<std::mutex>& stateLock, int rpcPort) {
  if (rpcRunning_) {
    return true;
  }
  if (rpcPort >= 0) {
    rpcServerPort_ = rpcPort; // If the rpcPort parameter is set (that is, not -1) then save it
  }
  if (rpcServerPort_ == 0) {
    return false; // CometImpl has not figured out what the RPC port is yet
  }
  try {
    rpcFailed_ = false;
    rpcRunning_ = true; // Set this first to ensure rpcDoReset() in catch() below will work.
    boost::asio::ip::tcp::endpoint endpoint(LOCALHOST, rpcServerPort_);
    rpcWs_ = std::make_unique<boost::beast::websocket::stream<boost::asio::ip::tcp::socket>>(rpcIoc_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto completeStartupOperation = [this, deadline](std::future<void> completion) {
      // The caller owns the context until rpcThread_ starts. On timeout,
      // rpcDoReset closes the socket and drains operations before destroying it.
      rpcIoc_.run_until(deadline);
      rpcIoc_.restart();
      if (completion.wait_until(deadline) != std::future_status::ready) {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "Comet RPC connection");
      }
      completion.get();
    };
    completeStartupOperation(rpcWs_->next_layer().async_connect(endpoint, boost::asio::use_future));
    completeStartupOperation(rpcWs_->async_handshake(endpoint.address().to_string(), "/websocket",
                                                     boost::asio::use_future));
    rpcAsyncRead(); // Post the first async_read operation
    rpcThread_ = std::thread([this]() {
      try {
        rpcIoc_.run(); // For async read of RPC responses into the request map
      } catch (const std::exception& ex) {
        SLOGXTRACE("ERROR: Exception in rpcThread_: " + std::string(ex.what()));
        rpcFailed_ = true; // The connection is actually busted/disabled (no ioc.run()) and needs to be restarted
      }
    });
    return true;
  } catch (const std::exception& ex) {
    SLOGXTRACE("ERROR: websocket connection failed: " + std::string(ex.what()));
    rpcDoReset(stateLock);
    return false;
  }
}

template <typename T>
void WebsocketRPCConnection<T>::rpcDoStop(std::unique_lock<std::mutex>& stateLock) {
  rpcDoReset(stateLock);
  rpcCancelAllAsyncRequests("RPC_CONNECTION_CLOSED");
}

template <typename T>
void WebsocketRPCConnection<T>::rpcDoReset(std::unique_lock<std::mutex>& stateLock) {
  // The lifecycle owner either holds rpcStopMutex_ (start/request failure), or
  // has published rpcStop_ under it (explicit stop). Every public start/request
  // honors that gate, so no new connection can appear while stateLock is open.
  rpcCancelAllSyncRequests("RPC_CONNECTION_CLOSED");
  if (!rpcRunning_) return;
  rpcRunning_ = false;
  rpcIoc_.stop();
  if (rpcThread_.joinable()) {
#if defined(BUILD_TESTS)
    if(beforeResetJoinForTest_) beforeResetJoinForTest_();
#endif
    // Successful reads and queued writes may still need this mutex to finish.
    // Keep their socket/buffer alive until they return; stop() alone cannot
    // interrupt an executing handler blocked on stateLock.
    stateLock.unlock();
    rpcThread_.join();
    stateLock.lock();
  }
  if (rpcWs_) {
    boost::system::error_code ec;
    rpcWs_->next_layer().cancel(ec);
    rpcWs_->next_layer().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    rpcWs_->next_layer().close(ec);
  }
  // Keep the stream and input buffer alive until canceled asynchronous reads
  // complete. No I/O thread exists now; the lifecycle gate excludes new public
  // start/request calls and nonrunning handlers cannot start more socket work.
  rpcIoc_.restart();
  stateLock.unlock();
  for (;;) {
    try {
      rpcIoc_.run();
      break;
    } catch (...) {
      // A throwing handler was removed, but the strand may still own queued
      // handlers. Continue draining before reconnect; even error reporting may
      // allocate, so do not let a one-shot allocation failure escape cleanup.
      rpcFailed_ = true;
    }
  }
  stateLock.lock();
  if (rpcWs_) {
#if defined(BUILD_TESTS)
    if(beforeStreamDestroyForTest_) beforeStreamDestroyForTest_();
#endif
    rpcWs_.reset();
  }
  rpcReadBuffer_.consume(rpcReadBuffer_.size());
  rpcIoc_.restart();
}

template <typename T>
uint64_t WebsocketRPCConnection<T>::rpcDoCall(const std::string& method, const json& params, const T& requestData, std::future<json>* syncFuture) {
  // Maybe this shouldn't be here -- potentially unnecessary, but otherwise it's guaranteed harmless
  // (the connection was flagged as failed for whatever reason, meaning we should positively not be
  // making RPC calls -- an RPC call request, sync or async, in a failed connection must itself fail).
  if (rpcFailed_) {
    return 0;
  }
  // We are holding the state lock so we can check these
  if (!rpcRunning_) {
    // If we are not connected at this point for whatever reason then obviously this call
    // can't succeed, no point in posting the write handler (even if it would succeed later,
    // that would be potentially worse, not better).
    return 0;
  }

  // Protected by rpcStateMutex_ (necessarily acquired by caller)
  // Increment twice if a single increment lands on even ID for a sync call (T{}) or odd ID for an async call (not T{})
  bool isSyncCall = requestData == T{};
  ++rpcRequestIdCounter_;
  bool gotEvenId = (rpcRequestIdCounter_ % 2) == 0;
  rpcRequestIdCounter_ += (gotEvenId == isSyncCall); // true == 1, false == 0; increment on mismatch
  uint64_t requestId = rpcRequestIdCounter_;

  // Build the JSON-RPC request message
  json requestBody = {
    {"jsonrpc", "2.0"},
    {"method", method},
    {"params", params},
    {"id", requestId}
  };
  auto message = std::make_shared<std::string>(requestBody.dump());
#if defined(BUILD_TESTS)
  {std::lock_guard lock(CometTesting::syncTraceMutex);
   if(CometTesting::syncTraceEnabled) CometTesting::syncTrace.push_back(requestBody);}
#endif


  bool syncRegistered = false;
  if (isSyncCall) {
    if (syncFuture == nullptr) return 0;
    std::promise<json> promise;
    auto future = promise.get_future();
    {
      std::lock_guard lock(rpcSyncResponseMapMutex_);
      const auto [it, inserted] = rpcSyncResponseMap_.emplace(requestId, std::move(promise));
      if (!inserted) throw DynamicException("Duplicate synchronous RPC request ID");
    }
    *syncFuture = std::move(future);
    syncRegistered = true;
  }

  // rpcAsyncSent_ is used by async calls only
  if (requestData != T{}) {
    std::scoped_lock lock(rpcAsyncSentMutex_);
    rpcAsyncSent_[requestId] = requestData;
  }

  try {
#if defined(BUILD_TESTS)
    if(isSyncCall && beforePostForTest_) beforePostForTest_();
#endif
    boost::asio::post(rpcStrand_, [this, requestId, message]() {
      boost::system::error_code ec;
      std::unique_lock<std::mutex> stateLock(rpcStateMutex_);
      if (!rpcRunning_) {
        // Reconnect is owned by a public lifecycle caller. Never reset/join
        // this I/O thread from one of its own queued write handlers.
#if defined(BUILD_TESTS)
        if(beforeStoppedWriteForTest_) beforeStoppedWriteForTest_();
#endif
        rpcSetResponse(requestId, rpcMakeInternalError("RPC_CONNECTION_CLOSED"));
      } else {
#if defined(BUILD_TESTS)
        if(beforeWriteForTest_) beforeWriteForTest_();
#endif
        rpcWs_->write(boost::asio::buffer(*message), ec);
        if (ec) {
          rpcFailed_ = true;
          // Since we can't make rpcDoCall() block on the completion handler, if the
          // websocket->write() fails, it will set an error response to the request Id.
          rpcSetResponse(requestId, rpcMakeInternalError("Websocket write failed: " + ec.message()));
        }
      }
    });
  } catch (...) {
    if (syncRegistered) {
      std::lock_guard lock(rpcSyncResponseMapMutex_);
      rpcSyncResponseMap_.erase(requestId);
    }
    throw;
  }

  return requestId;
}

template <typename T>
bool WebsocketRPCConnection<T>::rpcStartConnection(int rpcPort) {
  std::unique_lock stopLock(rpcStopMutex_);
  while (rpcStop_) {
    stopLock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stopLock.lock();
  }
  std::unique_lock stateLock(rpcStateMutex_);
  return rpcDoStart(stateLock, rpcPort);
}

template <typename T>
void WebsocketRPCConnection<T>::rpcStopConnection() {
  // Not super elegant, but we can lock an extra mutex and set an extra flag here that will block any thread
  // trying to make another RPC call, just so that we stop trying to make more calls while we are stopping.
  // Then, we just wait some time (say, 1 second) for any pending responses to be returned by cometbft to
  // us (we are not holding rpcStateMutex_ here, so the read handler is free to repost itself).
  // Finally, we turn off the flag and allow other threads to resume posting RPCs.
  // This should eliminate or at least greatly reduce the probability that RPC responses that are ready to be
  // read will be thrown away by rpcDoStop().
  std::unique_lock<std::mutex> stopLock(rpcStopMutex_);
  if (rpcStop_) {
    // Whoops, some other thread is also calling rpcStopConnection() for some reason.
    // Wait for *that* rpcStopConnection() call in the other thread to complete.
    while (rpcStop_) {
      stopLock.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(10)); // Good enough latency
      stopLock.lock();
    }
    // By definition we are already stopped, thanks to the other thread that was detected here.
    return;
  }
  rpcStop_ = true; // prevents new rpc requests (and other threads calling rpcStopConnection())
  stopLock.unlock();
  // Wait some time so any pending RPC responses get a chance to be read
  std::this_thread::sleep_for(std::chrono::seconds(1));
  // Now that we gave it some time for in-flight async RPC responses to be absorbed, do stop
  std::unique_lock<std::mutex> stateLock(rpcStateMutex_);
  rpcDoStop(stateLock);
  stateLock.unlock();
  // Finally, allow new rpc requests to go through
  stopLock.lock();
  rpcStop_ = false;
  //stopLock dtor unlocks here
}

template <typename T>
bool WebsocketRPCConnection<T>::rpcCheckConnection() {
  std::scoped_lock lock(rpcStateMutex_);
  return rpcRunning_ && !rpcFailed_;
}

template <typename T>
uint64_t WebsocketRPCConnection<T>::rpcGetNextAsyncResponse(json& outResponse, T& outRequestData, uint64_t waitMillis) {
  // Get next element and return it, if any
  uint64_t requestId;
  {
    std::unique_lock<std::mutex> lock(rpcAsyncResponseMapMutex_);
    if (rpcAsyncResponseMap_.empty()) {
      if (waitMillis == 0)
        return 0;
      rpcAsyncResponseCv_.wait_for(
        lock,
        std::chrono::milliseconds(waitMillis),
        [this]() -> bool {
          return !rpcAsyncResponseMap_.empty();
        }
      );
      if (rpcAsyncResponseMap_.empty()) {
        return 0;
      }
    }
    auto it = rpcAsyncResponseMap_.begin();
    requestId = it->first;
    if (requestId >= FIRST_DUMMY_REQUEST_ID) {
      // Fake async request response detected; this call is just being interrupted.
      // Retire the wakeup under the map lock. Leaving it queued would keep the
      // wait predicate true after restart and could hide real responses.
      rpcAsyncResponseMap_.erase(it);
      return 0;
    }
    // Retrieve the response and erase it from the async request map
    outResponse = it->second;
    rpcAsyncResponseMap_.erase(it);
  }
  // If you have a response (rpcAsyncResponseMap_ entry) then you necessarily have a T in rpcAsyncSent_.
  // And if every request always gets a response set eventually (which is required for this
  // class to be correct) then both objects get eventually cleared by rpcGetNextAsyncResponse.
  {
    std::scoped_lock lock(rpcAsyncSentMutex_);
    auto it = rpcAsyncSent_.find(requestId);
    outRequestData = it->second;
    rpcAsyncSent_.erase(it);
  }
  return requestId;
}

template <typename T>
void WebsocketRPCConnection<T>::rpcInterruptGetNextAsyncResponse() {
  // Just post a dummy response that doesn't have a request.
  {
    std::scoped_lock lock(rpcAsyncResponseMapMutex_);
    rpcAsyncResponseMap_[dummyRequestIdGenerator_] = {};
    dummyRequestIdGenerator_ += 2; // async request IDs are even-numbered (not actually needed here, but...)
    if (dummyRequestIdGenerator_ < FIRST_DUMMY_REQUEST_ID) { // for completeness; never happens
      dummyRequestIdGenerator_ = FIRST_DUMMY_REQUEST_ID;
    }
  }
  rpcAsyncResponseCv_.notify_one();
}

template <typename T>
uint64_t WebsocketRPCConnection<T>::rpcGetPendingAsyncCount() {
  std::scoped_lock lock(rpcAsyncSentMutex_);
  return rpcAsyncSent_.size();
}


#if defined(BUILD_TESTS)
json CometTesting::asyncWakeupQueueProbe(unsigned layout,unsigned dummies,unsigned mode) {
  struct Probe:WebsocketRPCConnection<uint64_t> {
    Probe():WebsocketRPCConnection("wakeup-test") {}
    void layout(unsigned n) {
      std::lock_guard lock(rpcAsyncResponseMapMutex_);
      rpcAsyncResponseMap_.max_load_factor(n%2?0.25f:2.0f);
      rpcAsyncResponseMap_.reserve(n%3==0?11:(n%3==1?37:257));
    }
    void prepare(uint64_t id) {std::lock_guard lock(rpcAsyncSentMutex_);rpcAsyncSent_[id]=id+100;}
    void reply(uint64_t id) {rpcSetResponse(id,json{{"result",id}});}
    size_t sent() {std::lock_guard lock(rpcAsyncSentMutex_);return rpcAsyncSent_.size();}
  } queue;
  queue.layout(layout);
  for(unsigned i=0;i<6;++i) queue.prepare(2+2*i);
  if(layout%2==0) for(unsigned i=0;i<dummies;++i) queue.rpcInterruptGetNextAsyncResponse();
  if(mode==0) for(unsigned i=0;i<6;++i) queue.reply(2+2*((i+layout)%6));
  if(layout%2!=0) for(unsigned i=0;i<dummies;++i) queue.rpcInterruptGetNextAsyncResponse();
  std::thread producer;
  if(mode) producer=std::thread([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for(unsigned i=0;i<6;++i) {
      if(mode==2) queue.rpcInterruptGetNextAsyncResponse();
      queue.reply(2+2*((i+layout)%6));
    }
  });
  json delivered=json::array();bool preserved=true;
  const unsigned bound=6+dummies+(mode==2?6:0)+4;
  for(unsigned i=0;i<bound;++i) {
    json response="unchanged";uint64_t data=999;
    const auto id=queue.rpcGetNextAsyncResponse(response,data,mode?100:0);
    if(id) delivered.push_back({{"id",id},{"data",data},{"response",response}});
    else preserved&=response=="unchanged" && data==999;
  }
  if(producer.joinable()) producer.join();
  const auto counts=queue.asyncResponseCountsForTest();
  json response="unchanged";uint64_t data=999;
  const auto start=std::chrono::steady_clock::now();
  const auto idleId=queue.rpcGetNextAsyncResponse(response,data,100);
  const auto millis=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
  return {{"delivered",delivered},{"preserved",preserved},{"remaining",counts.first},{"dummies",counts.second},
    {"pending",queue.sent()},{"idle_id",idleId},{"idle_ms",millis}};
}
#endif

template <typename T>
uint64_t WebsocketRPCConnection<T>::rpcAsyncCall(const std::string& method, const json& params, const T& requestData) {
  if (requestData == T{}) {
    SLOGERROR("Internal error. rpcAsyncCal() invoked with empty requestData, which is reserved for rpcSyncCall().");
    return 0;
  }

  // If we want to check rpcFailed_ to close the connection opportunistically, we must do it first here
  if (rpcFailed_) {
    rpcStopConnection();
  }

  // If rpcStop_ is true, spin until it is false (must retain the mutex when exiting the loop)
  // rpcStopMutex_ is always acquired before rpcStateMutex_ for all rpc requests
  std::unique_lock<std::mutex> stopLock(rpcStopMutex_);
  while (rpcStop_) {
    stopLock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(10)); // Good enough latency
    stopLock.lock();
  }

  // Get the state mutex
  std::unique_lock stateLock(rpcStateMutex_);

  // While holding both mutexes, it is safe to try to *start* the connection if we are not connected
  // (say, if we stopped due to detecting rpcFailed_ above).
  if (!rpcRunning_) {
    rpcDoStart(stateLock);
  }

  // Finally, do the call (if not connected or still failed, this will return 0)
  return rpcDoCall(method, params, requestData);
}

template <typename T>
bool WebsocketRPCConnection<T>::rpcSyncCall(const std::string& method, const json& params, json& outResult) {

  // If we want to check rpcFailed_ to close the connection opportunistically, we must do it first here
  if (rpcFailed_) {
    rpcStopConnection();
  }

  // If rpcStop_ is true, spin until it is false (must retain the mutex when exiting the loop)
  // rpcStopMutex_ is always acquired before rpcStateMutex_ for all rpc requests
  std::unique_lock<std::mutex> stopLock(rpcStopMutex_);
  while (rpcStop_) {
    stopLock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(10)); // Good enough latency
    stopLock.lock();
  }

  // Get the state mutex
  std::unique_lock<std::mutex> stateLock(rpcStateMutex_);

  // While holding both mutexes, it is safe to try to *start* the connection if we are not connected
  // (say, if we stopped due to detecting rpcFailed_ above).
  if (!rpcRunning_) {
    rpcDoStart(stateLock);
  }

  // Registration and future ownership precede publication of the write.
  uint64_t requestId = 0;
  std::future<json> future;
  try {
    requestId = rpcDoCall(method, params, T{}, &future);
  } catch (const std::exception& ex) {
    outResult = rpcMakeInternalError("Exception caught: " + std::string(ex.what()));
    return false;
  }
  stateLock.unlock();
  stopLock.unlock(); // A pending call must not prevent stop from cancelling it.
  if (requestId == 0) {
    outResult = rpcMakeInternalError("RPC connection unavailable");
    return false;
  }
  struct PendingGuard {
    std::mutex& mutex;
    decltype(rpcSyncResponseMap_)& pending;
    uint64_t id;
    ~PendingGuard() { std::lock_guard lock(mutex); pending.erase(id); }
  } pendingGuard{rpcSyncResponseMapMutex_, rpcSyncResponseMap_, requestId};
#if defined(BUILD_TESTS)
  if(syncPublishedForTest_) syncPublishedForTest_(requestId);
#endif
  // A completed response owns its outcome even if the connection closes next.
  // Otherwise check connection loss between bounded waits, retaining the 10s limit.
  for (int remaining = 10; remaining > 0; --remaining) {
    try {
      if (future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        outResult = future.get();
        return !outResult.contains("error");
      }
      if (!rpcCheckConnection()) {
        outResult = rpcMakeInternalError("RPC_CONNECTION_CLOSED");
        return false;
      }
      if (future.wait_for(std::chrono::seconds(1)) == std::future_status::ready) {
        outResult = future.get();
        return !outResult.contains("error");
      }
    } catch (const std::exception& ex) {
      outResult = rpcMakeInternalError("rpcSyncCall(): exception in future: " + std::string(ex.what()));
      return false;
    }
  }
  outResult = rpcMakeInternalError("rpcSyncCall(): timed out (10s)");
  return false;
}


#if defined(BUILD_TESTS)
namespace CometTesting {
json resetRearmPeerProbe(int port,bool asynchronous,bool drainFailure) {
  struct Probe:WebsocketRPCConnection<uint64_t> {
    std::mutex mutex;std::condition_variable cv;
    bool paused=false,release=false,joining=false,published=false,armed=true;
    unsigned publishedCount=0;std::atomic<unsigned> injections{0};
    explicit Probe(bool drainFailure):WebsocketRPCConnection("reset-rearm-test") {
      beforeRearmForTest_=[this] {
        std::unique_lock lock(mutex);if(!armed) return;armed=false;paused=true;cv.notify_all();
        cv.wait(lock,[&] {return release;});
      };
      beforeResetJoinForTest_=[this] {std::lock_guard lock(mutex);joining=true;cv.notify_all();};
      syncPublishedForTest_=[this](uint64_t id) {if(id==3 || id==5) {std::lock_guard lock(mutex);++publishedCount;published=true;cv.notify_all();}};
      if(drainFailure) beforeStoppedWriteForTest_=[this] {if(injections++==0) throw std::bad_alloc();};
    }
    bool waitBoth() {std::unique_lock lock(mutex);return cv.wait_for(lock,std::chrono::seconds(3),[&] {return publishedCount==2;});}
    bool wait(bool Probe::*flag) {std::unique_lock lock(mutex);return cv.wait_for(lock,std::chrono::seconds(3),[&] {return this->*flag;});}
    void unblock() {std::lock_guard lock(mutex);release=true;cv.notify_all();}
    size_t pending() {std::lock_guard lock(rpcSyncResponseMapMutex_);return rpcSyncResponseMap_.size();}
  } peer(drainFailure);
  json out={{"connected",peer.rpcStartConnection(port)}};
  if(!out["connected"].get<bool>()) return out;
  std::future<std::pair<bool,json>> first;
  uint64_t firstId=1;
  if(asynchronous) firstId=peer.rpcAsyncCall("health",json::object(),55);
  else first=std::async(std::launch::async,[&] {json result;const bool ok=peer.rpcSyncCall("health",json::object(),result);return std::pair{ok,result};});
  out["read_paused"]=peer.wait(&Probe::paused);
  if(!out["read_paused"].get<bool>()) {peer.unblock();peer.rpcStopConnection();return out;}
  if(asynchronous) {
    json response;uint64_t metadata=0;
    out["first_id"]=peer.rpcGetNextAsyncResponse(response,metadata,1000);out["first_metadata"]=metadata;
    out["first_success"]=response.contains("result");out["first_response"]=response;
  } else {
    const auto value=first.get();out["first_success"]=value.first;out["first_response"]=value.second;out["first_id"]=firstId;
  }
  auto pending=std::async(std::launch::async,[&] {json result;const bool ok=peer.rpcSyncCall("pending",json::object(),result);return std::pair{ok,result};});
  out["pending_published"]=peer.wait(&Probe::published);
  std::future<std::pair<bool,json>> second;
  if(drainFailure) {
    second=std::async(std::launch::async,[&] {json result;const bool ok=peer.rpcSyncCall("pending2",json::object(),result);return std::pair{ok,result};});
    out["both_published"]=peer.waitBoth();
  }
  auto stopping=std::async(std::launch::async,[&] {peer.rpcStopConnection();});
  out["join_entered"]=peer.wait(&Probe::joining);
  auto restarting=std::async(std::launch::async,[&] {return peer.rpcStartConnection(port);});
  out["restart_waited"]=restarting.wait_for(std::chrono::milliseconds(50))==std::future_status::timeout;
  const auto start=std::chrono::steady_clock::now();peer.unblock();
  if(stopping.wait_for(std::chrono::seconds(2))!=std::future_status::ready) {
    std::cerr<<"reset_rearm_deadlock read_paused="<<out["read_paused"]<<" join_entered="<<out["join_entered"]
      <<" pending_published="<<out["pending_published"]<<std::endl;std::_Exit(79);
  }
  stopping.get();out["stop_after_release_ms"]=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
  out["reconnected"]=restarting.get();const auto cancelled=pending.get();
  out["cancelled_success"]=cancelled.first;out["cancelled_response"]=cancelled.second;out["pending_after_reset"]=peer.pending();
  if(drainFailure) {const auto value=second.get();out["second_success"]=value.first;out["second_response"]=value.second;out["drain_injections"]=peer.injections.load();}
  json response;out["reconnect_success"]=peer.rpcSyncCall("header",json::object(),response);out["reconnect_response"]=response;
  out["pending"]=peer.pending();peer.rpcStopConnection();out["pending_after_stop"]=peer.pending();
  return out;
}
json streamLifetimePeerProbe(int port) {
  struct Probe:WebsocketRPCConnection<uint64_t> {
    std::vector<unsigned> destroyReads;
    Probe():WebsocketRPCConnection("stream-lifetime-test") {
      beforeStreamDestroyForTest_=[this] {destroyReads.push_back(pendingReadsForTest_.load());};
    }
    unsigned reads() {return pendingReadsForTest_.load();}
  } peer;
  json out={{"connected",peer.rpcStartConnection(port)}};json response;
  out["success"]=peer.rpcSyncCall("health",json::object(),response);out["response"]=response;
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  while(peer.reads()!=1 && std::chrono::steady_clock::now()<deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  out["before_stop_reads"]=peer.reads();peer.rpcStopConnection();out["after_stop_reads"]=peer.reads();
  out["reconnected"]=peer.rpcStartConnection(port);out["reconnect_success"]=peer.rpcSyncCall("header",json::object(),response);out["reconnect_response"]=response;
  peer.rpcStopConnection();out["destroy_reads"]=peer.destroyReads;out["final_reads"]=peer.reads();return out;
}
json syncRPCPeerProbe(int port,unsigned mode) {
  struct Probe:WebsocketRPCConnection<uint64_t> {
    std::mutex observedMutex;std::condition_variable observedCv;
    std::vector<std::pair<uint64_t,bool>> observations;
    bool published=false,barrierObserved=false;std::atomic<bool> writeFault{false};
    explicit Probe(unsigned mode):WebsocketRPCConnection("sync-peer-test") {
      syncObservedForTest_=[this](uint64_t id,bool known) {
        std::lock_guard lock(observedMutex);observations.emplace_back(id,known);observedCv.notify_all();
      };
      syncPublishedForTest_=[this,mode](uint64_t id) {
        std::unique_lock lock(observedMutex);published=true;observedCv.notify_all();
        if(mode==0 || mode==8) barrierObserved=observedCv.wait_for(lock,std::chrono::seconds(2),[&] {
          return std::any_of(observations.begin(),observations.end(),[&](const auto& x) {return x.first==id;});
        });
      };
      if(mode==7) beforePostForTest_=[] {throw std::bad_alloc();};
      if(mode==8) beforeWriteForTest_=[this] {
        writeFault=true;::shutdown(rpcWs_->next_layer().native_handle(),SHUT_WR);
      };
    }
    size_t pending() {std::lock_guard lock(rpcSyncResponseMapMutex_);return rpcSyncResponseMap_.size();}
    bool waitPublished() {std::unique_lock lock(observedMutex);return observedCv.wait_for(lock,std::chrono::seconds(3),[&] {return published;});}
  } peer(mode);
  json out={{"connected",peer.rpcStartConnection(port)}};
  if(mode==10) {
    std::vector<std::future<std::pair<bool,json>>> calls;
    for(unsigned i=0;i<8;++i) calls.emplace_back(std::async(std::launch::async,[&,i] {
      json result;const auto method="concurrent"+std::to_string(i);
      const bool ok=peer.rpcSyncCall(method,json::object(),result);
      return std::pair{ok,json{{"method",method},{"response",result}}};
    }));
    out["concurrent"]=json::array();
    for(auto& call:calls) {auto [ok,result]=call.get();result["success"]=ok;out["concurrent"].push_back(std::move(result));}
    out["pending"]=peer.pending();peer.rpcStopConnection();out["pending_after_stop"]=peer.pending();
    {std::lock_guard lock(peer.observedMutex);out["observations"]=peer.observations;}
    return out;
  }

  json result;bool success=false;long long stopMs=-1;
  const auto start=std::chrono::steady_clock::now();
  if(mode==6) {
    auto pending=std::async(std::launch::async,[&] {return peer.rpcSyncCall("health",json::object(),result);});
    out["published"]=peer.waitPublished();const auto stopStart=std::chrono::steady_clock::now();
    peer.rpcStopConnection();
    stopMs=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-stopStart).count();
    success=pending.get();
  } else success=peer.rpcSyncCall("health",json::object(),result);
  if(mode==3) {
    std::unique_lock lock(peer.observedMutex);
    out["duplicate_seen"]=peer.observedCv.wait_for(lock,std::chrono::seconds(2),[&] {return peer.observations.size()>=2;});
  }
  out["success"]=success;out["response"]=result;
  out["elapsed_ms"]=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
  out["pending"]=peer.pending();out["stop_ms"]=stopMs;out["barrier_observed"]=peer.barrierObserved;out["write_fault"]=peer.writeFault.load();
  if(mode==4) {
    peer.rpcStopConnection();out["reconnected"]=peer.rpcStartConnection(port);
    json again;out["reconnect_success"]=peer.rpcSyncCall("header",json::object(),again);
    out["reconnect_response"]=again;out["pending_reconnect"]=peer.pending();
  }
  if(mode<=3) {
    const auto id=peer.rpcAsyncCall("block",json::object(),99);
    json response;uint64_t metadata=0,received=0;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(!received && std::chrono::steady_clock::now()<deadline) received=peer.rpcGetNextAsyncResponse(response,metadata,100);
    out["async_id"]=id;out["async_received"]=received;out["async_data"]=metadata;out["async_response"]=response;
  }
  peer.rpcStopConnection();out["pending_after_stop"]=peer.pending();
  {std::lock_guard lock(peer.observedMutex);out["observations"]=peer.observations;}
  return out;
}
}
#endif

// ---------------------------------------------------------------------------------------
// RPC request data types
// ---------------------------------------------------------------------------------------

// Comet::sendTransaction() async RPC request data
// - Bytes: transaction data (Bytes)
using TxSendType = Bytes;

// Comet::checkTransaction() async RPC request data
// - std::string: cometbft SHA256 hex hash of the transaction being queried (no "0x" prefix)
using TxCheckType = std::string;

// Comet::getBlock() async RPC request data
// - uint64_t: block height
using GetBlockType = uint64_t;

// Generic async RPC request data (when calling any RPC)
// - std::string: JSON-RPC call method name
// - json: JSON-RPC call parameters
// Mostly for driver user async calls (Comet::rpcAsyncCall()); can also be used by CometImpl
// internally to perform async RPC calls that don't need to bind any extra data to the request
// (can further multiplex in the std::visit step by e.g. method, parameters and/or result).
using DefaultAsyncRPCType = std::tuple<std::string, json>;

// Variant type that combines the request data type of all possible rpcAsyncCall() requests.
using CometRPCRequestType = std::variant<
  TxSendType,
  TxCheckType,
  GetBlockType,
  DefaultAsyncRPCType
>;

// ---------------------------------------------------------------------------------------
// CometImpl class
// ---------------------------------------------------------------------------------------

// Maximum size of an RPC request (should be loopback only, so the limit can be relaxed)
// This should probably be greater than the maximum block size, in case we get a full
// block transmitted via RPC for some reason.
#define COMET_RPC_MAX_BODY_BYTES 200000000

/**
 * CometImpl implements the interface to CometBFT using ABCIServer and ABCISession from
 * src/net/abci/*, which implement the TCP ABCI Socket server for a cometbft instance to
 * connect to. The ABCI server implementation uses proto/*, which is the Protobuf message
 * codec used to exchange objects through the ABCI with a running cometbft instance.
 * CometImpl also manages configuring, launching, monitoring and terminating the cometbft
 * process, as well as interfacing with its RPC port which is not exposed to BDK users.
 *
 * NOTE/REVIEW: There are several ABCI call parameters that may show up in the Comet and
 * CometListener API as they are needed, such as (next)validator hash, commit info, votes
 * and vote extensions, validator-misbehavior-related info, etc. The idea is to extend
 * these APIs based on need, so that if we have ABCI params that we can "hide" inside
 * CometImpl (that is, completely deal with internally) then that is preferred.
 */
class CometImpl : public ABCIHandler, public Log::LogicalLocationProvider {
  private:
    CometListener* listener_; ///< Comet class application event listener/handler
    const std::string instanceIdStr_; ///< Identifier for logging
    const Options options_; ///< Copy of the supplied Options.
    const json configToml_; ///< Additional CometBFT configuration options to force when the driver is started.

    std::unique_ptr<ABCIServer> abciServer_; ///< TCP server for cometbft ABCI connection

    std::unique_ptr<boost::process::child> process_; ///< boost::process that points to the internally-tracked async cometbft process
    std::string processStdout_, processStderr_; ///< Buffers for saving the output of process_ (if not redirecting to the log file).
    std::shared_ptr<std::atomic<bool>> processDone_; ///< Set to `true` when process_ (likely) exited.

    std::mutex stateMutex_; //< Serializes start() and stop() calls
    std::future<void> loopFuture_; ///< Future object holding the consensus engine thread.
    std::atomic<bool> stop_ = false; ///< Flag for stopping the consensus engine thread.
    std::atomic<bool> status_ = true; ///< Global status (true = OK, false = failed/terminated).
    std::string errorStr_; ///< Error message (if any).
    CometError errorCode_ = CometError::NONE; ///< Error code (CometError::NONE if no error).

    std::atomic<CometState> state_ = CometState::STOPPED; ///< Current step the Comet instance is in.
    std::atomic<CometState> pauseState_ = CometState::NONE; ///< Step to pause/hold the comet instance at, if any.

    std::atomic<int> infoCount_ = 0; ///< Simple counter for how many cometbft Info requests we got.

    std::atomic<int> rpcPort_ = 0; ///< RPC port that will be used by our cometbft instance.
    std::atomic<int> p2pPort_ = 0; ///< P2P port that will be used by our cometbft instance (NOTE: value currently not used in Comet).

    std::mutex nodeIdMutex_; ///< mutex to protect reading/writing nodeId_.
    std::string nodeId_; ///< Cometbft node id or an empty string if not yet retrieved.
#if defined(BUILD_TESTS)
    std::function<void(unsigned,bool)> nodeIdProbeForTest_;
#endif

    std::mutex validatorPubKeyMutex_; ///< mutex to protect reading/writing validatorPubKey_.
    Bytes validatorPubKey_; ///< Validator ETH address derived from its secp256k1 public key (set by priv_validator_key.json), if any.

    uint64_t lastCometBFTBlockHeight_; ///< Current block height stored in the cometbft data dir, if known.
    std::string lastCometBFTAppHash_; ///< Current app hash stored in the cometbft data dir, if known.

    WebsocketRPCConnection<CometRPCRequestType> rpc_; ///< Singleton websocket RPC connection to process_ (started/stopped as needed).

    Bytes lastCometBFTBlockHash_; ///< Last block hash seen from CometBFT (e.g. via ABCI).
    uint64_t lastCometBFTBlockHashHeight_ = 0; ///< Height of lastCometBFTBlockHash_, 0 if none.

    static void doStartCometBFT(
      const std::vector<std::string>& cometArgs,
      std::unique_ptr<boost::process::child>& process, std::shared_ptr<std::atomic<bool>> processDone,
      std::string* processStdout = nullptr, std::string* processStderr = nullptr, std::string instanceId = ""
    ); ///< Start CometBFT utility function.
    static void doStopCometBFT(
      std::unique_ptr<boost::process::child>& process, std::string instanceId = ""
    ); ///< Stop CometBFT utility function.

    void setState(const CometState& state); ///< Apply a state transition, possibly pausing at the new state.
    void setError(const std::string& errorStr); ///< Signal a fatal error condition.
    void setErrorCode(CometError errorCode); ///< Specify the error code when there's an error condition.
    void resetError(); ///< Reset internal error condition.
    void cleanup(); ///< Ensure Comet is in a cleaned up state (kill cometbft, close RPC connection, stop & delete ABCI server, etc.)
    void startCometBFT(const std::vector<std::string>& cometArgs, bool saveOutput); ///< Start CometBFT process_.
    void stopCometBFT(); ///< Stop CometBFT process_.
    void workerLoop(); ///< Worker loop responsible for establishing and managing a connection to cometbft.
    void workerLoopInner(); ///< Called by workerLoop().

  public:

    std::string getLogicalLocation() const override { return instanceIdStr_; } ///< Log instance
    CometImpl(CometListener* listener, std::string instanceIdStr, const Options& options, json configToml = nullptr);
    virtual ~CometImpl();
#if defined(BUILD_TESTS)
    void setNodeIdProbeForTest(std::function<void(unsigned,bool)> probe) {nodeIdProbeForTest_=std::move(probe);}
#endif
#if defined(BUILD_TESTS)
    std::pair<size_t,size_t> asyncResponseCountsForTest() {return rpc_.asyncResponseCountsForTest();}
#endif

    bool getStatus();
    const std::string& getErrorStr();
    CometError getErrorCode();
    CometState getState();
    void setPauseState(const CometState pauseState = CometState::NONE);
    CometState getPauseState();
    std::string waitPauseState(uint64_t timeoutMillis);
    std::string getNodeID();
    Bytes getValidatorPubKey();
    bool start();
    void interrupt();
    bool stop();
    static void runCometBFT(
      const std::vector<std::string>& cometArgs, std::string* outStdout = nullptr, std::string* outStderr = nullptr,
      std::string instanceId = ""
    );
    static void checkCometBFT();
    static Bytes getCometAddressFromPubKey(Bytes pubKey);

    uint64_t sendTransaction(const Bytes& tx);
    uint64_t checkTransaction(const std::string& txHash);
    uint64_t getBlock(const uint64_t height);
    bool rpcSyncCall(const std::string& method, const json& params, json& outResult);
    uint64_t rpcAsyncCall(const std::string& method, const json& params);

    // ---------------------------------------------------------------------------------------
    // ABCIHandler interface
    // ---------------------------------------------------------------------------------------

    virtual void echo(const tendermint::abci::RequestEcho& req, tendermint::abci::ResponseEcho* res);
    virtual void flush(const tendermint::abci::RequestFlush& req, tendermint::abci::ResponseFlush* res);
    virtual void info(const tendermint::abci::RequestInfo& req, tendermint::abci::ResponseInfo* res);
    virtual void init_chain(const tendermint::abci::RequestInitChain& req, tendermint::abci::ResponseInitChain* res);
    virtual void prepare_proposal(const tendermint::abci::RequestPrepareProposal& req, tendermint::abci::ResponsePrepareProposal* res);
    virtual void process_proposal(const tendermint::abci::RequestProcessProposal& req, tendermint::abci::ResponseProcessProposal* res);
    virtual void check_tx(const tendermint::abci::RequestCheckTx& req, tendermint::abci::ResponseCheckTx* res);
    virtual void commit(const tendermint::abci::RequestCommit& req, tendermint::abci::ResponseCommit* res);
    virtual void finalize_block(const tendermint::abci::RequestFinalizeBlock& req, tendermint::abci::ResponseFinalizeBlock* res);
    virtual void query(const tendermint::abci::RequestQuery& req, tendermint::abci::ResponseQuery* res);
    virtual void list_snapshots(const tendermint::abci::RequestListSnapshots& req, tendermint::abci::ResponseListSnapshots* res);
    virtual void offer_snapshot(const tendermint::abci::RequestOfferSnapshot& req, tendermint::abci::ResponseOfferSnapshot* res);
    virtual void load_snapshot_chunk(const tendermint::abci::RequestLoadSnapshotChunk& req, tendermint::abci::ResponseLoadSnapshotChunk* res);
    virtual void apply_snapshot_chunk(const tendermint::abci::RequestApplySnapshotChunk& req, tendermint::abci::ResponseApplySnapshotChunk* res);
    virtual void extend_vote(const tendermint::abci::RequestExtendVote& req, tendermint::abci::ResponseExtendVote* res);
    virtual void verify_vote_extension(const tendermint::abci::RequestVerifyVoteExtension& req, tendermint::abci::ResponseVerifyVoteExtension* res);
};

CometImpl::CometImpl(CometListener* listener, std::string instanceIdStr, const Options& options, json configToml)
  : listener_(listener), instanceIdStr_(instanceIdStr), options_(options), configToml_(configToml),
    rpc_(instanceIdStr), processDone_(std::make_shared<std::atomic<bool>>(false))
{
}

CometImpl::~CometImpl() {
  stop();
}

bool CometImpl::getStatus() {
  return status_;
}

const std::string& CometImpl::getErrorStr() {
  return errorStr_;
}

CometError CometImpl::getErrorCode() {
  return errorCode_;
}

CometState CometImpl::getState() {
  return state_;
}

void CometImpl::setPauseState(const CometState pauseState) {
  pauseState_ = pauseState;
}

CometState CometImpl::getPauseState() {
  return pauseState_;
}

std::string CometImpl::waitPauseState(uint64_t timeoutMillis) {
  auto timeoutTime = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMillis);
  while (timeoutMillis == 0 || std::chrono::steady_clock::now() < timeoutTime) {
    // A terminal state published by the worker follows publication of any
    // failure. Observe the state first so its error cannot look like a timeout.
    const auto state = this->state_.load(std::memory_order_acquire);
    if (!this->status_.load(std::memory_order_acquire)) {
      return this->errorStr_;
    } else if (this->pauseState_ == state || this->pauseState_ == CometState::NONE) {
      return ""; // succeed if the pause state is reached or if pause is disabled (set to NONE)
    }
    if (state >= CometState::FINISHED) {
      // FINISHED or TERMINATED state
      // worker thread is done, no other state will be achieved in this start/stop cycle
      // so that's a "timeout" even if timeoutMillis is set to 0 (wait forever).
      return "TIMEOUT";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return "TIMEOUT";
}

std::string CometImpl::getNodeID() {
  std::scoped_lock lock(this->nodeIdMutex_);
  return this->nodeId_;
}

Bytes CometImpl::getValidatorPubKey() {
  std::scoped_lock lock(this->validatorPubKeyMutex_);
  return this->validatorPubKey_;
}

uint64_t CometImpl::sendTransaction(const Bytes& tx) {
  // Add transaction to a queue that will try to push it to our cometbft instance.
  // Queue is NEVER reset on continue; etc. it is the same node, need to deliver tx to it eventually.
  // NOTE: sendTransaction is about queuing the tx object so that it is eventually dispatched to
  //       the localhost cometbft node. the only guarantee is that the local cometbft node will see it.
  //       it does NOT mean it is accepted by the application's blockchain network or anything else.

  // Since we killed the txOut_ queue and hardwired this to sending to the WebsocketRPCConnection,
  // we need to ensure the connection is to a cometbft start (CometState::RUNNING) node, not inspect
  // or anything else (worse: just not running at all and can't connect).
  // Luckily, once the driver is at CometState::RUNNING, the worst that can happen is an erroneous
  // shutdown, so if we pass the test here the worst that can happen is a failure to send, which
  // is correct anyway.
  auto currState = getState();
  if (currState != CometState::RUNNING) {
    LOGDEBUG("Error: called sendTransaction() while at state: " + std::to_string(static_cast<int>(currState)));
    return 0;
  }

  std::string encodedTx = base64::encode_into<std::string>(tx.begin(), tx.end());
  json params = { {"tx", encodedTx} };

  CometRPCRequestType requestData = TxSendType{tx};

  uint64_t requestId = rpc_.rpcAsyncCall("broadcast_tx_async", params, requestData);
  return requestId;
}

uint64_t CometImpl::checkTransaction(const std::string& txHash) {
  // Turns out the cometbft /tx RPC endpoint is not ideal, as it returns the entire transaction body
  // when we are checking for the status of a transaction, and it also takes some time between
  // seeing that the transaction went into a block and indexing it (it just says "not found"/error
  // if the transaction is pending, i.e. as if it didn't exist at all).

  // NOTE: If you want to call 'tx' on cometbft ispect using an async RPC, use Comet::rpcAsyncCall().

  // We need to ensure the connection is to a cometbft start (CometState::RUNNING) node, not inspect
  // or anything else (worse: just not running at all and can't connect).
  // Luckily, once the driver is at CometState::RUNNING, the worst that can happen is an erroneous
  // shutdown, so if we pass the test here the worst that can happen is a failure to send, which
  // is correct anyway.
  auto currState = getState();
  if (currState != CometState::RUNNING) {
    LOGDEBUG("Error: called checkTransaction() while at state: " + std::to_string(static_cast<int>(currState)));
    return 0;
  }

  Bytes hx = Hex::toBytes(txHash);
  std::string encodedHexBytes = base64::encode_into<std::string>(hx.begin(), hx.end());
  json params = { {"hash", encodedHexBytes} };

  CometRPCRequestType requestData = TxCheckType{txHash};

  uint64_t requestId = rpc_.rpcAsyncCall("tx", params, requestData);
  return requestId;
}

uint64_t CometImpl::getBlock(const uint64_t height) {
  auto currState = getState();
  if (currState != CometState::RUNNING) {
    LOGDEBUG("Error: called getBlock() while at state: " + std::to_string(static_cast<int>(currState)));
    return 0;
  }

  json params = { {"height", std::to_string(height)} };

  CometRPCRequestType requestData = GetBlockType{height};

  uint64_t requestId = rpc_.rpcAsyncCall("block", params, requestData);
  return requestId;
}

bool CometImpl::rpcSyncCall(const std::string& method, const json& params, json& outResult) {
  if (!process_) {
    outResult = rpcMakeInternalError("Cometbft is not running.");
    return false;
  }
  return rpc_.rpcSyncCall(method, params, outResult);
}

uint64_t CometImpl::rpcAsyncCall(const std::string& method, const json& params) {
  if (!process_) {
    return 0;
  }
  CometRPCRequestType requestData = DefaultAsyncRPCType{method, params};
  return rpc_.rpcAsyncCall(method, params, requestData);
}

bool CometImpl::start() {
  std::lock_guard<std::mutex> lock(this->stateMutex_);
  if (this->loopFuture_.valid()) {
    return false;
  }
  this->stop_ = false;
  resetError(); // ensure error status is off
  setState(CometState::STARTED);
  this->loopFuture_ = std::async(std::launch::async, &CometImpl::workerLoop, this);
  return true;
}

void CometImpl::interrupt() {
  // NOTE: This causes the worker loop to eventually exit, which causes a FINISHED or TERMINATED
  // state, and that will interrupt any thread that was stuck in waitPauseState() as well.
  // User still needs to call stop() to join with the worker thread and wipe the loopFuture_.
  this->stop_ = true;
}

bool CometImpl::stop() {
  std::lock_guard<std::mutex> lock(this->stateMutex_);
  if (!this->loopFuture_.valid()) {
    return false;
  }
  this->stop_ = true;
  rpc_.rpcInterruptGetNextAsyncResponse(); // interrupt waiting for cometbft RPC responses
  this->setPauseState(); // must reset any pause state otherwise it won't ever finish
  this->loopFuture_.wait();
  this->loopFuture_.get(); // joins with the workerLoop thread and sets the future to invalid
  // The loopFuture (workerLoop) is responsible for calling cleanup(), irrespective of
  // the ending state (FINSIHED vs TERMINATED).
  resetError(); // stop() clears any error status
  setState(CometState::STOPPED);
  return true;
}

void CometImpl::runCometBFT(
  const std::vector<std::string>& cometArgs, std::string* outStdout, std::string* outStderr,
  std::string instanceId
) {
  std::unique_ptr<boost::process::child> process;
  std::shared_ptr<std::atomic<bool>> processDone = std::make_shared<std::atomic<bool>>(false);
  doStartCometBFT(cometArgs, process, processDone, outStdout, outStderr, instanceId);
  int runTries = 100; // Wait at most 10 seconds for cometbft to finish normally
  while (!(*processDone) && --runTries > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  // Check timeout first
  bool timedOut = !(*processDone);
  // Ensure it is stopped
  doStopCometBFT(process, instanceId);
  // If it timed out, report it
  if (timedOut) {
    // Workaround for static method that can be called by an instance
    std::string ii;
    if (!instanceId.empty()) {
      ii = instanceId + "|";
    }
    throw DynamicException(ii + "runCometBFT() timed out while waiting for cometbft child process; terminated it. ");
  }
}

void CometImpl::checkCometBFT() {
  std::string cometOut, cometErr;
  // This throws an exception if it can't find cometbft, for example
  runCometBFT({ "version" }, &cometOut, &cometErr);
  // Right now we expect an exact cometbft version to pair with the Comet driver.
  // "0.38.19+be5677c" is the version for "git checkout v0.38.19" + modifying the code.
  // This version includes our replacement of sha256 with eth sha3 for Tx hash and TxKey.
  // Unfortunately, the git commit hex varies in length depending on the machine
  // (not sure why), so we will check for a "version+" prefix only.
  const std::string expectedVersionPrefix = "0.38.19+";
  if (!cometOut.starts_with(expectedVersionPrefix)) {
    throw DynamicException("Expected version prefix [" + expectedVersionPrefix + "] from cometbft, got version [" + cometOut + "] instead");
  }
}

Bytes CometImpl::getCometAddressFromPubKey(Bytes pubKey) {
  using namespace CryptoPP;
  byte shaDigest[SHA256::DIGESTSIZE];
  SHA256().CalculateDigest(shaDigest, pubKey.data(), pubKey.size());
  byte ripemdDigest[RIPEMD160::DIGESTSIZE];
  RIPEMD160().CalculateDigest(ripemdDigest, shaDigest, SHA256::DIGESTSIZE);
  return Bytes(ripemdDigest, ripemdDigest + RIPEMD160::DIGESTSIZE);
}

void CometImpl::setState(const CometState& state) {
  LOGTRACE("Set comet state: " + std::to_string((int)state));
  auto oldState = state;
  this->state_ = state;
  listener_->cometStateTransition(this->state_, oldState);
  if (this->pauseState_ == this->state_) {
    LOGTRACE("Pausing at comet state: " + std::to_string((int)state));
    while (this->pauseState_ == this->state_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    LOGTRACE("Unpausing at comet state: " + std::to_string((int)state));
  }
}

void CometImpl::setError(const std::string& errorStr) {
  LOGDEBUG("Comet ERROR raised: " + errorStr);
  this->errorStr_ = errorStr;
  // If we raise an error condition, with an error message, but the error code
  // is still unset, then set the error to the generic CometError::ERROR value.
  if (this->errorCode_ == CometError::NONE) {
    this->errorCode_ = CometError::ERROR;
  }
  // Publish the error code and message together to startup waiters.
  this->status_.store(false, std::memory_order_release);
}

void CometImpl::setErrorCode(CometError errorCode) {
  LOGDEBUG("Comet ERROR raised (code): " + std::to_string(static_cast<int>(errorCode)));
  this->errorCode_ = errorCode;
}

void CometImpl::resetError() {
  this->status_ = true;
  this->errorStr_ = "";
  this->errorCode_ = CometError::NONE;
}

void CometImpl::cleanup() {

  // Close the RPC connection, if any
  rpc_.rpcStopConnection();

  // Stop the CometBFT node, if any
  //
  // NOTE: It is *probably* not necessary to sync with our ABCI callback handlers, since
  //  the cometbft process should catch the SIGTERM we send its way and wait for its own
  //  in-flight ABCI calls to us to finish before it exits.
  // Things will not be smooth if SIGTERM fails (it shouldn't unless something bad is
  //  going on) and stopCometBFT() reverts to kill -9 cometbft. But then again, processes
  //  crashing arbitrarily has to be handled anyways, and if SIGTERM is not working, then
  //  we already entered a failure mode -- not tryharding to fix it is acceptable.
  // From CometBFT docs (https://docs.cometbft.com/v1.0/explanation/core/running-in-production):
  //  "Signal handling: We catch SIGINT and SIGTERM and try to clean up nicely."
  stopCometBFT();

  // Stop and destroy the ABCI net engine, if any
  if (abciServer_) {
    LOGTRACE("Waiting for abciServer_ networking to stop running (a side-effect of the cometbft process exiting.)");
    // wait up to 4s for the ABCI connection to close from the cometbft end
    // we don't actually need to wait at all for this, but it's arguably better if cometbft is gone
    //   before we close the ABCI app server.
    int waitRunningTries = 200;
    while (abciServer_->running() && --waitRunningTries > 0) {
      LOGXTRACE("abciServer_ networking not stopped yet, waiting...");
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (waitRunningTries) {
      LOGTRACE("abciServer_ networking has stopped running, we can now stop the ABCI net engine.");
    } else {
      LOGDEBUG("WARNING: abciServer_ has not stopped running after waiting (cometbft might still be up); will stop the ABCI net engine regardless.");
    }
    abciServer_->stop();
    LOGTRACE("abciServer_ networking engine stopped.");
    abciServer_.reset();
    LOGTRACE("abciServer_ networking engine destroyed.");
  } else {
    LOGTRACE("No abciServer_ instance, so nothing to do.");
  }

  // Reset what we know about the cometbft store state (this is the default state if the block store is empty)
  lastCometBFTBlockHeight_ = 0;
  lastCometBFTAppHash_ = "";

  // Reset the prevHash helper.
  lastCometBFTBlockHash_.clear();
  lastCometBFTBlockHashHeight_ = 0;

  // Reset any state we might have as an ABCIHandler
  infoCount_ = 0; // needed for the TESTING_COMET -> TESTED_COMET state transition.
  rpcPort_ = 0;
  p2pPort_ = 0;
  std::unique_lock<std::mutex> resetValidatorPubKeyLock(this->validatorPubKeyMutex_);
  this->validatorPubKey_.clear();
  resetValidatorPubKeyLock.unlock();
  std::unique_lock<std::mutex> resetNodeIdLock(this->nodeIdMutex_);
  this->nodeId_ = ""; // only known after "comet/config/node_key.json" is set and "cometbft show-node-id" is run.
  resetNodeIdLock.unlock();
}

void CometImpl::startCometBFT(const std::vector<std::string>& cometArgs, bool saveOutput) {
  try {
    if (saveOutput) {
      doStartCometBFT(cometArgs, process_, processDone_, &processStdout_, &processStderr_, instanceIdStr_);
    } else {
      doStartCometBFT(cometArgs, process_, processDone_, nullptr, nullptr, instanceIdStr_);
    }
  } catch (const std::exception& ex) {
    // A non-recoverable error
    // The ABCI server will be stopped/collected during stop()
    setErrorCode(CometError::FATAL);
    throw DynamicException("Exception in startCometBFT(): " + std::string(ex.what()));
  }
}

void CometImpl::stopCometBFT() {
  doStopCometBFT(process_);
}

void CometImpl::doStartCometBFT(
  const std::vector<std::string>& cometArgs, std::unique_ptr<boost::process::child>& process,
  std::shared_ptr<std::atomic<bool>> processDone, std::string* processStdout, std::string* processStderr,
  std::string instanceId
) {
  if (process) {
    throw DynamicException("process is already running.");
  }

  // Workaround for static method that can be called by an instance
  std::string ii;
  if (!instanceId.empty()) {
    ii = instanceId + "|";
  }

  if (processStdout) { *processStdout = ""; }
  if (processStderr) { *processStderr = ""; }
  if (processDone) { *processDone = false; }

  // execute either setpriv or cometbft directly
  boost::filesystem::path exec_path;
  std::vector<std::string> exec_args;

  // create a std::vector<boost::filesystem::path> that has the current directory ('.') prepended
  // to the system PATH and use that to search for cometbft (will search current dir first).
  // Note that boost::this_process::path() is the default second argument to boost::process::search_path
  std::vector<boost::filesystem::path> searchPaths = boost::this_process::path();
  searchPaths.insert(searchPaths.begin(), ".");

  // Search for the cometbft executable in current directory and system PATH
  boost::filesystem::path cometbft_exec_path = boost::process::search_path(COMETBFT_EXECUTABLE, searchPaths);
  if (cometbft_exec_path.empty()) {
    throw DynamicException("cometbft executable not found in current directory or system PATH");
  }
  SLOGXTRACE(ii+"cometbft exec path: " + cometbft_exec_path.string());

  // Search for setsid, which is used to prevent cometbft from receiving SIGINT (CTRL+C from terminal).
  boost::filesystem::path setsid_exec_path = boost::process::search_path("setsid");
  if (setsid_exec_path.empty()) {
    SLOGWARNING(ii+"setsid utility not found in system PATH (usually found at /usr/bin/setsid). cometbft child process will not be protected from SIGINT (e.g. terminal CTRL+C).");
  } else {
    SLOGXTRACE(ii+"setsid exec path: " + cometbft_exec_path.string());
  }

  // Search for setpriv, which is used to make sure cometbft receives SIGTERM if the BDK process exits or is killed
  boost::filesystem::path setpriv_exec_path = boost::process::search_path("setpriv");
  if (setpriv_exec_path.empty()) {
    // setpriv not found, so just run cometbft directly, which is less good and requires the node
    // operator to run its own watchdog or handle dangling cometbft processes.
    SLOGWARNING(ii+"setpriv utility not found in system PATH (usually found at /usr/bin/setpriv). cometbft child process will not be automatically terminated if this BDK node process crashes.");
  } else {
    SLOGXTRACE(ii+"setpriv exec path: " + setpriv_exec_path.string());
  }

  // Set the exec_path depending on which one of the three executables we will run directly.
  // (the others that follow, if any, are parameters, since setsid and setpriv take programs as arguments).
  if (!setsid_exec_path.empty()) {
    exec_path = setsid_exec_path;
    if (!setpriv_exec_path.empty()) {
      exec_args = {
        setpriv_exec_path.string(),
        "--pdeathsig", "SIGTERM",
        "--"
      };
    }
    exec_args.push_back(cometbft_exec_path.string());
  } else {
    if (!setpriv_exec_path.empty()) {
      exec_path = setpriv_exec_path;
      exec_args = {
        "--pdeathsig", "SIGTERM",
        "--",
        cometbft_exec_path.string()
      };
    } else {
      exec_path = cometbft_exec_path;
    }
  }

  // CometBFT arguments are always arguments, and pushed at the end
  exec_args.insert(exec_args.end(), cometArgs.begin(), cometArgs.end());

  std::string argsString;
  for (const auto& arg : exec_args) { argsString += arg + " "; }
  SLOGTRACE(ii+"Launching " + exec_path.string() + " with arguments: " + argsString);

  // Launch the process
  auto bpout = std::make_shared<boost::process::ipstream>();
  auto bperr = std::make_shared<boost::process::ipstream>();
  process = std::make_unique<boost::process::child>(
    exec_path,
    boost::process::args(exec_args),
    boost::process::std_out > *bpout,
    boost::process::std_err > *bperr
  );

  std::string pidStr = std::to_string(process->id());
  SLOGTRACE(ii+"Launched cometbft with PID: " + pidStr);

  // Spawn two detached threads to pump stdout and stderr to bdk.log.
  // They should go away naturally when process is terminated.
  std::thread stdout_thread([bpout, pidStr, processStdout, processDone, ii]() {
    std::string line;
    while (*bpout && std::getline(*bpout, line) && !line.empty()) {
      if (processStdout) {
        GLOGXTRACE(ii + "CometBFT: " + line);
        *processStdout += line + '\n';
      } else {
        // Leaving cometbft output to TRACE is probably optimal.
        // This makes DEBUG logs far less verbose (when the bug is unrelated to consensus traffic).
        GLOGTRACE(ii + "CometBFT: " + line);
      }
    }
    // remove trailing \n so that e.g. the node id from cometbft show-node-id is exactly processStdout without a need to trim it.
    if (processStdout) { if (!processStdout->empty()) { processStdout->pop_back(); } }
    GLOGTRACE(ii+"cometbft stdout stream pump thread finished, cometbft pid = " + pidStr);
    if (processDone) { *processDone = true; } // if actually interested in reading processStderr_ you can just e.g. sleep(1s) first
  });
  std::thread stderr_thread([bperr, pidStr, processStderr, ii]() {
    std::string line;
    while (*bperr && std::getline(*bperr, line) && !line.empty()) {
      if (processStderr) {
        GLOGXTRACE(ii + "CometBFT(stderr): " + line);
        *processStderr += line + '\n';
      } else {
        // Leaving cometbft output to TRACE is probably optimal.
        // This makes DEBUG logs far less verbose (when the bug is unrelated to consensus traffic).
        // NOTE: CometBFT WAL log messages are sent to stderr.
        GLOGTRACE(ii + "CometBFT(stderr): " + line);
      }
    }
    if (processStderr) { if (!processStderr->empty()) { processStderr->pop_back(); } }
    GLOGTRACE(ii+"cometbft stderr stream pump thread finished, cometbft pid = " + pidStr);
  });
  stdout_thread.detach();
  stderr_thread.detach();
}

void CometImpl::doStopCometBFT(std::unique_ptr<boost::process::child>& process, std::string instanceId) {
  // Workaround for static method that can be called by an instance
  std::string ii;
  if (!instanceId.empty()) {
    ii = instanceId + "|";
  }

  // if process is running then we will send SIGTERM to it and if needed SIGKILL
  if (process) {
    SLOGTRACE(ii+"Terminating CometBFT process");
    // terminate the process
    pid_t pid = process->id();
    try {
      process->terminate(); // SIGTERM (graceful termination, equivalent to terminal CTRL+C/SIGINT)
      SLOGTRACE(ii+"Process with PID " + std::to_string(pid) + " terminated");
      process->wait();  // Ensure the process is fully terminated
      SLOGTRACE(ii+"Process with PID " + std::to_string(pid) + " joined");
    } catch (const std::exception& ex) {
      // This is bad, and if it actually happens, we need to be able to do something else here to ensure the process disappears
      //   because we don't want a process using the data directory and using the socket ports.
      SLOGWARNING(ii+"Failed to terminate process: " + std::string(ex.what()));
      // Fallback: Forcefully kill the process using kill -9
      try {
        std::string killCommand = "kill -9 " + std::to_string(pid);
        SLOGINFO(ii+"Attempting to force kill process with PID " + std::to_string(pid) + " using kill -9");
        int result = std::system(killCommand.c_str());
        if (result == 0) {
          SLOGINFO(ii+"Successfully killed process with PID " + std::to_string(pid) + " using kill -9");
        } else {
          SLOGWARNING(ii+"Failed to kill process with PID " + std::to_string(pid) + " using kill -9. Error code: " + std::to_string(result));
        }
      } catch (const std::exception& ex2) {
        SLOGERROR(ii+"Failed to execute kill -9: " + std::string(ex2.what()));
      }
    }
    process.reset(); // this signals that we are ready to call startCometBFT() again
    SLOGTRACE(ii+"CometBFT process terminated");
  }
}

void CometImpl::workerLoop() {
  LOGTRACE("Comet worker thread: started");
  // So basically we take every exception that can be thrown in the inner worker loop and if
  //   we catch one it means the Comet driver goes into TERMINATED state and we record the
  //   error condition as an error message.
  // In case of error (exception), before explicitly throwing the exception a custom error
  //   code should have already been set. If an explicit error code wasn't set, then the
  //   setError() method will set one internally.
  // Both FINISHED and TERMINATED state transitions only trigger AFTER we have cleaned up
  // the state. Note that you *cannot* reenter Comet via Comet::stop() from that callback!
  try {
    workerLoopInner();
    LOGTRACE("Comet worker thread: finishing normally (calling cleanup)");
    cleanup();
    LOGTRACE("Comet worker thread: finished normally (cleanup done, setting FINISHED state)");
    setState(CometState::FINISHED); // state transition callback CANNOT reenter Comet::stop()
  } catch (const std::exception& ex) {
    setError("Exception caught in comet worker thread: " + std::string(ex.what()));
    LOGTRACE("Comet worker thread: finishing with error (calling cleanup)");
    cleanup();
    LOGTRACE("Comet worker thread: finished with error (cleanup done, setting TERMINATED state)");
    setState(CometState::TERMINATED); // state transition callback CANNOT reenter Comet::stop()
  }
}

void CometImpl::workerLoopInner() {

  LOGTRACE("Comet worker: started");

  // If we are stopping, then quit
  while (!stop_) {

    LOGTRACE("Comet worker: start loop");

    // --------------------------------------------------------------------------------------
    // If this is a continue; and we are restarting the cometbft workerloop, ensure that any
    //   state and connections from the previous attempt are wiped out, regardless of the
    //   state they were previously in.
    // Continue; should ONLY be used for errors we know are transient and that we don't want
    //   to notify the application, just silently try again.

    cleanup();

    LOGTRACE("Comet worker: running configuration step");

    // --------------------------------------------------------------------------------------
    // Run configuration step (writes to the comet/config/* files before running cometbft)
    //
    // The global option rootPath from options.json tells us the root data directory for BDK.
    // The Comet worker thread works by expecting a rootPath + /comet/ directory to be the
    //   home directory used by its managed cometbft instance.
    //
    // Before BDK will work with comet, it already needs to have access to all the consensus
    //   parameters it needs to configure cometbft with. These parameters must all be
    //   given to BDK itself, via e.g. options.json. So any parameters needed for cometbft
    //   must be first modeled as BDK parameters which are then passed through.
    //
    // If the home directory does not exist, it must be initialized using `cometbft init`,
    //   and then the configuration must be modified with the relevant parameters supplied
    //   to the BDK, such as validator keys.
    //
    // NOTE: It is cometbft's job to determine whether the node is acting as a
    //   validator or not. In options.json we can infer whether the node can ever be acting
    //   as a validator by checking whether cometBFT::privValidatorKey is set, but that is all;
    //   whether it is currently a validator or not is up to the running network. In the
    //   future we may want to unify the Options constructors into just one, and leave the
    //   initialization of "non-validator nodes" as the ones that set the
    //   cometBFT::privValidatorKey option to empty or undefined.
    //
    // node_key.json can also be forced to a known value. This should be the default behavior,
    //   since deleting the comet/* directory (as an e.g. recovery strategy) would cause a
    //   peer to otherwise regenerate their node key, which would impact its persistent
    //   connection to other nodes that have explicitly configured themselves to connect
    //   to the node id that specific node/peer.

    setState(CometState::CONFIGURING);

    const std::string rootPath = options_.getRootPath();
    const std::string cometPath = rootPath + "/comet/";
    const std::string cometConfigPath = cometPath + "config/";
    const std::string cometConfigGenesisPath = cometConfigPath + "genesis.json";
    const std::string cometConfigNodeKeyPath = cometConfigPath + "node_key.json";
    const std::string cometConfigPrivValidatorKeyPath = cometConfigPath + "priv_validator_key.json";
    const std::string cometConfigTomlPath = cometConfigPath + "config.toml";

    const std::string cometUNIXSocketPath = cometPath + "abci.sock";

    LOGINFO("Options RootPath: " + options_.getRootPath());

    json opt = options_.getCometBFT(); // TODO: Make it read getCometBFT() from options...

    if (opt.is_null()) {
      LOGWARNING("Configuration option cometBFT is null.");
    } else {
      // Never log the full cometBFT options object: it contains node and
      // validator private keys. Only the nonsecret top-level option names are
      // logged so startup remains diagnosable.
      std::string configuredOptionNames;
      if (opt.is_object()) {
        for (const auto& [optionName, optionValue] : opt.items()) {
          (void)optionValue;
          if (!configuredOptionNames.empty()) configuredOptionNames += ", ";
          configuredOptionNames += optionName;
        }
      } else {
        configuredOptionNames = "non-object value";
      }
      LOGTRACE("Configuration option cometBFT is set; keys: " + configuredOptionNames);
    }

    bool hasGenesis = opt.contains(COMET_OPTION_GENESIS_JSON);
    json genesisJSON = json::object();
    if (hasGenesis) genesisJSON = opt[COMET_OPTION_GENESIS_JSON];

    bool hasPrivValidatorKey = opt.contains(COMET_OPTION_PRIV_VALIDATOR_KEY_JSON);
    json privValidatorKeyJSON = json::object();
    if (hasPrivValidatorKey) privValidatorKeyJSON = opt[COMET_OPTION_PRIV_VALIDATOR_KEY_JSON];

    bool hasNodeKey = opt.contains(COMET_OPTION_NODE_KEY_JSON);
    json nodeKeyJSON = json::object();
    if (hasNodeKey) nodeKeyJSON = opt[COMET_OPTION_NODE_KEY_JSON];

    // If configToml_ options to force isn't null, we need apply them here.
    if (!configToml_.is_null()) {
      // The override object may contain arbitrary operator-supplied values, so
      // log only its shape and never its contents.
      LOGTRACE(
        "CometBFT config.toml overrides are set (" +
        std::to_string(configToml_.is_object() ? configToml_.size() : 0) +
        " top-level keys)."
      );
      // Need opt to not be null
      if (opt.is_null()) {
        opt = {};
      }
      if (!opt.contains(COMET_OPTION_CONFIG_TOML)) {
        // Did not have a "config.toml" key, so just create it with the entire override
        opt[COMET_OPTION_CONFIG_TOML] = configToml_;
      } else {
        // Apply configToml_ on top of the existing "config.toml" config object
        LOGXTRACE("Applying CometBFT config.toml overrides to the existing config.toml option.");
        std::function<void(json&, const json&)> mergeJsonObjectFn = [&](json& target, const json& source) {
          for (auto& [key, value] : source.items()) {
            if (target.contains(key) && target[key].is_object() && value.is_object()) {
              mergeJsonObjectFn(target[key], value);
            } else {
              target[key] = value;
            }
          }
        };
        mergeJsonObjectFn(opt[COMET_OPTION_CONFIG_TOML], configToml_);
        LOGXTRACE("Applied CometBFT config.toml overrides to the existing config.toml option.");
      }
    }

    bool hasConfigToml = opt.contains(COMET_OPTION_CONFIG_TOML);
    json configTomlJSON = json::object();
    if (hasConfigToml) configTomlJSON = opt[COMET_OPTION_CONFIG_TOML];

    bool hasP2PPort = configTomlJSON.contains("p2p") &&
                      configTomlJSON["p2p"].is_object() &&
                      configTomlJSON["p2p"].contains("laddr") &&
                      configTomlJSON["p2p"]["laddr"].is_string();

    bool hasRPCPort = configTomlJSON.contains("rpc") &&
                      configTomlJSON["rpc"].is_object() &&
                      configTomlJSON["rpc"].contains("laddr") &&
                      configTomlJSON["rpc"]["laddr"].is_string();

    // --------------------------------------------------------------------------------------
    // Sanity check configuration

    if (!hasGenesis) {
      // Cannot proceed with an empty comet genesis spec on options.json.
      setErrorCode(CometError::CONFIG);
      throw DynamicException("CometBFT config option " + COMET_OPTION_GENESIS_JSON + " is empty.");
    } else {
      // Genesis JSON is not a secret, but it is large and may embed operator
      // data; log presence only and keep the useful chain/validator status
      // elsewhere (chain_id, validator public key, node ID).
      LOGINFO("CometBFT config option " + COMET_OPTION_GENESIS_JSON + " is set.");
    }

    if (!hasPrivValidatorKey) {
      LOGINFO("CometBFT config option " + COMET_OPTION_PRIV_VALIDATOR_KEY_JSON + " is empty.");
    } else {
      // Never dump the private validator key material.
      LOGINFO("CometBFT config option " + COMET_OPTION_PRIV_VALIDATOR_KEY_JSON + " is set.");
    }

    if (!hasNodeKey) {
      LOGINFO("CometBFT config option " + COMET_OPTION_NODE_KEY_JSON + " is empty.");
    } else {
      // Never dump the node private key material.
      LOGINFO("CometBFT config option " + COMET_OPTION_NODE_KEY_JSON + " is set.");
    }

    if (!hasConfigToml) {
      LOGINFO("CometBFT config option " + COMET_OPTION_CONFIG_TOML + " is empty.");
    } else {
      // Never dump the full config.toml option object; operators may put
      // sensitive values in arbitrary fields.
      LOGINFO("CometBFT config option " + COMET_OPTION_CONFIG_TOML + " is set.");
    }

    if (!hasP2PPort) {
      setErrorCode(CometError::CONFIG);
      throw DynamicException("CometBFT config option p2p::laddr is empty (or isn't a string).");
    } else {
      std::string p2pLaddr = configTomlJSON["p2p"]["laddr"];
      LOGTRACE("CometBFT config option p2p::laddr found: " + p2pLaddr);
      size_t lastColonPos = p2pLaddr.find_last_of(':');
      if (lastColonPos == std::string::npos || lastColonPos + 1 >= p2pLaddr.size()) {
        setErrorCode(CometError::CONFIG);
        throw DynamicException("CometBFT config option p2p::laddr is invalid: can't find port number.");
      }
      std::string portStr = p2pLaddr.substr(lastColonPos + 1);
      try {
        p2pPort_ = std::stoi(portStr);
      } catch (const std::exception& e) {
        setErrorCode(CometError::CONFIG);
        throw DynamicException("CometBFT config option p2p::laddr is invalid: port value is ivalid: " + portStr);
      }
    }

    if (!hasRPCPort) {
      setErrorCode(CometError::CONFIG);
      throw DynamicException("CometBFT config option rpc::laddr is empty (or isn't a string).");
    } else {
      std::string rpcLaddr = configTomlJSON["rpc"]["laddr"];
      LOGTRACE("CometBFT config option rpc::laddr found: " + rpcLaddr);
      size_t lastColonPos = rpcLaddr.find_last_of(':');
      if (lastColonPos == std::string::npos || lastColonPos + 1 >= rpcLaddr.size()) {
        setErrorCode(CometError::CONFIG);
        throw DynamicException("CometBFT config option rpc::laddr is invalid: can't find port number.");
      }
      std::string portStr = rpcLaddr.substr(lastColonPos + 1);
      try {
        rpcPort_ = std::stoi(portStr);
      } catch (const std::exception& e) {
        setErrorCode(CometError::CONFIG);
        throw DynamicException("CometBFT config option rpc::laddr is invalid: port value is ivalid: " + portStr);
      }
    }

    // --------------------------------------------------------------------------------------
    // Read some BDK Options and force them over cometBFT options

    // Options["chainID"] overwrites Options["cometBFT"]["genesis.json"]["chain_id"]
    //
    // The "genesis.json" key inside the "cometBFT" key in Options is used as the content to
    //   write out as the entire config/genesis.json file for cometbft. In that JSON file, you
    //   will see the a "chain_id" string-type key (the chain ID according to cometbft):
    //
    //   {
    //     "chain_id" : "..."
    //   }
    //
    // This key will ALWAYS be set to the string conversion of Options::getChainID(), that is
    //   to the "chainID" option in our BDK Options object. It does not matter what the user
    //   sets in "cometBFT": { "genesis.json" : { "chain_id" : "xxxxx" ...
    //
    std::string forceCometBFTChainId = std::to_string(options_.getChainID());
    if (genesisJSON.contains("chain_id")) {
      // Ideally, the "chain_id" key should not even be there.
      if (genesisJSON["chain_id"].is_string()) {
        std::string discardedCometChainId = genesisJSON["chain_id"];
        if (discardedCometChainId.size() > 0) { // setting it to an empty string is just another way to say it is unset
          LOGWARNING("CometBFT chain_id option is set to '" + discardedCometChainId + "'; will be overwritten by BDK chainID option.");
        }
      } else if (!genesisJSON["chain_id"].is_null()) { // if it is null, it is effectively unset
        LOGWARNING("CometBFT chain_id option is set (to a non-string value); will be overwritten by BDK chainID option.");
      }
    }
    genesisJSON["chain_id"] = forceCometBFTChainId;
    LOGTRACE("CometBFT chain_id set to '" + forceCometBFTChainId + "' (BDK chainID option).");

    // --------------------------------------------------------------------------------------
    // BDK root path must be set up before the Comet worker is started.

    // If rootPath does not exist for some reason, quit.
    if (!std::filesystem::exists(rootPath)) {
      setErrorCode(CometError::FATAL);
      throw DynamicException("Root path not found: " + rootPath);
    }

    // --------------------------------------------------------------------------------------
    // If comet home directory does not exist inside rootPath, then create it via
    //   cometbft init. It will be created with all required options with standard values.

    if (!std::filesystem::exists(cometPath)) {
      LOGTRACE("Comet worker: creating comet directory");

      // run cometbft init cometPath to create the cometbft directory with default configs
      runCometBFT({ "init", "--home=" + cometPath}, nullptr, nullptr, instanceIdStr_);

      // check it exists now, otherwise halt node
      if (!std::filesystem::exists(cometPath)) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Could not create cometbft home directory");
      }
    }

    if (!std::filesystem::exists(cometConfigPath)) {
      // comet/config/ does not exist for some reason, which means the comet/ directory is broken
      setErrorCode(CometError::DATA);
      throw DynamicException("CometBFT home directory is broken: it doesn't have a config/ subdirectory");
    }

    LOGTRACE("Comet worker: comet directory exists");

    // --------------------------------------------------------------------------------------
    // Comet home directory exists; check its configuration is consistent with the current
    //   BDK configuration options. If it isn't then sync them all here.

    // Validate the priv_validator_key option before any comet file is replaced.
    // A malformed pub_key must be a DATA error observed with every preexisting
    // file untouched, not an error reported only after node_key.json,
    // priv_validator_key.json or genesis.json have already been overwritten.
    if (hasPrivValidatorKey) {
      if (!privValidatorKeyJSON.contains("pub_key") || !privValidatorKeyJSON["pub_key"].is_object()) {
        setErrorCode(CometError::DATA);
        throw DynamicException("CometBFT priv_validator_key.json pub_key field is missing or invalid.");
      }
      const json& pubKeyObject = privValidatorKeyJSON["pub_key"];
      if (!pubKeyObject.contains("value") || !pubKeyObject["value"].is_string()) {
        setErrorCode(CometError::DATA);
        throw DynamicException("CometBFT priv_validator_key.json pub_key::value field is missing or invalid.");
      }
      std::string validatorPubKeyStr = pubKeyObject["value"].get<std::string>();
      std::scoped_lock scopedLock(this->validatorPubKeyMutex_);
      validatorPubKey_ = base64::decode_into<Bytes>(validatorPubKeyStr);
      LOGINFO("Validator public key: " + Hex::fromBytes(validatorPubKey_).get());
    }

    // Sanity check the existence of the config.toml file
    if (!std::filesystem::exists(cometConfigTomlPath)) {
      setErrorCode(CometError::DATA);
      throw DynamicException("Comet config.toml file does not exist: " + cometConfigTomlPath);
    }

    // Open and parse the main comet config file (config.toml)
    toml::table configToml;
    try {
      configToml = toml::parse_file(cometConfigTomlPath);
    } catch (const toml::parse_error& err) {
      setErrorCode(CometError::DATA);
      throw DynamicException("Error parsing TOML file: " + std::string(err.description()));
    }

    // Set config.toml option values specified in "cometBFT": { "config.toml": { ... } }
    using Level = std::tuple<toml::table*, json*, std::string>;
    std::stack<Level> stack;
    stack.push(Level{configToml.as_table(), &configTomlJSON, std::string("")});
    while (!stack.empty()) {
      auto [currentTable, currentJson, currentPrefix] = stack.top();
      stack.pop();
      for (const auto& [key, value] : currentJson->items()) {
        std::string logKey = currentPrefix.empty() ? key : currentPrefix + "." + key;
        if (value.is_object()) {
          // nested table
          if (!currentTable->contains(key)) {
            currentTable->insert_or_assign(key, toml::table());
          }
          auto* nestedTable = currentTable->at(key).as_table();
          if (!nestedTable) {
            setErrorCode(CometError::CONFIG);
            throw DynamicException("Failed to create or access nested config.toml table for config JSON key: " + logKey);
          }
          stack.push(Level(nestedTable, &value, logKey)); // push nested object onto the stack
        } else {
          std::string configType;
          bool unsupportedType = false;
          if (value.is_boolean()) {
            configType = "boolean";
            currentTable->insert_or_assign(key, toml::value(value.get<bool>()));
          } else if (value.is_number()) {
            // Preserve the JSON scalar type in the emitted TOML, but only where the
            // target key's existing TOML type can accept it. Rendering every number
            // through get<double>() silently turns integer overrides into TOML
            // floats (which integer-typed CometBFT keys cannot decode) and loses
            // precision above 2^53. The decision is made per existing TOML node so
            // an incompatible numeric override is rejected before the config.toml
            // rewrite instead of silently changing that node's type.
            const bool keyExists = currentTable->contains(key);
            const toml::node* existingNode = keyExists ? &currentTable->at(key) : nullptr;
            const bool existingIsString = existingNode != nullptr && existingNode->is_string();
            const bool existingIsInteger = existingNode != nullptr && existingNode->is_integer();
            const bool existingIsFloating = existingNode != nullptr && existingNode->is_floating_point();
            // A numeric override of an existing TOML string is only accepted for
            // CometBFT duration fields, and that decision is made from the key's
            // identity, never from the current string's text. Deriving it from the
            // text let a real non-duration key whose persisted value happened to be
            // duration-like (for example moniker = "2s" written by an earlier string
            // override) be silently rewritten to "<integer>s" on the next start of
            // the same home instead of failing with CometError::CONFIG. The allow-list
            // below is the set of real CometBFT 0.38 config.toml keys whose vendor
            // type is a duration string; every other existing string key is rejected.
            const auto isCometDurationKey = [](const std::string& keyName) -> bool {
              return keyName == "consensus.timeout_commit"
                  || keyName == "consensus.peer_gossip_sleep_duration"
                  || keyName == "consensus.timeout_propose"
                  || keyName == "consensus.timeout_prevote"
                  || keyName == "consensus.timeout_precommit"
                  || keyName == "rpc.timeout_broadcast_tx_commit"
                  || keyName == "mempool.recheck_interval"
                  || keyName == "p2p.flush_throttle_timeout"
                  || keyName == "statesync.discovery_time"
                  || keyName == "statesync.chunk_request_timeout"
                  || keyName == "statesync.chunk_fetcher_timeout"
                  || keyName == "storage.pruning_interval";
            };
            const bool existingIsDurationKey =
              existingIsString && isCometDurationKey(logKey);
            if (value.is_number_unsigned() || value.is_number_integer()) {
              int64_t intValue = 0;
              if (value.is_number_unsigned()) {
                const uint64_t unsignedValue = value.get<uint64_t>();
                if (unsignedValue > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                  setErrorCode(CometError::CONFIG);
                  throw DynamicException(
                    "CometBFT config.toml numeric override out of int64 range for key: " + logKey
                  );
                }
                intValue = static_cast<int64_t>(unsignedValue);
              } else {
                intValue = value.get<int64_t>();
              }
              // CometBFT duration fields are TOML strings (e.g. "2s"), not floats and
              // not raw nanosecond integers. For these known keys, accept an integer
              // override but emit the vendor-native duration string.
              if (existingIsString) {
                if (!existingIsDurationKey) {
                  // Never silently change the TOML type of an existing string value.
                  setErrorCode(CometError::CONFIG);
                  throw DynamicException(
                    "Refusing integer override of existing string config.toml key: " + logKey
                  );
                }
                configType = "duration-string";
                currentTable->insert_or_assign(key, toml::value(std::to_string(intValue) + "s"));
              } else if (existingNode != nullptr && !existingIsInteger) {
                // An integer override cannot replace a floating, boolean, table,
                // array or datetime node without silently changing its type.
                setErrorCode(CometError::CONFIG);
                throw DynamicException(
                  "Refusing integer override of incompatible existing config.toml key type: " + logKey
                );
              } else {
                configType = "integer";
                currentTable->insert_or_assign(key, toml::value(intValue));
              }
            } else {
              const double doubleValue = value.get<double>();
              if (!std::isfinite(doubleValue)) {
                setErrorCode(CometError::CONFIG);
                throw DynamicException(
                  "CometBFT config.toml numeric override is not finite for key: " + logKey
                );
              }
              if (existingIsInteger) {
                // A fractional override of an integer-typed key would otherwise be
                // written as a TOML float and fail later inside CometBFT.
                setErrorCode(CometError::CONFIG);
                throw DynamicException(
                  "Refusing fractional override of existing integer config.toml key: " + logKey
                );
              }
              if (existingNode != nullptr && !existingIsFloating) {
                setErrorCode(CometError::CONFIG);
                throw DynamicException(
                  "Refusing fractional override of incompatible existing config.toml key type: " + logKey
                );
              }
              configType = "float";
              currentTable->insert_or_assign(key, toml::value(doubleValue));
            }
          } else if (value.is_string()) {
            configType = "string";
            currentTable->insert_or_assign(key, toml::value(value.get<std::string>()));
          } else if (value.is_array()) {
            // Arrays are only supported for the three pinned CometBFT keys whose
            // vendor schema declares them as []string. The decision is made from
            // the key's identity, never from the shape of the supplied JSON: an
            // arbitrary array, an array of objects, or a mixed/typed array for any
            // other key stays a bounded CONFIG error instead of being written as a
            // TOML array the pinned CometBFT could not decode. This mirrors the
            // key-identity rule already used for numeric duration overrides.
            //
            // The identity is the structural table path, never the dot-joined
            // display string: a root-level literal key named
            // "rpc.cors_allowed_origins" (or an rpc sub-table key whose name
            // merely resembles a pinned field) has the same logKey but is not
            // the pinned nested rpc table field and must stay rejected.
            // currentPrefix is the literal parent table key at depth one, so
            // requiring exactly "rpc" plus an exact field key below matches the
            // real TOML structure.
            const bool isCometStringArrayKey =
              currentPrefix == "rpc"
              && (key == "cors_allowed_origins"
               || key == "cors_allowed_methods"
               || key == "cors_allowed_headers");
            if (!isCometStringArrayKey) {
              configType = "array";
              unsupportedType = true;
            } else {
              // The pinned schema declares these keys as []string, so an existing
              // TOML node must already be an array. Replacing a scalar, boolean or
              // table would silently change the key's TOML type.
              const bool keyExists = currentTable->contains(key);
              const toml::node* existingNode = keyExists ? &currentTable->at(key) : nullptr;
              if (existingNode != nullptr && !existingNode->is_array()) {
                setErrorCode(CometError::CONFIG);
                throw DynamicException(
                  "Refusing string-array override of incompatible existing config.toml key type: " + logKey
                );
              }
              // Every element must be a JSON string; nested arrays, objects,
              // numbers, booleans and nulls are rejected before the config.toml
              // rewrite. An empty array is valid and is emitted as `[]`.
              toml::array stringArray;
              for (const auto& element : value) {
                if (!element.is_string()) {
                  setErrorCode(CometError::CONFIG);
                  throw DynamicException(
                    "CometBFT config.toml string-array override requires string elements for key: " + logKey
                  );
                }
                stringArray.push_back(element.get<std::string>());
              }
              configType = "string-array";
              currentTable->insert_or_assign(key, std::move(stringArray));
            }
          } else if (value.is_null()) {
            configType = "null";
            unsupportedType = true;
          } else if (value.is_binary()) {
            configType = "binary";
            unsupportedType = true;
          } else {
            configType = "UNKNOWN!";
            unsupportedType = true;
          }
          if (unsupportedType) {
            setErrorCode(CometError::CONFIG);
            throw DynamicException("Unsupported config JSON value type '" + configType + "' for key: " + logKey);
          }
          // Log only the key and its resolved type: operator-supplied values may
          // be secrets (for example credentials embedded in a moniker or an RPC
          // address), so the value itself must never reach the logs.
          LOGTRACE("Setting " + configType + " config: " + logKey);
        }
      }
    }

    // Below are all config.toml option values that are always forced
    configToml.insert_or_assign("abci", "socket"); // gets overwritten by --abci, and this is the default value anyway
    configToml.insert_or_assign("proxy_app", "unix://" + cometUNIXSocketPath); // gets overwritten by --proxy_app
    // Forced values that live inside sub-tables need the sub-table to exist. A config.toml may
    // omit the table entirely (CometBFT can generate a minimal file), or it may contain a
    // non-table value under that key (e.g. `storage = "scalar"`). In the first case we create
    // the missing table; in the second case we fail with a bounded CONFIG error instead of
    // dereferencing a null table pointer.
    auto resolveForcedTable = [&](const std::string& tableKey, const std::string& forcedBy) -> toml::table& {
      auto tableIt = configToml.find(tableKey);
      if (tableIt == configToml.end()) {
        LOGTRACE("Forced config.toml table '" + tableKey + "' is missing; creating it for " + forcedBy);
        tableIt = configToml.insert_or_assign(tableKey, toml::table()).first;
      }
      toml::table* table = tableIt->second.as_table();
      if (table == nullptr) {
        setErrorCode(CometError::CONFIG);
        throw DynamicException("Invalid config.toml: key '" + tableKey + "' must be a table to apply forced option " + forcedBy);
      }
      return *table;
    };

    resolveForcedTable("storage", "storage.discard_abci_responses")
      .insert_or_assign("discard_abci_responses", toml::value(true)); // This "saves considerable disk space" according to CometBFT docs
    resolveForcedTable("rpc", "rpc.max_body_bytes")
      .insert_or_assign("max_body_bytes", COMET_RPC_MAX_BODY_BYTES);
    // Since the RPC port should be made accessible for local (loopback) connections only, it can
    // accept unsafe comands if we need it to.
    //configToml["rpc"].as_table()->insert_or_assign("unsafe", toml::value(true));

    // --------------------------------------------------------------------------------------
    // Publish the new key/genesis/TOML file set only after every deterministic
    // configuration check above has succeeded: the existing config.toml was
    // parsed, every supported JSON override was converted with its type checked,
    // and the forced sub-table shapes were validated. A rejected configuration
    // therefore leaves all preexisting comet files byte-identical.
    //
    // Remaining limit (documented, not eliminated): a crash between these file
    // replacements can still leave a mixed old/new set on disk. This change only
    // guarantees that *deterministic* CONFIG/DATA rejections happen before the
    // first replacement.
    if (hasNodeKey) {
      std::ofstream outputFile(cometConfigNodeKeyPath);
      if (!outputFile.is_open()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Cannot open comet nodeKey file for writing: " + cometConfigNodeKeyPath);
      }
      outputFile << nodeKeyJSON.dump(4);
      outputFile.close();
      if (outputFile.fail()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Failed to write comet nodeKey file: " + cometConfigNodeKeyPath);
      }
    }

    if (hasPrivValidatorKey) {
      std::ofstream outputFile(cometConfigPrivValidatorKeyPath);
      if (!outputFile.is_open()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Cannot open comet privValidatorKey file for writing: " + cometConfigPrivValidatorKeyPath);
      }
      outputFile << privValidatorKeyJSON.dump(4);
      outputFile.close();
      if (outputFile.fail()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Failed to write comet privValidatorKey file: " + cometConfigPrivValidatorKeyPath);
      }
    }

    // NOTE: If genesis option is required, must test for it earlier.
    if (hasGenesis) {
      std::ofstream outputFile(cometConfigGenesisPath);
      if (!outputFile.is_open()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Cannot open comet genesis file for writing: " + cometConfigGenesisPath);
      }
      outputFile << genesisJSON.dump(4);
      outputFile.close();
      if (outputFile.fail()) {
        setErrorCode(CometError::FATAL);
        throw DynamicException("Failed to write comet genesis file: " + cometConfigGenesisPath);
      }
    }

    // Atomically replace config.toml. The complete TOML document is staged in a
    // sibling temporary file on the same filesystem, written with explicit POSIX
    // write/fsync/close calls so a write, flush or close failure is detected
    // before the destination is touched, and then committed with a single
    // rename(). The rename is the only commit point: any failure before it
    // leaves the prior complete config.toml byte-identical (the old truncating
    // std::ofstream destroyed it before the write was known to have succeeded)
    // and removes the staging file.
    //
    // A process killed in the middle of the write cannot run cleanup, so it may
    // leave a stale ".bdk-tmp" behind. That file is never read as a config: the
    // next configuration run unconditionally removes it before staging its own
    // document, so a stale temp cannot become the published config.toml.
    //
    // The prior file's mode is carried over to the replacement before the
    // rename. Ownership is preserved too when the process is privileged enough
    // to set it (root); otherwise the staged file keeps the creating user's
    // ownership, which is the normal expectation for a single-user home.
    const std::string configTomlTempPath = cometConfigTomlPath + ".bdk-tmp";

    std::error_code configTomlStatusEc;
    const std::filesystem::file_status configTomlPriorStatus =
      std::filesystem::status(cometConfigTomlPath, configTomlStatusEc);
    const bool configTomlHadPriorFile =
      !configTomlStatusEc && configTomlPriorStatus.type() != std::filesystem::file_type::not_found;

    // Discard any staging file left by an interrupted earlier attempt.
    std::error_code configTomlStaleEc;
    std::filesystem::remove(configTomlTempPath, configTomlStaleEc);

    auto removeConfigTomlTemp = [&]() {
      std::error_code cleanupEc;
      std::filesystem::remove(configTomlTempPath, cleanupEc);
    };

    int configTomlTempFd = -1;
    try {
      // Serialize the full document first so a TOML rendering error cannot
      // leave any file behind either.
      std::ostringstream configTomlStream;
      configTomlStream << configToml;
      const std::string configTomlDocument = configTomlStream.str();

      configTomlTempFd = ::open(
        configTomlTempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600
      );
      if (configTomlTempFd < 0) {
        setErrorCode(CometError::FATAL);
        throw DynamicException(
          "Could not open temporary file for writing: " + configTomlTempPath +
          ": " + std::strerror(errno)
        );
      }

      const char* configTomlData = configTomlDocument.data();
      std::size_t configTomlRemaining = configTomlDocument.size();
      while (configTomlRemaining > 0) {
        const ssize_t written = ::write(
          configTomlTempFd, configTomlData, configTomlRemaining
        );
        if (written < 0) {
          if (errno == EINTR) continue;
          setErrorCode(CometError::FATAL);
          throw DynamicException(
            "Could not write temporary file: " + configTomlTempPath +
            ": " + std::strerror(errno)
          );
        }
        configTomlData += written;
        configTomlRemaining -= static_cast<std::size_t>(written);
      }

      if (configTomlHadPriorFile) {
        struct stat configTomlPriorStat;
        if (::stat(cometConfigTomlPath.c_str(), &configTomlPriorStat) == 0) {
          if (::fchmod(configTomlTempFd, configTomlPriorStat.st_mode & 07777) != 0) {
            setErrorCode(CometError::FATAL);
            throw DynamicException(
              "Could not preserve config.toml permissions on temporary file: " +
              configTomlTempPath + ": " + std::strerror(errno)
            );
          }
          // Only a privileged process may change ownership; best effort here.
          if (::geteuid() == 0) {
            ::fchown(configTomlTempFd, configTomlPriorStat.st_uid, configTomlPriorStat.st_gid);
          }
        }
      }

      if (::fsync(configTomlTempFd) != 0) {
        setErrorCode(CometError::FATAL);
        throw DynamicException(
          "Failed to flush temporary file properly: " + configTomlTempPath +
          ": " + std::strerror(errno)
        );
      }
      // Test-only fault injection: close(2) on a regular local file is not
      // portably reproducible from outside the process, so the focused
      // regression sets BDK_TEST_ONLY_COMET_CONFIG_CLOSE_FAILURE in a
      // disposable child to exercise this close-failure branch. The variable is
      // never set by the daemon or by normal tests, and the file descriptor is
      // still closed before the injected failure is reported so the staging
      // file is removed by the shared cleanup below instead of being renamed.
      const bool configTomlCloseInjectedFailure =
        std::getenv("BDK_TEST_ONLY_COMET_CONFIG_CLOSE_FAILURE") != nullptr;
      const int configTomlCloseResult = ::close(configTomlTempFd);
      if (configTomlCloseResult != 0 || configTomlCloseInjectedFailure) {
        const int configTomlCloseError =
          (configTomlCloseResult != 0) ? errno : EIO;
        configTomlTempFd = -1;
        setErrorCode(CometError::FATAL);
        throw DynamicException(
          "Failed to close temporary file properly: " + configTomlTempPath +
          ": " + std::strerror(configTomlCloseError)
        );
      }
      configTomlTempFd = -1;

      if (::rename(configTomlTempPath.c_str(), cometConfigTomlPath.c_str()) != 0) {
        setErrorCode(CometError::FATAL);
        throw DynamicException(
          "Could not atomically replace config.toml: " + std::string(std::strerror(errno))
        );
      }

      // Make the rename itself durable. The document is already committed at
      // this point, so a directory fsync failure must not be reported as a
      // failed configuration: log and continue.
      const std::filesystem::path configTomlDir =
        std::filesystem::path(cometConfigTomlPath).parent_path();
      if (!configTomlDir.empty()) {
        const int configTomlDirFd = ::open(
          configTomlDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC
        );
        if (configTomlDirFd >= 0) {
          if (::fsync(configTomlDirFd) != 0) {
            LOGWARNING(std::string("Could not fsync comet config directory after config.toml replace: ") +
              std::strerror(errno));
          }
          ::close(configTomlDirFd);
        }
      }
    } catch (...) {
      if (configTomlTempFd >= 0) ::close(configTomlTempFd);
      removeConfigTomlTemp();
      throw;
    }

    setState(CometState::CONFIGURED);

    LOGTRACE("Comet configured");

    // --------------------------------------------------------------------------------------
    // Check if quitting
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Run cometbft inspect and check that everything is as expected.

    LOGTRACE("Inspecting comet");

    setState(CometState::INSPECTING_COMET);

    // Run cometbft show-node-id to figure out what the node ID is
    LOGTRACE("Fetching own cometbft node-id...");

    std::string showNodeIdStdout;
    try {
      runCometBFT({ "show-node-id", "--home=" + cometPath }, &showNodeIdStdout, nullptr, instanceIdStr_);
    } catch (const std::exception& ex) {
      setErrorCode(CometError::RUN);
      throw DynamicException("Exception caught when trying to run cometbft show-node-id: " + std::string(ex.what()));
    }

    if (showNodeIdStdout.size() != 40) {
      setErrorCode(CometError::FAIL);
      throw DynamicException("Got a cometbft node-id of unexpected size (!= 40 hex chars): [" + showNodeIdStdout + "]");
    }

    LOGINFO("Node ID: " + showNodeIdStdout);
    std::unique_lock<std::mutex> lock(this->nodeIdMutex_);
#if defined(BUILD_TESTS)
    if(nodeIdProbeForTest_) nodeIdProbeForTest_(0,lock.owns_lock());
#endif
    this->nodeId_ = showNodeIdStdout;
    lock.unlock();
#if defined(BUILD_TESTS)
    if(nodeIdProbeForTest_) {
      const bool stillOwns=lock.owns_lock();
      // Observe the raw-unlock ownership contradiction before it reaches the
      // destructor. Only this installed test probe relinquishes the stale
      // owner so the baseline can shut down normally without a second unlock.
      if(stillOwns) lock.release();
      nodeIdProbeForTest_(1,stillOwns);
    }
#endif

    // Check if quitting
    if (stop_) break;

    // Here we need to inspect the current state of the cometbft node.
    // Any error thrown will close the running cometbft inspect since it's tracked by process_, just like
    //   cometbft start (regular node) is.

    LOGTRACE("Starting cometbft inspect");

    // start cometbft inspect
    try {
      std::vector<std::string> cometArgs = {
        "inspect",
        "--home=" + cometPath
      };
      startCometBFT(cometArgs, true);
    } catch (const std::exception& ex) {
      setErrorCode(CometError::RUN);
      throw DynamicException("Exception caught when trying to run cometbft inspect: " + std::string(ex.what()));
    }

    LOGTRACE("Starting RPC connection (inspect)");

    // start RPC connection
    int inspectRpcTries = 50; //5s
    bool inspectRpcSuccess = false;
    while (inspectRpcTries-- > 0 && !stop_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (rpc_.rpcStartConnection(rpcPort_)) {
        inspectRpcSuccess = true;
        break;
      }
      LOGTRACE("Retrying RPC connection (inspect): " + std::to_string(inspectRpcTries));
    }

    LOGTRACE("Done starting RPC connection");

    // Check if quitting
    if (stop_) break;

    if (!inspectRpcSuccess) {
      setErrorCode(CometError::RPC_TIMEOUT);
      throw DynamicException("Can't connect to the cometbft RPC port (inspect).");
    }

    json insRes;
    LOGTRACE("Making header RPC call");
    if (!rpc_.rpcSyncCall("header", json::object(), insRes)) {
      setErrorCode(CometError::RPC_CALL_FAILED);
      throw DynamicException("ERROR: cometbft inspect RPC header call failed: " + insRes.dump());
    }

    LOGTRACE("cometbft inspect RPC header call returned OK: "+ insRes.dump());

    // We got an inspect latest header response; parse it to figure out
    //  lastCometBFTBlockHeight_ and lastCometBFTAppHash_.
    if (!insRes.is_object() || !insRes.contains("result") || !insRes["result"].is_object()) {
      setErrorCode(CometError::RPC_BAD_RESPONSE);
      throw DynamicException("Invalid or missing 'result' in cometbft inspect header response.");
    }
    if (!insRes["result"].contains("header")) {
      setErrorCode(CometError::RPC_BAD_RESPONSE);
      throw DynamicException("Invalid or missing 'header' in cometbft inspect header response.");
    }
    const auto& header = insRes["result"]["header"];
    if (header.is_null()) {
      // Header is null, which is valid and indicates an empty block store
      LOGTRACE("Header is null; block store is empty.");
    } else {
      if ((!header.contains("height") || !header["height"].is_string())) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Missing or invalid 'height' in header.");
      }
      if ((!header.contains("app_hash") || !header["app_hash"].is_string())) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Missing or invalid 'app_hash' in header.");
      }
      // Got a non-empty header response, so we are past genesis in the cometbft store
      lastCometBFTBlockHeight_ = header["height"].get<std::string>().empty() ? 0 : std::stoull(header["height"].get<std::string>());
      lastCometBFTAppHash_ = header["app_hash"].get<std::string>();
      LOGTRACE("Parsed header successfully; last block height: " + std::to_string(lastCometBFTBlockHeight_) + ", last app_hash = " + lastCometBFTAppHash_);
    }

    // Check if quitting
    if (stop_) break;

    // If there is at least one block (lastCometBFTBlockHeight_ >= 1) then retrieve the
    // last block (full data), update lastCometBFTBlockHash_ and lastCometBFTBlockHashHeight_,
    // and then pass on the full block json response to the application.
    //
    // NOTE: Here we could also just use the more lightweight "blockchain" RPC endpoint instead
    // of retrieving the full block, which is less data to load (since no tx data), and then avoid
    // passing the full lastBlock into currentCometBFTHeight() which probably isn't needed (odds
    // are currentCometBFTHeight() will load a different, earlier full block if it needs one, since
    // it has to probably find and load a snapshot that is earlier than lastCometBFTBlockHeight_,
    // due to how CometBFT tends to roll back its own consensus by -1 height when it reboots).
    // On the other hand, it doesn't really hurt (loading 1 extra block is fine), and this works
    // as a way to update lastCometBFTBlockHash_ and lastCometBFTBlockHashHeight_.
    json lastBlock;
    if (lastCometBFTBlockHeight_ > 0) {
      // If there's at least one block, retrieve the full block, update our last block hash tracker,
      // then pass the full block data to currentCometBFTHeight.
      json params = { {"height", std::to_string(lastCometBFTBlockHeight_)} };
      LOGTRACE("Making block RPC call for height: " + std::to_string(lastCometBFTBlockHeight_));
      if (!rpcSyncCall("block", params, lastBlock)) {
        setErrorCode(CometError::RPC_CALL_FAILED);
        // We can dump lastBlock here because it is a failed response (don't dump a successful json
        // response for full block data since that includes all txs, which could be huge).
        throw DynamicException("ERROR: cometbft inspect RPC block call failed: " + lastBlock.dump());
      }
      if (!lastBlock.is_object() || !lastBlock.contains("result") || !lastBlock["result"].is_object()) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Invalid or missing 'result' in cometbft inspect block response.");
      }
      if (!lastBlock["result"].contains("block_id")) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Invalid or missing 'block_id' in cometbft inspect block response.");
      }
      const auto& block_id = lastBlock["result"]["block_id"];
      if ((!block_id.contains("hash") || !block_id["hash"].is_string())) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Missing or invalid 'hash' in block: ");
      }
      std::string hashStr = block_id["hash"].get<std::string>();
      try {
        lastCometBFTBlockHash_ = Hex(hashStr).bytes();
      } catch (const std::exception& ex) {
        setErrorCode(CometError::RPC_BAD_RESPONSE);
        throw DynamicException("Invalid 'hash' in block: " + hashStr);
      }
      lastCometBFTBlockHashHeight_ = lastCometBFTBlockHeight_;
      LOGTRACE("Parsed block successfully; last block hash: " + hashStr);
    }

    // Notify the application of the height that CometBFT has in its block store.
    // If the application is ahead of this, it will need a strategy to cope with it.
    // NOTE: This callback may load state snapshots and take an arbitrarily long time to complete.
    listener_->currentCometBFTHeight(lastCometBFTBlockHeight_, lastBlock);

    // --------------------------------------------------------------------------------------
    // Intermediary hold state that the app can setPauseState() at and then use the RPC
    //  call method to check anything it wants.

    // Check if quitting
    if (stop_) break;

    LOGTRACE("Inspect running (breakpoint)");

    setState(CometState::INSPECT_RUNNING);

    // --------------------------------------------------------------------------------------
    // Finished inspect step.

    LOGTRACE("Finishing inspect");

    rpc_.rpcStopConnection();

    stopCometBFT();

    setState(CometState::INSPECTED_COMET);

    LOGTRACE("Inspected comet");

    // --------------------------------------------------------------------------------------
    // Check if quitting
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Start our cometbft application's ABCI socket server; make sure it is started.

    LOGTRACE("Starting ABCI");

    setState(CometState::STARTING_ABCI);

    // start the ABCI server
    abciServer_ = std::make_unique<ABCIServer>(this, cometUNIXSocketPath);
    if (!abciServer_->start()) {
      setErrorCode(CometError::ABCI_SERVER_FAILED);
      throw DynamicException("Comet failed: ABCI server failed to start (immediate)");
    }

    // the ABCI server listen socket will probably be up and running after this sleep.
    std::this_thread::sleep_for(std::chrono::seconds(1));

    if (stop_) break;

    // if it is not running by now then it is probably because starting the ABCI server failed.
    if (!abciServer_->running()) {
      setErrorCode(CometError::ABCI_SERVER_FAILED);
      throw DynamicException("Comet failed: ABCI server failed to start (delayed)");
    }

    setState(CometState::STARTED_ABCI);

    LOGTRACE("Started ABCI");

    // --------------------------------------------------------------------------------------
    // Check if quitting
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Run cometbft start, passing the socket address of our ABCI server as a parameter.

    LOGTRACE("Starting comet");

    setState(CometState::STARTING_COMET);

    // run cometbft which will connect to our ABCI server
    try {

      // ABCI server needs to be up and running at this point, which we ensured above.

      // CometBFT arguments
      //
      // We are making it so that an abci.sock file within the root of the
      //   CometBFT home directory ("cometPath" below) is the proxy_app
      //   URL. That is, each home directory can only be used for one
      //   running and communicating pair of BDK <-> CometBFT.
      //
      std::vector<std::string> cometArgs = {
        "start",
        "--abci=socket",
        "--proxy_app=unix://" + cometUNIXSocketPath,
        "--home=" + cometPath
      };

      startCometBFT(cometArgs, false);

    } catch (const std::exception& ex) {
      setErrorCode(CometError::RUN);
      throw DynamicException("Exception caught when trying to run cometbft start: " + std::string(ex.what()));
    }

    setState(CometState::STARTED_COMET);

    LOGTRACE("Started comet");

    // --------------------------------------------------------------------------------------
    // Check if quitting
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Test cometbft: check that the node has started successfully.

    LOGTRACE("Testing comet");

    setState(CometState::TESTING_COMET);

    // First, wait to receive an ABCI Info callback, which is part of the initial handshake sequence,
    //   as cometbft has to know what is the current state (e.g. current block height) of the ABCI app.
    uint64_t testingStartTime = Utils::getCurrentTimeMillisSinceEpoch();
    while (!stop_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      // Info is a reliable call; cometbft always calls it to figure out what
      //  is the last block height that we have so it will e.g. replay from there.
      if (this->infoCount_ > 0) {
        break;
      }
      // Time out in 10 seconds, should never happen
      uint64_t currentTime = Utils::getCurrentTimeMillisSinceEpoch();
      if (currentTime - testingStartTime >= 10000) {
        setErrorCode(CometError::ABCI_TIMEOUT);
        throw DynamicException("Timed out while waiting for an Info call from cometbft");
      }
    }

    // Check if quitting
    if (stop_) break;

    // Start RPC connection
    LOGTRACE("Will connect to cometbft RPC at port: " + std::to_string(rpcPort_));
    int rpcTries = 50; //5s
    bool rpcSuccess = false;
    while (rpcTries-- > 0 && !stop_) {
      // wait first, otherwise 1st connection attempt always fails
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (rpc_.rpcStartConnection(rpcPort_)) {
        rpcSuccess = true;
        break;
      }
      LOGTRACE("Retrying RPC connection: " + std::to_string(rpcTries));
    }

    // Check if quitting
    if (stop_) break;

    // So, it turns out that in some kinds of failed-to-start node scenarios, the RPC port will not be available.
    // As far as we know, some of these failure modes may be recoverable with a retry.
    if (!rpcSuccess) {
      setErrorCode(CometError::RPC_TIMEOUT);
      throw DynamicException("Can't connect to the cometbft RPC port (RPC test).");
    }

    // Test the RPC connection (and also check node health)
    // Make a sample RPC call using the persisted connection
    json healthResult;
    if (!rpc_.rpcSyncCall("health", json::object(), healthResult)) {
      setErrorCode(CometError::RPC_CALL_FAILED);
      throw DynamicException("ERROR: cometbft RPC health call failed: " + healthResult.dump());
    }
    LOGTRACE("cometbft RPC health call returned OK: " + healthResult.dump());

    setState(CometState::TESTED_COMET);

    LOGTRACE("Tested comet");

    // --------------------------------------------------------------------------------------
    // Check if quitting
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Main loop.
    // Dispatch async callbacks to the CometListener when Comet async calls are fulfilled.

    setState(CometState::RUNNING);

    LOGTRACE("Comet is running");

    // NOTE: If this loop breaks for whatever reason without !stop being true, we will be
    //       in the TERMINATED state, which is there to catch bugs.
    while (!stop_) {

      // --------------------------------------------------------------------------------
      // Application/internal ABCI failure is fatal. Individual peer transport faults
      //   retire only that session; the pinned Comet child supervises its established
      //   channels and exits on loss, which the RPC health path detects below.
      // --------------------------------------------------------------------------------

      if (!abciServer_->running()) {
        setErrorCode(CometError::ABCI_SERVER_FAILED);
        throw DynamicException("ABCIServer is not running (ABCI connection with cometbft has been closed.");
      }

      // --------------------------------------------------------------------------------
      // Check RPC connection health and power-cycle it if needed.
      // Only throw an error if the RPC connection can't be immediately reestablished,
      //   which might mean the cometbft process died.
      // In any case, being unable to connect to the RPC port is sufficiently bad to
      //   warrant failing the entire driver connection.
      // --------------------------------------------------------------------------------

      if (!rpc_.rpcCheckConnection()) {
        LOGWARNING("Cometbft RPC connection (RPC port: " + std::to_string(rpcPort_) + ") has failed or closed. Will attempt to restart it.");
        LOGINFO("Cometbft RPC connection: stopping...");
        rpc_.rpcStopConnection();
        LOGINFO("Cometbft RPC connection: stopped. Restarting...");
        if (!rpc_.rpcStartConnection()) {
          // Can't reboot the RPC connection for whatever reason (maybe the cometbft process just crashed)
          setErrorCode(CometError::RPC_TIMEOUT);
          throw DynamicException("Can't reconnect to the cometbft RPC port.");
        }
        LOGINFO("Cometbft RPC connection restarted successfully.");
      }

      // --------------------------------------------------------------------------------
      // Process all ready-to-read async RPC responses here
      // Interrupted if stop_ is detected
      // --------------------------------------------------------------------------------

      CometRPCRequestType requestData;
      json requestResponseJson;
      uint64_t requestId;
      while (!stop_) {

        // Fetch an async-call RPC response (any one)
        // This request waits up to 100ms (in a condition variable, i.e. thread is in wait mode)
        requestId = rpc_.rpcGetNextAsyncResponse(requestResponseJson, requestData, 100);
        if (requestId == 0) {
          break; // Done pumping out all pending responses, so go check the quit flag, ...
        }
        bool requestSuccess = ! requestResponseJson.contains("error");

        // Process the RPC response, which you know what it is depending on the type of the requestData
        // You MUST define a new requestData type for each supported async RPC call, since all async RPC
        // calls have their responses pulled here, and the type of the response that is pulled determines
        // which CometListener callback method gets invoked.
        std::visit([&](auto&& arg) {
          using T = std::decay_t<decltype(arg)>;
          if constexpr (std::is_same_v<T, TxSendType>) {
            const Bytes& tx = arg;
            std::string txHash = "";
            if (requestSuccess && requestResponseJson.contains("result") && requestResponseJson["result"].contains("hash")) {
              txHash = requestResponseJson["result"]["hash"].get<std::string>();
            }
            listener_->sendTransactionResult(requestId, requestSuccess, requestResponseJson, txHash, tx);

          } else if constexpr (std::is_same_v<T, TxCheckType>) {
            const std::string& txHash = arg;
            listener_->checkTransactionResult(requestId, requestSuccess, requestResponseJson, txHash);

          } else if constexpr (std::is_same_v<T, GetBlockType>) {
            const uint64_t& blockHeight = arg;
            listener_->getBlockResult(requestId, requestSuccess, requestResponseJson, blockHeight);

          } else if constexpr (std::is_same_v<T, DefaultAsyncRPCType>) {
            const std::string& method = std::get<0>(arg);
            const json& params = std::get<1>(arg);

            listener_->rpcAsyncCallResult(requestId, requestSuccess, requestResponseJson, method, params);

          } else {
            // Bug, should never happen.
            // For example, rpcGetNextAsyncResponse() should not return any request marked with T{} (from sync calls)
            LOGERROR("Internal error: got unknown RPC result type!");
          }
        }, requestData);
      }

      // --------------------------------------------------------------------------------
      // If we are stopping, exit running state normally.
      // --------------------------------------------------------------------------------

      if (stop_) break;
    }

    LOGTRACE("Comet is no longer running");

    // --------------------------------------------------------------------------------------
    // If the main loop above exits and this is reached, it is because we are shutting down.
    // Will shut down cometbft, clean up and break loop.
    // stop_ *must* be set to true at this point.
    if (stop_) break;

    // --------------------------------------------------------------------------------------
    // Reaching here is a bug as stop_ *must* have been set to true.
    // This is useful to detect bugs in the RUNNING state loop above.

    setErrorCode(CometError::FATAL);
    throw DynamicException("Comet worker: exiting (loop end reached); this is an error!");
  }

  LOGTRACE("Comet worker: exiting (quit loop)");
}

// CometImpl's ABCIHandler implementation
//
// NOTE: the "bytes" field in a Protobuf .proto file is implemented as a std::string, which
//       is terrible. there is some support for absl::Cord for non-repeat bytes fields in
//       version 23 of Protobuf, and repeat bytes with absl::Cord is already supported internally
//       but is unreleased. not exactly sure how that would improve interfacing with our Bytes
//       (vector<uint8_t>) convention (maybe we'd change the Bytes typedef to absl::Cord), but
//       in the meantime we have to convert everything which involves one extra memory copy step
//       for every instance of a bytes field.

// Helper to convert the C++ implementation of a Protobuf "repeat bytes" field to std::vector<std::vector<uint8_t>>
void toBytesVector(const google::protobuf::RepeatedPtrField<std::string>& repeatedField, std::vector<Bytes>& result) {
  for (const auto& str : repeatedField) {
    result.emplace_back(str.begin(), str.end());
  }
}

// Helper to convert the C++ implementation of a Protobuf "bytes" field to std::vector<uint8_t>
Bytes toBytes(const std::string& str) {
  return Bytes(str.begin(), str.end());
}

// Helper to convert std::vector<uint8_t> to the C++ implementation of a Protobuf "bytes" field
std::string toStringForProtobuf(const Bytes& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

// Helper to convert a google.protobuf.Timestamp to uint64_t nanoseconds since epoch.
//
// A protobuf Timestamp carries a signed seconds value and a signed nanos value.
// Converting either one directly to uint64_t, or multiplying an out-of-range
// seconds value, silently wraps and hands a bogus block time to the listener.
// Reject everything that cannot be represented exactly as a nonnegative uint64
// nanosecond count before any listener or state code observes it.
uint64_t toNanosSinceEpoch(const google::protobuf::Timestamp& timestamp) {
  const int64_t seconds = timestamp.seconds();
  const int32_t nanos = timestamp.nanos();
  // These helpers are file-local free functions, not members, so the
  // member-context LOG*P macros (which reference `this`) cannot be used here.
  if (seconds < 0) {
    SLOGFATALP_THROW("ABCI timestamp has negative seconds: " + std::to_string(seconds));
  }
  if (nanos < 0 || nanos >= 1000000000) {
    SLOGFATALP_THROW("ABCI timestamp nanos out of range [0, 1000000000): " + std::to_string(nanos));
  }
  const uint64_t secondsUnsigned = static_cast<uint64_t>(seconds);
  const uint64_t nanosUnsigned = static_cast<uint64_t>(nanos);
  if (secondsUnsigned > (std::numeric_limits<uint64_t>::max() - nanosUnsigned) / 1000000000ULL) {
    SLOGFATALP_THROW("ABCI timestamp overflows uint64 nanoseconds: seconds=" + std::to_string(seconds) + " nanos=" + std::to_string(nanos));
  }
  return secondsUnsigned * 1000000000ULL + nanosUnsigned;
}

// Helper to validate the genesis timestamp seconds before they are converted to
// the uint64 microsecond domain used by State::initChain. The genesis handler
// preserves its historical whole-second precision. The ignored fraction must
// still be a valid protobuf nanos component before any listener can reset State.
uint64_t toGenesisEpochSeconds(const google::protobuf::Timestamp& timestamp) {
  const int64_t seconds = timestamp.seconds();
  if (seconds < 0) {
    SLOGFATALP_THROW("ABCI genesis timestamp has negative seconds: " + std::to_string(seconds));
  }
  if (timestamp.nanos() < 0 || timestamp.nanos() >= 1000000000) {
    SLOGFATALP_THROW("ABCI genesis timestamp nanos out of range [0, 1000000000): " + std::to_string(timestamp.nanos()));
  }
  const uint64_t secondsUnsigned = static_cast<uint64_t>(seconds);
  if (secondsUnsigned > std::numeric_limits<uint64_t>::max() / 1000000ULL) {
    SLOGFATALP_THROW("ABCI genesis timestamp overflows uint64 microseconds: seconds=" + std::to_string(seconds));
  }
  return secondsUnsigned;
}

void CometImpl::echo(const tendermint::abci::RequestEcho& req, tendermint::abci::ResponseEcho* res) {
  //res->set_message(req.message()); // This is done at the net/abci caller, we don't need to do it here.
  // This callback doesn't seem to be called for ABCI Sockets vs. ABCI gRPC? Not sure what's going on.
}

void CometImpl::flush(const tendermint::abci::RequestFlush& req, tendermint::abci::ResponseFlush* res) {
  // Nothing to do for now as all handlers should be synchronous.
}

void CometImpl::info(const tendermint::abci::RequestInfo& req, tendermint::abci::ResponseInfo* res) {
  uint64_t height;
  Bytes hashBytes;
  std::string appSemVer;
  uint64_t appVersion;
  listener_->getCurrentState(height, hashBytes, appSemVer, appVersion);

  // We cannot pass to cometbft an application height that is AHEAD of its block store. if we do that,
  // then cometbft just panics. Not sure if there's a way to force cometbft to just sync the block store
  // silently until it catches up to the application state.
  //
  // If the application hasn't reacted appropriately to the CometListener::currentCometBFTHeight() callback,
  // here we will have to error out, which is better than having cometbft error out downstream from this.
  if (lastCometBFTBlockHeight_ < height) {
    LOGFATALP_THROW("FATAL: Comet app height is " + std::to_string(height) + " but cometbft block store is at previous height " + std::to_string(lastCometBFTBlockHeight_));
  }

  std::string hashString(hashBytes.begin(), hashBytes.end());
  res->set_version(appSemVer);
  res->set_app_version(appVersion);
  res->set_last_block_height(height);
  res->set_last_block_app_hash(hashString);
  ++infoCount_;
}

void CometImpl::init_chain(const tendermint::abci::RequestInitChain& req, tendermint::abci::ResponseInitChain* res) {
  std::vector<CometValidatorUpdate> validatorUpdates;
  for (const auto& update : req.validators()) {
    CometValidatorUpdate validatorUpdate;
    validatorUpdate.publicKey = toBytes(update.pub_key().secp256k1());
    validatorUpdate.power = update.power();
    validatorUpdates.push_back(validatorUpdate);
  }

  const uint64_t genesisEpochSeconds = toGenesisEpochSeconds(req.time());

  Bytes hashBytes;
  listener_->initChain(genesisEpochSeconds, req.chain_id(), toBytes(req.app_state_bytes()), req.initial_height(), validatorUpdates, hashBytes);

  std::string hashString(hashBytes.begin(), hashBytes.end());
  res->set_app_hash(hashString);

  auto* consensus_params = res->mutable_consensus_params();

  // NOTE: initial_height, validator params, evidence params, validator pub key types, etc.
  // all that should be is in the genesis file so we assume we don't have to update or confirm these here.

  // Bind the exact custom CometBFT block limits to the same activation-bound values used by
  // BDK admission, proposal/finalize preflight, EVMC and RPC. The byte limit and the gas budget
  // are deliberately independent: max_bytes bounds serialized block size while max_gas bounds
  // execution work (and lets cometbft enforce the gasWanted reported by CheckTx).
  auto* block_params = consensus_params->mutable_block();
  block_params->set_max_bytes(COMETBFT_BLOCK_PARAM_MAX_BYTES);
  block_params->set_max_gas(COMETBFT_BLOCK_PARAM_MAX_GAS);

  // NOTE: From the cometbft docs:
  //  If InitChainResponse.Validators is empty, the initial validator set will be the InitChainRequest.Validators
  // Meaning we don't want to set validator nodes here; we just always accept what the genesis file provides.

  auto* abci_params = consensus_params->mutable_abci();

  // TODO/REVIEW: If we enable Vote Extensions (which we probably want to enable even if we aren't using them
  // for anything) here, we need to actually fill in vote extensions related ABCI request and response parameters
  // otherwise it won't work (you'll get consensus failures).
  //auto* vote_extensions_height = feature_params->mutable_vote_extensions_enable_height();
  //vote_extensions_height->set_value(1);

  // Do not enable vote extensions for now. https://docs.cometbft.com/v0.38/spec/abci/abci++_app_requirements#abciparamsvoteextensionsenableheight
  // 0 == disabled.
  abci_params->set_vote_extensions_enable_height(0);

  // TODO? configure its consensus parameters
  // auto* synchrony_params = res->mutable_consensus_params()->mutable_synchrony();
  // auto* precision = synchrony_params->mutable_precision();
  // precision->set_seconds(COMETBFT_PBTS_SYNCHRONY_PARAM_PRECISION_SECONDS);
  // precision->set_nanos(0);
  // auto* message_delay = synchrony_params->mutable_message_delay();
  // message_delay->set_seconds(COMETBFT_PBTS_SYNCHRONY_PARAM_MESSAGE_DELAY_SECONDS);
  // message_delay->set_nanos(0);
}

void CometImpl::prepare_proposal(const tendermint::abci::RequestPrepareProposal& req, tendermint::abci::ResponsePrepareProposal* res) {
  const auto& reqTxs = req.txs();

  CometBlock block;
  block.height = req.height();
  block.timeNanos = toNanosSinceEpoch(req.time());
  block.proposerAddr = toBytes(req.proposer_address());
  //NOTE: There is no block.hash value to set here
  if (lastCometBFTBlockHashHeight_ != 0 && block.height == lastCometBFTBlockHashHeight_ + 1) {
    // CometBlock::prevHash does not come from "this" ABCI call, but from the previous finalize_block call.
    // Shouldn't need this field to be filled in at this point, but why not.
    block.prevHash = lastCometBFTBlockHash_;
  }
  toBytesVector(reqTxs, block.txs);

  std::vector<size_t> txIds; // Populated by the listener.
  std::vector<Bytes> injectTxs; // Populated by the listener.
  bool noChange = false;

  listener_->buildBlockProposal(req.max_tx_bytes(), block, noChange, txIds, injectTxs);

  if (noChange) {
    // If no changes needed, then just copy all proposed txs into the ABCI response,
    // in the order that the CometBFT mempool has proposed to us.
    for (size_t i = 0; i < req.txs().size(); ++i) {
      res->add_txs(reqTxs[i]);
    }
  } else {
    // If there are changes needed, the client code will tell us the sequence in
    // which transactions have to be included in the block.
    // Ommitted tx indices from the list of transactions in the request mean these
    // transactions are not to be included at all in the block proposal).
    for (size_t i = 0; i < txIds.size(); ++i) {
      res->add_txs(reqTxs[txIds[i]]);
    }
  }

  // Right now, injectTxs is only for txIds, and so it currently just ignores noChange==true
  for (const Bytes& injectTx : injectTxs) {
    res->add_txs(toStringForProtobuf(injectTx));
  }
}

void CometImpl::process_proposal(const tendermint::abci::RequestProcessProposal& req, tendermint::abci::ResponseProcessProposal* res) {
  bool accept = false;

  CometBlock block;
  block.height = req.height();
  block.timeNanos = toNanosSinceEpoch(req.time());
  block.proposerAddr = toBytes(req.proposer_address());
  block.hash = toBytes(req.hash());
  if (lastCometBFTBlockHashHeight_ != 0 && block.height == lastCometBFTBlockHashHeight_ + 1) {
    // CometBlock::prevHash does not come from "this" ABCI call, but from the previous finalize_block call.
    // Shouldn't need this field to be filled in at this point, but why not.
    block.prevHash = lastCometBFTBlockHash_;
  }
  toBytesVector(req.txs(), block.txs);

  listener_->validateBlockProposal(block, accept);

  if (accept) {
    res->set_status(tendermint::abci::ResponseProcessProposal_ProposalStatus_ACCEPT);
  } else {
    res->set_status(tendermint::abci::ResponseProcessProposal_ProposalStatus_REJECT);
  }
}

void CometImpl::check_tx(const tendermint::abci::RequestCheckTx& req, tendermint::abci::ResponseCheckTx* res) {
  bool accept = false;
  int64_t gasWanted = -1;
  const bool recheck = (req.type() == tendermint::abci::CheckTxType::RECHECK);
  listener_->checkTx(toBytes(req.tx()), recheck, gasWanted, accept);
  int ret_code = 0;
  if (!accept) { ret_code = 1; }
  res->set_code(ret_code);
  if (gasWanted != -1) {
    res->set_gas_wanted(gasWanted);
  }
}

void CometImpl::commit(const tendermint::abci::RequestCommit& req, tendermint::abci::ResponseCommit* res) {
  uint64_t height;
  listener_->persistState(height);
  res->set_retain_height(height);
}

void CometImpl::finalize_block(const tendermint::abci::RequestFinalizeBlock& req, tendermint::abci::ResponseFinalizeBlock* res) {
  std::unique_ptr<CometBlock> block = std::make_unique<CometBlock>();
  block->height = req.height();
  block->timeNanos = toNanosSinceEpoch(req.time());
  block->proposerAddr = toBytes(req.proposer_address());
  block->hash = toBytes(req.hash());
  if (lastCometBFTBlockHashHeight_ != 0 && block->height == lastCometBFTBlockHashHeight_ + 1) {
    // CometBlock::prevHash does not come from "this" ABCI call, but from the previous finalize_block call.
    block->prevHash = lastCometBFTBlockHash_;
  }
  toBytesVector(req.txs(), block->txs);

  // Now that we have used it to fill in prevHash, update the last block hash value.
  lastCometBFTBlockHash_ = block->hash;
  lastCometBFTBlockHashHeight_ = block->height;

  Bytes hashBytes;
  std::vector<CometExecTxResult> txResults;
  std::vector<CometValidatorUpdate> validatorUpdates;

  // Moving the std::unique_ptr<CometBlock> nulls the local "block" variable, effectively
  // transferring ownership of the CometBlock object to the incomingBlock() impl.
  listener_->incomingBlock(std::move(block), hashBytes, txResults, validatorUpdates);

  // application must give us one txResult entry for every tx entry we have given it.
  // even fake transactions must generate results (they will have to generate fake results, e.g. success, 0 gas used, etc).
  if (txResults.size() != req.txs().size()) {
    LOGFATALP_THROW("FATAL: Comet incomingBlock got " + std::to_string(txResults.size()) + " txResults but txs size is " + std::to_string(req.txs().size()));
  }

  std::string hashString(hashBytes.begin(), hashBytes.end());
  res->set_app_hash(hashString);

  // Process all txResults generated by the listener (application of the Comet driver).
  for (int32_t i = 0; i < req.txs().size(); ++i) {
    // NOTE: There are other ExecTxResult fields which could be used:
    // https://docs.cometbft.com/v1.0/spec/abci/abci++_methods#exectxresult
    tendermint::abci::ExecTxResult* tx_result = res->add_tx_results();
    CometExecTxResult& txRes = txResults[i];
    tx_result->set_code(txRes.code);
    tx_result->set_gas_wanted(txRes.gasWanted);
    tx_result->set_gas_used(txRes.gasUsed);
  }

  // Relay validator update commands to cometbft
  for (const auto& validatorUpdate : validatorUpdates) {
    auto* update = res->add_validator_updates();
    update->set_power(validatorUpdate.power);
    tendermint::crypto::PublicKey* pubkey = update->mutable_pub_key();
    pubkey->set_secp256k1(toStringForProtobuf(validatorUpdate.publicKey));
  }

  // TODO: The Application can use FinalizeBlockRequest.decided_last_commit and FinalizeBlockRequest.misbehavior
  // to determine rewards and punishments for the validators.

  // TODO: We will have to support consensus param updates, which are done through here.
}

void CometImpl::query(const tendermint::abci::RequestQuery& req, tendermint::abci::ResponseQuery* res) {
  // Absorbed internally, may be used to implement other callbacks.

  // -------------------------------------------------------------------------------------
  // From the CometBFT doc:
  // -------------------------------------------------------------------------------------
  //  Query is a generic method with lots of flexibility to enable diverse sets of queries on application state.
  //
  //  The most important use of Query is to return Merkle proofs of the application state at some height that can be used for efficient application-specific light-clients.
  //
  //  CometBFT makes use of Query to filter new peers based on ID and IP, and exposes Query to the user over RPC.
  //  When CometBFT connects to a peer, it sends two queries to the ABCI application using the following paths, with no additional data:
  //   /p2p/filter/addr/<IP:PORT>, where <IP:PORT> denote the IP address and the port of the connection
  //   p2p/filter/id/<ID>, where <ID> is the peer node ID (ie. the pubkey.Address() for the peer’s PubKey)
  //  If either of these queries return a non-zero ABCI code, CometBFT will refuse to connect to the peer.
  //
  //  Note CometBFT has technically no requirements from the Query message for normal operation - that is, the ABCI app developer need not implement Query functionality if they do not wish to.
  // -------------------------------------------------------------------------------------

  // NOTE: We are not merklizing the machine state so we won't have light clients that can
  //       obtain state proofs. The proofs that we need will have to be based on transaction
  //       inclusion proofs (more specifically, tx execution receipt proofs, since Ethereum
  //       includes reverted transactions in blocks and thus in the tx merkle root hash).

  // TODO: Implement query for peer ID/IP rejection/filter (e.g. an IP address blacklist).
}

// NOTE: If we want to support snapshot sharing, we'll do that by zipping, splicing,
//       and creating a list of hashes for the per-block height DB directories generated
//       by the machine state save-to-db/load-from-db feature.
void CometImpl::list_snapshots(const tendermint::abci::RequestListSnapshots& req, tendermint::abci::ResponseListSnapshots* res) {
}
void CometImpl::offer_snapshot(const tendermint::abci::RequestOfferSnapshot& req, tendermint::abci::ResponseOfferSnapshot* res) {
}
void CometImpl::load_snapshot_chunk(const tendermint::abci::RequestLoadSnapshotChunk& req, tendermint::abci::ResponseLoadSnapshotChunk* res) {
}
void CometImpl::apply_snapshot_chunk(const tendermint::abci::RequestApplySnapshotChunk& req, tendermint::abci::ResponseApplySnapshotChunk* res) {
}

// NOTE: Not enabled in the protocol.
void CometImpl::extend_vote(const tendermint::abci::RequestExtendVote& req, tendermint::abci::ResponseExtendVote* res) {
}
void CometImpl::verify_vote_extension(const tendermint::abci::RequestVerifyVoteExtension& req, tendermint::abci::ResponseVerifyVoteExtension* res) {

}

// ---------------------------------------------------------------------------------------
// Comet class
// ---------------------------------------------------------------------------------------

Comet::Comet(CometListener* listener, std::string instanceIdStr, const Options& options, const json configToml)
  : instanceIdStr_(instanceIdStr)
{
  impl_ = std::make_unique<CometImpl>(listener, instanceIdStr, options, configToml);
}

Comet::~Comet() {
  impl_->stop();
}

#if defined(BUILD_TESTS)
namespace CometTesting {
namespace AbciPeerProbe {
template<class Tag, typename Tag::Member Pointer> struct Inspect {
  friend typename Tag::Member inspect(Tag) {return Pointer;}
};
struct Impl {using Member=std::unique_ptr<CometImpl> Comet::*;friend Member inspect(Impl);};
struct App {using Member=std::unique_ptr<ABCIServer> CometImpl::*;friend Member inspect(App);};
struct Net {using Member=std::shared_ptr<ABCINetServer> ABCIServer::*;friend Member inspect(Net);};
struct Sessions {using Member=std::vector<std::shared_ptr<ABCINetSession>> ABCINetServer::*;friend Member inspect(Sessions);};
struct Mutex {using Member=std::mutex ABCINetServer::*;friend Member inspect(Mutex);};
struct Socket {using Member=boost::asio::local::stream_protocol::socket ABCINetSession::*;friend Member inspect(Socket);};
struct Strand {using Member=boost::asio::strand<boost::asio::any_io_executor> ABCINetSession::*;friend Member inspect(Strand);};
template struct Inspect<Impl,&Comet::impl_>;
template struct Inspect<App,&CometImpl::abciServer_>;
template struct Inspect<Net,&ABCIServer::abciNetServer_>;
template struct Inspect<Sessions,&ABCINetServer::sessions_>;
template struct Inspect<Mutex,&ABCINetServer::sessionsMutex_>;
template struct Inspect<Socket,&ABCINetSession::socket_>;
template struct Inspect<Strand,&ABCINetSession::strand_>;
}
// Caller holds the actual worker at its RUNNING pause point, keeping its
// ABCIServer owner stable. Socket inspection/cut runs on each session strand.
json activeAbciPeersForTest(Comet& comet,int cutPid,int cutFd) {
  using namespace AbciPeerProbe;
  auto& impl=comet.*inspect(Impl{});
  auto& app=(*impl).*inspect(App{});
  auto net=(*app).*inspect(Net{});
  std::vector<std::shared_ptr<ABCINetSession>> sessions;
  {std::lock_guard lock((*net).*inspect(Mutex{}));sessions=(*net).*inspect(Sessions{});}
  json out={{"running_before",net->running()},{"peers",json::array()},{"cut",false}};
  for(auto session:sessions) {
    auto answer=std::make_shared<std::promise<json>>();auto result=answer->get_future();
    boost::asio::post((*session).*inspect(Strand{}),[session,answer,cutPid,cutFd] {
      auto& socket=(*session).*inspect(Socket{});ucred credentials{};socklen_t size=sizeof(credentials);
      json value={{"cut",false}};
      if(::getsockopt(socket.native_handle(),SOL_SOCKET,SO_PEERCRED,&credentials,&size)) value["error"]=errno;
      else {
        value["pid"]=credentials.pid;value["uid"]=credentials.uid;value["fd"]=socket.native_handle();
        if(credentials.pid==cutPid && (cutFd<0 || socket.native_handle()==cutFd)) value["cut"]=(::shutdown(socket.native_handle(),SHUT_RDWR)==0);
      }
      answer->set_value(std::move(value));
    });
    if(result.wait_for(std::chrono::seconds(2))!=std::future_status::ready) throw DynamicException("ABCI peer probe timed out");
    auto value=result.get();out["peers"].push_back(value);
    if(value.value("cut",false)) {out["cut"]=true;break;}
  }
  out["running_after"]=net->running();return out;
}
}
std::pair<size_t,size_t> Comet::asyncResponseCountsForTest() {return impl_->asyncResponseCountsForTest();}
void Comet::setNodeIdProbeForTest(std::function<void(unsigned,bool)> probe) {impl_->setNodeIdProbeForTest(std::move(probe));}
#endif

bool Comet::getStatus() {
  return impl_->getStatus();
}

const std::string& Comet::getErrorStr() {
  return impl_->getErrorStr();
}

CometError Comet::getErrorCode() {
  return impl_->getErrorCode();
}

CometState Comet::getState() {
  return impl_->getState();
}

void Comet::setPauseState(const CometState pauseState) {
  impl_->setPauseState(pauseState);
}

CometState Comet::getPauseState() {
  return impl_->getPauseState();
}

std::string Comet::waitPauseState(uint64_t timeoutMillis) {
  return impl_->waitPauseState(timeoutMillis);
}

std::string Comet::getNodeID() {
  return impl_->getNodeID();
}

Bytes Comet::getValidatorPubKey() {
  return impl_->getValidatorPubKey();
}

uint64_t Comet::sendTransaction(const Bytes& tx) {
  return impl_->sendTransaction(tx);
}

uint64_t Comet::checkTransaction(const std::string& txHash) {
  return impl_->checkTransaction(txHash);
}

uint64_t Comet::getBlock(const uint64_t height) {
  return impl_->getBlock(height);
}

bool Comet::rpcSyncCall(const std::string& method, const json& params, json& outResult) {
  return impl_->rpcSyncCall(method, params, outResult);
}

uint64_t Comet::rpcAsyncCall(const std::string& method, const json& params) {
  return impl_->rpcAsyncCall(method, params);
}

bool Comet::start() {
  return impl_->start();
}

void Comet::interrupt() {
  impl_->interrupt();
}

bool Comet::stop() {
  return impl_->stop();
}

void Comet::runCometBFT(const std::vector<std::string>& cometArgs, std::string* outStdout, std::string* outStderr, std::string instanceId) {
  CometImpl::runCometBFT(cometArgs, outStdout, outStderr, instanceId);
}

void Comet::checkCometBFT() {
  CometImpl::checkCometBFT();
}

Bytes Comet::getCometAddressFromPubKey(Bytes pubKey) {
  return CometImpl::getCometAddressFromPubKey(pubKey);
}
