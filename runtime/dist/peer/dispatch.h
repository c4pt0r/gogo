/* Owner-thread native-wide Actor dispatcher. No socket, heap pointer or
 * VM pointer crosses into the reactor. A host controller installs routes
 * only after authenticated READY and serializes all calls with VM execution. */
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
    uint8_t ref_bits;
} PeerRouteSpec;
typedef struct PeerReservation {
    uint8_t *data;
    uint32_t capacity;
    void *ticket;
} PeerReservation;
typedef struct PeerTransport {
    void *ctx;
    /* Must verify exact authenticated peer/boot/session/connection and
     * announced domain instance, including when called after admission. */
    bool (*ready)(void *ctx, const PeerRouteSpec *route);
    /* Reserve space/credit for one entire max_frame BEFORE value encoding.
     * data holds payload only; capacity >= requested payload capacity.
     * Failure leaves no reservation. No callback may reenter the VM or
     * dispatcher, GC, yield or deliver a message synchronously. */
    PeerResult (*reserve)(void *ctx, const PeerRouteSpec *route, uint32_t payload_capacity, PeerReservation *out);
    /* Takes the reservation on EVERY result. OK means the whole frame is
     * accepted into the bounded transport queue. Failure must discard it;
     * if any bytes were submitted, fence/close that session, never replay.
     * Source/target fields are filled; sequence/MAC belong to transport. */
    PeerResult (*publish)(void *ctx, const PeerRouteSpec *route, PeerReservation *reservation, const PeerFrame *frame);
    void (*cancel)(void *ctx, PeerReservation *reservation);
} PeerTransport;
typedef struct PeerDispatchConfig {
    uint32_t max_routes, max_calls;
    PeerTransport transport;
} PeerDispatchConfig;

/* Install once on a wide VM before actors/start. VM-owned bounded storage;
 * no detach/reset/reinstall. Failure leaves wide state unchanged. */
PeerResult peer_dispatch_install(Vm *vm, const PeerDispatchConfig *config, PeerDispatch **out);
/* Host has stopped listener/transport admission: fence every route and
 * release the scheduler's external-input keepalive. Idempotent; terminal,
 * cannot restart this dispatcher. Identity/export lifetimes are unchanged. */
void peer_dispatch_stop(PeerDispatch *dispatch);
/* Route tokens never wrap/reuse; a stale async event cannot address a new
 * session. Conflict for an already active stable peer/domain, including a
 * different boot: complete route_down before installing its replacement. */
PeerResult peer_dispatch_route_up(PeerDispatch *dispatch, const PeerRouteSpec *spec, PeerRouteToken *out);
/* Fence local admission FIRST, then fail calls without allocation. Host
 * fences transport before this, and drains all old queued VM events before
 * calling peer_lease_cleaned. A late token is PEER_STALE. */
PeerResult peer_dispatch_route_down(PeerDispatch *dispatch, PeerRouteToken token);
/* Only complete frames authenticated by the token's active session. Header
 * domain instances are checked here again. Caller owns immutable payload
 * until return. A non-OK result has no partial mailbox/export mutation. */
PeerResult peer_dispatch_receive(PeerDispatch *dispatch, PeerRouteToken token, const PeerFrame *frame);
uint32_t peer_dispatch_pending(const PeerDispatch *dispatch);
/* Native-wide published Actor capabilities are transferable within the
 * authenticated cluster. Exports live until Actor release, across sessions;
 * pending Calls live only for one route incarnation. Door ID 0 is public.
 * No implicit trust is conferred by merely seeing raw local PID bytes. */
bool peer_dispatch_exported(const PeerDispatch *dispatch, uint64_t actor);

#define PEER_SEND_PREFIX 28u /* mode:u8, zero[3], from:u64, to:u64, serial:u64 */
#define PEER_REPLY_PREFIX 16u /* caller:u64, serial:u64 */
enum { PEER_MESSAGE_SEND, PEER_MESSAGE_CALL };
#endif
#endif
