/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef HTTPSERVER_H
#define HTTPSERVER_H

#include "httplistener.h" // httpsession.h -> httpparser.h

#include "noderpcinterface.h"

#include "../utils/logger.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <string>

/// HTTP server for a Blockchain node
class HTTPServer : public Log::LogicalLocationProvider {
  public:
    /**
     * Factory that builds the listener. The production default constructs a real
     * HTTPListener; tests can inject a factory that forces a setup failure so the
     * open/set_option/bind/listen propagation is exercised without a live socket.
     */
    using ListenerFactory = std::function<std::shared_ptr<HTTPListener>(
      net::io_context&, const tcp::endpoint&,
      const std::shared_ptr<const std::string>&, NodeRPCInterface&
    )>;

  private:
    /// Reference to the actual implementor of the RPC interface
    NodeRPCInterface& rpc_;

    /// Provides core I/O functionality ({x} = max threads the object can use).
    net::io_context ioc_{4};

    /// Pointer to the HTTP listener.
    std::shared_ptr<HTTPListener> listener_;

    /// The port where the server is running.
    const unsigned short port_;

    /// Optional listener factory override (test seam); empty uses HTTPListener.
    ListenerFactory listenerFactory_;

    /// The run function (effectively starts the server).
    bool run();

    /// Future for the run function so we know when it should stop.
    std::future<bool> runFuture_;

    /// `true` only once the accept loop is armed; never set from future validity.
    std::atomic<bool> ready_{false};

    /// `true` if listener setup failed or a permanent accept failure was seen.
    std::atomic<bool> failed_{false};

    /// Instance ID for logging
    std::string instanceId_;

  public:
    /**
     * Constructor. Does NOT automatically start the server.
     * @param port The TCP port to listen on.
     * @param rpc Reference to the RPC implementor.
     * @param instanceId Instance ID for logging.
     * @param listenerFactory Optional listener factory override (test seam).
     */
    HTTPServer(
      const unsigned short port, NodeRPCInterface& rpc, std::string instanceId = "",
      ListenerFactory listenerFactory = nullptr
    )
      : rpc_(rpc), port_(port), listenerFactory_(std::move(listenerFactory)),
        instanceId_(instanceId)
    {
    }

    std::string getLogicalLocation() const override; ///< Get log location from the P2P engine

    /**
     * Destructor.
     * Automatically stops the server.
     */
    ~HTTPServer() { this->stop(); }

    /**
     * Start the server.
     * Opens/options/binds/listens synchronously so setup failures are reported to
     * the caller, then arms the accept loop and launches the I/O threads.
     * @return `true` if the listener is armed and the server is running.
     */
    bool start();

    void stop(); ///< Stop the server.

    /**
     * Check if the server is currently active and running.
     * @return `true` if the accept loop is armed and no failure has stopped it.
     */
    bool running() const { return this->ready_.load() && !this->failed_.load(); }
};

#endif  // HTTPSERVER_H
