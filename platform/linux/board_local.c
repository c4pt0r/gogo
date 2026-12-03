/* gogo-server --board PROFILE on a Linux board (board_local.h). */
#define _GNU_SOURCE
#include "board_local.h"
#include "gpio_linux.h"
#include "st7789_linux.h"
#include "linux_io.h"
#include "server_local.h"
#include "console.h"
#include "input_int.h"
#include "actor.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static GpioLinux gpio;
static const PortDriver *drivers[3];
static ServerLocalPorts ports;
static InputState input_state;
static bool started;

/* A crash (SIGSEGV, SIGBUS, SIGILL, SIGFPE, an abort) would leave the
 * LED and the backlight as they were, lit: put the lines in their safe
 * state with plain ioctls (async-signal-safe) and die by the signal. */
static const int fatal_signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
static void on_fatal(int sig) {
    gpio_linux_emergency(&gpio);
    lcd_linux_emergency();
    signal(sig, SIG_DFL);
    raise(sig);
}

static bool attach(Vm *vm, void (*wake)(void *), void *ctx) {
    gpio.wake = wake;
    gpio.wake_ctx = ctx;
    /* The input source has no port here, but is kept so the board takes
     * the same event-source slots as under --simulate. */
    input_install(vm, &input_state);
    return !input_failed(vm);
}
static void detach(Vm *vm) {
    input_uninstall(vm);
    vm->input = NULL;
    gpio.wake = NULL;
    gpio.wake_ctx = NULL;
}
static bool idle(void) { return false; }
static int poll_fd(void) { return gpio_linux_epoll_fd(&gpio); }
static void readable(void) { gpio_linux_service(&gpio, 0); }
static void pump(uint64_t now_ms) { gpio_linux_pump(&gpio, now_ms); }

/* /proc/device-tree/model, without its NUL. */
static void model(char *out, size_t n) {
    snprintf(out, n, "an unknown model");
    int fd = linux_io_real.open("/proc/device-tree/model", O_RDONLY);
    if (fd < 0) return;
    ssize_t k = linux_io_real.read(fd, out, n - 1);
    linux_io_real.close(fd);
    if (k <= 0) { snprintf(out, n, "an unknown model"); return; }
    out[k] = 0;
}

const ServerLocalPorts *board_linux_start(const BoardProfile *p, char *err, size_t errn) {
    if (gpio_linux_open(&gpio, &linux_io_real, p, err, errn) < 0) return NULL;
    size_t n = 0;
    drivers[n++] = gpio_linux_driver(&gpio);
    char screen[96] = "no screen";
    if (p->screen) {
        if (lcd_linux_start(&gpio, &linux_io_real, p->screen, err, errn) < 0) {
            gpio_linux_close(&gpio);
            return NULL;
        }
        drivers[n++] = &lcd_linux_screen_driver;
        LcdStats st;
        lcd_linux_stats(&st);
        snprintf(screen, sizeof screen, "screen and %ux%u console on spidev%u.%u at %u Hz", (unsigned)p->screen->cols,
                 (unsigned)(p->screen->rows < CONSOLE_ROWS ? p->screen->rows : CONSOLE_ROWS),
                 (unsigned)p->screen->spi_bus, (unsigned)p->screen->spi_device, (unsigned)st.hz_set);
    }
    drivers[n] = NULL;
    char m[96];
    model(m, sizeof m);
    char line[512];
    snprintf(line, sizeof line, "gogo-server: board %.40s on %.95s; header %.20s (%.31s, %u lines); %.95s", p->name, m,
             gpio.chip_path + 5, gpio.label, (unsigned)gpio.chip_lines, screen);
    linux_io_real.log(line);
    ports = (ServerLocalPorts){
        .ports = drivers, .attach = attach, .detach = detach, .idle = idle, .poll_fd = poll_fd,
        .readable = readable, .config_get = server_local_ports.config_get, .pump = pump, .flash_only = true,
    };
    started = true;
    struct sigaction fatal;
    memset(&fatal, 0, sizeof fatal);
    fatal.sa_handler = on_fatal;
    sigemptyset(&fatal.sa_mask);
    fatal.sa_flags = SA_RESETHAND;
    for (size_t i = 0; i < sizeof fatal_signals / sizeof fatal_signals[0]; i++) sigaction(fatal_signals[i], &fatal, NULL);
    return &ports;
}

void board_linux_output(int stream, const char *data, size_t n) {
    if (started) lcd_linux_write(data, n, stream == 2 ? CON_RED : CON_WHITE);
}

void board_linux_stop(void) {
    if (!started) return;
    started = false;
    lcd_linux_stop();
    gpio_linux_close(&gpio);
}
