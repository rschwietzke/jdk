import com.sun.management.ThreadMXBean;
import java.lang.management.ManagementFactory;

public class OpenWorldB5Test {
    public static volatile long BLACKHOLE;

    static final class Point {
        int x, y;
        Point(int x, int y) { this.x = x; this.y = y; }
    }

    public interface Reducer {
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

    // Loaded only in production via Class.forName when "with5th" is passed.
    public static final class FifthReducer implements Reducer {
        public FifthReducer() {}
        @Override public long eval(Point p) { return (long) p.x * 3L - (long) p.y * 2L; }
    }

    private static final Reducer[] FOUR = new Reducer[] {
        new AddReducer(), new SubReducer(), new XorReducer(), new MixReducer()
    };

    private static long step(Reducer r, int i) {
        Point p = new Point(i, i + 1);
        return r.eval(p);
    }

    private static long runFour(int iters) {
        long sum = 0;
        Reducer[] rs = FOUR;
        for (int i = 0; i < iters; i++) {
            sum += step(rs[i & 3], i);
        }
        return sum;
    }

    private static long expectedFour(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int x = i, y = i + 1;
            switch (i & 3) {
                case 0 -> sum += x + y;
                case 1 -> sum += x - y;
                case 2 -> sum += x ^ y;
                default -> sum += (x << 1) + (y >>> 1);
            }
        }
        return sum;
    }

    private static long expectedFifth(int iters) {
        long sum = 0;
        for (int i = 0; i < iters; i++) {
            int x = i, y = i + 1;
            sum += (long) x * 3L - (long) y * 2L;
        }
        return sum;
    }

    public static void main(String[] args) throws Exception {
        boolean with5th = args.length > 0 && "with5th".equals(args[0]);
        ThreadMXBean mx = (ThreadMXBean) ManagementFactory.getThreadMXBean();
        mx.setThreadAllocatedMemoryEnabled(true);

        // Warmup with the 4 known implementations so A4 locks in.
        long w = runFour(500_000);
        Thread.sleep(100);
        w += runFour(500_000);
        BLACKHOLE += w;

        int iters = 1_000_000;
        long allocBefore = mx.getCurrentThreadAllocatedBytes();
        long sum4 = runFour(iters);
        long allocAfter = mx.getCurrentThreadAllocatedBytes();
        long exp4 = expectedFour(iters);
        if (sum4 != exp4) {
            throw new AssertionError("4-way mismatch: got " + sum4 + " expected " + exp4);
        }
        System.out.printf("Phase1_4way: %.2f B/op  checksum=OK%n",
                (allocAfter - allocBefore) / (double) iters);

        if (with5th) {
            // Dynamically load unseen 5th implementation to force Reason_class_check deopt.
            Class<?> cls = Class.forName("OpenWorldB5Test$FifthReducer");
            Reducer fifth = (Reducer) cls.getDeclaredConstructor().newInstance();
            int iters5 = 200_000;
            long sum5 = 0;
            for (int i = 0; i < iters5; i++) {
                sum5 += step(fifth, i);
            }
            long exp5 = expectedFifth(iters5);
            if (sum5 != exp5) {
                throw new AssertionError("5th-way mismatch: got " + sum5 + " expected " + exp5);
            }
            System.out.printf("Phase2_5thImpl: checksum=OK (sum=%d)%n", sum5);
        }
    }
}
