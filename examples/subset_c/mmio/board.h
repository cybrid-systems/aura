/* The board side of the mmio example: plain C the driver calls (#5770). */
#ifndef BOARD_H
#define BOARD_H
#include <stdint.h>
typedef void (*board_rx_fn)(int64_t base, int64_t byte);
void board_attach_rx(int64_t base, board_rx_fn fn);
/* the "interrupt": hand one received byte to the attached handler */
void board_fire(int64_t byte);
#endif
