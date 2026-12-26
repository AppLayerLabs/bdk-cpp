#ifndef BDK_DAEMON_STOP_SIGNALS_H
#define BDK_DAEMON_STOP_SIGNALS_H

#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <stop_token>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace bdk {

class DaemonStopSignals {
public:
  DaemonStopSignals() {
    int descriptors[2];
    if (::pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) < 0) {
      throw std::system_error(errno, std::generic_category(), "Cannot create shutdown signal pipe");
    }
    if (::fcntl(descriptors[0], F_SETFL, 0) < 0) {
      const int error = errno;
      ::close(descriptors[0]);
      ::close(descriptors[1]);
      throw std::system_error(error, std::generic_category(), "Cannot configure shutdown signal pipe");
    }

    // Installed handlers may still run during teardown. Keep both descriptors
    // reserved until process exit so a late write can neither hit a reused fd
    // nor raise SIGPIPE. The companion processes lose them on exec.
    writeFd_ = descriptors[1];
    struct sigaction action{};
    action.sa_handler = send;
    action.sa_flags = SA_RESTART;
    ::sigemptyset(&action.sa_mask);
    const int handled[] = {SIGINT, SIGHUP, SIGTERM};
    for (int signal : handled) ::sigaddset(&action.sa_mask, signal);
    for (int signal : handled) {
      if (::sigaction(signal, &action, nullptr) < 0) {
        throw std::system_error(errno, std::generic_category(), "Cannot install shutdown signal handler");
      }
    }
    receiver_ = std::thread([this, fd = descriptors[0]] { receive(fd); });
  }

  ~DaemonStopSignals() {
    send(0);
    receiver_.join();
  }

  std::stop_token token() const noexcept { return stop_.get_token(); }
  int code() const noexcept { return code_.load(); }

  /// Ask for a stop from inside the process, for a failure that ends the node.
  /// wait() then returns a negative value. Safe to call from any thread.
  static void requestStop() noexcept { send(-1); }

  int wait() const noexcept {
    code_.wait(0);
    return code();
  }

private:
  static void send(int value) noexcept {
    const int saved = errno;
    ssize_t result;
    do { result = ::write(writeFd_, &value, sizeof(value)); } while (result < 0 && errno == EINTR);
    // If the pipe is full, an earlier notification is already waiting.
    errno = saved;
  }

  void receive(int fd) noexcept {
    int value;
    ssize_t result;
    do { result = ::read(fd, &value, sizeof(value)); } while (result < 0 && errno == EINTR);
    if (result != static_cast<ssize_t>(sizeof(value))) value = -1;
    if (value == 0) return;
    code_.store(value);
    stop_.request_stop();
    code_.notify_one();
  }

  inline static volatile std::sig_atomic_t writeFd_ = -1;
  std::stop_source stop_;
  std::atomic<int> code_{0};
  std::thread receiver_;
};

} // namespace bdk

#endif
