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

// ---------------------------------------------------------------------------
// Edge cases. Each runs its threads detached
// behind a watchdog, so that a pool which loses a wake-up fails the case
// instead of hanging the test binary. On success every thread has returned
// and released the pool before the case ends.
// ---------------------------------------------------------------------------

#include <vector>

namespace {

#if defined(__SANITIZE_ADDRESS__)
constexpr std::size_t edgeScale = 1;
#else
constexpr std::size_t edgeScale = 5;
#endif

using EdgePool = BS_publication::thread_pool_light;

/// Runs body on a detached thread. True if it returned within the limit.
/// The body must own everything it touches (shared pointers), because on a
/// timeout it is abandoned while still running. Its captures are released
/// before it reports, so on success the caller holds the last references.
inline bool finishesWithin(std::chrono::seconds limit, std::function<void()> body) {
  auto done = std::make_shared<std::promise<void>>();
  auto finished = done->get_future();
  std::thread([done, body = std::move(body)]() mutable {
    body();
    body = nullptr;
    done->set_value();
  }).detach();
  return finished.wait_for(limit) == std::future_status::ready;
}

} // namespace

TEST_CASE("Every thread waiting on the pool returns after the last completion",
          "[faucet-pool-publication][faucet-edge]") {
  constexpr std::size_t waiters = 8;
  auto pool = std::make_shared<EdgePool>(2);
  auto finish = std::make_shared<std::promise<void>>();
  auto finishing = finish->get_future().share();
  std::promise<void> started;
  auto startedFuture = started.get_future();
  pool->push_task([finishing, &started] {
    started.set_value();
    finishing.wait();
  });
  REQUIRE(startedFuture.wait_for(10s) == std::future_status::ready);

  struct Waiter {
    std::shared_ptr<std::promise<void>> returned = std::make_shared<std::promise<void>>();
    std::future<void> future = returned->get_future();
  };
  std::vector<Waiter> all(waiters);
  for (auto& waiter : all) {
    std::thread([held = pool, returned = waiter.returned]() mutable {
      held->wait_for_tasks();
      held.reset(); // Release the pool before reporting.
      returned->set_value();
    }).detach();
  }
  // Let every waiter block. None may return while the task runs.
  std::this_thread::sleep_for(300ms);
  std::size_t early = 0;
  for (auto& waiter : all) early += waiter.future.wait_for(0ms) == std::future_status::ready ? 1 : 0;
  finish->set_value();

  std::size_t returned = 0;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  for (auto& waiter : all) returned += waiter.future.wait_until(deadline) == std::future_status::ready ? 1 : 0;
  CHECK(early == 0);
  CHECK(returned == waiters);
  if (returned != waiters) {
    // Try to wake the rest with more completions; if they stay asleep, the
    // pool is leaked to them rather than destroyed under their feet.
    for (std::size_t i = 0; i < 100 && returned != waiters; ++i) {
      pool->push_task([] {});
      std::this_thread::sleep_for(20ms);
      returned = 0;
      for (auto& waiter : all) returned += waiter.future.wait_for(0ms) == std::future_status::ready ? 1 : 0;
    }
    if (returned != waiters) new std::shared_ptr<EdgePool>(pool); // Deliberate leak on failure only.
  }
}

TEST_CASE("With many producers, wait never returns before every task pushed earlier has finished",
          "[faucet-pool-publication][faucet-edge]") {
  // Tasks hold only the counters, never the pool, so that no worker can drop
  // the last reference to its own pool.
  struct Counters {
    std::atomic<std::size_t> returnedPushes = 0;
    std::atomic<std::size_t> finishedTasks = 0;
    std::atomic<std::size_t> earlyReturns = 0;
    std::atomic<std::size_t> waits = 0;
  };
  auto counters = std::make_shared<Counters>();
  auto pool = std::make_shared<EdgePool>(4);
  constexpr std::size_t producers = 6;
  const std::size_t perProducer = 2'000 * edgeScale;

  const bool finished = finishesWithin(60s, [pool, counters, perProducer] {
    std::vector<std::thread> threads;
    for (std::size_t p = 0; p < producers; ++p) {
      threads.emplace_back([pool, counters, perProducer, p] {
        for (std::size_t i = 0; i < perProducer; ++i) {
          pool->push_task([counters, i] {
            if (i % 7 == 0) std::this_thread::yield();
            ++counters->finishedTasks;
          });
          ++counters->returnedPushes;
          if ((i + p) % 50 == 0) {
            // Every push counted here returned before wait_for_tasks() began.
            const auto before = counters->returnedPushes.load();
            pool->wait_for_tasks();
            ++counters->waits;
            if (counters->finishedTasks.load() < before) ++counters->earlyReturns;
          }
        }
      });
    }
    for (auto& thread : threads) thread.join();
    pool->wait_for_tasks();
  });
  REQUIRE(finished);
  CHECK(counters->earlyReturns == 0);
  CHECK(counters->finishedTasks == producers * perProducer);
  CHECK(counters->waits > 0);
}

TEST_CASE("Destroying pools with tasks queued and running always joins and runs every task",
          "[faucet-pool-publication][faucet-edge]") {
  struct Shared {
    std::atomic<std::size_t> pushed = 0;
    std::atomic<std::size_t> ran = 0;
    std::atomic<std::size_t> pools = 0;
  };
  auto shared = std::make_shared<Shared>();
  const std::size_t rounds = 1'500 * edgeScale;

  const bool finished = finishesWithin(60s, [shared, rounds] {
    for (std::size_t round = 0; round < rounds; ++round) {
      auto pool = std::make_unique<EdgePool>(static_cast<BS_publication::concurrency_t>(1 + round % 4));
      const auto tasks = round % 5;
      for (std::size_t t = 0; t < tasks; ++t) {
        pool->push_task([shared, t] {
          if (t % 2 == 1) std::this_thread::yield();
          ++shared->ran;
        });
        ++shared->pushed;
      }
      // The destructor waits for the tasks, then stops the workers. The last
      // worker to finish races the stop signal, which must not be lost.
      pool.reset();
      ++shared->pools;
    }
  });
  REQUIRE(finished);
  CHECK(shared->pools == rounds);
  CHECK(shared->ran == shared->pushed);
}
