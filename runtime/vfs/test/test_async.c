/* Non-blocking B_FS (vfs.h "Non-blocking execution", GOGO_FS_ASYNC): the
 * park/resume cycle on a real VM, through the server's blocking pool and
 * fs executor (async_fixture.h), against the memfs fake or a real temporary
 * directory (fs_dir), both behind a gate that holds, delays or fails calls.
 * Calls go straight through vm.fs_builtin, as in test_builtin.c. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "test.h"
#if GOGO_FS_ASYNC && !TEST_FS_BOARD
#include "test_host.h"
#include "async_fixture.h"
#include "actor.h"
#include "heap.h"
#include "alloc.h"
#include "bytes.h"
#include "image.h"
#include "interp.h"
#include "opcodes.h"
#include "signals.h"
#include "port.h"
#include "term.h"
#include "memfs.h"
#include "fs_dir.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#define NREGS 8u
#define MIB (1024u * 1024u)
#define IMG_WORDS 18
static uint32_t w[IMG_WORDS];
static Image img;
static Vm vm;
static VfsState vs;
static Gate *gate;
static FsDir *dir;
static char root[256];

static uint64_t ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void *h_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void h_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static const gogo_host host = { .size = sizeof(gogo_host), .alloc = h_alloc, .free = h_free };

static void rm_tree(const char *path) {
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", path);
    CHECK_EQ(system(cmd), 0);
}

/* A fresh VM with /flash on the memfs fake (backend "mem") or a new
 * temporary directory (quota bytes, < 0 none), behind the gate; B_FS
 * attached to the pool with max_open slots and timeout_ms. */
static void setup(bool real, int64_t quota, bool ro, uint32_t max_open, uint32_t timeout_ms) {
    afx_detach(&vm);
    if (gate) { gate_free(gate); gate = NULL; }
    if (dir) { fs_dir_close(dir); dir = NULL; }
    if (root[0]) { rm_tree(root); root[0] = 0; }
    va_reset(&vm);
    vfs_reset(&vs);
    memfs_init(0, false, true, -1);
    if (real) {
        snprintf(root, sizeof root, "/tmp/gogo-async-XXXXXX");
        CHECK(mkdtemp(root) != NULL);
        int err;
        dir = fs_dir_open(&host, NULL, root, quota, &err);
        CHECK(dir != NULL);
        gate = gate_new(fs_dir_vfs(dir), dir, fs_dir_at());
    } else {
        gate = gate_new(&memfs_be[0], memfs_ctx(0), NULL);
    }
    CHECK(vfs_mount_at(&vs, "/flash", gate_backend(gate), gate, gate_at(gate), ro));
    memset(w, 0, sizeof w);
    w[0] = IMAGE_MAGIC; w[1] = IMAGE_VERSION; w[2] = 1; w[3] = 0;
    w[4] = 3; w[5] = 1; w[6] = 0; w[7] = 0;
    w[8] = 0; w[9] = 0 | (NREGS << 16); w[10] = 0;
    w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(&w[13], "main", 4);
    w[14] = OP_MAKE(OP_RET, 0, 0, 0);
    w[15] = 1u;
    CHECK_EQ(image_load(&img, w, IMG_WORDS), IMG_OK);
    CHECK_EQ(test_vm_init(&vm, &img, 64), 0);
    vfs_init(&vm, &vs);
    afx_attach(&vm, max_open, timeout_ms);
}

static Actor *actor(void) {
    Actor *a = actor_new(&vm, 64);
    CHECK(a != NULL);
    a->max_words = 1u << 22;
    a->state = A_WAITING;
    CHECK(heap_push_frame(&vm, a, NREGS, -1));
    return a;
}
#define R(a) ((term *)(a)->mem + (a)->fp)

static term heap_obj(Actor *a, uint32_t kind, const void *p, uint32_t len) {
    uint32_t words = 2u + (len + 3u) / 4u;
    uint32_t off = heap_alloc(&vm, a, words, NULL, 0);
    CHECK(off != UINT32_MAX);
    a->mem[off] = hdr_make(words, kind);
    a->mem[off + 1] = len;
    a->mem[off + words - 1] = 0;
    memcpy(a->mem + off + 2, p, len);
    return term_from_ref(off);
}

/* Sets up r2.. for B_FS(op, args): 's' C string, 'D' (pointer, length) as
 * a heap Bytes, 'i' int, 't' term. */
static void args(Actor *a, int op, const char *fmt, va_list ap) {
    uint32_t n = 0;
    R(a)[2] = term_from_int(op);
    for (const char *f = fmt; *f; f++, n++) {
        term t;
        switch (*f) {
        case 's': { const char *s = va_arg(ap, const char *); t = heap_obj(a, K_STRING, s, (uint32_t)strlen(s)); break; }
        case 'D': { const void *p = va_arg(ap, const void *); uint32_t l = va_arg(ap, uint32_t); t = heap_obj(a, K_BYTES, p, l); break; }
        case 'i': t = term_from_int(va_arg(ap, int)); break;
        default:  t = va_arg(ap, term); break;
        }
        R(a)[3 + n] = t;
    }
    R(a)[0] = R(a)[1] = T_NIL;
}
static uint32_t nargs(const char *fmt) { return 1u + (uint32_t)strlen(fmt); }
/* The whole call. */
static uint32_t fs(Actor *a, int op, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); args(a, op, fmt, ap); va_end(ap);
    return afx_call(&vm, a, 0, 2, nargs(fmt), NREGS);
}
/* Only its first run: VM_BUILTIN_PARK expected. */
static uint32_t fs_start(Actor *a, int op, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); args(a, op, fmt, ap); va_end(ap);
    return vm.fs_builtin(&vm, a, 0, 2, nargs(fmt), NREGS);
}
/* Waits for a's completion and runs it again (until done). */
static uint32_t fs_finish(Actor *a, const char *fmt) { return afx_call(&vm, a, 0, 2, nargs(fmt), NREGS); }

static int32_t ival(term t) { CHECK(term_is_int(t)); return term_to_int(t); }
#define ERR1(a) ival(R(a)[0])
#define ERR2(a) ival(R(a)[1])

static int table_used(void) {
    int n = 0;
    for (uint32_t i = 0; i < (vs.slots ? vs.n_slots : GOGO_FS_MAX_OPEN); i++) n += (vs.slots ? vs.slots : vs.fixed)[i].used != 0;
    return n;
}
static int visible(void) {
    int n = 0;
    for (int i = 0; i < 64; i++) n += vfs_slot_mode(&vs, i) >= 0;
    return n;
}
static uint8_t *pattern(uint32_t n, uint32_t seed) {
    uint8_t *p = malloc(n);
    CHECK(p != NULL);
    for (uint32_t i = 0; i < n; i++) p[i] = (uint8_t)((i * 2654435761u + seed) >> 13);
    return p;
}
/* The host file root/name: its bytes (NULL if missing), *n its length. */
static uint8_t *host_read(const char *name, uint32_t *n) {
    char p[400];
    snprintf(p, sizeof p, "%s/%s", root, name);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)len + 1);
    CHECK(fread(b, 1, (size_t)len, f) == (size_t)len);
    fclose(f);
    *n = (uint32_t)len;
    return b;
}
static bool bytes_eq(Actor *a, term t, const uint8_t *p, uint32_t n) {
    const uint8_t *q;
    uint32_t m;
    if (!bytes_view(&vm, a, t, &q, &m)) return n == 0 && t == T_EMPTYBYTES;
    return m == n && (n == 0 || !memcmp(p, q, n));
}

TEST(async_parks_and_completes) {
    setup(false, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs_start(a, FS_MKDIR, "s", "/flash/d"), VM_BUILTIN_PARK);   /* never on the VM thread */
    CHECK_EQ(fs_finish(a, "s"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(gate_calls(gate, GATE_MKDIR), 1);
    /* Decided on the owner, no request: a bad path, a missing mount. */
    CHECK_EQ(vm.fs_builtin(&vm, a, 0, 2, 2, NREGS) == VM_BUILTIN_PARK, 1);   /* same args again: a new call */
    CHECK_EQ(fs_finish(a, "s"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_EXISTS);
    CHECK_EQ(fs(a, FS_STAT, "s", "/flashx/a"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_NOTMOUNTED);
    CHECK_EQ(fs(a, FS_STAT, "s", "/flash//a"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_BADPATH);
    CHECK_EQ(gate_calls(gate, GATE_STAT), 0);
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK_EQ(s.ops, 2u);                       /* only the calls that went to the pool */
    CHECK(vfs_async_percentile(&s, 50) > 0);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
}

/* While a call waits on a held medium, the VM keeps running: vm_step
 * returns at once and other actors' calls proceed in parallel. */
TEST(async_does_not_block_the_vm) {
    setup(false, -1, false, 8, 0);
    Actor *a = actor(), *b = actor();
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/x", "1"), R_NORMAL);
    gate_hold(gate, true);
    uint64_t t0 = ms_now();
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_STAT, "s", "/flash/x"), VM_BUILTIN_PARK);
    CHECK_EQ(fs_start(b, FS_USAGE, "s", "/flash"), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, e0 + 2, 2000));   /* both on pool threads at once */
    CHECK(ms_now() - t0 < 1000);
    CHECK_EQ(gate_max_concurrent(gate) >= 2, 1);
    CHECK(!afx_pump(&vm, a, 50));               /* held: no completion */
    CHECK(!vfs_async_idle(&vm));
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(a, "s"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK_EQ(fs_finish(b, "s"), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_OK);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
}

/* One actor's calls run in its order; a File's position follows. */
TEST(async_ordering) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/o", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    for (int i = 0; i < 50; i++) {
        char c[2] = { (char)('a' + i % 26), 0 };
        CHECK_EQ(fs(a, FS_WRITE, "ts", f, c), R_NORMAL);
        CHECK_EQ(ERR1(a), GOGO_E_OK);
    }
    CHECK_EQ(fs(a, FS_SYNC, "t", f), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    port_close(&vm, f);
    afx_settle(&vm);
    uint32_t n;
    uint8_t *b = host_read("o", &n);
    CHECK(b && n == 50);
    for (int i = 0; i < 50; i++) CHECK_EQ(b[i], 'a' + i % 26);
    free(b);
    /* Read: position kept on the owner (pread); each piece in order. */
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/o", VFS_READ), R_NORMAL);
    f = R(a)[0];
    CHECK_EQ(fs(a, FS_READ, "ti", f, 3), R_NORMAL);
    CHECK(bytes_eq(a, R(a)[0], (const uint8_t *)"abc", 3));
    CHECK_EQ(fs(a, FS_READ, "ti", f, 2), R_NORMAL);
    CHECK(bytes_eq(a, R(a)[0], (const uint8_t *)"de", 2));
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);
}

/* Killed while its Write waits: the slot stays taken (CLOSING) and the
 * path Busy until the write returns, then the file closes; the late
 * result is counted; nothing leaks. */
TEST(async_kill_while_waiting) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor(), *b = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/k", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    CHECK_EQ(gate_open_files(gate), 1);
    gate_hold(gate, true);
    int before = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_WRITE, "ts", f, "data"), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, before + 1, 2000));
    actor_exit(&vm, a, R_KILLED, T_EMPTYSTR);          /* its port closes now */
    CHECK_EQ(visible(), 0);
    CHECK_EQ(table_used(), 1);                          /* CLOSING: the descriptor is busy */
    CHECK_EQ(gate_open_files(gate), 1);
    /* Its write still runs: the path is Busy for another writer until it
     * returns, then free. */
    CHECK_EQ(fs(b, FS_OPEN, "si", "/flash/k", VFS_APPEND), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_BUSY);
    gate_hold(gate, false);
    afx_settle(&vm);
    CHECK_EQ(fs(b, FS_OPEN, "si", "/flash/k", VFS_APPEND), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_OK);
    afx_settle(&vm);
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK_EQ(s.late, 1u);
    CHECK_EQ(gate_open_files(gate), 1);                 /* b's */
    actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);
    CHECK_EQ(table_used(), 0);
}

/* fs-timeout-ms: Timeout, the File is Closed from then on, the descriptor
 * closes when the stuck call returns. */
TEST(async_timeout) {
    setup(true, -1, false, 8, 100);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/t", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    gate_hold(gate, true);
    uint64_t t0 = ms_now();
    CHECK_EQ(fs(a, FS_WRITE, "ts", f, "x"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_TIMEOUT);
    CHECK(ms_now() - t0 >= 90 && ms_now() - t0 < 2000);
    CHECK_EQ(fs(a, FS_WRITE, "ts", f, "y"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_CLOSED);
    CHECK_EQ(fs(a, FS_SIZE, "t", f), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_CLOSED);
    CHECK_EQ(gate_open_files(gate), 1);                 /* still held by the stuck write */
    /* A path call times out too, and leaves nothing behind. */
    CHECK_EQ(fs(a, FS_STAT, "s", "/flash/t"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_TIMEOUT);
    gate_hold(gate, false);
    afx_settle(&vm);
    /* The cancelled write drops the last reference when it returns. */
    for (uint64_t until = ms_now() + 5000; gate_open_files(gate) && ms_now() < until;) {
        struct timespec ts = { 0, 1000000L };
        nanosleep(&ts, NULL);
    }
    CHECK_EQ(gate_open_files(gate), 0);
    port_close(&vm, f);
    afx_settle(&vm);
    CHECK_EQ(table_used(), 0);
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK_EQ(s.timeouts, 2u);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
}

/* A full pool queues calls on the owner (FIFO), never Busy. */
TEST(async_pool_full_queues) {
    AfxPool c = { .threads = 1, .queue = 1, .client_tasks = 1, .client_threads = 1, .max_bytes = 1 * MIB };
    afx_pool(&c);
    setup(false, -1, false, 8, 0);
    Actor *a[6];
    gate_hold(gate, true);
    for (int i = 0; i < 6; i++) {
        a[i] = actor();
        CHECK_EQ(fs_start(a[i], FS_USAGE, "s", "/flash"), VM_BUILTIN_PARK);
    }
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK(s.queued >= 4u);                     /* one runs, the client holds one more at most */
    gate_hold(gate, false);
    for (int i = 0; i < 6; i++) {
        CHECK_EQ(fs_finish(a[i], "s"), R_NORMAL);
        CHECK_EQ(ERR2(a[i]), GOGO_E_OK);
    }
    vfs_async_stats_read(afx_stats(), &s);
    CHECK(s.queued_total >= 4u);
    CHECK_EQ(s.queued, 0u);
    for (int i = 0; i < 6; i++) actor_exit(&vm, a[i], R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    afx_pool(NULL);
}

/* The unified budget refusing a request: NoMemory, nothing allocated,
 * the medium untouched. */
TEST(async_budget_refusal) {
    AfxPool c = { .threads = 2, .queue = 16, .client_tasks = 16, .client_threads = 2, .max_bytes = 4 * MIB,
                  .budget = true, .budget_limit = 0 };
    afx_pool(&c);
    setup(false, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_STAT, "s", "/flash"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_NOMEMORY);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/n", VFS_WRITE), R_NORMAL);
    CHECK_EQ(R(a)[0], T_ZEROPID);
    CHECK_EQ(ERR2(a), GOGO_E_NOMEMORY);
    CHECK_EQ(gate_entered(gate), 0);
    CHECK_EQ(table_used(), 0);
    CHECK_EQ(afx_budget_used(), 0u);
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK_EQ(s.nomem, 2u);
    afx_budget_limit(SIZE_MAX);
    CHECK_EQ(fs(a, FS_STAT, "s", "/flash"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    afx_pool(NULL);
}

/* 1 MiB Write, WriteAt, ReadFile and WriteFile go in 64 KiB pieces. */
TEST(async_chunked_1mib) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    uint8_t *p = pattern(MIB, 1), *q = pattern(200 * 1024, 7);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/big", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    int w0 = gate_calls(gate, GATE_WRITE);
    CHECK_EQ(fs(a, FS_WRITE, "tD", f, p, MIB), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(gate_calls(gate, GATE_WRITE) - w0, (int)(MIB / VFS_CHUNK));
    int wa0 = gate_calls(gate, GATE_WRITEAT);
    CHECK_EQ(fs(a, FS_WRITEAT, "tiD", f, 1000, q, 200 * 1024), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(gate_calls(gate, GATE_WRITEAT) - wa0, 4);   /* 200 KiB: 4 pieces */
    CHECK_EQ(fs(a, FS_WRITEAT, "tiD", f, MIB - 10, q, 200 * 1024), R_NORMAL);   /* past the end */
    CHECK_EQ(ERR1(a), GOGO_E_BADPATH);
    port_close(&vm, f);
    afx_settle(&vm);
    memcpy(p + 1000, q, 200 * 1024);
    uint32_t n;
    uint8_t *h = host_read("big", &n);
    CHECK(h && n == MIB && !memcmp(h, p, MIB));
    free(h);
    int r0 = gate_calls(gate, GATE_READ);
    CHECK_EQ(fs(a, FS_READFILE, "si", "/flash/big", 2 * MIB), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(bytes_eq(a, R(a)[0], p, MIB));
    CHECK(gate_calls(gate, GATE_READ) - r0 >= (int)(MIB / VFS_CHUNK));
    CHECK_EQ(fs(a, FS_READFILE, "si", "/flash/big", MIB - 1), R_NORMAL);     /* over max */
    CHECK_EQ(ERR2(a), GOGO_E_NOMEMORY);
    /* WriteFile: the old content stays whole until the final rename. */
    uint8_t *p2 = pattern(MIB, 99);
    gate_hold(gate, true);
    CHECK_EQ(fs_start(a, FS_WRITEFILE, "sD", "/flash/big", p2, MIB), VM_BUILTIN_PARK);
    for (int k = 0; k < 6; k++) {          /* BEGIN, then pieces, one by one */
        int e0 = gate_entered(gate);
        gate_hold(gate, false);
        CHECK(afx_pump(&vm, a, 5000));
        gate_hold(gate, true);
        CHECK_EQ(vm.fs_builtin(&vm, a, 0, 2, 3, NREGS), VM_BUILTIN_PARK);
        CHECK(gate_wait_entered(gate, e0 + 1, 2000));
        h = host_read("big", &n);
        CHECK(h && n == MIB && !memcmp(h, p, MIB));
        free(h);
    }
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(a, "sD"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    h = host_read("big", &n);
    CHECK(h && n == MIB && !memcmp(h, p2, MIB));
    free(h);
    CHECK(host_read("big.tmp", &n) == NULL);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);
    free(p); free(p2); free(q);
}

/* NoSpace part way through: Write keeps what fit; WriteFile leaves the
 * old file and no temporary. */
TEST(async_nospace_midway) {
    setup(true, 300 * 1024, false, 8, 0);
    Actor *a = actor();
    uint8_t *p = pattern(MIB, 3);
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/keep", "old"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs(a, FS_WRITEFILE, "sD", "/flash/keep", p, MIB), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_NOSPACE);
    uint32_t n;
    uint8_t *h = host_read("keep", &n);
    CHECK(h && n == 3 && !memcmp(h, "old", 3));
    free(h);
    CHECK(host_read("keep.tmp", &n) == NULL);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/part", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    CHECK_EQ(fs(a, FS_WRITE, "tD", f, p, MIB), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_NOSPACE);
    port_close(&vm, f);
    afx_settle(&vm);
    h = host_read("part", &n);
    CHECK(h && n > 200 * 1024 && n < 300 * 1024 && !memcmp(h, p, n));
    free(h);
    CHECK_EQ(fs(a, FS_USAGE, "s", "/flash"), R_NORMAL);
    const uint32_t *o = obj_of(&vm, a, R(a)[0]);
    CHECK(o && o[3] == term_from_int(300 * 1024));
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    free(p);
}

/* A read-only mount: every write is Refused; reads work. */
TEST(async_read_only) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/r", "ro"), R_NORMAL);
    CHECK_EQ(fs(a, FS_MKDIR, "s", "/flash/d"), R_NORMAL);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    /* the same directory again, read-only */
    afx_detach(&vm);
    vfs_reset(&vs);
    CHECK(vfs_mount_at(&vs, "/flash", gate_backend(gate), gate, gate_at(gate), true));
    CHECK_EQ(test_vm_init(&vm, &img, 64), 0);
    vfs_init(&vm, &vs);
    afx_attach(&vm, 8, 0);
    a = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/r", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/r", VFS_APPEND), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/r", "x"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_MKDIR, "s", "/flash/e"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_REMOVE, "s", "/flash/d"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_RENAME, "ss", "/flash/r", "/flash/s"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_REFUSED);
    CHECK_EQ(fs(a, FS_READFILE, "si", "/flash/r", 10), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(bytes_eq(a, R(a)[0], (const uint8_t *)"ro", 2));
    CHECK_EQ(fs(a, FS_READDIR, "s", "/flash"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
}

/* ReadDir larger than one piece: names gathered across requests. */
TEST(async_readdir_pieces) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    char p[400];
    for (int i = 0; i < 700; i++) {
        snprintf(p, sizeof p, "%s/a_rather_long_file_name_%04d", root, i);
        int fd = open(p, O_WRONLY | O_CREAT, 0644);
        CHECK(fd >= 0);
        close(fd);
    }
    int d0 = gate_calls(gate, GATE_READDIR);
    CHECK_EQ(fs(a, FS_READDIR, "s", "/flash"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(gate_calls(gate, GATE_READDIR) - d0 >= 2);
    const uint32_t *o = obj_of(&vm, a, R(a)[0]);
    CHECK(o && o[0] == hdr_make(5, K_SLICE));
    CHECK_EQ(o[2], 700u);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
}

/* The slot table grows on demand up to its cap: TooMany past it. */
TEST(async_open_cap) {
    setup(false, -1, false, 12, 0);
    Actor *a = actor();
    char p[32];
    for (int i = 0; i < 12; i++) {
        snprintf(p, sizeof p, "/flash/f%d", i);
        CHECK_EQ(fs(a, FS_OPEN, "si", p, VFS_WRITE), R_NORMAL);
        CHECK_EQ(ERR2(a), GOGO_E_OK);
    }
    CHECK_EQ(vs.n_slots, 12u);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/f12", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_TOOMANY);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    CHECK_EQ(table_used(), 0);
}

/* Detached with a call stuck on the medium: the late request closes its
 * descriptor when it returns; nothing leaks. */
TEST(async_detach_in_flight) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/z", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_WRITE, "ts", f, "zz"), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    port_close_all(&vm);                           /* the domain stops */
    afx_detach(&vm);
    CHECK_EQ(gate_open_files(gate), 1);
    gate_hold(gate, false);
    uint64_t until = ms_now() + 5000;
    while (gate_open_files(gate) && ms_now() < until) { struct timespec ts = { 0, 1000000L }; nanosleep(&ts, NULL); }
    CHECK_EQ(gate_open_files(gate), 0);
    afx_attach(&vm, 8, 0);
}

/* A Write still queued in the pool when its owner dies never reaches the
 * medium: the closed File drops it. */
TEST(async_kill_while_queued) {
    AfxPool c = { .threads = 1, .queue = 16, .client_tasks = 16, .client_threads = 1, .max_bytes = 4 * MIB };
    afx_pool(&c);
    setup(true, -1, false, 8, 0);
    Actor *a = actor(), *b = actor();
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/q", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(b, FS_USAGE, "s", "/flash"), VM_BUILTIN_PARK);   /* holds the only thread */
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    int w0 = gate_calls(gate, GATE_WRITE);
    CHECK_EQ(fs_start(a, FS_WRITE, "ts", f, "never"), VM_BUILTIN_PARK); /* queued behind it */
    actor_exit(&vm, a, R_KILLED, T_EMPTYSTR);
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(b, "s"), R_NORMAL);
    afx_settle(&vm);
    CHECK_EQ(gate_calls(gate, GATE_WRITE), w0);
    CHECK_EQ(gate_open_files(gate), 0);
    uint32_t n;
    uint8_t *h = host_read("q", &n);
    CHECK(h && n == 0);
    free(h);
    actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    afx_pool(NULL);
}

/* A WriteFile whose actor dies between pieces: its temporary is removed,
 * the old file stays. */
TEST(async_kill_mid_writefile) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    uint8_t *p = pattern(MIB, 5);
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/m", "old"), R_NORMAL);
    gate_hold(gate, true);
    CHECK_EQ(fs_start(a, FS_WRITEFILE, "sD", "/flash/m", p, MIB), VM_BUILTIN_PARK);
    for (int k = 0; k < 3; k++) {          /* BEGIN and two pieces */
        int e0 = gate_entered(gate);
        gate_hold(gate, false);
        CHECK(afx_pump(&vm, a, 5000));
        gate_hold(gate, true);
        CHECK_EQ(vm.fs_builtin(&vm, a, 0, 2, 3, NREGS), VM_BUILTIN_PARK);
        CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    }
    uint32_t n;
    uint8_t *h = host_read("m.tmp", &n);
    CHECK(h != NULL);
    free(h);
    actor_exit(&vm, a, R_KILLED, T_EMPTYSTR);
    gate_hold(gate, false);
    afx_settle(&vm);
    VfsAsyncStats s;
    vfs_async_stats_read(afx_stats(), &s);
    CHECK_EQ(s.late, 1u);
    CHECK(host_read("m.tmp", &n) == NULL);
    h = host_read("m", &n);
    CHECK(h && n == 3 && !memcmp(h, "old", 3));
    free(h);
    CHECK_EQ(gate_open_files(gate), 0);
    CHECK_EQ(table_used(), 0);
    free(p);
}

/* PIDs are reused (lowest free slot, 12-bit generation): an Actor that
 * gets the PID of one that died while its call waits must not find that
 * call (a crash, or another Actor's result). Review finding 1. */
TEST(async_pid_reuse) {
    setup(true, -1, false, 8, 0);
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/secret", "1234567"), R_NORMAL);
    term old = a->id;
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_STAT, "s", "/flash/secret"), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    actor_exit(&vm, a, R_KILLED, T_EMPTYSTR);
    Actor *b = NULL;
    for (int spins = 0; spins < 20000 && !b; spins++) {
        b = actor();
        if (b->id != old) { actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR); b = NULL; }
    }
    CHECK(b != NULL);                                   /* the same PID again */
    CHECK_EQ(fs_start(b, FS_MKDIR, "s", "/flash/newdir"), VM_BUILTIN_PARK);   /* its own call, not a crash */
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(b, "s"), R_NORMAL);
    CHECK_EQ(ERR1(b), GOGO_E_OK);
    CHECK_EQ(fs(b, FS_STAT, "s", "/flash/none"), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_NOTFOUND);                 /* not the dead Actor's Stat of /flash/secret */
    const uint32_t *o = obj_of(&vm, b, R(b)[0]);
    CHECK(o && o[2] == term_from_int(0));
    afx_settle(&vm);
    VfsAsyncStats st;
    vfs_async_stats_read(afx_stats(), &st);
    CHECK_EQ(st.late, 1u);
    actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);
}

/* A WriteFile timed out with a 64 KiB piece stuck in write(): until that
 * request returns, its temporary and its claim on the target stay, so a
 * second WriteFile of the path is Busy, not admitted to be overwritten.
 * Review finding 2. */
static const VfsBackend *inner_be;
static void *inner_ctx;
static pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bcv = PTHREAD_COND_INITIALIZER;
static int block_big, big_inside;
static int s_write(void *c, void *f, const uint8_t *b, uint32_t n) {
    (void)c;
    if (n == 65536u) {
        pthread_mutex_lock(&bmu);
        big_inside++;
        pthread_cond_broadcast(&bcv);
        while (block_big) pthread_cond_wait(&bcv, &bmu);
        pthread_mutex_unlock(&bmu);
    }
    return inner_be->write(inner_ctx, f, b, n);
}
static int s_open(void *c, void *f, const char *r, int m) { (void)c; return inner_be->open(inner_ctx, f, r, m); }
static int s_read(void *c, void *f, uint8_t *b, uint32_t n, uint32_t *g) { (void)c; return inner_be->read(inner_ctx, f, b, n, g); }
static int s_sync(void *c, void *f) { (void)c; return inner_be->sync(inner_ctx, f); }
static int s_size(void *c, void *f, int32_t *o) { (void)c; return inner_be->size(inner_ctx, f, o); }
static int s_close(void *c, void *f) { (void)c; return inner_be->close(inner_ctx, f); }
static int s_stat(void *c, const char *r, int32_t *s, bool *d) { (void)c; return inner_be->stat(inner_ctx, r, s, d); }
static int s_readdir(void *c, const char *r, VfsDirCb cb, void *x) { (void)c; return inner_be->readdir(inner_ctx, r, cb, x); }
static int s_mkdir(void *c, const char *r) { (void)c; return inner_be->mkdir(inner_ctx, r); }
static int s_remove(void *c, const char *r) { (void)c; return inner_be->remove(inner_ctx, r); }
static int s_rename(void *c, const char *a, const char *b, bool x) { (void)c; return inner_be->rename(inner_ctx, a, b, x); }
static int s_usage(void *c, int32_t *u, int32_t *t) { (void)c; return inner_be->usage(inner_ctx, u, t); }
static int s_write_at(void *c, void *f, uint32_t o, const uint8_t *b, uint32_t n) { (void)c; return inner_be->write_at(inner_ctx, f, o, b, n); }
static VfsBackend slow_be;

TEST(async_timeout_keeps_claims) {
    setup(true, -1, false, 8, 0);   /* for root and dir */
    afx_detach(&vm);
    va_reset(&vm);
    vfs_reset(&vs);
    inner_be = fs_dir_vfs(dir); inner_ctx = dir;
    slow_be = (VfsBackend){ inner_be->case_insensitive, s_open, s_read, s_write, s_sync, s_size, s_close, s_stat,
                            s_readdir, s_mkdir, s_remove, s_rename, s_usage, s_write_at };
    CHECK(vfs_mount_at(&vs, "/flash", &slow_be, NULL, NULL, false));
    CHECK_EQ(test_vm_init(&vm, &img, 64), 0);
    vfs_init(&vm, &vs);
    afx_attach(&vm, 8, 200);
    Actor *a = actor(), *b = actor(), *c = actor();
    uint8_t *p = pattern(MIB, 9);
    pthread_mutex_lock(&bmu); block_big = 1; big_inside = 0; pthread_mutex_unlock(&bmu);
    CHECK_EQ(fs_start(a, FS_WRITEFILE, "sD", "/flash/t", p, MIB), VM_BUILTIN_PARK);
    CHECK_EQ(fs_finish(a, "sD"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_TIMEOUT);
    pthread_mutex_lock(&bmu); CHECK_EQ(big_inside, 1); pthread_mutex_unlock(&bmu);
    CHECK_EQ(fs(b, FS_WRITEFILE, "ss", "/flash/t", "new"), R_NORMAL);
    CHECK_EQ(ERR1(b), GOGO_E_BUSY);                     /* the stuck request still owns t */
    CHECK_EQ(fs(c, FS_OPEN, "si", "/flash/t", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(c), GOGO_E_BUSY);
    pthread_mutex_lock(&bmu); block_big = 0; pthread_cond_broadcast(&bcv); pthread_mutex_unlock(&bmu);
    afx_settle(&vm);
    CHECK_EQ(table_used(), 0);
    CHECK_EQ(fs(b, FS_WRITEFILE, "ss", "/flash/t", "new"), R_NORMAL);
    CHECK_EQ(ERR1(b), GOGO_E_OK);
    afx_settle(&vm);
    uint32_t n;
    uint8_t *h = host_read("t", &n);
    CHECK(h && n == 3 && !memcmp(h, "new", 3));
    free(h);
    /* A timed-out File: Busy rules hold until its request returns, also
     * after the program closed it. */
    pthread_mutex_lock(&bmu); block_big = 1; pthread_mutex_unlock(&bmu);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/u", VFS_WRITE), R_NORMAL);
    term f = R(a)[0];
    CHECK_EQ(fs(a, FS_WRITE, "tD", f, p, 65536u), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_TIMEOUT);
    port_close(&vm, f);
    CHECK_EQ(fs(c, FS_OPEN, "si", "/flash/u", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(c), GOGO_E_BUSY);
    pthread_mutex_lock(&bmu); block_big = 0; pthread_cond_broadcast(&bcv); pthread_mutex_unlock(&bmu);
    afx_settle(&vm);
    CHECK_EQ(table_used(), 0);
    CHECK_EQ(fs(c, FS_OPEN, "si", "/flash/u", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(c), GOGO_E_OK);
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);
    actor_exit(&vm, b, R_NORMAL, T_EMPTYSTR);
    actor_exit(&vm, c, R_NORMAL, T_EMPTYSTR);
    afx_settle(&vm);
    afx_detach(&vm);
    free(p);
}

TEST(async_zz_cleanup) {
    afx_detach(&vm);
    gate_free(gate); gate = NULL;
    fs_dir_close(dir); dir = NULL;
    if (root[0]) rm_tree(root);
    root[0] = 0;
    afx_pool(NULL);
}
#else
typedef int test_async_unused;
#endif
