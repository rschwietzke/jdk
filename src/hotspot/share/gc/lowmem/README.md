# LowmemGC — Parallel Low-Memory Regional Garbage Collector for OpenJDK

## Overview

**LowmemGC** (`-XX:+UseLowmemGC`) synthesizes the complementary strengths of **RegionGC**, **TinyGC**, and **LeanGC** into a single stop-the-world, parallel, generational, two-ended regional collector built on HotSpot's standard `CardTableBarrierSet` (zero JIT/interpreter/object-header changes).

### Architecture Highlights

1. **Two-Ended 64 KB Granule Heap Topology (`LowmemRegionManager`)**
   - **Low Arena** (`[0, _low_committed)`) grows upward for CDS archived heap prefix, **Small** regions (256 KB = 4 granules, objects ≤ 32 KB, TLABs up to 128 KB with lock-free tail-packing), and **Medium** regions (2 MB = 32 granules, objects ≤ 256 KB).
   - **Uncommitted Middle Gap** (`[_low_committed, _high_committed)`) consumes 0 bytes physical RSS.
   - **High Arena** (`[_high_committed, _max_granules)`) grows downward for **Large** regions (`N × 64 KB`, objects > 256 KB) with immediate 4 KB tail-page disclaim (`MADV_DONTNEED`) and zero cross-fragmentation with Small/Medium regions.
   - All metadata (`LowmemRegionDesc`, `LowmemCardTable`, `LowmemBlockOffsetTable`, `LowmemMarkBitMap`) commits and uncommits in lockstep with the two frontiers; high-end card pages are committed untouched so primitive Large arrays keep card pages at 0 B RSS.

2. **Parallel Minor GC + Eager Zero-Copy YoungLarge Reclaim (`LowmemYoungCollector`)**
   - Work-stealing parallel STW evacuation (`ParallelGCThreads` + `PartialArraySplitter`) with `UseCompactObjectHeaders`-safe CAS forwarding.
   - L1-resident biased 1-byte `_fast_attr` table, 8-slot `PREFETCHW` evacuation ring, and inlined 32-byte (4-word) unrolled XOR dirty-card scanner.
   - Short-lived Large primitive arrays (up to 4 Minor GCs) and `Object[]` spans (1 Minor GC) stay Young and are reclaimed zero-copy during Minor GC.
   - Per-region atomic JNI critical pinning (no `GCLocker` stalls; pinned Young regions promote in-place while transforming Loom `StackChunk`s).
   - Card-aligned reusable Old promotion targets across Minor GCs.

3. **Two-Tier Parallel Full GC (`LowmemFullCollector`)**
   - **Phase 1**: Parallel Mark with 8-slot deferred-header `Prefetch::read` ring, in-place `typeArray` marking, live-byte coalescing cache, parallel work-stealing `ReferenceProcessor`, `WeakProcessor`, full Class & Code Unloading, and zero-copy 100%-dead sweep.
   - **Tier 1 (Default)**: In-place dense Young promotion, selective sparse Old evacuation with tail-region compaction bias, low-ROI skip gate, parallel disjoint evacuation, and `_fast_attr`-filtered parallel pointer fixup.
   - **Tier 2 (Deadlock-Free Fallback)**: Two-ended sliding compaction (Small bottom-up, Medium bottom-up, Large top-down) respecting CDS archives, pinned regions, and ≥ 95% dense prefixes, with parallel Phase 3 pointer fixup and zero extra free-space requirement.
   - **Mark bitmap** commits on demand and is disclaimed via `MADV_DONTNEED` immediately after Full GC (0 B steady-state RSS; skips `memset` on Linux).

4. **Container-First Ergonomics & Full-Process RSS Finish (`LowmemHeap`)**
   - Zero-`-Xmx`/`-Xms` operation: auto-reserves up to 75% of physical/container RAM (preserving `UseCompressedOops`), honors `-Xms`/`MinHeapSize`, and supports dynamic `-XX:SoftMaxHeapSize`.
   - Live OS memory-pressure sensing (`os::available_memory()` Normal/Moderate/High tiers), tapered live-set headroom (100% up to 32 MB, tapering to 35% above), learned Young copy-reserve EWMA, `-XX:GCTimeRatio` memory-vs-CPU dial, and custom `LowmemSoftRefPolicy`.
   - Post-safepoint coalesced `MADV_DONTNEED` drain executed under `ThreadBlockInVM` (zero TTSP stalls, race-free `_in_flight_disclaim_granules` accounting).
   - Sleeping 0%-CPU `LowmemGC Service` thread handling idle warm-granule disclaim, single true-idle Full GC + synchronized heap/metadata uncommit, and throttled `os::trim_native_heap()` (`malloc_trim`) alongside tighter ergonomic Metaspace free ratios (`10/20`).

## Usage & Key Flags

```bash
java -XX:+UseLowmemGC MyApp
```

| Flag | Default | Manageable | Purpose |
|---|---:|:---:|---|
| `-XX:+UseLowmemGC` | `false` | No | Enable LowmemGC |
| `-XX:LowmemHeadroomPercent` | `100` | Yes | Headroom % up to 32M live (tapers to 35% above 32M) |
| `-XX:LowmemCompactThresholdPercent` | `75` | Yes | Live % below which Old regions enter Tier 1 evacuation |
| `-XX:LowmemWarmDisclaimDelayMs` | `10000` | Yes | Idle delay before warm free granules are disclaimed |
| `-XX:LowmemIdleGCIntervalMs` | `5000` | Yes | Zero-GC idle time before single idle Full GC + uncommit (`0` disables) |
| `-XX:LowmemTrimNativeHeap` | `true` | No | Call `os::trim_native_heap()` after shrinks / idle GCs |
| `-XX:GCTimeRatio` | `19` | No | Unified memory-vs-CPU dial (`19` = 5% GC CPU; lower tightens RAM) |
| `-XX:SoftMaxHeapSize` | `MaxHeapSize` | Yes | Dynamic soft heap ceiling |
