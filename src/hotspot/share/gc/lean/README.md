# LeanGC — A Low-Memory Garbage Collector for OpenJDK

## 1. What LeanGC Is (in Plain Words)

Most JVM garbage collectors (G1, Parallel, ZGC) are built for **maximum throughput** or **ultra-short pauses**. To achieve that, they happily let the Java heap grow to 2×–10× the size of your live data and rarely give memory back to the operating system quickly. If you try to force them into a small RAM budget with `-Xmx`, you have to guess the exact right number — guess too high and you waste RAM; guess too low and the app thrashes GC or crashes with `OutOfMemoryError`.

**LeanGC (`-XX:+UseLeanGC`) makes a different trade-off:**

- **Memory first:** Keep real OS memory usage (RSS) close to the size of the live objects your program actually holds — closer to a native program without a GC.
- **No `-Xmx` or `-Xms` needed:** You don't pick a heap cap up front. LeanGC starts with only **~2–3 MiB** committed, grows smoothly if your app needs gigabytes during a spike, and **automatically gives unused pages back to the OS** once the spike ends.
- **Simple, stop-the-world design:** No concurrent marking threads, no read barriers, no per-region remembered sets, and zero changes to the HotSpot interpreter, C1/C2 JIT compilers, or object headers.
- **Honest trade-off:** You accept **stop-the-world (STW) pauses** and **some extra CPU / wall time** on workloads with large, constantly mutating live sets in exchange for a fraction of the RAM footprint.

---

## 2. How LeanGC Works

### Virtual Reservation vs. Physical Memory (No Default 25% RAM Cap)

Standard HotSpot GCs cap the heap by default at ~25% of host RAM (`MaxRAMPercentage`). LeanGC removes that artificial limit when `-Xmx` is not set:

- On 64-bit systems with compressed oops enabled (the default), LeanGC reserves **virtual address space** up to the zero-based compressed-oops ceiling (~30 GiB on x86_64) — preserving both `UseCompressedOops` and `UseCompactObjectHeaders`.
- Reserving virtual address space costs **no physical RAM** (Linux `VIRT` will show ~30 GiB, while `RES`/RSS starts at only a few megabytes).
- Only **~2–3 MiB** is actually committed to RAM at startup (`~1.5–2.5 MiB` young + `1 MiB` old).
- If you *do* pass `-Xmx`, LeanGC respects it as a hard upper bound.

### Heap Layout

LeanGC divides the heap into two simple contiguous areas:

```text
+------------------------------------------+-----------------------------------------------+
| Young Space (reserved up to NurseryMax)  | Old Space (reserved up to ~30 GiB virtual)    |
+----------+----------+--------------------+------------------------+----------------------+
|  Surv 0  |  Surv 1  |  Dynamic Eden      |  Compacted Live Old    |  Uncommitted (OS)    |
| (fixed)  | (fixed)  |  (grows / shrinks) |  + Tight Headroom      |  returned via mmap/  |
|          |          |                    |                        |  madvise uncommit    |
+----------+----------+--------------------+------------------------+----------------------+
```

- **Two small 1-age survivor spaces (`Surv 0` / `Surv 1`):** Sized from the reserved young space (`1 MiB × 2` when `LeanNurseryMaxSize >= 8 MiB`, `512 KiB × 2` for `>= 4 MiB`, `256 KiB × 2` below that). Objects allocated in Eden that survive one Minor GC copy to the active survivor space instead of jumping straight into Old; only objects that survive a *second* Minor GC are promoted to Old. This filters out short-lived "almost-dead" garbage before it pollutes Old space.
- **Dynamic Eden:** Starts small (`LeanNurseryMinSize`, default `512 KiB`), scales with `LeanNurseryPercent` (default `5%` of live old bytes), and **adapts to allocation speed**:
  - If minor GCs happen faster than every `15 ms`, Eden doubles (up to `LeanNurseryMaxSize`, auto-scaled by CPU count: `4 MiB` on 1 CPU, `6 MiB` on 2–3 CPUs, `10 MiB` on 4+ CPUs) so the JVM doesn't thrash safepoints during allocation bursts.
  - If minor GCs slow down past `50 ms`, Eden shrinks halfway back toward its base target and **uncommits the tail pages**.
- **Contiguous Old Space:** Uses a standard HotSpot `CardTable` (512-byte cards) and `LeanBlockOffsetTable` (BOT) to track Old→Young pointers during Minor GCs — reusing HotSpot's existing card-mark write barrier with zero JIT changes.
- **Large objects:** Objects larger than half the current Eden capacity allocate directly into Old space.
- **Small TLABs:** Thread-Local Allocation Buffers are capped at `min(Eden / 4, 64 KiB)` to avoid wasting megabytes in idle thread buffers.

### Minor GC (Young Collection)

- Runs when Eden fills up (provided Old space still has committed headroom).
- 100% STW, single-threaded copying collector (fast because Young is only 1–10 MiB):
  - Live objects in Eden move to `To` survivor (overflowing to Old if `To` fills).
  - Live objects already in `From` survivor promote to Old.
  - Dirty cards in Old space are scanned via the BOT to find Old→Young references.
- Typically completes in **< 1–5 ms**.

### Full GC (Sliding Compaction + OS Uncommit)

Triggered when Old space reaches its committed headroom limit, on `System.gc()`, or via the periodic spike-reclaim check.

LeanGC runs a classic **4-phase Lisp-2 sliding compactor** that packs all live objects tightly to the bottom of Old space with **zero long-term fragmentation**:

1. **Phase 1 — Mark live objects *(parallel by default)*:** Lock-free atomic CAS marking across worker threads with work-stealing `OverflowTaskQueue`s, devirtualized field iteration, stack-local live-word counters (no false sharing), parallel `ReferenceProcessor`, parallel weak-root clearing, and class unloading.
2. **Phase 2 — Compute new addresses *(serial)*:** Linear sweep computing exact compacted target addresses, recording 256 KiB object-aligned chunks for Phase 3. Non-emergency Full GCs allow a small dense prefix (`LeanDensePrefixPercent`, default `2%`) at the bottom of Old space so mostly-live prefixes don't need to be copied.
3. **Phase 3 — Adjust pointers *(parallel by default)*:** Workers dynamically claim the 256 KiB heap chunks and update all references (heap objects, thread stacks, CLDs, preserved marks, strong/weak VM roots, and nmethods) to their new addresses.
4. **Phase 4 — Move objects *(serial)*:** Slides marked objects down into their compacted positions (typically < 5% of Full GC time).

### Returning Memory to the Operating System

Immediately after every Full GC:

1. LeanGC calculates the new Old target:
   $$\text{target} = \text{live\_bytes} + \text{clamp}(\text{live\_bytes} \times \text{LeanHeadroomPercent}\%,\ \text{LeanMinHeadroomSize},\ \text{LeanMaxHeadroomSize})$$
   (also at least `live_bytes + Eden` so the next cycle has room, or `headroom = 0` if host available RAM drops below `64 MiB`).
2. Everything above `target` (aligned to **64 KiB**) is immediately uncommitted via `VirtualSpace::shrink_by` → `os::uncommit_memory`, releasing physical RAM back to the OS kernel right away.
3. **Periodic spike reclamation (`LeanPeriodicFullGCIntervalMs`, default `1000 ms`):** If your app spikes to 200 MiB and then drops its cache to 8 MiB while serving light traffic, Old space might never hit its headroom limit on its own. When `old_used > 4 MiB`, at least 4 minor GCs have run since the last Full GC, and at least `LeanPeriodicFullGCIntervalMs` has passed with minimal Old growth (`<= max(256 KiB, 1% of old_used)`), LeanGC triggers a Full GC automatically and returns the dead spike to the OS — **no `System.gc()` required**.

### Minimal HotSpot Footprint

All collector logic lives in 15 self-contained files under `src/hotspot/share/gc/lean/`. Shared HotSpot registration touches only **8 files (+24 / -6 lines)** — zero changes to C1, C2, interpreter, or object headers.

---

## 3. Command-Line Switches Specification

Enable LeanGC with:

```bash
java -XX:+UseLeanGC MyApp
```

No `-Xmx` or `-Xms` flags are required. All LeanGC-specific flags are defined in [`lean_globals.hpp`](lean_globals.hpp):

| Switch | Type | Default | Range | Manageable? | Description |
|---|---|---:|---|:---:|---|
| `-XX:+UseLeanGC` | `bool` | `false` | `true`/`false` | No | Selects LeanGC as the JVM garbage collector. |
| `-XX:LeanHeadroomPercent=<N>` | `uint` | `20` | `1` – `100` | **Yes** | Target free headroom kept committed in Old space after Full GC, as a percentage of live bytes. Lower = tighter RSS, more frequent Full GCs. Higher = fewer Full GCs, more RAM. |
| `-XX:LeanMinHeadroomSize=<B>` | `size_t` | `512K` | `64K` – `max_intx` | **Yes** | Floor on Old-space headroom kept committed after Full GC (prevents thrashing on tiny heaps). |
| `-XX:LeanMaxHeadroomSize=<B>` | `size_t` | `32M` | `64K` – `max_intx` | **Yes** | Ceiling on Old-space headroom kept committed after Full GC (prevents multi-GB heaps from keeping hundreds of MiB idle). |
| `-XX:LeanPeriodicFullGCIntervalMs=<ms>` | `uint` | `1000` | `0` – `max_jint` | **Yes** | Minimum interval (in ms) before checking whether Old space has stagnated so dropped memory spikes can be reclaimed and uncommitted. Set `0` to disable periodic Full GCs. |
| `-XX:LeanNurseryMinSize=<B>` | `size_t` | `512K` | `64K` – `max_intx` | No | Minimum committed Eden size. |
| `-XX:LeanNurseryMaxSize=<B>` | `size_t` | `4M` *(ergo: `4M`/`6M`/`10M` for 1/2/4+ CPUs)* | `64K` – `max_intx` | No | Maximum reserved & committed Young space (survivors + Eden). Auto-scaled by CPU count if not explicitly set. |
| `-XX:LeanNurseryPercent=<N>` | `uint` | `5` | `1` – `50` | No | Base Eden size target as a percentage of live Old bytes (clamped between min and max Eden). |
| `-XX:LeanDensePrefixPercent=<N>` | `uint` | `2` | `0` – `20` | No | Maximum dead space percentage tolerated in the bottom dense prefix of Old space during normal Full GCs to avoid relocating mostly-live prefixes. Ignored on emergency or explicit Full GCs. |
| `-XX:+LeanParallelFullGC` | `bool` | `true` | `true`/`false` | No | Uses parallel worker threads for Full GC Phase 1 (Mark) and Phase 3 (Adjust Pointers). Disable with `-XX:-LeanParallelFullGC` for zero GC worker threads and minimal native overhead. |
| `-XX:LeanParallelGCThreads=<N>` | `uint` | `0` | `0` – `INT_MAX` | No | Number of worker threads when `LeanParallelFullGC` is enabled. `0` = automatic (`min(active_cpus, 4)`). On 1-CPU hosts or when set to `1`, no worker pool is allocated. |

> **Manageable flags** (`LeanHeadroomPercent`, `LeanMinHeadroomSize`, `LeanMaxHeadroomSize`, `LeanPeriodicFullGCIntervalMs`) can be adjusted **at runtime without restarting the JVM** via `jcmd <pid> VM.set_flag` or `HotSpotDiagnosticMXBean`:
> ```bash
> jcmd <pid> VM.set_flag LeanHeadroomPercent 10
> ```

### Practical Tuning Recipes

- **Default (balanced low-RAM):** `java -XX:+UseLeanGC MyApp`
- **Ultra-tight memory (sidecars / tiny containers):**
  `java -XX:+UseLeanGC -XX:LeanHeadroomPercent=10 -XX:LeanMaxHeadroomSize=8m -XX:-LeanParallelFullGC MyApp`
- **Less CPU / fewer Full GCs while still capping bloat:**
  `java -XX:+UseLeanGC -XX:LeanHeadroomPercent=40 -XX:LeanMaxHeadroomSize=64m MyApp`
- **Inspect GC activity & phase timings:**
  `java -XX:+UseLeanGC -Xlog:gc=info,gc+heap=info,gc+phases=debug MyApp`

---

## 4. Honest Trade-Offs & Limitations

Be clear about what LeanGC **does well** and what it **does not try to do**:

### Where LeanGC Excels
- **Lowest real OS footprint (RSS) out of the box:** On 10 tested workloads (6 DaCapo + 4 GC benchmarks, JDK 29, no `-Xmx`), LeanGC used **2×–13.5× less Peak RSS than default G1** and up to **13× less than default Serial**.
- **Low native GC metadata overhead:** Even when other GCs are manually capped to `-Xmx = LeanGC Peak RSS`, G1, Parallel, and ZGC still overshoot LeanGC's actual RSS by **+24% to +91%** due to remembered sets, bitmaps, and region metadata.
- **Zero `-Xmx` guessing & automatic OS return:** When a 200 MiB cache drops to 8 MiB without `System.gc()` (`PhaseDropCacheBench`), LeanGC automatically shrinks from `260.8 MiB` Peak RSS down to **`57.7 MiB` End RSS**, whereas G1 (`-Xmx210m`) stays at **`263.7 MiB`** (returning 0 MiB) and default G1 stays at **`1,489.7 MiB`**.
- **Graceful under tight memory:** When forced down to LeanGC's actual Peak RSS on `TestGCOld` (`~127 MiB` RSS), ZGC throws `OutOfMemoryError`, Parallel slows down 7.6×, and Serial slows down 9.6× — while LeanGC runs cleanly with zero flags.
- **Strong on low-live-set / allocation-heavy workloads:** On DaCapo `sunflow` and `GCBench`, LeanGC beats both default G1 and default Serial in wall time while using 8.5×–12.7× less RSS.

### Real Limitations & Costs
- **Stop-the-World pauses:** LeanGC has **no concurrent marking or concurrent compaction**. Full GC pauses scale roughly with live set size (e.g., ~20–30 ms on small live sets like `sunflow`/`xalan`, ~130–200 ms on `pmd`/`TestGCOld`, up to ~350–400 ms on `batik`'s ~250 MiB spike). If your application requires guaranteed sub-10 ms tail latencies on large heaps, use **ZGC** or **Shenandoah** instead.
- **Lower peak throughput on large, constantly mutating live sets:** Keeping only 20% headroom forces much more frequent Full GCs than a 1–2 GiB heap. On DaCapo `pmd` (`~150 MiB` live ASTs), LeanGC uses **8.5× less RAM** than default G1 (`243 MiB` vs `2,073 MiB`), but takes **~1.8× longer wall time** (`42.6 s` vs `23.9 s`) and **~1.5× more CPU** (`123.5 s` vs `81.8 s`).
- **Periodic shrink needs light allocation activity:** The periodic Full GC check runs on minor-GC safepoints. If an application becomes **100% idle** (allocating zero bytes after dropping a cache), LeanGC will not wake up on a background timer to run a Full GC — memory will be reclaimed as soon as a few minor GCs occur or if `System.gc()` is called.
- **Minor GC is single-threaded:** Young space is intentionally kept small (1–10 MiB), so minor GCs are single-threaded. Very high thread counts (e.g., 32–64 allocating threads) may experience more frequent minor-GC safepoints unless `LeanNurseryMaxSize` is raised.
- **Not tuned for multi-terabyte heaps:** Reserving ~30 GiB zero-based compressed oops works well up to ~30 GiB; larger heaps require `-XX:-UseCompressedOops` and `-Xmx`, and STW full compaction pauses would grow into seconds on multi-gigabyte live sets.
- **Experimental / JDK 29 prototype:** LeanGC has passed HotSpot stress tests (`TestGCOld`, `TestGCBasher`, `TestSystemGC`), DaCapo workloads, and custom correctness tests, but has not been run through the full OpenJDK JTReg / JCK certification suites.

---

## 5. Summary Benchmark Numbers (JDK 29, 4 vCPU, 15 GiB RAM)

### Default Flags (No `-Xmx` / `-Xms` for Any GC)

| Workload | LeanGC Peak / End RSS | G1 Peak / End RSS | Serial Peak / End RSS | LeanGC vs G1 Wall Time |
|---|---:|---:|---:|---|
| DaCapo `pmd` | **243 M / 210 M** | 2,073 M / 2,073 M | 1,467 M / 326 M | 42.6 s vs 23.9 s *(8.5× less RAM)* |
| DaCapo `batik` | **331 M / 331 M** | 640 M / 640 M | 604 M / 604 M | 11.6 s vs 9.6 s *(1.9× less RAM)* |
| DaCapo `lusearch` | **143 M / 124 M** | 1,358 M / 993 M | 149 M / 137 M | 44.7 s vs 40.2 s *(9.5× less RAM)* |
| DaCapo `sunflow` | **102 M / 99 M** | 865 M / 746 M | 123 M / 119 M | **51.3 s vs 51.6 s** *(8.5× less RAM, faster Iter2)* |
| DaCapo `fop` | **165 M / 152 M** | 355 M / 355 M | 165 M / 165 M | 10.3 s vs 7.3 s *(2.2× less RAM)* |
| DaCapo `xalan` | **110 M / 102 M** | 893 M / 893 M | 111 M / 105 M | 16.0 s vs 13.4 s *(8.1× less RAM; 1.9× faster than Serial)* |
| `TestGCOld` (50M live) | **129 M / 129 M** | 1,739 M / 1,739 M | 1,401 M / 167 M | **4.34 s vs 6.20 s** *(13.5× less RAM)* |
| `TestGCBasher` (10s) | **245 M / 221 M** | 700 M / 700 M | 1,674 M / 380 M | **10.5 s vs 16.8 s** *(2.9× less RAM)* |
| `GCBench` (trees) | **109 M / 93 M** | 1,384 M / 1,384 M | 1,419 M / 119 M | **1.83 s vs 2.08 s** *(12.7× less RAM)* |
| `PhaseDropCache` (200M→8M) | **263 M / 60 M** | 1,490 M / 1,490 M | 1,509 M / 1,119 M | 8.02 s vs 5.09 s *(25× lower End RSS)* |
