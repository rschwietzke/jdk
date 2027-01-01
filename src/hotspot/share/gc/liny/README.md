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

