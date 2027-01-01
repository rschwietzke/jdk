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
 * @test TestTinyIdleReclaim
 * @summary Verify TinyGC zero-extra-thread ServiceThread post-spike idle reclamation and zero idle loop
 * @requires vm.gc.Tiny
 * @modules java.management
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx256m -XX:TinyIdleReclaimIntervalMs=500 gc.tiny.TestTinyIdleReclaim reclaim
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx256m -XX:TinyIdleReclaimIntervalMs=0 gc.tiny.TestTinyIdleReclaim disabled
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx256m -XX:TinyIdleReclaimIntervalMs=500 gc.tiny.TestTinyIdleReclaim live_set_antiloop
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx256m -XX:+DisableExplicitGC -XX:TinyIdleReclaimIntervalMs=400 gc.tiny.TestTinyIdleReclaim disable_explicit_gc
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.util.ArrayList;
import java.util.List;

public class TestTinyIdleReclaim {

    private static long totalGcCount() {
        long sum = 0;
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            long c = bean.getCollectionCount();
            if (c > 0) {
                sum += c;
            }
        }
        return sum;
    }

    private static void runLiveSetAntiLoop(MemoryMXBean mem) throws Exception {
        // Hold a permanent 12 MiB live set (> TinyMinSoftTargetBytes of 4 MiB)
        int liveCount = (12 * 1024 * 1024) / 4096;
        byte[][] live = new byte[liveCount][];
        for (int i = 0; i < liveCount; i++) {
            live[i] = new byte[4096];
            live[i][0] = (byte) (i & 0xff);
        }

        // Spike 50 MiB of humongous garbage, then drop it
        byte[][] hums = new byte[50][];
        for (int i = 0; i < hums.length; i++) {
            hums[i] = new byte[1024 * 1024];
            hums[i][0] = (byte) i;
        }
        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 50L * 1024 * 1024) {
            throw new AssertionError("Expected peak committed >= 50 MiB, got " + peakCommitted);
        }
        hums = null;

        // Wait for 1st idle reclamation (interval is 500ms)
        long committedAfterFirst = peakCommitted;
        for (int i = 0; i < 6; i++) {
            Thread.sleep(1000);
            committedAfterFirst = mem.getHeapMemoryUsage().getCommitted();
            if (committedAfterFirst < peakCommitted / 2) {
                break;
            }
        }
        if (committedAfterFirst >= peakCommitted / 2) {
            throw new AssertionError("Expected committed heap to shrink after 1st spike: peak="
                    + peakCommitted + " after=" + committedAfterFirst);
        }

        // Repeatedly sleep > TinyIdleReclaimIntervalMs and poll MXBean:
        // verify ZERO additional GCs fire on the already-compacted 12 MiB live set.
        long gcsAfterFirstReclaim = totalGcCount();
        for (int i = 0; i < 4; i++) {
            Thread.sleep(900);
            long gcsNow = totalGcCount();
            if (gcsNow != gcsAfterFirstReclaim) {
                throw new AssertionError("Idle GC looped on >4 MiB live set during sleep/poll iter "
                        + i + ": " + gcsAfterFirstReclaim + " -> " + gcsNow);
            }
        }

        // Verify re-arming: a genuine second spike must still be reclaimed on idle
        byte[][] hums2 = new byte[48][];
        for (int i = 0; i < hums2.length; i++) {
            hums2[i] = new byte[1024 * 1024];
            hums2[i][0] = (byte) (i ^ 0x5a);
        }
        long peak2Committed = mem.getHeapMemoryUsage().getCommitted();
        if (peak2Committed < 48L * 1024 * 1024) {
            throw new AssertionError("Expected 2nd spike committed >= 48 MiB, got " + peak2Committed);
        }
        hums2 = null;

        long committedAfterSecond = peak2Committed;
        for (int i = 0; i < 6; i++) {
            Thread.sleep(1000);
            committedAfterSecond = mem.getHeapMemoryUsage().getCommitted();
            if (committedAfterSecond < peak2Committed / 2) {
                break;
            }
        }
        if (committedAfterSecond >= peak2Committed / 2) {
            throw new AssertionError("Expected re-armed idle reclaim after 2nd spike: peak2="
                    + peak2Committed + " after2=" + committedAfterSecond);
        }

        // Verify live set integrity
        for (int i = 0; i < liveCount; i++) {
            if (live[i][0] != (byte) (i & 0xff)) {
                throw new AssertionError("Live set corruption at index " + i);
            }
        }
    }

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "reclaim";
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        if ("live_set_antiloop".equals(mode)) {
            runLiveSetAntiLoop(mem);
            return;
        }

        // Warm up GC MXBeans before allocating spike so first-time JMX init does not allocate during idle
        totalGcCount();

        // Allocate a ~48 MiB spike of Old + Humongous objects (without calling System.gc())
        List<byte[]> spike = new ArrayList<>();
        for (int i = 0; i < 32 * 32; i++) {
            byte[] b = new byte[32 * 1024];
            b[0] = (byte) i;
            spike.add(b);
        }
        for (int i = 0; i < 64; i++) {
            byte[] h = new byte[256 * 1024];
            h[0] = (byte) i;
            spike.add(h);
        }

        long peakCommitted = mem.getHeapMemoryUsage().getCommitted();
        if (peakCommitted < 32L * 1024 * 1024) {
            throw new AssertionError("Expected peak committed >= 32 MiB, got " + peakCommitted);
        }

        // Drop references and go completely idle
        spike.clear();
        spike = null;

        long gcsBeforeIdle = totalGcCount();

        if ("reclaim".equals(mode) || "disable_explicit_gc".equals(mode)) {
            if ("disable_explicit_gc".equals(mode)) {
                // Explicit System.gc() must be a no-op under -XX:+DisableExplicitGC
                System.gc();
                long gcsAfterExplicit = totalGcCount();
                if (gcsAfterExplicit != gcsBeforeIdle) {
                    throw new AssertionError("Expected System.gc() to be disabled under -XX:+DisableExplicitGC: "
                            + gcsBeforeIdle + " -> " + gcsAfterExplicit);
                }
                long committedAfterExplicit = mem.getHeapMemoryUsage().getCommitted();
                if (committedAfterExplicit < peakCommitted / 2) {
                    throw new AssertionError("Committed heap shrank immediately after disabled System.gc(): peak="
                            + peakCommitted + " after=" + committedAfterExplicit);
                }
            }

            // Wait up to 4s for ServiceThread proactive idle reclamation (GCCause::_z_proactive)
            long committedAfter = peakCommitted;
            for (int i = 0; i < 40; i++) {
                Thread.sleep(100);
                committedAfter = mem.getHeapMemoryUsage().getCommitted();
                if (committedAfter < peakCommitted / 2) {
                    break;
                }
            }
            if (committedAfter >= peakCommitted / 2) {
                throw new AssertionError("Expected committed heap to shrink significantly on idle (" + mode + "): peak="
                        + peakCommitted + " after=" + committedAfter);
            }

            long gcsAfterReclaim = totalGcCount();
            if ("disable_explicit_gc".equals(mode) && gcsAfterReclaim <= gcsBeforeIdle) {
                throw new AssertionError("Expected proactive idle GC to fire under -XX:+DisableExplicitGC: "
                        + gcsBeforeIdle + " -> " + gcsAfterReclaim);
            }

            // Stay idle for another 1.5s and verify zero idle GC loops occur
            Thread.sleep(1500);
            long gcsAfterSecondSleep = totalGcCount();
            if (gcsAfterSecondSleep != gcsAfterReclaim) {
                throw new AssertionError("Idle GC looped after one-shot reclaim (" + mode + "): "
                        + gcsAfterReclaim + " -> " + gcsAfterSecondSleep);
            }
        } else if ("disabled".equals(mode)) {
            Thread.sleep(2000);
            long gcsAfterSleep = totalGcCount();
            if (gcsAfterSleep != gcsBeforeIdle) {
                throw new AssertionError("Expected zero idle GCs when TinyIdleReclaimIntervalMs=0, got "
                        + (gcsAfterSleep - gcsBeforeIdle));
            }
        } else {
            throw new IllegalArgumentException("Unknown mode: " + mode);
        }
    }
}
