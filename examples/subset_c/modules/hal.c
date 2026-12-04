#include "hal.h"
static int64_t ticks = 1000;
int64_t hal_ticks(void) { return ticks++; }
void hal_log(int64_t dist, int64_t dt) { (void)dist; (void)dt; }
