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
 * @test TestLeanGCHeadroomPolicy
 * @requires vm.gc.Lean
 * @summary Verify LeanGC GCTimeRatio, SoftMaxHeapSize, manageable flags, GC CPU thrash guard, and idle snap-back
 * @modules java.management jdk.management
 * @run main/othervm -XX:+UseLeanGC -Xmx128m
 *                   gc.lean.TestLeanGCHeadroomPolicy manageability
 * @run main/othervm -XX:+UseLeanGC -Xmx256m -XX:SoftMaxHeapSize=48m -XX:LeanPeriodicFullGCIntervalMs=500
 *                   gc.lean.TestLeanGCHeadroomPolicy softmax
 * @run main/othervm -XX:+UseLeanGC -Xmx128m -XX:SoftMaxHeapSize=24m -XX:LeanMaxGCCPUPercent=50 -XX:GCTimeRatio=9
 *                   gc.lean.TestLeanGCHeadroomPolicy thrash
 * @run main/othervm -XX:+UseLeanGC -Xmx256m -XX:GCTimeRatio=19 -XX:LeanMaxAdaptiveHeadroomSize=96m
 *                   -XX:LeanPeriodicFullGCIntervalMs=500
 *                   gc.lean.TestLeanGCHeadroomPolicy gctimeratio
 * @run main/othervm -XX:+UseLeanGC -Xmx512m -XX:LeanPeriodicFullGCIntervalMs=500
 *                   gc.lean.TestLeanGCHeadroomPolicy phasedrop
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.lang.management.ManagementFactory;
import java.lang.management.MemoryMXBean;
import java.util.ArrayList;
import java.util.List;

public class TestLeanGCHeadroomPolicy {
    static volatile Object blackhole;
    private static final long MB = 1024L * 1024L;

    private static void expectIllegalArg(HotSpotDiagnosticMXBean diag, String name, String val) {
        try {
            diag.setVMOption(name, val);
            throw new AssertionError("Expected IllegalArgumentException for " + name + "=" + val);
        } catch (IllegalArgumentException expected) {
            // Expected
        }
    }

    private static void testManageability() {
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);

        String gcTimeRatio = diag.getVMOption("GCTimeRatio").getValue();
        if (!"9".equals(gcTimeRatio)) {
            throw new AssertionError("Expected ergonomic default GCTimeRatio=9, got " + gcTimeRatio);
        }
        if (!"50".equals(diag.getVMOption("LeanMaxGCCPUPercent").getValue())) {
            throw new AssertionError("Expected default LeanMaxGCCPUPercent=50");
        }
        String expectedMaxAdaptive = String.valueOf(128L * MB);
        if (!expectedMaxAdaptive.equals(diag.getVMOption("LeanMaxAdaptiveHeadroomSize").getValue())) {
            throw new AssertionError("Expected default LeanMaxAdaptiveHeadroomSize=" + expectedMaxAdaptive);
        }
        if (!"0".equals(diag.getVMOption("SoftMaxHeapSize").getValue())) {
            throw new AssertionError("Expected default SoftMaxHeapSize=0");
        }

        // Valid runtime updates
        diag.setVMOption("LeanMaxGCCPUPercent", "35");
        if (!"35".equals(diag.getVMOption("LeanMaxGCCPUPercent").getValue())) {
            throw new AssertionError("Failed to update LeanMaxGCCPUPercent to 35");
        }
        diag.setVMOption("LeanMaxGCCPUPercent", "50");

        String adaptive64m = String.valueOf(64L * MB);
        diag.setVMOption("LeanMaxAdaptiveHeadroomSize", adaptive64m);
        if (!adaptive64m.equals(diag.getVMOption("LeanMaxAdaptiveHeadroomSize").getValue())) {
            throw new AssertionError("Failed to update LeanMaxAdaptiveHeadroomSize");
        }
        diag.setVMOption("LeanMaxAdaptiveHeadroomSize", expectedMaxAdaptive);

        diag.setVMOption("SoftMaxHeapSize", adaptive64m);
        if (!adaptive64m.equals(diag.getVMOption("SoftMaxHeapSize").getValue())) {
            throw new AssertionError("Failed to update SoftMaxHeapSize to 64m");
        }
        diag.setVMOption("SoftMaxHeapSize", "0");
        if (!"0".equals(diag.getVMOption("SoftMaxHeapSize").getValue())) {
            throw new AssertionError("Failed to reset SoftMaxHeapSize to 0");
        }

        // Invalid runtime updates must be rejected cleanly
        expectIllegalArg(diag, "SoftMaxHeapSize", String.valueOf(256L * MB));
        expectIllegalArg(diag, "LeanMaxGCCPUPercent", "5");
        expectIllegalArg(diag, "LeanMaxGCCPUPercent", "99");
    }

    private static void testSoftMax() {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();
        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);

        // Retain ~12 MiB live data, allocate ~100 MiB churn, verify SoftMaxHeapSize=48m respected.
        List<byte[]> live = new ArrayList<>();
        for (int i = 0; i < 48; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) i;
            live.add(b);
        }
        for (int i = 0; i < 400; i++) {
            blackhole = new byte[256 * 1024];
        }
        System.gc();

        long committed48 = mem.getHeapMemoryUsage().getCommitted();
        if (committed48 > 50L * MB) {
            throw new AssertionError("Expected committed <= 50 MiB under SoftMaxHeapSize=48m, got "
                    + (committed48 / MB) + " MiB");
        }

        // Dynamically lower SoftMaxHeapSize to 24m at runtime and allocate churn WITHOUT System.gc().
        diag.setVMOption("SoftMaxHeapSize", String.valueOf(24L * MB));
        for (int i = 0; i < 256; i++) {
            blackhole = new byte[64 * 1024];
        }

        long committed24 = mem.getHeapMemoryUsage().getCommitted();
        if (committed24 > 28L * MB) {
            throw new AssertionError("Expected committed <= 28 MiB after runtime SoftMaxHeapSize=24m, got "
                    + (committed24 / MB) + " MiB");
        }

        // Keep live reachable until after assertions.
        if (live.get(0)[0] != 0) {
            throw new AssertionError("Live data corrupted");
        }
    }

    private static void testThrash() {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Retain ~22 MiB live data (just under SoftMaxHeapSize=24m, inside hard -Xmx128m).
        List<byte[]> live = new ArrayList<>();
        long expectedSum = 0;
        for (int i = 0; i < 88; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) (i + 1);
            b[b.length - 1] = (byte) (i * 3 + 7);
            expectedSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
            live.add(b);
        }

        // Run ~250 MiB of allocation churn; verify clean completion and hard -Xmx respected.
        for (int i = 0; i < 1000; i++) {
            blackhole = new byte[256 * 1024];
            long c = mem.getHeapMemoryUsage().getCommitted();
            if (c > 128L * MB) {
                throw new AssertionError("Committed exceeded hard -Xmx128m: " + (c / MB) + " MiB");
            }
        }

        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Live checksum mismatch under thrash guard");
        }

        // Drop live data to ~1 MiB and verify explicit GC snaps committed back to <= 16 MiB.
        live.subList(4, live.size()).clear();
        blackhole = null;
        System.gc();

        long snapped = mem.getHeapMemoryUsage().getCommitted();
        if (snapped > 16L * MB) {
            throw new AssertionError("Expected committed <= 16 MiB after drop + System.gc(), got "
                    + (snapped / MB) + " MiB");
        }
    }

    private static void testGcTimeRatio() throws InterruptedException {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Retain ~64 MiB live + ~250 MiB churn under GCTimeRatio=19 + LeanMaxAdaptiveHeadroomSize=96m.
        List<byte[]> live = new ArrayList<>();
        for (int i = 0; i < 256; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) i;
            live.add(b);
        }
        for (int i = 0; i < 1000; i++) {
            blackhole = new byte[256 * 1024];
        }

        // Drop live data to ~1.5 MiB and sleep 3500ms with zero allocations (no System.gc()).
        live.subList(6, live.size()).clear();
        blackhole = null;

        Thread.sleep(3500);

        long afterIdle = mem.getHeapMemoryUsage().getCommitted();
        if (afterIdle > 20L * MB) {
            throw new AssertionError("Expected idle snap-back committed <= 20 MiB, got "
                    + (afterIdle / MB) + " MiB");
        }
        if (live.size() != 6) {
            throw new AssertionError("Unexpected live list size");
        }
    }

    private static void testPhaseDrop() throws InterruptedException {
        MemoryMXBean mem = ManagementFactory.getMemoryMXBean();

        // Phase 1: retain 200 MiB live data + ~150 MiB churn to build adaptive headroom / EWMA.
        List<byte[]> live = new ArrayList<>();
        long expectedSum = 0;
        for (int i = 0; i < 800; i++) {
            byte[] b = new byte[256 * 1024];
            b[0] = (byte) (i + 1);
            b[b.length - 1] = (byte) (i * 7 + 3);
            live.add(b);
        }
        for (int i = 0; i < 600; i++) {
            blackhole = new byte[256 * 1024];
        }

        // Phase 2: drop to ~8 MiB live and run 3.5s of light traffic (~128 KiB / 10ms), NO System.gc().
        live.subList(32, live.size()).clear();
        for (byte[] b : live) {
            expectedSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
        }
        blackhole = null;

        long deadline = System.nanoTime() + 3_500_000_000L;
        while (System.nanoTime() < deadline) {
            blackhole = new byte[128 * 1024];
            Thread.sleep(10);
        }

        long actualSum = 0;
        for (byte[] b : live) {
            actualSum += (b[0] & 0xFFL) + (b[b.length - 1] & 0xFFL);
        }
        if (actualSum != expectedSum) {
            throw new AssertionError("Live checksum mismatch after phase drop");
        }

        long afterDrop = mem.getHeapMemoryUsage().getCommitted();
        if (afterDrop > 32L * MB) {
            throw new AssertionError("Expected committed <= 32 MiB after phase drop + light traffic, got "
                    + (afterDrop / MB) + " MiB");
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            throw new IllegalArgumentException("Expected mode: manageability | softmax | thrash | gctimeratio | phasedrop");
        }
        switch (args[0]) {
            case "manageability" -> testManageability();
            case "softmax"       -> testSoftMax();
            case "thrash"        -> testThrash();
            case "gctimeratio"   -> testGcTimeRatio();
            case "phasedrop"     -> testPhaseDrop();
            default -> throw new IllegalArgumentException("Unknown mode: " + args[0]);
        }
    }
}
