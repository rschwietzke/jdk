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
 * @test TestLeanGCRefProcPrefetch
 * @requires vm.gc.Lean
 * @summary Verify Phase 1 deferred prefetch ring tail-draining and REF_SOFT + REF_WEAK shared referent invariance
 * @run main/othervm -XX:+UseLeanGC -XX:+LeanParallelFullGC -XX:LeanParallelGCThreads=4 -Xmx128m
 *                   gc.lean.TestLeanGCRefProcPrefetch
 * @run main/othervm -XX:+UseLeanGC -XX:-LeanParallelFullGC -Xmx128m
 *                   gc.lean.TestLeanGCRefProcPrefetch
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCRefProcPrefetch
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCRefProcPrefetch
 */

import java.lang.ref.SoftReference;
import java.lang.ref.WeakReference;

public class TestLeanGCRefProcPrefetch {
    static final class ChainNode {
        final int id;
        final byte[] payload;
        final ChainNode next;

        ChainNode(int id, int depth) {
            this.id = id;
            this.payload = new byte[64 + (id & 31)];
            for (int i = 0; i < payload.length; i++) {
                payload[i] = (byte) ((id * 31 + i) & 0xFF);
            }
            this.next = (depth > 1) ? new ChainNode(id * 17 + depth, depth - 1) : null;
        }

        void verify(int expectedId, int depth) {
            if (id != expectedId) {
                throw new AssertionError("ChainNode id mismatch: expected " + expectedId + ", got " + id);
            }
            int expectedLen = 64 + (expectedId & 31);
            if (payload == null || payload.length != expectedLen) {
                throw new AssertionError("ChainNode payload length mismatch for id=" + expectedId);
            }
            for (int i = 0; i < payload.length; i++) {
                byte expected = (byte) ((expectedId * 31 + i) & 0xFF);
                if (payload[i] != expected) {
                    throw new AssertionError("ChainNode payload corrupted at id=" + expectedId + " idx=" + i);
                }
            }
            if (depth > 1) {
                if (next == null) {
                    throw new AssertionError("ChainNode truncated at id=" + expectedId + " depth=" + depth);
                }
                next.verify(expectedId * 17 + depth, depth - 1);
            } else if (next != null) {
                throw new AssertionError("ChainNode unexpected tail at id=" + expectedId);
            }
        }
    }

    static final class FanoutNode {
        final int tag;
        final FanoutNode[] children;
        final byte[] data;

        FanoutNode(int tag, int fanout, int depth) {
            this.tag = tag;
            this.data = new byte[32];
            for (int i = 0; i < data.length; i++) {
                data[i] = (byte) ((tag * 13 + i) & 0xFF);
            }
            if (depth > 0 && fanout > 0) {
                this.children = new FanoutNode[fanout];
                for (int i = 0; i < fanout; i++) {
                    this.children[i] = new FanoutNode(tag * 37 + i + 1, Math.max(1, fanout / 2), depth - 1);
                }
            } else {
                this.children = null;
            }
        }

        long checksum() {
            long h = tag * 0x9E3779B97F4A7C15L;
            for (byte b : data) {
                h = Long.rotateLeft(h ^ (b & 0xFFL), 7) * 0xBF58476D1CE4E5B9L;
            }
            if (children != null) {
                for (FanoutNode child : children) {
                    h ^= Long.rotateLeft(child.checksum(), 13);
                }
            }
            return h;
        }
    }

    static volatile Object blackhole;

    public static void main(String[] args) {
        final int N = 2000;
        @SuppressWarnings("unchecked")
        SoftReference<ChainNode>[] softs = new SoftReference[N];
        @SuppressWarnings("unchecked")
        WeakReference<ChainNode>[] sharedWeaks = new WeakReference[N];
        @SuppressWarnings("unchecked")
        WeakReference<byte[]>[] deadWeaks = new WeakReference[N];

        for (int i = 0; i < N; i++) {
            ChainNode node = new ChainNode(i + 1, 4);
            softs[i] = new SoftReference<>(node);
            sharedWeaks[i] = new WeakReference<>(node);
            deadWeaks[i] = new WeakReference<>(new byte[256]);
        }

        // Odd-fanout graph roots stressing 8-slot prefetch ring partial fills & tail draining.
        int[] fanouts = {1, 3, 7, 8, 9, 15, 16, 17, 31};
        FanoutNode[] roots = new FanoutNode[fanouts.length];
        long expectedChecksum = 0;
        for (int i = 0; i < fanouts.length; i++) {
            roots[i] = new FanoutNode(i + 101, fanouts[i], 2);
            expectedChecksum ^= Long.rotateLeft(roots[i].checksum(), i);
        }

        // Allocate moderate transient garbage (~16 MiB inside -Xmx128m) and run 3 GC rounds.
        for (int round = 0; round < 3; round++) {
            for (int j = 0; j < 2048; j++) {
                blackhole = new byte[2560];
            }
            System.gc();
        }

        int aliveSofts = 0;
        int clearedDeadWeaks = 0;
        for (int i = 0; i < N; i++) {
            ChainNode s = softs[i].get();
            ChainNode w = sharedWeaks[i].get();
            if (s != null) {
                aliveSofts++;
                if (w != s) {
                    throw new AssertionError("REF_SOFT/REF_WEAK invariant broken at index " + i
                            + ": soft=" + s + ", weak=" + w);
                }
                s.verify(i + 1, 4);
            }
            if (deadWeaks[i].get() == null) {
                clearedDeadWeaks++;
            }
        }

        if (aliveSofts < N / 2) {
            throw new AssertionError("Expected at least " + (N / 2)
                    + " alive SoftReferences, got " + aliveSofts);
        }
        if (clearedDeadWeaks < N / 2) {
            throw new AssertionError("Expected at least " + (N / 2)
                    + " cleared unreferenced WeakReferences, got " + clearedDeadWeaks);
        }

        long actualChecksum = 0;
        for (int i = 0; i < fanouts.length; i++) {
            actualChecksum ^= Long.rotateLeft(roots[i].checksum(), i);
        }
        if (actualChecksum != expectedChecksum) {
            throw new AssertionError("Odd-fanout graph checksum mismatch: expected "
                    + expectedChecksum + ", got " + actualChecksum);
        }
    }
}
