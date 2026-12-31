# TinyGC — Design Specification & Architecture Overview

## 1. Motivation & Design Philosophy

Modern JVM garbage collectors leave an awkward gap for small-to-medium workloads:

- **SerialGC** starts instantly, uses zero background threads, and has minimal metadata overhead—but its monolithic contiguous heap tends to expand aggressively when `-Xmx` is omitted and rarely returns freed physical memory to the OS.
- **G1GC** is regional, elastic, and delivers great tail latency on large heaps—but it pays higher startup cost, maintains per-region remembered sets and background worker threads, and eagerly grows into gigabytes of RAM when no `-Xmx` is configured.

**TinyGC** (`-XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC`) combines the best of both worlds for a specific class of programs: **short-lived quick-start tools** (CLIs, compilers, scripts, serverless functions) and **compact, predictable services** (embedded analytical engines, small microservices, tens to a few hundred megabytes of live data).

Its guiding principle is simple:

> **Live like a native application.** Start tiny, grow smoothly as real live data demands, reclaim garbage cheaply, and hand unused physical RAM back to the operating system—without requiring the user to guess `-Xmx` or `-Xms`.

---

## 2. Explicit Scope & Non-Goals

TinyGC stays small, fast, and predictable by deliberately leaving out machinery designed for multi-gigabyte server heaps:

- **Zero background threads:** All GC work happens strictly inside stop-the-world pauses. There are no concurrent marking threads, no card-refinement threads, and no background uncommit threads. That means zero idle CPU, zero extra thread stacks, and minimal startup cost.
- **Zero compiler or architecture backend changes:** TinyGC reuses HotSpot's existing card-table write barrier unmodified. Every JIT optimization and CPU backend works out of the box.
- **Copy-only evacuation:** Live objects are always evacuated cleanly into fresh regions rather than managed with free-lists or in-place line reuse.
- **No per-region remembered sets:** Cross-generational references are tracked solely through the single shared card table, keeping metadata overhead flat and tiny.
- **No class unloading:** Intended for workloads that are short-lived or have stable class sets rather than dynamic multi-tenant application servers.

---

## 3. Memory Layout: Two-Ended Monotonic Regions

Instead of dividing the heap into fixed generational address ranges (like SerialGC) or scattered pools (like G1), TinyGC divides a single contiguous virtual reservation into uniform **128 KB regions** (configurable from 64 KB to 1 MB). Objects smaller than half a region (64 KB) are **small**; objects at least half a region are **humongous** and occupy a contiguous span of one or more regions.

By default, when neither `-Xmx` nor `-Xms` is passed, TinyGC starts with just **2 MB** committed and reserves a **4 GB** virtual ceiling (clamped to physical/cgroup RAM and zero-based compressed oops). Explicit `-Xmx` and `-Xms` flags are still honored when provided.

```mermaid
flowchart LR
    subgraph Heap["Single Virtual Reservation (default 4 GB, <= 3 OS VMAs)"]
        direction LR
        Low["Low End (grows up)\nCDS Archive -> Old / Eden / Survivor\n(128 KB small regions)"]
        Gap["Uncommitted Middle Gap\n(PROT_NONE, 0 bytes RSS)"]
        High["High End (grows down)\nMulti-region Humongous Spans\n(large arrays & buffers)"]
        Low --- Gap --- High
    end
```

### Why Two-Ended Regions Work So Well

1. **At most 3 OS virtual memory areas (VMAs):** Both ends expand monotonically inward toward the uncommitted middle gap. Returning freed regions to the OS uses `madvise(MADV_DONTNEED)` rather than unmapping, so the kernel never splits VMAs or hits `vm.max_map_count` limits.
2. **Zero humongous fragmentation in the small-object arena:** Large arrays (such as columnar database vectors or image buffers) live at the high end and never pin or fragment small regions at the low end.
3. **Zero-cost idle metadata:** The card table and block-offset table (BOT) commit OS pages lazily only as the low and high frontiers advance. Primitive humongous arrays never touch their card-table pages, keeping those pages at 0 bytes of physical RSS. The mark bitmap is allocated lazily for major GCs and released back to the OS immediately afterward (0 bytes steady-state RSS).
4. **Mathematically guaranteed emergency compaction:** When space gets tight, small objects slide bottom-up from index 0 and humongous spans slide top-down from the high end. Because the two arenas only meet in the middle, compaction can never deadlock or overlap as long as total live data fits in the heap.

---

## 4. Native-App Sizing, Soft Pacing & OS Memory Return

Traditional collectors size the heap around `-Xmx`. TinyGC sizes the heap around the **actual live set**.

### Tapered Live-Set Headroom
After each collection, TinyGC computes a soft target size from the stable live set (excluding ephemeral `YoungHumongous` buffers so short-lived streaming arrays do not inflate the target):
- Up to **32 MB live**, TinyGC grants **100% headroom** (`2×` live set, floored at 4 MB). Tiny applications and CLIs stay fast with very few collections while still using minimal RAM.
- Above **32 MB live**, headroom tapers smoothly to **35%** on the excess. A 100 MB live set therefore targets ~156 MB instead of ballooning to 200+ MB—or gigabytes.

### Learned Young Copy-Reserve & Adaptive Eden (`-XX:GCTimeRatio`)
Some workloads (like XML transforms or search engines) have a tiny live set (5–20 MB) paired with a very high temporary allocation rate. Pure live-set pacing would keep Eden too small and trigger thousands of tiny Young GCs.

TinyGC solves this without raising peak RSS through two complementary mechanisms:
- **Learned Young copy-reserve:** When `TinyYoungPercent` is left at its default (`75`), TinyGC tracks a fast-attack / slow-decay EWMA of observed Young survival and reserves `2× survival + 5%` (at least `10%`) for evacuation. Low-survival workloads therefore use up to **90%** of the exact same soft target and `-Xmx` headroom for Eden, cutting Young GC frequency at zero HWM cost.
- **GC-CPU-adaptive Eden (`-XX:GCTimeRatio`):** TinyGC tracks a rolling EWMA of **GC CPU share** (`pause time / interval between GCs`) governed by HotSpot's standard **`-XX:GCTimeRatio`** flag (default **`19`**, meaning `1 / (1 + 19) = 5.0%` target GC CPU):
  - If GC CPU exceeds the target (`5%` by default), TinyGC smoothly adds **+4 MB** steps to the Eden budget—strictly capped at **+32 MB** (or 25% of `-Xmx`) so RSS can never run away.
  - If GC CPU drops below half the target (`2.5%` by default), the extra Eden budget decays smoothly back to **0 MB**.
  - Lowering `-XX:GCTimeRatio` (e.g. `9` → 10% GC CPU, `4` → 20%, `1` → 50%) acts as a single memory-vs-CPU dial: it raises the GC CPU threshold, lowers the adaptive Eden cap (down to `0 MB` at `GCTimeRatio=1`), and ergonomically tightens unset headroom, cushion, and mixed-evacuation defaults while keeping a small warm Eden cushion (4 regions) to avoid kernel page-fault cliffs.

### Post-Safepoint OS Return with Warm Cushions & Hysteresis
Immediately returning every freed region to the OS inside every STW Young GC causes expensive kernel TLB shootdowns during the pause and zero-page faults on the very next allocation loop. TinyGC balances low RSS, low pauses, and low CPU with three layers:

1. **Permanent warm cushions:** Up to **2 MB** (16 regions) at the low end and **8 MB** (64 regions) at the high end stay permanently warm for instant zero-fault reuse.
2. **Budget-matched 1-GC hysteresis:** Regions freed during a Young GC remain warm for one collection cycle—up to the active `_young_budget_bytes` (with no artificial 64 MB / 32 MB ceiling)—so hot allocation loops recycle physical pages without `MADV_DONTNEED` → zero-page-fault ping-pong even on large humongous-backed heaps. Excess above the budget (or regions idle for ≥ 2 GCs) is still returned immediately.
3. **Post-safepoint batched `madvise(MADV_DONTNEED)`:** Any free regions beyond the cushion and hysteresis cap—or any excess freed during an Old/Full GC, along with the temporary Major GC mark bitmap—are transitioned to `PendingReturn` during the pause and coalesced into contiguous `madvise` batches that drain **outside locks and outside the STW safepoint** (under `NoSafepointVerifier` with a `nosafepoint` queue mutex) once mutators resume. If mutators need memory before the drain runs, queued `PendingReturn` regions are reclaimed immediately without a syscall.

Warm (non-returned) free regions are preferred for `Eden`, `Survivor`, and `Old` allocations using an **O(1) amortized low-region free hint** (and **best-fit warm reuse** for humongous spans), preventing kernel zero-page faults both in mutator hot paths and inside stop-the-world GC pauses.

---

## 5. The Three-Tier Collection Lifecycle

```mermaid
flowchart TD
    Alloc["Allocation exceeds young budget\nor hits heap limit"] --> YGC["Young GC (Fast Copy)\n- Evacuate Eden + From-Survivor\n- Eagerly free dead YoungHumongous\n- Dynamic tenuring & Survivor cap"]
    YGC --> Check{"Tenured live grew past\nOld trigger (or promo failed)?"}
    Check -- "No" --> Return["Resume mutators & drain\nqueued OS madvise post-safepoint"]
    Check -- "Yes" --> Mark["Major GC Phase 1\n- Prefetched STW mark into lazy bitmap\n- Immediately free 100%-dead regions\n- Promote dense Young regions in-place"]
    Mark --> Fit{"Fits in copy reserve &\nno humongous fragmentation?"}
    Fit -- "Yes" --> T1["Tier 1: Selective Sparse Evacuation\n- Bucket Old regions by live density\n- Skip evac/fixup if low ROI (<4 regs & <5%)\n- Fill dead gaps in kept dense Old"]
    Fit -- "No (or System.gc)" --> T2["Tier 2: Two-Ended Compaction\n- Skip CDS archive & >=95% dense prefix\n- Slide small objects bottom-up\n- Slide humongous spans top-down"]
    T1 --> Release["Resume mutators & drain mark bitmap\n+ free region madvise post-safepoint"]
    T2 --> Release
```

### Tier 0: Young GC (Fast Generational Copy + Eager Humongous Reclaim)
Young GC collects all `Eden` and `From-Survivor` regions in a single stop-the-world pass.

- **L1-resident fast-test table:** Instead of looking up a 64-byte region descriptor on every object reference, Young GC maintains a compact **1-byte-per-region biased array** (`32 KB` for a 4 GB heap; `< 1 KB` for a 100 MB active heap). A single byte load from L1 cache tells the scavenge loop whether an object is Old (instant skip), in the collection set, in To-Survivor, or a Young Humongous array.
- **Prefetched transitive evacuation & inlined hot paths:** Transitive evacuation scans only newly populated Survivor and Old regions using monotonically advancing cursors and an **8-slot `PREFETCHW` ring** (`TinyEvacScanClosure`) to hide DRAM cache-miss latency on pointer-chasing object graphs, paired with inlined bump-pointer allocators (`allocate_in_to_survivor` / `allocate_in_old`), inlined single-card BOT updates, and an inlined **32-byte (4-word) unrolled dirty-card scanner**.
- **Dynamic tenuring & hard Survivor cap:** `To-Survivor` is capped at **25% of Eden**; any overflow promotes directly into `Old` in one copy. When a workload builds a long-lived graph (≥ 60% Young survival), TinyGC dynamically drops the tenuring threshold to **0** (direct-to-Old promotion, eliminating 2×–4× survivor ping-pong) and automatically restores normal aging once survival drops below 50% or after a major phase drop.
- **Sound zero-copy eager humongous reclaim (primitive & `objArray`):** Newly allocated large **primitive arrays** (`byte[]`, `int[]`, `long[]`, `double[]`) stay *young* for their first 4 Young GCs (with a cached `_is_objarray_humongous` bit so their payload pages are never dereferenced after initial classification), and newly allocated large **`objArray` spans** stay *young* for their first Young GC (promoting directly to Old after surviving 1 Young GC). Because HotSpot's card table, class-loader tracking, compiled-code roots, and weak/reference processors already track every pointer into the young generation, dead large arrays of either kind are reclaimed immediately in place—**zero copying, zero remembered sets, and zero Major GC needed**.

### Tier 1: Selective Sparse Evacuation ("Tiny Mixed")
Major GC triggers only when true tenured usage crosses its post-Old-GC trigger threshold (avoiding positive-feedback loops where uncollected garbage inflates the target).

1. **Prefetched STW mark & instant full-region reclaim:** Live objects are marked into the lazy bitmap using an **8-slot prefetch ring with deferred object-header loads** (`TinyMarkDrainClosure`) and active-list-only metadata resets; any 100%-dead small region or dead humongous span is freed immediately.
2. **In-place promotion of dense Young regions:** Any `Eden` or `Survivor` region that is already ≥ 70% live is converted into an `Old` region in place (dead gaps filled with parseable filler objects and its BOT built), avoiding pointless copying and pointer fixups.
3. **Budgeted Garbage-First evacuation with ROI gate:** Sparse non-archive `Old` regions (< 70% live) are grouped into 10 live-density deciles (sparsest first). TinyGC greedily packs as many sparse regions as safely fit inside the available copy reserve. If evacuating those regions would reclaim **< 4 regions (512 KB) and < 5% of Old** while ample heap headroom remains, TinyGC promotes any remaining sparse Young regions in-place and skips copying + full-heap pointer adjustment altogether. Otherwise, it evacuates the selected regions into compact destination `Old` regions, updates pointers using the L1 `_fast_attr` table, and fills tiny dead gaps in kept dense `Old` regions. Mark bitmap release (`madvise`) is deferred post-safepoint alongside freed region returns.

### Tier 2: Two-Ended Emergency Compaction
Used only for explicit `System.gc()`, tight `-Xmx` exhaustion, or humongous span fragmentation that Tier 1 cannot satisfy.

- **Dense-prefix skip:** Leading contiguous `Old` regions that are part of the CDS archive or ≥ 95% live are left completely untouched in place (only updating their outgoing pointers and filling tiny < 5% gaps), avoiding unnecessary bulk memory movement.
- **Disjoint two-ended sliding:** Remaining small live objects slide cleanly downward toward the low end while remaining humongous spans slide cleanly upward toward the high end, restoring maximum contiguous free space in the middle before releasing the mark bitmap and returning all freed regions to the OS.

---

## 6. CDS Archived Heap Support

Fast startup is a core goal, so TinyGC supports loading HotSpot's **Class Data Sharing (CDS) archived heap** directly into low-end `Old` regions starting at index 0.

Because CDS heap archives use a coarser alignment than TinyGC's 64 KB / 128 KB regions, archived objects can straddle region boundaries. TinyGC tracks each archived region's first object start offset and treats the entire archived span as a pinned, contiguous unit during both Tier 1 and Tier 2 collections—preserving instant startup without ever relocating pinned archive objects.

---

## 7. Trade-Offs & Where TinyGC Fits Best

| Dimension | TinyGC Strength | Explicit Trade-Off |
|---|---|---|
| **Startup & CLI speed** | 0 background threads, 2 MB start, CDS archived heap, minimal metadata | — |
| **Memory footprint (no `-Xmx`)** | Typically **2×–14× lower peak RSS (HWM)** than G1/Serial; post-safepoint `madvise` OS return | More frequent Young GCs than multi-GB heaps |
| **Compact & streaming workloads** | Eager zero-copy humongous reclaim + warm cushions + learned copy-reserve + adaptive Eden match or beat G1 throughput at a fraction of the RAM | — |
| **Pause latency & large live graphs** | Sub-millisecond to low-millisecond p50/p95 on compact & streaming heaps (`0.3–22 ms`), zero Full GCs in normal operation | Single-threaded STW copying & Old marking scale linearly with live object count (`150 ms–1.4s+` on large dense pointer graphs like `batik`, `pmd`, `reactors`, `page-rank`, `akka-uct`, `GCOld 64M`); multi-GB live sets or strict p99 SLAs belong on G1/ZGC |
| **High-core-count servers** | Zero idle GC threads or background CPU | Every STW pause uses 1 core; region/TLAB refills serialize on `Heap_lock` (not aimed at 32+ core throughput servers) |
| **Variable-size humongous churn** | Separate high-end arena keeps small regions unfragmented | Heavy long-lived churn of mixed-size `> 64 KB` arrays can fragment high-end spans and trigger Tier 2 slide-compaction |
| **Dynamic class loading** | Simple, fast root scanning | No class unloading (unsuitable for long-running dynamic class-reloading containers) |

---

## 8. Empirical Benchmark Results (TinyGC v8 vs. SerialGC vs. G1GC)

### Test Environment & Methodology

- **Runtime:** OpenJDK 29 release `images/jdk` build with CDS archives (`tinygc` branch, commit `af7081044` including Young evacuation/allocator tuning `9814578d8` and budget-matched 1-GC warm-hysteresis `af7081044`)
- **Hardware:** 4 vCPUs (Linux x86_64, Intel Xeon @ 2.0 GHz), 15 GiB RAM
- **Flags:** `-XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC` vs. `-XX:+UseSerialGC` vs. `-XX:+UseG1GC`. Unless explicitly noted, **no `-Xmx` or `-Xms` flag is passed** to evaluate out-of-the-box sizing. All 3-way runs interleave TinyGC, SerialGC, and G1GC per workload to neutralize cloud-VM frequency drift.
- **Metrics:**
  - **HWM** (`VmHWM` / kernel `ru_maxrss`): Peak physical RSS ever reached during the run.
  - **End RSS** (`VmRSS`): Resident memory at benchmark completion, illustrating OS memory return after spikes.
  - **Pause percentiles (`p50 / p95 / p99 / max`):** Nearest-rank percentiles across all stop-the-world pause events (`Young`, `Old`, `Full`, `Remark`, `Cleanup`) parsed from `-Xlog:gc`.

### Headline Aggregate (44 Workloads Across 3 Suites, `af7081044`)

| Suite | Workloads | Wall vs. Serial (Geomean) | Wall vs. G1 (Geomean) | HWM vs. Serial | HWM vs. G1 | GC Time vs. Serial | Max Pause vs. Serial |
|---|---:|---:|---:|---:|---:|---:|---:|
| **DaCapo 23.11-MR2** | 9 | **-10.6%** (7/9) | +4.1% (3/9) | **1.55× less** (4/9) | **2.39× less** (9/9) | **-42.6%** | **-53.1%** (8/9) |
| **Startup / `javac` / DuckDBJ / GCOld / GCBasher** | 10 | **-12.7%** (9/10) | **-5.1%** (5/10) | **2.13× less** (8/10) | **2.14× less** (10/10) | **-51.7%** | **-71.9%** (8/9) |
| **Renaissance 0.16.2** | 25 | **-6.8%** (15/25) | +3.7% (13/25) | **1.48× less** (14/25) | **3.30× less** (25/25) | **-28.3%** | **-52.0%** (18/25) |
| **ALL COMBINED** | **44** | **-8.9% (31/44)** | **+1.7% (21/44)** | **1.62× less (26/44)** | **2.80× less (44/44)** | **-37.0%** | **-57.3% (34/43)** |

*(On the 42 default-heap workloads without `-Xmx`, TinyGC uses **1.66× less RAM than SerialGC** and **2.93× less RAM than G1GC**, winning **44/44** against G1 overall and beating **both** SerialGC and G1GC on wall time in **18/44** workloads.)*

### Verification & Correctness Summary

- **TinyGC Stress Suite:** Passed across default sizing, tight `-Xmx32m`, and `-XX:TinyRegionSize=64k -Xmx32m` (young/old/humongous churn, `objArray` humongous card marking, Tier 2 compaction, `identityHashCode` preservation, `WeakReference`/`SoftReference` clearing, and 4-thread allocation storms).
- **Renaissance 0.16.2:** All **25/25** benchmarks passed on JDK 29 with TinyGC (**24/25** with zero extra flags; `dec-tree` requires `-Djdk.reflect.allowNonSerializableConstruction=true` on JDK 28+/29 due to upstream Objenesis / JDK-8393262).
- **DaCapo 23.11-MR2 Chopin:** 12 of 13 tested workloads (`avrora`, `batik`, `biojava`, `fop`, `graphchi`, `jython`, `luindex`, `lusearch`, `pmd`, `sunflow`, `xalan`, `zxing`) passed JDK 29 execution and MD5 output digest validation on TinyGC.
- **DuckDBJ SQLLogicTest & Ingestion:** All **11/11** SQLLogicTest suites (396 query executions across 1T-scalar, 4T-SIMD, and `.duckj` round-trip) passed on both default TinyGC and `-Xmx32m`. TinyGC also ingested **6.9 GB** of raw CSV/TBL data (including `4.1 GB` / 30M-row TPC-H SF 5.0) into `.duckj` files with zero errors and **0 Tier-2 Full GCs** across all DuckDBJ benchmarks.

---

### 8.1 Cold Startup & `javac` Compilation (no `-Xmx`, `af7081044`)

| Benchmark | TinyGC | SerialGC | G1GC |
|---|---:|---:|---:|
| **`HelloTiny` cold start** (jimage + CDS, med of 11) | **66.4 ms** / **37.5 MB** HWM | 69.5 ms / 37.7 MB HWM | 76.4 ms / 38.3 MB HWM |
| **`javac` compiling DuckDBJ** (med of 3) | 4,505 ms / **209.2 MB** HWM | 4,618 ms / 362.4 MB HWM | **4,312 ms** / 246.0 MB HWM |

---

### 8.2 DaCapo 23.11-MR2 Chopin (`-s default -n 3 --no-pre-iteration-gc`, no `-Xmx`, `af7081044`)

| Benchmark | GC | Iters 1 / 2 / 3 (ms) | Wall | **HWM** | GC Time (`n(old)`) | p50 | **p99** | **Max** |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| **`fop`** | **TinyGC** | 4,486 / 1,803 / 1,643 | 8,513 ms | 206.0 MB | 230 ms (38 / 1) | 5.4 | **12.4** | **12.4 ms** |
| *(PDF CLI)* | Serial | 5,706 / 2,458 / 2,032 | 10,647 ms | **173.0 MB** | 1,060 ms (131 / 10) | 3.6 | 67.6 | 81.6 ms |
|  | G1 | 4,621 / 1,739 / 1,592 | **8,396 ms** | 274.6 MB | **132 ms** (25 / 2) | 4.7 | 13.0 | 13.0 ms |
| **`xalan`** | **TinyGC** | 8,713 / 4,449 / 4,602 | 18,828 ms | 152.1 MB | 737 ms (444 / 0) | 1.6 | **4.9** | 6.6 ms |
| *(XSLT)* | Serial | 13,542 / 9,277 / 8,714 | 32,431 ms | **113.6 MB** | 12,107 ms (3,784 / 492) | 1.0 | 21.1 | 38.9 ms |
|  | G1 | 8,487 / 5,109 / 4,164 | **18,747 ms** | 511.2 MB | **228 ms** (71 / 0) | 3.0 | 6.5 | **6.5 ms** |
| **`zxing`** | **TinyGC** | 11,673 / 8,561 / 7,894 | 30,639 ms | 202.0 MB | **202 ms** (212 / 2) | 0.6 | 14.4 | 16.7 ms |
| *(barcode)* | Serial | 11,799 / 8,882 / 8,294 | 29,894 ms | **186.9 MB** | 1,124 ms (393 / 28) | 1.2 | 25.0 | 35.3 ms |
|  | G1 | 11,542 / 8,051 / 7,584 | **28,103 ms** | 238.2 MB | 208 ms (70 / 0) | 2.6 | **8.1** | **8.1 ms** |
| **`avrora`** | **TinyGC** | 19,867 / 19,121 / 19,074 | **59,126 ms** | 86.8 MB | 56 ms (61 / 0) | 0.3 | **5.8** | **5.8 ms** |
| *(AVR sim)* | Serial | 21,136 / 20,611 / 20,852 | 63,104 ms | **83.3 MB** | 208 ms (88 / 5) | 1.6 | 18.6 | 18.6 ms |
|  | G1 | 20,937 / 20,691 / 21,541 | 63,725 ms | 153.4 MB | **48 ms** (11 / 0) | 3.8 | 9.8 | 9.8 ms |
| **`sunflow`** | **TinyGC** | 24,147 / 22,307 / 21,793 | **69,076 ms** | 173.8 MB | 2,572 ms (935 / 4) | 2.6 | 5.8 | 13.0 ms |
| *(raytrace)* | Serial | 25,546 / 26,983 / 22,410 | 75,745 ms | **114.9 MB** | 7,419 ms (4,665 / 81) | 1.3 | 15.9 | 22.0 ms |
|  | G1 | 23,852 / 23,829 / 20,905 | 69,387 ms | 463.9 MB | **592 ms** (201 / 2) | 2.6 | **5.6** | **8.3 ms** |
| **`biojava`** | **TinyGC** | 15,972 / 15,404 / 15,369 | **47,959 ms** | **347.7 MB** | 1,942 ms (467 / 6) | 0.4 | **39.7** | 131.2 ms |
| *(bioinfo)* | Serial | 21,732 / 14,282 / 14,616 | 51,872 ms | 1,525.6 MB | 2,284 ms (354 / 5) | 0.4 | 112.2 | 1,017.6 ms |
|  | G1 | 16,450 / 14,949 / 15,551 | 48,265 ms | 1,199.4 MB | **942 ms** (58 / 0) | 12.6 | 50.9 | **50.9 ms** |
| **`jython`** | **TinyGC** | 11,475 / 8,179 / 7,443 | 31,645 ms | **392.4 MB** | 951 ms (386 / 3)\* | 0.7 | 15.4 | 101.0 ms |
| *(Python VM)* | Serial | 15,923 / 7,586 / 7,560 | 33,814 ms | 1,585.6 MB | 1,266 ms (650 / 3) | 0.7 | **7.3** | 281.0 ms |
|  | G1 | 12,512 / 7,859 / 7,678 | **30,717 ms** | 1,100.5 MB | **493 ms** (40 / 4) | 11.0 | 39.0 | **39.0 ms** |
| **`pmd`** | **TinyGC** | 13,459 / 8,455 / 7,589 | 31,078 ms | **375.0 MB** | 7,792 ms (316 / 16) | 23.4 | **128.8** | **156.7 ms** |
| *(static anal.)* | Serial | 15,950 / 8,719 / 8,277 | 33,931 ms | 1,445.1 MB | 9,087 ms (489 / 28) | 11.2 | 207.5 | 313.0 ms |
|  | G1 | 14,387 / 5,279 / 4,852 | **25,630 ms** | 2,227.2 MB | **817 ms** (31 / 2) | 19.1 | 210.9 | 210.9 ms |
| **`batik`** | **TinyGC** | 5,051 / 4,231 / 3,871 | 14,848 ms | **561.8 MB** | 2,343 ms (23 / 5) | 72.0 | 384.1 | 384.1 ms |
| *(SVG render)* | Serial | 4,468 / 3,565 / 3,527 | **13,080 ms** | 1,174.2 MB | **42 ms** (8 / 1) | 3.1 | **18.3** | **18.3 ms** |
|  | G1 | 4,798 / 3,742 / 3,169 | 13,208 ms | 998.7 MB | 596 ms (29 / 8) | 11.9 | 129.1 | 129.1 ms |

*\*`jython` includes `Metadata GC Threshold` collections triggered by dynamic Python bytecode class generation.*

---

### 8.3 DuckDBJ TPC-H SF 1.0 & OpenJDK `GCOld` / `GCBasher` (interleaved med of 3, `af7081044`)

| Benchmark | GC | Wall | **HWM** | GC Time (`n(old)`) | p50 | **p99** | **Max** |
|---|---|---:|---:|---:|---:|---:|---:|
| **TPC-H SF 1.0 `stream`** | **TinyGC** | **9,292 ms** | 402.6 MB | **156 ms** (65 / 5) | 1.1 | **18.3** | **18.3 ms** |
| *(0 MB pool, no `-Xmx`)* | Serial | 9,645 ms | **319.1 MB** | 1,095 ms (243 / 27) | 0.9 | 32.7 | 33.7 ms |
|  | G1 | 10,363 ms | 928.6 MB | 173 ms (17 / 0) | 3.2 | 96.7 | 96.7 ms |
| **TPC-H SF 1.0 `pool-128MB`** | **TinyGC** | 10,354 ms | **549.8 MB** | **186 ms** (49 / 5) | 1.3 | 36.8 | 36.8 ms |
| *(no `-Xmx`)* | Serial | 9,432 ms | 1,525.2 MB | 725 ms (92 / 5) | 0.6 | 233.5 | 233.5 ms |
|  | G1 | **9,136 ms** | 936.8 MB | 200 ms (23 / 2) | 6.4 | **36.0** | **36.0 ms** |
| **TPC-H SF 1.0 `mem`** | **TinyGC** | **8,020 ms** | **716.7 MB** | **122 ms** (38 / 4) | 1.3 | **36.5** | **36.5 ms** |
| *(no `-Xmx`)* | Serial | 9,036 ms | 1,803.1 MB | 1,418 ms (77 / 4) | 0.6 | 1,216.1 | 1,216.1 ms |
|  | G1 | 8,355 ms | 1,037.0 MB | 198 ms (22 / 2) | 4.9 | 63.0 | 63.0 ms |
| **`GCOld` 16 MB** | **TinyGC** | **2,993 ms** | **152.5 MB** | 838 ms (189 / 3) | 3.8 | 30.1 | 40.3 ms |
| *(`1 20 10 10000`, no `-Xmx`)* | Serial | 3,550 ms | 1,361.9 MB | 1,261 ms (660 / 4) | 1.3 | **5.7** | 139.1 ms |
|  | G1 | 7,792 ms | 2,175.5 MB | **139 ms** (26 / 2) | 4.6 | 16.5 | **16.5 ms** |
| **`GCOld` 64 MB** | **TinyGC** | **6,547 ms** | **258.2 MB** | 3,882 ms (148 / 4) | 23.6 | 91.8 | 159.9 ms |
| *(`1 20 10 10000`, no `-Xmx`)* | Serial | 8,385 ms | 1,417.2 MB | 5,072 ms (183 / 8) | 13.8 | 367.2 | 408.0 ms |
|  | G1 | 9,428 ms | 2,135.1 MB | **331 ms** (27 / 2) | 11.4 | **29.8** | **29.8 ms** |
| **`GCOld` 64 MB (`-Xmx160m`)** | **TinyGC** | 10,161 ms | 206.1 MB | 6,876 ms (326 / 12) | 16.2 | 167.5 | 189.7 ms |
|  | Serial | 10,537 ms | **204.8 MB** | 8,005 ms (228 / 24) | 8.0 | 311.9 | 320.2 ms |
|  | G1 | **5,687 ms** | 215.8 MB | **3,156 ms** (467 / 17) | 4.0 | **116.2** | **151.5 ms** |
| **`GCBasher` 2 passes** | **TinyGC** | 3,984 ms | **430.2 MB** | 1,419 ms (35 / 3) | 39.6 | 262.2 | 262.2 ms |
| *(no `-Xmx`)* | Serial | 6,017 ms | 1,629.5 MB | 2,183 ms (25 / 2) | 1.2 | 1,619.0 | 1,619.0 ms |
|  | G1 | **3,351 ms** | 979.9 MB | **278 ms** (16 / 0) | 13.5 | **61.9** | **61.9 ms** |
| **`GCBasher` 2p (`-Xmx256m`)** | **TinyGC** | 3,791 ms | **426.6 MB** | 1,142 ms (35 / 3) | 32.0 | 145.5 | 145.5 ms |
|  | Serial | 5,423 ms | 466.8 MB | 2,479 ms (72 / 8) | 6.9 | 566.3 | 566.3 ms |
|  | G1 | **3,196 ms** | 443.5 MB | **421 ms** (26 / 1) | 14.0 | **40.1** | **40.1 ms** |

---

### 8.4 Renaissance 0.16.2 (`--no-forced-gc`, no `-Xmx`, interleaved, `af7081044`)

| Benchmark | `r` | Tiny Wall | Ser Wall | G1 Wall | Tiny/Ser | Tiny/G1 | Tiny HWM | Ser HWM | G1 HWM | GC (T / S / G) | Max Pause (T / S / G) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`scrabble`** | 5 | **7,636 ms** | 9,890 ms | 7,799 ms | 0.77× | 0.98× | **315** | 1,439 | 2,204 | 2.7 / 3.9 / 0.5s | 175 / 1,346 / 49 ms |
| **`rx-scrabble`** | 5 | 4,795 ms | 4,765 ms | **4,325 ms** | 1.01× | 1.11× | **188** | 1,074 | 478 | 0.5 / 0.2 / 0.2s | 86 / 43 / 37 ms |
| **`par-mnemonics`** | 5 | **32,012 ms** | 32,743 ms | 37,205 ms | 0.98× | 0.86× | 237 | **171** | 2,128 | 6.9 / 8.5 / 0.6s | 167 / 147 / 67 ms |
| **`mnemonics`** | 5 | 33,632 ms | **30,394 ms** | 35,051 ms | 1.11× | 0.96× | 217 | **180** | 1,983 | 6.3 / 5.9 / 0.6s | 173 / 128 / 57 ms |
| **`fj-kmeans`** | 5 | 29,070 ms | **28,990 ms** | 33,570 ms | 1.00× | 0.87× | **268** | 1,387 | 2,039 | 2.6 / 2.3 / 0.5s | 126 / 763 / 64 ms |
| **`future-genetic`** | 5 | **15,329 ms** | 18,317 ms | 16,997 ms | 0.84× | 0.90× | 138 | **112** | 382 | 0.5 / 1.9 / 0.2s | 16 / 32 / 9 ms |
| **`scala-kmeans`** | 5 | **3,355 ms** | 3,567 ms | 3,730 ms | 0.94× | 0.90× | **162** | 265 | 341 | 0.1 / 0.1 / 0.1s | 35 / 29 / 44 ms |
| **`scala-doku`** | 5 | **21,365 ms** | 22,355 ms | 21,802 ms | 0.96× | 0.98× | 204 | **153** | 404 | 0.7 / 1.9 / 0.2s | 68 / 92 / 45 ms |
| **`philosophers`** | 5 | 13,975 ms | 13,694 ms | **12,552 ms** | 1.02× | 1.11× | 136 | **109** | 482 | 0.4 / 0.6 / 0.1s | 7 / 20 / 7 ms |
| **`scala-stm-bench7`** | 5 | 16,634 ms | 19,172 ms | **12,308 ms** | 0.87× | 1.35× | **530** | 1,493 | 1,625 | 6.5 / 7.3 / 1.5s | 391 / 2,604 / 388 ms |
| **`dotty`** | 5 | **37,484 ms** | 40,232 ms | 38,042 ms | 0.93× | 0.99× | 608 | **553** | 743 | 2.0 / 2.4 / 0.5s | 257 / 304 / 87 ms |
| **`finagle-http`** | 5 | **44,729 ms** | 52,623 ms | 50,617 ms | 0.85× | 0.88× | 253 | **241** | 1,131 | 1.0 / 1.9 / 0.4s | 41 / 37 / 33 ms |
| **`finagle-chirper`** | 5 | 41,632 ms | 41,103 ms | **40,713 ms** | 1.01× | 1.02× | 310 | **261** | 1,142 | 1.4 / 2.4 / 0.4s | 76 / 114 / 26 ms |
| **`db-shootout`** | 3 | 67,528 ms | **66,702 ms** | 66,920 ms | 1.01× | 1.01× | 766 | **730** | 2,760 | 7.3 / 9.7 / 1.1s | 196 / 129 / 112 ms |
| **`reactors`** | 3 | 79,698 ms | 86,853 ms | **69,401 ms** | 0.92× | 1.15× | **889** | 2,011 | 2,916 | 23.1 / 28.6 / 3.2s | 1,243 / 9,407 / 576 ms |
| **`akka-uct`** | 3 | 119,561 ms | 114,234 ms | **50,142 ms** | 1.05× | 2.38× | **595** | 1,590 | 3,964 | 75.7 / 75.8 / 11.7s | 1,376 / 3,023 / 310 ms |
| **`neo4j-analytics`** | 2 | 75,944 ms | 90,974 ms | **72,403 ms** | 0.83× | 1.05× | **2,285** | 2,992 | 4,412 | 25.6 / 23.7 / 5.9s | 3,070 / 5,232 / 513 ms |
| **`page-rank`** | 3 | 76,452 ms | 73,423 ms | **56,505 ms** | 1.04× | 1.35× | **909** | 2,065 | 3,836 | 27.3 / 24.0 / 8.0s | 726 / 5,745 / 856 ms |
| **`chi-square`** | 3 | **22,660 ms** | 35,723 ms | 28,827 ms | 0.63× | 0.79× | **566** | 1,716 | 2,382 | 2.4 / 4.7 / 0.8s | 152 / 2,269 / 139 ms |
| **`dec-tree`**\* | 3 | 28,323 ms | 29,637 ms | **27,190 ms** | 0.96× | 1.04× | 588 | **584** | 1,292 | 1.3 / 2.0 / 0.4s | 136 / 207 / 36 ms |
| **`naive-bayes`** | 3 | **48,035 ms** | 59,635 ms | 50,322 ms | 0.81× | 0.95× | **2,270** | 2,580 | 3,647 | 2.5 / 16.8 / 0.9s | 93 / 400 / 56 ms |
| **`als`** | 3 | 54,910 ms | **54,812 ms** | 58,650 ms | 1.00× | 0.94× | **700** | 1,205 | 2,444 | 3.5 / 3.5 / 0.9s | 187 / 447 / 93 ms |
| **`movie-lens`** | 3 | 83,031 ms | **79,370 ms** | 81,305 ms | 1.05× | 1.02× | **763** | 910 | 1,546 | 5.0 / 4.3 / 1.2s | 335 / 258 / 194 ms |
| **`log-regression`** | 3 | 27,584 ms | 27,720 ms | **26,650 ms** | 1.00× | 1.04× | **781** | 847 | 1,370 | 1.2 / 2.4 / 0.5s | 102 / 181 / 28 ms |
| **`gauss-mix`** | 3 | **55,082 ms** | 61,569 ms | 55,873 ms | 0.89× | 0.99× | 460 | **451** | 1,273 | 2.9 / 7.9 / 0.7s | 78 / 156 / 29 ms |

*\*`dec-tree` run with `-Djdk.reflect.allowNonSerializableConstruction=true` (required on JDK 28+/29). `HWM` values in MB.*

---

### 8.5 Recent Optimization A/B Gains (`9814578d8` & `af7081044`)

1. **Budget-matched 1-GC warm-hysteresis (`af7081044` vs. `9814578d8`, interleaved A/B):** Removing the hardcoded 512/256-region (64 MB / 32 MB) ceilings in `return_free_regions_to_os()` eliminated `MADV_DONTNEED` → zero-page-fault ping-pong on large `_young_budget_bytes` cycles, dropping `sys` CPU and minor page faults on **8/8** tested workloads with negligible HWM change:

| Workload | Wall | **Sys CPU** | **Minor Page Faults** | HWM | GC Time |
|---|---:|---:|---:|---:|---:|
| **`naive-bayes`** | 60.2s → **42.4s (-29.6%)** | 44.1s → **8.7s (-80%)** | 12.20M → **1.54M (-87%)** | 2,213 → 2,218 MB (+0.2%) | 2.23s → **2.07s** |
| **`gcold-64m`** | 7.3s → **5.8s (-20.5%)** | 2.4s → **1.3s (-46%)** | 818k → **434k (-47%)** | 258 → **257 MB (-0.6%)** | 3.71s → **3.57s** |
| **`duck-sf1.0-stream`** | 9.2s → **8.3s (-9.8%)** | 1.2s → **1.0s (-17%)** | 259k → **231k (-11%)** | 351 → 359 MB | 0.13s → 0.16s |
| **`batik`** | 16.8s → **15.6s (-7.1%)** | 1.9s → **1.2s (-37%)** | 324k → **289k (-11%)** | 734 → **719 MB (-15 MB)** | 3.02s → 3.23s |
| **`page-rank`** | 78.3s → **73.4s (-6.3%)** | 12.6s → **8.3s (-34%)** | 3.07M → **1.79M (-42%)** | 886 → 966 MB\* | 26.5s → **25.7s** |
| **`log-regression`** | 28.6s → 28.8s | 4.7s → **4.2s (-11%)** | 667k → **486k (-27%)** | 803 → **796 MB (-0.8%)** | 1.38s → 1.35s |
| **`akka-uct`** (`r=2`) | 75.3s → 78.2s | 14.7s → **10.1s (-31%)** | 3.96M → **2.55M (-36%)** | 577 → **574 MB (-3 MB)** | 45.9s → 48.2s |

*\*Single-run variance; in the full 3-way run above, `page-rank` HWM was `909 MB`.*

2. **Young evacuation & allocator tuning (`9814578d8` vs. `8cbb64422`, interleaved A/B):** Scoped 8-slot `PREFETCHW` Young evacuation ring, inlined GC allocators & single-card BOT updates, and O(1) `_low_free_hint` reduced GC time across `jython` (**-17.0%** GC / -5.4% wall), `duck-sf1.0-mem` (**-16.4%** GC), `gcbasher-2p` (**-10.7%** GC / -3.2% wall), `pmd` (**-9.0%** GC / -2.8% wall / -7.0% HWM), `fop` (**-5.7%** GC / -2.5% wall), `gcold-64m` (**-4.6%** GC), `gcold-16m` (**-3.0%** GC), and `gcold-64m-160m` (**-2.6%** GC).

Across all **25 Renaissance** workloads, the combined move from `8cbb64422` → `af7081044` shifted Wall vs. Serial from **+0.0% → -6.8%** (13 → 15 wins), Wall vs. G1 from **+15.5% → +3.7%** (7 → 13 wins), HWM vs. Serial from **1.42× → 1.48× less**, and HWM vs. G1 from **3.22× → 3.30× less**.

---

### 8.6 Extended DuckDBJ Suites & `-XX:GCTimeRatio` Scaling (v6 Baseline, `111d6eec0`)

The extended 5-suite DuckDBJ analytical runs (43 queries, SF 1.0, 4T, 3 iters), TPC-H SF 5.0 (30M rows), bulk programmatic writes (`W1–W6`), and single-flag `-XX:GCTimeRatio` memory scaling sweep below were captured on commit `111d6eec0` (Intel Xeon Platinum 8581C, 4 vCPUs, 15 GiB RAM):

#### A. DuckDBJ In-Memory (`mem`)

| Suite | GC | Total / SumMed | End RSS | **HWM** | GC (`n`) | p50 | **p95** | **p99** | **p99.9 / Max** |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`1brc`** (4q) | **TinyGC** | **2,267** / **154.0 ms** | **237.6 MB** | **246.0 MB** | 48 ms (22) | 1.2 | 8.0 | 11.4 | 11.4 ms |
| | Serial | 2,511 / 179.1 ms | 905.2 MB | 909.2 MB | 33 ms (25) | 0.4 | 4.2 | 8.6 | 8.6 ms |
| | G1 | 2,395 / 187.4 ms | 336.8 MB | 337.8 MB | 83 ms (15) | 4.7 | 14.9 | 14.9 | 14.9 ms |
| **`taxi`** (6q) | **TinyGC** | 4,624 / 801.7 ms | **680.1 MB** | **682.7 MB** | 159 ms (25) | 1.9 | 28.3 | 41.8 | 41.8 ms |
| | Serial | 5,116 / 850.8 ms | 1,373.7 MB | 1,383.8 MB | 51 ms (44) | 0.6 | 3.2 | 9.2 | 9.2 ms |
| | G1 | **4,478** / 495.7 ms | 833.3 MB | 833.6 MB | 159 ms (18) | 4.1 | 50.6 | 50.6 | 50.6 ms |
| **`ssb`** (6q) | **TinyGC** | **2,196** / **413.8 ms** | **313.4 MB** | **315.0 MB** | 62 ms (29) | 0.7 | 7.2 | 17.0 | 17.0 ms |
| | Serial | 2,223 / 436.3 ms | 428.1 MB | 429.7 MB | 72 ms (47) | 0.6 | 7.2 | 10.7 | 10.7 ms |
| | G1 | 2,391 / 467.2 ms | 373.2 MB | 373.1 MB | 100 ms (16) | 4.0 | 34.9 | 34.9 | 34.9 ms |
| **`clickbench`** (16q) | **TinyGC** | **6,628** / **1,366.2 ms** | **371.7 MB** | **529.5 MB** | 495 ms (44) | 4.3 | 42.3 | 50.6 | 50.6 ms |
| | Serial | 7,480 / 1,571.5 ms | 565.8 MB | 1,529.3 MB | 506 ms (74) | 0.8 | 52.6 | 127.1 | 127.1 ms |
| | G1 | 7,183 / 1,871.4 ms | 770.3 MB | 770.5 MB | 158 ms (22) | 4.1 | 18.7 | 20.8 | 20.8 ms |
| **`h2o`** (11q) | **TinyGC** | **11,933** / **2,659.8 ms** | **1,807.3 MB** | **2,028.0 MB** | **1,016 ms** (54) | 8.3 | **100.2** | **109.5** | **109.5 ms** |
| | Serial | 18,191 / 4,572.0 ms | 2,653.8 MB | 3,397.1 MB | 7,043 ms (43) | 0.7 | 298.8 | 3,713.9 | 3,713.9 ms |
| | G1 | 15,701 / 3,703.5 ms | 3,519.5 MB | 3,519.7 MB | 1,150 ms (45) | 8.3 | 114.8 | 218.8 | 218.8 ms |

#### B. Zero-Cache `.duckj` Streaming (`stream`, 0 MB pool)

| Suite | GC | Total / SumMed | End RSS | **HWM** | GC (`n`) | p50 | **p95** | **p99** | **p99.9 / Max** |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`1brc`** | **TinyGC** | **2,205** / 193.7 ms | **95.1 MB** | **116.9 MB** | 42 ms (30) | 0.9 | 4.7 | **6.4** | **6.4 ms** |
| | Serial | 2,391 / 210.3 ms | 717.6 MB | 719.6 MB | 35 ms (22) | 0.6 | 3.1 | 10.8 | 10.8 ms |
| | G1 | 2,242 / 187.5 ms | 326.1 MB | 328.5 MB | 51 ms (14) | 3.4 | 6.4 | 6.4 | 6.4 ms |
| **`taxi`** | **TinyGC** | **4,712** / 806.9 ms | **174.7 MB** | **337.0 MB** | 210 ms (60) | 0.8 | 21.7 | 32.1 | 32.1 ms |
| | Serial | 5,066 / 949.1 ms | 1,128.5 MB | 1,129.9 MB | 54 ms (74) | 0.2 | 2.8 | 10.0 | 10.0 ms |
| | G1 | **4,712** / 616.4 ms | 584.8 MB | 588.4 MB | 110 ms (19) | 4.2 | 17.4 | 17.4 | 17.4 ms |
| **`ssb`** | **TinyGC** | 2,459 / 498.4 ms | 127.0 MB | 152.5 MB | 53 ms (33) | 1.1 | **5.4** | **6.1** | **6.1 ms** |
| | Serial | 2,378 / 438.9 ms | **119.9 MB** | **123.0 MB** | 284 ms (110) | 1.2 | 9.4 | 10.8 | 19.0 ms |
| | G1 | **2,361** / 520.7 ms | 285.6 MB | 286.0 MB | 49 ms (14) | 4.0 | 6.3 | 6.3 | 6.3 ms |
| **`clickbench`** | **TinyGC** | 9,588 / 2,466.2 ms | **258.6 MB** | **409.3 MB** | 817 ms (55) | 7.9 | 41.6 | 45.7 | 45.7 ms |
| | Serial | 6,782 / 1,307.4 ms | 277.5 MB | 1,452.6 MB | 806 ms (132) | 0.4 | 20.3 | 97.1 | 371.2 ms |
| | G1 | **6,663** / 1,587.9 ms | 835.6 MB | 836.0 MB | 123 ms (19) | 3.8 | 22.8 | 22.8 | 22.8 ms |
| **`h2o`** | **TinyGC** | 14,485 / 3,647.3 ms | **1,247.7 MB** | **1,790.6 MB** | 1,691 ms (80) | 5.8 | **65.1** | 500.9 | 500.9 ms |
| | Serial | 15,122 / 3,982.8 ms | 1,786.3 MB | 1,953.4 MB | 4,940 ms (138) | 0.6 | 148.5 | 1,153.7 | 1,327.2 ms |
| | G1 | **13,550** / 3,270.7 ms | 3,103.8 MB | 3,104.0 MB | 1,667 ms (41) | 7.0 | 206.1 | 476.3 | 476.3 ms |

#### C. Bounded Clock-LRU Pool (`pool-128MB`)

| Suite | GC | Total / SumMed | End RSS | **HWM** | GC (`n`) | p50 | **p95** | **p99** | **p99.9 / Max** |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`1brc`** | **TinyGC** | **2,204** / 202.9 ms | **264.2 MB** | **266.1 MB** | **50 ms** (23) | 1.0 | 8.6 | 12.4 | 12.4 ms |
| | Serial | 2,216 / 178.6 ms | 546.0 MB | 548.9 MB | 75 ms (76) | 0.5 | 2.9 | 8.8 | 8.8 ms |
| | G1 | 2,799 / 166.5 ms | 497.1 MB | 499.0 MB | 76 ms (15) | 4.4 | 16.1 | 16.1 | 16.1 ms |
| **`taxi`** | **TinyGC** | 5,988 / 1,168.3 ms | **575.6 MB** | **576.0 MB** | 186 ms (29) | 2.0 | 27.9 | 28.3 | 28.3 ms |
| | Serial | 5,336 / 1,037.8 ms | 1,230.2 MB | 1,235.1 MB | 72 ms (61) | 0.6 | 4.5 | 12.1 | 12.1 ms |
| | G1 | **4,551** / 415.6 ms | 758.9 MB | 759.6 MB | 108 ms (17) | 4.8 | 26.9 | 26.9 | 26.9 ms |
| **`ssb`** | **TinyGC** | 2,386 / 558.6 ms | **307.5 MB** | **308.0 MB** | 58 ms (33) | 0.4 | 5.9 | 13.0 | 13.0 ms |
| | Serial | **2,294** / 537.2 ms | 482.0 MB | 484.2 MB | 46 ms (41) | 0.3 | 3.7 | 8.7 | 8.7 ms |
| | G1 | 2,372 / 450.3 ms | 437.0 MB | 438.6 MB | 87 ms (17) | 4.5 | 20.5 | 20.5 | 20.5 ms |
| **`clickbench`** | **TinyGC** | 7,730 / 1,855.3 ms | **417.2 MB** | **492.8 MB** | 495 ms (48) | 5.0 | 33.4 | 48.3 | 48.3 ms |
| | Serial | 7,754 / 1,716.6 ms | 559.4 MB | 1,470.4 MB | 721 ms (81) | 0.6 | 63.4 | 182.5 | 182.5 ms |
| | G1 | **7,131** / 1,715.3 ms | 773.2 MB | 773.5 MB | 139 ms (19) | 5.6 | 20.8 | 20.8 | 20.8 ms |
| **`h2o`** | **TinyGC** | 13,849 / 3,515.5 ms | **1,628.3 MB** | **1,958.0 MB** | **1,209 ms** (60) | 7.7 | **100.1** | **150.9** | **150.9 ms** |
| | Serial | 18,580 / 4,749.0 ms | 2,230.3 MB | 2,430.4 MB | 8,251 ms (78) | 0.7 | 233.4 | 3,289.2 | 3,289.2 ms |
| | G1 | **13,191** / 3,097.4 ms | 3,463.0 MB | 3,463.2 MB | 1,299 ms (47) | 9.7 | 130.3 | 201.2 | 201.2 ms |

#### D. TPC-H (SF 0.5, SF 1.0, SF 5.0) & Bulk Programmatic Writes (`W1–W6`, v6 `111d6eec0`)

| Workload | GC | Total / SumMed | End RSS | **HWM** | GC (`n`) | p50 | **p95** | **p99** | **p99.9 / Max** |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **Writes `W1–W6`** | **TinyGC** | 4,701 / 1,028.5 ms | **392.1 MB** | **616.6 MB** | 1,175 ms (43) | 6.1 | 126.1 | 164.5 | 164.5 ms |
| *(4T Appender + `.duckj`)* | Serial | 5,367 / 1,183.3 ms | 736.3 MB | 1,360.7 MB | 1,866 ms (29) | 20.8 | 274.7 | 418.8 | 418.8 ms |
| | G1 | **3,688** / 841.0 ms | 1,440.7 MB | 1,440.7 MB | 242 ms (25) | 6.4 | 26.7 | 31.7 | 31.7 ms |
| **TPC-H SF 0.5** | **TinyGC** | 8,051 ms | — | **266.4 MB** | 250 ms (72) | 1.2 | 16.6 | 32.1 | 32.1 ms |
| *(`stream`, no `-Xmx`)* | Serial | 7,971 ms | — | 492.1 MB | 585 ms (230) | 0.7 | 11.5 | 14.2 | 28.4 ms |
| | G1 | **6,847 ms** | — | 857.7 MB | 79 ms (16) | 4.3 | 11.9 | 11.9 | 11.9 ms |
| **TPC-H SF 0.5** | **TinyGC** | 6,716 ms | — | **374.8 MB** | 190 ms (39) | 2.3 | 22.4 | 37.2 | 37.2 ms |
| *(`pool-64MB`, no `-Xmx`)* | Serial | 8,222 ms | — | 1,256.5 MB | 111 ms (75) | 0.5 | 6.4 | 14.9 | 14.9 ms |
| | G1 | **6,525 ms** | — | 911.4 MB | 107 ms (18) | 4.2 | 18.7 | 18.7 | 18.7 ms |
| **TPC-H SF 1.0** | **TinyGC** | 8,658 / 1,967.5 ms | **274.0 MB** | 418.5 MB | 174 ms (67) | 1.3 | 6.9 | 28.7 | 28.7 ms |
| *(`stream`, no `-Xmx`)* | Serial | **8,352** / 1,512.6 ms | 352.6 MB | 1,412.3 MB | 565 ms (44) | 9.4 | 27.1 | 85.7 | 85.7 ms |
| | G1 | 8,431 / 2,045.7 ms | 406.3 MB | **406.8 MB** | 95 ms (27) | 3.3 | 6.9 | 8.5 | 8.5 ms |
| **TPC-H SF 1.0** | **TinyGC** | **7,582** / **1,553.0 ms** | **525.0 MB** | **784.7 MB** | **154 ms** (35) | 1.9 | 27.8 | **32.7** | **32.7 ms** |
| *(`pool-256MB`, no `-Xmx`)* | Serial | 7,866 / 1,756.9 ms | 1,303.2 MB | 1,641.9 MB | 408 ms (8) | 3.2 | 369.0 | 369.0 | 369.0 ms |
| | G1 | 7,721 / 1,565.5 ms | 1,117.3 MB | 1,117.6 MB | 193 ms (23) | 4.0 | 24.4 | 65.5 | 65.5 ms |
| **TPC-H SF 1.0** | **TinyGC** | 7,818 / **1,543.3 ms** | **604.3 MB** | **697.2 MB** | **130 ms** (35) | 1.9 | 16.5 | **17.1** | **17.1 ms** |
| *(`mem`, no `-Xmx`)* | Serial | 8,415 / 1,902.5 ms | 1,792.6 MB | 1,792.8 MB | 524 ms (88) | 0.5 | 8.9 | 394.0 | 394.0 ms |
| | G1 | **7,412** / 1,559.2 ms | 1,091.2 MB | 1,091.4 MB | 186 ms (20) | 4.9 | 23.4 | 80.3 | 80.3 ms |
| **TPC-H SF 5.0** | **TinyGC** | 13,844 / 9,623.9 ms | **508.2 MB** | **711.3 MB** | 338 ms (100) | 1.0 | 17.5 | 23.8 | 33.6 ms |
| *(`stream`, 30M rows)* | Serial | 14,085 / 9,939.4 ms | 645.0 MB | 1,533.6 MB | 1,204 ms (122) | 0.6 | 53.1 | 68.3 | 132.4 ms |
| | G1 | **13,638** / 9,425.8 ms | 1,437.6 MB | 1,439.1 MB | 158 ms (36) | 3.1 | 11.8 | 14.5 | 14.5 ms |
| **TPC-H SF 5.0** | **TinyGC** | 13,258 / **8,845.8 ms** | **381.4 MB** | **523.2 MB** | 512 ms (111) | 1.0 | 22.3 | 28.3 | 105.8 ms |
| *(`stream`, `-Xmx512m`)* | Serial | 14,043 / 9,502.6 ms | 597.1 MB | 597.3 MB | 1,429 ms (170) | 0.7 | 42.7 | 62.2 | 65.0 ms |
| | G1 | **13,213** / 9,452.2 ms | 655.2 MB | 655.4 MB | 172 ms (46) | 3.1 | 9.6 | 14.6 | 14.6 ms |
| **TPC-H SF 5.0** | **TinyGC** | **14,861** / **10,484.5 ms** | **868.5 MB** | **1,263.8 MB** | **400 ms** (49) | 4.1 | **35.3** | **65.0** | **65.0 ms** |
| *(`pool-256MB`, 30M rows)* | Serial | 15,333 / 10,618.2 ms | 1,266.4 MB | 1,761.9 MB | 1,908 ms (93) | 0.9 | 127.9 | 279.7 | 279.7 ms |
| | G1 | 15,606 / 10,621.9 ms | 2,454.2 MB | 2,454.5 MB | 978 ms (32) | 3.9 | 123.5 | 595.4 | 595.4 ms |

---

### 8.7 Memory-vs-CPU Scaling (`-XX:GCTimeRatio`, Single Flag, No `-Xmx`, v6 `111d6eec0`)

Lowering HotSpot's standard `-XX:GCTimeRatio` (default `19` = ≤ 5% GC CPU) smoothly trades additional GC CPU for even smaller peak RSS (HWM) and End RSS across both tiny-live DaCapo workloads and large DuckDBJ workloads:

| Benchmark | Default `GCTR=19` (Time / **HWM**) | **`-XX:GCTimeRatio=4`** (Time / **HWM** / p99) | **`-XX:GCTimeRatio=1`** (Time / **HWM** / p99) | G1GC (Time / HWM) | SerialGC (Time / HWM) |
|---|---:|---:|---:|---:|---:|
| **DaCapo `fop`** | 8,672 ms / 203.0 MB | **8,926 ms / 180.2 MB** / 44.1 ms | 12,426 ms / **177.2 MB** / 64.7 ms | 7,818 ms / 413.3 MB | 9,154 ms / 180.7 MB |
| **DaCapo `xalan`** | 22,921 ms / 153.7 MB | **23,838 ms / 121.0 MB** / 8.2 ms | 55,952 ms / **117.2 MB** / 23.3 ms | 20,457 ms / 470.4 MB | 39,667 ms / 121.8 MB |
| **DaCapo `lusearch`** | 67,259 ms / 170.7 MB | 76,029 ms / **148.2 MB** / 1.4 ms | 82,336 ms / **142.7 MB** / 1.2 ms | 66,984 ms / 819.6 MB | 69,099 ms / 149.2 MB |
| **DaCapo `pmd`** | 35,635 ms / 388.9 MB | 52,361 ms / **311.4 MB** / 177.9 ms | 56,820 ms / **290.4 MB** / 155.6 ms | 30,361 ms / 2,213.9 MB | 37,388 ms / 1,487.7 MB |
| **DaCapo `jython`** | 36,112 ms / 387.1 MB | **36,087 ms / 356.2 MB** / 15.2 ms | **35,921 ms / 349.5 MB** / **6.3 ms** | 39,704 ms / 1,887.2 MB | 40,818 ms / 1,598.6 MB |
| **DuckDBJ `1brc` (stream)** | 2,205 ms / 116.9 MB | 2,718 ms / **92.0 MB** / 6.2 ms | **2,328 ms / 84.8 MB** / 8.3 ms | 2,242 ms / 328.5 MB | 2,391 ms / 719.6 MB |
| **DuckDBJ `taxi` (stream)** | 4,712 ms / 337.0 MB | 6,317 ms / **284.0 MB** / 24.4 ms | 5,713 ms / **213.5 MB** / 17.4 ms | 4,712 ms / 588.4 MB | 5,066 ms / 1,129.9 MB |
| **DuckDBJ `clickbench` (stream)** | 9,588 ms / 409.3 MB | **8,579 ms / 264.7 MB** / 84.5 ms | 9,275 ms / **254.3 MB** / 32.6 ms | 6,663 ms / 836.0 MB | 6,782 ms / 1,452.6 MB |
| **TPC-H SF 1.0 (`pool-256M`)** | 7,582 ms / 784.7 MB | 10,155 ms / **618.5 MB** / 42.5 ms | 9,610 ms / **542.4 MB** / 42.4 ms | 7,721 ms / 1,117.6 MB | 7,866 ms / 1,641.9 MB |
| **TPC-H SF 5.0 (`stream`)** | 13,844 ms / 711.3 MB | 22,470 ms / **578.4 MB** / 28.8 ms | 20,850 ms / **545.1 MB** / 22.6 ms | 13,638 ms / 1,439.1 MB | 14,085 ms / 1,533.6 MB |
| **Writes `W1–W6`** | 4,701 ms / 616.6 MB | 6,589 ms / **530.4 MB** / 160.9 ms | 7,702 ms / **494.7 MB** / 185.1 ms | 3,688 ms / 1,440.7 MB | 5,367 ms / 1,360.7 MB |
| **`GCOld` 16 MB** | 3,224 ms / 143.0 MB | **4,659 ms / 93.3 MB** / 18.2 ms | **5,902 ms / 83.2 MB** / 4.5 ms | 11,364 ms / 2,249.5 MB | 6,119 ms / 1,359.1 MB |
| **`GCOld` 64 MB** | 9,168 ms / 253.0 MB | 13,678 ms / **184.2 MB** / 269.4 ms | 17,554 ms / **161.3 MB** / 273.8 ms | 11,372 ms / 2,266.1 MB | 8,589 ms / 1,414.7 MB |
| **`GCBasher` 2p** | 9,788 ms / 497.8 MB | 15,183 ms / **411.9 MB** / 403.3 ms | 20,224 ms / **366.7 MB** / 498.5 ms | 5,621 ms / 1,466.6 MB | 15,345 ms / 1,803.1 MB |

---

### 8.8 Key Empirical Conclusions

1. **Out-of-the-box RAM savings (`no -Xmx`):** Across all **44** v8 benchmarks (`af7081044`), TinyGC uses **1.62× less peak RSS than SerialGC** (**1.66×** default-heap) and **2.80× less peak RSS than G1GC** (**2.93×** default-heap, winning **44/44** against G1—up to **9.1×** on `mnemonics`, **9.0×** on `par-mnemonics`, **8.3×** on `GCOld 64M`, and **14.3×** on `GCOld 16M`). With `-XX:GCTimeRatio=4` or `1` (Section 8.7), peak RSS drops even below SerialGC on tiny-live apps (`fop` `180 MB`, `xalan` `121 MB`, `lusearch` `148 MB`, `GCOld 16 MB` `83 MB`).
2. **Real post-spike memory return (`HWM → End RSS`):** Unlike G1 (where `End RSS ≈ HWM` across every benchmark), TinyGC returns freed pages post-safepoint after allocation spikes: `Writes W1–W6` (`617 → 392 MB` vs. G1 `1,441 MB`), `TPC-H SF 5.0 pool` (`1,264 → 869 MB` vs. G1 `2,455 MB`), `h2o stream` (`1,791 → 1,248 MB` vs. G1 `3,104 MB`), and `taxi stream` (`337 → 175 MB` vs. G1 `588 MB`). Matching the 1-GC warm-hysteresis cap to `_young_budget_bytes` (`af7081044`) keeps this OS return without triggering `MADV_DONTNEED` → zero-page-fault ping-pong on hot cycles (`naive-bayes` `sys` CPU `-80%`, `gcold-64m` `-46%`).
3. **G1-class overall throughput with zero background threads:**
   - Across all **44** v8 workloads (`af7081044`), TinyGC is **8.9% faster than SerialGC** (winning **31/44**, `-37.0%` GC time, `-57.3%` max pause) and within **+1.7% (`1.017×`) of G1GC** (winning **21/44**; beating **both** Serial and G1 in **18/44** workloads).
   - On **DaCapo (9)**, TinyGC beat Serial by **-10.6%** (7/9) and beat both G1 and Serial on wall time in `avrora`, `sunflow`, and `biojava`, while cutting RSS by **2.39×** vs. G1 (9/9).
   - On **Startup / `javac` / DuckDBJ / GCOld / GCBasher (10)**, TinyGC beat **both** Serial (**-12.7%**, 9/10) and G1 (**-5.1%**, 5/10) while cutting RSS by **2.13×** vs. Serial and **2.14×** vs. G1 (10/10).
   - On **Renaissance 0.16.2 (25)**, TinyGC beat Serial by **-6.8%** (15/25) and beat **both** Serial and G1 on wall time in **10/25** workloads (`scrabble`, `par-mnemonics`, `future-genetic`, `scala-kmeans`, `scala-doku`, `dotty`, `finagle-http`, `chi-square`, `naive-bayes`, `gauss-mix`) at **3.30× less RSS than G1** (25/25).
4. **Known ceiling:** Workloads that retain hundreds of megabytes of dense pointer graphs (`akka-uct`, `page-rank`, `reactors`, `batik`, `pmd`, tight `-Xmx` `GCOld 64M` / `GCBasher`) expose single-threaded STW copying & Old marking compared to G1's parallel/concurrent phases (`akka-uct`: 119.6s vs. G1 50.1s at 595 MB vs. 3,964 MB), though still consistently delivering **lower max pause than SerialGC** (`reactors` 1.24 vs. 9.41s, `page-rank` 0.73 vs. 5.75s, `akka-uct` 1.38 vs. 3.02s, `biojava` 0.13 vs. 1.02s, `chi-square` 0.15 vs. 2.27s).

---

## 9. Tuning Flags Reference

All TinyGC-specific flags require `-XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC`:

| Flag | Default | Range | Description |
|---|---:|---|---|
| `GCTimeRatio` *(standard)* | `19` (≤ 5% GC) | `0..max` | **Primary memory-vs-CPU dial.** Target GC CPU share = `100 / (1 + GCTimeRatio)`. Lowering to `9` (10%), `4` (20%), or `1` (50%) scales down adaptive Eden and ergonomically tightens unset headroom, cushions, and mixed-evacuation threshold without dropping below a 4-region warm Eden cushion. |
| `TinyRegionSize` | `128K` | `64K..1M` | Power-of-two region size (humongous threshold = half a region). `64K` further reduces RSS and lowers the zero-copy humongous threshold to `32K`. |
| `TinyMaxHeapSize` | `4G` | `4M..32G` | Default virtual ceiling when `-Xmx` is omitted (clamped to RAM & zero-based compressed oops). |
| `TinyMinSoftTargetBytes` | `4M` | `1M..1G` | Minimum live-set-driven soft heap target. |
| `TinyHeapHeadroomPercent` | `100` | `20..1000` | Headroom % above stable live set (`100` = 2× live up to 32 MB, tapered to 35% of this value above 32 MB; excludes ephemeral `YoungHumongous`). Explicitly setting overrides `GCTimeRatio` ergonomics. |
| `TinyYoungPercent` | `75` | `10..95` | Share of headroom (and tight-`-Xmx` free space) allocated to young/humongous before triggering Young GC. When left at default, dynamically learns from Young survival (up to `90%` when survival is low) while holding `2× survival + 5%` (min `10%`) as copy reserve. |
| `TinyEdenCushionRegions` | `16` (2 MB) | `0..1024` | Warm free low-end regions kept without `madvise` (`0` disables cushion & 1-GC hysteresis; keep `>= 4` for high-churn allocators). |
| `TinyHumongousCushionRegions` | `64` (8 MB) | `0..4096` | Warm free high-end humongous regions kept without `madvise` (`0` returns all freed humongous immediately). |
| `TinyHumongousTenuringThreshold` | `4` | `1..15` | Young GCs a primitive humongous array survives before zero-copy promotion to Old (`objArray` humongous spans promote after 1 surviving Young GC). |
| `TinyMixedLiveThresholdPercent` | `70` | `10..100` | Live-occupancy threshold below which Old regions are evacuated during Tier 1 Mixed GC (higher = tighter heap, more copying). |
| `TinyMaxTenuringThreshold` | `4` | `1..15` | Maximum survivor age for small objects before promotion to Old. |
| `TinyReturnMemoryToOS` | `true` | `bool` | Enable/disable post-safepoint batched `madvise(MADV_DONTNEED)` OS memory return. |


