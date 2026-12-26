/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef HTTPLISTENER_H
#define HTTPLISTENER_H

#include "httpsession.h" // httpparser.h

#include "noderpcinterface.h"

#include <atomic>
#include <system_error>

#include <boost/asio/steady_timer.hpp>

/// Class for listening to, accepting and dispatching incoming connections/sessions.
class HTTPListener : public std::enable_shared_from_this<HTTPListener> {
  private:
    /// Reference to the RPC implementor
    NodeRPCInterface& rpc_;

    /// Provides core I/O functionality.
    net::io_context& ioc_;

    /// Accepts incoming connections.
    tcp::acceptor acc_;

    /// Pointer to the root directory of the endpoint.
    const std::shared_ptr<const std::string> docroot_;

    /// Shared admission gate bounding how many sessions may run concurrently.
    std::shared_ptr<HTTPAdmissionControl> admission_;

    /// Bounded retry timer used to recover from transient accept failures.
    net::steady_timer retryTimer_;

    /// `true` only when open/set_option/bind/listen all succeeded.
    std::atomic<bool> setupOk_{false};

    /// Sticky flag set when a permanent accept failure stops the listener.
    std::atomic<bool> failed_{false};

    /// `true` once stop() has been requested.
    std::atomic<bool> stopped_{false};

    /// `true` while an async_accept is outstanding.
    std::atomic<bool> listening_{false};

    /// Number of accept arms issued; observation seam for regression tests.
    std::atomic<unsigned> acceptArmCount_{0};

    /// Number of transient accept failures observed; observation seam.
    std::atomic<unsigned> transientAcceptErrors_{0};

    /// Transient accept failures since the last accepted connection; sets the retry delay.
    std::atomic<unsigned> acceptErrorStreak_{0};

    /// Test-only setup stage to force a failure at (0 = disabled, 1..4 = stages).
    int setupFailureStageForTest_;

    /// Accept an incoming connection from the endpoint. The new connection gets its own strand.
    void do_accept();

    /**
     * Callback for do_accept().
     * Automatically listens to another session when finished dispatching.
     * @param ec The error code to parse.
     * @param sock The socket to use for creating the HTTP session.
     */
    void on_accept(beast::error_code ec, tcp::socket sock);

    /**
     * Classify and handle an accept failure.
     * Used by on_accept() and by the test-only injection seam so both exercise
     * exactly the same production logic.
     * @param ec The accept error to classify.
     */
    void handleAcceptError(beast::error_code ec);

    /// Arm a bounded retry after a transient accept failure.
    void scheduleAcceptRetry();

    /// @return `true` if `ec` means the acceptor can never accept again.
    static bool isPermanentAcceptError(const beast::error_code& ec);

  public:
    /**
     * Constructor.
     * @param ioc Reference to the core I/O functionality object.
     * @param ep The endpoint (host and port) to listen to.
     * @param docroot Reference pointer to the root directory of the endpoint.
     * @param rpc Reference to the RPC implementor.
     * @param setupFailureStageForTest Test-only seam: 1=open, 2=set_option,
     *   3=bind, 4=listen; 0 uses the real socket operations.
     */
    HTTPListener(
      net::io_context& ioc, tcp::endpoint ep, const std::shared_ptr<const std::string>& docroot,
      NodeRPCInterface& rpc, int setupFailureStageForTest = 0
    );

    void start(); ///< Start accepting incoming connections.
    void stop(); ///< Stop accepting and release the acceptor.

    /// @return `true` if the acceptor completed open/set_option/bind/listen.
    bool setupOk() const { return this->setupOk_.load(); }

    /// @return `true` if a permanent accept failure stopped the listener.
    bool failed() const { return this->failed_.load(); }

    /// @return `true` while an async_accept is outstanding.
    bool listening() const { return this->listening_.load(); }

    /// @return Number of accept arms issued so far (observation seam).
    unsigned acceptArmCount() const { return this->acceptArmCount_.load(); }

    /// @return Number of transient accept failures observed (observation seam).
    unsigned transientAcceptErrors() const { return this->transientAcceptErrors_.load(); }

    /// Test-only seam: run the production accept-failure handling for `ec`.
    void injectAcceptErrorForTest(beast::error_code ec) { this->handleAcceptError(ec); }
};

#endif  // HTTPLISTENER_H
