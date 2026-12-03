/* The Linux board's gpio: the GpioHal under runtime/gpio/gpio.c over the
 * kernel's gpiochip character device, uAPI v2 (Linux 5.10 and later; no
 * libgpiod), for the header chip of a board profile (board_profile.h).
 *
 *  - Header detection: the /dev/gpiochipN (symbolic links such as the Pi
 *    5's gpiochip4 skipped) whose label and line count match one of the
 *    profile's chips (pinctrl-rp1/54 on the Pi 5). Line names are not
 *    looked at.
 *  - One line request per open pin (consumer "gogo"): Output with its
 *    first level as an OUTPUT_VALUES attribute; inputs with the bias of
 *    the mode (an alias's bias already applied by the shared driver);
 *    a watched input with both edges. Kernel ACTIVE_LOW and kernel
 *    debounce are not used: inversion and debounce are the shared
 *    driver's, as on every board.
 *  - Edges: each watched request's fd is in one epoll set
 *    (gpio_linux_epoll_fd). gpio_linux_service reads the ready ones on
 *    the domain thread (from the local hooks' readable and pump) and hands
 *    every level change to gpio_edge with the kernel's CLOCK_MONOTONIC
 *    timestamp, the VM's own clock base. A gap in line_seqno (the kernel's
 *    queue overflowed) resynchronises from the line's value now.
 *  - Release: an input's request is closed; a raw output becomes an
 *    input with no bias, then closed; an inverted (active-low) output
 *    alias, by its profile release rule: "pull" (the default) an input
 *    pulled to the inactive level, then closed (the RP1 keeps a line's
 *    direction and bias after its request is freed: checked on a Pi 5);
 *    "drive" kept driven inactive, the request held until the process
 *    ends.
 *  - Refusals: a reserved line is Busy without a system call (the shared
 *    driver); a line another process holds (EBUSY) is Busy, and its
 *    holder is logged once ('gpio: line 22 is held by "whisplay"').
 *
 * One board per process: the state is the caller's GpioLinux. */
#ifndef GOGO_GPIO_LINUX_H
#define GOGO_GPIO_LINUX_H

#include <stdbool.h>
#include <stdint.h>
#include "gpio.h"
#include "linux_io.h"
#include "board_profile.h"

#define GPIO_LINUX_MAX_LINES 64

typedef struct GpioLinux {
    const LinuxIo *io;
    const BoardProfile *profile;
    int chip_fd, epfd;
    char chip_path[24];
    char label[32];
    uint32_t chip_lines;
    int fd[GPIO_LINUX_MAX_LINES];       /* the open pin's line request, -1 */
    int held[GPIO_LINUX_MAX_LINES];     /* a released "drive" output's request, kept; -1 */
    uint32_t seqno[GPIO_LINUX_MAX_LINES];
    uint8_t level[GPIO_LINUX_MAX_LINES]; /* the last electrical level handed to gpio_edge */
    bool told_busy[GPIO_LINUX_MAX_LINES];
    uint64_t pumped_ms;                 /* the last pump's now */
    void (*wake)(void *ctx);            /* after an edge was pushed (may be NULL) */
    void *wake_ctx;
    GpioPin pins[GPIO_LINUX_MAX_LINES];
    GpioHal hal;
    PortDriver driver;
} GpioLinux;

/* Finds the profile's header chip and makes the gpio driver; 0, or -1
 * with a message in err (what was found, and the group to join on
 * EACCES). */
int gpio_linux_open(GpioLinux *g, const LinuxIo *io, const BoardProfile *p, char *err, size_t errn);
/* The `gpio` port driver of g (after gpio_linux_open). */
const PortDriver *gpio_linux_driver(GpioLinux *g);
/* The epoll set of the watched lines: readable when an edge is queued. */
int gpio_linux_epoll_fd(const GpioLinux *g);
/* Reads the queued edges, waiting at most timeout_ms (0: never waits);
 * domain thread only. The number of events gpio_edge pushed. */
int gpio_linux_service(GpioLinux *g, int timeout_ms);
/* service(0), at most once per millisecond of now_ms (the pump). */
void gpio_linux_pump(GpioLinux *g, uint64_t now_ms);
/* Closes every request and the chip (process end). */
void gpio_linux_close(GpioLinux *g);
/* After a crash: every open output put in its safe state as at release
 * (an inverted alias pulled to off, a "drive" one driven off), with
 * ioctl only: async-signal-safe. Nothing is closed or freed. */
void gpio_linux_emergency(GpioLinux *g);

/* A line the platform itself holds (the screen's DC, RST, backlight), as
 * an output at level; its request fd, or -1 (a message logged). */
int gpio_linux_hold_output(GpioLinux *g, uint32_t line, int level, const char *consumer);
/* Drives a held line. */
int gpio_linux_set(GpioLinux *g, int fd, int level);
/* Makes a held line an input pulled up (pull_up) or down, and frees it. */
void gpio_linux_release_pulled(GpioLinux *g, int fd, bool pull_up);

#endif
