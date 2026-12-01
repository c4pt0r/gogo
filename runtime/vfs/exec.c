/* The executor's half of a non-blocking gogo/fs call (vfs.h, GOGO_FS_ASYNC):
 * one VfsReq, run on any thread against host buffers only. The owner made
 * every decision that reads its slot table before submitting; what is left
 * here is the backend's own work, in the order the synchronous code does
 * it (vfs.c, builtin.c). One request at a time touches a VfsFile (its
 * owner waits for each), so a file's backend storage is never shared. */
#include "vfs_int.h"

#if GOGO_FS_ASYNC
#include <string.h>

VfsFile *vfs_file_new(const VfsBackend *be, void *ctx, void *(*alloc)(size_t), void (*free_fn)(void *), int refs) {
    VfsFile *f = alloc(sizeof *f);
    if (!f) return NULL;
    memset(f, 0, sizeof *f);
    f->refs = refs;
    f->be = be;
    f->ctx = ctx;
    f->free = free_fn;
    return f;
}

void vfs_file_ref(VfsFile *f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED); }

void vfs_file_unref(VfsFile *f) {
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (f->opened) (void)f->be->close(f->ctx, &f->f);
    f->free(f);
}

void vfs_req_release(const VfsReq *q, bool ran) {
    if (q->file && !(q->kind == VFS_Q_CLOSE && ran)) vfs_file_unref(q->file);
}

/* Closes the request's file now (its last use); the handle lives on. */
static void shut(VfsFile *f, VfsRes *r) {
    if (f->opened) (void)f->be->close(f->ctx, &f->f);
    f->opened = false;
    r->closed = 1;
}

/* Exactly n bytes at off (positioned when the mount can, else from the
 * file's position, which then is off): IO on a short read. */
static int read_full(const VfsReq *q, void *f, uint32_t off, uint8_t *d, uint32_t n) {
    uint32_t done = 0, got;
    while (done < n) {
        int e = q->at && q->at->read_at ? q->at->read_at(q->ctx, f, off + done, d + done, n - done, &got)
                                         : q->be->read(q->ctx, f, d + done, n - done, &got);
        if (e) return e;
        if (got == 0) return GOGO_E_IO;
        done += got;
    }
    return GOGO_E_OK;
}

typedef struct { uint32_t skip, seen; uint8_t *d; uint32_t room, used; VfsRes *r; } Dir;
static int dir_put(void *ctx, const char *name, bool is_dir) {
    Dir *d = ctx;
    if (d->seen++ < d->skip) return 0;
    size_t n = strlen(name);
    if (n > 255u) n = 255u;   /* NAME_MAX on the hosts this runs on */
    if (d->used + 2u + n > d->room) { d->r->more = 1; return 1; }
    d->d[d->used] = is_dir;
    d->d[d->used + 1u] = (uint8_t)n;
    memcpy(d->d + d->used + 2u, name, n);
    d->used += 2u + (uint32_t)n;
    d->r->v++;
    return 0;
}

uint32_t vfs_exec(const VfsReq *q, const uint8_t *data, uint32_t dn, uint8_t *out, uint32_t cap) {
    VfsRes res, *r = &res;   /* out need not be aligned: copied in at the end */
    memset(r, 0, sizeof *r);
    uint8_t *d = out + sizeof *r;
    uint32_t room = cap - (uint32_t)sizeof *r;
    const VfsBackend *be = q->be;
    void *c = q->ctx, *f = q->file ? &q->file->f : NULL;
    int32_t sz;
    bool dir;
    int e = GOGO_E_OK;
    /* A File closed (its owner gone) while this request waited in a queue:
     * the medium is not touched for it. */
    if (q->file && q->kind <= VFS_Q_SIZE && q->kind != VFS_Q_OPEN && __atomic_load_n(&q->file->dropped, __ATOMIC_ACQUIRE)) {
        r->err = GOGO_E_CLOSED;
        memcpy(out, r, sizeof *r);
        return (uint32_t)sizeof *r;
    }
    switch (q->kind) {
    case VFS_Q_OPEN:
        if (!(e = be->open(c, f, q->a, q->mode))) q->file->opened = true;
        break;
    case VFS_Q_READ:
        /* Read: what is left from off, at most n; a ReadFile piece
         * (LAST/total set): exactly n, then closed when it is the last. */
        if (q->total) {
            if (q->n > room) e = GOGO_E_IO;
            else if (!(e = read_full(q, f, q->off, d, q->n))) r->n = q->n;
            if (e || (q->flags & VFS_QF_LAST)) shut(q->file, r);
            break;
        }
        if ((e = be->size(c, f, &sz))) break;
        {
            uint32_t left = sz > 0 && (uint32_t)sz > q->off ? (uint32_t)sz - q->off : 0u, k = q->n;
            if (k > left) k = left;
            if (k > room) k = room;
            if (!(e = read_full(q, f, q->off, d, k))) r->n = k;
        }
        break;
    case VFS_Q_WRITE:
        e = be->write(c, f, data, dn);
        break;
    case VFS_Q_WRITEAT:
        if (!be->write_at) { e = GOGO_E_IO; break; }
        if (q->flags & VFS_QF_FIRST) {
            if ((e = be->size(c, f, &sz))) break;
            if (sz < 0 || q->off > (uint32_t)sz || q->total > (uint32_t)sz - q->off) { e = GOGO_E_BADPATH; break; }
        }
        e = be->write_at(c, f, q->off, data, dn);
        break;
    case VFS_Q_SYNC:
        e = be->sync(c, f);
        break;
    case VFS_Q_SIZE:
        if ((e = be->size(c, f, &r->v))) r->v = 0;
        break;
    case VFS_Q_CLOSE:
        vfs_file_unref(q->file);   /* the owner's reference, handed over: maybe the last */
        break;
    case VFS_Q_RFOPEN:
        /* ReadFile: open, size against max; a file that fits the
         * first piece (n) is read and closed here. */
        if ((e = be->open(c, f, q->a, VFS_READ))) break;
        q->file->opened = true;
        if (!(e = be->size(c, f, &r->v)) && r->v > q->max) e = GOGO_E_NOMEMORY;
        if (!e && (uint32_t)r->v <= q->n && (uint32_t)r->v <= room) {
            if (!(e = read_full(q, f, 0, d, (uint32_t)r->v))) r->n = (uint32_t)r->v;
            shut(q->file, r);
        }
        if (e) shut(q->file, r);
        break;
    case VFS_Q_STAT:
        if ((e = be->stat(c, q->a, &r->v, &dir))) { r->v = 0; dir = false; }
        r->d = dir;
        break;
    case VFS_Q_READDIR: {
        Dir w = { q->off, 0, d, room, 0, r };
        e = be->readdir(c, q->a, dir_put, &w);
        r->n = w.used;
        break;
    }
    case VFS_Q_MKDIR:
        e = be->mkdir(c, q->a);
        break;
    case VFS_Q_REMOVE:
        e = be->remove(c, q->a);
        break;
    case VFS_Q_RENAME:
        /* vfs_rename after its owner checks (BUSYDIR: a file is open on
         * the mount; a missing source falls through to NotFound). */
        e = be->stat(c, q->a, &sz, &dir);
        if (e == GOGO_E_OK && dir) { if (q->flags & VFS_QF_BUSYDIR) { e = GOGO_E_BUSY; break; } }
        else if (e && e != GOGO_E_NOTFOUND) break;
        if (q->flags & VFS_QF_CASEONLY) { e = be->rename(c, q->a, q->b, false); break; }
        e = be->stat(c, q->b, &sz, &dir);
        e = e == GOGO_E_OK ? GOGO_E_EXISTS : e == GOGO_E_NOTFOUND ? be->rename(c, q->a, q->b, false) : e;
        break;
    case VFS_Q_USAGE:
        if ((e = be->usage(c, &r->v, &r->w))) r->v = r->w = 0;
        break;
    case VFS_Q_WFBEGIN:
        /* WriteFile's start: a directory target is IsDir, then the
         * temporary (b) opened for Write. */
        if (!be->stat(c, q->a, &sz, &dir) && dir) { e = GOGO_E_ISDIR; break; }
        if (!(e = be->open(c, f, q->b, VFS_WRITE))) q->file->opened = true;
        break;
    case VFS_Q_WFEND:
        /* write_file's end (builtin.c): Sync, close, replace the target
         * (a = target, b = temporary; remove + rename where rename cannot
         * replace); on failure remove the temporary, unless the replace
         * failed with the target gone: it is then the only copy. */
        e = q->err;
        if (!e) e = be->sync(c, f);
        shut(q->file, r);
        if (!e) {
            e = be->rename(c, q->b, q->a, true);
            if (e == GOGO_E_EXISTS) {
                e = be->remove(c, q->a);
                if (!e) e = be->rename(c, q->b, q->a, false);
            }
            if (e && be->stat(c, q->a, &sz, &dir) != GOGO_E_OK) break;
        }
        if (e) (void)be->remove(c, q->b);
        break;
    default:
        e = GOGO_E_BADARG;
    }
    r->err = e;
    memcpy(out, r, sizeof *r);
    return (uint32_t)sizeof *r + r->n;
}
#else
typedef int vfs_exec_unused;   /* ISO C: a translation unit declares something */
#endif
