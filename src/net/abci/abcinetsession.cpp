
#include "abcinetserver.h"
#include "abcihandler.h"
#include "abcinetsession.h"

#include "../../utils/logger.h"
#include <chrono>
#include <algorithm>

// Inbound frames of every request type are capped
// at 256 MiB, including InitChain and state-sync/snapshot requests. The pinned
// Comet 100 MiB proposal fits; declarations alone must not reserve their body.
static constexpr size_t COMET_ABCI_MAX_MESSAGE_SIZE = 256ull * 1024 * 1024;
static constexpr auto COMET_ABCI_FRAME_TIMEOUT = std::chrono::seconds(30);

ABCINetSession::ABCINetSession(ABCIHandler *handler, boost::asio::local::stream_protocol::socket socket, std::shared_ptr<ABCINetServer> server)
  : server_(std::move(server)),
    handler_(handler),
    socket_(std::move(socket)),
    strand_(socket_.get_executor()),
    closeTimer_(strand_),
    frameTimer_(strand_)
{
}

ABCINetSession::~ABCINetSession() {
  LOGXTRACE("~ABCINetSession()");
  server_->sessionDestroyed();
}

void ABCINetSession::start() {
  std::scoped_lock lock(stateMutex_);
  if (started_) {
    return;
  }
  started_ = true;

  boost::asio::post(
    strand_,
    std::bind(&ABCINetSession::start_read_varint, shared_from_this())
  );
}

void ABCINetSession::close() {
  std::scoped_lock lock(stateMutex_);
  if (closing_) {
    return;
  }
  closing_ = true;

  boost::asio::post(
    strand_,
    [self = shared_from_this()] { self->do_close(); }
  );
}

void ABCINetSession::failAndClose(const std::string& reason) {
  server_->failed(reason);
  do_close(true);
}

void ABCINetSession::rejectPeer(const std::string& reason) {
  // A transport/protocol fault identifies this session only. Comet supervises
  // its real child independently; unrelated local peers carry no authority.
  LOGTRACE("Closing ABCI peer: " + reason);
  do_close(true);
}

bool ABCINetSession::beginFrame() {
  if (!server_->tryAcquireFrame()) {
    do_close(true);
    return false;
  }
  frameInFlight_ = true;
  const auto generation = ++frameGeneration_;
  try {
    frameTimer_.expires_after(COMET_ABCI_FRAME_TIMEOUT);
    frameTimer_.async_wait(boost::asio::bind_executor(strand_,
      [self = shared_from_this(), generation](boost::system::error_code ec) {
        if (!ec && self->frameInFlight_ && self->frameGeneration_ == generation) {
          self->do_close(true);
        }
      }));
  } catch (...) {
    do_close(true);
    throw;
  }
  return true;
}

void ABCINetSession::endFrame() {
  if (!frameInFlight_) return;
  frameInFlight_ = false;
  server_->releaseFrame();
  boost::system::error_code ec;
  frameTimer_.cancel(ec);
}

void ABCINetSession::do_close(bool force) {
  if (closed_) {
    return;
  }
  if (responseInFlight_ && !force) {
    if (!closeDeadlineArmed_) {
      closeDeadlineArmed_ = true;
      closeTimer_.expires_after(std::chrono::seconds(2));
      closeTimer_.async_wait(boost::asio::bind_executor(strand_,
        [self = shared_from_this()](boost::system::error_code ec) {
          if (!ec) {
            SLOGERROR("Timed out draining ABCI response during shutdown");
            self->do_close(true);
          }
        }));
    }
    return;
  }

  closing_ = true;
  closed_ = true;
  endFrame();

  boost::system::error_code ec;
  closeTimer_.cancel(ec);
  socket_.cancel(ec);
  if (ec) {
    LOGTRACE("Failed to cancel socket operations: " + ec.message());
  }

  socket_.shutdown(boost::asio::socket_base::shutdown_both, ec);
  if (ec && ec != boost::asio::error::not_connected) {
    LOGTRACE("Failed to shut down socket: " + ec.message());
  }

  socket_.close(ec);
  if (ec) {
    LOGTRACE("Failed to close socket: " + ec.message());
  }

  LOGXTRACE("Closed socket");
  // Every caller runs with an operation-owned shared_ptr on strand_. Do not
  // clear buffers here: cancellation callbacks may still refer to them.
  server_->sessionClosed(this);
}

void ABCINetSession::start_read_varint() {
  if (closing_) {
    return;
  }
  varint_value_ = 0;
  varint_shift_ = 0;
  // No response write is outstanding when the next frame begins. Avoid
  // retaining a large completed request/response on an otherwise idle socket.
  std::vector<uint8_t>().swap(databuf_);

  boost::asio::post(
    strand_,
    std::bind(&ABCINetSession::start_read_varint_byte, shared_from_this())
  );
}

void ABCINetSession::start_read_varint_byte() {
  if (closing_) {
    return;
  }
  boost::asio::async_read(
    socket_,
    boost::asio::buffer(&varint_byte_, 1),
    boost::asio::bind_executor(
      strand_,
      std::bind(&ABCINetSession::handle_read_varint_byte, shared_from_this(), std::placeholders::_1, std::placeholders::_2)
    )
  );
}

void ABCINetSession::handle_read_varint_byte(boost::system::error_code ec, std::size_t length) {
  if (closing_) {
    return;
  }
  if (ec) {
    rejectPeer("Error reading varint byte: " + ec.message());
    return;
  }

  if (!frameInFlight_ && !beginFrame()) return;
  // The tenth uint64 varint byte has only one value bit. Reject overflow
  // before shifting so high bits cannot alias a small accepted frame length.
  if (varint_shift_ == 63 && varint_byte_ > 1) {
    rejectPeer("Varint overflows uint64");
    return;
  }
  varint_value_ |= ((uint64_t)(varint_byte_ & 0x7F)) << varint_shift_;
  if (!(varint_byte_ & 0x80)) {
    handle_read_message_length(true, varint_value_);
  } else {
    varint_shift_ += 7;
    if (varint_shift_ >= 64) {
      rejectPeer("Varint too long");
      return;
    }
    start_read_varint_byte();
  }
}

void ABCINetSession::handle_read_message_length(bool success, uint64_t msg_len) {
  if (closing_) {
    return;
  }
  if (!success) {
    rejectPeer("Error reading message length (failed)");
    return;
  } else if (msg_len == 0) {
    rejectPeer("Error reading message length (len==0)");
    return;
  } else if (msg_len > COMET_ABCI_MAX_MESSAGE_SIZE) {
    // Resource refusals retire only this session, without poisoning healthy
    // peers or allocating any declared body bytes.
    do_close(true);
    return;
  }

  databuf_message_size_ = msg_len;
  read_message_chunk();
}

void ABCINetSession::read_message_chunk() {
  if (closing_) return;
  const size_t remaining = databuf_message_size_ - databuf_.size();
  try {
    if (!readChunk_) readChunk_ = std::make_unique<std::array<uint8_t, 64 * 1024>>();
    socket_.async_read_some(
      boost::asio::buffer(readChunk_->data(), std::min(remaining, readChunk_->size())),
      boost::asio::bind_executor(
        strand_,
        std::bind(&ABCINetSession::handle_read_message, shared_from_this(), std::placeholders::_1, std::placeholders::_2)
      )
    );
  } catch (...) {
    do_close(true);
    throw;
  }
}

void ABCINetSession::handle_read_message(boost::system::error_code ec, std::size_t length) {
  if (closing_) {
    return;
  }
  if (ec) {
    rejectPeer("Error reading message data: " + ec.message());
    return;
  }
  try {
    const size_t received = databuf_.size() + length;
    // Geometric growth avoids quadratic copies, never exceeds the frame cap,
    // and follows received bytes (at most 2x actual data plus fixed scratch).
    if (received > databuf_.capacity()) {
      databuf_.reserve(std::min(COMET_ABCI_MAX_MESSAGE_SIZE,
        std::max(received, databuf_.capacity() * 2)));
    }
    databuf_.insert(databuf_.end(), readChunk_->begin(), readChunk_->begin() + length);
    if (databuf_.size() < databuf_message_size_) {
      read_message_chunk();
      return;
    }
    readChunk_.reset();
    endFrame();
    process_request();
  } catch (...) {
    // The worker boundary retains the existing exception/failure policy.
    // Retire this session first, so unwinding cannot strand its ownership.
    do_close(true);
    throw;
  }
}

void ABCINetSession::do_write_message() {
  // A request whose handler started before close() must have one chance to
  // deliver its response, especially after a successful Commit callback.
  responseInFlight_ = true;
  // A terminal error response also needs a deadline even if the owner has
  // not called stop(). A peer may have stopped consuming earlier responses.
  if (closing_) do_close();
  varint_buffer_.clear();
  uint64_t value = databuf_message_size_;
  while (true) {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    if (value) {
      byte |= 0x80;
    }
    varint_buffer_.push_back(byte);
    if (!value) {
      break;
    }
  }

  boost::asio::async_write(
    socket_,
    boost::asio::buffer(varint_buffer_),
    boost::asio::bind_executor(
      strand_,
      std::bind(&ABCINetSession::handle_write_varint, shared_from_this(), std::placeholders::_1, std::placeholders::_2)
    )
  );
}

void ABCINetSession::handle_write_varint(boost::system::error_code ec, std::size_t length) {
  if (ec) {
    responseInFlight_ = false;
    if (closing_) do_close();
    else rejectPeer("Error writing varint: " + ec.message());
    return;
  }

  boost::asio::async_write(
    socket_,
    boost::asio::buffer(databuf_, databuf_message_size_),
    boost::asio::bind_executor(
      strand_,
      std::bind(&ABCINetSession::handle_write_message, shared_from_this(), std::placeholders::_1, std::placeholders::_2)
    )
  );
}

void ABCINetSession::handle_write_message(boost::system::error_code ec, std::size_t length) {
  responseInFlight_ = false;
  if (ec) {
    if (closing_) do_close();
    else rejectPeer("Error writing response: " + ec.message());
    return;
  }

  if (closing_) {
    do_close();
    return;
  }

  boost::asio::post(
    strand_,
    std::bind(&ABCINetSession::start_read_varint, shared_from_this())
  );
}

void ABCINetSession::process_request() {
  if (closing_) {
    return;
  }
  tendermint::abci::Request request;
  if (!request.ParseFromArray(databuf_.data(), databuf_message_size_)) {
    rejectPeer("Failed to parse request");
    return;
  }

  tendermint::abci::Response response;

  switch (request.value_case()) {
    case tendermint::abci::Request::kEcho:
    {
      LOGXTRACE("Echo");
      const auto &echo_req = request.echo();
      auto *echo_resp = response.mutable_echo();
      // Actually set the correct/expected echo answer here.
      echo_resp->set_message(echo_req.message());
      // The caller doesn't actually have to do anything.
      handler_->echo(echo_req, echo_resp);
      break;
    }
    case tendermint::abci::Request::kFlush:
    {
      LOGXTRACE("Flush");
      const auto &flush_req = request.flush();
      auto *flush_resp = response.mutable_flush();
      handler_->flush(flush_req, flush_resp);
      break;
    }
    case tendermint::abci::Request::kInfo:
    {
      LOGXTRACE("Info");
      const auto &info_req = request.info();
      auto *info_resp = response.mutable_info();
      handler_->info(info_req, info_resp);
      break;
    }
    case tendermint::abci::Request::kInitChain:
    {
      LOGXTRACE("InitChain");
      const auto &init_chain_req = request.init_chain();
      auto *init_chain_resp = response.mutable_init_chain();
      handler_->init_chain(init_chain_req, init_chain_resp);
      break;
    }
    case tendermint::abci::Request::kPrepareProposal:
    {
      LOGXTRACE("PrepareProposal");
      const auto &prepare_proposal_req = request.prepare_proposal();
      auto *prepare_proposal_resp = response.mutable_prepare_proposal();
      handler_->prepare_proposal(prepare_proposal_req, prepare_proposal_resp);
      break;
    }
    case tendermint::abci::Request::kProcessProposal:
    {
      LOGXTRACE("ProcessProposal");
      const auto &process_proposal_req = request.process_proposal();
      auto *process_proposal_resp = response.mutable_process_proposal();
      handler_->process_proposal(process_proposal_req, process_proposal_resp);
      break;
    }
    case tendermint::abci::Request::kCheckTx:
    {
      LOGXTRACE("CheckTx");
      const auto &check_tx_req = request.check_tx();
      auto *check_tx_resp = response.mutable_check_tx();
      handler_->check_tx(check_tx_req, check_tx_resp);
      break;
    }
    case tendermint::abci::Request::kQuery:
    {
      LOGXTRACE("Query");
      const auto &query_req = request.query();
      auto *query_resp = response.mutable_query();
      handler_->query(query_req, query_resp);
      break;
    }
    case tendermint::abci::Request::kCommit:
    {
      LOGXTRACE("Commit");
      const auto &commit_req = request.commit();
      auto *commit_resp = response.mutable_commit();
      try {
        handler_->commit(commit_req, commit_resp);
      } catch (const std::exception& ex) {
        server_->failed("ABCI Commit callback failed: " + std::string(ex.what()));
        closing_ = true;
        // Changing the response oneof removes the provisional Commit success.
        // Keep exception details in server diagnostics, not on the wire.
        response.mutable_exception()->set_error("ABCI Commit failed");
      } catch (...) {
        server_->failed("ABCI Commit callback failed: nonstandard exception");
        closing_ = true;
        response.mutable_exception()->set_error("ABCI Commit failed");
      }
      break;
    }
    case tendermint::abci::Request::kExtendVote:
    {
      LOGXTRACE("ExtendVote");
      const auto &extend_vote_req = request.extend_vote();
      auto *extend_vote_resp = response.mutable_extend_vote();
      handler_->extend_vote(extend_vote_req, extend_vote_resp);
      break;
    }
    case tendermint::abci::Request::kVerifyVoteExtension:
    {
      LOGXTRACE("VerifyVoteExtension");
      const auto &verify_vote_extension_req = request.verify_vote_extension();
      auto *verify_vote_extension_resp = response.mutable_verify_vote_extension();
      handler_->verify_vote_extension(verify_vote_extension_req, verify_vote_extension_resp);
      break;
    }
    case tendermint::abci::Request::kFinalizeBlock:
    {
      LOGXTRACE("FinalizeBlock");
      const auto &finalize_block_req = request.finalize_block();
      auto *finalize_block_resp = response.mutable_finalize_block();
      handler_->finalize_block(finalize_block_req, finalize_block_resp);
      break;
    }
    case tendermint::abci::Request::kListSnapshots:
    {
      LOGXTRACE("ListSnapshots");
      const auto &list_snapshots_req = request.list_snapshots();
      auto *list_snapshots_resp = response.mutable_list_snapshots();
      handler_->list_snapshots(list_snapshots_req, list_snapshots_resp);
      break;
    }
    case tendermint::abci::Request::kOfferSnapshot:
    {
      LOGXTRACE("OfferSnapshot");
      const auto &offer_snapshot_req = request.offer_snapshot();
      auto *offer_snapshot_resp = response.mutable_offer_snapshot();
      handler_->offer_snapshot(offer_snapshot_req, offer_snapshot_resp);
      break;
    }
    case tendermint::abci::Request::kLoadSnapshotChunk:
    {
      LOGXTRACE("LoadSnapshotChunk");
      const auto &load_snapshot_chunk_req = request.load_snapshot_chunk();
      auto *load_snapshot_chunk_resp = response.mutable_load_snapshot_chunk();
      handler_->load_snapshot_chunk(load_snapshot_chunk_req, load_snapshot_chunk_resp);
      break;
    }
    case tendermint::abci::Request::kApplySnapshotChunk:
    {
      LOGXTRACE("ApplySnapshotChunk");
      const auto &apply_snapshot_chunk_req = request.apply_snapshot_chunk();
      auto *apply_snapshot_chunk_resp = response.mutable_apply_snapshot_chunk();
      handler_->apply_snapshot_chunk(apply_snapshot_chunk_req, apply_snapshot_chunk_resp);
      break;
    }
    default:
    {
      LOGXTRACE("Unknown Request Type (ERROR)");
      // Deliver the existing exception response, then retire instead of
      // starting another request on this terminal connection.
      closing_ = true;
      auto *exception_resp = response.mutable_exception();
      exception_resp->set_error("Unknown request type");
      break;
    }
  }

  size_t response_size = response.ByteSizeLong();
  if (databuf_.size() < response_size) {
    databuf_.resize(response_size);
  }

  if (!response.SerializeToArray(databuf_.data(), response_size)) {
    failAndClose("Failed to serialize response");
    return;
  }

  databuf_message_size_ = response_size;

  do_write_message();
}
