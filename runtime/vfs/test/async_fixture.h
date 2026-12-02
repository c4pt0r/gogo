/* Non-blocking B_FS in tests (GOGO_FS_ASYNC builds): the server's blocking
 * pool and fs executor (runtime/server/) behind a VM, and a gate backend
 * that wraps another VfsBackend so a test can hold, delay or fail its
 * calls. */
#ifndef GOGO_ASYNC_FIXTURE_H
#define GOGO_ASYNC_FIXTURE_H
#if GOGO_FS_ASYNC
#include "vfs_int.h"
#include "actor.h"
#include "blocking.h"

/* The pool every attached VM shares (replaced by afx_pool). */
typedef struct AfxPool {
    uint32_t threads, queue, client_tasks, client_threads;
    size_t max_bytes;
    /* Optional budget: charge refuses once used + bytes > limit. */
    bool budget;
    size_t budget_limit;
} AfxPool;
void afx_pool(const AfxPool *config);   /* NULL: 2 threads, roomy */
ServerBlockingPool *afx_pool_get(void);
size_t afx_budget_used(void);
void afx_budget_limit(size_t limit);

/* vm->vfs set (vfs_init done): B_FS of vm goes through a new pool client. */
void afx_attach(Vm *vm, uint32_t max_open, uint32_t timeout_ms);
void afx_detach(Vm *vm);   /* no-op if not attached */
VfsAsyncStats *afx_stats(void);
/* TEST_FS_BOARD built with $GOGO_TEST_IO=step: no helper thread. */
bool afx_board_step(void);
/* TEST_FS_BOARD: vm's IoUnix (iohelper_unix.h), or NULL. */
void *afx_board_io(Vm *vm);

/* Runs vm's fs source until a is woken (true) or ms pass (false); a is
 * then off the run queue and WAITING again (a test drives it by hand). */
bool afx_pump(Vm *vm, Actor *a, uint32_t ms);
/* Until nothing is in flight, queued or pending close. */
void afx_settle(Vm *vm);
/* vm->fs_builtin, run again after each park until it is done. */
uint32_t afx_call(Vm *vm, Actor *a, uint32_t ra, uint32_t rb, uint32_t rc, uint32_t nregs);

/* ---- the gate backend ---- */
enum { GATE_OPEN, GATE_READ, GATE_WRITE, GATE_SYNC, GATE_SIZE, GATE_CLOSE, GATE_STAT, GATE_READDIR, GATE_MKDIR,
       GATE_REMOVE, GATE_RENAME, GATE_USAGE, GATE_WRITEAT, GATE_OPS };
typedef struct Gate Gate;
/* Wraps inner (called one at a time: it need not be thread-safe). */
Gate *gate_new(const VfsBackend *inner, void *inner_ctx, const VfsBackendAt *inner_at);
void gate_free(Gate *g);
const VfsBackend *gate_backend(Gate *g);
const VfsBackendAt *gate_at(Gate *g);
void gate_hold(Gate *g, bool hold);          /* hold: every call waits at the gate */
int gate_entered(Gate *g);                   /* calls that reached the gate (held or not) */
bool gate_wait_entered(Gate *g, int n, uint32_t ms);
void gate_delay(Gate *g, uint32_t us);       /* every call sleeps first */
void gate_fail(Gate *g, int op, int after, int err);   /* op's call number after+1 on returns err */
int gate_calls(Gate *g, int op);
int gate_open_files(Gate *g);                /* opens that succeeded minus closes */
int gate_max_concurrent(Gate *g);            /* most calls inside the gate at once */
#endif
#endif
