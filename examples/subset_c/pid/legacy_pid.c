/* legacy_pid.c - the "old" controller this example replaces (#5630).
 *
 * Written in the style of a long-lived plant controller: integer
 * arithmetic, gains in thousandths, anti-windup by clamping the
 * integrator, derivative on the measurement. It is self-contained and
 * invented for this example; it is not taken from any real product.
 *
 * Units: setpoint and measurement in 0.01 degC, output in 0.01 % duty.
 */
#include "legacy_pid.h"

long legacy_pid_step(LEGACY_PID *p, long sp, long meas)
{
    long err, pterm, dterm, out;

    err = sp - meas;
    pterm = p->kp * err / 1000;

    p->integ += p->ki * err / 1000;
    if (p->integ > p->integ_max)
        p->integ = p->integ_max;
    if (p->integ < p->integ_min)
        p->integ = p->integ_min;

    dterm = p->kd * (meas - p->prev_meas) / 1000;
    p->prev_meas = meas;

    out = pterm + p->integ - dterm;
    if (out > p->out_max)
        out = p->out_max;
    if (out < p->out_min)
        out = p->out_min;
    return out;
}
