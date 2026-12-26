/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "httpsession.h"

#include "../utils/utils.h"

#include <type_traits>

namespace {

/// While this many bytes wait to be sent on a connection, its next request is not
/// read. Otherwise a client that does not read its answers could make the node keep
/// a full queue of answers of any size.
constexpr std::size_t maxWaitingBytes = 1'000'000;

/// Every item of an HTTPQueue has this second base class. The size is not in
/// HTTPQueue::work only to leave the header, which most files include, unchanged.
struct AnswerSize {
  std::size_t bytes; ///< Size of the body.
};

} // namespace

HTTPAdmissionControl::HTTPAdmissionControl(std::size_t capacity)
  : capacity_(capacity == 0 ? 1 : capacity) {}

bool HTTPAdmissionControl::try_acquire() {
  std::size_t current = this->active_.load(std::memory_order_relaxed);
  while (current < this->capacity_) {
    if (this->active_.compare_exchange_weak(
      current, current + 1, std::memory_order_acq_rel, std::memory_order_relaxed
    )) {
      return true;
    }
  }
  return false;
}

void HTTPAdmissionControl::release() {
  std::size_t current = this->active_.load(std::memory_order_relaxed);
  while (current > 0) {
    if (this->active_.compare_exchange_weak(
      current, current - 1, std::memory_order_acq_rel, std::memory_order_relaxed
    )) {
      return;
    }
  }
}

std::size_t HTTPAdmissionControl::active() const {
  return this->active_.load(std::memory_order_acquire);
}

std::size_t HTTPAdmissionControl::capacity() const { return this->capacity_; }

HTTPSession::~HTTPSession() {
  if (this->admitted_ && this->admission_) {
    this->admission_->release();
    this->admitted_ = false;
  }
}

void HTTPSession::armReadDeadline() {
  // beast::tcp_stream::expires_after() sets the expiry of both directions. While
  // a response write is in flight, refreshing it for a pipelined read
  // would extend (or otherwise clobber) the write's own deadline. The write
  // already installed a finite expiry that also bounds the pending read, so
  // leave it untouched until the write completes.
  if (this->writing_) return;
  this->stream_.expires_after(READ_TIMEOUT);
}

void HTTPSession::armWriteDeadline() {
  this->stream_.expires_after(WRITE_TIMEOUT);
}

HTTPQueue::HTTPQueue(HTTPSession& session) : session_(session) {
  assert(this->limit_ > 0);
  this->items_.reserve(this->limit_);
}

bool HTTPQueue::full() const {
  std::size_t waiting = 0;
  for (const auto& item : this->items_) waiting += dynamic_cast<const AnswerSize&>(*item).bytes;
  return this->items_.size() >= this->limit_ || waiting >= maxWaitingBytes;
}

bool HTTPQueue::on_write() {
  BOOST_ASSERT(!this->items_.empty());
  const bool wasFull = this->full();
  this->items_.erase(this->items_.begin());
  if (!this->items_.empty()) (*this->items_.front())();
  // Reading stopped when the queue became full, so start it once, when it no longer is.
  return wasFull && !this->full();
}

template<bool isRequest, class Body, class Fields> void HTTPQueue::operator()(
  http::message<isRequest, Body, Fields>&& msg
) {
  // This holds a work item
  struct work_impl : work, AnswerSize {
    HTTPSession& session;
    http::message<isRequest, Body, Fields> msg; // This msg is internal
    work_impl(HTTPSession& session, http::message<isRequest, Body, Fields>&& msg)
      : AnswerSize{static_cast<std::size_t>(msg.payload_size().value_or(0))}, session(session), msg(std::move(msg)) {}
    void operator()() override {
      // An empty-body response with no Content-Length is framed by closing the
      // connection (message::need_eof() == true). The OPTIONS handler sends
      // such a response, so without an explicit zero length the session would
      // close after OPTIONS and drop any pipelined request queued behind it.
      // Advertising the empty body keeps the connection alive and preserves
      // response order.
      if constexpr (
        !isRequest && std::is_same<Body, http::empty_body>::value
      ) {
        if (
          msg.result() == http::status::ok &&
          msg.base().find(http::field::content_length) == msg.base().end()
        ) {
          msg.set(http::field::content_length, "0");
        }
      }
      session.writing_ = true;
      session.armWriteDeadline();
      http::async_write(
        session.stream_, msg, beast::bind_front_handler(
          &HTTPSession::on_write, session.shared_from_this(), msg.need_eof()
        )
      );
    }
  };

  // Allocate and store the work, and if there was no previous work, start this one
  this->items_.push_back(boost::make_unique<work_impl>(this->session_, std::move(msg))); // This msg is from the header
  if (this->items_.size() == 1) (*this->items_.front())();
}

void HTTPSession::do_read() {
  this->parser_.emplace();  // Construct a new parser for each message
  this->parser_->body_limit(512000); // Apply a reasonable limit to body size in bytes to prevent abuse
  // Bound how long a peer may stall before the pending read completes
  this->armReadDeadline();
  // Read a request using the parser-oriented interface
  http::async_read(this->stream_, this->buf_, *this->parser_, beast::bind_front_handler(
    &HTTPSession::on_read, this->shared_from_this()
  ));
}

void HTTPSession::on_read(beast::error_code ec, std::size_t bytes) {
  boost::ignore_unused(bytes);
  // This means the other side closed the connection
  if (ec == http::error::end_of_stream) return this->do_close();
  // A stalled peer is a normal, expected outcome once the deadline expires
  if (ec == beast::error::timeout) return this->do_close();
  if (ec) {
    fail("HTTPSession", __func__, ec, "Failed to close connection");
    return this->do_close();
  }
  // Send the response
  handle_request(
    *this->docroot_, this->parser_->release(), this->queue_, rpc_
  );
  // If queue still has free space, try to pipeline another request
  if (!this->queue_.full()) this->do_read();
}

void HTTPSession::on_write(bool close, beast::error_code ec, std::size_t bytes) {
  boost::ignore_unused(bytes);
  // The in-flight write is finished (successfully or not); reads may arm their
  // own deadline again.
  this->writing_ = false;
  if (ec == beast::error::timeout) return this->do_close();
  if (ec) {
    fail("HTTPSession", __func__, ec, "Failed to write to buffer");
    return this->do_close();
  }
  // This means we should close the connection, usually because the
  // response indicated the "Connection: close" semantic
  if (close) return this->do_close();
  // Inform the queue that a write was completed and read another request
  if (this->queue_.on_write()) this->do_read();
}

void HTTPSession::do_close() {
  // Send a TCP shutdown
  beast::error_code ec;
  this->stream_.socket().shutdown(tcp::socket::shutdown_send, ec);
  // Release the descriptor promptly instead of waiting for destruction
  this->stream_.socket().close(ec);
  // At this point the connection is closed gracefully
}

void HTTPSession::start() {
  net::dispatch(this->stream_.get_executor(), beast::bind_front_handler(
    &HTTPSession::do_read, this->shared_from_this()
  ));
}

