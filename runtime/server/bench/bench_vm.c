/* Core baseline: real compiled bytecode for scheduler workloads; direct
 * local Send/Receive and the real v1 codec isolated from sockets. The codec
 * stays private in production (same white-box technique as failure tests). */
#define _POSIX_C_SOURCE 200809L
#include "../../dist/dist.c"
#include "interp.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/resource.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "bench_vm:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct Block { struct Block *next, *prev; size_t bytes, pad; } Block;
typedef struct Host { Block *blocks; size_t bytes, peak; } Host;

static uint64_t clock_ns(clockid_t clock) {
    struct timespec t;
    REQUIRE(clock_gettime(clock, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static uint64_t host_now(void *ctx) { (void)ctx; return clock_ns(CLOCK_MONOTONIC) / 1000000u; }
static void *host_alloc(void *ctx, size_t bytes) {
    Host *h = ctx;
    Block *b = malloc(sizeof *b + bytes);
    if (!b) return NULL;
    b->bytes = bytes; b->prev = NULL; b->next = h->blocks;
    if (b->next) b->next->prev = b;
    h->blocks = b;
    h->bytes += bytes;
    if (h->bytes > h->peak) h->peak = h->bytes;
    return b + 1;
}
static void host_free(void *ctx, void *p, size_t bytes) {
    Host *h = ctx;
    Block *b = (Block *)p - 1;
    REQUIRE(b->bytes == bytes && h->bytes >= bytes);
    if (b->prev) b->prev->next = b->next;
    else h->blocks = b->next;
    if (b->next) b->next->prev = b->prev;
    h->bytes -= bytes;
    free(b);
}
static void host_write(void *ctx, int stream, const char *p, size_t n) {
    (void)ctx; (void)stream;
    fwrite(p, 1, n, stderr);
}
static const gogo_host host = { .size = sizeof(gogo_host), .alloc = host_alloc,
    .free = host_free, .now_ms = host_now, .write = host_write };

/* Log histogram, 32 subdivisions per power of two: upper-bound quantiles
 * with <= 3.125% bucket width (1 ns at the bottom), constant memory. */
typedef struct Histogram { uint64_t bins[64 * 32], count, max; } Histogram;
static void observe(Histogram *h, uint64_t ns) {
    if (!ns) ns = 1;
    unsigned e = 63u - (unsigned)__builtin_clzll(ns);
    uint64_t base = (uint64_t)1 << e;
    unsigned part = e >= 5 ? (unsigned)((ns - base) >> (e - 5)) : (unsigned)((ns - base) << (5 - e));
    h->bins[e * 32 + part]++;
    h->count++;
    if (ns > h->max) h->max = ns;
}
static uint64_t quantile(const Histogram *h, uint32_t thousandths) {
    if (!h->count) return 0;
    uint64_t rank = (h->count * thousandths + 999) / 1000, count = 0;
    for (unsigned i = 0; i < 64 * 32; i++) {
        count += h->bins[i];
        if (count < rank) continue;
        unsigned e = i / 32, p = i % 32;
        uint64_t width = e >= 5 ? (uint64_t)1 << (e - 5) : 1;
        uint64_t value = ((uint64_t)1 << e) + (e >= 5 ? (p + 1) * width - 1 : p >> (5 - e));
        return value < h->max ? value : h->max;
    }
    return h->max;
}

enum { UNIFORM, HOT, SLEEPERS, LOCAL_SEND, ENCODE, DECODE, CLOCK_ONLY };
typedef struct Bench {
    Vm vm;
    Host memory;
    int mode;
    Actor *sender, *receiver;
    term payload;
    DistState *ds;
    uint8_t encoded[DIST_FRAME_MAX];
    uint32_t encoded_size;
    uint64_t next_wake_ns;
} Bench;

static bool operation(Bench *b) {
    if (b->mode <= SLEEPERS) {
        int r = vm_step(&b->vm, 1);
        REQUIRE(r != VM_DONE); /* a benchmark actor crashed: invalidate run */
        b->next_wake_ns = 0;
        if (r == VM_IDLE) {
            uint64_t next;
            REQUIRE(vm_next_deadline(&b->vm, &next));
            b->next_wake_ns = vm_host_ms(&b->vm, next) * 1000000u;
        }
        return true;
    }
    if (b->mode == LOCAL_SEND) {
        if (msg_send(&b->vm, b->sender, b->receiver->id, b->payload)) return false;
        term got;
        return msg_receive(&b->vm, b->receiver, &got);
    }
    if (b->mode == ENCODE) {
        Enc size = { .vm = &b->vm, .a = b->sender, .ds = b->ds };
        enc(&size, b->payload, 0);
        if (size.why || size.n > sizeof b->encoded) return false;
        Enc write = { .vm = &b->vm, .a = b->sender, .ds = b->ds, .p = b->encoded };
        enc(&write, b->payload, 0);
        return !write.why && write.n == size.n;
    }
    if (b->mode == DECODE) {
        Dec size = { .vm = &b->vm, .ds = b->ds, .p = b->encoded, .n = b->encoded_size,
            .img = &b->vm.mods[0]->img };
        dec(&size, 0);
        if (size.bad || size.at != size.n) return false;
        Msg *m = msg_new(&b->vm, size.words);
        if (!m) return false;
        Dec write = { .vm = &b->vm, .ds = b->ds, .p = b->encoded, .n = b->encoded_size,
            .w = m->data, .img = &b->vm.mods[0]->img };
        m->root = dec(&write, 0);
        bool ok = !write.bad && write.at == write.n;
        msg_free(&b->vm, m);
        return ok;
    }
    return true;
}

static long number(const char *s, long min, long max) {
    char *end;
    long n = strtol(s, &end, 10);
    REQUIRE(*s && !*end && n >= min && n <= max);
    return n;
}

int main(int argc, char **argv) {
    REQUIRE(argc == 6);
    const char *names[] = { "scheduler_uniform", "scheduler_hot", "scheduler_sleepers",
        "local_send", "codec_encode", "codec_decode", "clock_overhead" };
    Bench b = {0};
    b.mode = -1;
    for (int i = 0; i < 7; i++) if (!strcmp(argv[2], names[i])) b.mode = i;
    REQUIRE(b.mode >= 0);
    int actors = (int)number(argv[3], 2, 4096);
    uint64_t duration_ns = (uint64_t)number(argv[4], 1, 3600000) * 1000000u;
    uint64_t warmup_ns = (uint64_t)number(argv[5], 0, 3600000) * 1000000u;
    FILE *f = fopen(argv[1], "rb");
    REQUIRE(f && !fseek(f, 0, SEEK_END));
    long len = ftell(f);
    REQUIRE(len > 0 && len % 4 == 0 && len < 16 * 1024 * 1024 && !fseek(f, 0, SEEK_SET));
    uint32_t *words = malloc((size_t)len);
    REQUIRE(words && fread(words, 1, (size_t)len, f) == (size_t)len);
    fclose(f);
    REQUIRE(vm_init(&b.vm, &host, &b.memory, NULL, (uint16_t)(actors + 4)) == 0);
    REQUIRE(vm_boot(&b.vm, words, (uint32_t)len / 4) == 0);
    if (b.mode <= SLEEPERS) {
        REQUIRE(vm_start(&b.vm) == 0);
        for (int i = 0; i < actors; i++) {
            const char *entry = b.mode == SLEEPERS || (b.mode == HOT && i) ? "Sleeper" : "Busy";
            term pid;
            REQUIRE(module_spawn(&b.vm, NULL, module_handle(&b.vm, 0), (const uint8_t *)entry,
                (uint32_t)strlen(entry), T_NIL, 0, &pid) == 0);
        }
    } else {
        b.sender = actor_new(&b.vm, 256);
        b.receiver = actor_new(&b.vm, 256);
        REQUIRE(b.sender && b.receiver);
        uint32_t off = heap_alloc(&b.vm, b.sender, 18, NULL, 0);
        REQUIRE(off != UINT32_MAX);
        b.sender->mem[off] = hdr_make(18, K_STRING);
        b.sender->mem[off + 1] = 64;
        memset(&b.sender->mem[off + 2], 'x', 64);
        b.payload = term_from_ref(off);
        b.ds = state_new(&b.vm);
        REQUIRE(b.ds);
        Enc e = { .vm = &b.vm, .a = b.sender, .ds = b.ds, .p = b.encoded };
        enc(&e, b.payload, 0);
        REQUIRE(!e.why);
        b.encoded_size = e.n;
    }
    Histogram latency = {0}, lateness = {0};
    uint64_t completed = 0, failed = 0, idle = 0, elapsed = 0, cpu = 0;
    for (int phase = 0; phase < 2; phase++) {
        uint64_t start = clock_ns(CLOCK_MONOTONIC), cpu_start = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        uint64_t length = phase ? duration_ns : warmup_ns;
        while (clock_ns(CLOCK_MONOTONIC) - start < length) {
            if (b.next_wake_ns) {
                uint64_t now = clock_ns(CLOCK_MONOTONIC);
                if (now < b.next_wake_ns) {
                    uint64_t delay = b.next_wake_ns - now;
                    struct timespec nap = { .tv_sec = (time_t)(delay / 1000000000u), .tv_nsec = (long)(delay % 1000000000u) };
                    nanosleep(&nap, NULL);
                }
                now = clock_ns(CLOCK_MONOTONIC);
                if (phase && now >= b.next_wake_ns) observe(&lateness, now - b.next_wake_ns);
            }
            uint64_t before = clock_ns(CLOCK_MONOTONIC);
            bool ok = operation(&b);
            uint64_t after = clock_ns(CLOCK_MONOTONIC);
            if (phase) {
                observe(&latency, after - before);
                if (ok) completed++; else failed++;
                if (b.next_wake_ns) idle++;
            }
        }
        if (phase) { elapsed = clock_ns(CLOCK_MONOTONIC) - start; cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start; }
    }
    struct rusage usage;
    REQUIRE(getrusage(RUSAGE_SELF, &usage) == 0);
#ifdef __APPLE__
    uint64_t rss = (uint64_t)usage.ru_maxrss;
#else
    uint64_t rss = (uint64_t)usage.ru_maxrss * 1024;
#endif
    printf("{\"type\":\"result\",\"case\":\"%s\",\"unit\":\"%s\",\"load_model\":\"closed_loop\","
           "\"actors\":%d,\"payload_bytes\":%d,\"warmup_ns\":%llu,\"elapsed_ns\":%llu,"
           "\"attempted\":%llu,\"completed\":%llu,\"failed\":%llu,\"timeouts\":0,\"idle_steps\":%llu,"
           "\"offered_per_second\":%.3f,\"completed_per_second\":%.3f,"
           "\"latency_ns\":{\"p50\":%llu,\"p99\":%llu,\"p999\":%llu,\"max\":%llu},"
           "\"timer_lateness_ns\":{\"samples\":%llu,\"p99\":%llu},"
           "\"thread_cpu_ns\":{\"vm_owner\":%llu},\"peak_rss_bytes\":%llu,\"peak_vm_alloc_bytes\":%zu}\n",
           names[b.mode], b.mode <= SLEEPERS ? "scheduler_pass" : "operation", b.mode <= SLEEPERS ? actors : 2,
           b.mode >= LOCAL_SEND && b.mode <= DECODE ? 64 : 0,
           (unsigned long long)warmup_ns, (unsigned long long)elapsed,
           (unsigned long long)(completed + failed), (unsigned long long)completed, (unsigned long long)failed,
           (unsigned long long)idle, (completed + failed) * 1e9 / (double)elapsed, completed * 1e9 / (double)elapsed,
           (unsigned long long)quantile(&latency, 500), (unsigned long long)quantile(&latency, 990),
           (unsigned long long)quantile(&latency, 999), (unsigned long long)latency.max,
           (unsigned long long)lateness.count, (unsigned long long)quantile(&lateness, 990),
           (unsigned long long)cpu, (unsigned long long)rss, b.memory.peak);
    vm_stop(&b.vm);
    for (uint32_t i = 0; i < b.vm.table_cap; i++) {
        if (!(b.vm.table[i] & 1u)) actor_exit(&b.vm, (Actor *)b.vm.table[i], R_NORMAL, T_EMPTYSTR);
    }
    while (b.memory.blocks) host_free(&b.memory, b.memory.blocks + 1, b.memory.blocks->bytes);
    free(words);
    return failed ? 1 : 0;
}
