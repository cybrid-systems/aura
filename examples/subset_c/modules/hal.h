/* The board side of the example: plain C the subset file calls (#5770). */
#ifndef HAL_H
#define HAL_H
#include <stdint.h>
int64_t hal_ticks(void);
void hal_log(int64_t dist, int64_t dt);
#endif
