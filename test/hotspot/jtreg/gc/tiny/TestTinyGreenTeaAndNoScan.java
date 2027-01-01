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
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 */

package gc.tiny;

/*
 * @test TestTinyGreenTeaAndNoScan
 * @summary Exercise Green Tea 8 KiB sub-page FIFO marking, noscan Old regions, and refArrayOop SIMD/SWAR scanning
 * @requires vm.gc.Tiny
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m gc.tiny.TestTinyGreenTeaAndNoScan
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:-UseCompressedOops -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m gc.tiny.TestTinyGreenTeaAndNoScan
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:-UseCompactObjectHeaders -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m gc.tiny.TestTinyGreenTeaAndNoScan
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:UseAVX=0 -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m gc.tiny.TestTinyGreenTeaAndNoScan
 */

import java.lang.ref.PhantomReference;
import java.lang.ref.ReferenceQueue;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

public class TestTinyGreenTeaAndNoScan {

    // Pointer-free leaf POJO (nonstatic_oop_map_count() == 0)
    static final class LeafPojo {
        final long a;
        final int b;
        final double c;
        final byte d;

        LeafPojo(long seed) {
            this.a = seed * 0x9E3779B97F4A7C15L;
            this.b = (int) (seed ^ (seed >>> 16));
            this.c = seed * 0.25;
            this.d = (byte) (seed & 0x7F);
        }

        long checksum() {
            return a ^ ((long) b << 17) ^ Double.doubleToRawLongBits(c) ^ d;
        }
    }

    // Pointer-bearing graph node
    static final class GraphNode {
        GraphNode left;
        GraphNode right;
        Object payload;
        final long id;

        GraphNode(long id, Object payload) {
            this.id = id;
            this.payload = payload;
        }
    }

    static volatile Object blackhole;

    private static long mix(long h, long v) {
        h ^= v + 0x9E3779B97F4A7C15L + (h << 6) + (h >>> 2);
        return h;
    }

    public static void main(String[] args) {
        // 1. Build diverse noscan objects (all 8 primitive arrays + pointer-free LeafPojo)
        List<Object> noscanKeep = new ArrayList<>();
        long expectedNoscanHash = 0;

        for (int i = 0; i < 400; i++) {
            boolean[] za = new boolean[(i % 37) + 1];
            byte[]    ba = new byte[(i % 251) + 1];
            short[]   sa = new short[(i % 127) + 1];
            char[]    ca = new char[(i % 127) + 1];
            int[]     ia = new int[(i % 97) + 1];
            long[]    la = new long[(i % 63) + 1];
            float[]   fa = new float[(i % 63) + 1];
            double[]  da = new double[(i % 31) + 1];
            LeafPojo  lp = new LeafPojo(i + 1L);

            za[0] = (i & 1) == 0;
            ba[ba.length - 1] = (byte) i;
            sa[0] = (short) (i * 3);
            ca[ca.length - 1] = (char) ('A' + (i % 26));
            ia[0] = i * 7;
            la[la.length - 1] = i * 13L;
            fa[0] = i * 1.5f;
            da[da.length - 1] = i * 2.25;

            if (i % 2 == 0) {
                noscanKeep.add(za);
                noscanKeep.add(ba);
                noscanKeep.add(sa);
                noscanKeep.add(ca);
                noscanKeep.add(ia);
                noscanKeep.add(la);
                noscanKeep.add(fa);
                noscanKeep.add(da);
                noscanKeep.add(lp);

                expectedNoscanHash = mix(expectedNoscanHash, za[0] ? 1 : 0);
                expectedNoscanHash = mix(expectedNoscanHash, ba[ba.length - 1]);
                expectedNoscanHash = mix(expectedNoscanHash, sa[0]);
                expectedNoscanHash = mix(expectedNoscanHash, ca[ca.length - 1]);
                expectedNoscanHash = mix(expectedNoscanHash, ia[0]);
                expectedNoscanHash = mix(expectedNoscanHash, la[la.length - 1]);
                expectedNoscanHash = mix(expectedNoscanHash, Float.floatToRawIntBits(fa[0]));
                expectedNoscanHash = mix(expectedNoscanHash, Double.doubleToRawLongBits(da[da.length - 1]));
                expectedNoscanHash = mix(expectedNoscanHash, lp.checksum());
            } else {
                // Dead noscan objects to create sparse/dead noscan regions
                blackhole = ba;
                blackhole = lp;
            }
        }

        // 2. Build sparse & dense 8 KiB sub-page graphs + humongous primitive & ref arrays
        // Sparse: allocate padding between kept GraphNodes so each 8 KiB sub-page has 1 live rep
        GraphNode sparseHead = null;
        long expectedSparseSum = 0;
        for (int i = 0; i < 600; i++) {
            GraphNode node = new GraphNode(i + 1000L, new LeafPojo(i + 5000L));
            node.left = sparseHead;
            sparseHead = node;
            expectedSparseSum += node.id;
            // Allocate ~10 KiB dead padding between sparse nodes so nodes land on distinct 8 KiB sub-pages
            blackhole = new byte[10240];
        }

        // Dense: tightly packed GraphNode ring so many live objects share each 8 KiB sub-page
        int denseCount = 4000;
        GraphNode[] denseNodes = new GraphNode[denseCount];
        long expectedDenseSum = 0;
        for (int i = 0; i < denseCount; i++) {
            denseNodes[i] = new GraphNode(i + 1L, new byte[(i % 19) + 1]);
            expectedDenseSum += denseNodes[i].id;
        }
        for (int i = 0; i < denseCount; i++) {
            denseNodes[i].left = denseNodes[(i + 1) % denseCount];
            denseNodes[i].right = denseNodes[(i + 37) % denseCount];
        }

        // Humongous primitive array + humongous refArray
        byte[] humPrim = new byte[256 * 1024];
        humPrim[0] = 42;
        humPrim[humPrim.length - 1] = 99;
        Object[] humRef = new Object[40000];
        for (int i = 0; i < humRef.length; i += 17) {
            humRef[i] = denseNodes[i % denseCount];
        }

        // 3. Test refArrayOop SIMD/SWAR edge lengths (dense and sparse)
        int[] edgeLens = { 0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 256, 257, 2047, 2048, 2049, 4096 };
        Object[][] refArrays = new Object[edgeLens.length * 2][];
        long expectedRefSum = 0;
        for (int t = 0; t < edgeLens.length; t++) {
            int len = edgeLens[t];
            Object[] dense = new Object[len];
            Object[] sparse = new Object[len];
            for (int j = 0; j < len; j++) {
                GraphNode g = denseNodes[(t * 31 + j) % denseCount];
                dense[j] = g;
                expectedRefSum += g.id;
                if ((j % 11) == 0 || j == len - 1) {
                    sparse[j] = g;
                    expectedRefSum += g.id;
                }
            }
            refArrays[t * 2] = dense;
            refArrays[t * 2 + 1] = sparse;
        }

        // 4. Reference processing with noscan referents (Soft/Weak/Phantom)
        ReferenceQueue<Object> rq = new ReferenceQueue<>();
        SoftReference<byte[]> softNoscan = new SoftReference<>(new byte[1024]);
        WeakReference<LeafPojo> weakNoscan = new WeakReference<>(new LeafPojo(999L), rq);
        PhantomReference<byte[]> phantomNoscan = new PhantomReference<>(new byte[512], rq);

        // Trigger multiple Young GCs to promote into Old (both scan and noscan)
        for (int round = 0; round < 12; round++) {
            for (int k = 0; k < 200; k++) {
                blackhole = new byte[4096];
                blackhole = new Object[64];
            }
        }

        // Trigger Old/Mixed and Full Compact GCs (with VerifyBeforeGC/VerifyAfterGC)
        System.gc();
        for (int round = 0; round < 6; round++) {
            byte[][] tmp = new byte[512][];
            for (int k = 0; k < tmp.length; k++) {
                tmp[k] = new byte[1024];
            }
            blackhole = tmp;
        }
        System.gc();

        // Drop half of denseNodes array references and trigger another GC to force Tier 1/Tier 2 compaction
        for (int i = 0; i < denseCount; i += 2) {
            denseNodes[i].payload = new int[4];
        }
        System.gc();

        // 5. Verify all checksums and invariants
        long actualNoscanHash = 0;
        for (int i = 0; i < noscanKeep.size(); i += 9) {
            boolean[] za = (boolean[]) noscanKeep.get(i);
            byte[]    ba = (byte[])    noscanKeep.get(i + 1);
            short[]   sa = (short[])   noscanKeep.get(i + 2);
            char[]    ca = (char[])    noscanKeep.get(i + 3);
            int[]     ia = (int[])     noscanKeep.get(i + 4);
            long[]    la = (long[])    noscanKeep.get(i + 5);
            float[]   fa = (float[])   noscanKeep.get(i + 6);
            double[]  da = (double[])  noscanKeep.get(i + 7);
            LeafPojo  lp = (LeafPojo)  noscanKeep.get(i + 8);

            actualNoscanHash = mix(actualNoscanHash, za[0] ? 1 : 0);
            actualNoscanHash = mix(actualNoscanHash, ba[ba.length - 1]);
            actualNoscanHash = mix(actualNoscanHash, sa[0]);
            actualNoscanHash = mix(actualNoscanHash, ca[ca.length - 1]);
            actualNoscanHash = mix(actualNoscanHash, ia[0]);
            actualNoscanHash = mix(actualNoscanHash, la[la.length - 1]);
            actualNoscanHash = mix(actualNoscanHash, Float.floatToRawIntBits(fa[0]));
            actualNoscanHash = mix(actualNoscanHash, Double.doubleToRawLongBits(da[da.length - 1]));
            actualNoscanHash = mix(actualNoscanHash, lp.checksum());
        }
        if (actualNoscanHash != expectedNoscanHash) {
            throw new AssertionError("Noscan checksum mismatch: " + actualNoscanHash + " != " + expectedNoscanHash);
        }

        long actualSparseSum = 0;
        GraphNode cur = sparseHead;
        while (cur != null) {
            actualSparseSum += cur.id;
            if (!(cur.payload instanceof LeafPojo)) {
                throw new AssertionError("Corrupted sparse payload");
            }
            cur = cur.left;
        }
        if (actualSparseSum != expectedSparseSum) {
            throw new AssertionError("Sparse sum mismatch: " + actualSparseSum + " != " + expectedSparseSum);
        }

        long actualDenseSum = 0;
        for (GraphNode gn : denseNodes) {
            actualDenseSum += gn.id;
        }
        if (actualDenseSum != expectedDenseSum) {
            throw new AssertionError("Dense sum mismatch: " + actualDenseSum + " != " + expectedDenseSum);
        }

        if (humPrim[0] != 42 || humPrim[humPrim.length - 1] != 99) {
            throw new AssertionError("Humongous primitive array corrupted");
        }
        for (int i = 0; i < humRef.length; i += 17) {
            if (humRef[i] != denseNodes[i % denseCount]) {
                throw new AssertionError("Humongous refArray pointer adjust corrupted at " + i);
            }
        }

        long actualRefSum = 0;
        for (Object[] arr : refArrays) {
            for (Object o : arr) {
                if (o != null) {
                    actualRefSum += ((GraphNode) o).id;
                }
            }
        }
        if (actualRefSum != expectedRefSum) {
            throw new AssertionError("RefArray sum mismatch: " + actualRefSum + " != " + expectedRefSum);
        }

        // Weak/phantom referents should be cleared after System.gc()
        if (weakNoscan.get() != null) {
            throw new AssertionError("WeakReference to noscan LeafPojo was not cleared");
        }
        // Keep references alive through test end
        blackhole = softNoscan;
        blackhole = phantomNoscan;
        blackhole = rq;
    }
}
