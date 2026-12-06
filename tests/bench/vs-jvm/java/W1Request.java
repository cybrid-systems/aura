import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;

/** Issue #5743 W1 — request-level workload (S2 shape), standard library only. */
public final class W1Request {
    private static final String JSON =
            "{\"id\":42,\"user\":\"alice\",\"tags\":[\"alpha\",\"beta\",\"gamma\",\"delta\"],"
                    + "\"payload\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}";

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

    /** Hand-written single-pass parser: keeps the same allocation shape as the
     * Aura json-parse call (string keys + numbers), returns a checksum. */
    static int parseJson(String s) {
        int checksum = 0;
        int i = 0;
        while (i < s.length()) {
            char c = s.charAt(i);
            if (c == '"') {
                int j = i + 1;
                int len = 0;
                while (j < s.length()) {
                    char d = s.charAt(j);
                    if (d == '\\' && j + 1 < s.length()) {
                        len++;
                        j += 2;
                        continue;
                    }
                    if (d == '"') break;
                    len++;
                    j++;
                }
                int k = j + 1;
                while (k < s.length() && Character.isWhitespace(s.charAt(k))) k++;
                if (k < s.length() && s.charAt(k) == ':') checksum += len;
                i = j + 1;
            } else {
                if (Character.isDigit(c)) checksum += (c - '0');
                i++;
            }
        }
        return checksum;
    }

    static int handle(int req) {
        StringBuilder buf = new StringBuilder();
        int chk = 0;
        for (int j = 0; j < 8; j++) {
            chk += parseJson(JSON);
            buf.append("r").append(req).append(':').append(j)
                    .append(":0123456789abcdef0123456789abcdef;");
        }
        HashMap<String, Object> h = new HashMap<>();
        for (int k = 0; k < 8; k++) {
            h.put(Integer.toString(k), Arrays.asList(k, buf.toString()));
        }
        return buf.length() + chk + h.size();
    }

    public static void main(String[] args) throws Exception {
        int live = envInt("W1_LIVE", 100000);
        int reqs = envInt("W1_REQS", 1000);
        int interval = envInt("W1_INTERVAL_MS", 5);
        int warm = envInt("W1_WARMUP", 200);

        Object[] keep = new Object[live];
        for (int i = 0; i < live; i++) keep[i] = Integer.valueOf(i);
        for (int w = 0; w < warm; w++) handle(w);

        long t0 = ms();
        int sink = 0;
        for (int i = 0; i < reqs; i++) {
            long due = t0 + (long) i * interval;
            long now = ms();
            if (now < due) Thread.sleep(due - now);
            sink += handle(i);
            long done = ms();
            System.out.println("SAMPLE " + due + " " + done);
        }
        System.out.println("W1 {\"workload\":\"W1\",\"live\":" + live
                + ",\"reqs\":" + reqs
                + ",\"interval_ms\":" + interval
                + ",\"live_len\":" + keep.length
                + ",\"sink\":" + sink
                + ",\"wall_ms\":" + (ms() - t0)
                + ",\"pause_count\":-1,\"pause_p99_us\":-1}");
    }
}
