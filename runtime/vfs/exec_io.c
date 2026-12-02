/* A VfsExecutor over a board's I/O helper (vfs.h "Non-blocking execution",
 * runtime/vm/iohelper.h; docs/plans/2026-12-02-board-async-design.md 6.2):
 * the firmware's asynchronous /sd and gogo-sim's.
 *
 * Memory: a fixed pool of VFS_IO_BLOCKS request blocks, allocated together
 * the first time a request is submitted (right after the helper is
 * started) and kept until detach. On a board every VM allocation is
 * internal heap (no reserved arena), so one block allocated once, instead
 * of a buffer per call, keeps the ~40 KB free from fragmenting. A block
 * holds the job, the request and an area that takes either the data of a
 * write piece or a result (VFS_READ_MAX + the VfsRes header). When every
 * block is busy, submit says VFS_X_AGAIN and the call waits in B_FS's
 * owner-side FIFO.
 *
 * Threads: every executor callback runs on the VM thread, except run (the
 * helper) and file_alloc / file_free (malloc: any thread). A block is
 * reused only after its job is DONE (acquire). */
#include "vfs_int.h"

#if GOGO_FS_ASYNC
#include "actor.h"
#include "iohelper.h"
#include <stdlib.h>
#include <string.h>
#if defined(ESP_PLATFORM)
#include "esp_timer.h"
#else
#include <time.h>
#endif

#ifndef VFS_IO_BLOCKS
#define VFS_IO_BLOCKS 1u
#endif
#ifndef VFS_IO_GATHER_MAX
#define VFS_IO_GATHER_MAX (64u * 1024u)
#endif
/* Every request B_FS sends fits a block: a write piece, a Read, a ReadFile
 * or ReadDir piece, with the result header. */
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define AREA ((uint32_t)MAX2(MAX2((uint32_t)VFS_CHUNK, (uint32_t)VFS_READ_MAX), MAX2((uint32_t)RF_FIRST, (uint32_t)DIR_PIECE)) + \
              (uint32_t)sizeof(VfsRes) + 8u)

typedef struct Blk {
    IoJob job;                     /* first: the job is the block */
    struct VfsIo *x;
    uint8_t busy, taken, cancelled, ran;
    uint64_t cookie, ticket;
    uint32_t n, cap, outn;
    VfsReq req;
    uint8_t area[AREA];            /* the data (n bytes), then the result (cap bytes) */
} Blk;

typedef struct VfsIo {
    VfsExecutor ex;
    Vm *vm;
    const IoHelper *io;
    Blk *pool;                     /* VFS_IO_BLOCKS, NULL until the first submit */
    uint64_t tickets;
    uint32_t charged;
    VfsAsyncStats stats;
} VfsIo;

static void run(IoJob *j) {
    Blk *b = (Blk *)(void *)j;
    b->outn = vfs_exec(&b->req, b->area, b->n, b->area + b->n, b->cap);
    b->ran = 1;
}

/* A block whose job is DONE and whose request nobody will take: back to
 * the pool. */
static void reclaim(Blk *b) {
    vfs_req_release(&b->req, b->ran);
    b->busy = b->taken = b->cancelled = 0;
}

static int x_submit(void *ctx, const VfsReq *req, const uint8_t *data, uint32_t n, uint32_t cap, uint64_t cookie,
                    uint64_t *ticket) {
    VfsIo *x = ctx;
    if (n + cap > AREA) return VFS_X_NOMEM;
    /* The helper first (then the pool), on every request: a start that
     * failed (no memory) is tried again; cheap once the helper runs. Jobs
     * run inline only while none has ever started, so the medium keeps one
     * caller at a time. */
    (void)io_start(x->io);
    if (!x->pool) {
        x->pool = vm_chunk_alloc(x->vm, VFS_IO_BLOCKS * sizeof(Blk));
        if (!x->pool) return VFS_X_NOMEM;
        memset(x->pool, 0, VFS_IO_BLOCKS * sizeof(Blk));
    }
    Blk *b = NULL;
    for (uint32_t i = 0; i < VFS_IO_BLOCKS; i++) {
        Blk *c = &x->pool[i];
        if (c->busy && c->cancelled && io_job_done(&c->job)) reclaim(c);
        if (!c->busy && !b) b = c;
    }
    if (!b) return VFS_X_AGAIN;
    memset(b, 0, offsetof(Blk, area));
    b->x = x;
    b->busy = 1;
    b->req = *req;
    b->n = n;
    b->cap = cap;
    b->cookie = cookie;
    b->ticket = *ticket = ++x->tickets;
    if (n) memcpy(b->area, data, n);
    io_job_init(&b->job, run);
    io_submit(x->io, &b->job);   /* without a running helper it runs here, now */
    return VFS_X_OK;
}

static void x_cancel(void *ctx, uint64_t ticket) {
    VfsIo *x = ctx;
    for (uint32_t i = 0; x->pool && i < VFS_IO_BLOCKS; i++) {
        Blk *b = &x->pool[i];
        if (!b->busy || b->ticket != ticket) continue;
        io_job_cancel(&b->job);
        b->cancelled = 1;
        if (io_job_done(&b->job)) reclaim(b);
    }
}

/* The finished block with the lowest ticket (completion order = submission
 * order), reclaiming cancelled ones on the way. */
static Blk *next_done(VfsIo *x) {
    Blk *best = NULL;
    for (uint32_t i = 0; x->pool && i < VFS_IO_BLOCKS; i++) {
        Blk *b = &x->pool[i];
        if (!b->busy || b->taken || !io_job_done(&b->job)) continue;
        if (b->cancelled) { reclaim(b); continue; }
        if (!best || b->ticket < best->ticket) best = b;
    }
    return best;
}

static bool x_ready(void *ctx) { return next_done(ctx) != NULL; }

static void *x_take(void *ctx, uint64_t *cookie, uint64_t *ticket, const uint8_t **out, uint32_t *n, bool *ran) {
    Blk *b = next_done(ctx);
    if (!b) return NULL;
    b->taken = 1;
    *cookie = b->cookie;
    *ticket = b->ticket;
    *ran = b->ran;
    *out = b->area + b->n;
    *n = b->ran ? b->outn : 0;
    return b;
}

static void x_done(void *ctx, void *completion) {
    (void)ctx;
    reclaim(completion);
}

static bool x_charge(void *ctx, size_t bytes) {
    VfsIo *x = ctx;
    if (bytes > VFS_IO_GATHER_MAX - x->charged) return false;
    x->charged += (uint32_t)bytes;
    return true;
}
static void x_uncharge(void *ctx, size_t bytes) {
    VfsIo *x = ctx;
    x->charged = bytes > x->charged ? 0 : x->charged - (uint32_t)bytes;
}

static uint64_t x_now_us(void) {
#if defined(ESP_PLATFORM)
    return (uint64_t)esp_timer_get_time();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

static void *x_file_alloc(size_t n) { return malloc(n); }
static void x_file_free(void *p) { free(p); }

bool vfs_io_attach(Vm *vm, const IoHelper *io, uint32_t slots, uint32_t file_cap) {
    VfsState *st = vm->vfs;
    if (!st || st->as) return false;
    VfsIo *x = vm_chunk_alloc(vm, sizeof *x);
    if (!x) return false;
    memset(x, 0, sizeof *x);
    x->vm = vm;
    x->io = io;
    x->ex = (VfsExecutor){ .ctx = x, .submit = x_submit, .cancel = x_cancel, .ready = x_ready, .take = x_take,
                           .done = x_done, .charge = x_charge, .uncharge = x_uncharge, .now_us = x_now_us,
                           .file_alloc = x_file_alloc, .file_free = x_file_free };
    if (!vfs_async_attach(vm, &x->ex, slots, 0, &x->stats)) {
        vm_chunk_free(vm, x, sizeof *x);
        return false;
    }
    st->file_cap = (uint8_t)file_cap;
    st->io_exec = x;
    return true;
}

const VfsAsyncStats *vfs_io_stats(const Vm *vm) {
    const VfsIo *x = vm->vfs ? vm->vfs->io_exec : NULL;
    return x ? &x->stats : NULL;
}

void vfs_io_detach(Vm *vm) {
    VfsState *st = vm->vfs;
    VfsIo *x = st ? st->io_exec : NULL;
    if (!x) return;
    io_drain(x->io);                 /* no job may outlive its block */
    vfs_async_detach(vm);
    io_drain(x->io);                 /* what detach sent (a WriteFile's abort, closes) */
    for (uint32_t i = 0; x->pool && i < VFS_IO_BLOCKS; i++)
        if (x->pool[i].busy) reclaim(&x->pool[i]);
    if (x->pool) vm_chunk_free(vm, x->pool, VFS_IO_BLOCKS * sizeof(Blk));
    st->io_exec = NULL;
    st->file_cap = 0;
    vm_chunk_free(vm, x, sizeof *x);
}

bool vfs_io_attach_board(Vm *vm) {
    const VmBoard *b = vm->board;
    if (!vm->vfs || !b || !b->io) return false;
    bool any = false;
    for (const VmMount *const *m = b->mounts; m && *m; m++) any |= (*m)->be && ((*m)->flags & VM_MOUNT_ASYNC);
    return any && vfs_io_attach(vm, b->io, VFS_IO_SLOTS, GOGO_FS_MAX_OPEN);
}
#else
typedef int vfs_exec_io_unused;   /* ISO C: a translation unit declares something */
#endif
