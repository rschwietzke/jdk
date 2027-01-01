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
 * @test TestTinyCircuitBreaker
 * @summary Verify TinyGC tight-heap CPU circuit breaker, SoftReference escape hatch, and low-occupancy -Xmx compactness
 * @requires vm.gc.Tiny
 * @modules java.management
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:TinyGCCpuCircuitBreakerPercent=50 gc.tiny.TestTinyCircuitBreaker
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:TinyGCCpuCircuitBreakerPercent=0 gc.tiny.TestTinyCircuitBreaker
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx1g -XX:TinyGCCpuCircuitBreakerPercent=50 gc.tiny.TestTinyCircuitBreaker compact-xmx
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx192m -XX:TinyGCCpuCircuitBreakerPercent=50 gc.tiny.TestTinyCircuitBreaker frontier-humongous
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.ref.SoftReference;
import java.util.ArrayList;
import java.util.List;

public class TestTinyCircuitBreaker {

    static volatile Object blackhole;

    public static void main(String[] args) {
        String mode = (args.length > 0) ? args[0] : "tight";
        switch (mode) {
            case "tight" -> runTightHeapCircuitBreaker();
            case "compact-xmx" -> runCompactLowOccupancyXmx();
            case "frontier-humongous" -> runFrontierHumongousAfterSpike();
            default -> throw new IllegalArgumentException("Unknown mode: " + mode);
        }
    }

    private static void runTightHeapCircuitBreaker() {
        // Retain ~36 MiB of strongly live data inside -Xmx64m (~56% live)
        List<byte[]> live = new ArrayList<>();
        long expectedSum = 0;
        for (int i = 0; i < 36 * 16; i++) {
            byte[] b = new byte[64 * 1024 - 64];
            b[0] = (byte) (i & 0x7F);
            b[b.length - 1] = (byte) ((i * 7) & 0x7F);
            live.add(b);
            expectedSum += b[0] + b[b.length - 1];
        }

        // Fill ~40 MiB of SoftReference cache (36 + 40 = 76 MiB > 64 MiB) + sustained churn
        // so TinyGC must clear SoftReferences under tight -Xmx64m pressure without OOM.
        List<SoftReference<byte[]>> softCache = new ArrayList<>();
        for (int i = 0; i < 40 * 16; i++) {
            byte[] s = new byte[64 * 1024 - 64];
            s[0] = (byte) i;
            softCache.add(new SoftReference<>(s));
        }

        // Sustained allocation churn under tight -Xmx64m
        for (int iter = 0; iter < 1500; iter++) {
            byte[] chunk = new byte[32 * 1024];
            chunk[0] = (byte) iter;
            blackhole = chunk;
            if ((iter % 5) == 0) {
                softCache.add(new SoftReference<>(new byte[32 * 1024]));
            }
        }

        // Verify SoftReferences were cleared under tight-heap pressure
        int cleared = 0;
        for (SoftReference<byte[]> ref : softCache) {
            if (ref.get() == null) {
                cleared++;
            }
        }
        if (cleared == 0) {
            throw new AssertionError("Expected SoftReferences to be cleared under tight -Xmx64m pressure");
        }

        // Verify live data integrity
        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += b[0] + b[b.length - 1];
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Live data corrupted: " + actualSum + " != " + expectedSum);
        }

        // Verify GC MXBeans recorded collections
        long totalGCs = totalCollectionCount();
        if (totalGCs == 0) {
            throw new AssertionError("Expected GC collections during tight-heap churn");
        }
    }

    private static void runCompactLowOccupancyXmx() {
        // Regression for DEFECT-2: a 10 MiB live set churning 600 MiB under -Xmx1g must NOT
        // misfire the tight-heap CPU circuit breaker and explode committed heap to ~616 MiB.
        List<byte[]> live = new ArrayList<>();
        long expectedSum = 0;
        for (int i = 0; i < 2500; i++) {
            byte[] b = new byte[4096];
            b[0] = (byte) (i & 0x7F);
            b[b.length - 1] = (byte) ((i * 5) & 0x7F);
            live.add(b);
            expectedSum += b[0] + b[b.length - 1];
        }

        long maxCommitted = Runtime.getRuntime().totalMemory();
        for (int i = 0; i < 150_000; i++) {
            byte[] garbage = new byte[4096];
            garbage[0] = (byte) i;
            blackhole = garbage;
            if ((i & 0xFFF) == 0) {
                long committed = Runtime.getRuntime().totalMemory();
                if (committed > maxCommitted) {
                    maxCommitted = committed;
                }
            }
        }
        long finalCommitted = Runtime.getRuntime().totalMemory();
        if (finalCommitted > maxCommitted) {
            maxCommitted = finalCommitted;
        }

        long limitBytes = 128L * 1024 * 1024;
        if (maxCommitted >= limitBytes) {
            throw new AssertionError("Committed heap exploded on low-occupancy -Xmx1g workload: "
                    + (maxCommitted / (1024 * 1024)) + " MiB >= 128 MiB");
        }

        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += b[0] + b[b.length - 1];
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Live data corrupted: " + actualSum + " != " + expectedSum);
        }

        long totalGCs = totalCollectionCount();
        if (totalGCs < 5) {
            throw new AssertionError("Expected regular Young GCs during 600 MiB churn, got " + totalGCs);
        }
    }

    private static void runFrontierHumongousAfterSpike() {
        // Regression for DEFECT-2: 10 MiB live + 250 MiB short-lived churn under -Xmx192m
        // triggers startup Young->Old Mixed pauses. Under DEFECT-2, the misfiring circuit
        // breaker exploded young_budget to ~146-192 MiB and drove the monotonic low-end
        // frontier near 192 MiB, starving high-end humongous allocations after System.gc().
        List<byte[]> live = new ArrayList<>();
        for (int i = 0; i < 2500; i++) { // ~10 MiB live
            byte[] b = new byte[4096];
            b[0] = (byte) i;
            live.add(b);
        }
        for (int i = 0; i < 64_000; i++) { // ~250 MiB short-lived churn
            byte[] g = new byte[4096];
            g[0] = (byte) i;
            blackhole = g;
        }
        long committedAfterChurn = Runtime.getRuntime().totalMemory();
        if (committedAfterChurn >= 96L * 1024 * 1024) {
            throw new AssertionError("Low-end heap expanded excessively under -Xmx192m churn: "
                    + (committedAfterChurn / (1024 * 1024)) + " MiB >= 96 MiB");
        }
        blackhole = live.size();
        live = null;
        System.gc();

        // Must have ample high-end room (>= 64 MiB) for humongous 1 MiB arrays after compaction
        List<byte[]> humongous = new ArrayList<>();
        for (int i = 0; i < 64; i++) {
            byte[] h = new byte[1024 * 1024];
            h[0] = (byte) (i + 1);
            h[h.length - 1] = (byte) (i + 17);
            humongous.add(h);
        }
        for (int i = 0; i < humongous.size(); i++) {
            byte[] h = humongous.get(i);
            if (h[0] != (byte) (i + 1) || h[h.length - 1] != (byte) (i + 17)) {
                throw new AssertionError("Humongous data corrupted at index " + i);
            }
        }
    }

    private static long totalCollectionCount() {
        long total = 0;
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            long c = bean.getCollectionCount();
            if (c > 0) {
                total += c;
            }
        }
        return total;
    }
}
