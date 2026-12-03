/* The ESP32 boards' gpio line aliases (gpio.h GpioAlias), one table per
 * board, shared by the firmware (gpio_esp.c through board.h's
 * BOARD_GPIO_ALIASES) and the simulators (gpio_unix.c: the host's default
 * table, and gogo-sim --board's), so a simulated run sees the board's own
 * lines. Each is an initializer list for a `const GpioAlias[]`.
 *
 * StickS3: KEY1 (G11) and KEY2 (G12), active low with the internal
 * pull-up. Cardputer ADV: the G0 button (active low, pull-up); no B. Neither
 * board has an LED the program may drive. The host (gogo-server without
 * --board, gogovm) uses the StickS3's table, so script lines on pins 11
 * and 12 and --key c=11 keep working. */
#ifndef GOGO_GPIO_BOARDS_H
#define GOGO_GPIO_BOARDS_H

#include "gpio.h"

#define GPIO_ALIASES_STICKS3 \
    { GPIO_BUTTON_A, 11, 0, GPIO_PULLUP, GPIO_RELEASE_DEFAULT }, \
    { GPIO_BUTTON_B, 12, 0, GPIO_PULLUP, GPIO_RELEASE_DEFAULT }

#define GPIO_ALIASES_CARDPUTER \
    { GPIO_BUTTON_A, 0, 0, GPIO_PULLUP, GPIO_RELEASE_DEFAULT }

#define GPIO_ALIASES_HOST GPIO_ALIASES_STICKS3

#endif
