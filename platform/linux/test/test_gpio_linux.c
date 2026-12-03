/* The Linux board gpio (platform/linux/gpio_linux.c) over a fake kernel:
 * a LinuxIo whose gpiochips, line requests, line states, event queues and
 * epoll set are modelled here, so header detection, the request flags of
 * each mode, the release rules, edge reading (readable and the rate-limited
 * pump), the queue-overflow resync and the refusals run on any Linux
 * machine (and under qemu) without hardware. make test-gpio-sim runs the
 * same driver against the kernel's gpio-sim. */
#define _GNU_SOURCE
#include "test.h"
#include "test_host.h"
#include "gpio_linux.h"
#include "evq.h"
#include "actor.h"
#include "../include/gogo_errors.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>

/* ---- the fake kernel ---- */

#define F_CHIPS 8
#define F_REQS 32
#define F_QUEUE 16          /* the kernel's default event queue per request */

typedef struct FLine {
    uint64_t flags;         /* the line's configuration (kept after a request ends, as the RP1 does) */
    int value;              /* the level on the wire */
    char consumer[32];      /* another program holding it ("" none) */
    uint32_t seqno;
} FLine;

typedef struct FChip {
    char path[24];
    int link;               /* a compatibility symlink */
    int denied;             /* open gives EACCES */
    char label[32];
    uint32_t lines;
    FLine line[64];
} FChip;

typedef struct FReq {
    int used, chip, line;
    struct gpio_v2_line_event q[F_QUEUE];
    int qn;
    int in_epoll;
    uint64_t data;
} FReq;

static FChip chips[F_CHIPS];
static int nchips;
static FReq reqs[F_REQS];
static int ioctls, epoll_waits;
static char logged[8][160];
static int nlogged;

static void f_reset(void) {
    memset(chips, 0, sizeof chips);
    memset(reqs, 0, sizeof reqs);
    nchips = ioctls = epoll_waits = nlogged = 0;
}
static FChip *f_chip(const char *path, const char *label, uint32_t lines) {
    FChip *c = &chips[nchips++];
    snprintf(c->path, sizeof c->path, "%s", path);
    snprintf(c->label, sizeof c->label, "%s", label);
    c->lines = lines;
    return c;
}
/* The Pi 5's chips: the header (rp1, 54 lines, gpiochip4 a link to it) and
 * the SoC's four brcmstb chips. */
static FChip *pi5(void) {
    f_reset();
    FChip *h = f_chip("/dev/gpiochip0", "pinctrl-rp1", 54);
    f_chip("/dev/gpiochip4", "pinctrl-rp1", 54)->link = 1;
    f_chip("/dev/gpiochip10", "gpio-brcmstb@107d508500", 32);
    f_chip("/dev/gpiochip11", "gpio-brcmstb@107d508520", 4);
    /* RP1 defaults: 0-8 pulled up, 9-27 pulled down; all inputs */
    for (int i = 0; i < 54; i++) h->line[i].flags = GPIO_V2_LINE_FLAG_INPUT | (i <= 8 ? GPIO_V2_LINE_FLAG_BIAS_PULL_UP : GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN);
    return h;
}

enum { CHIP_FD = 100, REQ_FD = 200, EP_FD = 300 };

static int f_open(const char *path, int flags) {
    (void)flags;
    for (int i = 0; i < nchips; i++)
        if (!strcmp(chips[i].path, path)) {
            if (chips[i].denied) { errno = EACCES; return -1; }
            return CHIP_FD + i;
        }
    errno = ENOENT;
    return -1;
}
static int f_close(int fd) {
    if (fd >= REQ_FD && fd < REQ_FD + F_REQS) reqs[fd - REQ_FD].used = 0;
    return 0;
}
static FReq *req_of(int fd) {
    return fd >= REQ_FD && fd < REQ_FD + F_REQS && reqs[fd - REQ_FD].used ? &reqs[fd - REQ_FD] : NULL;
}
static FLine *line_of(FReq *r) { return &chips[r->chip].line[r->line]; }
static void apply(FLine *l, const struct gpio_v2_line_config *c) {
    l->flags = c->flags;
    for (uint32_t i = 0; i < c->num_attrs; i++)
        if (c->attrs[i].attr.id == GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES && (c->attrs[i].mask & 1u))
            l->value = (int)(c->attrs[i].attr.values & 1u);
    if (!(l->flags & GPIO_V2_LINE_FLAG_OUTPUT) && (l->flags & GPIO_V2_LINE_FLAG_BIAS_PULL_UP)) l->value = 1;
    if (!(l->flags & GPIO_V2_LINE_FLAG_OUTPUT) && (l->flags & GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN)) l->value = 0;
}
static int f_ioctl(int fd, unsigned long request, void *arg) {
    ioctls++;
    if (fd >= CHIP_FD && fd < CHIP_FD + F_CHIPS) {
        FChip *c = &chips[fd - CHIP_FD];
        if (request == GPIO_GET_CHIPINFO_IOCTL) {
            struct gpiochip_info *i = arg;
            snprintf(i->name, sizeof i->name, "gpiochip%d", fd - CHIP_FD);
            snprintf(i->label, sizeof i->label, "%s", c->label);
            i->lines = c->lines;
            return 0;
        }
        if (request == GPIO_V2_GET_LINEINFO_IOCTL) {
            struct gpio_v2_line_info *i = arg;
            snprintf(i->consumer, sizeof i->consumer, "%s", c->line[i->offset].consumer);
            return 0;
        }
        if (request == GPIO_V2_GET_LINE_IOCTL) {
            struct gpio_v2_line_request *r = arg;
            uint32_t line = r->offsets[0];
            if (r->num_lines != 1 || line >= c->lines) { errno = EINVAL; return -1; }
            if (c->line[line].consumer[0]) { errno = EBUSY; return -1; }
            for (int k = 0; k < F_REQS; k++)
                if (reqs[k].used && reqs[k].chip == fd - CHIP_FD && reqs[k].line == (int)line) { errno = EBUSY; return -1; }
            for (int k = 0; k < F_REQS; k++)
                if (!reqs[k].used) {
                    memset(&reqs[k], 0, sizeof reqs[k]);
                    reqs[k].used = 1;
                    reqs[k].chip = fd - CHIP_FD;
                    reqs[k].line = (int)line;
                    apply(&c->line[line], &r->config);
                    r->fd = REQ_FD + k;
                    return 0;
                }
            errno = ENOMEM;
            return -1;
        }
    }
    FReq *q = req_of(fd);
    if (!q) { errno = EBADF; return -1; }
    if (request == GPIO_V2_LINE_SET_CONFIG_IOCTL) { apply(line_of(q), arg); return 0; }
    if (request == GPIO_V2_LINE_GET_VALUES_IOCTL) {
        struct gpio_v2_line_values *v = arg;
        v->bits = (uint64_t)line_of(q)->value;
        return 0;
    }
    if (request == GPIO_V2_LINE_SET_VALUES_IOCTL) {
        struct gpio_v2_line_values *v = arg;
        if (!(line_of(q)->flags & GPIO_V2_LINE_FLAG_OUTPUT)) { errno = EPERM; return -1; }
        if (v->mask & 1u) line_of(q)->value = (int)(v->bits & 1u);
        return 0;
    }
    errno = ENOTTY;
    return -1;
}
static ssize_t f_read(int fd, void *buf, size_t n) {
    FReq *q = req_of(fd);
    if (!q || !q->qn) { errno = EAGAIN; return -1; }
    size_t k = n / sizeof q->q[0];
    if (k > (size_t)q->qn) k = (size_t)q->qn;
    memcpy(buf, q->q, k * sizeof q->q[0]);
    memmove(q->q, q->q + k, (size_t)(q->qn - (int)k) * sizeof q->q[0]);
    q->qn -= (int)k;
    return (ssize_t)(k * sizeof q->q[0]);
}
static ssize_t f_write(int fd, const void *buf, size_t n) { (void)fd; (void)buf; return (ssize_t)n; }
static int f_is_link(const char *path) {
    for (int i = 0; i < nchips; i++)
        if (!strcmp(chips[i].path, path)) return chips[i].link;
    return -1;
}
static int f_epoll_create(void) { return EP_FD; }
static int f_epoll_ctl(int epfd, int op, int fd, uint64_t data) {
    (void)epfd;
    FReq *q = req_of(fd);
    if (!q) { errno = EBADF; return -1; }
    q->in_epoll = op == EPOLL_CTL_ADD;
    q->data = data;
    return 0;
}
static int f_epoll_wait(int epfd, uint64_t *out, int max, int timeout_ms) {
    (void)epfd; (void)timeout_ms;
    epoll_waits++;
    int n = 0;
    for (int k = 0; k < F_REQS && n < max; k++)
        if (reqs[k].used && reqs[k].in_epoll && reqs[k].qn) out[n++] = reqs[k].data;
    return n;
}
static void f_log(const char *line) {
    if (nlogged < 8) snprintf(logged[nlogged++], sizeof logged[0], "%s", line);
}
static const LinuxIo fake = { f_open, f_close, f_ioctl, f_read, f_write, f_is_link, f_epoll_create, f_epoll_ctl,
                              f_epoll_wait, f_log };

/* An edge on the wire of chip 0's line at ts_ns: the line's value changes
 * and, if a request watches it, the kernel queues an event (dropped when
 * the queue is full, its line_seqno still counted). */
static void f_edge(int line, int level, uint64_t ts_ns) {
    FLine *l = &chips[0].line[line];
    l->value = level;
    if (!(l->flags & (GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING))) return;
    l->seqno++;
    for (int k = 0; k < F_REQS; k++) {
        if (!reqs[k].used || reqs[k].chip != 0 || reqs[k].line != line) continue;
        if (reqs[k].qn == F_QUEUE) return;   /* overflow: lost */
        struct gpio_v2_line_event *e = &reqs[k].q[reqs[k].qn++];
        memset(e, 0, sizeof *e);
        e->timestamp_ns = ts_ns;
        e->id = level ? GPIO_V2_LINE_EVENT_RISING_EDGE : GPIO_V2_LINE_EVENT_FALLING_EDGE;
        e->offset = (uint32_t)line;
        e->line_seqno = l->seqno;
    }
}

/* ---- a profile like rpi-whisplay ---- */

static const BoardChip t_chips[] = { { "pinctrl-rp1", 54 }, { "pinctrl-bcm2711", 58 }, { "pinctrl-bcm2835", 54 } };
static const GpioAlias t_aliases[] = {
    { GPIO_BUTTON_A, 17, 1, GPIO_INPUT, GPIO_RELEASE_DEFAULT },
    { GPIO_LED_RED, 25, 1, GPIO_BIAS_ASKED, GPIO_RELEASE_PULL },
    { GPIO_LED_GREEN, 24, 1, GPIO_BIAS_ASKED, GPIO_RELEASE_DRIVE },
    { GPIO_LED_BLUE, 23, 1, GPIO_BIAS_ASKED, GPIO_RELEASE_DEFAULT },
};
static const BoardProfile t_profile = {
    .name = "rpi-test", .chips = t_chips, .nchips = 3, .lines = 28,
    .reserved = { (1u << 22) | (1u << 4) | (1u << 27), 0 }, .aliases = t_aliases, .naliases = 4,
};

static GpioLinux g;
static Vm vm;

static void open_board(void) {
    char err[256] = "";
    CHECK_EQ(gpio_linux_open(&g, &fake, &t_profile, err, sizeof err), 0);
    CHECK_EQ(test_vm_init(&vm, NULL, 16), 0);
    evq_reset(&vm);
}

static int popped(PortEvent *e) { return evq_pop(&vm, e); }

static int open_port(Port *p, int32_t pin, int32_t mode, int32_t edge) {
    memset(p, 0, sizeof *p);
    p->drv = gpio_linux_driver(&g);
    int32_t cfg[4] = { pin, mode, edge, 0 };
    return gpio_open(&vm, p, 0, cfg, 4);
}

/* ---- tests ---- */

TEST(linux_gpio_detects_the_header_by_label_and_lines) {
    pi5();
    open_board();
    CHECK(!strcmp(g.chip_path, "/dev/gpiochip0"));
    CHECK(!strcmp(g.label, "pinctrl-rp1"));
    CHECK_EQ(g.chip_lines, 54);
    gpio_linux_close(&g);
    /* A Pi 4: the header is the bcm2711 chip, line names never looked at. */
    f_reset();
    f_chip("/dev/gpiochip0", "pinctrl-bcm2711", 58);
    f_chip("/dev/gpiochip1", "raspberrypi-exp-gpio", 8);
    char err[256] = "";
    CHECK_EQ(gpio_linux_open(&g, &fake, &t_profile, err, sizeof err), 0);
    gpio_linux_close(&g);
    /* No header chip: the error lists what is there (the link skipped). */
    f_reset();
    f_chip("/dev/gpiochip0", "pinctrl-rp1", 32);
    f_chip("/dev/gpiochip4", "pinctrl-rp1", 54)->link = 1;
    CHECK_EQ(gpio_linux_open(&g, &fake, &t_profile, err, sizeof err), -1);
    CHECK(strstr(err, "no header chip of board rpi-test here (found: gpiochip0 (pinctrl-rp1, 32 lines))") != NULL);
    /* Permission: the group to join. */
    f_reset();
    f_chip("/dev/gpiochip0", "pinctrl-rp1", 54)->denied = 1;
    CHECK_EQ(gpio_linux_open(&g, &fake, &t_profile, err, sizeof err), -1);
    CHECK(strstr(err, "gpio: /dev/gpiochip0: permission denied (add the user to group gpio") != NULL);
}

TEST(linux_gpio_request_flags_per_mode) {
    FChip *h = pi5();
    open_board();
    Port p;
    CHECK_EQ(open_port(&p, 5, GPIO_PULLUP, GPIO_EDGE_NONE), 0);
    CHECK_EQ(h->line[5].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    gpio_close(&vm, &p);
    CHECK_EQ(open_port(&p, 6, GPIO_PULLDOWN, GPIO_BOTH), 0);
    CHECK_EQ(h->line[6].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN |
             GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING);
    gpio_close(&vm, &p);
    /* The button alias: its bias (none) replaces the pull asked for. */
    CHECK_EQ(open_port(&p, GPIO_BUTTON_A, GPIO_PULLUP, GPIO_BOTH), 0);
    CHECK_EQ(h->line[17].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED |
             GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING);
    gpio_close(&vm, &p);
    /* An active-low LED starts off: high on the wire from the request on. */
    h->line[25].value = 0;
    CHECK_EQ(open_port(&p, GPIO_LED_RED, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    CHECK_EQ(h->line[25].flags, GPIO_V2_LINE_FLAG_OUTPUT);
    CHECK_EQ(h->line[25].value, 1);
    int32_t on = 1, off = 0;
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    CHECK_EQ(h->line[25].value, 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &off, 1);
    CHECK_EQ(h->line[25].value, 1);
    gpio_close(&vm, &p);
    gpio_linux_close(&g);
}

TEST(linux_gpio_release_rules) {
    FChip *h = pi5();
    open_board();
    Port p;
    int32_t on = 1;
    /* "pull": an input pulled to the inactive level (up, for active low). */
    CHECK_EQ(open_port(&p, GPIO_LED_RED, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    gpio_close(&vm, &p);
    CHECK_EQ(h->line[25].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    CHECK_EQ(h->line[25].value, 1);
    CHECK_EQ(g.fd[25], -1);
    CHECK_EQ(g.held[25], -1);
    /* The default for an inverted output alias is "pull" too. */
    CHECK_EQ(open_port(&p, GPIO_LED_BLUE, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    gpio_close(&vm, &p);
    CHECK_EQ(h->line[23].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    /* "drive": kept an output, driven inactive, the request held... */
    CHECK_EQ(open_port(&p, GPIO_LED_GREEN, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    CHECK_EQ(h->line[24].value, 0);
    gpio_close(&vm, &p);
    CHECK_EQ(h->line[24].flags, GPIO_V2_LINE_FLAG_OUTPUT);
    CHECK_EQ(h->line[24].value, 1);
    CHECK(g.held[24] >= 0);
    /* ...and reused by the next open (no EBUSY from our own request). */
    CHECK_EQ(open_port(&p, GPIO_LED_GREEN, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    CHECK_EQ(g.held[24], -1);
    gpio_close(&vm, &p);
    /* A raw output: an input with no bias, as the ESP32 resets a pin. */
    CHECK_EQ(open_port(&p, 12, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    gpio_command(&vm, &p, TYPE_GPIO_WRITE, &on, 1);
    gpio_close(&vm, &p);
    CHECK_EQ(h->line[12].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED);
    gpio_linux_close(&g);
}

TEST(linux_gpio_edges_with_kernel_timestamps) {
    pi5();
    open_board();
    Port p;
    CHECK_EQ(open_port(&p, GPIO_BUTTON_A, GPIO_INPUT, GPIO_BOTH), 0);
    /* Pressed: high on the wire (active high), 0 for the program. */
    f_edge(17, 1, 5000000123ull);
    CHECK_EQ(gpio_linux_service(&g, 0), 1);
    PortEvent e;
    CHECK(popped(&e));
    CHECK_EQ(e.a, GPIO_BUTTON_A);
    CHECK_EQ(e.b, 0);
    CHECK_EQ(e.time_ms, 5000u);   /* the kernel's timestamp, in ms */
    f_edge(17, 0, 5100000000ull);
    /* The pump reads at most once per millisecond of the worker's now. */
    int waits = epoll_waits;
    gpio_linux_pump(&g, 7000);
    CHECK_EQ(epoll_waits, waits + 1);
    CHECK(popped(&e));
    CHECK_EQ(e.b, 1);
    CHECK_EQ(e.time_ms, 5100u);
    gpio_linux_pump(&g, 7000);
    gpio_linux_pump(&g, 7000);
    CHECK_EQ(epoll_waits, waits + 1);
    gpio_linux_pump(&g, 7001);
    CHECK_EQ(epoll_waits, waits + 2);
    CHECK(!popped(&e));
    gpio_close(&vm, &p);
    /* Closed: out of the epoll set, nothing more read. */
    f_edge(17, 1, 6000000000ull);
    CHECK_EQ(gpio_linux_service(&g, 0), 0);
    gpio_linux_close(&g);
}

TEST(linux_gpio_overflow_resyncs) {
    FChip *h = pi5();
    open_board();
    Port p;
    CHECK_EQ(open_port(&p, 5, GPIO_INPUT, GPIO_BOTH), 0);
    h->line[5].value = 0;
    g.level[5] = 0;
    /* 16 edges fill the queue; 3 more are lost; the line ends high. */
    for (int i = 0; i < 19; i++) f_edge(5, (i & 1) ? 0 : 1, 1000000000ull + (uint64_t)i * 1000000u);
    CHECK_EQ(h->line[5].value, 1);
    gpio_linux_service(&g, 0);
    PortEvent e;
    int n = 0, last = -1;
    while (popped(&e)) { n++; last = e.b; }
    CHECK_EQ(n, 16);
    CHECK_EQ(last, 0);   /* the 16th queued edge */
    /* The next event shows the gap: the line is read, and its level (high,
     * not what the last delivered edge said) is handed on. */
    f_edge(5, 1, 2000000000ull);   /* a rise the program must see as the current level */
    h->line[5].value = 1;
    gpio_linux_service(&g, 0);
    CHECK(popped(&e));
    CHECK_EQ(e.b, 1);
    CHECK(!popped(&e));
    gpio_close(&vm, &p);
    gpio_linux_close(&g);
}

TEST(linux_gpio_refusals) {
    FChip *h = pi5();
    snprintf(h->line[18].consumer, sizeof h->line[18].consumer, "whisplay");
    open_board();
    Port p;
    /* Reserved: Busy without a system call. */
    int before = ioctls;
    CHECK_EQ(open_port(&p, 22, GPIO_OUTPUT, GPIO_EDGE_NONE), -1);
    CHECK_EQ(ioctls, before);
    /* Held by another program: Busy, the holder said once. */
    CHECK_EQ(open_port(&p, 18, GPIO_INPUT, GPIO_EDGE_NONE), -1);
    CHECK_EQ(open_port(&p, 18, GPIO_INPUT, GPIO_EDGE_NONE), -1);
    CHECK_EQ(nlogged, 1);
    CHECK(!strcmp(logged[0], "gpio: line 18 is held by \"whisplay\""));
    /* A line beyond the header's 28: Busy; an absent alias: NotFound. */
    CHECK_EQ(open_port(&p, 30, GPIO_INPUT, GPIO_EDGE_NONE), -1);
    CHECK_EQ(open_port(&p, GPIO_BUTTON_B, GPIO_INPUT, GPIO_EDGE_NONE), GOGO_E_NOTFOUND);
    gpio_linux_close(&g);
}

TEST(linux_gpio_held_lines) {
    FChip *h = pi5();
    open_board();
    int bl = gpio_linux_hold_output(&g, 22, 1, "gogo-screen");
    CHECK(bl >= 0);
    CHECK_EQ(h->line[22].flags, GPIO_V2_LINE_FLAG_OUTPUT);
    CHECK_EQ(h->line[22].value, 1);
    CHECK_EQ(gpio_linux_set(&g, bl, 0), 0);
    CHECK_EQ(h->line[22].value, 0);
    gpio_linux_release_pulled(&g, bl, true);
    CHECK_EQ(h->line[22].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    CHECK_EQ(h->line[22].value, 1);   /* an active-low backlight stays off */
    gpio_linux_close(&g);
}

/* After a crash: open inverted LED outputs go to their safe state with
 * ioctls only (pulled up, or driven off for "drive"), nothing closed. */
TEST(linux_gpio_emergency) {
    FChip *h = pi5();
    open_board();
    Port r, gr, raw;
    int32_t on = 1;
    CHECK_EQ(open_port(&r, GPIO_LED_RED, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    CHECK_EQ(open_port(&gr, GPIO_LED_GREEN, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    CHECK_EQ(open_port(&raw, 12, GPIO_OUTPUT, GPIO_EDGE_NONE), 0);
    gpio_command(&vm, &r, TYPE_GPIO_WRITE, &on, 1);
    gpio_command(&vm, &gr, TYPE_GPIO_WRITE, &on, 1);
    gpio_command(&vm, &raw, TYPE_GPIO_WRITE, &on, 1);
    gpio_linux_emergency(&g);
    CHECK_EQ(h->line[25].flags, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);   /* red: pulled off */
    CHECK_EQ(h->line[24].flags, GPIO_V2_LINE_FLAG_OUTPUT);                                   /* green: "drive" */
    CHECK_EQ(h->line[24].value, 1);                                                          /* ... off */
    CHECK_EQ(h->line[12].value, 1);                                                          /* a raw output: left */
    CHECK(g.fd[25] >= 0);
    gpio_close(&vm, &r);
    gpio_close(&vm, &gr);
    gpio_close(&vm, &raw);
    gpio_linux_close(&g);
}
