/* gogo-server --board PROFILE on a Linux board (a Raspberry Pi): the local
 * domain's hooks (ServerLocalPorts) over the real hardware of the
 * profile: gpio over the header chip (gpio_linux.c), whose edges are read
 * from one epoll fd when the domain waits (poll_fd, readable) and on every
 * loop pass while it is busy (pump, at most one syscall per ms), and the
 * LCD showing the text console (st7789_linux.c). /flash only. Linux
 * builds only (GOGO_LINUX_BOARD). */
#ifndef GOGO_BOARD_LOCAL_H
#define GOGO_BOARD_LOCAL_H

#include <stddef.h>
#include "worker.h"
#include "board_profile.h"

/* Opens the board's hardware; its hooks, or NULL with a message in err.
 * Prints one line on stderr: the model, the header chip and the screen. */
const ServerLocalPorts *board_linux_start(const BoardProfile *p, char *err, size_t errn);
/* The program's output, also on the LCD console (stream 2 in red). */
void board_linux_output(int stream, const char *data, size_t n);
/* Turns the LCD dark and frees the lines (process end). */
void board_linux_stop(void);

#endif
