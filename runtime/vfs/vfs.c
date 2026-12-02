/* vfs core: mounts, slot table, the Busy / Exists / replace rules. */
#include "vfs_int.h"
#include <string.h>

typedef VfsMount Mount;
typedef VfsSlot Slot;

uint32_t vfs_state_bytes(void) { return (uint32_t)sizeof(VfsState); }

bool vfs_mount(VfsState *st, const char *prefix, const VfsBackend *b, void *be_ctx) {
    uint32_t n = (uint32_t)strlen(prefix), first;
    if (st->n_mounts >= VFS_MAX_MOUNTS || vfs_path_check(prefix, n, &first) || first != n) return false;
    for (uint32_t i = 0; i < st->n_mounts; i++)
        if (st->mounts[i].plen == n && !memcmp(st->mounts[i].prefix, prefix, n)) return false;
    Mount *m = &st->mounts[st->n_mounts++];
    m->prefix = prefix;
    m->plen = n;
    m->be = b;
    m->ctx = be_ctx;
    return true;
}

void vfs_reset(VfsState *st) { memset(st, 0, sizeof *st); }

/* Validate and route. rel gets the backend path ("/" for the mount root). */
static int resolve(const VfsState *st, const char *p, uint32_t len, bool root_ok, uint32_t *mi, char *rel, uint32_t *hash) {
    uint32_t first;
    int e = vfs_path_check(p, len, &first);
    if (e) return e;
    for (uint32_t i = 0; i < st->n_mounts; i++) {
        const Mount *m = &st->mounts[i];
        if (m->plen != first || memcmp(p, m->prefix, first)) continue;
        if (first == len && !root_ok) return GOGO_E_BADPATH;
        if (first == len) { rel[0] = '/'; rel[1] = 0; }
        else { memcpy(rel, p + first, len - first); rel[len - first] = 0; }
        *mi = i;
        *hash = vfs_path_hash(p, len, m->be->case_insensitive);
        return GOGO_E_OK;
    }
    return GOGO_E_NOTMOUNTED;
}

/* s is open on the path of this length and hash. */
static bool same_path(const Slot *s, uint32_t hash, uint32_t len) { return s->hash == hash && s->plen == len; }

#if GOGO_FS_ASYNC
/* The file cap (a board's 4 open files, VfsState.file_cap) is reached:
 * every slot in use but WriteFile's target claims counts, whichever mount
 * and mode (synchronous or not). */
static bool at_cap(const VfsState *st) {
    if (!st->file_cap) return false;
    uint32_t n = 0;
    const Slot *slots = VFS_SLOTS(st);
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++) n += slots[i].used && !(slots[i].used & VFS_S_PSEUDO);
    return n >= st->file_cap;
}
#else
#define at_cap(st) false
#endif

static bool is_open(const VfsState *st, uint32_t hash, uint32_t len) {
    const Slot *slots = VFS_SLOTS(st);
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++)
        if (VFS_LIVE(&slots[i]) && same_path(&slots[i], hash, len)) return true;
    return false;
}

int vfs_open(VfsState *st, const char *p, uint32_t len, int mode, int *slot) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, p, len, true, &mi, rel, &h);
    if (e) return e;
    if (mode < VFS_READ || mode > VFS_APPEND) return GOGO_E_BADPATH;
    const Mount *m = &st->mounts[mi];
#if GOGO_FS_ASYNC
    if (mode != VFS_READ && st->ro[mi]) return GOGO_E_REFUSED;
#endif
    Slot *slots = VFS_SLOTS(st);
    int s = -1;
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++) {
        if (!slots[i].used) { if (s < 0) s = (int)i; }
        else if (!VFS_LIVE(&slots[i])) continue;
        else if (mode != VFS_READ && same_path(&slots[i], h, len) &&
                 (slots[i].mode != VFS_READ || (mode == VFS_WRITE && m->be->case_insensitive)))
            return GOGO_E_BUSY;   /* one writer; on FAT no truncate under a reader */
    }
    if (s < 0 || at_cap(st)) return GOGO_E_TOOMANY;
    e = m->be->open(m->ctx, &slots[s].f, rel, mode);
    if (e) return e;
    slots[s].used = 1;
    slots[s].mode = (uint8_t)mode;
    slots[s].mnt = (uint8_t)mi;
    slots[s].hash = h;
    slots[s].plen = (uint8_t)len;
    *slot = s;
    return GOGO_E_OK;
}

static Slot *get(VfsState *st, int s) {
    return (s >= 0 && s < (int)VFS_NSLOTS(st) && VFS_OPEN(&VFS_SLOTS(st)[s])) ? &VFS_SLOTS(st)[s] : 0;
}

/* The mount slot s is open on. */
static const Mount *mnt(const VfsState *st, const Slot *s) { return &st->mounts[s->mnt]; }

int vfs_read(VfsState *st, int slot, uint8_t *buf, uint32_t n, uint32_t *got) {
    Slot *s = get(st, slot);
    if (!s || s->mode != VFS_READ) return GOGO_E_CLOSED;
    const Mount *m = mnt(st, s);
    return m->be->read(m->ctx, &s->f, buf, n, got);
}

int vfs_write(VfsState *st, int slot, const uint8_t *p, uint32_t n) {
    Slot *s = get(st, slot);
    if (!s || s->mode == VFS_READ) return GOGO_E_CLOSED;
    const Mount *m = mnt(st, s);
    return m->be->write(m->ctx, &s->f, p, n);
}

int vfs_write_at(VfsState *st, int slot, uint32_t off, const uint8_t *p, uint32_t n) {
    Slot *s = get(st, slot);
    int32_t size;
    if (!s || s->mode != VFS_WRITE) return GOGO_E_CLOSED;
    const Mount *m = mnt(st, s);
    const VfsBackend *b = m->be;
    if (!b->write_at) return GOGO_E_IO;
    if (n == 0) return GOGO_E_OK;
    int e = b->size(m->ctx, &s->f, &size);
    if (e) return e;
    if (size < 0 || off > (uint32_t)size || n > (uint32_t)size - off) return GOGO_E_BADPATH;
    return b->write_at(m->ctx, &s->f, off, p, n);
}

int vfs_sync(VfsState *st, int slot) {
    Slot *s = get(st, slot);
    if (!s) return GOGO_E_CLOSED;
    const Mount *m = mnt(st, s);
    return m->be->sync(m->ctx, &s->f);
}

int vfs_size(VfsState *st, int slot, int32_t *out) {
    Slot *s = get(st, slot);
    if (!s) return GOGO_E_CLOSED;
    const Mount *m = mnt(st, s);
    return m->be->size(m->ctx, &s->f, out);
}

void vfs_close(VfsState *st, int slot) {
    Slot *s = get(st, slot);
    if (!s) return;
    const Mount *m = mnt(st, s);
    m->be->close(m->ctx, &s->f);
    s->used = 0;
}

int vfs_slot_mode(VfsState *st, int slot) {
    Slot *s = get(st, slot);
    return s ? s->mode : -1;
}

int vfs_stat(VfsState *st, const char *p, uint32_t len, int32_t *size, bool *is_dir) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, p, len, true, &mi, rel, &h);
    return e ? e : st->mounts[mi].be->stat(st->mounts[mi].ctx, rel, size, is_dir);
}

int vfs_readdir(VfsState *st, const char *p, uint32_t len, VfsDirCb cb, void *ctx) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, p, len, true, &mi, rel, &h);
    return e ? e : st->mounts[mi].be->readdir(st->mounts[mi].ctx, rel, cb, ctx);
}

#if GOGO_FS_ASYNC
#define RO(st, mi) ((st)->ro[mi] ? GOGO_E_REFUSED : GOGO_E_OK)
#else
#define RO(st, mi) GOGO_E_OK
#endif

int vfs_mkdir(VfsState *st, const char *p, uint32_t len) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, p, len, false, &mi, rel, &h);
    if (!e) e = RO(st, mi);
    return e ? e : st->mounts[mi].be->mkdir(st->mounts[mi].ctx, rel);
}

int vfs_remove(VfsState *st, const char *p, uint32_t len) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, p, len, false, &mi, rel, &h);
    if (!e) e = RO(st, mi);
    if (e) return e;
    if (is_open(st, h, len)) return GOGO_E_BUSY;
    return st->mounts[mi].be->remove(st->mounts[mi].ctx, rel);
}

/* Both paths resolved on one mount, neither open. */
static int resolve2(const VfsState *st, const char *a, uint32_t alen, const char *b, uint32_t blen,
                    uint32_t *mi, char *ra, char *rb) {
    uint32_t mj, ha, hb;
    int e = resolve(st, a, alen, false, mi, ra, &ha);
    if (!e) e = resolve(st, b, blen, false, &mj, rb, &hb);
    if (e) return e;
    if (*mi != mj) return GOGO_E_BADPATH;          /* no cross-mount rename */
    if ((e = RO(st, *mi))) return e;
    if (is_open(st, ha, alen) || is_open(st, hb, blen)) return GOGO_E_BUSY;
    return GOGO_E_OK;
}

static char fold(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

/* The first n bytes of a and b match; case folded when ci. */
static bool same(const char *a, const char *b, uint32_t n, bool ci) {
    for (uint32_t i = 0; i < n; i++)
        if (a[i] != b[i] && (!ci || fold(a[i]) != fold(b[i]))) return false;
    return true;
}

int vfs_rename(VfsState *st, const char *a, uint32_t alen, const char *b, uint32_t blen) {
    char ra[VFS_PATH_MAX + 1], rb[VFS_PATH_MAX + 1];
    uint32_t mi;
    int32_t sz;
    bool d;
    int e = resolve2(st, a, alen, b, blen, &mi, ra, rb);
    if (e) return e;
    const VfsBackend *be = st->mounts[mi].be;
    void *c = st->mounts[mi].ctx;
    bool ci = be->case_insensitive;
    if (blen > alen && b[alen] == '/' && same(a, b, alen, ci)) return GOGO_E_BADPATH;   /* into its own subtree */
    /* A directory with any file open on this mount is Busy: slots keep only
     * the length and hash of their path, so a renamed ancestor would escape
     * the rules.
     * A missing source falls through to the backend's NotFound. */
    e = be->stat(c, ra, &sz, &d);
    if (e == GOGO_E_OK && d) {
        for (uint32_t i = 0; i < VFS_NSLOTS(st); i++)
            if (VFS_LIVE(&VFS_SLOTS(st)[i]) && VFS_SLOTS(st)[i].mnt == mi) return GOGO_E_BUSY;
    } else if (e && e != GOGO_E_NOTFOUND) return e;
    /* A case-only rename on a case-insensitive mount: b names a itself, so
     * skip the Exists check (FatFs renames the same object in place). */
    if (ci && blen == alen && memcmp(a, b, alen) && same(a, b, alen, true)) return be->rename(c, ra, rb, false);
    e = be->stat(c, rb, &sz, &d);
    if (e == GOGO_E_OK) return GOGO_E_EXISTS;
    return e == GOGO_E_NOTFOUND ? be->rename(c, ra, rb, false) : e;
}

int vfs_replace(VfsState *st, const char *tmp, uint32_t tlen, const char *p, uint32_t len) {
    char ra[VFS_PATH_MAX + 1], rb[VFS_PATH_MAX + 1];
    uint32_t mi;
    int e = resolve2(st, tmp, tlen, p, len, &mi, ra, rb);
    if (e) return e;
    const VfsBackend *be = st->mounts[mi].be;
    void *c = st->mounts[mi].ctx;
    e = be->rename(c, ra, rb, true);
    if (e != GOGO_E_EXISTS) return e;
    e = be->remove(c, rb);                      /* FAT-like: not atomic */
    return e ? e : be->rename(c, ra, rb, false);
}

int vfs_usage(VfsState *st, const char *prefix, uint32_t len, int32_t *used, int32_t *total) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    int e = resolve(st, prefix, len, true, &mi, rel, &h);
    return e ? e : st->mounts[mi].be->usage(st->mounts[mi].ctx, used, total);
}

#if GOGO_FS_ASYNC
/* ---- The owner's half of a non-blocking call (vfs.h): the same checks
 * as the functions above, in the same order, without the backend; the
 * backend calls go into a VfsReq for vfs_exec. ---- */

bool vfs_mount_at(VfsState *st, const char *prefix, const VfsBackend *b, void *be_ctx, const VfsBackendAt *at, bool ro) {
    if (!vfs_mount(st, prefix, b, be_ctx)) return false;
    st->ro[st->n_mounts - 1u] = ro;
    st->at[st->n_mounts - 1u] = at;
    return true;
}

int vfs_mount_of(const VfsState *st, const char *p, uint32_t len) {
    char rel[VFS_PATH_MAX + 1];
    uint32_t mi, h;
    return resolve(st, p, len, true, &mi, rel, &h) ? -1 : (int)mi;
}

static void route(const VfsState *st, uint32_t mi, VfsReq *q) {
    q->be = st->mounts[mi].be;
    q->ctx = st->mounts[mi].ctx;
    q->at = st->at[mi];
}

int vfs_q_path(VfsState *st, const char *p, uint32_t len, int kind, VfsReq *q) {
    uint32_t mi, h;
    bool root_ok = kind == VFS_Q_STAT || kind == VFS_Q_READDIR || kind == VFS_Q_USAGE;
    int e = resolve(st, p, len, root_ok, &mi, q->a, &h);
    if (!e && (kind == VFS_Q_MKDIR || kind == VFS_Q_REMOVE)) e = RO(st, mi);
    if (e) return e;
    if (kind == VFS_Q_REMOVE && is_open(st, h, len)) return GOGO_E_BUSY;
    route(st, mi, q);
    q->kind = (uint8_t)kind;
    return GOGO_E_OK;
}

int vfs_q_reserve(VfsState *st, const char *p, uint32_t len, int mode, int *slot, VfsReq *q) {
    uint32_t mi, h;
    int e = resolve(st, p, len, true, &mi, q->a, &h);
    if (e) return e;
    if (mode < VFS_READ || mode > VFS_APPEND) return GOGO_E_BADPATH;
    const Mount *m = &st->mounts[mi];
    if (mode != VFS_READ && st->ro[mi]) return GOGO_E_REFUSED;
    Slot *slots = VFS_SLOTS(st);
    int s = -1;
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++) {
        if (!slots[i].used) { if (s < 0) s = (int)i; }
        else if (!VFS_LIVE(&slots[i])) continue;
        else if (mode != VFS_READ && same_path(&slots[i], h, len) &&
                 (slots[i].mode != VFS_READ || (mode == VFS_WRITE && m->be->case_insensitive)))
            return GOGO_E_BUSY;
    }
    if (s < 0 || at_cap(st)) return GOGO_E_TOOMANY;
    slots[s].used = VFS_S_USED | VFS_S_ASYNC | VFS_S_BUSY;
    slots[s].mode = (uint8_t)mode;
    slots[s].mnt = (uint8_t)mi;
    slots[s].hash = h;
    slots[s].plen = (uint8_t)len;
    slots[s].f.p = NULL;
    route(st, mi, q);
    q->mode = (uint8_t)mode;
    *slot = s;
    return GOGO_E_OK;
}

int vfs_q_rename(VfsState *st, const char *a, uint32_t alen, const char *b, uint32_t blen, VfsReq *q) {
    uint32_t mi;
    int e = resolve2(st, a, alen, b, blen, &mi, q->a, q->b);
    if (e) return e;
    bool ci = st->mounts[mi].be->case_insensitive;
    if (blen > alen && b[alen] == '/' && same(a, b, alen, ci)) return GOGO_E_BADPATH;   /* into its own subtree */
    route(st, mi, q);
    q->kind = VFS_Q_RENAME;
    q->flags = 0;
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++)
        if (VFS_LIVE(&VFS_SLOTS(st)[i]) && VFS_SLOTS(st)[i].mnt == mi) q->flags |= VFS_QF_BUSYDIR;
    if (ci && blen == alen && memcmp(a, b, alen) && same(a, b, alen, true)) q->flags |= VFS_QF_CASEONLY;
    return GOGO_E_OK;
}

int vfs_q_writefile(VfsState *st, const char *p, uint32_t len, const char *tmp, uint32_t tl, int *tslot, int *pslot,
                    VfsReq *q) {
    uint32_t mi, mj, ht, hp;
    VfsReq r;
    /* The temporary: vfs_open(Write)'s rules. */
    int e = vfs_q_reserve(st, tmp, tl, VFS_WRITE, tslot, q);
    if (e) return e;
    /* The target: the final replace's rules (vfs_replace: neither open),
     * decided now; the target stays claimed (a pseudo slot) until the
     * replace is done, so the decision holds. */
    Slot *t = &VFS_SLOTS(st)[*tslot];
    t->used = 0;
    e = resolve(st, p, len, false, &mj, r.a, &hp);
    if (!e) e = resolve(st, tmp, tl, false, &mi, r.b, &ht);
    if (!e && mi != mj) e = GOGO_E_BADPATH;
    if (!e && (is_open(st, ht, tl) || is_open(st, hp, len))) e = GOGO_E_BUSY;
    int s = -1;
    for (uint32_t i = 0; !e && i < VFS_NSLOTS(st); i++)
        if (!VFS_SLOTS(st)[i].used && (int)i != *tslot) { s = (int)i; break; }
    if (!e && s < 0) e = GOGO_E_TOOMANY;
    if (e) return e;
    t->used = VFS_S_USED | VFS_S_ASYNC | VFS_S_BUSY;
    Slot *ps = &VFS_SLOTS(st)[s];
    *ps = *t;
    ps->used = VFS_S_USED | VFS_S_ASYNC | VFS_S_PSEUDO;
    ps->hash = hp;
    ps->plen = (uint8_t)len;
    ps->f.p = NULL;
    *pslot = s;
    memcpy(q->b, q->a, sizeof q->b);   /* b: the temporary, a: the target */
    memcpy(q->a, r.a, sizeof q->a);
    return GOGO_E_OK;
}
#endif
