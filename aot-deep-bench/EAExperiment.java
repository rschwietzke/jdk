import com.sun.management.ThreadMXBean;
import java.lang.management.ManagementFactory;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.function.IntToLongFunction;

public class EAExperiment {
    public static volatile long BLACKHOLE;
    public static volatile Point ESCAPED_SINK;

    private static final int WARMUP_ITERS = 500_000;
    private static final int MEASURE_ITERS = 2_000_000;
    private static final int MEASURE_ROUNDS = 3;

    private static final ThreadMXBean THREAD_MX =
            (ThreadMXBean) ManagementFactory.getThreadMXBean();

    static final class Point {
        int x;
        int y;

        Point(int x, int y) {
            this.x = x;
            this.y = y;
        }
    }

    static final class Stats {
        int a, b, c, d;

        Stats(int a, int b, int c, int d) {
            this.a = a;
            this.b = b;
            this.c = c;
            this.d = d;
        }
    }

    // ---- A1: Deep call chain (20 levels > default MaxInlineLevel=15) ----
    private static long d20(Point p, int i) { return p.x + p.y + (i & 3); }
    private static long d19(Point p, int i) { p.x += 1; return d20(p, i ^ 1); }
    private static long d18(Point p, int i) { p.y += 2; return d19(p, i ^ 2); }
    private static long d17(Point p, int i) { p.x -= 1; return d18(p, i ^ 3); }
    private static long d16(Point p, int i) { p.y -= 1; return d17(p, i ^ 4); }
    private static long d15(Point p, int i) { p.x += (i & 1); return d16(p, i ^ 5); }
    private static long d14(Point p, int i) { p.y += (i & 2); return d15(p, i ^ 6); }
    private static long d13(Point p, int i) { p.x ^= 3; return d14(p, i ^ 7); }
    private static long d12(Point p, int i) { p.y ^= 5; return d13(p, i ^ 8); }
    private static long d11(Point p, int i) { p.x += 3; return d12(p, i ^ 9); }
    private static long d10(Point p, int i) { p.y += 4; return d11(p, i ^ 10); }
    private static long d9(Point p, int i)  { p.x -= 2; return d10(p, i ^ 11); }
    private static long d8(Point p, int i)  { p.y -= 3; return d9(p, i ^ 12); }
    private static long d7(Point p, int i)  { p.x += (i & 3); return d8(p, i ^ 13); }
    private static long d6(Point p, int i)  { p.y += (i & 5); return d7(p, i ^ 14); }
    private static long d5(Point p, int i)  { p.x ^= 7; return d6(p, i ^ 15); }
    private static long d4(Point p, int i)  { p.y ^= 9; return d5(p, i ^ 16); }
    private static long d3(Point p, int i)  { p.x += 5; return d4(p, i ^ 17); }
    private static long d2(Point p, int i)  { p.y += 6; return d3(p, i ^ 18); }
    private static long d1(Point p, int i)  { p.x += 7; return d2(p, i ^ 19); }

    private static long run_A1_deepCallChain(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = new Point(i, i + 1);
            sum += d1(p, i);
        }
        return sum;
    }

    // ---- A2: Single hot callee > default FreqInlineSize=325 ----
    private static long largeCalleeHelper(Stats s, int i) {
        int a = s.a;
        int b = s.b;
        int c = s.c;
        int d = s.d;

        a = a + b + (i & 7);
        b = b ^ c + 3;
        c = c + d - (a & 15);
        d = d + a + (b & 31);

        switch (i & 7) {
            case 0 -> { a += c * 3; b -= d; c ^= a + 11; d += b & 15; }
            case 1 -> { a -= d * 2; b += c; c += b ^ 7;  d -= a & 7;  }
            case 2 -> { a ^= b + 5; b -= a; c -= d * 3; d += c & 31; }
            case 3 -> { a += d + 9; b ^= c; c += a * 2; d ^= b + 13; }
            case 4 -> { a -= c + 1; b += d; c ^= b - 3; d += a * 5;  }
            case 5 -> { a ^= d - 2; b -= c; c += d + 7; d -= b ^ 11; }
            case 6 -> { a += b * 4; b ^= a; c -= a + 5; d += c ^ 3;  }
            default -> { a -= b - 4; b += a; c ^= d + 9; d -= c & 3; }
        }

        s.a = a + (c >>> 2);
        s.b = b + (d >>> 3);
        s.c = c - (a & 63);
        s.d = d ^ (b & 127);

        if ((s.a & 1) == 0) {
            s.a += s.b + 17;
            s.c -= s.d ^ 5;
        } else {
            s.b += s.c + 23;
            s.d -= s.a ^ 9;
        }

        if ((s.b & 3) == 1) {
            s.c += (s.a << 1) - s.d;
            s.a ^= s.d + 31;
        } else {
            s.d += (s.b << 1) - s.c;
            s.b ^= s.a + 19;
        }

        if ((s.c & 7) < 4) {
            s.a = s.a + s.c - s.b;
            s.d = s.d + s.b - s.a;
        } else {
            s.b = s.b + s.d - s.c;
            s.c = s.c + s.a - s.d;
        }

        int r1 = s.a + s.b;
        int r2 = s.c + s.d;
        int r3 = (s.a ^ s.c) + (s.b ^ s.d);
        int r4 = (s.a - s.d) ^ (s.b - s.c);
        s.a = r1 + (r3 & 15);
        s.b = r2 + (r4 & 15);
        s.c = r3 ^ (r1 >>> 1);
        s.d = r4 ^ (r2 >>> 1);

        return (long) s.a + s.b + s.c + s.d;
    }

    private static long run_A2_largeCallee(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Stats s = new Stats(i, i + 1, i + 2, i + 3);
            sum += largeCalleeHelper(s, i);
        }
        return sum;
    }

    // ---- A3: Temp array > default EliminateAllocationArraySizeLimit=64 ----
    private static long run_A3_largeTempArray(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int[] buf = new int[128];
            buf[0] = i;
            buf[7] = i + 1;
            buf[15] = i + 2;
            buf[23] = i + 3;
            buf[31] = i + 4;
            buf[39] = i + 5;
            buf[47] = i + 6;
            buf[55] = i + 7;
            buf[63] = i + 8;
            buf[71] = i + 9;
            buf[79] = i + 10;
            buf[87] = i + 11;
            buf[95] = i + 12;
            buf[103] = i + 13;
            buf[111] = i + 14;
            buf[127] = i + 15;

            sum += buf[0] + buf[7] + buf[15] + buf[23]
                 + buf[31] + buf[39] + buf[47] + buf[55]
                 + buf[63] + buf[71] + buf[79] + buf[87]
                 + buf[95] + buf[103] + buf[111] + buf[127];
        }
        return sum;
    }

    // ---- A4: Multi-layer fluent/decorator wrapper pipeline ----
    interface IntStage {
        int eval(Point p, int v);
    }

    static final class BaseStage implements IntStage {
        private final int bias;
        BaseStage(int bias) { this.bias = bias; }
        private int leafCompute(Point p, int v) { return p.x + p.y + v + bias; }
        private int step2(Point p, int v) { return leafCompute(p, v + 1); }
        private int step1(Point p, int v) { return step2(p, v ^ 3); }
        @Override public int eval(Point p, int v) { return step1(p, v + bias); }
    }

    static final class AddStage implements IntStage {
        private final IntStage next;
        private final int delta;
        AddStage(IntStage next, int delta) { this.next = next; this.delta = delta; }
        private int forward(Point p, int v) { return next.eval(p, v + delta); }
        private int adjust(Point p, int v) { p.x += delta; return forward(p, v); }
        @Override public int eval(Point p, int v) { return adjust(p, v); }
    }

    static final class XorStage implements IntStage {
        private final IntStage next;
        private final int mask;
        XorStage(IntStage next, int mask) { this.next = next; this.mask = mask; }
        private int forward(Point p, int v) { return next.eval(p, v ^ mask); }
        private int adjust(Point p, int v) { p.y ^= mask; return forward(p, v); }
        @Override public int eval(Point p, int v) { return adjust(p, v); }
    }

    static final class MixStage implements IntStage {
        private final IntStage next;
        private final int salt;
        MixStage(IntStage next, int salt) { this.next = next; this.salt = salt; }
        private int forward(Point p, int v) { return next.eval(p, v + (salt & 7)); }
        private int adjust(Point p, int v) { p.x += p.y & 3; return forward(p, v); }
        @Override public int eval(Point p, int v) { return adjust(p, v); }
    }

    static final class ClampStage implements IntStage {
        private final IntStage next;
        private final int limit;
        ClampStage(IntStage next, int limit) { this.next = next; this.limit = limit; }
        private int forward(Point p, int v) { return next.eval(p, v & limit); }
        private int adjust(Point p, int v) { p.y += 1; return forward(p, v); }
        @Override public int eval(Point p, int v) { return adjust(p, v); }
    }

    static final class ShiftStage implements IntStage {
        private final IntStage next;
        private final int shift;
        ShiftStage(IntStage next, int shift) { this.next = next; this.shift = shift; }
        private int forward(Point p, int v) { return next.eval(p, v + (shift >>> 1)); }
        private int adjust(Point p, int v) { p.x -= 1; return forward(p, v); }
        @Override public int eval(Point p, int v) { return adjust(p, v); }
    }

    private static long run_A4_wrapperChain(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = new Point(i, i + 1);
            IntStage pipeline = new ShiftStage(
                    new ClampStage(
                            new MixStage(
                                    new XorStage(
                                            new AddStage(
                                                    new BaseStage(i & 7),
                                                    i & 3),
                                            5),
                                    9),
                            255),
                    3);
            sum += pipeline.eval(p, i);
        }
        return sum;
    }

    // ---- B1: Rare escape branch (classic PEA) ----
    private static long run_B1_rareEscapeBranch(int iters) {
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

    // ---- B2: Merge read-only (allocates on JDK 21; ReduceAllocationMerges handles on JDK 22-29) ----
    private static long run_B2_mergeReadOnly(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = ((i & 1) == 0) ? new Point(i, 1) : new Point(i, 2);
            sum += p.x + p.y;
        }
        return sum;
    }

    // ---- B3: Merge with post-merge mutation (un-eliminable even in JDK 29) ----
    private static long run_B3_mergeWithMutation(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point p = ((i & 1) == 0) ? new Point(i, 1) : new Point(i, 2);
            p.x += (i & 7);
            sum += p.x + p.y;
        }
        return sum;
    }

    // ---- B4: Merge arrays (un-eliminable even in JDK 29) ----
    private static long run_B4_mergeArray(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int[] a = ((i & 1) == 0) ? new int[]{i, 1} : new int[]{i, 2};
            sum += a[0] + a[1];
        }
        return sum;
    }

    // ---- B5: Megamorphic 4-way non-escaping dispatch ----
    interface Reducer {
        long eval(Point p);
    }

    static final class AddReducer implements Reducer {
        @Override public long eval(Point p) { return p.x + p.y; }
    }

    static final class SubReducer implements Reducer {
        @Override public long eval(Point p) { return p.x - p.y; }
    }

    static final class XorReducer implements Reducer {
        @Override public long eval(Point p) { return p.x ^ p.y; }
    }

    static final class MixReducer implements Reducer {
        @Override public long eval(Point p) { return (p.x << 1) + (p.y >>> 1); }
    }

    private static final Reducer[] REDUCERS = new Reducer[]{
            new AddReducer(), new SubReducer(), new XorReducer(), new MixReducer()
    };

    private static long b5Step(Reducer[] rs, int i) {
        Point p = new Point(i, i + 1);
        return rs[i & 3].eval(p);
    }

    private static long run_B5_megamorphicNoEscape(int iters) {
        long sum = 0;
        Reducer[] rs = REDUCERS;
        for (int i = 0; i < iters; i++) {
            sum += b5Step(rs, i);
        }
        return sum;
    }

    // ---- B6: Loop-carried retain-best merge ----
    private static long run_B6_loopRetainBest(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            Point best = new Point(i, -1);
            for (int k = 0; k < 16; k++) {
                Point p = new Point(i + k, (i ^ k) & 15);
                if (p.y > best.y) {
                    best = p;
                }
            }
            sum += best.x + best.y;
        }
        return sum;
    }

    private static void runBenchmark(String name, IntToLongFunction fn) {
        // Warmup so C2 compiles the benchmark root.
        BLACKHOLE += fn.applyAsLong(WARMUP_ITERS);
        try {
            Thread.sleep(100);
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
        BLACKHOLE += fn.applyAsLong(WARMUP_ITERS);

        double finalBytesPerOp = 0.0;
        double finalNsPerOp = 0.0;
        for (int r = 0; r < MEASURE_ROUNDS; r++) {
            long allocBefore = THREAD_MX.getCurrentThreadAllocatedBytes();
            long tBefore = System.nanoTime();
            long res = fn.applyAsLong(MEASURE_ITERS);
            long tAfter = System.nanoTime();
            long allocAfter = THREAD_MX.getCurrentThreadAllocatedBytes();
            BLACKHOLE += res;
            finalBytesPerOp = (allocAfter - allocBefore) / (double) MEASURE_ITERS;
            finalNsPerOp = (tAfter - tBefore) / (double) MEASURE_ITERS;
        }

        System.out.printf("%-26s  %8.2f B/op  %8.2f ns/op%n",
                name, finalBytesPerOp, finalNsPerOp);
    }

    public static void main(String[] args) {
        if (!THREAD_MX.isThreadAllocatedMemorySupported()) {
            System.err.println("Thread allocated memory not supported!");
            System.exit(1);
        }
        THREAD_MX.setThreadAllocatedMemoryEnabled(true);

        Map<String, IntToLongFunction> benchmarks = new LinkedHashMap<>();
        benchmarks.put("A1_deepCallChain", EAExperiment::run_A1_deepCallChain);
        benchmarks.put("A2_largeCallee", EAExperiment::run_A2_largeCallee);
        benchmarks.put("A3_largeTempArray", EAExperiment::run_A3_largeTempArray);
        benchmarks.put("A4_wrapperChain", EAExperiment::run_A4_wrapperChain);
        benchmarks.put("B1_rareEscapeBranch", EAExperiment::run_B1_rareEscapeBranch);
        benchmarks.put("B2_mergeReadOnly", EAExperiment::run_B2_mergeReadOnly);
        benchmarks.put("B3_mergeWithMutation", EAExperiment::run_B3_mergeWithMutation);
        benchmarks.put("B4_mergeArray", EAExperiment::run_B4_mergeArray);
        benchmarks.put("B5_megamorphicNoEscape", EAExperiment::run_B5_megamorphicNoEscape);
        benchmarks.put("B6_loopRetainBest", EAExperiment::run_B6_loopRetainBest);

        String target = args.length > 0 ? args[0] : "all";
        if ("all".equals(target)) {
            for (var e : benchmarks.entrySet()) {
                runBenchmark(e.getKey(), e.getValue());
            }
        } else {
            IntToLongFunction fn = benchmarks.get(target);
            if (fn == null) {
                System.err.println("Unknown benchmark: " + target);
                System.exit(2);
            }
            runBenchmark(target, fn);
        }
    }
}
