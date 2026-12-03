# pid: replacing a legacy controller, checked against recorded behaviour (#5630)

The path this example walks:

1. `legacy_pid.c` is the "old" code: an integer PID with gains in
   thousandths, anti-windup by clamping the integrator, derivative on the
   measurement. It is invented for this example (no customer or proprietary
   code).
2. `record_golden.c` drives it in a closed loop with a toy plant and a
   fixed-seed stimulus (setpoint steps, a ramp, noise, both actuator limits,
   windup both ways, the contract's extreme inputs) and prints one
   `sp meas out` line per step. `golden.txt` is its output (1200 steps).
3. `pid.aura` rewrites the controller in the no-runtime subset and states
   its contract: units, input ranges, saturation, rounding (truncating
   `quotient`, like C's `/`), overflow (every intermediate is far below
   2^62; out-of-contract input traps). The declared error bound against the
   legacy output is 0.
4. `replay.c` feeds every recorded input to the generated `pid_step` and
   requires the recorded output exactly. The interpreter runs the same
   `pid.aura` on the same rows in the test.
5. `bench.c` runs both controllers on the same loop and prints ns/step;
   `size` compares the object files.

```sh
cc -std=c17 -O2 legacy_pid.c record_golden.c -o record && ./record | cmp - golden.txt
aura --emit-c --no-runtime pid.aura pid.c
cc -std=c17 -O2 pid.c replay.c -o replay && ./replay golden.txt     # replay ok 1200 steps
cc -std=c17 -O2 legacy_pid.c pid.c bench.c -o bench && ./bench
cc -std=c17 -O2 -c legacy_pid.c && cc -std=c17 -O2 -c pid.c && size legacy_pid.o pid.o
```

## Numbers

Measured in the `aura-ci` image (GCC 16.2, `-O2`, x86-64), 2000 x 1200
steps; the test prints fresh numbers to its log every run:

| | legacy_pid.c | pid.aura -> pid.c |
| --- | --- | --- |
| time per step | 9.7 ns | 13.4 ns |
| `.text` | 248 bytes | 1630 bytes |

The generated code is slower and larger, and the reasons are known: every
`+ - *` is overflow-checked against Aura's 62-bit Int, every input is
range-checked by the contract (`c-assert`), and the object also contains
`pid_init`, which validates the configuration the legacy code never checked.
Compile with the contract kept; removing checks to win the benchmark would
defeat the point of the rewrite.

## Tamper check

The test edits `pid.aura` twice, once dropping the output clamp and once
dropping the integrator clamp (anti-windup, which is also what keeps the
integrator from growing without bound); each time the replay must fail.

## Limits

No WCET analysis and no IEC 61508 or similar certification: a passing
replay shows equal behaviour on the recorded stimulus, nothing more.
Fixed-point types are a later direction; this example uses documented
integer scaling.
