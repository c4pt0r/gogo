/* Explicit fixed-domain host. Does not reuse the single-board CLI globals. */
#define _POSIX_C_SOURCE 200809L
#include "../../runtime/server/worker.h"
#if GOGO_WIDE_IDENTITY
#include "../../runtime/server/peer_config.h"
#include "../../runtime/server/peer_host.h"
#include "../../runtime/server/peer_network.h"
#include "../../runtime/server/peer_bridge.h"
#endif
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAX_DOMAINS = 256, MAX_SETTINGS = 128, MAX_IMAGE = 16 * 1024 * 1024, MAX_MOUNTS = 2 * MAX_DOMAINS };
typedef struct Entry {
    ServerDomainConfig config;
    ServerSetting settings[MAX_SETTINGS];
    const char *path;
    char lines[2][4096];
    size_t used[2];
} Entry;
typedef struct Output { pthread_mutex_t mu; Entry *entries; uint32_t count; } Output;
static volatile sig_atomic_t interrupted, rebuild_requested, rebuild_one_requested;
static void on_signal(int signal) {
    if (signal == SIGHUP) rebuild_requested = 1;
    else if (signal == SIGUSR1) rebuild_one_requested = 1;
    else interrupted = 1;
}
static uint64_t now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
#if GOGO_WIDE_IDENTITY
#define MAX_ACTORS_TEXT "64512, which the 1024 ports leave of 65536 PIDs"
#else
#define MAX_ACTORS_TEXT "61440, below the node links' remote PIDs"
#endif
static void usage(FILE *out) {
#if GOGO_WIDE_IDENTITY
    fputs("Usage: gogopeer --peer-config FILE --domain ID:IMAGE.ggb [...]\n"
          "       gogopeer --init-peer-id /absolute/state-directory\n"
          "Wide identity images; static authenticated peers; one socket per peer.\n"
          "At most 32 domains per process.\n", out);
#if GOGO_PEER_TLS
    fputs("Security: mutual-tls (TLS 1.3) or explicit experimental-hmac.\n", out);
#else
    fputs("Security: experimental-hmac, no encryption. Build peer-server-tls for mTLS.\n", out);
#endif
#else
    fputs("Usage: gogoserver --domain ID:IMAGE.ggb [--domain ID:IMAGE.ggb ...]\n", out);
#endif
    fputs("  --workers N              Must equal the number of explicit domains\n"
          "  --config ID:FILE         Per-domain key=value configuration (max 128 keys)\n"
          "  --set ID:KEY=VALUE       Per-domain configuration value\n"
          "  --cpu-limit ID:PERCENT   CPU time budget, 1..100% of one core (default 100)\n"
          "  --cpu ID:CPU             Explicit Linux CPU affinity\n"
          "  --numa ID:NODE           Linux node CPU affinity; first-touch VM memory\n"
          "  --budget N               Scheduler passes per control check, 1..4096 (default 32)\n"
          "  --memory-mb N            VM memory limit per domain (default 64)\n"
          "  --max-actors N           Live actors per domain (default 16384; at most\n"
          "                           " MAX_ACTORS_TEXT ")\n"
          "  --blocking-threads N     Host threads for blocking work (resolve port, gogo/fs), 1..64 (default 4)\n"
          "  --blocking-queue N       Blocking tasks waiting for a thread, 1..65536 (default 256)\n"
          "  --blocking-bytes N       Bytes held by blocking tasks (the \"blocking\" budget node; default 1048576)\n"
          "  --stats-ms N             Report domain and I/O probes every N ms\n"
          "  --fs ID:/flash=DIR[,quota=BYTES][,ro]\n"
          "                           Serve host directory DIR as /flash (or /sd) of domain ID\n"
          "                           (gogo/fs; owned by this user, not group/other writable,\n"
          "                           roots never nested; quota takes k/m/g; ro: writes Refused)\n"
          "  --limit fs-open=N        Files open at once per domain, 1..4096 (default 64)\n"
          "  --limit fs-timeout-ms=N  A gogo/fs call not done after N ms is Timeout (default 0: none)\n"
          "  --print-limits           Print the effective limits and exit\n", out);
#if GOGO_WIDE_IDENTITY
    fputs("  --peer-diag MODE         With --stats-ms: conflicts (default) or all\n"
          "                           peer candidate/member/pending/decision entries\n"
          "  --limit KEY=VALUE        Host buffer capacity (repeatable; k/m/g suffixes):\n"
          "                           process-bytes process-control-bytes total-bytes\n"
          "                           domain-rx-items domain-rx-bytes bridge-tx-items\n"
          "                           bridge-tx-bytes channel-items channel-bytes\n"
          "                           net-rx-items net-rx-bytes net-tx-items net-tx-bytes\n"
          "                           connection-tx-bytes tls-connection-bytes\n"
          "                           max-calls max-watches (and fs-open fs-timeout-ms)\n"
          "  --rebuild-on-usr1 ID     SIGUSR1 rebuilds only domain ID (as SIGHUP does each domain)\n", out);
#endif
    fputs("  --help                   Show this help\n"
          "One owner thread per domain; each image runs its own main.\n"
          "SIGINT/SIGTERM stops all domains.\n", out);
#if GOGO_WIDE_IDENTITY
    fputs("SIGINT/SIGTERM first drains applications (app-drain-ms), then the transport.\n"
          "SIGHUP rebuilds running domains one at a time: drain, restart with a new boot,\n"
          "then wait up to app-drain-ms for it to be Ready before the next one.\n", out);
#endif
}
static bool number(const char *s, uint64_t max, uint64_t *value) {
    if (!*s || *s < '0' || *s > '9') return false;
    errno = 0; char *end;
    unsigned long long n = strtoull(s, &end, 10);
    if (errno || *end || n > max) return false;
    *value = n; return true;
}
static bool domain_arg(const char *s, uint32_t *id, const char **rest) {
    const char *sep = strchr(s, ':');
    if (!sep || sep == s || sep - s > 10 || !sep[1]) return false;
    char text[11]; memcpy(text, s, (size_t)(sep - s)); text[sep - s] = 0;
    uint64_t value;
    if (!number(text, UINT32_MAX, &value)) return false;
    *id = (uint32_t)value; *rest = sep + 1;
    return true;
}
static Entry *find(Entry *entries, uint32_t count, uint32_t id) {
    for (uint32_t i = 0; i < count; i++) if (entries[i].config.id == id) return &entries[i];
    return NULL;
}
static bool setting(Entry *entry, const char *text) {
    const char *eq = strchr(text, '=');
    size_t n = entry->config.setting_count;
    if (!eq || eq == text || eq - text > 128 || strlen(eq + 1) > 4096 || n == MAX_SETTINGS) return false;
    char *key = strndup(text, (size_t)(eq - text)), *value = strdup(eq + 1);
    if (!key || !value) { free(key); free(value); return false; }
    entry->settings[n] = (ServerSetting){ key, value };
    entry->config.setting_count++;
    return true;
}
static bool config_file(Entry *entry, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[4352]; bool ok = true;
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        if (n == sizeof line - 1 && line[n - 1] != '\n') { ok = false; break; }
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        if (!setting(entry, line)) { ok = false; break; }
    }
    if (ferror(f)) ok = false;
    fclose(f); return ok;
}
static bool read_image(Entry *e) {
    FILE *f = fopen(e->path, "rb");
    if (!f) return false;
    bool ok = false;
    if (fseek(f, 0, SEEK_END)) goto end;
    long n = ftell(f);
    if (n <= 0 || n > MAX_IMAGE || n % 4 || fseek(f, 0, SEEK_SET)) goto end;
    void *data = malloc((size_t)n);
    if (!data) goto end;
    if (fread(data, 1, (size_t)n, f) != (size_t)n) { free(data); goto end; }
    e->config.image = data; e->config.image_bytes = (size_t)n;
    ok = true;
end:
    fclose(f); return ok;
}
static void output(void *ctx, uint32_t id, uint64_t boot, int stream, const char *data, size_t n) {
    Output *o = ctx;
    Entry *e = find(o->entries, o->count, id);
    if (!e) return;
    unsigned s = stream == 2 ? 1 : 0;
    FILE *out = s ? stderr : stdout;
    for (size_t i = 0; i < n; i++) {
        e->lines[s][e->used[s]++] = data[i];
        if (data[i] == '\n' || e->used[s] == sizeof e->lines[s]) {
            pthread_mutex_lock(&o->mu); clearerr(out);
            fprintf(out, "[domain %u/%llu] ", id, (unsigned long long)boot);
            fwrite(e->lines[s], 1, e->used[s], out);
            if (data[i] != '\n') fputc('\n', out);
            fflush(out);
            pthread_mutex_unlock(&o->mu);
            e->used[s] = 0;
        }
    }
}
#if GOGO_WIDE_IDENTITY
static void size_text(size_t v, char out[24]) {
    if (v == SERVER_BUDGET_UNLIMITED) strcpy(out, "unlimited");
    else snprintf(out, 24, "%zu", v);
}
static void report_budget(ServerRuntime *runtime) {
    uint32_t cursor = 0; ServerBudgetStats b;
    while (server_runtime_budget_next(runtime, &cursor, &b)) {
        char limit[24], items[24]; size_text(b.limits.bytes, limit); size_text(b.limits.items, items);
        fprintf(stderr, "server budget node=%s parent=%s used=%zu peak=%zu limit=%s control=%zu items=%zu peak_items=%zu item_limit=%s refused_data=%llu refused_control=%llu\n",
            b.name, b.parent[0] ? b.parent : "-", b.used_bytes, b.peak_bytes, limit, b.limits.control_bytes,
            b.used_items, b.peak_items, items, (unsigned long long)b.refused_data, (unsigned long long)b.refused_control);
    }
    ServerBudgetRefusal r;
    if (server_runtime_budget_refusal(runtime, &r))
        fprintf(stderr, "server budget_refusal node=%s class=%s bytes=%zu refusals=%llu\n",
            r.node, server_budget_class_name(r.budget_class), r.bytes, (unsigned long long)r.serial);
}
#endif
#if GOGO_WIDE_IDENTITY
/* The current boot of a local domain is running and business-Ready. */
static bool domain_ready(ServerRuntime *runtime, uint32_t id, uint64_t boot) {
    uint32_t cursor = 0; ServerPeerDomainInfo d;
    while (server_runtime_peer_domain_next(runtime, &cursor, &d))
        if (d.local && d.identity.domain_id == id && d.identity.domain_boot == boot) return d.business_ready && !d.draining;
    return false;
}
#endif
static void report(Output *o, const ServerDomainStats *s) {
    pthread_mutex_lock(&o->mu);
    clearerr(stderr); /* a failed earlier write must not suppress this one */
    fprintf(stderr, "server domain=%u boot=%llu state=%s error=%d placement_errno=%d steps=%llu cpu_ns=%llu probe_ack=%llu mem_peak=%llu lifecycle=%s drain_timeout=%u drain_pending=%u\n",
        s->id, (unsigned long long)s->boot, server_domain_state_name(s->state), s->error, s->placement_errno,
        (unsigned long long)s->step_calls, (unsigned long long)s->cpu_ns, (unsigned long long)s->probe_ack,
        (unsigned long long)s->mem_peak, server_lifecycle_name(s->lifecycle), s->drain_timed_out, s->drain_pending);
    pthread_mutex_unlock(&o->mu);
}

int main(int argc, char **argv) {
    int result = 2;
    uint32_t count = 0;
    uint64_t workers = 0, budget = 32, memory_mb = 64, max_actors = 0, stats_ms = 0, blocking_threads = 0, blocking_queue = 0, blocking_bytes = 0;
    uint64_t fs_open = SERVER_FS_OPEN_DEFAULT, fs_timeout_ms = 0;
    ServerFsMount mounts[MAX_MOUNTS]; char *mount_dirs[MAX_MOUNTS]; uint32_t mount_count = 0;
    bool print_limits = false;
#if GOGO_WIDE_IDENTITY
    const char *peer_path = NULL;
    bool peer_diag_all = false;
    ServerPeerConfig peer;
    ServerBudgetConfig limits; server_budget_config_defaults(&limits);
    bool rebuild_one = false; uint32_t rebuild_one_id = 0;
    if (argc == 3 && !strcmp(argv[1], "--init-peer-id")) {
        Peer128 id; ServerPeerError error;
        if (server_peer_identity_init(argv[2], &id, &error) != SERVER_OK) {
            fprintf(stderr, "gogopeer: identity initialization failed: field=%s errno=%d\n",
                error.field ? error.field : "identity", error.system_errno); return 1;
        }
        char text[33]; server_peer_id_format(&id, text); puts(text); return 0;
    }
#endif
    if (argc < 2 || argc > 1024) { usage(stderr); return 2; }
    Entry *entries = calloc(MAX_DOMAINS, sizeof *entries);
    if (!entries) return 1;
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i];
        if (!strcmp(option, "--help")) { usage(stdout); result = 0; goto cleanup; }
        if (!strcmp(option, "--print-limits")) { print_limits = true; continue; }
        if (i + 1 == argc) { fprintf(stderr, "gogoserver: missing value for %s\n", option); goto cleanup; }
        const char *value = argv[++i];
        if (!strcmp(option, "--fs")) {
            const char *why;
            if (mount_count == MAX_MOUNTS || !server_fs_mount_parse(value, &mounts[mount_count], &why)) {
                fprintf(stderr, "gogoserver: invalid --fs %s (%s)\n", value, mount_count == MAX_MOUNTS ? "too many" : why);
                goto cleanup;
            }
            const char *dir = mounts[mount_count].dir;
            if (!(mount_dirs[mount_count] = strndup(dir, strcspn(dir, ",")))) { result = 1; goto cleanup; }
            mounts[mount_count].dir = mount_dirs[mount_count];
            mount_count++;
            continue;
        }
        if (!strcmp(option, "--limit") && (!strncmp(value, "fs-open=", 8) || !strncmp(value, "fs-timeout-ms=", 14))) {
            bool open = value[3] == 'o';
            if (!number(value + (open ? 8 : 14), open ? SERVER_FS_OPEN_MAX : SERVER_FS_TIMEOUT_MAX, open ? &fs_open : &fs_timeout_ms) ||
                (open && !fs_open)) {
                fprintf(stderr, "gogoserver: invalid --limit %s (fs-open 1..%u, fs-timeout-ms 0..%u)\n", value,
                        SERVER_FS_OPEN_MAX, SERVER_FS_TIMEOUT_MAX);
                goto cleanup;
            }
            continue;
        }
#if GOGO_WIDE_IDENTITY
        if (!strcmp(option, "--peer-config")) {
            if (peer_path) goto bad;
            peer_path = value;
        } else if (!strcmp(option, "--limit")) {
            const char *field;
            if (server_budget_config_set(&limits, value, &field) != SERVER_OK) {
                fprintf(stderr, "gogopeer: invalid --limit %s (key %s)\n", value, field); goto cleanup;
            }
        } else if (!strcmp(option, "--rebuild-on-usr1")) {
            uint64_t id;
            if (rebuild_one || !number(value, UINT32_MAX, &id)) goto bad;
            rebuild_one = true; rebuild_one_id = (uint32_t)id;
        } else if (!strcmp(option, "--peer-diag")) {
            if (!strcmp(value, "all")) peer_diag_all = true;
            else if (strcmp(value, "conflicts")) goto bad;
        } else
#endif
        if (!strcmp(option, "--domain")) {
            uint32_t id; const char *path;
            if (!domain_arg(value, &id, &path) || count == MAX_DOMAINS || find(entries, count, id)) goto bad;
            Entry *e = &entries[count++]; server_domain_defaults(&e->config);
            e->config.id = id; e->config.settings = e->settings; e->path = path;
        } else if (!strcmp(option, "--workers")) {
            if (!number(value, MAX_DOMAINS, &workers) || !workers) goto bad;
        } else if (!strcmp(option, "--budget")) {
            if (!number(value, 4096, &budget) || !budget) goto bad;
        } else if (!strcmp(option, "--memory-mb")) {
            if (!number(value, 1048576, &memory_mb) || !memory_mb) goto bad;
        } else if (!strcmp(option, "--max-actors")) {
            if (!number(value, UINT32_MAX, &max_actors) || !max_actors) goto bad;
        } else if (!strcmp(option, "--blocking-threads")) {
            if (!number(value, SERVER_BLOCKING_MAX_THREADS, &blocking_threads) || !blocking_threads) goto bad;
        } else if (!strcmp(option, "--blocking-queue")) {
            if (!number(value, 65536, &blocking_queue) || !blocking_queue) goto bad;
        } else if (!strcmp(option, "--blocking-bytes")) {
            if (!number(value, SIZE_MAX, &blocking_bytes) || !blocking_bytes) goto bad;
        } else if (!strcmp(option, "--stats-ms")) {
            if (!number(value, 60000, &stats_ms) || !stats_ms) goto bad;
        } else if (strcmp(option, "--set") && strcmp(option, "--config") && strcmp(option, "--cpu-limit") &&
                   strcmp(option, "--cpu") && strcmp(option, "--numa")) goto bad;
        continue;
bad:
        fprintf(stderr, "gogoserver: invalid %s option\n", option); goto cleanup;
    }
    if (print_limits) {
#if GOGO_WIDE_IDENTITY
        const char *field;
        if (server_budget_config_check(&limits, server_peer_bridge_frame_cost(), &field) != SERVER_OK) {
            fprintf(stderr, "gogopeer: invalid --limit %s\n", field); goto cleanup;
        }
        char text[2048]; server_budget_config_format(&limits, text, sizeof text); fputs(text, stdout);
#endif
        printf("fs-open=%llu\nfs-timeout-ms=%llu\n", (unsigned long long)fs_open, (unsigned long long)fs_timeout_ms);
        result = 0; goto cleanup;
    }
    if (!count || (workers && workers != count)) {
        fputs("gogoserver: worker count must match explicit domains\n", stderr); goto cleanup;
    }
    for (uint32_t i = 0; i < mount_count; i++) {
        if (!find(entries, count, mounts[i].domain)) {
            fprintf(stderr, "gogoserver: --fs %u:%s names no declared domain\n", mounts[i].domain, mounts[i].prefix); goto cleanup;
        }
        for (uint32_t j = 0; j < i; j++) if (mounts[j].domain == mounts[i].domain && !strcmp(mounts[j].prefix, mounts[i].prefix)) {
            fprintf(stderr, "gogoserver: --fs %u:%s given twice\n", mounts[i].domain, mounts[i].prefix); goto cleanup;
        }
    }
    {
        const char *why; uint32_t bad;
        int err = server_fs_root_check(mounts, mount_count, &why, &bad);
        if (err) {
            fprintf(stderr, "gogoserver: --fs %u:%s=%s: %s (%s)\n", mounts[bad].domain, mounts[bad].prefix, mounts[bad].dir,
                    why, strerror(err));
            goto cleanup;
        }
    }
#if GOGO_WIDE_IDENTITY
    uint32_t rebuild_one_index = count;
    for (uint32_t i = 0; rebuild_one && i < count; i++) if (entries[i].config.id == rebuild_one_id) rebuild_one_index = i;
    if (rebuild_one && rebuild_one_index == count) {
        fputs("gogopeer: --rebuild-on-usr1 names no declared domain\n", stderr); goto cleanup;
    }
    ServerPeerError peer_error = {0};
    if (!peer_path || count > 32) { fputs("gogopeer: --peer-config and 1..32 domains required\n", stderr); goto cleanup; }
    if (server_peer_config_load(peer_path, &peer, &peer_error) != SERVER_OK) {
        fprintf(stderr, "gogopeer: invalid peer config: field=%s line=%u errno=%d\n",
            peer_error.field ? peer_error.field : "unknown", peer_error.line, peer_error.system_errno); goto cleanup;
    }
#endif
    /* Resolve per-domain options after all declarations, independent of order. */
    for (int i = 1; i < argc; i += 2) {
        const char *option = argv[i], *value = argv[i + 1];
        if (strcmp(option, "--set") && strcmp(option, "--config") && strcmp(option, "--cpu-limit") &&
            strcmp(option, "--cpu") && strcmp(option, "--numa")) continue;
        uint32_t id; const char *rest; uint64_t num; Entry *e;
        if (!domain_arg(value, &id, &rest) || !(e = find(entries, count, id))) goto invalid;
        if (!strcmp(option, "--set")) { if (!setting(e, rest)) goto invalid; }
        else if (!strcmp(option, "--config")) { if (!config_file(e, rest)) goto invalid; }
        else if (!strcmp(option, "--cpu-limit")) {
            if (!number(rest, 100, &num) || !num) goto invalid;
            e->config.cpu_percent = (uint32_t)num;
        } else {
            if (!number(rest, INT_MAX, &num)) goto invalid;
            if (!strcmp(option, "--cpu")) e->config.cpu = (int)num;
            else e->config.numa_node = (int)num;
        }
        continue;
invalid:
        fprintf(stderr, "gogoserver: invalid domain settings for %s\n", option); goto cleanup;
    }
    ServerDomainConfig configs[MAX_DOMAINS];
    size_t image_total = 0;
    for (uint32_t i = 0; i < count; i++) {
        entries[i].config.step_budget = (uint32_t)budget;
        entries[i].config.vm.mem_limit = memory_mb * 1024u * 1024u;
        if (max_actors) {
            uint32_t top = server_domain_max_actors(&entries[i].config);
            if (max_actors > top) {
                fprintf(stderr, "gogoserver: --max-actors must be 1..%u (actor and port PIDs share 65536 slots)\n", top);
                goto cleanup;
            }
            entries[i].config.vm.max_actors = (uint32_t)max_actors;
        }
        if (!read_image(&entries[i])) { fprintf(stderr, "gogoserver: cannot load domain %u image\n", entries[i].config.id); goto cleanup; }
#if GOGO_WIDE_IDENTITY
        if (!server_image_wide(entries[i].config.image, entries[i].config.image_bytes)) {
            fprintf(stderr, "gogoserver: domain %u image does not require wide_identity; "
                    "build it with 'gogo build -actor-identity wide'\n", entries[i].config.id);
            goto cleanup;
        }
#endif
        image_total += entries[i].config.image_bytes;
        if (image_total > 64u * 1024u * 1024u) { fputs("gogoserver: image total exceeds 64 MiB\n", stderr); goto cleanup; }
        configs[i] = entries[i].config;
    }
    Output out = { .entries = entries, .count = count };
    if (pthread_mutex_init(&out.mu, NULL)) { result = 1; goto cleanup; }
    /* Workers inherit blocked termination signals. Only the controller
     * unblocks them, so the signal flag has one reader/writer thread. */
    sigset_t signals, old;
    sigemptyset(&signals); sigaddset(&signals, SIGINT); sigaddset(&signals, SIGTERM);
#if GOGO_WIDE_IDENTITY
    sigaddset(&signals, SIGHUP);
    if (rebuild_one) sigaddset(&signals, SIGUSR1);
#endif
    if (pthread_sigmask(SIG_BLOCK, &signals, &old)) { pthread_mutex_destroy(&out.mu); result = 1; goto cleanup; }
    /* SA_RESTART: a signal that arrives while the controller is blocked
     * writing to a full stderr pipe must not fail that write with EINTR.
     * stdio keeps the stream's error flag afterwards (macOS then refuses
     * every later fprintf), which silently lost the final drain report. The
     * loop's nanosleep still returns early, so stops stay prompt. */
    struct sigaction action = {0}; action.sa_handler = on_signal; sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    sigaction(SIGINT, &action, NULL); sigaction(SIGTERM, &action, NULL);
#if GOGO_WIDE_IDENTITY
    sigaction(SIGHUP, &action, NULL);
    if (rebuild_one) sigaction(SIGUSR1, &action, NULL); /* otherwise SIGUSR1 keeps its default */
#endif
    ServerRuntimeConfig config; server_runtime_defaults(&config);
    config.ctx = &out; config.write = output;
    config.fs_mounts = mounts; config.fs_mount_count = mount_count;
    config.fs_open = (uint32_t)fs_open; config.fs_timeout_ms = (uint32_t)fs_timeout_ms;
    if (blocking_threads) config.blocking.threads = (uint32_t)blocking_threads;
    if (blocking_queue) config.blocking.queue_capacity = (uint32_t)blocking_queue;
    if (blocking_bytes) config.blocking.max_bytes = (size_t)blocking_bytes;
    if (mount_count && config.blocking.max_bytes < server_fs_request_cost()) {
        fprintf(stderr, "gogoserver: --blocking-bytes must be at least %zu with --fs (one 64 KiB file request)\n",
                server_fs_request_cost());
        pthread_sigmask(SIG_SETMASK, &old, NULL); pthread_mutex_destroy(&out.mu); goto cleanup;
    }
    uint32_t outstanding = config.blocking.queue_capacity + config.blocking.threads;
    if (config.blocking.client_tasks > outstanding) config.blocking.client_tasks = outstanding;
#if GOGO_WIDE_IDENTITY
    config.peer = &peer; config.budget = limits;
    const char *field;
    if (server_runtime_budget_check(&config, configs, count, &field) != SERVER_OK) {
        fprintf(stderr, "gogopeer: invalid --limit %s\n", field);
        pthread_sigmask(SIG_SETMASK, &old, NULL); pthread_mutex_destroy(&out.mu); goto cleanup;
    }
#endif
    ServerRuntime *runtime = NULL;
    ServerResult rc = server_runtime_new(&config, configs, count, &runtime);
    if (rc == SERVER_OK) rc = server_runtime_start(runtime);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != SERVER_OK) {
        fprintf(stderr, "gogoserver: runtime setup failed (%d)\n", rc);
        server_runtime_free(runtime); pthread_mutex_destroy(&out.mu); result = 1; goto cleanup;
    }
    bool reported[MAX_DOMAINS] = {0};
    uint64_t next_stats = now_ms();
    result = 0;
    /* SIGHUP rolling rebuild: one domain at a time, never during a stop.
     * Each rebuilt domain must run and become business-Ready within
     * app-drain-ms before the next one drains; otherwise, or when a restart
     * fails, the rebuild stops, is reported, and the exit status becomes 1. */
    uint32_t rebuild = UINT32_MAX;
#if GOGO_WIDE_IDENTITY
    /* --rebuild-on-usr1 runs the same machine over one domain. A request
     * waits while a rebuild is in progress (either kind) and is dropped by
     * a stop; a finished or failed domain is skipped, as with SIGHUP. */
    uint32_t rebuild_end = count;
    uint64_t rebuild_boot = 0, ready_until = 0;
    uint32_t ready_ms = peer.app_drain_ms ? peer.app_drain_ms : 5000;
#endif
    for (;;) {
        if (interrupted) { server_runtime_stop(runtime); rebuild = UINT32_MAX; }
#if GOGO_WIDE_IDENTITY
        if (!interrupted && rebuild_requested && rebuild == UINT32_MAX) {
            rebuild_requested = 0; rebuild = 0; rebuild_end = count; rebuild_boot = ready_until = 0;
        } else if (!interrupted && rebuild_one_requested && rebuild == UINT32_MAX) {
            rebuild_one_requested = 0; rebuild = rebuild_one_index; rebuild_end = rebuild_one_index + 1;
            rebuild_boot = ready_until = 0;
        }
        if (interrupted) rebuild_one_requested = 0;
        while (rebuild < rebuild_end) {
            ServerDomainStats s; server_domain_stats(runtime, rebuild, &s);
            const char *problem = NULL;
            if (ready_until) {
                if (server_domain_terminal(s.state)) problem = "ended";
                else if (domain_ready(runtime, s.id, s.boot)) {
                    pthread_mutex_lock(&out.mu);
                    fprintf(stderr, "server rebuild_ready domain=%u boot=%llu\n", s.id, (unsigned long long)s.boot);
                    pthread_mutex_unlock(&out.mu);
                    ready_until = 0; rebuild++; continue;
                } else if (now_ms() >= ready_until) problem = "not-ready";
                else break;
            } else if (!rebuild_boot) {
                if (server_domain_terminal(s.state) || server_domain_drain(runtime, rebuild, s.boot, 0) != SERVER_OK) {
                    rebuild++; continue; /* finished domains are not rebuilt */
                }
                rebuild_boot = s.boot; break;
            } else {
                if (!server_domain_terminal(s.state)) break;
                if (!reported[rebuild]) { report(&out, &s); reported[rebuild] = true; }
                ServerResult rc = server_runtime_restart(runtime, rebuild);
                pthread_mutex_lock(&out.mu);
                if (rc == SERVER_OK)
                    fprintf(stderr, "server rebuild domain=%u old_boot=%llu boot=%llu\n", s.id,
                        (unsigned long long)rebuild_boot, (unsigned long long)rebuild_boot + 1);
                else fprintf(stderr, "server rebuild_failed domain=%u boot=%llu reason=restart result=%d\n",
                    s.id, (unsigned long long)rebuild_boot, rc);
                pthread_mutex_unlock(&out.mu);
                if (rc != SERVER_OK) { result = 1; rebuild = rebuild_end; break; }
                reported[rebuild] = false; rebuild_boot = 0; ready_until = now_ms() + ready_ms; break;
            }
            pthread_mutex_lock(&out.mu);
            fprintf(stderr, "server rebuild_failed domain=%u boot=%llu reason=%s\n", s.id, (unsigned long long)s.boot, problem);
            pthread_mutex_unlock(&out.mu);
            result = 1; rebuild = rebuild_end; ready_until = 0;
        }
        if (rebuild >= rebuild_end) rebuild = UINT32_MAX;
#endif
        bool all = true, stats = stats_ms && now_ms() >= next_stats;
        for (uint32_t i = 0; i < count; i++) {
            ServerDomainStats s; server_domain_stats(runtime, i, &s);
            bool done = server_domain_terminal(s.state);
            if (s.state == SERVER_DOMAIN_FAILED) result = 1;
            if (stats || (done && !reported[i])) report(&out, &s);
            if (done) reported[i] = true;
            else {
                all = false;
                if (stats) { uint64_t serial; (void)server_domain_probe(runtime, i, s.boot, &serial); }
            }
        }
        if (stats) {
            uint64_t serial; ServerReactorStats io;
            (void)server_runtime_io_probe(runtime, &serial); server_runtime_io_stats(runtime, &io);
            pthread_mutex_lock(&out.mu); clearerr(stderr);
            fprintf(stderr, "server io_probe_ack=%llu active=%u rx_frames=%llu tx_bytes=%llu tx_held_bytes=%llu tx_connection_peak=%llu tx_refused_connection=%llu tx_refused_shared=%llu\n",
                (unsigned long long)io.probe_ack, io.active, (unsigned long long)io.rx_frames, (unsigned long long)io.tx_bytes,
                (unsigned long long)io.tx_held_bytes, (unsigned long long)io.tx_connection_peak,
                (unsigned long long)io.tx_refused_connection, (unsigned long long)io.tx_refused_shared);
            ServerBlockingStats pool; server_runtime_blocking_stats(runtime, &pool);
            fprintf(stderr, "server blocking threads=%u busy=%u queued=%zu completed=%zu held_bytes=%zu peak_bytes=%zu submitted=%llu refused_queue=%llu refused_bytes=%llu refused_domain=%llu expired=%llu canceled=%llu late_dropped=%llu\n",
                pool.threads, pool.busy_threads, pool.queued, pool.completed, pool.held_bytes, pool.peak_bytes,
                (unsigned long long)pool.submitted, (unsigned long long)pool.refused_queue, (unsigned long long)pool.refused_bytes,
                (unsigned long long)pool.refused_client, (unsigned long long)pool.expired,
                (unsigned long long)(pool.canceled_queued + pool.canceled_running + pool.canceled_completed),
                (unsigned long long)pool.late_dropped);
            for (uint32_t i = 0; i < count; i++) {
                VfsAsyncStats f;
                if (!server_domain_fs_stats(runtime, i, &f)) continue;
                fprintf(stderr, "server fs domain=%u ops=%llu queued=%llu running=%llu queued_total=%llu p50_us=%llu p99_us=%llu bytes_r=%llu bytes_w=%llu timeouts=%llu late_dropped=%llu cancelled=%llu nomem=%llu\n",
                    entries[i].config.id, (unsigned long long)f.ops, (unsigned long long)f.queued,
                    (unsigned long long)f.running, (unsigned long long)f.queued_total,
                    (unsigned long long)vfs_async_percentile(&f, 50), (unsigned long long)vfs_async_percentile(&f, 99),
                    (unsigned long long)f.bytes_r, (unsigned long long)f.bytes_w, (unsigned long long)f.timeouts,
                    (unsigned long long)f.late, (unsigned long long)f.cancelled, (unsigned long long)f.nomem);
            }
#if GOGO_WIDE_IDENTITY
            ServerPeerNetworkStats peers;
            if (server_runtime_peer_stats(runtime, &peers)) {
                static const char *const states[] = {"static", "joining", "joined", "bootstrap"};
                fprintf(stderr, "server discovery=%s peers=%u members=%u syncs=%llu served=%llu failed=%llu rejected=%llu anti_entropy=%llu delta_tx=%llu delta_rx=%llu delta_dropped=%llu\n",
                    states[peers.discovery_state], peers.active, peers.members,
                    (unsigned long long)peers.discovery_syncs, (unsigned long long)peers.discovery_served,
                    (unsigned long long)peers.discovery_failed, (unsigned long long)peers.member_rejected,
                    (unsigned long long)peers.anti_entropy_syncs, (unsigned long long)peers.delta_sent,
                    (unsigned long long)peers.delta_received, (unsigned long long)peers.delta_dropped);
                fprintf(stderr, "server leave_received=%llu leave_tombstones=%llu leave_unrecorded=%llu\n",
                    (unsigned long long)peers.leave_received, (unsigned long long)peers.leave_tombstones,
                    (unsigned long long)peers.leave_unrecorded);
                /* Conflicts are always listed; other entries only on request. */
                uint32_t cursor = 0, candidates = 0, pending = 0, conflicts = 0; ServerPeerDiag d;
                char line[640]; uint64_t now = now_ms();
                while (server_runtime_peer_diag_next(runtime, &cursor, &d)) {
                    candidates += d.kind == SERVER_PEER_DIAG_CANDIDATE; pending += d.kind == SERVER_PEER_DIAG_PENDING;
                    conflicts += d.kind == SERVER_PEER_DIAG_CONFLICT;
                    if (!peer_diag_all && d.kind != SERVER_PEER_DIAG_CONFLICT) continue;
                    server_peer_diag_format(&d, now, line, sizeof line); fprintf(stderr, "server diag %s\n", line);
                }
                fprintf(stderr, "server diag_summary candidates=%u pending=%u conflicts=%u dial_attempts=%llu dial_deferred=%llu dial_refused=%llu accept_refused=%llu pending_timeouts=%llu identity_conflicts=%llu concurrent=%llu unverified=%llu replaced=%llu conflicts_dropped=%llu authenticated=%llu disconnected=%llu\n",
                    candidates, pending, conflicts, (unsigned long long)peers.dial_attempts,
                    (unsigned long long)peers.dial_deferred, (unsigned long long)peers.dial_refused,
                    (unsigned long long)peers.accept_refused, (unsigned long long)peers.pending_timeouts,
                    (unsigned long long)peers.identity_conflicts, (unsigned long long)peers.conflicts_concurrent,
                    (unsigned long long)peers.conflicts_unverified,
                    (unsigned long long)peers.conflicts_replaced, (unsigned long long)peers.conflicts_dropped,
                    (unsigned long long)peers.authenticated, (unsigned long long)peers.disconnected);
            }
            ServerLocalStats local;
            if (server_runtime_local_stats(runtime, &local))
                fprintf(stderr, "server local_channels=%u local_frames=%llu local_bytes=%llu local_rejected=%llu\n",
                    local.active_channels, (unsigned long long)local.sent_frames,
                    (unsigned long long)local.sent_bytes, (unsigned long long)local.rejected_frames);
            ServerPeerQueueStats queues;
            if (server_runtime_peer_queue_stats(runtime, &queues))
                fprintf(stderr, "server queue_frames=%zu queue_bytes=%zu queue_channels=%zu channel_rejected=%llu queue_rejected=%llu budget_rejected=%llu fenced_full=%llu fenced_nomem=%llu credit_requests=%llu credit_grants=%llu credit_received=%llu credit_waiting=%zu credit_buffers=%zu late_replies=%llu\n",
                    queues.held_frames, queues.held_bytes, queues.channels, (unsigned long long)queues.channel_rejected,
                    (unsigned long long)queues.rejected_full, (unsigned long long)queues.budget_rejected,
                    (unsigned long long)queues.fenced_full, (unsigned long long)queues.fenced_nomem,
                    (unsigned long long)queues.credit_requests, (unsigned long long)queues.credit_grants,
                    (unsigned long long)queues.credit_received, queues.credit_waiting, queues.credit_buffers,
                    (unsigned long long)queues.late_replies);
            report_budget(runtime);
#endif
            pthread_mutex_unlock(&out.mu);
            next_stats = now_ms() + stats_ms;
        }
        if (all && rebuild == UINT32_MAX) break;
        struct timespec delay = { .tv_nsec = 10000000 }; nanosleep(&delay, NULL);
    }
    server_runtime_stop(runtime); server_runtime_join(runtime);
    clearerr(stdout); clearerr(stderr); /* workers are joined: the final report owns stdio */
#if GOGO_WIDE_IDENTITY
    ServerPeerDrainStats drain; ServerPeerNetworkStats peers;
    if (server_runtime_peer_drain_stats(runtime, &drain) && server_runtime_peer_stats(runtime, &peers))
        fprintf(stderr, "server drain_done=%u drain_timeout=%u unflushed_frames=%zu unflushed_wire_bytes=%llu leave_sent=%llu leave_received=%llu leave_tombstones=%llu leave_unrecorded=%llu app_drain=%u app_drain_timeout=%u app_drain_pending=%u\n",
            drain.done, drain.timed_out, drain.unflushed_frames, (unsigned long long)drain.unflushed_wire_bytes, (unsigned long long)peers.leave_sent,
            (unsigned long long)peers.leave_received, (unsigned long long)peers.leave_tombstones,
            (unsigned long long)peers.leave_unrecorded, drain.app_started, drain.app_timed_out, drain.app_pending);
#endif
    server_runtime_free(runtime);
    for (uint32_t i = 0; i < count; i++) for (unsigned s = 0; s < 2; s++) if (entries[i].used[s])
        output(&out, entries[i].config.id, 1, (int)s + 1, "\n", 1);
    pthread_mutex_destroy(&out.mu);
cleanup:
    for (uint32_t i = 0; i < mount_count; i++) free(mount_dirs[i]);
    for (uint32_t i = 0; i < count; i++) {
        free((void *)entries[i].config.image);
        for (size_t j = 0; j < entries[i].config.setting_count; j++) {
            free((void *)entries[i].settings[j].key); free((void *)entries[i].settings[j].value);
        }
    }
    free(entries);
    return result;
}
