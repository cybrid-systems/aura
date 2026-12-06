/** Issue #5743 W2 — large live set (S1 shape), standard library only. */
public final class W2LargeLive {
    // Retained through the timed section: a static root defeats escape
    // analysis, which would otherwise remove most Integer allocations.
    static Object[] KEEP;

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

    public static void main(String[] args) {
        int live = envInt("W2_LIVE", 2000000);
        int iters = envInt("W2_ITERS", 2000);

        Object[] keep = new Object[live];
        for (int i = 0; i < live; i++) keep[i] = Integer.valueOf(i);
        KEEP = keep;

        long t0 = ms();
        // Consume the array so the JIT cannot eliminate the retained objects.
        long checksum = 0;
        for (int i = 0; i < live; i += 1000) checksum += ((Integer) keep[i]).intValue();
        int sink = 0;
        for (int i = 0; i < iters; i++) {
            java.util.ArrayList<String> lst = new java.util.ArrayList<>(32);
            for (int j = 0; j < 32; j++) {
                lst.add("t" + i + ":" + j);
            }
            sink += lst.size();
        }
        System.out.println("W2 {\"workload\":\"W2\",\"live\":" + live
                + ",\"iters\":" + iters
                + ",\"live_len\":" + keep.length
                + ",\"sink\":" + sink
                + ",\"checksum\":" + checksum
                + ",\"wall_ms\":" + (ms() - t0)
                + ",\"pause_count\":-1,\"pause_p99_us\":-1}");
    }
}
