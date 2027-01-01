/*
 * Copyright (c) 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 */

package gc.lean;

/**
 * @test id=hardening
 * @requires vm.gc.Lean & vm.bits == 64
 * @summary Tier 5 white-box hardening for LeanGC: LeanPageQueue & dual-queue overflow (G1),
 *          RefProc Single/partial-Multi/Old KeepAliveFinalRefsPhase under Green Tea (G2),
 *          idle SoftMaxHeapSize lowering & non-livelock, DisableExplicitGC, extreme bounds,
 *          concurrent MXBean storm, OOME recovery + dumpHeap (G3), and overlapping self-ref
 *          refArrayOop compaction, DensePrefix=20, UseAVX=0, empty-Old Green Tea, UseLargePages (G4)
 * @modules java.management jdk.management
 *
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx512m
 *                   gc.lean.TestLeanGCTier5Hardening g1_page_queue_overflow
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx512m
 *                   gc.lean.TestLeanGCTier5Hardening g1_page_queue_overflow
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4 -XX:ArrayMarkingMinStride=1
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx512m
 *                   gc.lean.TestLeanGCTier5Hardening g1_dual_queue_overflow
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:-LeanParallelFullGC -XX:ArrayMarkingMinStride=1
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx512m
 *                   gc.lean.TestLeanGCTier5Hardening g1_dual_queue_overflow
 *
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=0
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=400
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=100000
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 *
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:LeanPeriodicFullGCIntervalMs=300 -XX:LeanHeadroomPercent=50
 *                   -XX:LeanMaxHeadroomSize=64m -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g3_idle_softmax
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:+DisableExplicitGC -XX:LeanPeriodicFullGCIntervalMs=300
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g3_disable_explicit_gc
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:GCTimeRatio=0 -XX:LeanMaxAdaptiveHeadroomSize=9223372036854775807
 *                   -XX:LeanPeriodicFullGCIntervalMs=0
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g3_extreme_bounds
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:LeanPeriodicFullGCIntervalMs=200
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g3_concurrent_mxbean
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx64m
 *                   gc.lean.TestLeanGCTier5Hardening g3_oome_and_dumpheap
 *
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:+UseCompressedOops -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:-UseCompressedOops -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+IgnoreUnrecognizedVMOptions
 *                   -XX:+UseLeanGC -XX:UseAVX=0 -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:LeanDensePrefixPercent=20 -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:LeanDensePrefixPercent=20 -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:LeanNurseryMaxSize=20m -Xmx64m
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.lean.TestLeanGCTier5Hardening g4_empty_old_large_young
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:+UseLargePages -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_large_pages
 */

/**
 * @test id=check_unhandled_oops
 * @requires vm.gc.Lean & vm.bits == 64 & vm.debug
 * @summary Debug-only CheckUnhandledOops verification on Old-gen RefProc + Green Tea + refArrayOop overlap
 * @modules java.management jdk.management
 *
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=0
 *                   -XX:+CheckUnhandledOops -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=400
 *                   -XX:+CheckUnhandledOops -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UnlockExperimentalVMOptions
 *                   -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC
 *                   -XX:LeanParallelGCThreads=4 -XX:ReferencesPerThread=100000
 *                   -XX:+CheckUnhandledOops -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:-LeanParallelFullGC
 *                   -XX:+CheckUnhandledOops -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCTier5Hardening g2_refproc_greentea
 * @run main/othervm/timeout=240 -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4
 *                   -XX:+CheckUnhandledOops -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCTier5Hardening g4_refarray_overlap
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.io.IOException;
import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.lang.ref.PhantomReference;
import java.lang.ref.Reference;
import java.lang.ref.ReferenceQueue;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

public class TestLeanGCTier5Hardening {
    private static final long MB = 1024L * 1024L;
    static volatile Object blackhole;

    // -----------------------------------------------------------------------
    // Helper: MXBean Full GC count & HPROF validation
    // -----------------------------------------------------------------------
    private static long getFullGCCount() {
        long fullCount = 0;
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            String name = bean.getName();
            if (name != null && name.contains("Full")) {
                long c = bean.getCollectionCount();
                if (c >= 0) {
                    fullCount += c;
                }
            }
        }
        return fullCount;
    }

    private static void dumpAndVerifyHprof(HotSpotDiagnosticMXBean diag, boolean liveOnly) throws IOException {
        Path hprof = Files.createTempFile("leangc_t5_", ".hprof");
        try {
            // HotSpot dumpHeap requires target file not to pre-exist.
            Files.deleteIfExists(hprof);
            diag.dumpHeap(hprof.toAbsolutePath().toString(), liveOnly);
            if (!Files.exists(hprof)) {
                throw new AssertionError("HPROF file was not created: " + hprof);
            }
            long size = Files.size(hprof);
            if (size < 1024) {
                throw new AssertionError("HPROF file unexpectedly small (" + size + " bytes) for live=" + liveOnly);
            }
            byte[] header = new byte[18];
            try (var in = Files.newInputStream(hprof)) {
                int read = in.readNBytes(header, 0, header.length);
                String magic = new String(header, 0, read, StandardCharsets.US_ASCII);
                if (!magic.startsWith("JAVA PROFILE 1.0.")) {
                    throw new AssertionError("Invalid HPROF header: " + magic);
                }
            }
        } finally {
            Files.deleteIfExists(hprof);
        }
    }

    // -----------------------------------------------------------------------
    // Gap G1: LeanPageQueue multi-doubling overflow, wrap-around memcpy,
    //         refill_ring_from_overflow, FREE_C_HEAP_ARRAY & dual-queue overflow
    // -----------------------------------------------------------------------
    static final class SparseNode {
        final int id;
        final long sig;
        SparseNode n0;
        SparseNode n1;
        SparseNode n2;
        SparseNode n3;

        SparseNode(int id) {
            this.id = id;
            this.sig = (id * 0x9E3779B97F4A7C15L) ^ 0xBF58476D1CE4E5B9L;
        }

        long hash() {
            long h = sig ^ (id * 0x94D049BB133111EBL);
            if (n0 != null) h ^= Long.rotateLeft(n0.id * 31L, 3);
            if (n1 != null) h ^= Long.rotateLeft(n1.id * 131L, 11);
            if (n2 != null) h ^= Long.rotateLeft(n2.id * 257L, 19);
            if (n3 != null) h ^= Long.rotateLeft(n3.id * 521L, 29);
            return h;
        }
    }

    private static long checksumSparseDag(SparseNode[] nodes) {
        long acc = 0x517CC1B727220A95L;
        for (int i = 0; i < nodes.length; i++) {
            SparseNode n = nodes[i];
            if (n == null || n.id != i + 1) {
                throw new AssertionError("SparseNode corrupted at index " + i);
            }
            acc = Long.rotateLeft(acc ^ n.hash(), 5);
        }
        return acc;
    }

    private static void testG1PageQueueOverflow() {
        // 30,000 SparseNodes interleaved with ~8 KiB live byte[] keepers (~245 MiB inside -Xmx512m).
        // Each SparseNode occupies its own distinct 8 KiB page (>7x RingSize=4096).
        // Root fan-out + 4-way scrambled DAG forces:
        //   - initial push_overflow (0 -> 4096 -> 8192),
        //   - refill_ring_from_overflow() advancing _overflow_head > 0,
        //   - subsequent growth with circular wrap-around memcpy (8192 -> 16384 -> 32768),
        //   - reset_and_free_overflow() across multiple Full GCs,
        //   - post-compaction survival & heap shrink after keepers drop.
        final int N = 30_000;
        SparseNode[] all = new SparseNode[N];
        byte[][] keepers = new byte[N][];
        for (int i = 0; i < N; i++) {
            all[i] = new SparseNode(i + 1);
            byte[] k = new byte[8192];
            k[0] = (byte) (i & 0xFF);
            k[8191] = (byte) ((i >>> 8) & 0xFF);
            keepers[i] = k;
        }

        // Wire a high-fanout scrambled DAG across distant pages.
        for (int i = 0; i < N; i++) {
            all[i].n0 = all[(i * 7 + 13) % N];
            all[i].n1 = all[(i * 19 + 97) % N];
            all[i].n2 = all[(i * 37 + 509) % N];
            all[i].n3 = all[(i * 73 + 2027) % N];
        }

        // Keep an array of the first 10,000 nodes as an immediate wide root fan-out
        // (pushes > 4096 pages immediately), while keeping the remaining 20,000 reachable
        // exclusively through DAG links during GC #1 and #2.
        final int wideRootCount = 10_000;
        SparseNode[] wideRoot = Arrays.copyOf(all, wideRootCount);
        long expectedChecksum = checksumSparseDag(all);
        all = null; // Force traversal of nodes [10_000..29_999] strictly through DAG edges!

        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Run 2 Full GCs with all 30,000 sparse pages live (exercises overflow + free + re-overflow).
        for (int round = 0; round < 2; round++) {
            System.gc();
            // Spot-check keepers still intact.
            for (int i = 0; i < N; i += 97) {
                byte[] k = keepers[i];
                if (k[0] != (byte) (i & 0xFF) || k[8191] != (byte) ((i >>> 8) & 0xFF)) {
                    throw new AssertionError("Keeper byte[] corrupted at " + i + " round " + round);
                }
            }
        }
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 200L * MB) {
            throw new AssertionError("Expected peak committed >= 200 MiB for 30k sparse pages, got "
                    + (peakCommitted / MB) + " MiB");
        }

        // Drop all 30,000 ~8 KiB keepers; force full compaction & uncommit.
        keepers = null;
        System.gc();
        System.gc();

        // Reconstruct all 30,000 nodes via BFS from wideRoot and verify exact DAG checksum.
        SparseNode[] recovered = new SparseNode[N];
        int found = 0;
        int[] queue = new int[N];
        int qh = 0, qt = 0;
        for (SparseNode root : wideRoot) {
            int idx = root.id - 1;
            if (recovered[idx] == null) {
                recovered[idx] = root;
                queue[qt++] = idx;
                found++;
            }
        }
        while (qh < qt) {
            SparseNode cur = recovered[queue[qh++]];
            SparseNode[] neighbors = {cur.n0, cur.n1, cur.n2, cur.n3};
            for (SparseNode nb : neighbors) {
                int idx = nb.id - 1;
                if (recovered[idx] == null) {
                    recovered[idx] = nb;
                    queue[qt++] = idx;
                    found++;
                }
            }
        }
        if (found != N) {
            throw new AssertionError("Lost SparseNodes after page-queue overflow compaction: found "
                    + found + " of " + N);
        }
        long actualChecksum = checksumSparseDag(recovered);
        if (actualChecksum != expectedChecksum) {
            throw new AssertionError("Sparse DAG checksum mismatch: expected " + expectedChecksum
                    + ", got " + actualChecksum);
        }

        long endCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (endCommitted > 64L * MB || endCommitted >= peakCommitted / 2) {
            throw new AssertionError("Expected committed heap to shrink significantly after dropping keepers: peak="
                    + (peakCommitted / MB) + " MiB, end=" + (endCommitted / MB) + " MiB");
        }
    }

    private static void testG1DualQueueOverflow() {
        // Run with -XX:ArrayMarkingMinStride=1:
        // 32,000 Object[4] arrays (each length 4 > ArrayMarkingMinStride=1 -> routed to
        // LeanMarkTaskQueue & PartialArraySplitter, overflowing its 16,384-slot ring into
        // _overflow_stack) linked to 7,500 sparse SparseNodes interleaved with byte[8192]
        // keepers (> 7,500 distinct non-typeArray 8 KiB pages -> simultaneously overflowing
        // LeanPageQueue's 4,096-slot ring!).
        final int arrCount = 32_000;
        final int sparseCount = 7_500;

        SparseNode[] sparse = new SparseNode[sparseCount];
        byte[][] keepers = new byte[sparseCount][];
        for (int i = 0; i < sparseCount; i++) {
            sparse[i] = new SparseNode(i + 1);
            byte[] k = new byte[8192];
            k[0] = (byte) (i & 0xFF);
            keepers[i] = k;
        }
        for (int i = 0; i < sparseCount; i++) {
            sparse[i].n0 = sparse[(i * 5 + 11) % sparseCount];
            sparse[i].n1 = sparse[(i * 17 + 23) % sparseCount];
        }

        Object[][] arrs = new Object[arrCount][];
        for (int i = 0; i < arrCount; i++) {
            arrs[i] = new Object[4];
        }
        for (int i = 0; i < arrCount; i++) {
            arrs[i][0] = arrs[(i * 7 + 3) % arrCount];
            arrs[i][1] = arrs[(i * 13 + 17) % arrCount];
            arrs[i][2] = sparse[i % sparseCount];
            arrs[i][3] = sparse[(i * 3 + 7) % sparseCount];
        }

        long expectedSparse = checksumSparseDag(sparse);
        long expectedArrs = checksumDualArrays(arrs);

        // Two Full GCs while keepers pin sparse pages across >7,500 pages.
        System.gc();
        System.gc();

        // Drop keepers and compact again.
        keepers = null;
        System.gc();

        long actualSparse = checksumSparseDag(sparse);
        long actualArrs = checksumDualArrays(arrs);
        if (actualSparse != expectedSparse) {
            throw new AssertionError("Dual-queue overflow sparse checksum mismatch");
        }
        if (actualArrs != expectedArrs) {
            throw new AssertionError("Dual-queue overflow Object[4] checksum mismatch");
        }
    }

    private static long checksumDualArrays(Object[][] arrs) {
        long acc = 0x2545F4914F6CDD1DL;
        for (int i = 0; i < arrs.length; i++) {
            Object[] a = arrs[i];
            if (a == null || a.length != 4) {
                throw new AssertionError("Dual Object[4] corrupted at " + i);
            }
            if (a[0] != arrs[(i * 7 + 3) % arrs.length] || a[1] != arrs[(i * 13 + 17) % arrs.length]) {
                throw new AssertionError("Dual Object[4] array cross-link corrupted at " + i);
            }
            SparseNode s2 = (SparseNode) a[2];
            SparseNode s3 = (SparseNode) a[3];
            acc = Long.rotateLeft(acc ^ s2.hash() ^ Long.rotateRight(s3.hash(), 9) ^ i, 3);
        }
        return acc;
    }

    // -----------------------------------------------------------------------
    // Gap G2: RefProcThreadModel::Single, partial-Multi, Old-Gen
    //         KeepAliveFinalRefsPhase under Green Tea & CheckUnhandledOops
    // -----------------------------------------------------------------------
    static final class DeepChain {
        final int id;
        final byte[] data;
        final DeepChain next;

        DeepChain(int id, int depth) {
            this.id = id;
            this.data = new byte[48 + (id & 15)];
            for (int i = 0; i < data.length; i++) {
                data[i] = (byte) ((id * 29 + i) & 0xFF);
            }
            this.next = (depth > 1) ? new DeepChain(id * 13 + depth, depth - 1) : null;
        }

        long verifyAndChecksum(int expectedId, int depth) {
            if (id != expectedId) {
                throw new AssertionError("DeepChain id mismatch: expected " + expectedId + ", got " + id);
            }
            int expectedLen = 48 + (expectedId & 15);
            if (data == null || data.length != expectedLen) {
                throw new AssertionError("DeepChain payload length mismatch for id=" + expectedId);
            }
            long h = expectedId * 0x9E3779B97F4A7C15L;
            for (int i = 0; i < data.length; i++) {
                byte exp = (byte) ((expectedId * 29 + i) & 0xFF);
                if (data[i] != exp) {
                    throw new AssertionError("DeepChain payload corrupted at id=" + expectedId + " i=" + i);
                }
                h = Long.rotateLeft(h ^ (exp & 0xFFL), 5);
            }
            if (depth > 1) {
                if (next == null) {
                    throw new AssertionError("DeepChain truncated at id=" + expectedId);
                }
                h ^= Long.rotateLeft(next.verifyAndChecksum(expectedId * 13 + depth, depth - 1), 11);
            } else if (next != null) {
                throw new AssertionError("DeepChain unexpected extra node at id=" + expectedId);
            }
            return h;
        }
    }

    static final ConcurrentHashMap<Integer, FinalHolder> RESCUED_HOLDERS = new ConcurrentHashMap<>();
    static final AtomicInteger FINALIZED_COUNT = new AtomicInteger();

    static final class FinalHolder {
        final int id;
        final DeepChain chain;
        final Object[] payload;
        final int expectedHolderHash;
        final int expectedPayloadHash;
        final long expectedChecksum;

        FinalHolder(int id) {
            this.id = id;
            this.chain = new DeepChain(id * 100 + 1, 6);
            // Every 32nd holder uses a large Object[4096] so KeepAliveFinalRefsPhase
            // exercises PartialArraySplitter alongside Green Tea + PreservedMarks.
            int arrLen = ((id & 31) == 0) ? 4096 : 256;
            this.payload = new Object[arrLen];
            for (int i = 0; i < arrLen; i += 4) {
                this.payload[i] = new DeepChain(id * 10_000 + i + 7, 2);
            }
            // Force identityHashCode on both holder and payload to stress PreservedMarks.
            this.expectedHolderHash = System.identityHashCode(this);
            this.expectedPayloadHash = System.identityHashCode(this.payload);
            this.expectedChecksum = computeChecksum();
        }

        long computeChecksum() {
            long h = chain.verifyAndChecksum(id * 100 + 1, 6);
            for (int i = 0; i < payload.length; i += 4) {
                DeepChain leaf = (DeepChain) payload[i];
                h ^= Long.rotateLeft(leaf.verifyAndChecksum(id * 10_000 + i + 7, 2) ^ i, 7);
            }
            return h;
        }

        void verifyIntegrity() {
            if (System.identityHashCode(this) != expectedHolderHash) {
                throw new AssertionError("Holder identityHashCode mutated for id=" + id);
            }
            if (System.identityHashCode(payload) != expectedPayloadHash) {
                throw new AssertionError("Payload identityHashCode mutated for id=" + id);
            }
            long actual = computeChecksum();
            if (actual != expectedChecksum) {
                throw new AssertionError("Rescued FinalHolder checksum mismatch for id=" + id);
            }
        }

        @SuppressWarnings("removal")
        @Override
        protected void finalize() {
            // Resurrect into static map so post-finalization GC verifies kept-alive subgraph!
            RESCUED_HOLDERS.put(id, this);
            FINALIZED_COUNT.incrementAndGet();
        }
    }

    @SuppressWarnings("removal")
    private static void testG2RefProcGreenTea() throws InterruptedException {
        RESCUED_HOLDERS.clear();
        FINALIZED_COUNT.set(0);

        // >= 22 MiB live ballast guarantees mark_span >> 16 MiB Green Tea gate.
        byte[][] ballast = new byte[22][];
        for (int i = 0; i < ballast.length; i++) {
            ballast[i] = new byte[1024 * 1024];
            ballast[i][0] = (byte) (i + 3);
            ballast[i][ballast[i].length - 1] = (byte) (i * 7 + 1);
        }

        // 640 Old finalizable holders -> with ReferencesPerThread=400, ceil(640/400) = 2 workers
        // (1 < 2 < 4 partial-worker Multi); with 0 -> 4 workers; with 100000 -> Single!
        final int finalCount = 640;
        FinalHolder[] holders = new FinalHolder[finalCount];
        for (int i = 0; i < finalCount; i++) {
            holders[i] = new FinalHolder(i + 1);
        }

        // WeakReferences & PhantomReferences (both dead and strongly reachable) promoted to Old.
        final int refCount = 256;
        ReferenceQueue<Object> phantomQueue = new ReferenceQueue<>();
        @SuppressWarnings("unchecked")
        WeakReference<DeepChain>[] deadWeaks = new WeakReference[refCount];
        @SuppressWarnings("unchecked")
        WeakReference<DeepChain>[] liveWeaks = new WeakReference[refCount];
        @SuppressWarnings("unchecked")
        SoftReference<DeepChain>[] sharedSofts = new SoftReference[refCount];
        @SuppressWarnings("unchecked")
        WeakReference<DeepChain>[] sharedWeaks = new WeakReference[refCount];
        @SuppressWarnings("unchecked")
        PhantomReference<Object>[] deadPhantoms = new PhantomReference[refCount];

        DeepChain[] liveTargets = new DeepChain[refCount];
        Object[] deadPhantomTargets = new Object[refCount];
        DeepChain[] deadWeakTargets = new DeepChain[refCount];
        for (int i = 0; i < refCount; i++) {
            liveTargets[i] = new DeepChain(700_000 + i, 2);
            liveWeaks[i] = new WeakReference<>(liveTargets[i]);

            deadWeakTargets[i] = new DeepChain(800_000 + i, 2);
            deadWeaks[i] = new WeakReference<>(deadWeakTargets[i]);

            DeepChain shared = new DeepChain(900_000 + i, 2);
            sharedSofts[i] = new SoftReference<>(shared);
            sharedWeaks[i] = new WeakReference<>(shared);

            deadPhantomTargets[i] = new byte[512];
            deadPhantoms[i] = new PhantomReference<>(deadPhantomTargets[i], phantomQueue);
        }

        // Step 1: Promote EVERYTHING into Old while strongly reachable (above 16 MiB Green Tea gate).
        System.gc();

        // Verify all objects survived promotion cleanly.
        for (int i = 0; i < finalCount; i += 17) {
            holders[i].verifyIntegrity();
        }

        // Step 2: Drop strong references to Old finalizable holders and dead Weak/Phantom targets.
        holders = null;
        deadWeakTargets = null;
        deadPhantomTargets = null;

        // Trigger Old-gen Full GC under Green Tea -> KeepAliveFinalRefsPhase must trace all 640
        // FinalHolder subgraphs (chains + Object[256]/Object[4096] + PreservedMarks).
        System.gc();

        // Wait for finalizers to run and resurrect all 640 holders.
        long deadline = System.nanoTime() + 15_000_000_000L;
        while (FINALIZED_COUNT.get() < finalCount && System.nanoTime() < deadline) {
            System.runFinalization();
            Thread.sleep(50);
            if (FINALIZED_COUNT.get() < finalCount) {
                System.gc();
            }
        }
        if (FINALIZED_COUNT.get() != finalCount || RESCUED_HOLDERS.size() != finalCount) {
            throw new AssertionError("Expected all " + finalCount + " finalizers to run, got count="
                    + FINALIZED_COUNT.get() + ", mapSize=" + RESCUED_HOLDERS.size());
        }

        // Step 3: Run another Green Tea Full GC on the resurrected subgraphs, then verify every single one!
        System.gc();
        for (int i = 1; i <= finalCount; i++) {
            FinalHolder fh = RESCUED_HOLDERS.get(i);
            if (fh == null) {
                throw new AssertionError("Missing rescued FinalHolder id=" + i);
            }
            fh.verifyIntegrity();
        }

        // Verify WeakReference & SoftReference+WeakReference semantics.
        int clearedWeaks = 0;
        for (int i = 0; i < refCount; i++) {
            if (deadWeaks[i].get() == null) {
                clearedWeaks++;
            }
            if (liveWeaks[i].get() != liveTargets[i]) {
                throw new AssertionError("Live WeakReference cleared unexpectedly at " + i);
            }
            DeepChain s = sharedSofts[i].get();
            DeepChain w = sharedWeaks[i].get();
            if (s != null && w != s) {
                throw new AssertionError("REF_SOFT -> REF_WEAK invariant broken at " + i);
            }
        }
        if (clearedWeaks < refCount - 8) {
            throw new AssertionError("Expected nearly all dead WeakReferences cleared, got " + clearedWeaks);
        }

        // Verify dead PhantomReferences were enqueued.
        int enqueuedPhantoms = 0;
        long pDeadline = System.nanoTime() + 5_000_000_000L;
        while (enqueuedPhantoms < refCount && System.nanoTime() < pDeadline) {
            Reference<?> ref = phantomQueue.poll();
            if (ref != null) {
                ref.clear();
                enqueuedPhantoms++;
            } else {
                Thread.sleep(20);
            }
        }
        if (enqueuedPhantoms < refCount / 2) {
            throw new AssertionError("Expected PhantomReferences to be enqueued, got " + enqueuedPhantoms);
        }

        // Verify ballast survived untouched and keep refs alive through end of test.
        for (int i = 0; i < ballast.length; i++) {
            if (ballast[i][0] != (byte) (i + 3) || ballast[i][ballast[i].length - 1] != (byte) (i * 7 + 1)) {
                throw new AssertionError("Ballast corrupted at " + i);
            }
        }
        if (deadPhantoms.length != refCount) {
            throw new AssertionError("Unexpected phantom array length");
        }
        RESCUED_HOLDERS.clear();
    }

    // -----------------------------------------------------------------------
    // Gap G3: Idle SoftMaxHeapSize lowering, sub-live zero-livelock,
    //         DisableExplicitGC vs idle reclaim, extreme 2C bounds,
    //         concurrent MXBean storm, Green Tea OOME + dumpHeap
    // -----------------------------------------------------------------------
    private static void testG3IdleSoftMaxAndNoLivelock() throws InterruptedException {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);

        // Retain ~24 MiB live data with deterministic checksum under LeanHeadroomPercent=50.
        List<byte[]> live = new ArrayList<>(96);
        long expectedSum = 0;
        for (int i = 0; i < 96; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) (i + 11);
            b[b.length - 1] = (byte) (i * 5 + 3);
            expectedSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
            live.add(b);
        }
        // Promote into Old so committed expands to ~24 MiB live + ~50% headroom (~36-40 MiB).
        System.gc();

        // Wait for the initial idle GC (after LeanPeriodicFullGCIntervalMs=300) to settle so
        // _idle_gc_done becomes true before we test runtime SoftMaxHeapSize lowering!
        Thread.sleep(1500);
        long committedBefore = mem.getHeapMemoryUsage().getCommitted();
        long fullBefore = getFullGCCount();
        if (committedBefore < 32L * MB) {
            throw new AssertionError("Expected committed >= 32 MiB under 50% headroom before SoftMax lowering, got "
                    + (committedBefore / MB) + " MiB");
        }

        // Part A: Lower SoftMaxHeapSize to 28 MiB WHILE COMPLETELY IDLE (zero allocations, no System.gc()).
        diag.setVMOption("SoftMaxHeapSize", String.valueOf(28L * MB));
        Thread.sleep(2000);

        long fullAfterLower = getFullGCCount();
        long committedAfterLower = mem.getHeapMemoryUsage().getCommitted();
        if (fullAfterLower <= fullBefore) {
            throw new AssertionError("Expected service_tick() to trigger idle Full GC after SoftMaxHeapSize lowering: "
                    + "fullBefore=" + fullBefore + ", fullAfter=" + fullAfterLower);
        }
        if (committedAfterLower >= committedBefore || committedAfterLower > 31L * MB) {
            throw new AssertionError("Expected committed heap to shrink under idle SoftMaxHeapSize=28m: "
                    + "before=" + (committedBefore / MB) + " MiB, after=" + (committedAfterLower / MB) + " MiB");
        }

        // Part B: Lower SoftMaxHeapSize to 1 byte (far below ~24 MiB live used) and verify ZERO livelock!
        diag.setVMOption("SoftMaxHeapSize", "1");
        // Allow the single re-armed idle Full GC to complete and record _last_seen_soft_max_heap_size = 1.
        Thread.sleep(1500);
        long stableFullCount = getFullGCCount();

        // Stay idle for 2500ms (>8x LeanPeriodicFullGCIntervalMs=300); must execute ZERO extra Full GCs.
        Thread.sleep(2500);
        long afterWindowFullCount = getFullGCCount();
        if (afterWindowFullCount != stableFullCount) {
            throw new AssertionError("Livelock detected with SoftMaxHeapSize=1 below live set: "
                    + "stable=" + stableFullCount + ", after2500ms=" + afterWindowFullCount);
        }

        // Verify live data integrity.
        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Live data checksum mismatch after idle SoftMaxHeapSize tests");
        }
    }

    private static void testG3DisableExplicitGC() throws InterruptedException {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Allocate ~64 MiB spike with checksums.
        List<byte[]> spike = new ArrayList<>(256);
        for (int i = 0; i < 256; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) (i + 1);
            b[b.length - 1] = (byte) (i * 3 + 5);
            spike.add(b);
        }
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 48L * MB) {
            throw new AssertionError("Expected peak committed >= 48 MiB, got " + (peakCommitted / MB) + " MiB");
        }

        // Retain only ~2 MiB live data and immediately call System.gc() (must be ignored under -XX:+DisableExplicitGC).
        List<byte[]> kept = new ArrayList<>(spike.subList(0, 8));
        spike = null;
        // Touch a small allocation right before checking so service_tick() idle timer is fresh (< 300ms).
        blackhole = new byte[64 * 1024];
        long fullBeforeExplicit = getFullGCCount();
        System.gc();
        System.gc();
        long fullAfterExplicit = getFullGCCount();
        long committedAfterExplicit = mem.getHeapMemoryUsage().getCommitted();

        if (fullAfterExplicit != fullBeforeExplicit) {
            throw new AssertionError("Expected -XX:+DisableExplicitGC to block System.gc(): before="
                    + fullBeforeExplicit + ", after=" + fullAfterExplicit);
        }
        if (committedAfterExplicit < 48L * MB) {
            throw new AssertionError("Expected heap still committed after blocked System.gc(), got "
                    + (committedAfterExplicit / MB) + " MiB");
        }

        // Now remain completely idle; LeanServiceThread::service_tick() MUST still reclaim memory!
        blackhole = null;
        Thread.sleep(2500);

        long fullAfterIdle = getFullGCCount();
        long committedAfterIdle = mem.getHeapMemoryUsage().getCommitted();
        if (fullAfterIdle <= fullAfterExplicit) {
            throw new AssertionError("Expected service_tick() to run idle Full GC even with -XX:+DisableExplicitGC");
        }
        if (committedAfterIdle > 20L * MB) {
            throw new AssertionError("Expected idle reclaim <= 20 MiB under -XX:+DisableExplicitGC, got "
                    + (committedAfterIdle / MB) + " MiB (peak=" + (peakCommitted / MB) + " MiB)");
        }

        for (int i = 0; i < kept.size(); i++) {
            byte[] b = kept.get(i);
            if (b[0] != (byte) (i + 1) || b[b.length - 1] != (byte) (i * 3 + 5)) {
                throw new AssertionError("Kept data corrupted at " + i);
            }
        }
    }

    private static void testG3ExtremeBounds() throws InterruptedException {
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        if (!"0".equals(diag.getVMOption("GCTimeRatio").getValue())) {
            throw new AssertionError("Expected GCTimeRatio=0");
        }
        if (!String.valueOf(Long.MAX_VALUE).equals(diag.getVMOption("LeanMaxAdaptiveHeadroomSize").getValue())) {
            throw new AssertionError("Expected LeanMaxAdaptiveHeadroomSize=" + Long.MAX_VALUE);
        }
        if (!"0".equals(diag.getVMOption("LeanPeriodicFullGCIntervalMs").getValue())) {
            throw new AssertionError("Expected LeanPeriodicFullGCIntervalMs=0");
        }

        // Allocate ~16 MiB live data + ~80 MiB churn to exercise GCTimeRatio=0 & max_intx cap.
        List<byte[]> live = new ArrayList<>(64);
        long expectedSum = 0;
        for (int i = 0; i < 64; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) (i + 19);
            b[b.length - 1] = (byte) (i * 7 + 13);
            expectedSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
            live.add(b);
        }
        for (int i = 0; i < 320; i++) {
            blackhole = new byte[256 * 1024];
        }
        System.gc();

        // With LeanPeriodicFullGCIntervalMs=0, sleeping idle must perform ZERO periodic idle GCs.
        long fullBeforeSleep = getFullGCCount();
        Thread.sleep(1000);
        long fullAfterSleep = getFullGCCount();
        if (fullAfterSleep != fullBeforeSleep) {
            throw new AssertionError("Expected zero idle Full GCs with LeanPeriodicFullGCIntervalMs=0, got delta="
                    + (fullAfterSleep - fullBeforeSleep));
        }

        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Checksum mismatch under extreme 2C bounds");
        }

        live.clear();
        blackhole = null;
        System.gc();
        long endCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (endCommitted > 20L * MB) {
            throw new AssertionError("Expected clean shrink <= 20 MiB after drop, got " + (endCommitted / MB) + " MiB");
        }
    }

    private static void testG3ConcurrentMXBeanStorm() throws Throwable {
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        AtomicBoolean stop = new AtomicBoolean(false);
        AtomicReference<Throwable> failure = new AtomicReference<>();
        AtomicLong mutations = new AtomicLong();

        String[] headroomPcts = {"5", "20", "50", "80", "100"};
        String[] gcCpuPcts = {"15", "35", "50", "75", "90"};
        String[] adaptiveCaps = {
            String.valueOf(1L * MB),
            String.valueOf(16L * MB),
            String.valueOf(64L * MB),
            String.valueOf(128L * MB),
            String.valueOf(Long.MAX_VALUE)
        };
        String[] softMaxVals = {
            "0",
            String.valueOf(16L * MB),
            String.valueOf(32L * MB),
            String.valueOf(64L * MB),
            String.valueOf(128L * MB)
        };

        // 4 concurrent MXBean flag-mutation threads.
        Thread[] flagThreads = new Thread[4];
        for (int t = 0; t < flagThreads.length; t++) {
            final int tid = t;
            flagThreads[t] = new Thread(() -> {
                int step = tid;
                try {
                    while (!stop.get()) {
                        diag.setVMOption("LeanHeadroomPercent", headroomPcts[step % headroomPcts.length]);
                        diag.setVMOption("LeanMaxGCCPUPercent", gcCpuPcts[step % gcCpuPcts.length]);
                        diag.setVMOption("LeanMaxAdaptiveHeadroomSize", adaptiveCaps[step % adaptiveCaps.length]);
                        diag.setVMOption("SoftMaxHeapSize", softMaxVals[step % softMaxVals.length]);
                        mutations.addAndGet(4);
                        step++;
                    }
                } catch (Throwable ex) {
                    failure.compareAndSet(null, ex);
                    stop.set(true);
                }
            }, "MXBeanMutator-" + t);
        }

        // 2 concurrent allocator / GC threads retaining checksummed live objects.
        Thread[] allocThreads = new Thread[2];
        for (int t = 0; t < allocThreads.length; t++) {
            final int tid = t;
            allocThreads[t] = new Thread(() -> {
                try {
                    byte[][] retained = new byte[64][];
                    for (int i = 0; i < retained.length; i++) {
                        retained[i] = new byte[64 * 1024];
                        retained[i][0] = (byte) (tid * 31 + i);
                    }
                    int iter = 0;
                    while (!stop.get()) {
                        blackhole = new byte[32 * 1024];
                        if ((iter & 127) == 0) {
                            System.gc();
                        }
                        if ((iter & 31) == 0) {
                            for (int i = 0; i < retained.length; i++) {
                                if (retained[i][0] != (byte) (tid * 31 + i)) {
                                    throw new AssertionError("Retained array corrupted in alloc thread " + tid);
                                }
                            }
                        }
                        iter++;
                    }
                } catch (Throwable ex) {
                    failure.compareAndSet(null, ex);
                    stop.set(true);
                }
            }, "AllocChurn-" + t);
        }

        for (Thread th : flagThreads) th.start();
        for (Thread th : allocThreads) th.start();

        Thread.sleep(2500);
        stop.set(true);

        for (Thread th : flagThreads) th.join(10_000);
        for (Thread th : allocThreads) th.join(10_000);

        if (failure.get() != null) {
            throw failure.get();
        }
        if (mutations.get() < 200) {
            throw new AssertionError("Expected >= 200 concurrent MXBean mutations, got " + mutations.get());
        }
    }

    private static void testG3OomeAndDumpHeap() throws IOException {
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);

        // Build ~20 MiB live structured graph (above 16 MiB Green Tea gate) inside -Xmx64m.
        final int nodeCount = 2000;
        SparseNode[] graph = new SparseNode[nodeCount];
        for (int i = 0; i < nodeCount; i++) {
            graph[i] = new SparseNode(i + 1);
        }
        for (int i = 0; i < nodeCount; i++) {
            graph[i].n0 = graph[(i * 7 + 3) % nodeCount];
            graph[i].n1 = graph[(i * 13 + 11) % nodeCount];
        }
        byte[][] ballast = new byte[20][];
        for (int i = 0; i < ballast.length; i++) {
            ballast[i] = new byte[1024 * 1024];
            ballast[i][0] = (byte) (i + 5);
        }
        long expectedChecksum = checksumSparseDag(graph);

        // Promote to Old and activate Green Tea.
        System.gc();

        // Trigger genuine OutOfMemoryError under Green Tea.
        boolean caughtOome = false;
        List<byte[]> oomList = new ArrayList<>();
        try {
            for (int i = 0; i < 256; i++) {
                oomList.add(new byte[1024 * 1024]);
            }
        } catch (OutOfMemoryError expected) {
            caughtOome = true;
        } finally {
            oomList.clear();
            oomList = null;
        }
        if (!caughtOome) {
            throw new AssertionError("Expected OutOfMemoryError under -Xmx64m");
        }

        // Clean recovery: GC, verify graph & ballast, allocate fresh objects cleanly.
        System.gc();
        if (checksumSparseDag(graph) != expectedChecksum) {
            throw new AssertionError("Graph corrupted after OOME recovery under Green Tea");
        }
        for (int i = 0; i < ballast.length; i++) {
            if (ballast[i][0] != (byte) (i + 5)) {
                throw new AssertionError("Ballast corrupted after OOME recovery at " + i);
            }
        }
        byte[] postRecovery = new byte[2 * 1024 * 1024];
        postRecovery[0] = 42;
        if (postRecovery[0] != 42) {
            throw new AssertionError("Post-recovery allocation check failed");
        }

        // Heap dumps under active Green Tea: live=false and live=true.
        dumpAndVerifyHprof(diag, false);
        dumpAndVerifyHprof(diag, true);

        // Drop 20 MiB live data, trigger Full GC + uncommit + Green Tea disclaim, then post-uncommit HPROF.
        graph = null;
        ballast = null;
        postRecovery = null;
        System.gc();
        System.gc();
        dumpAndVerifyHprof(diag, true);
    }

    // -----------------------------------------------------------------------
    // Gap G4: Self-referential overlapping Phase 4 compaction, all lengths 0..128
    //         + stride boundaries, Class<?>[], String[][], Object[][][],
    //         LeanDensePrefixPercent=20, UseAVX=0, empty-Old large-Young, UseLargePages
    // -----------------------------------------------------------------------
    static final class Tag {
        final int id;
        final long magic;

        Tag(int id) {
            this.id = id;
            this.magic = (id * 0x9E3779B97F4A7C15L) ^ 0xA5A5A5A55A5A5A5AL;
        }

        void verify(int expectedId) {
            if (id != expectedId || magic != ((expectedId * 0x9E3779B97F4A7C15L) ^ 0xA5A5A5A55A5A5A5AL)) {
                throw new AssertionError("Tag corrupted: expected " + expectedId + ", got " + id);
            }
        }
    }

    private static int[] buildBoundaryLengths() {
        List<Integer> lens = new ArrayList<>();
        for (int l = 0; l <= 128; l++) {
            lens.add(l);
        }
        int[] bases = {256, 512, 1024, 2048, 8192};
        int[] deltas = {-17, -16, -15, -2, -1, 0, 1, 2, 15, 16, 17};
        for (int b : bases) {
            for (int d : deltas) {
                lens.add(b + d);
            }
        }
        int[] res = new int[lens.size()];
        for (int i = 0; i < lens.size(); i++) {
            res[i] = lens.get(i);
        }
        return res;
    }

    private static void testG4RefArrayOverlap() {
        // Allocate a small 4 KiB dead leading hole immediately before a giant self-referential
        // Object[16385] so Phase 4 slides the array down by ~4 KiB onto an OVERLAPPING lower address!
        List<Object> deadHoles = new ArrayList<>();
        deadHoles.add(new byte[4096]); // 4 KiB leading dead hole

        Object[] giantSelf = new Object[16_385];
        Arrays.fill(giantSelf, giantSelf);

        // Interleave live & dead 4 KiB holes so LeanDensePrefixPercent=20 creates filler objects
        // inside the dense prefix AND still slides giantSelf2 onto an overlapping lower address!
        List<Tag> densePrefixAnchors = new ArrayList<>();
        for (int i = 0; i < 64; i++) {
            densePrefixAnchors.add(new Tag(1_000 + i));
            deadHoles.add(new byte[4096]);
        }
        // Bigger dead gap after dense prefix + 4 KiB hole right before giantSelfMixed
        for (int i = 0; i < 256; i++) {
            deadHoles.add(new byte[8192]);
        }
        deadHoles.add(new byte[4096]);

        Object[] giantSelfMixed = new Object[16_385];
        for (int i = 0; i < giantSelfMixed.length; i++) {
            if ((i & 1) == 0) {
                giantSelfMixed[i] = giantSelfMixed;
            } else if ((i & 7) == 1) {
                giantSelfMixed[i] = new Tag(200_000 + i);
            }
        }

        // All lengths 0..128 plus 256/512/1024/2048/8192 +/- {1,2,15,16,17} interleaved with
        // non-array objects, typeArrays, and dead holes (flushes LeanAdjustPrefetchRing at every boundary).
        int[] lengths = buildBoundaryLengths();
        Object[][] varied = new Object[lengths.length][];
        for (int li = 0; li < lengths.length; li++) {
            int len = lengths[li];
            Object[] arr = new Object[len];
            if (len > 0) {
                arr[0] = new Tag(500_000 + li);
                if (len > 1) {
                    arr[len - 1] = new Tag(600_000 + li);
                }
                for (int j = 1; j < len - 1; j += 17) {
                    arr[j] = ((j & 1) == 0) ? arr : new Tag(700_000 + li * 10_000 + j);
                }
            }
            varied[li] = arr;
            if ((li & 3) == 0) {
                deadHoles.add(new byte[256]);
            }
        }

        // Typed reference arrays: Class<?>[], String[][], Object[][][]
        Class<?>[] classArr = new Class<?>[65];
        Class<?>[] sampleClasses = {
            Object.class, String.class, Integer.class, Tag.class,
            byte[].class, Object[].class, TestLeanGCTier5Hardening.class
        };
        for (int i = 0; i < classArr.length; i++) {
            classArr[i] = sampleClasses[i % sampleClasses.length];
        }

        String[][] str2D = new String[33][];
        for (int r = 0; r < str2D.length; r++) {
            str2D[r] = new String[17];
            for (int c = 0; c < 17; c++) {
                if (((r + c) & 1) == 0) {
                    str2D[r][c] = "row-" + r + "-col-" + c;
                }
            }
        }

        Object[][][] obj3D = new Object[17][9][];
        for (int x = 0; x < 17; x++) {
            for (int y = 0; y < 9; y++) {
                obj3D[x][y] = new Object[5];
                obj3D[x][y][0] = new Tag(9_000_000 + x * 100 + y);
                obj3D[x][y][2] = obj3D[x][y]; // inner self-ref
                obj3D[x][y][4] = sampleClasses[(x + y) % sampleClasses.length];
            }
        }

        // Promote everything to Old, then drop ALL dead holes so Phase 4 MUST slide overlapping arrays!
        System.gc();
        deadHoles.clear();
        deadHoles = null;

        for (int round = 0; round < 3; round++) {
            for (int j = 0; j < 1024; j++) {
                blackhole = new byte[2048];
            }
            // Mutate Old->Young slots before Full GC.
            if (giantSelfMixed.length > 3) {
                giantSelfMixed[1] = new Tag(200_001);
                giantSelfMixed[9] = new Tag(200_009);
            }
            System.gc();
        }

        // Verify giant self-referential arrays.
        for (int i = 0; i < giantSelf.length; i++) {
            if (giantSelf[i] != giantSelf) {
                throw new AssertionError("giantSelf[" + i + "] self-reference broken after overlapping slide");
            }
        }
        for (int i = 0; i < giantSelfMixed.length; i++) {
            if ((i & 1) == 0) {
                if (giantSelfMixed[i] != giantSelfMixed) {
                    throw new AssertionError("giantSelfMixed[" + i + "] self-reference broken");
                }
            } else if ((i & 7) == 1) {
                ((Tag) giantSelfMixed[i]).verify(200_000 + i);
            } else if (giantSelfMixed[i] != null) {
                throw new AssertionError("giantSelfMixed[" + i + "] expected null");
            }
        }

        // Verify dense prefix anchors.
        for (int i = 0; i < densePrefixAnchors.size(); i++) {
            densePrefixAnchors.get(i).verify(1_000 + i);
        }

        // Verify all 0..128 & stride-boundary arrays.
        for (int li = 0; li < lengths.length; li++) {
            int len = lengths[li];
            Object[] arr = varied[li];
            if (arr.length != len) {
                throw new AssertionError("Length corrupted at li=" + li);
            }
            if (len > 0) {
                ((Tag) arr[0]).verify(500_000 + li);
                if (len > 1) {
                    ((Tag) arr[len - 1]).verify(600_000 + li);
                }
                for (int j = 1; j < len - 1; j++) {
                    if ((j - 1) % 17 == 0) {
                        if ((j & 1) == 0) {
                            if (arr[j] != arr) {
                                throw new AssertionError("Self-ref broken at len=" + len + " j=" + j);
                            }
                        } else {
                            ((Tag) arr[j]).verify(700_000 + li * 10_000 + j);
                        }
                    } else if (arr[j] != null) {
                        throw new AssertionError("Expected null at len=" + len + " j=" + j);
                    }
                }
            }
        }

        // Verify Class<?>[], String[][], Object[][][].
        for (int i = 0; i < classArr.length; i++) {
            if (classArr[i] != sampleClasses[i % sampleClasses.length]) {
                throw new AssertionError("Class<?>[] entry mismatch at " + i);
            }
        }
        for (int r = 0; r < str2D.length; r++) {
            for (int c = 0; c < 17; c++) {
                if (((r + c) & 1) == 0) {
                    String exp = "row-" + r + "-col-" + c;
                    if (!exp.equals(str2D[r][c])) {
                        throw new AssertionError("String[][] mismatch at [" + r + "][" + c + "]");
                    }
                } else if (str2D[r][c] != null) {
                    throw new AssertionError("String[][] expected null at [" + r + "][" + c + "]");
                }
            }
        }
        for (int x = 0; x < 17; x++) {
            for (int y = 0; y < 9; y++) {
                ((Tag) obj3D[x][y][0]).verify(9_000_000 + x * 100 + y);
                if (obj3D[x][y][1] != null || obj3D[x][y][3] != null) {
                    throw new AssertionError("Object[][][] expected null at [" + x + "][" + y + "]");
                }
                if (obj3D[x][y][2] != obj3D[x][y]) {
                    throw new AssertionError("Object[][][] self-ref broken at [" + x + "][" + y + "]");
                }
                if (obj3D[x][y][4] != sampleClasses[(x + y) % sampleClasses.length]) {
                    throw new AssertionError("Object[][][] Class ref broken at [" + x + "][" + y + "]");
                }
            }
        }
    }

    private static void testG4EmptyOldLargeYoung() {
        // Launched with -XX:LeanNurseryMaxSize=20m -Xmx64m -XX:+LeanGreenTeaMark:
        // _young_reserved is 20 MiB, so mark_span = [young_base, old_top) >= 20 MiB >= 16 MiB
        // even when Old is completely empty! Allocate small Young graph and trigger Full GC directly.
        final int N = 512;
        SparseNode[] youngNodes = new SparseNode[N];
        for (int i = 0; i < N; i++) {
            youngNodes[i] = new SparseNode(i + 1);
        }
        for (int i = 0; i < N; i++) {
            youngNodes[i].n0 = youngNodes[(i * 7 + 1) % N];
            youngNodes[i].n1 = youngNodes[(i * 13 + 5) % N];
        }
        long expected = checksumSparseDag(youngNodes);

        // Full GC #1: Old is empty, Young holds youngNodes, mark_span >= 20 MiB activates Green Tea.
        System.gc();
        if (checksumSparseDag(youngNodes) != expected) {
            throw new AssertionError("Checksum mismatch after empty-Old large-Young Green Tea Full GC #1");
        }

        // Full GC #2 with additional freshly allocated Young nodes linked from Old.
        for (int i = 0; i < N; i += 4) {
            youngNodes[i].n2 = new SparseNode(i + 1);
        }
        System.gc();
        for (int i = 0; i < N; i += 4) {
            if (youngNodes[i].n2 == null || youngNodes[i].n2.id != i + 1) {
                throw new AssertionError("Young link corrupted after Full GC #2 at " + i);
            }
        }
    }

    private static void testG4LargePages() {
        // Launched with -XX:+UseLargePages -XX:+LeanGreenTeaMark -Xmx128m:
        // Verify graceful non-pinning / fallback, active Green Tea marking, and post-drop uncommit.
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        final int N = 4096;
        SparseNode[] nodes = new SparseNode[N];
        for (int i = 0; i < N; i++) {
            nodes[i] = new SparseNode(i + 1);
        }
        for (int i = 0; i < N; i++) {
            nodes[i].n0 = nodes[(i * 11 + 3) % N];
            nodes[i].n1 = nodes[(i * 23 + 7) % N];
        }
        byte[][] ballast = new byte[24][];
        for (int i = 0; i < ballast.length; i++) {
            ballast[i] = new byte[1024 * 1024];
            ballast[i][0] = (byte) (i + 9);
        }
        long expected = checksumSparseDag(nodes);

        System.gc();
        System.gc();
        if (checksumSparseDag(nodes) != expected) {
            throw new AssertionError("Checksum mismatch under +UseLargePages + Green Tea");
        }

        ballast = null;
        System.gc();
        System.gc();
        if (checksumSparseDag(nodes) != expected) {
            throw new AssertionError("Checksum mismatch after uncommit under +UseLargePages");
        }
        long endCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (endCommitted > 24L * MB) {
            throw new AssertionError("Expected committed <= 24 MiB after drop under +UseLargePages, got "
                    + (endCommitted / MB) + " MiB");
        }
    }

    public static void main(String[] args) throws Throwable {
        if (args.length != 1) {
            throw new IllegalArgumentException("Expected 1 mode argument");
        }
        switch (args[0]) {
            case "g1_page_queue_overflow"   -> testG1PageQueueOverflow();
            case "g1_dual_queue_overflow"   -> testG1DualQueueOverflow();
            case "g2_refproc_greentea"      -> testG2RefProcGreenTea();
            case "g3_idle_softmax"          -> testG3IdleSoftMaxAndNoLivelock();
            case "g3_disable_explicit_gc"   -> testG3DisableExplicitGC();
            case "g3_extreme_bounds"        -> testG3ExtremeBounds();
            case "g3_concurrent_mxbean"     -> testG3ConcurrentMXBeanStorm();
            case "g3_oome_and_dumpheap"     -> testG3OomeAndDumpHeap();
            case "g4_refarray_overlap"      -> testG4RefArrayOverlap();
            case "g4_empty_old_large_young" -> testG4EmptyOldLargeYoung();
            case "g4_large_pages"           -> testG4LargePages();
            default -> throw new IllegalArgumentException("Unknown mode: " + args[0]);
        }
    }
}
