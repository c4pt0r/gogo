/* Process-level peer transport. Drive each network on ONE I/O owner,
 * separately from VM workers. Callbacks may publish host buffers/control
 * state only; they must never access a VM, Actor, term, heap or language
 * codec.
 *
 * I/O shards (design docs/plans/2026-12-02-server-scaling-design.md §7):
 * several networks, each driven by its own thread, can share one
 * ServerPeerControl, the process's peer-keyed state (leases, candidates,
 * identity diagnostics, membership, admission). A connection belongs to one
 * network from its first byte: shard 0 owns the listener and passes each
 * accepted descriptor, before reading from it, to the shard chosen by
 * server_peer_shard_for; a peer is dialed by the shard its slot maps to.
 * Shard 0 also runs discovery and holds the shared diagnostics; the other
 * shards report their own pending connections only. */
#ifndef GOGO_SERVER_PEER_NETWORK_H
#define GOGO_SERVER_PEER_NETWORK_H
#include "peer_host.h"
#include "reactor.h"
typedef struct ServerPeerNetwork ServerPeerNetwork;
typedef struct ServerPeerControl ServerPeerControl;
#define SERVER_PEER_SHARDS_MAX 16u
/* The shard of the index-th accepted connection, or of peer slot index:
 * every shard but 0 twice per round of 2*shards-1, shard 0 once (it also
 * runs the listener, discovery and diagnostics). 0 when shards <= 1. */
uint32_t server_peer_shard_for(uint32_t shards, uint32_t index);
typedef struct ServerPeerToken { uint32_t peer; uint64_t generation; Peer128 session; } ServerPeerToken;
typedef struct ServerPeerInfo {
    ServerPeerToken token;
    Peer128 peer, boot;
    PeerNegotiated negotiated;
} ServerPeerInfo;
typedef struct ServerPeerCallbacks {
    void *ctx;
    /* Borrowed for this call; immutable bytes must be copied before return.
     * Non-OK up/frame result fences the exact connection (frame STALE is a
     * harmless discard). up may partially
     * publish routes: down still follows exactly once on any failure. */
    PeerResult (*up)(void *ctx, ServerPeerNetwork *, const ServerPeerInfo *);
    PeerResult (*frame)(void *ctx, ServerPeerNetwork *, const ServerPeerInfo *, const PeerFrame *);
    /* Reliable, nonallocating terminal publication to affected consumers.
     * After ALL old worker routes/queues/pending/watches are cleaned, the
     * I/O owner must receive their acknowledgments and call cleaned(). */
    void (*down)(void *ctx, ServerPeerNetwork *, const ServerPeerInfo *, PeerResult);
} ServerPeerCallbacks;
typedef struct ServerPeerNetworkConfig {
    ServerReactorConfig reactor;
    size_t rx_items, rx_bytes;
    uint64_t capabilities; /* implemented codec/transport features; identity + Ref64 mandatory */
    int command_fd; /* optional borrowed controller inbox fd, -1 if absent;
                     * readiness wakes step, caller drains/acks its own inbox */
    uint64_t required; /* authenticated mandatory capabilities; includes IDENTITY */
    /* Optional accounting parent (budget.h). When set, the RX inbox is node
     * "net.rx": Actor frames are DATA and may not use its 1/8 control
     * headroom or the process reserve; other frames are CONTROL (classified
     * by their type byte before allocation). Each TLS session charges
     * tls_connection_bytes to "tls" at admission and each discovery exchange
     * its member storage to "discovery". Refusal ends that connection
     * attempt with PEER_FULL. The reactor's own budget fields still apply. */
    struct ServerBudget *budget;
    size_t tls_connection_bytes;
    /* Optional shared state of several I/O shards, and this network's shard
     * (below server_peer_control_shards). NULL: a private control, one shard. */
    ServerPeerControl *control;
    uint32_t shard;
} ServerPeerNetworkConfig;
typedef struct ServerPeerNetworkStats {
    uint64_t dial_attempts, accepted, rejected, authenticated, disconnected, rx_frames, tx_frames;
    uint32_t active, pending, cleanup_waiting;
    int listener_errno;
    ServerReactorStats io;
    uint64_t heartbeat_sent, heartbeat_received, pongs_received, pongs_stale, heartbeat_timeouts;
    uint64_t heartbeat_rtt_max_ms, owner_lag_events, owner_lag_ms;
    uint32_t heartbeat_active; /* active connections with negotiated heartbeat */
    uint64_t discovery_attempts, discovery_syncs, discovery_served, discovery_failed, member_rejected;
    uint64_t anti_entropy_attempts, anti_entropy_syncs, delta_sent, delta_received, delta_dropped;
    uint32_t members;
    uint8_t discovery_state; /* 0 static, 1 joining, 2 joined, 3 bootstrap */
    uint64_t leave_sent, leave_received, leave_tombstones, leave_unrecorded;
    uint64_t profile_rejected; /* connections ended by PEER_PROFILE (compact/wide identity mismatch) */
    /* Identity/candidate diagnostics; see server_peer_network_diag_next. */
    uint64_t dial_deferred, dial_refused, accept_refused, pending_timeouts;
    uint64_t identity_conflicts, conflicts_concurrent, conflicts_replaced, conflicts_dropped, conflicts_unverified;
    /* Dial plans under the control lock (a pass re-plans only after a change
     * that can start or stop a dial, or at a deadline). */
    uint64_t dial_plans;
} ServerPeerNetworkStats;

/* Bounded owner-local identity and candidate diagnostics. These are
 * observations only: recording or reading them never admits, evicts, fences
 * or reorders a session. Times are absolute CLOCK_MONOTONIC milliseconds
 * (zero means absent); readers subtract their own now_ms. */
#define SERVER_PEER_RIVALS 16u    /* rejected connections for an active PeerID */
#define SERVER_PEER_DECISIONS 32u /* aggregated dial/admission decisions and outcomes */
enum { SERVER_PEER_DIAG_CANDIDATE = 1, SERVER_PEER_DIAG_SEED, SERVER_PEER_DIAG_MEMBER,
       SERVER_PEER_DIAG_PENDING, SERVER_PEER_DIAG_CONFLICT, SERVER_PEER_DIAG_DECISION };
/* Candidate address source. */
enum { SERVER_PEER_SOURCE_STATIC = 1, SERVER_PEER_SOURCE_SEED, SERVER_PEER_SOURCE_OWNER,
       SERVER_PEER_SOURCE_RELAY, SERVER_PEER_SOURCE_INBOUND };
/* Candidate state, computed when read. */
enum { SERVER_PEER_CAND_IDLE = 1, SERVER_PEER_CAND_BACKOFF, SERVER_PEER_CAND_DIALING,
       SERVER_PEER_CAND_ACTIVE, SERVER_PEER_CAND_CLEANUP, SERVER_PEER_CAND_INBOUND,
       SERVER_PEER_CAND_NO_ADDRESS };
/* Pending connection state and role. */
enum { SERVER_PEER_PEND_CONNECTING = 1, SERVER_PEER_PEND_TLS, SERVER_PEER_PEND_HELLO,
       SERVER_PEER_PEND_HANDSHAKE, SERVER_PEER_PEND_DISCOVERY };
enum { SERVER_PEER_ROLE_DIAL = 1, SERVER_PEER_ROLE_ACCEPT, SERVER_PEER_ROLE_SEED };
/* Conflict kind (role field) and state. PEER: a connection for a PeerID that
 * already has an active/claimed session; BOOT: two verified, live owner
 * instances of one PeerID in metadata; NAME: two instances announce one name
 * (reported by the worker bridge). CONCURRENT means the active session proved
 * liveness after an authenticated rival appeared; UNVERIFIED is the same
 * evidence for a rival known only from an unauthenticated HMAC HELLO;
 * REPLACED means a different boot (possibly the rival itself) later became
 * active, as in a restart; ENDED means the active session ended. A rival seen
 * while the lease was only claimed is never proven by a later PONG. */
enum { SERVER_PEER_CONFLICT_PEER = 1, SERVER_PEER_CONFLICT_BOOT, SERVER_PEER_CONFLICT_NAME };
enum { SERVER_PEER_CONFLICT_SUSPECT = 1, SERVER_PEER_CONFLICT_CONCURRENT, SERVER_PEER_CONFLICT_REPLACED,
       SERVER_PEER_CONFLICT_ENDED, SERVER_PEER_CONFLICT_SAME_BOOT, SERVER_PEER_CONFLICT_LIVE,
       SERVER_PEER_CONFLICT_UNVERIFIED };
enum { SERVER_PEER_DECISION_ALLOWED = 1, SERVER_PEER_DECISION_DEFERRED, SERVER_PEER_DECISION_REFUSED,
       SERVER_PEER_DECISION_FAILED };
enum { SERVER_PEER_REASON_NONE, SERVER_PEER_REASON_BACKOFF, SERVER_PEER_REASON_PASS_LIMIT,
       SERVER_PEER_REASON_PENDING_FULL, SERVER_PEER_REASON_SLOTS_FULL, SERVER_PEER_REASON_CLEANUP,
       SERVER_PEER_REASON_DISCOVERY_FULL, SERVER_PEER_REASON_PACING, SERVER_PEER_REASON_PEER_SLOTS,
       SERVER_PEER_REASON_ADDRESS, SERVER_PEER_REASON_RESULT /* see result */ };
typedef struct ServerPeerDiag {
    uint8_t kind, state, source, role, decision, reason;
    bool verified, connected, left; /* MEMBER flags; verified also marks an authenticated rival */
    int32_t result; /* last PeerResult outcome; -1 when none */
    uint32_t slot, failures;
    uint64_t count, revision; /* observations / owner revision */
    uint64_t first_ms, last_ms, deadline_ms; /* deadline: retry, timeout or TTL expiry */
    Peer128 peer, boot, other_peer, other_boot; /* conflict: active/first vs rival/second */
    ServerPeerAddress address, other_address;
    char name[32], other_name[32];
} ServerPeerDiag;
/* Owner-only. Cursor starts at 0; skips empty slots; false ends. Every
 * section has a fixed bound, see server_peer_network_diag_capacity. Shard 0
 * reports every section (its own pending connections); another shard only
 * its pending connections. Pending entries carry shard*capacity+end as slot. */
bool server_peer_network_diag_next(ServerPeerNetwork *, uint32_t *cursor, ServerPeerDiag *out);
uint32_t server_peer_network_diag_capacity(const ServerPeerNetwork *);
/* Upper bound of the above for any network built from this configuration. */
uint32_t server_peer_diag_capacity(const ServerPeerConfig *);
/* The pending section's bound per shard (what another shard reports). */
uint32_t server_peer_diag_pending_capacity(const ServerPeerConfig *);
/* Changes whenever a diagnostic entry may have changed (except clock ages). */
uint64_t server_peer_network_diag_version(const ServerPeerNetwork *);
/* Stable key=value text, one line without newline; truncates safely. */
void server_peer_diag_format(const ServerPeerDiag *, uint64_t now_ms, char *out, size_t size);
void server_peer_network_defaults(ServerPeerNetworkConfig *config);
/* Shared state for `shards` networks built from the same host and a config
 * equal to theirs apart from shard. With a budget and more than one shard,
 * it creates the parents "net.rx", "net.tx" and "tls" (each with the
 * configured total) under config->budget; each shard's own nodes
 * ("net.rx.N", "net.tx.N", "tls.N") get the full limits under them. Free
 * only after every network built on it. */
ServerResult server_peer_control_new(const ServerPeerHost *host, const ServerPeerNetworkConfig *config,
                                     uint32_t shards, ServerPeerControl **out);
uint32_t server_peer_control_shards(const ServerPeerControl *);
void server_peer_control_free(ServerPeerControl *);
/* Adds every counter of in to sum (heartbeat_rtt_max_ms: the larger; the
 * discovery state and listener errno: the nonzero one). */
void server_peer_network_stats_add(ServerPeerNetworkStats *sum, const ServerPeerNetworkStats *in);
/* Binds/listens synchronously (shard 0), or rolls back all network setup.
 * Borrows host (must outlive network) and callback context. No thread is created:
 * runtime assigns one process I/O owner, with this SAME reactor for socket
 * framing and handshake/session security. All APIs below are owner-only.
 * Configuration is immutable; stable bounded slots own one lease per PeerID.
 * Discovery slots retain generation counters and wait for complete cleanup
 * before reuse. TLS discovery exchanges never publish Actor routes. */
ServerResult server_peer_network_new(const ServerPeerHost *host, const ServerPeerNetworkConfig *config,
                                     const ServerPeerCallbacks *callbacks, ServerPeerNetwork **out);
/* Bounded I/O/control pass. timeout_ms<0 waits until next internal deadline
 * or readiness. Returns CLOSED after stop; IO on fatal poller/listener error.
 * up/frame/down may send, fail or acknowledge; cannot step/stop/free again. */
ServerResult server_peer_network_step(ServerPeerNetwork *network, int timeout_ms);
/* The peer's active session if it lives on this network (shard). */
bool server_peer_network_peer(ServerPeerNetwork *network, uint32_t peer, ServerPeerInfo *out);
/* Accept complete frame into bounded transport or close this connection.
 * Acceptance is not delivery/ACK; never retry an accepted frame on reconnect.
 * Domain/Actor permissions and codec validation remain the worker adapter's
 * responsibility; this layer authenticates the full frame and peer session.
 * PING/PONG/MEMBERS/LEAVE are controller-owned and cannot be submitted here. */
PeerResult server_peer_network_send(ServerPeerNetwork *network, const ServerPeerToken *token, const PeerFrame *frame);
/* Reserve before encoding/sequence assignment. FULL/BUSY/NOMEM means no
 * bytes accepted; caller may retry the same frame on this exact session.
 * Actor traffic respects control headroom, CREDIT may use it. */
PeerResult server_peer_network_try_send(ServerPeerNetwork *, const ServerPeerToken *, const PeerFrame *);
PeerResult server_peer_network_fail(ServerPeerNetwork *network, const ServerPeerToken *token, PeerResult reason);
PeerResult server_peer_network_cleaned(ServerPeerNetwork *network, const ServerPeerToken *token);
/* This shard's counters; shard 0 also reports the shared (control) ones, so
 * the sum over shards counts everything once. */
void server_peer_network_stats(ServerPeerNetwork *network, ServerPeerNetworkStats *out);
/* Owner-only shutdown stages. Quiesce closes the listener and cancels pending
 * joins/dials/discovery; active sessions still carry existing Actor traffic.
 * Leave seals further sends and queues one exact-owner LEAVE per active peer.
 * Keep stepping until peers close/fail and TX storage is released; drained
 * does NOT promise delivery or application completion. Caller must enforce
 * an absolute deadline and stop; an unresponsive peer may never close. */
void server_peer_network_quiesce(ServerPeerNetwork *);
void server_peer_network_leave(ServerPeerNetwork *);
bool server_peer_network_drained(ServerPeerNetwork *);
void server_peer_network_stop(ServerPeerNetwork *network);
/* Callback contexts/inboxes remain alive through free. Stops transports and
 * publishes down for every announced session; does not wait for worker ACKs.
 * No subsequent API calls permitted, including callbacks after return. */
void server_peer_network_free(ServerPeerNetwork *network);
#endif
