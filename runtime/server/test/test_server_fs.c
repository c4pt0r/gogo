/* gogo/fs on the server runtime (fs.h, vfs.h "Non-blocking execution"):
 * domains running runtime/server/test/progs/fs ($GOGO_FS_IMAGE) with
 * /flash on a host directory behind the gate backend (async_fixture.h),
 * which the test holds to play a stuck disk. */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "worker.h"
#include "test.h"
#include "async_fixture.h"
#include "fs_dir.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

/* test.h's checks, fatal here. */
void test_fail(const char *file, int line, const char *expr) {
    fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
    abort();
}
void test_fail_eq(const char *file, int line, const char *ea, const char *eb, long long a, long long b) {
    fprintf(stderr, "FAIL %s:%d: %s == %s (%lld vs %lld)\n", file, line, ea, eb, a, b);
    abort();
}

static uint64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static void sleep_ms(unsigned ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&ts, NULL); }

typedef struct Out { pthread_mutex_t mu; char text[4][16384]; size_t n[4]; } Out;
static Out out = { PTHREAD_MUTEX_INITIALIZER, {{0}}, {0} };
static void capture(void *ctx, uint32_t id, uint64_t boot, int stream, const char *data, size_t n) {
    (void)ctx; (void)boot;
    if (id >= 4) return;
    pthread_mutex_lock(&out.mu);
    if (stream == 2) fwrite(data, 1, n, stderr);
    else if (n < sizeof out.text[id] - out.n[id]) {
        memcpy(out.text[id] + out.n[id], data, n);
        out.n[id] += n;
        out.text[id][out.n[id]] = 0;
    }
    pthread_mutex_unlock(&out.mu);
}
static void out_reset(void) { pthread_mutex_lock(&out.mu); memset(out.n, 0, sizeof out.n); for (int i = 0; i < 4; i++) out.text[i][0] = 0; pthread_mutex_unlock(&out.mu); }
/* The line of domain id that starts with prefix (copied to line), waiting up to ms. */
static bool line(unsigned id, const char *prefix, char *buf, size_t cap, unsigned ms) {
    uint64_t until = now_ms() + ms;
    for (;;) {
        pthread_mutex_lock(&out.mu);
        const char *p = out.text[id];
        bool found = false;
        while (*p) {
            const char *e = strchr(p, '\n');
            if (!e) break;
            if (!strncmp(p, prefix, strlen(prefix))) {
                size_t k = (size_t)(e - p) < cap - 1 ? (size_t)(e - p) : cap - 1;
                memcpy(buf, p, k); buf[k] = 0; found = true; break;
            }
            p = e + 1;
        }
        pthread_mutex_unlock(&out.mu);
        if (found) return true;
        if (now_ms() >= until) return false;
        sleep_ms(2);
    }
}

typedef struct Prog { void *data; size_t bytes; } Prog;
static Prog image;
static void image_read(void) {
    const char *path = getenv("GOGO_FS_IMAGE");
    CHECK(path != NULL);
    FILE *f = fopen(path, "rb"); CHECK(f != NULL);
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    image.data = malloc((size_t)n); image.bytes = (size_t)n;
    CHECK(fread(image.data, 1, image.bytes, f) == image.bytes);
    fclose(f);
}

static void *h_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void h_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static const gogo_host host = { .size = sizeof(gogo_host), .alloc = h_alloc, .free = h_free };

/* A gated host directory. */
typedef struct Medium { char root[64]; FsDir *dir; Gate *gate; } Medium;
static void medium_new(Medium *m) {
    snprintf(m->root, sizeof m->root, "/tmp/gogo-sfs-XXXXXX");
    CHECK(mkdtemp(m->root) != NULL);
    int err;
    m->dir = fs_dir_open(&host, NULL, m->root, -1, &err);
    CHECK(m->dir != NULL);
    m->gate = gate_new(fs_dir_vfs(m->dir), m->dir, fs_dir_at());
}
static void medium_free(Medium *m) {
    char cmd[128];
    gate_free(m->gate); fs_dir_close(m->dir);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", m->root);
    CHECK_EQ(system(cmd), 0);
}
static ServerFsMount mount_of(Medium *m, uint32_t domain) {
    ServerFsMount x; memset(&x, 0, sizeof x);
    x.domain = domain; strcpy(x.prefix, "/flash"); x.quota = -1;
    x.backend = gate_backend(m->gate); x.backend_ctx = m->gate; x.backend_at = gate_at(m->gate);
    return x;
}

static int fake_resolve(void *ctx, const char *name, uint32_t *ipv4, size_t cap, size_t *count) {
    (void)ctx; (void)name;
    if (!cap) return GOGO_E_NOTFOUND;
    ipv4[0] = 0x7f000001u; *count = 1;
    return 0;
}
static const ServerResolveHook resolver = { fake_resolve, NULL };

static uint32_t pool_threads, pool_share;   /* 0: the defaults (4, threads - 1) */
static ServerRuntime *runtime(ServerDomainConfig *d, ServerSetting *modes[], uint32_t n, ServerFsMount *m,
                              uint32_t nm, uint32_t timeout_ms) {
    for (uint32_t i = 0; i < n; i++) {
        server_domain_defaults(&d[i]);
        d[i].id = i; d[i].image = image.data; d[i].image_bytes = image.bytes;
        d[i].settings = modes[i]; d[i].setting_count = 1;
    }
    ServerRuntimeConfig c; server_runtime_defaults(&c);
    c.reactor.max_connections = 4; c.write = capture; c.ctx = NULL;
    c.fs_mounts = m; c.fs_mount_count = nm; c.fs_timeout_ms = timeout_ms;
    c.resolve = &resolver;
    if (pool_threads) c.blocking.threads = pool_threads;
    c.blocking.client_threads = pool_share;
    ServerRuntime *r;
    CHECK_EQ(server_runtime_new(&c, d, n, &r), SERVER_OK);
    CHECK_EQ(server_runtime_start(r), SERVER_OK);
    return r;
}
static ServerDomainStats dstats(ServerRuntime *r, uint32_t i) { ServerDomainStats s; server_domain_stats(r, i, &s); return s; }

/* A writer stuck on the medium for 2 s: the domain's 10 ms ticker keeps
 * firing (at least 100 times; a stall would give almost none, and a slow
 * sanitizer CI runner has given 148) and its Call latency stays where it
 * was. */
static void nonblocking(void) {
    out_reset();
    Medium m; medium_new(&m);
    ServerSetting s0[] = {{"test.mode", "nonblock"}}, *modes[] = { s0 };
    ServerFsMount mt = mount_of(&m, 0);
    gate_hold(m.gate, true);
    ServerDomainConfig d[1];
    ServerRuntime *r = runtime(d, modes, 1, &mt, 1, 0);
    char buf[256];
    CHECK(line(0, "writing", buf, sizeof buf, 5000));
    CHECK(gate_wait_entered(m.gate, 1, 5000));
    uint64_t held = now_ms();
    CHECK(line(0, "ticks", buf, sizeof buf, 10000));
    uint64_t held_ms = now_ms() - held;
    gate_hold(m.gate, false);
    char base[64];
    CHECK(line(0, "baseline_call_us", base, sizeof base, 1000));
    long ticks = 0, worst = 0, baseline = atol(base + 17);
    CHECK(sscanf(buf, "ticks %ld call_max_us %ld", &ticks, &worst) == 2);
    printf("server fs nonblocking: held %llu ms, ticks %ld, call max %ld us (baseline %ld us)\n",
           (unsigned long long)held_ms, ticks, worst, baseline);
    CHECK(held_ms >= 1900);
    CHECK(ticks >= 100);
    CHECK(worst <= baseline + 20000);   /* scheduling noise only: no 2 s stall */
    CHECK(line(0, "write 0", buf, sizeof buf, 5000));
    CHECK(line(0, "nonblock done", buf, sizeof buf, 5000));
    server_runtime_free(r);
    CHECK_EQ(gate_open_files(m.gate), 0);
    medium_free(&m);
}

/* A domain stopped while its WriteFile is stuck: the stop does not wait for
 * the medium; the late result is dropped (the new boot never sees it); the
 * new boot works; no descriptor is left. */
static void restart(void) {
    out_reset();
    Medium m; medium_new(&m);
    ServerSetting s0[] = {{"test.mode", "writer"}}, *modes[] = { s0 };
    ServerFsMount mt = mount_of(&m, 0);
    ServerDomainConfig d[1];
    ServerRuntime *r = runtime(d, modes, 1, &mt, 1, 0);
    char buf[256];
    CHECK(line(0, "boot 1 running", buf, sizeof buf, 5000));
    int e0 = gate_entered(m.gate);
    gate_hold(m.gate, true);
    CHECK(gate_wait_entered(m.gate, e0 + 1, 5000));
    uint64_t t0 = now_ms();
    CHECK_EQ(server_domain_stop(r, 0, 1), SERVER_OK);
    while (!server_domain_terminal(dstats(r, 0).state)) { CHECK(now_ms() - t0 < 2000); sleep_ms(1); }
    printf("server fs restart: stopped in %llu ms with a request on the held medium\n", (unsigned long long)(now_ms() - t0));
    gate_hold(m.gate, false);
    for (uint64_t until = now_ms() + 5000; gate_open_files(m.gate) && now_ms() < until;) sleep_ms(1);
    CHECK_EQ(gate_open_files(m.gate), 0);
    ServerBlockingStats ps; server_runtime_blocking_stats(r, &ps);
    CHECK(ps.late_dropped + ps.closed_dropped >= 1);
    CHECK_EQ(server_runtime_restart(r, 0), SERVER_OK);
    CHECK(line(0, "boot 2 running", buf, sizeof buf, 5000));
    VfsAsyncStats fsst; CHECK(server_domain_fs_stats(r, 0, &fsst));
    CHECK(fsst.ops > 0);
    server_runtime_free(r);
    CHECK_EQ(gate_open_files(m.gate), 0);
    medium_free(&m);
}

/* fs-timeout-ms: domain 0's medium is stuck (its five writers time out,
 * holding at most its thread share, 3 of 6 threads); domain 2 sticks one
 * more thread; domain 1's file calls and host lookup on the same pool go
 * on; domain 2's timed-out File is Closed afterwards. */
static void timeout_isolation(void) {
    out_reset();
    pool_threads = 6; pool_share = 3;
    Medium a, b, c; medium_new(&a); medium_new(&b); medium_new(&c);
    ServerSetting s0[] = {{"test.mode", "stuck"}}, s1[] = {{"test.mode", "lively"}}, s2[] = {{"test.mode", "timeout"}};
    ServerSetting *modes[] = { s0, s1, s2 };
    ServerFsMount mt[3] = { mount_of(&a, 0), mount_of(&b, 1), mount_of(&c, 2) };
    gate_hold(a.gate, true);
    ServerDomainConfig d[3];
    char buf[256];
    /* domain 2 opens its file first, then its medium sticks */
    ServerRuntime *r = runtime(d, modes, 3, mt, 3, 300);
    CHECK(line(2, "ready", buf, sizeof buf, 5000));
    gate_hold(c.gate, true);
    CHECK(line(0, "ready", buf, sizeof buf, 5000));
    if (!line(1, "lively done", buf, sizeof buf, 10000)) {
        pthread_mutex_lock(&out.mu);
        fprintf(stderr, "domain 1 printed:\n%s\n", out.text[1]);
        pthread_mutex_unlock(&out.mu);
        CHECK(false);
    }
    int code = -2, ms = -1;
    CHECK(sscanf(buf, "lively done %d %d", &code, &ms) == 2);
    printf("server fs isolation: lively domain done in %d ms (resolve %d) beside a stuck one\n", ms, code);
    CHECK_EQ(code, 0);
    CHECK(ms < 2000);
    for (int k = 0; k < 5; k++) {
        char want[32]; snprintf(want, sizeof want, "stuck %d", k);
        CHECK(line(0, want, buf, sizeof buf, 5000));
        CHECK(strstr(buf, " 9") != NULL);   /* errors.Timeout */
    }
    CHECK(line(2, "write", buf, sizeof buf, 5000));
    CHECK(!strcmp(buf, "write 9"));
    CHECK(line(2, "again", buf, sizeof buf, 5000));
    CHECK(!strcmp(buf, "again 7"));   /* Closed */
    gate_hold(c.gate, false);
    CHECK(line(2, "stat", buf, sizeof buf, 5000));
    CHECK(!strcmp(buf, "stat 0"));
    VfsAsyncStats fsst; CHECK(server_domain_fs_stats(r, 0, &fsst));
    CHECK(fsst.timeouts >= 5);
    CHECK(gate_max_concurrent(a.gate) <= 3);   /* the domain's thread share */
    gate_hold(a.gate, false);
    server_runtime_free(r);
    for (uint64_t until = now_ms() + 5000; (gate_open_files(a.gate) || gate_open_files(c.gate)) && now_ms() < until;) sleep_ms(1);
    CHECK_EQ(gate_open_files(a.gate), 0);
    CHECK_EQ(gate_open_files(c.gate), 0);
    medium_free(&a); medium_free(&b); medium_free(&c);
    pool_threads = pool_share = 0;
}

/* Configuration refusals: an unknown domain, a mount twice, a nested root,
 * a group-writable root. */
static void refusals(void) {
    ServerDomainConfig d[1]; server_domain_defaults(d);
    d[0].id = 7; d[0].image = image.data; d[0].image_bytes = image.bytes;
    ServerRuntimeConfig c; server_runtime_defaults(&c);
    c.reactor.max_connections = 4;
    char root[64]; snprintf(root, sizeof root, "/tmp/gogo-sfsr-XXXXXX"); CHECK(mkdtemp(root) != NULL);
    char inner[96]; snprintf(inner, sizeof inner, "%s/in", root); CHECK_EQ(mkdir(inner, 0755), 0);
    ServerFsMount m[2]; memset(m, 0, sizeof m);
    m[0].domain = 7; strcpy(m[0].prefix, "/flash"); m[0].dir = root; m[0].quota = -1;
    m[1] = m[0]; strcpy(m[1].prefix, "/sd"); m[1].dir = inner;
    ServerRuntime *r = NULL;
    c.fs_mounts = m; c.fs_mount_count = 2;
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_INVALID);       /* nested */
    const char *why; uint32_t bad;
    CHECK(server_fs_root_check(m, 2, &why, &bad) != 0 && bad == 1 && strstr(why, "nested"));
    m[1].dir = root;
    CHECK(server_fs_root_check(m, 2, &why, &bad) != 0 && strstr(why, "same"));
    c.fs_mount_count = 1; m[0].domain = 8;
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_INVALID);       /* no domain 8 */
    m[0].domain = 7;
    CHECK_EQ(chmod(root, 0775), 0);
    CHECK(server_fs_root_check(m, 1, &why, &bad) != 0 && strstr(why, "group"));
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_INVALID);
    CHECK_EQ(chmod(root, 0755), 0);
    /* One 64 KiB piece and its header must fit the pool's byte bound, or
     * every large call would wait for room forever (review finding 3). */
    c.blocking.max_bytes = 60u * 1024u;
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_INVALID);
    c.blocking.max_bytes = server_fs_request_cost();
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_OK);
    server_runtime_free(r);
    server_blocking_defaults(&c.blocking);
    c.fs_open = SERVER_FS_OPEN_MAX + 1;
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_INVALID);
    c.fs_open = 0;
    CHECK_EQ(server_runtime_new(&c, d, 1, &r), SERVER_OK);
    server_runtime_free(r);
    ServerFsMount p;
    CHECK(server_fs_mount_parse("3:/flash=/x/y,quota=4m,ro", &p, &why));
    CHECK(p.domain == 3 && !strcmp(p.prefix, "/flash") && p.quota == 4 * 1024 * 1024 && p.ro && !strncmp(p.dir, "/x/y,", 5));
    CHECK(!server_fs_mount_parse("3:/data=/x", &p, &why));
    CHECK(!server_fs_mount_parse("3:/sd=/x,fast", &p, &why));
    CHECK(!server_fs_mount_parse("/flash=/x", &p, &why));
    char cmd[128]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); CHECK_EQ(system(cmd), 0);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    image_read();
    refusals();
    nonblocking();
    restart();
    timeout_isolation();
    free(image.data);
    puts("server fs: 4 passed, 0 failed");
    return 0;
}
