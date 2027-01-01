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

- **From LeanGC (Scale, Lifecycle & Operational Polish):**
  - **Parallel Major GC (`LinyParallelMajorGC`, default on):** Multi-threaded `WorkerThreads` (`min(cpus, 4)`) for Major/Full GC Phase 1 marking (lock-free `LinyMarkBitMap::par_mark`, work-stealing `OverflowTaskQueue`, `PartialArraySplitter` on large `Object[]`, in-place `typeArray` marking, thread-local region live-word caching) and parallel region-level pointer adjustment in both Tier 1 and Tier 2.
  - **Full Class Unloading & Tighter Metaspace Ergonomics:** Standard `ClassUnloading` enabled via `ClaimMetadataVisitingOopIterateClosure`, `SystemDictionary::do_unloading`, `Klass::clean_weak_klass_links`, and `ClassLoaderDataGraph::purge`, paired with `MinMetaspaceFreeRatio=10` / `MaxMetaspaceFreeRatio=20`. `Metadata GC Threshold` runs Tier-1 Mixed GC (full mark + class unloading) rather than forcing full compaction.
  - **True-Idle Shrink, Dead-Spike Reclaim & Native C-Heap Trim:** Sleeping 0%-CPU `LinyGC Service` thread (`ConcurrentGCThread`, safepoint-coordinated via `SuspendibleThreadSet`) performs at most **one** idle Old/Mixed GC + warm-cushion drain + throttled `os::trim_native_heap()` (`malloc_trim(0)`) after `LinyPeriodicIdleGCIntervalMs` (default `2000 ms`). Periodic dead-spike reclaim under light ephemeral traffic is strictly gated on actual Old growth above `_last_old_live_bytes` so steady-state live Old caches never thrash.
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

1. **Tier 0 — Young GC (`Pause Young (Liny)`):** Single-threaded generational copying of `Eden` + `From-Survivor` using the L1 `_fast_attr` table, 8-slot `PREFETCHW` evacuation ring, dynamic tenuring (`0..4`), `ToSurvivor` cap (`25%` of Eden), and zero-copy eager reclamation of dead `YoungHumongous` primitive and `objArray` spans.
2. **Tier 1 — Selective Sparse Evacuation (`Pause Old (Liny Mixed)`):** Triggered when tenured usage crosses `_old_gc_trigger_bytes`, on `Metadata GC Threshold`, on post-spike promotion stall, or once on true idleness:
   - Parallel (or serial when `-XX:-LinyParallelMajorGC`) STW mark into the lazy `LinyMarkBitMap`, plus full class unloading & CodeCache nmethod unlinking.
   - Instant free of 100%-dead regions and dead humongous spans; in-place promotion of `>= 70%`-live Young regions.
   - Density-bucketed evacuation of sparse `< 70%`-live Old regions with a low-ROI skip gate (bypassed during idle shrink) and parallel pointer adjustment.
   - Post-safepoint mark bitmap release (`madvise`) and batched OS return of freed regions.
3. **Tier 2 — Two-Ended Emergency Compaction (`Pause Full (Liny Compact)`):** Used only for explicit `System.gc()`, tight `-Xmx` exhaustion, or humongous fragmentation. Preserves CDS archive and `>= 95%`-live dense Old prefixes, runs parallel pointer adjustment, and slides remaining small objects bottom-up and humongous spans top-down.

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
| `-XX:+LinyParallelMajorGC` | `bool` | `true` | No | Enable parallel worker threads for Major/Full GC marking and pointer adjustment. |
| `-XX:LinyParallelGCThreads=<N>` | `uint` | `0` *(auto)* | No | Worker count for `LinyParallelMajorGC` (`0` = `min(active_cpus, 4)`). |
| `-XX:LinyPeriodicIdleGCIntervalMs=<ms>` | `uint` | `2000` | **Yes** | Idle interval in ms before one automatic idle shrink + cushion drain + `malloc_trim` (`0` = off). |
| `-XX:GCTimeRatio=<N>` | `uint` | `19` *(5% GC CPU)* | No | Standard HotSpot CPU-vs-memory dial (lower values tighten headroom, cushions, and adaptive Eden cap). |

---

## 4. Build Integration

LinyGC is wired as an optional OpenJDK JVM feature (`linygc`) controlled via `--with-jvm-features=-linygc` and automatically excluded from the `minimal` JVM variant (`-DINCLUDE_LINYGC=0`).

---

## 5. Verification Summary (`fastdebug`, Linux x86_64, 4 vCPUs)

- **`TestLinyGCEnabled`:** Passed in both default parallel/service mode and 0-thread CLI mode (`-XX:-LinyParallelMajorGC -XX:LinyPeriodicIdleGCIntervalMs=0`); verified `Liny Young`/`Liny Old` MXBeans, `Liny Heap` usage-threshold support, and runtime `MANAGEABLE` flag updates.
- **`TestLinyGCVerify` (`-XX:+VerifyBeforeGC -XX:+VerifyAfterGC`):** Passed in parallel Major GC, serial Major GC, and tight `-Xmx32m -XX:LinyRegionSize=64k -XX:+UseCompactObjectHeaders` modes (heap, BOT, CardTable, humongous primitive/`objArray`, `identityHashCode` preserved marks, `WeakReference`/`SoftReference`).
- **`TestLinyGCClassUnloading`:** Passed in both parallel and serial Major GC modes, unloading isolated `ClassLoader` classes and purging Metaspace.
- **`TestLinyGCUncommitAndIdle`:** Reclaimed a `101 MiB -> 2 MiB` committed heap drop in `19.7 ms` automatically during 100% allocation idleness without `System.gc()`, did not repeat idle GCs while idle, and did not thrash Old GC under steady-state live Old + ephemeral Eden traffic.
- **`TestGCOld` & `TestGCBasher`:** Passed in parallel and serial Major GC modes with exact checksums; parallel 4-worker Major GC reduced `Pause Old (Liny Mixed)` pauses by `2.0×–4.6×` (`176 ms -> 87 ms` on `TestGCOld`, `1,151 ms -> 250 ms` on `TestGCBasher` on `fastdebug`).
- **VirtualThread + Multi-Thread Stress (`-Xmx64m -XX:+VerifyAfterGC`):** Passed with 200 parked VirtualThreads (`StackChunk` oops/nmethods), 4 concurrent allocator threads churning small/humongous/reference objects, both standard and `-XX:+UseCompactObjectHeaders`.

---

## 6. Release Benchmark Comparison (`LinyGC` vs `TinyGC`, `LeanGC`, `G1GC`, `SerialGC`)

Measured on the exact same OpenJDK 29 `release` image (`c52c4f885` base, CDS archives dumped per JVM) on Linux x86_64 (4 vCPUs, 15 GiB RAM), interleaved across all five collectors with each collector's default ergonomics (no `-Xmx` set):

| Workload | Metric | **LinyGC** | TinyGC | LeanGC | G1GC | SerialGC |
|---|---|---:|---:|---:|---:|---:|
| **HelloCold** (7 reps) | Wall / End RSS | **122.0 ms** / **40.4 M** (0 GC) | 122.2 ms / 41.6 M (0 GC) | 128.1 ms / 41.3 M (2Y) | 131.0 ms / 41.7 M (0 GC) | 124.2 ms / 39.6 M (0 GC) |
| **javac** (57 DuckDBJ files) | Wall / Peak HWM | **4,464 ms** / **206.4 M** | 4,581 ms / 210.5 M | 4,921 ms / 171.3 M | 4,400 ms / 273.4 M | 4,239 ms / 351.3 M |
| | Old GC max / Total GC | **22.3 ms** / 245 ms | 35.7 ms / 257 ms | 50.6 ms / 456 ms | 0 ms / 127 ms | 19.9 ms / 53 ms |
| **TestGCOld 16M** | Wall / Peak HWM | **1,681 ms** / **142.9 M** | 1,727 ms / 145.0 M | 3,420 ms / 81.2 M | 2,264 ms / 1,112.0 M | 2,609 ms / 1,363.5 M |
| | Old GC max / Total GC | **19.9 ms** / 492 ms (97Y/2O) | 26.1 ms / 473 ms (96Y/2O) | 51.8 ms / 2,261 ms (712Y/41O) | 4.2 ms / 131 ms (19Y/4O) | 83.4 ms / 744 ms (289Y/3O) |
| **TestGCOld 64M** | Wall / Peak HWM | **3,809 ms** / **235.8 M** | 3,728 ms / 237.2 M | 4,380 ms / 148.7 M | 5,080 ms / 2,132.2 M | 4,400 ms / 1,419.5 M |
| | Old GC max / Old total | **114.0 ms** / **186 ms** (4O) | 157.4 ms / 256 ms (4O) | 148.2 ms / 2,416 ms (23O) | 13.0 ms / 25 ms (4O) | 317.0 ms / 816 ms (4O) |
| **LargeGraphChurn** (~120M live) | Wall / Peak HWM | **857 ms** / **267.6 M** | 901 ms / 269.6 M | 1,335 ms / 188.0 M | 528 ms / 331.6 M | 421 ms / 299.2 M |
| | Old GC max / Old total | **88.0 ms** / **148 ms** (4O) | 129.2 ms / 198 ms (4O) | 141.8 ms / 806 ms (10O) | 27.9 ms / 53 ms (5O) | 15.3 ms / 15 ms (1O) |
| **HumongousStream** (256K–2M) | Wall / Peak HWM | **598 ms** / **131.9 M** | 555 ms / 132.7 M | 463 ms / 95.1 M | 1,033 ms / 686.0 M | 1,525 ms / 1,360.6 M |
| | End RSS / Total GC | **101.3 M** / 56 ms (58Y/2O) | 101.8 M / 51 ms (57Y/2O) | 90.7 M / 134 ms (202Y/13O) | 682.0 M / 57 ms (14Y/6O) | 104.4 M / 184 ms (9Y/2O) |
| **TrueIdleShrink** (200M->2M, 3.5s idle) | Peak HWM -> **End RSS** | 300.8 M -> **45.0 M** | 302.6 M -> 250.5 M | 247.1 M -> 47.6 M | 325.5 M -> 321.0 M | 250.9 M -> 245.4 M |
| **SteadyOldCache** (100M live + 3.2s) | Peak HWM -> **End RSS** | 222.3 M -> **146.3 M** | 226.5 M -> 222.5 M | 154.2 M -> 150.5 M | 285.5 M -> 280.0 M | 304.7 M -> 299.5 M |
| **ClassUnloadChurn** (500 loaders) | Unloaded / **End RSS** | **500/500** / **50.0 M** | 0/500 / 71.7 M | 500/500 / 51.1 M | 500/500 / 80.8 M | 500/500 / 54.2 M |
| | Old GC max | **6.8 ms** | 18.1 ms | 7.6 ms | 14.6 ms | 14.8 ms |
| **PhaseDropCache** (200M->8M + 80M/s) | Peak HWM -> End RSS | 354.5 M -> 349.2 M | 351.7 M -> 347.9 M | 253.2 M -> **56.2 M** | 375.1 M -> 370.7 M | 417.3 M -> 412.5 M |
| **FullCompact** (257M->129M `System.gc`) | 1st Pause / Committed | **256.7 ms** / **131 M** | 339.3 ms / 257 M | 228.0 ms / 162 M | 175.7 ms / 432 M | 373.0 ms / 1,312 M |

### Key Takeaways & Honest Trade-offs

- **Where LinyGC clearly improves over TinyGC:**
  - **Parallel Major/Full GC pauses:** `24%–37%` lower max Old/Full pauses across `javac` (`22.3 vs 35.7 ms`), `TestGCOld 64M` (`114.0 vs 157.4 ms`), `LargeGraphChurn` (`88.0 vs 129.2 ms`), `FullCompact` (`256.7 vs 339.3 ms`, immediately returning `126 MiB` in one GC), and `ClassUnloadChurn` (`6.8 vs 18.1 ms`).
  - **True-idle memory return:** Automatically shrinks `300.8 M -> 45.0 M` End RSS during 0-allocation idleness (`5.6×` lower than TinyGC's stuck `250.5 M` and `7.1×` lower than G1's `321.0 M`), and shrinks `SteadyOldCache` to `146.3 M` (`76 MiB` below TinyGC).
  - **Zero classloader leaks:** Unloads `500/500` dynamic classes with `50.0 M` End RSS (lowest of all five collectors), whereas TinyGC unloads `0/500` and leaks `+21.7 MiB`.
- **Where LinyGC clearly improves over LeanGC:**
  - **Throughput & GC overhead:** `2.03×` faster on `TestGCOld 16M` (`4.6×` less GC time), `56%` faster on `LargeGraphChurn` (`5.5×` less Old GC time), `15%` faster on `TestGCOld 64M` (`13×` less Old GC time), `9.3%` faster on `javac`, and faster cold start (`122.0 vs 128.1 ms`, `0` vs `2` startup GCs).
  - **Memory vs G1GC / SerialGC:** Beats G1 and Serial in wall time on `TestGCOld 16M/64M` and `HumongousStream` while using **`5.2×–10.3×` less peak RAM** (`132–236 M` vs `686–2,132 M`), and matches `javac` wall time within `1.5%` of G1 at `25%` less RAM.
- **Remaining trade-offs / future opportunities:**
  - **Lower absolute HWM ceiling vs LeanGC:** LeanGC's tight contiguous heap still achieves `20%–40%` lower peak HWM on allocation-heavy workloads (`81 M` vs `143 M` on `TestGCOld 16M`) at the cost of `2×–13×` more Old GC time.
  - **Active post-drop shrink (`PhaseDropCache`):** During continuous light ephemeral traffic (`80 MB/s`) with zero Old promotion, Young GCs reset LinyGC's idle timer and Old never crosses `_old_gc_trigger_bytes`, leaving dropped Old garbage (`349 M`) until a quiet window or Old growth; LeanGC shrinks to `56 M` here.
  - **Young GC & dense-prefix compaction:** On `LargeGraphChurn`, parallel Major GC cut Old pauses to `88 ms`, leaving single-threaded Young copying (`121 ms` on a huge initial promotion burst) as the dominant max pause. Parallelizing Young GC and skipping already-dense Old regions during explicit `System.gc()` are the highest-leverage next steps.
