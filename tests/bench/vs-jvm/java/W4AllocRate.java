/** Issue #5743 W4 — multi-thread allocation-rate microbenchmark. */
public final class W4AllocRate {
    // A static root defeats escape analysis, which would otherwise remove the
    // per-iteration arrays and make the JVM row incomparable.
    static volatile Object LAST_KEEP;

    static int envInt(String name, int fallback) {
        String v = System.getenv(name);
        if (v == null || v.isEmpty()) return fallback;
        try {
            return Integer.parseInt(v);
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    static long ms() {
        return System.nanoTime() / 1_000_000L;
    }

    static int churn(int n) {
        long[][] keep = new long[n][];
        for (int i = 0; i < n; i++) {
            keep[i] = new long[] {i, i};
        }
        long checksum = 0;
        for (long[] p : keep) checksum += p[0];
        LAST_KEEP = keep;
        return keep.length + (checksum == Long.MIN_VALUE ? 1 : 0);
    }

    public static void main(String[] args) throws Exception {
        int per = envInt("W4_PER", 100000);
        int nfib = envInt("W4_FIBERS", 8);

        long t1 = ms();
        int one = churn(per);
        long wall1 = ms() - t1;

        long tN = ms();
        Thread[] threads = new Thread[nfib];
        final int[] results = new int[nfib];
        for (int f = 0; f < nfib; f++) {
            final int idx = f;
            threads[f] = new Thread(() -> results[idx] = churn(per));
            threads[f].start();
        }
        for (Thread t : threads) t.join();
        long wallN = ms() - tN;

        int checksum = one;
        for (int r : results) checksum += r;
        System.out.println("W4 {\"workload\":\"W4\",\"per_worker\":" + per
                + ",\"fibers\":" + nfib
                + ",\"wall1_ms\":" + wall1
                + ",\"wallN_ms\":" + wallN
                + ",\"checksum\":" + checksum
                + ",\"pause_count\":-1,\"pause_p99_us\":-1}");
    }
}
