/* The system calls the Linux board platform makes (gpio_linux.c,
 * st7789_linux.c), through a table, so the tests run the same code over a
 * fake kernel (platform/linux/test). linux_io_real is the real one. Every
 * call returns what the system call returns (-1 with errno set on
 * failure). */
#ifndef GOGO_LINUX_IO_H
#define GOGO_LINUX_IO_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct LinuxIo {
    int (*open)(const char *path, int flags);
    int (*close)(int fd);
    int (*ioctl)(int fd, unsigned long request, void *arg);
    ssize_t (*read)(int fd, void *buf, size_t n);
    ssize_t (*write)(int fd, const void *buf, size_t n);
    /* 1: path is a symbolic link; 0: it is something else; -1: no such path. */
    int (*is_link)(const char *path);
    int (*epoll_create)(void);
    /* op EPOLL_CTL_ADD / _DEL; data comes back from epoll_wait. */
    int (*epoll_ctl)(int epfd, int op, int fd, uint64_t data);
    /* Up to max ready entries' data into out; the count, 0 after timeout_ms. */
    int (*epoll_wait)(int epfd, uint64_t *out, int max, int timeout_ms);
    /* One diagnostic line (no newline), on standard error. */
    void (*log)(const char *line);
} LinuxIo;

extern const LinuxIo linux_io_real;

#endif
