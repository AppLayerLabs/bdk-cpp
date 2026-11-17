
#include "abcinetserver.h"
#include "abcinetsession.h"

#include "../../utils/logger.h"
#include <algorithm>

// Since the ABCI opens 4 stream connections, run 4 threads just so no request can ever block other requests in other connections.
// REVIEW: Do we actually need 4 threads, or can we get away with processing just one (or two) ABCI requests at a time?
#define ABCI_NET_SERVER_NUM_THREADS 4

ABCINetServer::ABCINetServer(ABCIHandler *handler, const std::string &cometUNIXSocketPath)
  : handler_(handler),
    acceptor_(ioContext_),
    cometUNIXSocketPath_(cometUNIXSocketPath),
    threadPool_(ABCI_NET_SERVER_NUM_THREADS),
    workGuard_(boost::asio::make_work_guard(ioContext_))
{
}

ABCINetServer::~ABCINetServer() {
  LOGXTRACE("~ABCINetServer()");
}

bool ABCINetServer::tryAcquireFrame() {
  unsigned count = unfinishedFrames_.load();
  while (count < MAX_UNFINISHED_FRAMES) {
    if (unfinishedFrames_.compare_exchange_weak(count, count + 1)) return true;
  }
  return false;
}

void ABCINetServer::releaseFrame() {
  unfinishedFrames_.fetch_sub(1);
}

void ABCINetServer::do_accept() {
  auto weakSelf = weak_from_this();
  acceptor_.async_accept(
    [weakSelf](boost::system::error_code ec, boost::asio::local::stream_protocol::socket socket)
    {
      auto self = weakSelf.lock();
      if (!self) return;

      if (!ec) {
        std::scoped_lock lock(self->sessionsMutex_);
        if (!self->stopped_) {
          auto session = std::make_shared<ABCINetSession>(self->handler_, std::move(socket), self);
          self->sessions_.push_back(session);
          session->start();
          // The acceptor is also canceled/closed under sessionsMutex_ in
          // stop(), so rearming it must stay under the same lock.
          self->do_accept();
        } else {
          socket.close();
        }
      } else if (!self->stopped_ && ec != boost::asio::error::operation_aborted) {
        self->failed("Error accepting connection: " + ec.message());
      }
    }
  );
}

bool ABCINetServer::start() {
  if (started_) {
    // calling start() twice is an error
    LOGDEBUG("ABCINetServer::start(): ERROR: already started.");
    return false;
  }
  if (stopped_) {
    // object is not reusable, cannot restart
    LOGDEBUG("ABCINetServer::start(): ERROR: already stopped.");
    return false;
  }
  started_ = true;
  failed_ = false;

  for (std::size_t i = 0; i < ABCI_NET_SERVER_NUM_THREADS; ++i) {
    boost::asio::post(
      threadPool_.get_executor(),
      [this]() {
        // An exception from a handler unwinds run(), but the io_context can
        // continue. Keep this worker available for shutdown callbacks even
        // when all four ABCI handlers fail at once.
        for (;;) {
          try {
            this->ioContext_.run();
            return;
          } catch (const std::exception& ex) {
            failed_ = true;
            try { failed("Exception in ABCI I/O handler: " + std::string(ex.what())); }
            catch (...) { /* Preserve the failure latch and the I/O worker. */ }
          } catch (...) {
            failed_ = true;
            try { failed("Unknown exception in ABCI I/O handler"); }
            catch (...) { /* Preserve the failure latch and the I/O worker. */ }
          }
        }
      }
    );
  }

  try {
    acceptor_.open(boost::asio::local::stream_protocol());
    acceptor_.bind(boost::asio::local::stream_protocol::endpoint(cometUNIXSocketPath_));
    acceptor_.listen();
  } catch (const std::exception& e) {
    LOGERROR("Error while trying to start ABCI listen socket: " + std::string(e.what()));
    failed("ABCINetServer::start() failed acceptor: " + std::string(e.what()));
    stop();
    return false;
  }

  do_accept();
  return true;
}

void ABCINetServer::sessionDestroyed() {
  ++sessionDestroyed_;
  LOGXTRACE("ABCINetServer::sessionDestroyed() #" + std::to_string(sessionDestroyed_));
}

void ABCINetServer::sessionClosed(const ABCINetSession* session) {
  std::scoped_lock lock(sessionsMutex_);
  // stop() may already have moved these owners into its local drain list.
  // Erase only this exact session; callbacks on other strands remain live.
  std::erase_if(sessions_, [session](const auto& owned) { return owned.get() == session; });
}

void ABCINetServer::stop() {
  // stopped_ also closes admission. It alone does not mean that the first
  // caller has finished draining handlers or joining the worker pool.
  std::unique_lock stopLock(stopMutex_);
  std::vector<std::shared_ptr<ABCINetSession>> sessions;
  {
    std::scoped_lock lock(sessionsMutex_);
    if (stopped_) return;
    stopped_ = true;

    LOGXTRACE("ABCINetServer::stop(): closing acceptor");
    boost::system::error_code ec;
    acceptor_.cancel(ec);
    if (ec) LOGDEBUG("Failed to cancel acceptor operations: " + ec.message());
    acceptor_.close(ec);
    if (ec) LOGDEBUG("Failed to close acceptor: " + ec.message());

    sessions.swap(sessions_);
  }

  LOGXTRACE("ABCINetServer::stop(): closing all sessions");
  for (auto& session : sessions) session->close();
  sessions.clear();

  // Let canceled reads, any in-flight response, and the canceled accept
  // handler run before joining. Stopping ioContext_ here would strand their
  // shared_ptrs and could leave a live handler reference behind.
  workGuard_.reset();
  threadPool_.join();

  LOGXTRACE("ABCINetServer::stop(): drained IOContext & joined threadpool.");
}

void ABCINetServer::failed(const std::string &reason) {
  LOGXTRACE("ABCINetServer::failed(): " + reason);
  failed_ = true;
}

bool ABCINetServer::running() {
  return started_ && !stopped_ && !failed_;
}
