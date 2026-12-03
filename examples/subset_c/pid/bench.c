/* bench.c - legacy vs generated C, same stimulus, same compiler flags (#5630).
 *
 *   aura --emit-c --no-runtime pid.aura pid.c
 *   cc -std=c17 -O2 legacy_pid.c pid.c bench.c -o bench && ./bench
 *
 * Runs ROUNDS x 1200 steps of the same closed loop through each controller
 * and prints nanoseconds per step; checks that both produced the same
 * outputs so the timing compares equal work. Sizes come from `size` on the
 * two object files (see README.md). Timing is wall clock and noisy; the
 * point is a reproducible method, not a promise that one side is faster. */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <time.h>

#include "legacy_pid.h"
#include "pid.h"

#define ROUNDS 2000
#define STEPS 1200

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static long sp_at(int k)
{
    return (k < 200) ? 6000 : (k < 400) ? 1000 : (k < 600) ? 1000 + (k - 400) * 40 : 4500;
}

int main(void)
{
    volatile long sink = 0;
    long sum_legacy = 0, sum_aura = 0;
    double t0, t1, t2;
    int r, k;

    t0 = now_ns();
    for (r = 0; r < ROUNDS; ++r) {
        LEGACY_PID lp = {1200, 150, 300, 0, 2000, 0, 10000, -5000, 8000};
        long meas = 2000;
        for (k = 0; k < STEPS; ++k) {
            long out = legacy_pid_step(&lp, sp_at(k), meas);
            sum_legacy += out;
            meas += (out - (meas - 1500)) / 20;
        }
    }
    t1 = now_ns();
    for (r = 0; r < ROUNDS; ++r) {
        Pid ap;
        long meas = 2000;
        pid_init(&ap, 1200, 150, 300, 2000, 0, 10000, -5000, 8000);
        for (k = 0; k < STEPS; ++k) {
            long out = (long)pid_step(&ap, sp_at(k), meas);
            sum_aura += out;
            meas += (out - (meas - 1500)) / 20;
        }
    }
    t2 = now_ns();
    sink = sum_legacy + sum_aura;
    (void)sink;
    printf("legacy %.2f ns/step\naura   %.2f ns/step\nsame-output %s\n",
           (t1 - t0) / (ROUNDS * (double)STEPS), (t2 - t1) / (ROUNDS * (double)STEPS),
           (sum_legacy == sum_aura) ? "yes" : "NO");
    return (sum_legacy == sum_aura) ? 0 : 1;
}
