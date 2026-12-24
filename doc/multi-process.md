# Multi-Process Stripe Affinity

Cyclone Cache supports multi-process deployment where multiple processes share the same cache files. This document describes the model, configuration, and deployment patterns.

## Overview

Multi-process mode enables **write sharding** with **shared directory** across multiple processes:

- **Each process owns specific stripes** (assigned via round-robin)
- **Only the owning process can write** to its assigned stripes
- **All processes can read from all stripes** (directory is shared via mmap)
- **Writes to non-owned stripes are rejected** with `NotOwned` error
- **Torn reads are detected** via CRC-32C checksum validation
- **No inter-process locking** is required

This design provides write isolation, shared cache visibility, and torn-read safety for multi-process deployments.

## Configuration

### Basic Setup

```cpp
#include <cyclone/cache.hpp>
#include <cyclone/config.hpp>

// Configure for process 0 of 4 processes
CacheConfig config;
config.set_multi_process(0, 4);  // process_index=0, total_processes=4

auto cache = Cache::create(config);
cache->add_volume("/shared/cache.dat", 10_GB);
cache->start();
```

### Detailed Configuration

```cpp
MultiProcessConfig mp_config;
mp_config.set_enabled(true)
         .set_process_index(0)       // This process's index (0 to N-1)
         .set_total_processes(4)     // Total number of processes
         .set_max_read_retries(1);   // Retries on torn read detection

CacheConfig config;
config.set_multi_process_config(mp_config);
```

### Configuration Parameters

| Parameter | Default | Description |
|-----------|---------|-------------|
| `enabled` | `false` | Enable multi-process mode |
| `process_index` | `0` | This process's index (0 to total_processes-1) |
| `total_processes` | `1` | Total number of processes sharing the cache |
| `max_read_retries` | `1` | Maximum retries when a torn read is detected |

`CacheConfig` carries one further multi-process-relevant knob, outside
`MultiProcessConfig`:

| Parameter | Default | Description |
|-----------|---------|-------------|
| `cross_process_ram_coherence` | `false` | Validate every RAM-cache hit against the shared directory's bucket version, so a peer's re-record or purge is not served from this process's RAM tier. See [Cross-Process RAM Coherence](#cross-process-ram-coherence) below. |

### Requirements

- **Checksums must be enabled** (`enable_checksum = true`, the default)
- **Valid process index**: `process_index < total_processes`
- **All processes must use the same** `total_processes` value
- **All processes must share one host**, and the volume file must support
  byte-range locks (local filesystems do; see
  [Writer liveness](#writer-liveness)).
- **Sharing one PID namespace is recommended, no longer required.** Processes
  in different PID namespaces, such as two containers sharing the volume, are
  safe with each other: a writer's liveness is a lock on the volume file, not
  its PID. Keep one namespace while any process sharing the volume runs a
  build from before issue #32, which still decides liveness with
  `kill(pid, 0)` / `OpenProcess` (see [Writer liveness](#writer-liveness)).

## Architecture

### Mmap-Backed Directory

When multi-process mode is enabled, the cache directory is stored directly in the cache file via memory-mapped I/O:

```
Cache File Layout (multi-process mode):
┌────────────────────────────────────────┐
│ Volume Header (64 bytes)               │
├────────────────────────────────────────┤
│ Stripe 0:                              │
│   ├─ MmapDirectory Header (64 bytes)   │
│   ├─ Version Counters (4B per bucket)  │
│   ├─ Directory Entries (4 entries ×    │
│   │   10B = 40B per bucket)            │
│   ├─ Retention Region (280 bytes,      │
│   │   8-aligned): exposure gen G +     │
│   │   64 per-chunk borrow slots (u32)  │
│   │   + 2 shared eviction counters     │
│   └─ Data Area (page-aligned)          │
├────────────────────────────────────────┤
│ Stripe 1: ...                          │
└────────────────────────────────────────┘
```

The directory region is `MmapDirectory::required_size(buckets)` bytes, rounded
up to a page. Since volume format 10 the bucket count follows the stripe:
`clamp(ceil(base_stripe_size / (4 × T)), 16384, 2^22)`, with T, the target
mean entry size, 512 bytes on the small-object tier and 4 KiB on default
volumes (`directory_buckets_for` in `src/core/volume.hpp`). A 128 MiB
small-tier stripe gets 65,536 buckets (262,144 entries); a default stripe
below 256 MiB keeps the 16384-bucket floor, which is 721 240 bytes, so its
data area starts 177 pages into the stripe. The count is a pure function of
the geometry and the tier, mixed into the file name and persisted (and
checked) in `VolumeHeader::directory_buckets`. Directory **version 3**
appends two cross-process eviction counters to the retention region; the
per-tier `CacheStats` report them. The retention region was added in
directory **version 2** (`MmapDirectory::kVersion`). It holds the stripe's
exposure generation `G = P * (N + 1) + f` and one `{generation:8, count:24}`
borrow slot per frontier chunk. It replaces the version-1 stripe-wide borrow
slot at header offset 34. Those two bytes now hold the phase lock's takeover
generation (see [Cross-Process Writer Locks](#cross-process-writer-locks)).
`G` also replaces
the version-1 reader epoch, `{shared_wrap_count, current_phase}`. See
[architecture.md](architecture.md#eviction-and-wrap-retention).

`kVersion` is mixed into the fingerprinted file name of mmap volumes. A
version-2 build therefore never opens a version-1 file. It creates a fresh one
next to it, so the first start after the upgrade is a cold cache. The old file
is left for the operator to delete. A v2 opener re-initializes a directory
that carries a foreign version only when it holds the exclusive lifetime lock.

The `MmapDirectory` provides:
- **Cross-process visibility**: All processes see the same directory entries
- **Lock-free reads**: Seqlock pattern with version counters per bucket
- **Torn read detection**: Version mismatch triggers retry
- **Persistence**: Directory survives process restart

### Single-Process Mode (Default)

When multi-process mode is disabled (default), an in-memory directory is used:
- Faster (no mmap overhead)
- Directory lost on process restart
- No cross-process sharing

Only one process may use a volume in this mode. Two that have the same path
open, or a parent and a child that both go on using a cache opened before the
fork, do not see each other's entries and overwrite them. With checksums on
(the default) an overwritten entry reads as a miss, so the cost is a cache that
keeps losing entries. A second open is not refused, because the old and the new process of
a restart overlap in this way for a moment. It prints one warning
(`another process ... already has volume ... open`). If the processes are meant
to run side by side, enable multi-process mode or give each its own path.

## Stripe Ownership

Stripes are assigned to processes using round-robin:

```
stripe_owner = stripe_index % total_processes
```

For example, with 4 processes and 8 stripes:
- Process 0 owns stripes: 0, 4
- Process 1 owns stripes: 1, 5
- Process 2 owns stripes: 2, 6
- Process 3 owns stripes: 3, 7

### Write Operations

When a process attempts to write to a non-owned stripe, the operation returns `CacheError::NotOwned`:

```cpp
auto result = cache->write_sync(key, content_length);
if (!result && result.error() == CacheError::NotOwned) {
    // This key maps to a stripe owned by another process
    // Option 1: Forward the write request to the owning process
    // Option 2: Use a different cache key
}
```

### Cross-Process Writer Locks

Normally one process owns a stripe. During a graceful reload (nginx, Apache)
or an overlapped recycle (IIS), an old and a new process can both own it, so
writers in two processes contend on the stripe's shared locks: the write
lock (write-cursor reservation), the phase lock (an insert's phase read and
entry store against a phase toggle) and each directory bucket's seqlock.

A waiter spins for about 20 µs, then sleeps with backoff (10 µs doubling to
1 ms), spinning briefly after each wake. It treats a holder as stuck only
when that same holder kept the lock for the whole budget and then for a
further 2 ms of continuous polling. A new holder, or the lock seen free,
restarts the budget. Each bucket acquisition takes a new version. Each
phase-lock and write-lock acquisition bumps that lock's generation counter.
So a peer that releases and re-acquires at once still counts as a new
holder.

| Lock | Budget | After the budget |
|------|--------|------------------|
| Bucket seqlock | 250 ms | The waiter forces the bucket to even. |
| Phase lock | 1 s | The waiter recovers the lock. |
| Write lock | 5 s | Once one holder has kept the lock for 50 ms, the waiter checks after every sleep whether the holder's liveness lock is gone (see [Writer liveness](#writer-liveness)), and recovers the lock if so. It takes over a holder it cannot prove dead only after the budget. |

The budgets are far above the longest live hold measured with 5.2 runnable
threads per core (56 ms for a bucket, 112 ms for the phase lock). A holder
that is only descheduled is therefore waited out. A larger budget only
lengthens the one-time stall after a process died holding a lock.

These waits run on the writer side only: the stripe mutex is held, and a
phase-lock wait can also run inside a wrap while the write lock is held.
They are still reachable inline from a request thread. For example, the
PageSpeed nginx module writes an alternate through `write_sync` /
`close_sync` on its event loop, and the C API's miss-handler write-back
also writes. Under load, a write waits out a live holder instead of taking
the lock from it: about 106 ms at worst in the measurement above.

The locks are not fair. A peer that releases and re-acquires within
nanoseconds wins against a sleeping waiter every time. Such a peer is never
taken over, because every acquisition is a new holder. So that it cannot
stall a writer indefinitely either, most waits are **capped**:

- **What gives up:** inserts, removes, hit-count updates and write-slot
  reservation.
- **When:** once the holders a waiter has seen come and go add up to
  `kLockWaitCap` (250 ms), the waiter gives up.
- **What happens then:** the operation returns `CacheError::Busy`
  (`CYCLONE_BUSY` in the C API) and publishes nothing. An abandoned write
  leaves its document unreachable, like any fill whose insert never ran.
  The cap never takes a lock over.

Time spent on the current holder does not count toward the cap, so a stuck
holder is still governed by its per-holder budget alone, and a dead holder
is still recovered. The cap is 250 ms because that is over twice the longest
total phase-lock wait measured at 5.2 runnable threads per core (103 ms),
so ordinary contention does not give up.

The longest one capped acquisition can wait is about the cap plus one
holder's budget plus the 2 ms confirmation:

| Lock | Longest capped wait |
|------|---------------------|
| Bucket seqlock | About 0.5 s. |
| Phase lock | About 1.25 s. An insert takes the bucket and only tries the phase lock while it holds it; when the phase lock is busy it releases the bucket, waits for the phase lock holding nothing (this wait, up to about 1.25 s), and retries a bounded number of times. A wedged bucket or phase lock therefore never keeps another bucket, or readers of this one, waiting behind a held bucket. One insert as a whole: about one recovery plus short waits, under 2 s (a bucket wait of up to about 0.5 s, then at most one phase-lock wait that runs to its budget, about 1.25 s, since that wait recovers a wedged holder and later holders keep the lock only for a bracket). Its hard ceiling, if every one of its waits ran to its cap, is about 7.5 s: 5 bucket waits and 4 phase-lock waits (`kInsertPhaseAttempts`). It then reports Busy and publishes nothing. |
| Write lock | About 0.3 s behind a dead holder. About 5.25 s behind a live holder it cannot prove dead, the pathological case the escalation exists for. |

Three waits stay uncapped, because giving up there would leave work half
done:

- the phase toggle and the phase re-derivation, which run inside a wrap
  under the write lock (a peer needs that lock before it can start another
  insert, so contention drains);
- `clear()`;
- the RAM-coherence signal published after an alternate's chain was
  already repointed.

Every release is a CAS on the holder's own token. A holder that was
recovered from under it and resumes later cannot free the next holder's
lock. A usurped bucket or phase-lock holder can at worst publish a torn or
stale directory entry. Full-key verification, the positional guard and the
CRC turn that into a miss. The write lock guards overlapping writes, which
readers cannot detect, so it never presumes a live holder stuck.

In a mixed-version overlap, a build from before issue #27 still takes over
the phase lock after about 33 µs, and it releases both locks and takes them
over with a blind store of 0. Builds of the same format still exclude each
other in normal locking, because both treat any nonzero lock value as held.
During an upgrade overlap, the pair therefore behaves like the older build,
and no worse than before.

### Writer liveness

A write-lock holder that dies must be recovered quickly, and a live one must
never be taken over: its overlapping write is the one failure readers cannot
detect. The waiter therefore needs a proof of death that holds in any PID
namespace. A PID is not one: to a process in another namespace, a live
holder's PID reads as gone, or names an unrelated live process.

**Slots.** Each process that opens a multi-process volume claims one of
**251 liveness slots**: bytes `0x7FFFFFFE00000000 + slot` of the volume
file, far past any data and below the two reset-gate lock bytes. It holds a
byte-range lock on its slot for as long as it lives. The kernel drops the
lock when the process dies, whatever namespace or container it ran in,
because the lock belongs to the file, not to a process ID.

**The token names the slot.** A holder stores a lock token that encodes its
slot. For each generation of the lock, the 252 values 2 to 253 form a ring:
the plain token (what a holder without a slot, and every older build, stores)
takes one position, and the 251 slot tokens take the others. So a slot token
never equals the plain token of the same generation, and never 0 (free), 1
(the only value builds before #27 store) or a recovery claim (254, 255). No
header bytes are added. The owner PID stays where it was, for older builds.

**The probe.** A waiter that has watched one holder for 50 ms decodes the
slot from the token and generation it read, and asks whether any process
holds a lock on that slot's byte:

| Platform | Claim | Probe |
|----------|-------|-------|
| Linux, macOS | on a descriptor of its own, reopened read-only by path and checked to be the volume's inode: `F_OFD_GETLK` that the slot is free, `F_OFD_SETLK` `F_RDLCK`, then `F_OFD_GETLK` again to back off from a racing claimer | `F_OFD_GETLK` on the volume descriptor, which holds no slot lock |
| Windows | exclusive `LockFileEx` on the volume handle | an exclusive `LockFileEx` try, undone at once when it succeeds |

The holder is dead iff no process holds its slot. A live holder can never
look dead. The one way a dead holder looks alive is that a new process
claimed its slot in the moments since it died; the waiter then falls back
to the 5 s escalation, the safe direction. Claims start at a pseudo-random
slot to make that rare. Nothing depends on PID numbers, so two containers
whose processes share PID numbers (every container's first process is
pid 1) do not confuse each other.

A forked child (an nginx or Apache worker of a master that opened the
volume) claims a slot of its own at its first write-lock acquisition, on a
descriptor of its own, so its lock dies with it and not with the family.
The claim reopens the file read-only, so a worker that dropped privileges
can still claim.

**Keep the slot's descriptor open.** On Linux and macOS the slot lock lives
on a descriptor the cache opened. An application that closes every
descriptor after opening the cache (a `closefrom()`-style daemonize step, or
a child that closes inherited descriptors) drops its slot lock while it
still stores slot tokens, and a waiter could then take over one of its live
write-lock holders. Open the cache after daemonizing, and never close
descriptors behind its back. `fork()` itself is safe: the claim, probe and
release run under one process-wide mutex that a `pthread_atfork` handler
takes around `fork()`, so a child never inherits it locked; everything done
under it is non-blocking (`F_OFD_GETLK`, `F_OFD_SETLK`, never `SETLKW`), so
a fork waits for at most a few syscalls.

**Background threads and `fork()`.** The same handler first waits for the
library's own threads. The process that started the cache runs a hit-count
flush thread and a directory sync thread (and optimization workers when the
engine is enabled); each does its work in passes, and a pass takes
in-process locks: the 4096 hit-tracker stripe mutexes one after another, a
shard of the cache gate for a whole msync/fsync sweep, volume stripe locks.
A child forked in the middle of a pass would inherit such a lock held by a
thread that does not exist in it, and block for good on its first use of it.
So `fork()` waits for the pass in flight and holds new passes off until it
returns (`ForkGatedPass`, `src/core/fork_gate.hpp`): two atomic counters,
nothing the child could itself inherit locked. The order inside the handler
is fixed: passes first, the liveness mutex second, because a flush pass may
need that mutex.

A pass runs no application code. An optimization worker reads its source in
one pass and writes its result in another, and the plugin's `transform()`
runs between the two, so a fork never waits for plugin code and a plugin
that starts a helper process is an ordinary forker. The reason is that a
fork from *inside* a pass cannot be made to work:

- It cannot wait for the other passes: two threads doing that wait for each
  other for good. So such a fork bypasses the gate (it announces nothing and
  waits for nothing; only the liveness mutex is taken and released, as
  before the gate existed), and its child is unprotected: a lock another
  pass held at that instant is locked for good in the child, which may
  therefore only exec or `_exit`.
- Where the C library runs the fork handlers of one `fork()` at a time
  (measured on macOS; glibc and musl versions differ), a fork from outside a
  pass that is waiting for the pass holds the C library's own fork lock, the
  pass blocks on entering `fork()`, and neither moves again. No handler can
  prevent that.

Nothing in the library forks from inside a pass, and with no application
code inside a pass nothing else can.

In multi-process mode (and only there) parent and child may both go on using
the cache. The child keeps the inherited `Cache` for reads and writes and gets
no background threads: hit counts are flushed on thresholds only, the periodic
directory sync remains the parent's, the optimization engine is not
available. `stop()` and the destructor in the child join nothing and take
no lock inherited from the parent. Threads of the application are outside
this guarantee: a fork while another application thread is inside a cache
call can still hand the child a locked mutex. The full contract is on
`Cache::start()` / `Cache::stop()` in `include/cyclone/cache.hpp`.

**Network filesystems.** Byte-range lock behaviour on NFS and SMB shares is
unverified. The one-host requirement above already rules out sharing a
volume between hosts; on a network mount used by one host, a claim that
fails leaves the process without a slot (5 s escalation), but a server that
accepts locks without keeping them across a client or server restart is
not detected.

**Without a slot.** A process that holds no slot (all 251 taken, no free file
descriptor, byte-range locks unsupported on the filesystem, the file replaced
by name) stores the plain token. In the first two cases it tries again on a
write, at most once every 30 seconds. A waiter never probes such a holder: it is never
proven dead, and if it dies holding the lock the waiter recovers it only by
the 5 s escalation. `VolumeStats::write_lock_liveness_unregistered` reports
that state.

**Cost.** A claim costs one `open` and a few `fcntl` calls per process and
volume (Windows: one `LockFileEx` or a few). The uncontended acquisition
makes the same `getpid()` call as before plus one atomic load; the probe
runs only on the contended path, after 50 ms behind one holder.

**Mixed builds.** Builds from before issue #32 keep deciding liveness with
`kill(pid, 0)` / `OpenProcess`, on the PID the new build still publishes. So
during an upgrade overlap:

- an older waiter behind a new holder behaves exactly as before: safe in
  one PID namespace, and able to take over a live holder in another one;
- a new waiter behind an older holder (plain token) never probes it: it
  never takes over a live one, and recovers a dead one only after the 5 s
  escalation instead of within about 50 ms.

Keep all processes in one PID namespace until every build sharing the
volume includes this change.

### Read Operations

All processes can read from all stripes. Reads from non-owned stripes:
- Skip mutex acquisition (optimization: no local writers)
- Validate checksums to detect torn reads
- Retry on checksum failure (up to `max_read_retries` times)

## Cross-Process Cache Sharing

With mmap-backed directories, **cross-process cache sharing works automatically**:

```cpp
// Process A (owner of stripe 0)
CacheKey key("shared-data");  // Assume this maps to stripe 0
auto write = cache->write_sync(key, data.size());
write->write_sync(data);
write->close_sync();

// Process B (not owner of stripe 0) - can read immediately
auto read = cache->read_sync(key);  // Returns the data
```

### How It Works

1. **Process A writes**: Updates mmap'd directory entry
2. **Directory visible to all processes**: Changes appear immediately via mmap
3. **Process B reads**: Finds entry in shared directory, reads data from disk
4. **Checksum validation**: Ensures data integrity across processes

## Torn Read Detection

When a reader reads a document while another process is writing, the data may be partially updated (torn read). Cyclone detects this via multiple mechanisms:

### Directory Level (Seqlock)

1. Reader loads version counter for bucket
2. Reader reads directory entries
3. Reader loads version counter again
4. If the version was odd or changed, retry: 100 retries with no clock read,
   then sleeping retries (10 µs doubling to 1 ms) for up to
   `SeqlockReadWait::kBudget` (5 ms), so a writer descheduled mid-update is
   usually waited out without burning the reader's CPU
5. If the bucket is still busy after that, the lookup returns
   `CacheError::Busy` (`CYCLONE_BUSY`): the key's presence is unknown, which
   is not reported as a miss. The next write, delete or hit-count update of
   a key in that bucket by the process that owns the stripe releases a
   holder that is stuck (dead, or descheduled for too long), then proceeds.
   Bucket releases are token-checked, so a usurped holder that wakes up
   later cannot turn the bucket odd again.

### Data Level (CRC-32C)

1. Reader maps the document region
2. Reader validates the CRC-32C checksum
3. If checksum fails:
   - Continue probing for the next candidate
   - After exhausting candidates, yield and retry
4. If all retries exhausted, treat as cache miss

This provides **eventual consistency**: a torn read is treated as a temporary miss, not a corrupted read.

## Deployment Patterns

### Pattern 1: Request Routing by Key Owner (Recommended)

Route all requests for a key to the process that owns it:

```
                         ┌─────────────────────┐
                         │   Load Balancer     │
                         │ (routes by key hash)│
                         └─────────┬───────────┘
                                   │
              ┌────────────────────┼────────────────────┐
              ▼                    ▼                    ▼
     Worker 0 (stripes 0,3)  Worker 1 (stripes 1,4)  Worker 2 (stripes 2,5)
              │                    │                    │
              └────────────────────┴────────────────────┘
                                   │
                            Cache File (shared)
```

Each worker handles all operations (read/write) for its owned keys:
```cpp
uint32_t owner = key.segment_hash() % total_processes;
if (owner != my_process_index) {
    return forward_to_worker(owner, request);
}
// Handle locally - both reads and writes
```

**Advantages**: Simple, efficient, no cross-process reads needed
**Trade-off**: Requires intelligent load balancer or request forwarding

### Pattern 2: Write Sharding with Shared Reads

All processes accept reads (from shared directory), forward writes to owners:

```cpp
// Any process can read from shared cache
auto read_result = cache->read_sync(key);
if (read_result) {
    return serve_from_cache(*read_result);  // Hit from any stripe
}

// Miss - need to fetch and cache
uint32_t owner = key.segment_hash() % total_processes;
if (owner != my_process_index) {
    // Forward write to owner (they have write permission)
    return forward_fetch_request(owner, key);
}

// We are the owner - fetch and cache
auto data = fetch_from_origin(key);
auto write = cache->write_sync(key, data.size());
write->write_sync(data);
write->close_sync();
return serve_data(data);
```

**Advantages**: Any process can serve cache hits locally
**Trade-off**: Write path requires inter-process communication

### Pattern 3: Asymmetric - One Writer, Many Readers

One process handles all writes:

```cpp
// Writer process (process 0, total_processes=1 for writes)
// Or: owns all stripes

// Reader processes open the same file with multi-process mode
// They can read anything written by the writer
CacheConfig reader_config;
reader_config.set_multi_process(1, 2);  // Process 1, can read but not write
```

**Advantages**: Simple write logic, reads scale horizontally
**Trade-off**: Writer can become a bottleneck

## Limitations

### No Inter-Process Push Notification

When one process writes a new version of a document:
- Other processes see the update immediately (mmap'd directory)
- But there's no explicit notification mechanism — nothing is pushed, and a
  process only learns of the change when it next looks

The **RAM-tier half** of this limitation is now fixable with one knob: set
`CacheConfig::cross_process_ram_coherence` and this process stops serving a
peer's superseded bytes out of its own RAM cache. See below. The **push half**
still stands: there is no callback, no invalidation channel, and a process
that never reads a key never learns anything about it. Application-layer
signalling remains the answer when you need a peer to *act* on a change rather
than merely not serve stale bytes.

### Cross-Process RAM Coherence

**The exposure.** The mmap'd directory is shared; the RAM cache is not. It is
a process-local heap structure, and the guard that covers this race within one
process (`Stripe::remove_epoch`) is process-local by design. So when a peer
re-records or purges content, this process keeps serving the superseded bytes
from RAM until its own LRU/CLFUS happens to evict them — silently, with no
error to observe.

**The fix, opt-in.** With `cross_process_ram_coherence` set, every RAM entry
is stamped at admission with the shared seqlock version of the directory
bucket its key hashes to, and every RAM hit revalidates that stamp against the
bucket's current version. A mismatch drops the entry and falls through to
disk.

```cpp
CacheConfig config;
config.set_multi_process(0, 1);              // the mmap directory
config.set_cross_process_ram_coherence(true);
// ...
assert(cache->cross_process_ram_coherence_active());  // it took effect
```

**It is a LOCAL declaration, not a protocol.** Set it per process,
independently. No peer needs the same setting, no peer needs restarting, and
no peer even needs a binary that knows the feature exists: the signal it reads
is the per-bucket seqlock version that every directory mutation has always
published.

| This process | Peer process | Outcome |
|---|---|---|
| ON | ON | Both coherent |
| ON | OFF | **This process is coherent.** The peer publishes the bump either way |
| OFF | ON | This process behaves exactly as before; the peer is coherent |
| OFF | OFF | Exactly the historical behaviour |

There is no combination in which a process believes it is protected and is
not.

**Enable it in a process iff all of:**

1. `multi_process_config.enabled` — it is inert otherwise, **and**
2. this process has a RAM cache (`ram_cache_size > 0`), **and**
3. another process re-records or purges content this process reads, **and**
4. this process does not already invalidate out of band — a targeted
   `Cache::evict_from_ram_cache`, or a write partitioning that guarantees no
   peer ever re-records an id this process caches.

Point 4 is not hypothetical: an application that has already solved coherence
at its own layer gets **zero** benefit and pays the cost, which is why the
default is OFF and why the library cannot derive the answer for you. Nothing
observable distinguishes "needs coherence" from "already handles it".

**Pattern 3 (one writer, many readers) is precisely the shape that wants
this**: the readers set it, the writer need not, and the writer commonly runs
with no RAM tier at all.

**The cost: bucket granularity.** The signal is per BUCKET, not per entry. Any
directory write to the bucket a key hashes to — an unrelated insert, an
eviction, a collision replacement — invalidates this process's RAM copy. With
16384 buckets per stripe (the floor; larger stripes have more) and a uniform
write stream of *W* directory mutations per second into a stripe, a RAM entry
that has sat idle for *T* seconds survives with probability about
e^(-WT/16384):

| W (writes/s/stripe) | T = 10 ms (hot key) | T = 1 s | T = 60 s |
|---|---|---|---|
| 100 | ~100% | ~99.4% | ~69% |
| 1,000 | ~99.9% | ~94% | ~2.6% |
| 10,000 | ~99.4% | ~54% | ~0% |

Hot keys are essentially unaffected. Warm and cold entries in a write-active
cache are dropped often — and a dropped entry costs more than a plain miss
(the hit path has already taken the RAM lock and copied the document before
the entry is discarded). Measure it on your own workload rather than guessing:

```
true_served_ram_hits    = ram_cache_hits - ram_coherence_rejections
false_invalidation_rate = ram_coherence_rejections / ram_cache_hits
```

Both counters are on `CacheStats` (and mirrored in the C API's
`CycloneCacheStats`). A high ratio means bucket granularity is costing you;
the honest responses are a smaller RAM tier, better write partitioning, or
turning the knob back off. Rollback is exactly that — nothing persists.

**What it does NOT cover.** Two shared-state changes produce no bucket-version
bump and are deliberately out of scope, because neither is superseded content:

- **The GC phase toggle** — a directory-wide logical eviction. No version
  changes; peers keep serving their RAM copies of content that is still
  correct for what it holds.
- **A write-buffer wrap** — overwrites document bytes. A RAM entry is a
  snapshot taken when the bytes were live and remains a correct answer for the
  content it holds.

**One operational surprise.** `read_sync` validates RAM hits but never
*populates* the RAM tier (only the alternate read path puts). Under this
toggle a `read_sync`-dominant workload therefore progressively **drains** its
RAM tier: stale entries are rejected and removed, and refill depends on
`read_alternate_sync` traffic. Correct, but worth knowing before you read the
hit-rate graph.

**No format change.** The bucket-version array predates this feature;
`VolumeHeader::kFormatVersionMajor` and `MmapDirectory::kVersion` are both
untouched by it, so adopting the knob costs no cold cache and needs no
migration. (`MmapDirectory::kVersion` moved to 2 later, for wrap retention;
see "Mmap-Backed Directory" above.)

### No Migration on Process Count Changes

When `total_processes` changes:
- Stripe ownership changes instantly
- Old data remains readable by any process
- New writes go to the new owner
- No automatic migration of existing data

### Stripe Granularity

Keys are assigned to stripes based on hash:
- Cannot control which process owns a specific key
- For predictable distribution, use consistent key naming

### Small-Object Tier

When `CacheConfig::small_tier_percent > 0` (see the API reference), the
small-object volume's size floor scales with `total_processes`: it always
gets at least `total_processes` minimum-size (128 MB) stripes, so **every
process owns at least one writable small-tier stripe**. This matters because
writes to non-owned stripes are rejected with `NotOwned` and dropped by
contract — with fewer stripes than processes, some processes could never
write small-tier entries at all.

Two hard requirements for multi-process deployments:

- **All processes MUST pass identical `small_tier_percent` and total size.**
  The stripe geometry of both volumes is derived from them; divergent values
  would compute different layouts for the same shared files.
- **Geometry changes reset the volume.** `Volume::open()` validates the
  configured size against the on-disk header in multi-process mode; enabling
  or changing `small_tier_percent` (or the total size) on an existing
  multi-process cache therefore resets the affected volume's data — a
  one-time cost (entries are cache data), and strictly better than silent
  cross-process divergence. With `auto_reset_on_incompatible = false`, the
  open fails with `IncompatibleVersion` instead.

### ReadHandle Lifetime

ReadHandles hold references to memory-mapped regions. Disk-hit handles are
pinned by **per-thread read anchors** (`kReadAnchorShards = 64` per volume):
each anchor holds a strong `shared_ptr` to the Volume and its MappedFile plus a
`torn` latch. `Cache::stop()` latches every anchor `torn = true` before freeing
stripes, and handles gate their stripe-touching paths on it — so ReadHandles
are safe to hold after `cache->stop()`:

```cpp
auto read_result = cache->read_sync(key);
// Use the handle...

cache->stop(); // Safe - the read anchor keeps the mapping alive,
               // and its torn latch fences off freed stripe state

// read_result destructor runs here - no crash
```

(Volumes not owned by a Cache — e.g. constructed directly in unit tests — fall
back to a `weak_ptr`-based path with the same safety property.)

While this is now safe, best practice is still to release handles promptly to free mapped memory.

### Borrow Safety Under Eviction (Read Leases)

The seqlock + CRC-32C gauntlet protects bytes only *inside* `read_sync`; a
borrowed `mapped_view()` span outlives it.  Lease-based region pinning protects the borrow itself: every disk-hit read stamps
a shared per-stripe lease (`CacheConfig::read_lease_duration`, default 5s)
in the mmap-directory header (offset 56). It also counts itself in the
shared borrow slot of its document's chunk (retention region). A writer that
must expose chunks the forward fill will overwrite defers that step (dropping
the fill) while any of those chunks holds a live borrow under an unexpired
lease, in every process sharing the file. In flush mode the step is the wrap,
and the stripe is one chunk. Under wrap retention the step is a frontier
advance over one or a few chunks. Readers revalidate after stamping. The
shared wrap-intent flag (offset 33, held by the writer across the whole
step) must be clear, and the stripe's exposure generation `G` must not have
passed the document's threshold. A step that raced, or is racing, the probe
is therefore always detected, and the read retries or misses instead of
returning soon-to-be-overwritten bytes. The intent-flag pairing makes this
detection exact within the lease window (a hard guarantee), not best-effort.

A writer that dies inside that window leaves the intent flag set, and every
read of the stripe would then retry. The flag is repaired by the next
`forced_release` that proves the holder dead, or by an open that holds the
exclusive lifetime lock. It is never repaired on an escalated takeover of a
holder that may still be running. A wrap marks the intent byte with its
target pass (`2`/`3`) before it lowers the shared cursor, and recovery
completes such a wrap (cursor, phase, `G`) rather than just clearing it.

**Eviction mode must match across processes.** `CacheConfig::wrap_retention`
(default `true`, retention; `false` is flush) is persisted in the volume
header (`VolumeHeader::retain_chunks`, offset 40; 0 means flush). The mode is
not in the fingerprinted filename, so processes in different modes resolve
to the same file. An open whose configured mode disagrees with the file goes
through the same live-peer reset gate as a format change. While another
process holds the volume the open is refused (`ResetRefusedLivePeer`), so a
mixed-mode deployment fails fast instead of corrupting the other side's
view. With no holder, an opener with a configured size resets the file cold
into its own mode.

This matters for upgrades. Volumes created by a build whose default was
flush record `retain_chunks = 0`. During an overlapping upgrade, a new
default-configured process that starts while old processes still hold the
file is refused until they exit. The first one to open after that resets the
cache cold. Either stop every old process before starting new ones, or run
the new binary with `wrap_retention = false` (C API:
`disable_wrap_retention = 1`) to keep the existing cache. See
[api-reference.md](api-reference.md#wrap-retention).

**The process mode must match too.** Whether multi-process mode is on is part
of the file name for an open with a size, so the two modes use separate files.
An open without a size takes the newest file of the format, whichever mode
created it, and `VolumeHeader::mmap_directory` records that mode. An open with
a size checks it as well: if the recorded mode is not its own, it is refused
(`ResetRefusedLivePeer`) while another process holds the file, and resets the
file otherwise.

**An open without a size never creates a volume and never resets one.** It
attaches to a file that another process owns and sized, so a mismatch means
that its own settings are wrong. If the process mode, the eviction mode or the
stripe layout is not the file's, `start()` fails with `InvalidConfiguration`;
if the file has another format number, with `IncompatibleVersion`. It prints
the reason on stderr, whether or not another process holds the file and
whatever `auto_reset_on_incompatible` says. The owner finds its entries intact
when it restarts. The size comes from the volume's header, not from the length
of the file; a file without a valid header, or shorter than its header says, is
refused with `Corrupted` and left as it is.

The layout has to be exactly the owner's: the header records a fingerprint of
it (`VolumeHeader::layout_fingerprint`: the stripe count and sizes, the
directory buckets, the process mode and the directory version). An opener
without a size takes the volume size from the file but not the stripe size, so
give it the `stripe_size` of a volume that was created with an explicit one.
The check does not depend on the file's name.

After an upgrade or a resize, such an opener can start before the owner and
find only the old file, or none. Once the owner is running, create the `Cache`
again and start that one: `add_volume()` chooses the file, so another `start()`
of the same `Cache` looks at the old one again. The size is read from the file
at every `start()`, so the same `Cache` also attaches to a file that its owner
has created again with another size.

#### Attaching to a volume another process owns

A process that knows the owner's size can set `VolumeConfig::attach_only`
instead of leaving the size out:

```cpp
VolumeConfig volume;
volume.path = path;         // as the owner gives it
volume.size = owner_size;   // as the owner gives it; 0 is refused
volume.attach_only = true;
```

Both processes have to use multi-process mode: only then do they share the
volume's entries. `add_volume()` refuses `attach_only` without that mode, and
without a size (`InvalidConfiguration`).

`start()` opens the file that belongs to this size and layout, not the newest
one, so an old file that a resize left behind is never taken. Like an open
without a size it never creates, extends or resets a volume, at any `start()`
of the same `Cache`; it does not initialize a damaged stripe directory either.
`stripe_size`, `wrap_retention`, the process mode and `small_tier_percent` have
to be the owner's. With a small tier, both files must exist. A failed start
leaves the volume it failed on as it was; volumes it had opened before that
were open for a moment, with their entries intact.

| `start()` fails with | Meaning |
|---|---|
| `NotFound` | No such file, or an empty one: not created yet, or the owner uses another size, `stripe_size`, process mode or file format (each gives another file name). Try again later |
| `Corrupted` | No valid header, a file shorter than its header says, or a damaged stripe directory. The owner repairs it when it starts |
| `Timeout` | Another process is still opening the volume (`open_wait_limit`). Try again later |
| `InvalidConfiguration` | The file records another `wrap_retention`; or, for a file whose content does not fit its name, another process mode or layout |
| `IncompatibleVersion` | The file has this format's name but records another format number |
| `VolumeFileRefused` | What has the volume's name is not a plain file the owner may have, for example a symbolic link |

Old cache files are the owner's to remove. `start()` refuses `attach_only`
together with `reclaim_policy` or `gc_superseded_on_start`
(`InvalidConfiguration`), and `reclaim_cache_files()` removes nothing when a
cache of its live set has such a volume.

#### Waiting for other openers

**A start waits a limited time for other openers.** Processes open a volume one
after the other, and the first one initializes it. After the limit `start()`
fails with `Timeout` and prints the limit and the reason on stderr; it never
uses a volume without its turn. The limit is one for the whole `start()`, all
volumes together. Set it with `CacheConfig::open_wait_limit` (C++ only; C
callers get the default). The default, 0, is automatic: 30 seconds plus the
time to write, at 25 MB/s, what initialization writes, and at most 5 minutes in
all. A limit you set is not capped. What initialization writes is the
directories of all volumes, and on Windows also the part of the file that is
not there yet, because the C runtime fills it with zeros. An open without a
size takes the volume from the header of the existing file, and has 30 seconds
when that is not a volume it matches.

| Total size | Stripes | Default limit | On Windows, for a new file |
|---|---|---|---|
| 128 MiB | automatic / 128 MiB | 30.1 s / 30.0 s | 35 s |
| 1 GiB | automatic / 128 MiB | 30.5 s / 30.2 s | 73 s |
| 10 GiB | automatic / 128 MiB | 31.2 s / 32.3 s | 5 min |
| 100 GiB | automatic / 128 MiB | 41.5 s / 53.0 s | 5 min |
| 1 TiB | automatic / 128 MiB | 148 s / 266 s | 5 min |

These are for multi-process mode; a single-process cache writes about a quarter
of the directory bytes.

**The first start on a very large new file on a slow Windows disk can need an
explicit limit.** The whole file is written then: at 100 MB/s, 100 GiB take 18
minutes, and processes that start together with the first one give up after 5.
Set a limit above the time your disk needs, or let one process start first and
the others when it is running. The same holds for any disk that needs longer
than the automatic limit.

Lower it when a start must not take long, for example under a service manager
with its own time limit. After a `Timeout` it is worth starting again: by then
the other process may be done.

The guarantee is bounded: holds longer than
`CacheConfig::lease_wrap_ceiling` (default 60s) are not protected — a
continuously deferred wrap or mandatory frontier advance is eventually forced
(observable via the `wraps_forced_past_lease` counter).  Long holders must call
`ReadHandle::renew_lease()` at a cadence of at most 3/4 of the lease
duration and keep the total hold below the ceiling, or copy the bytes.

Scope note: the lease guards circular-buffer *wraps* over content regions.
In-place metadata updates on a live document's *header* fields (hit-count
updates, alternate-chain next-offset edits) are not lease-gated; the
content CRC does not cover those header bytes, and the borrowed content
span itself is unaffected.

## Error Handling

```cpp
// Multi-process specific errors
switch (result.error()) {
    case CacheError::NotOwned:
        // Write rejected: stripe owned by another process
        break;
    case CacheError::InvalidConfiguration:
        // Invalid multi-process configuration at start()
        // (or: opened without a size or with attach_only, and the volume's
        // modes or layout are not this cache's)
        break;
    default:
        // Standard cache errors
        break;
}
```

## Performance Considerations

### Advantages
- Lock-free reads from non-owned stripes
- Shared cache increases effective cache size
- Memory-mapped I/O enables efficient cross-process reads
- Directory shared via mmap (no IPC needed for lookups)

### Trade-offs
- Checksum validation adds CPU overhead on reads
- Torn read retries add latency in rare cases
- Mmap'd directory has slight overhead vs in-memory
- Write forwarding may be needed in some architectures

## On-Disk Format Versions

The current on-disk format major version is **v10**
(`VolumeHeader::kFormatVersionMajor` and `Document::kVersionMajor`, kept in
lockstep). Version history:

| Version | Change |
|---------|--------|
| v3 | mmap-backed directory (multi-process support) |
| v4 | `stripe_size = 0` auto-derives the stripe count from the volume size |
| v5 | finer auto-stripe granularity (32 MB) + persisted, authoritative `stripe_count` in the header |
| v6 | `hit_count` / `next_alternate_offset` / `last_access` laid out naturally aligned, so the in-place header RMW sites can store them atomically |
| v7 | alternate chains are depth-bounded at write time; the bump leaves pre-bound (over-deep, possibly cyclic) chains behind rather than repairing them |
| v8 | the document checksum is CRC-32C (Castagnoli) instead of CRC-32/ISO-HDLC, so it has hardware instructions on x86-64 as well as ARMv8; pre-v8 checksums were computed over a different polynomial and the bump leaves those rings behind |
| v9 | the document checksum also covers the fixed document header (every field that never changes after the write); no byte of the layout moved, but every pre-v9 checksum covers less and would fail verification, so the bump leaves those rings behind. The document's `sync_serial` became `fill_serial` and the directory entry's unused `next` word its 16-bit twin, and `next_alternate_offset` carries the successor's serial in bits 48-63 above its 40-bit offset: all carry the serial of the write that filled the document, and a read uses a document only when the serial of the entry or link it was reached through agrees |
| v10 | each stripe's directory is sized from the stripe (target mean entry 512 bytes on the small-object tier, 4 KiB on default volumes, at least 16,384 buckets) instead of a fixed 16,384 buckets; the count is authoritative in `VolumeHeader::directory_buckets`, and the mmap directory (version 3) carries cross-process eviction counters. A layout change: a stripe's data area can start at another offset |

### Automatic Migration

Migration is automatic. The format version is part of the cache file's name,
so the first start after an upgrade creates a new file next to the old one and
the cache starts empty — entries are cache data, so the cost is a one-time miss
spike while the cache re-populates. Processes of the old version keep serving
from the old file until they exit.

The old file stays on disk until it is removed. With
`CacheConfig::reclaim_policy = ReclaimPolicy::kSuperseded` a later `start()`
removes it once no process has it open; see "Removing Old Cache Files" in
[api-reference.md](api-reference.md) for when not to turn that on.

A file that carries the current name but another major version in its header is
reset (reinitialized) with the current format by an open with a size. With
`auto_reset_on_incompatible = false`, the open fails with
`IncompatibleVersion` instead.

### Recommended Migration Strategy

For production deployments:

1. **Deploy during low-traffic period**: Cache will need to warm up
2. **Consider gradual rollout**: Deploy to subset of processes first
3. **Monitor cache hit rates**: Expect temporary dip during migration

### No Manual Migration Required

The cache handles format differences automatically. You only need to:

1. Update your application to use the new multi-process configuration
2. Deploy the new version
3. Accept temporary cache miss spike during warmup

## Testing

Run the multi-process and mmap directory tests:

```bash
./build/cyclone-tests "[multiprocess]"
./build/cyclone-tests "[mmap_directory]"
```

Test categories:
- `[multiprocess][config]` - Configuration validation
- `[multiprocess][stripe]` - Stripe ownership
- `[multiprocess][write]` - Write rejection
- `[multiprocess][read]` - Cross-process reads
- `[multiprocess][compat]` - Backward compatibility
- `[mmap_directory]` - MmapDirectory unit tests
- `[mmap_directory][integration]` - Cache integration tests
- `[mmap_directory][security]` - Security tests for overflow/validation
