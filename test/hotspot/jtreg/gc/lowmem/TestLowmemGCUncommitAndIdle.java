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
 * @test TestLowmemGCUncommitAndIdle
 * @requires vm.gc.Lowmem
 * @summary Verify LowmemGC automatically compacts and uncommits Small, Medium, and Large regions while 100% idle
 * @modules java.management
 * @run main/othervm -XX:+UseLowmemGC -XX:LowmemIdleGCIntervalMs=1000 -XX:LowmemWarmDisclaimDelayMs=500
 *                   gc.lowmem.TestLowmemGCUncommitAndIdle
 */

import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.util.ArrayList;
import java.util.List;

public class TestLowmemGCUncommitAndIdle {
    static volatile List<byte[]> liveSmall;
    static volatile List<byte[]> liveLarge;

    public static void main(String[] args) throws Exception {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Allocate Small (8 KB) + Medium (64 KB) + Large (512 KB) spike (~110 MiB total).
        List<byte[]> smalls = new ArrayList<>(8_000);
        for (int i = 0; i < 8_000; i++) {
            byte[] b = new byte[(i % 16 == 0) ? 65536 : 8192];
            b[0] = (byte) (i & 0x7F);
            smalls.add(b);
        }
        List<byte[]> larges = new ArrayList<>(48);
        for (int i = 0; i < 48; i++) {
            byte[] b = new byte[512 * 1024]; // 512 KB -> High-Arena Large
            b[0] = (byte) (i & 0x7F);
            larges.add(b);
        }
        liveSmall = smalls;
        liveLarge = larges;

        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 64L * 1024 * 1024) {
            throw new IllegalStateException("Expected >= 64 MiB committed during spike, got: " + peakCommitted);
        }

        // Drop 98% of live data, then sleep with zero allocations and no System.gc().
        liveSmall = new ArrayList<>(smalls.subList(0, 100));
        liveLarge = new ArrayList<>(larges.subList(0, 1));
        smalls = null;
        larges = null;

        Thread.sleep(3500);

        long idleCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (idleCommitted > 24L * 1024 * 1024) {
            throw new IllegalStateException(
                "Expected resident/committed heap to shrink <= 24 MiB while idle, got " +
                (idleCommitted / (1024 * 1024)) + " MiB (peak " + (peakCommitted / (1024 * 1024)) + " MiB)");
        }
        if (liveSmall.get(1)[0] != 1 || liveLarge.get(0)[0] != 0) {
            throw new AssertionError("Corrupted surviving object after idle shrink");
        }
    }
}
