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
 * @test TestLeanGCGreenTeaMark
 * @requires vm.gc.Lean
 * @summary Verify Green Tea page-FIFO marking parity, large Object[] splitting, and post-Phase-1 bitmap release
 * @modules java.management
 * @run main/othervm -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4 -Xmx256m
 *                   gc.lean.TestLeanGCGreenTeaMark
 * @run main/othervm -XX:+UseLeanGC -XX:-LeanGreenTeaMark -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4 -Xmx256m
 *                   gc.lean.TestLeanGCGreenTeaMark
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanGreenTeaMark
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx256m
 *                   gc.lean.TestLeanGCGreenTeaMark
 * @run main/othervm -XX:+UseLeanGC -XX:+LeanGreenTeaMark -XX:-LeanParallelFullGC -Xmx256m
 *                   gc.lean.TestLeanGCGreenTeaMark
 */

import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

public class TestLeanGCGreenTeaMark {
    static final class LeafNode {
        final int id;
        final long sig;

        LeafNode(int id) {
            this.id = id;
            this.sig = (id * 0x9E3779B97F4A7C15L) ^ 0x517CC1B727220A95L;
        }

        long hash() {
            return sig ^ (id * 31L);
        }
    }

    static final class GraphNode {
        final int id;
        GraphNode left;
        GraphNode right;
        LeafNode youngLink;

        GraphNode(int id) {
            this.id = id;
        }

        long hash() {
            long h = id * 0xBF58476D1CE4E5B9L;
            if (left != null) {
                h ^= Long.rotateLeft(left.id * 0x94D049BB133111EBL, 5);
            }
            if (right != null) {
                h ^= Long.rotateLeft(right.id * 0x2545F4914F6CDD1DL, 11);
            }
            if (youngLink != null) {
                h ^= Long.rotateLeft(youngLink.hash(), 17);
            }
            return h;
        }
    }

    static volatile Object blackhole;

    private static long readLinuxVmRssBytes() {
        try {
            Path p = Path.of("/proc/self/status");
            if (!Files.isReadable(p)) {
                return -1L;
            }
            List<String> lines = Files.readAllLines(p);
            for (String line : lines) {
                if (line.startsWith("VmRSS:")) {
                    String[] parts = line.trim().split("\\s+");
                    if (parts.length >= 2) {
                        return Long.parseLong(parts[1]) * 1024L;
                    }
                }
            }
        } catch (Exception ignored) {
        }
        return -1L;
    }

    private static long computeChecksum(LeafNode[] sparse,
                                        GraphNode[] dense,
                                        Object[] largeA,
                                        Object[] largeB,
                                        byte[][] ballast) {
        long acc = 0x123456789ABCDEF0L;
        for (int i = 0; i < sparse.length; i++) {
            acc = Long.rotateLeft(acc ^ sparse[i].hash(), 3);
        }
        for (int i = 0; i < dense.length; i++) {
            acc = Long.rotateLeft(acc ^ dense[i].hash(), 5);
        }
        for (int i = 0; i < largeA.length; i++) {
            if (largeA[i] != null) {
                LeafNode n = (LeafNode) largeA[i];
                acc = Long.rotateLeft(acc ^ n.hash() ^ i, 7);
            }
        }
        for (int i = 0; i < largeB.length; i++) {
            if (largeB[i] != null) {
                LeafNode n = (LeafNode) largeB[i];
                acc = Long.rotateLeft(acc ^ n.hash() ^ (i * 3L), 11);
            }
        }
        for (int i = 0; i < ballast.length; i++) {
            acc ^= ((long) ballast[i][0] & 0xFFL) << (i & 31);
        }
        return acc;
    }

    public static void main(String[] args) {
        // Build > 28 MiB of live data (well above 16 MiB Green Tea threshold):
        // 1. Sparse 8 KiB pages: interleave 1 live LeafNode with ~8 KiB dead padding.
        final int sparseCount = 2048;
        LeafNode[] sparse = new LeafNode[sparseCount];
        for (int i = 0; i < sparseCount; i++) {
            sparse[i] = new LeafNode(i + 1);
            blackhole = new byte[8000];
        }

        // 2. Dense 8 KiB pages: 80,000 tightly packed GraphNodes with deterministic cross-links.
        final int denseCount = 80_000;
        GraphNode[] dense = new GraphNode[denseCount];
        for (int i = 0; i < denseCount; i++) {
            dense[i] = new GraphNode(i + 10_000);
        }
        for (int i = 0; i < denseCount; i++) {
            dense[i].left = dense[(i * 7 + 3) % denseCount];
            dense[i].right = dense[(i * 13 + 11) % denseCount];
        }

        // 3. Large Object[]s exercising PartialArraySplitter alongside Green Tea page queues.
        Object[] largeA = new Object[65_536];
        Object[] largeB = new Object[131_072];
        for (int i = 0; i < largeA.length; i += 2) {
            largeA[i] = sparse[i % sparseCount];
        }
        for (int i = 0; i < largeB.length; i += 3) {
            largeB[i] = new LeafNode(500_000 + i);
        }

        // 4. Ballast (~24 MiB) to guarantee active span >> 16 MiB.
        byte[][] ballast = new byte[24][];
        for (int i = 0; i < ballast.length; i++) {
            ballast[i] = new byte[1024 * 1024];
            ballast[i][0] = (byte) (i + 17);
        }

        // 5. Reference objects on dense & sparse pages.
        @SuppressWarnings("unchecked")
        WeakReference<LeafNode>[] weakRefs = new WeakReference[1024];
        @SuppressWarnings("unchecked")
        SoftReference<LeafNode>[] softRefs = new SoftReference[1024];
        for (int i = 0; i < 1024; i++) {
            weakRefs[i] = new WeakReference<>(new LeafNode(900_000 + i));
            softRefs[i] = new SoftReference<>(sparse[i]);
        }

        // Promote Old structures, then link Old GraphNodes -> freshly allocated Young LeafNodes.
        System.gc();
        for (int i = 0; i < 4096; i++) {
            dense[i * 17].youngLink = new LeafNode(700_000 + i);
        }

        long expectedChecksum = computeChecksum(sparse, dense, largeA, largeB, ballast);

        // Trigger allocation-driven + explicit Full GCs.
        for (int round = 0; round < 3; round++) {
            for (int j = 0; j < 2048; j++) {
                blackhole = new byte[4096];
            }
            // Refresh Old -> Young links right before Full GC (identical deterministic ids)
            for (int i = 0; i < 4096; i++) {
                dense[i * 17].youngLink = new LeafNode(700_000 + i);
            }
            System.gc();
            long actual = computeChecksum(sparse, dense, largeA, largeB, ballast);
            if (actual != expectedChecksum) {
                throw new AssertionError("Checksum mismatch after round " + round
                        + ": expected " + expectedChecksum + ", got " + actual);
            }
        }

        int clearedWeaks = 0;
        for (int i = 0; i < 1024; i++) {
            if (weakRefs[i].get() == null) {
                clearedWeaks++;
            }
            if (softRefs[i].get() != sparse[i]) {
                throw new AssertionError("Strongly reachable SoftReference referent mismatch at " + i);
            }
        }
        if (clearedWeaks < 512) {
            throw new AssertionError("Expected dead WeakReferences to be cleared, got " + clearedWeaks);
        }

        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        long peakRss = readLinuxVmRssBytes();

        // Drop 95%+ of live data and verify heap & transient Green Tea memory release.
        sparse = null;
        dense = null;
        largeA = null;
        largeB = null;
        ballast = null;
        weakRefs = null;
        softRefs = null;
        blackhole = null;

        System.gc();
        System.gc();

        long endCommitted = mem.getHeapMemoryUsage().getCommitted();
        long endRss = readLinuxVmRssBytes();

        if (endCommitted > 24L * 1024 * 1024) {
            throw new AssertionError("Expected committed heap <= 24 MiB after drop, got "
                    + (endCommitted / (1024 * 1024)) + " MiB (peak=" + (peakCommitted / (1024 * 1024)) + " MiB)");
        }
        if (peakRss > 0 && endRss > 0 && endRss >= peakRss) {
            throw new AssertionError("Expected VmRSS to drop after releasing heap & Green Tea bitmap: peak="
                    + (peakRss / (1024 * 1024)) + " MiB, end=" + (endRss / (1024 * 1024)) + " MiB");
        }
    }
}
