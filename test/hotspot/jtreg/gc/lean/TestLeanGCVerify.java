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
 * @test TestLeanGCVerify
 * @requires vm.gc.Lean
 * @summary Verify LeanGC heap, BOT, CardTable, references, and preserved marks with VerifyBeforeGC/VerifyAfterGC
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.lean.TestLeanGCVerify
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC
 *                   gc.lean.TestLeanGCVerify
 */

import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.List;

public class TestLeanGCVerify {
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
        Object[] bigArray = new Object[20_000];
        List<WeakReference<Object>> weaks = new ArrayList<>();
        List<SoftReference<byte[]>> softs = new ArrayList<>();

        for (int i = 0; i < 4_000; i++) {
            Node n = new Node(i, (i % 17 == 0) ? 8192 : 256);
            // Force identity hashCode on a subset to exercise PreservedMarks
            if ((i & 3) == 0) {
                int h = System.identityHashCode(n);
                if (h == 0 && n.id < 0) throw new AssertionError();
            }
            oldRoots.add(n);
            bigArray[i * 4] = n;
            weaks.add(new WeakReference<>(new byte[512]));
            if ((i & 15) == 0) {
                softs.add(new SoftReference<>(new byte[4096]));
            }
        }

        // Trigger multiple minor and full GCs while mutating Old -> Young pointers
        for (int round = 0; round < 12; round++) {
            for (int j = 0; j < 3_000; j++) {
                Node young = new Node(round * 10_000 + j, 384);
                Node old = oldRoots.get((round * 313 + j) % oldRoots.size());
                synchronized (old) { // exercise locked/inflated monitor marks too
                    old.child = young;
                }
                bigArray[(round * 997 + j) % bigArray.length] = young;
            }
            if (round % 4 == 3) {
                System.gc();
            }
        }

        // Verify data integrity
        for (int i = 0; i < oldRoots.size(); i++) {
            Node n = oldRoots.get(i);
            if (n.id != i || n.payload[0] != (byte) (i & 0x7F)) {
                throw new AssertionError("Corrupted node at " + i);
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
