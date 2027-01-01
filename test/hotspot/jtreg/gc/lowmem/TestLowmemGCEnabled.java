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
 * @test TestLowmemGCEnabled
 * @requires vm.gc.Lowmem
 * @summary Verify LowmemGC MXBeans, dual memory pools, and manageable flags
 * @modules java.management jdk.management
 * @run main/othervm -XX:+UseLowmemGC gc.lowmem.TestLowmemGCEnabled
 * @run main/othervm -XX:+UseLowmemGC -XX:ParallelGCThreads=1 gc.lowmem.TestLowmemGCEnabled
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryPoolMXBean;
import java.util.HashSet;
import java.util.Set;

public class TestLowmemGCEnabled {
    public static void main(String[] args) {
        Set<String> gcs = new HashSet<>();
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            gcs.add(bean.getName());
        }
        if (!gcs.contains("Lowmem Young") || !gcs.contains("Lowmem Old")) {
            throw new IllegalStateException("Expected Lowmem Young and Lowmem Old MXBeans, got: " + gcs);
        }

        Set<String> pools = new HashSet<>();
        for (MemoryPoolMXBean pool : ManagementFactory.getMemoryPoolMXBeans()) {
            pools.add(pool.getName());
        }
        if (!pools.contains("Lowmem Young") || !pools.contains("Lowmem Old")) {
            throw new IllegalStateException("Expected Lowmem Young and Lowmem Old pools, got: " + pools);
        }

        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        diag.setVMOption("LowmemHeadroomPercent", "40");
        if (!"40".equals(diag.getVMOption("LowmemHeadroomPercent").getValue())) {
            throw new IllegalStateException("Failed to update manageable LowmemHeadroomPercent");
        }
        diag.setVMOption("LowmemCompactThresholdPercent", "80");
        if (!"80".equals(diag.getVMOption("LowmemCompactThresholdPercent").getValue())) {
            throw new IllegalStateException("Failed to update manageable LowmemCompactThresholdPercent");
        }
        diag.setVMOption("LowmemIdleGCIntervalMs", "3000");
        if (!"3000".equals(diag.getVMOption("LowmemIdleGCIntervalMs").getValue())) {
            throw new IllegalStateException("Failed to update manageable LowmemIdleGCIntervalMs");
        }
    }
}
