public class PEACorrectnessTest {
    public static volatile long BLACKHOLE;
    public static volatile Point ESCAPED_SINK;
    public static volatile boolean TRIGGER_DEOPT;
    public static volatile long DEOPT_CAPTURED;
    public static volatile boolean TRIGGER_DEOPT_B7;
    public static volatile long DEOPT_CAP_B7;
    public static volatile boolean TRIGGER_DEOPT_B8;
    public static volatile long DEOPT_CAP_B8;
    public static volatile int MODE_MASK = 3;

    static final class Point {
        int x;
        int y;
        Point(int x, int y) {
            this.x = x;
            this.y = y;
        }
    }

    static final class Pair {
        final int a;
        final int b;
        Pair(int a, int b) {
            this.a = a;
            this.b = b;
        }
    }

    static final Pair EXISTING = new Pair(42, 7);

    // B1: Rare escape branch - verify exact sum AND live ESCAPED_SINK identity/fields
    private static long testB1(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = new Point(i, i + 1);
            if ((i & 0xFFFF) == 0) {
                ESCAPED_SINK = p;
            }
            sum += p.x + p.y;
        }
        return sum;
    }

    // B3: Post-merge mutation
    private static long testB3(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = ((i & 1) == 0) ? new Point(i, 1) : new Point(i, 2);
            p.x += (i & 7);
            sum += p.x + p.y;
        }
        return sum;
    }

    // B4: Array merge
    private static long testB4(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int[] a = ((i & 1) == 0) ? new int[]{i, 1} : new int[]{i, 2};
            sum += a[0] + a[1];
        }
        return sum;
    }

    // B6: Loop-carried retain-best (non-constant bound + optional forced mid-loop deopt)
    private static long testB6(int iters, int innerBound) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point best = new Point(i, -1);
            for (int k = 0; k < innerBound; k++) {
                Point p = new Point(i + k, (i ^ k) & 15);
                if (p.y > best.y) {
                    best = p;
                }
                if (TRIGGER_DEOPT && i == 1_500_000 && k == 9) {
                    DEOPT_CAPTURED = ((long) best.x << 32) | (best.y & 0xFFFFFFFFL);
                    TRIGGER_DEOPT = false;
                }
            }
            sum += best.x + best.y;
        }
        return sum;
    }

    // B7: 3-way chained nested Phi merge (Phi1 -> Phi2) with 2 final-field allocs + 1 existing object + deopt
    private static long testB7_nestedPhiMerge(int iters, Pair fallback) {
        long sum = 0;
        int m = MODE_MASK;
        for (int i = 0; i < iters; i++) {
            Pair p;
            int sel = i & m;
            if (sel != 0) {
                Pair inner;
                if ((i & 1) == 0) {
                    inner = new Pair(i, 11);
                } else {
                    inner = new Pair(i + 1, 22);
                }
                p = inner;
            } else {
                p = fallback;
            }
            sum += p.a + p.b;
            if (TRIGGER_DEOPT_B7 && i == 1_500_001) {
                DEOPT_CAP_B7 = ((long) p.a << 32) | (p.b & 0xFFFFFFFFL);
                TRIGGER_DEOPT_B7 = false;
            }
        }
        return sum;
    }

    // B8: Nested CastPP -> Phi merge (Phi1 -> null check / CastPP -> Phi2) with deopt
    private static long testB8_nestedCastPhiMerge(int iters, Pair fallback) {
        long sum = 0;
        int m = MODE_MASK;
        for (int i = 0; i < iters; i++) {
            Pair p;
            int sel = i & m;
            if (sel != 0) {
                Pair inner;
                if (sel == 1) {
                    inner = new Pair(i + 3, 33);
                } else if (sel == 2) {
                    inner = new Pair(i + 5, 44);
                } else {
                    inner = (i == -1) ? null : fallback;
                }
                if (inner == null) {
                    inner = fallback;
                }
                p = inner;
            } else {
                p = fallback;
            }
            sum += p.a + p.b;
            if (TRIGGER_DEOPT_B8 && i == 1_500_002) {
                DEOPT_CAP_B8 = ((long) p.a << 32) | (p.b & 0xFFFFFFFFL);
                TRIGGER_DEOPT_B8 = false;
            }
        }
        return sum;
    }

    private static long expectedB1(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            sum += (long) i + (i + 1);
        }
        return sum;
    }

    private static long expectedB3(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int x = i + (i & 7);
            int y = ((i & 1) == 0) ? 1 : 2;
            sum += x + y;
        }
        return sum;
    }

    private static long expectedB4(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int y = ((i & 1) == 0) ? 1 : 2;
            sum += i + y;
        }
        return sum;
    }

    private static long expectedB6(int iters, int innerBound) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int bx = i, by = -1;
            for (int k = 0; k < innerBound; k++) {
                int px = i + k, py = (i ^ k) & 15;
                if (py > by) {
                    bx = px;
                    by = py;
                }
            }
            sum += bx + by;
        }
        return sum;
    }

    private static long expectedB6DeoptCapture(int innerBound) {
        int i = 1_500_000;
        int bx = i, by = -1;
        for (int k = 0; k <= 9 && k < innerBound; k++) {
            int px = i + k, py = (i ^ k) & 15;
            if (py > by) {
                bx = px;
                by = py;
            }
        }
        return ((long) bx << 32) | (by & 0xFFFFFFFFL);
    }

    private static long expectedB7(int iters, Pair fallback) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int sel = i & 3;
            if (sel != 0) {
                if ((i & 1) == 0) sum += (long) i + 11;
                else sum += (long) (i + 1) + 22;
            } else {
                sum += (long) fallback.a + fallback.b;
            }
        }
        return sum;
    }

    private static long expectedB8(int iters, Pair fallback) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int sel = i & 3;
            if (sel == 1) sum += (long) (i + 3) + 33;
            else if (sel == 2) sum += (long) (i + 5) + 44;
            else sum += (long) fallback.a + fallback.b;
        }
        return sum;
    }

    public static void main(String[] args) throws Exception {
        boolean doDeopt = args.length > 0 && "deopt".equals(args[0]);
        int warmup = 500_000;
        int n = 1_600_000;
        int inner = 16;

        // Warmup with TRIGGER_DEOPT == false so the deopt branch stays cold in training/assembly.
        BLACKHOLE += testB1(warmup) + testB3(warmup) + testB4(warmup) + testB6(warmup, inner)
                + testB7_nestedPhiMerge(warmup, EXISTING) + testB8_nestedCastPhiMerge(warmup, EXISTING);
        Thread.sleep(100);
        BLACKHOLE += testB1(warmup) + testB3(warmup) + testB4(warmup) + testB6(warmup, inner)
                + testB7_nestedPhiMerge(warmup, EXISTING) + testB8_nestedCastPhiMerge(warmup, EXISTING);

        // Verify B1 sum AND ESCAPED_SINK state
        ESCAPED_SINK = null;
        long r1 = testB1(n);
        long e1 = expectedB1(n);
        if (r1 != e1) {
            throw new AssertionError("B1 sum mismatch: got=" + r1 + " expected=" + e1);
        }
        int lastEsc = ((n - 1) & ~0xFFFF);
        if (ESCAPED_SINK == null || ESCAPED_SINK.x != lastEsc || ESCAPED_SINK.y != lastEsc + 1) {
            throw new AssertionError("B1 sink mismatch: sink=" +
                (ESCAPED_SINK == null ? "null" : (ESCAPED_SINK.x + "," + ESCAPED_SINK.y)) +
                " expected=" + lastEsc + "," + (lastEsc + 1));
        }

        // Verify B3
        long r3 = testB3(n);
        long e3 = expectedB3(n);
        if (r3 != e3) {
            throw new AssertionError("B3 sum mismatch: got=" + r3 + " expected=" + e3);
        }

        // Verify B4
        long r4 = testB4(n);
        long e4 = expectedB4(n);
        if (r4 != e4) {
            throw new AssertionError("B4 sum mismatch: got=" + r4 + " expected=" + e4);
        }

        // Verify B6 (with optional forced mid-loop deopt)
        DEOPT_CAPTURED = -1;
        TRIGGER_DEOPT = doDeopt;
        long r6 = testB6(n, inner);
        long e6 = expectedB6(n, inner);
        if (r6 != e6) {
            throw new AssertionError("B6 sum mismatch: got=" + r6 + " expected=" + e6);
        }
        if (doDeopt) {
            long expCap = expectedB6DeoptCapture(inner);
            if (DEOPT_CAPTURED != expCap) {
                throw new AssertionError("B6 deopt capture mismatch: got=" + DEOPT_CAPTURED + " expected=" + expCap);
            }
        }

        // Verify B7 (nested Phi merge)
        DEOPT_CAP_B7 = -1;
        TRIGGER_DEOPT_B7 = doDeopt;
        long r7 = testB7_nestedPhiMerge(n, EXISTING);
        long e7 = expectedB7(n, EXISTING);
        if (r7 != e7) {
            throw new AssertionError("B7 sum mismatch: got=" + r7 + " expected=" + e7);
        }
        if (doDeopt) {
            long exp7 = ((long) (1_500_001 + 1) << 32) | 22L;
            if (DEOPT_CAP_B7 != exp7) {
                throw new AssertionError("B7 deopt capture mismatch: got=" + DEOPT_CAP_B7 + " expected=" + exp7);
            }
        }

        // Verify B8 (nested CastPP -> Phi merge)
        DEOPT_CAP_B8 = -1;
        TRIGGER_DEOPT_B8 = doDeopt;
        long r8 = testB8_nestedCastPhiMerge(n, EXISTING);
        long e8 = expectedB8(n, EXISTING);
        if (r8 != e8) {
            throw new AssertionError("B8 sum mismatch: got=" + r8 + " expected=" + e8);
        }
        if (doDeopt) {
            long exp8 = ((long) (1_500_002 + 5) << 32) | 44L;
            if (DEOPT_CAP_B8 != exp8) {
                throw new AssertionError("B8 deopt capture mismatch: got=" + DEOPT_CAP_B8 + " expected=" + exp8);
            }
        }

        System.out.printf("PEACorrectnessTest OK: B1=%d (sink=%d,%d) B3=%d B4=%d B6=%d B7=%d B8=%d deopt=%s%n",
                r1, ESCAPED_SINK.x, ESCAPED_SINK.y, r3, r4, r6, r7, r8,
                doDeopt ? ("OK(cap=" + DEOPT_CAPTURED + "," + DEOPT_CAP_B7 + "," + DEOPT_CAP_B8 + ")") : "skipped");
    }
}
