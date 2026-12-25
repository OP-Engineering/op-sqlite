// Standalone lifecycle checks for cpp/OPWorkerThread.cpp. No React Native, no
// JSI: it compiles WorkerThread on its own and drives it the way OPDatabase
// does.
// Run it under ThreadSanitizer and AddressSanitizer with
// scripts/test-worker-thread.sh.
//
// Every check runs under a watchdog: a hang (a join that never completes) is
// reported as a failure instead of stalling the run.
//
// Do not add a check for #496 (a WorkerThread destroyed on another thread after
// shutdown(), as Hermes' garbage collector does) and do not run its reproducer
// on macOS: run directly on a Mac, it crashed macOS itself, not just the
// process. It is covered by the "Close" tests in example/src/tests, which run
// in the example app on a simulator or emulator.
#include "OPWorkerThread.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <dirent.h>
#endif

using opsqlite::WorkerThread;
using opsqlite::WorkerThreadStoppedError;
using namespace std::chrono_literals;

static int thread_count() {
#ifdef __APPLE__
  thread_act_array_t list;
  mach_msg_type_number_t n = 0;
  if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) {
    return -1;
  }
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    mach_port_deallocate(mach_task_self(), list[i]);
  }
  vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof(thread_act_t));
  return (int)n;
#else
  int n = 0;
  if (DIR *dir = opendir("/proc/self/task")) {
    while (dirent *entry = readdir(dir)) {
      if (entry->d_name[0] != '.') {
        n++;
      }
    }
    closedir(dir);
  }
  return n;
#endif
}

static int failures = 0;

static void check(bool condition, const std::string &message) {
  std::printf("%s %s\n", condition ? "ok:  " : "FAIL:", message.c_str());
  std::fflush(stdout);
  if (!condition) {
    failures++;
  }
}

// Runs `body` on its own thread and gives up on the whole process if it does
// not finish in time: a hung thread cannot be recovered.
template <typename F>
static void with_watchdog(const char *name, std::chrono::milliseconds limit,
                          F body) {
  std::mutex m;
  std::condition_variable cv;
  bool finished = false;
  std::thread runner([&] {
    body();
    std::lock_guard<std::mutex> g(m);
    finished = true;
    cv.notify_all();
  });
  std::unique_lock<std::mutex> lock(m);
  if (!cv.wait_for(lock, limit, [&] { return finished; })) {
    std::printf("FAIL: %s did not finish within %lld ms (hang)\n", name,
                (long long)limit.count());
    std::printf("\nFAILED (hang)\n");
    std::fflush(stdout);
    std::_Exit(2);
  }
  lock.unlock();
  runner.join();
}

// A one-shot gate a task can block on, so a test controls exactly when the
// worker is busy.
struct Gate {
  std::mutex m;
  std::condition_variable cv;
  bool open = false;
  void release() {
    std::lock_guard<std::mutex> g(m);
    open = true;
    cv.notify_all();
  }
  void wait() {
    std::unique_lock<std::mutex> g(m);
    cv.wait(g, [&] { return open; });
  }
};

// (a) close() frees the thread now, while the WorkerThread is still referenced
// (by a prepared statement, or by the JS object awaiting GC).
static void closed_workers_release_their_threads() {
  const int base = thread_count();
  std::vector<std::shared_ptr<WorkerThread>> held;
  for (int i = 0; i < 300; i++) {
    auto worker = std::make_shared<WorkerThread>();
    std::atomic<bool> ran{false};
    worker->queue_work([&] { ran = true; });
    worker->shutdown();
    if (!ran) {
      check(false, "work queued before shutdown ran");
    }
    held.push_back(worker);
  }
  const int extra = thread_count() - base;
  check(extra <= 1, "300 shut down workers, still referenced, leave <= 1 "
                    "extra thread (extra=" +
                        std::to_string(extra) + ")");
}

// (b) Work queued on a stopped worker is refused with the worker's own error,
// so a promise rejects instead of waiting on a queue nobody drains.
static void queue_after_shutdown_throws() {
  auto worker = std::make_shared<WorkerThread>();
  worker->shutdown();
  bool threw = false;
  std::string what;
  try {
    worker->queue_work([] {});
  } catch (const WorkerThreadStoppedError &e) {
    threw = true;
    what = e.what();
  }
  check(threw, "queue_work after shutdown throws WorkerThreadStoppedError");
  check(what == "[op-sqlite] worker thread is stopped",
        "the error is the worker's generic one (\"" + what + "\")");
  worker->shutdown();
  check(true, "a second shutdown returns");
}

// (c) Tasks queued before shutdown() all run before it returns, and on the
// destructor path too.
static void queued_tasks_drain_on_shutdown() {
  {
    auto worker = std::make_shared<WorkerThread>();
    Gate gate;
    std::atomic<int> ran{0};
    worker->queue_work([&] {
      gate.wait();
      ran++;
    });
    for (int i = 0; i < 50; i++) {
      worker->queue_work([&] { ran++; });
    }
    // The worker is parked in the first task, so all 50 are still queued
    // when shutdown() starts.
    std::thread opener([&] {
      std::this_thread::sleep_for(20ms);
      gate.release();
    });
    worker->shutdown();
    check(ran == 51, "shutdown() drains the queue before returning (ran=" +
                         std::to_string(ran.load()) + "/51)");
    opener.join();
  }
  {
    std::atomic<int> ran{0};
    Gate gate;
    std::thread opener;
    {
      auto worker = std::make_shared<WorkerThread>();
      worker->queue_work([&] {
        gate.wait();
        ran++;
      });
      for (int i = 0; i < 50; i++) {
        worker->queue_work([&] { ran++; });
      }
      opener = std::thread([&] {
        std::this_thread::sleep_for(20ms);
        gate.release();
      });
    } // ~WorkerThread, no shutdown() before it
    check(ran == 51, "the destructor drains the queue too (ran=" +
                         std::to_string(ran.load()) + "/51)");
    opener.join();
  }
}

// (d) Two concurrent shutdown() calls, then the destructor. Neither caller may
// return while the worker is still inside a task: the destructor that follows
// would free the mutex, condition variable and queue under it.
static void concurrent_shutdowns_then_destructor() {
  for (int round = 0; round < 20; round++) {
    auto *worker = new WorkerThread();
    Gate started;
    std::atomic<bool> task_finished{false};
    worker->queue_work([&] {
      started.release();
      std::this_thread::sleep_for(30ms);
      task_finished = true;
    });
    started.wait();

    std::atomic<bool> first_saw_finished{false};
    std::atomic<bool> second_saw_finished{false};
    std::thread first([&] {
      worker->shutdown();
      first_saw_finished = task_finished.load();
    });
    std::thread second([&] {
      // Start only once `first` has stopped the worker (queue_work refuses
      // work from then on) and is on its way into the join.
      while (true) {
        try {
          worker->queue_work([] {});
        } catch (const WorkerThreadStoppedError &) {
          break;
        }
        std::this_thread::sleep_for(1ms);
      }
      std::this_thread::sleep_for(5ms);
      worker->shutdown();
      second_saw_finished = task_finished.load();
      if (!second_saw_finished) {
        // Report before the delete below, which then frees the worker under
        // the running worker.
        check(false, "the second shutdown() returned before the join "
                     "completed");
      }
      delete worker; // ~WorkerThread right after a shutdown() returned
    });
    first.join();
    second.join();
    if (!first_saw_finished || !second_saw_finished) {
      check(false, "round " + std::to_string(round) +
                       ": a shutdown() returned while the worker was still "
                       "running a task");
      return;
    }
  }
  check(true, "concurrent shutdown() x2 + destructor: every caller waits for "
              "the join (20 rounds)");
}

// (e) shutdown() from a task running on the worker breaks the rule in the
// header. It must fail loudly (std::system_error from the self-join) rather
// than hang or terminate, the tasks behind it must still run, and a later
// shutdown() from another thread must still join the worker cleanly.
static void shutdown_from_the_worker_throws() {
  auto worker = std::make_shared<WorkerThread>();
  Gate queued;
  std::atomic<int> after{0};
  std::atomic<bool> threw_on_worker{false};
  worker->queue_work([&] {
    queued.wait();
    try {
      worker->shutdown();
    } catch (const std::system_error &) {
      threw_on_worker = true;
    }
  });
  for (int i = 0; i < 10; i++) {
    worker->queue_work([&] { after++; });
  }

  // Release the worker while this thread is already in its own shutdown():
  // the worker's call must throw rather than wait on a join of itself.
  std::thread opener([&] {
    std::this_thread::sleep_for(20ms);
    queued.release();
  });
  worker->shutdown();
  opener.join();
  check(threw_on_worker, "shutdown() on the worker throws std::system_error");
  check(after == 10, "the tasks queued behind it still ran (" +
                         std::to_string(after.load()) + "/10)");
  worker.reset();
  check(true, "destructor after a worker-side shutdown attempt");
}

// (f) A constructor that cannot start its thread throws without terminating
// the process.
static void constructor_throw_is_clean() {
  std::mutex m;
  std::condition_variable cv;
  bool release = false;
  std::vector<std::thread> hogs;
  bool exhausted = false;
  for (int i = 0; i < 10000; i++) {
    try {
      hogs.emplace_back([&] {
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [&] { return release; });
      });
    } catch (const std::system_error &) {
      exhausted = true;
      break;
    }
  }
  bool threw = false;
  if (exhausted) {
    try {
      WorkerThread worker;
    } catch (const std::system_error &) {
      threw = true;
    }
  }
  {
    std::lock_guard<std::mutex> g(m);
    release = true;
  }
  cv.notify_all();
  for (auto &t : hogs) {
    t.join();
  }
  if (!exhausted) {
    check(true, "constructor throw: could not exhaust threads (" +
                    std::to_string(hogs.size()) + " started), skipped");
    return;
  }
  check(threw, "constructor throws std::system_error when its thread cannot "
               "start, without std::terminate (after " +
                   std::to_string(hogs.size()) + " threads)");
  // The worker still works once threads are available again.
  WorkerThread worker;
  std::atomic<bool> ran{false};
  worker.queue_work([&] { ran = true; });
  worker.shutdown();
  check(ran, "a worker constructed afterwards works");
}

int main() {
  with_watchdog("(a) closed workers release threads", 30s,
                closed_workers_release_their_threads);
  with_watchdog("(b) queue after shutdown", 10s, queue_after_shutdown_throws);
  with_watchdog("(c) drain on shutdown", 10s, queued_tasks_drain_on_shutdown);
  with_watchdog("(d) concurrent shutdowns + destructor", 30s,
                concurrent_shutdowns_then_destructor);
  with_watchdog("(e) shutdown from the worker", 10s,
                shutdown_from_the_worker_throws);
  if (std::getenv("SKIP_CONSTRUCTOR_THROW") == nullptr) {
    with_watchdog("(f) constructor throw", 60s, constructor_throw_is_clean);
  }

  if (failures != 0) {
    std::printf("\n%d FAILED\n", failures);
    return 1;
  }
  std::printf("\nall passed\n");
  return 0;
}
