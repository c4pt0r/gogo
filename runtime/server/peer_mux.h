/* Domain routing on the process I/O owner. No VM, language codec or Actor
 * access here. A worker adapter publishes host buffers in these callbacks. */
#ifndef GOGO_SERVER_PEER_MUX_H
#define GOGO_SERVER_PEER_MUX_H
#include "peer_network.h"
typedef struct ServerPeerMux ServerPeerMux;
typedef struct ServerPeerRouteToken {
    uint32_t slot;
    uint64_t generation;
    Peer128 session;
} ServerPeerRouteToken;
typedef struct ServerPeerRoute {
    ServerPeerRouteToken token;
    ServerPeerInfo connection;
    PeerDomain remote;
    char name[32]; /* authenticated peer name, not an Actor service name */
    bool status_known, business_ready;
    uint64_t directory; /* published lookup Actor, zero when absent */
} ServerPeerRoute;
typedef struct ServerPeerMuxCallbacks {
    void *ctx;
    /* All arguments borrowed until return. No callback may step, stop,
     * free, or change local domains. send/fail/cleaned are permitted.
     * up/frame/credit errors close the peer; frame/credit STALE is a harmless discard.
     * up publishes to every local worker; partial failure still gets down. */
    PeerResult (*up)(void *ctx, ServerPeerMux *, const ServerPeerRoute *);
    PeerResult (*frame)(void *ctx, ServerPeerMux *, const ServerPeerRoute *, const PeerFrame *);
    /* Admission is already fenced. Publish reliable, allocation-free
     * terminal state to every consumer, even if up only partly succeeded.
     * cleaned follows only after ALL old worker routes and queues retire. */
    void (*down)(void *ctx, ServerPeerMux *, const ServerPeerRoute *, PeerResult);
    /* Optional CREDIT handler. Header domain instances are validated just
     * like Actor frames; the route identifies the remote source. */
    PeerResult (*credit)(void *ctx, ServerPeerMux *, const ServerPeerRoute *, const PeerFrame *);
    /* Optional metadata update: DOMAIN_STATUS or DIRECTORY. A directory
     * announcement need not imply status_known or business_ready. */
    void (*status)(void *ctx, ServerPeerMux *, const ServerPeerRoute *);
} ServerPeerMuxCallbacks;
typedef struct ServerPeerMuxConfig {
    ServerPeerNetworkConfig network;
    uint32_t max_local_domains; /* 1..256 IDs retained for this process boot */
    uint32_t max_peer_domains; /* 1..256 distinct IDs per peer session */
    uint32_t max_routes; /* 1..65536 active + retiring instances, process total */
    /* Optional, for I/O shards (design §7.2): peer slot p's routes take the
     * fixed slots [p*routes_per_peer, (p+1)*routes_per_peer), so each shard
     * allocates for the peers it holds without a shared allocator. 0: one
     * pool for every peer. Needs peer capacity * routes_per_peer <= max_routes. */
    uint32_t routes_per_peer;
    /* Optional, max_routes entries shared by the muxes of every shard: the
     * last generation of each route slot, so a slot's generations keep
     * rising when its peer reconnects on another shard. A slot's entry is
     * written only by the shard whose connection holds the peer's lease,
     * and the lease's hand-off (under the control lock) orders the old
     * shard's last write before the new shard's first. */
    uint64_t *route_generations;
} ServerPeerMuxConfig;
typedef struct ServerPeerMuxStats {
    uint32_t local_domains, active_routes, retiring_routes;
    uint64_t domain_ups, domain_downs, stale_frames;
    ServerPeerNetworkStats network;
} ServerPeerMuxStats;

/* DOMAIN_UP/DOWN payload: domain:u32 LE, boot:u64 LE; no extra bytes.
 * All control header domain fields are zero. PeerID/PeerBoot are bound to
 * the authenticated session, never accepted from an announcement payload. */
#define SERVER_PEER_DOMAIN_BYTES 12u
#define SERVER_PEER_STATUS_BYTES 48u
/* DIRECTORY: domain:u32 LE, boot:u64 LE, directory ActorID:u64 LE.
 * ActorID zero withdraws the directory; the main door remains unchanged. */
#define SERVER_PEER_DIRECTORY_BYTES 20u
void server_peer_mux_defaults(ServerPeerMuxConfig *config);
/* Binds a real listener; borrows host and callback context until free.
 * DOMAIN_MUX must be present in both offered and required capabilities. */
ServerResult server_peer_mux_new(const ServerPeerHost *host, const ServerPeerMuxConfig *config,
                                 const ServerPeerMuxCallbacks *callbacks, ServerPeerMux **out);
/* All APIs owner-only. One connection per peer, independent of domain count. */
ServerResult server_peer_mux_step(ServerPeerMux *mux, int timeout_ms);
/* Call up only after that exact VM instance is ready to receive. A local
 * domain is committed even if sending its announcement closes a bad peer;
 * it is announced again on reconnect. Down affects only that domain.
 * Boots are opaque, nonzero, and must NEVER be reused during this PeerBoot.
 * Exact repeated up is idempotent; replacement requires an explicit down. */
PeerResult server_peer_mux_local_up(ServerPeerMux *mux, uint32_t domain, uint64_t boot);
PeerResult server_peer_mux_local_down(ServerPeerMux *mux, uint32_t domain, uint64_t boot);
/* Exact-instance owner status, independent of transport availability. Peer
 * name is immutable for the process; empty means unnamed. Ready is advisory. */
PeerResult server_peer_mux_local_status(ServerPeerMux *, uint32_t domain, uint64_t boot,
                                        const char name[32], bool business_ready);
/* Announce an explicitly exported query Actor, or zero to withdraw it. */
PeerResult server_peer_mux_local_directory(ServerPeerMux *, uint32_t domain, uint64_t boot, uint64_t actor);
bool server_peer_mux_find(ServerPeerMux *mux, const Peer128 *peer, uint32_t domain, ServerPeerRoute *out);
/* Retains the authenticated name while the peer session is active, even if
 * all of its domains have gone down. Never returns relayed membership names. */
bool server_peer_mux_peer_name(ServerPeerMux *, uint32_t peer, ServerPeerInfo *, char name[32]);
bool server_peer_mux_route(ServerPeerMux *mux, const ServerPeerRouteToken *token, ServerPeerRoute *out);
/* Actor frames only. Checks exact local source and remote target instances
 * before accepting bytes; worker codec/export checks are additionally required. */
PeerResult server_peer_mux_send(ServerPeerMux *mux, const ServerPeerRouteToken *token, const PeerFrame *frame);
/* Actor/CREDIT only. FULL/BUSY/NOMEM does not consume or sequence a frame. */
PeerResult server_peer_mux_try_send(ServerPeerMux *, const ServerPeerRouteToken *, const PeerFrame *);
PeerResult server_peer_mux_fail(ServerPeerMux *mux, const ServerPeerRouteToken *token, PeerResult reason);
/* Retiring route ACK; never acknowledges an active or replacement route.
 * A disconnected peer lease is released only when ALL its routes are ACKed.
 * Domain restart may publish a new route before the old route is ACKed:
 * worker adapters MUST process old terminals before new up/data events. */
PeerResult server_peer_mux_cleaned(ServerPeerMux *mux, const ServerPeerRouteToken *token);
void server_peer_mux_stats(ServerPeerMux *mux, ServerPeerMuxStats *out);
/* Owner-only read access for network diagnostics; never step/send through it. */
ServerPeerNetwork *server_peer_mux_network(ServerPeerMux *mux);
void server_peer_mux_quiesce(ServerPeerMux *mux);
void server_peer_mux_leave(ServerPeerMux *mux);
bool server_peer_mux_drained(ServerPeerMux *mux);
void server_peer_mux_stop(ServerPeerMux *mux);
/* Publishes remaining down callbacks; contexts must remain alive. Does not
 * wait for consumer ACKs: stop/join workers before destroying their inboxes. */
void server_peer_mux_free(ServerPeerMux *mux);
#endif
