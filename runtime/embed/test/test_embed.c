/* The embedding API (include/gogo.h) against real images (testdata/,
 * compiled by `make test-embed` into $GOGO_EMBED_IMAGES): posts, the inbox
 * under threads, the latched wake, freeing while posting, the code.Load
 * switch, the memory cap, host ports (and the examples/hostecho golden),
 * /flash on a host directory (fs_root, fs_quota) and that gogo_free gives
 * back every byte. */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include "test.h"
#include "gogo_posix.h"
#include "embed.h"     /* the Vm inside, for the parameters */
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

/* test_main.c calls it before each test (the VM tests' arena). */
void test_host_arena_forget(void) {}

/* ---- a test host: the POSIX one, with counted memory and captured output ---- */

typedef struct TCtx {
    void *px;               /* a POSIX context: wake and wait */
    long bytes, blocks;     /* atomic: host memory outstanding */
    long fail_after;        /* atomic: allocations left before they fail (-1 = never) */
    char out[8192];         /* the start of stream 1 (VM thread) */
    size_t out_len;
    char err[2048];         /* the start of stream 2 */
    size_t err_len;
    long lines;             /* atomic: newlines on stream 1 */
    int delay;              /* wait first spins a random while (the race test) */
    uint32_t rnd;           /* its generator (VM thread) */
    gogo_vm *reenter;       /* write steps this VM again (the re-entry test) */
    int reenter_rc;
    long wakes;             /* atomic: wake calls */
    int keep;               /* free keeps the blocks (in kept[]) until the test lets them go */
    void *kept[64];
    int n_kept;
} TCtx;

static const gogo_host *px(void) { return gogo_host_posix(); }

static void t_write(void *c, int s, const char *p, size_t n) {
    TCtx *t = c;
    char *buf = s == 2 ? t->err : t->out;
    size_t cap = s == 2 ? sizeof t->err : sizeof t->out, *len = s == 2 ? &t->err_len : &t->out_len;
    size_t k = n < cap - 1 - *len ? n : cap - 1 - *len;
    memcpy(buf + *len, p, k);
    *len += k;
    buf[*len] = 0;
    if (s == 1)
        for (size_t i = 0; i < n; i++)
            if (p[i] == '\n') __atomic_fetch_add(&t->lines, 1, __ATOMIC_RELEASE);
    if (t->reenter) t->reenter_rc = gogo_step(t->reenter, 1);
}

static void *t_alloc(void *c, size_t n) {
    TCtx *t = c;
    if (__atomic_load_n(&t->fail_after, __ATOMIC_RELAXED) >= 0 &&
        __atomic_fetch_sub(&t->fail_after, 1, __ATOMIC_RELAXED) <= 0) return NULL;
    void *p = malloc(n);
    if (p) {
        __atomic_fetch_add(&t->bytes, (long)n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&t->blocks, 1, __ATOMIC_RELAXED);
    }
    return p;
}

static void t_free(void *c, void *p, size_t n) {
    TCtx *t = c;
    __atomic_fetch_sub(&t->bytes, (long)n, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&t->blocks, 1, __ATOMIC_RELAXED);
    if (t->keep && t->n_kept < 64) t->kept[t->n_kept++] = p;
    else free(p);
}

static uint64_t t_now(void *c) { return px()->now_ms(((TCtx *)c)->px); }
static void t_wake(void *c) {
    __atomic_fetch_add(&((TCtx *)c)->wakes, 1, __ATOMIC_RELAXED);
    px()->wake(((TCtx *)c)->px);
}

static void t_wait(void *c, uint32_t ms) {
    TCtx *t = c;
    if (t->delay) {
        /* Widen the window between the step's last check and the wait: a
         * post landing here must still end the wait (the latch). */
        t->rnd = t->rnd * 1103515245u + 12345u;
        for (uint32_t k = (t->rnd >> 16) % 48u; k; k--) sched_yield();
    }
    px()->wait(t->px, ms);
}

static const gogo_host thost = {
    .size = sizeof(gogo_host),
    .write = t_write,
    .alloc = t_alloc,
    .free = t_free,
    .now_ms = t_now,
    .wake = t_wake,
    .wait = t_wait,
};

/* gogo_new's VM, or NULL (its error checked to be one). */
static gogo_vm *new_vm(const gogo_host *h, void *ctx, const gogo_config *cfg) {
    gogo_vm *vm = (gogo_vm *)&vm;   /* not NULL: gogo_new must clear it on failure */
    int rc = gogo_new(h, ctx, cfg, &vm);
    CHECK(rc == GOGO_OK ? vm != NULL : rc < 0 && vm == NULL);
    return rc == GOGO_OK ? vm : NULL;
}

static void tctx_init(TCtx *t) {
    memset(t, 0, sizeof *t);
    t->px = gogo_posix_ctx_new();
    t->fail_after = -1;
    t->rnd = 1;
}

/* Everything the VM took is back. */
static void tctx_done(TCtx *t) {
    CHECK_EQ(__atomic_load_n(&t->bytes, __ATOMIC_ACQUIRE), 0);
    CHECK_EQ(__atomic_load_n(&t->blocks, __ATOMIC_ACQUIRE), 0);
    gogo_posix_ctx_free(t->px);
}

/* ---- images ---- */

typedef struct Img { uint32_t *w; size_t len; } Img;

static Img image(const char *name) {
    Img r = { NULL, 0 };
    const char *dir = getenv("GOGO_EMBED_IMAGES");
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ggb", dir ? dir : "build/embed", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("  cannot open %s\n", path); return r; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    r.w = malloc((size_t)n);
    if (fread(r.w, 1, (size_t)n, f) != (size_t)n) n = 0;
    fclose(f);
    r.len = (size_t)n;
    return r;
}

static gogo_vm *new_loaded(TCtx *t, const char *prog, const gogo_config *cfg) {
    gogo_vm *vm = new_vm(&thost, t, cfg);
    CHECK(vm != NULL);
    if (!vm) return NULL;
    Img im = image(prog);
    CHECK(im.w != NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    return vm;
}

/* Steps until idle or done; returns that. */
static int settle(gogo_vm *vm) {
    int r;
    while ((r = gogo_step(vm, 0)) == GOGO_RUNNABLE) {}
    return r;
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Waits (yielding) until t has printed `want` lines; false after 20 s. */
static bool await_lines(TCtx *t, long want) {
    uint64_t end = mono_ms() + 20000u;
    while (__atomic_load_n(&t->lines, __ATOMIC_ACQUIRE) < want) {
        if (mono_ms() > end) return false;
        sched_yield();
    }
    return true;
}

static int post_retry(gogo_poster *ps, const char *name, int32_t kind, const void *d, size_t n) {
    int r;
    while ((r = gogo_poster_post(ps, name, strlen(name), kind, d, n)) == GOGO_EFULL) sched_yield();
    return r;
}

/* ---- tests ---- */

TEST(embed_post_roundtrip) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(gogo_next_deadline(vm), GOGO_NEVER);
    CHECK(strcmp(t.out, "ready\n") == 0);
    CHECK_EQ(gogo_post(vm, "echo", 4, 7, "hello", 5), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "echo", 4, -5, NULL, 0), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "echo", 4, 2000000000, "x", 1), GOGO_OK);   /* a boxed Kind */
    static uint8_t big[10000];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)i;
    CHECK_EQ(gogo_post(vm, "echo", 4, 3, big, sizeof big), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK(strcmp(t.out, "ready\npost 7 5 hello\npost -5 0 \npost 2000000000 1 x\npost 3 10000 0 15\n") == 0);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_delivered, 4);
    CHECK_EQ(st.posts_dropped, 0);
    CHECK(st.mem_used > 0 && st.mem_peak >= st.mem_used);
    /* Limits. */
    CHECK_EQ(gogo_post(vm, "echo", 4, 1, big, GOGO_POST_DATA_MAX + 1u), GOGO_E2BIG);
    char longname[GOGO_POST_NAME_MAX + 2];
    memset(longname, 'n', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    CHECK_EQ(gogo_post(vm, longname, strlen(longname), 1, NULL, 0), GOGO_E2BIG);
    CHECK_EQ(gogo_post(vm, longname, GOGO_POST_NAME_MAX, 1, NULL, 0), GOGO_OK);   /* a length, no NUL needed */
    CHECK_EQ(gogo_post(vm, NULL, 0, 1, NULL, 0), GOGO_EINVAL);
    CHECK_EQ(gogo_post(vm, "echo", 4, 1, NULL, 3), GOGO_EINVAL);
    /* The name keeps the VM alive; Kind -1 ends main and the VM. */
    CHECK_EQ(gogo_post(vm, "echo", 4, -1, NULL, 0), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK_EQ(gogo_step(vm, 0), GOGO_DONE);
    CHECK(strstr(t.out, "bye\n") != NULL);
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_post_unknown_name) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(gogo_post(vm, "nobody", 6, 1, "x", 1), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "", 0, 2, NULL, 0), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "echo", 4, 3, NULL, 0), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_dropped, 2);
    CHECK_EQ(st.posts_delivered, 1);
    CHECK(strcmp(t.out, "ready\npost 3 0 \n") == 0);
    gogo_free(vm);   /* still running: its ports close, its memory goes back */
    tctx_done(&t);
}

/* A post sent before the program registered its name is dropped. */
TEST(embed_post_before_register) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_post(vm, "echo", 4, 1, NULL, 0), GOGO_OK);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_dropped, 1);
    CHECK(strcmp(t.out, "ready\n") == 0);
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_inbox_full) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);   /* not started: nothing drains */
    for (int i = 0; i < GOGO_POST_MAX; i++) CHECK_EQ(gogo_post(vm, "echo", 4, i, "abc", 3), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "echo", 4, 999, NULL, 0), GOGO_EFULL);
    CHECK_EQ(gogo_post(vm, "echo", 4, 999, NULL, 0), GOGO_EFULL);
    gogo_free(vm);   /* frees the queued posts too */
    tctx_done(&t);
}

TEST(embed_inbox_full_then_drains) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    for (int i = 0; i < GOGO_POST_MAX; i++) CHECK_EQ(gogo_post(vm, "echo", 4, i, NULL, 0), GOGO_OK);
    CHECK_EQ(gogo_post(vm, "echo", 4, 999, NULL, 0), GOGO_EFULL);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(gogo_post(vm, "echo", 4, 999, NULL, 0), GOGO_OK);   /* room again */
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(__atomic_load_n(&t.lines, __ATOMIC_ACQUIRE), 1 + GOGO_POST_MAX + 1);
    gogo_free(vm);
    tctx_done(&t);
}

/* ---- threads ---- */

typedef struct Producer {
    pthread_t th;
    gogo_poster *ps;
    int id, n;
    int ok, closed;
} Producer;

static void *produce(void *arg) {
    Producer *p = arg;
    for (int s = 1; s <= p->n; s++) {
        int r = post_retry(p->ps, "count", p->id * 1000000 + s, NULL, 0);
        if (r == GOGO_OK) p->ok++;
        else if (r == GOGO_ECLOSED) { p->closed++; break; }
    }
    return NULL;
}

/* 4 threads x 25000 posts to a VM running on its own thread. */
TEST(embed_post_threads) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "count", NULL);
    CHECK_EQ(gogo_run_thread(vm), GOGO_OK);
    CHECK_EQ(gogo_run_thread(vm), GOGO_ESTATE);
    CHECK(await_lines(&t, 1));
    Producer p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = (Producer){ .ps = gogo_poster_new(vm), .id = i, .n = 25000 };
        pthread_create(&p[i].th, NULL, produce, &p[i]);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(p[i].th, NULL);
        CHECK_EQ(p[i].ok, 25000);
    }
    CHECK_EQ(post_retry(p[0].ps, "count", -1, NULL, 0), GOGO_OK);
    for (int i = 0; i < 4; i++) gogo_poster_free(p[i].ps);
    CHECK_EQ(gogo_join(vm), GOGO_OK);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_delivered + st.posts_dropped, 100001);
    char want[64];
    snprintf(want, sizeof want, "ready\ncount %llu bad 0\n", (unsigned long long)st.posts_delivered - 1u);
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want) != 0) printf("  out: %s", t.out);
    CHECK_EQ(st.posts_dropped, 0);
    gogo_free(vm);
    tctx_done(&t);
}

/* The lost-wakeup race: each post lands while the VM thread goes idle (in
 * the window widened by t_wait's delay); a wake it slept through would
 * hang the handshake. */
TEST(embed_wake_race) {
    TCtx t; tctx_init(&t);
    t.delay = 1;
    const char *e = getenv("GOGO_EMBED_RACE_N");
    long n = e ? atol(e) : 100000;
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_run_thread(vm), GOGO_OK);
    CHECK(await_lines(&t, 1));
    uint32_t rnd = 7;
    long i;
    for (i = 1; i <= n; i++) {
        rnd = rnd * 1103515245u + 12345u;
        for (uint32_t k = (rnd >> 16) % 8u; k; k--) sched_yield();
        if (gogo_poster_post(ps, "echo", 4, (int32_t)i, NULL, 0) != GOGO_OK || !await_lines(&t, i + 1)) break;
    }
    CHECK_EQ(i, n + 1);
    CHECK_EQ(gogo_poster_post(ps, "echo", 4, -1, NULL, 0), GOGO_OK);
    gogo_poster_free(ps);
    CHECK_EQ(gogo_join(vm), GOGO_OK);
    gogo_free(vm);
    tctx_done(&t);
}

/* Producers with posters post while the owner frees the VM: no crash,
 * later posts get GOGO_ECLOSED, and every byte comes back once the last
 * poster goes (destroy runs then, not before). */
TEST(embed_post_while_freeing) {
    for (int round = 0; round < 20; round++) {
        TCtx t; tctx_init(&t);
        gogo_vm *vm = new_loaded(&t, "count", NULL);
        CHECK_EQ(gogo_run_thread(vm), GOGO_OK);
        CHECK(await_lines(&t, 1));
        Producer p[4];
        for (int i = 0; i < 4; i++) {
            p[i] = (Producer){ .ps = gogo_poster_new(vm), .id = i, .n = 1000000 };
            pthread_create(&p[i].th, NULL, produce, &p[i]);
        }
        struct timespec d = { 0, (long)(round % 5) * 200000L };
        nanosleep(&d, NULL);
        gogo_free(vm);                 /* stops the VM thread, then frees */
        for (int i = 0; i < 4; i++) {
            pthread_join(p[i].th, NULL);
            CHECK_EQ(p[i].closed, 1);
            CHECK_EQ(gogo_poster_post(p[i].ps, "count", 5, 1, NULL, 0), GOGO_ECLOSED);
            gogo_poster_free(p[i].ps);
        }
        tctx_done(&t);
    }
}

/* The same on a VM the owner steps itself: no run thread, so no join or
 * mutex orders the free against the posts; only the post handshake does.
 * Many short rounds, the free landing at varying points of a post. */
typedef struct Hammer {
    gogo_poster *ps;
    long ok, closed;
} Hammer;

static void *hammer(void *arg) {
    Hammer *h = arg;
    for (;;) {
        int r = gogo_poster_post(h->ps, "echo", 4, 1, "abcd", 4);
        if (r == GOGO_OK) __atomic_fetch_add(&h->ok, 1, __ATOMIC_RELEASE);
        else if (r == GOGO_ECLOSED) { h->closed++; break; }
        else sched_yield();   /* full */
    }
    return NULL;
}

TEST(embed_post_while_freeing_stepped) {
    const char *e = getenv("GOGO_EMBED_FREE_ROUNDS");
    long rounds = e ? atol(e) : 2000;
    gogo_config cfg = GOGO_CONFIG_INIT;
    cfg.max_actors = 16;
    for (long round = 0; round < rounds; round++) {
        TCtx t; tctx_init(&t);
        gogo_vm *vm = new_loaded(&t, "echo", &cfg);
        CHECK_EQ(gogo_start(vm), GOGO_OK);
        CHECK_EQ(settle(vm), GOGO_IDLE);
        Hammer h = { gogo_poster_new(vm), 0, 0 };
        pthread_t th;
        pthread_create(&th, NULL, hammer, &h);
        long want = round % 4;   /* free before, right at, or after the first posts */
        while (__atomic_load_n(&h.ok, __ATOMIC_ACQUIRE) < want) sched_yield();
        if (round & 1) gogo_step(vm, 1);
        gogo_free(vm);
        pthread_join(th, NULL);
        CHECK_EQ(h.closed, 1);
        CHECK_EQ(gogo_poster_post(h.ps, "echo", 4, 1, NULL, 0), GOGO_ECLOSED);
        gogo_poster_free(h.ps);
        tctx_done(&t);
    }
}

/* Closing posts from another thread ends gogo_run on the owner thread,
 * though the program's actor holds a name and waits for posts. */
static void *close_later(void *arg) {
    gogo_poster *ps = arg;
    struct timespec d = { 0, 20000000L };
    nanosleep(&d, NULL);
    CHECK_EQ(gogo_poster_post(ps, "echo", 4, 5, NULL, 0), GOGO_OK);
    gogo_poster_close_posts(ps);
    CHECK_EQ(gogo_poster_post(ps, "echo", 4, 6, NULL, 0), GOGO_ECLOSED);
    gogo_poster_free(ps);
    return NULL;
}

TEST(embed_close_posts_ends_run) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    pthread_t th;
    pthread_create(&th, NULL, close_later, gogo_poster_new(vm));
    CHECK_EQ(gogo_run(vm), GOGO_OK);       /* returns: posts closed, main blocked */
    pthread_join(th, NULL);
    /* The post sent before the close was still delivered. */
    CHECK(strcmp(t.out, "ready\npost 5 0 \n") == 0);
    CHECK_EQ(gogo_post(vm, "echo", 4, 7, NULL, 0), GOGO_ECLOSED);
    long wakes = __atomic_load_n(&t.wakes, __ATOMIC_RELAXED);
    gogo_close_posts(vm);                  /* again: no effect, no wake */
    CHECK_EQ(__atomic_load_n(&t.wakes, __ATOMIC_RELAXED), wakes);
    gogo_free(vm);
    tctx_done(&t);
}

/* Once the program has finished, posts are refused (posts close at
 * GOGO_DONE); one that raced the end is counted as dropped. */
TEST(embed_post_after_done_refused) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(gogo_post(vm, "echo", 4, -1, NULL, 0), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK_EQ(gogo_post(vm, "echo", 4, 4, "x", 1), GOGO_ECLOSED);
    CHECK_EQ(gogo_step(vm, 0), GOGO_DONE);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_delivered, 1);
    CHECK_EQ(st.posts_dropped, 0);
    gogo_free(vm);
    tctx_done(&t);
}

/* gogo_free stops a VM thread that is busy (never idle) too. */
TEST(embed_free_stops_busy_thread) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "spin", NULL);
    CHECK_EQ(gogo_run_thread(vm), GOGO_OK);
    struct timespec d = { 0, 2000000L };
    nanosleep(&d, NULL);
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_run_until_done) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "sleeper", NULL);
    CHECK_EQ(gogo_run(vm), GOGO_OK);
    CHECK(strcmp(t.out, "a\nb\n") == 0);
    CHECK_EQ(gogo_run(vm), GOGO_OK);   /* done stays done */
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_next_deadline) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "sleeper", NULL);
    CHECK_EQ(gogo_next_deadline(vm), GOGO_NEVER);   /* not started */
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    uint64_t t0 = mono_ms();
    CHECK_EQ(settle(vm), GOGO_IDLE);
    int64_t dl = gogo_next_deadline(vm);
    CHECK(dl != GOGO_NEVER);
    CHECK(dl >= (int64_t)t0 + 40 && dl <= (int64_t)mono_ms() + 50);
    while (mono_ms() < (uint64_t)dl) sched_yield();
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK(strcmp(t.out, "a\nb\n") == 0);
    CHECK_EQ(gogo_next_deadline(vm), GOGO_NEVER);
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_code_load_switch) {
    for (int allow = 0; allow <= 1; allow++) {
        TCtx t; tctx_init(&t);
        gogo_config cfg = GOGO_CONFIG_INIT;
        cfg.flags = allow ? GOGO_CONFIG_CODE_LOAD : 0;
        gogo_vm *vm = new_loaded(&t, "codeload", &cfg);
        CHECK_EQ(gogo_start(vm), GOGO_OK);
        CHECK_EQ(settle(vm), GOGO_DONE);
        /* refused: NoMemory (3); allowed: the bytes are BadImage (17) */
        CHECK(strcmp(t.out, allow ? "load 17\n" : "load 3\n") == 0);
        gogo_free(vm);
        tctx_done(&t);
    }
}

TEST(embed_mem_limit) {
    size_t peak[2];
    for (int k = 0; k < 2; k++) {
        TCtx t; tctx_init(&t);
        gogo_config cfg = GOGO_CONFIG_INIT;
        cfg.max_actors = 16;
        cfg.mem_limit = k ? 0 : 96u * 1024u;
        gogo_vm *vm = new_loaded(&t, "hog", &cfg);
        CHECK_EQ(gogo_start(vm), GOGO_OK);
        CHECK_EQ(settle(vm), GOGO_DONE);
        CHECK(strstr(t.err, "crashed: oom") != NULL);
        gogo_stats st = GOGO_STATS_INIT;
        CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
        peak[k] = st.mem_peak;
        gogo_free(vm);
        tctx_done(&t);
    }
    CHECK(peak[0] <= 96u * 1024u);
    CHECK(peak[1] > 96u * 1024u);   /* the actor's own limit (256 KB) */
}

TEST(embed_lifecycle_errors) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK(vm != NULL);
    CHECK_EQ(gogo_start(vm), GOGO_ESTATE);
    CHECK_EQ(gogo_step(vm, 0), GOGO_ESTATE);
    CHECK_EQ(gogo_join(vm), GOGO_ESTATE);
    uint32_t junk[16] = { 1, 2, 3 };
    CHECK_EQ(gogo_load(vm, junk, sizeof junk, 0), GOGO_EIMAGE);
    CHECK(strstr(t.err, "gogo: bad image: ") != NULL);
    CHECK_EQ(gogo_load(vm, junk, 7, 0), GOGO_EIMAGE);
    CHECK_EQ(gogo_load(vm, (const char *)junk + 1, 8, 0), GOGO_EINVAL);   /* borrowed, unaligned */
    Img im = image("echo");
    /* A failed load leaves the VM loadable; borrowed this time. */
    CHECK_EQ(gogo_load(vm, im.w, im.len, 0), GOGO_OK);
    CHECK_EQ(gogo_load(vm, im.w, im.len, 0), GOGO_ESTATE);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(gogo_start(vm), GOGO_ESTATE);              /* a VM runs once */
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_free(vm);
    free(im.w);
    tctx_done(&t);
}

/* The image format: the same major with a minor up to the VM's loads;
 * an older major or a newer minor is GOGO_EVERSION, naming both formats,
 * and the VM stays loadable. */
TEST(embed_image_version) {
    TCtx t; tctx_init(&t);
    Img im = image("echo");
    uint32_t stamped = im.w[1];                      /* 15.7: it calls actor.Register */
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    unsigned minor = gogo_image_format() & 0xFFFFu;   /* the VM's newest minor */
    CHECK(stamped >> 16 == 15u && (stamped & 0xFFFFu) <= minor);
    char want[96];
    snprintf(want, sizeof want, "gogo: unsupported image format 15.%u (this VM runs 15.0 to 15.%u)", minor + 1u, minor);
    im.w[1] = 15u << 16 | (minor + 1u);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_EVERSION);
    CHECK(strstr(t.err, want) != NULL);
    im.w[1] = 14u;
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_EVERSION);
    CHECK(strstr(t.err, "image format 0.14 ") != NULL);
    im.w[1] = stamped;
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_free(vm);
    free(im.w);
    tctx_done(&t);
}

/* Versions, and one description per result: the API's codes are the
 * shared ones negated. */
TEST(embed_versions_and_errors) {
    CHECK_EQ(gogo_version(), GOGO_VERSION);
    CHECK_EQ(gogo_version() >> 16, GOGO_VERSION_MAJOR);
    CHECK_EQ(gogo_image_format() >> 16, 15u);
    Img im = image("echo");
    CHECK(im.w != NULL);
    if (im.w) {
        CHECK(im.w[1] >> 16 == gogo_image_format() >> 16 && (im.w[1] & 0xFFFFu) <= (gogo_image_format() & 0xFFFFu));
        free(im.w);
    }
    static const int codes[] = { GOGO_OK, GOGO_ENOTFOUND, GOGO_EEXIST, GOGO_ENOMEM, GOGO_EFULL, GOGO_EBUSY,
                                 GOGO_EINVAL, GOGO_ECLOSED, GOGO_EREQUIRES, GOGO_EIMAGE, GOGO_E2BIG,
                                 GOGO_EVERSION, GOGO_ESTATE };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        CHECK(codes[i] <= 0);
        CHECK(strcmp(gogo_strerror(codes[i]), "unknown error") != 0);
        for (size_t k = 0; k < i; k++) CHECK(codes[k] != codes[i]);
    }
    CHECK(strcmp(gogo_strerror(GOGO_EINVAL), "bad argument") == 0);
    CHECK_EQ(GOGO_EINVAL, -GOGO_E_BADARG);
    CHECK_EQ(GOGO_EVERSION, -GOGO_E_BADVERSION);
    CHECK(strcmp(gogo_strerror(-GOGO_E_RESET), "connection reset") == 0);   /* a port.Closed reason */
    for (int c = 1; c <= GOGO_E_SHARED_LAST; c++) CHECK(strcmp(gogo_strerror(-c), "unknown error") != 0);
    CHECK(strcmp(gogo_strerror(GOGO_IDLE), "idle: nothing to do until a deadline or a wake") == 0);
    CHECK(strcmp(gogo_strerror(GOGO_DONE), "done: the program has finished") == 0);
    CHECK(strcmp(gogo_strerror(GOGO_E_IO), "unknown error") == 0);       /* positive: not a result */
    CHECK(strcmp(gogo_strerror(-1000), "unknown error") == 0);
    CHECK(strcmp(gogo_strerror(-(GOGO_E_SHARED_LAST + 1)), "unknown error") == 0);
}

/* Inspecting an image without a VM: its format, requirements and
 * exports, the same validation as gogo_load. hostport opens "hp". */
TEST(embed_image_info) {
    Img im = image("hostport");
    CHECK(im.w != NULL);
    if (!im.w) return;
    gogo_image_info info = GOGO_IMAGE_INFO_INIT;
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &info), GOGO_OK);
    CHECK_EQ(info.format, im.w[1]);
    CHECK_EQ(info.n_requires, 1);
    CHECK(info.n_exports >= 1);
    gogo_name names[2];
    uint32_t nr = 99;
    CHECK_EQ(gogo_image_requires(im.w, im.len, names, 2, &nr), GOGO_OK);
    CHECK_EQ(nr, 1);
    CHECK(names[0].len == 2 && memcmp(names[0].ptr, "hp", 2) == 0);
    CHECK_EQ(gogo_image_requires(im.w, im.len, NULL, 0, &nr), GOGO_OK);   /* count only */
    CHECK_EQ(nr, 1);
    CHECK_EQ(gogo_image_requires(im.w, im.len, NULL, 1, &nr), GOGO_EINVAL);
    CHECK_EQ(gogo_image_requires(im.w, im.len, names, 2, NULL), GOGO_EINVAL);
    /* Below the v0.2 size (one that ends before n_exports): refused, and
     * nothing is written. */
    gogo_image_info small;
    memset(&small, 0xEE, sizeof small);
    small.size = 12;
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &small), GOGO_EINVAL);
    CHECK_EQ(small.size, 12);
    CHECK_EQ(small.n_requires, 0xEEEEEEEEu);
    /* A newer caller's larger struct: size says what this library filled. */
    struct { gogo_image_info i; uint32_t later; } big;
    memset(&big, 0xEE, sizeof big);
    big.i.size = sizeof big;
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &big.i), GOGO_OK);
    CHECK_EQ(big.i.size, sizeof(gogo_image_info));
    CHECK_EQ(big.later, 0xEEEEEEEEu);
    /* On an error every output is written: no caller junk comes back. */
    memset(&big, 0x55, sizeof big);
    big.i.size = sizeof big.i;
    uint32_t bad[4] = { 1, 2, 3, 4 };
    CHECK_EQ(gogo_image_info_get(bad, sizeof bad, &big.i), GOGO_EIMAGE);
    CHECK(big.i.format == 0 && big.i.n_requires == 0 && big.i.n_exports == 0);
    info.size = 0;
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &info), GOGO_EINVAL);
    info.size = sizeof info;
    /* A newer minor: GOGO_EVERSION, the format still given. */
    uint32_t fmt = im.w[1];
    im.w[1] = gogo_image_format() + 1u;
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &info), GOGO_EVERSION);
    CHECK_EQ(info.format, gogo_image_format() + 1u);
    CHECK_EQ(gogo_image_requires(im.w, im.len, names, 2, &nr), GOGO_EVERSION);
    CHECK_EQ(nr, 0);
    im.w[1] = fmt;
    CHECK_EQ(gogo_image_info_get((const char *)im.w + 2, im.len - 4, &info), GOGO_EINVAL);   /* unaligned */
    uint32_t junk[4] = { 1, 2, 3, 4 };
    CHECK_EQ(gogo_image_info_get(junk, sizeof junk, &info), GOGO_EIMAGE);
    CHECK_EQ(gogo_image_info_get(im.w, 6, &info), GOGO_EIMAGE);
    free(im.w);
    /* Without requirements. */
    im = image("echo");
    CHECK_EQ(gogo_image_info_get(im.w, im.len, &info), GOGO_OK);
    CHECK_EQ(info.n_requires, 0);
    free(im.w);
}

TEST(embed_no_main) {
    TCtx t; tctx_init(&t);
    /* codeload's image with its only export renamed: no "main". */
    Img im = image("codeload");
    uint8_t *b = (uint8_t *)im.w;
    int renamed = 0;
    for (size_t i = 0; i + 4 <= im.len; i++)
        if (memcmp(b + i, "main", 4) == 0) { b[i] = 'x'; renamed++; }
    CHECK(renamed > 0);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    int r = gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY);
    if (r == GOGO_OK) {
        CHECK_EQ(gogo_start(vm), GOGO_ENOTFOUND);
        CHECK(strstr(t.err, "no main") != NULL);
        CHECK_EQ(gogo_start(vm), GOGO_ENOTFOUND);   /* still new: the same refusal */
    }
    gogo_free(vm);
    free(im.w);
    tctx_done(&t);
}

TEST(embed_reentry_refused) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    t.reenter = vm;
    t.reenter_rc = 1;
    CHECK_EQ(settle(vm), GOGO_IDLE);   /* "ready" is written from inside the step */
    CHECK_EQ(t.reenter_rc, GOGO_EBUSY);
    t.reenter = NULL;
    gogo_free(vm);
    tctx_done(&t);
}

TEST(embed_host_validation) {
    TCtx t; tctx_init(&t);
    gogo_vm *out = NULL;
    gogo_host h = thost;
    h.alloc = NULL;
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.free = NULL;
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.now_ms = NULL;
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.write = NULL;
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.wake = NULL;                  /* wait without wake */
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h.wait = NULL;                             /* a busy-loop host: fine */
    gogo_vm *vm = new_vm(&h, &t, NULL);
    CHECK(vm != NULL);
    CHECK_EQ(gogo_run(vm), GOGO_EINVAL);
    CHECK_EQ(gogo_run_thread(vm), GOGO_EINVAL);
    gogo_free(vm);
    h = thost; h.code_free = t_free;           /* one of a pair */
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.size = 0;                     /* not from GOGO_HOST_INIT */
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    h = thost; h.size = 7;
    CHECK_EQ(gogo_new(&h, &t, NULL, &out), GOGO_EINVAL);
    gogo_config cfg = GOGO_CONFIG_INIT;
    cfg.fs_root = "/nonexistent-gogo-root";    /* not a directory (embed_fs_root_bad) */
    CHECK_EQ(gogo_new(&thost, &t, &cfg, &out), GOGO_EINVAL);
    cfg.fs_root = NULL;
    CHECK_EQ(gogo_new(NULL, NULL, NULL, &out), GOGO_EINVAL);
    CHECK_EQ(gogo_new(&thost, &t, NULL, NULL), GOGO_EINVAL);
    CHECK(out == NULL);
    /* Out of memory at every step of gogo_new and gogo_load. */
    Img im = image("echo");
    for (long k = 0; k < 40; k++) {
        t.fail_after = k;
        gogo_vm *v = NULL;
        int rc = gogo_new(&thost, &t, NULL, &v);
        CHECK(rc == GOGO_OK || rc == GOGO_ENOMEM);
        if (v) {
            int r = gogo_load(v, im.w, im.len, GOGO_LOAD_COPY);
            CHECK(r == GOGO_OK || r == GOGO_ENOMEM);
            gogo_free(v);
        }
        t.fail_after = -1;
        CHECK_EQ(__atomic_load_n(&t.bytes, __ATOMIC_ACQUIRE), 0);
    }
    free(im.w);
    tctx_done(&t);
}

/* The size-first structs: a host table or config from an older header
 * (smaller) gets the defaults for what it lacks; one from a newer header
 * (larger) has its unknown fields ignored. The config must have a size,
 * known flags and a max_actors the PID space holds. */
typedef struct BigHost { gogo_host h; void (*later)(void *); uint64_t more[4]; } BigHost;
typedef struct BigConfig { gogo_config c; uint64_t later[4]; } BigConfig;

TEST(embed_sized_structs) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = NULL;
    /* No size before the first (v0.2) one is taken: one that ends inside
     * a field (half of wake) or before the last field is refused. */
    gogo_host h = thost;
    h.size = (uint32_t)((const char *)&h.wake - (const char *)&h) + 4u;
    CHECK_EQ(gogo_new(&h, &t, NULL, &vm), GOGO_EINVAL);
    h.size = (uint32_t)((const char *)&h.destroy - (const char *)&h);
    CHECK_EQ(gogo_new(&h, &t, NULL, &vm), GOGO_EINVAL);
    h = thost;
    h.reserved = 1;                            /* reserved words must be 0 */
    CHECK_EQ(gogo_new(&h, &t, NULL, &vm), GOGO_EINVAL);
    /* A newer one: its extra fields are not read. */
    BigHost bh;
    memset(&bh, 0xA5, sizeof bh);
    bh.h = thost;
    bh.h.size = sizeof bh;
    bh.later = NULL;
    vm = new_vm(&bh.h, &t, NULL);
    CHECK(vm != NULL);
    gogo_free(vm);
    BigConfig bc;
    memset(&bc, 0xA5, sizeof bc);
    bc.c = (gogo_config)GOGO_CONFIG_INIT;
    bc.c.size = sizeof bc;
    vm = new_vm(&thost, &t, &bc.c);
    CHECK(vm != NULL);
    gogo_free(vm);
    gogo_config c = GOGO_CONFIG_INIT;
    c.size = 12;                               /* inside mem_limit */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.reserved = 1;
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.reserved2 = 1;                           /* the word that keeps the struct free of tail padding */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.size = (uint32_t)offsetof(gogo_config, actor_memory) + 2u;   /* past v0.2, inside a field */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.size = (uint32_t)offsetof(gogo_config, actor_memory);        /* a 0.2 struct and two fields */
    vm = new_vm(&thost, &t, &c);
    CHECK(vm != NULL);
    gogo_free(vm);
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.size = 0;                                /* not from GOGO_CONFIG_INIT */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.flags = 2;                               /* a flag this library does not know */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.flags = 0;
    c.max_actors = 65521;
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.max_actors = 0;
    c.mem_limit = UINT64_MAX;                  /* larger than size_t on 32-bit: no cap */
    t.err_len = 0;
    t.err[0] = 0;
    vm = new_vm(&thost, &t, &c);
    CHECK(vm != NULL);
    if (vm) CHECK(vm->vm.va.limit >= ((size_t)1 << 47));      /* the most a parameter holds */
    CHECK(strcmp(t.err, "") == 0);             /* silently: v0.2's "no cap" */
    gogo_free(vm);
    tctx_done(&t);
}

/* The VM's parameters in the config (appended after v0.2.0): each is
 * honoured, bytes_per_actor alone too (with the default VM-wide count); a
 * config from an older header, whatever follows it in memory, gets the
 * defaults. */
typedef struct OldConfig { gogo_config c; } OldConfig;

/* A host store with vm.handles set (the value in handles_key). */
static const char *handles_key;
static int32_t handles_get(void *c, const uint8_t *k, uint32_t kl, uint8_t *b, uint32_t cap) {
    (void)c;
    if (!handles_key || kl != 10 || memcmp(k, "vm.handles", 10)) return -1;
    uint32_t n = (uint32_t)strlen(handles_key);
    if (b) memcpy(b, handles_key, n < cap ? n : cap);
    return (int32_t)n;
}

TEST(embed_config_params) {
    TCtx t; tctx_init(&t);
    gogo_config c = GOGO_CONFIG_INIT;
    c.actor_memory = 64u << 10;
    c.bytes_handles = 100;
    c.bytes_per_actor = 10;
    gogo_vm *vm = new_vm(&thost, &t, &c);
    CHECK(vm != NULL);
    if (vm) {
        CHECK_EQ(vm->vm.actor_words, 16384);
        CHECK_EQ(vm->vm.bytes_cap, 100);
        CHECK_EQ(vm->vm.bytes_per_actor, 10);
        gogo_free(vm);
    }
    c = (gogo_config)GOGO_CONFIG_INIT;
    c.bytes_per_actor = 4;                      /* alone */
    vm = new_vm(&thost, &t, &c);
    CHECK(vm != NULL);
    if (vm) {
        CHECK_EQ(vm->vm.bytes_cap, GOGO_BYTES_HANDLES);
        CHECK_EQ(vm->vm.bytes_per_actor, 4);
        CHECK_EQ(vm->vm.actor_words, GOGO_DEFAULT_MAX_WORDS);
        gogo_free(vm);
    }
    /* bytes_per_actor alone beats the M of the host's vm.handles, not its N. */
    gogo_host hk = thost;
    hk.config_get = handles_get;
    static const char *const keys[] = { "8000/100", "8000", "/100", "x/100" };
    static const uint16_t want_n[] = { 8000, 8000, GOGO_BYTES_HANDLES, GOGO_BYTES_HANDLES };
    for (int k = 0; k < 4; k++) {
        handles_key = keys[k];
        vm = new_vm(&hk, &t, &c);
        CHECK(vm != NULL);
        if (vm) {
            CHECK_EQ(vm->vm.bytes_cap, want_n[k]);
            CHECK_EQ(vm->vm.bytes_per_actor, 4);
            gogo_free(vm);
        }
    }
    handles_key = NULL;
    t.err_len = 0;
    t.err[0] = 0;
    OldConfig o;
    memset(&o, 0x5A, sizeof o);                 /* garbage where the new fields are */
    o.c.size = (uint32_t)offsetof(gogo_config, actor_memory);
    o.c.flags = 0;
    o.c.mem_limit = 0;
    o.c.max_actors = 0;
    o.c.reserved = 0;
    o.c.grant = NULL;
    o.c.fs_root = NULL;
    o.c.fs_quota = 0;
    o.c.max_ports = 0;
    o.c.max_links = 0;
    vm = new_vm(&thost, &t, &o.c);
    CHECK(vm != NULL);
    if (vm) {
        CHECK_EQ(vm->vm.actor_words, GOGO_DEFAULT_MAX_WORDS);
        CHECK_EQ(vm->vm.bytes_cap, GOGO_BYTES_HANDLES);
        CHECK_EQ(vm->vm.bytes_per_actor, GOGO_BYTES_PER_ACTOR);
        gogo_free(vm);
    }
    tctx_done(&t);
}

/* The host table is copied: one on the stack may go once gogo_new has
 * returned. destroy runs once, after the last reference. */
static int destroyed;
static void t_destroy(void *c) { CHECK(c == &destroyed); destroyed++; }

TEST(embed_host_copied_and_destroyed) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm;
    {
        gogo_host h = thost;
        vm = new_vm(&h, &t, NULL);
        memset(&h, 0, sizeof h);               /* the VM has its own copy */
    }
    CHECK(vm != NULL);
    gogo_free(vm);
    tctx_done(&t);
    /* destroy gets the ctx; with a retained handle it waits for the
     * release. */
    destroyed = 0;
    gogo_host d = GOGO_HOST_INIT;
    d.write = gogo_host_posix()->write;
    d.alloc = gogo_host_posix()->alloc;
    d.free = gogo_host_posix()->free;
    d.now_ms = gogo_host_posix()->now_ms;
    d.destroy = t_destroy;
    vm = new_vm(&d, &destroyed, NULL);
    gogo_poster *ps = gogo_poster_new(vm), *ps2 = gogo_poster_new(vm);
    gogo_free(vm);
    CHECK_EQ(destroyed, 0);
    CHECK_EQ(gogo_poster_post(ps, "x", 1, 1, NULL, 0), GOGO_ECLOSED);
    gogo_poster_close_posts(ps);              /* harmless after the free */
    gogo_poster_free(ps);
    CHECK_EQ(destroyed, 0);
    gogo_poster_free(ps2);
    CHECK_EQ(destroyed, 1);
    gogo_poster_free(NULL);
    CHECK(gogo_poster_new(NULL) == NULL);
    CHECK_EQ(gogo_poster_post(NULL, "x", 1, 1, NULL, 0), GOGO_EINVAL);
    /* Not when gogo_new fails: the ctx stays the host's. */
    gogo_config c = GOGO_CONFIG_INIT;
    c.fs_quota = -1;
    CHECK_EQ(gogo_new(&d, &destroyed, &c, &vm), GOGO_EINVAL);
    CHECK_EQ(destroyed, 1);
}

/* A poster is a block of its own: making one can fail (out of memory).
 * A second free is undefined behaviour; what this checks is only what
 * the code does while the block is not reused (the host here keeps freed
 * blocks): it does not drop the VM's reference twice. A GOGO_DEBUG build
 * asserts there instead, so it is not run. */
TEST(embed_poster_alloc_and_double_free) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    t.fail_after = 0;
    CHECK(gogo_poster_new(vm) == NULL);
    t.fail_after = -1;
#if !GOGO_DEBUG
    t.keep = 1;
    gogo_poster *a = gogo_poster_new(vm), *b = gogo_poster_new(vm);
    CHECK(a != NULL && b != NULL && a != b);
    gogo_poster_free(a);
    gogo_poster_free(a);                       /* caught: no second unref */
    CHECK_EQ(gogo_poster_post(a, "echo", 4, 1, NULL, 0), GOGO_EINVAL);
    gogo_free(vm);                             /* b still holds the VM */
    CHECK_EQ(gogo_poster_post(b, "echo", 4, 1, NULL, 0), GOGO_ECLOSED);
    gogo_poster_free(b);
    t.keep = 0;
    for (int i = 0; i < t.n_kept; i++) free(t.kept[i]);
#else
    gogo_free(vm);
#endif
    tctx_done(&t);
}

/* The default host on its own: a VM that owns its POSIX context. */
TEST(embed_posix_host) {
    gogo_vm *vm = NULL;
    CHECK_EQ(gogo_new_posix(NULL, &vm), GOGO_OK);
    CHECK(vm != NULL);
    Img im = image("sleeper");
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_run(vm), GOGO_OK);   /* prints a and b on stdout */
    gogo_free(vm);
    const gogo_host *h = gogo_host_posix();
    CHECK(h->unix_time_ms(NULL) > 1700000000000LL);
    CHECK(h->set_unix_time_ms(NULL, 1800000000000LL) < 0);   /* refused: the OS owns it */
    uint32_t r[8];
    int same = 0;
    for (int i = 0; i < 8; i++) r[i] = h->random(NULL);
    for (int i = 1; i < 8; i++) same += r[i] == r[0];
    CHECK(same < 7);
    /* A latched wake: the next wait returns at once. */
    void *c = gogo_posix_ctx_new();
    uint64_t t0 = h->now_ms(c);
    h->wake(c);
    h->wait(c, 5000);
    h->wait(c, 20);   /* the latch was consumed: this one times out */
    uint64_t dt = h->now_ms(c) - t0;
    CHECK(dt >= 15 && dt < 2000);
    gogo_posix_ctx_free(c);
}

/* ---- host ports (gogo_register_port) ---- */

/* A host port driver's record of its calls. Its open accepts Arg >= 0
 * (with echo set, it answers with an event Kind = Arg, Data = the cfg's
 * Data); a command is recorded and, with echo set, sent back to the owner
 * with Kind + 1. */
typedef struct HCtx {
    int echo;
    int opens, commands, closes;   /* atomic */
    gogo_port port;                /* the last opened (VM thread, read after a sync) */
    int32_t arg, kind;
    char data[64];
    size_t len;
    int emit_rc, emit_fails;
    int32_t open_kind;             /* nonzero: open emits (open_kind, open_data) */
    const char *open_data;
    int refuse;                    /* open refuses (after its emit) */
    int end_on;                    /* nonzero: a command of this Kind ends the port (gogo_port_close) */
    int open_close_rc;             /* gogo_port_close tried from open (with vm set) */
    int close_close_rc;            /* ... and from close */
    int close_emit_rc;             /* an emit tried from close */
    gogo_vm *vm;                   /* set: re-entry tried from open */
    int reenter_step, reenter_reg, reenter_start;
} HCtx;

static int h_open(void *ctx, gogo_vm *vm, gogo_port port, int32_t arg, const uint8_t *data, size_t len) {
    HCtx *h = ctx;
    if (arg < 0) return -1;
    h->port = port;
    h->arg = arg;
    h->len = len < sizeof h->data ? len : sizeof h->data;
    if (len) memcpy(h->data, data, h->len);
    if (h->vm) {
        static const gogo_port_driver none = GOGO_PORT_DRIVER_INIT;
        h->reenter_step = gogo_step(h->vm, 1);
        h->reenter_reg = gogo_register_port(h->vm, "late", 4, &none, NULL);
        h->reenter_start = gogo_start(h->vm);
        h->open_close_rc = gogo_port_close(vm, port, 1);
    }
    if (h->echo) h->emit_rc = gogo_port_emit(vm, port, arg, data, len);
    if (h->open_kind) h->emit_rc = gogo_port_emit(vm, port, h->open_kind, h->open_data, strlen(h->open_data));
    if (h->emit_rc) h->emit_fails++;
    if (h->refuse) return -1;
    __atomic_fetch_add(&h->opens, 1, __ATOMIC_RELEASE);
    return 0;
}

static void h_command(void *ctx, gogo_vm *vm, gogo_port port, int32_t kind, const uint8_t *data, size_t len) {
    HCtx *h = ctx;
    if (h->end_on && kind == h->end_on) {
        h->emit_rc = gogo_port_close(vm, port, GOGO_E_IO);
        __atomic_fetch_add(&h->commands, 1, __ATOMIC_RELEASE);
        return;
    }
    h->kind = kind;
    h->len = len < sizeof h->data ? len : sizeof h->data;
    if (len) memcpy(h->data, data, h->len);
    if (h->echo) h->emit_rc = gogo_port_emit(vm, port, kind + 1, data, len);
    if (h->emit_rc) h->emit_fails++;
    __atomic_fetch_add(&h->commands, 1, __ATOMIC_RELEASE);
}

static void h_close(void *ctx, gogo_vm *vm, gogo_port port) {
    HCtx *h = ctx;
    h->close_emit_rc = gogo_port_emit(vm, port, 1000, NULL, 0);
    h->close_close_rc = gogo_port_close(vm, port, 1);
    __atomic_fetch_add(&h->closes, 1, __ATOMIC_RELEASE);
}

static const gogo_port_driver hdrv = {
    .size = sizeof(gogo_port_driver),
    .open = h_open,
    .command = h_command,
    .close = h_close,
};

static gogo_vm *new_hostport(TCtx *t, HCtx *h) {
    memset(h, 0, sizeof *h);
    gogo_vm *vm = new_vm(&thost, t, NULL);
    CHECK(vm != NULL);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, h), GOGO_OK);
    Img im = image("hostport");
    CHECK(im.w != NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    return vm;
}

static int ctl(gogo_vm *vm, int32_t kind) {
    int r = gogo_post(vm, "ctl", 3, kind, NULL, 0);
    return r ? r : settle(vm);
}

/* The golden: examples/hostecho under an echo host, its output compared
 * with examples/hostecho/embed.out. */
TEST(embed_hostecho_golden) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    h.echo = 1;
    h.end_on = 100;                /* as port.c: Kind 100 ends the port */
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK_EQ(gogo_register_port(vm, "echo", 4, &hdrv, &h), GOGO_OK);
    Img im = image("hostecho");
    CHECK(im.w != NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_run(vm), GOGO_OK);
    const char *dir = getenv("GOGO_EMBED_EXAMPLES");
    char path[512], want[2048];
    snprintf(path, sizeof path, "%s/hostecho/embed.out", dir ? dir : "examples");
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    size_t n = f ? fread(want, 1, sizeof want - 1, f) : 0;
    if (f) fclose(f);
    want[n] = 0;
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want) != 0) printf("  out:\n%s", t.out);
    CHECK_EQ(h.opens, 2);          /* Arg -1 was refused by the host */
    CHECK_EQ(h.commands, 5);       /* the stale Send never reached it */
    CHECK_EQ(h.closes, 2);
    CHECK_EQ(h.emit_rc, GOGO_OK);
    CHECK_EQ(h.emit_fails, 0);
    gogo_free(vm);
    tctx_done(&t);
}

/* Open with a config, a command in, an event out (from outside a step and
 * from inside the command), the Kind boxed and the Data large. */
TEST(embed_hostport_echo) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.opens, 1);
    CHECK_EQ(h.arg, 1);
    CHECK_EQ(h.len, 0);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1000, "hi", 2), GOGO_OK);
    static uint8_t big[5000];
    CHECK_EQ(gogo_port_emit(vm, h.port, 2000000000, big, sizeof big), GOGO_OK);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1001, NULL, 0), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 2), GOGO_IDLE);
    CHECK_EQ(h.commands, 1);
    CHECK_EQ(h.kind, 5);
    CHECK(h.len == 3 && memcmp(h.data, "cmd", 3) == 0);
    CHECK(strcmp(t.out, "ready\nopen true\nevent 1000 2\nevent 2000000000 5000\nevent 1001 0\n") == 0);
    /* Bad arguments. */
    CHECK_EQ(gogo_port_emit(vm, h.port, 1, NULL, 1), GOGO_EINVAL);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1, big, GOGO_POST_DATA_MAX + 1u), GOGO_E2BIG);
    gogo_port bad = 99;                                       /* not a port's value */
    CHECK_EQ(gogo_port_emit(vm, bad, 1, NULL, 0), GOGO_EINVAL);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_poster_port_post(ps, bad, 1, NULL, 0), GOGO_EINVAL);
    gogo_poster_free(ps);
    gogo_port other = (h.port + (1u << 16)) & 0xFFFF0000u;    /* the next slot: no port there */
    CHECK_EQ(gogo_port_emit(vm, other, 1, NULL, 0), GOGO_ECLOSED);
    CHECK_EQ(h.closes, 0);
    CHECK_EQ(ctl(vm, -1), GOGO_DONE);   /* main's exit closes its port */
    CHECK_EQ(h.closes, 1);
    gogo_free(vm);
    CHECK_EQ(h.closes, 1);
    tctx_done(&t);
}

/* openerr's driver: its open returns the Arg (0 accepts). */
static int code_open(void *ctx, gogo_vm *vm, gogo_port port, int32_t arg, const uint8_t *data, size_t len) {
    (void)ctx; (void)vm; (void)port; (void)data; (void)len;
    return arg;
}

/* A refusal with a negative GOGO_E* of a shared code reaches port.Open as
 * that code; any other nonzero value (GOGO_ESTATE, the API's own; a code
 * past the shared ones; a positive value) as errors.Busy. */
TEST(embed_hostport_open_codes) {
    TCtx t; tctx_init(&t);
    static const gogo_port_driver drv = { .size = sizeof(gogo_port_driver), .open = code_open };
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK(vm != NULL);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &drv, NULL), GOGO_OK);
    Img im = image("openerr");
    CHECK(im.w != NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_run(vm), GOGO_OK);
    static const char want[] =
        "open 0: ok\n"
        "open -6: bad argument\n"                      /* GOGO_EINVAL */
        "open -5: busy\n"                              /* GOGO_EBUSY */
        "open -3: out of memory\n"                     /* GOGO_ENOMEM */
        "open -29: remote actor unreachable\n"         /* the last shared code */
        "open -1: not found\n"                         /* GOGO_ENOTFOUND */
        "open -30: busy\n"                             /* past the shared codes */
        "open -36: busy\n"                             /* GOGO_ESTATE */
        "open 7: busy\n";                              /* positive */
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want) != 0) printf("  out:\n%s", t.out);
    gogo_free(vm);
    tctx_done(&t);
}

/* A closed port's value never names it again, nor the port opened next in
 * its slot; a Send to its stale PID never reaches the host. */
TEST(embed_hostport_stale) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    gogo_port old = h.port;
    CHECK_EQ(ctl(vm, 3), GOGO_IDLE);
    CHECK_EQ(h.closes, 1);
    CHECK_EQ(h.close_emit_rc, GOGO_ECLOSED);   /* no event after the close */
    CHECK_EQ(h.close_close_rc, GOGO_ECLOSED);
    CHECK_EQ(h.commands, 0);
    CHECK_EQ(gogo_port_emit(vm, old, 1000, NULL, 0), GOGO_ECLOSED);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_poster_port_post(ps, old, 1000, NULL, 0), GOGO_OK);   /* dropped when delivered */
    gogo_poster_free(ps);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    CHECK_EQ(st.posts_dropped, 1);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.port >> 16, old >> 16);         /* the same slot (an internal detail) */
    CHECK(h.port != old);
    CHECK_EQ(gogo_port_emit(vm, old, 1000, NULL, 0), GOGO_ECLOSED);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1000, NULL, 0), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK(strcmp(t.out, "ready\nopen true\nclosed\nopen true\nevent 1000 0\n") == 0);
    gogo_free(vm);                     /* the open port is closed: once */
    CHECK_EQ(h.closes, 2);
    tctx_done(&t);
}

/* gogo_port_close: the owner gets port.Closed{From: the port, Reason},
 * the port closes (the driver's close runs once), and its value names
 * nothing after; between steps or from a callback. */
TEST(embed_hostport_close) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    gogo_port p = h.port;
    CHECK_EQ(gogo_port_close(vm, p, GOGO_E_IO), GOGO_OK);
    CHECK_EQ(h.closes, 1);
    CHECK_EQ(h.close_close_rc, GOGO_ECLOSED);   /* closing already */
    CHECK_EQ(gogo_port_close(vm, p, GOGO_E_IO), GOGO_ECLOSED);
    CHECK_EQ(gogo_port_emit(vm, p, 1000, NULL, 0), GOGO_ECLOSED);
    CHECK_EQ(gogo_port_close(vm, 0, 0), GOGO_EINVAL);
    CHECK_EQ(gogo_port_close(NULL, p, 0), GOGO_EINVAL);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 3), GOGO_IDLE);            /* the program's own close: the PID is stale */
    CHECK_EQ(h.closes, 1);
    /* From the port's own command, with a boxed Reason too. */
    h.end_on = 5;
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 2), GOGO_IDLE);            /* a command of Kind 5 */
    CHECK_EQ(h.emit_rc, GOGO_OK);
    CHECK_EQ(h.closes, 2);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    /* A reason is a positive code that fits an int term. */
    CHECK_EQ(gogo_port_close(vm, h.port, 0), GOGO_EINVAL);           /* Normal means half-closed */
    CHECK_EQ(gogo_port_close(vm, h.port, -GOGO_E_IO), GOGO_EINVAL);
    CHECK_EQ(gogo_port_close(vm, h.port, 2000000000), GOGO_EINVAL);
    /* Posts queued for the port before the close come before the Closed. */
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_poster_port_post(ps, h.port, 1001, "a", 1), GOGO_OK);
    CHECK_EQ(gogo_poster_port_post(ps, h.port, 1002, "bc", 2), GOGO_OK);
    gogo_poster_free(ps);
    CHECK_EQ(gogo_port_close(vm, h.port, 1000000), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    static const char want[] = "ready\nopen true\nended true 8\nclosed\nopen true\nended true 8\nopen true\n"
                               "event 1001 1\nevent 1002 2\nended true 1000000\n";
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want)) printf("  out:\n%s", t.out);
    gogo_free(vm);
    CHECK_EQ(h.closes, 3);
    tctx_done(&t);
}

/* The Closed is never dropped: here the owner's mailbox is over its quota
 * (events emitted until one is refused), and the Closed still comes,
 * after the events it did take. */
TEST(embed_hostport_close_over_quota) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    static uint8_t big[4000];
    int n = 0, r;
    while ((r = gogo_port_emit(vm, h.port, 1000, big, sizeof big)) == GOGO_OK && n < 10000) n++;
    CHECK_EQ(r, GOGO_EFULL);
    CHECK(n > 0);
    CHECK_EQ(gogo_port_close(vm, h.port, GOGO_E_IO), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(__atomic_load_n(&t.lines, __ATOMIC_ACQUIRE), 2 + n + 1);   /* ready, open, the events, ended */
    CHECK(strstr(t.out, "ended true 8\n") != NULL || t.out_len >= sizeof t.out - 1);
    CHECK_EQ(h.closes, 1);
    gogo_free(vm);
    tctx_done(&t);
}

/* A driver below the v0.2 size or with a reserved word set is refused;
 * a newer (larger) one is taken, its NULL hooks skipped. A stats struct
 * below the v0.2 size is refused; a larger one is filled as far as this
 * library's fields go. */
TEST(embed_hostport_sized) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    gogo_port_driver d = hdrv;
    d.size = 0;
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &d, &h), GOGO_EINVAL);
    d.size = (uint32_t)((const char *)&d.command - (const char *)&d);   /* before the v0.2 size */
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &d, &h), GOGO_EINVAL);
    d.size = sizeof d;
    d.reserved = 7;
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &d, &h), GOGO_EINVAL);
    struct { gogo_port_driver d; void (*later)(void); } bd;   /* a newer driver: open only */
    memset(&bd, 0, sizeof bd);
    bd.d.size = sizeof bd;
    bd.d.open = h_open;
    bd.later = (void (*)(void))abort;         /* not this library's: never called */
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &bd.d, &h), GOGO_OK);
    Img im = image("hostport");
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.opens, 1);
    CHECK_EQ(ctl(vm, 2), GOGO_IDLE);            /* no command hook: ignored */
    CHECK_EQ(ctl(vm, 3), GOGO_IDLE);            /* no close hook */
    CHECK_EQ(h.commands, 0);
    CHECK_EQ(h.closes, 0);
    gogo_stats cut;
    memset(&cut, 0xEE, sizeof cut);
    cut.size = 12;                                /* inside posts_delivered */
    CHECK_EQ(gogo_get_stats(vm, &cut), GOGO_EINVAL);
    cut.size = (uint32_t)((const char *)&cut.mem_used - (const char *)&cut);   /* before the v0.2 size */
    CHECK_EQ(gogo_get_stats(vm, &cut), GOGO_EINVAL);
    CHECK_EQ(cut.posts_delivered, 0xEEEEEEEEEEEEEEEEull);
    gogo_stats exact = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &exact), GOGO_OK);
    CHECK_EQ(exact.posts_delivered, 3);
    struct { gogo_stats s; uint64_t later; } big;
    memset(&big, 0xEE, sizeof big);
    big.s.size = sizeof big;
    CHECK_EQ(gogo_get_stats(vm, &big.s), GOGO_OK);
    CHECK_EQ(big.s.size, sizeof(gogo_stats));     /* the library's fields end there */
    CHECK_EQ(big.later, 0xEEEEEEEEEEEEEEEEull);
    gogo_stats st = GOGO_STATS_INIT;
    st.size = 4;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_EINVAL);
    CHECK_EQ(gogo_get_stats(vm, NULL), GOGO_EINVAL);
    gogo_free(vm);
    tctx_done(&t);
}

/* The owner's exit closes the port, and the host's close runs once. */
TEST(embed_hostport_owner_exit) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 5), GOGO_IDLE);
    CHECK_EQ(h.opens, 1);
    CHECK_EQ(h.arg, 2);
    CHECK_EQ(h.closes, 1);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1000, NULL, 0), GOGO_ECLOSED);
    CHECK(strcmp(t.out, "ready\nchild opened true\n") == 0);
    gogo_free(vm);
    CHECK_EQ(h.closes, 1);
    tctx_done(&t);
}

/* Handoff: later events go to the new owner, whose exit closes the port. */
TEST(embed_hostport_handoff) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 4), GOGO_IDLE);
    CHECK_EQ(gogo_port_emit(vm, h.port, 1000, "x", 1), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(h.closes, 0);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_poster_port_post(ps, h.port, 1999, "end", 3), GOGO_OK);
    gogo_poster_free(ps);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(h.closes, 1);
    CHECK(strcmp(t.out, "ready\nopen true\nhandoff true\nkid event 1000 x\nkid event 1999 end\n") == 0);
    gogo_free(vm);
    CHECK_EQ(h.closes, 1);
    tctx_done(&t);
}

/* Registration: the runtime's driver names, duplicates, the limit, after
 * the load, and from a hook (open's re-entry attempts). The embed board
 * has no drivers (test_hostport.c gives a VM a board that has). */
TEST(embed_hostport_register) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK_EQ(gogo_register_port(vm, "gpio", 4, &hdrv, &h), GOGO_EEXIST);
    CHECK_EQ(gogo_register_port(vm, "tcp", 3, &hdrv, &h), GOGO_EEXIST);
    CHECK_EQ(gogo_register_port(vm, "screen", 6, &hdrv, &h), GOGO_EEXIST);
    CHECK_EQ(gogo_register_port(vm, "file", 4, &hdrv, &h), GOGO_EEXIST);
    CHECK_EQ(gogo_register_port(vm, NULL, 2, &hdrv, &h), GOGO_EINVAL);
    CHECK_EQ(gogo_register_port(vm, "h\0p", 3, &hdrv, &h), GOGO_EINVAL);   /* a NUL inside */
    CHECK_EQ(gogo_register_port(vm, "", 0, &hdrv, &h), GOGO_EINVAL);
    CHECK_EQ(gogo_register_port(vm, "x", 1, NULL, &h), GOGO_EINVAL);
    char longname[GOGO_PORT_NAME_MAX + 2];
    memset(longname, 'n', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    CHECK_EQ(gogo_register_port(vm, longname, strlen(longname), &hdrv, &h), GOGO_E2BIG);
    longname[GOGO_PORT_NAME_MAX] = 0;
    CHECK_EQ(gogo_register_port(vm, longname, strlen(longname), &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_EEXIST);
    CHECK_EQ(gogo_register_port(vm, "c", 1, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_register_port(vm, "d", 1, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_register_port(vm, "e", 1, &hdrv, &h), GOGO_EFULL);
    /* A failed load keeps the registrations. */
    uint32_t junk[4] = { 1, 2, 3, 4 };
    CHECK_EQ(gogo_load(vm, junk, sizeof junk, 0), GOGO_EIMAGE);
    Img im = image("hostport");
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_register_port(vm, "f", 1, &hdrv, &h), GOGO_ESTATE);    /* after the load */
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(gogo_register_port(vm, "e", 1, &hdrv, &h), GOGO_ESTATE);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    h.vm = vm;
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.opens, 1);
    CHECK_EQ(h.reenter_step, GOGO_EBUSY);
    CHECK_EQ(h.reenter_reg, GOGO_EBUSY);
    CHECK_EQ(h.reenter_start, GOGO_EBUSY);
    CHECK_EQ(h.open_close_rc, GOGO_EBUSY);     /* refuse the open instead */
    gogo_free(vm);
    CHECK_EQ(h.closes, 1);
    tctx_done(&t);
}

/* With posts closed, an open host port no longer keeps the VM alive. */
TEST(embed_hostport_close_posts) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    gogo_close_posts(vm);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_poster_port_post(ps, h.port, 1000, NULL, 0), GOGO_ECLOSED);
    gogo_poster_free(ps);
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK_EQ(h.closes, 1);
    gogo_free(vm);
    tctx_done(&t);
}

/* Requirements: the hostport image opens "hp" by a constant name, so it
 * requires it. Unregistered, the load is GOGO_EREQUIRES naming "hp" (and
 * the VM stays loadable); registered before the load, it loads; a grant
 * that leaves "hp" out hides the registered port. */
TEST(embed_hostport_requirement) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    Img im = image("hostport");
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_EREQUIRES);
    CHECK(strstr(t.err, "gogo: image requires hp, which this VM lacks\n") != NULL);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    gogo_free(vm);
    static const char *const only_ui[] = { "ui", NULL };
    static const char *const with_hp[] = { "ui", "hp", NULL };
    gogo_config cfg = GOGO_CONFIG_INIT;
    cfg.grant = only_ui;
    vm = new_vm(&thost, &t, &cfg);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_EREQUIRES);
    gogo_free(vm);
    cfg.grant = with_hp;
    vm = new_vm(&thost, &t, &cfg);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_OK);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.opens, 1);
    gogo_free(vm);
    free(im.w);
    tctx_done(&t);
}

typedef struct PortProducer {
    pthread_t th;
    gogo_poster *ps;
    gogo_port port;
    int n, ok;                     /* ok: atomic */
} PortProducer;

static void *port_produce(void *arg) {
    PortProducer *p = arg;
    for (int s = 0; s < p->n; s++) {
        int r;
        while ((r = gogo_poster_port_post(p->ps, p->port, 1000 + s, "data", 4)) == GOGO_EFULL) sched_yield();
        if (r == GOGO_OK) __atomic_fetch_add(&p->ok, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* Posts from another thread to a port that closes meanwhile: those
 * delivered after the close are dropped and counted; nothing is lost
 * from the accounting. */
TEST(embed_hostport_post_threads) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_OK);
    Img im = image("hostport");
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    gogo_poster *ps = gogo_poster_new(vm);
    CHECK_EQ(gogo_run_thread(vm), GOGO_OK);
    CHECK(await_lines(&t, 1));
    CHECK_EQ(post_retry(ps, "ctl", 1, NULL, 0), GOGO_OK);
    CHECK(await_lines(&t, 2));                 /* "open true": the port is known */
    CHECK_EQ(__atomic_load_n(&h.opens, __ATOMIC_ACQUIRE), 1);
    PortProducer p = { .ps = gogo_poster_new(vm), .port = h.port, .n = 3000 };
    pthread_create(&p.th, NULL, port_produce, &p);
    while (__atomic_load_n(&p.ok, __ATOMIC_ACQUIRE) < 1000) sched_yield();
    CHECK_EQ(post_retry(ps, "ctl", 3, NULL, 0), GOGO_OK);   /* closes mid-stream */
    pthread_join(p.th, NULL);
    CHECK_EQ(p.ok, 3000);
    uint64_t end = mono_ms() + 20000u;
    while (__atomic_load_n(&h.closes, __ATOMIC_ACQUIRE) < 1 && mono_ms() < end) sched_yield();
    CHECK_EQ(__atomic_load_n(&h.closes, __ATOMIC_ACQUIRE), 1);
    for (int i = 0; i < 20; i++) CHECK_EQ(gogo_poster_port_post(p.ps, h.port, 3, NULL, 0), GOGO_OK);
    CHECK_EQ(post_retry(ps, "ctl", -1, NULL, 0), GOGO_OK);
    gogo_poster_free(p.ps);
    gogo_poster_free(ps);
    CHECK_EQ(gogo_join(vm), GOGO_OK);
    gogo_stats st = GOGO_STATS_INIT;
    CHECK_EQ(gogo_get_stats(vm, &st), GOGO_OK);
    long events = __atomic_load_n(&t.lines, __ATOMIC_ACQUIRE) - 4;   /* ready, open, closed, bye */
    /* 3 ctl posts and the events delivered; the rest dropped. */
    CHECK_EQ(st.posts_delivered, 3 + (uint64_t)events);
    CHECK_EQ(st.posts_delivered + st.posts_dropped, 3 + 3000 + 20);
    CHECK(events >= 1000);
    CHECK(st.posts_dropped >= 20);
    CHECK_EQ(h.closes, 1);
    gogo_free(vm);
    tctx_done(&t);
}

/* Events emitted from open wait for its outcome: a refused open's are
 * discarded (inline and off-heap alike), an accepted one's follow it. */
TEST(embed_hostport_open_emit) {
    TCtx t; tctx_init(&t);
    HCtx h;
    gogo_vm *vm = new_hostport(&t, &h);
    static const char big[] = "an event long enough to go off-heap as a Bytes handle, over sixty-four bytes";
    h.refuse = 1;
    h.open_kind = 4242;
    h.open_data = big;
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.emit_rc, GOGO_OK);
    h.open_data = "ghost";
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(h.emit_rc, GOGO_OK);
    CHECK(strcmp(t.out, "ready\nopen false\nopen false\n") == 0);
    h.refuse = 0;
    h.open_kind = 1500;
    h.open_data = "hi";
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK(strcmp(t.out, "ready\nopen false\nopen false\nopen true\nevent 1500 2\n") == 0);
    CHECK_EQ(h.opens, 1);
    CHECK_EQ(h.closes, 0);          /* a refused open has no close */
    gogo_free(vm);
    CHECK_EQ(h.closes, 1);
    tctx_done(&t);
}

/* A paired driver (a pipe's two ends): the close of either end closes its
 * peer with gogo_port_close, and the peer's close tries the same back.
 * Closes nest, and each port knows it is closing: the inner close of the
 * first end is GOGO_ECLOSED (no second Closed, no NULL message), and so is
 * an emit to an end whose close is running, before and after the nested
 * close returns. */
typedef struct Pair {
    gogo_port ends[2];
    int peer_rc[2];                /* gogo_port_close of the peer, from each end's close */
    int emit_before[2], emit_after[2];   /* an emit to the closing end, around that close */
    int closes;
} Pair;

static int pair_open(void *ctx, gogo_vm *vm, gogo_port port, int32_t arg, const uint8_t *data, size_t len) {
    Pair *pr = ctx;
    (void)vm; (void)data; (void)len;
    if (arg < 0 || arg > 1 || pr->ends[arg]) return GOGO_EBUSY;
    pr->ends[arg] = port;
    return 0;
}

static void pair_close(void *ctx, gogo_vm *vm, gogo_port port) {
    Pair *pr = ctx;
    int me = pr->ends[0] == port ? 0 : 1;
    pr->emit_before[me] = gogo_port_emit(vm, port, 1000, NULL, 0);
    pr->peer_rc[me] = pr->ends[!me] ? gogo_port_close(vm, pr->ends[!me], GOGO_E_CLOSED) : 1;
    pr->emit_after[me] = gogo_port_emit(vm, port, 1000, NULL, 0);
    pr->ends[me] = 0;
    pr->closes++;
}

static const gogo_port_driver pair_drv = { .size = sizeof(gogo_port_driver), .open = pair_open, .close = pair_close };

TEST(embed_hostport_pair_close) {
    TCtx t; tctx_init(&t);
    Pair pr; memset(&pr, 0, sizeof pr);
    gogo_vm *vm = new_vm(&thost, &t, NULL);
    CHECK(vm != NULL);
    CHECK_EQ(gogo_register_port(vm, "acme.pair", 9, &pair_drv, &pr), GOGO_OK);
    Img im = image("pair");
    CHECK(im.w != NULL);
    CHECK_EQ(gogo_load(vm, im.w, im.len, GOGO_LOAD_COPY), GOGO_OK);
    free(im.w);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    /* The program's port.Close of end 0. */
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(ctl(vm, 2), GOGO_IDLE);
    CHECK_EQ(pr.closes, 2);
    CHECK_EQ(pr.peer_rc[0], GOGO_OK);
    CHECK_EQ(pr.peer_rc[1], GOGO_ECLOSED);
    for (int k = 0; k < 2; k++) {
        CHECK_EQ(pr.emit_before[k], GOGO_ECLOSED);
        CHECK_EQ(pr.emit_after[k], GOGO_ECLOSED);
    }
    /* The host's gogo_port_close of end 1, between steps. */
    memset(&pr, 0, sizeof pr);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    CHECK_EQ(gogo_port_close(vm, pr.ends[1], GOGO_E_IO), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    CHECK_EQ(pr.closes, 2);
    CHECK_EQ(pr.peer_rc[1], GOGO_OK);
    CHECK_EQ(pr.peer_rc[0], GOGO_ECLOSED);
    CHECK_EQ(pr.emit_after[1], GOGO_ECLOSED);
    static const char want[] = "ready\nopen true true\nclosed a\nended false true 7\n"
                               "open true true\nended false true 8\nended true false 7\n";
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want)) printf("  out:\n%s", t.out);
    /* Both open at gogo_free: each closes once. */
    memset(&pr, 0, sizeof pr);
    CHECK_EQ(ctl(vm, 1), GOGO_IDLE);
    gogo_free(vm);
    CHECK_EQ(pr.closes, 2);
    tctx_done(&t);
}

/* Registration is before gogo_load (a registered port satisfies the
 * image's requirement of its name): after it, GOGO_ESTATE. */
TEST(embed_hostport_register_after_load) {
    TCtx t; tctx_init(&t);
    HCtx h; memset(&h, 0, sizeof h);
    gogo_vm *vm = new_loaded(&t, "echo", NULL);
    CHECK_EQ(gogo_register_port(vm, "hp", 2, &hdrv, &h), GOGO_ESTATE);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_IDLE);
    gogo_free(vm);
    tctx_done(&t);
}

/* ---- /flash (fs_root) ---- */

/* A fresh temp directory in buf (cap bytes). */
static void temp_dir(char *buf, size_t cap) {
    snprintf(buf, cap, "%s/gogoembed-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    CHECK(mkdtemp(buf) != NULL);
}
static void rm_tree(const char *dir) {
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK_EQ(system(cmd), 0);
}
static long file_size(const char *dir, const char *rel) {
    char p[600];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, rel);
    return lstat(p, &st) == 0 ? (long)st.st_size : -1;
}

/* Two VMs with their own roots and quotas, stepped alternately: each
 * counts only its own files. */
TEST(embed_fs_root_quota_per_vm) {
    char ra[256], rb[256];
    temp_dir(ra, sizeof ra);
    temp_dir(rb, sizeof rb);
    TCtx ta, tb;
    tctx_init(&ta);
    tctx_init(&tb);
    gogo_config ca = GOGO_CONFIG_INIT, cb = GOGO_CONFIG_INIT;
    ca.fs_root = ra;
    ca.fs_quota = 1000;
    cb.fs_root = rb;
    cb.fs_quota = 2500;
    gogo_vm *a = new_loaded(&ta, "fsuse", &ca);
    gogo_vm *b = new_loaded(&tb, "fsuse", &cb);
    CHECK_EQ(gogo_start(a), GOGO_OK);
    CHECK_EQ(gogo_start(b), GOGO_OK);
    int sa = GOGO_RUNNABLE, sb = GOGO_RUNNABLE;
    for (long i = 0; i < 1000000 && (sa == GOGO_RUNNABLE || sb == GOGO_RUNNABLE); i++) {
        if (sa == GOGO_RUNNABLE) sa = gogo_step(a, 4);
        if (sb == GOGO_RUNNABLE) sb = gogo_step(b, 4);
    }
    CHECK_EQ(sa, GOGO_DONE);
    CHECK_EQ(sb, GOGO_DONE);
    /* a.txt holds 5 bytes; big gets the whole 100-byte chunks that fit
     * and then the rest of the room. */
    static const char want_a[] = "write 0\nread hello 0\nstat 0\nmkdir 0\nreaddir 0\nbig 900 11\n"
                                 "usage 1000 1000 0\nrename 0\nremove 0\n";
    static const char want_b[] = "write 0\nread hello 0\nstat 0\nmkdir 0\nreaddir 0\nbig 2400 11\n"
                                 "usage 2500 2500 0\nrename 0\nremove 0\n";
    CHECK(strcmp(ta.out, want_a) == 0);
    CHECK(strcmp(tb.out, want_b) == 0);
    if (strcmp(ta.out, want_a) || strcmp(tb.out, want_b)) printf("  a:[%s]  b:[%s]\n", ta.out, tb.out);
    CHECK_EQ(ta.err_len, 0);
    CHECK_EQ(file_size(ra, "d/a.txt"), 5);
    CHECK_EQ(file_size(rb, "d/a.txt"), 5);
    CHECK_EQ(file_size(ra, "big"), -1);
    gogo_free(a);
    gogo_free(b);
    tctx_done(&ta);
    tctx_done(&tb);
    rm_tree(ra);
    rm_tree(rb);
}

/* No fs_root: there is no storage, and every gogo/fs call is NotMounted
 * (as on a board without the medium), never a bad-code crash. */
TEST(embed_fs_none_is_not_mounted) {
    TCtx t; tctx_init(&t);
    gogo_vm *vm = new_loaded(&t, "fsuse", NULL);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_DONE);
    static const char want[] = "write 16\nread  16\nstat 16\nmkdir 16\nreaddir 16\nbig 0 16\n"
                               "usage 0 0 16\nrename 16\nremove 16\n";
    CHECK(strcmp(t.out, want) == 0);
    if (strcmp(t.out, want)) printf("  out:\n%s  err:\n%s", t.out, t.err);
    CHECK_EQ(t.err_len, 0);
    gogo_free(vm);
    tctx_done(&t);
}

/* Through the VM: /flash/d is a symlink to a directory outside the
 * root. Mkdir sees it exists, Rename into it is BadPath (12), and nothing
 * outside changes. WriteFile of /flash/a.txt, a symlink to an outside
 * file, replaces the link (rename over it), never the target. */
TEST(embed_fs_root_symlink_refused) {
    char base[256], root[300], secret[300], link[400];
    temp_dir(base, sizeof base);
    snprintf(root, sizeof root, "%s/root", base);
    snprintf(secret, sizeof secret, "%s/secret", base);
    CHECK_EQ(mkdir(root, 0777), 0);
    FILE *f = fopen(secret, "w");
    CHECK(f != NULL);
    if (f) { fputs("secret", f); fclose(f); }
    snprintf(link, sizeof link, "%s/a.txt", root);
    CHECK_EQ(symlink(secret, link), 0);
    snprintf(link, sizeof link, "%s/d", root);
    CHECK_EQ(symlink(base, link), 0);
    TCtx t; tctx_init(&t);
    gogo_config c = GOGO_CONFIG_INIT;
    c.fs_root = root;                   /* fs_quota 0: none */
    gogo_vm *vm = new_loaded(&t, "fsuse", &c);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK(strncmp(t.out, "write 0\nread hello 0\nstat 0\nmkdir 2\n", 36) == 0);
    CHECK(strstr(t.out, "rename 12\n") != NULL);
    CHECK_EQ(file_size(base, "secret"), 6);
    CHECK_EQ(file_size(base, "a.txt"), -1);
    CHECK_EQ(file_size(root, "a.txt"), 5);   /* a file now, in the root */
    gogo_free(vm);
    tctx_done(&t);
    rm_tree(base);
}

/* An fs_root that is not a directory makes gogo_new fail, leaking nothing. */
TEST(embed_fs_root_bad) {
    char base[256], file[300], missing[300];
    temp_dir(base, sizeof base);
    snprintf(file, sizeof file, "%s/file", base);
    snprintf(missing, sizeof missing, "%s/missing", base);
    FILE *f = fopen(file, "w");
    if (f) fclose(f);
    TCtx t; tctx_init(&t);
    gogo_config c = GOGO_CONFIG_INIT;
    gogo_vm *vm = NULL;
    c.fs_root = file;
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.fs_root = missing;
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.fs_root = base;
    c.fs_quota = -1;                    /* negative: invalid (0 is none) */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.fs_root = NULL;
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_EINVAL);
    c.fs_root = base;
    c.fs_quota = 0;
    t.fail_after = 1;                   /* the gogo_vm, not its FsDir */
    CHECK_EQ(gogo_new(&thost, &t, &c, &vm), GOGO_ENOMEM);
    CHECK(vm == NULL);
    t.fail_after = -1;
    tctx_done(&t);
    rm_tree(base);
}

/* fs_quota 0 is no quota: the program fills past any small limit, and
 * Usage reports the host file system. */
TEST(embed_fs_quota_zero_is_unlimited) {
    char root[256];
    temp_dir(root, sizeof root);
    TCtx t; tctx_init(&t);
    gogo_config c = GOGO_CONFIG_INIT;
    c.fs_root = root;
    gogo_vm *vm = new_loaded(&t, "fsuse", &c);
    CHECK_EQ(gogo_start(vm), GOGO_OK);
    CHECK_EQ(settle(vm), GOGO_DONE);
    CHECK(strncmp(t.out, "write 0\nread hello 0\nstat 0\nmkdir 0\nreaddir 0\nbig 100000 0\nusage ", 65) == 0);
    if (strncmp(t.out, "write 0\nread hello 0\nstat 0\nmkdir 0\nreaddir 0\nbig 100000 0\nusage ", 65))
        printf("  out:[%s]\n", t.out);
    CHECK(strstr(t.out, "rename 0\nremove 0\n") != NULL);
    gogo_free(vm);
    tctx_done(&t);
    rm_tree(root);
}
