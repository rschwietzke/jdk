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
 * @test TestLinyGCEnabled
 * @requires vm.gc.Liny
 * @summary Verify LinyGC MXBeans, memory pool usage threshold, and manageable flags
 * @modules java.management jdk.management
 * @run main/othervm -XX:+UseLinyGC gc.liny.TestLinyGCEnabled
 * @run main/othervm -XX:+UseLinyGC -XX:-LinyParallelMajorGC -XX:LinyPeriodicIdleGCIntervalMs=0 gc.liny.TestLinyGCEnabled
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryPoolMXBean;
import java.util.HashSet;
import java.util.Set;

public class TestLinyGCEnabled {
    public static void main(String[] args) {
        Set<String> gcs = new HashSet<>();
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            gcs.add(bean.getName());
        }
        if (!gcs.contains("Liny Young") || !gcs.contains("Liny Old")) {
            throw new IllegalStateException("Expected Liny Young and Liny Old MXBeans, got: " + gcs);
        }

        MemoryPoolMXBean linyPool = null;
        for (MemoryPoolMXBean pool : ManagementFactory.getMemoryPoolMXBeans()) {
            if ("Liny Heap".equals(pool.getName())) {
                linyPool = pool;
            }
        }
        if (linyPool == null) {
            throw new IllegalStateException("Expected Liny Heap memory pool");
        }
        if (!linyPool.isUsageThresholdSupported()) {
            throw new IllegalStateException("Expected Liny Heap pool to support usage thresholds");
        }

        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        diag.setVMOption("LinyHeapHeadroomPercent", "50");
        if (!"50".equals(diag.getVMOption("LinyHeapHeadroomPercent").getValue())) {
            throw new IllegalStateException("Failed to update manageable LinyHeapHeadroomPercent");
        }
        diag.setVMOption("LinyPeriodicIdleGCIntervalMs", "1500");
        if (!"1500".equals(diag.getVMOption("LinyPeriodicIdleGCIntervalMs").getValue())) {
            throw new IllegalStateException("Failed to update manageable LinyPeriodicIdleGCIntervalMs");
        }
    }
}
