/* legacy_pid.h - interface of the legacy controller (#5630). */
#ifndef LEGACY_PID_H
#define LEGACY_PID_H

typedef struct {
    long kp, ki, kd;            /* gains, in thousandths */
    long integ;                 /* integrator state */
    long prev_meas;             /* last measurement, for the D term */
    long out_min, out_max;      /* actuator limits */
    long integ_min, integ_max;  /* anti-windup limits */
} LEGACY_PID;

long legacy_pid_step(LEGACY_PID *p, long sp, long meas);

#endif
