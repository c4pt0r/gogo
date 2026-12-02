/* The I/O helper (docs/plans/2026-12-02-board-async-design.md, section 5):
 * one thread or task beside the VM that runs slow work handed over by the
 * VM thread (a gogo/fs request on an asynchronous mount, the TLS
 * ClientKeyExchange step, a BLE radio start or stop), one job at a time,
 * in submission order. Header only: it names no VM code (VmBoard.io in
 * host.h points at one).
 *
 * Rules:
 *  - A job lives in its user's memory. The helper allocates nothing per
 *    job and never touches the VM.
 *  - The VM thread submits (io_submit) and polls io_job_done() from its
 *    own event source; the helper wakes the VM (the host's wake) after
 *    every job.
 *  - The helper's release store of IOJ_DONE is its last access to the job:
 *    it writes j->us and unlinks j->next before it, and never reads or
 *    writes the job afterwards; the VM thread may free it at once.
 *  - A running job is never interrupted. cancel (set by the VM thread)
 *    lets a job that has not started skip its work: run() is not called,
 *    the job still becomes DONE.
 *  - One FIFO: a job waits for every job before it (head-of-line
 *    blocking; a BLE stop may take 2 s). */
#ifndef GOGO_IOHELPER_H
#define GOGO_IOHELPER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum { IOJ_IDLE = 0, IOJ_QUEUED = 1, IOJ_RUNNING = 2, IOJ_DONE = 3 };

typedef struct IoJob {
    struct IoJob *next;            /* the helper's queue */
    void (*run)(struct IoJob *j);  /* on the helper (or inline on the VM thread) */
    uint32_t state;                /* IOJ_*; atomic, DONE is a release store */
    uint32_t cancel;               /* atomic; set by the VM side before the job starts: skip run() */
    uint32_t us;                   /* how long run() took (0 when run inline) */
} IoJob;

typedef struct IoHelper {
    void *ctx;
    /* VM thread: make sure the helper runs (creates it the first time).
     * 0 running; -1 it could not be created: jobs run inline until a later
     * start succeeds. */
    int (*start)(void *ctx);
    /* VM thread: queue j. 0 queued; -1 no helper running (nothing done:
     * the caller runs j itself; io_submit does). */
    int (*submit)(void *ctx, IoJob *j);
    /* VM thread: wait until no job is queued or running. */
    void (*drain)(void *ctx);
} IoHelper;

static inline void io_job_init(IoJob *j, void (*run)(IoJob *j)) {
    j->next = NULL;
    j->run = run;
    j->state = IOJ_IDLE;
    j->cancel = 0;
    j->us = 0;
}

static inline uint32_t io_job_state(const IoJob *j) { return __atomic_load_n(&j->state, __ATOMIC_ACQUIRE); }
static inline bool io_job_done(const IoJob *j) { return io_job_state(j) == IOJ_DONE; }
/* Busy: submitted and not DONE yet. */
static inline bool io_job_busy(const IoJob *j) {
    uint32_t s = io_job_state(j);
    return s == IOJ_QUEUED || s == IOJ_RUNNING;
}
static inline void io_job_cancel(IoJob *j) { __atomic_store_n(&j->cancel, 1u, __ATOMIC_RELEASE); }

/* VM thread: queue j on io; without a running helper (io NULL, or its
 * submit refuses), run it here, now: j is DONE when this returns. */
static inline void io_submit(const IoHelper *io, IoJob *j) {
    j->next = NULL;
    j->us = 0;
    __atomic_store_n(&j->cancel, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&j->state, (uint32_t)IOJ_QUEUED, __ATOMIC_RELEASE);
    if (io && io->submit(io->ctx, j) == 0) return;
    j->run(j);
    __atomic_store_n(&j->state, (uint32_t)IOJ_DONE, __ATOMIC_RELEASE);
}

/* io->start when there is a helper; -1 without one. */
static inline int io_start(const IoHelper *io) { return io && io->start ? io->start(io->ctx) : -1; }
static inline void io_drain(const IoHelper *io) { if (io && io->drain) io->drain(io->ctx); }

#endif
