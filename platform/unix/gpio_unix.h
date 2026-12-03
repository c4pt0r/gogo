/* unix gpio simulation: the GpioHal of the `gpio` port (runtime/gpio).
 * Used by platform_unix.c and main.c. */
#ifndef GOGO_GPIO_UNIX_H
#define GOGO_GPIO_UNIX_H

#include <stdint.h>
#include "gpio.h"

extern const PortDriver gpio_unix_driver;

#define GPIO_UNIX_NPINS 64

/* Pin `pin` is now at `level` (0 or 1): an event if it changed and an input
 * port on it listens for that edge. Called by the stdin reader (input_unix.c). */
void gpio_unix_set_level(int pin, int level);

/* Before any VM runs: the board line aliases the simulation resolves
 * (default: the host's, GPIO_ALIASES_HOST in gpio_boards.h; borrowed),
 * and the pins it refuses as reserved (bit p of mask[p / 32]; NULL: none,
 * the default; borrowed). */
void gpio_unix_set_aliases(const GpioAlias *aliases, uint32_t n);
void gpio_unix_set_reserved(const uint32_t *mask);
/* Before any VM runs: the pins are 0..n-1 (at most GPIO_UNIX_NPINS, the
 * default). */
void gpio_unix_set_npins(uint32_t n);

#endif
