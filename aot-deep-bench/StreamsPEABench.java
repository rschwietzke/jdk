import com.sun.management.ThreadMXBean;
import java.lang.management.ManagementFactory;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Optional;
import java.util.function.LongSupplier;

public class StreamsPEABench {
    public static volatile long BLACKHOLE;
    public static volatile Event AUDIT_SINK;
    public static volatile int MODE_MASK = 3;

    record Item(int id, int value, int weight) {}
    record Score(int id, long val) {}
    record Parsed(int tag, int value) {}
    record ParseResult(int kind, int value, int len) {}
    record Event(int id, int cost) {}
    record Candidate(int id, int score) {}
    record Vec2(int x, int y) {}

    static final ParseResult ZERO_RESULT = new ParseResult(0, 0, 0);

    static final class MutableAcc {
        int x;
        int y;
        MutableAcc(int x, int y) {
            this.x = x;
            this.y = y;
        }
    }

    interface Transform {
        Vec2 apply(Vec2 v, int k);
    }
    static final class AddT implements Transform {
        public Vec2 apply(Vec2 v, int k) { return new Vec2(v.x() + k, v.y() + 1); }
    }
    static final class SubT implements Transform {
        public Vec2 apply(Vec2 v, int k) { return new Vec2(v.x() - k, v.y() + 2); }
    }
    static final class XorT implements Transform {
        public Vec2 apply(Vec2 v, int k) { return new Vec2(v.x() ^ k, v.y() + 3); }
    }
    static final class MixT implements Transform {
        public Vec2 apply(Vec2 v, int k) { return new Vec2(v.x() + (k << 1), v.y() ^ k); }
    }

    static final List<Item> ITEMS = new ArrayList<>();
    static final List<Integer> INTS = new ArrayList<>();
    static final Transform[] TRANSFORMS = { new AddT(), new SubT(), new XorT(), new MixT() };

    static {
        for (int i = 0; i < 64; i++) {
            ITEMS.add(new Item(i, (i * 17 + 3) & 255, (i % 5) + 1));
            INTS.add(i * 13 + 7);
        }
    }

    private static final ThreadMXBean TMX = (ThreadMXBean) ManagementFactory.getThreadMXBean();

    // S1: Real Stream pipeline creating Score records
    private static long s1_streamRecordMapSum(int iters) {
        long total = 0;
        List<Item> list = ITEMS;
        for (int i = 0; i < iters; i++) {
            final int bias = i & 7;
            total += list.stream()
                    .filter(it -> (it.value() & 1) == 0)
                    .map(it -> new Score(it.id(), (long) it.value() * it.weight() + bias))
                    .mapToLong(Score::val)
                    .sum();
        }
        return total;
    }

    // S2: Optional chain creating Parsed records across 3-way classification
    private static long s2_optionalChain(int iters) {
        long total = 0;
        int m = MODE_MASK;
        for (int i = 0; i < iters; i++) {
            Optional<Parsed> opt;
            int sel = i & m;
            if (sel == 0) {
                opt = Optional.empty();
            } else if (sel == 1) {
                opt = Optional.of(new Parsed(1, i + 11));
            } else {
                opt = Optional.of(new Parsed(2, i + 23));
            }
            int v = opt.filter(p -> p.value() >= 0)
                    .map(p -> p.value() + p.tag())
                    .orElse(7);
            total += v;
        }
        return total;
    }

    // S3: Idiomatic 3-way parser returning a record (2 new records + cached ZERO singleton)
    private static ParseResult parse3Way(int i, int sel) {
        if (sel != 0) {
            ParseResult inner;
            if ((i & 1) == 0) {
                inner = new ParseResult(1, i, 2);
            } else {
                inner = new ParseResult(2, i + 1, 3);
            }
            return inner;
        }
        return ZERO_RESULT;
    }

    private static long s3_record3WayParser(int iters) {
        long total = 0;
        int m = MODE_MASK;
        for (int i = 0; i < iters; i++) {
            ParseResult r = parse3Way(i, i & m);
            total += r.kind() + r.value() + r.len();
        }
        return total;
    }

    // S4: Rare telemetry/audit record escaping 1 in 65536 iterations
    private static long s4_rareAuditRecord(int iters) {
        long total = 0;
        for (int i = 0; i < iters; i++) {
            Event ev = new Event(i, (i & 255) + 1);
            if ((i & 0xFFFF) == 0) {
                AUDIT_SINK = ev;
            }
            total += ev.cost();
        }
        return total;
    }

    // S5: Inner-window argmax retaining best Candidate record
    private static long s5_argmaxRecord(int iters) {
        long total = 0;
        int inner = 16;
        for (int i = 0; i < iters; i++) {
            Candidate best = new Candidate(i, -1);
            for (int k = 0; k < inner; k++) {
                Candidate c = new Candidate(i + k, (i ^ k) & 15);
                if (c.score() > best.score()) {
                    best = c;
                }
            }
            total += best.id() + best.score();
        }
        return total;
    }

    // S6: 4-way polymorphic strategy interface operating on Vec2 record
    private static long s6_polyStrategyRecord(int iters) {
        long total = 0;
        Transform[] ts = TRANSFORMS;
        int m = MODE_MASK;
        for (int i = 0; i < iters; i++) {
            Vec2 v = new Vec2(i, i + 3);
            Vec2 out = ts[i & m].apply(v, i & 31);
            total += out.x() + out.y();
        }
        return total;
    }

    // S7: 2-way small int[2] merge + MutableAcc post-merge mutation
    private static long s7_mergeArrayAndMutate(int iters) {
        long total = 0;
        for (int i = 0; i < iters; i++) {
            int[] pair = ((i & 1) == 0) ? new int[]{ i, 3 } : new int[]{ i + 1, 5 };
            MutableAcc acc = ((i & 2) == 0) ? new MutableAcc(pair[0], pair[1]) : new MutableAcc(pair[1], pair[0]);
            acc.x += (i & 7);
            total += acc.x + acc.y;
        }
        return total;
    }

    // S8: Boxed Stream<Integer> filter/map/reduce stress test
    private static long s8_boxedStreamReduce(int iters) {
        long total = 0;
        List<Integer> list = INTS;
        for (int i = 0; i < iters; i++) {
            total += list.stream()
                    .filter(x -> (x & 1) == 0)
                    .map(x -> x * 3 + 1)
                    .reduce(0, Integer::sum);
        }
        return total;
    }

    interface BenchFn {
        long run(int iters);
    }

    static final class Case {
        final String name;
        final int trainIters;
        final int warmupIters;
        final int measureIters;
        final BenchFn fn;
        Case(String name, int trainIters, int warmupIters, int measureIters, BenchFn fn) {
            this.name = name;
            this.trainIters = trainIters;
            this.warmupIters = warmupIters;
            this.measureIters = measureIters;
            this.fn = fn;
        }
    }

    private static double median(double[] arr) {
        double[] c = Arrays.copyOf(arr, arr.length);
        Arrays.sort(c);
        return c[c.length / 2];
    }

    public static void main(String[] args) throws Exception {
        boolean trainMode = args.length > 0 && "train".equals(args[0]);
        Case[] cases = {
            new Case("S1_streamRecordMapSum",  15_000,   30_000,   60_000, StreamsPEABench::s1_streamRecordMapSum),
            new Case("S2_optionalChain",       200_000, 1_000_000, 2_000_000, StreamsPEABench::s2_optionalChain),
            new Case("S3_record3WayParser",    200_000, 1_000_000, 2_000_000, StreamsPEABench::s3_record3WayParser),
            new Case("S4_rareAuditRecord",     200_000, 1_000_000, 2_000_000, StreamsPEABench::s4_rareAuditRecord),
            new Case("S5_argmaxRecord",         50_000,   200_000,   400_000, StreamsPEABench::s5_argmaxRecord),
            new Case("S6_polyStrategyRecord",  200_000, 1_000_000, 2_000_000, StreamsPEABench::s6_polyStrategyRecord),
            new Case("S7_mergeArrayAndMutate", 200_000, 1_000_000, 2_000_000, StreamsPEABench::s7_mergeArrayAndMutate),
            new Case("S8_boxedStreamReduce",    15_000,   30_000,   60_000, StreamsPEABench::s8_boxedStreamReduce),
        };

        if (trainMode) {
            long acc = 0;
            for (Case c : cases) {
                acc += c.fn.run(c.trainIters);
            }
            Thread.sleep(150);
            for (Case c : cases) {
                acc += c.fn.run(c.trainIters);
            }
            BLACKHOLE = acc;
            System.out.println("TRAIN_DONE checksum=" + acc);
            return;
        }

        for (Case c : cases) {
            // Warmup
            BLACKHOLE += c.fn.run(c.warmupIters);
            double[] bops = new double[3];
            double[] nsops = new double[3];
            long checksum = 0;
            for (int r = 0; r < 3; r++) {
                long tid = Thread.currentThread().threadId();
                long a0 = TMX.getThreadAllocatedBytes(tid);
                long t0 = System.nanoTime();
                long res = c.fn.run(c.measureIters);
                long t1 = System.nanoTime();
                long a1 = TMX.getThreadAllocatedBytes(tid);
                checksum = res;
                BLACKHOLE += res;
                bops[r] = (double) (a1 - a0) / c.measureIters;
                nsops[r] = (double) (t1 - t0) / c.measureIters;
            }
            System.out.printf("RESULT name=%-24s b_per_op=%8.2f ns_per_op=%8.2f checksum=%d%n",
                    c.name, median(bops), median(nsops), checksum);
        }
    }
}
