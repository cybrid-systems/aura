/** Issue #5743 W5 — cold start: spawn -> READY is measured by the driver. */
public final class W5Startup {
    static long handler(long req) {
        return req + 1;
    }

    public static void main(String[] args) throws Exception {
        System.out.println("READY");
        System.out.flush();
        Thread.sleep(500);
        System.out.println("W5 {\"workload\":\"W5\",\"handler\":" + handler(7)
                + ",\"pause_count\":-1,\"pause_p99_us\":-1}");
    }
}
