/* The ST7789 LCD of a Linux board, over spidev and three held gpio lines
 * (DC, RST, backlight), from the profile's [screen]: the `screen` port's
 * grid (runtime/screen, a ScreenHw) while the port is open, and the text
 * console (runtime/console) whenever it is closed, both drawn on the panel
 * by a render thread, as the ESP32 boards draw theirs.
 *
 *  - Start: /dev/spidevB.D in mode 0 at the profile's clock (the
 *    controller rounds it down), the lines held for the server's life,
 *    the panel reset (RST high, low 100 ms, high, 120 ms), the named init
 *    table (runtime/screen/st7789_init.h), MADCTL and the inversion from
 *    the profile, DISPON, the visible area cleared; the backlight goes on
 *    with the first frame.
 *  - Console: lcd_linux_write appends to the console grid under a mutex
 *    (microseconds) and signals the render thread; it never waits for
 *    SPI. The render thread takes the dirty rows and a snapshot of the
 *    grid under the mutex, renders (6x12 cells, RGB565, big-endian) and
 *    sends each row band outside it, one CASET/RASET window and a RAMWR
 *    split into spidev messages of at most bufsiz bytes, and starts at
 *    most one frame per frame_ms.
 *  - Screen port: open blacks the panel and hands it to the grid; present
 *    copies the rows a frame changed into a shared snapshot under the
 *    mutex (microseconds a row) and signals the render thread, which draws
 *    them with screen_render_row inside the profile's margins; close
 *    hands the panel back and the console is redrawn whole. Done still
 *    means "applied to the grid", not "on the glass".
 *  - Stop: the render thread ends, the panel sleeps (SLPIN), and the
 *    backlight line becomes an input pulled to its off level, so a
 *    stopped server leaves the panel dark (the RP1's default pull-down
 *    would light an active-low backlight).
 *
 * One LCD per process. */
#ifndef GOGO_ST7789_LINUX_H
#define GOGO_ST7789_LINUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpio_linux.h"

/* Frame statistics (GOGO_LCD_STATS=1 prints them at stop). */
typedef struct LcdStats {
    uint64_t frames, rows, bytes;
    uint64_t busy_ns;          /* rendering and sending */
    uint64_t full_frames, full_ns;  /* frames that drew every row, and their time */
    uint64_t one_frames, one_ns;    /* frames that drew one row, and their time */
    uint64_t init_ns;          /* reset excluded: the init table and DISPON */
    uint64_t clear_ns;         /* one full-panel clear (width x height x 2 bytes) */
    uint32_t hz_asked, hz_set; /* the clock asked for and the one spidev reports */
    uint32_t bufsiz;           /* bytes per spidev message */
} LcdStats;

/* 0, or -1 with a message in err. */
int lcd_linux_start(GpioLinux *g, const LinuxIo *io, const BoardScreen *s, char *err, size_t errn);
/* Console text (color: CON_WHITE, or CON_RED for standard error). */
void lcd_linux_write(const char *s, size_t n, uint8_t color);
/* Ends the render thread, sleeps the panel, turns the backlight off. */
void lcd_linux_stop(void);
/* After a crash: the backlight line pulled to off (one ioctl; async-
 * signal-safe). */
void lcd_linux_emergency(void);
/* The `screen` port on the LCD (after lcd_linux_start). */
extern const PortDriver lcd_linux_screen_driver;
bool lcd_linux_started(void);
void lcd_linux_stats(LcdStats *out);

#endif
