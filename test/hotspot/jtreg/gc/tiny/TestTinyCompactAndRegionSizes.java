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
 * @test TestTinyCompactAndRegionSizes
 * @summary Verify TinyGC with 64K and 256K regions, Tier 1/Tier 2 compaction, MXBean names, and full verification
 * @requires vm.gc.Tiny
 * @modules java.management
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:TinyRegionSize=64k -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx96m gc.tiny.TestTinyCompactAndRegionSizes
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:TinyRegionSize=256k -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx96m gc.tiny.TestTinyCompactAndRegionSizes
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryPoolMXBean;
import java.util.HashSet;
import java.util.Set;

public class TestTinyCompactAndRegionSizes {

    static final class Leaf {
        final long v;
        Leaf(long v) { this.v = v; }
    }

    static final class Node {
        Node next;
        Object[] refs;
        byte[] data;
        Leaf leaf;
        final int id;

        Node(int id) {
            this.id = id;
            this.data = new byte[(id % 1024) + 16];
            this.data[0] = (byte) id;
            this.leaf = new Leaf(id * 17L);
        }
    }

    static volatile Object sink;

    public static void main(String[] args) {
        // 1. Check MXBean names contract
        Set<String> gcNames = new HashSet<>();
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            gcNames.add(bean.getName());
        }
        if (!gcNames.contains("Tiny Young") || !gcNames.contains("Tiny Old")) {
            throw new AssertionError("Missing expected TinyGC MXBean names: " + gcNames);
        }
        Set<String> poolNames = new HashSet<>();
        for (MemoryPoolMXBean pool : ManagementFactory.getMemoryPoolMXBeans()) {
            poolNames.add(pool.getName());
        }
        if (!poolNames.contains("Tiny Heap")) {
            throw new AssertionError("Missing expected Tiny Heap pool: " + poolNames);
        }

        // 2. Build mixed scan + noscan + refArray + humongous graph
        int n = 3000;
        Node[] nodes = new Node[n];
        for (int i = 0; i < n; i++) {
            nodes[i] = new Node(i);
        }
        for (int i = 0; i < n; i++) {
            nodes[i].next = nodes[(i + 1) % n];
            if ((i % 5) == 0) {
                nodes[i].refs = new Object[35];
                for (int j = 0; j < 35; j += 3) {
                    nodes[i].refs[j] = nodes[(i + j) % n];
                }
            }
        }

        // Allocate churn + humongous spans to trigger Young & Tier 1 Old GCs
        for (int round = 0; round < 10; round++) {
            for (int k = 0; k < 128; k++) {
                sink = new byte[4096];
                if ((k % 32) == 0) {
                    sink = new byte[160 * 1024];
                }
            }
        }

        // Punch holes in nodes array (50% dead) to exercise sparse Tier 1 + Tier 2 compaction
        for (int i = 1; i < n; i += 2) {
            nodes[i] = null;
        }
        for (int i = 0; i < n; i += 2) {
            nodes[i].next = nodes[(i + 2) % n];
            if (nodes[i].refs != null) {
                for (int j = 0; j < nodes[i].refs.length; j += 3) {
                    nodes[i].refs[j] = nodes[((i + j) & ~1) % n];
                }
            }
        }

        System.gc();

        // Allocate more noscan objects after Tier 2 to verify _current_old_alloc / _current_old_noscan_alloc
        byte[][] postCompact = new byte[256][];
        for (int i = 0; i < postCompact.length; i++) {
            postCompact[i] = new byte[2048];
            postCompact[i][0] = (byte) i;
        }
        System.gc();

        // Verify surviving graph
        for (int i = 0; i < n; i += 2) {
            Node nd = nodes[i];
            if (nd.id != i || nd.data[0] != (byte) i || nd.leaf.v != i * 17L) {
                throw new AssertionError("Node corrupted at " + i);
            }
            if (nd.next != nodes[(i + 2) % n]) {
                throw new AssertionError("Node.next pointer corrupted at " + i);
            }
        }
        for (int i = 0; i < postCompact.length; i++) {
            if (postCompact[i][0] != (byte) i) {
                throw new AssertionError("postCompact corrupted at " + i);
            }
        }
    }
}
