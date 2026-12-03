/* gogo-server's local mode: the board ports of gogovm's unix board that a
 * computer can emulate (server_local.h), and the platform functions they
 * call (platform_unix.h), bound to the one local domain: its thread writes
 * the output and reads standard input, and a notification wakes it. */
#define _POSIX_C_SOURCE 200809L
#include "server_local.h"
#include "platform_unix.h"
#include "gpio_unix.h"
#include "input_unix.h"
#include "input_int.h"
#include "screen_unix.h"
#include "board_profile.h"
#include "actor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <poll.h>

/* ---- the platform functions of the unix ports ---- */

/* The ports' diagnostics ("gpio: pin 3 = 1", "spk: 512 bytes"): after the
 * program's own output, on standard error, as gogovm writes them. */
void platform_write_err(const char *s, size_t n) {
    fflush(stdout);
    fwrite(s, 1, n, stderr);
}

/* CLOCK_MONOTONIC milliseconds, the VM's own base (the worker's h_now):
 * the simulated ports stamp events with it (gpio_unix.c's key edges), and
 * gpio_event turns a stamp into VM time by subtracting the VM's t0, so it
 * must not count from anything else. */
uint64_t platform_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The domain's wake, set while it is attached. Only the domain's thread
 * attaches and detaches; input arrives on it too (input_unix.c). */
static void (*wake_fn)(void *);
static void *wake_ctx;
void platform_notify(void) {
    if (wake_fn) wake_fn(wake_ctx);
}

/* ---- the ports ---- */

static const PortDriver local_kbd = INPUT_KBD_DRIVER(&input_unix_kbd);
static const PortDriver local_power = INPUT_POWER_DRIVER(&input_unix_power);
static const PortDriver local_imu = INPUT_IMU_DRIVER(&input_unix_imu);
static const PortDriver local_ir_tx = INPUT_IR_TX_DRIVER(&input_unix_ir_tx);
static const PortDriver local_ir_rx = INPUT_IR_RX_DRIVER(&input_unix_ir_rx);
static const PortDriver local_mic = INPUT_MIC_DRIVER(&input_unix_mic);
static const PortDriver local_speaker = INPUT_SPEAKER_DRIVER(&input_unix_spk);
static const PortDriver *const local_drivers[] = {
    &gpio_unix_driver, &local_kbd, &local_power, &local_imu, &local_ir_tx, &local_ir_rx,
    &local_mic, &local_speaker, &screen_unix_driver, NULL,
};

static InputState input_state;

static bool attach(Vm *vm, void (*wake)(void *), void *ctx) {
    wake_fn = wake; wake_ctx = ctx;
    input_unix_on_fatal(screen_unix_restore);
    input_install(vm, &input_state);
    return !input_failed(vm);
}
static void detach(Vm *vm) {
    input_uninstall(vm);
    vm->input = NULL;
    screen_unix_restore();
    wake_fn = NULL; wake_ctx = NULL;
}
static bool idle(void) { return input_unix_wait(0) != 0; }
static int poll_fd(void) { return input_unix_poll_fd(); }
static void readable(void) { input_unix_read_tty(); }

/* sys.Config: the file $GOGO_CONFIG, else ~/.gogo/config, of key=value
 * lines (what `gogo config -local` edits), read on every call as gogovm
 * does (platform_unix.c): the first line for the key wins; lines that are
 * too long are skipped. */
#define LOCAL_CONFIG_LINE 1024
static int32_t config_get(const uint8_t *key, uint32_t klen, uint8_t *buf, uint32_t cap) {
    if (klen == 0 || memchr(key, '=', klen) || memchr(key, '\n', klen) || memchr(key, 0, klen)) return -1;
    char path[LOCAL_CONFIG_LINE];
    const char *p = getenv("GOGO_CONFIG");
    if (!p || !*p) {
        const char *home = getenv("HOME");
        if (!home) return -1;
        int n = snprintf(path, sizeof path, "%s/.gogo/config", home);
        if (n < 0 || (size_t)n >= sizeof path) return -1;
        p = path;
    }
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    char line[LOCAL_CONFIG_LINE];
    int32_t found = -1;
    bool skip = false;   /* the rest of an over-long line */
    while (found < 0 && fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        bool whole = n > 0 && line[n - 1] == '\n';
        bool was_skip = skip;
        skip = !whole && !feof(f);
        if (was_skip || skip) continue;
        if (whole) line[--n] = 0;
        if (n > 0 && line[n - 1] == '\r') line[--n] = 0;
        if (n > klen && line[klen] == '=' && memcmp(line, key, klen) == 0) {
            uint32_t vl = (uint32_t)(n - klen - 1u);
            if (buf) memcpy(buf, line + klen + 1, vl < cap ? vl : cap);
            found = (int32_t)vl;
        }
    }
    fclose(f);
    return found;
}

const ServerLocalPorts server_local_ports = {
    .ports = local_drivers, .attach = attach, .detach = detach, .idle = idle,
    .poll_fd = poll_fd, .readable = readable, .config_get = config_get,
};

/* ---- a simulated board (gogo-server --board P --simulate) ----
 * The profile's drivers only (gpio, and the screen if it has one), backed
 * by the same simulations: gpio from standard input with the profile's
 * pins, reserved lines and aliases; the screen on the terminal at the
 * profile's grid. /flash only. */

static const PortDriver *board_drivers[3];
static ServerLocalPorts board_ports;

/* The pump (ServerLocalPorts.pump): a terminal's keys are read on every
 * loop pass, at most once per millisecond, so --key presses reach a
 * program that never lets the domain idle, as a real board's edges do. A
 * script (standard input not a terminal) is still read only when the
 * program waits, so its lines keep their order against the program's. */
static uint64_t pump_last;
static void board_pump(uint64_t now_ms) {
    if (now_ms == pump_last) return;
    pump_last = now_ms;
    int fd = input_unix_poll_fd();
    if (fd < 0) return;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, 0) == 1 && p.revents) input_unix_read_tty();
}

const ServerLocalPorts *server_local_board_sim(const BoardProfile *p) {
    gpio_unix_set_npins(p->lines);
    gpio_unix_set_reserved(p->reserved);
    gpio_unix_set_aliases(p->aliases, p->naliases);
    size_t n = 0;
    board_drivers[n++] = &gpio_unix_driver;
    if (p->screen) {
        screen_unix_set_size(p->screen->cols, p->screen->rows);
        board_drivers[n++] = &screen_unix_driver;
    }
    board_drivers[n] = NULL;
    board_ports = server_local_ports;
    board_ports.ports = board_drivers;
    board_ports.flash_only = true;
    board_ports.pump = board_pump;
    return &board_ports;
}
