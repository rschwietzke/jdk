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
 * @test TestLeanGCEnabled
 * @requires vm.gc.Lean
 * @summary Verify LeanGC MXBeans, memory pools, and manageable flags
 * @modules java.management jdk.management
 * @run main/othervm -XX:+UseLeanGC gc.lean.TestLeanGCEnabled
 * @run main/othervm -XX:+UseLeanGC -XX:-LeanParallelFullGC gc.lean.TestLeanGCEnabled
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryPoolMXBean;
import java.util.HashSet;
import java.util.Set;

public class TestLeanGCEnabled {
    public static void main(String[] args) {
        Set<String> gcs = new HashSet<>();
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            gcs.add(bean.getName());
        }
        if (!gcs.contains("Lean Minor") || !gcs.contains("Lean Full")) {
            throw new IllegalStateException("Expected Lean Minor and Lean Full MXBeans, got: " + gcs);
        }

        Set<String> pools = new HashSet<>();
        for (MemoryPoolMXBean pool : ManagementFactory.getMemoryPoolMXBeans()) {
            pools.add(pool.getName());
        }
        if (!pools.contains("Lean Nursery") || !pools.contains("Lean Old")) {
            throw new IllegalStateException("Expected Lean Nursery and Lean Old pools, got: " + pools);
        }

        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        diag.setVMOption("LeanHeadroomPercent", "15");
        if (!"15".equals(diag.getVMOption("LeanHeadroomPercent").getValue())) {
            throw new IllegalStateException("Failed to update manageable LeanHeadroomPercent");
        }
    }
}
