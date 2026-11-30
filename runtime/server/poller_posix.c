#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "poller.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#ifdef __APPLE__
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#endif

typedef struct Registration { int fd; uint32_t events; uint64_t generation, token; } Registration;
struct ServerPoller {
    ServerPollBackend backend;
    uint32_t capacity;
    uint64_t serial;
    int fd;
    Registration *slots;
    struct pollfd *polls;
    uint32_t *indices;
#ifdef __linux__
    struct epoll_event *ready;
#elif defined(__APPLE__)
    struct kevent *ready;
#endif
};

ServerResult server_poller_new(uint32_t capacity, ServerPollBackend backend, ServerPoller **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!capacity || capacity > INT_MAX) return SERVER_INVALID;
    if (backend == SERVER_POLL_AUTO) {
#ifdef __linux__
        backend = SERVER_POLL_EPOLL;
#elif defined(__APPLE__)
        backend = SERVER_POLL_KQUEUE;
#else
        backend = SERVER_POLL_PORTABLE;
#endif
    }
    if (backend != SERVER_POLL_PORTABLE
#ifdef __linux__
        && backend != SERVER_POLL_EPOLL
#endif
#ifdef __APPLE__
        && backend != SERVER_POLL_KQUEUE
#endif
    ) return SERVER_INVALID;
    ServerPoller *p = calloc(1, sizeof *p);
    if (!p) return SERVER_NOMEM;
    p->fd = -1;
    p->capacity = capacity;
    p->backend = backend;
    p->slots = calloc(capacity, sizeof *p->slots);
    if (!p->slots) { server_poller_free(p); return SERVER_NOMEM; }
    for (uint32_t i = 0; i < capacity; i++) p->slots[i].fd = -1;
    if (backend == SERVER_POLL_PORTABLE) {
        p->polls = calloc(capacity, sizeof *p->polls);
        p->indices = calloc(capacity, sizeof *p->indices);
        if (!p->polls || !p->indices) { server_poller_free(p); return SERVER_NOMEM; }
    } else {
#ifdef __linux__
        p->fd = epoll_create1(EPOLL_CLOEXEC);
#elif defined(__APPLE__)
        p->fd = kqueue();
        if (p->fd >= 0 && fcntl(p->fd, F_SETFD, FD_CLOEXEC) < 0) { server_poller_free(p); return SERVER_IO; }
#endif
#if defined(__linux__) || defined(__APPLE__)
        if (p->fd < 0) { server_poller_free(p); return SERVER_IO; }
        p->ready = calloc(capacity, sizeof *p->ready);
        if (!p->ready) { server_poller_free(p); return SERVER_NOMEM; }
#endif
    }
    *out = p;
    return SERVER_OK;
}

void server_poller_remove(ServerPoller *p, uint32_t slot) {
    if (slot >= p->capacity) return;
    Registration *r = &p->slots[slot];
    if (r->fd < 0) return;
#ifdef __linux__
    if (p->backend == SERVER_POLL_EPOLL) (void)epoll_ctl(p->fd, EPOLL_CTL_DEL, r->fd, NULL);
#endif
#ifdef __APPLE__
    if (p->backend == SERVER_POLL_KQUEUE) {
        struct kevent change;
        EV_SET(&change, (uintptr_t)r->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        (void)kevent(p->fd, &change, 1, NULL, 0, NULL);
        EV_SET(&change, (uintptr_t)r->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        (void)kevent(p->fd, &change, 1, NULL, 0, NULL);
    }
#endif
    r->fd = -1;
    r->events = 0;
    r->token = 0;
}

ServerResult server_poller_set(ServerPoller *p, uint32_t slot, int fd, uint64_t generation, uint32_t events) {
    if (slot >= p->capacity || fd < 0 || !generation || (events & ~(SERVER_READ | SERVER_WRITE))) return SERVER_INVALID;
    Registration *r = &p->slots[slot];
    if (!events) { server_poller_remove(p, slot); return SERVER_OK; }
    bool same = r->fd == fd && r->generation == generation;
    if (same && r->events == events) return SERVER_OK;
    if (!same) {
        server_poller_remove(p, slot);
        if (p->serial == UINT64_MAX) return SERVER_FULL;
#ifdef __APPLE__
        if (p->backend == SERVER_POLL_KQUEUE && p->serial == UINTPTR_MAX) return SERVER_FULL;
#endif
        r->token = ++p->serial;
    }
    int rc = 0;
#ifdef __linux__
    if (p->backend == SERVER_POLL_EPOLL) {
        struct epoll_event e = { .events = (events & SERVER_READ ? EPOLLIN : 0) |
            (events & SERVER_WRITE ? EPOLLOUT : 0), .data = { .u64 = r->token } };
        rc = epoll_ctl(p->fd, same ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &e);
    }
#endif
#ifdef __APPLE__
    if (p->backend == SERVER_POLL_KQUEUE) {
        struct kevent changes[2];
        int n = 0;
        /* Do not add an unused filter: e.g. the wake pipe's read end
         * need not support EVFILT_WRITE, even as a disabled filter. */
        if ((events & SERVER_READ) || (same && (r->events & SERVER_READ))) {
            EV_SET(&changes[n], (uintptr_t)fd, EVFILT_READ,
                events & SERVER_READ ? EV_ADD | EV_ENABLE : EV_DELETE, 0, 0, (void *)(uintptr_t)r->token);
            n++;
        }
        if ((events & SERVER_WRITE) || (same && (r->events & SERVER_WRITE))) {
            EV_SET(&changes[n], (uintptr_t)fd, EVFILT_WRITE,
                events & SERVER_WRITE ? EV_ADD | EV_ENABLE : EV_DELETE, 0, 0, (void *)(uintptr_t)r->token);
            n++;
        }
        rc = kevent(p->fd, changes, n, NULL, 0, NULL);
    }
#endif
    r->fd = fd;
    if (rc < 0) { server_poller_remove(p, slot); return SERVER_IO; }
    r->generation = generation;
    r->events = events;
    return SERVER_OK;
}

int server_poller_wait(ServerPoller *p, ServerPollEvent *out, uint32_t max, int timeout_ms) {
    if (!out || !max) return 0;
    if (max > p->capacity) max = p->capacity;
    if (p->backend == SERVER_POLL_PORTABLE) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < p->capacity; i++) {
            Registration *r = &p->slots[i];
            if (r->fd < 0) continue;
            p->polls[n] = (struct pollfd){ .fd = r->fd,
                .events = (short)((r->events & SERVER_READ ? POLLIN : 0) | (r->events & SERVER_WRITE ? POLLOUT : 0)) };
            p->indices[n++] = i;
        }
        int ready = poll(p->polls, n, timeout_ms);
        if (ready < 0) return errno == EINTR ? 0 : -1;
        uint32_t count = 0;
        for (uint32_t i = 0; i < n && count < max; i++) {
            short ev = p->polls[i].revents;
            if (!ev) continue;
            uint32_t slot = p->indices[i];
            out[count++] = (ServerPollEvent){ slot, (ev & POLLIN ? SERVER_READ : 0) |
                (ev & POLLOUT ? SERVER_WRITE : 0) | (ev & (POLLHUP | POLLERR | POLLNVAL) ? SERVER_END : 0),
                p->slots[slot].generation };
        }
        return (int)count;
    }
    int n = -1;
#ifdef __linux__
    n = epoll_wait(p->fd, p->ready, (int)max, timeout_ms);
#elif defined(__APPLE__)
    struct timespec timeout = { .tv_sec = timeout_ms < 0 ? 0 : timeout_ms / 1000,
        .tv_nsec = timeout_ms < 0 ? 0 : (timeout_ms % 1000) * 1000000L };
    n = kevent(p->fd, NULL, 0, p->ready, (int)max, timeout_ms < 0 ? NULL : &timeout);
#endif
    if (n < 0) return errno == EINTR ? 0 : -1;
    int count = 0;
    for (int i = 0; i < n; i++) {
        uint64_t token = 0;
        uint32_t events = 0;
#ifdef __linux__
        token = p->ready[i].data.u64;
        uint32_t ev = p->ready[i].events;
        events = (ev & EPOLLIN ? SERVER_READ : 0) | (ev & EPOLLOUT ? SERVER_WRITE : 0) |
            (ev & (EPOLLHUP | EPOLLERR) ? SERVER_END : 0);
#elif defined(__APPLE__)
        token = (uint64_t)(uintptr_t)p->ready[i].udata;
        events = (p->ready[i].filter == EVFILT_READ ? SERVER_READ : SERVER_WRITE) |
            (p->ready[i].flags & (EV_EOF | EV_ERROR) ? SERVER_END : 0);
#endif
        /* Tokens are never reused. A slot/fd replacement cannot make an
         * already queued readiness notification name the new connection. */
        for (uint32_t slot = 0; slot < p->capacity; slot++) {
            Registration *r = &p->slots[slot];
            if (r->fd >= 0 && r->token == token) {
                out[count++] = (ServerPollEvent){ slot, events, r->generation };
                break;
            }
        }
    }
    return count;
}

ServerPollBackend server_poller_backend(const ServerPoller *p) { return p->backend; }
void server_poller_free(ServerPoller *p) {
    if (!p) return;
    if (p->fd >= 0) close(p->fd);
    free(p->slots); free(p->polls); free(p->indices);
#if defined(__linux__) || defined(__APPLE__)
    free(p->ready);
#endif
    free(p);
}
