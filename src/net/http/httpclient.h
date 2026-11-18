/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

#include <boost/beast/core.hpp> // tcp_stream.hpp -> asio/ip/tcp.hpp
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/asio/buffers_iterator.hpp>

#include <chrono>

namespace beast = boost::beast;         // from <boost/beast.hpp>
namespace http = beast::http;           // from <boost/beast/http.hpp>
namespace websocket = beast::websocket; // from <boost/beast/websocket.hpp>
namespace net = boost::asio;            // from <boost/asio.hpp>
using tcp = boost::asio::ip::tcp;       // from <boost/asio/ip/tcp.hpp>

/// Class for an HTTP sync client.
class HTTPSyncClient {
  private:
    const std::string host; ///< The host the client will connect to.
    const std::string port; ///< The port the client will connect to.
    boost::asio::io_context ioc;  ///< I/O context object for the client.
    tcp::resolver resolver; ///< TCP/IP resolver.
    beast::tcp_stream stream; ///< Buffer stream.

  public:
    /**
     * Constructor.
     * @param host The host the client will connect to.
     * @param port The port the client will connect to.
     */
    HTTPSyncClient(const std::string& host, const std::string& port);

    /// Connect to a numeric endpoint with an explicit deadline.
    HTTPSyncClient(const tcp::endpoint& endpoint, std::chrono::milliseconds connectTimeout);

    /// Destructor. Never propagates a shutdown error (noexcept cleanup).
    ~HTTPSyncClient() noexcept;
    HTTPSyncClient(const HTTPSyncClient&) = delete; ///< Copy constructor (deleted, Rule of Zero).
    HTTPSyncClient& operator=(const HTTPSyncClient&) = delete; ///< Copy assignment operator. (deleted, Rule of Zero).
    HTTPSyncClient(HTTPSyncClient&&) = delete; ///< Move constructor. (deleted, Rule of Zero).
    HTTPSyncClient& operator=(HTTPSyncClient&&) = delete; ///< Move assignment operator. (deleted, Rule of Zero).

    void connect(); ///< Start the connection.

    /// Unblock synchronous I/O while keeping the socket owned by this client.
    void interrupt() noexcept;

    /// Close the connection and release its descriptor. Still throws on a
    /// shutdown/close error (including a repeated close) so explicit callers
    /// keep their error-reporting contract; the destructor never propagates it.
    void close();

    /**
     * Perform an HTTP request to the endpoint.
     * @param reqBody The request body.
     * @return A string containing the result of the request.
     */
    std::string makeHTTPRequest(const std::string& reqBody);
};

#endif // HTTPCLIENT_H
