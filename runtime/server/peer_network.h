/* Process-level peer transport. Drive on ONE I/O owner, separately
 * from VM workers. Callbacks may publish host buffers/control state only;
 * they must never access a VM, Actor, term, heap or language codec. */
#ifndef GOGO_SERVER_PEER_NETWORK_H
#define GOGO_SERVER_PEER_NETWORK_H
#include "peer_host.h"
#include "reactor.h"
typedef struct ServerPeerNetwork ServerPeerNetwork;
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
} ServerPeerNetworkStats;
void server_peer_network_defaults(ServerPeerNetworkConfig *config);
/* Binds/listens synchronously, or rolls back all network setup. Borrows
 * host (must outlive network) and callback context. No thread is created:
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
