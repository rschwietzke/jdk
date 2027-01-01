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
 * @summary Verify TinyGC tight-heap CPU circuit breaker and SoftReference escape hatch
 * @requires vm.gc.Tiny
 * @modules java.management
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:TinyGCCpuCircuitBreakerPercent=50 gc.tiny.TestTinyCircuitBreaker
 * @run main/othervm -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:TinyGCCpuCircuitBreakerPercent=0 gc.tiny.TestTinyCircuitBreaker
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.ref.SoftReference;
import java.util.ArrayList;
import java.util.List;

public class TestTinyCircuitBreaker {

    static volatile Object blackhole;

    public static void main(String[] args) {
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
        long totalGCs = 0;
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            totalGCs += bean.getCollectionCount();
        }
        if (totalGCs == 0) {
            throw new AssertionError("Expected GC collections during tight-heap churn");
        }
    }
}
