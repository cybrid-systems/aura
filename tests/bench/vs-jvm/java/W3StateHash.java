import java.util.HashMap;

/** Issue #5743 W3 — 60-key state hash rebuilt every tick (#5732 shape). */
public final class W3StateHash {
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

    static String buildJson(int n) {
        StringBuilder sb = new StringBuilder("{");
        for (int i = 0; i < n; i++) {
            if (i > 0) sb.append(',');
            sb.append("\"k").append(i).append("\":").append(i * 7);
        }
        return sb.append('}').toString();
    }

    /** Same hand-written parser as W1; flat numeric object. */
    static HashMap<String, Long> parseFlat(String s) {
        HashMap<String, Long> out = new HashMap<>();
        int i = 0;
        while (i < s.length()) {
            if (s.charAt(i) == '"') {
                int j = i + 1;
                StringBuilder key = new StringBuilder();
                while (j < s.length() && s.charAt(j) != '"') {
                    key.append(s.charAt(j));
                    j++;
                }
                int k = j + 1;
                while (k < s.length() && s.charAt(k) != ':') k++;
                int v = k + 1;
                long value = 0;
                while (v < s.length() && Character.isDigit(s.charAt(v))) {
                    value = value * 10 + (s.charAt(v) - '0');
                    v++;
                }
                out.put(key.toString(), value);
                i = v;
            } else {
                i++;
            }
        }
        return out;
    }

    static int tick(int i, String json, int keys) {
        HashMap<String, Long> parsed = parseFlat(json);
        HashMap<String, Object> state = new HashMap<>();
        for (int k = 0; k < keys; k++) {
            String key = "k" + k;
            state.put(key, java.util.Arrays.asList(parsed.getOrDefault(key, 0L), i));
        }
        return state.size();
    }

    public static void main(String[] args) throws Exception {
        int keys = envInt("W3_KEYS", 60);
        int ticks = envInt("W3_TICKS", 1000);
        int interval = envInt("W3_INTERVAL_MS", 1);
        int warm = envInt("W3_WARMUP", 200);
        String json = buildJson(keys);
        for (int w = 0; w < warm; w++) tick(w, json, keys);

        long t0 = ms();
        int sink = 0;
        for (int i = 0; i < ticks; i++) {
            long due = t0 + (long) i * interval;
            long now = ms();
            if (now < due) Thread.sleep(due - now);
            sink += tick(i, json, keys);
            long done = ms();
            System.out.println("SAMPLE " + due + " " + done);
        }
        System.out.println("W3 {\"workload\":\"W3\",\"keys\":" + keys
                + ",\"ticks\":" + ticks
                + ",\"interval_ms\":" + interval
                + ",\"sink\":" + sink
                + ",\"wall_ms\":" + (ms() - t0)
                + ",\"pause_count\":-1,\"pause_p99_us\":-1}");
    }
}
