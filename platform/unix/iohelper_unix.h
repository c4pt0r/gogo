/* The I/O helper on a POSIX host (iohelper.h): one pthread running jobs in
 * submission order, for gogo-sim's --io-helper thread and the tests. A
 * helper made with io_unix_init answers start / submit / drain through
 * io_unix_helper's table. */
#ifndef GOGO_IOHELPER_UNIX_H
#define GOGO_IOHELPER_UNIX_H

#include "iohelper.h"
#include <pthread.h>

typedef struct IoUnix {
    pthread_mutex_t mu;
    pthread_cond_t work, idle;
    pthread_t th;
    IoJob *head, *tail;
    uint32_t pending;          /* submitted, not DONE yet */
    bool running, stop;
    /* Tests: start fails while start_fails > 0 (each try counts down). */
    int start_fails;
    uint32_t delay_us;         /* every job sleeps this long first (a slow card, an ECDHE) */
    void (*wake)(void *ctx);   /* after each job, from the helper thread */
    void *wake_ctx;
    /* Counters (under mu). */
    uint64_t jobs, max_us;
    IoHelper table;
} IoUnix;

/* Sets u up (no thread yet: start makes it). wake (may be NULL) is called
 * after every job. */
void io_unix_init(IoUnix *u, void (*wake)(void *ctx), void *wake_ctx, uint32_t delay_us);
/* u's IoHelper table. */
const IoHelper *io_unix_helper(IoUnix *u);
/* A job is queued or running. */
bool io_unix_busy(IoUnix *u);
/* Drains, stops and joins the thread; u may be initialised again. */
void io_unix_free(IoUnix *u);

#endif
