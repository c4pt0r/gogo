/* The Linux board gpio (gpio_linux.c) against the real kernel uAPI, on a
 * gpio-sim chip (make test-gpio-sim, root: tools/gpio-sim.sh makes a
 * 54-line chip labelled "gogo-gpio-sim" and runs this with its sysfs
 * directory in $GOGO_GPIO_SIM): header detection, real edge events with
 * their CLOCK_MONOTONIC timestamps (the simulated line moved by its
 * simulated pull), the alias inversion on outputs (read back from the
 * simulator), and EBUSY for a line held by another request. */
#define _GNU_SOURCE
#include "test.h"
#include "test_host.h"
#include "gpio_linux.h"
#include "evq.h"
#include "actor.h"
#include "../include/gogo_errors.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const BoardChip sim_chips[] = { { "gogo-gpio-sim", 54 } };
static const GpioAlias sim_aliases[] = {
    { GPIO_BUTTON_A, 17, 1, GPIO_INPUT, GPIO_RELEASE_DEFAULT },
    { GPIO_LED_RED, 25, 1, GPIO_BIAS_ASKED, GPIO_RELEASE_PULL },
};
static const BoardProfile sim_profile = {
    .name = "rpi-sim", .chips = sim_chips, .nchips = 1, .lines = 28,
    .reserved = { 1u << 22, 0 }, .aliases = sim_aliases, .naliases = 2,
};

static GpioLinux g;
static Vm vm;

static const char *simdir(void) {
    const char *d = getenv("GOGO_GPIO_SIM");
    return d && *d ? d : NULL;
}

/* Writes the simulated pull of line ("pull-up" / "pull-down"). */
static void sim_pull(int line, const char *pull) {
    char path[256];
    snprintf(path, sizeof path, "%s/sim_gpio%d/pull", simdir(), line);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) return;
    fputs(pull, f);
    fclose(f);
}

/* The level the simulator sees on line (an output's value). */
static int sim_value(int line) {
    char path[256], b[8] = "";
    snprintf(path, sizeof path, "%s/sim_gpio%d/value", simdir(), line);
    FILE *f = fopen(path, "r");
    CHECK(f != NULL);
    if (!f) return -1;
    if (!fgets(b, sizeof b, f)) b[0] = 0;
    fclose(f);
    return atoi(b);
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void open_sim(void) {
    char err[256] = "";
    CHECK_EQ(gpio_linux_open(&g, &linux_io_real, &sim_profile, err, sizeof err), 0);
    if (err[0]) fprintf(stderr, "%s\n", err);
    CHECK_EQ(test_vm_init(&vm, NULL, 16), 0);
    evq_reset(&vm);
}

static int open_port(Port *p, int32_t pin, int32_t mode, int32_t edge) {
    memset(p, 0, sizeof *p);
    p->drv = gpio_linux_driver(&g);
    int32_t cfg[4] = { pin, mode, edge, 0 };
    return gpio_open(&vm, p, 0, cfg, 4);
}

TEST(gpio_sim_edges_with_timestamps) {
    if (!simdir()) { fprintf(stderr, "  (no $GOGO_GPIO_SIM: skipped)\n"); return; }
    open_sim();
    sim_pull(5, "pull-down");
    Port p;
    CHECK_EQ(open_port(&p, 5, GPIO_INPUT, GPIO_BOTH), 0);
    uint64_t before = mono_ms();
    sim_pull(5, "pull-up");
    CHECK_EQ(gpio_linux_service(&g, 1000), 1);
    PortEvent e;
    CHECK(evq_pop(&vm, &e));
    CHECK_EQ(e.a, 5);
    CHECK_EQ(e.b, 1);
    uint32_t after = (uint32_t)mono_ms();
    CHECK((uint32_t)before <= e.time_ms && e.time_ms <= after);   /* the kernel's CLOCK_MONOTONIC */
    sim_pull(5, "pull-down");
    CHECK_EQ(gpio_linux_service(&g, 1000), 1);
    CHECK(evq_pop(&vm, &e));
    CHECK_EQ(e.b, 0);
    gpio_close(&vm, &p);
    /* The button alias: active high, so high on the wire reads 0. */
    sim_pull(17, "pull-down");
    CHECK_EQ(open_port(&p, GPIO_BUTTON_A, GPIO_PULLUP, GPIO_BOTH), 0);
    sim_pull(17, "pull-up");
    CHECK_EQ(gpio_linux_service(&g, 1000), 1);
    CHECK(evq_pop(&vm, &e));
    CHECK_EQ(e.a, GPIO_BUTTON_A);
    CHECK_EQ(e.b, 0);
    gpio_close(&vm, &p);
    gpio_linux_close(&g);
}

TEST(gpio_sim_outputs_and_busy) {
    if (!simdir()) return;
    open_sim();
    Port p, q;
    int32_t on = 1, off = 0;
    CHECK_EQ(open_port(&p, GPIO_LED_RED, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    CHECK_EQ(sim_value(25), 1);   /* off: high for an active-low LED, from the request on */
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    CHECK_EQ(sim_value(25), 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &off, 1);
    CHECK_EQ(sim_value(25), 1);
    /* Held by another request (the platform's own here): Busy. */
    int held = gpio_linux_hold_output(&g, 12, 0, "someone");
    CHECK(held >= 0);
    CHECK_EQ(open_port(&q, 12, GPIO_INPUT, GPIO_EDGE_NONE), -1);
    linux_io_real.close(held);
    CHECK_EQ(open_port(&q, 12, GPIO_INPUT, GPIO_EDGE_NONE), 0);
    gpio_close(&vm, &q);
    gpio_close(&vm, &p);
    gpio_linux_close(&g);
}
