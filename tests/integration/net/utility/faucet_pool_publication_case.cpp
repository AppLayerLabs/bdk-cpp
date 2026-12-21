#include "libs/catch2/catch_amalgamated.hpp"

// The pool header includes these itself. They come first here so that the
// macros below change only the pool.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <thread>
#include <type_traits>
#include <utility>

namespace pool_publication {

/// Set by the producer thread. Runs once, right after that thread releases the queue mutex.
thread_local std::function<void()> afterUnlock;

/// Stands in for the pool's queue mutex so a test can pause the producer after it publishes a task.
struct PausingMutex {
  std::mutex* target = nullptr;

  void lock() { target->lock(); }
  void unlock() {
    target->unlock();
    if (auto pause = std::exchange(afterUnlock, nullptr)) pause();
  }
  operator std::mutex&() { return *target; }
};

inline PausingMutex& pausing(std::mutex& mutex) {
  thread_local PausingMutex wrapped;
  wrapped.target = &mutex;
  return wrapped;
}

} // namespace pool_publication

// Compile the real header a second time, in its own namespace, with the pause
// point in place. Nothing in the pool's code is copied or reordered here.
#define BS BS_publication
#define tasks_lock(mutex) tasks_lock(pool_publication::pausing(mutex))
#include "libs/BS_thread_pool_light.hpp"
#undef tasks_lock
#undef BS

namespace {

using namespace std::chrono_literals;

/// A task whose last copy on the worker thread is destroyed only after the
/// worker has removed the task from the pool's count.
class TrackedTask {
public:
  struct State {
    std::promise<void> started;
    std::promise<void> retired;
    std::shared_future<void> finish;
    std::atomic<bool> finished = false;
    std::atomic<std::thread::id> worker{};
    std::atomic<bool> retiredOnce = false;
  };

  explicit TrackedTask(std::shared_ptr<State> state) : state_(std::move(state)) {}
  TrackedTask(const TrackedTask&) = default;
  TrackedTask(TrackedTask&&) = default;
  TrackedTask& operator=(const TrackedTask&) = delete;
  TrackedTask& operator=(TrackedTask&&) = delete;
  ~TrackedTask() {
    if (state_ && state_->finished && state_->worker.load() == std::this_thread::get_id() &&
        !state_->retiredOnce.exchange(true)) {
      state_->retired.set_value();
    }
  }

  void operator()() const {
    state_->worker = std::this_thread::get_id();
    state_->started.set_value();
    state_->finish.wait();
    state_->finished = true;
  }

private:
  std::shared_ptr<State> state_;
};

std::shared_ptr<TrackedTask::State> taskFinishingWith(std::promise<void>& finish) {
  auto state = std::make_shared<TrackedTask::State>();
  state->finish = finish.get_future().share();
  return state;
}

} // namespace

TEST_CASE("Thread pool wait covers a task that starts before its producer returns", "[faucet-pool-publication]") {
  std::promise<void> finishFirst;
  std::promise<void> finishSecond;
  const auto first = taskFinishingWith(finishFirst);
  const auto second = taskFinishingWith(finishSecond);
  auto firstStarted = first->started.get_future();
  auto secondStarted = second->started.get_future();
  bool paused = false;
  auto secondStatus = std::future_status::timeout;
  auto earlyStatus = std::future_status::ready;
  std::future<bool> waiter;

  BS_publication::thread_pool_light pool(1);
  pool.push_task(TrackedTask(first));
  const auto firstStatus = firstStarted.wait_for(10s);

  // The active worker finishes the first task and takes the second one while
  // the producer is still inside push_task().
  pool_publication::afterUnlock = [&] {
    paused = true;
    finishFirst.set_value();
    secondStatus = secondStarted.wait_for(10s);
    waiter = std::async(std::launch::async, [&] {
      pool.wait_for_tasks();
      return second->finished.load();
    });
    earlyStatus = waiter.wait_for(500ms);
    finishSecond.set_value();
  };
  pool.push_task(TrackedTask(second));

  REQUIRE(paused);
  CHECK(firstStatus == std::future_status::ready);
  CHECK(secondStatus == std::future_status::ready);
  CHECK(earlyStatus == std::future_status::timeout);
  CHECK(waiter.get());
}

TEST_CASE("Thread pool wait sees a completion that precedes the producer's return", "[faucet-pool-publication]") {
  std::promise<void> finishFirst;
  std::promise<void> finishSecond;
  finishSecond.set_value();
  const auto first = taskFinishingWith(finishFirst);
  const auto second = taskFinishingWith(finishSecond);
  auto firstStarted = first->started.get_future();
  auto secondRetired = second->retired.get_future();
  auto retiredStatus = std::future_status::timeout;
  std::future<void> waiter;

  BS_publication::thread_pool_light pool(1);
  pool.push_task(TrackedTask(first));
  REQUIRE(firstStarted.wait_for(10s) == std::future_status::ready);

  // Both tasks have left the pool's count before the producer resumes. An
  // unsigned count that missed the second task has wrapped at this point.
  pool_publication::afterUnlock = [&] {
    finishFirst.set_value();
    retiredStatus = secondRetired.wait_for(10s);
    waiter = std::async(std::launch::async, [&] { pool.wait_for_tasks(); });
    // The waiter must return by itself. Give it time to block if it will not.
    waiter.wait_for(500ms);
  };
  pool.push_task(TrackedTask(second));

  CHECK(retiredStatus == std::future_status::ready);
  REQUIRE(waiter.valid());
  const auto waiterStatus = waiter.wait_for(2s);
  CHECK(waiterStatus == std::future_status::ready);
  // Complete one more task so that a waiter which missed its notification can return.
  if (waiterStatus != std::future_status::ready) pool.push_task([] {});
  waiter.get();
}

TEST_CASE("Thread pool destructor joins an active worker and runs its queued task", "[faucet-pool-publication]") {
  std::promise<void> finishFirst;
  std::promise<void> finishSecond;
  std::promise<void> finishThird;
  const auto first = taskFinishingWith(finishFirst);
  const auto second = taskFinishingWith(finishSecond);
  const auto third = taskFinishingWith(finishThird);
  auto firstStarted = first->started.get_future();
  auto secondStarted = second->started.get_future();

  auto pool = std::make_unique<BS_publication::thread_pool_light>(1);
  pool->push_task(TrackedTask(first));
  REQUIRE(firstStarted.wait_for(10s) == std::future_status::ready);
  bool started = false;
  // The worker is still busy with the first task when the second is published.
  // An idle worker would sleep until push_task() notifies it, after the pause.
  pool_publication::afterUnlock = [&] {
    finishFirst.set_value();
    started = secondStarted.wait_for(10s) == std::future_status::ready;
  };
  pool->push_task(TrackedTask(second));
  pool->push_task(TrackedTask(third));

  auto destroyed = std::async(std::launch::async, [&] {
    pool.reset();
    return first->finished && second->finished && third->finished;
  });
  const auto activeStatus = destroyed.wait_for(200ms);
  finishSecond.set_value();
  const auto queuedStatus = destroyed.wait_for(200ms);
  finishThird.set_value();

  CHECK(started);
  CHECK(activeStatus == std::future_status::timeout);
  CHECK(queuedStatus == std::future_status::timeout);
  CHECK(destroyed.get());
}
