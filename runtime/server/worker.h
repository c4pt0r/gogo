/* Fixed VM domains. Controller APIs never inspect live VM memory. */
#ifndef GOGO_SERVER_WORKER_H
#define GOGO_SERVER_WORKER_H
#include "reactor.h"
#include "budget.h"
#include "blocking.h"
#include "resolve.h"
#include "fs.h"
#include "../include/gogo.h"

typedef struct ServerRuntime ServerRuntime;
struct ServerPeerConfig;
struct PortDriver;
struct Vm;
typedef struct ServerSetting { const char *key, *value; } ServerSetting;
/* Local mode (gogo-server APP.ggb, what 'gogo run' starts on host): one
 * domain that is a program on this computer rather than a service. Its
 * board also has these ports (the screen, GPIO and the input simulations,
 * platform/unix/server_local.h); its output is the program's own; it ends
 * when its actors are done, as under gogovm (posts are closed, even in a
 * peer runtime), and main's exit does not stop it: main's exit code is
 * kept (ServerDomainStats.main_code). Hooks run on the domain's thread. */
typedef struct ServerLocalPorts {
    const struct PortDriver *const *ports; /* NULL-terminated, beside the domain's own */
    /* After the VM is made, before the image loads: install the ports'
     * event sources. wake(ctx) wakes the domain, from any thread. */
    bool (*attach)(struct Vm *vm, void (*wake)(void *ctx), void *ctx);
    void (*detach)(struct Vm *vm); /* after the VM stopped */
    /* Before the domain waits: true when it took input (step again first). */
    bool (*idle)(void);
    /* A descriptor the wait includes (-1: none), and its handler when readable. */
    int (*poll_fd)(void);
    void (*readable)(void);
    /* sys.Config for a key no setting has: its value's length (-1: none). */
    int32_t (*config_get)(const uint8_t *key, uint32_t len, uint8_t *out, uint32_t cap);
    /* Optional (NULL: none): called on every loop pass of the domain, busy
     * or not, before it decides whether to wait, with the monotonic now in
     * ms; must not block (a board reads its pending gpio edges here, so a
     * domain that never idles still sees them). */
    void (*pump)(uint64_t now_ms);
    /* true: the board lists /flash only, never /sd (a Linux board); false:
     * /flash and /sd, mounted or not. */
    bool flash_only;
} ServerLocalPorts;
/* The requirement names a local domain with these hooks provides (its
 * drivers, the local ones, its mounts, float), into out[0..cap); the
 * count, which may exceed cap. */
size_t server_local_provides(const ServerLocalPorts *local, const char **out, size_t cap);
typedef struct ServerDomainConfig {
    uint32_t id;
    const void *image;
    size_t image_bytes;
    const ServerSetting *settings;
    size_t setting_count;
    gogo_config vm;
    uint32_t step_budget, cpu_percent; /* 1..4096 passes; 1..100% of one core */
    int cpu, numa_node; /* -1: OS placement; explicit binding supported on Linux */
    /* The program's arguments (sys.Args; the key "\0args"): borrowed,
     * they must outlive the runtime. */
    const char *const *args;
    uint32_t arg_count;
} ServerDomainConfig;
/* A set of CPU numbers (0..1023) for thread placement; all zero: OS
 * placement. */
typedef struct ServerCpuList { uint64_t bits[16]; } ServerCpuList;
/* "2-5,18,20-21": false on a syntax error, a CPU above 1023 or no CPU. */
bool server_cpu_list_parse(const char *text, ServerCpuList *out);
/* 0 when every CPU of the list may run this process (Linux), EINVAL when
 * one may not, ENOTSUP where threads cannot be pinned. */
int server_cpu_list_check(const ServerCpuList *list);
/* Peer mode: the most I/O threads (equal to SERVER_PEER_SHARDS_MAX). */
#define SERVER_IO_THREADS_MAX 16u
typedef struct ServerRuntimeConfig {
    ServerReactorConfig reactor; /* v1 transport; the peer runtime takes TX limits from budget */
    ServerBudgetConfig budget;   /* peer runtime host-buffer capacities (budget.h) */
    const struct ServerPeerConfig *peer; /* optional (NULL: the v1 star); copied by new; wide build only */
    size_t max_image_bytes; /* sum of copied images */
    /* The I/O thread (peer mode gogo-io, star gogo-reactor) runs on these
     * CPUs; all zero: OS placement. start refuses (SERVER_INVALID) a list
     * server_cpu_list_check refuses. */
    ServerCpuList io_cpus;
    /* Peer mode: I/O threads (shards, design docs/plans/2026-12-02-server-
     * scaling-design.md §7), 1..SERVER_IO_THREADS_MAX; 0 means 1. Shard i
     * runs on io_shard_cpus[i] when that list is set, else on io_cpus. */
    uint32_t io_threads;
    ServerCpuList io_shard_cpus[SERVER_IO_THREADS_MAX];
    /* Bounded blocking pool shared by all domains (blocking.h). ops are
     * set by the runtime; threads/queue/bytes/budget hooks are the
     * caller's. Each domain incarnation is one pool client. new refuses
     * (SERVER_INVALID) max_input < 253 or max_output < 32: the resolve
     * port could never run. blocking.budget_ctx must stay valid until
     * server_runtime_free returns; no hook runs after that, even for a
     * lookup still stuck in the host resolver. */
    ServerBlockingConfig blocking;
    int blocking_grace_ms; /* free waits this long for running ops, then detaches */
    const ServerResolveHook *resolve; /* optional "resolve" port resolver; must outlive the pool */
    /* gogo/fs (fs.h): up to two mounts (/flash, /sd) per domain, by domain
     * id; copied by new, which opens each directory (the strings are not
     * kept) after server_fs_root_check. fs_open: files open at once per
     * domain, 1..SERVER_FS_OPEN_MAX (0: SERVER_FS_OPEN_DEFAULT); a call not
     * done after fs_timeout_ms (0: never) is Timeout. The requests run on
     * the blocking pool (op SERVER_FS_OP; new raises its per-task caps to
     * SERVER_BLOCKING_MAX_IO when any domain has a mount, and refuses a
     * blocking.max_bytes below server_fs_request_cost()). */
    const ServerFsMount *fs_mounts;
    uint32_t fs_mount_count, fs_open, fs_timeout_ms;
    /* Local mode (above): exactly one domain. NULL: a service runtime. The
     * local board lists /flash and /sd even without a mount (calls there
     * are NotMounted), as gogovm's does. */
    const ServerLocalPorts *local;
    void *ctx;
    /* Called on domain owners, possibly concurrently; must return promptly.
     * Bytes are borrowed for this call. No VM pointer is exposed. */
    void (*write)(void *ctx, uint32_t domain, uint64_t boot, int stream, const char *data, size_t size);
} ServerRuntimeConfig;
typedef enum ServerDomainState {
    SERVER_DOMAIN_NEW, SERVER_DOMAIN_STARTING, SERVER_DOMAIN_RUNNABLE,
    SERVER_DOMAIN_IDLE, SERVER_DOMAIN_THROTTLED, SERVER_DOMAIN_DONE,
    SERVER_DOMAIN_STOPPED, SERVER_DOMAIN_FAILED
} ServerDomainState;
/* Application lifecycle of one domain boot (peer runtime). RUNNING ->
 * DRAINING (admission closed, Ready withdrawn, participants notified by
 * stage) -> FLUSHING (domain drain: this domain's accepted sends leave the
 * host queues) or QUIESCED (process stop: waits for every local domain, then
 * the transport freezes and drains) -> STOPPED. The absolute deadline bounds
 * DRAINING and FLUSHING; at the deadline the VM is torn down regardless. */
typedef enum ServerLifecycle {
    SERVER_LIFECYCLE_RUNNING, SERVER_LIFECYCLE_DRAINING, SERVER_LIFECYCLE_FLUSHING,
    SERVER_LIFECYCLE_QUIESCED, SERVER_LIFECYCLE_STOPPED
} ServerLifecycle;
#define SERVER_DRAIN_STAGES 4u
typedef struct ServerDomainStats {
    uint32_t id;
    uint64_t boot;
    ServerDomainState state;
    int error, placement_errno;
    uint64_t step_calls, last_step_ns, cpu_ns, probe_ack, mem_used, mem_peak;
    ServerLifecycle lifecycle;
    bool drain_timed_out;     /* the application drain reached its deadline */
    uint32_t drain_pending;   /* participants not acknowledged when it ended */
    uint64_t drain_deadline_ms; /* monotonic; zero before a drain */
    /* Local mode: main's exit code once it crashed or exited with one
     * (1 for a crash, else exit(N)'s N); main_exited false: it ended Normal
     * or has not ended. */
    bool main_exited;
    int32_t main_code;
} ServerDomainStats;

void server_runtime_defaults(ServerRuntimeConfig *config);
/* Peer runtime: budget structure plus the optional process total
 * (total-bytes >= process-bytes + every domain's vm.mem_limit, which needs
 * a finite process-bytes). On failure *field names the configuration key. */
ServerResult server_runtime_budget_check(const ServerRuntimeConfig *config, const ServerDomainConfig *domains,
                                         uint32_t count, const char **field);
void server_domain_defaults(ServerDomainConfig *config);
/* The largest vm.max_actors (the domain's actor table; default 16384) that
 * new accepts for this config: actor and port PIDs share 65536 slots, so
 * 65536 - vm.max_ports (64512 with the default 1024 ports) in the peer
 * build; a v1 (gogo-server --star) domain also keeps its table below the node
 * links' remote PIDs, 61440 (book 6.2, as gogovm). */
uint32_t server_domain_max_actors(const ServerDomainConfig *config);
/* The same for a peer runtime (peer true: no node links) or a v1 one;
 * server_domain_max_actors is this build's default (peer in the wide build). */
uint32_t server_domain_max_actors_for(const ServerDomainConfig *config, bool peer);
/* Copies images and settings; 1..256 explicit domains, unique IDs.
 * vm.grant/fs_root are unsupported: a domain's storage is fs_mounts.
 * The wide build runs both: with config->peer, every image must declare
 * `wide_identity` (see server_image_wide); without one (the v1 star,
 * gogo-server --star) every image must be compact. Either is SERVER_INVALID
 * otherwise. The compact build refuses config->peer.
 * new/start/restart/join/free belong to one controller thread. */
#if GOGO_WIDE_IDENTITY
/* True only for a well-formed image requiring the wide identity profile. */
bool server_image_wide(const void *image, size_t bytes);
#endif
ServerResult server_runtime_new(const ServerRuntimeConfig *config, const ServerDomainConfig *domains,
                                uint32_t count, ServerRuntime **out);
ServerResult server_runtime_start(ServerRuntime *runtime);
/* A terminal domain can restart with the same immutable entry/config and a
 * strictly larger boot. Old stop/probe requests return STALE. */
ServerResult server_runtime_restart(ServerRuntime *runtime, uint32_t index);
void server_runtime_join(ServerRuntime *runtime);
void server_runtime_free(ServerRuntime *runtime); /* stop, join, reactor join, free */

/* Thread-safe until free begins. Stop/probe only publish control state.
 * Peer runtime: stop first drains applications (every domain DRAINING, then
 * QUIESCED, transport still open) up to app-drain-ms; when no participant is
 * joined the transport stops at once. Then admission closes, the transport
 * freezes the source instances, workers stop and I/O drains (drain-ms).
 * Repeated calls neither extend nor shorten either deadline. */
void server_runtime_stop(ServerRuntime *runtime);
ServerResult server_domain_stop(ServerRuntime *runtime, uint32_t index, uint64_t boot);
/* Graceful stop of one domain boot (peer runtime; v1 returns SERVER_INVALID):
 * the lifecycle above with deadline_ms (0 selects the configured
 * app-drain-ms). Ends STOPPED; server_runtime_restart then rebuilds it with
 * a new boot. Old PIDs stay invalid and nothing is replayed. A second call
 * can only shorten the deadline. STALE for another boot, CLOSED when the
 * domain is terminal or the process is stopping. */
ServerResult server_domain_drain(ServerRuntime *runtime, uint32_t index, uint64_t boot, uint32_t deadline_ms);
ServerResult server_domain_probe(ServerRuntime *runtime, uint32_t index, uint64_t boot, uint64_t *serial);
ServerResult server_domain_stats(ServerRuntime *runtime, uint32_t index, ServerDomainStats *stats);
ServerResult server_runtime_io_probe(ServerRuntime *runtime, uint64_t *serial);
void server_runtime_blocking_stats(ServerRuntime *runtime, ServerBlockingStats *stats);
/* A domain's gogo/fs counters, summed over its boots (false: no mounts). */
bool server_domain_fs_stats(ServerRuntime *runtime, uint32_t index, VfsAsyncStats *stats);
void server_runtime_io_stats(ServerRuntime *runtime, ServerReactorStats *stats);
/* One I/O shard (design docs/plans/2026-12-02-server-scaling-design.md
 * §7.6): its connections, frames and bytes, and its thread's CPU time. */
typedef struct ServerPeerShardStats {
    uint32_t connections;
    uint64_t rx_frames, tx_frames, rx_bytes, tx_bytes, busy_ns, probe_ack;
} ServerPeerShardStats;
uint32_t server_runtime_io_shards(ServerRuntime *runtime);
bool server_runtime_io_shard_stats(ServerRuntime *runtime, uint32_t shard, ServerPeerShardStats *stats);
#if GOGO_WIDE_IDENTITY
struct ServerPeerNetworkStats;
bool server_runtime_peer_stats(ServerRuntime *runtime, struct ServerPeerNetworkStats *stats);
typedef struct ServerLocalStats {
    uint32_t active_channels; /* bidirectional VM pairs, excludes same-VM sends */
    uint64_t sent_frames, sent_bytes, rejected_frames;
} ServerLocalStats;
bool server_runtime_local_stats(ServerRuntime *runtime, ServerLocalStats *stats);
typedef struct ServerPeerQueueStats {
    size_t held_frames, held_bytes, channels;
    uint64_t channel_rejected;
    uint64_t rejected_full;   /* queue refusals, including channel and budget */
    uint64_t budget_rejected; /* subset of rejected_full refused by the process budget */
    uint64_t fenced_full;     /* sessions/pairs the bridge fenced because a queue/budget was full */
    uint64_t fenced_nomem;    /* sessions/pairs fenced because buffer allocation failed */
    uint64_t late_replies;    /* Replies dropped because their Call had already completed */
    uint64_t credit_requests, credit_grants, credit_received;
    size_t credit_waiting, credit_buffers;
} ServerPeerQueueStats;
/* Aggregate process TX + all worker RX snapshots, sampled per inbox. Counts
 * include reservations and detached buffers; channels count occupied queue
 * slots rather than all established logical channels. */
bool server_runtime_peer_queue_stats(ServerRuntime *runtime, ServerPeerQueueStats *stats);
/* Budget tree (process cap and its queue/TLS/discovery nodes), sampled per
 * node: cursor starts at 0, false ends. refusal reports the latest refusal.
 * server_runtime_budget is the process node, an extension point for other
 * host components (e.g. a blocking pool) to add a child node with
 * server_budget_new; such a child must be freed before server_runtime_free. */
bool server_runtime_budget_next(ServerRuntime *runtime, uint32_t *cursor, ServerBudgetStats *stats);
bool server_runtime_budget_refusal(ServerRuntime *runtime, ServerBudgetRefusal *refusal);
ServerBudget *server_runtime_budget(ServerRuntime *runtime);
typedef struct ServerPeerDrainStats {
    bool started, done, timed_out;
    uint64_t deadline_ms;
    size_t unflushed_frames; /* process TX buffers still held at deadline */
    uint64_t unflushed_wire_bytes; /* charged network TX storage at deadline */
    /* Application drain of a process stop (server_runtime_stop). */
    bool app_started, app_timed_out;
    uint64_t app_deadline_ms; /* monotonic absolute */
    uint32_t app_pending;     /* participants unacknowledged at the deadline */
} ServerPeerDrainStats;
bool server_runtime_peer_drain_stats(ServerRuntime *runtime, ServerPeerDrainStats *stats);
typedef struct ServerPeerDomainInfo {
    gogo_wide_identity identity;
    char name[32];
    bool local, status_known, business_ready;
    bool draining; /* local domains only: application drain in progress */
    uint64_t directory; /* query ActorID in identity, zero when absent */
} ServerPeerDomainInfo;
typedef struct ServerPeerEventStats {
    uint64_t sequence, lost_reads;
    uint32_t capacity, journal_bytes, subscriptions;
    bool exhausted;
} ServerPeerEventStats;
bool server_runtime_peer_event_stats(ServerRuntime *, ServerPeerEventStats *);
typedef struct ServerPeerNameInfo {
    char peer_id[33], peer_boot[33], name[32];
    bool local;
} ServerPeerNameInfo;
/* Thread-safe live observations, not an atomic membership snapshot. Cursor
 * starts at 0; next skips empty/retiring slots, false ends enumeration.
 * Resolve checks ALL connected instances of name before choosing domain;
 * GOGO_E_EXISTS reports conflict, GOGO_E_BUSY means not business-ready. */
bool server_runtime_peer_domain_next(ServerRuntime *, uint32_t *cursor, ServerPeerDomainInfo *);
bool server_runtime_peer_name_next(ServerRuntime *, uint32_t *cursor, ServerPeerNameInfo *);
/* Identity/candidate diagnostics (peer_network.h ServerPeerDiag): candidates,
 * seeds, members with owner revisions, pending connections, PeerID/boot/name
 * conflicts with both parties, and aggregated dial decisions. Thread-safe
 * reads of a bounded snapshot refreshed by the I/O owner on change (at least
 * every second); like the other pages it is not an atomic membership view. */
struct ServerPeerDiag;
bool server_runtime_peer_diag_next(ServerRuntime *, uint32_t *cursor, struct ServerPeerDiag *);
int server_runtime_peer_resolve(ServerRuntime *, const char *name, uint32_t domain,
                                bool require_ready, ServerPeerDomainInfo *);
#endif
bool server_domain_terminal(ServerDomainState state);
const char *server_lifecycle_name(ServerLifecycle lifecycle);
const char *server_domain_state_name(ServerDomainState state);
#endif
