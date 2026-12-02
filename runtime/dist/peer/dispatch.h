/* Owner-thread native-wide Actor dispatcher. No socket, heap pointer or
 * VM pointer crosses into the reactor. A host controller installs routes
 * for authenticated remote sessions or trusted in-process worker bindings,
 * and serializes all calls with VM execution. */
#ifndef GOGO_PEER_DISPATCH_H
#define GOGO_PEER_DISPATCH_H
#include "value.h"
#include "../../vm/wide.h"
#if GOGO_WIDE_IDENTITY
typedef struct PeerDispatch PeerDispatch;
typedef struct PeerRouteToken { uint32_t slot; uint64_t generation; } PeerRouteToken;
typedef struct PeerRouteSpec {
    PeerDomain remote;
    Peer128 session;
    uint64_t connection; /* controller's non-reused connection incarnation */
    uint64_t capabilities;
    uint32_t max_frame;
    uint8_t ref_bits; /* always 64: route_up refuses anything else */
    /* The transport's own index of this route incarnation, opaque to the
     * dispatcher (its PeerRouteToken is the dispatcher's index): a direct
     * lookup key that the transport still verifies against its route. */
    uint32_t transport_slot;
    uint64_t transport_generation;
} PeerRouteSpec;
typedef struct PeerReservation {
    uint8_t *data;
    uint32_t capacity;
    void *ticket;
} PeerReservation;
typedef struct PeerTransport {
    void *ctx;
    /* Must verify exact authenticated remote session or trusted local worker
     * binding, including peer/boot/session/connection and both domain instances
     * when called again after admission. */
    bool (*ready)(void *ctx, const PeerRouteSpec *route);
    /* Reserve space/credit for one entire frame BEFORE value encoding.
     * data holds payload only; capacity >= requested payload capacity.
     * Failure leaves no reservation. No callback may reenter the VM or
     * dispatcher, GC, yield or deliver a message synchronously. */
    PeerResult (*reserve)(void *ctx, const PeerRouteSpec *route, uint32_t payload_capacity, PeerReservation *out);
    /* Takes the reservation on EVERY result. OK means the whole frame is
     * accepted into the bounded transport queue. Publish must verify the
     * route again as ready does (the dispatcher checks it once per
     * admission, not again before publishing). Failure must discard it;
     * if any bytes were submitted, fence/close that session, never replay.
     * Source/target fields are filled; sequence/MAC belong to transport. */
    PeerResult (*publish)(void *ctx, const PeerRouteSpec *route, PeerReservation *reservation, const PeerFrame *frame);
    void (*cancel)(void *ctx, PeerReservation *reservation);
    /* Reliable terminal fallback: fence/close this exact connection when
     * a critical control frame cannot be accepted. Must not reenter the
     * dispatcher. The controller eventually delivers route_down for every
     * domain sharing the failed connection. Never closes a replacement. */
    void (*fail)(void *ctx, const PeerRouteSpec *route, PeerResult reason);
} PeerTransport;
typedef struct PeerDispatchConfig {
    uint32_t max_routes, max_calls;
    PeerTransport transport;
    uint32_t max_watches; /* both monitor directions and link edges; zero disables new watches */
    /* The domain does not stay alive for peers: it ends when its own
     * actors can make no progress, as a program does (gogo-server's local
     * mode, which has no peers). Otherwise a live actor keeps it running
     * while the dispatcher accepts, since a peer may message it. */
    bool passive;
} PeerDispatchConfig;

/* Install once on a wide VM before actors/start. VM-owned bounded storage;
 * no detach/reset/reinstall. Failure leaves wide state unchanged. */
PeerResult peer_dispatch_install(Vm *vm, const PeerDispatchConfig *config, PeerDispatch **out);
/* VM bytes install allocates for the pending-Call and watch tables. */
uint64_t peer_dispatch_table_bytes(uint32_t max_calls, uint32_t max_watches);
/* Host has stopped listening and closed/fenced its transports: fence every route and
 * release the scheduler's external-input keepalive. Idempotent; terminal,
 * cannot restart this dispatcher. Identity/export lifetimes are unchanged. */
void peer_dispatch_stop(PeerDispatch *dispatch);
/* Route tokens never wrap/reuse; a stale async event cannot address a new
 * session. Conflict for an already active stable peer/domain, including a
 * different boot: complete route_down before installing its replacement.
 * PEER_PROFILE unless the session negotiated PEER_CAP_WIDE with Ref64:
 * compact or Ref48 sessions are refused here, never downgraded. A route
 * slot whose generation reaches UINT64_MAX is retired (PEER_FULL when no
 * usable slot is left). */
PeerResult peer_dispatch_route_up(PeerDispatch *dispatch, const PeerRouteSpec *spec, PeerRouteToken *out);
/* Fence local admission FIRST, then fail calls without allocation. Host
 * fences transport before this, and drains all old queued VM events before
 * calling peer_lease_cleaned. A late token is PEER_STALE. */
PeerResult peer_dispatch_route_down(PeerDispatch *dispatch, PeerRouteToken token);
/* Only complete frames authenticated by the token's active session. Header
 * domain instances are checked here again. Caller owns immutable payload
 * until return. Rejected payloads have no partial mailbox/export mutation.
 * A critical control submission failure fences the connection and delivers
 * reserved terminal notices. PEER_STALE is a harmless late/cancelled signal;
 * a message to a dead local target also returns STALE after sending GONE. */
PeerResult peer_dispatch_receive(PeerDispatch *dispatch, PeerRouteToken token, const PeerFrame *frame);
uint32_t peer_dispatch_pending(const PeerDispatch *dispatch);
/* Replies dropped as stale because their Call had already completed (timed
 * out, or a duplicate Reply). Owner thread only. */
uint64_t peer_dispatch_late_replies(const PeerDispatch *dispatch);
uint32_t peer_dispatch_watches(const PeerDispatch *dispatch);
/* Native-wide published Actor capabilities are transferable within the
 * authenticated cluster. Exports live until Actor release, across sessions;
 * pending Calls live only for one route incarnation. Door ID 0 is public.
 * No implicit trust is conferred by merely seeing raw local PID bytes. */
bool peer_dispatch_exported(const PeerDispatch *dispatch, uint64_t actor);
/* Trusted VM-owner bootstrap publisher. Checks a live local Actor and grants
 * the normal transferable export capability until that incarnation exits. */
PeerResult peer_dispatch_publish_actor(PeerDispatch *, Actor *);

#define PEER_SEND_PREFIX 28u /* mode:u8, zero[3], from:u64, to:u64, serial:u64 */
#define PEER_REPLY_PREFIX 16u /* caller:u64, serial:u64 */
enum { PEER_MESSAGE_SEND, PEER_MESSAGE_CALL };
#define PEER_CONTROL_BYTES 32u /* from:u64,to:u64,serial:u64,code:u32,origin:u8,zero[3] */
/* origin=1: serial belongs to source; origin=0: it belongs to target.
 * Monitor uses the language Ref serial; Link uses a separate non-reused
 * edge serial. Crossed Links can have one edge from each endpoint. */
#endif
#endif
