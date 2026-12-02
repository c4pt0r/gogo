/* The board profile of non-blocking gogo/fs (make test-vfs-board; docs/plans/
 * 2026-12-02-board-async-design.md): the board executor (exec_io.c) over
 * the unix I/O helper (iohelper_unix.c) or none (GOGO_TEST_IO=step), a
 * synchronous /flash beside an asynchronous /sd, the 4-file cap, ReadFile
 * into a pinned handle, the semantics section 7 lists, and the helper
 * itself (FIFO order, the last access before DONE, start retried, drain).
 * test_builtin.c runs the whole B_FS suite through the same executor. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "test.h"
#if TEST_FS_BOARD
#include "test_host.h"
#include "async_fixture.h"
#include "iohelper_unix.h"
#include "actor.h"
#include "heap.h"
#include "alloc.h"
#include "bytes.h"
#include "image.h"
#include "opcodes.h"
#include "port.h"
#include "term.h"
#include "memfs.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#define NREGS 8u
#define IMG_WORDS 18
static uint32_t w[IMG_WORDS];
static Image img;
static Vm vm;
static VfsState vs;
static Gate *gate;

static void sleep_ms(uint32_t ms) {
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}

/* /flash: memfs 0 (LittleFS-like), kept on the VM thread; /sd: memfs 1
 * (FAT-like) behind the gate, asynchronous. */
static void setup(void) {
    afx_detach(&vm);
    if (gate) { gate_free(gate); gate = NULL; }
    va_reset(&vm);
    vfs_reset(&vs);
    memfs_init(0, false, true, -1);
    memfs_init(1, true, false, -1);
    gate = gate_new(&memfs_be[1], memfs_ctx(1), NULL);
    CHECK(vfs_mount(&vs, "/flash", &memfs_be[0], memfs_ctx(0)));
    CHECK(vfs_mount(&vs, "/sd", gate_backend(gate), gate));
    vs.sync[0] = 1;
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
    afx_attach(&vm, 0, 0);
}

static Actor *actor(void) {
    Actor *a = actor_new(&vm, 64);
    CHECK(a != NULL);
    a->max_words = 1u << 20;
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
static uint32_t fs(Actor *a, int op, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); args(a, op, fmt, ap); va_end(ap);
    return afx_call(&vm, a, 0, 2, nargs(fmt), NREGS);
}
static uint32_t fs_start(Actor *a, int op, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); args(a, op, fmt, ap); va_end(ap);
    return vm.fs_builtin(&vm, a, 0, 2, nargs(fmt), NREGS);
}
static uint32_t fs_again(Actor *a, const char *fmt) { return vm.fs_builtin(&vm, a, 0, 2, nargs(fmt), NREGS); }
static uint32_t fs_finish(Actor *a, const char *fmt) { return afx_call(&vm, a, 0, 2, nargs(fmt), NREGS); }
static int32_t ival(term t) { CHECK(term_is_int(t)); return term_to_int(t); }
#define ERR1(a) ival(R(a)[0])
#define ERR2(a) ival(R(a)[1])

static uint8_t *pattern(uint32_t n, uint32_t seed) {
    uint8_t *p = malloc(n);
    CHECK(p != NULL);
    for (uint32_t i = 0; i < n; i++) p[i] = (uint8_t)((i * 2654435761u + seed) >> 13);
    return p;
}
static bool bytes_eq(Actor *a, term t, const uint8_t *p, uint32_t n) {
    const uint8_t *q;
    uint32_t m;
    if (!bytes_view(&vm, a, t, &q, &m)) return false;
    return m == n && !memcmp(p, q, n);
}
static void bye(Actor *a) { actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR); afx_settle(&vm); }

/* /sd parks (even without a helper thread); /flash never does. */
TEST(board_mounts_sync_and_async) {
    setup();
    Actor *a = actor();
    CHECK_EQ(fs_start(a, FS_MKDIR, "s", "/sd/d"), VM_BUILTIN_PARK);
    CHECK_EQ(fs_finish(a, "s"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs_start(a, FS_MKDIR, "s", "/flash/d"), R_NORMAL);   /* on the VM thread */
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs_start(a, FS_WRITEFILE, "ss", "/flash/f", "abc"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs_start(a, FS_OPEN, "si", "/flash/f", VFS_READ), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    term f = R(a)[0];
    CHECK_EQ(fs_start(a, FS_READ, "ti", f, 10), R_NORMAL);   /* a File of the sync mount: sync */
    CHECK(bytes_eq(a, R(a)[0], (const uint8_t *)"abc", 3));
    port_close(&vm, f);
    CHECK_EQ(fs(a, FS_RENAME, "ss", "/flash/f", "/sd/f"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_BADPATH);
    CHECK_EQ(fs(a, FS_RENAME, "ss", "/sd/d", "/flash/e"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_BADPATH);
    bye(a);
}

/* 4 files at most, whichever mount; WriteFile's target claim does not
 * count: 3 open + WriteFile works, 4 open + WriteFile is TooMany. */
TEST(board_file_cap) {
    setup();
    Actor *a = actor();
    term f[4];
    const char *paths[4] = { "/flash/a", "/sd/b", "/flash/c", "/sd/d" };
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(fs(a, FS_OPEN, "si", paths[i], VFS_WRITE), R_NORMAL);
        CHECK_EQ(ERR2(a), GOGO_E_OK);
        f[i] = R(a)[0];
    }
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/sd/w", "x"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/w", "x"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK_EQ(fs(a, FS_OPEN, "si", paths[3], VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    f[3] = R(a)[0];
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/sd/w", "y"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_TOOMANY);
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/flash/w", "y"), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_TOOMANY);
    CHECK_EQ(fs(a, FS_OPEN, "si", "/flash/e", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_TOOMANY);
    CHECK_EQ(fs(a, FS_READFILE, "si", "/sd/w", 100), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_TOOMANY);
    for (int i = 0; i < 4; i++) port_close(&vm, f[i]);
    afx_settle(&vm);
    CHECK_EQ(fs(a, FS_READFILE, "si", "/sd/w", 100), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(bytes_eq(a, R(a)[0], (const uint8_t *)"x", 1));
    bye(a);
}

/* A ReadFile of many pieces lands whole, also with collections of the
 * waiting caller between pieces (the result is a pinned handle). */
TEST(board_readfile_pieces_and_gc) {
    setup();
    Actor *a = actor();
    uint32_t n = 5u * VFS_CHUNK + 123u;
    uint8_t *p = pattern(n, 3);
    CHECK_EQ(fs(a, FS_WRITEFILE, "sD", "/sd/big", p, n), R_NORMAL);
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    int reads0 = gate_calls(gate, GATE_READ);
    uint32_t r = fs_start(a, FS_READFILE, "si", "/sd/big", (int)n);
    int turns = 0;
    while (r == VM_BUILTIN_PARK) {
        CHECK(afx_pump(&vm, a, 10000));
        heap_gc(&vm, a, 0, NULL, 0);           /* the caller's heap moves; the result must not */
        r = fs_again(a, "si");
        turns++;
    }
    CHECK_EQ(r, R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(bytes_eq(a, R(a)[0], p, n));
    CHECK(turns >= 6);                          /* RFOPEN + 6 pieces */
    CHECK(gate_calls(gate, GATE_READ) - reads0 >= 6);
    /* Too big for its max: NoMemory before reading. */
    CHECK_EQ(fs(a, FS_READFILE, "si", "/sd/big", 100), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_NOMEMORY);
    free(p);
    bye(a);
}

/* The caller dies between ReadFile pieces: its pinned result goes with it
 * and the late piece is never copied (ASan would see a write after free). */
TEST(board_readfile_caller_dies) {
    if (afx_board_step()) return;               /* needs a held helper */
    setup();
    Actor *a = actor(), *b = actor();
    uint32_t n = 3u * VFS_CHUNK;
    uint8_t *p = pattern(n, 5);
    CHECK_EQ(fs(a, FS_WRITEFILE, "sD", "/sd/big", p, n), R_NORMAL);
    CHECK_EQ(fs_start(a, FS_READFILE, "si", "/sd/big", (int)n), VM_BUILTIN_PARK);
    CHECK(afx_pump(&vm, a, 10000));             /* RFOPEN done */
    int e0 = gate_entered(gate);
    gate_hold(gate, true);
    CHECK_EQ(fs_again(a, "si"), VM_BUILTIN_PARK);   /* the result made, piece 1 sent and held */
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    /* Visible meanwhile (design section 7): the ReadFile's file is open for
     * the path rules (FAT: no write open under a reader) and holds a slot. */
    CHECK_EQ(fs_start(b, FS_OPEN, "si", "/flash/x", VFS_WRITE), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_OK);
    term bf = R(b)[0];
    actor_exit(&vm, a, R_NORMAL, T_EMPTYSTR);   /* while its piece is held */
    gate_hold(gate, false);
    afx_settle(&vm);
    port_close(&vm, bf);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);
    free(p);
    bye(b);
}

/* While a ReadFile runs in pieces, another actor's write open of that
 * path is Busy (FAT-like /sd) and its slot counts against the cap. */
TEST(board_readfile_holds_slot_and_path) {
    if (afx_board_step()) return;
    setup();
    Actor *a = actor(), *b = actor();
    uint32_t n = 3u * VFS_CHUNK;
    uint8_t *p = pattern(n, 7);
    CHECK_EQ(fs(a, FS_WRITEFILE, "sD", "/sd/big", p, n), R_NORMAL);
    term f[3];
    for (int i = 0; i < 3; i++) {
        char path[16];
        snprintf(path, sizeof path, "/flash/o%d", i);
        CHECK_EQ(fs(b, FS_OPEN, "si", path, VFS_WRITE), R_NORMAL);
        CHECK_EQ(ERR2(b), GOGO_E_OK);
        f[i] = R(b)[0];
    }
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_READFILE, "si", "/sd/big", (int)n), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    CHECK_EQ(fs_start(b, FS_OPEN, "si", "/flash/o9", VFS_WRITE), R_NORMAL);   /* 3 + the ReadFile's */
    CHECK_EQ(ERR2(b), GOGO_E_TOOMANY);
    port_close(&vm, f[2]);
    CHECK_EQ(fs_start(b, FS_OPEN, "si", "/sd/big", VFS_WRITE), R_NORMAL);   /* decided at once */
    CHECK_EQ(ERR2(b), GOGO_E_BUSY);
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(a, "si"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK(bytes_eq(a, R(a)[0], p, n));
    port_close(&vm, f[0]);
    port_close(&vm, f[1]);
    bye(a);
    bye(b);
    free(p);
}

/* One request block: a second caller queues (never Busy) while the first
 * is held, and the VM keeps running meanwhile. */
TEST(board_queue_while_held) {
    if (afx_board_step()) return;
    setup();
    Actor *a = actor(), *b = actor(), *c = actor();
    CHECK_EQ(fs(a, FS_WRITEFILE, "ss", "/sd/x", "1"), R_NORMAL);
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(a, FS_STAT, "s", "/sd/x"), VM_BUILTIN_PARK);
    CHECK_EQ(fs_start(b, FS_USAGE, "s", "/sd"), VM_BUILTIN_PARK);
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    CHECK(!afx_pump(&vm, a, 30));
    CHECK_EQ(gate_entered(gate), e0 + 1);       /* b waits for the block */
    CHECK_EQ(fs_start(c, FS_MKDIR, "s", "/flash/m"), R_NORMAL);   /* /flash is not behind it */
    CHECK_EQ(ERR1(c), GOGO_E_OK);
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(a, "s"), R_NORMAL);
    CHECK_EQ(ERR2(a), GOGO_E_OK);
    CHECK_EQ(fs_finish(b, "s"), R_NORMAL);
    CHECK_EQ(ERR2(b), GOGO_E_OK);
    bye(a);
    bye(b);
    bye(c);
}

/* The program ends with 4 files open on /sd and writes still pending (each
 * owner killed while its second Write waits): the board's exit (a drain,
 * the completions, vfs_io_detach: runtime/board/board_main.c) closes every
 * file, the queued closes too (one request block takes one at a time), and
 * what was written is there. Thread and step modes. */
TEST(board_exit_closes_every_file) {
    setup();
    Actor *a[4];
    uint32_t n = VFS_CHUNK - 100u;
    uint8_t *p = pattern(n, 13);
    term f[4];
    for (int i = 0; i < 4; i++) {
        char path[16];
        snprintf(path, sizeof path, "/sd/x%d", i);
        a[i] = actor();
        CHECK_EQ(fs(a[i], FS_OPEN, "si", path, VFS_WRITE), R_NORMAL);
        CHECK_EQ(ERR2(a[i]), GOGO_E_OK);
        f[i] = R(a[i])[0];
        CHECK_EQ(fs(a[i], FS_WRITE, "tD", f[i], p, n), R_NORMAL);
        CHECK_EQ(ERR1(a[i]), GOGO_E_OK);
    }
    CHECK_EQ(gate_open_files(gate), 4);
    if (!afx_board_step()) gate_delay(gate, 5000);
    for (int i = 0; i < 4; i++) {
        uint32_t r = fs_start(a[i], FS_WRITE, "tD", f[i], p, n);   /* pending (step: done, not taken) */
        CHECK(r == VM_BUILTIN_PARK || r == R_NORMAL);
    }
    for (int i = 0; i < 4; i++) actor_exit(&vm, a[i], R_NORMAL, T_EMPTYSTR);   /* the program ends */
    port_drain(&vm, vm_now(&vm));
    afx_detach(&vm);                            /* the exit: drain, take, vfs_io_detach */
    gate_delay(gate, 0);
    CHECK_EQ(gate_open_files(gate), 0);         /* every file closed */
    for (int i = 0; i < 4; i++) {
        char rel[8];
        snprintf(rel, sizeof rel, "/x%d", i);
        int32_t sz;
        bool d;
        CHECK_EQ(memfs_be[1].stat(memfs_ctx(1), rel, &sz, &d), GOGO_E_OK);
        CHECK(sz >= (int32_t)n);                /* the first write is there; the second may be too */
    }
    free(p);
}

/* Closes with no room anywhere (the one block busy, no VM memory for the
 * pending-close list): the slots keep their files (a close owed) and the
 * closes go to the helper later; the VM thread never closes a file itself
 * (it would enter the held medium here and hang). */
TEST(board_close_owed_without_memory) {
    if (afx_board_step()) return;
    setup();
    Actor *a = actor(), *b = actor();
    term f[3];
    for (int i = 0; i < 3; i++) {
        char path[16];
        snprintf(path, sizeof path, "/sd/c%d", i);
        CHECK_EQ(fs(a, FS_OPEN, "si", path, VFS_WRITE), R_NORMAL);
        CHECK_EQ(ERR2(a), GOGO_E_OK);
        f[i] = R(a)[0];
        CHECK_EQ(fs(a, FS_WRITE, "ts", f[i], "data"), R_NORMAL);
    }
    gate_hold(gate, true);
    int e0 = gate_entered(gate);
    CHECK_EQ(fs_start(b, FS_STAT, "s", "/sd/c0"), VM_BUILTIN_PARK);   /* holds the one block */
    CHECK(gate_wait_entered(gate, e0 + 1, 2000));
    test_host_set_arena_cap(test_host_arena_used());                  /* no VM memory left */
    for (int i = 0; i < 3; i++) port_close(&vm, f[i]);
    CHECK_EQ(gate_open_files(gate), 3);                               /* nothing closed on the VM thread */
    test_host_set_arena_cap(0);
    gate_hold(gate, false);
    CHECK_EQ(fs_finish(b, "s"), R_NORMAL);
    afx_settle(&vm);
    CHECK_EQ(gate_open_files(gate), 0);                               /* the owed closes went */
    bye(a);
    bye(b);
}

/* A helper that could not start (no memory) is tried again at the next
 * /sd call; the call before it ran on the VM thread. */
TEST(board_start_retried) {
    if (afx_board_step()) return;
    setup();
    IoUnix *u = afx_board_io(&vm);
    CHECK(u != NULL);
    u->start_fails = 1;
    Actor *a = actor();
    CHECK_EQ(fs(a, FS_MKDIR, "s", "/sd/r1"), R_NORMAL);   /* inline */
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK(!u->running);
    CHECK_EQ(fs(a, FS_MKDIR, "s", "/sd/r2"), R_NORMAL);   /* the helper started now */
    CHECK_EQ(ERR1(a), GOGO_E_OK);
    CHECK(u->running);
    bye(a);
}

/* Detach (VM exit) with a request running: the helper is drained first;
 * the WriteFile cut between pieces never reaches its target, no file is
 * left open and no job outlives its block. */
TEST(board_detach_drains) {
    if (afx_board_step()) return;
    setup();
    Actor *a = actor();
    uint32_t n = 3u * VFS_CHUNK;
    uint8_t *p = pattern(n, 11);
    gate_delay(gate, 20000);
    CHECK_EQ(fs_start(a, FS_WRITEFILE, "sD", "/sd/t", p, n), VM_BUILTIN_PARK);
    sleep_ms(5);
    afx_detach(&vm);                            /* waits for the job in the helper */
    gate_delay(gate, 0);
    CHECK_EQ(gate_open_files(gate), 0);
    int32_t sz;
    bool d;
    CHECK_EQ(memfs_be[1].stat(memfs_ctx(1), "/t", &sz, &d), GOGO_E_NOTFOUND);
    /* its <name>.tmp may stay (as on a server domain's stop); the next
     * WriteFile of t replaces it */
    free(p);
}

/* ---- the helper itself ---- */

typedef struct TJob { IoJob job; int id; int *log; int *n; uint32_t sleep_ms; } TJob;
static pthread_mutex_t tmu = PTHREAD_MUTEX_INITIALIZER;
static void tj_run(IoJob *j) {
    TJob *t = (TJob *)(void *)j;
    if (t->sleep_ms) sleep_ms(t->sleep_ms);
    pthread_mutex_lock(&tmu);
    t->log[(*t->n)++] = t->id;
    pthread_mutex_unlock(&tmu);
}
static int wakes;
static void tj_wake(void *ctx) { (void)ctx; __atomic_add_fetch(&wakes, 1, __ATOMIC_RELAXED); }

TEST(iohelper_fifo_cancel_drain) {
    IoUnix u;
    io_unix_init(&u, tj_wake, NULL, 0);
    const IoHelper *io = io_unix_helper(&u);
    int log[8], n = 0;
    TJob j[4];
    /* Not started: jobs run inline, DONE at once. */
    j[0] = (TJob){ .id = 0, .log = log, .n = &n };
    io_job_init(&j[0].job, tj_run);
    io_submit(io, &j[0].job);
    CHECK(io_job_done(&j[0].job));
    CHECK_EQ(n, 1);
    /* A failed start is retried later. */
    u.start_fails = 1;
    CHECK_EQ(io_start(io), -1);
    CHECK_EQ(io_start(io), 0);
    /* FIFO; a long job delays the next (head-of-line); a cancelled queued job does not run. */
    n = 0;
    wakes = 0;
    for (int i = 0; i < 3; i++) {
        j[i] = (TJob){ .id = i + 1, .log = log, .n = &n, .sleep_ms = i == 0 ? 40u : 0u };
        io_job_init(&j[i].job, tj_run);
    }
    io_submit(io, &j[0].job);
    io_submit(io, &j[1].job);
    io_submit(io, &j[2].job);
    io_job_cancel(&j[1].job);
    CHECK(!io_job_done(&j[2].job));             /* behind the 40 ms job */
    io_drain(io);
    for (int i = 0; i < 3; i++) CHECK(io_job_done(&j[i].job));
    CHECK_EQ(n, 2);
    CHECK_EQ(log[0], 1);
    CHECK_EQ(log[1], 3);
    CHECK_EQ(__atomic_load_n(&wakes, __ATOMIC_RELAXED), 3);
    CHECK(j[0].job.us >= 30000u);
    io_unix_free(&u);
}

/* The VM side frees each job the moment it sees DONE: the helper must not
 * touch it afterwards (ASan and TSan builds check). */
TEST(iohelper_free_at_done) {
    IoUnix u;
    io_unix_init(&u, NULL, NULL, 0);
    const IoHelper *io = io_unix_helper(&u);
    CHECK_EQ(io_start(io), 0);
    int log[1], n = 0;
    for (int round = 0; round < 2000; round++) {
        TJob *t = malloc(sizeof *t);
        CHECK(t != NULL);
        *t = (TJob){ .id = 0, .log = log, .n = &n };
        n = 0;
        io_job_init(&t->job, tj_run);
        io_submit(io, &t->job);
        while (!io_job_done(&t->job)) {}
        free(t);
    }
    io_unix_free(&u);
}

TEST(board_zz_cleanup) {
    afx_detach(&vm);
    if (gate) { gate_free(gate); gate = NULL; }
}
#else
typedef int test_board_unused;
#endif
