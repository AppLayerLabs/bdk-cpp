/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httplistener.h"

#include "../utils/utils.h"

#include <algorithm>
#include <chrono>

bool HTTPListener::isPermanentAcceptError(const beast::error_code& ec) {
  // These errors mean the acceptor itself can no longer serve accepts. Rearming
  // would spin forever (and flood the log), so the listener stops instead.
  return ec == net::error::bad_descriptor
    || ec == net::error::invalid_argument
    || ec == net::error::not_socket
    || ec == net::error::operation_not_supported;
}

HTTPListener::HTTPListener(
  net::io_context& ioc, tcp::endpoint ep, const std::shared_ptr<const std::string>& docroot,
  NodeRPCInterface& rpc, int setupFailureStageForTest
) : rpc_(rpc), ioc_(ioc), acc_(net::make_strand(ioc)), docroot_(docroot),
    admission_(std::make_shared<HTTPAdmissionControl>()),
    retryTimer_(net::make_strand(ioc)),
    setupFailureStageForTest_(setupFailureStageForTest)
{
  const auto forcedError = [](std::errc condition) {
    return beast::error_code(
      static_cast<int>(condition), boost::system::generic_category()
    );
  };
  beast::error_code ec;
  if (this->setupFailureStageForTest_ == 1) {
    ec = forcedError(std::errc::bad_file_descriptor);
  } else {
    this->acc_.open(ep.protocol(), ec);  // Open the acceptor
  }
  if (ec) { fail("HTTPListener", __func__, ec, "Failed to open the acceptor"); return; }
  if (this->setupFailureStageForTest_ == 2) {
    ec = forcedError(std::errc::invalid_argument);
  } else {
    this->acc_.set_option(net::socket_base::reuse_address(true), ec); // Allow address reuse
  }
  if (ec) { fail("HTTPListener", __func__, ec, "Failed to set address reuse"); return; }
  if (this->setupFailureStageForTest_ == 3) {
    ec = forcedError(std::errc::address_in_use);
  } else {
    this->acc_.bind(ep, ec); // Bind to the server address
  }
  if (ec) { fail("HTTPListener", __func__, ec, "Failed to bind to server address"); return; }
  if (this->setupFailureStageForTest_ == 4) {
    ec = forcedError(std::errc::operation_not_supported);
  } else {
    this->acc_.listen(net::socket_base::max_listen_connections, ec); // Start listening for connections
  }
  if (ec) { fail("HTTPListener", __func__, ec, "Failed to start listening"); return; }
  this->setupOk_.store(true);
}

void HTTPListener::do_accept() {
  if (this->stopped_.load() || this->failed_.load()) return;
  this->listening_.store(true);
  this->acceptArmCount_.fetch_add(1);
  this->acc_.async_accept(net::make_strand(this->ioc_), beast::bind_front_handler(
    &HTTPListener::on_accept, this->shared_from_this()
  ));
}

void HTTPListener::on_accept(beast::error_code ec, tcp::socket sock) {
  this->listening_.store(false);
  if (ec) {
    this->handleAcceptError(ec);
    return;
  }
  this->acceptErrorStreak_.store(0);
  try {
    auto session = std::make_shared<HTTPSession>(
      std::move(sock), this->docroot_, this->rpc_, this->admission_
    );
    if (session->admitted()) {
      session->start(); // Create the http session and run it
    }
    // Over-capacity sessions are dropped here: destroying the session closes
    // the accepted socket without ever scheduling a read on it.
  } catch (const std::exception& e) {
    // Drop this connection only. The next accept below must always be armed.
    fail("HTTPListener", __func__, net::error::no_memory, e.what());
  }
  this->do_accept(); // Accept another connection
}

void HTTPListener::handleAcceptError(beast::error_code ec) {
  if (this->stopped_.load() || this->failed_.load()) return;
  if (ec == net::error::operation_aborted) {
    return; // Normal stop: the pending accept was cancelled on purpose.
  }
  if (this->isPermanentAcceptError(ec)) {
    this->failed_.store(true);
    this->listening_.store(false);
    fail("HTTPListener", __func__, ec, "Permanent accept failure; listener stopped");
    return; // Never rearm: doing so would spin forever.
  }
  this->transientAcceptErrors_.fetch_add(1);
  this->acceptErrorStreak_.fetch_add(1);
  this->scheduleAcceptRetry();
}

void HTTPListener::scheduleAcceptRetry() {
  const unsigned attempt = std::min<unsigned>(this->acceptErrorStreak_.load(), 5u);
  const auto delay = std::chrono::milliseconds(50u << attempt);
  this->retryTimer_.expires_after(delay);
  this->retryTimer_.async_wait(
    [self = this->shared_from_this()](beast::error_code ec) {
      if (ec) return;
      if (self->stopped_.load() || self->failed_.load()) return;
      self->do_accept();
    }
  );
}

void HTTPListener::start() {
  if (!this->setupOk_.load() || this->stopped_.load() || this->failed_.load()) return;
  // Arm the accept synchronously (before the I/O threads are launched) so
  // callers can observe a truthful listening() state right after start().
  this->do_accept();
}

void HTTPListener::stop() {
  if (this->stopped_.exchange(true)) return;
  this->listening_.store(false);
  beast::error_code ec;
  this->retryTimer_.cancel();
  this->acc_.close(ec);
}
