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

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "reclaim";
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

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

        if ("reclaim".equals(mode)) {
            // Wait up to 4s for idle reclamation (interval is 500ms)
            long committedAfter = peakCommitted;
            for (int i = 0; i < 40; i++) {
                Thread.sleep(100);
                committedAfter = mem.getHeapMemoryUsage().getCommitted();
                if (committedAfter < peakCommitted / 2) {
                    break;
                }
            }
            if (committedAfter >= peakCommitted / 2) {
                throw new AssertionError("Expected committed heap to shrink significantly on idle: peak="
                        + peakCommitted + " after=" + committedAfter);
            }

            // Stay idle for another 1.5s and verify zero idle GC loops occur
            long gcsAfterReclaim = totalGcCount();
            Thread.sleep(1500);
            long gcsAfterSecondSleep = totalGcCount();
            if (gcsAfterSecondSleep != gcsAfterReclaim) {
                throw new AssertionError("Idle GC looped after one-shot reclaim: "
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
