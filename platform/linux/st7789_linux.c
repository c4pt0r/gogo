/* The Linux board's ST7789 LCD (st7789_linux.h). */
#define _GNU_SOURCE
#include "st7789_linux.h"
#include "console.h"
#include "font.h"
#include "screen_port.h"
#include "st7789_init.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The font blob, embedded in the server (font_blob.S). */
extern const uint8_t gogo_font_blob[];
extern const uint8_t gogo_font_blob_end[];

#define BAND_H CONSOLE_CELL_H

static struct {
    GpioLinux *g;
    const LinuxIo *io;
    const BoardScreen *s;
    int spi, dc, rst, bl;
    uint32_t bufsiz;
    Font font;
    const Font *fontp;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started, stopping, kicked, lit;
    Console con;      /* guarded by mu */
    Console snap;     /* render thread only */
    uint16_t px[CONSOLE_PX_W * BAND_H];
    LcdStats stats;   /* guarded by mu */
    /* The screen port's grid as the render thread sees it; guarded by mu. */
    uint32_t scr_cells[SCREEN_MAX_ROWS * CONSOLE_COLS];
    ScreenGrid scr;   /* cols, rows, cursor of the open grid (cell unused) */
    uint32_t scr_dirty;
    bool scr_on, scr_clear;
} lcd = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .spi = -1, .dc = -1, .rst = -1, .bl = -1 };

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static void sleep_ms(uint32_t ms) {
    struct timespec ts = { .tv_sec = ms / 1000u, .tv_nsec = (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

/* ---- the wire ---- */

static int spi_send(const uint8_t *p, size_t n) {
    while (n > 0) {
        size_t k = n < lcd.bufsiz ? n : lcd.bufsiz;
        if (lcd.io->write(lcd.spi, p, k) != (ssize_t)k) return -1;
        p += k;
        n -= k;
    }
    return 0;
}

static int cmd(uint8_t c, const uint8_t *params, size_t n) {
    if (gpio_linux_set(lcd.g, lcd.dc, 0) < 0 || spi_send(&c, 1) < 0) return -1;
    if (!n) return 0;
    if (gpio_linux_set(lcd.g, lcd.dc, 1) < 0) return -1;
    return spi_send(params, n);
}

/* The window x0..x1, y0..y1 of the visible area (the panel offsets added),
 * then RAMWR: data follows. */
static int window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    x0 = (uint16_t)(x0 + lcd.s->offset_x); x1 = (uint16_t)(x1 + lcd.s->offset_x);
    y0 = (uint16_t)(y0 + lcd.s->offset_y); y1 = (uint16_t)(y1 + lcd.s->offset_y);
    uint8_t ca[4] = { (uint8_t)(x0 >> 8), (uint8_t)x0, (uint8_t)(x1 >> 8), (uint8_t)x1 };
    uint8_t ra[4] = { (uint8_t)(y0 >> 8), (uint8_t)y0, (uint8_t)(y1 >> 8), (uint8_t)y1 };
    if (cmd(0x2A, ca, 4) < 0 || cmd(0x2B, ra, 4) < 0 || cmd(0x2C, NULL, 0) < 0) return -1;
    return gpio_linux_set(lcd.g, lcd.dc, 1);
}

/* Blacks the whole visible area. */
static int clear_panel(void) {
    if (window(0, 0, (uint16_t)(lcd.s->width - 1), (uint16_t)(lcd.s->height - 1)) < 0) return -1;
    static const uint8_t zero[4096];
    size_t left = (size_t)lcd.s->width * lcd.s->height * 2u;
    while (left > 0) {
        size_t k = left < sizeof zero ? left : sizeof zero;
        if (spi_send(zero, k) < 0) return -1;
        left -= k;
    }
    return 0;
}

static int run_init(const St7789Init *t) {
    for (size_t i = 0; i < t->len;) {
        uint8_t c = t->seq[i], n = t->seq[i + 1];
        if (n & ST7789_DELAY) {
            if (cmd(c, NULL, 0) < 0) return -1;
            sleep_ms(t->seq[i + 2]);
            i += 3;
        } else {
            if (cmd(c, &t->seq[i + 2], n) < 0) return -1;
            i += 2u + n;
        }
    }
    uint8_t madctl = lcd.s->madctl;
    if (cmd(0x36, &madctl, 1) < 0 || cmd(lcd.s->invert ? 0x21 : 0x20, NULL, 0) < 0) return -1;
    return cmd(0x29, NULL, 0);   /* DISPON */
}

/* ---- the render thread ---- */

/* Byte-swaps a rendered band: the panel takes the high byte first. */
static void to_wire(void) {
    for (size_t i = 0; i < sizeof lcd.px / sizeof lcd.px[0]; i++)
        lcd.px[i] = (uint16_t)((lcd.px[i] << 8) | (lcd.px[i] >> 8));
}

/* Sends the band in px at grid row r (inside the margins). */
static int send_band(int r) {
    uint16_t x0 = lcd.s->margin_x, y0 = (uint16_t)(lcd.s->margin_y + r * CONSOLE_CELL_H);
    if (window(x0, y0, (uint16_t)(x0 + CONSOLE_PX_W - 1), (uint16_t)(y0 + BAND_H - 1)) < 0) return -1;
    return spi_send((const uint8_t *)lcd.px, sizeof lcd.px);
}

/* Draws the screen grid's dirty rows (one row copied out under the mutex
 * at a time); a count of the rows sent. */
static int draw_screen(uint32_t dirty, bool clear) {
    static uint32_t row[CONSOLE_COLS];
    int sent = 0;
    if (clear) clear_panel();
    for (int r = 0; r < (int)SCREEN_MAX_ROWS; r++) {
        if (!(dirty & (1u << r))) continue;
        pthread_mutex_lock(&lcd.mu);
        if (!lcd.scr_on || r >= lcd.scr.rows) {
            pthread_mutex_unlock(&lcd.mu);
            break;
        }
        ScreenGrid one = lcd.scr;
        memcpy(row, &lcd.scr_cells[r * CONSOLE_COLS], (size_t)one.cols * sizeof row[0]);
        pthread_mutex_unlock(&lcd.mu);
        one.cell = row;
        one.rows = 1;
        one.ky = one.ky == r ? 0 : 255;   /* the cursor, if it is on this row */
        int w = one.cols * CONSOLE_CELL_W;
        screen_render_row(&one, lcd.fontp, 0, lcd.px);
        /* rendered with stride w; spread to the band's rows (w <= 240) */
        for (int y = BAND_H - 1; y >= 0; y--) {
            memmove(lcd.px + y * CONSOLE_PX_W, lcd.px + y * w, (size_t)w * sizeof(uint16_t));
            memset(lcd.px + y * CONSOLE_PX_W + w, 0, (size_t)(CONSOLE_PX_W - w) * sizeof(uint16_t));
        }
        to_wire();
        if (send_band(r) == 0) sent++;
    }
    return sent;
}

/* Renders console row r of the snapshot and sends it. */
static int send_console_row(int r) {
    console_render_row(&lcd.snap, lcd.fontp, r, lcd.px);
    to_wire();
    return send_band(r);
}

/* Work for the render thread (under mu). */
static bool work(void) {
    return lcd.scr_on ? lcd.scr_dirty || lcd.scr_clear : lcd.con.dirty != 0;
}

static void *render_main(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "gogo-lcd");
    uint64_t last = 0, period = (uint64_t)lcd.s->frame_ms * 1000000u;
    int rows = lcd.s->rows < CONSOLE_ROWS ? lcd.s->rows : CONSOLE_ROWS;
    pthread_mutex_lock(&lcd.mu);
    for (;;) {
        while (!lcd.stopping && !work()) pthread_cond_wait(&lcd.cv, &lcd.mu);
        if (lcd.stopping) break;
        pthread_mutex_unlock(&lcd.mu);
        uint64_t t = now_ns();
        if (last && t - last < period) {
            uint64_t d = period - (t - last);
            struct timespec ts = { .tv_sec = (time_t)(d / 1000000000u), .tv_nsec = (long)(d % 1000000000u) };
            while (nanosleep(&ts, &ts) && errno == EINTR) {}
        }
        last = now_ns();
        pthread_mutex_lock(&lcd.mu);
        lcd.kicked = false;
        bool screen = lcd.scr_on, clear = false;
        uint32_t dirty;
        int nrows = rows;
        if (screen) {
            dirty = lcd.scr_dirty;
            clear = lcd.scr_clear;
            nrows = lcd.scr.rows;
            lcd.scr_dirty = 0;
            lcd.scr_clear = false;
        } else {
            dirty = console_take_dirty(&lcd.con);
            if (dirty) memcpy(&lcd.snap, &lcd.con, sizeof lcd.snap);
        }
        pthread_mutex_unlock(&lcd.mu);
        uint64_t t0 = now_ns();
        uint64_t sent = 0, drawn = 0;
        if (screen) {
            drawn = (uint64_t)draw_screen(dirty, clear);
            sent = drawn * sizeof lcd.px;
        } else {
            for (int r = 0; r < rows; r++) {
                if (!(dirty & (1u << r))) continue;
                if (send_console_row(r) == 0) { sent += sizeof lcd.px; drawn++; }
            }
        }
        dirty = dirty || clear;
        if (!lcd.lit && dirty) {
            gpio_linux_set(lcd.g, lcd.bl, lcd.s->backlight_active_low ? 0 : 1);
            lcd.lit = true;
        }
        uint64_t spent = now_ns() - t0;
        pthread_mutex_lock(&lcd.mu);
        if (dirty) lcd.stats.frames++;
        lcd.stats.rows += drawn;
        lcd.stats.bytes += sent;
        lcd.stats.busy_ns += spent;
        if (!clear && drawn == (uint64_t)nrows) { lcd.stats.full_frames++; lcd.stats.full_ns += spent; }
        if (!clear && drawn == 1) { lcd.stats.one_frames++; lcd.stats.one_ns += spent; }
    }
    pthread_mutex_unlock(&lcd.mu);
    return NULL;
}

/* ---- start, console, stop ---- */

static uint32_t read_bufsiz(const LinuxIo *io) {
    int fd = io->open("/sys/module/spidev/parameters/bufsiz", O_RDONLY);
    if (fd < 0) return 4096;
    char b[16] = "";
    ssize_t n = io->read(fd, b, sizeof b - 1);
    io->close(fd);
    long v = n > 0 ? strtol(b, NULL, 10) : 0;
    return v >= 64 && v <= 65536 ? (uint32_t)v : 4096;
}

static void release_lines(void) {
    if (lcd.bl >= 0) gpio_linux_release_pulled(lcd.g, lcd.bl, lcd.s->backlight_active_low);
    if (lcd.dc >= 0) lcd.io->close(lcd.dc);
    if (lcd.rst >= 0) lcd.io->close(lcd.rst);
    if (lcd.spi >= 0) lcd.io->close(lcd.spi);
    lcd.bl = lcd.dc = lcd.rst = lcd.spi = -1;
}

int lcd_linux_start(GpioLinux *g, const LinuxIo *io, const BoardScreen *s, char *err, size_t errn) {
    lcd.g = g;
    lcd.io = io;
    lcd.s = s;
    const St7789Init *init = st7789_init_find(s->init);
    if (strcmp(s->driver, "st7789") || !init) {
        snprintf(err, errn, "screen: no %s driver with init table %s", s->driver, s->init);
        return -1;
    }
    char path[32];
    snprintf(path, sizeof path, "/dev/spidev%u.%u", (unsigned)s->spi_bus, (unsigned)s->spi_device);
    lcd.spi = io->open(path, O_RDWR);
    if (lcd.spi < 0) {
        int e = errno;
        if (e == ENOENT) snprintf(err, errn, "screen: no %s (enable SPI: dtparam=spi=on in /boot/firmware/config.txt, then reboot)", path);
        else if (e == EACCES) snprintf(err, errn, "screen: %s: permission denied (add the user to group spi, then log in again)", path);
        else snprintf(err, errn, "screen: %s: %s", path, strerror(e));
        return -1;
    }
    uint8_t mode = SPI_MODE_0, bits = 8;
    uint32_t hz = s->hz, got = 0;
    if (io->ioctl(lcd.spi, SPI_IOC_WR_MODE, &mode) < 0 || io->ioctl(lcd.spi, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        io->ioctl(lcd.spi, SPI_IOC_WR_MAX_SPEED_HZ, &hz) < 0 || io->ioctl(lcd.spi, SPI_IOC_RD_MAX_SPEED_HZ, &got) < 0) {
        snprintf(err, errn, "screen: %s: cannot set mode 0 at %u Hz: %s", path, (unsigned)hz, strerror(errno));
        release_lines();
        return -1;
    }
    lcd.bufsiz = read_bufsiz(io);
    lcd.stats.hz_asked = s->hz;
    lcd.stats.hz_set = got;
    lcd.stats.bufsiz = lcd.bufsiz;
    /* The backlight off until the first frame; DC data; RST released. */
    lcd.bl = gpio_linux_hold_output(g, s->backlight, s->backlight_active_low ? 1 : 0, "gogo-screen");
    lcd.dc = gpio_linux_hold_output(g, s->dc, 1, "gogo-screen");
    lcd.rst = gpio_linux_hold_output(g, s->reset, 1, "gogo-screen");
    if (lcd.bl < 0 || lcd.dc < 0 || lcd.rst < 0) {
        snprintf(err, errn, "screen: lines %u (backlight), %u (DC), %u (reset) are not free (see above)",
                 (unsigned)s->backlight, (unsigned)s->dc, (unsigned)s->reset);
        release_lines();
        return -1;
    }
    sleep_ms(100);
    gpio_linux_set(g, lcd.rst, 0);
    sleep_ms(100);
    gpio_linux_set(g, lcd.rst, 1);
    sleep_ms(120);
    uint64_t t0 = now_ns();
    int ok = run_init(init);
    uint64_t t1 = now_ns();
    if (ok == 0) ok = clear_panel();
    if (ok < 0) {
        snprintf(err, errn, "screen: %s: write failed: %s", path, strerror(errno));
        release_lines();
        return -1;
    }
    lcd.stats.init_ns = t1 - t0;
    lcd.stats.clear_ns = now_ns() - t1;
    lcd.fontp = font_init(&lcd.font, gogo_font_blob, (size_t)(gogo_font_blob_end - gogo_font_blob)) ? &lcd.font : NULL;
    console_init(&lcd.con);
    lcd.stopping = false;
    if (pthread_create(&lcd.thread, NULL, render_main, NULL)) {
        snprintf(err, errn, "screen: no render thread");
        release_lines();
        return -1;
    }
    lcd.started = true;
    return 0;
}

bool lcd_linux_started(void) { return lcd.started; }

#define WRITE_CHUNK 256   /* bytes appended per mutex hold */

void lcd_linux_write(const char *s, size_t n, uint8_t color) {
    if (!lcd.started) return;
    bool kick = false;
    while (n > 0) {
        size_t k = n < WRITE_CHUNK ? n : WRITE_CHUNK;
        pthread_mutex_lock(&lcd.mu);
        console_write(&lcd.con, s, k, color);
        if (!lcd.kicked) lcd.kicked = kick = true;
        pthread_mutex_unlock(&lcd.mu);
        s += k;
        n -= k;
    }
    if (kick) pthread_cond_signal(&lcd.cv);
}

void lcd_linux_stats(LcdStats *out) {
    pthread_mutex_lock(&lcd.mu);
    *out = lcd.stats;
    pthread_mutex_unlock(&lcd.mu);
}

void lcd_linux_emergency(void) {
    if (lcd.bl < 0 || !lcd.s) return;
    struct gpio_v2_line_config c;
    memset(&c, 0, sizeof c);
    c.flags = GPIO_V2_LINE_FLAG_INPUT |
              (lcd.s->backlight_active_low ? GPIO_V2_LINE_FLAG_BIAS_PULL_UP : GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN);
    lcd.io->ioctl(lcd.bl, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c);
}

void lcd_linux_stop(void) {
    if (!lcd.started) return;
    pthread_mutex_lock(&lcd.mu);
    lcd.stopping = true;
    pthread_cond_signal(&lcd.cv);
    pthread_mutex_unlock(&lcd.mu);
    pthread_join(lcd.thread, NULL);
    lcd.started = false;
    cmd(0x28, NULL, 0);   /* DISPOFF */
    cmd(0x10, NULL, 0);   /* SLPIN */
    sleep_ms(5);
    const char *st = getenv("GOGO_LCD_STATS");
    if (st && *st == '1') {
        char line[400];
        const LcdStats *t = &lcd.stats;
        size_t clear_bytes = (size_t)lcd.s->width * lcd.s->height * 2u;
        snprintf(line, sizeof line,
                 "lcd: %llu frames, %llu rows, %llu bytes, %.1f ms busy; full frames %llu, %.2f ms each; "
                 "one-row frames %llu, %.2f ms each; init %.1f ms; clear %.2f ms (%.1f Mbit/s); clock asked %u, set %u; bufsiz %u",
                 (unsigned long long)t->frames, (unsigned long long)t->rows, (unsigned long long)t->bytes, t->busy_ns / 1e6,
                 (unsigned long long)t->full_frames, t->full_frames ? t->full_ns / 1e6 / (double)t->full_frames : 0.0,
                 (unsigned long long)t->one_frames, t->one_frames ? t->one_ns / 1e6 / (double)t->one_frames : 0.0,
                 t->init_ns / 1e6, t->clear_ns / 1e6, t->clear_ns ? clear_bytes * 8.0 * 1000.0 / (double)t->clear_ns : 0.0,
                 (unsigned)t->hz_asked, (unsigned)t->hz_set, (unsigned)t->bufsiz);
        lcd.io->log(line);
    }
    release_lines();
}

/* ---- the screen port (ScreenHw) ---- */

static int scr_open(uint8_t cols, uint8_t rows) {
    if (!lcd.started) return -1;
    pthread_mutex_lock(&lcd.mu);
    if (lcd.scr_on) {   /* another Vm has it */
        pthread_mutex_unlock(&lcd.mu);
        return -1;
    }
    memset(&lcd.scr, 0, sizeof lcd.scr);
    lcd.scr.cols = cols;
    lcd.scr.rows = rows;
    lcd.scr_dirty = 0;
    lcd.scr_clear = true;
    lcd.scr_on = true;
    lcd.kicked = true;
    pthread_mutex_unlock(&lcd.mu);
    pthread_cond_signal(&lcd.cv);
    return 0;
}

static void scr_present(const ScreenGrid *g, uint32_t dirty) {
    bool kick = false;
    for (int r = 0; r < g->rows; r++) {
        if (!(dirty & (1u << r))) continue;
        pthread_mutex_lock(&lcd.mu);   /* one row per hold: microseconds */
        memcpy(&lcd.scr_cells[r * CONSOLE_COLS], &g->cell[r * g->cols], (size_t)g->cols * sizeof(uint32_t));
        lcd.scr_dirty |= 1u << r;
        pthread_mutex_unlock(&lcd.mu);
    }
    pthread_mutex_lock(&lcd.mu);
    lcd.scr.kx = g->kx;
    lcd.scr.ky = g->ky;
    lcd.scr.cursor_on = g->cursor_on;
    if (!lcd.kicked) lcd.kicked = kick = true;
    pthread_mutex_unlock(&lcd.mu);
    if (kick) pthread_cond_signal(&lcd.cv);
}

static void scr_close(void) {
    pthread_mutex_lock(&lcd.mu);
    lcd.scr_on = false;
    lcd.scr_dirty = 0;
    lcd.con.dirty = CONSOLE_ROWS == 32 ? 0xFFFFFFFFu : (1u << CONSOLE_ROWS) - 1u;   /* the console comes back whole */
    lcd.kicked = true;
    pthread_mutex_unlock(&lcd.mu);
    pthread_cond_signal(&lcd.cv);
}

static ScreenHw lcd_hw = { 40, 22, 40, 22, SCREEN_A_ALL, scr_open, scr_present, scr_close };

static int lcd_screen_open(struct Vm *vm, Port *p, uint16_t index, const int32_t *cfg, uint32_t n) {
    (void)index;
    if (!lcd.started) return -1;
    /* The profile's grid, at most the console font's 40 columns (240 px). */
    lcd_hw.def_cols = lcd_hw.max_cols = lcd.s->cols < CONSOLE_COLS ? lcd.s->cols : CONSOLE_COLS;
    lcd_hw.def_rows = lcd_hw.max_rows = lcd.s->rows < SCREEN_MAX_ROWS ? lcd.s->rows : SCREEN_MAX_ROWS;
    return screen_port_open(vm, p, cfg, n, &lcd_hw);
}

const PortDriver lcd_linux_screen_driver = SCREEN_PORT_DRIVER(lcd_screen_open);
