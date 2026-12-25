/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef HTTPSESSION_H
#define HTTPSESSION_H

#include "httpparser.h"

#include "noderpcinterface.h"

#include <atomic>
#include <chrono>
#include <cstddef>

// Forward declarations.
class HTTPSession;  // HTTPQueue depends on HTTPSession and vice-versa

/**
 * Bounds the number of HTTP sessions that may be admitted concurrently.
 *
 * The listener consults this gate before handing an accepted socket to a
 * session; sessions release their slot when destroyed. Rejecting instead of
 * admitting an unbounded number of peers keeps worker threads and file
 * descriptors available even when many clients connect and then stall.
 */
class HTTPAdmissionControl {
  private:
    /// Maximum number of sessions that may hold a slot at the same time.
    const std::size_t capacity_;

    /// Number of sessions that currently hold a slot.
    std::atomic<std::size_t> active_{0};

  public:
    /// Default documented bound on concurrently admitted sessions.
    static constexpr std::size_t DEFAULT_MAX_CONCURRENT_SESSIONS = 64;

    /**
     * Constructor.
     * @param capacity Maximum concurrently admitted sessions (clamped to >= 1).
     */
    explicit HTTPAdmissionControl(
      std::size_t capacity = DEFAULT_MAX_CONCURRENT_SESSIONS
    );

    /**
     * Try to reserve one slot for a new session.
     * @return `true` if a slot was reserved, `false` if the bound is reached.
     */
    bool try_acquire();

    /// Release one previously reserved slot.
    void release();

    /// Number of slots currently held.
    std::size_t active() const;

    /// Configured maximum number of slots.
    std::size_t capacity() const;
};

/// Class used for HTTP pipelining.
class HTTPQueue {
  private:
    /// While this many bytes wait to be sent, no further request is read. A client
    /// that does not read its answers could otherwise make the node keep `limit_`
    /// answers of any size.
    static constexpr std::size_t maxWaitingBytes = 1'000'000;

    /// Type-erased, saved work item.
    struct work {
      std::size_t bytes = 0;          ///< Size of the body of the response.
      virtual ~work() = default;      ///< Default destructor.
      virtual void operator()() = 0;  ///< Default call operator.
    };

    unsigned int limit_ = 8; ///< Maximum number of responses to queue.
    HTTPSession& session_;   ///< Reference to the HTTP session that is handling the queue.
    std::vector<std::unique_ptr<work>> items_; ///< Array of pointers to work structs.
    std::size_t waitingBytes_ = 0;             ///< Sum of the bytes of all items.

  public:
    /**
     * Constructor.
     * @param session Reference to the HTTP session that will handle the queue.
     */
    explicit HTTPQueue(HTTPSession& session);

    /**
     * Check if one of the queue limits was hit (number of responses or their size).
     * @return `true` if queue is full, `false` otherwise.
     */
    bool full() const;

    /**
     * Callback for when a message is sent.
     * @return `true` if the caller should read a message, `false` otherwise.
     */
    bool on_write();

    /**
     * Call operator.
     * Called by the HTTP handler to send a response.
     * @param msg The message to send as a response.
     */
    template<bool isRequest, class Body, class Fields> void operator()(
      http::message<isRequest, Body, Fields>&& msg
    );
};

/// Class that handles an HTTP connection session.
class HTTPSession : public std::enable_shared_from_this<HTTPSession> {
  private:
    /// Reference to the RPC implementor
    NodeRPCInterface& rpc_;

    /// TCP/IP stream socket.
    beast::tcp_stream stream_;

    /// Internal buffer to read and write from.
    beast::flat_buffer buf_;

    /// Pointer to the root directory of the endpoint.
    std::shared_ptr<const std::string> docroot_;

    /// Queue object that the session is responsible for.
    HTTPQueue queue_;

    /**
     * HTTP/1 parser for producing a request message.
     * The parser is stored in an optional container so we can construct it
     * from scratch at the beginning of each new message.
     */
    boost::optional<http::request_parser<http::string_body>> parser_;

    /// Admission gate shared with the listener; may be null for direct users.
    std::shared_ptr<HTTPAdmissionControl> admission_;

    /// Whether this session holds one slot in admission_.
    bool admitted_;

    /**
     * Whether an asynchronous write is currently in flight.
     * beast::tcp_stream shares one expiry timer for both directions, so a
     * pending write's deadline must not be refreshed by a pipelined read.
     */
    bool writing_;

    /// Refresh the finite read deadline on the Beast stream.
    void armReadDeadline();

    /// Refresh the finite write deadline on the Beast stream.
    void armWriteDeadline();

    /// Read whatever is on the internal buffer.
    void do_read();

    /**
     * Callback for do_read().
     * Tries to pipeline another request if the queue isn't full.
     * @param ec The error code to parse.
     * @param bytes The number of read bytes.
     */
    void on_read(beast::error_code ec, std::size_t bytes);

    /**
     * Callback for when HTTPQueue writes something.
     * Automatically reads another request.
     * @param close If `true`, calls do_close() at the end.
     * @param ec The error code to parse.
     * @param bytes The number of written bytes.
     */
    void on_write(bool close, beast::error_code ec, std::size_t bytes);

    /// Send a TCP shutdown and close the connection.
    void do_close();

  public:
    /// Finite deadline applied before each read operation (10 seconds).
    static constexpr std::chrono::seconds READ_TIMEOUT{10};

    /// Finite deadline applied before each write operation (10 seconds).
    static constexpr std::chrono::seconds WRITE_TIMEOUT{10};

    /**
     * Constructor.
     * @param sock The socket to take ownership of.
     * @param docroot Reference pointer to the root directory of the endpoint.
     * @param rpc Reference to the RPC implementor.
     * @param admission Shared admission gate; may be null for direct users.
     */
    HTTPSession(
      tcp::socket&& sock, const std::shared_ptr<const std::string>& docroot,
      NodeRPCInterface& rpc,
      std::shared_ptr<HTTPAdmissionControl> admission = nullptr
    ) : rpc_(rpc), stream_(std::move(sock)), docroot_(docroot), queue_(*this),
        admission_(std::move(admission)), admitted_(false), writing_(false)
    {
      if (this->admission_ && this->admission_->try_acquire()) {
        this->admitted_ = true;
      }
      // Never leave the stream without a finite deadline.
      this->armReadDeadline();
    }

    /// Releases the admission slot, if any.
    ~HTTPSession();

    /// Whether this session currently holds an admission slot.
    bool admitted() const { return this->admitted_; }

    /// Start the HTTP session.
    void start();

    friend class HTTPQueue;
};

#endif  // HTTPSESSION_H
