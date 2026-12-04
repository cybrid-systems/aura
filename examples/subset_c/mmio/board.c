/* The board side of the mmio example (#5770): keeps the rx handler the
   driver attached and calls it, as an interrupt handler would. */
#include "board.h"
#include <stddef.h>

static board_rx_fn rx_fn = NULL;
static int64_t rx_base = 0;

void board_attach_rx(int64_t base, board_rx_fn fn)
{
    rx_base = base;
    rx_fn = fn;
}

void board_fire(int64_t byte)
{
    if (rx_fn != NULL) {
        rx_fn(rx_base, byte);
    }
}
