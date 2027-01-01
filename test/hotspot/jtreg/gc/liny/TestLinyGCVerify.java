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

package gc.liny;

/**
 * @test TestLinyGCVerify
 * @requires vm.gc.Liny
 * @summary Verify LinyGC heap, BOT, CardTable, humongous arrays, references, and preserved marks under VerifyBeforeGC/VerifyAfterGC
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLinyGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.liny.TestLinyGCVerify
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLinyGC -XX:-LinyParallelMajorGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.liny.TestLinyGCVerify
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLinyGC -Xmx32m -XX:LinyRegionSize=64k
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.liny.TestLinyGCVerify
 */

import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

public class TestLinyGCVerify {
    static final class Node {
        final int id;
        final byte[] payload;
        Object child;
        Node(int id, int size) {
            this.id = id;
            this.payload = new byte[size];
            if (size > 0) {
                this.payload[0] = (byte) (id & 0x7F);
            }
        }
    }

    public static void main(String[] args) {
        List<Node> oldRoots = new ArrayList<>();
        // Humongous objArray (> 64 KB) to exercise humongous card marking and parallel array splitting
        Object[] bigArray = new Object[32_000];
        // Humongous primitive array (> 128 KB)
        byte[] humongousPrim = new byte[200_000];
        humongousPrim[0] = 42;
        humongousPrim[humongousPrim.length - 1] = 99;

        List<WeakReference<Object>> weaks = new ArrayList<>();
        List<SoftReference<byte[]>> softs = new ArrayList<>();
        int[] expectedHashes = new int[2_000];

        for (int i = 0; i < 2_000; i++) {
            Node n = new Node(i, (i % 17 == 0) ? 4096 : 256);
            if ((i & 3) == 0) {
                expectedHashes[i] = System.identityHashCode(n);
            }
            oldRoots.add(n);
            bigArray[i * 10] = n;
            weaks.add(new WeakReference<>(new byte[512]));
            if ((i & 15) == 0) {
                softs.add(new SoftReference<>(new byte[4096]));
            }
        }

        // Trigger Young, Tier-1 Mixed, and Tier-2 Compact GCs while mutating Old/Humongous -> Young refs
        for (int round = 0; round < 10; round++) {
            // Ephemeral humongous primitive and objArray churn
            byte[] tempPrim = new byte[150_000];
            tempPrim[0] = (byte) round;
            Object[] tempObjArr = new Object[20_000];
            tempObjArr[0] = oldRoots.get(round);

            for (int j = 0; j < 2_000; j++) {
                Node young = new Node(round * 10_000 + j, 256);
                Node old = oldRoots.get((round * 313 + j) % oldRoots.size());
                synchronized (old) {
                    old.child = young;
                }
                bigArray[(round * 997 + j) % bigArray.length] = young;
            }
            if (round % 4 == 3) {
                System.gc();
            }
        }

        // Verify data & identityHashCode integrity
        for (int i = 0; i < oldRoots.size(); i++) {
            Node n = oldRoots.get(i);
            if (n.id != i || n.payload[0] != (byte) (i & 0x7F)) {
                throw new AssertionError("Corrupted node at " + i);
            }
            if ((i & 3) == 0 && System.identityHashCode(n) != expectedHashes[i]) {
                throw new AssertionError("Lost identityHashCode at " + i);
            }
        }
        if (humongousPrim[0] != 42 || humongousPrim[humongousPrim.length - 1] != 99) {
            throw new AssertionError("Corrupted humongous primitive array");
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
