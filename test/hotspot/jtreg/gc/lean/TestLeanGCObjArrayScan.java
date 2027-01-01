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
 * @test TestLeanGCObjArrayScan
 * @requires vm.gc.Lean & vm.bits == 64
 * @summary Verify vectorized/batched refArrayOop scanning and Phase 3 pointer adjustment across oop and header modes
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+UseCompressedOops -XX:+UseCompactObjectHeaders
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCObjArrayScan
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:+UseCompressedOops -XX:-UseCompactObjectHeaders
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCObjArrayScan
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:-UseCompressedOops
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCObjArrayScan
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:-LeanParallelFullGC
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCObjArrayScan
 * @run main/othervm -XX:+UnlockDiagnosticVMOptions -XX:+UseLeanGC -XX:-LeanParallelFullGC -XX:-UseCompressedOops
 *                   -XX:+VerifyBeforeGC -XX:+VerifyAfterGC -Xmx128m
 *                   gc.lean.TestLeanGCObjArrayScan
 */

import java.util.ArrayList;
import java.util.List;

public class TestLeanGCObjArrayScan {
    static final class Tag {
        final int id;
        final byte[] bytes;

        Tag(int id) {
            this.id = id;
            this.bytes = new byte[16];
            this.bytes[0] = (byte) (id & 0xFF);
            this.bytes[15] = (byte) ((id >>> 8) & 0xFF);
        }

        void verify(int expectedId) {
            if (id != expectedId) {
                throw new AssertionError("Tag id mismatch: expected " + expectedId + ", got " + id);
            }
            if (bytes == null || bytes.length != 16
                    || bytes[0] != (byte) (expectedId & 0xFF)
                    || bytes[15] != (byte) ((expectedId >>> 8) & 0xFF)) {
                throw new AssertionError("Tag payload corrupted for id=" + expectedId);
            }
        }
    }

    static volatile Object blackhole;

    private static final int[] LENGTHS = {
        0, 1, 2, 3, 7, 8, 15, 16, 17, 31, 32, 33,
        63, 64, 65, 127, 128, 129,
        2047, 2048, 2049, 8191, 8192, 8193, 65537
    };

    private static Object[] buildPattern(int len, int pattern, int baseId, List<Object> deadPadding) {
        Object[] arr = new Object[len];
        switch (pattern) {
            case 0 -> {
                // All-null: exercises SIMD/SWAR all-null skip
            }
            case 1 -> {
                // Sparse single-lane: 1 non-null per 16 slots at rotating lane 0..15
                int block = 0;
                for (int base = 0; base < len; base += 16, block++) {
                    int idx = base + (block & 15);
                    if (idx < len) {
                        deadPadding.add(new byte[64]);
                        arr[idx] = new Tag(baseId + idx);
                    }
                }
            }
            case 2 -> {
                // Dense: 100% populated with Tags & primitive arrays (non-confusion check)
                for (int i = 0; i < len; i++) {
                    if ((i & 7) == 5) {
                        byte[] ba = new byte[12];
                        ba[0] = (byte) (baseId + i);
                        arr[i] = ba;
                    } else if ((i & 7) == 6) {
                        int[] ia = new int[4];
                        ia[0] = baseId + i;
                        arr[i] = ia;
                    } else if ((i & 7) == 7) {
                        long[] la = new long[2];
                        la[0] = (long) baseId + i;
                        arr[i] = la;
                    } else {
                        if ((i & 31) == 0) {
                            deadPadding.add(new byte[96]);
                        }
                        arr[i] = new Tag(baseId + i);
                    }
                }
            }
            case 3 -> {
                // Boundary-only: indices 0, len/2, len-1
                if (len > 0) {
                    deadPadding.add(new byte[128]);
                    arr[0] = new Tag(baseId);
                    arr[len / 2] = new Tag(baseId + (len / 2));
                    arr[len - 1] = new Tag(baseId + (len - 1));
                }
            }
            default -> throw new AssertionError("Unknown pattern: " + pattern);
        }
        return arr;
    }

    private static void verifyPattern(Object[] arr, int len, int pattern, int baseId) {
        if (arr.length != len) {
            throw new AssertionError("Array length corrupted: expected " + len + ", got " + arr.length);
        }
        switch (pattern) {
            case 0 -> {
                for (int i = 0; i < len; i++) {
                    if (arr[i] != null) {
                        throw new AssertionError("Expected null at pattern=0 len=" + len + " idx=" + i);
                    }
                }
            }
            case 1 -> {
                for (int i = 0; i < len; i++) {
                    int block = i >>> 4;
                    int expectedIdx = (block << 4) + (block & 15);
                    if (i == expectedIdx) {
                        Tag t = (Tag) arr[i];
                        if (t == null) {
                            throw new AssertionError("Missing Tag at pattern=1 len=" + len + " idx=" + i);
                        }
                        t.verify(baseId + i);
                    } else if (arr[i] != null) {
                        throw new AssertionError("Unexpected non-null at pattern=1 len=" + len + " idx=" + i);
                    }
                }
            }
            case 2 -> {
                for (int i = 0; i < len; i++) {
                    Object o = arr[i];
                    if (o == null) {
                        throw new AssertionError("Unexpected null at pattern=2 len=" + len + " idx=" + i);
                    }
                    if ((i & 7) == 5) {
                        byte[] ba = (byte[]) o;
                        if (ba.length != 12 || ba[0] != (byte) (baseId + i)) {
                            throw new AssertionError("Corrupted byte[] at len=" + len + " idx=" + i);
                        }
                    } else if ((i & 7) == 6) {
                        int[] ia = (int[]) o;
                        if (ia.length != 4 || ia[0] != baseId + i) {
                            throw new AssertionError("Corrupted int[] at len=" + len + " idx=" + i);
                        }
                    } else if ((i & 7) == 7) {
                        long[] la = (long[]) o;
                        if (la.length != 2 || la[0] != (long) baseId + i) {
                            throw new AssertionError("Corrupted long[] at len=" + len + " idx=" + i);
                        }
                    } else {
                        ((Tag) o).verify(baseId + i);
                    }
                }
            }
            case 3 -> {
                int mid = len / 2;
                int last = len - 1;
                for (int i = 0; i < len; i++) {
                    if (i == 0 || i == mid || i == last) {
                        Tag t = (Tag) arr[i];
                        if (t == null) {
                            throw new AssertionError("Missing boundary Tag at len=" + len + " idx=" + i);
                        }
                        t.verify(baseId + i);
                    } else if (arr[i] != null) {
                        throw new AssertionError("Unexpected interior non-null at len=" + len + " idx=" + i);
                    }
                }
            }
            default -> throw new AssertionError("Unknown pattern: " + pattern);
        }
    }

    public static void main(String[] args) {
        List<Object> deadPadding = new ArrayList<>();
        // Allocate leading dead space so Phase 4 compaction MUST slide every live object down.
        for (int i = 0; i < 4096; i++) {
            deadPadding.add(new byte[2048]);
        }

        Object[][][] all = new Object[LENGTHS.length][4][];
        for (int li = 0; li < LENGTHS.length; li++) {
            int len = LENGTHS[li];
            for (int pat = 0; pat < 4; pat++) {
                // Keep dense pattern bounded for the largest 65537 array to stay well under -Xmx128m.
                if (pat == 2 && len > 8193) {
                    continue;
                }
                int baseId = (li + 1) * 100_000 + pat * 10_000;
                all[li][pat] = buildPattern(len, pat, baseId, deadPadding);
            }
        }

        // Nested Object[][] verification
        Object[][] matrix = new Object[33][];
        for (int r = 0; r < matrix.length; r++) {
            matrix[r] = new Object[r + 1];
            matrix[r][0] = new Tag(9_000_000 + r);
            matrix[r][r] = new Tag(9_100_000 + r);
        }

        // Promote to Old, drop all dead padding so Full GC slides everything, and mutate Old -> Young slots.
        System.gc();
        deadPadding.clear();
        deadPadding = null;

        // Churn nursery & mutate boundary slots to freshly allocated Young Tags before Full GC.
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < 1024; i++) {
                blackhole = new byte[4096];
            }
            for (int li = 0; li < LENGTHS.length; li++) {
                int len = LENGTHS[li];
                if (len > 0) {
                    int baseId = (li + 1) * 100_000 + 3 * 10_000;
                    all[li][3][0] = new Tag(baseId);
                    all[li][3][len - 1] = new Tag(baseId + (len - 1));
                }
            }
            System.gc();
        }

        // Verify every single element across all lengths, patterns, and nested arrays.
        for (int li = 0; li < LENGTHS.length; li++) {
            int len = LENGTHS[li];
            for (int pat = 0; pat < 4; pat++) {
                if (pat == 2 && len > 8193) {
                    continue;
                }
                int baseId = (li + 1) * 100_000 + pat * 10_000;
                verifyPattern(all[li][pat], len, pat, baseId);
            }
        }

        for (int r = 0; r < matrix.length; r++) {
            if (matrix[r].length != r + 1) {
                throw new AssertionError("Matrix row length mismatch at " + r);
            }
            if (r == 0) {
                ((Tag) matrix[0][0]).verify(9_100_000);
            } else {
                ((Tag) matrix[r][0]).verify(9_000_000 + r);
                ((Tag) matrix[r][r]).verify(9_100_000 + r);
                for (int c = 1; c < r; c++) {
                    if (matrix[r][c] != null) {
                        throw new AssertionError("Matrix interior non-null at [" + r + "][" + c + "]");
                    }
                }
            }
        }
    }
}
