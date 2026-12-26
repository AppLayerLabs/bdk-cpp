/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httpserver.h"

#include <chrono>
#include <thread>
#include <vector>

std::string HTTPServer::getLogicalLocation() const { return instanceId_; }

bool HTTPServer::run() {
  // Run the I/O service on the requested number of threads (4). The listener
  // and its accept loop were already armed synchronously by start().
  // An exception that leaves a handler only drops that connection. Without the
  // catch it would end the whole process.
  const auto serve = [this]() {
    while (true) {
      try {
        this->ioc_.run();
        return;
      } catch (const std::exception& e) {
        LOGERROR(std::string("HTTP request handler failed: ") + e.what());
      }
    }
  };
  std::vector<std::thread> v;
  v.reserve(4 - 1);
  for (int i = 4 - 1; i > 0; i--) v.emplace_back(serve);
  LOGTRACE(std::string("HTTP server started at port: ") + std::to_string(port_));
  serve();

  // If we get here, it means we got a SIGINT or SIGTERM. Block until all the threads exit
  for (std::thread& t : v) t.join();
  if (this->listener_ && this->listener_->failed()) {
    this->failed_.store(true);
  }
  this->ready_.store(false);
  LOGTRACE("HTTP server stopped");
  return !this->failed_.load();
}

bool HTTPServer::start() {
  if (this->runFuture_.valid()) {
    if (this->runFuture_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      // A previous run already finished (e.g. the listener failed permanently);
      // consume it and fall through so start() reports the real outcome.
      this->runFuture_.get();
      this->ready_.store(false);
    } else {
      LOGXTRACE("HTTP Server is already running");
      return this->running();
    }
  }

  this->ioc_.restart();
  this->failed_.store(false);
  this->ready_.store(false);

  const boost::asio::ip::address address = net::ip::make_address("0.0.0.0");
  const tcp::endpoint endpoint{address, this->port_};
  auto docroot = std::make_shared<const std::string>(".");
  if (this->listenerFactory_) {
    this->listener_ = this->listenerFactory_(this->ioc_, endpoint, docroot, this->rpc_);
  } else {
    this->listener_ = std::make_shared<HTTPListener>(
      this->ioc_, endpoint, docroot, this->rpc_
    );
  }

  // open/set_option/bind/listen failures must reach the caller: do not spawn
  // threads and do not advertise readiness when the listener is unusable.
  if (!this->listener_ || !this->listener_->setupOk()) {
    if (this->listener_) this->listener_->stop();
    this->failed_.store(true);
    LOGWARNINGP("HTTP server failed to set up its listener");
    return false;
  }

  // Arm the accept loop before any I/O thread exists so `listening()` is a
  // truthful readiness signal rather than a bet on a future being valid.
  this->listener_->start();
  if (!this->listener_->listening() || this->listener_->failed()) {
    this->listener_->stop();
    this->failed_.store(true);
    LOGWARNINGP("HTTP server failed to arm its accept loop");
    return false;
  }

  this->ready_.store(true);
  this->runFuture_ = std::async(std::launch::async, &HTTPServer::run, this);
  return true;
}

void HTTPServer::stop() {
  this->ready_.store(false);
  if (!this->runFuture_.valid()) {
    if (this->listener_) this->listener_->stop();
    LOGXTRACE("HTTP Server is not running");
    return;
  }
  // Join the I/O threads first: the acceptor and its retry timer are not safe
  // to close while one of them is using them.
  this->ioc_.stop();
  this->runFuture_.get();
  if (this->listener_) this->listener_->stop();
  this->listener_.reset();
}
