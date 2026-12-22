// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "../core/thread_shard.hpp"
#include "cyclone/config.hpp"

namespace cyclone {

// Statistics about the thread pool
struct ThreadPoolStats {
  size_t current_threads = 0;
  size_t active_threads = 0;
  uint64_t tasks_started = 0;
  uint64_t tasks_completed = 0;
  uint64_t tasks_failed = 0;  // Tasks that threw an exception
  uint64_t scale_up_count = 0;
  uint64_t scale_down_count = 0;
};

// Task function type
using TaskFunction = std::function<void()>;

// Provides tasks to the thread pool
class TaskProvider {
 public:
  virtual ~TaskProvider() = default;

  // Get the next task to execute. Should block until a task is available or
  // stop is signaled. Return nullptr to indicate the worker should exit.
  virtual TaskFunction get_task() = 0;

  // Get current queue depth (for autoscaling decisions)
  [[nodiscard]] virtual size_t queue_depth() const = 0;
};

class AdaptiveThreadPool {
 public:
  AdaptiveThreadPool(const OptimizationConfig &config, TaskProvider &provider);
  ~AdaptiveThreadPool();

  AdaptiveThreadPool(const AdaptiveThreadPool &) = delete;
  AdaptiveThreadPool &operator=(const AdaptiveThreadPool &) = delete;

  // Start the thread pool with initial threads
  void start();

  // Stop all threads gracefully (signal + join). Equivalent to
  // request_stop() followed by join_workers().
  void stop();

  // Two-phase stop for callers that must join OUTSIDE a lock the workers may
  // re-enter (see Cache::stop()). request_stop() only SIGNALS the
  // workers to exit (non-blocking, safe under such a lock); join_workers()
  // blocks until they have. Both are idempotent.
  void request_stop();
  void join_workers();

  // Pause all workers (they finish current task then wait)
  void pause();

  // Resume paused workers
  void resume();

  // Check if workers are paused
  bool is_paused() const noexcept;

  // Check if pool is running
  bool is_running() const noexcept;

  // Get current thread count
  size_t thread_count() const noexcept;

  // Get count of threads actively executing tasks
  size_t active_count() const noexcept;

  // Trigger scaling check (call periodically from external timer)
  void check_scaling();

  // Force scale to specific thread count
  void scale_to(size_t target);

  // Get statistics.
  // Not a consistent snapshot: each counter is read on its own.  End counters
  // (completed, failed, dequeued) are read before start counters, so an
  // end never appears to exceed its start.
  ThreadPoolStats stats() const;

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY.  When set, called once by the next worker that has
  // found the pool paused, before it waits and with the pause mutex held.
  static inline std::atomic<const std::function<void()> *>
      s_before_wait_hook_for_test{nullptr};
#endif

 private:
  void worker_loop(uint64_t generation);
  // Block until resume() or request_stop().
  void wait_while_paused();
  // Spawn a new worker thread and count it as live.  Requires: _workers_mutex
  // must be held by caller.
  void spawn_worker();
  // Join and erase workers that exited on their own (scale-down
  // self-termination).  Keeps _workers bounded to live threads so the spawn
  // paths can compare against the live count.  Requires: _workers_mutex must
  // be held by caller.
  void reap_finished_workers();
  bool should_scale_up() const;
  bool should_scale_down() const;

  OptimizationConfig _config;
  TaskProvider &_provider;

  // One entry per spawned worker.  Workers are identified by a generation
  // number that is unique for the lifetime of the pool, never by
  // std::thread::id: the platform reuses thread ids once a thread is joined,
  // so an id recorded by an exited worker could alias a live one.
  struct WorkerSlot {
    uint64_t generation;
    std::thread thread;
  };
  std::vector<WorkerSlot> _workers;
  // Generations of workers that exited worker_loop but whose entries have
  // not been reaped from _workers yet (see reap_finished_workers).
  std::vector<uint64_t> _finished_workers;
  uint64_t _next_generation = 0;  // Guarded by _workers_mutex.
  mutable std::mutex _workers_mutex;

  std::atomic<bool> _running{false};
  std::atomic<bool> _paused{false};
  std::atomic<bool> _stopping{false};
  std::atomic<size_t> _target_thread_count{0};

  std::mutex _pause_mutex;
  std::condition_variable _pause_cv;

  // Counters updated on the per-task hot path (relaxed atomics, read field by
  // field in stats(), never under a mutex).  Kept on their own cache lines so
  // the read-mostly flags above are not invalidated by every task.
  struct alignas(kShardPad) HotCounters {
    std::atomic<size_t> active{0};
    std::atomic<size_t> live{0};
    std::atomic<uint64_t> tasks_started{0};
    std::atomic<uint64_t> tasks_completed{0};
    std::atomic<uint64_t> tasks_failed{0};  // Tasks that threw an exception
    std::atomic<uint64_t> scale_up_count{0};
    std::atomic<uint64_t> scale_down_count{0};
  };
  static_assert(alignof(HotCounters) == kShardPad &&
                sizeof(HotCounters) % kShardPad == 0);
  HotCounters _hot;
};

}  // namespace cyclone
