# Fuzzing the read gauntlet

Coverage-guided [libFuzzer](https://llvm.org/docs/LibFuzzer.html) harnesses for
the paths that consume untrusted bytes: on-disk volume/directory
deserialization, document/alternate parsing, and the public C API. The
invariant every target enforces is the same — **adversarial bytes must produce
a clean miss / `Corrupted` / error, never a successful serve of garbage, a
crash, or undefined behaviour.**

## Targets

| Target | Consumes | What it exercises |
|--------|----------|-------------------|
| `fuzz_document_parse` | raw document bytes | `Document::deserialize`, `DocumentReader::{header,content,payload}`, checksum verify, and the 10-byte `DirEntry` accessors over arbitrary bit patterns. Asserts every returned span stays inside the input. |
| `fuzz_volume_open` | a whole volume file | overlays the fuzz bytes on the front of a real mmap-mode volume, then `Volume::open()` + reads — `VolumeHeader` parse, `MmapDirectory::open` (magic/version/`num_buckets` overflow guard), and `map_document()` on the read path. |
| `fuzz_c_api` | key + value byte streams | two persistent caches, one with a small tier, driven through `cyclone_cache_{write,read,read_data,exists,delete,stats}` and the `_tier` variants — the whole write→read stack under the sanitizers, including `CacheKey` construction and document round-trips. A shadow (tier, key)→last-written-value map asserts every read HIT serves exactly the last committed bytes (evictions may turn a hit into a miss, never into a wrong hit). |
| `fuzz_c_api_async` | an op sequence | the asynchronous C API (`read_async`, the miss handler, the done callback, drain and destroy) under input-chosen interleavings of parked fetches, reads, writes and drains. Asserts that every accepted `read_async` calls its callback exactly once, a rejected one never does, and a successful callback exposes addressable bytes. |
| `fuzz_http_metadata` | a metadata blob | the HTTP plugin's `HttpCacheAlt::deserialize` plus its accessors and freshness calculations. Asserts that a blob that decodes re-serializes canonically: `serialize(deserialize(x))` decodes again to the same bytes. |
| `fuzz_http_alternate` | two metadata blobs + request headers | the HTTP plugin's `select_variant` (Vary matching, `Accept` / `Accept-Encoding` / `Accept-Language` negotiation, quality-value parsing) and `check_freshness`. Asserts that a returned variant index is inside the collection. |

The two HTTP targets are built only when `CYCLONE_BUILD_HTTP_PLUGIN` is on
(the default).

## Build & run (local)

Requires Clang (for `-fsanitize=fuzzer`). On Linux the sanitizer runtime works
out of the box; the CI lane uses `clang++-20`.

```bash
cmake -B build-fuzz -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_COMPILER=clang++-20 \
  -DCYCLONE_USE_BUNDLED_SHA256=ON \
  -DCYCLONE_BUILD_FUZZERS=ON \
  -DCYCLONE_BUILD_TESTS=OFF -DCYCLONE_BUILD_EXAMPLES=OFF -DCYCLONE_BUILD_BENCHMARKS=OFF
cmake --build build-fuzz -j"$(nproc)"

# seed the run from the checked-in corpus (copied so libFuzzer can extend it)
mkdir -p run && cp fuzz/corpus/fuzz_document_parse/* run/
ASAN_OPTIONS=abort_on_error=1 \
LSAN_OPTIONS=suppressions=tools/lsan_suppressions.txt \
  ./build-fuzz/fuzz/fuzz_document_parse -max_total_time=60 run
```

Reproduce a crasher: `./build-fuzz/fuzz/<target> <crash-file>`.

> **macOS note:** the llvm@21 ASan runtime deadlocks at process init on current
> macOS builds. Run the fuzzers on Linux (the CI target). The pure targets can
> still be built on macOS without `,address` for quick iteration.

## Seed corpus

`make_corpus` builds real, well-formed inputs (a valid volume with a few
entries + an alternate chain, documents built with `DocumentBuilder`, and
encoded C-API op sequences) so the fuzzer starts from valid structures. Seeds
are checked into `fuzz/corpus/<target>/` and kept to a few KB each.

The volume seed (and the in-memory template `fuzz_volume_open` overlays every
input onto) is normalized to a pure function of the build inputs — the two
wall-clock fields a fresh volume carries (`VolumeHeader::creation_time` and
each document's `last_access`) are zeroed by `volume_template.hpp`. That is
what makes `make_corpus` byte-for-byte idempotent and lets a crash artifact
honor libFuzzer's repro contract (`./fuzz_volume_open <crashfile>` rebuilds
the exact template the crashing run saw).

```bash
./build-fuzz/fuzz/make_corpus fuzz/corpus   # idempotent; refreshes the seeds
```

## Sanitizers

The whole library is instrumented with
`-fsanitize=fuzzer-no-link,address,undefined` (with the `vptr` carve-out,
mirroring the ASan CI job) — ASan covers heap-buffer-overflow /
use-after-free, UBSan covers signed overflow and misaligned access on
corrupted offsets. **LSan stays enabled**: `fuzz_c_api` tears its persistent
caches down via `atexit`, and runs pass
`LSAN_OPTIONS=suppressions=tools/lsan_suppressions.txt` so that any accepted
leak lives in that one file (it is currently empty: every Cache-owned thread
is joined at teardown).

## CI

The fuzzers run on a schedule, not on pull requests. The `fuzz` job in
[`.github/workflows/nightly-sanitizers.yml`](../.github/workflows/nightly-sanitizers.yml)
runs once a day on the default branch (cron `0 3 * * *`; GitHub can start
scheduled runs hours late) and on manual dispatch, with one matrix entry per
target (all six). Each entry:

- builds the target with clang-20 under ASan + UBSan;
- starts from the checked-in seed corpus in `fuzz/corpus/<target>/` plus the
  corpus of the last green run, kept in the GitHub Actions cache;
- fuzzes for 120 seconds (`-max_total_time=120`, `-timeout=25`,
  `-rss_limit_mb=4096`; `fuzz_c_api_async` also uses `-max_len=64`);
- fails on a crash, a sanitizer report, a slow unit or an out-of-memory, and
  then uploads the crasher and the grown corpus as a build artifact;
- when green, minimizes the grown corpus (`-merge=1`) and saves it for the next
  night. GitHub drops a cache entry that is not used for a week; the next run
  then starts from the seeds again.

The per-pull-request workflow (`ci.yml`) does not build or run the fuzzers.

The randomized concurrency stress tests in
`tests/integration/test_stress_nightly.cpp` are hidden by tag, so a normal test
run skips them. The ASan + UBSan and TSan jobs of the same nightly workflow run
them for a bounded time; run them by hand with `./cyclone-tests "[nightly]"`.
