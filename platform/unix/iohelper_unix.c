/* The I/O helper on a POSIX host (iohelper_unix.h). */
#define _POSIX_C_SOURCE 200809L
#include "iohelper_unix.h"
#include <string.h>
#include <time.h>

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void *loop(void *arg) {
    IoUnix *u = arg;
    pthread_mutex_lock(&u->mu);
    for (;;) {
        while (!u->head && !u->stop) pthread_cond_wait(&u->work, &u->mu);
        if (!u->head) break;                       /* stopping, nothing left */
        IoJob *j = u->head;
        u->head = j->next;
        if (!u->head) u->tail = NULL;
        j->next = NULL;
        uint32_t delay = u->delay_us;
        pthread_mutex_unlock(&u->mu);
        __atomic_store_n(&j->state, (uint32_t)IOJ_RUNNING, __ATOMIC_RELAXED);
        uint64_t t0 = mono_us();
        if (!__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE)) {
            if (delay) {
                struct timespec ts = { (time_t)(delay / 1000000u), (long)(delay % 1000000u) * 1000L };
                nanosleep(&ts, NULL);
            }
            j->run(j);
        }
        uint64_t us = mono_us() - t0;
        j->us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        /* The last access to j: the VM thread may free it from here on. */
        __atomic_store_n(&j->state, (uint32_t)IOJ_DONE, __ATOMIC_RELEASE);
        if (u->wake) u->wake(u->wake_ctx);
        pthread_mutex_lock(&u->mu);
        u->jobs++;
        if (us > u->max_us) u->max_us = us;
        u->pending--;
        if (!u->pending) pthread_cond_broadcast(&u->idle);
    }
    pthread_mutex_unlock(&u->mu);
    return NULL;
}

static int u_start(void *ctx) {
    IoUnix *u = ctx;
    pthread_mutex_lock(&u->mu);
    int r = 0;
    if (!u->running) {
        if (u->start_fails > 0) { u->start_fails--; r = -1; }
        else if (pthread_create(&u->th, NULL, loop, u) != 0) r = -1;
        else u->running = true;
    }
    pthread_mutex_unlock(&u->mu);
    return r;
}

static int u_submit(void *ctx, IoJob *j) {
    IoUnix *u = ctx;
    pthread_mutex_lock(&u->mu);
    if (!u->running || u->stop) { pthread_mutex_unlock(&u->mu); return -1; }
    j->next = NULL;
    if (u->tail) u->tail->next = j; else u->head = j;
    u->tail = j;
    u->pending++;
    pthread_cond_signal(&u->work);
    pthread_mutex_unlock(&u->mu);
    return 0;
}

static void u_drain(void *ctx) {
    IoUnix *u = ctx;
    pthread_mutex_lock(&u->mu);
    while (u->pending) pthread_cond_wait(&u->idle, &u->mu);
    pthread_mutex_unlock(&u->mu);
}

void io_unix_init(IoUnix *u, void (*wake)(void *ctx), void *wake_ctx, uint32_t delay_us) {
    memset(u, 0, sizeof *u);
    pthread_mutex_init(&u->mu, NULL);
    pthread_cond_init(&u->work, NULL);
    pthread_cond_init(&u->idle, NULL);
    u->wake = wake;
    u->wake_ctx = wake_ctx;
    u->delay_us = delay_us;
    u->table = (IoHelper){ .ctx = u, .start = u_start, .submit = u_submit, .drain = u_drain };
}

const IoHelper *io_unix_helper(IoUnix *u) { return &u->table; }

bool io_unix_busy(IoUnix *u) {
    pthread_mutex_lock(&u->mu);
    bool busy = u->pending != 0;
    pthread_mutex_unlock(&u->mu);
    return busy;
}

void io_unix_free(IoUnix *u) {
    u_drain(u);
    pthread_mutex_lock(&u->mu);
    bool joined = u->running;
    u->stop = true;
    pthread_cond_broadcast(&u->work);
    pthread_mutex_unlock(&u->mu);
    if (joined) pthread_join(u->th, NULL);
    pthread_cond_destroy(&u->idle);
    pthread_cond_destroy(&u->work);
    pthread_mutex_destroy(&u->mu);
    memset(u, 0, sizeof *u);
}
