// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include "optimization_engine.hpp"

#include <algorithm>
#include <chrono>
#include <optional>

#include "../core/fork_gate.hpp"
#include "../core/thread_start.hpp"
#include "cyclone/cache.hpp"

// Thread cancellation on glibc is a forced unwind (abi::__forced_unwind),
// which must not be swallowed: the runtime aborts the process if it is.  The
// catch-all guards below rethrow it.
#if defined(__GLIBCXX__) && __has_include(<cxxabi.h>)
#include <cxxabi.h>
#define CYCLONE_OPT_FORCED_UNWIND 1
#else
#define CYCLONE_OPT_FORCED_UNWIND 0
#endif

namespace cyclone {

// OptimizationContext implementation
OptimizationContext::OptimizationContext(
    const CacheKey &key, std::span<const std::byte> source_header,
    std::span<const std::byte> source_content, uint32_t hit_count, Cache *cache,
    std::atomic<bool> &cancelled)
    : _key(key),
      _source_header(source_header),
      _source_content(source_content),
      _hit_count(hit_count),
      _cache(cache),
      _cancelled(cancelled) {}

// OptimizationEngine implementation
OptimizationEngine::OptimizationEngine(const OptimizationConfig &config,
                                       Cache *cache)
    : _config(config),
      _cache(cache),
      _work_queue(config),
      _load_monitor(std::make_shared<LoadMonitor>(config)) {
  _thread_pool = std::make_unique<AdaptiveThreadPool>(config, *this);
}

OptimizationEngine::~OptimizationEngine() { stop(); }

std::expected<void, CacheError> OptimizationEngine::start() {
  if (!_config.enabled) {
    return {};
  }

  // Refuse a config that would run degraded: a non-positive
  // scale_check_interval spins the monitoring thread in a sleep_for(0)
  // loop, and load shedding cannot measure against a missing baseline.
  if (!_config.is_valid()) {
    return std::unexpected(CacheError::InvalidConfiguration);
  }

  if (_running.exchange(true, std::memory_order_acq_rel)) {
    return {};  // Already running
  }

  // Before any worker exists: their cache work is fork-gated (see
  // process_work_item), and on_write_complete() compares this epoch.
  install_fork_handlers();
  _start_epoch.store(fork_epoch(), std::memory_order_release);

  // Restart the queue before the pool: the pool's start() resets its own
  // stop/pause flags, so a stop -> start cycle must clear the queue's stopped
  // flag too, else restarted workers exit at once on the stopped queue and
  // every enqueue is refused with Closed.
  _work_queue.start();

  // Start thread pool
  _thread_pool->start();

  // Start background monitoring thread
  _monitoring_thread = start_library_thread([this] { monitoring_loop(); });
  return {};
}

void OptimizationEngine::stop() {
  request_stop();
  join_threads();
}

void OptimizationEngine::request_stop() {
  if (!_running.exchange(false, std::memory_order_acq_rel)) {
    return;  // Already stopped
  }

  // Quiesce intake WITHOUT joining.  Setting _running=false makes
  // on_write_complete() a no-op, and stopping the WorkQueue both unblocks any
  // worker parked in get_task() and refuses new enqueues — so once this
  // returns, no in-flight or future Cache operation feeds the engine.  This is
  // non-blocking and safe under the Cache's exclusive lock; the blocking joins
  // live in join_threads().
  _work_queue.stop();

  // Cancel all active work
  {
    std::lock_guard lock(_active_work_mutex);
    for (auto &[id, cancelled] : _active_work) {
      cancelled->store(true, std::memory_order_release);
    }
  }

  // Signal the pool workers to exit (no join here).
  _thread_pool->request_stop();
}

void OptimizationEngine::join_threads() {
  // Must run OUTSIDE the Cache's exclusive lock: a worker may be blocked
  // acquiring that lock inside Cache::read_sync(), and joining it under the
  // lock would deadlock.  request_stop() has already signalled
  // shutdown, so both joins complete.
  //
  // Join the MONITOR first, then the pool workers.  The monitor can call
  // _thread_pool->check_scaling() -> spawn_worker() in its final iteration;
  // once the monitor has exited it spawns no more, so the subsequent
  // join_workers() is genuinely terminal and reaps any worker the monitor just
  // spawned (teardown review).
  //
  // UNBOUNDED joins: not a bounded-join-then-leak pattern. A leaked worker
  // would dereference cache state freed by
  // teardown; a leaked monitor would dereference this engine's own members
  // after ~OptimizationEngine frees them.  The monitor loop re-checks
  // _running frequently and does no blocking I/O, so its join is prompt.  The
  // fork-inherited case never reaches here — Cache::stop() release()s the whole
  // engine in the child.  Idempotent.
  if (_monitoring_thread.joinable()) {
    _monitoring_thread.join();
  }

  _thread_pool->join_workers();
}

bool OptimizationEngine::is_running() const noexcept {
  return _running.load(std::memory_order_acquire);
}

void OptimizationEngine::register_plugin(
    std::shared_ptr<OptimizationPlugin> plugin) {
  std::unique_lock lock(_plugins_mutex);
  _plugins.push_back(std::move(plugin));
}

void OptimizationEngine::unregister_plugin(uint32_t plugin_id) {
  std::unique_lock lock(_plugins_mutex);
  _plugins.erase(std::remove_if(_plugins.begin(), _plugins.end(),
                                [plugin_id](const auto &p) {
                                  return p->info().plugin_id == plugin_id;
                                }),
                 _plugins.end());
}

std::vector<std::shared_ptr<OptimizationPlugin>> OptimizationEngine::plugins()
    const {
  std::shared_lock lock(_plugins_mutex);
  return _plugins;
}

void OptimizationEngine::on_write_complete(const CacheKey &key,
                                           std::span<const std::byte> header,
                                           uint64_t content_length,
                                           AlternateId written_alternate,
                                           uint32_t hit_count) {
  if (!_running.load(std::memory_order_acquire) || !_config.enabled) {
    return;
  }
  // A forked child that inherited a running engine (a caller that kept the
  // pointer from before the fork; Cache::optimization_engine() returns
  // nullptr there).  No worker exists in this process to run what would be
  // queued, and the queue and stats locks below may have been fork-copied
  // while a thread of the parent held them: touch nothing.
  if (_start_epoch.load(std::memory_order_acquire) != fork_epoch()) {
    return;
  }

  // Check minimum hits threshold
  if (hit_count < _config.min_hits_before_optimize) {
    _stat.skipped.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Get current plugins
  std::vector<std::shared_ptr<OptimizationPlugin>> current_plugins;
  {
    std::shared_lock lock(_plugins_mutex);
    current_plugins = _plugins;
  }

  // Ask each plugin what optimizations to queue
  for (const auto &plugin : current_plugins) {
    // plan_optimization()/estimate_memory() are embedder-supplied code running
    // on the caller's own thread: an exception must not escape into the
    // caller's write path.  Record the failure and move to the next plugin.
    try {
      auto plan = plugin->plan_optimization(key, header, content_length,
                                            written_alternate, hit_count);

      for (const auto &target : plan.targets) {
        WorkItem item;
        item.id.key = key;
        item.id.target_alternate = target.target_alternate;
        item.plugin_id = plugin->info().plugin_id;
        item.priority = target.priority;
        item.hit_count = hit_count;
        item.content_length = content_length;
        // Get memory estimate and clamp to reasonable bounds (1KB - 1GB)
        constexpr size_t kMinMemoryEstimate = 1024;
        constexpr size_t kMaxMemoryEstimate = 1024ULL * 1024 * 1024;
        size_t mem_estimate =
            target.estimated_memory > 0
                ? target.estimated_memory
                : plugin->estimate_memory(content_length,
                                          target.target_alternate);
        item.estimated_memory =
            std::clamp(mem_estimate, kMinMemoryEstimate, kMaxMemoryEstimate);
        item.deferrable = target.deferrable;

        auto result = _work_queue.enqueue(item);
        if (result.has_value()) {
          _stat.queued.fetch_add(1, std::memory_order_relaxed);
        }
      }
#if CYCLONE_OPT_FORCED_UNWIND
    } catch (abi::__forced_unwind &) {
      throw;
#endif
    } catch (...) {
      _stat.failed.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

void OptimizationEngine::pause() {
  _paused.store(true, std::memory_order_release);
  _thread_pool->pause();
}

void OptimizationEngine::resume() {
  _paused.store(false, std::memory_order_release);
  _load_shedding.store(false, std::memory_order_release);
  _thread_pool->resume();
}

bool OptimizationEngine::is_paused() const noexcept {
  return _paused.load(std::memory_order_acquire);
}

OptimizationStats OptimizationEngine::stats() const {
  OptimizationStats result;
  // End counters first (acquire keeps the later loads after them).
  result.completed = _stat.completed.load(std::memory_order_acquire);
  result.cancelled = _stat.cancelled.load(std::memory_order_acquire);
  result.failed = _stat.failed.load(std::memory_order_acquire);
  result.queued = _stat.queued.load(std::memory_order_relaxed);
  result.skipped = _stat.skipped.load(std::memory_order_relaxed);
  result.duplicates = _stat.duplicates.load(std::memory_order_relaxed);
  result.queue_stats = _work_queue.stats();
  result.pool_stats = _thread_pool->stats();
  result.load_metrics = _load_monitor->metrics();
  return result;
}

TaskFunction OptimizationEngine::get_task() {
  auto item = _work_queue.dequeue();
  if (!item) {
    return nullptr;  // Queue stopped
  }

  return [this, work_item = *item]() mutable { process_work_item(work_item); };
}

size_t OptimizationEngine::queue_depth() const { return _work_queue.size(); }

void OptimizationEngine::process_work_item(WorkItem item) {
  // Fork gating (see fork_gate.hpp).  The item reads and writes the cache
  // on this worker thread, taking the cache gate, hit-tracker stripes and
  // volume stripe locks on the way; a child forked meanwhile would inherit
  // whichever of them this thread held, locked for good.  So the read of
  // the source and the write of the result are each ONE fork-gated pass,
  // and fork() waits for them.
  //
  // The plugin's transform() runs BETWEEN the two passes, never inside
  // one: it is application code, it may take as long as it likes and it
  // may itself start a process, and neither must ever hold up, or be held
  // up by, a fork (a pass runs no application code).  What transform()
  // does with the cache through its context is therefore covered like a
  // call from any other application thread, not like library work.
  //
  // A false pass means the engine was stopped while a fork was pending.
  // Before the read that drops the item, as stop() does with everything
  // still queued.  Before the write the plugin has already produced a
  // result that is now thrown away, so the item is reported like any other
  // cancelled transform: on_cancelled() and the cancelled count.

  // Create cancellation token
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  bool refused = false;
  {
    std::lock_guard lock(_active_work_mutex);
    // dequeue() erased this id from the queue's dedup set, so the same id can
    // be re-enqueued and picked up by another worker while this instance is
    // still running.  Refuse the duplicate: overwriting the existing entry
    // would evict the running instance's token (request_stop() could no
    // longer signal it) and both instances would race the same alternate
    // write.  The next on_write_complete() re-queues the id once this
    // instance has finished.
    if (!_active_work.try_emplace(item.id, cancelled).second) {
      refused = true;
    }
  }
  if (refused) {
    _stat.duplicates.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Erase this instance's in-flight token on every way out, including the
  // forced unwind a thread cancellation raises (which must propagate): a
  // token left behind would refuse every later item for this id.  Only the
  // entry that is still this instance's goes: the token is erased early,
  // after the transform, and a later same-id instance may hold a fresh one.
  struct TokenGuard {
    OptimizationEngine &engine;
    const WorkItemId &id;
    const std::shared_ptr<std::atomic<bool>> &token;
    ~TokenGuard() {
      std::lock_guard lock(engine._active_work_mutex);
      auto it = engine._active_work.find(id);
      if (it != engine._active_work.end() && it->second == token) {
        engine._active_work.erase(it);
      }
    }
  } token_guard{*this, item.id, cancelled};

  // Everything below runs embedder-supplied plugin code (transform,
  // on_cancelled) and cache operations that may throw (allocation failure).
  // An exception escaping the worker would terminate the host process, and an
  // unwind without the token erase would refuse every later item for this
  // id, so the whole body is guarded and the failure is recorded.
  try {
    // Find the plugin that queued this work item
    std::shared_ptr<OptimizationPlugin> plugin;
    {
      std::shared_lock lock(_plugins_mutex);
      for (const auto &p : _plugins) {
        if (p->info().plugin_id == item.plugin_id) {
          plugin = p;
          break;
        }
      }
    }

    if (!plugin) {
      std::lock_guard lock(_active_work_mutex);
      _active_work.erase(item.id);
      return;
    }

    // Read source content from cache.
    // Note: If the original content was evicted while this work item was
    // queued, the read will fail. This is expected behavior - we simply
    // increment the 'failed' stat and move on. The optimization can be
    // re-queued on next access.
    //
    // The handle stays open across transform() (its spans are the plugin's
    // input) and is closed after the write, as before.  Holding or closing it
    // outside a pass is fine: a read handle is a lease, not a lock.
    std::optional<ReadHandle> source;
    bool read_pass_entered = false;
    {
      ForkGatedPass pass(_running);
      if (pass) {
        read_pass_entered = true;
        // Not reported as load: this is the engine's own work.
        auto read_result = _cache->read_sync_unrecorded(item.id.key);
        if (read_result) {
          source.emplace(std::move(*read_result));
        }
      }
    }
    if (!source) {
      if (read_pass_entered) {
        _stat.failed.fetch_add(1, std::memory_order_relaxed);
      }
      std::lock_guard lock(_active_work_mutex);
      _active_work.erase(item.id);
      return;
    }

    auto &handle = *source;

    // Get header and content
    auto header_data = handle.header();
    auto content_data = handle.content();

    // Create optimization context
    OptimizationContext ctx(item.id.key, header_data, content_data,
                            item.hit_count, _cache, *cancelled);

    // Perform transformation
    auto transform_result = plugin->transform(item.id.target_alternate, ctx);

    // Remove from active work
    {
      std::lock_guard lock(_active_work_mutex);
      _active_work.erase(item.id);
    }

    if (!transform_result) {
      if (transform_result.error() == CacheError::OptimizationCancelled) {
        plugin->on_cancelled(item.id.key, item.id.target_alternate);
        _stat.cancelled.fetch_add(1, std::memory_order_relaxed);
      } else {
        _stat.failed.fetch_add(1, std::memory_order_relaxed);
      }
      return;
    }

    // Write the new alternate to cache: the second pass, to the end of the
    // function.
    ForkGatedPass write_pass(_running);
    if (!write_pass) {
      // No pass is open here, so calling the plugin is allowed.
      plugin->on_cancelled(item.id.key, item.id.target_alternate);
      _stat.cancelled.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    auto write_result = _cache->write_alternate_sync_unrecorded(
        item.id.key, transform_result->alternate_id,
        transform_result->content.size());

    if (!write_result) {
      _stat.failed.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    auto &write_handle = *write_result;

    // Write header
    write_handle.set_header(transform_result->header);

    // Write content
    auto write_content_result =
        write_handle.write_sync(transform_result->content);
    if (!write_content_result) {
      write_handle.abort();
      _stat.failed.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    // Close/commit
    auto close_result = write_handle.close_sync();
    if (!close_result) {
      _stat.failed.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    _stat.completed.fetch_add(1, std::memory_order_relaxed);
#if CYCLONE_OPT_FORCED_UNWIND
  } catch (abi::__forced_unwind &) {
    throw;
#endif
  } catch (...) {
    // Count the item as failed and drop it like any failed transform; the
    // token guard releases the in-flight token.
    _stat.failed.fetch_add(1, std::memory_order_relaxed);
  }
}

void OptimizationEngine::monitoring_loop() {
  while (_running.load(std::memory_order_acquire)) {
    // Sleep in small increments so stop()'s unconditional join stays
    // responsive even when scale_check_interval is large.
    auto sleep_end =
        std::chrono::steady_clock::now() + _config.scale_check_interval;
    while (_running.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < sleep_end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(
          std::min<int64_t>(100, _config.scale_check_interval.count())));
    }

    if (!_running.load(std::memory_order_acquire)) {
      break;
    }

    // Update load metrics
    _load_monitor->update_metrics();

    // Check for load shedding (opt-in: see
    // OptimizationConfig::enable_load_shedding)
    if (_config.enable_load_shedding &&
        _load_monitor->is_above_high_watermark()) {
      _in_cooldown = false;  // Reset cooldown if load goes back up
      if (!_load_shedding.exchange(true, std::memory_order_acq_rel)) {
        // Just crossed above high watermark
        _thread_pool->pause();

        // Cancel deferrable work
        size_t cancelled = _work_queue.cancel_deferrable();
        if (cancelled > 0) {
          _stat.cancelled.fetch_add(cancelled, std::memory_order_relaxed);
        }
      }
    } else if (_load_shedding.load(std::memory_order_acquire) &&
               _load_monitor->is_below_low_watermark()) {
      // Crossed below low watermark, start cooldown if not already started
      auto now = std::chrono::steady_clock::now();
      if (!_in_cooldown) {
        _in_cooldown = true;
        _load_drop_time = now;
      } else if (now - _load_drop_time >= _config.load_shedding_cooldown) {
        // Cooldown period elapsed, can resume
        _in_cooldown = false;
        _load_shedding.store(false, std::memory_order_release);
        _thread_pool->resume();
      }
    } else if (_load_shedding.load(std::memory_order_acquire)) {
      // Load is between watermarks, reset cooldown
      _in_cooldown = false;
    }

    // Trigger autoscaling check (only if not paused or load shedding)
    if (!_paused.load(std::memory_order_acquire) &&
        !_load_shedding.load(std::memory_order_acquire)) {
      _thread_pool->check_scaling();
    }
  }
}

}  // namespace cyclone
