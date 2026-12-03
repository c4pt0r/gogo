/* gogo-server's board profiles (design 2026-12-02-rpi-board-design.md
 * section 5): the built-in profiles (the .toml files of boards/) as C tables, which Go
 * generates (boards_gen.c, 'go generate ./boards'), already resolved: the
 * base applied and the requirement set derived. Plain data, built on
 * every OS (gogo-server --board P --simulate runs anywhere). */
#ifndef GOGO_BOARD_PROFILE_H
#define GOGO_BOARD_PROFILE_H

#include <stdbool.h>
#include <stdint.h>
#include "gpio.h"

/* A header gpiochip a model may have: its label and line count. */
typedef struct BoardChip {
    const char *label;
    uint32_t lines;
} BoardChip;

/* A profile's [screen]. */
typedef struct BoardScreen {
    const char *driver;           /* "st7789" */
    uint8_t spi_bus, spi_device;  /* /dev/spidevB.D */
    uint32_t hz;                  /* asked for; the controller rounds down */
    uint8_t dc, reset, backlight; /* header lines the screen holds */
    bool backlight_active_low;
    uint16_t width, height, offset_x, offset_y;
    uint8_t madctl;
    bool invert;
    const char *init;             /* a named init table compiled into the driver */
    uint8_t cols, rows;           /* the grid, 6x12 cells */
    uint16_t margin_x, margin_y;
    uint16_t frame_ms;            /* at most one frame started per frame_ms */
} BoardScreen;

typedef struct BoardProfile {
    const char *name, *describe;
    const BoardChip *chips;       /* the header chip per model */
    uint32_t nchips;
    uint32_t lines;               /* the gpio port's pins: 0..lines-1 */
    uint32_t reserved[2];         /* bit p of reserved[p / 32]: line p is the board's */
    const GpioAlias *aliases;     /* gpio line aliases */
    uint32_t naliases;
    const BoardScreen *screen;    /* NULL: none */
    const char *const *provides;  /* the derived requirement names, NULL-terminated */
    const uint8_t *i2c_buses;     /* the buses a program may open */
    uint32_t ni2c_buses;
    const uint16_t *i2c_reserved; /* bus << 10 | address: refused per transaction */
    uint32_t ni2c_reserved;
    const uint8_t *spi_devices;   /* bus << 4 | device: what a program may open */
    uint32_t nspi_devices;
    /* A profile's [vm] defaults are not here: the gogo CLI passes them to
     * gogo-server as flags, as it does gogo.toml's [vm]. */
} BoardProfile;

extern const BoardProfile board_profiles[];
extern const uint32_t board_profile_count;

/* The built-in profile name, NULL if there is none. */
const BoardProfile *board_profile_find(const char *name);

#endif
