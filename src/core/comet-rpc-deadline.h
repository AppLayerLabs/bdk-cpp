#pragma once

#include <boost/asio/io_context.hpp>
#include <chrono>
#include <future>
#include <system_error>

namespace bdk {

// The startup caller owns the I/O context. If the operation times out, the
// caller must cancel and drain it before destroying its I/O objects.
inline void completeCometRpcOperation(boost::asio::io_context& context,
                                      std::chrono::steady_clock::time_point deadline,
                                      std::future<void> completion) {
  context.run_until(deadline);
  context.restart();
  if (completion.wait_until(deadline) != std::future_status::ready) {
    throw std::system_error(std::make_error_code(std::errc::timed_out), "Comet RPC connection");
  }
  completion.get();
}

} // namespace bdk
