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
 * @test TestLinyGCUncommitAndIdle
 * @requires vm.gc.Liny
 * @summary Verify LinyGC automatically reclaims and returns memory during 100% allocation idleness without thrashing steady-state Old sets
 * @modules java.management
 * @run main/othervm -XX:+UseLinyGC -XX:LinyPeriodicIdleGCIntervalMs=500
 *                   gc.liny.TestLinyGCUncommitAndIdle
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.util.ArrayList;
import java.util.List;

public class TestLinyGCUncommitAndIdle {
    static volatile List<byte[]> liveCache;

    private static long oldGcCount() {
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            if ("Liny Old".equals(bean.getName())) {
                return bean.getCollectionCount();
            }
        }
        throw new IllegalStateException("Liny Old MXBean not found");
    }

    public static void main(String[] args) throws Exception {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Phase 1: Build ~96 MiB live cache
        List<byte[]> spike = new ArrayList<>(12_000);
        for (int i = 0; i < 12_000; i++) {
            byte[] b = new byte[8192];
            b[0] = (byte) i;
            spike.add(b);
        }
        liveCache = spike;
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 64L * 1024 * 1024) {
            throw new IllegalStateException("Expected >= 64 MiB committed during spike, got: " + peakCommitted);
        }

        // Phase 2: Drop 98% of live data, then sleep with zero allocations and no System.gc()
        liveCache = new ArrayList<>(spike.subList(0, 200)); // ~1.6 MiB live
        spike = null;

        Thread.sleep(2500);

        long idleCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (idleCommitted > 20L * 1024 * 1024) {
            throw new IllegalStateException(
                "Expected committed heap to shrink <= 20 MiB while idle, but was " +
                (idleCommitted / (1024 * 1024)) + " MiB (peak " + (peakCommitted / (1024 * 1024)) + " MiB)");
        }
        if (liveCache.get(1)[0] != 1) {
            throw new AssertionError("Corrupted surviving object");
        }

        // Phase 3: Verify staying idle does NOT repeat Old GCs
        long oldAfterFirstIdle = oldGcCount();
        Thread.sleep(1500);
        long oldAfterSecondIdle = oldGcCount();
        if (oldAfterSecondIdle != oldAfterFirstIdle) {
            throw new IllegalStateException(
                "Idle GC repeated unnecessarily: " + oldAfterFirstIdle + " -> " + oldAfterSecondIdle);
        }

        // Phase 4: Verify a stable live Old cache (~24 MiB) + purely ephemeral Eden churn
        // does NOT thrash periodic Old GCs after settling.
        List<byte[]> steady = new ArrayList<>(3_000);
        for (int i = 0; i < 3_000; i++) {
            steady.add(new byte[8192]);
        }
        liveCache = steady;
        System.gc(); // Establish exact live baseline
        long baselineOldGcs = oldGcCount();
        long endNs = System.nanoTime() + 1_600_000_000L;
        long sink = 0;
        while (System.nanoTime() < endNs) {
            byte[] tmp = new byte[1024];
            sink += tmp.length;
        }
        long afterSteadyOldGcs = oldGcCount();
        if (afterSteadyOldGcs > baselineOldGcs + 1) {
            throw new IllegalStateException(
                "Steady-state live Old cache thrashed Old GC: " + baselineOldGcs + " -> " + afterSteadyOldGcs + " (sink=" + sink + ")");
        }
    }
}
