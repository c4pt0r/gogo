#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "worker.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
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
    fixed_domains(image); failures_are_local(image); main_incarnation(image); quota(image); stalled_owner(image); startup_stop(image); affinity(image);
    free(image.data);
    puts("server worker: 7 passed, 0 failed (affinity conditional on Linux)");
    return 0;
}
