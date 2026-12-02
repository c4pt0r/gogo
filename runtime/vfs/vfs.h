/* vfs: path rules, mounts, a fixed slot table. Pure C99, no malloc, no VM
 * types. Backends (LittleFS, FatFs, unix directory, test memfs) register
 * through vfs_mount; paths are (ptr, len) pairs, never NUL-terminated. */
#ifndef GOGO_VFS_H
#define GOGO_VFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../include/gogo_errors.h"

#ifndef GOGO_FS_MAX_OPEN
#define GOGO_FS_MAX_OPEN 4u
#endif
#ifndef GOGO_FS_SLOT_BYTES
#define GOGO_FS_SLOT_BYTES 64u      /* opaque backend per-file storage */
#endif

#define VFS_MAX_MOUNTS 2u
#define VFS_PATH_MAX 96u
#define VFS_NAME_MAX 32u

enum { VFS_READ = 0, VFS_WRITE = 1, VFS_APPEND = 2 };

/* B_FS op codes (its first argument). */
enum {
    FS_OPEN = 0, FS_READ = 1, FS_WRITE = 2, FS_SYNC = 3, FS_SIZE = 4, FS_READFILE = 5,
    FS_WRITEFILE = 6, FS_STAT = 7, FS_READDIR = 8, FS_MKDIR = 9, FS_REMOVE = 10,
    FS_RENAME = 11, FS_USAGE = 12, FS_WRITEAT = 13,
    FS_OPENERR = 14   /* (15.4) -> code: vm->open_err, why the last refused port open failed
                         (port.Open); answered by the VM itself (VM_FS_OPENERR, interp.c) */
};

/* Most bytes one File.Read returns. */
#define VFS_READ_MAX 4096

typedef int (*VfsDirCb)(void *ctx, const char *name, bool is_dir);

/* Every function returns an error code: GOGO_E_OK or another shared code
 * (gogo_errors.h; fs.Err has the same numbers); `ctx` is the be_ctx given to vfs_mount
 * (one backend table can serve several media). `rel` is the path after the mount
 * prefix ("/" for the root, NUL-terminated); `f` points at the slot's
 * pointer-aligned GOGO_FS_SLOT_BYTES of storage. open leaves f unused on
 * failure. rename(replace=true) may return GOGO_E_EXISTS when the medium
 * cannot replace atomically; vfs then removes the target and retries.
 *
 * Contract every backend (LittleFS, FatFs, unix directory, memfs) obeys:
 *  - readdir: names only, never "." or ".."; when the callback returns
 *    non-zero the walk stops and readdir still returns GOGO_E_OK.
 *  - size(f) describes the open handle (fstat on the fd), not the path.
 *  - rename(from, to, replace=false) returns GOGO_E_EXISTS if `to` exists
 *    (POSIX rename replaces, so check first); replace=true replaces.
 *  - remove of a non-empty directory returns GOGO_E_NOTEMPTY (rmdir
 *    semantics); remove of a file or an empty directory returns GOGO_E_OK.
 *  - write_at(f, off, buf, n) overwrites bytes already in the file (vfs
 *    checked off + n <= size and the Write mode): it never extends the
 *    file, and it leaves the position where the next write() goes (the end
 *    of the file) alone. It needs no new space on FAT and one block on
 *    LittleFS.
 *  - errors map: not found -> NOTFOUND, exists -> EXISTS, no space ->
 *    NOSPACE, is a directory -> ISDIR, not a directory -> NOTDIR, not
 *    empty -> NOTEMPTY, anything else -> IO. */
typedef struct VfsBackend {
    /* A FAT-like medium: names compare ignoring case (the slot hash is
     * lower-cased), and a Write open (create or truncate) of a path that is
     * open for reading is Busy, because FatFs would free the clusters under
     * the reader's handle (it could then read another file's data). Append
     * and Read opens are not affected. */
    bool case_insensitive;
    int (*open)(void *ctx, void *f, const char *rel, int mode);
    int (*read)(void *ctx, void *f, uint8_t *buf, uint32_t n, uint32_t *got);
    int (*write)(void *ctx, void *f, const uint8_t *buf, uint32_t n);
    int (*sync)(void *ctx, void *f);
    int (*size)(void *ctx, void *f, int32_t *out);
    int (*close)(void *ctx, void *f);
    int (*stat)(void *ctx, const char *rel, int32_t *size, bool *is_dir);
    int (*readdir)(void *ctx, const char *rel, VfsDirCb cb, void *cb_ctx);
    int (*mkdir)(void *ctx, const char *rel);
    int (*remove)(void *ctx, const char *rel);
    int (*rename)(void *ctx, const char *from, const char *to, bool replace);
    int (*usage)(void *ctx, int32_t *used, int32_t *total);
    int (*write_at)(void *ctx, void *f, uint32_t off, const uint8_t *buf, uint32_t n);
} VfsBackend;

/* Positioned reads for a mount (Read and ReadFile track their offset on
 * the owner in non-blocking builds, so a result that no longer fits the caller leaves nothing
 * consumed). NULL for a backend without: its reads are then sequential. */
typedef struct VfsBackendAt {
    int (*read_at)(void *ctx, void *f, uint32_t off, uint8_t *buf, uint32_t n, uint32_t *got);
} VfsBackendAt;

/* One instance's mounts and open-file slots (vfs_int.h; VFS_STATE_BYTES).
 * Zeroed storage (a static) is an empty state; so is one after vfs_reset.
 * Every call below runs on the thread that owns the Vm it is attached to. */
typedef struct VfsState VfsState;
uint32_t vfs_state_bytes(void);                            /* sizeof(VfsState) */

/* prefix outlives the mount; be_ctx is passed to every op of b. */
bool vfs_mount(VfsState *st, const char *prefix, const VfsBackend *b, void *be_ctx);
void vfs_reset(VfsState *st);                              /* drop mounts and slots (no backend close) */

int vfs_open(VfsState *st, const char *p, uint32_t len, int mode, int *slot);
int vfs_read(VfsState *st, int slot, uint8_t *buf, uint32_t n, uint32_t *got);
int vfs_write(VfsState *st, int slot, const uint8_t *p, uint32_t n);
/* Overwrites n bytes at off in a file opened VFS_WRITE (GOGO_E_CLOSED for a
 * Read or Append open or a free slot); GOGO_E_BADPATH if off + n is past the
 * end of the file (it is never extended); GOGO_E_IO if the backend has no
 * write_at. */
int vfs_write_at(VfsState *st, int slot, uint32_t off, const uint8_t *p, uint32_t n);
int vfs_sync(VfsState *st, int slot);
int vfs_size(VfsState *st, int slot, int32_t *out);
void vfs_close(VfsState *st, int slot);
int vfs_slot_mode(VfsState *st, int slot);   /* VFS_READ/WRITE/APPEND, or -1 if the slot is free */

int vfs_stat(VfsState *st, const char *p, uint32_t len, int32_t *size, bool *is_dir);
int vfs_readdir(VfsState *st, const char *p, uint32_t len, VfsDirCb cb, void *ctx);
int vfs_mkdir(VfsState *st, const char *p, uint32_t len);
int vfs_remove(VfsState *st, const char *p, uint32_t len);
/* Exists if b exists (also b == a); BadPath if b lies in a's subtree (case
 * folded on a case-insensitive mount, where a case-only rename goes to the
 * backend); Busy if a is a directory and any file is open on that mount. */
int vfs_rename(VfsState *st, const char *a, uint32_t alen, const char *b, uint32_t blen);
int vfs_replace(VfsState *st, const char *tmp, uint32_t tlen, const char *p, uint32_t len); /* rename-over (WriteFile) */
int vfs_usage(VfsState *st, const char *prefix, uint32_t len, int32_t *used, int32_t *total);

#if GOGO_FS_ASYNC
struct Vm;
/* ---- Non-blocking execution (GOGO_FS_ASYNC: server builds only) ----
 *
 * A board runs every gogo/fs call on the VM thread. A server domain hands
 * the medium's work to host threads (an executor: the server's blocking
 * pool) so that only the calling actor waits. B_FS then works in three
 * parts:
 *  - the owner thread decodes the arguments and makes every decision that
 *    reads the slot table (path rules, Busy, TooMany, Closed, owner-only)
 *    exactly as the synchronous code does, reserves the slots the call
 *    needs and submits a VfsReq: a copy of the backend call with its data;
 *  - an executor thread runs it (vfs_exec, exec.c): backend calls on host
 *    buffers only, never the VM;
 *  - the owner takes the completion and wakes the actor, which runs the
 *    same B_FS instruction again (the interpreter parks it: VM_BUILTIN_PARK,
 *    actor.h) and builds the result on its own heap.
 * Large Write, WriteAt, ReadFile and WriteFile go in VFS_CHUNK pieces,
 * one request at a time. Read stays at most VFS_READ_MAX bytes. */
#ifndef VFS_CHUNK
#define VFS_CHUNK (64u * 1024u)
#endif
#ifndef RF_FIRST
#define RF_FIRST (16u * 1024u)        /* ReadFile's first piece: a file this small is one request */
#endif
#ifndef DIR_PIECE
#define DIR_PIECE (16u * 1024u)       /* ReadDir's names per request */
#endif


/* vfs_mount plus a read-only switch (writes are GOGO_E_REFUSED: Open
 * Write/Append, WriteFile, Mkdir, Remove, Rename) and positioned reads. */
bool vfs_mount_at(VfsState *st, const char *prefix, const VfsBackend *b, void *be_ctx, const VfsBackendAt *at, bool ro);

typedef struct VfsFile VfsFile;   /* vfs_int.h */

/* The request kinds an executor runs. */
enum {
    VFS_Q_OPEN, VFS_Q_READ, VFS_Q_WRITE, VFS_Q_WRITEAT, VFS_Q_SYNC, VFS_Q_SIZE, VFS_Q_CLOSE,
    VFS_Q_RFOPEN, VFS_Q_STAT, VFS_Q_READDIR, VFS_Q_MKDIR, VFS_Q_REMOVE, VFS_Q_RENAME, VFS_Q_USAGE,
    VFS_Q_WFBEGIN, VFS_Q_WFEND, VFS_Q_KINDS
};
/* VfsReq.flags */
enum {
    VFS_QF_FIRST = 1,     /* WRITEAT: check off + total against the size first */
    VFS_QF_LAST = 2,      /* READ of a ReadFile: close the file after it (or on an error) */
    VFS_QF_BUSYDIR = 4,   /* RENAME: a file is open on the mount: a directory source is Busy */
    VFS_QF_CASEONLY = 8   /* RENAME: a case-only rename on a case-insensitive mount */
};
/* A request: this header and (WRITE, WRITEAT) its data bytes.
 * Paths are backend-relative ("/" for the root). The file reference it
 * names belongs to the request: vfs_req_release drops it. */
typedef struct VfsReq {
    uint8_t kind, mode, flags, pad;
    int32_t err;                 /* WFEND: nonzero aborts (close, remove the temporary) with it */
    int32_t max;                 /* RFOPEN: ReadFile's max (a larger file is NoMemory) */
    uint32_t off, n, total;      /* position, data or result length, whole length */
    const VfsBackend *be;
    void *ctx;
    const VfsBackendAt *at;
    VfsFile *file;
    char a[VFS_PATH_MAX + 1], b[VFS_PATH_MAX + 1];
} VfsReq;
/* The result: this header, then n data bytes (READ, RFOPEN, READDIR).
 * READDIR data is entries of [is_dir (1)][name length (1)][name]; more:
 * the output was full, ask again with off = entries so far. */
typedef struct VfsRes {
    int32_t err, v, w;
    uint32_t n;
    uint8_t d, more, closed, pad;
} VfsRes;

/* Any thread: runs req (with its n data bytes) into out (cap bytes, at
 * least sizeof(VfsRes); no alignment needed: the VfsRes is copied in, and
 * a reader copies it out); returns the bytes of out used. */
uint32_t vfs_exec(const VfsReq *req, const uint8_t *data, uint32_t n, uint8_t *out, uint32_t cap);
/* Any thread, once per submitted request when its executor frees it: drops
 * the file reference it holds (CLOSE dropped it itself when it ran). */
void vfs_req_release(const VfsReq *req, bool ran);
/* A new file handle for be/ctx with refs references (not open yet). */
VfsFile *vfs_file_new(const VfsBackend *be, void *ctx, void *(*alloc)(size_t), void (*free)(void *), int refs);
void vfs_file_ref(VfsFile *f);
void vfs_file_unref(VfsFile *f);   /* the last one closes it (if open) and frees it */

/* What a server domain gives B_FS to run its requests. Every callback but
 * now_us, file_alloc and file_free runs on the owner thread. */
enum { VFS_X_OK, VFS_X_AGAIN, VFS_X_NOMEM };
typedef struct VfsExecutor {
    void *ctx;
    /* Copies req and its n data bytes (one request of sizeof *req + n
     * bytes for vfs_exec) and reserves cap result bytes. VFS_X_OK and
     * *ticket (nonzero); VFS_X_AGAIN: no room now (the caller queues and
     * retries, never fails the call); VFS_X_NOMEM: the memory budget said
     * no (the call fails with NoMemory). Nothing is kept on refusal. */
    int (*submit)(void *ctx, const VfsReq *req, const uint8_t *data, uint32_t n, uint32_t cap, uint64_t cookie,
                  uint64_t *ticket);
    /* The request will never complete for the caller (freed now, or
     * dropped when it returns). */
    void (*cancel)(void *ctx, uint64_t ticket);
    bool (*ready)(void *ctx);
    /* One completion, or NULL. *out and *n stay valid until done(); ran false:
     * the executor stopped before running it (out is empty). */
    void *(*take)(void *ctx, uint64_t *cookie, uint64_t *ticket, const uint8_t **out, uint32_t *n, bool *ran);
    void (*done)(void *ctx, void *completion);
    /* Host memory held for results (ReadFile, ReadDir) between pieces:
     * charged to the budget first (false: NoMemory). */
    bool (*charge)(void *ctx, size_t bytes);
    void (*uncharge)(void *ctx, size_t bytes);
    uint64_t (*now_us)(void);
    void *(*file_alloc)(size_t n);   /* thread-safe: VfsFiles die on any thread */
    void (*file_free)(void *p);
} VfsExecutor;

/* Live counters of one VM's fs (read by any thread: relaxed atomics). */
#define VFS_LAT_BUCKETS 32u   /* bucket i: latency < 2^i microseconds */
typedef struct VfsAsyncStats {
    uint64_t ops, bytes_r, bytes_w, timeouts, late, cancelled, nomem, queued_total;
    uint64_t queued, running;            /* now */
    uint64_t lat[VFS_LAT_BUCKETS];
} VfsAsyncStats;
void vfs_async_stats_read(const VfsAsyncStats *live, VfsAsyncStats *out);
/* The latency under which q (0..100) percent of the ops finished, in us (a
 * power of two: the bucket's upper bound); 0 without ops. */
uint64_t vfs_async_percentile(const VfsAsyncStats *s, uint32_t q);

/* builtin.c, owner thread. attach: B_FS of vm (vfs_init done, mounts in
 * place) runs through ex from now on; max_open is the slot table's cap
 * (it grows on demand from 8), timeout_ms 0: no deadline, else a call not
 * done by then is Timeout (and its File, if any, Closed from then on);
 * stats (may be NULL) gets the counters and must outlive the
 * attachment. False: out of memory or a source slot (nothing changed).
 * detach (after vm_stop closed every port and the executor dropped every
 * request): frees the waits and the slot table and drops every file
 * reference left. */
bool vfs_async_attach(struct Vm *vm, const VfsExecutor *ex, uint32_t max_open, uint32_t timeout_ms,
                      VfsAsyncStats *stats);
void vfs_async_detach(struct Vm *vm);

/* ---- The board executor (exec_io.c): the I/O helper (iohelper.h) ----
 * vfs_io_attach: B_FS of vm (vfs_init done) runs its asynchronous mounts'
 * calls (VfsState.sync clear: every mount vfs_mount added, the board
 * mounts flagged VM_MOUNT_ASYNC) through io, which may be NULL or not
 * running (each request then runs on the VM thread, the actor still
 * parks once); a table of slots slots, at most file_cap files open (0:
 * the table). vfs_io_attach_board: the same for vm's board (its io, its
 * mounts flagged VM_MOUNT_ASYNC), VFS_IO_SLOTS slots and
 * GOGO_FS_MAX_OPEN files; false (nothing attached) when the board has no
 * helper or no such mount. vfs_io_detach: drains io, then
 * vfs_async_detach (after vm_stop) and frees the executor. */
#ifndef VFS_IO_SLOTS
#define VFS_IO_SLOTS 8u
#endif
struct IoHelper;
bool vfs_io_attach(struct Vm *vm, const struct IoHelper *io, uint32_t slots, uint32_t file_cap);
bool vfs_io_attach_board(struct Vm *vm);
void vfs_io_detach(struct Vm *vm);
const VfsAsyncStats *vfs_io_stats(const struct Vm *vm);
/* No request in flight or queued and no close pending (tests, shutdown). */
bool vfs_async_idle(const struct Vm *vm);
#endif

/* builtin.c (links against vm/): attaches st to vm (vm->vfs), points
 * vm's fs_builtin hook at the B_FS implementation and its private `file`
 * port driver, and mounts the board's file systems that have a backend
 * (VmBoard.mounts, host.h) in their order. Mount others before or after;
 * call after vm_boot (vm_init clears the hook). st must outlive the Vm. */
struct Vm;
void vfs_init(struct Vm *vm, VfsState *st);

#endif
