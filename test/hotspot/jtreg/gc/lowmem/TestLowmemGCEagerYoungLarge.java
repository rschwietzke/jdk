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
 * @test TestLowmemGCEagerYoungLarge
 * @requires vm.gc.Lowmem
 * @summary Verify LowmemGC reclaims ephemeral Large primitive and Object[] arrays eagerly in Minor GC without Full GCs
 * @modules java.management
 * @run main/othervm -XX:+UseLowmemGC -Xmx128m gc.lowmem.TestLowmemGCEagerYoungLarge
 */

import java.lang.management.GarbageCollectorMXBean;
import java.lang.management.ManagementFactory;

public class TestLowmemGCEagerYoungLarge {
    static volatile long sink;

    public static void main(String[] args) {
        GarbageCollectorMXBean youngBean = null;
        GarbageCollectorMXBean oldBean = null;
        for (GarbageCollectorMXBean bean : ManagementFactory.getGarbageCollectorMXBeans()) {
            if ("Lowmem Young".equals(bean.getName())) youngBean = bean;
            if ("Lowmem Old".equals(bean.getName())) oldBean = bean;
        }
        if (youngBean == null || oldBean == null) {
            throw new IllegalStateException("Missing Lowmem MXBeans");
        }

        long fullBefore = oldBean.getCollectionCount();
        long youngBefore = youngBean.getCollectionCount();

        // Allocate ~384 MiB of ephemeral 512 KB primitive byte[] and Object[] arrays inside -Xmx128m.
        long acc = 0;
        for (int i = 0; i < 600; i++) {
            byte[] buf = new byte[512 * 1024];
            buf[0] = (byte) i;
            buf[buf.length - 1] = (byte) (i + 1);
            acc += buf[0] + buf[buf.length - 1];

            if ((i & 3) == 0) {
                Object[] refs = new Object[80_000];
                refs[0] = buf;
                acc += (refs[0] != null) ? 1 : 0;
            }
        }
        sink = acc;

        long youngCount = youngBean.getCollectionCount() - youngBefore;
        long fullCount = oldBean.getCollectionCount() - fullBefore;
        if (youngCount == 0) {
            throw new IllegalStateException("Expected Minor GCs to eagerly reclaim YoungLarge arrays");
        }
        if (fullCount > 2) {
            throw new IllegalStateException(
                "Expected ephemeral Large arrays to be reclaimed in Minor GC without excessive Full GCs, " +
                "got young=" + youngCount + ", full=" + fullCount);
        }
    }
}
