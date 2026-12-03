/* ST7789 init sequences, by name, for every driver of the controller (a
 * board profile's [screen] init names one). Pure data.
 *
 * Format: {command, n, n parameter bytes} entries; n with ST7789_DELAY set
 * means no parameters and one more byte, a delay in ms after the command.
 * MADCTL (0x36), the inversion (INVON/INVOFF) and DISPON are not in the
 * tables: the driver sends them from the profile after the table.
 *
 * st7789-whisplay: the PiSugar Whisplay HAT's 240x280 panel (RAM 240x320),
 * from the vendor's whisplay.py (_init_display): SLPOUT and 120 ms, COLMOD
 * RGB565, porch, gate, VCOM, power and both gamma curves. */
#ifndef GOGO_ST7789_INIT_H
#define GOGO_ST7789_INIT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ST7789_DELAY 0x80u

static const uint8_t st7789_init_whisplay[] = {
    0x11, ST7789_DELAY, 120,                          /* SLPOUT, 120 ms */
    0x3A, 1, 0x05,                                    /* COLMOD: RGB565 */
    0xB2, 5, 0x0C, 0x0C, 0x00, 0x33, 0x33,            /* PORCTRL */
    0xB7, 1, 0x35,                                    /* GCTRL */
    0xBB, 1, 0x32,                                    /* VCOMS */
    0xC2, 1, 0x01,                                    /* VDVVRHEN */
    0xC3, 1, 0x15,                                    /* VRHS */
    0xC4, 1, 0x20,                                    /* VDVSET */
    0xC6, 1, 0x0F,                                    /* FRCTRL2 */
    0xD0, 2, 0xA4, 0xA1,                              /* PWCTRL1 */
    0xE0, 14, 0xD0, 0x08, 0x0E, 0x09, 0x09, 0x05, 0x31, 0x33,
              0x48, 0x17, 0x14, 0x15, 0x31, 0x34,     /* PVGAMCTRL */
    0xE1, 14, 0xD0, 0x08, 0x0E, 0x09, 0x09, 0x15, 0x31, 0x33,
              0x48, 0x17, 0x14, 0x15, 0x31, 0x34,     /* NVGAMCTRL */
};

typedef struct St7789Init {
    const char *name;
    const uint8_t *seq;
    size_t len;
} St7789Init;

static const St7789Init st7789_inits[] = {
    { "st7789-whisplay", st7789_init_whisplay, sizeof st7789_init_whisplay },
};

/* The init sequence named name, NULL if there is none. */
static inline const St7789Init *st7789_init_find(const char *name) {
    for (size_t i = 0; i < sizeof st7789_inits / sizeof st7789_inits[0]; i++)
        if (!strcmp(st7789_inits[i].name, name)) return &st7789_inits[i];
    return NULL;
}

#endif
