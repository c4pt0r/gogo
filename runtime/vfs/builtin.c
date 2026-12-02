/* B_FS: the gogo/fs builtin and its private `file` port driver.
 *
 * vm/ only holds the hook (Vm.fs_builtin, actor.h) and one case in the
 * interpreter; vfs_init(vm, st) points the hook here and the state at st. B_FS's first argument is
 * the op (FS_OPEN..FS_WRITEAT, vfs.h), the rest are the op's arguments;
 * FS_OPENERR is the interpreter's own (VM_FS_OPENERR).
 * Two-result ops write (value, Err) into ra, ra+1 and check that ra+1 is
 * in the frame; the others write Err into ra only.
 *
 * A File is the PID of a `file` port holding a vfs slot (state[0]) and,
 * for Read, the read position (state[1]). The driver is not in the
 * platform list (port.Open("file") fails), never produces events, closes
 * its slot on port close (f.Close(), owner exit, VM shutdown), and charges
 * the owner GOGO_FS_SLOT_BYTES (Handoff moves the charge). Only the owner
 * may Read/Write/Sync/Size; anything else is Closed.
 *
 * Every argument is read (a path copied into a stack buffer) before any
 * allocation; allocations may GC, so the register pointer is re-derived
 * after them. Results: Read/ReadFile Bytes are heap K_BYTES up to
 * GOGO_BYTES_INLINE bytes and off-heap above (charged to the caller), a
 * result that does not fit the caller is (empty, NoMemory) with nothing
 * consumed; Stat/Usage build their reserved struct, ReadDir a []string. */
#include "vfs_int.h"
#include "actor.h"
#include "heap.h"
#include "bytes.h"
#include "port.h"
#include "signals.h"
#include "opcodes.h"
#include "host.h"
#include "config.h"
#include "wide.h"
#include <string.h>

#define CHARGE_WORDS (GOGO_FS_SLOT_BYTES / 4u)

/* Arguments after the op, and the ops with two results. */
static const uint8_t n_args[FS_OPENERR] = { 2, 2, 2, 1, 1, 2, 2, 1, 1, 1, 1, 2, 1, 3 };
/* FS_OPENERR (port.Open's reason) never gets here: the interpreter answers
 * it, so it works on a VM without this hook. */
typedef char fs_openerr_is_the_vms[FS_OPENERR == VM_FS_OPENERR ? 1 : -1];
#define TWO_RESULTS ((1u << FS_OPEN) | (1u << FS_READ) | (1u << FS_SIZE) | (1u << FS_READFILE) | \
                     (1u << FS_STAT) | (1u << FS_READDIR) | (1u << FS_USAGE))

/* ---- the `file` port ---- */

static int f_open(struct Vm *vm, Port *p, uint16_t index, const int32_t *cfg, uint32_t n) {
    (void)vm;
    (void)index; (void)n;
    p->state[0] = (uint32_t)cfg[0];
    p->state[1] = 0;
    p->charge_words = CHARGE_WORDS;
    return 0;
}
#if GOGO_FS_ASYNC
static void async_close(Vm *vm, int slot);
static void f_close(struct Vm *vm, Port *p) {
    if (vm->vfs->as) async_close(vm, (int)p->state[0]);
    else vfs_close(vm->vfs, (int)p->state[0]);
}
#else
static void f_close(struct Vm *vm, Port *p) { vfs_close(vm->vfs, (int)p->state[0]); }
#endif
static bool f_can_event(const struct Vm *vm, const Port *p) { (void)vm; (void)p; return false; }

static const PortDriver file_drv = {
    .name = PORT_PRIVATE_FILE, .cfg_type = UINT32_MAX, .event_type = UINT32_MAX, .open = f_open,
    .close = f_close, .can_event = f_can_event
};

/* The open file t names if a owns it, else NULL (Closed). In a wide VM a
 * File is a boxed PID: its native port PID first (no-op otherwise). */
static Port *file_of(Vm *vm, const Actor *a, term t) {
    t = pid_native(vm, a, t);
    if (!port_is(vm, t)) return NULL;
    uint32_t i = term_pid_slot(t) - vm->port_base;
    if (i >= vm->port_n) return NULL;
    Port *p = port_at(vm, i);
    return p->drv == &file_drv && p->id == t && p->owner == a->id ? p : NULL;
}

/* ---- arguments ---- */

/* Copies path string t into buf (VFS_PATH_MAX + 1 bytes); a longer path is
 * cut to VFS_PATH_MAX + 1 bytes, which vfs rejects (BadPath). */
static bool arg_path(const Vm *vm, const Actor *a, term t, char *buf, uint32_t *len) {
    const uint8_t *p;
    uint32_t n;
    if (!name_bytes(vm, a, t, &p, &n)) return false;
    if (n > VFS_PATH_MAX + 1u) n = VFS_PATH_MAX + 1u;
    if (n) memcpy(buf, p, n);
    *len = n;
    return true;
}

/* The bytes of a string, Bytes or []byte (valid until a's next allocation). */
static bool arg_data(const Vm *vm, const Actor *a, term t, const uint8_t **p, uint32_t *n) {
    static const uint8_t none[1];
    *p = none;
    *n = 0;
    if (t == T_NILSLICE) return true;
    if (name_bytes(vm, a, t, p, n) || bytes_view(vm, a, t, p, n)) {
        if (!*p) *p = none;
        return true;
    }
    const uint32_t *o = obj_of(vm, a, t);
    if (!o || o[0] != hdr_make(5, K_SLICE) || o[2] > o[3]) return false;
    if (o[4] == T_NIL) return o[3] == 0;
    const uint32_t *arr = obj_of(vm, a, field_term(t, o[4]));   /* a const slice's array: its module's tag */
    if (!arr || hdr_kind(arr[0]) != K_BYTEARR || arr[1] > (hdr_words(arr[0]) - 2u) * 4u ||
        o[1] > arr[1] || o[3] > arr[1] - o[1]) return false;
    *p = (const uint8_t *)(arr + 2) + o[1];
    *n = o[2];
    return true;
}

/* ---- results ---- */

/* A Bytes of n (> 0) bytes for a to fill at *d. False if it does not fit. May GC. */
static bool new_bytes(Vm *vm, Actor *a, uint32_t n, term *out, uint8_t **d) {
    if (n > GOGO_BYTES_INLINE) {
        *out = bytes_make(vm, a, n, d);
        return *out != T_NIL;
    }
    uint32_t words = 2u + (n + 3u) / 4u;
    uint32_t o = heap_alloc(vm, a, words, NULL, 0);
    if (o == UINT32_MAX) return false;
    a->mem[o] = hdr_make(words, K_BYTES);
    a->mem[o + 1] = n;
    a->mem[o + words - 1u] = 0;
    *out = term_from_ref(o);
    *d = (uint8_t *)(a->mem + o + 2);
    return true;
}

/* Field value v at m[*k], boxed after the struct when it is not a small int. */
static term field_int(Actor *a, uint32_t o, uint32_t *k, int32_t v) {
    if (term_int_fits(v)) return term_from_int(v);
    a->mem[o + *k] = hdr_make(2, K_INT);
    a->mem[o + *k + 1u] = (uint32_t)v;
    term t = term_from_ref(o + *k);
    *k += 2u;
    return t;
}

/* A reserved struct {x int, y int | bool}. T_NIL if out of memory. May GC. */
static term new_pair(Vm *vm, Actor *a, uint32_t type, int32_t x, int32_t y, bool y_bool) {
    uint32_t words = 4u + (term_int_fits(x) ? 0u : 2u) + (y_bool || term_int_fits(y) ? 0u : 2u);
    uint32_t o = heap_alloc(vm, a, words, NULL, 0), k = 4;
    if (o == UINT32_MAX) return T_NIL;
    a->mem[o] = hdr_make(4, K_STRUCT);
    a->mem[o + 1] = type;
    a->mem[o + 2] = field_int(a, o, &k, x);
    a->mem[o + 3] = y_bool ? term_from_bool(y != 0) : field_int(a, o, &k, y);
    return term_from_ref(o);
}

/* ReadDir: a first pass counts the names and their words, one allocation
 * takes [K_SLICE][K_ARRAY][strings...], a second pass fills it. */
typedef struct {
    Actor *a;
    uint32_t n, words;     /* pass 1 totals; pass 2: entries filled, block end */
    uint32_t cap, next;    /* pass 2: entries counted, next free word */
    uint32_t arr;          /* pass 2: the array's offset */
} Dir;

static uint32_t name_words(const char *name, bool is_dir) {
    return 2u + ((uint32_t)strlen(name) + (is_dir ? 1u : 0u) + 3u) / 4u;
}
static int dir_count(void *ctx, const char *name, bool is_dir) {
    Dir *d = ctx;
    d->n++;
    d->words += name_words(name, is_dir);
    return d->words > HEAP_MAX_WORDS;      /* stop: it cannot fit anyway */
}
static int dir_fill(void *ctx, const char *name, bool is_dir) {
    Dir *d = ctx;
    uint32_t w = name_words(name, is_dir), len = (uint32_t)strlen(name);
    if (d->n == d->cap || d->next + w > d->words) return 1;   /* it changed */
    uint32_t *m = d->a->mem + d->next;
    m[0] = hdr_make(w, K_STRING);
    m[1] = len + (is_dir ? 1u : 0u);
    m[w - 1u] = 0;
    memcpy(m + 2, name, len);
    if (is_dir) ((uint8_t *)(m + 2))[len] = '/';
    d->a->mem[d->arr + 2u + d->n++] = term_from_ref(d->next);
    d->next += w;
    return 0;
}

/* The names in directory p (directories with a '/' suffix) into *out
 * (nil when empty); the Err. May GC. */
static int read_dir(Vm *vm, Actor *a, const char *p, uint32_t len, term *out) {
    Dir d = { a, 0, 7, 0, 0, 0 };
    *out = T_NILSLICE;
    int e = vfs_readdir(vm->vfs, p, len, dir_count, &d);
    if (e || d.n == 0) return e;
    d.words += d.n;
    if (d.words > HEAP_MAX_WORDS) return GOGO_E_NOMEMORY;
    uint32_t o = heap_alloc(vm, a, d.words, NULL, 0);
    if (o == UINT32_MAX) return GOGO_E_NOMEMORY;
    uint32_t *m = a->mem + o;
    d.cap = d.n;
    d.n = 0;
    d.arr = o + 5u;
    d.next = d.arr + 2u + d.cap;
    d.words += o;
    m[0] = hdr_make(5, K_SLICE);
    m[1] = 0;
    m[4] = term_from_ref(d.arr);
    m[5] = hdr_make(2u + d.cap, K_ARRAY);
    m[6] = d.cap;
    for (uint32_t i = 0; i < d.cap; i++) m[7 + i] = T_EMPTYSTR;
    /* Words a changed directory leaves unused are never reached (the GC
     * only follows refs), so they need no filling. */
    e = vfs_readdir(vm->vfs, p, len, dir_fill, &d);
    if (e) return e;
    m[2] = m[3] = d.n;
    *out = term_from_ref(o);
    return GOGO_E_OK;
}

/* Reads exactly n bytes from slot into d: IO on a short read. */
static int read_full(VfsState *st, int slot, uint8_t *d, uint32_t n) {
    uint32_t done = 0, got;
    while (done < n) {
        int e = vfs_read(st, slot, d + done, n - done, &got);
        if (e) return e;
        if (got == 0) return GOGO_E_IO;
        done += got;
    }
    return GOGO_E_OK;
}

/* Bytes of n (>= 0) bytes read from slot into *out, Err. */
static int read_bytes(Vm *vm, Actor *a, int slot, uint32_t n, term *out) {
    uint8_t *d;
    *out = T_EMPTYBYTES;
    if (n == 0) return GOGO_E_OK;
    term t;
    if (!new_bytes(vm, a, n, &t, &d)) return GOGO_E_NOMEMORY;
    int e = read_full(vm->vfs, slot, d, n);
    if (!e) *out = t;
    return e;
}

/* WriteFile: <name>.tmp beside the file (the name cut so the temporary
 * fits the name and path limits and differs from the file), then
 * vfs_replace. A failure removes the temporary, unless the replace
 * failed with the target already gone. */
static int write_file(VfsState *st, const char *p, uint32_t len, const uint8_t *data, uint32_t n) {
    char tmp[VFS_PATH_MAX + 1];
    uint32_t first, slash = len, k;
    int32_t sz;
    bool dir;
    int e = vfs_path_check(p, len, &first), s;
    if (e) return e;
    if (first == len) return GOGO_E_BADPATH;                /* a mount root */
    if (!vfs_stat(st, p, len, &sz, &dir) && dir) return GOGO_E_ISDIR;
    while (p[slash - 1u] != '/') slash--;
    k = len - slash;
    /* <name>.tmp is the file itself when the name ends in ".tmp" and was
     * cut to it (any case: FAT): one byte shorter then. */
    if (k > VFS_NAME_MAX - 4u) k = VFS_NAME_MAX - 4u;
    if (slash + k + 4u > VFS_PATH_MAX) k = slash + 4u > VFS_PATH_MAX ? 0u : VFS_PATH_MAX - 4u - slash;
    if (slash + k + 4u == len && vfs_path_hash(p + len - 4u, 4, true) == vfs_path_hash(".tmp", 4, true))
        k--;
    if (k > VFS_NAME_MAX || slash + k + 4u > VFS_PATH_MAX) return GOGO_E_BADPATH;   /* no room */
    memcpy(tmp, p, slash + k);
    memcpy(tmp + slash + k, ".tmp", 4);
    uint32_t tl = slash + k + 4u;
    e = vfs_open(st, tmp, tl, VFS_WRITE, &s);
    if (e) return e;
    e = vfs_write(st, s, data, n);
    if (!e) e = vfs_sync(st, s);
    vfs_close(st, s);
    if (!e) {
        e = vfs_replace(st, tmp, tl, p, len);
        /* A failed replace with the target gone (FAT: removed, then the
         * rename failed): the temporary is the only copy, keep it (§5.6). */
        if (e && vfs_stat(st, p, len, &sz, &dir) != GOGO_E_OK) return e;
    }
    if (e) vfs_remove(st, tmp, tl);
    return e;
}

/* ---- the builtin ---- */

#if GOGO_FS_ASYNC
static uint32_t fs_async(Vm *vm, Actor *a, uint32_t ra, uint32_t rb, int32_t op, bool two);

/* While attached: the call is on a mount kept on the VM thread
 * (VfsState.sync), or on a File opened there; the synchronous code below
 * runs it. Anything else (an asynchronous mount, a bad path, no such
 * File) goes to fs_async, which decides it the same way. */
static bool sync_call(Vm *vm, const Actor *a, int32_t op, const term *R, uint32_t rb) {
    VfsState *st = vm->vfs;
    switch (op) {
    case FS_READ: case FS_WRITE: case FS_SYNC: case FS_SIZE: case FS_WRITEAT: {
        Port *f = file_of(vm, a, R[rb + 1]);
        if (!f || f->state[0] >= VFS_NSLOTS(st)) return false;
        const VfsSlot *x = &VFS_SLOTS(st)[f->state[0]];
        return x->used && !(x->used & VFS_S_ASYNC);
    }
    default: {
        char p[VFS_PATH_MAX + 1];
        uint32_t n;
        if (!arg_path(vm, a, R[rb + 1], p, &n)) return false;
        int mi = vfs_mount_of(st, p, n);
        return mi >= 0 && st->sync[mi];
    }
    }
}
#endif

static uint32_t fs_builtin(Vm *vm, Actor *a, uint32_t ra, uint32_t rb, uint32_t rc, uint32_t nregs) {
    term *R = (term *)a->mem + a->fp;
    VfsState *st = vm->vfs;
    int32_t op, i = 0;
    if (rc == 0 || !int_val(vm, a, R[rb], &op) || op < 0 || op >= FS_OPENERR || rc != 1u + n_args[op])
        return R_BAD_CODE;
    bool two = (TWO_RESULTS >> op) & 1u;
    if (two && ra + 1u >= nregs) return R_BAD_CODE;
#if GOGO_FS_ASYNC
    if (st->as && !sync_call(vm, a, op, R, rb)) return fs_async(vm, a, ra, rb, op, two);
#endif
    char pa[VFS_PATH_MAX + 1], pb[VFS_PATH_MAX + 1];
    uint32_t la = 0, lb = 0, n = 0;
    const uint8_t *data = NULL;
    Port *f = NULL;
    term x = R[rb + 1], y = rc > 2u ? R[rb + 2] : T_NIL, res = T_NIL;
    int e = GOGO_E_OK;

    /* Decode. */
    switch (op) {
    case FS_READ: case FS_WRITE: case FS_SYNC: case FS_SIZE: case FS_WRITEAT:
        f = file_of(vm, a, x);
        if (op == FS_READ && !int_val(vm, a, y, &i)) return R_BAD_CODE;
        if (op == FS_WRITE && !arg_data(vm, a, y, &data, &n)) return R_BAD_CODE;
        if (op == FS_WRITEAT && (!int_val(vm, a, y, &i) || !arg_data(vm, a, R[rb + 3], &data, &n))) return R_BAD_CODE;
        if (!f) e = GOGO_E_CLOSED;
        break;
    default:
        if (!arg_path(vm, a, x, pa, &la)) return R_BAD_CODE;
        if ((op == FS_OPEN || op == FS_READFILE) && !int_val(vm, a, y, &i)) return R_BAD_CODE;
        if (op == FS_WRITEFILE && !arg_data(vm, a, y, &data, &n)) return R_BAD_CODE;
        if (op == FS_RENAME && !arg_path(vm, a, y, pb, &lb)) return R_BAD_CODE;
    }

    int slot = f ? (int)f->state[0] : -1;
    int32_t v = 0, w = 0;
    bool d = false;
    switch (op) {
    case FS_OPEN: {
        uint32_t k = 0;
        while (k < vm->port_n && port_at(vm, k)->drv) k++;
        res = T_ZEROPID;
        if (k >= vm->port_max) e = GOGO_E_TOOMANY;
        else if ((uint32_t)a->mem_words + actor_charged_words(a) + CHARGE_WORDS > actor_max_words(a))
            e = GOGO_E_NOMEMORY;
        else if (!(e = vfs_open(st, pa, la, i, &slot))) {
            int32_t c = slot;
            res = port_open_with(vm, a, &file_drv, &c, 1);   /* no GC */
            if (res == T_NIL) {
                vfs_close(st, slot);
                res = T_ZEROPID;
                e = vm->open_err;               /* the port layer's reason (port.h) */
            } else {
                term native = res;              /* the language's PID (a wide VM boxes it; may GC) */
                uint32_t why = pid_box(vm, a, native, &res);
                if (why) { port_close(vm, native); return why; }
            }
        }
        break;
    }
    case FS_READ:
        res = T_EMPTYBYTES;
        if (e || vfs_slot_mode(st, slot) != VFS_READ) { e = GOGO_E_CLOSED; break; }
        if (i <= 0) break;
        if (i > VFS_READ_MAX) i = VFS_READ_MAX;
        if ((e = vfs_size(st, slot, &v))) break;
        v = v > (int32_t)f->state[1] ? v - (int32_t)f->state[1] : 0;   /* left to read */
        if (v > i) v = i;
        e = read_bytes(vm, a, slot, (uint32_t)v, &res);   /* may GC; f stays valid */
        if (!e) f->state[1] += (uint32_t)v;
        break;
    case FS_WRITE:
        if (!e) e = vfs_write(st, slot, data, n);
        break;
    case FS_WRITEAT:
        if (!e) e = i < 0 ? GOGO_E_BADPATH : vfs_write_at(st, slot, (uint32_t)i, data, n);
        break;
    case FS_SYNC:
        if (!e) e = vfs_sync(st, slot);
        break;
    case FS_SIZE:
        if (!e) e = vfs_size(st, slot, &v);
        if (e) v = 0;
        res = term_from_int(v);
        if (!term_int_fits(v)) {                                   /* boxed */
            uint32_t o = heap_alloc(vm, a, 2, NULL, 0), k = 0;
            res = o == UINT32_MAX ? T_NIL : field_int(a, o, &k, v);
        }
        break;
    case FS_READFILE:
        res = T_EMPTYBYTES;
        if ((e = vfs_open(st, pa, la, VFS_READ, &slot))) break;
        e = vfs_size(st, slot, &v);
        if (!e && v > i) e = GOGO_E_NOMEMORY;
        if (!e) e = read_bytes(vm, a, slot, (uint32_t)v, &res);   /* may GC */
        vfs_close(st, slot);
        break;
    case FS_WRITEFILE:
        e = write_file(st, pa, la, data, n);
        break;
    case FS_STAT:
        if ((e = vfs_stat(st, pa, la, &v, &d))) { v = 0; d = false; }
        res = new_pair(vm, a, TYPE_FS_INFO, v, d, true);
        break;
    case FS_READDIR:
        e = read_dir(vm, a, pa, la, &res);
        break;
    case FS_MKDIR:
        e = vfs_mkdir(st, pa, la);
        break;
    case FS_REMOVE:
        e = vfs_remove(st, pa, la);
        break;
    case FS_RENAME:
        e = vfs_rename(st, pa, la, pb, lb);
        break;
    default: /* FS_USAGE */
        if ((e = vfs_usage(st, pa, la, &v, &w))) v = w = 0;
        res = new_pair(vm, a, TYPE_FS_SPACE, v, w, false);
        break;
    }
    if (res == T_NIL && two) return R_OUT_OF_MEMORY;   /* a 4-word result did not fit */
    R = (term *)a->mem + a->fp;
    if (two) R[ra + 1] = term_from_int(e);
    R[ra] = two ? res : term_from_int(e);
    return R_NORMAL;
}

#if GOGO_FS_ASYNC
/* ---- Non-blocking B_FS (vfs.h "Non-blocking execution"; server builds) ----
 *
 * A call is a Wait, found by the caller's PID. Its first run decides what
 * the synchronous code decides before touching the medium (the same
 * checks, in the same order) and reserves the slots it needs; then each
 * step is one VfsReq through the executor, and the actor waits
 * (VM_BUILTIN_PARK). The completion wakes it; it runs B_FS again, which
 * finds the Wait DONE and either sends the next step (the next 64 KiB of a
 * large write, say) or builds the result on the actor's heap, as the
 * synchronous code does. Every data argument is read again from the
 * registers when a step is sent (GC may have moved it); the registers do
 * not change while the actor waits.
 *
 * Room. When the executor has no room (VFS_X_AGAIN) the Wait joins a FIFO;
 * completions (and a 2 ms retry while it is not empty) give its head a
 * TURN: the actor is woken and sends again. A new call goes behind a
 * non-empty FIFO. A budget refusal (VFS_X_NOMEM) is NoMemory.
 *
 * Files. A file slot holds one reference to its VfsFile; each request
 * holds one more. Closing a File whose request still runs marks the slot
 * CLOSING (gone for the program, still counted); the request's completion
 * then sends a CLOSE, which hands the slot's reference to the executor:
 * whoever drops the last reference closes the descriptor, so a stuck
 * request keeps it open (and its number unused) until it returns. A
 * request that runs past the domain's timeout is cancelled: Timeout, and a
 * File it used is DEAD (Closed for every op) until the program closes it.
 * An actor that dies while it waits is noticed when its completion
 * arrives (counted as late): what the call held is released then. */

enum { W_RUN, W_DONE, W_FIFO, W_TURN };
/* A ReadFile past its first piece is bigger than inline Bytes: a handle. */
typedef char rf_first_is_a_handle[RF_FIRST > GOGO_BYTES_INLINE ? 1 : -1];

#define RETRY_MS 2u
#define SWEEP_MS 100u
#define RES_BYTES ((uint32_t)sizeof(VfsRes))
#define CLOSE_COOKIE(slot) ((((uint64_t)(uint32_t)((slot) + 1)) << 1) | 1u)

typedef struct Wait {
    struct Wait *fnext, *fprev;      /* the FIFO */
    struct Wait *wnext, *wprev;      /* woken (DONE, TURN), checked for a dead actor */
    struct Wait *dnext, *dprev;      /* every Wait, oldest first (deadlines) */
    term pid;
    uint8_t op, step, st;
    bool timed_out, in_fifo, woken;
    bool orphan;                     /* its caller is gone (died, or got Timeout): out of the table */
    uint16_t tag;                    /* the caller's incarnation mark (Actor.pad16) */
    int slot, slot2;                 /* its slots (-1: none) */
    uint64_t ticket, deadline, t0;   /* deadline: vm_now ms, 0 none; t0: now_us at the start */
    uint32_t pos, total, sent;       /* progress of a piecewise call; bytes in the request out */
    void *done;                      /* the completion while DONE */
    const VfsRes *res;               /* its result (&rc; NULL: never ran) */
    const uint8_t *rdata;            /* the bytes after it */
    VfsRes rc;
    uint8_t *buf;                    /* ReadDir: the names so far (charged) */
    term hold;                       /* ReadFile: the result Bytes (a handle), pinned for the caller */
    bool held;
    uint32_t buf_n, buf_cap;
    VfsReq q;                        /* the request; q.file: the call's file */
} Wait;

typedef struct { VfsFile *file; int slot; } Pending;

typedef struct VfsAsync VfsAsync;
struct VfsAsync {
    const VfsExecutor *ex;
    uint32_t max_open, timeout_ms;
    Wait **tab;                      /* open addressing by PID; TOMB marks a removed entry */
    uint32_t cap, used, count;
    Wait *fifo, *fifo_tail, *woken, *dl, *dl_tail;
    uint32_t fifo_n;
    Pending *closes;                 /* CLOSEs not sent yet (no room) */
    uint32_t n_closes, cap_closes;
    uint32_t inflight;               /* requests sent and not taken, CLOSEs included */
    uint32_t owed;                   /* slots holding a close not sent yet (VFS_S_CLOSEQ) */
    uint64_t retry_at, sweep_at;
    uint16_t next_tag;
    VfsAsyncStats *stats, own;
};

#define TOMB ((Wait *)(uintptr_t)1)
#define STAT_ADD(as, f, n) __atomic_add_fetch(&(as)->stats->f, (uint64_t)(n), __ATOMIC_RELAXED)
#define STAT_SET(as, f, n) __atomic_store_n(&(as)->stats->f, (uint64_t)(n), __ATOMIC_RELAXED)

void vfs_async_stats_read(const VfsAsyncStats *live, VfsAsyncStats *out) {
    const uint64_t *src = (const uint64_t *)(const void *)live;
    uint64_t *dst = (uint64_t *)(void *)out;
    for (size_t i = 0; i < sizeof *out / sizeof(uint64_t); i++) dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
}
uint64_t vfs_async_percentile(const VfsAsyncStats *s, uint32_t q) {
    uint64_t n = 0, seen = 0;
    for (uint32_t i = 0; i < VFS_LAT_BUCKETS; i++) n += s->lat[i];
    if (!n) return 0;
    uint64_t want = (n * q + 99u) / 100u;
    if (!want) want = 1;
    for (uint32_t i = 0; i < VFS_LAT_BUCKETS; i++)
        if ((seen += s->lat[i]) >= want) return (uint64_t)1 << i;
    return (uint64_t)1 << (VFS_LAT_BUCKETS - 1u);
}

static VfsSlot *slot_at(VfsState *st, int i) { return &VFS_SLOTS(st)[i]; }

/* ---- the PID table ---- */

static uint32_t pid_hash(term pid) { return (uint32_t)pid * 2654435761u; }

static Wait *wfind(const VfsAsync *as, term pid) {
    if (!as->cap) return NULL;
    for (uint32_t i = pid_hash(pid) & (as->cap - 1u);; i = (i + 1u) & (as->cap - 1u)) {
        Wait *w = as->tab[i];
        if (!w) return NULL;
        if (w != TOMB && w->pid == pid) return w;
    }
}
static void wput(VfsAsync *as, Wait *w) {
    uint32_t i = pid_hash(w->pid) & (as->cap - 1u);
    while (as->tab[i] && as->tab[i] != TOMB) i = (i + 1u) & (as->cap - 1u);
    if (!as->tab[i]) as->used++;
    as->tab[i] = w;
}
static bool winsert(Vm *vm, VfsAsync *as, Wait *w) {
    if ((as->used + 1u) * 4u > as->cap * 3u) {
        uint32_t cap = as->cap ? as->cap : 16u;
        while ((as->count + 1u) * 2u > cap) cap *= 2u;
        Wait **old = as->tab, **tab = vm_chunk_alloc(vm, cap * sizeof *tab);
        uint32_t ocap = as->cap;
        if (!tab) return false;
        memset(tab, 0, cap * sizeof *tab);
        as->tab = tab; as->cap = cap; as->used = 0;
        for (uint32_t i = 0; i < ocap; i++) if (old[i] && old[i] != TOMB) wput(as, old[i]);
        if (old) vm_chunk_free(vm, old, ocap * sizeof *old);
    }
    wput(as, w);
    as->count++;
    return true;
}
static void wdelete(VfsAsync *as, Wait *w) {
    for (uint32_t i = pid_hash(w->pid) & (as->cap - 1u);; i = (i + 1u) & (as->cap - 1u))
        if (as->tab[i] == w) { as->tab[i] = TOMB; as->count--; return; }
}

/* ---- lists ---- */

static void fifo_add(VfsAsync *as, Wait *w, bool head) {
    w->in_fifo = true; w->st = W_FIFO;
    if (head) { w->fprev = NULL; w->fnext = as->fifo; if (as->fifo) as->fifo->fprev = w; else as->fifo_tail = w; as->fifo = w; }
    else { w->fnext = NULL; w->fprev = as->fifo_tail; if (as->fifo_tail) as->fifo_tail->fnext = w; else as->fifo = w; as->fifo_tail = w; }
    as->fifo_n++;
    STAT_SET(as, queued, as->fifo_n);
    STAT_ADD(as, queued_total, 1);
}
static void fifo_del(VfsAsync *as, Wait *w) {
    if (!w->in_fifo) return;
    if (w->fprev) w->fprev->fnext = w->fnext; else as->fifo = w->fnext;
    if (w->fnext) w->fnext->fprev = w->fprev; else as->fifo_tail = w->fprev;
    w->in_fifo = false; as->fifo_n--;
    STAT_SET(as, queued, as->fifo_n);
}
static void woken_add(VfsAsync *as, Wait *w) {
    if (w->woken) return;
    w->woken = true; w->wprev = NULL; w->wnext = as->woken;
    if (as->woken) as->woken->wprev = w;
    as->woken = w;
}
static void woken_del(VfsAsync *as, Wait *w) {
    if (!w->woken) return;
    if (w->wprev) w->wprev->wnext = w->wnext; else as->woken = w->wnext;
    if (w->wnext) w->wnext->wprev = w->wprev;
    w->woken = false;
}

/* ---- slots and files ---- */

/* The table doubles (from 8) up to max_open when a reservation finds it full. */
static bool slots_grow(Vm *vm, VfsState *st, VfsAsync *as) {
    uint32_t n = VFS_NSLOTS(st), m = n * 2u;
    if (n >= as->max_open) return false;
    if (m > as->max_open) m = as->max_open;
    VfsSlot *t = vm_chunk_alloc(vm, m * sizeof *t);
    if (!t) return false;
    memset(t, 0, m * sizeof *t);
    memcpy(t, VFS_SLOTS(st), n * sizeof *t);
    if (st->slots) vm_chunk_free(vm, st->slots, n * sizeof *t);
    st->slots = t;
    st->n_slots = m;
    return true;
}

static void slot_free(VfsState *st, int i) { if (i >= 0) slot_at(st, i)->used = 0; }

/* False: no VM memory for the list (nothing kept). */
static bool close_queue(Vm *vm, VfsAsync *as, VfsFile *f, int slot) {
    if (as->n_closes == as->cap_closes) {
        uint32_t cap = as->cap_closes ? as->cap_closes * 2u : 8u;
        Pending *t = vm_chunk_alloc(vm, cap * sizeof *t);
        if (!t) return false;
        if (as->closes) { memcpy(t, as->closes, as->n_closes * sizeof *t); vm_chunk_free(vm, as->closes, as->cap_closes * sizeof *t); }
        as->closes = t; as->cap_closes = cap;
    }
    as->closes[as->n_closes++] = (Pending){ f, slot };
    return true;
}
static bool close_send(VfsAsync *as, VfsFile *f, int slot) {
    VfsReq q;
    uint64_t ticket;
    memset(&q, 0, sizeof q);
    q.kind = VFS_Q_CLOSE;
    q.be = f->be; q.ctx = f->ctx;
    q.file = f;   /* the slot's (or the call's) reference, handed over */
    if (as->ex->submit(as->ex->ctx, &q, NULL, 0, RES_BYTES, CLOSE_COOKIE(slot), &ticket) != VFS_X_OK) return false;
    as->inflight++;
    STAT_SET(as, running, as->inflight);
    return true;
}
/* The owner's reference to f goes to a CLOSE. f NULL: just the slot.
 * idle (no request of the caller runs on f): a file that is not open is
 * dropped here, at once. */
static void retire(Vm *vm, VfsAsync *as, VfsFile *f, int slot, bool idle) {
    if (slot >= 0) {
        VfsSlot *s = slot_at(vm->vfs, slot);
        s->used = (uint8_t)((s->used | VFS_S_CLOSING) & ~VFS_S_BUSY);
        s->f.p = NULL;
    }
    if (!f || (idle && !f->opened)) {
        if (f) vfs_file_unref(f);
        slot_free(vm->vfs, slot);
        return;
    }
    /* No request of the caller on f: the slot is free at once, as a
     * board's Close frees it (Close then Open never sees TooMany); the
     * descriptor closes on a pool thread. Else the slot stays CLOSING
     * until the CLOSE completes. */
    int cs = idle ? -1 : slot;
    if ((!as->n_closes && close_send(as, f, cs)) || close_queue(vm, as, f, cs)) {
        if (idle) slot_free(vm->vfs, slot);
        return;
    }
    /* No room in the executor and no VM memory to queue the close: the
     * slot keeps the reference (CLOSING, a close owed) and the close goes
     * when room comes back (src_drain). Never closed here: on a board the
     * VM thread must not call the medium while the helper may be in it. */
    if (slot >= 0) {
        VfsSlot *s = slot_at(vm->vfs, slot);
        s->used = (uint8_t)(s->used | VFS_S_CLOSING | VFS_S_CLOSEQ);
        s->f.p = f;
        as->owed++;
        if (!as->retry_at) as->retry_at = vm_now(vm) + RETRY_MS;
        return;
    }
    /* No slot to keep it in: a timed-out request's File (server builds
     * only: boards have no fs timeout); the host's medium is thread-safe. */
    vfs_file_unref(f);
}

/* The closes the slots still owe (VFS_S_CLOSEQ), as room allows. */
static void send_owed(Vm *vm, VfsAsync *as) {
    VfsState *st = vm->vfs;
    for (uint32_t i = 0; as->owed && i < VFS_NSLOTS(st); i++) {
        VfsSlot *s = slot_at(st, (int)i);
        if (!(s->used & VFS_S_CLOSEQ)) continue;
        VfsFile *f = s->f.p;
        if (!((!as->n_closes && close_send(as, f, (int)i)) || close_queue(vm, as, f, (int)i))) return;
        s->used &= (uint8_t)~VFS_S_CLOSEQ;   /* CLOSING until its CLOSE completes */
        s->f.p = NULL;
        as->owed--;
    }
}

static void async_close(Vm *vm, int slot) {
    VfsState *st = vm->vfs;
    if (slot < 0 || slot >= (int)VFS_NSLOTS(st)) return;
    VfsSlot *s = slot_at(st, slot);
    if (!s->used || (s->used & VFS_S_CLOSING)) return;
    if (!(s->used & VFS_S_ASYNC)) { vfs_close(st, slot); return; }
    if (s->used & VFS_S_BUSY) {             /* its request's completion retires it */
        s->used |= VFS_S_CLOSING;
        if (s->f.p) __atomic_store_n(&((VfsFile *)s->f.p)->dropped, 1, __ATOMIC_RELEASE);   /* skipped if still queued */
        return;
    }
    retire(vm, st->as, s->f.p, slot, true);
}

/* ---- waits ---- */

static void wake(Vm *vm, term pid) {
    Actor *a = actor_lookup(vm, pid);
    if (a && a->state == A_WAITING) {
        a->state = A_RUNNABLE;
        runq_push(vm, a);
    }
}

static void done_release(VfsAsync *as, Wait *w) {
    if (w->done) as->ex->done(as->ex->ctx, w->done);
    w->done = NULL;
    w->res = NULL;
}
static void buf_free(VfsAsync *as, Wait *w) {
    if (!w->buf) return;
    as->ex->file_free(w->buf);
    as->ex->uncharge(as->ex->ctx, w->buf_cap);
    w->buf = NULL;
    w->buf_n = w->buf_cap = 0;
}
/* Room for n more bytes in w's buffer (charged), at most limit in all:
 * false is NoMemory. */
static bool buf_room(VfsAsync *as, Wait *w, uint32_t n, uint32_t limit) {
    if (w->buf_cap - w->buf_n >= n) return true;
    if (n > limit - w->buf_n) return false;
    uint32_t cap = w->buf_cap ? w->buf_cap : 4096u;
    while (cap - w->buf_n < n) cap = cap > limit / 2u ? limit : cap * 2u;
    if (!as->ex->charge(as->ex->ctx, cap)) return false;
    uint8_t *b = as->ex->file_alloc(cap);
    if (!b) { as->ex->uncharge(as->ex->ctx, cap); return false; }
    uint32_t used = w->buf_n;
    if (used) memcpy(b, w->buf, used);
    buf_free(as, w);
    w->buf = b;
    w->buf_n = used;
    w->buf_cap = cap;
    return true;
}

/* Frees w (its result and buffer too). */
static void wait_free(Vm *vm, VfsAsync *as, Wait *w) {
    done_release(as, w);
    buf_free(as, w);
    fifo_del(as, w);
    woken_del(as, w);
    if (w->dprev) w->dprev->dnext = w->dnext; else as->dl = w->dnext;
    if (w->dnext) w->dnext->dprev = w->dprev; else as->dl_tail = w->dprev;
    if (!w->orphan) wdelete(as, w);
    vm_chunk_free(vm, w, sizeof *w);
}
/* Releases what w holds for its call: its slots and its own file. idle:
 * no request of it runs now. timeout: a File it used turns DEAD. */
static void cleanup(Vm *vm, VfsAsync *as, Wait *w, bool timeout, bool idle) {
    VfsState *st = vm->vfs;
    switch (w->op) {
    case FS_OPEN: case FS_READFILE: case FS_WRITEFILE:
        /* An unfinished WriteFile with nothing running: its temporary is
         * removed (WFEND aborting), its slot kept until that is done. */
        if (w->op == FS_WRITEFILE && idle && w->step >= 1 && w->slot >= 0 && w->q.file->opened) {
            VfsReq q = w->q;
            uint64_t ticket;
            q.kind = VFS_Q_WFEND;
            q.err = GOGO_E_CLOSED;
            if (!as->n_closes &&
                as->ex->submit(as->ex->ctx, &q, NULL, 0, RES_BYTES, CLOSE_COOKIE(w->slot), &ticket) == VFS_X_OK) {
                as->inflight++;                  /* the call's reference went with it */
                VfsSlot *s = slot_at(st, w->slot);
                s->used = (uint8_t)((s->used | VFS_S_CLOSING) & ~VFS_S_BUSY);
                w->slot = -1;
            }
        }
        if (w->slot >= 0) retire(vm, as, w->q.file, w->slot, idle);   /* the call's own file */
        w->slot = -1;
        if (w->slot2 >= 0) slot_free(st, w->slot2);
        w->slot2 = -1;
        break;
    case FS_READ: case FS_WRITE: case FS_WRITEAT: case FS_SYNC: case FS_SIZE: {
        if (w->slot < 0) break;
        VfsSlot *s = slot_at(st, w->slot);
        if (s->used & VFS_S_CLOSING) retire(vm, as, s->f.p, w->slot, idle);
        else if (timeout) {
            VfsFile *f = s->f.p;
            s->used = (uint8_t)((s->used | VFS_S_DEAD) & ~VFS_S_BUSY);
            s->f.p = NULL;
            if (f) retire(vm, as, f, -1, idle);
        } else s->used &= (uint8_t)~VFS_S_BUSY;
        w->slot = -1;
        break;
    }
    default:
        break;
    }
    buf_free(as, w);
}
static void abandon(Vm *vm, VfsAsync *as, Wait *w) {
    if (!w->timed_out) STAT_ADD(as, cancelled, 1);
    done_release(as, w);
    cleanup(vm, as, w, w->timed_out, true);   /* timed out: a File it used stays DEAD */
    wait_free(vm, as, w);
}

/* w's caller, if it still waits for w: alive, the same incarnation (PIDs
 * are reused: a new Actor with the same PID has another tag), not
 * orphaned. */
static Actor *live(Vm *vm, const Wait *w) {
    if (w->orphan) return NULL;
    Actor *a = actor_lookup_live(vm, w->pid);
    return a && a->pad16 == w->tag ? a : NULL;
}

/* w leaves the PID table: its caller no longer waits for it; a request
 * still running keeps it (and its slots, so the path rules hold) until
 * it returns. */
static void orphan(VfsAsync *as, Wait *w) {
    if (w->orphan) return;
    wdelete(as, w);
    w->orphan = true;
    w->deadline = 0;
    fifo_del(as, w);
    woken_del(as, w);
}

/* Sends w's request (data: n bytes after the header) with cap result
 * bytes; the request takes a reference to the call's file. */
static int send(VfsAsync *as, Wait *w, const uint8_t *data, uint32_t n, uint32_t cap) {
    if (w->q.file) vfs_file_ref(w->q.file);
    int r = as->ex->submit(as->ex->ctx, &w->q, data, n, cap, (uint64_t)(uintptr_t)w, &w->ticket);
    if (r != VFS_X_OK) {
        if (w->q.file) vfs_file_unref(w->q.file);   /* never the last: the call holds one */
        return r;
    }
    w->st = W_RUN;
    w->sent = n;
    as->inflight++;
    STAT_SET(as, running, as->inflight);
    return r;
}

/* The bytes of a string, Bytes or []byte argument again (step sends). */
static void data_arg(Vm *vm, Actor *a, uint32_t r, const uint8_t **p, uint32_t *n) {
    if (!arg_data(vm, a, ((term *)a->mem + a->fp)[r], p, n)) { *p = NULL; *n = 0; }
}

/* Sends w's current step; VFS_X_*. */
static int step_send(Vm *vm, VfsAsync *as, Actor *a, Wait *w, uint32_t rb) {
    const uint8_t *p = NULL;
    uint32_t n = 0, k;
    VfsReq *q = &w->q;
    if (w->op != FS_RENAME) q->flags = 0;   /* RENAME: its owner-decided flags (vfs_q_rename) */
    switch (w->op) {
    case FS_OPEN: q->kind = VFS_Q_OPEN; return send(as, w, NULL, 0, RES_BYTES);
    case FS_READ: q->kind = VFS_Q_READ; return send(as, w, NULL, 0, RES_BYTES + q->n);
    case FS_SYNC: q->kind = VFS_Q_SYNC; return send(as, w, NULL, 0, RES_BYTES);
    case FS_SIZE: q->kind = VFS_Q_SIZE; return send(as, w, NULL, 0, RES_BYTES);
    case FS_WRITE: case FS_WRITEAT:
        data_arg(vm, a, rb + (w->op == FS_WRITE ? 2u : 3u), &p, &n);
        if (n > w->total) n = w->total;
        k = n - w->pos < VFS_CHUNK ? n - w->pos : VFS_CHUNK;
        if (w->op == FS_WRITE) q->kind = VFS_Q_WRITE;
        else {
            q->kind = VFS_Q_WRITEAT;
            q->off = (uint32_t)w->slot2 + w->pos;   /* slot2 holds WriteAt's offset */
            if (!w->pos) q->flags = VFS_QF_FIRST;
        }
        return send(as, w, p + w->pos, k, RES_BYTES);
    case FS_READFILE:
        if (w->step == 0) { q->kind = VFS_Q_RFOPEN; q->n = RF_FIRST; return send(as, w, NULL, 0, RES_BYTES + RF_FIRST); }
        q->kind = VFS_Q_READ;
        q->off = w->pos;
        q->n = w->total - w->pos < VFS_CHUNK ? w->total - w->pos : VFS_CHUNK;
        q->total = w->total;
        if (w->pos + q->n == w->total) q->flags = VFS_QF_LAST;
        return send(as, w, NULL, 0, RES_BYTES + q->n);
    case FS_WRITEFILE:
        if (w->step == 0) { q->kind = VFS_Q_WFBEGIN; return send(as, w, NULL, 0, RES_BYTES); }
        if (w->step == 2) { q->kind = VFS_Q_WFEND; return send(as, w, NULL, 0, RES_BYTES); }
        data_arg(vm, a, rb + 2u, &p, &n);
        if (n > w->total) n = w->total;
        k = n - w->pos < VFS_CHUNK ? n - w->pos : VFS_CHUNK;
        q->kind = VFS_Q_WRITE;
        return send(as, w, p + w->pos, k, RES_BYTES);
    case FS_READDIR:
        q->off = w->pos;   /* entries so far */
        return send(as, w, NULL, 0, RES_BYTES + DIR_PIECE);
    default:               /* STAT, MKDIR, REMOVE, RENAME, USAGE: kind set at the start */
        return send(as, w, NULL, 0, RES_BYTES);
    }
}

/* The value a two-result call gives with an error. May GC; T_NIL: no room. */
static term zero_result(Vm *vm, Actor *a, int op) {
    switch (op) {
    case FS_OPEN: return T_ZEROPID;
    case FS_READ: case FS_READFILE: return T_EMPTYBYTES;
    case FS_SIZE: return term_from_int(0);
    case FS_STAT: return new_pair(vm, a, TYPE_FS_INFO, 0, 0, true);
    case FS_READDIR: return T_NILSLICE;
    case FS_USAGE: return new_pair(vm, a, TYPE_FS_SPACE, 0, 0, false);
    default: return T_NIL;
    }
}

/* Writes the result (res for a two-result op) and frees w. */
static uint32_t finish(Vm *vm, VfsAsync *as, Actor *a, Wait *w, uint32_t ra, bool two, term res, int e) {
    uint64_t us = as->ex->now_us() - w->t0;
    uint32_t b = 0;
    while (b + 1u < VFS_LAT_BUCKETS && us >= ((uint64_t)1 << b)) b++;
    STAT_ADD(as, ops, 1);
    STAT_ADD(as, lat[b], 1);
    if (e == GOGO_E_NOMEMORY) STAT_ADD(as, nomem, 1);
    if (a->pad16 == w->tag) a->pad16 = 0;
    wait_free(vm, as, w);
    if (res == T_NIL && two) return R_OUT_OF_MEMORY;   /* a 4-word result did not fit */
    term *R = (term *)a->mem + a->fp;
    if (two) R[ra + 1] = term_from_int(e);
    R[ra] = two ? res : term_from_int(e);
    return R_NORMAL;
}
static uint32_t fail(Vm *vm, VfsAsync *as, Actor *a, Wait *w, uint32_t ra, bool two, int e) {
    done_release(as, w);
    cleanup(vm, as, w, false, true);
    return finish(vm, as, a, w, ra, two, two ? zero_result(vm, a, w->op) : T_NIL, e);
}

/* Sends the current step, or queues it; PARK unless it failed. */
static uint32_t go(Vm *vm, VfsAsync *as, Actor *a, Wait *w, uint32_t ra, uint32_t rb, bool two, bool turned) {
    if (as->fifo && !turned) { fifo_add(as, w, false); return VM_BUILTIN_PARK; }
    int r = step_send(vm, as, a, w, rb);
    if (r == VFS_X_OK) return VM_BUILTIN_PARK;
    if (r == VFS_X_AGAIN) {
        fifo_add(as, w, turned);
        if (!as->retry_at) as->retry_at = vm_now(vm) + RETRY_MS;
        return VM_BUILTIN_PARK;
    }
    return fail(vm, as, a, w, ra, two, GOGO_E_NOMEMORY);
}

/* A []string of the names in w's buffer (ReadDir's pieces), as read_dir
 * builds it. NoMemory if it does not fit. May GC. */
static int dir_build(Vm *vm, Actor *a, const uint8_t *b, uint32_t len, term *out) {
    uint32_t n = 0, words = 7, i;
    *out = T_NILSLICE;
    for (i = 0; i + 2u <= len && i + 2u + b[i + 1u] <= len; i += 2u + b[i + 1u]) {
        n++;
        words += 2u + ((uint32_t)b[i + 1u] + (b[i] ? 1u : 0u) + 3u) / 4u;
        if (words > HEAP_MAX_WORDS) return GOGO_E_NOMEMORY;
    }
    if (!n) return GOGO_E_OK;
    words += n;
    if (words > HEAP_MAX_WORDS) return GOGO_E_NOMEMORY;
    uint32_t o = heap_alloc(vm, a, words, NULL, 0);
    if (o == UINT32_MAX) return GOGO_E_NOMEMORY;
    uint32_t *m = a->mem + o, arr = o + 5u, next = arr + 2u + n, k = 0;
    m[0] = hdr_make(5, K_SLICE);
    m[1] = 0;
    m[2] = m[3] = n;
    m[4] = term_from_ref(arr);
    m[5] = hdr_make(2u + n, K_ARRAY);
    m[6] = n;
    for (i = 0; k < n; i += 2u + b[i + 1u], k++) {
        uint32_t len1 = b[i + 1u], dir = b[i] ? 1u : 0u, w = 2u + (len1 + dir + 3u) / 4u;
        uint32_t *s = a->mem + next;
        s[0] = hdr_make(w, K_STRING);
        s[1] = len1 + dir;
        s[w - 1u] = 0;
        memcpy(s + 2, b + i + 2u, len1);
        if (dir) ((uint8_t *)(s + 2))[len1] = '/';
        a->mem[arr + 2u + k] = term_from_ref(next);
        next += w;
    }
    *out = term_from_ref(o);
    return GOGO_E_OK;
}

/* Drops the pin a ReadFile keeps on its result (the caller lives). */
static void unhold(Vm *vm, Actor *a, Wait *w) {
    if (w->held) bytes_release(vm, a, w->hold);
    w->held = false;
}

/* The completion of w's step is in: the next step, or the result. */
static uint32_t resume(Vm *vm, VfsAsync *as, Actor *a, Wait *w, uint32_t ra, uint32_t rb, bool two) {
    VfsState *st = vm->vfs;
    if (w->timed_out) return finish(vm, as, a, w, ra, two, two ? zero_result(vm, a, w->op) : T_NIL, GOGO_E_TIMEOUT);
    const VfsRes *r = w->res;
    const uint8_t *d = r ? w->rdata : NULL;
    int e = r ? r->err : GOGO_E_IO;   /* never ran: the executor stopped */
    term res = T_NIL;
    uint8_t *bp;
    switch (w->op) {
    case FS_OPEN: {
        VfsFile *f = w->q.file;
        int slot = w->slot;
        done_release(as, w);
        if (e) {
            slot_free(st, slot);
            vfs_file_unref(f);           /* its request's is gone: the last, and never opened */
            w->slot = -1;
            return finish(vm, as, a, w, ra, two, T_ZEROPID, e);
        }
        int32_t c = slot;
        res = port_open_with(vm, a, &file_drv, &c, 1);   /* no GC */
        if (res == T_NIL) {
            retire(vm, as, f, slot, true);
            w->slot = -1;
            return finish(vm, as, a, w, ra, two, T_ZEROPID, vm->open_err);
        }
        VfsSlot *s = slot_at(st, slot);
        s->used = VFS_S_USED | VFS_S_ASYNC;
        s->f.p = f;
        w->slot = -1;
        {
            term native = res;                  /* the language's PID (a wide VM boxes it; may GC) */
            uint32_t why = pid_box(vm, a, native, &res);
            if (why) { port_close(vm, native); wait_free(vm, as, w); return why; }
        }
        return finish(vm, as, a, w, ra, two, res, GOGO_E_OK);
    }
    case FS_READ: {
        uint32_t n = r && !e ? r->n : 0;
        res = T_EMPTYBYTES;
        if (n) {
            term t;
            if (!new_bytes(vm, a, n, &t, &bp)) e = GOGO_E_NOMEMORY;   /* may GC; nothing consumed */
            else {
                memcpy(bp, d, n);
                res = t;
                Port *f = file_of(vm, a, ((term *)a->mem + a->fp)[rb + 1]);
                if (f) f->state[1] += n;
                STAT_ADD(as, bytes_r, n);
            }
        }
        done_release(as, w);
        cleanup(vm, as, w, false, true);
        return finish(vm, as, a, w, ra, two, res, e);
    }
    case FS_WRITE: case FS_WRITEAT:
        if (!e) { w->pos += w->sent; STAT_ADD(as, bytes_w, w->sent); }
        done_release(as, w);
        if (e || w->pos >= w->total || (slot_at(st, w->slot)->used & VFS_S_CLOSING)) {
            if (!e && w->pos < w->total) e = GOGO_E_CLOSED;   /* closed by another holder meanwhile */
            cleanup(vm, as, w, false, true);
            return finish(vm, as, a, w, ra, two, T_NIL, e);
        }
        return go(vm, as, a, w, ra, rb, two, true);
    case FS_SYNC:
        done_release(as, w);
        cleanup(vm, as, w, false, true);
        return finish(vm, as, a, w, ra, two, T_NIL, e);
    case FS_SIZE: {
        int32_t v = !e && r ? r->v : 0;
        done_release(as, w);
        cleanup(vm, as, w, false, true);
        res = term_from_int(v);
        if (!term_int_fits(v)) {                                   /* boxed */
            uint32_t o = heap_alloc(vm, a, 2, NULL, 0), k = 0;
            res = o == UINT32_MAX ? T_NIL : field_int(a, o, &k, v);
        }
        return finish(vm, as, a, w, ra, two, res, e);
    }
    case FS_READFILE:
        if (w->step == 0) {
            if (!e && r->closed) {                                 /* the whole file in one piece */
                res = T_EMPTYBYTES;
                if (r->n) {
                    term t;
                    if (!new_bytes(vm, a, r->n, &t, &bp)) e = GOGO_E_NOMEMORY;
                    else { memcpy(bp, d, r->n); res = t; STAT_ADD(as, bytes_r, r->n); }
                }
                done_release(as, w);
                cleanup(vm, as, w, false, true);
                return finish(vm, as, a, w, ra, two, res, e);
            }
            if (e) return fail(vm, as, a, w, ra, two, e);
            w->total = (uint32_t)r->v;
            done_release(as, w);
            /* The result, made now (as the synchronous code makes it
             * before reading: NoMemory reads nothing) and pinned for the
             * caller while the pieces come; each piece is copied in here,
             * on the owner thread, while the caller runs. More than
             * RF_FIRST bytes: a handle, whose block never moves. */
            {
                term t;
                if ((uint64_t)a->mem_words + actor_charged_words(a) + 2u + (w->total + 3u) / 4u > actor_max_words(a) ||
                    !new_bytes(vm, a, w->total, &t, &bp)) return fail(vm, as, a, w, ra, two, GOGO_E_NOMEMORY);   /* may GC */
                if (!bytes_retain(vm, a, t)) return fail(vm, as, a, w, ra, two, GOGO_E_NOMEMORY);
                w->hold = t;
                w->held = true;
            }
            w->step = 1;
            w->pos = 0;
            return go(vm, as, a, w, ra, rb, two, true);
        }
        if (e) { unhold(vm, a, w); return fail(vm, as, a, w, ra, two, e); }
        {
            uint32_t len;
            uint8_t *dst = (uint8_t *)(uintptr_t)bytes_data(vm, w->hold, &len);
            if (!dst || len != w->total || r->n > w->total - w->pos) {
                unhold(vm, a, w);
                return fail(vm, as, a, w, ra, two, GOGO_E_IO);
            }
            memcpy(dst + w->pos, d, r->n);
        }
        w->pos += r->n;
        STAT_ADD(as, bytes_r, r->n);
        done_release(as, w);
        if (w->pos < w->total) return go(vm, as, a, w, ra, rb, two, true);
        {
            term t = w->hold;
            w->held = false;
            cleanup(vm, as, w, false, true);
            uint32_t why = finish(vm, as, a, w, ra, two, t, e);   /* in the register first */
            /* Reachable again (a collection while it was only pinned
             * marked it unreached), then unpinned. */
            (void)bytes_adopt(vm, a, t);
            bytes_release(vm, a, t);
            return why;
        }
    case FS_WRITEFILE:
        done_release(as, w);
        if (w->step == 0) {
            if (e) return fail(vm, as, a, w, ra, two, e);
            w->step = w->total ? 1 : 2;
            return go(vm, as, a, w, ra, rb, two, true);
        }
        if (w->step == 1) {
            if (!e) { w->pos += w->sent; STAT_ADD(as, bytes_w, w->sent); }
            if (e) { w->q.err = e; w->step = 2; }
            else if (w->pos >= w->total) w->step = 2;
            return go(vm, as, a, w, ra, rb, two, true);
        }
        cleanup(vm, as, w, false, true);
        return finish(vm, as, a, w, ra, two, T_NIL, e);
    case FS_STAT: {
        int32_t v = !e && r ? r->v : 0;
        bool dir = !e && r && r->d;
        done_release(as, w);
        return finish(vm, as, a, w, ra, two, new_pair(vm, a, TYPE_FS_INFO, v, dir, true), e);
    }
    case FS_READDIR:
        if (e) return fail(vm, as, a, w, ra, two, e);
        if (!buf_room(as, w, r->n, HEAP_MAX_WORDS * 4u)) return fail(vm, as, a, w, ra, two, GOGO_E_NOMEMORY);
        if (r->n) memcpy(w->buf + w->buf_n, d, r->n);
        w->buf_n += r->n;
        w->pos += (uint32_t)r->v;
        if (r->more) { done_release(as, w); return go(vm, as, a, w, ra, rb, two, true); }
        done_release(as, w);
        e = dir_build(vm, a, w->buf, w->buf_n, &res);   /* may GC */
        if (e) res = T_NILSLICE;
        return finish(vm, as, a, w, ra, two, res, e);
    case FS_USAGE: {
        int32_t v = !e && r ? r->v : 0, x = !e && r ? r->w : 0;
        done_release(as, w);
        return finish(vm, as, a, w, ra, two, new_pair(vm, a, TYPE_FS_SPACE, v, x, false), e);
    }
    default:   /* MKDIR, REMOVE, RENAME */
        done_release(as, w);
        return finish(vm, as, a, w, ra, two, T_NIL, e);
    }
}

/* A slot reservation, growing the table when it is full. */
static int reserve(Vm *vm, VfsAsync *as, const char *p, uint32_t len, int mode, int *slot, VfsReq *q) {
    for (;;) {
        int e = vfs_q_reserve(vm->vfs, p, len, mode, slot, q);
        if (e != GOGO_E_TOOMANY || !slots_grow(vm, vm->vfs, as)) return e;
    }
}

/* WriteFile's temporary name, as write_file makes it. */
static int tmp_name(const char *p, uint32_t len, char *tmp, uint32_t *tl) {
    uint32_t slash = len, k;
    while (p[slash - 1u] != '/') slash--;
    k = len - slash;
    if (k > VFS_NAME_MAX - 4u) k = VFS_NAME_MAX - 4u;
    if (slash + k + 4u > VFS_PATH_MAX) k = slash + 4u > VFS_PATH_MAX ? 0u : VFS_PATH_MAX - 4u - slash;
    if (slash + k + 4u == len && vfs_path_hash(p + len - 4u, 4, true) == vfs_path_hash(".tmp", 4, true))
        k--;
    if (k > VFS_NAME_MAX || slash + k + 4u > VFS_PATH_MAX) return GOGO_E_BADPATH;   /* no room */
    memcpy(tmp, p, slash + k);
    memcpy(tmp + slash + k, ".tmp", 4);
    *tl = slash + k + 4u;
    return GOGO_E_OK;
}

static uint32_t fs_async(Vm *vm, Actor *a, uint32_t ra, uint32_t rb, int32_t op, bool two) {
    VfsState *st = vm->vfs;
    VfsAsync *as = st->as;
    Wait *w = wfind(as, a->id);
    if (w && (!a->pad16 || w->tag != a->pad16)) {
        /* A call of an earlier Actor with this PID (it died while its call
         * waited): never this Actor's. */
        bool running = w->st == W_RUN;
        orphan(as, w);
        STAT_ADD(as, late, running ? 0 : 1);
        if (!running) abandon(vm, as, w);
        w = NULL;
    }
    if (w) {
        if (w->op != (uint8_t)op) return R_BAD_CODE;   /* cannot happen: pc stayed on the call */
        if (w->st == W_RUN || w->st == W_FIFO) return VM_BUILTIN_PARK;   /* woken by something else */
        woken_del(as, w);
        if (w->st == W_TURN) return go(vm, as, a, w, ra, rb, two, true);
        return resume(vm, as, a, w, ra, rb, two);
    }

    /* The first run: decode as fs_builtin does. */
    term *R = (term *)a->mem + a->fp;
    char pa[VFS_PATH_MAX + 1], pb[VFS_PATH_MAX + 1];
    uint32_t la = 0, lb = 0, n = 0;
    int32_t i = 0;
    const uint8_t *data = NULL;
    Port *f = NULL;
    term x = R[rb + 1], y = R[rb + 2];
    int e = GOGO_E_OK;
    switch (op) {
    case FS_READ: case FS_WRITE: case FS_SYNC: case FS_SIZE: case FS_WRITEAT:
        f = file_of(vm, a, x);
        if (op == FS_READ && !int_val(vm, a, y, &i)) return R_BAD_CODE;
        if (op == FS_WRITE && !arg_data(vm, a, y, &data, &n)) return R_BAD_CODE;
        if (op == FS_WRITEAT && (!int_val(vm, a, y, &i) || !arg_data(vm, a, R[rb + 3], &data, &n))) return R_BAD_CODE;
        break;
    default:
        if (!arg_path(vm, a, x, pa, &la)) return R_BAD_CODE;
        if ((op == FS_OPEN || op == FS_READFILE) && !int_val(vm, a, y, &i)) return R_BAD_CODE;
        if (op == FS_WRITEFILE && !arg_data(vm, a, y, &data, &n)) return R_BAD_CODE;
        if (op == FS_RENAME && !arg_path(vm, a, y, pb, &lb)) return R_BAD_CODE;
    }

    Wait tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.slot = tmp.slot2 = -1;
    VfsReq *q = &tmp.q;
    VfsSlot *s = NULL;
    term res = T_NIL;
    if (f) {
        tmp.slot = (int)f->state[0];
        s = slot_at(st, tmp.slot);
        if (!(s->used & VFS_S_ASYNC) || (s->used & (VFS_S_DEAD | VFS_S_CLOSING | VFS_S_BUSY)) || !s->f.p) f = NULL;
    }
    switch (op) {
    case FS_OPEN: {
        uint32_t k = 0;
        while (k < vm->port_n && port_at(vm, k)->drv) k++;
        res = T_ZEROPID;
        if (k >= vm->port_max) e = GOGO_E_TOOMANY;
        else if ((uint32_t)a->mem_words + actor_charged_words(a) + CHARGE_WORDS > actor_max_words(a))
            e = GOGO_E_NOMEMORY;
        else e = reserve(vm, as, pa, la, i, &tmp.slot, q);
        if (e) break;
        if (!(q->file = vfs_file_new(q->be, q->ctx, as->ex->file_alloc, as->ex->file_free, 1))) {
            slot_free(st, tmp.slot);
            e = GOGO_E_NOMEMORY;
        }
        break;
    }
    case FS_READ:
        res = T_EMPTYBYTES;
        if (!f || s->mode != VFS_READ) { e = GOGO_E_CLOSED; break; }
        if (i <= 0) { res = T_EMPTYBYTES; f = NULL; break; }   /* nothing to do: OK */
        if (i > VFS_READ_MAX) i = VFS_READ_MAX;
        q->off = f->state[1];
        q->n = (uint32_t)i;
        break;
    case FS_WRITE:
        if (!f || s->mode == VFS_READ) { e = GOGO_E_CLOSED; break; }
        if (!n) f = NULL;                          /* nothing to write: OK */
        break;
    case FS_WRITEAT:   /* fs_builtin's order: Closed, BadPath, then vfs_write_at's */
        if (!f) { e = GOGO_E_CLOSED; break; }
        if (i < 0) { e = GOGO_E_BADPATH; break; }
        if (s->mode != VFS_WRITE) { e = GOGO_E_CLOSED; break; }
        if (!((VfsFile *)s->f.p)->be->write_at) { e = GOGO_E_IO; break; }
        if (!n) f = NULL;
        tmp.slot2 = i;                             /* the offset */
        break;
    case FS_SYNC:
        if (!f) e = GOGO_E_CLOSED;
        break;
    case FS_SIZE:
        if (!f) { e = GOGO_E_CLOSED; res = term_from_int(0); }
        break;
    case FS_READFILE:
        res = T_EMPTYBYTES;
        if ((e = reserve(vm, as, pa, la, VFS_READ, &tmp.slot, q))) break;
        q->max = i;
        if (!(q->file = vfs_file_new(q->be, q->ctx, as->ex->file_alloc, as->ex->file_free, 1))) {
            slot_free(st, tmp.slot);
            e = GOGO_E_NOMEMORY;
        }
        break;
    case FS_WRITEFILE: {
        char t[VFS_PATH_MAX + 1];
        uint32_t first, tl;
        e = vfs_path_check(pa, la, &first);
        if (!e && first == la) e = GOGO_E_BADPATH;   /* a mount root */
        if (!e) e = tmp_name(pa, la, t, &tl);
        while (!e && (e = vfs_q_writefile(st, pa, la, t, tl, &tmp.slot, &tmp.slot2, q)) == GOGO_E_TOOMANY &&
               slots_grow(vm, st, as)) e = GOGO_E_OK;
        if (e) { tmp.slot = tmp.slot2 = -1; break; }
        if (!(q->file = vfs_file_new(q->be, q->ctx, as->ex->file_alloc, as->ex->file_free, 1))) {
            slot_free(st, tmp.slot);
            slot_free(st, tmp.slot2);
            e = GOGO_E_NOMEMORY;
        }
        break;
    }
    case FS_STAT: case FS_READDIR: case FS_MKDIR: case FS_REMOVE: case FS_USAGE: {
        static const uint8_t kind[] = { [FS_STAT] = VFS_Q_STAT, [FS_READDIR] = VFS_Q_READDIR, [FS_MKDIR] = VFS_Q_MKDIR,
                                        [FS_REMOVE] = VFS_Q_REMOVE, [FS_USAGE] = VFS_Q_USAGE };
        e = vfs_q_path(st, pa, la, kind[op], q);
        if (e && two) res = zero_result(vm, a, op);   /* may GC */
        break;
    }
    case FS_RENAME:
        e = vfs_q_rename(st, pa, la, pb, lb, q);
        break;
    default:
        return R_BAD_CODE;
    }
    bool file_op = op == FS_READ || op == FS_WRITE || op == FS_WRITEAT || op == FS_SYNC || op == FS_SIZE;
    if (e || (file_op && !f)) {                    /* decided here: as the synchronous code */
        if (res == T_NIL && two) return R_OUT_OF_MEMORY;
        R = (term *)a->mem + a->fp;
        if (two) R[ra + 1] = term_from_int(e);
        R[ra] = two ? res : term_from_int(e);
        return R_NORMAL;
    }

    if ((w = vm_chunk_alloc(vm, sizeof *w))) {
        *w = tmp;
        w->pid = a->id;
        if (!++as->next_tag) as->next_tag = 1;
        w->tag = as->next_tag;
        if (!winsert(vm, as, w)) { vm_chunk_free(vm, w, sizeof *w); w = NULL; }
    }
    if (!w) {                                      /* no VM memory for the Wait: nothing was sent */
        slot_free(st, tmp.slot2);
        if (!file_op) { slot_free(st, tmp.slot); if (tmp.q.file) vfs_file_unref(tmp.q.file); }
        res = two ? zero_result(vm, a, op) : T_NIL;
        if (res == T_NIL && two) return R_OUT_OF_MEMORY;
        R = (term *)a->mem + a->fp;
        if (two) R[ra + 1] = term_from_int(GOGO_E_NOMEMORY);
        R[ra] = two ? res : term_from_int(GOGO_E_NOMEMORY);
        return R_NORMAL;
    }
    w->op = (uint8_t)op;
    a->pad16 = w->tag;
    w->t0 = as->ex->now_us();
    w->deadline = as->timeout_ms ? vm_now(vm) + as->timeout_ms : 0;
    w->dprev = as->dl_tail;
    if (as->dl_tail) as->dl_tail->dnext = w; else as->dl = w;
    as->dl_tail = w;
    if (file_op) {
        s->used |= VFS_S_BUSY;
        w->q.file = s->f.p;                        /* borrowed: the slot holds the reference */
        w->q.be = w->q.file->be;
        w->q.ctx = w->q.file->ctx;
        w->q.at = st->at[s->mnt];
        w->total = n;
    }
    if (op == FS_WRITEFILE) w->total = n;
    if (op == FS_WRITEAT) w->q.total = n;
    return go(vm, as, a, w, ra, rb, two, false);
}

/* ---- the event source: completions, deadlines, the FIFO ---- */

/* A call past its deadline: its caller gets Timeout now. A request still
 * running (or queued) is not cancelled: the call is orphaned and keeps
 * its slots, its WriteFile claim and its File's BUSY mark, so the path
 * rules hold, until the request returns (a queued one on a File returns
 * at once: the handle is marked dropped); its completion then releases
 * them, a File it used turning DEAD (Closed). The caller's answer is a new
 * Wait. Without VM memory for that, the request is cancelled instead. */
static void time_out(Vm *vm, VfsAsync *as, Wait *w) {
    Actor *a = live(vm, w);
    if (a) unhold(vm, a, w);                 /* the request's pieces are never copied now */
    STAT_ADD(as, timeouts, 1);
    w->timed_out = true;
    if (w->st == W_RUN && a) {
        Wait *r = vm_chunk_alloc(vm, sizeof *r);
        if (r) {
            memset(r, 0, sizeof *r);
            r->pid = w->pid; r->tag = w->tag; r->op = w->op; r->t0 = w->t0;
            r->slot = r->slot2 = -1;
            r->timed_out = true;
            r->st = W_DONE;
            orphan(as, w);
            if (w->q.file) __atomic_store_n(&w->q.file->dropped, 1, __ATOMIC_RELEASE);
            if (!winsert(vm, as, r)) { vm_chunk_free(vm, r, sizeof *r); r = NULL; }
            else {
                r->dprev = as->dl_tail;
                if (as->dl_tail) as->dl_tail->dnext = r; else as->dl = r;
                as->dl_tail = r;
                woken_add(as, r);
                wake(vm, r->pid);
                return;
            }
            /* No room in the table: fall through with w orphaned; the
             * caller finds no Wait and runs its call again from the start
             * (never: winsert after a delete has room). */
        }
    }
    if (w->st == W_RUN) {
        as->ex->cancel(as->ex->ctx, w->ticket);
        as->inflight--;
        STAT_SET(as, running, as->inflight);
    }
    fifo_del(as, w);
    cleanup(vm, as, w, true, w->st != W_RUN);
    w->st = W_DONE;
    if (w->orphan || !a) { abandon(vm, as, w); return; }
    woken_add(as, w);
    wake(vm, w->pid);
}

static uint64_t first_deadline(const VfsAsync *as) {
    if (!as->timeout_ms) return 0;
    for (const Wait *w = as->dl; w; w = w->dnext)
        if (w->deadline && w->st != W_DONE && !w->orphan) return w->deadline;
    return 0;
}

static bool src_pending(const Vm *vm, void *ctx) {
    VfsAsync *as = ctx;
    if (as->ex->ready(as->ex->ctx)) return true;
    uint64_t now = vm_now(vm), d = first_deadline(as);
    if (d && d <= now) return true;
    if ((as->fifo || as->n_closes || as->owed) && as->retry_at <= now) return true;
    return as->woken && as->sweep_at <= now;
}
static bool src_live(const Vm *vm, void *ctx) {
    (void)vm;
    const VfsAsync *as = ctx;
    return as->count || as->inflight || as->n_closes || as->owed;
}
static bool src_deadline(const Vm *vm, void *ctx, uint64_t *deadline) {
    (void)vm;
    VfsAsync *as = ctx;
    uint64_t d = first_deadline(as), best = d ? d : UINT64_MAX;
    if ((as->fifo || as->n_closes || as->owed) && as->retry_at < best) best = as->retry_at;
    if (as->woken && as->sweep_at < best) best = as->sweep_at;
    if (best == UINT64_MAX) return false;
    *deadline = best;
    return true;
}
static void src_drain(Vm *vm, void *ctx, uint64_t now_unused) {
    (void)now_unused;
    VfsAsync *as = ctx;
    const VfsExecutor *ex = as->ex;
    VfsState *st = vm->vfs;
    uint64_t cookie, ticket, now = vm_now(vm);
    const uint8_t *out;
    uint32_t n, taken = 0;
    bool ran;
    void *c;
    while ((c = ex->take(ex->ctx, &cookie, &ticket, &out, &n, &ran))) {
        as->inflight--;
        taken++;
        if (cookie & 1u) {                         /* a CLOSE: its slot (if any) is free */
            int slot = (int)(cookie >> 1) - 1;
            if (slot >= 0 && slot < (int)VFS_NSLOTS(st)) slot_free(st, slot);
            ex->done(ex->ctx, c);
            continue;
        }
        Wait *w = (Wait *)(uintptr_t)cookie;
        w->done = c;
        w->res = NULL;
        if (ran && n >= RES_BYTES) {   /* out may be unaligned */
            memcpy(&w->rc, out, sizeof w->rc);
            w->res = &w->rc;
            w->rdata = out + RES_BYTES;
        }
        w->st = W_DONE;
        if (!live(vm, w)) { STAT_ADD(as, late, 1); abandon(vm, as, w); continue; }
        woken_add(as, w);
        wake(vm, w->pid);
    }
    STAT_SET(as, running, as->inflight);
    /* Calls past their deadline (oldest first; orphans have none). */
    for (Wait *w = as->dl, *next; w; w = next) {
        next = w->dnext;
        if (!w->deadline || w->st == W_DONE || w->orphan) continue;
        if (w->deadline > now) break;
        time_out(vm, as, w);
    }
    /* Woken calls whose actor died before it ran again. */
    if (as->woken && (taken || as->sweep_at <= now)) {
        for (Wait *w = as->woken, *next; w; w = next) {
            next = w->wnext;
            if (!live(vm, w)) abandon(vm, as, w);
        }
        as->sweep_at = now + SWEEP_MS;
    }
    /* Room may have come back: CLOSEs first, then turns for the FIFO. */
    if (taken || as->retry_at <= now) {
        uint32_t k = 0;
        while (k < as->n_closes && close_send(as, as->closes[k].file, as->closes[k].slot)) k++;
        if (k) { memmove(as->closes, as->closes + k, (as->n_closes - k) * sizeof *as->closes); as->n_closes -= k; }
        for (uint32_t turns = taken + 1u; turns && as->fifo; turns--) {
            Wait *w = as->fifo;
            fifo_del(as, w);
            w->st = W_TURN;
            if (!live(vm, w)) { abandon(vm, as, w); continue; }
            woken_add(as, w);
            wake(vm, w->pid);
        }
        send_owed(vm, as);
        as->retry_at = as->fifo || as->n_closes || as->owed ? now + RETRY_MS : 0;
    }
}

static const PortSource fs_source = { .pending = src_pending, .drain = src_drain, .any_live = src_live,
                                      .next_deadline = src_deadline };

bool vfs_async_attach(Vm *vm, const VfsExecutor *ex, uint32_t max_open, uint32_t timeout_ms, VfsAsyncStats *stats) {
    VfsState *st = vm->vfs;
    if (!st || st->as || !ex || !max_open) return false;
    VfsAsync *as = vm_chunk_alloc(vm, sizeof *as);
    if (!as) return false;
    memset(as, 0, sizeof *as);
    as->ex = ex;
    as->max_open = max_open;
    as->timeout_ms = timeout_ms;
    as->stats = stats ? stats : &as->own;
    uint32_t n = max_open < 8u ? max_open : 8u;
    VfsSlot *t = vm_chunk_alloc(vm, n * sizeof *t);
    if (!t || !port_add_source(vm, &fs_source, as)) {
        if (t) vm_chunk_free(vm, t, n * sizeof *t);
        vm_chunk_free(vm, as, sizeof *as);
        return false;
    }
    memset(t, 0, n * sizeof *t);
    for (uint32_t i = 0; i < GOGO_FS_MAX_OPEN && i < n; i++) t[i] = st->fixed[i];   /* nothing open yet, normally */
    st->slots = t;
    st->n_slots = n;
    st->as = as;
    return true;
}

void vfs_async_detach(Vm *vm) {
    VfsState *st = vm->vfs;
    VfsAsync *as = st ? st->as : NULL;
    if (!as) return;
    port_remove_source(vm, &fs_source);
    while (as->dl) {                               /* calls still waiting: nobody will see them */
        Wait *w = as->dl;
        if (w->st == W_RUN) as->ex->cancel(as->ex->ctx, w->ticket);
        done_release(as, w);
        cleanup(vm, as, w, false, w->st != W_RUN);
        wait_free(vm, as, w);
    }
    for (uint32_t i = 0; i < as->n_closes; i++) {
        vfs_file_unref(as->closes[i].file);
        slot_free(st, as->closes[i].slot);
    }
    as->n_closes = 0;
    for (uint32_t i = 0; i < VFS_NSLOTS(st); i++) {
        VfsSlot *s = slot_at(st, (int)i);
        if ((s->used & VFS_S_ASYNC) && s->f.p) vfs_file_unref(s->f.p);
        s->used = 0;
        s->f.p = NULL;
    }
    if (st->slots) vm_chunk_free(vm, st->slots, st->n_slots * sizeof *st->slots);
    st->slots = NULL;
    st->n_slots = 0;
    if (as->tab) vm_chunk_free(vm, as->tab, as->cap * sizeof *as->tab);
    if (as->closes) vm_chunk_free(vm, as->closes, as->cap_closes * sizeof *as->closes);
    st->as = NULL;
    vm_chunk_free(vm, as, sizeof *as);
}

bool vfs_async_idle(const Vm *vm) {
    const VfsAsync *as = vm->vfs ? vm->vfs->as : NULL;
    return !as || (!as->count && !as->inflight && !as->n_closes && !as->owed);
}
#endif

void vfs_init(Vm *vm, VfsState *st) {
    vm->vfs = st;
    vm->fs_builtin = fs_builtin;
    for (const VmMount *const *m = vm->board ? vm->board->mounts : NULL; m && *m; m++) {
        if (!(*m)->be) continue;
#if GOGO_FS_ASYNC
        if (vfs_mount_at(st, (*m)->prefix, (*m)->be, (*m)->ctx, (*m)->at, false))
            st->sync[st->n_mounts - 1u] = !((*m)->flags & VM_MOUNT_ASYNC);
#else
        vfs_mount(st, (*m)->prefix, (*m)->be, (*m)->ctx);
#endif
    }
}
