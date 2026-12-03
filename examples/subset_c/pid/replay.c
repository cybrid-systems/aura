/* replay.c - differential check of the generated C against golden.txt (#5630).
 *
 *   aura --emit-c --no-runtime pid.aura pid.c
 *   cc -std=c17 -O2 pid.c replay.c -o replay && ./replay golden.txt
 *
 * Feeds every recorded (sp, meas) pair to pid_step and requires the recorded
 * output exactly (the contract in pid.aura declares an error bound of 0).
 * Exit 0 and "replay ok N steps" on success; exit 1 and the first mismatches
 * otherwise. */
#include <stdio.h>

#include "pid.h"

int main(int argc, char **argv)
{
    FILE *f;
    char line[256];
    long kp, ki, kd, omin, omax, imin, imax;
    int steps;
    long sp, meas, want;
    long n = 0, bad = 0;
    Pid p;
    int first = 1;

    if (argc != 2) {
        fprintf(stderr, "usage: replay golden.txt\n");
        return 2;
    }
    f = fopen(argv[1], "r");
    if (f == NULL) {
        perror(argv[1]);
        return 2;
    }
    if (fgets(line, sizeof line, f) == NULL ||
        sscanf(line, "# kp=%ld ki=%ld kd=%ld out=[%ld,%ld] integ=[%ld,%ld] steps=%d", &kp, &ki,
               &kd, &omin, &omax, &imin, &imax, &steps) != 8) {
        fprintf(stderr, "replay: bad golden header\n");
        fclose(f);
        return 2;
    }
    while (fscanf(f, "%ld %ld %ld", &sp, &meas, &want) == 3) {
        long got;
        if (first) {
            pid_init(&p, kp, ki, kd, meas, omin, omax, imin, imax);
            first = 0;
        }
        got = (long)pid_step(&p, sp, meas);
        if (got != want) {
            if (bad < 5)
                printf("step %ld: sp=%ld meas=%ld legacy=%ld aura=%ld\n", n, sp, meas, want, got);
            ++bad;
        }
        ++n;
    }
    fclose(f);
    if (n != steps) {
        printf("replay: read %ld steps, header says %d\n", n, steps);
        return 1;
    }
    if (bad != 0) {
        printf("replay FAILED: %ld of %ld steps differ\n", bad, n);
        return 1;
    }
    printf("replay ok %ld steps\n", n);
    return 0;
}
