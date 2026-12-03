#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "worker.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <dirent.h>
#include <sched.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
typedef struct Capture {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char text[4][4096];
    size_t length[4];
    bool block, entered, release;
    int expected_cpu;
} Capture;
static uint64_t now_ms(void) {
    struct timespec ts; CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static void sleep_ms(unsigned ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&ts, NULL); }
static void capture(void *ctx, uint32_t id, uint64_t boot, int stream, const char *data, size_t n) {
    (void)boot;
    Capture *c = ctx;
    CHECK(id < 4);
#ifdef __linux__
    if (c->expected_cpu >= 0) {
        cpu_set_t mask;
        CHECK(pthread_getaffinity_np(pthread_self(), sizeof mask, &mask) == 0);
        CHECK(CPU_COUNT(&mask) == 1 && CPU_ISSET(c->expected_cpu, &mask));
    }
#endif
    pthread_mutex_lock(&c->mu);
    if (c->block && id == 0) {
        c->entered = true; pthread_cond_broadcast(&c->cv);
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 5;
        while (!c->release) CHECK(pthread_cond_timedwait(&c->cv, &c->mu, &until) == 0);
    }
    if (stream == 1) {
        CHECK(n < sizeof c->text[id] - c->length[id]);
        memcpy(c->text[id] + c->length[id], data, n);
        c->length[id] += n;
        c->text[id][c->length[id]] = 0;
    }
    pthread_mutex_unlock(&c->mu);
}
static void capture_init(Capture *c) {
    memset(c, 0, sizeof *c); c->expected_cpu = -1;
    CHECK(pthread_mutex_init(&c->mu, NULL) == 0); CHECK(pthread_cond_init(&c->cv, NULL) == 0);
}
static void capture_end(Capture *c) { pthread_cond_destroy(&c->cv); pthread_mutex_destroy(&c->mu); }
static bool contains(Capture *c, unsigned id, const char *text) {
    pthread_mutex_lock(&c->mu); bool found = strstr(c->text[id], text) != NULL; pthread_mutex_unlock(&c->mu); return found;
}
typedef struct Image { void *data; size_t bytes; } Image;
static Image image_read(void) {
    const char *path = getenv("GOGO_WORKER_IMAGE"); CHECK(path);
    FILE *f = fopen(path, "rb"); CHECK(f);
    CHECK(fseek(f, 0, SEEK_END) == 0); long n = ftell(f); CHECK(n > 0); rewind(f);
    Image image = { malloc((size_t)n), (size_t)n }; CHECK(image.data);
    CHECK(fread(image.data, 1, image.bytes, f) == image.bytes); fclose(f); return image;
}
static ServerDomainStats stats(ServerRuntime *r, uint32_t i) {
    ServerDomainStats s; CHECK(server_domain_stats(r, i, &s) == SERVER_OK); return s;
}
static void wait_terminal(ServerRuntime *r, unsigned i, ServerDomainState want) {
    uint64_t until = now_ms() + 4000;
    while (!server_domain_terminal(stats(r, i).state)) { CHECK(now_ms() < until); sleep_ms(1); }
    CHECK(stats(r, i).state == want);
}
static void wait_probe(ServerRuntime *r, unsigned i, uint64_t boot) {
    uint64_t serial, until = now_ms() + 4000;
    CHECK(server_domain_probe(r, i, boot, &serial) == SERVER_OK);
    while (stats(r, i).probe_ack < serial) { CHECK(now_ms() < until); sleep_ms(1); }
}
static void io_probe(ServerRuntime *r) {
    uint64_t serial, until = now_ms() + 4000;
    CHECK(server_runtime_io_probe(r, &serial) == SERVER_OK);
    for (;;) {
        ServerReactorStats s; server_runtime_io_stats(r, &s);
        if (s.probe_ack >= serial) return;
        CHECK(now_ms() < until); sleep_ms(1);
    }
}
static void config(ServerDomainConfig *d, Image image, unsigned id, ServerSetting *settings, size_t n) {
    server_domain_defaults(d); d->id = id; d->image = image.data; d->image_bytes = image.bytes;
    d->settings = settings; d->setting_count = n;
}
static ServerRuntime *create(Capture *capture_ctx, ServerDomainConfig *d, unsigned n) {
    ServerRuntimeConfig c; server_runtime_defaults(&c);
    c.reactor.max_connections = 16; c.write = capture; c.ctx = capture_ctx;
    ServerRuntime *r; CHECK(server_runtime_new(&c, d, n, &r) == SERVER_OK); return r;
}

static void fixed_domains(Image image) {
    Capture c; capture_init(&c);
    ServerSetting a[] = {{"test.mode", "busy"}, {"test.tag", "alpha"}};
    ServerSetting b[] = {{"test.mode", "timer"}, {"test.tag", "beta"}};
    ServerSetting e[] = {{"test.mode", "idle"}, {"test.tag", "gamma"}};
    ServerDomainConfig d[3]; config(d, image, 0, a, 2); config(d+1, image, 1, b, 2); config(d+2, image, 2, e, 2);
    ServerRuntime *r = create(&c, d, 3); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 1, SERVER_DOMAIN_DONE);
    wait_probe(r, 0, 1); wait_probe(r, 2, 1); io_probe(r);
    CHECK(contains(&c, 0, "ready 0 1 alpha")); CHECK(contains(&c, 1, "timer 1")); CHECK(contains(&c, 2, "ready 2 1 gamma"));
    uint64_t before = stats(r, 0).step_calls;
    sleep_ms(20); CHECK(stats(r, 0).step_calls > before);
    CHECK(server_domain_stop(r, 0, 1) == SERVER_OK); wait_terminal(r, 0, SERVER_DOMAIN_STOPPED);
    CHECK(server_runtime_restart(r, 0) == SERVER_OK);
    CHECK(stats(r, 0).boot == 2);
    CHECK(server_domain_stop(r, 0, 1) == SERVER_STALE);
    uint64_t serial; CHECK(server_domain_probe(r, 0, 1, &serial) == SERVER_STALE);
    wait_probe(r, 0, 2); wait_probe(r, 2, 1);
    uint64_t until = now_ms() + 4000;
    while (!contains(&c, 0, "ready 0 2 alpha")) { CHECK(now_ms() < until); sleep_ms(1); }
    server_runtime_stop(r); server_runtime_join(r);
    CHECK(contains(&c, 0, "ready 0 2 alpha")); CHECK(stats(r, 2).state == SERVER_DOMAIN_STOPPED);
    CHECK(server_runtime_restart(r, 0) == SERVER_CLOSED);
    server_runtime_free(r); capture_end(&c);
}
static void failures_are_local(Image image) {
    Capture c; capture_init(&c);
    ServerSetting idle[] = {{"test.mode", "idle"}}, crash[] = {{"test.mode", "crash"}};
    ServerDomainConfig d[4];
    for (unsigned i = 0; i < 4; i++) config(d+i, image, i, idle, 1);
    uint32_t bad[4] = {0}; d[0].image = bad; d[0].image_bytes = sizeof bad;
    d[1].cpu = 0x7fffffff;
    d[2].settings = crash;
    ServerRuntime *r = create(&c, d, 4); CHECK(server_runtime_start(r) == SERVER_OK);
    for (unsigned i = 0; i < 3; i++) { wait_terminal(r, i, SERVER_DOMAIN_FAILED); CHECK(stats(r, i).error < 0); }
    CHECK(stats(r, 1).placement_errno != 0);
    wait_probe(r, 3, 1); io_probe(r);
    server_runtime_free(r); capture_end(&c);
}
static void main_incarnation(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "reuse"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1); d.step_budget = 1;
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); CHECK(contains(&c, 0, "reuse finished"));
    server_runtime_free(r); capture_end(&c);
}
/* A v1 domain ends as gogovm does: when no actor can run again. An actor
 * that holds a registered name and waits keeps nothing alive, since the
 * server never posts to a domain (libgogo's rule while posts are open). */
static void named_done(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "named"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1);
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); CHECK(stats(r, 0).error == 0);
    server_runtime_free(r); capture_end(&c);
}
/* server.clock_us reads as plain decimal and never fails or goes back:
 * the length query and the value read that sys.Config makes agree. */
static void clock_us(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "clock"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1);
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); CHECK(contains(&c, 0, "clock ok"));
    server_runtime_free(r); capture_end(&c);
}
static void quota(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "busy"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1); d.cpu_percent = 20;
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_probe(r, 0, 1);
    sleep_ms(600);
    ServerDomainStats s = stats(r, 0);
    CHECK(s.step_calls > 0 && s.cpu_ns > 10000000u && s.cpu_ns < 400000000u);
    wait_probe(r, 0, 1); /* throttled workers still process control */
    server_runtime_free(r); capture_end(&c);
}
static void stalled_owner(Image image) {
    Capture c; capture_init(&c); c.block = true;
    ServerSetting settings[] = {{"test.mode", "idle"}};
    ServerDomainConfig d[2]; config(d, image, 0, settings, 1); config(d+1, image, 1, settings, 1);
    ServerRuntime *r = create(&c, d, 2); CHECK(server_runtime_start(r) == SERVER_OK);
    pthread_mutex_lock(&c.mu);
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 4;
    while (!c.entered) CHECK(pthread_cond_timedwait(&c.cv, &c.mu, &until) == 0);
    pthread_mutex_unlock(&c.mu);
    uint64_t serial; CHECK(server_domain_probe(r, 0, 1, &serial) == SERVER_OK);
    wait_probe(r, 1, 1); io_probe(r);
    CHECK(stats(r, 0).probe_ack < serial); /* reactor is alive, this owner is not progressing */
    CHECK(server_domain_stop(r, 0, 1) == SERVER_OK);
    pthread_mutex_lock(&c.mu); c.release = true; pthread_cond_broadcast(&c.cv); pthread_mutex_unlock(&c.mu);
    wait_terminal(r, 0, SERVER_DOMAIN_STOPPED); wait_probe(r, 1, 1);
    server_runtime_free(r); capture_end(&c);
}
static void startup_stop(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "busy"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1);
    for (unsigned i = 0; i < 32; i++) {
        ServerRuntime *r = create(&c, &d, 1);
        if (i) CHECK(server_runtime_start(r) == SERVER_OK);
        server_runtime_free(r);
    }
    capture_end(&c);
}
static void affinity(Image image) {
#ifdef __linux__
    cpu_set_t mask; CHECK(sched_getaffinity(0, sizeof mask, &mask) == 0);
    Capture c; capture_init(&c);
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) if (CPU_ISSET(cpu, &mask)) { c.expected_cpu = cpu; break; }
    CHECK(c.expected_cpu >= 0);
    ServerDomainConfig d; config(&d, image, 0, NULL, 0); d.cpu = c.expected_cpu;
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); CHECK(contains(&c, 0, "ready 0 1"));
    server_runtime_free(r); capture_end(&c);
#else
    (void)image; puts("worker affinity: skipped (Linux-only binding)");
#endif
}

/* --io-cpu: the list syntax, and the I/O thread (here the star's
 * gogo-reactor) pinned to the list; a CPU the process may not use, or any
 * list where threads cannot be pinned, refuses the runtime. */
#ifdef __linux__
static bool io_thread_cpus(char *out, size_t n) {
    DIR *dir = opendir("/proc/self/task"); CHECK(dir);
    for (struct dirent *t; (t = readdir(dir));) {
        if (t->d_name[0] == '.') continue;
        char path[300], comm[32] = ""; snprintf(path, sizeof path, "/proc/self/task/%s/comm", t->d_name);
        FILE *f = fopen(path, "r"); if (!f) continue;
        bool io = fgets(comm, sizeof comm, f) && !strncmp(comm, "gogo-reactor", 12); fclose(f);
        if (!io) continue;
        snprintf(path, sizeof path, "/proc/self/task/%s/status", t->d_name); f = fopen(path, "r"); CHECK(f);
        char line[256]; bool found = false;
        while (fgets(line, sizeof line, f)) if (!strncmp(line, "Cpus_allowed_list:", 18)) {
            char *v = line+18; while (*v == ' ' || *v == '\t') v++;
            size_t len = strcspn(v, "\n"); if (len >= n) len = n-1;
            memcpy(out, v, len); out[len] = 0; found = true;
        }
        fclose(f); closedir(dir); return found;
    }
    closedir(dir); return false;
}
#endif
static void io_affinity(Image image) {
    ServerCpuList l;
    CHECK(server_cpu_list_parse("2-5,18", &l) && l.bits[0] == 0x4003cu && !l.bits[1]);
    CHECK(server_cpu_list_parse("1023", &l) && l.bits[15] == UINT64_C(1) << 63);
    const char *bad[] = {"", "-1", "2-", "5-2", "1024", "1,", ",1", "a", "1 2", "+1", "2--3",
        " 1", "1, 2", "1,-2", "1,+2", "1- 2", "1-+2", "\t1", "1 "};
    for (unsigned i = 0; i < sizeof bad/sizeof *bad; i++) CHECK(!server_cpu_list_parse(bad[i], &l));
    ServerDomainConfig d; config(&d, image, 0, NULL, 0);
    ServerRuntimeConfig c; server_runtime_defaults(&c); c.reactor.max_connections = 16; c.write = capture;
    Capture cap; capture_init(&cap); c.ctx = &cap;
    ServerRuntime *r = NULL;
#ifdef __linux__
    cpu_set_t mask; CHECK(sched_getaffinity(0, sizeof mask, &mask) == 0);
    int cpu = -1; for (int i = CPU_SETSIZE-1; i >= 0 && cpu < 0; i--) if (CPU_ISSET(i, &mask)) cpu = i;
    char text[16]; snprintf(text, sizeof text, "%d", cpu);
    CHECK(server_cpu_list_parse(text, &c.io_cpus) && !server_cpu_list_check(&c.io_cpus));
    CHECK(server_runtime_new(&c, &d, 1, &r) == SERVER_OK && server_runtime_start(r) == SERVER_OK);
    char got[64]; CHECK(io_thread_cpus(got, sizeof got) && !strcmp(got, text));
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); server_runtime_free(r); capture_end(&cap);
    int outside = -1; for (int i = 0; i < 1024 && outside < 0; i++) if (i >= CPU_SETSIZE || !CPU_ISSET(i, &mask)) outside = i;
    snprintf(text, sizeof text, "%d", outside);
    CHECK(server_cpu_list_parse(text, &c.io_cpus) && server_cpu_list_check(&c.io_cpus) == EINVAL);
#else
    CHECK(server_cpu_list_parse("0", &c.io_cpus) && server_cpu_list_check(&c.io_cpus) == ENOTSUP);
#endif
    capture_init(&cap); c.ctx = &cap;
    CHECK(server_runtime_new(&c, &d, 1, &r) == SERVER_INVALID);
    capture_end(&cap);
}

/* Resolver hook for the "resolve" port: slow.test's k-th call blocks on
 * the pool thread until the test releases k, then answers 10.0.0.k and
 * 10.0.0.100. The struct is static: it outlives every pool thread. */
typedef struct Resolver { pthread_mutex_t mu; pthread_cond_t cv; int calls, released; } Resolver;
static Resolver resolver = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };
static int resolve_hook(void *ctx, const char *name, uint32_t *ip, size_t cap, size_t *count) {
    (void)ctx; CHECK(cap == 8);
    if (!strcmp(name, "fast.test")) { ip[0] = 0x0a000009u; *count = 1; return 0; }
    if (strcmp(name, "slow.test")) return GOGO_E_NOTFOUND;
    pthread_mutex_lock(&resolver.mu);
    int k = ++resolver.calls; pthread_cond_broadcast(&resolver.cv);
    while (resolver.released < k) pthread_cond_wait(&resolver.cv, &resolver.mu);
    pthread_mutex_unlock(&resolver.mu);
    ip[0] = 0x0a000000u | (uint32_t)k; ip[1] = 0x0a000064u; *count = 2;
    return 0;
}
static const ServerResolveHook hook = { resolve_hook, NULL };
static void resolver_reset(void) {
    pthread_mutex_lock(&resolver.mu); resolver.calls = resolver.released = 0; pthread_mutex_unlock(&resolver.mu);
}
static void resolver_release(int k) {
    pthread_mutex_lock(&resolver.mu); resolver.released = k; pthread_cond_broadcast(&resolver.cv); pthread_mutex_unlock(&resolver.mu);
}
static int resolver_calls(void) {
    pthread_mutex_lock(&resolver.mu); int n = resolver.calls; pthread_mutex_unlock(&resolver.mu); return n;
}
static void wait_calls(int n) { uint64_t until = now_ms() + 4000; while (resolver_calls() < n) { CHECK(now_ms() < until); sleep_ms(1); } }
static void wait_text(Capture *c, unsigned id, const char *text) {
    uint64_t until = now_ms() + 4000;
    while (!contains(c, id, text)) { CHECK(now_ms() < until); sleep_ms(1); }
}
static ServerBlockingStats pool_stats(ServerRuntime *r) { ServerBlockingStats s; server_runtime_blocking_stats(r, &s); return s; }
static ServerRuntime *create_resolving(Capture *capture_ctx, ServerDomainConfig *d, unsigned n, const ServerResolveHook *h) {
    ServerRuntimeConfig c; server_runtime_defaults(&c);
    c.reactor.max_connections = 16; c.write = capture; c.ctx = capture_ctx; c.resolve = h;
    /* Two lookups of one domain may run (boot 1 abandoned + boot 2). */
    c.blocking.threads = 3; c.blocking.client_threads = 2; c.blocking_grace_ms = 2000;
    ServerRuntime *r; CHECK(server_runtime_new(&c, d, n, &r) == SERVER_OK); return r;
}

/* A lookup blocked inside the host resolver stalls neither another
 * domain's timers nor its own domain's other Actors or control. */
static void blocked_lookup(Image image) {
    resolver_reset();
    Capture c; capture_init(&c);
    ServerSetting slow[] = {{"test.mode", "resolve"}, {"test.name", "slow.test"}, {"test.timeout", "5000"}};
    ServerSetting tick[] = {{"test.mode", "ticker"}};
    ServerSetting missing[] = {{"test.mode", "resolve"}, {"test.name", "missing.test"}, {"test.timeout", "5000"}};
    ServerDomainConfig d[3]; config(d, image, 0, slow, 3); config(d+1, image, 1, tick, 1); config(d+2, image, 2, missing, 3);
    ServerRuntime *r = create_resolving(&c, d, 3, &hook); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_calls(1);
    wait_text(&c, 1, "ticker done"); wait_text(&c, 0, "self done");
    wait_probe(r, 0, 1); io_probe(r);
    CHECK(resolver_calls() == 1 && !contains(&c, 0, "resolve ok"));
    ServerBlockingStats s = pool_stats(r); CHECK(s.running == 1 && s.busy_threads == 1);
    wait_terminal(r, 1, SERVER_DOMAIN_DONE);
    wait_text(&c, 2, "resolve error 1"); /* NotFound through the other pool thread */
    resolver_release(1);
    wait_text(&c, 0, "resolve ok 2 167772161");
    wait_terminal(r, 0, SERVER_DOMAIN_DONE); wait_terminal(r, 2, SERVER_DOMAIN_DONE);
    CHECK(contains(&c, 0, "resolve empty 0 true"));
    s = pool_stats(r);
    CHECK(s.taken == 2 && s.held_bytes == 0 && s.late_dropped == 0 && s.clients == 0);
    server_runtime_free(r); capture_end(&c);
}
/* A stopped domain's in-flight lookup never reaches its next incarnation,
 * and a lookup past its deadline is cancelled. */
static void stale_completion(Image image) {
    resolver_reset();
    Capture c; capture_init(&c);
    ServerSetting slow[] = {{"test.mode", "resolve"}, {"test.name", "slow.test"}, {"test.timeout", "5000"}};
    ServerDomainConfig d; config(&d, image, 0, slow, 3);
    ServerRuntime *r = create_resolving(&c, &d, 1, &hook); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_calls(1);
    CHECK(server_domain_stop(r, 0, 1) == SERVER_OK); wait_terminal(r, 0, SERVER_DOMAIN_STOPPED);
    CHECK(pool_stats(r).clients == 0 && pool_stats(r).running == 1);
    CHECK(server_runtime_restart(r, 0) == SERVER_OK);
    wait_calls(2); /* boot 2 asks again; call 1 (boot 1) is still running */
    resolver_release(1);
    uint64_t until = now_ms() + 4000;
    while (pool_stats(r).late_dropped != 1) { CHECK(now_ms() < until); sleep_ms(1); }
    wait_probe(r, 0, 2);
    CHECK(!contains(&c, 0, "resolve ok"));
    resolver_release(2);
    wait_text(&c, 0, "resolve ok 2 167772162");
    wait_terminal(r, 0, SERVER_DOMAIN_DONE);
    CHECK(!contains(&c, 0, "167772161"));
    server_runtime_free(r); capture_end(&c);

    resolver_reset(); capture_init(&c);
    ServerSetting quick[] = {{"test.mode", "resolve"}, {"test.name", "slow.test"}, {"test.timeout", "100"}};
    config(&d, image, 0, quick, 3);
    r = create_resolving(&c, &d, 1, &hook); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_text(&c, 0, "resolve error 9"); /* Timeout while the op still runs */
    wait_terminal(r, 0, SERVER_DOMAIN_DONE);
    CHECK(resolver_calls() == 1 && pool_stats(r).canceled_running == 1);
    resolver_release(1);
    until = now_ms() + 4000;
    while (pool_stats(r).late_dropped != 1) { CHECK(now_ms() < until); sleep_ms(1); }
    CHECK(pool_stats(r).held_bytes == 0);
    server_runtime_free(r); capture_end(&c);
}
/* Freeing the runtime with an uninterruptible lookup in flight detaches
 * the pool thread instead of cancelling it; nothing reaches a VM. */
static void shutdown_blocked(Image image) {
    resolver_reset();
    Capture c; capture_init(&c);
    ServerSetting slow[] = {{"test.mode", "resolve"}, {"test.name", "slow.test"}, {"test.timeout", "5000"}};
    ServerDomainConfig d; config(&d, image, 0, slow, 3);
    ServerRuntimeConfig rc; server_runtime_defaults(&rc);
    rc.reactor.max_connections = 16; rc.write = capture; rc.ctx = &c; rc.resolve = &hook; rc.blocking_grace_ms = 20;
    ServerRuntime *r; CHECK(server_runtime_new(&rc, &d, 1, &r) == SERVER_OK); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_calls(1);
    server_runtime_free(r);
    CHECK(server_blocking_detached() == 1);
    resolver_release(1);
    uint64_t until = now_ms() + 4000;
    while (server_blocking_detached()) { CHECK(now_ms() < until); sleep_ms(1); }
    CHECK(!contains(&c, 0, "resolve ok"));
    capture_end(&c);
}
/* The real host resolver (getaddrinfo) answers localhost. */
static void host_resolver(Image image) {
    Capture c; capture_init(&c);
    ServerSetting local[] = {{"test.mode", "resolve"}, {"test.name", "localhost"}, {"test.timeout", "5000"}};
    ServerDomainConfig d; config(&d, image, 0, local, 3);
    /* Per-task caps too small for a name or 8 addresses are refused. */
    ServerRuntimeConfig small; server_runtime_defaults(&small); small.reactor.max_connections = 16;
    ServerRuntime *none = NULL;
    small.blocking.max_input = 252; CHECK(server_runtime_new(&small, &d, 1, &none) == SERVER_INVALID && !none);
    small.blocking.max_input = 253; small.blocking.max_output = 31;
    CHECK(server_runtime_new(&small, &d, 1, &none) == SERVER_INVALID && !none);
    small.blocking.max_output = SIZE_MAX; CHECK(server_runtime_new(&small, &d, 1, &none) == SERVER_INVALID && !none);
    /* Host-provided keys cannot be shadowed by settings. */
    server_runtime_defaults(&small); small.reactor.max_connections = 16;
    static const char *const reserved[] = {"domain.id", "domain.boot", "server.clock_us"};
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++) {
        ServerSetting shadow[] = {{reserved[i], "1"}};
        ServerDomainConfig bad; config(&bad, image, 0, shadow, 1);
        CHECK(server_runtime_new(&small, &bad, 1, &none) == SERVER_INVALID && !none);
    }
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE);
    CHECK(contains(&c, 0, " 2130706433")); /* 127.0.0.1 */
    server_runtime_free(r); capture_end(&c);
}

/* vm.max_actors is the domain's actor table: new refuses one past the
 * ceiling (actor and port PIDs share 65536 slots; a v1 domain also stays
 * below the node links' remote PIDs at 0xF000), and a domain cannot run more
 * actors than it allows. */
static void actor_cap(Image image) {
    Capture c; capture_init(&c);
    ServerSetting settings[] = {{"test.mode", "actors"}};
    ServerDomainConfig d; config(&d, image, 0, settings, 1);
    CHECK(d.vm.max_actors == 16384 && d.vm.max_ports == 1024);
    CHECK(server_domain_max_actors(&d) == 61440);
    d.vm.max_ports = 8192; CHECK(server_domain_max_actors(&d) == 65536 - 8192);
    d.vm.max_ports = 1024;
    ServerRuntimeConfig rc; server_runtime_defaults(&rc); rc.reactor.max_connections = 16;
    ServerRuntime *none = NULL;
    d.vm.max_actors = 61441; CHECK(server_runtime_new(&rc, &d, 1, &none) == SERVER_INVALID && !none);
    d.vm.max_actors = 61440; CHECK(server_runtime_new(&rc, &d, 1, &none) == SERVER_OK && none);
    server_runtime_free(none);
    /* main + the spawner + 6 waiting actors fill a table of 8. */
    d.vm.max_actors = 8;
    ServerRuntime *r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    wait_terminal(r, 0, SERVER_DOMAIN_DONE);
    CHECK(contains(&c, 0, "actors 6 2\n")); /* OutOfMemory */
    server_runtime_free(r); capture_end(&c);
    /* Past the 16384 default. */
    capture_init(&c);
    d.vm.max_actors = 20000;
    r = create(&c, &d, 1); CHECK(server_runtime_start(r) == SERVER_OK);
    uint64_t until = now_ms() + 20000;
    while (!server_domain_terminal(stats(r, 0).state)) { CHECK(now_ms() < until); sleep_ms(1); }
    CHECK(contains(&c, 0, "actors 19998 2\n"));
    server_runtime_free(r); capture_end(&c);
}

/* Optional scheduling smoke measurement, separate from test assertions.
 * No network traffic, no pinning, 32 passes per step, one busy Actor/VM. */
static void measure(Image image) {
    for (unsigned count = 1; count <= 4; count *= 2) {
        ServerRuntimeConfig c; server_runtime_defaults(&c); c.reactor.max_connections = 16;
        ServerSetting settings[] = {{"test.mode", "busy"}};
        ServerDomainConfig d[4];
        for (unsigned i = 0; i < count; i++) config(d+i, image, i, settings, 1);
        ServerRuntime *r; CHECK(server_runtime_new(&c, d, count, &r) == SERVER_OK);
        CHECK(server_runtime_start(r) == SERVER_OK);
        for (unsigned i = 0; i < count; i++) wait_probe(r, i, 1);
        sleep_ms(200);
        ServerDomainStats before[4];
        for (unsigned i = 0; i < count; i++) before[i] = stats(r, i);
        uint64_t at = now_ms(); sleep_ms(1000); uint64_t elapsed = now_ms() - at;
        uint64_t steps = 0, cpu = 0;
        for (unsigned i = 0; i < count; i++) {
            ServerDomainStats s = stats(r, i);
            steps += s.step_calls - before[i].step_calls; cpu += s.cpu_ns - before[i].cpu_ns;
        }
        server_runtime_free(r);
        printf("{\"workers\":%u,\"elapsed_ms\":%llu,\"step_calls\":%llu,\"passes_per_step\":32,\"worker_cpu_ns\":%llu}\n",
            count, (unsigned long long)elapsed, (unsigned long long)steps, (unsigned long long)cpu);
    }
}
int main(void) {
    Image image = image_read();
    if (getenv("GOGO_WORKER_MEASURE")) { measure(image); free(image.data); return 0; }
    fixed_domains(image); failures_are_local(image); main_incarnation(image); named_done(image); clock_us(image); quota(image); stalled_owner(image); startup_stop(image); affinity(image); io_affinity(image);
    blocked_lookup(image); stale_completion(image); shutdown_blocked(image); host_resolver(image); actor_cap(image);
    free(image.data);
    puts("server worker: 15 passed, 0 failed (affinity conditional on Linux)");
    return 0;
}
