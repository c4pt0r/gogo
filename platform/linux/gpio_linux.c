/* The Linux board's gpio over the gpiochip uAPI v2 (gpio_linux.h). */
#define _GNU_SOURCE
#include "gpio_linux.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/epoll.h>

static void logf_(GpioLinux *g, const char *fmt, const char *a, unsigned n, const char *b) {
    char line[160];
    snprintf(line, sizeof line, fmt, a, n, b);
    g->io->log(line);
}

/* ---- the header chip ---- */

int gpio_linux_open(GpioLinux *g, const LinuxIo *io, const BoardProfile *p, char *err, size_t errn) {
    memset(g, 0, sizeof *g);
    g->io = io;
    g->profile = p;
    g->chip_fd = g->epfd = -1;
    for (uint32_t i = 0; i < GPIO_LINUX_MAX_LINES; i++) g->fd[i] = g->held[i] = -1;
    if (p->lines > GPIO_LINUX_MAX_LINES) {
        snprintf(err, errn, "gpio: profile %s has %u lines (at most %u)", p->name, (unsigned)p->lines,
                 (unsigned)GPIO_LINUX_MAX_LINES);
        return -1;
    }
    char found[256] = "";
    size_t used = 0;
    bool denied = false;
    char denied_path[24] = "";
    for (int n = 0; n < 64 && g->chip_fd < 0; n++) {
        char path[24];
        snprintf(path, sizeof path, "/dev/gpiochip%d", n);
        int link = io->is_link(path);
        if (link != 0) continue;   /* missing, or a compatibility link to a chip counted under its own name */
        int fd = io->open(path, O_RDWR);
        if (fd < 0) {
            if (errno == EACCES && !denied) { denied = true; snprintf(denied_path, sizeof denied_path, "%s", path); }
            continue;
        }
        struct gpiochip_info info;
        memset(&info, 0, sizeof info);
        if (io->ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) < 0) { io->close(fd); continue; }
        info.label[sizeof info.label - 1] = 0;
        bool match = false;
        for (uint32_t c = 0; c < p->nchips && !match; c++)
            match = !strcmp(info.label, p->chips[c].label) && info.lines == p->chips[c].lines;
        if (match) {
            g->chip_fd = fd;
            snprintf(g->chip_path, sizeof g->chip_path, "%s", path);
            snprintf(g->label, sizeof g->label, "%s", info.label);
            g->chip_lines = info.lines;
            break;
        }
        int k = snprintf(found + used, sizeof found - used, "%s%s (%s, %u lines)", used ? ", " : "", path + 5,
                         info.label, (unsigned)info.lines);
        if (k > 0 && (size_t)k < sizeof found - used) used += (size_t)k;
        io->close(fd);
    }
    if (g->chip_fd < 0) {
        if (denied && !used)
            snprintf(err, errn, "gpio: %s: permission denied (add the user to group gpio, then log in again)", denied_path);
        else
            snprintf(err, errn, "gpio: no header chip of board %s here (found: %s)", p->name, used ? found : "no gpiochip");
        return -1;
    }
    g->epfd = io->epoll_create();
    if (g->epfd < 0) {
        snprintf(err, errn, "gpio: epoll: %s", strerror(errno));
        io->close(g->chip_fd);
        g->chip_fd = -1;
        return -1;
    }
    return 0;
}

/* ---- line requests ---- */

static uint64_t bias_flag(int mode) {
    switch (mode) {
    case GPIO_PULLUP: return GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    case GPIO_PULLDOWN: return GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
    default: return GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    }
}

/* The configuration of one line in mode (an output at level). */
static void line_config(struct gpio_v2_line_config *c, int mode, bool watch, int level) {
    memset(c, 0, sizeof *c);
    if (mode == GPIO_OUTPUT) {
        c->flags = GPIO_V2_LINE_FLAG_OUTPUT;
        c->num_attrs = 1;
        c->attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        c->attrs[0].attr.values = level ? 1u : 0u;
        c->attrs[0].mask = 1u;
    } else {
        c->flags = GPIO_V2_LINE_FLAG_INPUT | bias_flag(mode);
        if (watch) c->flags |= GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING;
    }
}

/* Says once who holds line (another process), from the chip's line info. */
static void tell_holder(GpioLinux *g, uint32_t line) {
    if (g->told_busy[line]) return;
    g->told_busy[line] = true;
    struct gpio_v2_line_info info;
    memset(&info, 0, sizeof info);
    info.offset = line;
    if (g->io->ioctl(g->chip_fd, GPIO_V2_GET_LINEINFO_IOCTL, &info) == 0 && info.consumer[0]) {
        info.consumer[sizeof info.consumer - 1] = 0;
        logf_(g, "gpio: line %s%u is held by \"%s\"", "", line, info.consumer);
    } else {
        logf_(g, "gpio: line %s%u is held by another program%s", "", line, "");
    }
}

static int request(GpioLinux *g, uint32_t line, int mode, bool watch, int level, const char *consumer) {
    struct gpio_v2_line_request r;
    memset(&r, 0, sizeof r);
    r.offsets[0] = line;
    r.num_lines = 1;
    snprintf(r.consumer, sizeof r.consumer, "%s", consumer);
    line_config(&r.config, mode, watch, level);
    if (g->io->ioctl(g->chip_fd, GPIO_V2_GET_LINE_IOCTL, &r) < 0) {
        int e = errno;
        if (e == EBUSY) tell_holder(g, line);
        else logf_(g, "gpio: line %s%u: %s", "", line, strerror(e));
        return -1;
    }
    return r.fd;
}

static int set_config(GpioLinux *g, int fd, int mode, bool watch, int level) {
    struct gpio_v2_line_config c;
    line_config(&c, mode, watch, level);
    return g->io->ioctl(fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c);
}

static int get_value(GpioLinux *g, int fd) {
    struct gpio_v2_line_values v = { .bits = 0, .mask = 1 };
    if (g->io->ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0) return 0;
    return (int)(v.bits & 1u);
}

int gpio_linux_set(GpioLinux *g, int fd, int level) {
    struct gpio_v2_line_values v = { .bits = level ? 1u : 0u, .mask = 1 };
    return g->io->ioctl(fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v);
}

/* ---- the GpioHal ---- */

static int h_config(void *ctx, uint32_t pin, int mode, bool watch, int level, uint16_t *debounce_ms) {
    GpioLinux *g = ctx;
    (void)debounce_ms;
    int fd;
    if (g->held[pin] >= 0) {   /* a "drive" output kept from an earlier port: reconfigure it */
        fd = g->held[pin];
        if (set_config(g, fd, mode, watch, level) < 0) return -1;
        g->held[pin] = -1;
    } else if ((fd = request(g, pin, mode, watch, level, "gogo")) < 0) {
        return -1;
    }
    g->fd[pin] = fd;
    g->seqno[pin] = 0;
    if (watch) {
        g->level[pin] = (uint8_t)get_value(g, fd);
        if (g->io->epoll_ctl(g->epfd, EPOLL_CTL_ADD, fd, pin) < 0) {
            g->io->close(fd);
            g->fd[pin] = -1;
            return -1;
        }
    }
    return 0;
}

static void h_write(void *ctx, uint32_t pin, int level) {
    GpioLinux *g = ctx;
    if (g->fd[pin] >= 0) gpio_linux_set(g, g->fd[pin], level);
}

static int h_read(void *ctx, uint32_t pin) {
    GpioLinux *g = ctx;
    return g->fd[pin] >= 0 ? get_value(g, g->fd[pin]) : 0;
}

static void h_release(void *ctx, uint32_t pin, int mode, bool watch) {
    GpioLinux *g = ctx;
    int fd = g->fd[pin];
    if (fd < 0) return;
    g->fd[pin] = -1;
    if (watch) g->io->epoll_ctl(g->epfd, EPOLL_CTL_DEL, fd, pin);
    if (mode == GPIO_OUTPUT) {
        const GpioPin *s = &g->pins[pin];
        const GpioAlias *a = s->alias ? gpio_alias_find(&g->hal, s->alias) : NULL;
        int rule = a ? a->release : GPIO_RELEASE_DEFAULT;
        if (a && rule == GPIO_RELEASE_DEFAULT && a->invert) rule = GPIO_RELEASE_PULL;
        if (a && rule == GPIO_RELEASE_DRIVE) {
            gpio_linux_set(g, fd, a->invert);   /* off: the inactive level */
            g->held[pin] = fd;
            return;
        }
        if (a && rule == GPIO_RELEASE_PULL) {
            /* An input pulled to the inactive level: an active-low LED gets
             * no current (RP1's default pull-down would light it). */
            set_config(g, fd, a->invert ? GPIO_PULLUP : GPIO_PULLDOWN, false, 0);
        } else {
            set_config(g, fd, GPIO_INPUT, false, 0);   /* as the ESP32 resets a pin */
        }
    }
    g->io->close(fd);
}

int gpio_linux_hold_output(GpioLinux *g, uint32_t line, int level, const char *consumer) {
    if (line >= g->chip_lines) return -1;
    return request(g, line, GPIO_OUTPUT, false, level, consumer);
}

void gpio_linux_release_pulled(GpioLinux *g, int fd, bool pull_up) {
    if (fd < 0) return;
    set_config(g, fd, pull_up ? GPIO_PULLUP : GPIO_PULLDOWN, false, 0);
    g->io->close(fd);
}

const PortDriver *gpio_linux_driver(GpioLinux *g) {
    const BoardProfile *p = g->profile;
    g->hal = (GpioHal){
        .ctx = g, .npins = p->lines, .reserved = p->reserved, .pins = g->pins, .aliases = p->aliases,
        .naliases = p->naliases, .config = h_config, .write = h_write, .read = h_read, .release = h_release,
    };
    g->driver = (PortDriver)GPIO_DRIVER(&g->hal);
    return &g->driver;
}

int gpio_linux_epoll_fd(const GpioLinux *g) { return g->epfd; }

/* ---- edges ---- */

/* Hands one level change to the shared driver, in the VM's clock base:
 * the kernel's CLOCK_MONOTONIC timestamp, as milliseconds. */
static int edge(GpioLinux *g, uint32_t pin, int level, uint64_t ns) {
    g->level[pin] = (uint8_t)level;
    if (!gpio_edge(&g->hal, pin, level, (uint32_t)(ns / 1000000u))) return 0;
    if (g->wake) g->wake(g->wake_ctx);
    return 1;
}

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int drain_line(GpioLinux *g, uint32_t pin) {
    int fd = g->fd[pin];
    if (fd < 0) return 0;
    struct gpio_v2_line_event ev[16];
    ssize_t n = g->io->read(fd, ev, sizeof ev);
    if (n <= 0) return 0;
    int pushed = 0;
    for (size_t i = 0; i < (size_t)n / sizeof ev[0]; i++) {
        bool gap = g->seqno[pin] && ev[i].line_seqno != g->seqno[pin] + 1u;
        g->seqno[pin] = ev[i].line_seqno;
        if (gap) {
            /* The kernel's queue overflowed: events were lost. Resync from
             * the line now, so the program's last view is not stale. */
            int now = get_value(g, fd);
            if (now != g->level[pin]) pushed += edge(g, pin, now, mono_ns());
            continue;
        }
        int level = ev[i].id == GPIO_V2_LINE_EVENT_RISING_EDGE ? 1 : 0;
        pushed += edge(g, pin, level, ev[i].timestamp_ns);
    }
    return pushed;
}

int gpio_linux_service(GpioLinux *g, int timeout_ms) {
    if (g->epfd < 0) return 0;
    uint64_t ready[16];
    int n = g->io->epoll_wait(g->epfd, ready, 16, timeout_ms);
    int pushed = 0;
    for (int i = 0; i < n; i++)
        if (ready[i] < GPIO_LINUX_MAX_LINES) pushed += drain_line(g, (uint32_t)ready[i]);
    return pushed;
}

void gpio_linux_pump(GpioLinux *g, uint64_t now_ms) {
    if (now_ms == g->pumped_ms) return;
    g->pumped_ms = now_ms;
    gpio_linux_service(g, 0);
}

void gpio_linux_emergency(GpioLinux *g) {
    for (uint32_t pin = 0; pin < GPIO_LINUX_MAX_LINES && pin < g->hal.npins; pin++) {
        if (g->held[pin] >= 0) {
            const GpioAlias *a = gpio_alias_find(&g->hal, g->pins[pin].alias);
            gpio_linux_set(g, g->held[pin], a ? a->invert : 0);
        }
        const GpioPin *s = &g->pins[pin];
        if (g->fd[pin] < 0 || s->mode != GPIO_OUTPUT || !s->alias || !s->invert) continue;
        const GpioAlias *a = gpio_alias_find(&g->hal, s->alias);
        if (a && a->release == GPIO_RELEASE_DRIVE) gpio_linux_set(g, g->fd[pin], 1);
        else set_config(g, g->fd[pin], GPIO_PULLUP, false, 0);
    }
}

void gpio_linux_close(GpioLinux *g) {
    for (uint32_t i = 0; i < GPIO_LINUX_MAX_LINES; i++) {
        if (g->fd[i] >= 0) g->io->close(g->fd[i]);
        if (g->held[i] >= 0) g->io->close(g->held[i]);
        g->fd[i] = g->held[i] = -1;
    }
    if (g->epfd >= 0) g->io->close(g->epfd);
    if (g->chip_fd >= 0) g->io->close(g->chip_fd);
    g->epfd = g->chip_fd = -1;
}
