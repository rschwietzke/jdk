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

package gc.lowmem;

/**
 * @test TestLowmemGCVerify
 * @requires vm.gc.Lowmem
 * @summary Verify LowmemGC heap, BOT, CardTable, references, preserved marks, Small/Medium/Large, and Tier1/Tier2 compaction
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLowmemGC -Xmx64m
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.lowmem.TestLowmemGCVerify
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLowmemGC -Xmx64m -XX:ParallelGCThreads=1
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.lowmem.TestLowmemGCVerify
 */

import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

public class TestLowmemGCVerify {
    static final class Node {
        final int id;
        final byte[] payload;
        Object child;

        Node(int id, int size) {
            this.id = id;
            this.payload = new byte[size];
            if (size > 0) {
                this.payload[0] = (byte) (id & 0x7F);
                this.payload[size - 1] = (byte) ((id * 3) & 0x7F);
            }
        }
    }

    public static void main(String[] args) throws Exception {
        List<Node> oldRoots = new ArrayList<>();
        // Large Object[] (> 256 KB on compressed oops: > 65536 elements)
        Object[] largeObjArray = new Object[80_000];
        // Large primitive byte[] (> 256 KB)
        List<byte[]> largePrimArrays = new ArrayList<>();
        List<WeakReference<Object>> weaks = new ArrayList<>();
        List<SoftReference<byte[]>> softs = new ArrayList<>();

        for (int i = 0; i < 16; i++) {
            byte[] big = new byte[300_000 + i * 1024];
            big[0] = (byte) (i + 1);
            big[big.length - 1] = (byte) (i + 2);
            largePrimArrays.add(big);
        }

        for (int i = 0; i < 3_000; i++) {
            // Mix Small (256 B) and Medium (40 KB) payloads.
            int sz = (i % 100 == 0) ? 40_000 : 256;
            Node n = new Node(i, sz);
            if ((i & 3) == 0) {
                int h = System.identityHashCode(n);
                if (h == 0 && n.id < 0) throw new AssertionError();
            }
            oldRoots.add(n);
            largeObjArray[(i * 23) % largeObjArray.length] = n;
            weaks.add(new WeakReference<>(new byte[512]));
            if ((i & 15) == 0) {
                softs.add(new SoftReference<>(new byte[4096]));
            }
        }

        // Exercise virtual threads (StackChunk) across GC cycles.
        Thread vt = Thread.ofVirtual().start(() -> {
            byte[] local = new byte[1024];
            local[0] = 42;
            try { Thread.sleep(20); } catch (InterruptedException ignored) {}
            if (local[0] != 42) throw new AssertionError("Corrupted virtual thread stack");
        });

        // Mutate Old -> Young pointers across Small, Medium, and Large Object[] + force Tier 1 & Tier 2 GCs.
        for (int round = 0; round < 10; round++) {
            // Ephemeral Large arrays (both primitive and Object[]) to stress YoungLarge eager reclaim.
            for (int l = 0; l < 4; l++) {
                byte[] tmpPrim = new byte[350_000];
                tmpPrim[0] = (byte) round;
                Object[] tmpObj = new Object[70_000];
                tmpObj[0] = oldRoots.get(l);
            }
            for (int j = 0; j < 2_500; j++) {
                Node young = new Node(round * 10_000 + j, (j % 200 == 0) ? 48_000 : 384);
                Node old = oldRoots.get((round * 313 + j) % oldRoots.size());
                synchronized (old) {
                    old.child = young;
                }
                largeObjArray[(round * 997 + j) % largeObjArray.length] = young;
            }
            if (round % 3 == 2) {
                System.gc(); // Forces Tier 2 two-ended sliding compaction!
            }
        }

        vt.join();

        // Verify all surviving Small, Medium, and Large objects.
        for (int i = 0; i < oldRoots.size(); i++) {
            Node n = oldRoots.get(i);
            if (n.id != i || n.payload[0] != (byte) (i & 0x7F) ||
                n.payload[n.payload.length - 1] != (byte) ((i * 3) & 0x7F)) {
                throw new AssertionError("Corrupted node at " + i);
            }
        }
        for (int i = 0; i < largePrimArrays.size(); i++) {
            byte[] big = largePrimArrays.get(i);
            if (big[0] != (byte) (i + 1) || big[big.length - 1] != (byte) (i + 2)) {
                throw new AssertionError("Corrupted large array at " + i);
            }
        }

        int clearedWeaks = 0;
        for (WeakReference<Object> w : weaks) {
            if (w.get() == null) clearedWeaks++;
        }
        if (clearedWeaks == 0 || softs.isEmpty()) {
            throw new AssertionError("Expected weak references to be collected");
        }
    }
}
