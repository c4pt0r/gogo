#define _POSIX_C_SOURCE 200809L
#include "async_fixture.h"
#if GOGO_FS_ASYNC
#include "fs.h"
#include "port.h"
#include "test.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void sleep_us(uint32_t us) {
    struct timespec ts = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L };
    nanosleep(&ts, NULL);
}
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- pool ---- */

static ServerBlockingPool *pool;
static pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER;
static size_t bused, blimit = SIZE_MAX;
static bool b_charge(void *ctx, uint32_t client, size_t bytes) {
    (void)ctx; (void)client;
    pthread_mutex_lock(&bmu);
    bool ok = bytes <= blimit && bused <= blimit - bytes;
    if (ok) bused += bytes;
    pthread_mutex_unlock(&bmu);
    return ok;
}
static void b_uncharge(void *ctx, uint32_t client, size_t bytes) {
    (void)ctx; (void)client;
    pthread_mutex_lock(&bmu); bused -= bytes; pthread_mutex_unlock(&bmu);
}
size_t afx_budget_used(void) { pthread_mutex_lock(&bmu); size_t n = bused; pthread_mutex_unlock(&bmu); return n; }
void afx_budget_limit(size_t limit) { pthread_mutex_lock(&bmu); blimit = limit; pthread_mutex_unlock(&bmu); }

typedef struct Att { Vm *vm; VfsState *st; ServerFsClient *fc; } Att;
static Att atts[8];

void afx_pool(const AfxPool *c) {
    for (int i = 0; i < 8; i++) if (atts[i].vm) afx_detach(atts[i].vm);   /* their clients go first */
    if (pool) CHECK_EQ(server_blocking_free(pool, -1), 0);
    pool = NULL;
    ServerBlockingConfig cfg;
    server_blocking_defaults(&cfg);
    cfg.threads = c ? c->threads : 2;
    cfg.queue_capacity = c ? c->queue : 256;
    cfg.client_tasks = c ? c->client_tasks : 64;
    cfg.client_threads = c ? c->client_threads : cfg.threads;
    cfg.max_bytes = c ? c->max_bytes : 64u * 1024u * 1024u;
    cfg.max_input = cfg.max_output = SERVER_BLOCKING_MAX_IO;
    cfg.ops[SERVER_FS_OP] = (ServerBlockingOp){ .fn = server_fs_op, .release = server_fs_release };
    blimit = SIZE_MAX;
    if (c && c->budget) {
        blimit = c->budget_limit;
        cfg.charge = b_charge; cfg.uncharge = b_uncharge;
    }
    CHECK_EQ(server_blocking_new(&cfg, &pool), SERVER_OK);
}
ServerBlockingPool *afx_pool_get(void) { if (!pool) afx_pool(NULL); return pool; }

/* ---- attachment ---- */

static pthread_mutex_t wmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wcv = PTHREAD_COND_INITIALIZER;
static uint64_t wakes;
static void on_wake(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&wmu); wakes++; pthread_cond_broadcast(&wcv); pthread_mutex_unlock(&wmu);
}
/* Waits up to ms for a wake after `seen`; returns the count now. */
static uint64_t wait_wake(uint64_t seen, uint32_t ms) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += (long)ms * 1000000L;
    while (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&wmu);
    while (wakes == seen && pthread_cond_timedwait(&wcv, &wmu, &until) == 0) {}
    uint64_t n = wakes;
    pthread_mutex_unlock(&wmu);
    return n;
}
static uint64_t wake_count(void) { pthread_mutex_lock(&wmu); uint64_t n = wakes; pthread_mutex_unlock(&wmu); return n; }

static uint64_t generation __attribute__((unused));
static VfsAsyncStats stats;
#if !TEST_FS_BOARD
VfsAsyncStats *afx_stats(void) { return &stats; }
#endif

#if TEST_FS_BOARD
/* The board profile (make test-vfs-board): the board executor (exec_io.c)
 * over the unix I/O helper: a thread, or none ($GOGO_TEST_IO=step: every
 * request runs on the VM thread, the caller still parks once). The slot
 * table is VFS_IO_SLOTS with the board's GOGO_FS_MAX_OPEN files; the
 * tests' max_open asks are for the server's table and are not used. */
#include "iohelper_unix.h"
static IoUnix io_units[8];
static bool step_mode(void) { const char *m = getenv("GOGO_TEST_IO"); return m && m[0] == 's'; }
bool afx_board_step(void) { return step_mode(); }
void *afx_board_io(Vm *vm) {
    for (int i = 0; i < 8; i++) if (atts[i].vm == vm) return &io_units[i];
    return NULL;
}
void afx_attach(Vm *vm, uint32_t max_open, uint32_t timeout_ms) {
    (void)max_open;
    CHECK_EQ(timeout_ms, 0u);                      /* boards have no fs timeout */
    afx_detach(vm);
    for (int i = 0; i < 8; i++) {
        if (atts[i].vm) continue;
        io_unix_init(&io_units[i], on_wake, NULL, 0);
        const IoHelper *io = step_mode() ? NULL : io_unix_helper(&io_units[i]);
        CHECK(vfs_io_attach(vm, io, VFS_IO_SLOTS, GOGO_FS_MAX_OPEN));
        atts[i] = (Att){ vm, vm->vfs, NULL };
        return;
    }
    CHECK(false);
}
void afx_detach(Vm *vm) {
    for (int i = 0; i < 8; i++) {
        if (atts[i].vm != vm) continue;
        vm->vfs = atts[i].st;
        vfs_io_detach(vm);
        io_unix_free(&io_units[i]);
        atts[i] = (Att){ NULL, NULL, NULL };
    }
}
VfsAsyncStats *afx_stats(void) {
    for (int i = 0; i < 8; i++) if (atts[i].vm) return (VfsAsyncStats *)(uintptr_t)vfs_io_stats(atts[i].vm);
    return &stats;
}
#else
bool afx_board_step(void) { return false; }
void afx_attach(Vm *vm, uint32_t max_open, uint32_t timeout_ms) {
    afx_detach(vm);
    ServerBlockingClient *cl;
    CHECK_EQ(server_blocking_client_new(afx_pool_get(), 1, ++generation, on_wake, NULL, &cl), SERVER_OK);
    ServerFsClient *fc = server_fs_client_new(cl, NULL);
    CHECK(fc != NULL);
    memset(&stats, 0, sizeof stats);
    CHECK(vfs_async_attach(vm, server_fs_executor(fc), max_open, timeout_ms, &stats));
    for (int i = 0; i < 8; i++) if (!atts[i].vm) { atts[i] = (Att){ vm, vm->vfs, fc }; return; }
    CHECK(false);
}
void afx_detach(Vm *vm) {
    for (int i = 0; i < 8; i++) {
        if (atts[i].vm != vm) continue;
        vm->vfs = atts[i].st;   /* a test may have reset the Vm since */
        if (vm->vfs->as) vfs_async_detach(vm);
        server_fs_client_free(atts[i].fc);
        atts[i] = (Att){ NULL, NULL, NULL };
    }
}
#endif

static void drain(Vm *vm) { port_drain(vm, vm_now(vm)); }

bool afx_pump(Vm *vm, Actor *a, uint32_t ms) {
    uint64_t until = now_ms() + ms, seen = wake_count();
    for (;;) {
        drain(vm);
        if (a->state == A_RUNNABLE) {
            /* drop it from the run queue: the test runs it by hand */
            Actor *keep[64]; int n = 0, i;
            Actor *x;
            while ((x = runq_pop(vm))) if (x != a && n < 64) keep[n++] = x;
            for (i = 0; i < n; i++) runq_push(vm, keep[i]);
            a->state = A_WAITING;
            return true;
        }
        if (now_ms() >= until) return false;
        seen = wait_wake(seen, 1);
    }
}

void afx_settle(Vm *vm) {
    uint64_t until = now_ms() + 10000, seen = wake_count();
    while (!vfs_async_idle(vm)) {
        drain(vm);
        if (vfs_async_idle(vm)) break;
        CHECK(now_ms() < until);
        if (now_ms() >= until) return;
        seen = wait_wake(seen, 1);
    }
    Actor *x;
    while ((x = runq_pop(vm))) x->state = A_WAITING;
}

uint32_t afx_call(Vm *vm, Actor *a, uint32_t ra, uint32_t rb, uint32_t rc, uint32_t nregs) {
    uint32_t r = vm->fs_builtin(vm, a, ra, rb, rc, nregs);
    while (r == VM_BUILTIN_PARK) {
        CHECK(afx_pump(vm, a, 10000));
        r = vm->fs_builtin(vm, a, ra, rb, rc, nregs);
    }
    return r;
}

/* ---- the gate backend ---- */

struct Gate {
    VfsBackend be;
    VfsBackendAt at;
    const VfsBackend *in;
    void *ictx;
    const VfsBackendAt *iat;
    pthread_mutex_t mu, serial;
    pthread_cond_t cv;
    bool hold;
    int entered, inside, max_inside, open_files;
    uint32_t delay_us;
    int fail_op, fail_after, fail_err;
    int calls[GATE_OPS];
};

static int enter(Gate *g, int op) {
    pthread_mutex_lock(&g->mu);
    g->entered++;
    g->calls[op]++;
    int fail = op == g->fail_op && g->calls[op] == g->fail_after + 1 ? g->fail_err : 0;
    if (++g->inside > g->max_inside) g->max_inside = g->inside;
    pthread_cond_broadcast(&g->cv);
    while (g->hold) pthread_cond_wait(&g->cv, &g->mu);
    uint32_t d = g->delay_us;
    pthread_mutex_unlock(&g->mu);
    if (d) sleep_us(d);
    pthread_mutex_lock(&g->serial);
    return fail;
}
static int leave(Gate *g, int e) {
    pthread_mutex_unlock(&g->serial);
    pthread_mutex_lock(&g->mu); g->inside--; pthread_mutex_unlock(&g->mu);
    return e;
}
static void count_open(Gate *g, int n) { pthread_mutex_lock(&g->mu); g->open_files += n; pthread_mutex_unlock(&g->mu); }

static int g_open(void *c, void *f, const char *rel, int mode) {
    Gate *g = c; int e = enter(g, GATE_OPEN);
    if (!e && !(e = g->in->open(g->ictx, f, rel, mode))) count_open(g, 1);
    return leave(g, e);
}
static int g_read(void *c, void *f, uint8_t *b, uint32_t n, uint32_t *got) {
    Gate *g = c; int e = enter(g, GATE_READ); if (!e) e = g->in->read(g->ictx, f, b, n, got); return leave(g, e);
}
static int g_read_at(void *c, void *f, uint32_t off, uint8_t *b, uint32_t n, uint32_t *got) {
    Gate *g = c; int e = enter(g, GATE_READ); if (!e) e = g->iat->read_at(g->ictx, f, off, b, n, got); return leave(g, e);
}
static int g_write(void *c, void *f, const uint8_t *b, uint32_t n) {
    Gate *g = c; int e = enter(g, GATE_WRITE); if (!e) e = g->in->write(g->ictx, f, b, n); return leave(g, e);
}
static int g_sync(void *c, void *f) { Gate *g = c; int e = enter(g, GATE_SYNC); if (!e) e = g->in->sync(g->ictx, f); return leave(g, e); }
static int g_size(void *c, void *f, int32_t *o) {
    Gate *g = c; int e = enter(g, GATE_SIZE); if (!e) e = g->in->size(g->ictx, f, o); return leave(g, e);
}
static int g_close(void *c, void *f) {
    Gate *g = c; (void)enter(g, GATE_CLOSE);   /* a close always closes */
    int e = g->in->close(g->ictx, f);
    count_open(g, -1);
    return leave(g, e);
}
static int g_stat(void *c, const char *rel, int32_t *s, bool *d) {
    Gate *g = c; int e = enter(g, GATE_STAT); if (!e) e = g->in->stat(g->ictx, rel, s, d); return leave(g, e);
}
static int g_readdir(void *c, const char *rel, VfsDirCb cb, void *ctx) {
    Gate *g = c; int e = enter(g, GATE_READDIR); if (!e) e = g->in->readdir(g->ictx, rel, cb, ctx); return leave(g, e);
}
static int g_mkdir(void *c, const char *rel) { Gate *g = c; int e = enter(g, GATE_MKDIR); if (!e) e = g->in->mkdir(g->ictx, rel); return leave(g, e); }
static int g_remove(void *c, const char *rel) { Gate *g = c; int e = enter(g, GATE_REMOVE); if (!e) e = g->in->remove(g->ictx, rel); return leave(g, e); }
static int g_rename(void *c, const char *a, const char *b, bool r) {
    Gate *g = c; int e = enter(g, GATE_RENAME); if (!e) e = g->in->rename(g->ictx, a, b, r); return leave(g, e);
}
static int g_usage(void *c, int32_t *u, int32_t *t) {
    Gate *g = c; int e = enter(g, GATE_USAGE); if (!e) e = g->in->usage(g->ictx, u, t); return leave(g, e);
}
static int g_write_at(void *c, void *f, uint32_t off, const uint8_t *b, uint32_t n) {
    Gate *g = c; int e = enter(g, GATE_WRITEAT); if (!e) e = g->in->write_at(g->ictx, f, off, b, n); return leave(g, e);
}

Gate *gate_new(const VfsBackend *in, void *ictx, const VfsBackendAt *iat) {
    Gate *g = calloc(1, sizeof *g);
    CHECK(g != NULL);
    g->in = in; g->ictx = ictx; g->iat = iat; g->fail_op = -1;
    pthread_mutex_init(&g->mu, NULL); pthread_mutex_init(&g->serial, NULL); pthread_cond_init(&g->cv, NULL);
    g->be = (VfsBackend){ in->case_insensitive, g_open, g_read, g_write, g_sync, g_size, g_close, g_stat, g_readdir,
                          g_mkdir, g_remove, g_rename, g_usage, in->write_at ? g_write_at : NULL };
    g->at.read_at = iat && iat->read_at ? g_read_at : NULL;
    return g;
}
void gate_free(Gate *g) {
    if (!g) return;
    pthread_cond_destroy(&g->cv); pthread_mutex_destroy(&g->serial); pthread_mutex_destroy(&g->mu);
    free(g);
}
const VfsBackend *gate_backend(Gate *g) { return &g->be; }
const VfsBackendAt *gate_at(Gate *g) { return g->at.read_at ? &g->at : NULL; }
void gate_hold(Gate *g, bool hold) {
    pthread_mutex_lock(&g->mu); g->hold = hold; pthread_cond_broadcast(&g->cv); pthread_mutex_unlock(&g->mu);
}
int gate_entered(Gate *g) { pthread_mutex_lock(&g->mu); int n = g->entered; pthread_mutex_unlock(&g->mu); return n; }
bool gate_wait_entered(Gate *g, int n, uint32_t ms) {
    uint64_t until = now_ms() + ms;
    while (gate_entered(g) < n) { if (now_ms() >= until) return false; sleep_us(200); }
    return true;
}
void gate_delay(Gate *g, uint32_t us) { pthread_mutex_lock(&g->mu); g->delay_us = us; pthread_mutex_unlock(&g->mu); }
void gate_fail(Gate *g, int op, int after, int err) {
    pthread_mutex_lock(&g->mu); g->fail_op = op; g->fail_after = g->calls[op] + after; g->fail_err = err; pthread_mutex_unlock(&g->mu);
}
int gate_calls(Gate *g, int op) { pthread_mutex_lock(&g->mu); int n = g->calls[op]; pthread_mutex_unlock(&g->mu); return n; }
int gate_open_files(Gate *g) { pthread_mutex_lock(&g->mu); int n = g->open_files; pthread_mutex_unlock(&g->mu); return n; }
int gate_max_concurrent(Gate *g) { pthread_mutex_lock(&g->mu); int n = g->max_inside; pthread_mutex_unlock(&g->mu); return n; }
#else
typedef int async_fixture_unused;
#endif
