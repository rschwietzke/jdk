#!/usr/bin/env python3
import argparse
import json
import os
import re
import resource
import statistics
import subprocess
import sys
import time
from pathlib import Path

BASE_DIR = Path("/home/antigravity/aot-bench")
JAVA = "/home/antigravity/rschwietzke/jdk/build/linux-x86_64-server-release/images/jdk/bin/java"
REN_JAR = str(BASE_DIR / "renaissance-gpl-0.16.2.jar")
DACAPO_JAR = str(BASE_DIR / "dacapo" / "dacapo-23.11-MR2-chopin.jar")
CACHE_DIR = BASE_DIR / "caches"
CACHE_DIR.mkdir(parents=True, exist_ok=True)

CONFIGS = [
    ("Base-JIT", None, None),
    ("AOT-Default", "", None),
    ("Phase1-DeepC2", "-XX:+UnlockDiagnosticVMOptions -XX:+AOTDeepOptimize", None),
    ("Phase2-UnseenC1", "-XX:+UnlockDiagnosticVMOptions -XX:+AOTDeepOptimize -XX:+AOTCompileUnseenTier2", None),
    ("Phase3-DeepEA", "-XX:+UnlockDiagnosticVMOptions -XX:+AOTDeepOptimize -XX:+AOTCompileUnseenTier2 -XX:+AOTDeepEA", None),
    ("Phase4-DeepPEA", "-XX:+UnlockDiagnosticVMOptions -XX:+AOTDeepOptimize -XX:+AOTCompileUnseenTier2 -XX:+AOTDeepEA -XX:+AOTDeepPEA", None),
]

REN_COMPLETED_RE = re.compile(r"iteration\s+(\d+)\s+completed\s+\(([0-9.]+)\s+ms\)")
DACAPO_WARMUP_RE = re.compile(r"completed warmup\s+(\d+)\s+in\s+(\d+)\s+msec")
DACAPO_PASSED_RE = re.compile(r"PASSED in\s+(\d+)\s+msec")
GC_PAUSE_RE = re.compile(r"Pause\s+(?:Young|Full|Remark|Cleanup).*?(\d+)M->(\d+)M\(\d+M\)\s+([0-9.]+)ms")
DEOPT_RE = re.compile(r"Uncommon trap|uncommon trap|\[deoptimization\]")
AOT_COMP_RE = re.compile(r"AOT Compilation.*?finished\s+\((\d+)\s+successful\s+out\s+of\s+(\d+)\s+total\)")
RSS_RE = re.compile(r"Maximum resident set size \(kbytes\):\s*(\d+)")

HAS_USR_TIME = Path("/usr/bin/time").exists()


def run_cmd(cmd, env=None, timeout=300):
    import tempfile
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    t0 = time.monotonic()
    with tempfile.TemporaryFile(mode="w+") as fout, tempfile.TemporaryFile(mode="w+") as ferr:
        p = subprocess.Popen(
            cmd,
            stdout=fout,
            stderr=ferr,
            env=merged_env,
        )
        _, status, rusage = os.wait4(p.pid, 0)
        fout.seek(0)
        ferr.seek(0)
        out = fout.read()
        err = ferr.read()
    rc = os.waitstatus_to_exitcode(status)
    elapsed = time.monotonic() - t0
    rss_mb = round(rusage.ru_maxrss / 1024.0, 1)
    return rc, out, err, elapsed, rss_mb


def parse_gc(text):
    gc_count = 0
    reclaimed_mb = 0
    gc_ms = 0.0
    for m in GC_PAUSE_RE.finditer(text):
        before, after, ms = int(m.group(1)), int(m.group(2)), float(m.group(3))
        gc_count += 1
        reclaimed_mb += max(0, before - after)
        gc_ms += ms
    return gc_count, reclaimed_mb, round(gc_ms, 2)


def parse_deopts(text):
    count = 0
    for line in text.splitlines():
        if "[deoptimization]" in line and ("uncommon trap" in line.lower() or "deopt" in line.lower()):
            count += 1
    return count


def parse_ren_iters(text):
    return [float(m.group(2)) for m in REN_COMPLETED_RE.finditer(text)]


def parse_dacapo_iters(text):
    iters = [float(m.group(2)) for m in DACAPO_WARMUP_RE.finditer(text)]
    m = DACAPO_PASSED_RE.search(text)
    if m:
        iters.append(float(m.group(1)))
    return iters


def assemble_cache(cfg_name, aot_opts, bench_id, bench_args):
    cache_path = CACHE_DIR / f"{bench_id}_{cfg_name}.aot"
    if cache_path.exists():
        cache_path.unlink()
    cmd = [
        JAVA, "-Xms1g", "-Xmx1g",
        f"-XX:AOTCacheOutput={cache_path}",
        "-Xlog:aot+compilation=info",
    ] + bench_args
    env = {}
    if aot_opts:
        env["JDK_AOT_VM_OPTIONS"] = aot_opts
    else:
        env.pop("JDK_AOT_VM_OPTIONS", None)
    rc, out, err, elapsed, _ = run_cmd(cmd, env=env, timeout=420)
    combined = out + "\n" + err
    size_mb = round(cache_path.stat().st_size / (1024 * 1024), 2) if cache_path.exists() else 0.0
    comp_summaries = AOT_COMP_RE.findall(combined)
    lock_m = re.search(r"AOTDeepSelectiveLock.*", combined)
    lock_summary = lock_m.group(0).strip() if lock_m else ""
    if rc != 0 or not cache_path.exists():
        print(f"  [WARN] Assembly failed for {bench_id} / {cfg_name} (rc={rc})", file=sys.stderr)
        for line in combined.splitlines()[-15:]:
            print("    ", line, file=sys.stderr)
        return None, round(elapsed, 2), size_mb, comp_summaries, lock_summary
    return str(cache_path), round(elapsed, 2), size_mb, comp_summaries, lock_summary


def run_suite_bench(suite, bench, train_args, prod_args, parse_iters, configs=None, tag=None):
    results = []
    bench_id = f"{suite}_{bench}" + (f"_{tag}" if tag else "")
    print(f"\n=== {bench_id} ===", flush=True)
    for cfg_name, aot_opts, _ in (configs or CONFIGS):
        entry = {"suite": suite, "bench": bench, "tag": tag or "matched", "config": cfg_name}
        cache_path = None
        if aot_opts is not None:
            cache_path, asm_s, cache_mb, comp_sums, lock_summary = assemble_cache(cfg_name, aot_opts, bench_id, train_args)
            entry["assembly_s"] = asm_s
            entry["cache_mb"] = cache_mb
            entry["aot_compiles"] = comp_sums
            entry["lock_summary"] = lock_summary
            if cache_path is None:
                entry["error"] = "assembly_failed"
                results.append(entry)
                continue
        else:
            entry["assembly_s"] = 0.0
            entry["cache_mb"] = 0.0
            entry["aot_compiles"] = []
            entry["lock_summary"] = ""

        cmd = [JAVA, "-Xms1g", "-Xmx1g"]
        if cache_path is not None:
            cmd.append(f"-XX:AOTCache={cache_path}")
        cmd += ["-Xlog:gc=info,deoptimization=info"] + prod_args
        rc, out, err, elapsed, rss_mb = run_cmd(cmd, timeout=300)
        combined = out + "\n" + err
        if rc != 0:
            print(f"  [WARN] Prod failed for {bench_id} / {cfg_name} (rc={rc})", file=sys.stderr)
            for line in combined.splitlines()[-15:]:
                print("    ", line, file=sys.stderr)
            entry["error"] = f"prod_failed_rc_{rc}"
            results.append(entry)
            continue

        iters = parse_iters(combined)
        gc_count, reclaimed_mb, gc_ms = parse_gc(combined)
        deopts = parse_deopts(combined)
        steady = round(statistics.median(iters[-3:]), 1) if len(iters) >= 3 else (round(iters[-1], 1) if iters else None)
        iter1 = round(iters[0], 1) if iters else None
        entry.update({
            "iters_ms": iters,
            "iter1_ms": iter1,
            "steady_ms": steady,
            "gc_count": gc_count,
            "gc_reclaimed_mb": reclaimed_mb,
            "gc_ms": gc_ms,
            "deopts": deopts,
            "wall_s": round(elapsed, 2),
            "rss_mb": rss_mb,
        })
        comp_str = ",".join(f"{s}/{t}" for s, t in entry["aot_compiles"])
        lock_short = ""
        if entry["lock_summary"]:
            lm = re.search(r"locked\s+(\d+)\s+of\s+(\d+)", entry["lock_summary"])
            pm = re.search(r"pea=(\d+)", entry["lock_summary"])
            if lm:
                lock_short = f"  locked={lm.group(1)}/{lm.group(2)}"
            if pm:
                lock_short += f" pea={pm.group(1)}"
        print(
            f"  {cfg_name:<16} iter1={str(iter1):>8}ms  steady={str(steady):>8}ms  "
            f"gc={gc_count:>3} ({reclaimed_mb:>5}MB, {gc_ms:>6}ms)  deopts={deopts:>5}  "
            f"asm={entry['assembly_s']:>5.1f}s  cache={entry['cache_mb']:>5.1f}MB  rss={rss_mb}  comp=[{comp_str}]{lock_short}",
            flush=True,
        )
        results.append(entry)
        if cache_path and Path(cache_path).exists():
            # Clean up large .aot files after measuring to keep disk tidy.
            Path(cache_path).unlink()
    return results


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=["ea", "renaissance", "dacapo", "shifted", "all"], default="all")
    parser.add_argument("--configs", default="")
    parser.add_argument("--ren-benches", default="scrabble,mnemonics,par-mnemonics,fj-kmeans,future-genetic,dec-tree,chi-square")
    parser.add_argument("--dacapo-benches", default="pmd,sunflow,lusearch,xalan,h2")
    parser.add_argument("--shifted-benches", default="pmd,sunflow,xalan")
    parser.add_argument("--ren-train", type=int, default=2)
    parser.add_argument("--ren-prod", type=int, default=6)
    parser.add_argument("--dacapo-train", type=int, default=2)
    parser.add_argument("--dacapo-prod", type=int, default=5)
    parser.add_argument("--out", default=str(BASE_DIR / "results.json"))
    args = parser.parse_args()

    selected_configs = CONFIGS
    if args.configs.strip():
        wanted = {x.strip() for x in args.configs.split(",") if x.strip()}
        selected_configs = [c for c in CONFIGS if c[0] in wanted]

    all_results = []
    if args.mode in ("renaissance", "all"):
        for b in [x.strip() for x in args.ren_benches.split(",") if x.strip()]:
            all_results += run_suite_bench(
                "renaissance",
                b,
                ["-jar", REN_JAR, "-r", str(args.ren_train), b],
                ["-jar", REN_JAR, "-r", str(args.ren_prod), b],
                parse_ren_iters,
                configs=selected_configs,
            )

    if args.mode in ("dacapo", "all"):
        for b in [x.strip() for x in args.dacapo_benches.split(",") if x.strip()]:
            all_results += run_suite_bench(
                "dacapo",
                b,
                ["-jar", DACAPO_JAR, "-n", str(args.dacapo_train), b],
                ["-jar", DACAPO_JAR, "-n", str(args.dacapo_prod), b],
                parse_dacapo_iters,
                configs=selected_configs,
            )

    if args.mode in ("shifted", "all"):
        for b in [x.strip() for x in args.shifted_benches.split(",") if x.strip()]:
            all_results += run_suite_bench(
                "dacapo",
                b,
                ["-jar", DACAPO_JAR, "-s", "small", "-n", "1", b],
                ["-jar", DACAPO_JAR, "-s", "default", "-n", "3", b],
                parse_dacapo_iters,
                configs=[c for c in selected_configs if c[0] in ("Base-JIT", "AOT-Default", "Phase2-UnseenC1", "Phase3-DeepEA", "Phase4-DeepPEA")],
                tag="shifted",
            )

    out_path = Path(args.out)
    out_path.write_text(json.dumps(all_results, indent=2))
    print(f"\nSaved {len(all_results)} records to {out_path}")


if __name__ == "__main__":
    main()
