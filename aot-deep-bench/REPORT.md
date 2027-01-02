# OpenJDK 29 "AOT-Deep" C1 + C2 + EA/PEA Prototype — Final Report

**Date:** 2027-01-02  
**Repository:** `rschwietzke/jdk` (20 modified HotSpot files on branch `aot-deep-pea`, leaving `master` clean)  
**Branch:** `aot-deep-pea` (diff against `master`) (`20 files changed, 2840 insertions(+), 205 deletions(-)`, 3,929 lines, 177 KB)

---

## 1. Executive Summary & Verdict

We prototyped an offline **"AOT-Deep"** compilation mode on OpenJDK 29 feeding Project Leyden's JEP 544 `AOTCodeCache` — giving C1 and C2 extra offline time for unseen-method compilation, deeper inlining, polymorphic devirtualization, large-array Escape Analysis (EA), Partial Escape Analysis (PEA), and nested-`Phi` `ReduceAllocationMerges` (RAM).

**Clear answer to the research question:**
- **On idiomatic modern-Java `record`/strategy/partial-escape workloads** ([EAExperiment.java](./EAExperiment.java) and [StreamsPEABench.java](./StreamsPEABench.java)), **AOT-Deep C2 EA/PEA is dramatic and rock-solid**: **10/10 at `0.00 B/op`** on `EAExperiment`, **4/4 PEA/EA `record` patterns at `0.00 B/op` (3.4×–17.5× faster)** on `StreamsPEABench`, **bit-for-bit correctness + mid-loop deopt safety** on [PEACorrectnessTest.java](./PEACorrectnessTest.java), and safe open-world 5th-implementation fallback on [OpenWorldB5Test.java](./OpenWorldB5Test.java).
- **On real-world DaCapo & Renaissance workloads**, pure C2 EA/PEA hits a **hard structural ceiling**: ~90% of surviving allocations are unconditional `GlobalEscape` objects stored into heap structures, and most remaining `NoEscape` objects are dynamic-length or loop-indexed arrays. Even after unlocking real-world `pea` hits from **`0 → 10`** via nested-`Phi` RAM, GC reclaimed volume moved by only **~0.06–0.12%**.
- **Bigger real-world opportunity discovered:** `AOT-Default` trails `Base-JIT` by **10–30%** on Renaissance steady state and **2.5–3×** on un-inlined `Stream` pipelines (`S1_streamRecordMapSum`: `1144 B/op / 1975 ns` vs `376 B/op / 731 ns` on `Base-JIT`) due to `UseAOTCacheCpuFeaturesOnly` (disabling AVX-512) and stale/conservative AOT inlining profiles — **not** missing EA/PEA.

**Verdict:** Archive this EA/PEA prototype as a completed study. The **nested-`Phi` `ReduceAllocationMerges` pass** in [escape.cpp](../src/hotspot/share/opto/escape.cpp) is the highest-ROI standalone C2 compiler contribution identified here; future AOT throughput work should target **AOT CPU-feature specialization and Stream/lambda inlining profiles** instead of further EA/PEA micro-extensions.

---

## 2. Prototype Architecture (Phases 1–4B)

All changes live in 20 HotSpot files (see `git diff master..aot-deep-pea`):

| Phase | Flags / Component | Key Files | Purpose |
|---|---|---|---|
| **Phase 1** | `-XX:+AOTDeepOptimize` | [cds_globals.hpp](../src/hotspot/share/cds/cds_globals.hpp), [bytecodeInfo.cpp](../src/hotspot/share/opto/bytecodeInfo.cpp), [doCall.cpp](../src/hotspot/share/opto/doCall.cpp) | Deeper offline C2 inlining budgets & call-site optimization |
| **Phase 2** | `-XX:+AOTCompileUnseenTier2` | [aotCompileBroker.cpp](../src/hotspot/share/compiler/aotCompileBroker.cpp), [compilationPolicy.cpp](../src/hotspot/share/compiler/compilationPolicy.cpp) | Pre-compile unseen classes/methods at Tier 2 (`A2`) during offline assembly |
| **Phase 3** | `-XX:+AOTDeepEA`, `AOTDeepSelectiveLock` (default `true`) | [compile.cpp](../src/hotspot/share/opto/compile.cpp), [compileBroker.cpp](../src/hotspot/share/compiler/compileBroker.cpp), [aotCodeCache.cpp](../src/hotspot/share/code/aotCodeCache.cpp), [output.cpp](../src/hotspot/share/opto/output.cpp) | Deeper EA (4-way poly inlining, larger array EA limit), Tier 5 deep-AOT lock applied selectively only to `A4` methods where deep optimization actually fired, plus post-dequeue `AP 4 -> A 4` upgrade fix |
| **Phase 4** | `-XX:+AOTDeepPEA` | [escape.cpp](../src/hotspot/share/opto/escape.cpp), [escape.hpp](../src/hotspot/share/opto/escape.hpp), [macro.cpp](../src/hotspot/share/opto/macro.cpp) | `B1` cold-branch allocation sinking (using `extract_projections(true, false)`, rewiring all `InitializeNode` memory projections + constructor `MemBarStoreStore`), `B3` dead post-merge store elimination, `B4` constant-length array merge RAM, `B6` loop-carried cluster scalarization |
| **Phase 4B** | Nested-`Phi` & `CheckCastPP` RAM + census | [escape.cpp](../src/hotspot/share/opto/escape.cpp), [escape.hpp](../src/hotspot/share/opto/escape.hpp), [memnode.cpp](../src/hotspot/share/opto/memnode.cpp) | `CheckCastPP` support in RAM + chained/nested `Region` `Phi` reduction (`Phi1 -> [CastPP/CheckCastPP ->] Phi2`, depth ≤ 3) using inner-first topological sorting, recursive selector `Phi`s, transitive SR object lists, and zero deoptimizer/runtime changes; debug-only `pea_log_census` & rejection histograms |

---

## 3. Correctness & Microbenchmark Results

### 3.1 `EAExperiment` (`Phase4-DeepPEA`)
- **Result:** **10/10 at `0.00 B/op`** (`locked 10 of 114 A4 methods`, `extra_inline=3, poly=2, large_arr=1, pea=4, elim_allocs=18`).
- Key speedups vs `Phase3-DeepEA` / baseline (earlier Phase 4 run):
  - `B1_rareEscapeBranch`: `16.00 B/op / 18.59 ns/op` → `0.00 B/op / 1.61 ns/op` (**11.5×**)
  - `B3_mergeWithMutation`: `16.00 B/op / 17.43 ns/op` → `0.00 B/op / 1.05 ns/op` (**16.6×**)
  - `B4_mergeArray`: `24.00 B/op / 29.91 ns/op` → `0.00 B/op / 0.49 ns/op` (**61×**)
  - `B6_loopRetainBest`: `272.00 B/op / 64.67 ns/op` → `0.00 B/op / 15.25 ns/op` (**4.2×**)
- Phase 4B regression check (latest build): `10/10 at 0.00 B/op` (`A1: 3.56`, `A2: 10.07`, `A3: 0.85`, `A4: 2.56`, `B1: 1.64`, `B2: 2.07`, `B3: 0.92`, `B4: 1.58`, `B5: 2.50`, `B6: 15.58 ns/op`).

### 3.2 `PEACorrectnessTest` (`B1`–`B8` + mid-loop deopt)
Source: [PEACorrectnessTest.java](./PEACorrectnessTest.java)  
- **`locked 6 of 82 A4 methods (pea=6, elim_allocs=10)`**, **`BIT-FOR-BIT MATCH: YES`** vs `Base-JIT`.
- Verified passes firing: `B1` cold-branch sink, `B4` array merge (`phi=256`), `B6` loop-cluster (`3 phis, 2 allocs`), `B7` nested `Phi` (`phi=349, 345`), and `B8` nested `CastPP -> Phi` (`phi=389, 355`).
- Exact deopt captures matched `Base-JIT` on `B6`, `B7`, and `B8` (`cap=6442489598705673,6442459533934614,6442481008771116`).

### 3.3 `OpenWorldB5Test` (5th implementation loaded post-AOT)
- `Phase1_4way: 0.00 B/op  checksum=OK`
- `Phase2_5thImpl: checksum=OK (sum=19999500000)`

---

## 4. Option C: Idiomatic Modern-Java Benchmark (`StreamsPEABench`)

Source: [StreamsPEABench.java](./StreamsPEABench.java) | Data: [results_streams_pea.json](./results/results_streams_pea.json)  
Run with `-Xms1g -Xmx1g`, separate GC/deopt logs, exact `ThreadMXBean.getThreadAllocatedBytes()`, median of 3 rounds post-warmup. **Checksums matched identically across all 4 configs; `deopts=0` on all 4 configs.**

| Benchmark | `Base-JIT` (`B/op` / `ns`) | `AOT-Default` (`B/op` / `ns`) | `Phase3-DeepEA` (`B/op` / `ns`) | **`Phase4-DeepPEA`** (`B/op` / `ns`) | Phase4 Pass / Outcome |
|---|---:|---:|---:|---:|---|
| `S1_streamRecordMapSum` | `376.00` / `731.09` | `1144.00` / `1901.43` | `1144.00` / `1773.46` | `1144.00` / `1974.67` | Un-inlined `Stream` ops in AOT |
| `S2_optionalChain` | `24.00` / `27.41` | `48.00` / `65.66` | `48.00` / `44.41` | `48.00` / `26.27` | `addp_not_splittable_load` + `cast_bad_ctrl` on `Optional` |
| `S3_record3WayParser` | `18.00` / `6.25` | `18.00` / `19.15` | `18.00` / `16.14` | `18.00` / `16.18` | `EncodeP` (`op=176`) user on `Phi` |
| **`S4_rareAuditRecord`** | `16.00` / `17.10` | `16.00` / `16.82` | `16.00` / `14.51` | **`0.00` / `0.96`** | **`B1` sink on `record Event` (`17.5×` vs AOT-Default)** |
| **`S5_argmaxRecord`** | `272.00` / `65.72` | `272.00` / `66.40` | `272.00` / `61.38` | **`0.00` / `14.85`** | **`B6` loop-cluster on `record Candidate` (`4.5×` vs AOT-Default)** |
| **`S6_polyStrategyRecord`** | `32.00` / `33.47` | `32.00` / `11.79` | **`0.00` / `3.30`** | **`0.00` / `3.49`** | **4-way poly + nested-`Phi` RAM (`phi=1020, 861`; `3.4×` vs AOT-Default)** |
| **`S7_mergeArrayAndMutate`** | `40.00` / `94.19` | `40.00` / `9.80` | `40.00` / `9.09` | **`0.00` / `2.06`** | **`B4` array merge + `B3` dead store (`4.8×` vs AOT-Default)** |
| `S8_boxedStreamReduce` | `1256.00` / `720.32` | `1256.00` / `1516.18` | `1256.00` / `1808.89` | `1256.00` / `1818.26` | Un-inlined boxed `Stream<Integer>` in AOT |

- **Assembly:** `AOT-Default` `4.64s` (`14.06 MB`), `Phase3-DeepEA` `4.39s` (`14.07 MB`, `locked 3/112, elim=7`), `Phase4-DeepPEA` `3.93s` (`14.25 MB`, `locked 6/118, pea=4, elim=13`).
- **GC pauses:** `gc=3` (`Phase4-DeepPEA`) vs `gc=4` (all other configs).
- **Key diagnostic insight from `StreamsPEABench`:**
  - Every `record` pattern whose merge/escape matches `B1`, `B3`, `B4`, `B6`, or nested-`Phi` RAM drops cleanly to **`0.00 B/op`** with **3.4×–17.5×** speedup.
  - `S3_record3WayParser` is blocked by the **exact same `EncodeP(176)` `Phi` user** that blocks `javaToExtendedDosTime` / `setTime` in DaCapo `spring` — handling `EncodeP` on a reducible `Phi` would unlock both `S3` and those `spring` methods.
  - `S1_streamRecordMapSum` (`376 → 1144 B/op`) and `S8_boxedStreamReduce` (`720 → 1818 ns/op`) expose a **much larger non-PEA AOT gap**: conservative AOT inlining leaves `Stream` pipeline stages un-inlined, tripling allocations and slowing throughput by 2.5× relative to `Base-JIT`.

---

## 5. Real-World DaCapo & Renaissance Summary (v4 → v5)

Saved in [results_v5_dac.json](./results/results_v5_dac.json), [results_v5_spring_shifted.json](./results/results_v5_spring_shifted.json), [results_v5_renA.json](./results/results_v5_renA.json), and [results_v5_renB.json](./results/results_v5_renB.json) (prior baselines in `results_v4_*.json`, `results_dac1.json`, `results_shifted.json`, `results_ren1.json`).

| Benchmark | v4 P4 `pea` | v5 P4 `locked (pea/elim)` | v5 P3 steady | v5 P4 steady | Δ steady (P4 vs P3) | v5 P3→P4 GC reclaimed | `deopts` |
|---|---:|---|---:|---:|---:|---|---:|
| `xalan` | 0 | `19/419 (3/42)` | `5128.0 ms` | `4526.0 ms` | `-11.7%` | `21585 → 21571 MB` (`gc_ms 273.18 → 261.29`) | 0 |
| `pmd` | 0 | `12/493 (1/35)` | `6639.0 ms` | `6566.0 ms` | `-1.1%` | `21643 → 21616 MB` (`gc_ms 1251.92 → 1174.69`) | 0 |
| `spring` (shifted) | 0 | `20/705 (5/35)` | `19989.0 ms` | `20030.0 ms` | `+0.2%` | `32552 → 34151 MB` | 0 |
| `scrabble` | 0 | `6/332 (0/18)` | `667.4 ms` | `588.2 ms` | `-11.9%` | `9759 → 9760 MB` | 0 |
| `rx-scrabble` | 0 | `6/312 (0/17)` | `259.0 ms` | `192.3 ms` | `-25.8%` | `1143 → 1143 MB` | 0 |
| `future-genetic` | 0 | `2/312 (1/4)` | `4273.9 ms` | `3877.9 ms` | `-9.3%` | `7954 → 7984 MB` | 0 |
| `mnemonics` | 0 | `1/266 (0/2)` | `5582.6 ms` | `5685.1 ms` | `+1.8%` | `35629 → 38143 MB` | 0 |
| `fj-kmeans` | 0 | `0/241 (0/0)` | `6813.8 ms` | `6297.9 ms` | `-7.6%` | `47035 → 47031 MB` | 0 |

### Why Real-World GC Volume Barely Moved (Census)
- In `scrabble`, `xalan`, `pmd`, and `spring` (`-s small -n 1`), **~90%** of surviving allocations are true `GlobalEscape` objects written to heap structures (`HashMap$Node`, AST/DOM nodes, Spring beans/maps, returned `String`s).
- Most remaining `NoEscape` objects are `array_dynlen` / `offset_bot` arrays (cannot be scalar-replaced) or `int[512]` (above `EliminateAllocationArraySizeLimit`).
- Single-run steady-state variance is high even when `pea=0` (`scrabble`, `rx-scrabble`, `fj-kmeans`); the real-world GC-bytes delta attributable to PEA is ~0.06–0.12% on `xalan`/`pmd`.

---

## 6. Cleanliness & Reproducibility Artifacts
- **HotSpot diff:** `git diff master..aot-deep-pea` (`20 files` on branch `aot-deep-pea`).
- **Benchmarks & harness:** [run_bench.py](./run_bench.py), [EAExperiment.java](./EAExperiment.java), [PEACorrectnessTest.java](./PEACorrectnessTest.java), [OpenWorldB5Test.java](./OpenWorldB5Test.java), [StreamsPEABench.java](./StreamsPEABench.java).
- **Temporary caches cleaned:** `/home/antigravity/aot-bench/caches/` is empty; `/tmp/streams_pea_*` and `/tmp/v5*` removed.
