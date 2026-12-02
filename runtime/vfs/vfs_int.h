#ifndef GOGO_VFS_INT_H
#define GOGO_VFS_INT_H
#include "vfs.h"

/* VfsState, here so a board can keep it in static storage and count it in
 * its fixed-state budget (VFS_STATE_BYTES: the mounts, their count and the
 * slots). */
typedef struct { const char *prefix; uint32_t plen; const VfsBackend *be; void *ctx; } VfsMount;
/* A slot names its file by the length and the hash of its whole path:
 * two paths are "the same" (Busy, Remove, Rename) when both match. */
typedef struct {
    uint8_t used, mode, mnt;
    uint8_t plen;                /* path length (<= VFS_PATH_MAX) */
    uint32_t hash;
    union { void *p; uint32_t u; uint8_t b[GOGO_FS_SLOT_BYTES]; } f;
} VfsSlot;
#if GOGO_FS_ASYNC
/* Server builds (vfs.h, "Non-blocking execution"): the slot table is
 * slots[n_slots] once the owner gives it one (vfs_slots_set), else the 4
 * fixed ones; `as` is the async state (builtin.c) while attached. */
struct VfsAsync;
struct VfsState {
    VfsMount mounts[VFS_MAX_MOUNTS];
    uint32_t n_mounts;
    VfsSlot *slots;
    uint32_t n_slots;
    uint8_t ro[VFS_MAX_MOUNTS];                 /* read-only mount: writes are Refused */
    const VfsBackendAt *at[VFS_MAX_MOUNTS];     /* positioned reads (vfs_mount_at) */
    uint8_t sync[VFS_MAX_MOUNTS];               /* while attached: this mount's calls stay on the VM thread */
    uint8_t file_cap;                           /* most files open at once (PSEUDO claims not counted); 0: the table's size */
    struct VfsAsync *as;
    struct VfsIo *io_exec;                      /* exec_io.c's executor while attached by vfs_io_attach */
    VfsSlot fixed[GOGO_FS_MAX_OPEN];
};
#define VFS_SLOTS(st) ((st)->slots ? (st)->slots : (st)->fixed)
#define VFS_NSLOTS(st) ((st)->slots ? (st)->n_slots : GOGO_FS_MAX_OPEN)
/* VfsSlot.used bits beyond 1 (in use). A CLOSING slot still holds its
 * descriptor (it counts against the table) but is gone for the program:
 * the path rules and vfs_slot_mode skip it. */
enum {
    VFS_S_USED = 1, VFS_S_ASYNC = 2, /* f.p is a VfsFile * (or NULL) */
    VFS_S_BUSY = 4,                  /* a request runs on it */
    VFS_S_CLOSING = 8,               /* its File was closed; freed when its last request returns */
    VFS_S_DEAD = 16,                 /* a request timed out: every file op is Closed */
    VFS_S_PSEUDO = 32,               /* a WriteFile's claim on its target: no file */
    VFS_S_CLOSEQ = 64                /* CLOSING, its close not sent yet (no VM memory to queue
                                      * it): the slot keeps the reference in f.p until it goes */
};
/* Live for the path rules: in use and not closed, or closed while a
 * request still runs on it (its file may still be written). */
#define VFS_LIVE(s) ((s)->used && (!((s)->used & VFS_S_CLOSING) || ((s)->used & VFS_S_BUSY)))
/* Open for the program (vfs_slot_mode, the synchronous calls): not closed. */
#define VFS_OPEN(s) ((s)->used && !((s)->used & VFS_S_CLOSING))

/* A backend file handle shared by the owner and the requests that use it:
 * the last reference closes it (if open) and frees it, on whatever thread
 * drops it. */
struct VfsFile {
    int refs;                        /* atomic */
    int dropped;                     /* atomic: its File was closed while a request waited */
    bool opened;                     /* written by the request that opens it */
    const VfsBackend *be;
    void *ctx;
    void (*free)(void *p);
    union { void *p; uint32_t u; uint8_t b[GOGO_FS_SLOT_BYTES]; } f;
};
#else
struct VfsState {
    VfsMount mounts[VFS_MAX_MOUNTS];
    uint32_t n_mounts;
    VfsSlot slots[GOGO_FS_MAX_OPEN];
};
#define VFS_SLOTS(st) ((st)->slots)
#define VFS_NSLOTS(st) GOGO_FS_MAX_OPEN
#define VFS_LIVE(s) ((s)->used)
#define VFS_OPEN(s) ((s)->used)
#endif
#define VFS_STATE_BYTES (sizeof(VfsState))
typedef char vfs_plen_fits[VFS_PATH_MAX <= 255u ? 1 : -1];

#if GOGO_FS_ASYNC
/* vfs.c: the owner's checks of a non-blocking call, as the synchronous
 * functions make them, filling the request's backend and relative paths.
 * path: STAT, READDIR, USAGE (a mount root allowed), MKDIR, REMOVE.
 * reserve: vfs_open's rules; the slot is taken USED|ASYNC|BUSY.
 * writefile: the temporary reserved for Write (*tslot) and the target
 * claimed (*pslot, PSEUDO) when neither is open; q->a target, q->b temp. */
/* The mount a valid path p is under, or -1 (bad path, nothing mounted). */
int vfs_mount_of(const VfsState *st, const char *p, uint32_t len);
int vfs_q_path(VfsState *st, const char *p, uint32_t len, int kind, VfsReq *q);
int vfs_q_reserve(VfsState *st, const char *p, uint32_t len, int mode, int *slot, VfsReq *q);
int vfs_q_rename(VfsState *st, const char *a, uint32_t alen, const char *b, uint32_t blen, VfsReq *q);
int vfs_q_writefile(VfsState *st, const char *p, uint32_t len, const char *tmp, uint32_t tl, int *tslot, int *pslot,
                    VfsReq *q);
#endif

/* path.c */
/* 0 if p is a valid absolute path (>= 1 segment); *first = length of the first segment incl. '/' */
int vfs_path_check(const char *p, uint32_t len, uint32_t *first);
uint32_t vfs_path_hash(const char *p, uint32_t len, bool lower);   /* FNV-1a 32 */

#endif
