# Changelog

All notable changes to Cyclone Cache are documented in this file. The format is
based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Security

- **Embedding processes could crash, hang or use freed memory through the C
  API.** **Update recommended.**
- **Memory-safety fault in the CLFUS RAM cache.** **Update recommended.**
- **A damaged cache file could terminate the process when the volume could
  not be mapped as a whole.** **Update recommended.**
- **Damaged or stale cache contents could be served, including in
  multi-process mode.** **Update recommended.**
- **Stale entries could be served after a crash and restart.** **Update
  recommended.**
- **Resource exhaustion under load.** Memory and wait time are now bounded on
  the affected paths. **Update recommended.**

### Fixed

- **A full disk stopped the cache from storing anything new until space was
  freed.** On Linux and macOS, after five seconds of refused writes, a stripe
  that already has enough disk blocks now goes on inside them, and grows again
  once there is room. It waits for protected read handles, which keep their
  bytes. On Btrfs, ZFS and bcachefs it does not do this, because rewriting a
  block needs free space there too: writes fail until there is space, and
  cached entries stay. Where that cannot be recognized (overlayfs over such a
  filesystem, a file that shares blocks with a snapshot, some macOS volumes), a
  stripe can lose its older entries once per shortage while writes still fail.
  Keep free space there.
- **With `sync_on_write`, a write whose flush failed was reported as
  stored.** It now fails with `IoError`, and the key keeps its previous
  content. A filesystem that has no flush at all still stores writes.
- **A failed periodic directory sync went unnoticed.** It is now counted in
  `CacheStats::directory_sync_failures` and reported on stderr.
- **Intact entries at the very end of the cache file could not be read or
  removed.**
- **A passing lock error while a volume was opened could cost cached
  entries.** The open is now retried.
- **A damaged write position made every entry written after it unreadable**
  until the stripe wrapped. Writers now correct it.
- **A start could fail when another process kept removing the unused cache
  file.** It now opens the file again at once, up to 100 times.
- **An alternate write failed after a short or interrupted system call** that
  a plain write already survived.
- **`Cache::start()` ended with an exception when the process could not start
  another thread, and the cache could not be used or started again.** It now
  returns `InternalError`, stops what it had started, and can be called again.
- **The library's threads could take signals meant for the application.** A
  server that waits for `SIGTERM` or `SIGCHLD` could miss one. They now block
  every signal sent to the process; faults of their own still reach a crash
  handler. A helper process that an optimization plugin starts inherits that
  mask and should reset it.
- **A write lock left by a killed process is freed when the volume is opened
  again**, instead of by the first write that runs into it.
- **A process that found every lock slot taken, or had no file descriptor
  left, never tried to get a slot again.** If such a process was killed during a
  write, others waited up to 5 seconds. It now tries again every 30 seconds.
- **A very long `hit_flush_interval` or `directory_sync_interval` made a
  background thread run without pause.** Intervals are now limited to a year.
- **On Linux systems with a glibc older than 2.30, setting the clock back
  stalled the background flush and directory sync, and timed drains, for as
  long as the step.**
- **A failed allocation while an LRU RAM cache entry was replaced lost the
  entry or the count of the memory in use.**
- **Windows: a disk error during a write ended the process.** The write now
  fails with `IoError`.
- **Windows: a volume path that is not valid UTF-8 threw an exception from
  `Cache::add_volume()`.** It now returns `InvalidConfiguration`.
- **Windows: an open without a size could take an older cache file** after the
  size was changed and changed back.
- **Two processes using one path without multi-process mode overwrote each
  other's entries without a word.** The second open now prints a warning, and
  the fork documentation says when multi-process mode is needed.
- **Stopping or destroying a cache could occasionally hang when the
  optimization engine is enabled.** `Cache::stop()` and the destructor waited
  forever for an optimization thread that missed the stop signal because it
  was just going idle, most likely when the cache was stopped shortly after
  it was started. In the same way, a thread could stay paused after the engine
  was resumed. Caches without the optimization engine (the default) were not
  affected.
- **Processes that started at the same moment on a cache file that did not
  exist yet could lose the first entries written.** The process that created
  the file reset the volume even when another one had already initialized it
  and was serving from it. It now attaches to that volume like any later
  process.
- **A process that opened a cache without a size could destroy a cache that
  another process owns.** Such an open takes the newest cache file, but the
  process mode the file was created in was not checked: an opener without
  multi-process mode overwrote the entries of a multi-process cache, and the
  reverse was possible too. If the file's process mode, eviction mode
  (`wrap_retention`) or stripe layout is not the opener's, an open without a
  size now leaves the volume as it is, whether or not another process holds
  it: `start()` fails with `InvalidConfiguration` (C API:
  `CYCLONE_INVALID_ARGUMENT`) and prints the reason. Before, an eviction-mode
  or layout mismatch reset the file when no other process held it, and was
  refused with `ResetRefusedLivePeer` otherwise. An open with a size now
  checks the recorded process mode too: on a mismatch it is refused with
  `ResetRefusedLivePeer` while another process holds the file, and resets the
  file otherwise.
- **An open without a size never resets a cache file of another format.** On
  an explicit path or a renamed file it took the size from such a file and
  then reset it when no other process held it. Now `start()` fails with
  `IncompatibleVersion` (C API: `CYCLONE_INCOMPATIBLE_VERSION`), prints both
  format numbers and leaves the file as it is. The same `Cache` started again
  also created or reset a file, because it kept the size it had found the
  first time. So an open without a size never creates a volume and never
  resets one, at any `start()`.
- **A process that opened a cache without a size could overwrite part of the
  entries of the cache's owner when only their stripe sizes differed.** Two
  stripe sizes can give the same number of stripes, and only the number was
  compared. A volume now records its complete layout, and an open without a
  size works with exactly that layout or fails with `InvalidConfiguration`,
  in both process modes. To attach, give the opener the owner's
  `stripe_size`. A cache file written by a development build that did not
  record the layout yet is refused as well, until it is removed; opens with
  a size still use it.
- **A cache with more than one default volume used only part of each
  volume.** Keys were routed to a volume and to a stripe inside it by the
  same hash bits, so each volume reached only 1/gcd(volumes, stripes) of its
  stripes: two 512 MiB volumes held about half of what one 1 GiB volume
  holds, four about a quarter. Keys were also split evenly whatever the
  volume sizes. A key's volume now comes from a mix of the whole key hash,
  weighted by each volume's size, so every stripe is used and a larger
  volume takes a proportionally larger share. Caches with one default volume
  (including every cache created through the C API) and the small-object
  tier are unchanged. A multi-volume cache starts cold once; processes
  sharing a multi-volume set must be restarted together and must add the
  same volumes, in the same order, with the same sizes.
- **The small-object tier left up to 128 MiB of its configured space
  unused.** Its share (`small_tier_percent`) is now rounded to whole 128 MiB
  stripes plus the volume header, and the main volume takes the rest, so
  every configured byte is usable. The default of 10% of a 1 GiB cache is
  unchanged. For other sizes the small tier may grow or shrink by part of a
  stripe; such caches get new file names and start cold once.
- ThreadSanitizer no longer reports the directory's lock-free lookups
  (`Directory`/`MmapDirectory` probe) as data races, so embedders no longer
  need TSan suppressions for them. Builds without TSan are unchanged.
- Fixes a data race when copying a cached document into the RAM tier; only
  the fields updated in place (hit count, last access, alternate link) were
  affected.
- **Heavy write I/O from small cache updates on recent Linux kernels.** The
  shared volume mapping is no longer advised `MADV_HUGEPAGE`. Where the
  filesystem supports large page-cache folios (xfs, and ext4 on recent
  kernels), the hint made faults bring in 2 MiB folios, and every small
  in-place update (a hit count, a directory entry) then dirtied, and
  eventually wrote, the whole 2 MiB. A steady low-rate workload could keep a
  small disk saturated. The mapping keeps `MADV_RANDOM`. Cold reads now fault
  in only the pages they touch instead of the 2 MiB around them, so a cold
  hit reads far less from the device, while a cold pass that reads most of a
  densely packed volume takes more, smaller faults.
- An idle cache handle no longer wakes up about 20 times a second. The
  hit-count flusher and the directory syncer block until there is work (a
  hit, a hand-off, `stop()`) or their interval ends, instead of polling
  every 100 ms, and the flusher skips its stripe sweep when nothing is
  pending. Flush and sync intervals, and the final flush and sync on
  `stop()`, are unchanged.
- Opening a volume without a size no longer leaves an empty volume file
  behind. An unsized open takes the size from an existing volume; when there
  is none yet, the open fails as before and the directory is left as it was.
- POSIX: a start or config test as root no longer leaves a cache file the
  workers cannot use: with the new `VolumeConfig::owner`, a process running
  as root creates the volume file for the configured user. A volume path that
  is not a plain file is reported (new, tail-appended
  `CacheError::VolumeFileRefused`; C API: `CYCLONE_IO_ERROR`) and not used.
- Windows: cache and volume paths with non-ASCII characters (for example a
  localized user or folder name) are opened through the wide-character file
  API, so UTF-8 paths are no longer mangled by the ANSI code page.
- Windows: the cache layer builds and reads back volume paths as UTF-8
  end to end, so a cache directory with non-ASCII characters is no longer
  mangled by the ANSI code page before the file is opened.
- Windows: every handle a volume keeps on its file (the mapped file and the
  volume descriptor) allows delete sharing, so another process can remove or
  rename a cache volume while it is open and mapped.
- C API: library errors map to distinct codes (new, appended:
  `CYCLONE_TIMEOUT`, `CYCLONE_NOT_OWNED`, `CYCLONE_INCOMPATIBLE_VERSION`;
  existing values are unchanged). Without a miss handler, `read_async` reports
  I/O errors and corruption instead of a miss. A fetched value is stored before
  coalesced readers are notified. A C read handle no longer pins the disk
  region it was read from.
- `read_alternate_sync` reads an alternate whose header bytes exceed 64 KiB in
  full instead of failing or truncating it.
- A read handle from a `Volume` that no `Cache` owns keeps its mapping alive
  after the volume closes, and refuses stale calls after a reopen.
- `open()` refuses a volume too small for its stripe directories with
  `InvalidArgument` instead of accepting it and failing every write.
- A read-only peer recovers a shared directory bucket left held by a process
  that died mid-update after the same 250 ms a writer waits, instead of
  reporting `Busy` for that bucket's keys until a write came. Opening a
  directory that another process is still initialising, or one left by a crash
  during initialisation, is rejected.
- Hit counts are recorded only on stripes the process owns. `Cache::stop()` in
  a forked child is detected by fork epoch as well as process id. Without fork
  handlers a process no longer claims a liveness slot a child would share.
- The optimization engine: the adaptive pool scales back up after a scale-down
  and no longer hangs across stop and start, the engine can be stopped and
  started again, a work item whose target is already in flight is refused and
  counted, an exception from an optimization plugin no longer ends the
  process, pausing or stopping takes effect immediately, and a cancelled
  optimization thread no longer leaves counts or in-flight records wrong.
- HTTP plugin: header names are matched case-insensitively; entries without a
  freshness lifetime are stale instead of fresh forever (`max-age`,
  `s-maxage`, `Expires`, the `Age` header and heuristic freshness for
  cacheable statuses are honoured, `no-cache` always revalidates, and a stale
  shared-cache entry with `s-maxage` or `proxy-revalidate` revalidates);
  truncated or malformed metadata is rejected as a whole; variants the client
  marks unacceptable are not selected and the most specific negotiation range
  wins; Vary matching on the four negotiation headers ignores order, case and
  optional whitespace; out-of-range stored times no longer overflow.
- `ReadHandle::read()` and `read_all()` copy the content out instead of always
  returning `NotInitialized`.
- Smaller fixes: a reused SHA-256 context hashes correctly, error codes from a
  failed cache-file open are accurate, a failed flush to stable storage is
  reported on Windows, RAM-cache hit counters saturate, and a misaligned
  document in a corrupt cache file reads as invalid.

- **Stopping a cache while another thread closed or renewed a read handle
  could touch freed memory.** Closing a disk-hit `ReadHandle`, renewing its
  lease (`renew_lease()`, `renew_lease_strict()`) and polling
  `ns_until_forced_wrap()` use per-stripe state that `Cache::stop()` frees,
  and nothing ordered such a call against a `stop()` running at the same
  moment on another thread. It needs two threads, one releasing or renewing
  a handle and one stopping the cache, which is what a multi-threaded server
  does at shutdown or reload while requests are still served from borrowed
  regions; a process that uses the cache from one thread is not affected.
  The window is a few instructions wide and the outcome was usually
  invisible, otherwise a crash at shutdown. Cache files and the shared
  mapping were never at risk. `stop()` now waits for a read-handle call
  that is already in flight; a call that starts later finds the cache torn
  down and does nothing, as before, and read handles may still outlive
  `stop()` (write handles: see the next entry). No API, on-disk or shared-mapping change. Update recommended
  for multi-threaded embedders that stop or restart a cache while requests
  are in flight.

- **A write handle committed during or after `Cache::stop()` could touch
  freed memory.** A `WriteHandle` buffers its content and writes it at
  `close()` / `close_sync()`, using per-stripe state that `stop()` frees.
  A commit that ran while another thread stopped the cache, or after the
  cache had been stopped (or stopped and started again), was not ordered
  against that. This is the write-side counterpart of the previous entry,
  with a wider window: everything between obtaining the handle and
  committing it. Typical shape: a multi-threaded server that stops,
  restarts or resets a cache while other threads are still writing to it.
  The outcome ranged from nothing visible to a crash. No effect on cache
  files is known; an entry damaged this way would be rejected by the read
  checksum. Now:
  - A commit that runs while another thread is in `stop()` either
    completes, and `stop()` waits for it (not for handles that are merely
    open), or is refused.
  - A commit that begins after `stop()` returned is always refused. Refused
    means `CacheError::Closed`; the content is dropped and nothing is
    written.
    That stays so after `start()`: write the entry again through a new
    handle. `write_sync()` and `reserve()` on such a handle return `Closed`
    too. `abort()` and destruction were and are safe.
  - `stop()` waits for at most one commit per writing thread. A commit is
    short, except behind another process that holds the cross-process
    write lock while it is stopped (a debugger, `SIGSTOP`): then about
    5 seconds, until the lock is taken over.
  - No new error code, no API, on-disk or shared-mapping change. Callers
    already had to handle `Closed` from a commit (a handle whose cache had
    been destroyed returned it).
  With this, read and write handles may both outlive `stop()`, and an
  application needs no lock of its own between the threads that use handles
  and the thread that stops the cache. Update recommended for
  multi-threaded embedders that stop, restart or reset a cache while writes
  are in flight.

- Builds that hash keys with OpenSSL (`CYCLONE_USE_BUNDLED_SHA256=OFF`, the
  CMake default until the change below): a process that exited, by `exit()` or by
  returning from `main`, while its own threads were still inside cache calls
  could crash in those threads (SIGSEGV, or an abort from the allocator) in
  about half of such exits. Each cache call starts by hashing its key, and
  the hash went through OpenSSL's EVP interface, which with OpenSSL 3 looks
  the digest up in the library's default context on every call. OpenSSL
  (1.1.x as well as 3) frees its global state in an exit handler of its own,
  under the threads still hashing. A thread that hashed after that handler had finished did not
  crash: the hash failed and the key came back all zero, so in the last
  moments of such a process every write went to, and every read came from,
  one key. The key hash now uses OpenSSL's `SHA256_Init` / `SHA256_Update` /
  `SHA256_Final` on a context on the caller's stack, which reach no state
  that OpenSSL tears down and cannot fail. Digests are unchanged, so
  existing cache files stay valid. Builds with the bundled SHA-256, or with
  a crypto library that has no such exit handler (BoringSSL), were not
  affected. Update recommended for OpenSSL builds whose host process
  can exit without first stopping its own cache users.
  - Build: the OpenSSL backend now includes `<openssl/sha.h>` in place of
    `<openssl/evp.h>`. Against an OpenSSL built without its deprecated
    functions (`no-deprecated`) the bundled implementation is compiled
    instead; no option needs to change.

- Optimization engine (opt-in): a work item whose finished result could not
  be written because the engine was stopped at that moment was dropped
  without a trace. It is now reported like any other cancelled transform:
  the plugin's `on_cancelled()` is called and the item is counted in
  `OptimizationStats::cancelled`.

- A process that forked while a cache was running could leave the child
  blocked for good. The parent's background threads take in-process locks
  while they work (the hit-count flush sweeps the hit-tracker stripe
  mutexes, the directory sync holds a shard of the cache gate for its
  msync/fsync sweep), and a child forked at that instant inherited the lock
  held by a thread it does not have. Such a child blocked on its first read
  of a key that hashed to that stripe, or, at exit, in the destructor after
  an explicit `stop()`. This affects forking servers that open the cache in
  the parent; a blocked worker did not go away on a graceful restart. Now
  `fork()` waits (in the library's `pthread_atfork` handler) for a
  background pass in flight and holds new ones off until it returns, and
  `stop()` in a forked child marks the inherited `Cache` finished, so a
  later `stop()` or the destructor returns without taking a lock. Update
  recommended for forking servers.
  - Behaviour: `fork()` can now wait for one background pass, normally
    microseconds and at most as long as an fsync of the volume. No timeout.
    It never waits for application code: the optimization engine runs a
    plugin's `transform()` between two passes (read the source, write the
    result), not inside one. A plugin that starts a helper process should
    use `posix_spawn()`; a `fork()` in `transform()` also works.
  - Behaviour: in a forked child that inherited a running cache,
    `optimization_engine()` returns `nullptr` from the fork on (it used to
    return a pointer to an engine whose threads were not there, until
    `stop()`), and `start()` after `stop()` returns `CacheError::Closed`
    (it used to fail with `AlreadyOpen` and close the volumes).
  - No API, on-disk format or shared-mapping change. The fork contract is
    now written down on `Cache::start()` / `Cache::stop()`, in
    `cyclone_c.h` and in the README ("Forking with an open cache").
    Windows is unaffected (no fork).
- Two processes writing alternates of one key at the same moment could lose
  one of them. An alternate write resolves the key's chain before it writes
  and publishes afterwards; when another process published or removed the
  same key in between, the write published a second directory entry for the
  key, and the next write of that key kept one chain and cleared the other,
  dropping every alternate only that chain held, with no error reported.
  Removing a key's head alternate republished its successor the same way.
  Both publishes are now conditional: when the key's directory entries are
  no longer the ones the operation resolved, nothing is published and the
  operation resolves again. So a concurrent write or head removal can no
  longer silently drop a stored alternate or leave a key with two heads --
  once every process sharing the volume runs this version (a process on an
  older build still publishes unconditionally; newer writers clear the
  second entry at their next write of the key, as before), and apart from
  the wrap-retention limit named below. A write resolves again, backing off
  with a short jittered sleep from its second retry on, until it is
  published: each round it loses is another writer's completed operation,
  so the writers always make progress together. A round lost at the publish
  leaves its written document behind as dead space, so after 32 lost rounds
  in a row a write reports `Busy` and publishes nothing, far above what a
  burst of sixteen writers of one key takes. A write with a current head
  that notices the change before writing (the usual case under contention)
  only walks the chain again; one that notices
  it at the publish writes its document a second time. A head removal
  resolves again within its existing bound of eight attempts and then
  reports `Busy`, having removed nothing. `VolumeStats` gains
  `alternate_publish_retries` and `alternate_publish_rewrites`. Without
  concurrent writers of one key the added cost is one more pass over the
  key's four-entry directory bucket per write, and one more lock-free read
  of that bucket. No on-disk change. The plain (non-alternate) write path
  is unchanged. Not changed, and still not coordinated with a concurrent
  write of the same key: removing an alternate from the middle or the tail
  of a chain, and the unlinking of superseded copies after a publish. Such
  a removal can report success and leave the alternate listed, or have it
  listed again; no other alternate is dropped by it. Known limit, with wrap
  retention only: a write that carries a retained chain forward and whose
  publish is refused because an unrelated entry with the same tag appeared
  in the bucket meanwhile starts over without the carry, so the retained
  alternates are dropped (a cache loss, never a wrong serve). New
  regressions: `tests/integration/test_alternate_publish_race.cpp` and a
  carry case in `tests/integration/test_wrap_retention.cpp`.

- A process may exit with `cyclone::Cache` objects still open (an embedder
  that never calls `cyclone_cache_destroy`). The process-wide liveness mutex
  (`liveness_mutex()` in `src/core/mmap_directory.cpp`) is now immortal: a
  writer waiting on the cross-process write lock at exit locked it after its
  static destructor had run, which terminated the process on Apple's libc++.
  The rest of that exit path was audited safe; see "Process exit with open
  caches" in doc/architecture.md and the new regression
  `tests/integration/test_exit_with_open_cache.cpp`.

- RAM tier: a served alternate version could go backwards by one step for
  a few microseconds around a re-record. The read path's conditional RAM
  put re-checked only the stripe's remove generation, which the commit
  bumps AFTER publishing the new head; a reader that walked the old head
  and landed its put inside that publish→bump window passed the re-check
  and replaced the newer copy another reader had just admitted, so RAM hits
  served the superseded version until the commit's eviction healed it (CI:
  one 2207→2206 dip on a contended macOS runner; reproduced locally only
  under CPU load, 2 in 400 runs). The put's predicate now also re-checks the
  key's directory bucket version, which moves at the publish, in
  single-process mode as well (it already did under
  `cross_process_ram_coherence`); such puts are rejected and counted in
  `ram_coherence_put_rejections`. No superseded copy ever outlived the
  eviction before either; what changes is per-reader monotonicity, which
  the concurrency test asserted and a new seam-driven test now pins
  deterministically (`WriterSeam::kAfterPublish`). The residual is precise:
  a copy admitted BEFORE the publish may still be served by RAM hits until
  the committer's eviction (a read concurrent with a write still in flight,
  so still linearizable), while no copy of the pre-publish chain can be
  admitted AFTER the publish. One extra acquire load per
  `read_alternate_sync`, of the bucket word the probe loads next anyway.

- Every descriptor Cyclone opens on its cache files is now close-on-exec
  (`O_CLOEXEC`; `_O_NOINHERIT` on Windows CRT opens). A child the
  application exec's (for example a fetcher helper) no longer inherits the
  volume, which pinned the file and kept its byte-range locks alive: a dead
  writer's liveness slot read as held until the helper exited, delaying
  write-lock recovery to the 5 s escalation. `fork()` still shares the
  descriptors, so a cache opened before forking workers is unaffected.

- A multi-process writer no longer decides that a write-lock holder is dead
  from its PID (issue #32). Across PID namespaces (two containers sharing a
  volume) `kill(pid, 0)` reported a live holder in the other namespace as
  gone, or a dead one as alive when its PID named an unrelated process, and
  taking the lock from a live holder overlaps two writes that readers cannot
  detect.
  - Each process now claims one of 251 liveness slots on the volume file
    (bytes `0x7FFFFFFE00000000 + slot`) and holds a byte-range lock on it
    (fcntl OFD locks on Linux and macOS, `LockFileEx` on Windows). The
    kernel drops it when the process dies, in any namespace.
  - A write-lock holder encodes its slot in the lock token. A waiter
    recovers the lock only when no process holds that slot; a live holder
    can never look dead.
  - A forked child claims its own slot at its first write-lock acquisition,
    so its death is visible while the parent lives.
  - A holder without a slot (all slots taken, byte-range locks unsupported,
    the volume file replaced by name, or a build from before this change)
    stores the plain token and is never proven dead; only the 5 s
    escalation recovers it. New gauge
    `VolumeStats::write_lock_liveness_unregistered`.
  - No format change: the slot lives in the token value, and the owner PID
    stays at directory header offset 20 for older builds.
  - The uncontended acquisition makes no extra syscall; the probe runs only
    after 50 ms behind one holder.
  - Mixed builds: an older build still uses `kill(pid, 0)` on the PID a new
    holder publishes, so keep one PID namespace until every process sharing
    the volume runs this build. A new waiter never probes an older holder:
    it recovers a dead one after 5 s instead of about 50 ms.
  - The one-PID-namespace requirement in `doc/multi-process.md` is now a
    recommendation for mixed-build overlaps only.
- Multi-process writers no longer take a cross-process lock from a peer that
  is alive but descheduled (issue #27). The phase lock used to presume its
  holder dead after about 33 µs of spinning (Apple M), and a directory
  bucket after about 0.9 ms. Both are below a scheduler quantum. A waiter
  now waits by time, with sleeping backoff. It recovers a lock only when
  one holder kept it for the whole budget (1 s for the phase lock, 250 ms
  for a bucket) and a further 2 ms of continuous polling saw no release. A
  new holder restarts the budget, and so does the lock seen free.
  - Every phase-lock and write-lock acquisition now bumps that lock's
    generation counter. So a peer that releases and re-acquires at once
    still counts as a new holder, and is never taken over.
  - The phase lock's counter is stored in directory header bytes 34-35,
    which format version 2 no longer used.
  - The write lock still waits on a live holder, as before. It checks the
    holder's liveness only after one holder has kept the lock for 50 ms,
    and takes over a live holder only after 5 s (previously 4096 liveness
    checks).
  - Releases are CASes on the holder's own token, so a recovered holder
    that resumes cannot free the next holder's lock.
  - The format version is unchanged. An older build of the same format
    still excludes a new one in normal locking, but it still takes over the
    phase lock after about 33 µs, so during an upgrade overlap the pair
    behaves like the older build.
  - These waits are writer-side, but a write can run on a request thread.
    The locks are not fair, so waits by inserts, removes, hit-count updates
    and write-slot reservation are capped. Once the holders a waiter has
    seen come and go add up to 250 ms, the operation returns
    `CacheError::Busy` (`CYCLONE_BUSY`) and publishes nothing; it never
    takes a lock over on the cap. Time on one stuck holder does not count,
    so dead holders are still recovered. A capped acquisition waits at most
    about 0.5 s (bucket), 1.25 s (phase lock), or 0.3 s / 5.25 s (write
    lock, behind a dead holder / a live one it cannot prove dead).
  - All processes sharing a volume must share one PID namespace (now
    documented), because a live write-lock holder in another namespace
    looks dead.
- On Windows, the sleeps of the seqlock read wait and the lock waits use a
  high-resolution waitable timer. At the default 15.6 ms timer resolution,
  the first 10 µs sleep used to take about 15.6 ms, past the 5 ms read
  budget. The process-wide timer resolution is left unchanged.
- The per-process CRC-validation cache identified an already-verified
  document by its offset and the top 16 bits of its CRC. A later document at
  the same offset (rewritten after a wrap, torn by a usurped writer's late
  write, or read back unsynced) whose CRC matched in those 16 bits was
  trusted without its payload being checked, so corrupt bytes could be
  served (probability 2^-16 per same-offset replacement). A slot now holds a
  salted 64-bit token of the document incarnation: offset, pass stamp, full
  CRC, `len`/`header_len` and a key prefix, computed from the header the
  reader has just read and key-verified. Same memory (512 KB per volume),
  still lock-free, no on-disk or shared-memory format change.
- A directory lookup no longer reports a present key as a miss when a writer
  is descheduled while it is updating the key's bucket (#21). Readers gave up
  after 100 seqlock retries, which a preempted writer can outlast. They now
  make those 100 retries, then sleep between further retries (10 µs
  doubling to 1 ms) for up to 5 ms (`SeqlockReadWait`), which is usually
  enough for the writer to be scheduled again without burning the reader's
  CPU. The uncontended path reads no clock and costs what it did before.
  If the bucket is still busy after 5 ms, `read_sync`, `exists_sync`,
  `read_alternate_sync` and `list_alternates_sync` return `CacheError::Busy`
  (`CYCLONE_BUSY`) instead of `NotFound`. This applies to both the in-memory
  and the mmap directory.
- The write, remove and hit-count paths no longer act on a partial
  directory probe. When a bucket stays busy past the budget (its holder is
  stuck: a peer process that died mid-update, or, during a graceful-reload
  overlap where two processes own a stripe, one that is descheduled), they
  force-release it and probe again, so the write still goes through.
- A peer that was force-released while it was descheduled inside a
  directory-bucket update could, on waking, advance the bucket's version by
  one and leave it odd ("writer active") with no writer. Every read of that
  bucket then waited out the full retry budget until the next forced
  recovery. Bucket releases in the mmap directory are now token-checked (a
  CAS from the releaser's own odd version), so a late release is a no-op,
  and the forced release is a CAS from the exact version it waited on.
- A writer that died inside a *committed* wrap (after the cursor dropped
  to the data-area start, before the new pass was published) was repaired by
  clearing its intent flag only. The next writer then filled the current
  pass from the start, over documents whose live borrows still renewed
  `kOk`. The intent byte now marks a committed wrap with its target pass,
  and crash recovery completes the wrap instead.
- A ceiling-forced step reset every borrow slot of the stripe but exposed
  only the chunks it crossed, so a live borrow elsewhere lost its count and
  kept renewing `kOk` until a later normal advance overwrote it with no
  deferral. `renew_lease()`, `renew_lease_strict()` and the read-time
  revalidation now also check the borrow's slot generation and report
  `false` / `kTorn` once it is uncounted.
- A lease-deferral episode (flush and retention) only ended on a passing
  mandatory gate or a force. A write that fit without the deferred step
  left the clock running, so a later first contact with a fresh borrow was
  forced immediately, and the published force deadline stayed stale
  (`ns_until_forced_wrap()` near 0). Every write that gets its slot now ends
  the episode.
- Process-local borrow slots widened from an 8-bit to a 24-bit count: a
  borrow acquired at saturation rode along uncounted and lost its protection
  once the counted holders closed.
- An alternate write over a retained head no longer fails with
  `TooManyAlternates` because of the old chain it will not link to.
- A writer that died inside the wrap-intent window left the intent flag set,
  and every read of that stripe retried until it missed. The flag is now
  cleared by a `forced_release` that proves the holder dead and by an open
  that holds the exclusive lifetime lock. It is never cleared on an escalated
  takeover, because that holder may still be running.
- `remove_at(tag, offset)` cleared only the first matching directory entry.
  A bucket could hold two same-tag entries at one offset, so the survivor
  stayed resolvable. It now clears every match, and an insert at an offset
  that already holds a same-tag entry takes that slot over.
- `remove_sync` now removes every directory entry of the key, not only the
  first one it verifies.
- Alternate-chain walks followed a link to a node above its source. A live
  link always points downward, into the same pass, so an upward link can
  only be stale. Such hops are now rejected. As a consequence, a corrupt
  cyclic chain is never followed at all.
- Multi-process: a wrap now lowers the shared write cursor to the data-area
  start inside the wrap-intent window instead of when its first write commits.
  Before, for the whole reservation-to-pwrite window of a wrapping write, a
  reader in any process could pass the phase-ABA positional guard with a
  two-wrap survivor at the wrap target and take a borrow that the pwrite then
  tore. A wrap whose first write failed also left the cursor high, so the next
  write wrapped again (a second phase toggle with no pass in between).
- HitTracker: the flush thread slept in fixed 100 ms slices, so a
  `CacheConfig::hit_flush_interval` below 100 ms flushed late (a 50 ms
  interval flushed after at least 100 ms). It now sleeps
  `min(100 ms, remaining)`.
- A damaged time value in a cache file is now limited to a valid range.

### Removed

- **`cyclone::Cache` can no longer be moved. Code that used its move
  constructor or move assignment no longer compiles.** Move the
  `std::unique_ptr<Cache>` that `Cache::create()` returns instead. A moved-from
  `Cache` crashed when it was destroyed. The C API is not affected.
- The unused internal I/O executor (`src/io/executor.cpp`,
  `src/core/thread_util.hpp`); nothing public changes.

### Added

- **A process can attach to a cache that another process owns without ever
  creating or resetting it.** Set `VolumeConfig::attach_only` (off by default;
  C++ only, multi-process mode only) together with the owner's size: `start()` opens exactly the file of
  that size and layout, also when an older one of another size lies beside it.
  It fails with `NotFound` when there is no such file yet, `Corrupted` when the
  file is damaged, `Timeout` when another process is still opening it,
  `InvalidConfiguration` when its modes or layout differ, and
  `IncompatibleVersion` for another format number. Such a cache does not remove
  old cache files either.
- **Old cache files can be removed automatically.** An upgrade that changes
  the cache file format, or a change of the cache size, starts a new file and
  left the old one on disk for good. With `CacheConfig::reclaim_policy =
  ReclaimPolicy::kSuperseded` (off by default), `start()` removes files of
  other formats and the legacy un-fingerprinted file. `reclaim_cache_files()`
  (new header `cyclone/reclaim.hpp`) does the same for one directory and, on
  request, removes files of the current format that no cache uses any more.
  Works on Linux, macOS and Windows. A file is removed only when no process
  has it open, only in the directory the cache's own files are in, and only on
  a filesystem known to be local (for example ext4, XFS, Btrfs, ZFS, tmpfs,
  overlayfs, APFS, NTFS); on any other, nothing is removed. One pass checks at
  most 1024 files per directory. C API:
  `cyclone_cache_set_reclaim_policy()` and `cyclone_reclaim_cache_files()`.
  - Turn it on only where the directory belongs to this cache. Two servers
    sharing one directory with different sizes or versions remove each other's
    files while the other is stopped: give each its own path.
  - An older version that starts at the same moment in the same directory may
    fail to start once.
  - A rollback with the policy on also removes the newer version's files, so
    the older version starts cold.
  - New `CacheStats::reclaimed_bytes` and `CacheStats::lock_degraded_opens`,
    also at the tail of `CycloneCacheStats`, which grows: rebuild every C
    consumer against this header.
- Per-tier statistics: `CacheStats::default_tier` and
  `CacheStats::small_tier` (`TierStats`: `entries`, `bucket_full_evictions`,
  `tag_collision_evictions`), and the same six values at the tail of
  `CycloneCacheStats` (`default_tier_*`, `small_tier_*`). In multi-process
  mode the eviction counts are kept in the shared directory, so they cover
  every process since the volume was created or last reset instead of one
  process's share. `CycloneCacheStats` grows: rebuild every C consumer
  against this header.

- Fuzz targets for the asynchronous C API, HTTP metadata decoding and HTTP
  variant selection, run by the nightly fuzz job.
- `CacheConfig::for_kv_tier()`: a static factory returning the recommended
  configuration for an LLM KV-cache tier, as round 7 of the KV benchmark
  recommends. It is a default `CacheConfig` with exactly
  `fill_large_document_tail` and `write_behind` turned on; wrap retention,
  the readahead settings and every other field keep their defaults, and
  sizing stays the caller's. Measured in round 7 (Linux, 2 MiB churn, four
  threads, same-day LMDB): hit p99 about 0.19× LMDB's on both patterns,
  served 1.55–1.66× LMDB's. Costs: hit p50 +6–22 %, bulk-load PUT
  throughput −18–31 %, `write_behind` Linux-only (a no-op elsewhere), and
  the write-back call can block the writer under device congestion. Not for
  event-loop callers such as nginx. Library defaults are unchanged,
  PageSpeed is unaffected, and there is no C API equivalent (neither option
  is in the C API). `kv_bench` and `kv_churn` gained `--preset default|kv`
  (the explicit `--fill-tail` / `--write-behind` flags still override it),
  and record the preset in their JSON output (`preset` / `cy_preset`). See
  doc/api-reference.md, "KV-Tier Preset".
- `CacheConfig::write_behind` (and `VolumeConfig::write_behind`, fluent
  `set_write_behind()`), opt-in, default off (issue #43). When on, after a
  document above 64 KiB is committed, the writing thread starts the
  kernel's write-back of the document up to its last whole page (Linux
  `sync_file_range(SYNC_FILE_RANGE_WRITE)`; no wait, not a durability
  point), after the stripe mutex and the cross-process write lock are
  released; both commit paths. Elsewhere it does nothing. Not persisted and
  not in the C API. New `CacheStats::write_behind_ranges` /
  `write_behind_us`. Measured with `fill_large_document_tail` on the Linux
  benchmark machine (2 MiB churn, saturated NVMe, four threads): cgroup
  dirty data 300 → 8 MiB, miss+insert p99 20.8 → 11.0 ms (`zipf`) and
  21.9 → 12.5 ms (`zipf+scan`) against the fill alone, hit p99 24.8 → 8.4
  and 29.6 → 10.5 ms, and the churn latency clause is met on both patterns
  (0.22× and 0.25× LMDB). Hit p50 rises 10–21 %. Can block while the
  device queue is full, so not for event-loop callers. See
  doc/design/writer-admission-control.md and doc/kv-cache-benchmark.md,
  "Writer admission". `kv_churn` gained `--fill-tail on|off` and
  `--write-behind on|off`.
- `CacheConfig::fill_large_document_tail` (and
  `VolumeConfig::fill_large_document_tail`, fluent
  `set_fill_large_document_tail()`), opt-in, default off (issue #35). When
  on, a document above 64 KiB is written together with zeros up to the next
  4 KiB boundary of the file, clamped to the data area and, with wrap
  retention, to the clean frontier, all in one `pwritev`. Its write then
  never covers part of a page, so ext4 and XFS no longer read that page
  from the device inside the write. Documents stay packed and the cursor,
  capacity and on-disk format are unchanged; the alternate write path fills
  its tail the same way. Not persisted and not in the C API. With it off,
  writes are byte-for-byte and syscall-for-syscall as before. Measured on
  the Linux benchmark machine (2 MiB churn, saturated NVMe): the insert
  p99 roughly halves (26 → 15 ms at one thread, 57 → 30 ms at four), but
  the hit p99 at four threads rises 25 % (`zipf`) and 68 % (`zipf+scan`).
  The removed read was acting as writer admission control under device
  saturation. For write-latency-sensitive, insert-heavy workloads; see
  doc/kv-cache-benchmark.md, "Insert tail". Follow-up: #43.
- `kv_churn --ops-per-second R`: paces each thread's measured phase as a
  Poisson process of R operations per second, so two trees can be compared
  at the same offered load.

- Cold-read readahead below the large-document threshold, and a
  sequential window (issue #29). `CacheConfig::cold_readahead_min_bytes`
  (default 16 KiB, `0` = off) and `CacheConfig::sequential_readahead_bytes`
  (default 1 MiB, `0` = off), mirrored on `VolumeConfig`, with fluent
  setters. On a read that is about to run the CRC pass (the first read of
  a document incarnation in this process), a document of at least 16 KiB
  and below `readahead_min_bytes` gets a readahead hint over its own range,
  and a per-thread, per-stripe detector extends the hint by up to 1 MiB past
  the document when the read continues where that stripe's previous read
  ended (a KV prefix read back in insertion order). Validated warm re-reads
  never reach either hint. An existing mmap directory also gets one
  readahead hint per stripe at open, so a restart with a cold page cache no
  longer faults it in page by page. A first read of a document written
  within the stripe's last 4 MiB of puts (write, then serve on the next
  request) skips the hint with no syscall, as does a sequential run that
  catches up with a writer still appending. Cold 64 KiB reads on the Linux benchmark
  machine: 0.04 → 2.6 GB/s (2.0× a same-day LMDB); 512 KiB 1.6 → 2.9 GB/s.
  `CacheStats::cold_readahead_hints`, `sequential_readahead_hints` and
  `recent_write_hint_skips` count the hints and the skips (C++ only, appended at the tail). Internal:
  `MappedFile::range_resident()` and `advise_willneed_unchecked()`, and
  `Stripe::index`. Not in the C API.
- `WriteHandle::reserve(length)`: appends `length` bytes to the object and
  returns them as a writable span, so a producer generates the content in
  the handle's buffer instead of in its own buffer that `write_sync()` then
  copies. Mixes with `write_sync()`; the checksum is taken at close; an
  abort after a partial fill publishes nothing; the `write_sync()` limits
  apply. Additive: `WriteHandleImpl` gains a virtual with a default body,
  appended after its existing members. Not in the C API, which has no
  streaming write handle.
- `insert_bench` benchmark target: one put split into key / open / write /
  commit, over a first lap and steady-state laps, with page faults per
  insert (`--reserve` for the `reserve()` path). `kv_churn --reserve`
  inserts through `reserve()`.

- `CacheConfig::readahead_min_bytes` (and `VolumeConfig::readahead_min_bytes`,
  fluent `set_readahead_min_bytes()`): a readahead hint over exactly a
  document's byte range on the disk read path (`read_sync` and the
  selected-alternate path) for documents of at least this many bytes,
  issued before the CRC pass first touches the content. Default 256 KiB;
  `0` disables it. Not exposed in the C API. Per platform:
  - Linux: `madvise(MADV_WILLNEED)`, page-aligned, in 64 KiB chunks over
    the first 4 MiB of the document and 512 KiB chunks after that (a cold
    512 KiB read is about 2x faster than with uniform 512 KiB chunks), and
    skipped when `mincore()` reports every page of the range resident.
  - macOS: `fcntl(F_RDADVISE)` over the file range (Darwin's
    `MADV_WILLNEED` is synchronous and serialises across processes).
  - Windows: `PrefetchVirtualMemory` (previously a no-op).
  A placement is re-advised at most once per 2 s, so warm re-reads do not
  pay for the hint.
- `CacheStats::readahead_hints_issued` (also on `VolumeStats`): readahead
  hints issued, appended at the end of `CacheStats`. C++ only; not mirrored
  in `CycloneCacheStats`.
- The Windows build now imports `PrefetchVirtualMemory` from `kernel32`, so
  the library requires Windows 8 / Windows Server 2012 or later when built
  with `_WIN32_WINNT >= 0x0602`.
- `crc32c_bench` benchmark target: times every CRC-32C implementation
  (byte-wise reference, portable slice-by-16, hardware single-stream and
  3-way interleaved, and whatever runtime dispatch selected) over 4 KiB,
  64 KiB and 2 MiB buffers, and prints the selected path.
- KV-cache storage-tier benchmarks, built with `CYCLONE_BUILD_BENCHMARKS`
  (results and method in `doc/kv-cache-benchmark.md`):
  - `kv_bench`: the workload in `doc/kv-cache-benchmark/kv-workload-spec.md`
    (put, first-touch get, warm Zipf get in `view` / `copy` mode, restart,
    multi-process read) over 512 KiB-32 MiB blocks; `--drop-caches-cmd`,
    `--readahead-min-bytes` and `--pause-before-warm` for cold-cache and
    readahead runs, and `readahead_hints_issued` printed per cold phase.
  - `kv_churn`: a bounded-capacity tier under churn
    (`doc/kv-cache-benchmark/kv-churn-spec.md`), get-or-insert against a full
    volume, reporting hit ratio, served bandwidth, latency and Linux
    device/cgroup counters.
  - `kv_churn_policy`: replays the churn key streams through LRU, FIFO and
    Cyclone's wrap eviction without I/O, to attribute hit-ratio differences.
  - `kv_gpu_metal` (Apple only): host-to-GPU transfer of stored blocks on
    Metal, including a single wrap of the whole volume mapping.
  - `kv_gpu_cuda`, behind the new `CYCLONE_BUILD_CUDA_BENCHMARKS` option
    (default `OFF`, not supported on Windows): the same experiment over
    PCIe with `cudaHostRegister`.
- **Wrap retention** (`CacheConfig::wrap_retention`, default `true` since
  the change below; C API `disable_wrap_retention`). In flush mode a
  stripe's wrap drops its whole previous pass at once. With retention on,
  the previous pass stays readable
  until its bytes are needed: a clean frontier moves ahead of the write
  cursor one chunk at a time. A frontier advance waits only for live borrows
  in the chunks it crosses, and each document is stamped with its pass, so a
  stale entry from two or more wraps back can never resolve. In a Linux
  KV-churn run (2 MiB blocks, 4 GiB tier, 4 threads) the hit ratio rose from
  0.726 to 0.788 on Zipf and from 0.614 to 0.660 on Zipf with scans. The
  mode is persisted per volume (`VolumeHeader::retain_chunks`), and an open
  in the other mode resets through the live-peer gate, so every process
  sharing a cache must use the same setting. New counters in `CacheStats`
  and at the tail of `CycloneCacheStats`: `frontier_advances`,
  `advances_deferred_by_lease`, `early_advances_skipped`, `retained_hits`,
  `stamp_rejections`. See `doc/api-reference.md#wrap-retention` and
  `doc/design/wrap-retention.md`.
  It first shipped off by default. The one gap that kept it off, the
  PageSpeed `cache_burst_test`, is resolved (see "Wrap retention is the
  default" under Changed).
- **Wrap retention: alternate carry-forward.** An alternate write whose
  chain head is retained no longer drops the key's other alternates (review
  R4). A chain may still not link across a pass. Instead the write rewrites
  the surviving alternates as current-pass documents in its own slot, below
  the new head, and publishes all of them with one directory insert. A
  crash at any step leaves either the old retained chain or the new complete
  chain. For PageSpeed that means the Original, Gzip and WebP keep resolving
  when the optimization engine adds an AVIF after a wrap. A carry happens at
  most once per key per pass. It keeps at most `kMaxAlternatesPerKey - 1`
  alternates and `min(A / 8, max_object_size)` bytes, the Original first,
  then the newest. A write whose allocation wraps while it links a live
  chain retries once and carries that chain, where it used to refuse the
  link. Flush mode is unchanged. New counters in `CacheStats` and at the
  tail of `CycloneCacheStats`: `alternates_carried_forward`,
  `alternate_carry_bytes`, `alternates_carry_dropped` (appended, so C
  consumers must be rebuilt against the new header, as for the earlier
  tail fields). `alternate_wrap_refusals` no longer moves in retention
  mode. See
  `doc/design/wrap-retention.md` sections 4.5 and 14.
- `performance_baseline --wrap-retention on|off`, a `retain|flush` argument
  for `concurrent_read_bench`, and `kv_churn --wrap-retention on|off`, which
  adds the retention counters to its JSON. `kv_churn_policy` gains
  `retain/16`, `retain/32`, `retain/64` and `retain/256` columns, the
  retention policy replayed without I/O.
- `CYCLONE_BUSY` C API error code, appended after `CYCLONE_OBJECT_TOO_LARGE`
  (existing codes keep their values). It maps `CacheError::Busy`, which the
  C API used to report as `CYCLONE_INTERNAL_ERROR`, so a C caller that got
  `CYCLONE_INTERNAL_ERROR` from a contended write, delete or hit-count update
  now gets `CYCLONE_BUSY`.
- `CacheStats::directory_read_timeouts` (also on `VolumeStats`, and appended
  to `CycloneCacheStats`): directory probes that spent the whole seqlock wait
  budget because a writer held the key's bucket. Expected near 0. Appending
  it grows `CycloneCacheStats`, and `cyclone_cache_stats()` writes the whole
  struct, so a C caller built against an older `cyclone_c.h` passes a
  smaller buffer: rebuild every consumer against this header (the same
  lockstep rule as the earlier tail appends).

### Deprecated

- `CacheConfig::gc_superseded_on_start`, in favour of `reclaim_policy`. Its
  behaviour is unchanged. Setting both fails `start()` with
  `InvalidConfiguration`.

### Changed

- `Cache::start()` retries a volume open, up to five times 20 ms apart, when
  another process briefly holds or replaces the file, and when the
  cross-process lock call fails with an error that may pass (such as
  `ENOLCK`). Such an error used to open the volume without its lock at once,
  invisible to other processes; now that happens only when the error persists
  through every retry, and is counted in `CacheStats::lock_degraded_opens`. A
  reset refused because another process uses the volume is still reported at
  once.
- An open without a size takes the size from the volume's header instead of
  the length of the file, so its memory use follows the volume that was
  created. **A file made in advance (for example with `truncate` or
  `fallocate`) and opened with size 0 is no longer initialized:** `start()`
  refuses it with `Corrupted` and leaves it as it is. Give the size instead,
  and the cache creates its file itself. The same holds for any file without a
  valid header, or shorter than its header says.
- `Cache::start()` no longer waits without a limit for other processes that
  are opening the same volumes. After the limit it fails with `Timeout` and
  prints the reason; the volume is not touched, and another `start()` can
  succeed. The limit covers all volumes together. By default it is 30 seconds
  plus the time to write what initialization writes at 25 MB/s (30.5 s for a
  1 GiB cache on Linux), and at most 5 minutes;
  `CacheConfig::open_wait_limit` sets another one. C callers get the default.
  On Windows a new file is written out in full, so the first start of several
  processes on a very large cache on a slow disk can need a higher limit.
- **Cache file format 10: every cache starts empty once after the
  upgrade.** Each stripe's directory is now sized from the stripe instead of
  being fixed at 16,384 buckets (65,536 entries): one bucket of four entries
  per 2 KiB of stripe on the small-object tier and per 16 KiB on default
  volumes, at least 16,384 and at most 4,194,304 buckets. A 128 MiB
  small-tier stripe now holds 262,144 entries instead of 65,536, so small
  entries no longer run out of directory slots long before the space is
  used (measured before: 31% of 512-byte entries and 60% of 1 KiB entries
  kept at 0.8 times the tier's size). Default volumes up to about 4 GiB keep
  their directory size; larger ones get more entries per stripe. The
  directory costs 44 bytes per bucket, about 2% of a small-tier stripe and
  0.3% of a default one. File names, the volume header and the mmap
  directory version change, so the new files sit next to the old ones;
  remove the old ones, or set `CacheConfig::reclaim_policy` to have
  `start()` do it.

- The fsync of every volume after each hit-count flush cycle is now opt-in,
  through `CacheConfig::fsync_after_hit_flush` (default off; C++ only). Hit
  counts are stored through the shared mapping, so other processes see them
  without it. Durability stays with the directory sync in multi-process mode
  (every `directory_sync_interval` and a final pass on `stop()`). Leaving
  it off removes a once-per-second write burst on a busy cache. Turn it on
  only where the volume file is shared through a filesystem that does not
  keep shared mappings coherent across clients. `hit_flush_fsyncs` stays 0
  while it is off.
- C API error mapping: `InvalidConfiguration` now maps to
  `CYCLONE_INVALID_ARGUMENT`, `Closed` to `CYCLONE_NOT_INITIALIZED`,
  `AlternateNotFound` to `CYCLONE_NOT_FOUND` and `ChainCorrupted` to
  `CYCLONE_CORRUPTED` (each was `CYCLONE_INTERNAL_ERROR`).
- `remove_sync` returns `NotFound` for an entry that no longer binds its
  document, and a malformed selected alternate reads as `NotFound` instead of
  `Corrupted`.
- `set_scale_check_interval` clamps to at least 1 ms, and an automatic
  `max_threads` never falls below `min_threads`.
- HTTP plugin: `age()` and `is_fresh()` gain overloads that take the current
  time, and HTTP dates also parse in the RFC 850 and asctime forms.
- **HTTP plugin metadata** uses a versioned, platform-independent layout;
  entries stored by earlier versions miss once and are replaced. Metadata
  written by this version is not read correctly by earlier versions.
- **Load shedding is opt-in** (`OptimizationConfig::enable_load_shedding`,
  default off). Its inputs are now fed from real cache traffic.
- `OptimizationConfig::priority_aging_interval` (default 10 s, 0 disables):
  queued optimization work gains priority while it waits, so low-priority work
  is not starved. `Cache::start()` returns `InvalidConfiguration` for an
  invalid optimization configuration.
- Plain writes with `sync_on_write` no longer serialize every writer of a
  stripe behind the device flush (alternate writes still flush under the
  stripe mutex); a directory insert no longer holds the stripe-wide
  phase lock while it waits on a busy bucket; directory reads under CPU
  oversubscription stop spinning after 0.5 ms; hit recording past
  `max_pending_entries` hands the sweep to the flush thread, dropping and
  counting (`CacheStats::hit_overload_drops`) hits beyond twice the limit; a
  volume whose whole-file mapping fails reports
  `volumes_without_whole_file_map` and warns once per open; optimization
  statistics no longer take locks on the per-task path; LRU RAM-cache hits no
  longer serialize on the write lock.
- A plain write, like an alternate write, gives up with `Busy` after 32 lost
  publish rounds.
- `ReadHandle`, `CacheStats`, `OptimizationConfig` and `CacheConfig` change
  layout: code using the C++ API must be rebuilt.
  The C ABI is unchanged apart from the appended error codes.

- **The bundled SHA-256 is now the default key hash; OpenSSL is opt-in.**
  `CYCLONE_USE_BUNDLED_SHA256` defaults to `ON` (it was `OFF`). A build that
  does not pass the option no longer calls `find_package(OpenSSL)` and no
  longer links libcrypto; the library then has no dependency beyond the C++
  standard library and threads. The option keeps its name: pass
  `-DCYCLONE_USE_BUNDLED_SHA256=OFF` to hash with OpenSSL's libcrypto as
  before, which is faster where libcrypto has hardware SHA (about 0.3 µs per
  key on a 61-byte key on an Apple M-series core) and is meant for
  applications that link a crypto library anyway.
  - **Cache files stay valid.** Both backends compute the same SHA-256, so
    keys, on-disk volumes and caches shared between processes are unaffected,
    whichever backend each process was built with.
  - **Who has to act.** An application that relied on the old default to get
    the OpenSSL hash now gets the bundled one: nothing breaks, each key hash
    costs a little more, and libcrypto drops out of the link line. If the
    application took libcrypto for its own code only through this library's
    link interface, it has to link it itself now. An existing build directory
    keeps the cached value until it is reconfigured with the option.
  - Builds that set the option explicitly are unaffected, as are embedders
    that compile the sources with their own build system and define (or do
    not define) `CYCLONE_USE_BUNDLED_SHA256` themselves: the source-level
    switch is unchanged.
  - The `windows-*` CMake presets, which take OpenSSL from vcpkg, now set
    `CYCLONE_USE_BUNDLED_SHA256=OFF` and build what they built before. The
    native `linux-*` and `macos-*` presets follow the new default.
  - Why: the bundled hash is the configuration that has no process-wide
    crypto-library state to meet (initialisation, exit handlers, `fork()`),
    and the previous default was the one build flavour that carried the
    exit-time defect listed under Fixed.

- **The installed CMake package finds its own dependencies.**
  `find_package(cyclone-cache)` against an installed tree failed unless the
  application had already called `find_package(Threads)` (and, for a static
  library with the OpenSSL key hash, `find_package(OpenSSL)`): the exported
  target names `Threads::Threads` and `OpenSSL::Crypto`, and nothing defined
  them. The package now ships a `cyclone-cache-config.cmake` that finds them
  and then loads the exported target from `cyclone-cache-targets.cmake`
  (the export file's new name). `cyclone::cyclone-cache` is unchanged.

- **The background optimization engine is off by default and
  embedder-driven** (issue #52). `OptimizationConfig::enabled` now defaults
  to `false`. `OptimizationEngine::on_write_complete()` has no caller in
  Cyclone (`Volume::commit_write` / `Cache` never invoke it) nor in any known
  embedder, so with the old default every `Cache::start()` spun up a
  `LoadMonitor` thread and `min_threads` `AdaptiveThreadPool` workers per
  cache instance that idled forever, and any registered `OptimizationPlugin`
  was unreachable. With the engine off, `Cache::optimization_engine()`
  returns `nullptr` and `start()` starts no engine threads; the fork-safety
  and two-phase-stop paths already handle the absent engine. Migration for
  an embedder that wants background optimization: set
  `optimization_config.enabled = true`, register plugins on
  `cache->optimization_engine()`, and call
  `cache->optimization_engine()->on_write_complete(...)` after each of your
  own writes; nothing in Cyclone calls that hook. Code that already
  called `cache->optimization_engine()->...` (for example
  `register_plugin`) without setting `optimization_config.enabled = true`
  now dereferences a null pointer: set `enabled` first, or null-check the
  accessor. The `OptimizationConfig` layout is unchanged, and the C API
  has no optimization settings.
- **Plain writes no longer assemble the document in a second and third
  buffer** (issue #16). `commit_write` used to copy the content into the
  document builder and again into one contiguous document, two fresh heap
  buffers per put whose page faults and frees cost more than the copies:
  at 2 MiB on the Linux benchmark machine they were about 1.9 of the
  2.5 ms a put took. It now builds only the 132-byte header plus the
  caller's header bytes, with the CRC-32C chained over header bytes and
  content, and writes the content from the handle's buffer right behind
  it. Objects up to 64 KiB are still joined behind the head and written
  with one `pwrite`, where the copy is cheaper than a second syscall. The
  bytes on disk are unchanged, and so is the commit order (the whole fill,
  then `sync_on_write`'s fsync, then the directory insert). The alternate
  write path is unchanged.
- **Wrap retention is the default** (`kDefaultWrapRetention = true`, so
  `CacheConfig::wrap_retention` and `VolumeConfig::wrap_retention` default
  to `true`, and a zero-initialised `CycloneCacheConfig` retains). Flush is
  the opt-out: `wrap_retention = false`, or `disable_wrap_retention = 1` in
  the C API. Every gate of design decision D1 passed first: the design and
  review tests, the full suite and TSan in both modes on macOS and Linux,
  and the PageSpeed `cache_burst_test` 200/200 with retention forced on
  (40/40 under TSan), with review item R4 resolved by the alternate
  carry-forward and the read-miss regression by the same-key publish retry.
  **Upgrade impact.** A volume created with the default config by any
  earlier build records flush (`VolumeHeader::retain_chunks = 0`). The mode
  is not part of the fingerprinted filename, so this build opens the same
  file and finds a mode mismatch:
  - single process, or every old process stopped first: the volume is reset
    cold in place on the first open. All entries are lost once; no second
    file is created.
  - a process of the other mode still holds the file (an overlapping
    multi-process upgrade, or a peer that opts out): `Cache::start()` fails
    with `ResetRefusedLivePeer` (`CYCLONE_RESET_REFUSED_LIVE_PEER` from
    `cyclone_cache_create`) until that process exits. Stop every old
    process before starting new ones.
  - `auto_reset_on_incompatible = false`: `IncompatibleVersion`.
  To keep an existing cache warm, set `wrap_retention = false` on every
  process. Volumes configured with `wrap_retention = true` before this change
  are unaffected. The filename, the format version and the C ABI do not
  change. See `doc/api-reference.md#wrap-retention`.
- **Mmap directory version 2** (`MmapDirectory::kVersion`). A retention
  region after the directory entries holds the stripe's exposure generation
  and 64 per-chunk borrow slots. It replaces the stripe-wide borrow slot and
  the `{wrap count, phase}` reader epoch. The version is mixed into the
  fingerprinted filename of mmap volumes, so **multi-process caches start
  cold** after the upgrade. The old file is left on disk. The data offset
  does not move (177 pages at the default 16384 buckets).
- Borrows are counted per frontier chunk: 64 `u32` slots per thread shard
  locally (two 128-byte lines), 64 `u32` slots in the mmap directory. In flush mode the stripe is
  one chunk, so the lease gate behaves as before.
- The GC phase is derived from the pass (`P & 1`) rather than toggled. The
  writer stamps every document with its pass in both modes
  (`Document::write_serial`, outside the CRC). Flush mode ignores the stamp.
- `CycloneCacheConfig` gains a trailing `int disable_wrap_retention`. As with
  earlier trailing fields, callers must be recompiled against the new
  header.
- **On-disk format v8 (was v7): the document checksum is CRC-32C
  (Castagnoli, reflected poly `0x82F63B78`) instead of CRC-32/ISO-HDLC.**
  The checksum used to be a byte-at-a-time ISO-HDLC table inside
  `document.cpp`, at about 0.5-0.6 GB/s, and it is re-verified on every cold
  read, so it capped cold-read bandwidth. It now lives in
  `src/core/crc32c.{hpp,cpp}` (`crc32c()` / `crc32c_update()`), and CRC-32C
  has a hardware path on x86-64 (SSE4.2 `crc32q`) as well as on ARMv8
  (`crc32cx`). Both hardware paths run a 3-way interleave: 34.9 GB/s over
  2 MiB on an Apple M5 (12.2 GB/s single-stream), 26.5 GB/s on an
  i7-8750H (10.4 GB/s single-stream); every other target runs a portable
  slice-by-16 table path at 3.4 GB/s (M5) / 2.8 GB/s (i7), against 0.61 /
  0.50 GB/s for the old byte-wise table. End to end on Linux (i7-8750H),
  the 2 MiB cold read goes from 1.6 GB/s, measured against an interim
  slice-by-16 CRC-32, to 2.2 GB/s, level with LMDB
  (`doc/kv-cache-benchmark.md`). The path is picked by a runtime CPU probe,
  resolved once, on first use.
  **Existing cache files are abandoned (not deleted) on open.** The format
  major is mixed into the fingerprinted volume filename, so a v8 binary
  resolves to a different file and starts cold rather than failing to verify
  v7 documents; the superseded v7 file stays on disk until
  `gc_superseded_on_start` (POSIX only) or a manual delete reclaims it.
- **On-disk format v9 (was v8): the document checksum covers the fixed
  document header.** The checksum now also covers the fixed document
  header, except the fields the cache stamps or updates itself, so damage
  to a header field reads as a miss instead of being served. The added
  cost is small (one checksum over the 132-byte header per write and per
  verified read). Each document also carries the serial of the write
  that filled it, as do the directory entry that publishes it and the
  alternate chain links made to it.
  **Existing cache files are abandoned (not deleted) on open**, exactly as
  for v8: a v9 binary resolves to a different fingerprinted file and
  starts cold; the superseded v8 file stays on disk until
  `gc_superseded_on_start` (POSIX only) or a manual delete reclaims it.
  During a rolling restart the old and new versions use separate files,
  so disk use temporarily doubles, and in multi-process mode each file
  is written only by the processes on its version, so the hit rate stays
  low until every process runs the new version.
- **Bazel and vendored consumers:** add the new sources
  `src/core/crc32c.cpp`, `src/core/crc32c.hpp`, `src/c_api/c_error_map.hpp`
  and `src/core/write_commit_observer.hpp`, and remove `src/io/executor.cpp`
  and `src/core/thread_util.hpp`, in any downstream BUILD file that lists
  srcs explicitly. No new copts or defines are needed: the
  hardware paths use per-function target attributes and runtime dispatch,
  so the stock compiler flags still build every path.
- C API: `cyclone_c.h` now compiles as C11 as well as C++. `CycloneError`
  and `CycloneTier` are `typedef uint8_t` plus an anonymous enum of their
  constants (previously C++ `using X = enum : uint8_t`), so the ABI is
  unchanged. From C++ this is observable: they are no longer distinct
  types, so overloads on them collide with `uint8_t`, and streaming one
  with `<<` prints a character rather than a number.
- License: Apache License 2.0 (was BUSL-1.1). See `LICENSE` and `NOTICE`.
- License: every file carries an Apache-2.0 SPDX header or is a documented
  exception, verified with Apache RAT.
