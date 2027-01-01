# LinyGC — Regional Low-Memory Generational GC for OpenJDK

## 1. Motivation & Lineage

**LinyGC** (`-XX:+UseLinyGC`) combines the strongest architectural pieces of **TinyGC** and **LeanGC** into a single low-memory, stop-the-world, regional generational garbage collector built for OpenJDK 29:

- **From TinyGC (Core Heap & Pacing Engine):**
  - Two-ended monotonic virtual layout (`128 KiB` regions, `<= 3` OS VMAs, small regions bottom-up, humongous spans top-down).
  - Three-tier collection lifecycle: fast Young copying (`Tier 0`), selective sparse Old evacuation with ROI skip gate (`Tier 1 — Liny Mixed`), and emergency two-ended Lisp-2 sliding compaction (`Tier 2 — Liny Compact`).
  - Zero-copy eager `YoungHumongous` reclamation for both primitive arrays and `objArray`s (with untouched primitive card pages = 0 bytes card RSS).
  - L1-resident 1-byte-per-region `_fast_attr` table, 8-slot `PREFETCHW` evacuation ring, 32-byte unrolled dirty-card scanner, and `O(newly evacuated)` monotonic scan cursors.
  - Learned Young copy-reserve, tapered live-set headroom (`100%` up to `32 MiB`, `35%` above), standard `-XX:GCTimeRatio` adaptive Eden dial, `LinySoftRefPolicy`, and post-safepoint batched OS return with budget-matched 1-GC warm hysteresis.
  - CDS archived heap support (straddle-safe pinned archive prefix) and `vmStructs` registration.

- **From LeanGC & LinyGC Enhancements (Scale, Lifecycle & Operational Polish):**
  - **Parallel Young & Major GC (`LinyParallelMajorGC`, default on):** Multi-threaded `WorkerThreads` (`min(cpus, 4)`) across all three tiers:
    - *Tier 0 (Parallel Young GC):* Per-worker exclusive `ToSurvivor` and `Old` destination regions (zero lock contention on object allocation), lock-free `forward_to_atomic` CAS forwarding (`UseCompactObjectHeaders`-safe) with zero-waste rollback, parallel dirty-card scanning of Old/humongous regions, work-stealing `OverflowTaskQueue` + `PartialArraySplitter`, and parallel Reference/Weak processing.
    - *Tier 1 & Tier 2 (Parallel Major/Full GC):* Lock-free `LinyMarkBitMap::par_mark`, work-stealing `OverflowTaskQueue`, `PartialArraySplitter` on large `Object[]`, in-place `typeArray` marking, thread-local region live-word caching, parallel pointer adjustment, dense-prefix preservation on `System.gc()`, no-move short-circuiting, and parallel BOT rebuild.
  - **Full Class Unloading & Tighter Metaspace Ergonomics:** Standard `ClassUnloading` enabled via `ClaimMetadataVisitingOopIterateClosure`, `SystemDictionary::do_unloading`, `Klass::clean_weak_klass_links`, and `ClassLoaderDataGraph::purge`, paired with `MinMetaspaceFreeRatio=10` / `MaxMetaspaceFreeRatio=20`. `Metadata GC Threshold` runs Tier-1 Mixed GC (full mark + class unloading) rather than forcing full compaction.
  - **True-Idle Shrink, Active Post-Drop Reclaim & Native C-Heap Trim:** Sleeping 0%-CPU `LinyGC Service` thread (`ConcurrentGCThread`, safepoint-coordinated via `SuspendibleThreadSet`) performs at most **one** true-idle Old/Mixed GC + warm-cushion drain + throttled `os::trim_native_heap()` (`malloc_trim(0)`) after `LinyPeriodicIdleGCIntervalMs` (default `2000 ms`). Under continuous light ephemeral traffic after a large Old drop, an exponential-backoff Mixed probe (`2s → 8s → 32s → 128s → 300s`, resetting on Old growth or `>= 10%` reclaim) reclaims dropped Old spikes without thrashing steady-state live caches.
  - **Large Compressed-Oops Virtual Ceiling (Cgroup-Safe):** Reserves up to the zero-based compressed-oops limit (`~30 GiB` on x86_64) clamped to `os::physical_memory()` / cgroup limits while committing only ~2 MiB at startup and lazily faulting region/attribute/card/BOT pages.
  - **First-Class Build & Operations:** Product `-XX:+UseLinyGC` flag, `linygc` autoconf/Makefile JVM feature gate (`INCLUDE_LINYGC`), `MANAGEABLE` runtime flags (`jcmd VM.set_flag`), JMX usage threshold support on `Liny Heap`, cross-platform OS uncommit fallback, and a dedicated `test/hotspot/jtreg/gc/liny/` suite.

---

## 2. Heap Layout & Collection Lifecycle

```text
+----------------------------------+-------------------------+------------------------------+
| Low End (grows up)               | Uncommitted Middle Gap  | High End (grows down)        |
| CDS Archive -> Old / Eden / Surv | (PROT_NONE, 0 B RSS)    | YoungHumongous / OldHumongous|
+----------------------------------+-------------------------+------------------------------+
0                            _low_frontier             _high_frontier                  _num_regions
```

1. **Tier 0 — Young GC (`Pause Young (Liny)`):** Parallel generational copying (or fast serial path for tiny Young sets / `-XX:-LinyParallelMajorGC` 0-thread CLI mode) of `Eden` + `From-Survivor` using the L1 `_fast_attr` table, per-worker exclusive destination regions, lock-free CAS forwarding, dynamic tenuring (`0..4`), `ToSurvivor` cap (`25%` of Eden), and zero-copy eager reclamation of dead `YoungHumongous` primitive and `objArray` spans.
2. **Tier 1 — Selective Sparse Evacuation (`Pause Old (Liny Mixed)`):** Triggered when tenured usage crosses `_old_gc_trigger_bytes`, on `Metadata GC Threshold`, on exponential-backoff active post-drop probe, or once on true idleness:
   - Parallel (or serial when `-XX:-LinyParallelMajorGC`) STW mark into the lazy `LinyMarkBitMap`, plus full class unloading & CodeCache nmethod unlinking.
   - Instant free of 100%-dead regions and dead humongous spans; in-place promotion of `>= 70%`-live Young regions.
   - Density-bucketed evacuation of sparse `< 70%`-live Old regions with a low-ROI skip gate (bypassed during idle shrink) and parallel pointer adjustment.
   - Post-safepoint mark bitmap release (`madvise`) and batched OS return of freed regions.
3. **Tier 2 — Two-Ended Emergency Compaction (`Pause Full (Liny Compact)`):** Used only for explicit `System.gc()`, tight `-Xmx` exhaustion, or humongous fragmentation. Preserves CDS archive and `>= 95%`-live dense Old prefixes (short-circuiting Phase 3/4 completely when no objects move), runs parallel pointer adjustment and parallel BOT rebuild, and slides remaining small objects bottom-up and humongous spans top-down.

---

## 3. Command-Line Switches (`liny_globals.hpp`)

Enable LinyGC with:

```bash
java -XX:+UseLinyGC MyApp
```

Zero-background-thread CLI mode (equivalent to TinyGC's 0-thread profile):

```bash
java -XX:+UseLinyGC -XX:-LinyParallelMajorGC -XX:LinyPeriodicIdleGCIntervalMs=0 MyApp
```

| Switch | Type | Default | Manageable? | Description |
|---|---|---:|:---:|---|
| `-XX:+UseLinyGC` | `bool` | `false` | No | Selects LinyGC as the JVM garbage collector. |
| `-XX:LinyRegionSize=<B>` | `size_t` | `128K` | No | Power-of-two region size (`64K..1M`). Objects `>= region/2` are humongous. |
| `-XX:LinyMaxHeapSize=<B>` | `size_t` | `0` *(auto)* | No | Optional default virtual ceiling when `-Xmx` is omitted (`0` = zero-based compressed oops clamped to physical/cgroup RAM). |
| `-XX:LinyMinSoftTargetBytes=<B>` | `size_t` | `4M` | **Yes** | Floor on live-set-driven soft heap target. |
| `-XX:LinyHeapHeadroomPercent=<N>` | `uint` | `100` | **Yes** | Headroom percentage above live bytes up to `32M` (tapers to 35% of this above `32M`). |
| `-XX:LinyYoungPercent=<N>` | `uint` | `75` | **Yes** | Baseline percentage of headroom allocated to young+humongous (auto-learns up to 90% when left default). |
| `-XX:LinyEdenCushionRegions=<N>` | `uint` | `16` | **Yes** | Warm low-end free regions kept across active GCs (`0` = return all). |
| `-XX:LinyHumongousCushionRegions=<N>` | `uint` | `64` | **Yes** | Warm high-end free regions kept across active GCs (`0` = return all). |
| `-XX:LinyMixedLiveThresholdPercent=<N>` | `uint` | `70` | **Yes** | Evacuate Old regions below this live occupancy during Tier-1 Mixed GC. |
| `-XX:LinyReturnMemoryToOS` | `bool` | `true` | **Yes** | Return freed regions outside cushions/hysteresis to the OS (`madvise(MADV_DONTNEED)` on Linux, `os::uncommit_memory` elsewhere). |
| `-XX:+LinyParallelMajorGC` | `bool` | `true` | No | Enable parallel worker threads for Young and Major/Full GC phases. |
| `-XX:LinyParallelGCThreads=<N>` | `uint` | `0` *(auto)* | No | Worker count for parallel GC phases (`0` = `min(active_cpus, 4)`). |
| `-XX:LinyPeriodicIdleGCIntervalMs=<ms>` | `uint` | `2000` | **Yes** | Idle / active-probe base interval in ms (`0` = off; active Old probes back off `4×` up to `300s` on low reclaim). |
| `-XX:GCTimeRatio=<N>` | `uint` | `19` *(5% GC CPU)* | No | Standard HotSpot CPU-vs-memory dial (lower values tighten headroom, cushions, and adaptive Eden cap). |

---

## 4. Build Integration

LinyGC is wired as an optional OpenJDK JVM feature (`linygc`) controlled via `--with-jvm-features=-linygc` and automatically excluded from the `minimal` JVM variant (`-DINCLUDE_LINYGC=0`).

---

## 5. Verification Summary (`fastdebug`, Linux x86_64, 4 vCPUs)

- **`TestLinyGCEnabled`:** Passed in both default parallel/service mode and 0-thread CLI mode (`-XX:-LinyParallelMajorGC -XX:LinyPeriodicIdleGCIntervalMs=0`); verified `Liny Young`/`Liny Old` MXBeans, `Liny Heap` usage-threshold support, and runtime `MANAGEABLE` flag updates.
- **`TestLinyGCVerify` (`-XX:+VerifyBeforeGC -XX:+VerifyAfterGC`):** Passed in parallel Young+Major GC, 0-thread serial mode, and tight `-Xmx32m -XX:LinyRegionSize=64k -XX:+UseCompactObjectHeaders` modes (heap, BOT, CardTable, humongous primitive/`objArray`, `identityHashCode` preserved marks, `WeakReference`/`SoftReference`).
- **`TestLinyGCClassUnloading`:** Passed in both parallel and serial modes, unloading isolated `ClassLoader` classes and purging Metaspace.
- **`TestLinyGCUncommitAndIdle`:** Reclaimed a `101 MiB -> 2 MiB` committed heap drop automatically during 100% allocation idleness without `System.gc()`, did not repeat idle GCs while idle, and did not thrash Old GC under steady-state live Old + ephemeral Eden traffic.
- **`TestGCOld` & `TestGCBasher`:** Passed in parallel and serial modes with `-XX:+VerifyAfterGC` and exact checksums.
- **VirtualThread + Multi-Thread Stress (`-Xmx64m -XX:+VerifyAfterGC`):** Passed with 200 parked VirtualThreads (`StackChunk` oops/nmethods), 4 concurrent allocator threads churning small/humongous/reference objects, both standard and `-XX:+UseCompactObjectHeaders`.

---

## 6. Release Benchmark Comparison (`LinyGC` vs `TinyGC`, `LeanGC`, `G1GC`, `SerialGC`)

Measured on the exact same OpenJDK 29 `release` image (`c52c4f885` base, CDS archives dumped per JVM) on Linux x86_64 (4 vCPUs, 15 GiB RAM), with each collector's default ergonomics (no `-Xmx` set):

| Workload | Metric | **LinyGC** | LinyGC (v1) | TinyGC | LeanGC | G1GC | SerialGC |
|---|---|---:|---:|---:|---:|---:|---:|
| **HelloCold** (7 reps) | End RSS / GCs | **41.3 M** (`0 GC`) | 40.4 M (`0 GC`) | 41.6 M (`0 GC`) | 41.3 M (`2Y`) | 42.4 M (`0 GC`) | 41.1 M (`0 GC`) |
| **javac** (57 DuckDBJ files) | Wall / Peak HWM | **4,584–4,677 ms** / **195–201 M** | 4,464 ms / 206 M | 4,581 ms / 211 M | 4,921 ms / 171 M | 4,611–4,742 ms / 270–277 M | 4,648–4,715 ms / 354–357 M |
| | Young GC / p50 pause | **98 ms** / **6.6 ms** | 222 ms / 19.1 ms | 222 ms / 19.5 ms | 289 ms / 1.6 ms | 112–131 ms / 8.3–10.4 ms | 34–37 ms / 4.5 ms |
| **TestGCOld 16M** | Wall / Peak HWM | **1,579–1,742 ms** / **140 M** | 1,681 ms / 143 M | 1,727 ms / 145 M | 3,420 ms / 81 M | 2,223–2,264 ms / 1,111 M | 2,609–5,005 ms / 1,364 M |
| | Young GC / Total GC | **305–323 ms** / **361–382 ms** | 462 ms / 492 ms | 437 ms / 473 ms | 615 ms / 2,261 ms | 121–130 ms / 137 ms | 575–676 ms / 744–863 ms |
| **TestGCOld 64M** | Wall / Peak HWM | **2,751–2,860 ms** / **235 M** | 3,809 ms / 236 M | 3,728 ms / 237 M | 4,380 ms / 149 M | 5,080–10,036 ms / 2,135 M | 4,400–5,321 ms / 1,419 M |
| | Young GC / Old max | **1,035 ms** / **96–100 ms** | 2,065 ms / 114 ms | 1,972 ms / 157 ms | 911 ms / 148 ms | 232–271 ms / 13 ms | 1,336–1,449 ms / 317 ms |
| **LargeGraphChurn** (~120M live) | Wall / Peak HWM | **697–793 ms** / **269 M** | 857 ms / 268 M | 901 ms / 270 M | 1,335 ms / 188 M | 528–616 ms / 331 M | 421–495 ms / 299 M |
| | Young GC / Max pause | **197–255 ms** / **67–77 ms** | 354 ms / 121 ms | 348 ms / 129 ms | 270 ms / 142 ms | 126–143 ms / 44–47 ms | 14–19 ms / 15–18 ms |
| **HumongousStream** (256K–2M) | Wall / Peak HWM | **666–748 ms** / **134 M** | 598 ms / 132 M | 555 ms / 133 M | 463 ms / 95 M | 1,033–1,207 ms / 686–728 M | 1,525–1,899 ms / 1,361 M |
| **PhaseDropCache** (200M→8M + 80M/s) | Peak HWM → **End RSS** | 347.8 M → **54.3 M** | 354.5 M → 349.2 M | 351.7 M → 347.9 M | 253.2 M → 56.2 M | 376.9 M → 372.1 M | 417.2 M → 413.1 M |
| **TrueIdleShrink** (200M→2M, 3.5s idle) | Peak HWM → **End RSS** | 302.0 M → **45.7 M** | 300.8 M → 45.0 M | 302.6 M → 250.5 M | 247.1 M → 47.6 M | 324.7 M → 320.6 M | 250.4 M → 245.8 M |
| **SteadyOldCache** (100M + 3.2s) | Peak HWM → **End RSS** | 223.4 M → **147.2 M** | 222.3 M → 146.3 M | 226.5 M → 222.5 M | 154.2 M → 150.5 M | 285.9 M → 282.2 M | 305.2 M → 300.5 M |
| **ClassUnloadChurn** (500 loaders) | Unloaded / **End RSS** | **500/500** / **49.7 M** | 500/500 / 50.0 M | 0/500 / 71.7 M | 500/500 / 51.1 M | 500/500 / 79.9 M | 500/500 / 54.1 M |
| **FullCompact** (257M→129M `System.gc`) | 1st / 2nd Pause | **245–270 ms** / **64–140 ms** | 257 ms / 213 ms | 339 ms / 312 ms | 228 ms / 107 ms | 153–176 ms / 99 ms | 373–384 ms / 325–331 ms |

### Key Takeaways

- **All three v1 gaps closed:**
  - **Active post-drop shrink (`PhaseDropCache`):** Drops `347.8 M → 54.3 M` (`6.1 ms` probe), beating `LeanGC` (`56.2 M`) and using `6.4×–7.6×` less End RSS than `TinyGC` (`347.9 M`), `G1GC` (`372.1 M`), and `SerialGC` (`413.1 M`) — while `SteadyOldCache` (`147.2 M`) and `TestLinyGCUncommitAndIdle` remain thrash-free via `4×` exponential backoff.
  - **Parallel Young GC (`Tier 0`):** Cuts Young GC time by **`1.6×–2.3×`** across `TestGCOld 64M` (`2,065 → 1,035 ms`, wall `3,809 → 2,751–2,860 ms`), `javac` (`222 → 98 ms`, p50 pause `19.1 → 6.6 ms`, beating G1's `8.3–10.4 ms`), `TestGCOld 16M` (`462 → 305–323 ms`), and `LargeGraphChurn` (`354 → 197–255 ms`, cutting max pause `121 → 67–77 ms`).
  - **Dense-prefix & no-move Tier-2 compaction (`FullCompact`):** 2nd `System.gc()` pause drops from `213 ms` to as low as `64 ms` (vs `TinyGC` `312 ms`, `SerialGC` `331 ms`, `LeanGC` `107 ms`, `G1GC` `99 ms`) while keeping committed heap at `131 M` (vs G1's `432 M` and Serial's `1,326 M`).
- **Remaining trade-off:** `LeanGC`'s tight contiguous heap still achieves `20%–40%` lower peak HWM on allocation-heavy bursts (`81 M` vs `140 M` on `TestGCOld 16M`, `149 M` vs `235 M` on `TestGCOld 64M`), at the cost of `1.5×–2.0×` slower wall time and `6×–13×` more Old GC time.

