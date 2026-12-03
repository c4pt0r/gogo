/* gogo-server: the host runtime (book chapter 24, runtime/server/README.md).
 * One program, three explicit modes, chosen on the command line:
 *
 *   gogo-server --peer-config FILE --domain ID:APP.ggb ...   peer mode
 *   gogo-server --star --domain ID:APP.ggb ...               the v1 star
 *   gogo-server init-id DIR | limits [flags] | help
 *
 * Peer mode runs wide-identity images (target host) and talks to other
 * servers (security=mutual-tls or experimental-hmac in FILE); the star runs
 * compact images that v1 boards link to with gogo/node. The two exclude
 * each other. The old program names stay one release as aliases, chosen by
 * argv[0]: gogoserver (the star), gogopeer and gogopeer-tls (peer mode; the
 * latter refuses a build without TLS); each says once on stderr that the
 * name is deprecated. Errors name the program as it was called.
 *
 * Built with the wide identity always (the star's domains simply never
 * install one) and with OpenSSL unless `make server PEER_TLS=0`, which
 * refuses security=mutual-tls at startup. Does not reuse the single-board
 * CLI globals. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE   /* getentropy, realpath */
#define _DARWIN_C_SOURCE
#include "../../runtime/server/worker.h"
#if !GOGO_WIDE_IDENTITY
#error "gogo-server is built with GOGO_WIDE_IDENTITY=1 (the star mode simply installs no identity)"
#endif
#include "../../runtime/server/peer_config.h"
#include "../../runtime/server/peer_host.h"
#include "../../runtime/server/peer_network.h"
#include "../../runtime/server/peer_bridge.h"
#include "server_local.h"
#include "board_profile.h"
#if GOGO_LINUX_BOARD
#include "board_local.h"
#endif
#include "input_unix.h"
#include "screen_unix.h"
#include "image.h"
#include "fs_dir.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef GOGO_PEER_TLS
#define GOGO_PEER_TLS 0
#endif

enum { MAX_DOMAINS = 256, MAX_SETTINGS = 128, MAX_IMAGE = 16 * 1024 * 1024, MAX_MOUNTS = 2 * MAX_DOMAINS };
/* Exit status: 0 after a clean stop; 1 for a usage error, an invalid
 * configuration, or a failed domain, rebuild or setup. */
enum { EXIT_OK = 0, EXIT_FAIL = 1 };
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
    else interrupted = signal == SIGTERM ? 2 : 1;
}
/* A board's hang-up (its ssh session closed): a stop, like SIGTERM, so the
 * hardware is left in its safe state. */
static void on_hangup(int signal) { interrupted = signal == SIGQUIT ? 4 : 3; }
static uint64_t now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* ---- names, help and usage errors (book chapter 12, design §5) ---- */

/* The name this process was started by: its error prefix. */
static const char *prog = "gogo-server";
/* An old name (argv[0]): its mode defaults for one release. */
static enum { ALIAS_NONE, ALIAS_STAR, ALIAS_PEER, ALIAS_PEER_TLS } alias;

static void usage(FILE *f, bool all) {
    fputs("gogo-server runs gogo programs on a server. Each program (a .ggb image built with\n"
          "'gogo build') runs as a domain: one VM on its own thread, with its own memory.\n\n"
          "Usage:\n"
          "  gogo-server --peer-config FILE --domain ID:APP.ggb [flags]   servers that call each other\n"
          "  gogo-server --star --domain ID:APP.ggb [flags]               the v1 star boards connect to\n"
          "  gogo-server init-id DIR                  create (or print) this server's identity in DIR\n"
          "  gogo-server limits [--limit KEY=VALUE]   print the effective limits\n"
          "  gogo-server [flags] APP.ggb [args...]    run one program on this computer (as 'gogo run')\n"
          "  gogo-server help                         this help (--help-all adds maintainer flags)\n\n"
          "ID is a number you choose for the domain (1, 2, ...). Flags are written -name or --name.\n\n"
          "Start:\n"
          "  --domain ID:FILE.ggb    run FILE.ggb as domain ID (repeatable: 1..32 domains in peer mode,\n"
          "                          1..256 in the star)\n"
          "  --config ID:FILE        settings of domain ID: key=value lines (at most 128), for sys.Config\n"
          "  --set ID:KEY=VALUE      one setting of domain ID\n\n"
          "Cluster:\n"
          "  --peer-config FILE      peer mode: the cluster, this server's identity directory (init-id),\n"
          "                          its addresses and its security: mutual-tls (TLS 1.3) or\n"
          "                          experimental-hmac (docs/peer-runtime.md)\n"
          "  --star                  the v1 star: compact images (gogo build -actor-identity compact),\n"
          "                          to which boards link with gogo/node; not with --peer-config\n\n"
          "Resources:\n"
          "  --memory-mb N           VM memory of each domain in MB (default 64)\n"
          "  --max-actors N          live actors in each domain (default 16384; at most 64512 in peer\n"
          "                          mode, 61440 in the star)\n"
          "  --cpu-limit ID:PERCENT  CPU time of domain ID, 1..100% of one core (default 100)\n"
          "  --fs ID:/flash=DIR[,quota=BYTES][,ro]\n"
          "                          serve DIR as /flash (or /sd) of domain ID, for gogo/fs (DIR yours,\n"
          "                          not group/other writable, roots never nested; quota takes k/m/g;\n"
          "                          ro: writes are Refused)\n"
          "  --blocking-threads N    host threads for blocking work (gogo/resolve, gogo/fs), 1..64\n"
          "                          (default 4)\n"
          "  --blocking-queue N      blocking tasks waiting for a thread, 1..65536 (default 256)\n"
          "  --blocking-bytes N      bytes the blocking tasks may hold (default 1048576)\n"
          "  --limit KEY=VALUE       one host buffer or file limit (repeatable; k/m/g suffixes); the keys\n"
          "                          and their values: 'gogo-server limits', docs/peer-runtime.md\n"
          "  --io-threads K          peer mode: K I/O threads (1..16, default 1), each with its own peer\n"
          "                          connections; one connection stays on one thread, so K helps with\n"
          "                          several peers, not one busy peer. Each thread's queues get the\n"
          "                          full --limit values, under one process-wide total\n\n"
          "On this computer (gogo-server APP.ggb; the program's own output, gogovm's exit statuses):\n"
          "  --fs-root DIR           serve DIR/flash as /flash and DIR/sd (if there) as /sd\n"
          "  --screen MODE           the screen: ansi, text or none (default ansi on a terminal, else text)\n"
          "  --key C=PIN             key C presses simulated GPIO input pin PIN (0..63; repeatable)\n"
          "  --actor-memory SIZE, --memory SIZE, --max-actors N, --max-ports N, --bytes-handles N[/M]\n"
          "                          the VM's limits, as for 'gogo run' ('gogo help run')\n"
          "  --board PROFILE         run as board PROFILE (rpi, rpi-whisplay, rpi-whisplay-joy): its\n"
          "                          drivers only, /flash always (--fs-root, default\n"
          "                          ~/.local/share/gogo), never /sd\n"
          "  --simulate              with --board: the board's hardware simulated here (gpio from\n"
          "                          standard input, the screen on the terminal); --screen and --key\n"
          "                          need it\n"
          "  --provides              with --board: print the requirement names it provides, and exit\n\n"
          "Placement (Linux):\n"
          "  --cpu ID:CPU            run domain ID on that CPU\n"
          "  --numa ID:NODE          run domain ID on the CPUs of NUMA node NODE (memory first-touch)\n"
          "  --io-cpu LIST           run the I/O thread (sockets, TLS, framing) on these CPUs, e.g. 2-3,18-19;\n"
          "                          with --io-threads, one list for all of them or one per thread:\n"
          "                          '0=2-3;1=10-11' (a thread not listed is not pinned)\n\n"
          "Operations:\n"
          "  --stats-ms N            report domain, I/O, pool and peer counters on stderr every N ms\n"
          "  --peer-diag MODE        with --stats-ms in peer mode: conflicts (default) or all\n"
          "  SIGINT/SIGTERM stop every domain (peer mode: applications drain first, app-drain-ms);\n"
          "  SIGHUP rebuilds the domains one at a time (peer mode). Exit status: 0 after a clean\n"
          "  stop, 1 for a usage or configuration error or a failed domain.\n\n"
          "Examples:\n"
          "  gogo build -o app.ggb app\n"
          "  gogo-server app.ggb                     # what 'gogo run app' does\n"
          "  gogo-server --board rpi-whisplay --simulate app.ggb   # a Pi program, here\n"
          "  gogo-server init-id /var/lib/gogo/state\n"
          "  gogo-server --peer-config /etc/gogo/peer.conf --domain 1:app.ggb --domain 2:app.ggb\n"
          "  gogo-server --star --domain 1:hub.ggb --config 1:hub.conf\n", f);
    if (all)
        fputs("\nMaintainer and test (not in the usual help):\n"
              "  --fs-quota BYTES        with --fs-root: each medium holds at most BYTES of files\n"
              "  --budget N              scheduler passes per control check, 1..4096 (default 32)\n"
              "  --rebuild-on-usr1 ID    SIGUSR1 rebuilds only domain ID (as SIGHUP does each domain)\n"
              "  --workers N             accepted when it equals the number of domains (older releases\n"
              "                          required it)\n"
              "  --init-peer-id DIR, --print-limits   the old spellings of init-id and limits\n"
              "  Old program names, one release: gogoserver (as --star), gogopeer, gogopeer-tls.\n", f);
}

/* A usage mistake: what is wrong, then where the help is. */
static int usage_error(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "%s: ", prog); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
    fprintf(stderr, "Run '%s -h' for usage.\n", prog);
    return EXIT_FAIL;
}
/* Any other error, on one line. */
static void fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "%s: ", prog); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
}

/* The flags that take no value; all other flags take one. */
static bool flag_is_switch(const char *f) {
    static const char *const sw[] = { "--help", "--help-all", "--star", "--print-limits", "--simulate", "--provides" };
    for (size_t i = 0; i < sizeof sw / sizeof sw[0]; i++) if (!strcmp(f, sw[i])) return true;
    return false;
}
/* -name means --name (design §5.4): spells every flag --name in place.
 * Values are left alone. False if out of memory. */
static bool long_flags(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (a[0] != '-' || a[1] == 0 || a[1] == '-' || !a[2]) {   /* not a -name flag (-h stays) */
            if (a[0] == '-' && a[1] == '-' && !flag_is_switch(a)) i++;
            continue;
        }
        size_t n = strlen(a);
        char *l = malloc(n + 2);
        if (!l) return false;
        l[0] = '-'; memcpy(l + 1, a, n + 1);
        argv[i] = l;
        if (!flag_is_switch(l)) i++;
    }
    return true;
}
static void set_prog(const char *argv0) {
    const char *base = strrchr(argv0, '/');
    base = base ? base + 1 : argv0;
    if (!strcmp(base, "gogoserver")) alias = ALIAS_STAR;
    else if (!strcmp(base, "gogopeer")) alias = ALIAS_PEER;
    else if (!strcmp(base, "gogopeer-tls")) alias = ALIAS_PEER_TLS;
    if (alias != ALIAS_NONE) {
        prog = base;
        fprintf(stderr, "%s: this name is deprecated and goes in a later release: use gogo-server%s\n", prog,
                alias == ALIAS_STAR ? " --star" : "");
    }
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
/* The current boot of a local domain is running and business-Ready. */
static bool domain_ready(ServerRuntime *runtime, uint32_t id, uint64_t boot) {
    uint32_t cursor = 0; ServerPeerDomainInfo d;
    while (server_runtime_peer_domain_next(runtime, &cursor, &d))
        if (d.local && d.identity.domain_id == id && d.identity.domain_boot == boot) return d.business_ready && !d.draining;
    return false;
}
static void report(Output *o, const ServerDomainStats *s) {
    pthread_mutex_lock(&o->mu);
    clearerr(stderr); /* a failed earlier write must not suppress this one */
    fprintf(stderr, "server domain=%u boot=%llu state=%s error=%d placement_errno=%d steps=%llu cpu_ns=%llu probe_ack=%llu mem_peak=%llu lifecycle=%s drain_timeout=%u drain_pending=%u\n",
        s->id, (unsigned long long)s->boot, server_domain_state_name(s->state), s->error, s->placement_errno,
        (unsigned long long)s->step_calls, (unsigned long long)s->cpu_ns, (unsigned long long)s->probe_ack,
        (unsigned long long)s->mem_peak, server_lifecycle_name(s->lifecycle), s->drain_timed_out, s->drain_pending);
    pthread_mutex_unlock(&o->mu);
}

/* init-id DIR (old: --init-peer-id DIR): create or print the PeerID. */
static int init_id(const char *dir) {
    Peer128 id; ServerPeerError error;
    if (server_peer_identity_init(dir, &id, &error) != SERVER_OK) {
        fail("identity initialization failed: field=%s errno=%d", error.field ? error.field : "identity", error.system_errno);
        return EXIT_FAIL;
    }
    char text[33]; server_peer_id_format(&id, text); puts(text);
    return EXIT_OK;
}

/* The flags that take a value (for "needs a value" against "unknown"). */
static bool flag_known(const char *f) {
    static const char *const known[] = { "--domain", "--peer-config", "--config", "--set", "--memory-mb",
        "--max-actors", "--cpu-limit", "--fs", "--blocking-threads", "--blocking-queue", "--blocking-bytes",
        "--limit", "--cpu", "--numa", "--io-cpu", "--io-threads", "--stats-ms", "--peer-diag", "--budget", "--rebuild-on-usr1",
        "--workers" };
    for (size_t k = 0; k < sizeof known / sizeof *known; k++) if (!strcmp(f, known[k])) return true;
    return false;
}

/* ---- local mode: gogo-server [flags] APP.ggb [args...] ----
 *
 * One program on this computer, which is what 'gogo run' starts for target
 * host: one domain with the board ports a computer can emulate
 * (server_local.h), the program's own output (no domain prefix, no server
 * report lines), and gogovm's exit statuses (cmd/gogo/exitcodes.go):
 *   0        main exited Normal
 *   1        usage error, --fs-root error, setup failure
 *   2        the image cannot be read, is not a gogo image, or is built for
 *            a board (the compact identity)
 *   3        the image requires a driver or mount this runtime lacks
 *   4        main crashed, or exited with a code below 64
 *   64..255  main exited with that code (above 255: 255)
 * The domain is a peer domain of a process of its own: gogo/peer and
 * gogo/resolve work as on a server. Its peer identity, key and listening
 * socket (127.0.0.1, an ephemeral port, HMAC with a random key) are made
 * for the run in a temporary directory and removed at the end. */

enum { LOCAL_BAD_IMAGE = 2, LOCAL_MISSING = 3, LOCAL_CRASHED = 4 };

static int local_status(int32_t code) {
    if (code >= 64 && code <= 99) return code;
    if (code >= 100) return code > 255 ? 255 : code;
    return LOCAL_CRASHED;
}
static void local_output(void *ctx, uint32_t id, uint64_t boot, int stream, const char *data, size_t n) {
    (void)ctx; (void)id; (void)boot;
    if (stream == 2) { fflush(stdout); fwrite(data, 1, n, stderr); }
    else fwrite(data, 1, n, stdout);
#if GOGO_LINUX_BOARD
    board_linux_output(stream, data, n);   /* and on the board's LCD console, if it has one */
#endif
}
/* A size flag (K, M or G suffix when size) at most max, into *v. */
static bool local_num(const char *s, bool size, uint64_t max, uint64_t *v) {
    char *end;
    if (*s < '0' || *s > '9') return false;
    errno = 0;
    unsigned long long x = strtoull(s, &end, 10);
    unsigned sh = 0;
    if (errno) return false;
    if (size && *end) {
        sh = *end == 'K' || *end == 'k' ? 10u : *end == 'M' || *end == 'm' ? 20u : *end == 'G' || *end == 'g' ? 30u : 99u;
        if (sh == 99u || end[1] || x > max >> sh) return false;
        end++;
    }
    if (*end || (x << sh) > max) return false;
    *v = x << sh;
    return true;
}
/* The run's peer state: a temporary directory with the identity and key. */
typedef struct LocalPeer { char dir[256], state[288], psk[288], lock[320], id[320], cluster[33]; bool made, state_made; } LocalPeer;
static void local_peer_remove(LocalPeer *p) {
    if (p->state_made) { unlink(p->id); unlink(p->lock); rmdir(p->state); }
    if (p->made) { unlink(p->psk); rmdir(p->dir); }
}
static uint16_t local_free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    socklen_t n = sizeof a;
    uint16_t port = 0;
    if (!bind(fd, (struct sockaddr *)&a, sizeof a) && !getsockname(fd, (struct sockaddr *)&a, &n)) port = ntohs(a.sin_port);
    close(fd);
    return port;
}
/* The run's peer configuration, listening on a port free a moment ago:
 * another process may take it before the runtime binds it, so the caller
 * retries with a new one when the start fails. */
static bool local_peer_config(const LocalPeer *p, ServerPeerConfig *out) {
    uint16_t port = local_free_port();
    if (!port) return false;
    char text[2048];
    int n = snprintf(text, sizeof text,
        "cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%u\nadvertise=127.0.0.1:%u\nsecurity=experimental-hmac\n"
        "psk-file=%s\ndrain-ms=100\napp-drain-ms=200\n",
        p->cluster, p->state, (unsigned)port, (unsigned)port, p->psk);
    ServerPeerError error;
    return n > 0 && n < (int)sizeof text && server_peer_config_parse(text, (size_t)n, out, &error) == SERVER_OK;
}
static bool local_peer_make(LocalPeer *p, ServerPeerConfig *out) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp || tmp[0] != '/') tmp = "/tmp";
    size_t tl = strlen(tmp);
    while (tl > 1 && tmp[tl - 1] == '/') tl--;
    if (snprintf(p->dir, sizeof p->dir, "%.*s/gogo-server-XXXXXX", (int)tl, tmp) >= (int)sizeof p->dir) return false;
    if (!mkdtemp(p->dir)) return false;
    p->made = true;
    /* mkdtemp may resolve to a path with symlinks (macOS /var): use the real one. */
    char real[PATH_MAX];
    if (!realpath(p->dir, real) || strlen(real) >= sizeof p->dir) return false;
    strcpy(p->dir, real);
    snprintf(p->state, sizeof p->state, "%s/state", p->dir);
    snprintf(p->psk, sizeof p->psk, "%s/key", p->dir);
    snprintf(p->lock, sizeof p->lock, "%s/peer.lock", p->state);
    snprintf(p->id, sizeof p->id, "%s/peer.id", p->state);
    if (mkdir(p->state, 0700)) return false;
    p->state_made = true;
    uint8_t key[32], cluster[16];
    if (getentropy(key, sizeof key) || getentropy(cluster, sizeof cluster)) return false;
    int fd = open(p->psk, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    char hex[65];
    for (unsigned i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    hex[64] = '\n';
    bool ok = write(fd, hex, 65) == 65;
    close(fd);
    if (!ok) return false;
    Peer128 id; ServerPeerError error;
    if (server_peer_identity_init(p->state, &id, &error) != SERVER_OK) return false;
    for (unsigned i = 0; i < 16; i++) snprintf(p->cluster + 2 * i, 3, "%02x", cluster[i] | (i == 0 ? 1 : 0));
    return local_peer_config(p, out);
}

static void *local_fs_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n ? n : 1); }
static void local_fs_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static const gogo_host local_fs_host = { .size = sizeof(gogo_host), .alloc = local_fs_alloc, .free = local_fs_free };

/* --board NAME: the built-in profile, or a usage error naming them. */
static const BoardProfile *board_named(const char *name) {
    const BoardProfile *p = board_profile_find(name);
    if (!p) {
        char names[256] = "";
        for (uint32_t i = 0; i < board_profile_count; i++)
            snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s", i ? ", " : "", board_profiles[i].name);
        usage_error("unknown board %s (the boards are %s)", name, names);
    }
    return p;
}

/* gogo-server --board P [--simulate] --provides: the requirement names the
 * board's local domain provides, one a line (what 'gogo' checks a target's
 * set against). */
static int local_provides(int argc, char **argv) {
    const BoardProfile *profile = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--board") && i + 1 < argc) {
            if (!(profile = board_named(argv[++i]))) return EXIT_FAIL;
        } else if (strcmp(argv[i], "--simulate") && strcmp(argv[i], "--provides")) {
            return usage_error("--provides takes only --board PROFILE and --simulate");
        }
    }
    if (!profile) return usage_error("--provides needs --board PROFILE");
    const char *names[64];
    size_t n = server_local_provides(server_local_board_sim(profile), names, 64);
    for (size_t i = 0; i < n && i < 64; i++) printf("%s\n", names[i]);
    return EXIT_OK;
}

static int local_main(int argc, char **argv, int image_at) {
    const char *fs_root = NULL, *path = argv[image_at];
    int64_t fs_quota = -1;
    uint64_t actor_memory = 0, memory = 0, max_actors = 0, max_ports = 0, max_links = 0, handles = 0, per_actor = 0;
    bool memory_set = false, simulate = false, screen_set = false, key_set = false;
    const BoardProfile *profile = NULL;
    for (int i = 1; i < image_at; i++) {
        const char *option = argv[i];
        if (!strcmp(option, "-h") || !strcmp(option, "--help")) { usage(stdout, false); return EXIT_OK; }
        if (!strcmp(option, "--help-all")) { usage(stdout, true); return EXIT_OK; }
        if (!strcmp(option, "--simulate")) { simulate = true; continue; }
        bool local = !strcmp(option, "--fs-root") || !strcmp(option, "--fs-quota") || !strcmp(option, "--screen") ||
            !strcmp(option, "--key") || !strcmp(option, "--actor-memory") || !strcmp(option, "--memory") ||
            !strcmp(option, "--max-actors") || !strcmp(option, "--max-ports") || !strcmp(option, "--max-links") ||
            !strcmp(option, "--bytes-handles") || !strcmp(option, "--board");
        if (!local && (flag_is_switch(option) || flag_known(option)))
            return usage_error("%s is for a server (--star or --peer-config, with --domain); '%s APP.ggb' runs one "
                               "program on this computer", option, prog);
        if (!local) return usage_error("unknown flag %s", option);
        if (i + 1 == image_at) return usage_error("%s needs a value", option);
        const char *value = argv[++i];
        uint64_t v;
        if (!strcmp(option, "--fs-root")) fs_root = value;
        else if (!strcmp(option, "--board")) {
            if (!(profile = board_named(value))) return EXIT_FAIL;
        } else if (!strcmp(option, "--fs-quota")) {
            if (!local_num(value, true, (uint64_t)INT64_MAX, &v)) return usage_error("bad --fs-quota %s", value);
            fs_quota = (int64_t)v;
        } else if (!strcmp(option, "--screen")) {
            if (!screen_unix_set_mode(value)) return usage_error("bad --screen %s (want ansi, text or none)", value);
            screen_set = true;
        } else if (!strcmp(option, "--key")) {
            key_set = true;
            char c, tail; int pin;
            if (sscanf(value, "%c=%d%c", &c, &pin, &tail) != 2 || !input_unix_add_key(c, pin))
                return usage_error("bad --key %s (want <char>=<pin>, pin 0..63)", value);
        } else if (!strcmp(option, "--actor-memory")) {
            if (!local_num(value, true, 1ull << 30, &actor_memory) || !actor_memory)
                return usage_error("bad --actor-memory %s (want bytes, with an optional K, M or G)", value);
        } else if (!strcmp(option, "--memory")) {
            if (!local_num(value, true, 1ull << 48, &memory))
                return usage_error("bad --memory %s (want bytes, with an optional K, M or G)", value);
            memory_set = true;
        } else if (!strcmp(option, "--max-actors")) {
            if (!local_num(value, false, 0xFFFFFFFFull, &max_actors) || !max_actors)
                return usage_error("bad --max-actors %s (want a count)", value);
        } else if (!strcmp(option, "--max-ports") || !strcmp(option, "--max-links")) {
            uint64_t *to = option[6] == 'p' ? &max_ports : &max_links;
            if (!local_num(value, false, 2048, to) || !*to) return usage_error("bad %s %s (want 1..2048)", option, value);
        } else if (!strcmp(option, "--bytes-handles")) {
            char a[24]; const char *slash = strchr(value, '/');
            size_t an = slash ? (size_t)(slash - value) : strlen(value);
            if (an >= sizeof a || (memcpy(a, value, an), a[an] = 0, !local_num(a, false, 0xFFFF, &handles)) || !handles ||
                (slash && (!local_num(slash + 1, false, 0xFFFF, &per_actor) || !per_actor)))
                return usage_error("bad --bytes-handles %s (want N or N/M, 1..65535)", value);
        } else return usage_error("unknown flag %s", option);
    }
    /* --board: the board's own drivers, simulated here or (Linux) real. */
    const ServerLocalPorts *local_ports = &server_local_ports;
    if (simulate && !profile) return usage_error("--simulate goes with --board PROFILE");
    if (profile && !simulate) {
        if (screen_set || key_set) return usage_error("--screen and --key simulate a board's hardware: add --simulate");
#if !GOGO_LINUX_BOARD
        fail("--board %s on its hardware needs the Linux board platform, not in this build; "
             "add --simulate to run the program here with the board simulated", profile->name);
        return EXIT_FAIL;
#endif
    }
    bool board_real = false;
    if (profile && simulate) local_ports = server_local_board_sim(profile);
    /* A board always has /flash: --fs-root, else ~/.local/share/gogo,
     * made with its parents. */
    char board_root[PATH_MAX];
    if (profile) {
        const char *home = getenv("HOME");
        if (!fs_root && (!home || !*home || snprintf(board_root, sizeof board_root, "%s/.local/share/gogo", home) >= (int)sizeof board_root)) {
            fail("--board needs --fs-root DIR (no $HOME for the default ~/.local/share/gogo)");
            return EXIT_FAIL;
        }
        if (fs_root && snprintf(board_root, sizeof board_root, "%s", fs_root) >= (int)sizeof board_root) {
            fail("--fs-root too long");
            return EXIT_FAIL;
        }
        for (char *q = board_root + 1; *q; q++)
            if (*q == '/') { *q = 0; (void)mkdir(board_root, 0755); *q = '/'; }
        fs_root = board_root;
    }
    /* The image: a wide one (target host). */
    Entry entry; memset(&entry, 0, sizeof entry);
    server_domain_defaults(&entry.config);
    entry.config.id = 1; entry.config.settings = entry.settings; entry.path = path;
    {
        FILE *f = fopen(path, "rb");
        if (!f && !strchr(path, '/') && !strchr(path, '.'))   /* a mistyped command, most likely */
            return usage_error("unknown command %s (init-id, limits, help), and no program image of that name", path);
        if (!f) { fail("%s: cannot open", path); return EXIT_FAIL; }
        uint32_t magic = 0;
        bool image = fread(&magic, 4, 1, f) == 1 && magic == IMAGE_MAGIC;
        fclose(f);
        if (!image) {
            fail("%s: not a gogo image (.ggb): build one with 'gogo build', or run the source with 'gogo run'", path);
            return LOCAL_BAD_IMAGE;
        }
    }
    if (!read_image(&entry)) { fail("%s: cannot read the image", path); return LOCAL_BAD_IMAGE; }
    if (!server_image_wide(entry.config.image, entry.config.image_bytes)) {
        fail("%s is built for a board (the compact identity): run it on the board (gogo flash), or here with "
             "gogo-sim --board BOARD %s; for this computer, build it for target host", path, path);
        free((void *)entry.config.image);
        return LOCAL_BAD_IMAGE;
    }
    /* The VM's limits: a flag beats the config key (vm.*), which beats the default. */
    entry.config.vm.mem_limit = memory_set ? (memory ? memory : (uint64_t)1 << 48) : 0;
    entry.config.vm.max_actors = (uint32_t)max_actors;
    entry.config.vm.max_ports = (uint32_t)max_ports;
    entry.config.vm.max_links = (uint32_t)max_links;
    entry.config.vm.actor_memory = (uint32_t)(actor_memory > UINT32_MAX ? UINT32_MAX : actor_memory);
    entry.config.vm.bytes_handles = (uint32_t)handles;
    entry.config.vm.bytes_per_actor = (uint32_t)per_actor;
    entry.config.vm.flags |= GOGO_CONFIG_CODE_LOAD; /* gogo/code, as on gogovm and a board */
    entry.config.args = (const char *const *)argv + image_at + 1;
    entry.config.arg_count = (uint32_t)(argc - image_at - 1);
    /* --fs-root DIR: /flash is DIR/flash (made), /sd is DIR/sd when there. */
    ServerFsMount mounts[2]; uint32_t mount_count = 0;
    FsDir *dirs[2] = { NULL, NULL };
    char flash[PATH_MAX], sd[PATH_MAX];
    int result = EXIT_FAIL;
    LocalPeer lp; memset(&lp, 0, sizeof lp);
    if (fs_root) {
        struct stat st;
        if (snprintf(flash, sizeof flash, "%s/flash", fs_root) >= (int)sizeof flash ||
            snprintf(sd, sizeof sd, "%s/sd", fs_root) >= (int)sizeof sd) { fail("--fs-root too long"); goto done; }
        if ((mkdir(fs_root, 0755) && errno != EEXIST) || (mkdir(flash, 0755) && errno != EEXIST) ||
            stat(flash, &st) || !S_ISDIR(st.st_mode)) {
            fail("--fs-root %s: cannot create the flash directory", fs_root); goto done;
        }
        /* The directories are opened here, as gogovm opens them: the
         * program's own files, without a server's ownership checks. */
        if (!(dirs[0] = fs_dir_open(&local_fs_host, NULL, flash, fs_quota, NULL))) {
            fail("--fs-root %s: cannot open the flash directory", fs_root); goto done;
        }
        mounts[mount_count++] = (ServerFsMount){ .domain = 1, .prefix = "/flash", .quota = -1,
            .backend = fs_dir_vfs(dirs[0]), .backend_ctx = dirs[0], .backend_at = fs_dir_at() };
        if (!profile && !stat(sd, &st) && S_ISDIR(st.st_mode) && (dirs[1] = fs_dir_open(&local_fs_host, NULL, sd, fs_quota, NULL)))
            mounts[mount_count++] = (ServerFsMount){ .domain = 1, .prefix = "/sd", .quota = -1,
                .backend = fs_dir_vfs(dirs[1]), .backend_ctx = dirs[1], .backend_at = fs_dir_at() };
    }
    /* The handler first: a stop during the setup below still cleans up
     * the temporary directory (the loop sees the flag). */
    struct sigaction action = {0}; action.sa_handler = on_signal; sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    sigaction(SIGINT, &action, NULL); sigaction(SIGTERM, &action, NULL);
    if (profile) {
        /* A board stops cleanly on a hang-up and on SIGQUIT (Ctrl-\) too. */
        struct sigaction hup = action; hup.sa_handler = on_hangup;
        sigaction(SIGHUP, &hup, NULL); sigaction(SIGQUIT, &hup, NULL);
    }
#if GOGO_LINUX_BOARD
    if (profile && !simulate) {
        char err[512];
        if (!(local_ports = board_linux_start(profile, err, sizeof err))) { fail("%s", err); goto done; }
        board_real = true;
    }
#endif
    ServerPeerConfig peer;
    if (!local_peer_make(&lp, &peer)) { fail("cannot set up the program's peer identity in a temporary directory"); goto done; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN); /* a closed socket or pipe is an error, not death */
    sigset_t signals, old;
    sigemptyset(&signals); sigaddset(&signals, SIGINT); sigaddset(&signals, SIGTERM);
    if (profile) { sigaddset(&signals, SIGHUP); sigaddset(&signals, SIGQUIT); }
    ServerRuntime *runtime = NULL;
    ServerResult rc = SERVER_IO;
    for (int attempt = 0; attempt < 5 && rc != SERVER_OK; attempt++) {
        if (attempt && !local_peer_config(&lp, &peer)) break; /* a new port: the last one was taken */
        ServerRuntimeConfig config; server_runtime_defaults(&config);
        config.write = local_output; config.local = local_ports; config.peer = &peer;
        config.fs_mounts = mounts; config.fs_mount_count = mount_count;
        config.fs_open = 4; /* a board's (and gogovm's) open files */
        if (pthread_sigmask(SIG_BLOCK, &signals, &old)) break;
        rc = server_runtime_new(&config, &entry.config, 1, &runtime);
        bool made = rc == SERVER_OK;
        if (made) rc = server_runtime_start(runtime);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (rc != SERVER_OK) { server_runtime_free(runtime); runtime = NULL; }
        if (!made) break; /* a configuration error: another port would not help */
    }
    if (rc != SERVER_OK) { fail("runtime setup failed (%d)", rc); goto done; }
    int stopped_by = 0;
    ServerDomainStats s;
    for (;;) {
        if (interrupted && !stopped_by) { stopped_by = interrupted; server_runtime_stop(runtime); }
        server_domain_stats(runtime, 0, &s);
        if (server_domain_terminal(s.state)) break;
        struct timespec delay = { .tv_nsec = 1000000 }; nanosleep(&delay, NULL);
    }
    server_runtime_stop(runtime); server_runtime_join(runtime);
    server_domain_stats(runtime, 0, &s);
    server_runtime_free(runtime);
    fflush(stdout);
    if (s.state == SERVER_DOMAIN_FAILED && s.error)
        result = s.error == GOGO_EREQUIRES ? LOCAL_MISSING : s.error == GOGO_EIMAGE || s.error == GOGO_EVERSION ? LOCAL_BAD_IMAGE : EXIT_FAIL;
    else result = s.main_exited ? local_status(s.main_code) : EXIT_OK;
    if (stopped_by) {
        local_peer_remove(&lp); free((void *)entry.config.image);
        fs_dir_close(dirs[0]); fs_dir_close(dirs[1]);
#if GOGO_LINUX_BOARD
        if (board_real) board_linux_stop();   /* the LCD dark, before dying by the signal */
#endif
        int sig = stopped_by == 2 ? SIGTERM : stopped_by == 3 ? SIGHUP : stopped_by == 4 ? SIGQUIT : SIGINT;
        /* A board exits with 128+N instead: over ssh (gogo run to a Pi) a
         * death by signal reaches the OpenSSH client as its own 255. */
        if (profile) return 128 + sig;
        /* Die by it, as gogovm does. */
        signal(sig, SIG_DFL); raise(sig);
    }
done:
    local_peer_remove(&lp);
    free((void *)entry.config.image);
    fs_dir_close(dirs[0]); fs_dir_close(dirs[1]);
#if GOGO_LINUX_BOARD
    if (board_real) board_linux_stop();
#endif
    (void)board_real;
    return result;
}

/* A flag's name without its dashes is a switch (no value). */
static bool switch_name(const char *a) {
    while (*a == '-') a++;
    return !strcmp(a, "h") || !strcmp(a, "help") || !strcmp(a, "help-all") || !strcmp(a, "star") || !strcmp(a, "print-limits") ||
        !strcmp(a, "simulate") || !strcmp(a, "provides");
}
/* Where the program image is (local mode: the first argument that is not
 * a flag, a flag's value or a command), or 0. Arguments after it are the
 * program's. A command is a bare word in the first place; an image named
 * like one is given as a path (./limits) or with its .ggb. */
static int image_index(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1]) { if (!switch_name(a)) i++; continue; }
        bool path = strchr(a, '/') || (strlen(a) > 4 && !strcmp(a + strlen(a) - 4, ".ggb"));
        if (i == 1 && !path && (!strcmp(a, "help") || !strcmp(a, "init-id") || !strcmp(a, "limits"))) return 0;
        return i;
    }
    return 0;
}

int main(int argc, char **argv) {
    set_prog(argv[0]);
    int image_at = image_index(argc, argv);
    if (!long_flags(image_at ? image_at : argc, argv)) return EXIT_FAIL;
    for (int i = 1; i < argc && !image_at; i++)
        if (!strcmp(argv[i], "--provides")) return local_provides(argc, argv);
    if (image_at) return local_main(argc, argv, image_at);
    if (argc < 2) return usage_error("missing a mode: --peer-config FILE or --star, with --domain ID:APP.ggb");
    if (argc > 1024) return usage_error("too many arguments (at most 1023)");
    const char *first = argv[1];
    if (!strcmp(first, "-h") || !strcmp(first, "--help") || !strcmp(first, "help")) { usage(stdout, false); return EXIT_OK; }
    if (!strcmp(first, "--help-all")) { usage(stdout, true); return EXIT_OK; }
    if (!strcmp(first, "init-id") || !strcmp(first, "--init-peer-id")) {
        if (argc != 3) return usage_error("%s takes one argument: the state directory (an absolute path)", first);
        return init_id(argv[2]);
    }
    bool limits_only = !strcmp(first, "limits");
    if (first[0] != '-' && !limits_only) return usage_error("unknown command %s (init-id, limits, help)", first);
    int result = EXIT_FAIL;
    uint32_t count = 0;
    uint64_t workers = 0, budget = 32, memory_mb = 64, max_actors = 0, stats_ms = 0, blocking_threads = 0, blocking_queue = 0, blocking_bytes = 0;
    uint64_t fs_open = SERVER_FS_OPEN_DEFAULT, fs_timeout_ms = 0;
    ServerFsMount mounts[MAX_MOUNTS]; char *mount_dirs[MAX_MOUNTS]; uint32_t mount_count = 0;
    bool print_limits = limits_only, star = alias == ALIAS_STAR;
    const char *peer_path = NULL, *peer_only = NULL; /* peer_only: a peer-mode flag given */
    bool peer_diag_all = false;
    ServerPeerConfig peer;
    ServerBudgetConfig limits; server_budget_config_defaults(&limits);
    bool rebuild_one = false; uint32_t rebuild_one_id = 0;
    ServerCpuList io_cpus = {{0}}, io_shard_cpus[SERVER_IO_THREADS_MAX]; bool io_cpu_set = false;
    uint64_t io_threads = 1; uint32_t io_shard_set = 0; /* --io-cpu N=LIST: bit N */ bool io_threads_set = false;
    memset(io_shard_cpus, 0, sizeof io_shard_cpus);
    Entry *entries = calloc(MAX_DOMAINS, sizeof *entries);
    if (!entries) return EXIT_FAIL;
    for (int i = limits_only ? 2 : 1; i < argc; i++) {
        const char *option = argv[i];
        if (!strcmp(option, "-h") || !strcmp(option, "--help")) { usage(stdout, false); result = EXIT_OK; goto cleanup; }
        if (!strcmp(option, "--help-all")) { usage(stdout, true); result = EXIT_OK; goto cleanup; }
        if (!strcmp(option, "--print-limits")) { print_limits = true; continue; }
        if (!strcmp(option, "--star")) { star = true; continue; }
        if (option[0] != '-') { usage_error("unexpected argument %s (flags are --name value)", option); goto cleanup; }
        if (limits_only && strcmp(option, "--limit")) { usage_error("limits takes only --limit KEY=VALUE, not %s", option); goto cleanup; }
        if (i + 1 == argc) {
            usage_error(flag_known(option) ? "%s needs a value" : "unknown flag %s", option); goto cleanup;
        }
        const char *value = argv[++i];
        if (!strcmp(option, "--fs")) {
            const char *why;
            if (mount_count == MAX_MOUNTS || !server_fs_mount_parse(value, &mounts[mount_count], &why)) {
                usage_error("invalid --fs %s (%s)", value, mount_count == MAX_MOUNTS ? "too many" : why);
                goto cleanup;
            }
            const char *dir = mounts[mount_count].dir;
            if (!(mount_dirs[mount_count] = strndup(dir, strcspn(dir, ",")))) goto cleanup;
            mounts[mount_count].dir = mount_dirs[mount_count];
            mount_count++;
            continue;
        }
        if (!strcmp(option, "--limit") && (!strncmp(value, "fs-open=", 8) || !strncmp(value, "fs-timeout-ms=", 14))) {
            bool open = value[3] == 'o';
            if (!number(value + (open ? 8 : 14), open ? SERVER_FS_OPEN_MAX : SERVER_FS_TIMEOUT_MAX, open ? &fs_open : &fs_timeout_ms) ||
                (open && !fs_open)) {
                usage_error("invalid --limit %s (fs-open 1..%u, fs-timeout-ms 0..%u)", value, SERVER_FS_OPEN_MAX, SERVER_FS_TIMEOUT_MAX);
                goto cleanup;
            }
            continue;
        }
        if (!strcmp(option, "--peer-config")) {
            if (peer_path) { usage_error("--peer-config given twice"); goto cleanup; }
            peer_path = value;
        } else if (!strcmp(option, "--limit")) {
            const char *field;
            if (server_budget_config_set(&limits, value, &field) != SERVER_OK) {
                usage_error("invalid --limit %s (key %s; '%s limits' lists the keys)", value, field, prog); goto cleanup;
            }
            peer_only = option;
        } else if (!strcmp(option, "--rebuild-on-usr1")) {
            uint64_t id;
            if (rebuild_one || !number(value, UINT32_MAX, &id)) goto bad;
            rebuild_one = true; rebuild_one_id = (uint32_t)id; peer_only = option;
        } else if (!strcmp(option, "--peer-diag")) {
            if (!strcmp(value, "all")) peer_diag_all = true;
            else if (strcmp(value, "conflicts")) goto bad;
            peer_only = option;
        } else if (!strcmp(option, "--domain")) {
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
        } else if (!strcmp(option, "--io-threads")) {
            if (io_threads_set) { usage_error("--io-threads given twice"); goto cleanup; }
            if (!number(value, SERVER_IO_THREADS_MAX, &io_threads) || !io_threads) goto bad;
            io_threads_set = true;
            peer_only = option;
        } else if (!strcmp(option, "--io-cpu")) {
            if (io_cpu_set) { usage_error("--io-cpu given twice"); goto cleanup; }
            if (!strchr(value, '=')) { if (!server_cpu_list_parse(value, &io_cpus)) goto bad; }
            else {
                /* One list per I/O thread: N=LIST;N=LIST (design §7.1). */
                char text[512]; if (strlen(value) >= sizeof text) goto bad;
                strcpy(text, value);
                for (char *item = strtok(text, ";"); item; item = strtok(NULL, ";")) {
                    char *eq = strchr(item, '='); uint64_t shard;
                    if (!eq) goto bad;
                    *eq = 0;
                    if (!number(item, SERVER_IO_THREADS_MAX-1, &shard) || (io_shard_set & (1u << shard)) ||
                        !server_cpu_list_parse(eq+1, &io_shard_cpus[shard])) goto bad;
                    io_shard_set |= 1u << shard;
                }
                peer_only = option;
            }
            for (uint32_t k = 0; k <= SERVER_IO_THREADS_MAX; k++) {
                const ServerCpuList *l = k < SERVER_IO_THREADS_MAX ? &io_shard_cpus[k] : &io_cpus;
                if (k < SERVER_IO_THREADS_MAX && !(io_shard_set & (1u << k))) continue;
                if (k == SERVER_IO_THREADS_MAX && io_shard_set) continue;
                int err = server_cpu_list_check(l);
                if (err == ENOTSUP) { usage_error("--io-cpu: pinning threads is supported on Linux only"); goto cleanup; }
                if (err) { usage_error("--io-cpu %s: a CPU this process may not use", value); goto cleanup; }
            }
            io_cpu_set = true;
        } else if (strcmp(option, "--set") && strcmp(option, "--config") && strcmp(option, "--cpu-limit") &&
                   strcmp(option, "--cpu") && strcmp(option, "--numa")) {
            usage_error("unknown flag %s", option); goto cleanup;
        }
        continue;
bad:
        usage_error("invalid %s %s", option, value); goto cleanup;
    }
    if (print_limits) {
        const char *field;
        if (server_budget_config_check(&limits, server_peer_bridge_frame_cost(), &field) != SERVER_OK) {
            usage_error("invalid --limit %s", field); goto cleanup;
        }
        char text[2048]; server_budget_config_format(&limits, text, sizeof text); fputs(text, stdout);
        printf("fs-open=%llu\nfs-timeout-ms=%llu\n", (unsigned long long)fs_open, (unsigned long long)fs_timeout_ms);
        result = EXIT_OK; goto cleanup;
    }
    /* The mode is explicit: a peer configuration, or the star. */
    if (star && peer_path) {
        if (alias == ALIAS_STAR) usage_error("--peer-config is for peer mode: run gogo-server, not gogoserver (the star)");
        else usage_error("--star and --peer-config exclude each other: the star runs compact images for v1 boards, "
                         "peer mode wide ones");
        goto cleanup;
    }
    if (!star && !peer_path) {
        usage_error("missing a mode: --peer-config FILE (servers that call each other) or --star (the v1 star)");
        goto cleanup;
    }
    bool peer_mode = peer_path != NULL;
    if (!peer_mode && peer_only) { usage_error("%s is for peer mode (--peer-config), not the star", peer_only); goto cleanup; }
    if (io_shard_set >> io_threads) {
        usage_error("--io-cpu names an I/O thread beyond --io-threads %llu (threads are 0..%llu)",
            (unsigned long long)io_threads, (unsigned long long)io_threads-1); goto cleanup;
    }
    if (alias == ALIAS_PEER_TLS && !GOGO_PEER_TLS) {
        fail("this build has no TLS (make server PEER_TLS=0): build it with OpenSSL, or run gogo-server"); goto cleanup;
    }
    uint32_t most = peer_mode ? SERVER_PEER_DOMAINS : MAX_DOMAINS;
    if (!count || count > most) {
        usage_error("%s takes 1..%u --domain ID:APP.ggb", peer_mode ? "peer mode" : "the star", most); goto cleanup;
    }
    if (workers && workers != count) {
        usage_error("--workers %llu does not match the %u domains (it is optional)", (unsigned long long)workers, count);
        goto cleanup;
    }
    for (uint32_t i = 0; i < mount_count; i++) {
        if (!find(entries, count, mounts[i].domain)) {
            usage_error("--fs %u:%s names no declared domain", mounts[i].domain, mounts[i].prefix); goto cleanup;
        }
        for (uint32_t j = 0; j < i; j++) if (mounts[j].domain == mounts[i].domain && !strcmp(mounts[j].prefix, mounts[i].prefix)) {
            usage_error("--fs %u:%s given twice", mounts[i].domain, mounts[i].prefix); goto cleanup;
        }
    }
    {
        const char *why; uint32_t bad;
        int err = server_fs_root_check(mounts, mount_count, &why, &bad);
        if (err) {
            fail("--fs %u:%s=%s: %s (%s)", mounts[bad].domain, mounts[bad].prefix, mounts[bad].dir, why, strerror(err));
            goto cleanup;
        }
    }
    uint32_t rebuild_one_index = count;
    for (uint32_t i = 0; rebuild_one && i < count; i++) if (entries[i].config.id == rebuild_one_id) rebuild_one_index = i;
    if (rebuild_one && rebuild_one_index == count) { usage_error("--rebuild-on-usr1 names no declared domain"); goto cleanup; }
    if (peer_mode) {
        ServerPeerError peer_error = {0};
        if (server_peer_config_load(peer_path, &peer, &peer_error) != SERVER_OK) {
            fail("invalid peer config: field=%s line=%u errno=%d",
                 peer_error.field ? peer_error.field : "unknown", peer_error.line, peer_error.system_errno);
            goto cleanup;
        }
        if (peer.security == PEER_TLS && !GOGO_PEER_TLS) {
            fail("security=mutual-tls, but this build has no TLS (make server PEER_TLS=0): "
                 "use a build with OpenSSL, or security=experimental-hmac");
            goto cleanup;
        }
    }
    /* Resolve per-domain options after all declarations, independent of order. */
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i];
        if (flag_is_switch(option)) continue;
        const char *value = argv[++i];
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
        usage_error("invalid domain setting %s %s", option, value); goto cleanup;
    }
    ServerDomainConfig configs[MAX_DOMAINS];
    size_t image_total = 0;
    for (uint32_t i = 0; i < count; i++) {
        entries[i].config.step_budget = (uint32_t)budget;
        entries[i].config.vm.mem_limit = memory_mb * 1024u * 1024u;
        if (max_actors) {
            uint32_t top = server_domain_max_actors_for(&entries[i].config, peer_mode);
            if (max_actors > top) {
                usage_error("--max-actors must be 1..%u (actor and port PIDs share 65536 slots%s)", top,
                            peer_mode ? "" : "; the star keeps the top ones for node links");
                goto cleanup;
            }
            entries[i].config.vm.max_actors = (uint32_t)max_actors;
        }
        if (!read_image(&entries[i])) { fail("cannot load domain %u image %s", entries[i].config.id, entries[i].path); goto cleanup; }
        bool wide = server_image_wide(entries[i].config.image, entries[i].config.image_bytes);
        if (peer_mode && !wide) {
            fail("domain %u image does not require wide_identity: peer mode runs programs built with "
                 "'gogo build' (target host)", entries[i].config.id);
            goto cleanup;
        }
        if (!peer_mode && wide) {
            fail("domain %u image is built for peer mode (the wide identity): the star runs compact images, "
                 "built with 'gogo build -actor-identity compact'", entries[i].config.id);
            goto cleanup;
        }
        image_total += entries[i].config.image_bytes;
        if (image_total > 64u * 1024u * 1024u) { fail("image total exceeds 64 MiB"); goto cleanup; }
        configs[i] = entries[i].config;
    }
    Output out = { .entries = entries, .count = count };
    if (pthread_mutex_init(&out.mu, NULL)) goto cleanup;
    /* Workers inherit blocked termination signals. Only the controller
     * unblocks them, so the signal flag has one reader/writer thread. */
    sigset_t signals, old;
    sigemptyset(&signals); sigaddset(&signals, SIGINT); sigaddset(&signals, SIGTERM);
    if (peer_mode) sigaddset(&signals, SIGHUP);
    if (rebuild_one) sigaddset(&signals, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &signals, &old)) { pthread_mutex_destroy(&out.mu); goto cleanup; }
    /* SA_RESTART: a signal that arrives while the controller is blocked
     * writing to a full stderr pipe must not fail that write with EINTR.
     * stdio keeps the stream's error flag afterwards (macOS then refuses
     * every later fprintf), which silently lost the final drain report. The
     * loop's nanosleep still returns early, so stops stay prompt. */
    struct sigaction action = {0}; action.sa_handler = on_signal; sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    sigaction(SIGINT, &action, NULL); sigaction(SIGTERM, &action, NULL);
    if (peer_mode) sigaction(SIGHUP, &action, NULL);
    if (rebuild_one) sigaction(SIGUSR1, &action, NULL); /* otherwise SIGUSR1 keeps its default */
    ServerRuntimeConfig config; server_runtime_defaults(&config);
    config.ctx = &out; config.write = output; config.io_cpus = io_cpus; config.io_threads = (uint32_t)io_threads;
    memcpy(config.io_shard_cpus, io_shard_cpus, sizeof config.io_shard_cpus);
    config.fs_mounts = mounts; config.fs_mount_count = mount_count;
    config.fs_open = (uint32_t)fs_open; config.fs_timeout_ms = (uint32_t)fs_timeout_ms;
    if (blocking_threads) config.blocking.threads = (uint32_t)blocking_threads;
    if (blocking_queue) config.blocking.queue_capacity = (uint32_t)blocking_queue;
    if (blocking_bytes) config.blocking.max_bytes = (size_t)blocking_bytes;
    if (mount_count && config.blocking.max_bytes < server_fs_request_cost()) {
        usage_error("--blocking-bytes must be at least %zu with --fs (one 64 KiB file request)", server_fs_request_cost());
        pthread_sigmask(SIG_SETMASK, &old, NULL); pthread_mutex_destroy(&out.mu); goto cleanup;
    }
    uint32_t outstanding = config.blocking.queue_capacity + config.blocking.threads;
    if (config.blocking.client_tasks > outstanding) config.blocking.client_tasks = outstanding;
    if (peer_mode) {
        config.peer = &peer; config.budget = limits;
        const char *field;
        if (server_runtime_budget_check(&config, configs, count, &field) != SERVER_OK) {
            usage_error("invalid --limit %s", field);
            pthread_sigmask(SIG_SETMASK, &old, NULL); pthread_mutex_destroy(&out.mu); goto cleanup;
        }
    }
    ServerRuntime *runtime = NULL;
    ServerResult rc = server_runtime_new(&config, configs, count, &runtime);
    if (rc == SERVER_OK) rc = server_runtime_start(runtime);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != SERVER_OK) {
        fail("runtime setup failed (%d)", rc);
        server_runtime_free(runtime); pthread_mutex_destroy(&out.mu); goto cleanup;
    }
    bool reported[MAX_DOMAINS] = {0};
    uint64_t next_stats = now_ms();
    result = EXIT_OK;
    /* SIGHUP rolling rebuild: one domain at a time, never during a stop.
     * Each rebuilt domain must run and become business-Ready within
     * app-drain-ms before the next one drains; otherwise, or when a restart
     * fails, the rebuild stops, is reported, and the exit status becomes 1. */
    uint32_t rebuild = UINT32_MAX;
    /* --rebuild-on-usr1 runs the same machine over one domain. A request
     * waits while a rebuild is in progress (either kind) and is dropped by
     * a stop; a finished or failed domain is skipped, as with SIGHUP. */
    uint32_t rebuild_end = count;
    uint64_t rebuild_boot = 0, ready_until = 0;
    uint32_t ready_ms = peer_mode && peer.app_drain_ms ? peer.app_drain_ms : 5000;
    for (;;) {
        if (interrupted) { server_runtime_stop(runtime); rebuild = UINT32_MAX; }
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
                if (rc != SERVER_OK) { result = EXIT_FAIL; rebuild = rebuild_end; break; }
                reported[rebuild] = false; rebuild_boot = 0; ready_until = now_ms() + ready_ms; break;
            }
            pthread_mutex_lock(&out.mu);
            fprintf(stderr, "server rebuild_failed domain=%u boot=%llu reason=%s\n", s.id, (unsigned long long)s.boot, problem);
            pthread_mutex_unlock(&out.mu);
            result = EXIT_FAIL; rebuild = rebuild_end; ready_until = 0;
        }
        if (rebuild >= rebuild_end) rebuild = UINT32_MAX;
        bool all = true, stats = stats_ms && now_ms() >= next_stats;
        for (uint32_t i = 0; i < count; i++) {
            ServerDomainStats s; server_domain_stats(runtime, i, &s);
            bool done = server_domain_terminal(s.state);
            if (s.state == SERVER_DOMAIN_FAILED) result = EXIT_FAIL;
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
            /* One line per I/O shard (design §7.6): its connections, frames,
             * bytes and thread CPU time, so an imbalance is visible. */
            for (uint32_t x = 0; peer_mode && x < server_runtime_io_shards(runtime); x++) {
                ServerPeerShardStats sh; if (!server_runtime_io_shard_stats(runtime, x, &sh)) continue;
                fprintf(stderr, "server io%u connections=%u rx_frames=%llu tx_frames=%llu rx_bytes=%llu tx_bytes=%llu busy_ms=%llu probe_ack=%llu\n",
                    x, sh.connections, (unsigned long long)sh.rx_frames, (unsigned long long)sh.tx_frames,
                    (unsigned long long)sh.rx_bytes, (unsigned long long)sh.tx_bytes,
                    (unsigned long long)(sh.busy_ns/1000000u), (unsigned long long)sh.probe_ack);
            }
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
            if (peer_mode) report_budget(runtime);
            pthread_mutex_unlock(&out.mu);
            next_stats = now_ms() + stats_ms;
        }
        if (all && rebuild == UINT32_MAX) break;
        struct timespec delay = { .tv_nsec = 10000000 }; nanosleep(&delay, NULL);
    }
    server_runtime_stop(runtime); server_runtime_join(runtime);
    clearerr(stdout); clearerr(stderr); /* workers are joined: the final report owns stdio */
    ServerPeerDrainStats drain; ServerPeerNetworkStats peers;
    if (server_runtime_peer_drain_stats(runtime, &drain) && server_runtime_peer_stats(runtime, &peers))
        fprintf(stderr, "server drain_done=%u drain_timeout=%u unflushed_frames=%zu unflushed_wire_bytes=%llu leave_sent=%llu leave_received=%llu leave_tombstones=%llu leave_unrecorded=%llu app_drain=%u app_drain_timeout=%u app_drain_pending=%u\n",
            drain.done, drain.timed_out, drain.unflushed_frames, (unsigned long long)drain.unflushed_wire_bytes, (unsigned long long)peers.leave_sent,
            (unsigned long long)peers.leave_received, (unsigned long long)peers.leave_tombstones,
            (unsigned long long)peers.leave_unrecorded, drain.app_started, drain.app_timed_out, drain.app_pending);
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
