#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "worker.h"
#include "thread_name.h"
#include "inbox_posix.h"
#include "../embed/embed.h"
#include "../../platform/unix/hostnet.h"
#include "interp.h"
#include "dist.h"
#if GOGO_WIDE_IDENTITY
#include "peer_bridge.h"
#include "wide.h"
/* One I/O thread per peer network shard; io_shard_cpus has one list each. */
_Static_assert(SERVER_IO_THREADS_MAX == SERVER_PEER_SHARDS_MAX, "I/O threads and peer shards");
_Static_assert(sizeof ((ServerRuntimeConfig *)0)->io_shard_cpus / sizeof (ServerCpuList) == SERVER_IO_THREADS_MAX,
               "a CPU list per I/O thread");
#endif
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/random.h> /* getentropy */
#endif
#ifdef __linux__
#include <sched.h>
#endif

typedef struct Domain {
    struct ServerRuntime *runtime;
    ServerDomainConfig config;
    ServerSetting *settings;
    void *image;
    ServerInbox *control;
    uint32_t index;
    pthread_t thread;
    bool started; /* controller-owned until join */
    bool stop; /* written under runtime.mu (atomic), read by the owner without it */
    bool drain; /* application drain requested: like stop */
    bool quiesced; /* runtime.mu: application drain finished for a process stop */
    uint64_t drain_deadline; /* runtime.mu, monotonic ms */
    uint64_t probe; /* like stop */
    ServerDomainStats stats; /* runtime.mu, except the fields in live */
    /* The stats the owner updates on every step or pass, so it takes no
     * runtime-wide lock for them: atomics, read by server_domain_stats. */
    struct {
        ServerDomainState state;
        uint64_t step_calls, last_step_ns, cpu_ns, probe_ack, mem_used, mem_peak;
    } live;
    /* gogo/fs: this domain's mounts, and the board that names them (an
     * image requiring /flash loads only where it is mounted). */
    struct { char prefix[8]; const VfsBackend *be; void *ctx; const VfsBackendAt *at; bool ro; } fs[2];
    uint32_t fs_count;
    VmBoard board;
    VmMount vm_mounts[2];
    const VmMount *mount_list[3];
    const PortDriver *local_ports[32]; /* local mode: the domain's drivers, then the local ones */
    VfsAsyncStats fs_stats; /* atomics; summed over boots */
    /* Owner-thread-only, including all gogo calls. */
    gogo_vm *g;
    /* server.clock_us: the value a length query (no buffer) read, held for
     * the value read that sys.Config makes next. */
    uint64_t clock_us;
    bool clock_held;
    bool main_failed;
    char error_line[192];
    size_t error_length;
} Domain;

struct ServerRuntime {
    pthread_mutex_t mu;
    ServerRuntimeConfig config;
    ServerReactor *reactor;
    ServerBlockingPool *blocking;
#if GOGO_WIDE_IDENTITY
    ServerPeerBridge *peer;
#endif
    ServerBudget *budget; /* peer runtime process node; NULL for v1 */
    ServerBudget *blocking_budget; /* "blocking" child of budget; NULL for v1 */
    ServerBudget *fs_budget; /* "fs" child of budget: ReadFile/ReadDir pieces; NULL for v1 */
    FsDir *fs_dirs[512]; /* opened by new; kept while a detached pool thread may use them */
    uint32_t fs_dir_count;
    Domain *domains;
    uint32_t count;
    bool started, stopping;
    bool app_draining; /* process stop in its application phase, before stopping */
    uint64_t app_deadline;
    uint32_t app_drain_ms;
    uint64_t clock_base_ns; /* server.clock_us origin */
};

static const PortDriver *const ports[] = { &hostnet_tcp_driver, &hostnet_listen_driver, &dist_node_driver,
    &server_resolve_driver, NULL };
static const VmBoard board = { .ports = ports, .dist_carrier = &hostnet_carrier };
#if GOGO_WIDE_IDENTITY
static const PortDriver *const peer_ports[] = { &hostnet_tcp_driver, &hostnet_listen_driver, &server_peer_driver,
    &server_resolve_driver, NULL };
static const VmBoard peer_board = { .ports = peer_ports };
#endif

/* Blocking pool tasks charge the "blocking" budget node (ctx), one item
 * each. Only DATA: lookups are never terminal control progress. */
static bool blocking_charge(void *ctx, uint32_t client, size_t bytes) {
    (void)client; return server_budget_reserve(ctx, SERVER_BUDGET_DATA, bytes, 1) == SERVER_OK;
}
static void blocking_uncharge(void *ctx, uint32_t client, size_t bytes) { (void)client; server_budget_release(ctx, bytes, 1); }
static void blocking_refused(void *ctx, uint32_t client, size_t bytes) {
    (void)client; server_budget_refused(ctx, SERVER_BUDGET_DATA, bytes);
}
static uint64_t clock_ns(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts)) abort();
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}
static uint64_t h_now(void *ctx) { (void)ctx; return clock_ns(CLOCK_MONOTONIC) / 1000000u; }
static void *h_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n ? n : 1); }
static void h_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static void h_wake(void *ctx) { Domain *d = ctx; server_inbox_wake(d->control); }
static int64_t h_unix(void *ctx) { (void)ctx; return (int64_t)(clock_ns(CLOCK_REALTIME) / 1000000u); }
static int h_set_unix(void *ctx, int64_t ms) { (void)ctx; (void)ms; return GOGO_EINVAL; }
static void *fs_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n ? n : 1); }
static void fs_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static const gogo_host fs_host = { .size = sizeof(gogo_host), .alloc = fs_alloc, .free = fs_free };
static uint32_t h_random(void *ctx) {
    (void)ctx;
    uint32_t value;
    if (getentropy(&value, sizeof value)) abort();
    return value;
}
static int32_t config_value(const char *value, uint8_t *out, uint32_t cap) {
    size_t n = strlen(value);
    if (out && cap) memcpy(out, value, n < cap ? n : cap);
    return (int32_t)n;
}
/* sys.Args: every argument followed by a 0 byte (platform_unix.c's form). */
static int32_t args_value(const Domain *d, uint8_t *out, uint32_t cap) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < d->config.arg_count; i++) {
        size_t len = strlen(d->config.args[i]) + 1;
        if (n + len > INT32_MAX) return -1;
        if (out && n < cap) memcpy(out + n, d->config.args[i], len < cap - n ? len : cap - n);
        n += (uint32_t)len;
    }
    return (int32_t)n;
}
static int32_t h_config(void *ctx, const uint8_t *key, uint32_t len, uint8_t *out, uint32_t cap) {
    Domain *d = ctx;
    char value[32];
    if (len == 5 && !memcmp(key, "\0args", 5)) return args_value(d, out, cap);
#if GOGO_WIDE_IDENTITY
    if (d->runtime->peer && ((len == 7 && !memcmp(key, "peer.id", len)) || (len == 9 && !memcmp(key, "peer.boot", len)))) {
        gogo_wide_identity identity;
        server_peer_bridge_identity(d->runtime->peer, d->index, d->stats.boot, &identity);
        const uint8_t *bytes = len == 7 ? identity.peer_id : identity.peer_boot;
        char hex[33];
        for (unsigned i = 0; i < 16; i++) snprintf(hex+2*i, 3, "%02x", bytes[i]);
        return config_value(hex, out, cap);
    }
#endif
    /* Measurement aid: monotonic microseconds since the runtime was
     * created, read synchronously on the owner (no message round trip).
     * Comparable between domains of one process only; not a wall clock.
     * sys.Config asks for the length, then the value, and the two calls
     * must agree as the clock ticks: the length query reads the clock and
     * holds the value, and the value read that follows returns it. Plain
     * decimal, not zero-padded: the program parses every digit, and 20
     * padded digits made each read about 3.5x dearer in the interpreter. */
    if (len == 15 && !memcmp(key, "server.clock_us", len)) {
        if (!out || !d->clock_held)
            d->clock_us = (clock_ns(CLOCK_MONOTONIC) - d->runtime->clock_base_ns) / 1000u;
        d->clock_held = !out;
        snprintf(value, sizeof value, "%llu", (unsigned long long)d->clock_us);
        return config_value(value, out, cap);
    }
    if (len == 9 && !memcmp(key, "domain.id", len)) {
        snprintf(value, sizeof value, "%u", d->config.id);
        return config_value(value, out, cap);
    }
    if (len == 11 && !memcmp(key, "domain.boot", len)) {
        snprintf(value, sizeof value, "%llu", (unsigned long long)d->stats.boot);
        return config_value(value, out, cap);
    }
    if (len == 17 && !memcmp(key, "node.agent_memory", len) && d->g) {
        snprintf(value, sizeof value, "%u", params_node_agent_bytes(&d->g->params));
        return config_value(value, out, cap);
    }
    for (size_t i = 0; i < d->config.setting_count; i++) {
        if (strlen(d->settings[i].key) == len && !memcmp(key, d->settings[i].key, len))
            return config_value(d->settings[i].value, out, cap);
    }
    const ServerLocalPorts *local = d->runtime->config.local;
    return local && local->config_get ? local->config_get(key, len, out, cap) : -1;
}

static void error_line(Domain *d) {
    static const char pre[] = "gogo: actor <pid ", mid[] = "> crashed: ";
    d->error_line[d->error_length] = 0;
    if (!d->g || strncmp(d->error_line, pre, sizeof pre - 1)) return;
    char *end;
    unsigned long slot = strtoul(d->error_line + sizeof pre - 1, &end, 10);
    if (strncmp(end, mid, sizeof mid - 1) || slot >= d->g->vm.table_cap) return;
    uintptr_t entry = d->g->vm.table[slot];
    /* The marker belongs to the live entry Actor, not a saved compact PID:
     * main may return while its children keep recycling its old slot. */
    if (!(!(entry & 1u) && entry && (((const Actor *)entry)->flags & AF_HOST_ENTRY))) return;
    if (!d->runtime->config.local) { d->main_failed = true; return; }
    /* Local mode: the program goes on; main's code is its exit status
     * (a VM reason is a crash: 1; "exit(N)": N), as gogovm keeps it. */
    const char *kind = end + sizeof mid - 1;
    int32_t code = 1;
    if (!strncmp(kind, "exit(", 5)) code = (int32_t)strtol(kind + 5, NULL, 10);
    pthread_mutex_lock(&d->runtime->mu);
    d->stats.main_exited = true; d->stats.main_code = code;
    pthread_mutex_unlock(&d->runtime->mu);
}
static void h_write(void *ctx, int stream, const char *data, size_t n) {
    Domain *d = ctx;
    if (stream == 2) for (size_t i = 0; i < n; i++) {
        if (data[i] == '\n') { error_line(d); d->error_length = 0; }
        else if (d->error_length + 1 < sizeof d->error_line) d->error_line[d->error_length++] = data[i];
    }
    if (d->runtime->config.write)
        d->runtime->config.write(d->runtime->config.ctx, d->config.id, d->stats.boot, stream, data, n);
}
static const gogo_host host = { .size = sizeof(gogo_host), .alloc = h_alloc, .free = h_free, .write = h_write,
    .now_ms = h_now, .wake = h_wake, .random = h_random, .config_get = h_config,
    .unix_time_ms = h_unix, .set_unix_time_ms = h_set_unix };

void server_runtime_defaults(ServerRuntimeConfig *c) {
    memset(c, 0, sizeof *c);
    server_reactor_defaults(&c->reactor);
    c->reactor.max_write_bytes = 256u * 1024u;
    c->reactor.per_connection_tx_bytes = server_message_cost(c->reactor.max_write_bytes);
    c->max_image_bytes = 64u * 1024u * 1024u;
    server_budget_config_defaults(&c->budget);
    server_blocking_defaults(&c->blocking);
    c->blocking_grace_ms = 1000;
}
ServerResult server_runtime_budget_check(const ServerRuntimeConfig *c, const ServerDomainConfig *d, uint32_t n,
                                         const char **field) {
    if (field) *field = "limit";
    if (!c || (n && !d)) return SERVER_INVALID;
#if GOGO_WIDE_IDENTITY
    size_t frame = server_peer_bridge_frame_cost();
    ServerResult r = server_budget_config_check(&c->budget, frame, field);
    if (r != SERVER_OK) return r;
    /* One TLS session (its fixed charge plus handshake frames) must fit in
     * the control headroom, or every session would be refused. */
    ServerBudgetLimits process = server_budget_config_process(&c->budget);
    if (field) *field = "process-control-bytes (below tls-connection-bytes plus two frames)";
    if (c->peer && c->peer->security == PEER_TLS && process.bytes != SERVER_BUDGET_UNLIMITED &&
        (c->budget.tls_connection_bytes > process.control_bytes ||
         process.control_bytes - c->budget.tls_connection_bytes < 2*frame)) return SERVER_INVALID;
    /* Pending-Call/watch tables are VM memory, not host buffers. */
    if (field) *field = "max-calls/max-watches (tables above half of a domain's --memory-mb)";
    uint64_t tables = server_peer_bridge_vm_tables(&c->budget);
    for (uint32_t i = 0; i < n; i++) if (d[i].vm.mem_limit && tables > d[i].vm.mem_limit/2) return SERVER_INVALID;
#else
    ServerResult r = server_budget_config_check(&c->budget, server_message_cost(DIST_FRAME_MAX), field);
    if (r != SERVER_OK) return r;
#endif
    if (!c->budget.total_bytes) return SERVER_OK;
    if (field) *field = "total-bytes";
    if (c->budget.process_bytes == SERVER_BUDGET_UNLIMITED || c->budget.process_bytes > c->budget.total_bytes)
        return SERVER_INVALID;
    size_t left = c->budget.total_bytes - c->budget.process_bytes;
    for (uint32_t i = 0; i < n; i++) {
        /* mem_limit 0 means no VM cap: no finite total can cover it. */
        if (!d[i].vm.mem_limit) { if (field) *field = "total-bytes (a domain has no memory limit)"; return SERVER_INVALID; }
        if (d[i].vm.mem_limit > left) return SERVER_INVALID;
        left -= d[i].vm.mem_limit;
    }
    return SERVER_OK;
}
void server_domain_defaults(ServerDomainConfig *c) {
    memset(c, 0, sizeof *c);
    c->vm = (gogo_config)GOGO_CONFIG_INIT;
    c->vm.max_actors = 16384;
    c->vm.max_ports = 1024;
    c->vm.max_links = 512;
    c->vm.mem_limit = 64u * 1024u * 1024u;
    c->step_budget = 32;
    c->cpu_percent = 100;
    c->cpu = c->numa_node = -1;
}
uint32_t server_domain_max_actors_for(const ServerDomainConfig *c, bool peer) {
    if (!c) return 0;
    uint32_t ports = c->vm.max_ports ? c->vm.max_ports : 1024u;
    uint32_t top = ports < PORT_SLOT_TOP ? PORT_SLOT_TOP - ports : 0;
    if (top > 0xFFF0u) top = 0xFFF0u; /* gogo_new's own ceiling */
    /* A larger table would turn the v1 node port's links off. */
    if (!peer && top > DIST_SLOT_BASE) top = DIST_SLOT_BASE;
    return top;
}
uint32_t server_domain_max_actors(const ServerDomainConfig *c) {
    return server_domain_max_actors_for(c, GOGO_WIDE_IDENTITY);
}
bool server_domain_terminal(ServerDomainState s) {
    return s == SERVER_DOMAIN_DONE || s == SERVER_DOMAIN_STOPPED || s == SERVER_DOMAIN_FAILED;
}
const char *server_lifecycle_name(ServerLifecycle s) {
    static const char *const names[] = { "running", "draining", "flushing", "quiesced", "stopped" };
    return (unsigned)s < sizeof names / sizeof *names ? names[s] : "invalid";
}
const char *server_domain_state_name(ServerDomainState s) {
    static const char *const names[] = { "new", "starting", "runnable", "idle", "throttled", "done", "stopped", "failed" };
    return (unsigned)s < sizeof names / sizeof *names ? names[s] : "invalid";
}

/* Binding happens before the VM's first allocation. NUMA placement here
 * restricts CPUs to a node; ordinary first-touch allocation follows it.
 * It is not a strict memory-node policy or transparent migration. */
static int place(const ServerDomainConfig *c) {
    if (c->cpu < 0 && c->numa_node < 0) return 0;
#ifdef __linux__
    cpu_set_t allowed, selected;
    if (sched_getaffinity(0, sizeof allowed, &allowed)) return errno;
    selected = allowed;
    if (c->numa_node >= 0) {
        char path[96], list[8192];
        snprintf(path, sizeof path, "/sys/devices/system/node/node%d/cpulist", c->numa_node);
        FILE *file = fopen(path, "r");
        if (!file) return errno;
        bool ok = fgets(list, sizeof list, file) != NULL && strchr(list, '\n') != NULL;
        fclose(file);
        if (!ok) return EINVAL;
        CPU_ZERO(&selected);
        char *p = list;
        while (*p && *p != '\n') {
            char *end;
            long lo = strtol(p, &end, 10), hi = lo;
            if (end == p || lo < 0 || lo >= CPU_SETSIZE) return EINVAL;
            p = end;
            if (*p == '-') {
                p++;
                hi = strtol(p, &end, 10);
                if (end == p || hi < lo || hi >= CPU_SETSIZE) return EINVAL;
                p = end;
            }
            for (long i = lo; i <= hi; i++) if (CPU_ISSET(i, &allowed)) CPU_SET(i, &selected);
            if (*p == ',') p++;
            else if (*p && *p != '\n') return EINVAL;
        }
    }
    if (c->cpu >= 0) {
        if (c->cpu >= CPU_SETSIZE || !CPU_ISSET(c->cpu, &selected)) return EINVAL;
        CPU_ZERO(&selected); CPU_SET(c->cpu, &selected);
    }
    if (!CPU_COUNT(&selected)) return EINVAL;
    return pthread_setaffinity_np(pthread_self(), sizeof selected, &selected);
#else
    return ENOTSUP;
#endif
}

bool server_cpu_list_parse(const char *text, ServerCpuList *out) {
    memset(out, 0, sizeof *out);
    const char *p = text; bool any = false;
    while (p && *p) {
        if (*p < '0' || *p > '9') return false; /* strtol would skip spaces and take a sign */
        char *end; long lo = strtol(p, &end, 10), hi = lo;
        if (end == p || lo > 1023) return false;
        p = end;
        if (*p == '-') {
            p++; if (*p < '0' || *p > '9') return false;
            hi = strtol(p, &end, 10); if (end == p || hi < lo || hi > 1023) return false;
            p = end;
        }
        for (long i = lo; i <= hi; i++) out->bits[i/64] |= UINT64_C(1) << (i%64);
        any = true;
        if (*p == ',') { p++; if (!*p) return false; }
        else if (*p) return false;
    }
    return any;
}
static bool cpu_list_empty(const ServerCpuList *l) {
    for (unsigned i = 0; i < 16; i++) if (l->bits[i]) return false;
    return true;
}
#ifdef __linux__
static int cpu_set_of(const ServerCpuList *l, cpu_set_t *out) {
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof allowed, &allowed)) return errno;
    CPU_ZERO(out);
    for (int i = 0; i < 1024; i++) if (l->bits[i/64] >> (i%64) & 1) {
        if (i >= CPU_SETSIZE || !CPU_ISSET(i, &allowed)) return EINVAL;
        CPU_SET(i, out);
    }
    return CPU_COUNT(out) ? 0 : EINVAL;
}
#endif
int server_cpu_list_check(const ServerCpuList *l) {
#ifdef __linux__
    cpu_set_t set; return cpu_set_of(l, &set);
#else
    (void)l; return ENOTSUP;
#endif
}
/* Pins an I/O thread; an empty list leaves OS placement. */
static int pin_thread(pthread_t thread, const ServerCpuList *l) {
    if (cpu_list_empty(l)) return 0;
#ifdef __linux__
    cpu_set_t set; int err = cpu_set_of(l, &set);
    return err ? err : pthread_setaffinity_np(thread, sizeof set, &set);
#else
    (void)thread; return ENOTSUP;
#endif
}

#define LIVE_SET(field, v) __atomic_store_n(&(field), (v), __ATOMIC_RELAXED)
#define LIVE_GET(field) __atomic_load_n(&(field), __ATOMIC_RELAXED)
static ServerDomainState domain_state(Domain *d) { return LIVE_GET(d->live.state); }
/* Once per worker pass: the flags are atomics written under runtime.mu
 * followed by a wake of d->control, which the owner acked just before. */
static bool control(Domain *d) {
    ServerRuntime *r = d->runtime;
    bool stop = __atomic_load_n(&d->stop, __ATOMIC_SEQ_CST) || __atomic_load_n(&r->stopping, __ATOMIC_SEQ_CST);
    LIVE_SET(d->live.probe_ack, __atomic_load_n(&d->probe, __ATOMIC_SEQ_CST));
    return stop;
}
static void state(Domain *d, ServerDomainState s) { LIVE_SET(d->live.state, s); }
static int timeout_ms(uint64_t now, uint64_t until) {
    if (until <= now) return 0;
    uint64_t ms = (until - now + 999999u) / 1000000u;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}
#if GOGO_WIDE_IDENTITY
/* Freeze the transport sources, then let workers stop their VMs. */
static void runtime_halt(ServerRuntime *r) {
    server_peer_bridge_stop(r->peer);
    pthread_mutex_lock(&r->mu);
    __atomic_store_n(&r->stopping, true, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < r->count; i++) if (r->domains[i].control) server_inbox_wake(r->domains[i].control);
    pthread_mutex_unlock(&r->mu);
}
/* Any thread: the process stop proceeds once every domain is quiesced or
 * terminal. Concurrent callers may both halt; halting is idempotent. */
static void app_drain_check(ServerRuntime *r) {
    pthread_mutex_lock(&r->mu);
    bool all = r->app_draining && !r->stopping;
    for (uint32_t i = 0; all && i < r->count; i++)
        if (!r->domains[i].quiesced && !server_domain_terminal(domain_state(&r->domains[i]))) all = false;
    pthread_mutex_unlock(&r->mu);
    if (all) runtime_halt(r);
}
/* Owner thread. Returns true when the VM should stop now; *wait_ms bounds
 * the next idle wait while a drain deadline is pending. */
static bool lifecycle(Domain *d, ServerLifecycle *phase, int *wait_ms) {
    ServerRuntime *r = d->runtime;
    /* No runtime lock on every pass: drain is an atomic set under it. */
    if (!__atomic_load_n(&d->drain, __ATOMIC_SEQ_CST)) return false;
    pthread_mutex_lock(&r->mu);
    bool process = r->app_draining; uint64_t deadline = d->drain_deadline;
    pthread_mutex_unlock(&r->mu);
    uint64_t now = h_now(NULL);
    if (*phase == SERVER_LIFECYCLE_RUNNING) {
        (void)server_peer_bridge_drain_begin(r->peer, d->index, deadline);
        *phase = SERVER_LIFECYCLE_DRAINING;
        pthread_mutex_lock(&r->mu); d->stats.lifecycle = *phase; d->stats.drain_deadline_ms = deadline; pthread_mutex_unlock(&r->mu);
    }
    if (*phase == SERVER_LIFECYCLE_DRAINING) {
        uint32_t pending = server_peer_bridge_drain_pending(r->peer, d->index);
        if (!pending || now >= deadline) {
            *phase = process ? SERVER_LIFECYCLE_QUIESCED : SERVER_LIFECYCLE_FLUSHING;
            pthread_mutex_lock(&r->mu);
            d->stats.lifecycle = *phase; d->stats.drain_pending = pending; d->stats.drain_timed_out = pending != 0;
            d->quiesced = process;
            pthread_mutex_unlock(&r->mu);
            if (process) app_drain_check(r);
        }
    }
    /* A process stop that begins during a domain drain takes the process path. */
    if (*phase == SERVER_LIFECYCLE_FLUSHING && process) {
        *phase = SERVER_LIFECYCLE_QUIESCED;
        pthread_mutex_lock(&r->mu); d->stats.lifecycle = *phase; d->quiesced = true; pthread_mutex_unlock(&r->mu);
        app_drain_check(r);
    }
    if (*phase == SERVER_LIFECYCLE_FLUSHING) {
        if (server_peer_bridge_flushed(r->peer, d->index) || now >= deadline) return true;
        *wait_ms = 5; /* the I/O owner releases sends without waking this VM */
    }
    if (*phase == SERVER_LIFECYCLE_DRAINING) {
        uint64_t left = deadline - now;
        if (*wait_ms < 0 || left < (uint64_t)*wait_ms) *wait_ms = left > INT_MAX ? INT_MAX : (int)left;
    }
    return false;
}
#endif
static void *run_domain(void *ctx) {
    Domain *d = ctx;
    ServerRuntime *r = d->runtime;
    int error = GOGO_OK, placement = 0;
    char thread_name[16];
    snprintf(thread_name, sizeof thread_name, "gogo-d%u", d->config.id);
    server_thread_name(thread_name);
    bool installed = false, stopped = false, resolving = false;
    const ServerLocalPorts *local = r->config.local;
    bool local_attached = false;
    ServerFsClient *fs = NULL;
    struct pollfd *fds = NULL;
    uint64_t cpu_start = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    pthread_mutex_lock(&r->mu);
    stopped = d->stop || r->stopping;
    pthread_mutex_unlock(&r->mu);
    if (stopped) goto end;
    placement = place(&d->config);
    if (placement) { error = GOGO_EINVAL; goto end; }
    error = gogo_new(&host, d, &d->config.vm, &d->g);
    if (error) goto end;
    d->g->vm.board = &d->board;
    if (local) {
        if (!local->attach(&d->g->vm, h_wake, d)) { error = GOGO_ENOMEM; goto end; }
        local_attached = true;
    }
#if GOGO_WIDE_IDENTITY
    if (r->peer) {
        gogo_wide_identity identity;
        server_peer_bridge_identity(r->peer, d->index, d->stats.boot, &identity);
        error = gogo_set_wide_identity(d->g, &identity);
        if (error) goto end;
    }
#endif
    embed_ports_install(&d->g->ports);
    error = gogo_load(d->g, d->image, d->config.image_bytes, 0);
    if (error) goto end; /* failed load may reset the VM: no hostnet yet */
    installed = hostnet_install(&d->g->vm);
    if (!installed || (r->reactor && !hostnet_share_reactor(&d->g->vm, r->reactor, d->config.id, d->stats.boot))) {
        error = GOGO_ENOMEM; goto end;
    }
    /* One pool client per incarnation: a restarted domain gets a new
     * client, so no completion of the old boot can reach it. */
    ServerBlockingClient *client;
    if (server_blocking_client_new(r->blocking, d->index, d->stats.boot, h_wake, d, &client) != SERVER_OK ||
        !(resolving = server_resolve_attach(&d->g->vm, client, r->config.blocking.client_tasks))) {
        error = GOGO_ENOMEM; goto end;
    }
    /* gogo/fs: the mounts, then B_FS through the pool on a second client
     * of this incarnation (the same domain id: one thread share). */
    if (d->fs_count) {
        ServerBlockingClient *fc;
        for (uint32_t i = 0; i < d->fs_count; i++)
            if (!vfs_mount_at(&d->g->vfs, d->fs[i].prefix, d->fs[i].be, d->fs[i].ctx, d->fs[i].at, d->fs[i].ro)) {
                error = GOGO_ENOMEM; goto end;
            }
        /* Local mode: a program's file calls stop the VM until done, as
         * under gogovm and on a board (so input scripts and file I/O keep
         * their order); a service's run on the pool. */
        if (!local && (server_blocking_client_new(r->blocking, d->index, d->stats.boot, h_wake, d, &fc) != SERVER_OK ||
            !(fs = server_fs_client_new(fc, r->fs_budget)) ||
            !vfs_async_attach(&d->g->vm, server_fs_executor(fs), r->config.fs_open, r->config.fs_timeout_ms, &d->fs_stats))) {
            error = GOGO_ENOMEM; goto end;
        }
    }
#if GOGO_WIDE_IDENTITY
    if (r->peer) {
        error = server_peer_bridge_attach(r->peer, d->index, &d->g->vm, d->stats.boot);
        if (error) goto end;
    }
#endif
    size_t capacity = (size_t)d->g->vm.port_max + 3;
    fds = calloc(capacity, sizeof *fds);
    if (!fds) { error = GOGO_ENOMEM; goto end; }
    error = gogo_start(d->g);
    if (error) goto end;
    d->g->vm.runq_head->flags |= AF_HOST_ENTRY;
    /* The server never posts to a domain, so a registered name must not keep
     * it alive (libgogo's rule while posts are open): a v1 domain is done
     * when its actors are, as under gogovm and on a board. Peer domains keep
     * the embedding rule: their registered services wait for peer calls. */
#if GOGO_WIDE_IDENTITY
    if (!r->peer || local)
#endif
        gogo_close_posts(d->g);
#if GOGO_WIDE_IDENTITY
    if (r->peer) {
        if (wide_bind_door(&d->g->vm, d->g->vm.runq_head) != GOGO_E_OK) { error = GOGO_ESTATE; goto end; }
        server_peer_bridge_online(r->peer, d->index);
    }
#endif
    /* Thread CPU time is a system call on Linux (no vDSO): it is read once
     * per step, after it, and the throttle check uses that last value (the
     * thread spends no CPU while it waits in between). */
    uint64_t window = clock_ns(CLOCK_MONOTONIC), window_cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID), cpu = window_cpu;
#if GOGO_WIDE_IDENTITY
    ServerLifecycle phase = SERVER_LIFECYCLE_RUNNING;
#endif
    for (;;) {
        server_inbox_ack(d->control); /* before checking external flags */
        if (control(d)) { stopped = true; break; }
        int drain_wait = -1;
#if GOGO_WIDE_IDENTITY
        if (r->peer) {
            if (server_peer_bridge_failed(r->peer)) { error = -GOGO_E_IO; break; }
            server_peer_bridge_drain(r->peer, d->index);
            if (lifecycle(d, &phase, &drain_wait)) { stopped = true; break; }
        }
#endif
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (local && local->pump) local->pump(now / 1000000u); /* a busy domain still reads its board's input */
        if (now - window >= 100000000u) { window = now; window_cpu = cpu; }
        if (d->config.cpu_percent < 100 && cpu - window_cpu >= (uint64_t)d->config.cpu_percent * 1000000u) {
            state(d, SERVER_DOMAIN_THROTTLED);
            (void)server_inbox_wait(d->control, timeout_ms(now, window + 100000000u));
            continue;
        }
        int result = gogo_step(d->g, d->config.step_budget);
        gogo_stats mem = GOGO_STATS_INIT;
        (void)gogo_get_stats(d->g, &mem);
        LIVE_SET(d->live.step_calls, LIVE_GET(d->live.step_calls)+1);
        LIVE_SET(d->live.last_step_ns, clock_ns(CLOCK_MONOTONIC));
        cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
        LIVE_SET(d->live.cpu_ns, cpu - cpu_start);
        LIVE_SET(d->live.mem_used, (uint64_t)mem.mem_used);
        LIVE_SET(d->live.mem_peak, (uint64_t)mem.mem_peak);
        state(d, result == GOGO_IDLE ? SERVER_DOMAIN_IDLE : SERVER_DOMAIN_RUNNABLE);
        if (result < 0 || d->main_failed) { error = result < 0 ? result : GOGO_ESTATE; break; }
        if (result == GOGO_DONE) break;
        if (result != GOGO_IDLE) continue;
        if (local && local->idle()) continue; /* took a line of input: step first */
        fds[0] = (struct pollfd){ .fd = server_inbox_fd(d->control), .events = POLLIN };
        int base = 1, local_fd = local ? local->poll_fd() : -1, local_at = -1;
        if (local_fd >= 0) { local_at = base; fds[base++] = (struct pollfd){ .fd = local_fd, .events = POLLIN }; }
#if GOGO_WIDE_IDENTITY
        if (r->peer) fds[base++] = (struct pollfd){ .fd = server_peer_bridge_fd(r->peer, d->index), .events = POLLIN };
#endif
        int count = hostnet_pollfds(&d->g->vm, fds + base, (int)capacity - base);
        int64_t deadline = gogo_next_deadline(d->g);
        uint64_t now_ms = h_now(NULL);
        uint64_t delay = deadline < 0 || (uint64_t)deadline <= now_ms ? 0 : (uint64_t)deadline - now_ms;
        int wait = deadline == GOGO_NEVER ? -1 : delay > INT_MAX ? INT_MAX : (int)delay;
        if (drain_wait >= 0 && (wait < 0 || drain_wait < wait)) wait = drain_wait;
        if (poll(fds, (nfds_t)(count + base), wait) < 0 && errno != EINTR) { error = -GOGO_E_IO; break; }
        if (local_at >= 0 && fds[local_at].revents) local->readable();
    }
end:
    free(fds);
    if (d->g) {
#if GOGO_WIDE_IDENTITY
        if (r->peer) server_peer_bridge_detach(r->peer, d->index);
#endif
        vm_stop(&d->g->vm); /* closes resolve ports and files: their tasks are cancelled */
        if (resolving) server_resolve_detach(&d->g->vm);
        /* Calls still waiting are dropped; a request stuck on the medium
         * closes its file when it returns (fs.h). */
        vfs_async_detach(&d->g->vm);
        if (installed && !hostnet_uninstall(&d->g->vm)) abort();
        if (local_attached) local->detach(&d->g->vm);
        gogo_free(d->g);
        d->g = NULL;
    }
    server_fs_client_free(fs);
    pthread_mutex_lock(&r->mu);
    d->stats.error = error;
    d->stats.placement_errno = placement;
    LIVE_SET(d->live.cpu_ns, clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start);
    LIVE_SET(d->live.mem_used, 0);
    state(d, error ? SERVER_DOMAIN_FAILED : stopped ? SERVER_DOMAIN_STOPPED : SERVER_DOMAIN_DONE);
    d->stats.lifecycle = SERVER_LIFECYCLE_STOPPED;
    pthread_mutex_unlock(&r->mu);
#if GOGO_WIDE_IDENTITY
    if (r->peer) app_drain_check(r); /* a domain ending during a process drain */
#endif
    return NULL;
}

#if GOGO_WIDE_IDENTITY
/* Peer domains only run images compiled for the wide identity profile. A
 * compact image is refused at setup, before any VM exists, instead of
 * running compact-compiled code under wide semantics. */
bool server_image_wide(const void *image, size_t bytes) {
    /* The compiler appends wide_identity after every driver/mount
     * requirement, so scan the complete list, however long. */
    gogo_name stack[16], *names = stack; uint32_t count = 0;
    if (gogo_image_requires(image, bytes, NULL, 0, &count) != GOGO_OK) return false;
    if (count > 16 && !(names = malloc((size_t)count * sizeof *names))) return false;
    bool wide = false; uint32_t again = 0;
    if (gogo_image_requires(image, bytes, names, count, &again) == GOGO_OK && again == count)
        for (uint32_t i = 0; i < count && !wide; i++)
            wide = names[i].len == 13 && !memcmp(names[i].ptr, "wide_identity", 13);
    if (names != stack) free(names);
    return wide;
}
#endif
ServerResult server_runtime_new(const ServerRuntimeConfig *c, const ServerDomainConfig *configs,
                                uint32_t n, ServerRuntime **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
#if !GOGO_WIDE_IDENTITY
    if (c && c->peer) return SERVER_INVALID;
#endif
    /* The resolve port needs a whole name in and 8 addresses out: smaller
     * per-task caps would refuse every lookup, so refuse the config. */
    if (!c || !configs || !n || n > 256 || (c->local && n != 1) || !c->max_image_bytes || c->blocking_grace_ms < -1 ||
        c->fs_open > SERVER_FS_OPEN_MAX || c->fs_timeout_ms > SERVER_FS_TIMEOUT_MAX ||
        (c->fs_mount_count && !c->fs_mounts) || c->fs_mount_count > 2u * n ||
        (c->fs_mount_count && c->blocking.max_bytes < server_fs_request_cost()) ||
        c->blocking.max_input < SERVER_RESOLVE_NAME_MAX || c->blocking.max_output < SERVER_RESOLVE_ADDRESSES * 4u ||
        c->blocking.max_bytes < server_blocking_task_cost(SERVER_RESOLVE_NAME_MAX, SERVER_RESOLVE_ADDRESSES * 4u) ||
        c->reactor.prefix_bytes != 2 || c->reactor.max_frame_bytes != DIST_FRAME_MAX) return SERVER_INVALID;
    /* Both modes, before any thread or socket exists. */
    if (!cpu_list_empty(&c->io_cpus) && server_cpu_list_check(&c->io_cpus)) return SERVER_INVALID;
    if (c->io_threads > SERVER_IO_THREADS_MAX) return SERVER_INVALID;
    for (uint32_t i = 0; i < SERVER_IO_THREADS_MAX; i++)
        if (!cpu_list_empty(&c->io_shard_cpus[i]) && (i >= (c->io_threads ? c->io_threads : 1) || server_cpu_list_check(&c->io_shard_cpus[i])))
            return SERVER_INVALID;
#if GOGO_WIDE_IDENTITY
    if (c->peer && server_runtime_budget_check(c, configs, n, NULL) != SERVER_OK) return SERVER_INVALID;
#endif
    size_t bytes = 0;
    for (uint32_t i = 0; i < n; i++) {
        const ServerDomainConfig *d = &configs[i];
        if (!d->image || !d->image_bytes || d->image_bytes % 4 || d->image_bytes > c->max_image_bytes - bytes ||
            !d->step_budget || d->step_budget > 4096 || !d->cpu_percent || d->cpu_percent > 100 ||
            d->cpu < -1 || d->numa_node < -1 || d->vm.grant || d->vm.fs_root ||
            d->vm.max_actors > server_domain_max_actors_for(d, c->peer != NULL) ||
            d->setting_count > 128 || (d->setting_count && !d->settings) || (d->arg_count && !d->args)) return SERVER_INVALID;
        bytes += d->image_bytes;
#if GOGO_WIDE_IDENTITY
        /* Peer domains run wide images only; the v1 star (no peer) compact ones. */
        if (server_image_wide(d->image, d->image_bytes) != (c->peer != NULL)) return SERVER_INVALID;
#endif
        for (uint32_t j = 0; j < i; j++) if (configs[j].id == d->id) return SERVER_INVALID;
        for (size_t j = 0; j < d->setting_count; j++) {
            const ServerSetting *s = &d->settings[j];
            if (!s->key || !s->value || !*s->key || strlen(s->key) > 128 || strlen(s->value) > 4096 ||
                !strcmp(s->key, "domain.id") || !strcmp(s->key, "domain.boot") || !strcmp(s->key, "server.clock_us") ||
                (c->peer && (!strcmp(s->key, "peer.id") || !strcmp(s->key, "peer.boot")))) return SERVER_INVALID;
            for (size_t k = 0; k < j; k++) if (!strcmp(d->settings[k].key, s->key)) return SERVER_INVALID;
        }
    }
    /* gogo/fs mounts: a declared domain, /flash or /sd once each, a
     * directory or a backend; then the roots' ownership, mode, nesting. */
    for (uint32_t i = 0; i < c->fs_mount_count; i++) {
        const ServerFsMount *m = &c->fs_mounts[i];
        uint32_t k = 0;
        while (k < n && configs[k].id != m->domain) k++;
        if (k == n || (strcmp(m->prefix, "/flash") && strcmp(m->prefix, "/sd")) || (!m->dir && !m->backend))
            return SERVER_INVALID;
        for (uint32_t j = 0; j < i; j++)
            if (c->fs_mounts[j].domain == m->domain && !strcmp(c->fs_mounts[j].prefix, m->prefix)) return SERVER_INVALID;
    }
    if (server_fs_root_check(c->fs_mounts, c->fs_mount_count, NULL, NULL)) return SERVER_INVALID;
    ServerRuntime *r = calloc(1, sizeof *r);
    if (!r) return SERVER_NOMEM;
    r->clock_base_ns = clock_ns(CLOCK_MONOTONIC);
    if (pthread_mutex_init(&r->mu, NULL)) { free(r); return SERVER_NOMEM; }
    r->config = *c;
    r->config.reactor.allocator = NULL; /* reactor_new copies allocator */
    r->config.fs_mounts = NULL; r->config.fs_mount_count = 0; /* opened below, per domain */
    if (!r->config.fs_open) r->config.fs_open = SERVER_FS_OPEN_DEFAULT;
#if GOGO_WIDE_IDENTITY
    if (c->peer) r->app_drain_ms = c->peer->app_drain_ms ? c->peer->app_drain_ms : 5000;
#endif
    r->domains = calloc(n, sizeof *r->domains);
    if (!r->domains) { pthread_mutex_destroy(&r->mu); free(r); return SERVER_NOMEM; }
    r->count = n;
    ServerResult result = SERVER_NOMEM;
    for (uint32_t i = 0; i < n; i++) {
        Domain *d = &r->domains[i];
        d->runtime = r; d->config = configs[i]; d->index = i;
        d->stats.id = d->config.id; d->stats.boot = 1;
#if GOGO_WIDE_IDENTITY
        d->board = c->peer ? peer_board : board;
#else
        d->board = board;
#endif
        for (uint32_t j = 0; j < c->fs_mount_count; j++) {
            const ServerFsMount *m = &c->fs_mounts[j];
            if (m->domain != d->config.id) continue;
            uint32_t k = d->fs_count++;
            memcpy(d->fs[k].prefix, m->prefix, sizeof d->fs[k].prefix);
            d->fs[k].ro = m->ro;
            if (m->backend) {
                d->fs[k].be = m->backend; d->fs[k].ctx = m->backend_ctx; d->fs[k].at = m->backend_at;
            } else {
                int err;
                FsDir *dir = fs_dir_open(&fs_host, NULL, m->dir, m->quota, &err);
                if (!dir) { result = err == GOGO_ENOMEM ? SERVER_NOMEM : SERVER_INVALID; goto fail; }
                r->fs_dirs[r->fs_dir_count++] = dir;
                d->fs[k].be = fs_dir_vfs(dir); d->fs[k].ctx = dir; d->fs[k].at = fs_dir_at();
            }
            d->vm_mounts[k] = (VmMount){ .prefix = d->fs[k].prefix };
            d->mount_list[k] = &d->vm_mounts[k];
        }
        d->board.mounts = d->fs_count ? d->mount_list : NULL;
        if (c->local) {
            /* /flash and /sd always (a Linux board: /flash only), mounted or
             * not; the local ports beside the domain's. */
            static const VmMount unmounted[2] = { { .prefix = "/flash" }, { .prefix = "/sd" } };
            const uint32_t mount_cap = sizeof d->mount_list / sizeof *d->mount_list;
            const uint32_t port_cap = sizeof d->local_ports / sizeof *d->local_ports;
            uint32_t k = d->fs_count;
            for (uint32_t m = 0; m < (c->local->flash_only ? 1u : 2u); m++) {
                bool have = false;
                for (uint32_t j = 0; j < d->fs_count; j++) have |= !strcmp(d->fs[j].prefix, unmounted[m].prefix);
                if (have) continue;
                if (k + 1 >= mount_cap) { result = SERVER_INVALID; goto fail; }
                d->mount_list[k++] = &unmounted[m];
            }
            d->mount_list[k] = NULL;
            d->board.mounts = d->mount_list;
            uint32_t p = 0; /* the domain's drivers, then the local ones, then NULL: all must fit */
            for (const PortDriver *const *q = d->board.ports; *q; q++) {
                if (p + 1 >= port_cap) { result = SERVER_INVALID; goto fail; }
                d->local_ports[p++] = *q;
            }
            for (const PortDriver *const *q = c->local->ports; *q; q++) {
                if (p + 1 >= port_cap) { result = SERVER_INVALID; goto fail; }
                d->local_ports[p++] = *q;
            }
            d->local_ports[p] = NULL;
            d->board.ports = d->local_ports;
        }
        d->image = malloc(d->config.image_bytes);
        if (!d->image) goto fail;
        memcpy(d->image, d->config.image, d->config.image_bytes);
        d->config.image = d->image;
        d->settings = calloc(d->config.setting_count + 1, sizeof *d->settings);
        if (!d->settings) goto fail;
        for (size_t j = 0; j < d->config.setting_count; j++) {
            d->settings[j].key = strdup(configs[i].settings[j].key);
            d->settings[j].value = strdup(configs[i].settings[j].value);
            if (!d->settings[j].key || !d->settings[j].value) goto fail;
        }
        d->config.settings = d->settings;
        ServerInboxLimits limits = { .generation = 1, .max_items = 1, .max_bytes = server_message_cost(1),
            .max_payload = 1, .max_producers = 1 };
        result = server_inbox_new(&limits, NULL, &d->control);
        if (result != SERVER_OK) goto fail;
        result = SERVER_NOMEM;
    }
#if GOGO_WIDE_IDENTITY
    if (c->peer) {
        uint32_t ids[256];
        for (uint32_t i = 0; i < n; i++) ids[i] = configs[i].id;
        ServerBudgetLimits process = server_budget_config_process(&c->budget);
        result = server_budget_new(NULL, "process", &process, &r->budget);
        if (result == SERVER_OK) result = server_peer_bridge_new(c->peer, &c->reactor, &c->budget, r->budget, ids, n,
            c->io_threads ? c->io_threads : 1, &r->peer);
        if (result == SERVER_OK && c->local) server_peer_bridge_passive(r->peer);
    } else
#endif
    result = server_reactor_new(&c->reactor, &r->reactor);
    r->config.peer = NULL;
    if (result != SERVER_OK) goto fail;
    if (r->reactor) {
        pthread_t io;
        if (server_reactor_thread(r->reactor, &io) && pin_thread(io, &c->io_cpus)) { result = SERVER_INVALID; goto fail; }
    }
    ServerBlockingConfig blocking = c->blocking;
    memset(blocking.ops, 0, sizeof blocking.ops);
    blocking.ops[SERVER_RESOLVE_OP] = (ServerBlockingOp){ .fn = server_resolve_op, .ctx = (void *)c->resolve };
    blocking.ops[SERVER_FS_OP] = (ServerBlockingOp){ .fn = server_fs_op, .release = server_fs_release };
    if (c->fs_mount_count) {
        /* A 64 KiB fs piece behind its request header (vfs.h VFS_CHUNK). */
        blocking.max_input = blocking.max_output = SERVER_BLOCKING_MAX_IO;
        r->config.blocking.max_input = r->config.blocking.max_output = SERVER_BLOCKING_MAX_IO;
    }
    if (r->budget) {
        /* The pool's tasks are host buffers of the process: a "blocking"
         * node charged through the pool's hook. Its limits are the pool's
         * own bounds (bytes; every outstanding task), which the pool checks
         * first and attributes to this node; the process cap may refuse. */
        ServerBudgetLimits limits = { .bytes = blocking.max_bytes,
            .items = (size_t)n * blocking.client_tasks * (c->fs_mount_count ? 2u : 1u) + blocking.threads };
        result = server_budget_new(r->budget, "blocking", &limits, &r->blocking_budget);
        if (result != SERVER_OK) goto fail;
        blocking.budget_ctx = r->blocking_budget;
        blocking.charge = blocking_charge; blocking.uncharge = blocking_uncharge; blocking.refused = blocking_refused;
        if (c->fs_mount_count) {
            /* ReadFile and ReadDir results gathered between pieces: host
             * memory under the process cap only. */
            ServerBudgetLimits fs = { .bytes = SERVER_BUDGET_UNLIMITED, .items = SERVER_BUDGET_UNLIMITED };
            result = server_budget_new(r->budget, "fs", &fs, &r->fs_budget);
            if (result != SERVER_OK) goto fail;
        }
    }
    /* Pool threads inherit this mask: process signals stay with the caller. */
    sigset_t mask;
    if (server_thread_signals_block(&mask)) { result = SERVER_IO; goto fail; }
    result = server_blocking_new(&blocking, &r->blocking);
    if (pthread_sigmask(SIG_SETMASK, &mask, NULL) && result == SERVER_OK) result = SERVER_IO;
    if (result != SERVER_OK) goto fail;
    *out = r;
    return SERVER_OK;
fail:
    server_runtime_free(r);
    return result;
}

static void start_domain(Domain *d) {
    state(d, SERVER_DOMAIN_STARTING);
    int err = server_thread_create(&d->thread, run_domain, d);
    d->started = !err;
    if (err) {
        pthread_mutex_lock(&d->runtime->mu);
        d->stats.error = -GOGO_E_IO;
        d->stats.placement_errno = err;
        state(d, SERVER_DOMAIN_FAILED);
        pthread_mutex_unlock(&d->runtime->mu);
    }
}
ServerResult server_runtime_start(ServerRuntime *r) {
    pthread_mutex_lock(&r->mu);
    ServerResult result = r->stopping ? SERVER_CLOSED : r->started ? SERVER_BUSY : SERVER_OK;
    if (result == SERVER_OK) r->started = true;
    pthread_mutex_unlock(&r->mu);
#if GOGO_WIDE_IDENTITY
    if (result == SERVER_OK && r->peer) result = server_peer_bridge_start(r->peer);
    /* Each I/O shard on its own list, or on the common one (design §7.7). */
    for (uint32_t i = 0; result == SERVER_OK && r->peer && i < server_peer_bridge_shards(r->peer); i++) {
        pthread_t io; const ServerCpuList *l = &r->config.io_shard_cpus[i];
        if (cpu_list_empty(l)) l = &r->config.io_cpus;
        if (server_peer_bridge_shard_thread(r->peer, i, &io) && pin_thread(io, l)) result = SERVER_INVALID;
    }
#endif
    if (result == SERVER_OK) for (uint32_t i = 0; i < r->count; i++) start_domain(&r->domains[i]);
    return result;
}
ServerResult server_runtime_restart(ServerRuntime *r, uint32_t index) {
    if (index >= r->count) return SERVER_INVALID;
    Domain *d = &r->domains[index];
    pthread_mutex_lock(&r->mu);
    ServerResult result = r->stopping || r->app_draining ? SERVER_CLOSED : !server_domain_terminal(domain_state(d)) ? SERVER_BUSY :
        d->stats.boot == UINT64_MAX ? SERVER_FULL : SERVER_OK;
    pthread_mutex_unlock(&r->mu);
    if (result != SERVER_OK) return result;
    if (d->started) { pthread_join(d->thread, NULL); d->started = false; }
    pthread_mutex_lock(&r->mu);
    uint64_t boot = d->stats.boot + 1;
    d->stats = (ServerDomainStats){ .id = d->config.id, .boot = boot };
    LIVE_SET(d->live.state, SERVER_DOMAIN_NEW); LIVE_SET(d->live.step_calls, 0); LIVE_SET(d->live.last_step_ns, 0);
    LIVE_SET(d->live.cpu_ns, 0); LIVE_SET(d->live.probe_ack, 0); LIVE_SET(d->live.mem_used, 0); LIVE_SET(d->live.mem_peak, 0);
    __atomic_store_n(&d->stop, false, __ATOMIC_SEQ_CST); __atomic_store_n(&d->drain, false, __ATOMIC_SEQ_CST);
    __atomic_store_n(&d->probe, 0, __ATOMIC_SEQ_CST); d->quiesced = false; d->drain_deadline = 0;
    pthread_mutex_unlock(&r->mu);
    d->main_failed = false; d->error_length = 0;
    start_domain(d);
    return SERVER_OK;
}
void server_runtime_join(ServerRuntime *r) {
    for (uint32_t i = 0; i < r->count; i++) {
        Domain *d = &r->domains[i];
        if (d->started) { pthread_join(d->thread, NULL); d->started = false; }
    }
#if GOGO_WIDE_IDENTITY
    pthread_mutex_lock(&r->mu); bool stopping = r->stopping; pthread_mutex_unlock(&r->mu);
    if (stopping) server_peer_bridge_join(r->peer);
#endif
}
#if GOGO_WIDE_IDENTITY
static uint64_t deadline_after(uint32_t ms) {
    uint64_t now = h_now(NULL);
    return now > UINT64_MAX - ms ? UINT64_MAX : now + ms;
}
#endif
void server_runtime_stop(ServerRuntime *r) {
#if GOGO_WIDE_IDENTITY
    if (r->peer) {
        pthread_mutex_lock(&r->mu);
        bool begin = r->started && !r->stopping && !r->app_draining, draining = r->app_draining && !r->stopping;
        if (begin) {
            r->app_draining = true; r->app_deadline = deadline_after(r->app_drain_ms);
            for (uint32_t i = 0; i < r->count; i++) {
                Domain *d = &r->domains[i];
                if (!d->drain || r->app_deadline < d->drain_deadline) d->drain_deadline = r->app_deadline;
                __atomic_store_n(&d->drain, true, __ATOMIC_SEQ_CST);
                if (d->control) server_inbox_wake(d->control);
            }
        }
        uint64_t deadline = r->app_deadline;
        pthread_mutex_unlock(&r->mu);
        /* With no joined participant nothing can delay the stop: freeze the
         * transport now, preserving the transport-only shutdown path. */
        if (begin && server_peer_bridge_drain_all(r->peer, deadline)) { app_drain_check(r); return; }
        if (draining) { app_drain_check(r); return; }
        /* Freeze admitted source instances before any worker can detach. */
        runtime_halt(r);
        return;
    }
#endif
    pthread_mutex_lock(&r->mu);
    __atomic_store_n(&r->stopping, true, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < r->count; i++) if (r->domains[i].control) server_inbox_wake(r->domains[i].control);
    pthread_mutex_unlock(&r->mu);
}
ServerResult server_domain_drain(ServerRuntime *r, uint32_t index, uint64_t boot, uint32_t ms) {
#if GOGO_WIDE_IDENTITY
    if (!r->peer || index >= r->count) return SERVER_INVALID;
    pthread_mutex_lock(&r->mu);
    Domain *d = &r->domains[index];
    ServerResult result = d->stats.boot != boot ? SERVER_STALE :
        r->stopping || r->app_draining || server_domain_terminal(domain_state(d)) ? SERVER_CLOSED : SERVER_OK;
    if (result == SERVER_OK) {
        uint64_t deadline = deadline_after(ms ? ms : r->app_drain_ms);
        if (!d->drain || deadline < d->drain_deadline) d->drain_deadline = deadline;
        __atomic_store_n(&d->drain, true, __ATOMIC_SEQ_CST); server_inbox_wake(d->control);
    }
    pthread_mutex_unlock(&r->mu);
    return result;
#else
    (void)r; (void)index; (void)boot; (void)ms; return SERVER_INVALID;
#endif
}
ServerResult server_domain_stop(ServerRuntime *r, uint32_t index, uint64_t boot) {
    if (index >= r->count) return SERVER_INVALID;
    pthread_mutex_lock(&r->mu);
    Domain *d = &r->domains[index];
    ServerResult result = d->stats.boot == boot ? SERVER_OK : SERVER_STALE;
    if (result == SERVER_OK) { __atomic_store_n(&d->stop, true, __ATOMIC_SEQ_CST); server_inbox_wake(d->control); }
    pthread_mutex_unlock(&r->mu);
    return result;
}
ServerResult server_domain_probe(ServerRuntime *r, uint32_t index, uint64_t boot, uint64_t *serial) {
    if (index >= r->count || !serial) return SERVER_INVALID;
    pthread_mutex_lock(&r->mu);
    Domain *d = &r->domains[index];
    ServerResult result = d->stats.boot != boot ? SERVER_STALE :
        r->stopping || server_domain_terminal(domain_state(d)) ? SERVER_CLOSED : d->probe == UINT64_MAX ? SERVER_FULL : SERVER_OK;
    if (result == SERVER_OK) { *serial = d->probe+1; __atomic_store_n(&d->probe, *serial, __ATOMIC_SEQ_CST); server_inbox_wake(d->control); }
    pthread_mutex_unlock(&r->mu);
    return result;
}
ServerResult server_domain_stats(ServerRuntime *r, uint32_t index, ServerDomainStats *stats) {
    if (index >= r->count || !stats) return SERVER_INVALID;
    Domain *d = &r->domains[index];
    pthread_mutex_lock(&r->mu); *stats = d->stats;
    stats->state = LIVE_GET(d->live.state); stats->step_calls = LIVE_GET(d->live.step_calls);
    stats->last_step_ns = LIVE_GET(d->live.last_step_ns); stats->cpu_ns = LIVE_GET(d->live.cpu_ns);
    stats->probe_ack = LIVE_GET(d->live.probe_ack); stats->mem_used = LIVE_GET(d->live.mem_used);
    stats->mem_peak = LIVE_GET(d->live.mem_peak);
    pthread_mutex_unlock(&r->mu);
    return SERVER_OK;
}
ServerResult server_runtime_io_probe(ServerRuntime *r, uint64_t *serial) {
#if GOGO_WIDE_IDENTITY
    if (r->peer) return server_peer_bridge_probe(r->peer, serial);
#endif
    return server_reactor_probe(r->reactor, serial);
}
void server_runtime_blocking_stats(ServerRuntime *r, ServerBlockingStats *stats) {
    server_blocking_stats(r->blocking, stats);
}
bool server_domain_fs_stats(ServerRuntime *r, uint32_t index, VfsAsyncStats *stats) {
    if (!r || index >= r->count || !stats || !r->domains[index].fs_count) return false;
    vfs_async_stats_read(&r->domains[index].fs_stats, stats);
    return true;
}
void server_runtime_io_stats(ServerRuntime *r, ServerReactorStats *stats) {
#if GOGO_WIDE_IDENTITY
    if (r->peer) { server_peer_bridge_stats(r->peer, stats); return; }
#endif
    server_reactor_stats(r->reactor, stats);
}
uint32_t server_runtime_io_shards(ServerRuntime *r) {
#if GOGO_WIDE_IDENTITY
    if (r->peer) return server_peer_bridge_shards(r->peer);
#endif
    (void)r; return 1;
}
bool server_runtime_io_shard_stats(ServerRuntime *r, uint32_t shard, ServerPeerShardStats *stats) {
#if GOGO_WIDE_IDENTITY
    if (r->peer && stats && shard < server_peer_bridge_shards(r->peer)) { server_peer_bridge_shard_stats(r->peer, shard, stats); return true; }
#endif
    (void)r; (void)shard; (void)stats; return false;
}
#if GOGO_WIDE_IDENTITY
bool server_runtime_peer_stats(ServerRuntime *r, ServerPeerNetworkStats *stats) {
    if (!r->peer || !stats) return false;
    server_peer_bridge_network_stats(r->peer, stats); return true;
}
size_t server_local_provides(const ServerLocalPorts *local, const char **out, size_t cap) {
    size_t n = 0;
#if GOGO_WIDE_IDENTITY
    const PortDriver *const *own = peer_ports; /* local mode is a peer domain (server_main.c) */
#else
    const PortDriver *const *own = ports;
#endif
    for (const PortDriver *const *q = own; *q; q++, n++) if (n < cap) out[n] = (*q)->name;
    for (const PortDriver *const *q = local->ports; *q; q++, n++) if (n < cap) out[n] = (*q)->name;
    if (n < cap) out[n] = "/flash";
    n++;
    if (!local->flash_only) { if (n < cap) out[n] = "/sd"; n++; }
#if GOGO_FLOAT
    if (n < cap) out[n] = PORT_REQ_FLOAT;
    n++;
#endif
    return n;
}

bool server_runtime_local_stats(ServerRuntime *r, ServerLocalStats *stats) {
    if (!r->peer || !stats) return false;
    server_peer_bridge_local_stats(r->peer, stats); return true;
}
bool server_runtime_budget_next(ServerRuntime *r, uint32_t *cursor, ServerBudgetStats *stats) {
    return r && server_budget_next(r->budget, cursor, stats);
}
bool server_runtime_budget_refusal(ServerRuntime *r, ServerBudgetRefusal *refusal) {
    return r && server_budget_last_refusal(r->budget, refusal);
}
ServerBudget *server_runtime_budget(ServerRuntime *r) { return r ? r->budget : NULL; }
bool server_runtime_peer_queue_stats(ServerRuntime *r, ServerPeerQueueStats *stats) {
    if (!r->peer || !stats) return false;
    server_peer_bridge_queue_stats(r->peer, stats); return true;
}
bool server_runtime_peer_drain_stats(ServerRuntime *r, ServerPeerDrainStats *stats) {
    if (!r->peer || !stats) return false;
    server_peer_bridge_drain_stats(r->peer, stats);
    pthread_mutex_lock(&r->mu);
    stats->app_started = r->app_draining; stats->app_deadline_ms = r->app_deadline;
    for (uint32_t i = 0; r->app_draining && i < r->count; i++) {
        const ServerDomainStats *s = &r->domains[i].stats;
        if (s->drain_timed_out) stats->app_timed_out = true;
        stats->app_pending += s->drain_pending;
    }
    pthread_mutex_unlock(&r->mu);
    return true;
}
bool server_runtime_peer_event_stats(ServerRuntime *r, ServerPeerEventStats *stats) {
    if (!r->peer || !stats) return false;
    server_peer_bridge_event_stats(r->peer, stats); return true;
}
bool server_runtime_peer_domain_next(ServerRuntime *r, uint32_t *cursor, ServerPeerDomainInfo *out) {
    return r->peer && cursor && out && server_peer_bridge_domain_next(r->peer, cursor, out);
}
bool server_runtime_peer_diag_next(ServerRuntime *r, uint32_t *cursor, ServerPeerDiag *out) {
    return r->peer && cursor && out && server_peer_bridge_diag_next(r->peer, cursor, out);
}
bool server_runtime_peer_name_next(ServerRuntime *r, uint32_t *cursor, ServerPeerNameInfo *out) {
    return r->peer && cursor && out && server_peer_bridge_name_next(r->peer, cursor, out);
}
int server_runtime_peer_resolve(ServerRuntime *r, const char *name, uint32_t domain,
                                bool ready, ServerPeerDomainInfo *out) {
    return r->peer ? server_peer_bridge_resolve(r->peer, name, domain, ready, out) : GOGO_E_UNSUPPORTED;
}
#endif
void server_runtime_free(ServerRuntime *r) {
    if (!r) return;
    server_runtime_stop(r);
    server_runtime_join(r);
#if GOGO_WIDE_IDENTITY
    server_peer_bridge_free(r->peer);
#endif
    server_reactor_free(r->reactor);
    /* Workers are joined: every pool client is closed. Running host
     * operations get the grace period; stragglers are detached, never
     * cancelled, and cannot publish to any domain. */
    (void)server_blocking_free(r->blocking, r->config.blocking_grace_ms);
    server_budget_free(r->blocking_budget); /* settled by the pool's free */
    server_budget_free(r->fs_budget);
    /* A pool thread still stuck in a file request (detached) may yet use
     * its directory: then the directories stay open, as the op contexts
     * do (blocking.h). */
    if (!server_blocking_detached()) for (uint32_t i = 0; i < r->fs_dir_count; i++) fs_dir_close(r->fs_dirs[i]);
    server_budget_free(r->budget); /* aborts if any host buffer charge leaked */
    for (uint32_t i = 0; i < r->count; i++) {
        Domain *d = &r->domains[i];
        server_inbox_free(d->control);
        if (d->settings) for (size_t j = 0; j < d->config.setting_count; j++) {
            free((void *)d->settings[j].key); free((void *)d->settings[j].value);
        }
        free(d->settings); free(d->image);
    }
    free(r->domains);
    pthread_mutex_destroy(&r->mu);
    free(r);
}
