/* The real LinuxIo (linux_io.h): the system calls themselves. */
#define _GNU_SOURCE
#include "linux_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int r_open(const char *path, int flags) { return open(path, flags | O_CLOEXEC); }
static int r_close(int fd) { return close(fd); }
static int r_ioctl(int fd, unsigned long request, void *arg) { return ioctl(fd, request, arg); }
static ssize_t r_read(int fd, void *buf, size_t n) {
    ssize_t r;
    do r = read(fd, buf, n); while (r < 0 && errno == EINTR);
    return r;
}
static ssize_t r_write(int fd, const void *buf, size_t n) {
    ssize_t r;
    do r = write(fd, buf, n); while (r < 0 && errno == EINTR);
    return r;
}
static int r_is_link(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return -1;
    return S_ISLNK(st.st_mode) ? 1 : 0;
}
static int r_epoll_create(void) { return epoll_create1(EPOLL_CLOEXEC); }
static int r_epoll_ctl(int epfd, int op, int fd, uint64_t data) {
    struct epoll_event e = { .events = EPOLLIN, .data.u64 = data };
    return epoll_ctl(epfd, op, fd, &e);
}
static int r_epoll_wait(int epfd, uint64_t *out, int max, int timeout_ms) {
    struct epoll_event e[16];
    if (max > 16) max = 16;
    int n;
    do n = epoll_wait(epfd, e, max, timeout_ms); while (n < 0 && errno == EINTR);
    for (int i = 0; i < n; i++) out[i] = e[i].data.u64;
    return n;
}
static void r_log(const char *line) {
    fflush(stdout);
    fprintf(stderr, "%s\n", line);
}

const LinuxIo linux_io_real = {
    .open = r_open, .close = r_close, .ioctl = r_ioctl, .read = r_read, .write = r_write, .is_link = r_is_link,
    .epoll_create = r_epoll_create, .epoll_ctl = r_epoll_ctl, .epoll_wait = r_epoll_wait, .log = r_log,
};
