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
 * @test TestLeanGCUncommitAndIdle
 * @requires vm.gc.Lean
 * @summary Verify LeanGC automatically compacts and uncommits heap memory during 100% allocation idleness
 * @modules java.management
 * @run main/othervm -XX:+UseLeanGC -XX:LeanPeriodicFullGCIntervalMs=500
 *                   gc.lean.TestLeanGCUncommitAndIdle
 */

import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.util.ArrayList;
import java.util.List;

public class TestLeanGCUncommitAndIdle {
    static volatile List<byte[]> liveCache;

    public static void main(String[] args) throws Exception {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        List<byte[]> spike = new ArrayList<>(12_000);
        for (int i = 0; i < 12_000; i++) {
            byte[] b = new byte[8192]; // ~96 MiB total
            b[0] = (byte) i;
            spike.add(b);
        }
        liveCache = spike;
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 64L * 1024 * 1024) {
            throw new IllegalStateException("Expected >= 64 MiB committed during spike, got: " + peakCommitted);
        }

        // Drop 98% of live data, then sleep with zero allocations and no System.gc()
        liveCache = new ArrayList<>(spike.subList(0, 200)); // ~1.6 MiB live
        spike = null;

        Thread.sleep(3500);

        long idleCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (idleCommitted > 20L * 1024 * 1024) {
            throw new IllegalStateException(
                "Expected committed heap to shrink <= 20 MiB while idle, but was " +
                (idleCommitted / (1024 * 1024)) + " MiB (peak " + (peakCommitted / (1024 * 1024)) + " MiB)");
        }
        if (liveCache.get(1)[0] != 1) {
            throw new AssertionError("Corrupted surviving object");
        }
    }
}
