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
 * @test id=tier5
 * @summary Tier 5 white-box hardening tests for TinyGC (GAP-1..GAP-4)
 * @requires vm.gc.Tiny & vm.bits == 64
 * @modules java.management jdk.management
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx8m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening frontier_collision
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:TinyRegionSize=1m -Xmx96m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening region_1m_multisubpage
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening noscan_tricky_and_finalizer
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx16m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening promotion_failure
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:HeapBaseMinAddress=32g -Xmx128m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening refarray_self_dup
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:HeapBaseMinAddress=32g -XX:UseAVX=0 -Xmx128m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening refarray_self_dup
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -XX:ObjectAlignmentInBytes=16 -Xmx128m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening refarray_self_dup
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx128m -XX:TinyIdleReclaimIntervalMs=50 -XX:TinyEdenCushionRegions=0 -XX:TinyHumongousCushionRegions=0 -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening idle_race_storm
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx128m -XX:TinyIdleReclaimIntervalMs=50 -XX:-TinyReturnMemoryToOS -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening idle_race_storm
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx48m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening humongous_frag_tier2
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC gc.tiny.TestTinyTier5Hardening heap_dump
 */

/*
 * @test id=checkUnhandledOops
 * @summary Tier 5 CheckUnhandledOops verification on core 1A+1B+1C paths (debug builds)
 * @requires vm.gc.Tiny & vm.debug
 * @modules java.management jdk.management
 * @run main/othervm/timeout=240 -XX:+UnlockExperimentalVMOptions -XX:+UseTinyGC -Xmx64m -XX:+UnlockDiagnosticVMOptions -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -XX:+CheckUnhandledOops gc.tiny.TestTinyTier5Hardening unhandled_oops_combo
 */

import com.sun.management.HotSpotDiagnosticMXBean;
import java.io.InputStream;
import java.lang.invoke.MethodHandles;
import java.lang.management.ManagementFactory;
import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public class TestTinyTier5Hardening {

    static volatile Object blackhole;

    // -------------------------------------------------------------------------
    // Helper classes for 1A / 1B / 1C
    // -------------------------------------------------------------------------

    static final class LeafPojo {
        final long a;
        final int b;
        final long c;

        LeafPojo(long seed) {
            this.a = seed * 0x9E3779B97F4A7C15L;
            this.b = (int) (seed ^ (seed >>> 17));
            this.c = ~a ^ b;
        }

        long checksum() {
            return a ^ ((long) b << 19) ^ c;
        }
    }

    static final class ChainNode {
        final int id;
        ChainNode next;
        byte[] payload;

        ChainNode(int id, byte[] payload) {
            this.id = id;
            this.payload = payload;
        }
    }

    static class BaseWithOop {
        Object ref;
        final long tag;

        BaseWithOop(Object ref, long tag) {
            this.ref = ref;
            this.tag = tag;
        }
    }

    // Declares zero fields of its own, inherits oop field from BaseWithOop -> NOT noscan!
    static final class EmptySubOfOop extends BaseWithOop {
        EmptySubOfOop(Object ref, long tag) {
            super(ref, tag);
        }
    }

    // Declares only primitive fields, inherits oop field from BaseWithOop -> NOT noscan!
    static final class PrimSubOfOop extends BaseWithOop {
        final long p1;
        final int p2;

        PrimSubOfOop(Object ref, long tag, long p1, int p2) {
            super(ref, tag);
            this.p1 = p1;
            this.p2 = p2;
        }
    }

    // Template loaded via MethodHandles.Lookup.defineHiddenClass (mirror has static oop field)
    public static class HiddenTemplate {
        public static Object holder;
    }

    // Trivial ClassLoader subclass with no declared fields -> InstanceClassLoaderKlassKind (NOT noscan)
    static final class TrivialLoader extends ClassLoader {
        TrivialLoader(ClassLoader parent) {
            super(parent);
        }
    }

    // Trivial Reference subclasses with no declared fields -> InstanceRefKlassKind (NOT noscan)
    static final class TrivialWeak extends WeakReference<Object> {
        TrivialWeak(Object referent) {
            super(referent);
        }
    }

    static final class TrivialSoft extends SoftReference<Object> {
        TrivialSoft(Object referent) {
            super(referent);
        }
    }

    static final class TagBox {
        final int id;
        final byte[] data;

        TagBox(int id, byte[] data) {
            this.id = id;
            this.data = data;
        }
    }

    // Finalizer resurrection state for isolated AttrOldNoScan regions
    private static final ConcurrentLinkedQueue<byte[]> RESCUED_NOSCAN = new ConcurrentLinkedQueue<>();
    private static volatile CountDownLatch RESCUE_LATCH;

    static final class FinalizableRescuer {
        private byte[] noscanPayload;

        FinalizableRescuer(byte[] noscanPayload) {
            this.noscanPayload = noscanPayload;
        }

        @Override
        @SuppressWarnings("removal")
        protected void finalize() {
            byte[] p = this.noscanPayload;
            if (p != null) {
                RESCUED_NOSCAN.add(p);
                this.noscanPayload = null;
                CountDownLatch latch = RESCUE_LATCH;
                if (latch != null) {
                    latch.countDown();
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // Deterministic byte[] checksum helpers
    // -------------------------------------------------------------------------

    private static byte[] makeCheckedBytes(int len, int seed) {
        byte[] b = new byte[len];
        if (len == 0) {
            return b;
        }
        int step = Math.max(1, len / 64);
        for (int i = 0; i < len; i += step) {
            b[i] = (byte) ((seed * 31 + i * 17) ^ 0x5A);
        }
        b[0] = (byte) (seed & 0xFF);
        b[len - 1] = (byte) ((seed * 13 + len) & 0xFF);
        return b;
    }

    private static long checksumBytes(byte[] b) {
        long h = b.length * 0x9E3779B97F4A7C15L;
        if (b.length == 0) {
            return h;
        }
        int step = Math.max(1, b.length / 64);
        for (int i = 0; i < b.length; i += step) {
            h = h * 31L + (b[i] & 0xFFL);
        }
        h = h * 31L + (b[0] & 0xFFL);
        h = h * 31L + (b[b.length - 1] & 0xFFL);
        return h;
    }

    private static void promoteViaYoungChurn(int rounds) {
        for (int r = 0; r < rounds; r++) {
            for (int i = 0; i < 128; i++) {
                blackhole = new byte[4096];
                if ((i & 7) == 0) {
                    blackhole = new Object[64];
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-1 (1A): Frontier-meeting shared bitmap page (-Xmx8m)
    // -------------------------------------------------------------------------

    private static void runFrontierCollision() {
        List<byte[]> liveNormal = new ArrayList<>();
        List<Long> liveNormalCksum = new ArrayList<>();
        List<Object[]> liveRefs = new ArrayList<>();

        // ~1.0 MiB of live normal objects (low-end growth)
        for (int i = 0; i < 250; i++) {
            byte[] b = makeCheckedBytes(4096, i + 10);
            liveNormal.add(b);
            liveNormalCksum.add(checksumBytes(b));
            if ((i & 3) == 0) {
                Object[] r = new Object[32];
                r[0] = b;
                r[15] = b;
                r[31] = r;
                liveRefs.add(r);
            }
        }

        // ~1.25 MiB of live humongous arrays (high-end growth)
        List<byte[]> liveHumBytes = new ArrayList<>();
        List<Long> liveHumCksum = new ArrayList<>();
        for (int i = 0; i < 4; i++) {
            byte[] h = makeCheckedBytes(256 * 1024 - 64, 500 + i);
            liveHumBytes.add(h);
            liveHumCksum.add(checksumBytes(h));
        }
        Object[] liveHumRef = new Object[40_000];
        for (int i = 0; i < liveHumRef.length; i += 97) {
            liveHumRef[i] = liveNormal.get(i % liveNormal.size());
        }

        // Push low and high frontiers directly into collision inside -Xmx8m across multiple cycles
        for (int round = 0; round < 8; round++) {
            byte[][] transientHum = new byte[3][];
            long[] transientCksum = new long[3];
            for (int k = 0; k < transientHum.length; k++) {
                transientHum[k] = makeCheckedBytes(192 * 1024 - 64, round * 100 + k);
                transientCksum[k] = checksumBytes(transientHum[k]);
                // Interleave small normal allocations so low_frontier grows right into high_frontier
                for (int j = 0; j < 40; j++) {
                    blackhole = new byte[3072];
                    if ((j & 3) == 0) {
                        blackhole = new Object[48];
                    }
                }
            }
            // Verify transient humongous before dropping
            for (int k = 0; k < transientHum.length; k++) {
                if (checksumBytes(transientHum[k]) != transientCksum[k]) {
                    throw new AssertionError("Transient humongous corrupted in round " + round);
                }
            }
            transientHum = null;
            if ((round & 1) == 1) {
                System.gc();
            }
        }

        // Verify all surviving normal, refArray, and humongous objects
        for (int i = 0; i < liveNormal.size(); i++) {
            if (checksumBytes(liveNormal.get(i)) != liveNormalCksum.get(i)) {
                throw new AssertionError("Live normal byte[] corrupted at " + i);
            }
        }
        for (int i = 0; i < liveRefs.size(); i++) {
            Object[] r = liveRefs.get(i);
            byte[] expected = liveNormal.get(i * 4);
            if (r[0] != expected || r[15] != expected || r[31] != r) {
                throw new AssertionError("Live refArray corrupted at " + i);
            }
        }
        for (int i = 0; i < liveHumBytes.size(); i++) {
            if (checksumBytes(liveHumBytes.get(i)) != liveHumCksum.get(i)) {
                throw new AssertionError("Live humongous byte[] corrupted at " + i);
            }
        }
        for (int i = 0; i < liveHumRef.length; i += 97) {
            if (liveHumRef[i] != liveNormal.get(i % liveNormal.size())) {
                throw new AssertionError("Live humongous Object[] corrupted at " + i);
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-1 (1A): TinyRegionSize=1m multi-subpage non-humongous objects +
    //             same-subpage re-enqueue after dequeue (SP_MULTI==0 -> re-enqueue)
    // -------------------------------------------------------------------------

    private static void runRegion1mMultiSubpage() {
        // 1. Multi-subpage non-humongous arrays (~480 KiB -> ~60 consecutive 8 KiB sub-pages in 1 MiB region)
        int numLarge = 8;
        byte[][] largeBytes = new byte[numLarge][];
        long[] largeByteCksum = new long[numLarge];
        Object[][] largeRefs = new Object[numLarge][];
        int refLen = 115_000; // ~460 KiB under COOPs (< 512 KiB humongous threshold for 1m regions)

        for (int i = 0; i < numLarge; i++) {
            largeBytes[i] = makeCheckedBytes(480 * 1024, 1000 + i);
            largeByteCksum[i] = checksumBytes(largeBytes[i]);
            Object[] arr = new Object[refLen];
            for (int j = 0; j < refLen; j += 257) {
                arr[j] = largeBytes[i];
            }
            arr[0] = arr;
            arr[23] = largeBytes[i];
            arr[24] = arr;
            arr[25] = largeBytes[i];
            arr[refLen - 1] = largeBytes[i];
            largeRefs[i] = arr;
        }

        // 2. Same-subpage re-enqueue chains (SP_MULTI==0 -> sp_meta[pg]=0 -> re-enqueue)
        int groups = 64;
        ChainNode[] roots = new ChainNode[groups];
        long[][] expectedChainCksums = new long[groups][];

        for (int g = 0; g < groups; g++) {
            // Padding so n0..n3 land together on a fresh 8 KiB sub-page P
            blackhole = new byte[12 * 1024];

            byte[] p0 = makeCheckedBytes(64, g * 10 + 0);
            byte[] p1 = makeCheckedBytes(64, g * 10 + 1);
            byte[] p2 = makeCheckedBytes(64, g * 10 + 2);
            byte[] p3 = makeCheckedBytes(64, g * 10 + 3);

            // Allocate n0..n3 back-to-back so they share sub-page P
            ChainNode n0 = new ChainNode(g * 10 + 0, p0);
            ChainNode n1 = new ChainNode(g * 10 + 1, p1);
            ChainNode n2 = new ChainNode(g * 10 + 2, p2);
            ChainNode n3 = new ChainNode(g * 10 + 3, p3);

            if ((g & 1) == 0) {
                // Cross-subpage FIFO round-trip: P(n0) -> Q1(b1) -> P(n1) -> Q2(b2) -> P(n2) -> Q3(b3) -> P(n3)
                blackhole = new byte[12 * 1024];
                byte[] pb1 = makeCheckedBytes(64, g * 10 + 4);
                ChainNode b1 = new ChainNode(g * 10 + 4, pb1);

                blackhole = new byte[12 * 1024];
                byte[] pb2 = makeCheckedBytes(64, g * 10 + 5);
                ChainNode b2 = new ChainNode(g * 10 + 5, pb2);

                blackhole = new byte[12 * 1024];
                byte[] pb3 = makeCheckedBytes(64, g * 10 + 6);
                ChainNode b3 = new ChainNode(g * 10 + 6, pb3);

                n0.next = b1;
                b1.next = n1;
                n1.next = b2;
                b2.next = n2;
                n2.next = b3;
                b3.next = n3;

                expectedChainCksums[g] = new long[] {
                    checksumBytes(p0), checksumBytes(pb1), checksumBytes(p1),
                    checksumBytes(pb2), checksumBytes(p2), checksumBytes(pb3), checksumBytes(p3)
                };
            } else {
                // Immediate same-subpage re-enqueue after sp_meta[P] is cleared to 0 before scanning n0
                n0.next = n1;
                n1.next = n2;
                n2.next = n3;

                expectedChainCksums[g] = new long[] {
                    checksumBytes(p0), checksumBytes(p1), checksumBytes(p2), checksumBytes(p3)
                };
            }
            roots[g] = n0;
        }

        // Promote to Old and churn large multi-subpage garbage to force Tier 1 & Tier 2 Old GCs
        promoteViaYoungChurn(12);
        for (int round = 0; round < 6; round++) {
            List<byte[]> deadLarge = new ArrayList<>();
            for (int k = 0; k < 24; k++) {
                deadLarge.add(new byte[480 * 1024]);
            }
            blackhole = deadLarge;
            deadLarge = null;
            if (round == 2 || round == 5) {
                System.gc();
            }
        }

        // Verify all ~480 KiB multi-subpage byte[] and Object[]
        for (int i = 0; i < numLarge; i++) {
            if (checksumBytes(largeBytes[i]) != largeByteCksum[i]) {
                throw new AssertionError("Multi-subpage byte[480k] corrupted at " + i);
            }
            Object[] arr = largeRefs[i];
            if (arr[0] != arr || arr[23] != largeBytes[i] || arr[24] != arr
                    || arr[25] != largeBytes[i] || arr[refLen - 1] != largeBytes[i]) {
                throw new AssertionError("Multi-subpage Object[] boundary slot corrupted at " + i);
            }
            for (int j = 0; j < refLen; j += 257) {
                if (j == 0) {
                    continue;
                }
                if (arr[j] != largeBytes[i]) {
                    throw new AssertionError("Multi-subpage Object[] corrupted at i=" + i + " j=" + j);
                }
            }
        }

        // Verify all same-subpage re-enqueue chains
        for (int g = 0; g < groups; g++) {
            ChainNode cur = roots[g];
            long[] exp = expectedChainCksums[g];
            int idx = 0;
            while (cur != null) {
                if (idx >= exp.length) {
                    throw new AssertionError("Chain too long at group " + g);
                }
                if (checksumBytes(cur.payload) != exp[idx]) {
                    throw new AssertionError("Chain payload corrupted at group " + g + " step " + idx);
                }
                cur = cur.next;
                idx++;
            }
            if (idx != exp.length) {
                throw new AssertionError("Chain truncated at group " + g + ": " + idx + " != " + exp.length);
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-2 (1B): Tricky is_noscan_klass hierarchy + AttrOldNoScan finalizer resurrection
    // -------------------------------------------------------------------------

    private static byte[] loadHiddenTemplateBytes() throws Exception {
        String res = "TestTinyTier5Hardening$HiddenTemplate.class";
        try (InputStream is = TestTinyTier5Hardening.class.getResourceAsStream(res)) {
            if (is == null) {
                throw new AssertionError("Missing class resource: " + res);
            }
            return is.readAllBytes();
        }
    }

    // Separate method so no stack local can pin FinalizableRescuer instances
    private static long[] allocateAndDropNoscanRescuers(int count) {
        long[] expected = new long[count];
        List<FinalizableRescuer> rescuers = new ArrayList<>(count);
        List<byte[]> noscanPadding = new ArrayList<>();

        for (int i = 0; i < count; i++) {
            // Surround each rescuer's byte[] with temporary noscan padding so they promote
            // together into dedicated AttrOldNoScan Old regions.
            noscanPadding.add(new byte[24 * 1024]);
            byte[] payload = makeCheckedBytes(24 * 1024, 7000 + i);
            expected[i] = checksumBytes(payload);
            rescuers.add(new FinalizableRescuer(payload));
            noscanPadding.add(new byte[24 * 1024]);
        }

        // Promote both rescuers (Old scan) and payloads+padding (AttrOldNoScan Old regions)
        promoteViaYoungChurn(12);

        // Drop padding and rescuers on return so the AttrOldNoScan regions have ONLY
        // finalizer-reachable payloads when the next Old GC marks!
        blackhole = rescuers.size() + noscanPadding.size();
        return expected;
    }

    @SuppressWarnings("removal")
    private static void runNoscanTrickyAndFinalizer() throws Exception {
        // Part A: Tricky is_noscan_klass hierarchy
        int n = 32;
        EmptySubOfOop[] emptySubs = new EmptySubOfOop[n];
        long[] emptyCksums = new long[n];
        PrimSubOfOop[] primSubs = new PrimSubOfOop[n];
        long[] primCksums = new long[n];

        for (int i = 0; i < n; i++) {
            byte[] eb = makeCheckedBytes(256, 2000 + i);
            emptyCksums[i] = checksumBytes(eb);
            emptySubs[i] = new EmptySubOfOop(eb, 100L + i);

            byte[] pb = makeCheckedBytes(256, 3000 + i);
            primCksums[i] = checksumBytes(pb);
            primSubs[i] = new PrimSubOfOop(pb, 200L + i, i * 17L, i);
        }

        // Hidden classes with static oop field (InstanceMirrorKlassKind -> NOT noscan)
        byte[] hiddenBytes = loadHiddenTemplateBytes();
        MethodHandles.Lookup lookup = MethodHandles.lookup();
        Class<?>[] hiddenClasses = new Class<?>[16];
        long[] hiddenCksums = new long[16];
        for (int i = 0; i < hiddenClasses.length; i++) {
            Class<?> hc = lookup.defineHiddenClass(hiddenBytes, true).lookupClass();
            Field f = hc.getField("holder");
            byte[] hb = makeCheckedBytes(320, 4000 + i);
            hiddenCksums[i] = checksumBytes(hb);
            f.set(null, hb);
            hiddenClasses[i] = hc;
        }

        // Trivial ClassLoader subclasses (InstanceClassLoaderKlassKind -> NOT noscan)
        TrivialLoader rootLoader = new TrivialLoader(TestTinyTier5Hardening.class.getClassLoader());
        TrivialLoader[] loaders = new TrivialLoader[16];
        for (int i = 0; i < loaders.length; i++) {
            loaders[i] = new TrivialLoader(i == 0 ? rootLoader : loaders[i - 1]);
        }

        // Trivial WeakReference & SoftReference subclasses (InstanceRefKlassKind -> NOT noscan)
        byte[] strongTarget = makeCheckedBytes(512, 5001);
        long strongTargetCksum = checksumBytes(strongTarget);
        TrivialWeak weakToStrong = new TrivialWeak(strongTarget);
        TrivialWeak weakToDead = new TrivialWeak(makeCheckedBytes(512, 5002));
        byte[] softPayload = makeCheckedBytes(512, 5003);
        long softPayloadCksum = checksumBytes(softPayload);
        TrivialSoft softRef = new TrivialSoft(softPayload);
        softPayload = null; // reachable only via TrivialSoft

        // Edge objects: Object, Object[0], byte[0], int[0]
        Object plainObj = new Object();
        int plainObjHash = System.identityHashCode(plainObj);
        Object[] emptyObjArr = new Object[0];
        byte[] emptyByteArr = new byte[0];
        int[] emptyIntArr = new int[0];

        // Promote all tricky klass instances into Old, punch holes, and run Old GCs
        List<byte[]> holes = new ArrayList<>();
        for (int i = 0; i < 400; i++) {
            holes.add(new byte[4096]);
        }
        promoteViaYoungChurn(12);
        holes.clear();
        holes = null;
        System.gc();
        promoteViaYoungChurn(6);
        System.gc();

        // Verify Part A: every referenced oop survived intact
        for (int i = 0; i < n; i++) {
            byte[] eb = (byte[]) emptySubs[i].ref;
            if (eb == null || checksumBytes(eb) != emptyCksums[i] || emptySubs[i].tag != 100L + i) {
                throw new AssertionError("EmptySubOfOop inherited oop lost/corrupted at " + i);
            }
            byte[] pb = (byte[]) primSubs[i].ref;
            if (pb == null || checksumBytes(pb) != primCksums[i] || primSubs[i].p1 != i * 17L || primSubs[i].p2 != i) {
                throw new AssertionError("PrimSubOfOop inherited oop lost/corrupted at " + i);
            }
        }
        for (int i = 0; i < hiddenClasses.length; i++) {
            Field f = hiddenClasses[i].getField("holder");
            byte[] hb = (byte[]) f.get(null);
            if (hb == null || checksumBytes(hb) != hiddenCksums[i]) {
                throw new AssertionError("Hidden class static oop lost/corrupted at " + i);
            }
        }
        for (int i = 0; i < loaders.length; i++) {
            ClassLoader expectedParent = (i == 0) ? rootLoader : loaders[i - 1];
            if (loaders[i].getParent() != expectedParent) {
                throw new AssertionError("TrivialLoader parent corrupted at " + i);
            }
        }
        if (weakToStrong.get() != strongTarget || checksumBytes(strongTarget) != strongTargetCksum) {
            throw new AssertionError("TrivialWeak to strong referent corrupted");
        }
        if (weakToDead.get() != null) {
            throw new AssertionError("TrivialWeak to dead referent was not cleared");
        }
        byte[] softGot = (byte[]) softRef.get();
        if (softGot == null || checksumBytes(softGot) != softPayloadCksum) {
            throw new AssertionError("TrivialSoft referent lost/corrupted under ample -Xmx64m");
        }
        if (System.identityHashCode(plainObj) != plainObjHash
                || emptyObjArr.length != 0 || emptyByteArr.length != 0 || emptyIntArr.length != 0) {
            throw new AssertionError("Edge object / zero-length array corrupted");
        }

        // Part B: Finalizer-only resurrection inside isolated AttrOldNoScan Old regions
        RESCUED_NOSCAN.clear();
        int rescuerCount = 16;
        RESCUE_LATCH = new CountDownLatch(rescuerCount);
        long[] expectedRescuedCksums = allocateAndDropNoscanRescuers(rescuerCount);

        // Trigger Old GC so ReferenceProcessor discovers the finalizable holders and marks
        // their byte[] payloads inside otherwise-dead AttrOldNoScan regions.
        System.gc();
        for (int attempt = 0; attempt < 50; attempt++) {
            System.runFinalization();
            if (RESCUE_LATCH.await(100, TimeUnit.MILLISECONDS)) {
                break;
            }
            if (attempt == 10 || attempt == 25) {
                System.gc();
            }
        }

        List<byte[]> rescued = new ArrayList<>(RESCUED_NOSCAN);
        if (rescued.size() != rescuerCount) {
            throw new AssertionError("Expected " + rescuerCount + " finalizer-rescued noscan arrays, got " + rescued.size());
        }

        // Run another Old GC after rescue to confirm rescued noscan regions & payloads remain valid
        System.gc();

        boolean[] matched = new boolean[rescuerCount];
        for (byte[] p : rescued) {
            long ck = checksumBytes(p);
            boolean found = false;
            for (int i = 0; i < rescuerCount; i++) {
                if (!matched[i] && expectedRescuedCksums[i] == ck) {
                    matched[i] = true;
                    found = true;
                    break;
                }
            }
            if (!found) {
                throw new AssertionError("Finalizer-rescued noscan byte[] checksum corrupted: " + ck);
            }
        }
        RESCUED_NOSCAN.clear();
    }

    // -------------------------------------------------------------------------
    // GAP-2 (1B): Young GC promotion failure (-Xmx16m) with noscan +
    //             identityHashCode + refArray
    // -------------------------------------------------------------------------

    private static void runPromotionFailure() {
        // Fill ~10.0 MiB of live Old objects inside -Xmx16m so free headroom is tight (~4 MiB)
        int retainedCount = 4900;
        byte[][] retainedBytes = new byte[retainedCount][];
        int[] retainedHashes = new int[retainedCount];
        long[] retainedCksums = new long[retainedCount];
        Object[][] retainedRefs = new Object[(retainedCount + 15) / 16][];

        for (int i = 0; i < retainedCount; i++) {
            byte[] b = makeCheckedBytes(2048, 8000 + i);
            retainedBytes[i] = b;
            retainedHashes[i] = System.identityHashCode(b);
            retainedCksums[i] = checksumBytes(b);
            if ((i & 15) == 0) {
                Object[] r = new Object[32];
                for (int j = 0; j < 16; j++) {
                    r[j] = b;
                }
                r[24] = r;
                retainedRefs[i >> 4] = r;
            }
        }

        // Compact retained set cleanly into Old
        System.gc();

        // Repeatedly retain ~2.7 MiB of live Young objects while churning Eden inside -Xmx16m
        // so Young GC exhausts remaining free regions -> allocate_in_old_noscan_slow fallback
        // -> Young promotion failure -> immediate escalation to Old/Full GC!
        for (int wave = 0; wave < 8; wave++) {
            int burstCount = 1750;
            byte[][] burstBytes = new byte[burstCount][];
            int[] burstHashes = new int[burstCount];
            long[] burstCksums = new long[burstCount];
            Object[][] burstRefs = new Object[(burstCount + 9) / 10][];

            for (int i = 0; i < burstCount; i++) {
                byte[] b = makeCheckedBytes(1536, wave * 10_000 + i);
                burstBytes[i] = b;
                burstHashes[i] = System.identityHashCode(b);
                burstCksums[i] = checksumBytes(b);
                if ((i % 10) == 0) {
                    Object[] r = new Object[32];
                    r[0] = b;
                    r[23] = retainedBytes[i % retainedCount];
                    r[24] = r;
                    r[31] = b;
                    burstRefs[i / 10] = r;
                }
                // Young garbage to force Young GC while burstBytes are still live in Young
                if ((i & 3) == 0) {
                    blackhole = new byte[2048];
                    blackhole = new LeafPojo(wave * 1000L + i);
                }
            }

            // Verify wave burst survived intact (including identityHashCodes across PreservedMarks)
            for (int i = 0; i < burstCount; i++) {
                if (System.identityHashCode(burstBytes[i]) != burstHashes[i]) {
                    throw new AssertionError("Burst identityHashCode lost at wave=" + wave + " i=" + i);
                }
                if (checksumBytes(burstBytes[i]) != burstCksums[i]) {
                    throw new AssertionError("Burst byte[] corrupted at wave=" + wave + " i=" + i);
                }
                if ((i % 10) == 0) {
                    Object[] r = burstRefs[i / 10];
                    if (r[0] != burstBytes[i] || r[23] != retainedBytes[i % retainedCount]
                            || r[24] != r || r[31] != burstBytes[i]) {
                        throw new AssertionError("Burst refArray corrupted at wave=" + wave + " i=" + i);
                    }
                }
            }
        }

        // Verify all retained Old objects
        for (int i = 0; i < retainedCount; i++) {
            if (System.identityHashCode(retainedBytes[i]) != retainedHashes[i]) {
                throw new AssertionError("Retained identityHashCode lost at " + i);
            }
            if (checksumBytes(retainedBytes[i]) != retainedCksums[i]) {
                throw new AssertionError("Retained byte[] corrupted at " + i);
            }
            if ((i & 15) == 0) {
                Object[] r = retainedRefs[i >> 4];
                for (int j = 0; j < 16; j++) {
                    if (r[j] != retainedBytes[i]) {
                        throw new AssertionError("Retained refArray slot corrupted at " + i + "," + j);
                    }
                }
                if (r[24] != r) {
                    throw new AssertionError("Retained refArray self-ref corrupted at " + i);
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-3 (1C): Non-zero-based COOPs, shifted alignment, AVX2/SSE2
    //             self-referential & duplicate Object[] across CAP=32/FLUSH=24
    // -------------------------------------------------------------------------

    private static void runRefArraySelfDup() {
        int[] lens = {
            0, 1, 2, 3, 7, 8, 9, 15, 16, 17,
            23, 24, 25, 31, 32, 33, 63, 64, 65,
            255, 256, 257, 2049
        };

        // Diverse targets: Old scan, Old noscan, Humongous byte[], Humongous Object[]
        int numTargets = 48;
        TagBox[] oldScanTargets = new TagBox[numTargets];
        byte[][] oldNoscanTargets = new byte[numTargets][];
        long[] targetCksums = new long[numTargets];
        long[] noscanCksums = new long[numTargets];

        List<byte[]> deadHoles = new ArrayList<>();
        for (int i = 0; i < numTargets; i++) {
            byte[] d1 = makeCheckedBytes(192, 9000 + i);
            targetCksums[i] = checksumBytes(d1);
            oldScanTargets[i] = new TagBox(i, d1);

            byte[] d2 = makeCheckedBytes(256, 9500 + i);
            noscanCksums[i] = checksumBytes(d2);
            oldNoscanTargets[i] = d2;

            // Interleave dead padding so Old regions become sparse candidates for Tier 1 Mixed GC
            deadHoles.add(new byte[16 * 1024]);
        }

        byte[] humTarget = makeCheckedBytes(256 * 1024, 9901);
        long humTargetCksum = checksumBytes(humTarget);
        Object[] humSelfArr = new Object[40_000];
        humSelfArr[0] = humSelfArr;
        humSelfArr[23] = oldScanTargets[0];
        humSelfArr[24] = humSelfArr;
        humSelfArr[25] = oldNoscanTargets[0];
        humSelfArr[31] = humTarget;
        humSelfArr[32] = humSelfArr;
        humSelfArr[33] = oldScanTargets[1];
        humSelfArr[humSelfArr.length - 1] = humSelfArr;

        // Build 3 patterns per exact boundary length:
        // [0] all-self-ref (a[i] = a)
        // [1] mixed self-ref + nulls + Old scan/noscan/humongous targets
        // [2] duplicate runs crossing 23/24/25/31/32/33 boundaries
        Object[][] selfAll = new Object[lens.length][];
        Object[][] selfMix = new Object[lens.length][];
        Object[][] dupRuns = new Object[lens.length][];

        for (int t = 0; t < lens.length; t++) {
            int len = lens[t];
            Object[] a0 = new Object[len];
            Object[] a1 = new Object[len];
            Object[] a2 = new Object[len];

            TagBox dupBox = oldScanTargets[t % numTargets];
            byte[] dupNoscan = oldNoscanTargets[t % numTargets];

            for (int i = 0; i < len; i++) {
                a0[i] = a0;

                int mod = i % 7;
                if (mod == 0) {
                    a1[i] = a1;
                } else if (mod == 1) {
                    a1[i] = null;
                } else if (mod == 2) {
                    a1[i] = oldScanTargets[(t + i) % numTargets];
                } else if (mod == 3) {
                    a1[i] = oldNoscanTargets[(t + i) % numTargets];
                } else if (mod == 4) {
                    a1[i] = humTarget;
                } else if (mod == 5) {
                    a1[i] = null;
                } else {
                    a1[i] = a1;
                }

                // Duplicate runs spanning CAP=32 / FLUSH=24 boundaries
                if (i < 25) {
                    a2[i] = (i == 12) ? null : dupBox;
                } else if (i < 34) {
                    a2[i] = dupNoscan;
                } else {
                    a2[i] = ((i & 3) == 0) ? null : ((i & 1) == 0 ? dupBox : a2);
                }
            }
            selfAll[t] = a0;
            selfMix[t] = a1;
            dupRuns[t] = a2;
            for (int pad = 0; pad < 20; pad++) {
                deadHoles.add(new byte[16 * 1024]);
            }
        }

        // Promote to Old while deadHoles (~8 MiB) are alive, then drop deadHoles so Old regions are sparse
        promoteViaYoungChurn(12);
        deadHoles.clear();
        deadHoles = null;

        // Phase 1: Trigger automatic Tier 1 Mixed Old GCs (CheckCSetOnly=true) via Old promotion churn
        for (int round = 0; round < 16; round++) {
            List<byte[]> spike = new ArrayList<>();
            for (int k = 0; k < 512; k++) {
                spike.add(new byte[8192]);
            }
            blackhole = spike;
        }
        verifyRefArraySelfDup(lens, selfAll, selfMix, dupRuns, oldScanTargets, oldNoscanTargets,
                targetCksums, noscanCksums, humTarget, humTargetCksum, humSelfArr, "Tier1-Mixed");

        // Phase 2: Trigger Tier 2 Full Compaction (CheckCSetOnly=false) twice
        System.gc();
        promoteViaYoungChurn(6);
        System.gc();
        verifyRefArraySelfDup(lens, selfAll, selfMix, dupRuns, oldScanTargets, oldNoscanTargets,
                targetCksums, noscanCksums, humTarget, humTargetCksum, humSelfArr, "Tier2-Compact");
    }

    private static void verifyRefArraySelfDup(
            int[] lens,
            Object[][] selfAll,
            Object[][] selfMix,
            Object[][] dupRuns,
            TagBox[] oldScanTargets,
            byte[][] oldNoscanTargets,
            long[] targetCksums,
            long[] noscanCksums,
            byte[] humTarget,
            long humTargetCksum,
            Object[] humSelfArr,
            String phase) {
        int numTargets = oldScanTargets.length;
        for (int i = 0; i < numTargets; i++) {
            if (oldScanTargets[i].id != i || checksumBytes(oldScanTargets[i].data) != targetCksums[i]) {
                throw new AssertionError(phase + ": TagBox corrupted at " + i);
            }
            if (checksumBytes(oldNoscanTargets[i]) != noscanCksums[i]) {
                throw new AssertionError(phase + ": Old noscan target corrupted at " + i);
            }
        }
        if (checksumBytes(humTarget) != humTargetCksum) {
            throw new AssertionError(phase + ": Humongous target corrupted");
        }
        if (humSelfArr[0] != humSelfArr || humSelfArr[23] != oldScanTargets[0]
                || humSelfArr[24] != humSelfArr || humSelfArr[25] != oldNoscanTargets[0]
                || humSelfArr[31] != humTarget || humSelfArr[32] != humSelfArr
                || humSelfArr[33] != oldScanTargets[1] || humSelfArr[humSelfArr.length - 1] != humSelfArr) {
            throw new AssertionError(phase + ": Humongous self-ref array corrupted");
        }

        for (int t = 0; t < lens.length; t++) {
            int len = lens[t];
            Object[] a0 = selfAll[t];
            Object[] a1 = selfMix[t];
            Object[] a2 = dupRuns[t];
            TagBox dupBox = oldScanTargets[t % numTargets];
            byte[] dupNoscan = oldNoscanTargets[t % numTargets];

            for (int i = 0; i < len; i++) {
                if (a0[i] != a0) {
                    throw new AssertionError(phase + ": selfAll[" + len + "][" + i + "] != self");
                }
                Object expected1;
                int mod = i % 7;
                if (mod == 0 || mod == 6) {
                    expected1 = a1;
                } else if (mod == 1 || mod == 5) {
                    expected1 = null;
                } else if (mod == 2) {
                    expected1 = oldScanTargets[(t + i) % numTargets];
                } else if (mod == 3) {
                    expected1 = oldNoscanTargets[(t + i) % numTargets];
                } else {
                    expected1 = humTarget;
                }
                if (a1[i] != expected1) {
                    throw new AssertionError(phase + ": selfMix[" + len + "][" + i + "] mismatch");
                }

                Object expected2;
                if (i < 25) {
                    expected2 = (i == 12) ? null : dupBox;
                } else if (i < 34) {
                    expected2 = dupNoscan;
                } else {
                    expected2 = ((i & 3) == 0) ? null : ((i & 1) == 0 ? dupBox : a2);
                }
                if (a2[i] != expected2) {
                    throw new AssertionError(phase + ": dupRuns[" + len + "][" + i + "] mismatch");
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-4 (1D): Multi-threaded allocation / idle reclamation race storm
    // -------------------------------------------------------------------------

    private static void runIdleRaceStorm() throws Exception {
        int numThreads = 6;
        Thread[] workers = new Thread[numThreads];
        AtomicReference<Throwable> failure = new AtomicReference<>();

        for (int tid = 0; tid < numThreads; tid++) {
            final int id = tid;
            workers[tid] = new Thread(() -> {
                try {
                    byte[][] live = new byte[48][];
                    long[] liveCksums = new long[48];
                    Object[][] liveRefs = new Object[12][];
                    for (int i = 0; i < live.length; i++) {
                        live[i] = makeCheckedBytes(2048, id * 1000 + i);
                        liveCksums[i] = checksumBytes(live[i]);
                        if ((i & 3) == 0) {
                            Object[] r = new Object[32];
                            r[0] = live[i];
                            r[24] = r;
                            liveRefs[i >> 2] = r;
                        }
                    }

                    for (int cycle = 0; cycle < 10; cycle++) {
                        // Burst of normal + humongous allocations racing with ServiceThread
                        List<byte[]> burst = new ArrayList<>();
                        for (int k = 0; k < 120; k++) {
                            burst.add(new byte[4096]);
                            if ((k % 40) == 0) {
                                burst.add(new byte[256 * 1024]);
                            }
                            if ((k % 15) == 0) {
                                blackhole = new Object[64];
                            }
                        }
                        burst.clear();
                        burst = null;

                        // Short idle pause (> TinyIdleReclaimIntervalMs=50) so ServiceThread
                        // flushes/drains pending OS returns while peer threads allocate
                        Thread.sleep(60 + (id * 7 + cycle * 5) % 40);
                    }

                    for (int i = 0; i < live.length; i++) {
                        if (checksumBytes(live[i]) != liveCksums[i]) {
                            throw new AssertionError("Thread " + id + " live byte[] corrupted at " + i);
                        }
                        if ((i & 3) == 0) {
                            Object[] r = liveRefs[i >> 2];
                            if (r[0] != live[i] || r[24] != r) {
                                throw new AssertionError("Thread " + id + " live refArray corrupted at " + i);
                            }
                        }
                    }
                } catch (Throwable t) {
                    failure.compareAndSet(null, t);
                }
            }, "TinyIdleStorm-" + tid);
            workers[tid].start();
        }

        for (Thread w : workers) {
            w.join();
        }
        if (failure.get() != null) {
            throw new AssertionError("Idle race storm failed", failure.get());
        }
    }

    // -------------------------------------------------------------------------
    // GAP-4 (1D): Tier 1 -> Tier 2 humongous fragmentation escalation
    //             (!has_contiguous_high_span)
    // -------------------------------------------------------------------------

    private static void runHumongousFragTier2() {
        // 1. Promote ~2 MiB of noscan Old byte[] arrays
        int noscanCount = 512;
        byte[][] noscanOld = new byte[noscanCount][];
        long[] noscanCksums = new long[noscanCount];
        for (int i = 0; i < noscanCount; i++) {
            noscanOld[i] = makeCheckedBytes(4096, 11_000 + i);
            noscanCksums[i] = checksumBytes(noscanOld[i]);
        }
        promoteViaYoungChurn(10);

        // 2. Fill 36 MiB of the high end of -Xmx48m with 24 x 1.5 MiB humongous spans
        int spanCount = 24;
        int humByteLen = 1536 * 1024 - 64; // exact 12 regions (1.5 MiB)
        int humRefLen = 380_000;           // ~1.45 MiB under COOPs -> exact 12 regions (1.5 MiB)
        Object[] humTable = new Object[spanCount];
        long[] humByteCksums = new long[spanCount];

        for (int i = 0; i < spanCount; i++) {
            if ((i & 1) == 0 && (i % 4) == 2) {
                Object[] href = new Object[humRefLen];
                href[0] = href;
                href[24] = noscanOld[i % noscanCount];
                href[humRefLen - 1] = noscanOld[(i * 7) % noscanCount];
                humTable[i] = href;
            } else {
                byte[] hb = makeCheckedBytes(humByteLen, 12_000 + i);
                humTable[i] = hb;
                humByteCksums[i] = checksumBytes(hb);
            }
        }

        // Cross-link even humongous Object[] spans to preceding even humongous byte[] spans
        for (int i = 2; i < spanCount; i += 4) {
            Object[] href = (Object[]) humTable[i];
            href[32] = humTable[i - 2];
        }

        // 3. Free all 12 odd spans -> checkerboard fragmentation of high end
        //    (12 live even spans = 18 MiB; largest contiguous free gap << 14 MiB)
        for (int i = 1; i < spanCount; i += 2) {
            humTable[i] = null;
        }

        // 4. Allocate a 14 MiB contiguous humongous byte[]:
        //    !has_contiguous_high_span -> forces Tier 1 -> Tier 2 escalation relocating
        //    all 12 live humongous spans and adjusting all Old & humongous Object[] pointers!
        byte[] bigContiguous = makeCheckedBytes(14 * 1024 * 1024 - 64, 19_999);
        long bigCksum = checksumBytes(bigContiguous);

        // 5. Verify everything survived relocation intact
        if (checksumBytes(bigContiguous) != bigCksum) {
            throw new AssertionError("14 MiB contiguous humongous array corrupted");
        }
        for (int i = 0; i < noscanCount; i++) {
            if (checksumBytes(noscanOld[i]) != noscanCksums[i]) {
                throw new AssertionError("noscan Old byte[] corrupted at " + i);
            }
        }
        for (int i = 0; i < spanCount; i += 2) {
            if ((i % 4) == 2) {
                Object[] href = (Object[]) humTable[i];
                if (href[0] != href
                        || href[24] != noscanOld[i % noscanCount]
                        || href[32] != humTable[i - 2]
                        || href[humRefLen - 1] != noscanOld[(i * 7) % noscanCount]) {
                    throw new AssertionError("Relocated humongous Object[] corrupted at span " + i);
                }
            } else {
                byte[] hb = (byte[]) humTable[i];
                if (checksumBytes(hb) != humByteCksums[i]) {
                    throw new AssertionError("Relocated humongous byte[] corrupted at span " + i);
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // GAP-4 (Serviceability): HotSpotDiagnosticMXBean.dumpHeap(live=false & true)
    // -------------------------------------------------------------------------

    private static void verifyHprof(Path path) throws Exception {
        if (!Files.exists(path)) {
            throw new AssertionError("Heap dump file was not created: " + path);
        }
        long size = Files.size(path);
        if (size < 1024) {
            throw new AssertionError("Heap dump file unexpectedly small (" + size + " bytes): " + path);
        }
        byte[] header = new byte[13];
        try (InputStream is = Files.newInputStream(path)) {
            int n = is.readNBytes(header, 0, header.length);
            if (n != header.length) {
                throw new AssertionError("Short read on hprof header: " + n);
            }
        }
        String magic = new String(header, StandardCharsets.US_ASCII);
        if (!magic.startsWith("JAVA PROFILE ")) {
            throw new AssertionError("Invalid hprof header magic: '" + magic + "'");
        }
    }

    private static void runHeapDump() throws Exception {
        // Populate noscan Old regions (with dead gaps), scan Old regions, and humongous arrays
        List<byte[]> noscanLive = new ArrayList<>();
        List<Long> noscanCksums = new ArrayList<>();
        List<byte[]> deadGaps = new ArrayList<>();
        List<Object[]> scanLive = new ArrayList<>();

        for (int i = 0; i < 600; i++) {
            byte[] b = makeCheckedBytes(2048, 20_000 + i);
            if ((i & 1) == 0) {
                noscanLive.add(b);
                noscanCksums.add(checksumBytes(b));
                if ((i & 7) == 0) {
                    Object[] r = new Object[32];
                    r[0] = b;
                    r[24] = r;
                    scanLive.add(r);
                }
            } else {
                deadGaps.add(b);
            }
        }
        byte[] humLive = makeCheckedBytes(256 * 1024, 21_000);
        long humCksum = checksumBytes(humLive);

        // Promote to Old, drop deadGaps to create dead-gap-filled regions, then allocate more dead objects
        promoteViaYoungChurn(12);
        deadGaps.clear();
        deadGaps = null;
        System.gc();

        // Create fresh dead objects in Young/Old before dumpHeap(live=false)
        for (int i = 0; i < 200; i++) {
            blackhole = new byte[4096];
            blackhole = new Object[32];
        }

        HotSpotDiagnosticMXBean diag = ManagementFactory.getPlatformMXBean(HotSpotDiagnosticMXBean.class);
        Path tempDir = Files.createTempDirectory("tinygc_t5_hprof_");
        Path hprofAll = tempDir.resolve("all.hprof");
        Path hprofLive = tempDir.resolve("live.hprof");
        try {
            diag.dumpHeap(hprofAll.toString(), false);
            verifyHprof(hprofAll);

            diag.dumpHeap(hprofLive.toString(), true);
            verifyHprof(hprofLive);
        } finally {
            Files.deleteIfExists(hprofAll);
            Files.deleteIfExists(hprofLive);
            Files.deleteIfExists(tempDir);
        }

        // Verify live data integrity after both heap dumps
        for (int i = 0; i < noscanLive.size(); i++) {
            if (checksumBytes(noscanLive.get(i)) != noscanCksums.get(i)) {
                throw new AssertionError("noscanLive corrupted after dumpHeap at " + i);
            }
        }
        for (int i = 0; i < scanLive.size(); i++) {
            Object[] r = scanLive.get(i);
            if (r[0] != noscanLive.get(i * 4) || r[24] != r) {
                throw new AssertionError("scanLive corrupted after dumpHeap at " + i);
            }
        }
        if (checksumBytes(humLive) != humCksum) {
            throw new AssertionError("humLive corrupted after dumpHeap");
        }
    }

    // -------------------------------------------------------------------------
    // CheckUnhandledOops combo (1A + 1B + 1C under -XX:+CheckUnhandledOops)
    // -------------------------------------------------------------------------

    private static void runUnhandledOopsCombo() throws Exception {
        // 1A: multi-subpage non-humongous arrays (~48 KiB = 6 consecutive 8 KiB sub-pages in 128k regions)
        //     + same-subpage re-enqueue chains (SP_MULTI==0 -> sp_meta[pg]=0 -> re-enqueue)
        byte[] multiSubBytes = makeCheckedBytes(48 * 1024, 30_001);
        long multiSubCksum = checksumBytes(multiSubBytes);
        Object[] multiSubRefs = new Object[10_000]; // ~40 KiB under COOPs (5 consecutive 8 KiB sub-pages)
        multiSubRefs[0] = multiSubRefs;
        multiSubRefs[24] = multiSubBytes;
        multiSubRefs[multiSubRefs.length - 1] = multiSubBytes;

        ChainNode[] chains = new ChainNode[16];
        long[][] chainCksums = new long[16][];
        for (int g = 0; g < chains.length; g++) {
            blackhole = new byte[12 * 1024];
            byte[] p0 = makeCheckedBytes(64, 31_000 + g * 4);
            byte[] p1 = makeCheckedBytes(64, 31_001 + g * 4);
            ChainNode n0 = new ChainNode(g * 4, p0);
            ChainNode n1 = new ChainNode(g * 4 + 1, p1);
            blackhole = new byte[12 * 1024];
            byte[] pb = makeCheckedBytes(64, 31_002 + g * 4);
            ChainNode bridge = new ChainNode(g * 4 + 2, pb);
            n0.next = bridge;
            bridge.next = n1;
            chains[g] = n0;
            chainCksums[g] = new long[] { checksumBytes(p0), checksumBytes(pb), checksumBytes(p1) };
        }

        // 1B + 1C under -XX:+CheckUnhandledOops
        runNoscanTrickyAndFinalizer();
        runRefArraySelfDup();

        // Verify 1A objects survived all 1B+1C GCs intact
        if (checksumBytes(multiSubBytes) != multiSubCksum
                || multiSubRefs[0] != multiSubRefs
                || multiSubRefs[24] != multiSubBytes
                || multiSubRefs[multiSubRefs.length - 1] != multiSubBytes) {
            throw new AssertionError("1A multi-subpage arrays corrupted under CheckUnhandledOops");
        }
        for (int g = 0; g < chains.length; g++) {
            ChainNode c = chains[g];
            for (int step = 0; step < 3; step++) {
                if (c == null || checksumBytes(c.payload) != chainCksums[g][step]) {
                    throw new AssertionError("1A re-enqueue chain corrupted under CheckUnhandledOops at g=" + g);
                }
                c = c.next;
            }
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 0) {
            throw new IllegalArgumentException("Mode argument required");
        }
        switch (args[0]) {
            case "frontier_collision" -> runFrontierCollision();
            case "region_1m_multisubpage" -> runRegion1mMultiSubpage();
            case "noscan_tricky_and_finalizer" -> runNoscanTrickyAndFinalizer();
            case "promotion_failure" -> runPromotionFailure();
            case "refarray_self_dup" -> runRefArraySelfDup();
            case "idle_race_storm" -> runIdleRaceStorm();
            case "humongous_frag_tier2" -> runHumongousFragTier2();
            case "heap_dump" -> runHeapDump();
            case "unhandled_oops_combo" -> runUnhandledOopsCombo();
            default -> throw new IllegalArgumentException("Unknown mode: " + args[0]);
        }
    }
}
