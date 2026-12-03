/* record_golden.c - record the legacy controller's behaviour (#5630).
 *
 * Drives legacy_pid_step in a closed loop with a toy first-order plant and a
 * fixed-seed stimulus, and prints one "sp meas out" line per step. The
 * stimulus covers the input range: setpoint steps, a ramp, measurement noise,
 * both actuator limits, integrator windup in both directions and the
 * extreme inputs (+-100000) allowed by the contract. Same binary, same
 * output: the committed golden.txt is this program's stdout.
 *
 *   cc -std=c17 -O2 legacy_pid.c record_golden.c -o record && ./record > golden.txt
 */
#include <stdio.h>

#include "legacy_pid.h"

#define STEPS 1200

static unsigned long seed = 20261203ul;

static long noise(long span) /* deterministic LCG, uniform in [-span, span] */
{
    seed = (seed * 1103515245ul + 12345ul) & 0x7ffffffful;
    return (long)(seed % (unsigned long)(2 * span + 1)) - span;
}

int main(void)
{
    LEGACY_PID pid = {1200, 150, 300, 0, 2000, 0, 10000, -5000, 8000};
    long meas = 2000; /* 20.00 degC */
    long sp, out;
    int k;

    printf("# kp=%ld ki=%ld kd=%ld out=[%ld,%ld] integ=[%ld,%ld] steps=%d\n", pid.kp, pid.ki,
           pid.kd, pid.out_min, pid.out_max, pid.integ_min, pid.integ_max, STEPS);
    for (k = 0; k < STEPS; ++k) {
        if (k < 200)
            sp = 6000;                          /* step up: hits out_max, winds up */
        else if (k < 400)
            sp = 1000;                          /* step down: hits out_min */
        else if (k < 600)
            sp = 1000 + (k - 400) * 40;         /* ramp */
        else if (k < 700)
            sp = (k % 2 == 0) ? 100000 : -100000; /* contract extremes */
        else
            sp = 4500;
        out = legacy_pid_step(&pid, sp, meas);
        printf("%ld %ld %ld\n", sp, meas, out);
        /* toy plant: heat from the actuator, loss to a 15.00 degC room */
        meas += (out - (meas - 1500)) / 20 + noise(15);
        if (k >= 600 && k < 700)
            meas = (k % 3 == 0) ? 100000 : -100000;
        else if (k == 700)
            meas = 2000;
    }
    return 0;
}
