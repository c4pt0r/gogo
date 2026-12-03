#define _POSIX_C_SOURCE 200809L
#include "peer_bridge.h"
#include "thread_name.h"
#include "peer_mux.h"
#include "worker.h"
#include "inbox_posix.h"
#include "budget.h"
#include "../dist/peer/dispatch.h"
#include "../vm/heap.h"
#include "../vm/alloc.h"
#include "../vm/msg.h"
#include "../vm/port_names.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if GOGO_WIDE_IDENTITY
/* Host buffers alone cross threads. Detached and reserved buffers stay
 * charged. Reliable terminal flags have no queue allocation dependency.
 * Queue item/byte capacities come from ServerBudgetConfig; FLOW_SLOTS sizes
 * the fixed per-worker ingress, per-shard egress and channel tables. */
enum { FLOW_SLOTS = 256, DRAIN_ITEMS = 64, CREDIT_WINDOW = 16,
    CREDIT_REQUEST = 1, CREDIT_GRANT = 2, SERVICE_CAPACITY = 256, SERVICE_NAME_BYTES = 128, EVENT_CAPACITY = 512,
    EVENT_UP = 1, EVENT_DOWN = 2, EVENT_CHANGED = 3,
    /* Peer port roles (Port.state[0]); participant state[2] values. */
    PORT_WATCH = 1, PORT_DRAIN = 2, DRAIN_JOINED = 0, DRAIN_NOTIFIED = 1, DRAIN_ACKED = 2 };
typedef struct BridgeEvent {
    ServerPeerDomainInfo domain;
    Peer128 session;
    uint64_t sequence, connection, route;
    uint32_t kind, code;
} BridgeEvent;
typedef struct ServiceEntry { uint64_t actor; uint16_t length; uint8_t name[SERVICE_NAME_BYTES]; } ServiceEntry;
typedef struct Record {
    ServerPeerRouteToken token;
    uint32_t reserved_slot; /* sender TX charge; UINT32_MAX for network RX */
    uint32_t source, target, bytes;
    uint64_t source_boot, target_boot;
    uint8_t type;
    uint8_t shard; /* a network send's I/O shard (its TX inbox) */
} Record;
/* Route state has two forms (design docs/plans/2026-12-02-server-scaling-
 * design.md §6.2). The fields below are the control copy, read and written
 * under mu by transitions (up, down, fence, retire), which are rare. The
 * per-message path reads only the atomic words of the bridge (route_words,
 * conn_words, endpoint_words), the pending counters, and the fields that
 * never change after new (local, owner, target, reverse). Every transition
 * stores the words before it appends its UP/DOWN/CHANGED event. */
typedef struct SharedRoute {
    ServerPeerRoute value;
    bool active, retiring, fenced, fail_requested;
    PeerResult reason;
    size_t pending; /* atomic: sender charge (local) or queued TX (network) */
    bool local; /* immutable after new, like owner, target and reverse */
    uint32_t owner, target, reverse;
    uint32_t conn; /* connection word index of the current value */
    uint32_t shard; /* the I/O shard of the current value's connection (local pairs: 0) */
    uint64_t source_boot;
} SharedRoute;
/* A route the worker bound (bound: set before peer_dispatch_route_up, which
 * calls ready) and installed (active). Owner only: the per-message path
 * takes the generation, connection, shard and boots from here, never from
 * the shared value that control may rewrite. */
typedef struct OwnerRoute {
    PeerRouteSpec spec; PeerRouteToken token; uint64_t generation, source_boot;
    uint32_t conn, shard; bool bound, active;
} OwnerRoute;
/* Route word: generation << WORD_SHIFT | flags; connection word: generation
 * << 1 | CONN_FENCED; endpoint word: the boot while online, else 0 (boots
 * are nonzero). All seq_cst, written under mu. A generation would need 2^61
 * route ups of one slot to wrap the word. */
enum { WORD_ACTIVE = 1, WORD_FENCED = 2, WORD_RETIRING = 4, WORD_SHIFT = 3, CONN_FENCED = 1 };
#define LOAD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define ADD(p, v) __atomic_add_fetch((p), (v), __ATOMIC_SEQ_CST)
#define SUB(p, v) __atomic_sub_fetch((p), (v), __ATOMIC_SEQ_CST)
/* A counter written by one thread and read by others (statistics). */
#define BUMP(p, v) __atomic_store_n((p), __atomic_load_n((p), __ATOMIC_RELAXED)+(v), __ATOMIC_RELAXED)
static uint64_t route_word(uint64_t generation, uint64_t flags) { return generation << WORD_SHIFT | flags; }
/* Test seams: the white-box tests (test_peer_bridge.c compiles this file)
 * replace the dispatcher and mux calls and observe three ordering points. */
#ifndef BRIDGE_ROUTE_UP
#define BRIDGE_ROUTE_UP(e, spec, token) peer_dispatch_route_up((e)->dispatch, (spec), (token))
#define BRIDGE_ROUTE_DOWN(e, token) peer_dispatch_route_down((e)->dispatch, (token))
#define BRIDGE_RECEIVE(e, token, frame) peer_dispatch_receive((e)->dispatch, (token), (frame))
#define BRIDGE_LATE(e) peer_dispatch_late_replies((e)->dispatch)
#define BRIDGE_MUX_CLEANED(x, token) server_peer_mux_cleaned((x)->mux, (token))
#define BRIDGE_MUX_TRY_SEND(x, token, frame) server_peer_mux_try_send((x)->mux, (token), (frame))
#define BRIDGE_MUX_FAIL(x, token, why) server_peer_mux_fail((x)->mux, (token), (why))
#endif
#ifndef BRIDGE_EVENT_HOOK
#define BRIDGE_EVENT_HOOK(b, event) ((void)0)
#endif
#ifndef BRIDGE_CREDIT_HOOK
#define BRIDGE_CREDIT_HOOK(x) ((void)0)
#endif
#ifndef BRIDGE_LIVE_HOOK
#define BRIDGE_LIVE_HOOK(b, slot) ((void)0)
#endif
/* A dense set of slot numbers: O(1) add/remove, and passes that visit its
 * members only, so per-pass work follows used routes and flows, never the
 * table capacity. pos holds index+1 (0: absent). Guarded by its owner's
 * rule (bridge.mu or one thread). */
typedef struct SlotList { uint32_t *at, *pos, count; } SlotList;
static bool list_init(SlotList *l, uint32_t capacity) {
    l->count = 0; l->at = calloc(capacity ? capacity : 1, sizeof *l->at); l->pos = calloc(capacity ? capacity : 1, sizeof *l->pos);
    return l->at && l->pos;
}
static void list_free(SlotList *l) { free(l->at); free(l->pos); l->at = l->pos = NULL; l->count = 0; }
static void list_add(SlotList *l, uint32_t slot) {
    if (l->pos[slot]) return;
    l->at[l->count++] = slot; l->pos[slot] = l->count;
}
static void list_remove(SlotList *l, uint32_t slot) {
    uint32_t p = l->pos[slot]; if (!p) return;
    uint32_t last = l->at[--l->count]; l->at[p-1] = last; l->pos[last] = p; l->pos[slot] = 0;
}
/* Flow lookup without a FLOW_SLOTS scan (I/O owner only): open addressing
 * over flow slot+1 (0: empty) and a stack of free flow slots, lowest on top
 * as the old first-empty scan chose them. */
enum { FLOW_INDEX = 2*FLOW_SLOTS };
typedef struct FlowTable { uint16_t index[FLOW_INDEX], free[FLOW_SLOTS]; uint32_t free_count; } FlowTable;
static void flow_table_init(FlowTable *t) {
    memset(t->index, 0, sizeof t->index);
    for (uint32_t i = 0; i < FLOW_SLOTS; i++) t->free[i] = (uint16_t)(FLOW_SLOTS-1-i);
    t->free_count = FLOW_SLOTS;
}
static uint32_t flow_hash(const ServerPeerRouteToken *t, uint64_t boot, uint32_t owner) {
    uint64_t h = ((uint64_t)t->slot << 32 | owner)*0x9E3779B97F4A7C15ull ^ t->generation*0xC2B2AE3D27D4EB4Full ^
        boot*0x165667B19E3779F9ull;
    h ^= h >> 31; h *= 0x94D049BB133111EBull; h ^= h >> 29;
    return (uint32_t)h & (FLOW_INDEX-1);
}
/* Takes the free slot on top (the caller checked free_count). */
static uint32_t flow_insert(FlowTable *t, uint32_t home) {
    uint32_t slot = t->free[--t->free_count];
    while (t->index[home]) home = (home+1) & (FLOW_INDEX-1);
    t->index[home] = (uint16_t)(slot+1); return slot;
}
/* Backward-shift deletion keeps every probe chain intact; homes[] gives
 * each stored slot's hash. */
static void flow_remove(FlowTable *t, uint32_t slot, uint32_t home, const uint32_t homes[FLOW_SLOTS]) {
    uint32_t i = home;
    while (t->index[i] != slot+1) { assert(t->index[i]); i = (i+1) & (FLOW_INDEX-1); }
    for (uint32_t j = i;;) {
        j = (j+1) & (FLOW_INDEX-1);
        if (!t->index[j]) break;
        uint32_t h = homes[t->index[j]-1];
        if (i <= j ? (h <= i || h > j) : (h <= i && h > j)) { t->index[i] = t->index[j]; i = j; }
    }
    t->index[i] = 0; t->free[t->free_count++] = (uint16_t)slot;
}
/* One terminals() item: fail a route or report it cleaned (I/O owner). */
typedef struct TerminalWork { ServerPeerRouteToken token; PeerResult why; uint32_t slot; bool fail; } TerminalWork;
/* A peer's authenticated name, published under mu by the shard whose
 * connection carries it (shard), with that connection's token. */
typedef struct NamedPeer { Peer128 peer, boot; char name[32]; bool known; uint32_t shard; ServerPeerToken token; } NamedPeer;
/* I/O-owner only. All payload storage remains charged to its existing inbox.
 * Grants reserve real destination buffers; a peer cannot oversubscribe the
 * aggregate RX budget by opening many individually valid channels. */
typedef struct Ingress {
    ServerPeerRouteToken token;
    uint64_t boot;
    uint32_t pending, granted, notify, head;
    ServerMessage *buffers[CREDIT_WINDOW];
    bool used;
} Ingress;
typedef struct Egress {
    ServerPeerRouteToken token;
    uint64_t boot;
    uint32_t owner, count, credits, requested;
    ServerMessage *head, *tail;
    bool used;
} Egress;
/* An endpoint's ingress flows on one I/O shard (that shard only). */
typedef struct IngressTable {
    Ingress *flows; /* FLOW_SLOTS demand-allocated slots */
    FlowTable *table;
    uint32_t *home; /* flow_hash of each used slot */
} IngressTable;
typedef struct Endpoint {
    struct ServerPeerBridge *bridge;
    uint32_t id;
    uint32_t index;
    ServerInbox *rx;
    ServerProducer *rx_producer;
    ServerProducer **tx_producer; /* one per I/O shard: that shard's TX inbox (design §7.4) */
    IngressTable *ingress; /* one per I/O shard */
    /* Shared under bridge.mu. online and boot are written by the owner, so
     * the owner reads them without the lock; others read endpoint_words. */
    bool online, attached, dirty, business_ready;
    uint64_t boot, drain_boot;
    uint64_t directory;
    uint32_t watchers; /* atomic, written under mu; port state and scan cursor stay owner-only */
    uint64_t *cleaned;
    size_t *pending; /* atomic: records queued or granted in this RX per route slot */
    /* Application drain of the attached instance, reset by attach. Joining
     * closes when the drain begins, so the counts only decrease afterwards. */
    bool app_draining;
    uint64_t app_deadline; /* monotonic ms */
    uint32_t participants[SERVER_DRAIN_STAGES]; /* joined, not yet acknowledged or closed */
    /* Only the VM owner accesses these. */
    Vm *vm;
    PeerDispatch *dispatch;
    OwnerRoute *routes;
    SlotList installed; /* owner only: slots with routes[slot].active */
    uint32_t *sync_scratch; /* owner only, capacity entries */
    Port *directory_port;
    uint32_t watch_scan, drain_waiters, drain_scan;
    bool drain_notify; /* this boot's drain began (set by the owner's drain_begin) */
    ServiceEntry *services; /* VM-charged, VM-owner-only fixed table, allocated on first registration */
    /* Owner only: the retire epoch of the last cleaned[] pass, and whether a
     * retiring slot still waited for this endpoint then. */
    uint64_t retire_seen;
    bool retire_left;
    /* Written per message, so on their own cache line: tx_pending (reserved
     * or queued remote sends from this endpoint, any boot; atomic, released
     * by the I/O thread) and this endpoint's share of the statistics that
     * readers sum. */
    struct {
        size_t tx_pending;
        uint64_t late_replies, sent_frames, sent_bytes, rejected_frames;
    } __attribute__((aligned(64))) hot;
} Endpoint;
/* One I/O shard (design §7): a thread with its own network (via its mux),
 * TX inbox, flow tables and statistics. Shard 0 also runs the local pairs,
 * the shared diagnostics and the drain deadline. */
typedef struct IoShard {
    struct ServerPeerBridge *bridge;
    uint32_t index;
    pthread_t thread;
    bool started, initialized; /* initialized: under mu */
    ServerResult startup; /* under mu */
    ServerInbox *commands; /* TX records of this shard's routes */
    /* Under mu: this shard's network routes with fail_requested set, and its
     * retiring network routes; counts mirrors them for a lock-free skip. */
    SlotList failing, retiring;
    uint32_t failing_count, retiring_count; /* atomic, written under mu */
    bool credit_blocked; /* atomic, see credits() */
    bool drained; /* atomic: left, and every connection closed and flushed */
    /* This shard's thread only. */
    ServerPeerMux *mux;
    uint64_t *announced, announce_seen;
    Egress egress[FLOW_SLOTS];
    FlowTable egress_table;
    uint32_t egress_home[FLOW_SLOTS];
    uint32_t ingress_cursor, egress_cursor;
    uint64_t credit_requests, credit_grants, credit_received;
    SlotList egress_used, ingress_used; /* ingress: endpoint index * FLOW_SLOTS + slot */
    TerminalWork *terminal_work; /* network_capacity entries */
    uint32_t *io_scratch; /* count*FLOW_SLOTS entries */
    NamedPeer *names_seen; /* what this shard last published, peer_capacity entries */
    NamedPeer *names_scratch; /* shard 0: a copy of the names for diagnostics */
    uint64_t diag_version, diag_at, names_seen_serial;
    ServerPeerDiag *diag_stage; /* diag_capacity entries */
    /* Published under mu. */
    ServerPeerDiag *diag_view;
    uint32_t diag_count, diag_capacity;
    /* Published under stats_mu by this shard, read by stats calls. */
    pthread_mutex_t stats_mu;
    ServerReactorStats stats; /* probe_ack: the probe serial this shard has seen */
    ServerPeerNetworkStats network_stats;
    ServerPeerQueueStats credit_snapshot;
} IoShard;
struct ServerPeerBridge {
    bool passive; /* set before any attach (server_peer_bridge_passive) */
    /* Read on every message, written rarely (the lock and the counters live
     * further down): the words, and the stopping/draining flags (atomic,
     * written under mu). */
    uint64_t *route_words; /* capacity */
    uint64_t *conn_words; /* conn_capacity: network peers, then local pairs */
    uint64_t *endpoint_words; /* count */
    uint32_t conn_capacity, peer_conns;
    uint64_t retire_epoch; /* atomic, written under mu: bumped when a route starts retiring */
    uint64_t announce_serial; /* atomic, written under mu: a local domain's announced state changed */
    uint64_t names_serial; /* atomic, written under mu: a peer name changed */
    pthread_cond_t started_cv;
    ServerPeerHost *host;
    ServerPeerMuxConfig config;
    ServerPeerControl *control; /* the networks' shared peer-keyed state */
    uint64_t *route_generations; /* network_capacity, shared by the shards' muxes */
    uint32_t shards;
    IoShard *shard;
    ServerBudget *tx_parent; /* bridge.tx parent of the shards' TX inboxes (more than one shard) */
    SharedRoute *routes;
    Endpoint *endpoints;
    NamedPeer *names; /* active peer names, including peers with no live domains */
    uint32_t peer_capacity;
    uint32_t count, capacity, network_capacity;
    BridgeEvent events[EVENT_CAPACITY]; /* shared fixed journal, guarded by mu */
    pthread_mutex_t mu; /* control: transitions, events, names, statistics */
    uint64_t event_sequence, event_lost_reads;
    bool event_exhausted;
    bool started, stopping, failed; /* stopping: atomic, written under mu */
    bool draining; /* atomic, written under mu */
    uint32_t drain_ms;
    ServerPeerDrainStats drain_stats;
    uint64_t probe; /* atomic, written under mu */
    ServerLocalStats local_stats; /* active_channels; the counters are per endpoint */
    ServerBudgetConfig budget; /* immutable after new */
    uint64_t fenced_full, fenced_nomem; /* under mu: sessions/pairs ended by a full queue / OOM */
    /* Under mu: slots with active set and slots with retiring set (worker
     * drains visit only these). Each shard lists its own failing and
     * retiring network routes too. */
    SlotList active, retiring;
};
static IoShard *route_shard(ServerPeerBridge *b, const SharedRoute *s) { return &b->shard[s->shard]; }
static void wake_shard(IoShard *x) { server_inbox_wake(x->commands); }
static void wake_shards(ServerPeerBridge *b) { for (uint32_t s = 0; s < b->shards; ++s) wake_shard(&b->shard[s]); }
/* mu held: stores the route's word from its control copy. set_active,
 * set_retiring and set_fenced call it, so the word follows every change. */
static void word_publish(ServerPeerBridge *b, const SharedRoute *s) {
    uint64_t flags = (s->active ? WORD_ACTIVE : 0) | (s->fenced ? WORD_FENCED : 0) | (s->retiring ? WORD_RETIRING : 0);
    STORE(&b->route_words[s-b->routes], route_word(s->value.token.generation, flags));
}
static void set_retiring(ServerPeerBridge *b, SharedRoute *s, bool retiring) {
    if (s->retiring == retiring) return;
    uint32_t slot = (uint32_t)(s-b->routes);
    s->retiring = retiring;
    if (retiring) list_add(&b->retiring, slot);
    else list_remove(&b->retiring, slot);
    if (slot < b->network_capacity) {
        IoShard *x = route_shard(b, s);
        if (retiring) list_add(&x->retiring, slot); else list_remove(&x->retiring, slot);
        STORE(&x->retiring_count, x->retiring.count);
    }
    word_publish(b, s);
    /* Endpoints skip their cleaned[] pass while the epoch is unchanged. */
    if (retiring) ADD(&b->retire_epoch, 1);
}
static void set_active(ServerPeerBridge *b, SharedRoute *s, bool active) {
    s->active = active;
    if (active) list_add(&b->active, (uint32_t)(s-b->routes));
    else list_remove(&b->active, (uint32_t)(s-b->routes));
    word_publish(b, s);
}
static void set_fenced(ServerPeerBridge *b, SharedRoute *s, bool fenced) { s->fenced = fenced; word_publish(b, s); }
/* mu held: one store closes every route of the route's connection at once
 * (a newer connection on the same index is left alone). */
static void conn_fence(ServerPeerBridge *b, const SharedRoute *s) {
    uint64_t *w = &b->conn_words[s->conn], generation = s->value.connection.token.generation;
    if (LOAD(w) >> 1 == generation) STORE(w, generation << 1 | CONN_FENCED);
}
/* Local pair slots are retired by local_routes, not terminals(). */
static void set_fail_requested(ServerPeerBridge *b, SharedRoute *s, bool requested) {
    uint32_t slot = (uint32_t)(s-b->routes);
    s->fail_requested = requested;
    if (slot >= b->network_capacity) return;
    IoShard *x = route_shard(b, s);
    if (requested) list_add(&x->failing, slot);
    else list_remove(&x->failing, slot);
    STORE(&x->failing_count, x->failing.count);
}
static bool source_idle(const Vm *vm, void *ctx) { (void)vm; (void)ctx; return false; }
static uint64_t now_ms(void) {
    struct timespec t; if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static const PortSource bridge_source = {.pending = source_idle, .any_live = source_idle};
static bool token_equal(const ServerPeerRouteToken *a, const ServerPeerRouteToken *b) {
    return a->slot == b->slot && a->generation == b->generation && peer128_equal(&a->session, &b->session);
}
static bool connection_equal(const ServerPeerToken *a, const ServerPeerToken *b) {
    return a->peer == b->peer && a->generation == b->generation && peer128_equal(&a->session, &b->session);
}
static void wake_owners(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->count; i++) server_inbox_wake(b->endpoints[i].rx);
}
static void routes_changed_locked(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->count; i++) __atomic_store_n(&b->endpoints[i].dirty, true, __ATOMIC_RELEASE);
    wake_owners(b);
}
/* The per-message check, without mu (design §6.2): the route's word, its
 * connection's word and, for a local pair, both endpoints' words, all
 * seq_cst; o is the caller's own bound copy of the route. Callers that
 * reserve increment the pending counters before calling it. */
static bool route_live(ServerPeerBridge *b, uint32_t slot, const OwnerRoute *o) {
    const SharedRoute *s = &b->routes[slot]; /* local, owner, target: immutable */
    BRIDGE_LIVE_HOOK(b, slot);
    if (LOAD(&b->conn_words[o->conn]) != o->spec.connection << 1 ||
        LOAD(&b->route_words[slot]) != route_word(o->generation, WORD_ACTIVE) || LOAD(&b->stopping)) return false;
    return !s->local || (LOAD(&b->endpoint_words[s->owner]) == o->source_boot &&
        LOAD(&b->endpoint_words[s->target]) == o->spec.remote.generation);
}
/* The owner's bound route that a dispatcher spec names: the spec's slot is
 * a lookup key, the generation and session must match (owner only). */
static OwnerRoute *bound_route(Endpoint *e, const PeerRouteSpec *spec) {
    uint32_t slot = spec->transport_slot;
    if (slot >= e->bridge->capacity) return NULL;
    OwnerRoute *o = &e->routes[slot];
    if (!o->bound || o->generation != spec->transport_generation || o->spec.connection != spec->connection ||
        !peer128_equal(&o->spec.session, &spec->session) || !peer_domain_equal(&o->spec.remote, &spec->remote)) return NULL;
    return o;
}
/* All helpers below require mu. */
static bool current(ServerPeerBridge *b, const ServerPeerRouteToken *t) {
    if (t->slot >= b->capacity) return false;
    SharedRoute *r = &b->routes[t->slot];
    if (!r->active || r->fenced || LOAD(&b->stopping) || !token_equal(t, &r->value.token)) return false;
    return !r->local || (b->endpoints[r->owner].online && b->endpoints[r->target].online &&
        b->endpoints[r->owner].boot == r->source_boot && b->endpoints[r->target].boot == r->value.remote.generation);
}
static bool owned(Endpoint *e, SharedRoute *r) { return !r->local || r->owner == e->index; }
/* The spec names its slot and generation (route_spec): one slot is checked,
 * never the table. A reused slot has a new generation and session, so an old
 * spec never matches its replacement. */
static int route_slot(Endpoint *e, const PeerRouteSpec *spec) {
    ServerPeerBridge *b = e->bridge;
    uint32_t i = spec->transport_slot;
    if (!e->online || i >= b->capacity) return -1;
    SharedRoute *s = &b->routes[i];
    if (owned(e, s) && s->value.token.generation == spec->transport_generation && current(b, &s->value.token) &&
        spec->connection == s->value.connection.token.generation &&
        peer128_equal(&spec->session, &s->value.token.session) && peer_domain_equal(&spec->remote, &s->value.remote)) return (int)i;
    return -1;
}
/* mu held: no VM terms, heaps or ports cross this publication boundary. */
static void event_append_locked(ServerPeerBridge *b, BridgeEvent *event) {
    BRIDGE_EVENT_HOOK(b, event); /* the words of this transition are stored already */
    if (b->event_sequence == UINT64_MAX) b->event_exhausted = true;
    if (!b->event_exhausted) {
        event->sequence = ++b->event_sequence;
        b->events[event->sequence % EVENT_CAPACITY] = *event;
    }
    for (uint32_t i = 0; i < b->count; ++i)
        if (LOAD(&b->endpoints[i].watchers)) server_inbox_wake(b->endpoints[i].rx);
}
static void event_remote_locked(ServerPeerBridge *b, const ServerPeerRoute *r, uint32_t kind) {
    BridgeEvent event = {.domain={.identity=GOGO_WIDE_IDENTITY_INIT}, .kind=kind,
        .session=r->token.session, .connection=r->connection.token.generation, .route=r->token.generation,
        .code=kind == EVENT_DOWN ? GOGO_E_NOCONNECTION : GOGO_E_OK};
    memcpy(event.domain.identity.peer_id, r->remote.peer.bytes, 16);
    memcpy(event.domain.identity.peer_boot, r->remote.boot.bytes, 16);
    event.domain.identity.domain_id = r->remote.domain; event.domain.identity.domain_boot = r->remote.generation;
    memcpy(event.domain.name, r->name, sizeof event.domain.name);
    event.domain.status_known = r->status_known; event.domain.business_ready = r->business_ready;
    event.domain.directory = r->directory; event_append_locked(b, &event);
}
/* Every local change an I/O shard announces (up, down, Ready, directory,
 * drain) appends one of these, so each shard re-reads the endpoints only
 * when the serial moved. */
static void event_local_locked(Endpoint *e, uint32_t kind) {
    ServerPeerBridge *b = e->bridge;
    BridgeEvent event = {.domain={.identity=GOGO_WIDE_IDENTITY_INIT, .local=true, .status_known=true,
        .business_ready=e->business_ready, .draining=e->app_draining, .directory=e->directory}, .kind=kind,
        .code=kind == EVENT_DOWN ? GOGO_E_CLOSED : GOGO_E_OK};
    server_peer_bridge_identity(b, e->index, e->boot, &event.domain.identity);
    memcpy(event.domain.name, server_peer_host_config(b->host)->peer_name, sizeof event.domain.name);
    ADD(&b->announce_serial, 1);
    event_append_locked(b, &event);
}
static void watches_drain(Endpoint *e);
static void drains_notify(Endpoint *e);
static bool number32(const char *text, uint32_t *out);
static void port_text(Vm *vm, Port *p, const char *text);
static void port_code(Vm *vm, Port *p, int code);
/* Returns true only when this call fenced a live route. */
static bool fence_locked(ServerPeerBridge *b, uint32_t slot, PeerResult reason) {
    SharedRoute *r = &b->routes[slot];
    if (!r->active || r->fenced) return false;
    set_fail_requested(b, r, true); r->reason = reason;
    /* Send admission closes for the entire failed connection immediately:
     * the connection word first, then each route's word before its DOWN.
     * Only active routes need it (an inactive one was fenced when it went
     * down or retired). */
    conn_fence(b, r);
    for (uint32_t k = 0; k < b->active.count; k++) {
        SharedRoute *s = &b->routes[b->active.at[k]];
        if (!connection_equal(&s->value.connection.token, &r->value.connection.token)) continue;
        bool was = s->fenced; set_fenced(b, s, true);
        if (!was && !s->local) event_remote_locked(b, &s->value, EVENT_DOWN);
    }
    routes_changed_locked(b); wake_shard(route_shard(b, r)); /* its terminals() fails the connection */
    return true;
}
/* Counts sessions/pairs ended by queue exhaustion, not refused attempts. */
static void fence_full_locked(ServerPeerBridge *b, uint32_t slot, PeerResult reason) {
    if (fence_locked(b, slot, reason)) { if (reason == PEER_NOMEM) b->fenced_nomem++; else b->fenced_full++; }
}
/* mu held: fences the route only if it is still the incarnation a worker
 * reserved on (the slot may have been reused since the lock-free check). */
static void fence_bound_locked(ServerPeerBridge *b, uint32_t slot, uint64_t generation, PeerResult why, bool full) {
    SharedRoute *r = &b->routes[slot];
    if (LOAD(&b->draining) || r->value.token.generation != generation || !current(b, &r->value.token)) return;
    if (full) fence_full_locked(b, slot, why); else (void)fence_locked(b, slot, why);
}
/* The charges of one reservation: the route's pending, and the target's RX
 * pending (local pair) or this endpoint's tx_pending (network). */
static void charge(Endpoint *e, SharedRoute *route) {
    ADD(&route->pending, 1);
    if (route->local) ADD(&e->bridge->endpoints[route->target].pending[route->reverse], 1);
    else ADD(&e->hot.tx_pending, 1);
}
/* A refused or cancelled local reservation returns the target's RX charge.
 * If that was the last one on a retiring pair, the target may have run its
 * cleaned[] pass inside the charge window and now owes another, with
 * nothing queued to wake it: wake it (both sides seq_cst, as in
 * record_done). */
static void uncharge(Endpoint *e, SharedRoute *route) {
    size_t left = SUB(&route->pending, 1); assert(left != SIZE_MAX); (void)left;
    if (route->local) {
        Endpoint *target = &e->bridge->endpoints[route->target];
        left = SUB(&target->pending[route->reverse], 1); assert(left != SIZE_MAX);
        if (!left && (LOAD(&e->bridge->route_words[route->reverse]) & WORD_RETIRING)) server_inbox_wake(target->rx);
    } else { left = SUB(&e->hot.tx_pending, 1); assert(left != SIZE_MAX); }
}
static bool ready(void *ctx, const PeerRouteSpec *s) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; OwnerRoute *o = bound_route(e, s);
    return o && e->online && !LOAD(&b->draining) && route_live(b, s->transport_slot, o);
}
static PeerResult reserve(void *ctx, const PeerRouteSpec *s, uint32_t cap, PeerReservation *out) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge;
    if (cap > PEER_FRAME_MAX) return PEER_SIZE;
    OwnerRoute *o = bound_route(e, s);
    if (!o || !e->online || LOAD(&b->draining)) return PEER_CLOSED;
    uint32_t slot = s->transport_slot; SharedRoute *route = &b->routes[slot];
    /* Charge first, then validate (design §6.2): pending is never zero
     * while a reservation that passed the check exists. */
    charge(e, route);
    if (!route_live(b, slot, o)) { uncharge(e, route); return PEER_CLOSED; }
    /* A network send goes to the TX inbox of the shard that owns the
     * route's connection, as bound when the route was installed (§7.4). */
    ServerProducer *producer = route->local ? b->endpoints[route->target].rx_producer : e->tx_producer[o->shard];
    /* RX has one destination, so a source route is a complete channel key.
     * Shared TX additionally distinguishes the local source worker. */
    ServerTag tag = {.session_slot = SERVER_NO_SESSION,
        .channel = route->local ? route->reverse : ((uint64_t)slot << 32)|e->index,
        .channel_generation = o->generation,
        .source_generation = e->boot, .target_generation = o->spec.remote.generation};
    ServerMessage *m = NULL;
    ServerResult rc = server_message_reserve(producer, &tag, sizeof(Record)+cap, &m);
    if (rc != SERVER_OK) {
        PeerResult why = rc == SERVER_NOMEM ? PEER_NOMEM : PEER_FULL;
        uncharge(e, route);
        if (route->local) BUMP(&e->hot.rejected_frames, 1);
        pthread_mutex_lock(&b->mu); fence_bound_locked(b, slot, o->generation, why, true); pthread_mutex_unlock(&b->mu);
        return why;
    }
    /* A local pair's two slots share generation and session (local_routes). */
    Record record = {.reserved_slot=slot, .token = {route->local ? route->reverse : slot, o->generation, o->spec.session},
        .shard = (uint8_t)(route->local ? 0 : o->shard)};
    memcpy(server_message_buffer(m), &record, sizeof record);
    *out = (PeerReservation){(uint8_t *)server_message_buffer(m)+sizeof record, cap, m};
    return PEER_OK;
}
static void cancel(void *ctx, PeerReservation *r) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; Record record;
    memcpy(&record, server_message_data(r->ticket), sizeof record);
    server_message_cancel(r->ticket); r->ticket = NULL;
    uncharge(e, &b->routes[record.reserved_slot]); wake_shard(&b->shard[record.shard]);
}
static PeerResult publish(void *ctx, const PeerRouteSpec *s, PeerReservation *r, const PeerFrame *f) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; Record record;
    memcpy(&record, server_message_data(r->ticket), sizeof record);
    uint32_t slot = record.reserved_slot; SharedRoute *route = &b->routes[slot];
    OwnerRoute *o = bound_route(e, s);
    if (!o || s->transport_slot != slot || o->generation != record.token.generation || !e->online || LOAD(&b->draining) ||
        !route_live(b, slot, o) || f->payload_bytes > r->capacity ||
        (route->local && (f->type < PEER_SEND || f->type > PEER_KILL || f->source != e->id || f->source_boot != e->boot ||
            f->target != o->spec.remote.domain || f->target_boot != o->spec.remote.generation))) {
        cancel(e, r); return PEER_CLOSED;
    }
    record.type = f->type; record.source = f->source; record.target = f->target; record.bytes = f->payload_bytes;
    record.source_boot = f->source_boot; record.target_boot = f->target_boot;
    memcpy(server_message_buffer(r->ticket), &record, sizeof record);
    /* A fence after the check above is caught by the consumer's own check
     * (drain, or the I/O owner's tx_live), so the fence still wins. */
    ServerResult rc = server_message_publish(r->ticket); r->ticket = NULL;
    if (rc != SERVER_OK) {
        uncharge(e, route);
        if (route->local) BUMP(&e->hot.rejected_frames, 1);
        pthread_mutex_lock(&b->mu); fence_bound_locked(b, slot, o->generation, PEER_CLOSED, false); pthread_mutex_unlock(&b->mu);
    } else if (route->local) { BUMP(&e->hot.sent_frames, 1); BUMP(&e->hot.sent_bytes, f->payload_bytes); }
    return rc == SERVER_OK ? PEER_OK : PEER_CLOSED;
}
static void fail(void *ctx, const PeerRouteSpec *s, PeerResult why) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; pthread_mutex_lock(&b->mu);
    int slot = route_slot(e, s); if (!LOAD(&b->draining) && slot >= 0) fence_locked(b, (uint32_t)slot, why);
    pthread_mutex_unlock(&b->mu);
}
/* The mux callbacks run on the I/O shard of the route's connection (ctx).
 * That shard is the only writer of its network routes' values (up, status),
 * under mu for the workers that read them. */
static PeerResult mux_up(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *value) {
    (void)mux; IoShard *x = ctx; ServerPeerBridge *b = x->bridge; pthread_mutex_lock(&b->mu);
    SharedRoute *s = &b->routes[value->token.slot];
    assert(!LOAD(&s->pending) && !s->active && !s->retiring && !s->fail_requested && !s->local);
    /* Field by field: pending is atomic and local/owner/target never change. */
    s->value = *value; s->fenced = false; s->reason = PEER_OK; s->source_boot = 0; s->shard = x->index;
    s->conn = value->connection.token.peer; assert(s->conn < b->peer_conns);
    /* A failure requested by a worker may precede the I/O owner's next
     * step: then the connection word is fenced and the route comes up
     * fenced. A newer connection never goes back to an older one. */
    uint64_t *cw = &b->conn_words[s->conn], generation = value->connection.token.generation, w = LOAD(cw);
    if (w >> 1 < generation) STORE(cw, generation << 1);
    else if (w != generation << 1) s->fenced = true;
    set_active(b, s, true);
    bool fenced = s->fenced;
    if (!fenced) event_remote_locked(b, value, EVENT_UP);
    routes_changed_locked(b); pthread_mutex_unlock(&b->mu); return fenced ? PEER_CLOSED : PEER_OK;
}
static void mux_down(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *value, PeerResult why) {
    (void)mux; IoShard *x = ctx; ServerPeerBridge *b = x->bridge; pthread_mutex_lock(&b->mu);
    SharedRoute *s = &b->routes[value->token.slot]; assert(token_equal(&s->value.token, &value->token) && s->shard == x->index);
    bool was = s->fenced; s->reason = why; set_fail_requested(b, s, false);
    set_fenced(b, s, true); set_active(b, s, false); set_retiring(b, s, true);
    if (!was) event_remote_locked(b, &s->value, EVENT_DOWN); /* after the word */
    routes_changed_locked(b); pthread_mutex_unlock(&b->mu);
}
static void mux_status(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *value) {
    (void)mux; IoShard *x = ctx; ServerPeerBridge *b = x->bridge; pthread_mutex_lock(&b->mu);
    SharedRoute *s = &b->routes[value->token.slot];
    if (s->active && token_equal(&s->value.token, &value->token)) {
        bool changed = s->value.status_known != value->status_known || s->value.business_ready != value->business_ready ||
            s->value.directory != value->directory || memcmp(s->value.name, value->name, sizeof value->name);
        s->value = *value;
        if (changed && !s->fenced) event_remote_locked(b, value, EVENT_CHANGED);
        if (value->status_known) {
            NamedPeer *n = &b->names[value->connection.token.peer];
            n->peer = value->connection.peer; n->boot = value->connection.boot;
            memcpy(n->name, value->name, sizeof n->name); n->known = true;
            n->shard = x->index; n->token = value->connection.token;
            ADD(&b->names_serial, 1);
        }
    }
    pthread_mutex_unlock(&b->mu);
}
static Endpoint *endpoint_by_id(ServerPeerBridge *b, uint32_t id) {
    for (uint32_t i = 0; i < b->count; ++i) if (b->endpoints[i].id == id) return &b->endpoints[i];
    return NULL;
}
/* The I/O side's checks of a network route, without mu (design §6.2 for
 * the I/O owner): the route's word for the token's generation (a slot's
 * generations only rise, across connections and shards, so the word names
 * one incarnation), stopping, and the endpoint's word (its boot while
 * online). drain_boot is written before draining is stored. Nothing here
 * reads the shared route value, which control may rewrite: a frame a fence
 * races with is caught by the worker's own check on drain, as for a
 * worker's publish. */
static bool io_route_live(ServerPeerBridge *b, const ServerPeerRouteToken *t) {
    return t->slot < b->network_capacity && LOAD(&b->route_words[t->slot]) == route_word(t->generation, WORD_ACTIVE) &&
        !LOAD(&b->stopping);
}
static bool flow_live(ServerPeerBridge *b, Endpoint *e, const ServerPeerRouteToken *t, uint64_t boot) {
    return e && LOAD(&b->endpoint_words[e->index]) == boot && io_route_live(b, t);
}
static bool tx_live(ServerPeerBridge *b, Endpoint *e, const ServerPeerRouteToken *t, uint64_t boot) {
    return e && io_route_live(b, t) &&
        (LOAD(&b->draining) ? e->drain_boot == boot : LOAD(&b->endpoint_words[e->index]) == boot);
}
static Ingress *ingress(IoShard *x, Endpoint *e, const ServerPeerRouteToken *token, uint64_t boot, bool create) {
    IngressTable *in = &e->ingress[x->index]; FlowTable *t = in->table; uint32_t home = flow_hash(token, boot, 0);
    for (uint32_t i = home; t->index[i]; i = (i+1) & (FLOW_INDEX-1)) {
        Ingress *f = &in->flows[t->index[i]-1];
        if (f->boot == boot && token_equal(&f->token, token)) return f;
    }
    if (!create || !t->free_count) return NULL;
    uint32_t slot = flow_insert(t, home); Ingress *f = &in->flows[slot];
    *f = (Ingress){.token=*token, .boot=boot, .used=true}; in->home[slot] = home;
    list_add(&x->ingress_used, e->index*FLOW_SLOTS+slot); return f;
}
static void ingress_free(IoShard *x, Endpoint *e, Ingress *f) {
    IngressTable *in = &e->ingress[x->index]; uint32_t slot = (uint32_t)(f-in->flows);
    f->used = false; flow_remove(in->table, slot, in->home[slot], in->home);
    list_remove(&x->ingress_used, e->index*FLOW_SLOTS+slot);
}
static Ingress *ingress_at(IoShard *x, uint32_t at) {
    return &x->bridge->endpoints[at/FLOW_SLOTS].ingress[x->index].flows[at%FLOW_SLOTS];
}
static Egress *egress(IoShard *x, Endpoint *e, const ServerPeerRouteToken *token, uint64_t boot, bool create) {
    FlowTable *t = &x->egress_table; uint32_t home = flow_hash(token, boot, e->index);
    for (uint32_t i = home; t->index[i]; i = (i+1) & (FLOW_INDEX-1)) {
        Egress *f = &x->egress[t->index[i]-1];
        if (f->owner == e->index && f->boot == boot && token_equal(&f->token, token)) return f;
    }
    if (!create || !t->free_count) return NULL;
    uint32_t slot = flow_insert(t, home); Egress *f = &x->egress[slot];
    *f = (Egress){.token=*token, .owner=e->index, .boot=boot, .used=true}; x->egress_home[slot] = home;
    list_add(&x->egress_used, slot); return f;
}
static void egress_free(IoShard *x, Egress *f) {
    uint32_t slot = (uint32_t)(f-x->egress);
    f->used = false; flow_remove(&x->egress_table, slot, x->egress_home[slot], x->egress_home); list_remove(&x->egress_used, slot);
}
static PeerResult mux_credit(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, const PeerFrame *f) {
    (void)mux; IoShard *x = ctx; ServerPeerBridge *b = x->bridge;
    if (f->payload_bytes != 8 || !f->payload || f->payload[1] || f->payload[2] || f->payload[3]) return PEER_INVALID;
    uint32_t count = 0; for (unsigned i = 0; i < 4; ++i) count |= (uint32_t)f->payload[4+i] << (8*i);
    if (!count || count > CREDIT_WINDOW) return PEER_INVALID;
    Endpoint *e = endpoint_by_id(b, f->target); PeerResult result = PEER_OK;
    if (f->payload[0] == CREDIT_GRANT ? !tx_live(b, e, &route->token, f->target_boot) :
        LOAD(&b->draining) || !flow_live(b, e, &route->token, f->target_boot)) result = PEER_STALE;
    else if (f->payload[0] == CREDIT_REQUEST) {
        Ingress *in = ingress(x, e, &route->token, f->target_boot, true);
        if (!in) result = PEER_FULL;
        else if (count > CREDIT_WINDOW-in->pending-in->granted) result = PEER_SEQUENCE;
        else in->pending += count;
    } else if (f->payload[0] == CREDIT_GRANT) {
        Egress *out = egress(x, e, &route->token, f->target_boot, false);
        if (!out || count > out->requested || count > CREDIT_WINDOW-out->credits) result = PEER_SEQUENCE;
        else { out->requested -= count; out->credits += count; x->credit_received += count; }
    } else result = PEER_INVALID;
    return result;
}
static PeerResult mux_frame(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, const PeerFrame *f) {
    (void)mux; IoShard *x = ctx; ServerPeerBridge *b = x->bridge; PeerResult result = PEER_STALE;
    Endpoint *e = endpoint_by_id(b, f->target);
    if (LOAD(&b->draining) || !flow_live(b, e, &route->token, f->target_boot)) goto end;
    Ingress *in = ingress(x, e, &route->token, f->target_boot, false);
    if (!in || in->granted == in->notify) { result = PEER_QUOTA; goto end; }
    ServerMessage *m = in->buffers[in->head];
    if (f->payload_bytes > server_message_length(m)-sizeof(Record)) { result = PEER_SIZE; goto end; }
    in->buffers[in->head] = NULL; in->head = (in->head+1)%CREDIT_WINDOW; in->granted--;
    Record record = {.token = route->token, .reserved_slot=UINT32_MAX, .type = f->type, .source = f->source, .target = f->target,
        .source_boot = f->source_boot, .target_boot = f->target_boot, .bytes = f->payload_bytes, .shard = (uint8_t)x->index};
    uint8_t *data = server_message_buffer(m); memcpy(data, &record, sizeof record);
    if (f->payload_bytes) memcpy(data+sizeof record, f->payload, f->payload_bytes);
    ServerResult rc = server_message_publish(m);
    if (rc != SERVER_OK) SUB(&e->pending[route->token.slot], 1);
    if (!in->pending && !in->granted) ingress_free(x, e, in);
    result = rc == SERVER_OK ? PEER_OK : PEER_CLOSED;
end:
    return result;
}
static void outgoing_release(ServerPeerBridge *b, ServerMessage *m) {
    Record record; memcpy(&record, server_message_data(m), sizeof record);
    server_message_release(m);
    Endpoint *e = endpoint_by_id(b, record.source); assert(e);
    uncharge(e, &b->routes[record.token.slot]);
}
/* No lock: only this shard's used flows are visited, each checked by its words. */
static void flows_clean(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    if (!x->egress_used.count && !x->ingress_used.count) return;
    uint32_t dead = 0, *scratch = x->io_scratch;
    for (uint32_t k = 0; k < x->egress_used.count; ++k) {
        Egress *f = &x->egress[x->egress_used.at[k]];
        if (!tx_live(b, &b->endpoints[f->owner], &f->token, f->boot)) scratch[dead++] = x->egress_used.at[k];
    }
    /* Backwards: ingress_free moves the last member into the freed place. */
    for (uint32_t k = x->ingress_used.count; k--;) {
        uint32_t at = x->ingress_used.at[k]; Endpoint *e = &b->endpoints[at/FLOW_SLOTS]; Ingress *f = ingress_at(x, at);
        if (!LOAD(&b->draining) && flow_live(b, e, &f->token, f->boot)) continue;
        for (uint32_t j = 0; j < CREDIT_WINDOW; ++j) if (f->buffers[j]) {
            server_message_cancel(f->buffers[j]); f->buffers[j] = NULL;
            size_t left = SUB(&e->pending[f->token.slot], 1); assert(left != SIZE_MAX); (void)left;
        }
        ingress_free(x, e, f); server_inbox_wake(e->rx);
    }
    for (uint32_t k = 0; k < dead; ++k) {
        Egress *f = &x->egress[scratch[k]];
        while (f->head) { ServerMessage *next = server_message_next(f->head); outgoing_release(b, f->head); f->head = next; }
        egress_free(x, f);
    }
}
static PeerResult credit_send(IoShard *x, Endpoint *e, const ServerPeerRouteToken *token,
                               uint64_t boot, uint8_t kind, uint32_t count) {
    uint8_t payload[8] = {kind, 0, 0, 0};
    for (unsigned i = 0; i < 4; ++i) payload[4+i] = (uint8_t)(count >> (8*i));
    SharedRoute *r = &x->bridge->routes[token->slot];
    PeerFrame f = {.type=PEER_CREDIT, .source=e->id, .source_boot=boot,
        .target=r->value.remote.domain, .target_boot=r->value.remote.generation,
        .payload=payload, .payload_bytes=sizeof payload};
    PeerResult rc = BRIDGE_MUX_TRY_SEND(x, token, &f);
    if (rc != PEER_OK && rc != PEER_FULL && rc != PEER_NOMEM && rc != PEER_BUSY && rc != PEER_STALE)
        (void)BRIDGE_MUX_FAIL(x, token, rc);
    return rc;
}
/* Used ingress flows only, round robin from a cursor, without a lock: the
 * route values read here belong to this shard's live connections. Grants
 * are sent after the reservations. */
static void credits(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    uint32_t used = x->ingress_used.count, budget = DRAIN_ITEMS, grants = 0, visited = 0, *send = x->io_scratch;
    if (!used) return;
    for (; visited < used && budget; ++visited) {
        uint32_t at = x->ingress_used.at[(x->ingress_cursor+visited)%used];
        Endpoint *e = &b->endpoints[at/FLOW_SLOTS]; Ingress *in = ingress_at(x, at);
        bool live = !LOAD(&b->draining) && flow_live(b, e, &in->token, in->boot);
        for (unsigned quantum = 0; live && in->pending && budget && quantum < 4; ++quantum) {
            SharedRoute *r = &b->routes[in->token.slot]; const PeerNegotiated *neg = &r->value.connection.negotiated;
            size_t cap = neg->max_frame-PEER_FRAME_HEADER-(neg->auth == PEER_HMAC ? PEER_MAC_BYTES : 0);
            ServerTag tag = {.session_slot=SERVER_NO_SESSION, .channel=in->token.slot,
                .channel_generation=in->token.generation, .source_generation=r->value.remote.generation,
                .target_generation=in->boot};
            ServerMessage *m = NULL;
            ServerResult rc = server_message_reserve(e->rx_producer, &tag, sizeof(Record)+cap, &m);
            if (rc != SERVER_OK) {
                /* Flag first, then retry: a worker releasing RX storage
                 * after the flag store sees it and wakes this shard; one
                 * that released before it is seen by the retry. Each shard
                 * has its own flag (word model 7). */
                STORE(&x->credit_blocked, true); BRIDGE_CREDIT_HOOK(x);
                rc = server_message_reserve(e->rx_producer, &tag, sizeof(Record)+cap, &m);
            }
            if (rc != SERVER_OK) break;
            ADD(&e->pending[in->token.slot], 1); in->buffers[(in->head+in->granted)%CREDIT_WINDOW] = m;
            in->pending--; in->granted++; in->notify++; budget--;
        }
        if (live && in->notify) send[grants++] = at;
    }
    x->ingress_cursor = (x->ingress_cursor+visited)%used;
    for (uint32_t k = 0; k < grants; ++k) {
        Endpoint *e = &b->endpoints[send[k]/FLOW_SLOTS]; Ingress *in = ingress_at(x, send[k]);
        if (credit_send(x, e, &in->token, in->boot, CREDIT_GRANT, in->notify) == PEER_OK) {
            x->credit_grants += in->notify; in->notify = 0;
        }
    }
    if (!budget) wake_shard(x); /* more requests may wait: continue next pass */
}
static void outgoing(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    ServerMessage *m = server_inbox_take(x->commands, DRAIN_ITEMS, b->budget.bridge_tx_bytes);
    while (m) {
        ServerMessage *next = server_message_next(m); Record record; memcpy(&record, server_message_data(m), sizeof record);
        Endpoint *e = endpoint_by_id(b, record.source);
        bool live = tx_live(b, e, &record.token, record.source_boot);
        Egress *f = live ? egress(x, e, &record.token, record.source_boot, true) : NULL;
        if (!f) {
            if (live) { pthread_mutex_lock(&b->mu); fence_full_locked(b, record.token.slot, PEER_FULL); pthread_mutex_unlock(&b->mu); }
            outgoing_release(b, m);
        }
        else {
            server_message_chain(m, NULL);
            if (f->tail) server_message_chain(f->tail, m); else f->head = m;
            f->tail = m; f->count++;
        }
        m = next;
    }
    /* Used flows only, round robin from a cursor; liveness for the pass is
     * read first (bit 31 of each visit entry). */
    uint32_t used = x->egress_used.count, *visit = x->io_scratch, budget = DRAIN_ITEMS, n;
    if (!used) return;
    for (n = 0; n < used; ++n) {
        uint32_t slot = x->egress_used.at[(x->egress_cursor+n)%used]; Egress *f = &x->egress[slot];
        visit[n] = slot | (tx_live(b, &b->endpoints[f->owner], &f->token, f->boot) ? 0x80000000u : 0);
    }
    for (n = 0; n < used && budget; ++n) {
        if (!(visit[n] & 0x80000000u)) continue;
        Egress *f = &x->egress[visit[n] & 0x7fffffffu]; Endpoint *e = &b->endpoints[f->owner];
        assert(f->credits+f->requested <= f->count && f->credits+f->requested <= CREDIT_WINDOW);
        uint32_t want = f->count < CREDIT_WINDOW ? f->count : CREDIT_WINDOW;
        want -= f->credits+f->requested;
        if (want && credit_send(x, e, &f->token, f->boot, CREDIT_REQUEST, want) == PEER_OK) {
            f->requested += want; x->credit_requests += want;
        }
        if (f->credits && f->head) {
            m = f->head; Record record; memcpy(&record, server_message_data(m), sizeof record);
            PeerFrame frame = {.type=record.type, .source=record.source, .target=record.target,
                .source_boot=record.source_boot, .target_boot=record.target_boot, .payload_bytes=record.bytes,
                .payload=(const uint8_t *)server_message_data(m)+sizeof record};
            PeerResult rc = BRIDGE_MUX_TRY_SEND(x, &f->token, &frame);
            if (rc == PEER_OK) {
                f->head = server_message_next(m); if (!f->head) f->tail = NULL;
                f->count--; f->credits--; budget--; outgoing_release(b, m);
            } else if (rc != PEER_FULL && rc != PEER_NOMEM && rc != PEER_BUSY && rc != PEER_STALE)
                (void)BRIDGE_MUX_FAIL(x, &f->token, rc);
        }
        if (!f->count) assert(!f->credits && !f->requested);
    }
    x->egress_cursor = (x->egress_cursor+n)%used;
    for (uint32_t k = 0; k < n; ++k) {
        Egress *f = &x->egress[visit[k] & 0x7fffffffu];
        if (f->used && !f->count) egress_free(x, f);
    }
}
/* Every shard announces the local domains on its own connections (design
 * §7.2): it reads the endpoints under one lock when the announce serial
 * moved, and compares with what it announced (announced[]). */
static void announcements(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    uint64_t serial = LOAD(&b->announce_serial);
    if (serial == x->announce_seen) return;
    uint64_t boots[SERVER_PEER_DOMAINS], directories[SERVER_PEER_DOMAINS]; bool readies[SERVER_PEER_DOMAINS];
    pthread_mutex_lock(&b->mu);
    x->announce_seen = LOAD(&b->announce_serial);
    for (uint32_t i = 0; i < b->count; i++) {
        bool draining = LOAD(&b->draining);
        boots[i] = draining ? b->endpoints[i].drain_boot : b->endpoints[i].online ? b->endpoints[i].boot : 0;
        readies[i] = !draining && b->endpoints[i].business_ready; directories[i] = b->endpoints[i].directory;
    }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t i = 0; i < b->count; i++) {
        uint64_t boot = boots[i], directory = directories[i]; bool ready = readies[i];
        if (x->announced[i] != boot) {
            if (x->announced[i]) (void)server_peer_mux_local_down(x->mux, b->endpoints[i].id, x->announced[i]);
            if (boot) (void)server_peer_mux_local_up(x->mux, b->endpoints[i].id, boot);
            x->announced[i] = boot;
        }
        if (boot) (void)server_peer_mux_local_status(x->mux, b->endpoints[i].id, boot,
            server_peer_host_config(b->host)->peer_name, ready);
        if (boot) (void)server_peer_mux_local_directory(x->mux, b->endpoints[i].id, boot, directory);
    }
}
/* This shard's network routes whose failure was requested, and its
 * retiring network routes that every endpoint has cleaned: one lock to
 * collect them (a route is never both: fail_requested needs it active,
 * retiring needs it inactive), the mux calls after it, one more lock only
 * if something was cleaned. No lock at all while both lists are empty. */
/* A clean retiring route stops retiring in the same critical section that
 * picks it, before its CLEANED reaches the mux: CLEANED can release the
 * peer's lease, after which a new connection (on any shard) may bring the
 * slot up again, and mux_up requires a slot that is no longer retiring.
 * Only this shard cleans its routes, so the CLEANED that follows cannot be
 * overtaken; a refused one (a token the mux no longer has) leaves nothing
 * to retire. */
static void terminals(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    if (!LOAD(&x->failing_count) && !LOAD(&x->retiring_count)) return;
    TerminalWork *w = x->terminal_work; uint32_t n = 0, fails;
    pthread_mutex_lock(&b->mu);
    while (x->failing.count) {
        SharedRoute *s = &b->routes[x->failing.at[x->failing.count-1]];
        w[n++] = (TerminalWork){.token=s->value.token, .why=s->reason, .slot=(uint32_t)(s-b->routes), .fail=true};
        set_fail_requested(b, s, false);
    }
    fails = n;
    for (uint32_t k = 0; k < x->retiring.count; ++k) {
        uint32_t slot = x->retiring.at[k]; SharedRoute *s = &b->routes[slot];
        if (LOAD(&s->pending)) continue;
        bool clean = true;
        for (uint32_t i = 0; clean && i < b->count; i++) {
            Endpoint *e = &b->endpoints[i];
            if (LOAD(&e->pending[slot]) || (e->attached && e->cleaned[slot] != s->value.token.generation)) clean = false;
        }
        if (clean) { assert(n < b->network_capacity); w[n++] = (TerminalWork){.token=s->value.token, .slot=slot}; }
    }
    for (uint32_t k = fails; k < n; ++k) set_retiring(b, &b->routes[w[k].slot], false);
    pthread_mutex_unlock(&b->mu);
    for (uint32_t k = 0; k < fails; ++k) (void)BRIDGE_MUX_FAIL(x, &w[k].token, w[k].why);
    for (uint32_t k = fails; k < n; ++k) (void)BRIDGE_MUX_CLEANED(x, &w[k].token);
}
/* Private sessions bind both worker instances. They never enter TLS/wire
 * negotiation and cannot collide with remote-peer routes: their peer is self,
 * their token namespace is disjoint, and each pair has a non-wrapping serial. */
static Peer128 local_session(ServerPeerBridge *b, uint32_t slot, uint64_t generation) {
    SharedRoute *r = &b->routes[slot]; Sha256 hash; sha256_init(&hash);
    static const uint8_t label[] = "gogo-local-pair-v1";
    sha256_update(&hash, label, sizeof label-1);
    sha256_update(&hash, server_peer_host_id(b->host)->bytes, 16);
    sha256_update(&hash, server_peer_host_boot(b->host)->bytes, 16);
    uint64_t fields[] = {slot, generation, b->endpoints[r->owner].id, b->endpoints[r->owner].boot,
        b->endpoints[r->target].id, b->endpoints[r->target].boot};
    for (unsigned i = 0; i < sizeof fields/sizeof *fields; ++i) {
        uint8_t bytes[8]; uint64_t v = fields[i];
        for (unsigned j = 0; j < 8; ++j) { bytes[j] = (uint8_t)v; v >>= 8; }
        sha256_update(&hash, bytes, sizeof bytes);
    }
    uint8_t digest[32]; sha256_final(&hash, digest); Peer128 id; memcpy(id.bytes, digest, 16); return id;
}
/* Also the backstop of uncharge's wake: an owner that still owes its
 * cleaned[] pass while nothing is pending for the slot is woken (once per
 * I/O pass at most) rather than left to sleep. */
static bool local_cleaned(ServerPeerBridge *b, SharedRoute *r) {
    Endpoint *e = &b->endpoints[r->owner]; uint32_t slot = r->value.token.slot;
    if (LOAD(&r->pending) || LOAD(&e->pending[slot])) return false;
    if (!e->attached || e->cleaned[slot] == r->value.token.generation) return true;
    server_inbox_wake(e->rx); return false;
}
/* Shard 0 controls the local pairs (design §7.3). */
static void local_routes(ServerPeerBridge *b) {
    pthread_mutex_lock(&b->mu); bool changed = false;
    for (uint32_t slot = b->network_capacity; slot < b->capacity; slot += 2) {
        SharedRoute *a = &b->routes[slot], *z = &b->routes[slot+1];
        if (a->active && (!current(b, &a->value.token) || !current(b, &z->value.token))) {
            conn_fence(b, a); set_fenced(b, a, true); set_fenced(b, z, true);
            set_active(b, a, false); set_active(b, z, false); set_retiring(b, a, true); set_retiring(b, z, true);
            set_fail_requested(b, a, false); set_fail_requested(b, z, false); changed = true;
            assert(b->local_stats.active_channels); b->local_stats.active_channels--;
        }
        if (a->retiring) { bool ca = local_cleaned(b, a), cz = local_cleaned(b, z); /* both: each may wake its owner */
            if (ca && cz) { set_retiring(b, a, false); set_retiring(b, z, false); } }
        if (LOAD(&b->stopping) || LOAD(&b->draining) || a->active || a->retiring || a->value.token.generation >= UINT64_MAX >> WORD_SHIFT ||
            !b->endpoints[a->owner].online || !b->endpoints[a->target].online) continue;
        uint64_t generation = a->value.token.generation+1;
        Peer128 session = local_session(b, slot, generation);
        if (!peer128_valid(&session)) continue;
        /* The pair's own connection word, then the route words: a route
         * is live only once both say so. */
        uint32_t conn = b->peer_conns+(slot-b->network_capacity)/2;
        for (uint32_t i = slot; i < slot+2; ++i) {
            SharedRoute *r = &b->routes[i]; Endpoint *target = &b->endpoints[r->target];
            r->value = (ServerPeerRoute){.token={i, generation, session},
                .connection={.token={UINT32_MAX, generation, session}, .peer=*server_peer_host_id(b->host),
                    .boot=*server_peer_host_boot(b->host), .negotiated={.session=session, .ref_bits=64,
                        .max_frame=PEER_FRAME_MAX, .capabilities=b->config.network.capabilities &
                            (PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE | PEER_CAP_FLOAT | PEER_CAP_DOMAIN_MUX)}},
                .remote={*server_peer_host_id(b->host), *server_peer_host_boot(b->host), target->id, target->boot}};
            r->conn = conn; r->fenced = false; set_fail_requested(b, r, false);
            r->source_boot = b->endpoints[r->owner].boot;
        }
        STORE(&b->conn_words[conn], generation << 1);
        set_active(b, a, true); set_active(b, z, true);
        b->local_stats.active_channels++; changed = true;
    }
    if (changed) routes_changed_locked(b);
    pthread_mutex_unlock(&b->mu);
}
/* Peer names this shard's mux knows, compared with what it last published
 * (no lock); a change is published under mu with this shard's token, and a
 * name is cleared only by the shard that published it. */
static void names_update(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    for (uint32_t i = 0; i < b->peer_capacity; ++i) {
        ServerPeerInfo info; NamedPeer *seen = &x->names_seen[i], now = *seen;
        now.known = server_peer_mux_peer_name(x->mux, i, &info, now.name);
        if (now.known) { now.peer = info.peer; now.boot = info.boot; now.token = info.token; now.shard = x->index; }
        if (now.known == seen->known && (!now.known || (!strcmp(now.name, seen->name) &&
            peer128_equal(&now.peer, &seen->peer) && peer128_equal(&now.boot, &seen->boot)))) continue;
        pthread_mutex_lock(&b->mu);
        NamedPeer *n = &b->names[i];
        if (now.known) *n = now;
        else if (n->known && n->shard == x->index && connection_equal(&n->token, &seen->token)) n->known = false;
        ADD(&b->names_serial, 1);
        pthread_mutex_unlock(&b->mu);
        *seen = now;
    }
}
static NamedPeer *named(ServerPeerBridge *b, NamedPeer *names, uint32_t slot, NamedPeer *local) {
    if (slot) return &names[slot-1];
    local->peer = *server_peer_host_id(b->host); local->boot = *server_peer_host_boot(b->host); local->known = true;
    memcpy(local->name, server_peer_host_config(b->host)->peer_name, sizeof local->name); return local;
}
/* A shard's diagnostics, built WITHOUT mu into its stage buffer and swapped
 * with its published view under mu. Shard 0 reports the shared sections
 * (O(members^2 + peers^2), outside the lock that VM owners share) and its
 * own pending connections; another shard its pending connections only.
 * Name conflicts pair each later instance with the first earlier instance
 * announcing that name: one per peer (shard 0, from a copy of the names). */
static void diag_refresh(IoShard *x, uint64_t now) {
    ServerPeerBridge *b = x->bridge; ServerPeerNetwork *net = server_peer_mux_network(x->mux);
    uint32_t count = 0, cursor = 0;
    while (count < x->diag_capacity && server_peer_network_diag_next(net, &cursor, &x->diag_stage[count])) count++;
    if (!x->index) {
        NamedPeer *names = x->names_scratch;
        pthread_mutex_lock(&b->mu); memcpy(names, b->names, b->peer_capacity*sizeof *names); pthread_mutex_unlock(&b->mu);
        for (uint32_t j = 1; j <= b->peer_capacity && count < x->diag_capacity; ++j) {
            NamedPeer *y = &names[j-1]; if (!y->known || !y->name[0]) continue;
            for (uint32_t i = 0; i < j; ++i) {
                NamedPeer local, *z = named(b, names, i, &local);
                if (!z->known || strcmp(z->name, y->name) || (peer128_equal(&z->peer, &y->peer) && peer128_equal(&z->boot, &y->boot))) continue;
                ServerPeerDiag *d = &x->diag_stage[count++];
                *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_CONFLICT, .role=SERVER_PEER_CONFLICT_NAME, .state=SERVER_PEER_CONFLICT_LIVE,
                    .slot=j, .peer=z->peer, .boot=z->boot, .other_peer=y->peer, .other_boot=y->boot, .count=1,
                    .verified=true, .connected=true, .result=-1};
                memcpy(d->name, z->name, 32); memcpy(d->other_name, y->name, 32); break;
            }
        }
    }
    pthread_mutex_lock(&b->mu);
    ServerPeerDiag *view = x->diag_view; x->diag_view = x->diag_stage; x->diag_stage = view; x->diag_count = count;
    pthread_mutex_unlock(&b->mu);
    x->diag_version = server_peer_network_diag_version(net); x->diag_at = now;
}
static void shard_publish(IoShard *x, const ServerPeerMuxStats *stats, uint64_t probe) {
    uint64_t waiting = 0, buffers = 0;
    for (uint32_t k = 0; k < x->egress_used.count; ++k) {
        Egress *f = &x->egress[x->egress_used.at[k]]; waiting += f->count-f->credits;
    }
    for (uint32_t k = 0; k < x->ingress_used.count; ++k) buffers += ingress_at(x, x->ingress_used.at[k])->granted;
    pthread_mutex_lock(&x->stats_mu);
    x->stats = stats->network.io; x->stats.probe_ack = probe; x->network_stats = stats->network;
    x->credit_snapshot = (ServerPeerQueueStats){.credit_requests=x->credit_requests,
        .credit_grants=x->credit_grants, .credit_received=x->credit_received,
        .credit_waiting=waiting, .credit_buffers=buffers};
    pthread_mutex_unlock(&x->stats_mu);
}
static bool shards_drained(ServerPeerBridge *b) {
    for (uint32_t s = 0; s < b->shards; ++s) if (!LOAD(&b->shard[s].drained)) return false;
    return true;
}
static void *run_io(void *ctx) {
    IoShard *x = ctx; ServerPeerBridge *b = x->bridge;
    char thread[16];
    if (b->shards == 1) snprintf(thread, sizeof thread, "gogo-io");
    else snprintf(thread, sizeof thread, "gogo-io%u", x->index);
    server_thread_name(thread);
    ServerPeerMuxCallbacks cb = {x, mux_up, mux_frame, mux_down, mux_credit, mux_status};
    ServerPeerMuxConfig config = b->config;
    config.network.command_fd = server_inbox_fd(x->commands);
    config.network.control = b->control; config.network.shard = x->index;
    config.routes_per_peer = 2*SERVER_PEER_DOMAINS; config.route_generations = b->route_generations;
    ServerResult rc = server_peer_mux_new(b->host, &config, &cb, &x->mux);
    ServerPeerMuxStats initial = {0};
    if (rc == SERVER_OK) { server_peer_mux_stats(x->mux, &initial); shard_publish(x, &initial, 0); }
    pthread_mutex_lock(&b->mu); x->startup = rc; x->initialized = true;
    pthread_cond_broadcast(&b->started_cv); pthread_mutex_unlock(&b->mu);
    if (rc != SERVER_OK) return NULL;
    bool quiesced = false, leaving = false;
    for (;;) {
        server_inbox_ack(x->commands);
        bool stop = LOAD(&b->stopping), draining = LOAD(&b->draining); uint64_t probe = LOAD(&b->probe), deadline = UINT64_MAX;
        if (stop) break;
        if (draining) { pthread_mutex_lock(&b->mu); deadline = b->drain_stats.deadline_ms; pthread_mutex_unlock(&b->mu); }
        if (draining && !x->index && now_ms() >= deadline) {
            /* Shard 0 keeps the deadline (design §7.5) and stops every shard. */
            ServerPeerMuxStats wire; server_peer_mux_stats(x->mux, &wire);
            size_t queued_items = 0; uint64_t held = wire.network.io.tx_held_bytes;
            for (uint32_t s = 0; s < b->shards; ++s) {
                ServerInboxStats queued; server_inbox_stats(b->shard[s].commands, &queued); queued_items += queued.used_items;
                if (s) { pthread_mutex_lock(&b->shard[s].stats_mu); held += b->shard[s].stats.tx_held_bytes; pthread_mutex_unlock(&b->shard[s].stats_mu); }
            }
            pthread_mutex_lock(&b->mu); STORE(&b->stopping, true); b->drain_stats.timed_out = true;
            b->drain_stats.unflushed_frames = queued_items; b->drain_stats.unflushed_wire_bytes = held;
            pthread_mutex_unlock(&b->mu); wake_shards(b); break;
        }
        if (draining && !quiesced) { server_peer_mux_quiesce(x->mux); quiesced = true; }
        flows_clean(x); terminals(x); if (!x->index) local_routes(b);
        if (!leaving) { announcements(x); credits(x); outgoing(x); }
        if (draining && !leaving) {
            ServerInboxStats queued; server_inbox_stats(x->commands, &queued);
            if (!queued.used_items) { server_peer_mux_leave(x->mux); leaving = true; }
        }
        /* Nothing left to flush after LEAVE (no peers, or all sent): shard
         * 0 passes without waiting once every shard has drained. Until then
         * it waits like the others: each shard stores drained and then wakes
         * shard 0, whose inbox latches a wake that comes before its poll. */
        bool flushed = leaving && server_peer_mux_drained(x->mux);
        int wait = flushed && !x->index && shards_drained(b) ? 0 : 50;
        if (flushed && !LOAD(&x->drained)) { STORE(&x->drained, true); wake_shard(&b->shard[0]); }
        if (draining) { uint64_t now = now_ms(); if (now >= deadline) continue;
            if (deadline-now < (uint64_t)wait) wait = (int)(deadline-now); }
        rc = server_peer_mux_step(x->mux, wait);
        ServerPeerMuxStats stats; server_peer_mux_stats(x->mux, &stats);
        shard_publish(x, &stats, probe);
        names_update(x);
        if (rc != SERVER_OK) {
            pthread_mutex_lock(&b->mu); __atomic_store_n(&b->failed, true, __ATOMIC_RELEASE); STORE(&b->stopping, true);
            pthread_mutex_unlock(&b->mu); wake_shards(b); break;
        }
        uint64_t now = now_ms(), names = LOAD(&b->names_serial);
        if ((!x->index && (names != x->names_seen_serial || now-x->diag_at >= 1000)) ||
            server_peer_network_diag_version(server_peer_mux_network(x->mux)) != x->diag_version) {
            x->names_seen_serial = names; diag_refresh(x, now);
        }
        if (!x->index && leaving && shards_drained(b)) {
            pthread_mutex_lock(&b->mu); STORE(&b->stopping, true); b->drain_stats.done = true; pthread_mutex_unlock(&b->mu);
            wake_shards(b); break;
        }
    }
    if (!x->index) local_routes(b);
    server_peer_mux_stop(x->mux); ServerPeerMuxStats final; server_peer_mux_stats(x->mux, &final);
    shard_publish(x, &final, LOAD(&b->probe)); diag_refresh(x, now_ms());
    server_peer_mux_free(x->mux); x->mux = NULL;
    server_inbox_close(x->commands, SERVER_CLOSED); wake_owners(b);
    flows_clean(x);
    /* At most FLOW_SLOTS accepted buffers remain. Discard every batch;
     * unpublished reservations are cancelled by their worker on detach. */
    ServerMessage *m;
    while ((m = server_inbox_take(x->commands, DRAIN_ITEMS, b->budget.bridge_tx_bytes))) while (m) {
        ServerMessage *next = server_message_next(m); outgoing_release(b, m); m = next;
    }
    return NULL;
}
/* Endpoints keep their per-message counters on their own cache line. */
static Endpoint *endpoints_alloc(uint32_t count) {
    void *p = NULL;
    if (posix_memalign(&p, 64, (size_t)count*sizeof(Endpoint))) return NULL;
    memset(p, 0, (size_t)count*sizeof(Endpoint)); return p;
}
size_t server_peer_bridge_frame_cost(void) { return server_message_cost(sizeof(Record)+PEER_FRAME_MAX); }
uint64_t server_peer_bridge_vm_tables(const ServerBudgetConfig *c) {
    return peer_dispatch_table_bytes((uint32_t)c->max_calls, (uint32_t)c->max_watches);
}
/* A shard's I/O-side tables and its TX inbox (the TX budget node under
 * parent: "bridge.tx", or "bridge.tx.N" with more than one shard). */
static ServerResult shard_init(ServerPeerBridge *b, IoShard *x, uint32_t index, ServerBudget *parent, uint32_t diag_capacity) {
    x->bridge = b; x->index = index; x->announce_seen = UINT64_MAX; x->names_seen_serial = UINT64_MAX;
    if (pthread_mutex_init(&x->stats_mu, NULL)) return SERVER_NOMEM;
    flow_table_init(&x->egress_table);
    x->announced = calloc(b->count, sizeof *x->announced);
    x->terminal_work = calloc(b->network_capacity, sizeof *x->terminal_work);
    x->io_scratch = calloc((size_t)b->count*FLOW_SLOTS, sizeof *x->io_scratch);
    x->names_seen = calloc(b->peer_capacity ? b->peer_capacity : 1, sizeof *x->names_seen);
    x->names_scratch = calloc(b->peer_capacity ? b->peer_capacity : 1, sizeof *x->names_scratch);
    x->diag_capacity = diag_capacity;
    x->diag_view = calloc(diag_capacity ? diag_capacity : 1, sizeof *x->diag_view);
    x->diag_stage = calloc(diag_capacity ? diag_capacity : 1, sizeof *x->diag_stage);
    if (!x->announced || !x->terminal_work || !x->io_scratch || !x->names_seen || !x->names_scratch || !x->diag_view || !x->diag_stage ||
        !list_init(&x->failing, b->network_capacity) || !list_init(&x->retiring, b->network_capacity) ||
        !list_init(&x->egress_used, FLOW_SLOTS) || !list_init(&x->ingress_used, b->count*FLOW_SLOTS)) return SERVER_NOMEM;
    char name[SERVER_BUDGET_NAME];
    if (b->shards > 1) snprintf(name, sizeof name, "bridge.tx.%u", index); else snprintf(name, sizeof name, "bridge.tx");
    ServerInboxLimits limits = {.generation = 1, .max_items = b->budget.bridge_tx_items, .max_bytes = b->budget.bridge_tx_bytes,
        .max_payload = sizeof(Record)+PEER_FRAME_MAX, .max_producers = b->count,
        .max_channels = FLOW_SLOTS, .channel_items = b->budget.channel_items, .channel_bytes = b->budget.channel_bytes,
        .budget_parent = parent, .budget_name = name, .budget_class = SERVER_BUDGET_DATA};
    return server_inbox_new(&limits, NULL, &x->commands);
}
static void shard_free(IoShard *x) {
    if (!x->bridge) return;
    server_inbox_free(x->commands); x->commands = NULL;
    list_free(&x->failing); list_free(&x->retiring); list_free(&x->egress_used); list_free(&x->ingress_used);
    free(x->announced); free(x->terminal_work); free(x->io_scratch); free(x->names_seen); free(x->names_scratch);
    free(x->diag_view); free(x->diag_stage);
    pthread_mutex_destroy(&x->stats_mu);
}
/* An endpoint's per-shard TX producer and ingress tables. */
static ServerResult endpoint_shards_init(ServerPeerBridge *b, Endpoint *e) {
    e->tx_producer = calloc(b->shards, sizeof *e->tx_producer); e->ingress = calloc(b->shards, sizeof *e->ingress);
    if (!e->tx_producer || !e->ingress) return SERVER_NOMEM;
    for (uint32_t s = 0; s < b->shards; ++s) {
        IngressTable *in = &e->ingress[s];
        in->flows = calloc(FLOW_SLOTS, sizeof *in->flows); in->table = malloc(sizeof *in->table);
        in->home = calloc(FLOW_SLOTS, sizeof *in->home);
        if (!in->flows || !in->table || !in->home) return SERVER_NOMEM;
        flow_table_init(in->table);
        ServerResult rc = server_producer_new(b->shard[s].commands, 1, &e->tx_producer[s]); if (rc != SERVER_OK) return rc;
    }
    return SERVER_OK;
}
static void endpoint_shards_free(ServerPeerBridge *b, Endpoint *e) {
    for (uint32_t s = 0; s < b->shards; ++s) {
        if (e->tx_producer) server_producer_free(e->tx_producer[s]);
        if (e->ingress) { free(e->ingress[s].flows); free(e->ingress[s].table); free(e->ingress[s].home); }
    }
    free(e->tx_producer); free(e->ingress); e->tx_producer = NULL; e->ingress = NULL;
}
ServerResult server_peer_bridge_new(const ServerPeerConfig *c, const ServerReactorConfig *reactor,
                                    const ServerBudgetConfig *budget, ServerBudget *process,
                                    const uint32_t *ids, uint32_t count, uint32_t shards, ServerPeerBridge **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!c || !reactor || !budget || !ids || !count || count > SERVER_PEER_DOMAINS || !shards || shards > SERVER_PEER_SHARDS_MAX ||
        server_budget_config_check(budget, server_peer_bridge_frame_cost(), NULL) != SERVER_OK) return SERVER_INVALID;
    ServerPeerBridge *b = calloc(1, sizeof *b); if (!b) return SERVER_NOMEM;
    b->budget = *budget; b->shards = shards;
    b->peer_capacity = server_peer_capacity(c);
    b->drain_ms = c->drain_ms ? c->drain_ms : 1000;
    if (pthread_mutex_init(&b->mu, NULL)) { free(b); return SERVER_NOMEM; }
    if (pthread_cond_init(&b->started_cv, NULL)) { pthread_mutex_destroy(&b->mu); free(b); return SERVER_NOMEM; }
    ServerPeerError error; ServerResult rc = server_peer_host_open(c, &b->host, &error);
    if (rc != SERVER_OK) goto failed;
    uint32_t peer_capacity = server_peer_capacity(c);
    b->count = count; b->network_capacity = (peer_capacity ? peer_capacity : 1)*SERVER_PEER_DOMAINS*2;
    b->capacity = b->network_capacity+count*(count-1);
    b->routes = calloc(b->capacity, sizeof *b->routes); b->endpoints = endpoints_alloc(count);
    b->peer_conns = peer_capacity ? peer_capacity : 1; b->conn_capacity = b->peer_conns+count*(count-1)/2;
    b->route_words = calloc(b->capacity, sizeof *b->route_words); b->conn_words = calloc(b->conn_capacity, sizeof *b->conn_words);
    b->endpoint_words = calloc(count, sizeof *b->endpoint_words);
    b->route_generations = calloc(b->network_capacity, sizeof *b->route_generations);
    b->shard = calloc(shards, sizeof *b->shard);
    b->names = calloc(b->peer_capacity ? b->peer_capacity : 1, sizeof *b->names);
    if (!b->routes || !b->endpoints || !b->route_words || !b->conn_words || !b->endpoint_words || !b->route_generations ||
        !b->shard || !b->names || !list_init(&b->active, b->capacity) || !list_init(&b->retiring, b->capacity)) { rc = SERVER_NOMEM; goto failed; }
    uint32_t slot = b->network_capacity;
    for (uint32_t i = 0; i < count; ++i) for (uint32_t j = i+1; j < count; ++j, slot += 2) {
        b->routes[slot] = (SharedRoute){.local=true, .owner=i, .target=j, .reverse=slot+1};
        b->routes[slot+1] = (SharedRoute){.local=true, .owner=j, .target=i, .reverse=slot};
    }
    ServerBudget *tx_parent = process;
    if (shards > 1) {
        ServerBudgetLimits tl = {budget->bridge_tx_bytes, budget->bridge_tx_items, 0, 0};
        rc = server_budget_new(process, "bridge.tx", &tl, &b->tx_parent); if (rc != SERVER_OK) goto failed;
        tx_parent = b->tx_parent;
    }
    /* Shard 0 reports the shared diagnostics (plus one name conflict per
     * peer), the others their pending connections. */
    for (uint32_t s = 0; s < shards; ++s) {
        uint32_t diag = s ? server_peer_diag_pending_capacity(c) : server_peer_diag_capacity(c)+b->peer_capacity;
        rc = shard_init(b, &b->shard[s], s, tx_parent, diag); if (rc != SERVER_OK) goto failed;
    }
    ServerInboxLimits limits = {.generation = 1, .max_items = budget->domain_rx_items, .max_bytes = budget->domain_rx_bytes,
        .max_payload = sizeof(Record)+PEER_FRAME_MAX, .max_producers = 1,
        .max_channels = FLOW_SLOTS, .channel_items = budget->channel_items, .channel_bytes = budget->channel_bytes,
        .budget_parent = process, .budget_class = SERVER_BUDGET_DATA};
    for (uint32_t i = 0; i < count; i++) {
        Endpoint *e = &b->endpoints[i]; e->bridge = b; e->id = ids[i]; e->index = i;
        e->cleaned = calloc(b->capacity, sizeof *e->cleaned); e->pending = calloc(b->capacity, sizeof *e->pending);
        e->routes = calloc(b->capacity, sizeof *e->routes);
        e->sync_scratch = calloc(b->capacity, sizeof *e->sync_scratch);
        if (!e->cleaned || !e->pending || !e->routes || !e->sync_scratch || !list_init(&e->installed, b->capacity)) { rc = SERVER_NOMEM; goto failed; }
        char name[SERVER_BUDGET_NAME]; snprintf(name, sizeof name, "domain.%u.rx", ids[i]); limits.budget_name = name;
        rc = server_inbox_new(&limits, NULL, &e->rx); if (rc != SERVER_OK) goto failed;
        rc = server_producer_new(e->rx, 1, &e->rx_producer); if (rc != SERVER_OK) goto failed;
        rc = endpoint_shards_init(b, e); if (rc != SERVER_OK) goto failed;
    }
    server_peer_mux_defaults(&b->config); b->config.max_routes = b->network_capacity;
    b->config.max_local_domains = count; b->config.max_peer_domains = SERVER_PEER_DOMAINS;
    b->config.network.reactor = *reactor; b->config.network.reactor.allocator = NULL;
    b->config.network.reactor.prefix_bytes = 4;
    b->config.network.reactor.max_frame_bytes = b->config.network.reactor.max_write_bytes = PEER_FRAME_MAX;
    b->config.network.reactor.tx_items = budget->net_tx_items;
    b->config.network.reactor.tx_bytes = budget->net_tx_bytes;
    b->config.network.reactor.per_connection_tx_bytes = budget->connection_tx_bytes;
    b->config.network.reactor.control_tx_items = budget->net_tx_items/8;
    b->config.network.reactor.control_tx_bytes = budget->net_tx_bytes/8;
    b->config.network.reactor.per_connection_control_bytes = budget->connection_tx_bytes/8;
    b->config.network.reactor.budget_parent = process; b->config.network.reactor.budget_name = "net.tx";
    b->config.network.rx_items = budget->net_rx_items; b->config.network.rx_bytes = budget->net_rx_bytes;
    b->config.network.budget = process; b->config.network.tls_connection_bytes = budget->tls_connection_bytes;
    b->config.network.capabilities &= ~PEER_CAP_REF48;
    /* Wide identity profile: a compact peer fails the handshake with PEER_PROFILE. */
    b->config.network.capabilities |= PEER_CAP_WIDE | PEER_CAP_CREDIT | PEER_CAP_DOMAIN_STATUS | PEER_CAP_DIRECTORY;
    b->config.network.required |= PEER_CAP_WIDE | PEER_CAP_REF64 | PEER_CAP_CREDIT | PEER_CAP_LEAVE | PEER_CAP_DOMAIN_STATUS | PEER_CAP_DIRECTORY;
#if GOGO_FLOAT
    b->config.network.capabilities |= PEER_CAP_FLOAT;
#endif
    *out = b; return SERVER_OK;
failed:
    server_peer_bridge_free(b); return rc;
}
void server_peer_bridge_passive(ServerPeerBridge *b) { b->passive = true; }
/* The shared peer control first, then one thread per shard; shard 0 binds
 * the listener. Any shard's failure fails the start. */
ServerResult server_peer_bridge_start(ServerPeerBridge *b) {
    if (b->started) return SERVER_BUSY;
    ServerResult rc = server_peer_control_new(b->host, &b->config.network, b->shards, &b->control);
    if (rc != SERVER_OK) return rc;
    b->started = true;
    for (uint32_t s = 0; s < b->shards; ++s) {
        IoShard *x = &b->shard[s];
        if (server_thread_create(&x->thread, run_io, x)) {
            pthread_mutex_lock(&b->mu); x->startup = SERVER_IO; x->initialized = true; pthread_mutex_unlock(&b->mu);
            continue;
        }
        x->started = true;
    }
    pthread_mutex_lock(&b->mu); rc = SERVER_OK;
    for (uint32_t s = 0; s < b->shards; ++s) {
        while (!b->shard[s].initialized) pthread_cond_wait(&b->started_cv, &b->mu);
        if (b->shard[s].startup != SERVER_OK && rc == SERVER_OK) rc = b->shard[s].startup;
    }
    pthread_mutex_unlock(&b->mu); return rc;
}
uint32_t server_peer_bridge_shards(const ServerPeerBridge *b) { return b->shards; }
bool server_peer_bridge_shard_thread(ServerPeerBridge *b, uint32_t shard, pthread_t *out) {
    if (!b || !b->started || shard >= b->shards || !b->shard[shard].started) return false;
    *out = b->shard[shard].thread; return true;
}
bool server_peer_bridge_thread(ServerPeerBridge *b, pthread_t *out) { return server_peer_bridge_shard_thread(b, 0, out); }
void server_peer_bridge_stop(ServerPeerBridge *b) {
    if (!b) return;
    pthread_mutex_lock(&b->mu);
    bool running = b->started;
    for (uint32_t s = 0; running && s < b->shards; ++s) if (!b->shard[s].initialized || b->shard[s].startup != SERVER_OK) running = false;
    if (!LOAD(&b->stopping) && !LOAD(&b->draining)) {
        if (!running) STORE(&b->stopping, true);
        else {
            /* drain_boot first: the I/O side reads it once draining is set. */
            for (uint32_t i = 0; i < b->count; ++i)
                b->endpoints[i].drain_boot = b->endpoints[i].online ? b->endpoints[i].boot : 0;
            b->drain_stats.started = true;
            uint64_t now = now_ms(); b->drain_stats.deadline_ms = now > UINT64_MAX-b->drain_ms ? UINT64_MAX : now+b->drain_ms;
            STORE(&b->draining, true); ADD(&b->announce_serial, 1);
        }
    }
    for (uint32_t i = 0; b->endpoints && i < b->count; i++) if (b->endpoints[i].rx) server_inbox_wake(b->endpoints[i].rx);
    for (uint32_t s = 0; b->shard && s < b->shards; ++s) if (b->shard[s].commands) wake_shard(&b->shard[s]);
    pthread_mutex_unlock(&b->mu);
}
void server_peer_bridge_join(ServerPeerBridge *b) {
    if (!b || !b->started) return;
    for (uint32_t s = 0; s < b->shards; ++s) if (b->shard[s].started) { pthread_join(b->shard[s].thread, NULL); b->shard[s].started = false; }
    b->started = false;
}
void server_peer_bridge_free(ServerPeerBridge *b) {
    if (!b) return;
    server_peer_bridge_stop(b); server_peer_bridge_join(b);
    for (uint32_t i = 0; b->endpoints && i < b->count; i++) {
        Endpoint *e = &b->endpoints[i];
        endpoint_shards_free(b, e);
        server_producer_free(e->rx_producer); server_inbox_free(e->rx);
        free(e->routes); free(e->pending); free(e->cleaned);
        free(e->sync_scratch); list_free(&e->installed);
    }
    for (uint32_t s = 0; b->shard && s < b->shards; ++s) shard_free(&b->shard[s]);
    server_budget_free(b->tx_parent);
    server_peer_control_free(b->control);
    list_free(&b->active); list_free(&b->retiring);
    server_peer_host_close(b->host);
    free(b->endpoints); free(b->routes); free(b->names); free(b->shard); free(b->route_generations);
    free(b->route_words); free(b->conn_words); free(b->endpoint_words);
    pthread_cond_destroy(&b->started_cv); pthread_mutex_destroy(&b->mu); free(b);
}
/* Acknowledged only once every shard has seen it (design §7.2): the I/O
 * statistics report the smallest serial the shards have acknowledged. */
ServerResult server_peer_bridge_probe(ServerPeerBridge *b, uint64_t *serial) {
    if (!serial) return SERVER_INVALID;
    pthread_mutex_lock(&b->mu);
    uint64_t probe = LOAD(&b->probe);
    ServerResult rc = LOAD(&b->stopping) || LOAD(&b->failed) ? SERVER_CLOSED : probe == UINT64_MAX ? SERVER_FULL : SERVER_OK;
    if (rc == SERVER_OK) { *serial = probe+1; STORE(&b->probe, probe+1); wake_shards(b); }
    pthread_mutex_unlock(&b->mu); return rc;
}
void server_peer_bridge_shard_stats(ServerPeerBridge *b, uint32_t shard, ServerPeerShardStats *out) {
    memset(out, 0, sizeof *out);
    if (shard >= b->shards) return;
    IoShard *x = &b->shard[shard];
    pthread_mutex_lock(&x->stats_mu);
    out->connections = x->network_stats.active; out->rx_frames = x->network_stats.rx_frames; out->tx_frames = x->network_stats.tx_frames;
    out->rx_bytes = x->stats.rx_bytes; out->tx_bytes = x->stats.tx_bytes; out->probe_ack = x->stats.probe_ack;
    pthread_mutex_unlock(&x->stats_mu);
#ifdef __linux__ /* the thread's CPU clock; elsewhere busy_ns stays 0 */
    pthread_t thread;
    if (server_peer_bridge_shard_thread(b, shard, &thread)) {
        clockid_t clock; struct timespec t;
        if (!pthread_getcpuclockid(thread, &clock) && !clock_gettime(clock, &t))
            out->busy_ns = (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;
    }
#endif
}
void server_peer_bridge_stats(ServerPeerBridge *b, ServerReactorStats *out) {
    ServerPeerNetworkStats sum = {0}; uint64_t probe = UINT64_MAX;
    for (uint32_t s = 0; s < b->shards; ++s) {
        IoShard *x = &b->shard[s]; ServerPeerNetworkStats one = {0};
        pthread_mutex_lock(&x->stats_mu); one.io = x->stats; pthread_mutex_unlock(&x->stats_mu);
        if (one.io.probe_ack < probe) probe = one.io.probe_ack;
        one.io.probe_ack = 0; server_peer_network_stats_add(&sum, &one);
    }
    *out = sum.io; out->probe_ack = probe == UINT64_MAX ? 0 : probe;
}
void server_peer_bridge_network_stats(ServerPeerBridge *b, ServerPeerNetworkStats *out) {
    memset(out, 0, sizeof *out); uint64_t probe = UINT64_MAX;
    for (uint32_t s = 0; s < b->shards; ++s) {
        IoShard *x = &b->shard[s];
        pthread_mutex_lock(&x->stats_mu); ServerPeerNetworkStats one = x->network_stats; uint64_t ack = x->stats.probe_ack;
        pthread_mutex_unlock(&x->stats_mu);
        if (ack < probe) probe = ack;
        one.io.probe_ack = 0; server_peer_network_stats_add(out, &one);
    }
    out->io.probe_ack = probe == UINT64_MAX ? 0 : probe;
}
void server_peer_bridge_drain_stats(ServerPeerBridge *b, ServerPeerDrainStats *out) {
    pthread_mutex_lock(&b->mu); *out = b->drain_stats; pthread_mutex_unlock(&b->mu);
}
void server_peer_bridge_local_stats(ServerPeerBridge *b, ServerLocalStats *out) {
    pthread_mutex_lock(&b->mu); *out = b->local_stats; pthread_mutex_unlock(&b->mu);
    for (uint32_t i = 0; i < b->count; ++i) {
        Endpoint *e = &b->endpoints[i];
        out->sent_frames += __atomic_load_n(&e->hot.sent_frames, __ATOMIC_RELAXED);
        out->sent_bytes += __atomic_load_n(&e->hot.sent_bytes, __ATOMIC_RELAXED);
        out->rejected_frames += __atomic_load_n(&e->hot.rejected_frames, __ATOMIC_RELAXED);
    }
}
void server_peer_bridge_queue_stats(ServerPeerBridge *b, ServerPeerQueueStats *out) {
    memset(out, 0, sizeof *out);
    for (uint32_t s = 0; s < b->shards; ++s) {
        IoShard *x = &b->shard[s];
        pthread_mutex_lock(&x->stats_mu); ServerPeerQueueStats c = x->credit_snapshot; pthread_mutex_unlock(&x->stats_mu);
        out->credit_requests += c.credit_requests; out->credit_grants += c.credit_grants; out->credit_received += c.credit_received;
        out->credit_waiting += c.credit_waiting; out->credit_buffers += c.credit_buffers;
    }
    for (uint32_t i = 0; i < b->count+b->shards; ++i) {
        ServerInboxStats stats; server_inbox_stats(i < b->count ? b->endpoints[i].rx : b->shard[i-b->count].commands, &stats);
        out->held_frames += stats.used_items; out->held_bytes += stats.used_bytes;
        out->channels += stats.used_channels; out->channel_rejected += stats.rejected_channel;
        out->rejected_full += stats.rejected_full; out->budget_rejected += stats.rejected_budget;
    }
    pthread_mutex_lock(&b->mu); out->fenced_full = b->fenced_full; out->fenced_nomem = b->fenced_nomem;
    pthread_mutex_unlock(&b->mu);
    for (uint32_t i = 0; i < b->count; ++i) out->late_replies += __atomic_load_n(&b->endpoints[i].hot.late_replies, __ATOMIC_RELAXED);
}
bool server_peer_bridge_failed(ServerPeerBridge *b) {
    /* Polled by every worker each pass: an atomic read, not the bridge lock. */
    return __atomic_load_n(&b->failed, __ATOMIC_ACQUIRE);
}
void server_peer_bridge_identity(ServerPeerBridge *b, uint32_t index, uint64_t boot, gogo_wide_identity *out) {
    *out = (gogo_wide_identity)GOGO_WIDE_IDENTITY_INIT;
    memcpy(out->peer_id, server_peer_host_id(b->host)->bytes, 16); memcpy(out->peer_boot, server_peer_host_boot(b->host)->bytes, 16);
    out->domain_id = b->endpoints[index].id; out->domain_boot = boot;
}
static bool domain_info(ServerPeerBridge *b, uint32_t slot, ServerPeerDomainInfo *out) {
    if (b->stopping || b->draining) return false;
    ServerPeerDomainInfo value = {.identity=GOGO_WIDE_IDENTITY_INIT};
    if (slot < b->count) {
        Endpoint *e = &b->endpoints[slot]; if (!e->online) return false;
        server_peer_bridge_identity(b, slot, e->boot, &value.identity);
        memcpy(value.name, server_peer_host_config(b->host)->peer_name, sizeof value.name);
        value.local = value.status_known = true; value.business_ready = e->business_ready;
        value.draining = e->app_draining; value.directory = e->directory;
    } else {
        slot -= b->count; if (slot >= b->network_capacity) return false;
        SharedRoute *s = &b->routes[slot]; if (!current(b, &s->value.token)) return false;
        const PeerDomain *d = &s->value.remote;
        memcpy(value.identity.peer_id, d->peer.bytes, 16); memcpy(value.identity.peer_boot, d->boot.bytes, 16);
        value.identity.domain_id = d->domain; value.identity.domain_boot = d->generation;
        memcpy(value.name, s->value.name, sizeof value.name);
        value.status_known = s->value.status_known; value.business_ready = s->value.business_ready;
        value.directory = s->value.directory;
    }
    *out = value; return true;
}
bool server_peer_bridge_domain_next(ServerPeerBridge *b, uint32_t *cursor, ServerPeerDomainInfo *out) {
    pthread_mutex_lock(&b->mu); bool found = false;
    while (*cursor < b->count+b->network_capacity && !found) found = domain_info(b, (*cursor)++, out);
    pthread_mutex_unlock(&b->mu); return found;
}
/* The cursor walks shard 0's view, then each other shard's. */
bool server_peer_bridge_diag_next(ServerPeerBridge *b, uint32_t *cursor, ServerPeerDiag *out) {
    pthread_mutex_lock(&b->mu); bool found = false; uint32_t at = *cursor;
    for (uint32_t s = 0; s < b->shards && !found; ++s) {
        IoShard *x = &b->shard[s];
        if (at < x->diag_count) { *out = x->diag_view[at]; found = true; (*cursor)++; }
        else at -= x->diag_count;
    }
    pthread_mutex_unlock(&b->mu); return found;
}
bool server_peer_bridge_name_next(ServerPeerBridge *b, uint32_t *cursor, ServerPeerNameInfo *out) {
    pthread_mutex_lock(&b->mu); bool found = false;
    while (!b->stopping && !b->draining && *cursor <= b->peer_capacity && !found) {
        uint32_t slot = (*cursor)++; NamedPeer local, *n;
        if (!slot) { local.peer = *server_peer_host_id(b->host); local.boot = *server_peer_host_boot(b->host);
            memcpy(local.name, server_peer_host_config(b->host)->peer_name, sizeof local.name); local.known = true; n = &local; }
        else n = &b->names[slot-1];
        if (!n->known) continue;
        ServerPeerNameInfo info = {.local=slot == 0};
        server_peer_id_format(&n->peer, info.peer_id); server_peer_id_format(&n->boot, info.peer_boot);
        memcpy(info.name, n->name, sizeof info.name); *out = info; found = true;
    }
    pthread_mutex_unlock(&b->mu); return found;
}
static bool copy_name(const char *text, char name[32]) {
    if (!text) return false;
    size_t n = strnlen(text, 32); if (!n || n == 32) return false;
    memset(name, 0, 32); memcpy(name, text, n); return server_peer_name_valid(name);
}
int server_peer_bridge_resolve(ServerPeerBridge *b, const char *text, uint32_t domain,
                                bool need_ready, ServerPeerDomainInfo *out) {
    char name[32]; if (!out || !copy_name(text, name)) return GOGO_E_BADARG;
    Peer128 first_peer = {0}, first_boot = {0}; ServerPeerDomainInfo target = {0}; bool seen = false, found = false;
    int result = GOGO_E_NOCONNECTION; pthread_mutex_lock(&b->mu);
    if (b->stopping || b->draining) goto end;
    if (!strcmp(name, server_peer_host_config(b->host)->peer_name)) {
        first_peer = *server_peer_host_id(b->host); first_boot = *server_peer_host_boot(b->host); seen = true;
    }
    for (uint32_t i = 0; i < b->peer_capacity; ++i) {
        NamedPeer *n = &b->names[i]; if (!n->known || strcmp(name, n->name)) continue;
        if (seen && (!peer128_equal(&first_peer, &n->peer) || !peer128_equal(&first_boot, &n->boot))) {
            result = GOGO_E_EXISTS; goto end;
        }
        first_peer = n->peer; first_boot = n->boot; seen = true;
    }
    for (uint32_t i = 0; i < b->count+b->network_capacity; ++i) {
        ServerPeerDomainInfo d;
        if (!domain_info(b, i, &d) || !d.status_known || strcmp(name, d.name)) continue;
        if (d.identity.domain_id == domain) { target = d; found = true; }
    }
    if (found) { result = need_ready && !target.business_ready ? GOGO_E_BUSY : GOGO_E_OK;
        if (result == GOGO_E_OK) *out = target; }
end:
    pthread_mutex_unlock(&b->mu); return result;
}
int server_peer_bridge_attach(ServerPeerBridge *b, uint32_t index, Vm *vm, uint64_t boot) {
    Endpoint *e = &b->endpoints[index]; assert(!e->vm); e->vm = vm;
    memset(e->routes, 0, b->capacity*sizeof *e->routes);
    while (e->installed.count) list_remove(&e->installed, e->installed.at[e->installed.count-1]);
    PeerDispatchConfig c = {.max_routes = b->network_capacity+b->count-1,
        .max_calls = (uint32_t)b->budget.max_calls, .max_watches = (uint32_t)b->budget.max_watches,
        .transport = {e, ready, reserve, publish, cancel, fail}, .passive = b->passive};
    if (peer_dispatch_install(vm, &c, &e->dispatch) != PEER_OK || !port_add_source(vm, &bridge_source, e)) return GOGO_ENOMEM;
    pthread_mutex_lock(&b->mu); e->boot = boot; e->attached = true; e->business_ready = false;
    e->app_draining = false; e->app_deadline = 0; memset(e->participants, 0, sizeof e->participants);
    pthread_mutex_unlock(&b->mu); e->drain_waiters = e->drain_scan = 0; e->drain_notify = false;
    e->retire_left = true; /* the new instance runs its first cleaned[] pass */
    return GOGO_OK;
}
void server_peer_bridge_online(ServerPeerBridge *b, uint32_t index) {
    pthread_mutex_lock(&b->mu); b->endpoints[index].online = true;
    STORE(&b->endpoint_words[index], b->endpoints[index].boot); /* before UP */
    __atomic_store_n(&b->endpoints[index].dirty, true, __ATOMIC_RELEASE);
    event_local_locked(&b->endpoints[index], EVENT_UP);
    pthread_mutex_unlock(&b->mu); wake_shards(b);
}
int server_peer_bridge_fd(ServerPeerBridge *b, uint32_t index) { return server_inbox_fd(b->endpoints[index].rx); }
static PeerRouteSpec route_spec(const ServerPeerRoute *r) {
    return (PeerRouteSpec){.remote = r->remote, .session = r->token.session, .connection = r->connection.token.generation,
        .capabilities = r->connection.negotiated.capabilities, .max_frame = r->connection.negotiated.max_frame,
        .ref_bits = r->connection.negotiated.ref_bits, .transport_slot = r->token.slot,
        .transport_generation = r->token.generation};
}
static void sync_routes(Endpoint *e) {
    ServerPeerBridge *b = e->bridge;
    /* Set under mu by route changes; checked every drain without the lock. */
    if (!__atomic_load_n(&e->dirty, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&b->mu); bool dirty = __atomic_exchange_n(&e->dirty, false, __ATOMIC_ACQ_REL);
    if (!dirty) { pthread_mutex_unlock(&b->mu); return; }
    /* Remove every terminal instance before installing replacements, even
     * when the replacement occupies an earlier mux slot. Installed routes
     * are checked under one lock. */
    uint32_t n = 0, *scratch = e->sync_scratch;
    for (uint32_t k = 0; k < e->installed.count; k++) {
        uint32_t i = e->installed.at[k]; SharedRoute *s = &b->routes[i];
        if (!(e->online && owned(e, s) && current(b, &s->value.token) && e->routes[i].generation == s->value.token.generation))
            scratch[n++] = i;
    }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t k = 0; k < n; k++) {
        OwnerRoute *r = &e->routes[scratch[k]];
        (void)BRIDGE_ROUTE_DOWN(e, r->token); r->active = r->bound = false; list_remove(&e->installed, scratch[k]);
    }
    /* Candidates: bridge routes that are active, owned and not installed
     * here (one lock); each is checked again when its value is copied. */
    n = 0; pthread_mutex_lock(&b->mu);
    for (uint32_t k = 0; e->online && k < b->active.count; k++) {
        uint32_t i = b->active.at[k];
        if (!e->routes[i].active && owned(e, &b->routes[i]) && current(b, &b->routes[i].value.token)) scratch[n++] = i;
    }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = scratch[k]; OwnerRoute *r = &e->routes[i];
        pthread_mutex_lock(&b->mu); SharedRoute *s = &b->routes[i];
        bool live = e->online && owned(e, s) && current(b, &s->value.token); ServerPeerRoute value = s->value;
        uint32_t conn = s->conn, shard = s->shard; uint64_t source_boot = s->source_boot;
        pthread_mutex_unlock(&b->mu);
        if (live) {
            /* A down/up may race the removal pass above. Defer a stable
             * domain replacement until its old owner route is gone. */
            bool previous = false;
            for (uint32_t j = 0; j < e->installed.count; j++) {
                OwnerRoute *o = &e->routes[e->installed.at[j]];
                if (o->spec.remote.domain == value.remote.domain && peer128_equal(&o->spec.remote.peer, &value.remote.peer)) previous = true;
            }
            if (previous) {
                __atomic_store_n(&e->dirty, true, __ATOMIC_RELEASE);
                server_inbox_wake(e->rx); continue;
            }
            /* Bound before route_up: the dispatcher calls ready() on it. */
            PeerRouteSpec spec = route_spec(&value);
            r->spec = spec; r->generation = value.token.generation; r->conn = conn; r->shard = shard;
            r->source_boot = source_boot; r->bound = true;
            PeerResult rc = BRIDGE_ROUTE_UP(e, &spec, &r->token);
            if (rc == PEER_OK) { r->active = true; list_add(&e->installed, i); }
            else { r->bound = false; if (rc != PEER_AUTH && rc != PEER_CLOSED) fail(e, &spec, rc); }
        }
    }
}
/* The cleaned[] pass: every retiring slot this endpoint holds no record of
 * and has not installed is marked cleaned for its generation. It needs mu,
 * so it runs only when a route started retiring since the last pass (the
 * epoch) or a retiring slot still waited for this endpoint then. */
static void cleaned_pass(Endpoint *e) {
    ServerPeerBridge *b = e->bridge; uint32_t wake = 0; /* shards to wake, by bit */
    if (!e->retire_left && LOAD(&b->retire_epoch) == e->retire_seen) return;
    pthread_mutex_lock(&b->mu); e->retire_seen = LOAD(&b->retire_epoch); e->retire_left = false;
    for (uint32_t k = 0; k < b->retiring.count; k++) {
        uint32_t i = b->retiring.at[k]; SharedRoute *s = &b->routes[i];
        if (e->cleaned[i] == s->value.token.generation) continue;
        if (!LOAD(&e->pending[i]) && !e->routes[i].active) {
            /* The shard that controls the route retires it (design §7.3). */
            e->cleaned[i] = s->value.token.generation; wake |= 1u << s->shard;
        } else e->retire_left = true;
    }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t x = 0; wake; ++x, wake >>= 1) if (wake & 1u) wake_shard(&b->shard[x]);
}
/* Records consumed: the RX charge, and a local sender's charge, whose last
 * release tells the I/O owner that a retiring pair may be cleaned. */
static bool record_done(Endpoint *e, const Record *record) {
    ServerPeerBridge *b = e->bridge;
    size_t left = SUB(&e->pending[record->token.slot], 1); assert(left != SIZE_MAX); (void)left;
    if (record->reserved_slot == UINT32_MAX) return false;
    SharedRoute *sender = &b->routes[record->reserved_slot]; assert(sender->local);
    left = SUB(&sender->pending, 1); assert(left != SIZE_MAX);
    return !left && (LOAD(&b->route_words[record->reserved_slot]) & WORD_RETIRING);
}
void server_peer_bridge_drain(ServerPeerBridge *b, uint32_t index) {
    Endpoint *e = &b->endpoints[index]; if (!e->dispatch) return;
    server_inbox_ack(e->rx); sync_routes(e);
    ServerMessage *m = server_inbox_take(e->rx, DRAIN_ITEMS, b->budget.domain_rx_bytes);
    bool released = m != NULL, retired_charge = false;
    uint64_t late = BRIDGE_LATE(e);
    while (m) {
        ServerMessage *next = server_message_next(m); Record record; memcpy(&record, server_message_data(m), sizeof record);
        uint32_t slot = record.token.slot; OwnerRoute *r = &e->routes[slot];
        if (!r->active || r->generation != record.token.generation) {
            /* UP can arrive between the initial sync and taking this batch.
             * A record whose route word is current but whose route is not
             * installed here forces a sync even if dirty is not visible yet
             * (design §6.2): it is never dropped for that reason. */
            if (LOAD(&b->route_words[slot]) == route_word(record.token.generation, WORD_ACTIVE))
                __atomic_store_n(&e->dirty, true, __ATOMIC_RELEASE);
            sync_routes(e);
        }
        /* Checked per record without the lock: a few seq_cst loads, so a
         * route that goes down mid-batch stops at once (design item 1.6). */
        bool valid = r->active && r->generation == record.token.generation &&
            peer128_equal(&r->spec.session, &record.token.session) && e->online && e->boot == record.target_boot &&
            route_live(b, slot, r);
        if (valid) {
            PeerFrame f = {.type = record.type, .source = record.source, .target = record.target,
                .source_boot = record.source_boot, .target_boot = record.target_boot, .payload_bytes = record.bytes,
                .payload = (const uint8_t *)server_message_data(m)+sizeof record};
            PeerResult rc = BRIDGE_RECEIVE(e, r->token, &f);
            if (rc != PEER_OK && rc != PEER_STALE && rc != PEER_QUOTA && rc != PEER_NOMEM) fail(e, &r->spec, rc);
        }
        server_message_release(m);
        if (record_done(e, &record)) retired_charge = true;
        m = next;
    }
    /* The I/O owner retires a local pair once its sender charge is gone:
     * tell it now rather than at its next timed pass. */
    if (retired_charge) wake_shard(&b->shard[0]); /* shard 0 controls the local pairs */
    late = BRIDGE_LATE(e) - late;
    if (late) BUMP(&e->hot.late_replies, late);
    sync_routes(e); cleaned_pass(e);
    /* Retry credit grants only if one waited for RX storage (read after the
     * releases above, design §6.2); local traffic and unblocked grants need
     * no I/O pass for every drained batch. Every shard whose flag is set is
     * woken (word model 7). */
    for (uint32_t s = 0; released && s < b->shards; ++s) {
        IoShard *x = &b->shard[s];
        if (LOAD(&x->credit_blocked) && __atomic_exchange_n(&x->credit_blocked, false, __ATOMIC_SEQ_CST)) wake_shard(x);
    }
    watches_drain(e); drains_notify(e);
}
void server_peer_bridge_detach(ServerPeerBridge *b, uint32_t index) {
    Endpoint *e = &b->endpoints[index]; pthread_mutex_lock(&b->mu);
    bool was = e->online;
    e->online = false; STORE(&b->endpoint_words[index], 0); /* before DOWN */
    if (was) event_local_locked(e, EVENT_DOWN);
    e->directory = 0; STORE(&e->watchers, 0);
    pthread_mutex_unlock(&b->mu);
    if (e->dispatch) peer_dispatch_stop(e->dispatch);
    ServerMessage *m;
    while ((m = server_inbox_take(e->rx, DRAIN_ITEMS, b->budget.domain_rx_bytes))) while (m) {
        ServerMessage *next = server_message_next(m); Record r; memcpy(&r, server_message_data(m), sizeof r);
        server_message_release(m); (void)record_done(e, &r); m = next;
    }
    if (e->services) va_free(e->vm, e->services, SERVICE_CAPACITY*sizeof *e->services);
    e->services = NULL; e->directory_port = NULL;
    e->dispatch = NULL; e->vm = NULL;
    pthread_mutex_lock(&b->mu); e->attached = false; pthread_mutex_unlock(&b->mu);
    wake_shards(b);
}
/* A small owner-only discovery port: string "<32 hex PeerID>/<domain>"
 * returns the authenticated domain door PID, or NoPID when unavailable.
 * The gogo/peer helper isolates this exchange in its own temporary Actor. */
static Endpoint *endpoint(Vm *vm) {
    for (uint32_t i = 0; i < GOGO_MAX_SOURCES && vm->sources[i].s; i++)
        if (vm->sources[i].s == &bridge_source) return vm->sources[i].ctx;
    return NULL;
}
static int door_open(Vm *vm, const Actor *owner, Port *p, uint16_t index, term cfg) {
    (void)p; (void)index;
    const uint32_t *o = obj_of(vm, owner, cfg);
    return endpoint(vm) && o && hdr_words(o[0]) == 4 && o[2] == term_from_int(0) && o[3] == T_EMPTYBYTES ? 0 : GOGO_E_BADARG;
}
static void port_answer(Vm *vm, Port *port, Msg *m) {
    Actor *owner = port_owner(vm, port);
    if (!m) { if (owner) actor_mark_exit(vm, owner, R_OUT_OF_MEMORY, T_EMPTYSTR); return; }
    if (!owner || !msg_try_enqueue(vm, owner, m)) {
        msg_free(vm, m); if (owner) actor_mark_exit(vm, owner, R_OUT_OF_MEMORY, T_EMPTYSTR);
    }
}
static void port_code(Vm *vm, Port *p, int code) {
    Msg *m = msg_new(vm, 0); if (m) m->root = term_from_int(code); port_answer(vm, p, m);
}
static void port_text(Vm *vm, Port *p, const char *text) {
    uint32_t n = (uint32_t)strlen(text), words = n ? 2+(n+3)/4 : 0;
    Msg *m = msg_new(vm, words);
    if (m) { m->root = n ? term_from_ref(0) : T_EMPTYSTR;
        if (n) { memset(m->data, 0, words*4); m->data[0] = hdr_make(words, K_STRING);
            m->data[1] = n; memcpy(m->data+2, text, n); } }
    port_answer(vm, p, m);
}
static void port_pid(Vm *vm, Port *p, const PeerActor *address) {
    Msg *m = msg_new(vm, WIDE_ID_WORDS);
    if (m) { m->root = term_from_ref(0); m->data[0] = hdr_make(WIDE_ID_WORDS, K_PID);
        (void)peer_actor_write(address, (uint8_t *)(m->data+1), PEER_IDENTITY_BYTES); }
    port_answer(vm, p, m);
}
/* Service names never enter the private actor.Register table. Only the VM
 * owning this port can mutate them; remote directory requests are read-only.
 * Full incarnations prevent a dead name from following a recycled PID slot. */
static PeerActor service_address(Endpoint *e, uint64_t actor) {
    return (PeerActor){.domain = {*server_peer_host_id(e->bridge->host),
        *server_peer_host_boot(e->bridge->host), e->id, e->boot}, .actor = actor};
}
static Actor *service_actor(Endpoint *e, uint64_t actor) {
    PeerActor a = service_address(e, actor); uint8_t id[WIDE_ID_BYTES];
    (void)peer_actor_write(&a, id, sizeof id); return wide_actor_lookup(e->vm, id);
}
static void port_no_pid(Vm *vm, Port *p) {
    Msg *m = msg_new(vm, 0); if (m) m->root = T_ZEROPID; port_answer(vm, p, m);
}
static bool service_command(Endpoint *e, Vm *vm, Port *p, const Actor *from, term request) {
    const uint32_t *o = obj_of(vm, from, request); Actor *target = NULL; bool registration = false;
    if (o && hdr_kind(o[0]) == K_STRUCT && hdr_words(o[0]) == 5 && o[1] == TYPE_REQUEST) {
        registration = true; target = wide_actor_value(vm, from, o[2]); o = obj_of(vm, from, o[4]);
    }
    if (!o || hdr_kind(o[0]) != K_STRING) return false;
    const uint8_t *data = (const uint8_t *)(o+2); size_t n = o[1], prefix = 0; int operation = 0;
    if (registration && n >= 9 && !memcmp(data, "register/", 9)) { prefix = 9; operation = 1; }
    else if (!registration && n >= 11 && !memcmp(data, "unregister/", 11)) { prefix = 11; operation = 2; }
    else if (!registration && n >= 8 && !memcmp(data, "service/", 8)) { prefix = 8; operation = 3; }
    else return false;
    if (n <= prefix || n-prefix > SERVICE_NAME_BYTES || (registration && !target)) {
        port_code(vm, p, GOGO_E_BADARG); return true;
    }
    pthread_mutex_lock(&e->bridge->mu);
    bool active = e->online && !e->bridge->stopping && !e->bridge->draining;
    pthread_mutex_unlock(&e->bridge->mu);
    if (!active) { port_code(vm, p, GOGO_E_CLOSED); return true; }
    if (registration && !e->services) {
        e->services = va_alloc(vm, SERVICE_CAPACITY*sizeof *e->services);
        if (!e->services) { port_code(vm, p, GOGO_E_NOMEMORY); return true; }
        memset(e->services, 0, SERVICE_CAPACITY*sizeof *e->services);
    }
    ServiceEntry *found = NULL, *free_slot = NULL;
    for (uint32_t i = 0; e->services && i < SERVICE_CAPACITY; ++i) {
        ServiceEntry *entry = &e->services[i];
        if (entry->length && !service_actor(e, entry->actor)) entry->length = 0;
        if (!entry->length) { if (!free_slot) free_slot = entry; }
        else if (entry->length == n-prefix && !memcmp(entry->name, data+prefix, n-prefix)) found = entry;
    }
    if (operation == 1) {
        if (found) port_code(vm, p, GOGO_E_EXISTS);
        else if (!free_slot) port_code(vm, p, GOGO_E_TOOMANY);
        else {
            uint8_t id[WIDE_ID_BYTES]; PeerActor address;
            if (!wide_actor_address(vm, target, id) || peer_actor_read(id, sizeof id, &address) != PEER_OK) {
                port_code(vm, p, GOGO_E_BADARG); return true;
            }
            free_slot->actor = address.actor; free_slot->length = (uint16_t)(n-prefix);
            memcpy(free_slot->name, data+prefix, n-prefix); port_code(vm, p, GOGO_E_OK);
        }
    } else if (operation == 2) {
        if (found) found->length = 0;
        port_code(vm, p, found ? GOGO_E_OK : GOGO_E_NOTFOUND);
    } else if (found) {
        PeerActor address = service_address(e, found->actor); port_pid(vm, p, &address);
    } else port_no_pid(vm, p);
    return true;
}
static void directory_close(Vm *vm, Port *p) {
    Endpoint *e = endpoint(vm);
    if (!e || e->vm != vm) return;
    pthread_mutex_lock(&e->bridge->mu);
    if (p->state[0] == PORT_WATCH) { assert(LOAD(&e->watchers)); SUB(&e->watchers, 1); memset(p->state, 0, sizeof p->state); }
    bool participant = p->state[0] == PORT_DRAIN;
    /* A closed participant (its observer exited) counts as acknowledged. */
    if (participant) {
        if (p->state[2] != DRAIN_ACKED) { assert(e->participants[p->state[1]]); e->participants[p->state[1]]--; }
        if (p->state[3]) { assert(e->drain_waiters); e->drain_waiters--; }
        memset(p->state, 0, sizeof p->state);
    }
    bool directory = e->directory_port == p;
    if (directory) {
        e->directory_port = NULL; e->directory = 0;
        if (e->online) event_local_locked(e, EVENT_CHANGED);
    }
    pthread_mutex_unlock(&e->bridge->mu);
    if (directory) wake_shards(e->bridge);
    if (participant) server_inbox_wake(e->rx); /* a later stage may now be notified */
}
static void directory_bind(Endpoint *e, Vm *vm, Port *p) {
    Actor *owner = port_owner(vm, p); uint8_t id[WIDE_ID_BYTES]; PeerActor address;
    if (!owner || !wide_actor_address(vm, owner, id) || peer_actor_read(id, sizeof id, &address) != PEER_OK || !address.actor) {
        port_code(vm, p, GOGO_E_BADARG); return;
    }
    pthread_mutex_lock(&e->bridge->mu);
    bool active = e->online && !e->bridge->stopping && !e->bridge->draining;
    uint64_t old = e->directory; pthread_mutex_unlock(&e->bridge->mu);
    if (!active) { port_code(vm, p, GOGO_E_CLOSED); return; }
    if (old && service_actor(e, old)) { port_code(vm, p, GOGO_E_EXISTS); return; }
    if (peer_dispatch_publish_actor(e->dispatch, owner) != PEER_OK) { port_code(vm, p, GOGO_E_CLOSED); return; }
    e->directory_port = p;
    pthread_mutex_lock(&e->bridge->mu); e->directory = address.actor;
    event_local_locked(e, EVENT_CHANGED);
    pthread_mutex_unlock(&e->bridge->mu); wake_shards(e->bridge);
    port_code(vm, p, GOGO_E_OK);
}
static bool number32(const char *text, uint32_t *out) {
    uint64_t value = 0; if (!*text) return false;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        value = value*10+(unsigned)(*p-'0'); if (value > UINT32_MAX) return false;
    }
    *out = (uint32_t)value; return true;
}
static bool info_find(ServerPeerBridge *b, const Peer128 *peer, uint32_t domain, ServerPeerDomainInfo *out) {
    bool found = false; pthread_mutex_lock(&b->mu);
    for (uint32_t i = 0; i < b->count+b->network_capacity && !found; ++i) {
        ServerPeerDomainInfo d;
        if (domain_info(b, i, &d) && d.identity.domain_id == domain && !memcmp(peer->bytes, d.identity.peer_id, 16)) {
            *out = d; found = true;
        }
    }
    pthread_mutex_unlock(&b->mu); return found;
}
static bool info_door(Endpoint *e, const ServerPeerDomainInfo *d, PeerActor *address) {
    *address = (PeerActor){.domain={.domain=d->identity.domain_id, .generation=d->identity.domain_boot}};
    memcpy(address->domain.peer.bytes, d->identity.peer_id, 16); memcpy(address->domain.boot.bytes, d->identity.peer_boot, 16);
    if (d->local && d->identity.domain_id == e->id) return true;
    for (uint32_t k = 0; k < e->installed.count; ++k) {
        OwnerRoute *r = &e->routes[e->installed.at[k]];
        if (peer_domain_equal(&r->spec.remote, &address->domain) && ready(e, &r->spec)) return true;
    }
    return false;
}
static void info_text(const ServerPeerDomainInfo *d, char text[192]) {
    Peer128 id, boot; char peer[33], process[33];
    memcpy(id.bytes, d->identity.peer_id, 16); memcpy(boot.bytes, d->identity.peer_boot, 16);
    server_peer_id_format(&id, peer); server_peer_id_format(&boot, process);
    snprintf(text, 192, "%s/%s/%u/%016llx/%s/%u/%u/%u/%u", peer, process, d->identity.domain_id,
        (unsigned long long)d->identity.domain_boot, d->name, d->business_ready, d->local, d->status_known, d->draining);
}
/* One outstanding read per watch port. The cursor is native port state,
 * never a saved compact Actor PID; close/handoff cancels it synchronously. */
static bool watch_poll(Endpoint *e, Port *p) {
    if (p->state[0] != PORT_WATCH || !p->state[3]) return false;
    ServerPeerBridge *b = e->bridge; BridgeEvent event; int code = GOGO_E_OK;
    uint64_t cursor = (uint64_t)p->state[1] | (uint64_t)p->state[2] << 32;
    pthread_mutex_lock(&b->mu);
    if (!e->online || b->stopping || b->draining) code = GOGO_E_CLOSED;
    else if (b->event_exhausted || cursor > b->event_sequence || b->event_sequence-cursor > EVENT_CAPACITY) {
        code = GOGO_E_OVERFLOW; b->event_lost_reads++;
    } else if (cursor == b->event_sequence) { pthread_mutex_unlock(&b->mu); return false; }
    else { event = b->events[(cursor+1) % EVENT_CAPACITY]; assert(event.sequence == cursor+1); }
    pthread_mutex_unlock(&b->mu); p->state[3] = 0;
    if (code) { port_code(e->vm, p, code); return true; }
    p->state[1] = (uint32_t)event.sequence; p->state[2] = (uint32_t)(event.sequence >> 32);
    char domain[192], session[33] = "", text[320]; info_text(&event.domain, domain);
    if (!event.domain.local) server_peer_id_format(&event.session, session);
    snprintf(text, sizeof text, "%016llx/%u/%u/%s/%016llx/%s/%016llx/%016llx",
        (unsigned long long)event.sequence, event.kind, event.code, domain,
        (unsigned long long)event.domain.directory, session,
        (unsigned long long)event.connection, (unsigned long long)event.route);
    port_text(e->vm, p, text); return true;
}
static bool watch_command(Endpoint *e, Vm *vm, Port *p, const char *text) {
    if (!strcmp(text, "watch-start")) {
        ServerPeerBridge *b = e->bridge; uint64_t cursor;
        pthread_mutex_lock(&b->mu);
        int code = !e->online || b->stopping || b->draining ? GOGO_E_CLOSED :
            b->event_exhausted ? GOGO_E_OVERFLOW : p->state[0] ? GOGO_E_BUSY : GOGO_E_OK;
        cursor = b->event_sequence;
        if (!code) { p->state[0] = PORT_WATCH; p->state[1] = (uint32_t)cursor;
            p->state[2] = (uint32_t)(cursor >> 32); p->state[3] = 0; ADD(&e->watchers, 1); }
        pthread_mutex_unlock(&b->mu);
        if (code) port_code(vm, p, code);
        else { char head[17]; snprintf(head, sizeof head, "%016llx", (unsigned long long)cursor); port_text(vm, p, head); }
        return true;
    }
    if (!strcmp(text, "watch-next")) {
        if (p->state[0] != PORT_WATCH) port_code(vm, p, GOGO_E_CLOSED);
        else if (p->state[3]) port_code(vm, p, GOGO_E_BUSY);
        else { p->state[3] = 1; (void)watch_poll(e, p); }
        return true;
    }
    return false;
}
static bool watch_live(const Vm *vm, const Port *p) { (void)vm; return p->state[0] != 0; }
static void watches_drain(Endpoint *e) {
    /* The owner is the only writer of its count: no lock to read it. */
    if (!LOAD(&e->watchers)) return;
    uint32_t budget = DRAIN_ITEMS, count = e->vm->port_n;
    if (!count) return;
    for (uint32_t i = 0; i < count && budget; ++i) {
        if (e->watch_scan >= count) e->watch_scan = 0;
        Port *p = port_at(e->vm, e->watch_scan++);
        if (p->drv == &server_peer_driver && watch_poll(e, p)) budget--;
    }
    if (!budget) server_inbox_wake(e->rx);
}
/* Application drain. mu held. A participant is notified once every lower
 * stage has acknowledged or closed; joining is refused once draining. */
static bool drain_eligible_locked(const Endpoint *e, uint32_t stage) {
    for (uint32_t s = 0; s < stage; ++s) if (e->participants[s]) return false;
    return true;
}
static uint32_t drain_pending_locked(const Endpoint *e) {
    uint32_t n = 0; for (uint32_t s = 0; s < SERVER_DRAIN_STAGES; ++s) n += e->participants[s];
    return n;
}
static uint32_t drain_begin_locked(Endpoint *e, uint64_t deadline) {
    if (!e->online) return 0;
    if (!e->app_draining) {
        /* Admission stop: Ready is withdrawn and cannot be set again on this
         * boot; the I/O owner announces it before any transport LEAVE. */
        e->app_draining = true; e->app_deadline = deadline; e->business_ready = false;
        event_local_locked(e, EVENT_CHANGED); wake_shards(e->bridge);
    } else if (deadline < e->app_deadline) e->app_deadline = deadline;
    server_inbox_wake(e->rx);
    return drain_pending_locked(e);
}
uint32_t server_peer_bridge_drain_begin(ServerPeerBridge *b, uint32_t index, uint64_t deadline_ms) {
    Endpoint *e = &b->endpoints[index];
    pthread_mutex_lock(&b->mu); uint32_t n = drain_begin_locked(e, deadline_ms);
    pthread_mutex_unlock(&b->mu); e->drain_notify = true; return n;
}
uint32_t server_peer_bridge_drain_all(ServerPeerBridge *b, uint64_t deadline_ms) {
    uint32_t n = 0; pthread_mutex_lock(&b->mu);
    for (uint32_t i = 0; i < b->count; ++i) n += drain_begin_locked(&b->endpoints[i], deadline_ms);
    pthread_mutex_unlock(&b->mu); return n;
}
uint32_t server_peer_bridge_drain_pending(ServerPeerBridge *b, uint32_t index) {
    pthread_mutex_lock(&b->mu); uint32_t n = drain_pending_locked(&b->endpoints[index]);
    pthread_mutex_unlock(&b->mu); return n;
}
bool server_peer_bridge_flushed(ServerPeerBridge *b, uint32_t index) {
    bool flushed = !LOAD(&b->endpoints[index].hot.tx_pending);
    for (uint32_t i = b->network_capacity; flushed && i < b->capacity; ++i)
        if (b->routes[i].owner == index && LOAD(&b->routes[i].pending)) flushed = false;
    return flushed;
}
static bool drain_poll(Endpoint *e, Port *p) {
    if (p->state[0] != PORT_DRAIN || !p->state[3]) return false;
    ServerPeerBridge *b = e->bridge; pthread_mutex_lock(&b->mu);
    bool due = e->app_draining && drain_eligible_locked(e, p->state[1]);
    uint64_t deadline = e->app_deadline; pthread_mutex_unlock(&b->mu);
    if (!due) return false;
    uint64_t now = now_ms(), left = deadline > now ? deadline-now : 0;
    p->state[3] = 0; assert(e->drain_waiters); e->drain_waiters--; p->state[2] = DRAIN_NOTIFIED;
    char text[48]; snprintf(text, sizeof text, "%llu/%u", (unsigned long long)left, p->state[1]);
    port_text(e->vm, p, text); return true;
}
static void drains_notify(Endpoint *e) {
    /* Owner-only flags: no port scan or bridge mutex until this boot drains. */
    if (!e->drain_notify || !e->drain_waiters) return;
    uint32_t budget = DRAIN_ITEMS, count = e->vm->port_n;
    for (uint32_t i = 0; i < count && budget && e->drain_waiters; ++i) {
        if (e->drain_scan >= count) e->drain_scan = 0;
        Port *p = port_at(e->vm, e->drain_scan++);
        if (p->drv == &server_peer_driver && drain_poll(e, p)) budget--;
    }
    if (!budget) server_inbox_wake(e->rx);
}
/* drain-join/<stage>, drain-wait (one outstanding read), drain-ack. */
static bool drain_command(Endpoint *e, Vm *vm, Port *p, const char *text) {
    ServerPeerBridge *b = e->bridge;
    if (!strncmp(text, "drain-join/", 11)) {
        uint32_t stage;
        if (!number32(text+11, &stage) || stage >= SERVER_DRAIN_STAGES) { port_code(vm, p, GOGO_E_BADARG); return true; }
        if (p->state[0]) { port_code(vm, p, GOGO_E_BUSY); return true; }
        pthread_mutex_lock(&b->mu);
        bool open = e->online && !b->stopping && !b->draining && !e->app_draining;
        if (open) { p->state[0] = PORT_DRAIN; p->state[1] = stage; p->state[2] = DRAIN_JOINED; p->state[3] = 0; e->participants[stage]++; }
        pthread_mutex_unlock(&b->mu); port_code(vm, p, open ? GOGO_E_OK : GOGO_E_CLOSED); return true;
    }
    if (!strcmp(text, "drain-wait")) {
        if (p->state[0] != PORT_DRAIN || p->state[2] != DRAIN_JOINED) port_code(vm, p, GOGO_E_CLOSED);
        else if (p->state[3]) port_code(vm, p, GOGO_E_BUSY);
        else { p->state[3] = 1; e->drain_waiters++; (void)drain_poll(e, p); }
        return true;
    }
    if (!strcmp(text, "drain-ack")) {
        int code = GOGO_E_OK;
        if (p->state[0] != PORT_DRAIN) code = GOGO_E_CLOSED;
        else if (p->state[2] == DRAIN_JOINED) code = GOGO_E_BUSY; /* not notified yet */
        else if (p->state[2] == DRAIN_NOTIFIED) {
            pthread_mutex_lock(&b->mu); assert(e->participants[p->state[1]]); e->participants[p->state[1]]--;
            pthread_mutex_unlock(&b->mu); p->state[2] = DRAIN_ACKED; server_inbox_wake(e->rx);
        }
        port_code(vm, p, code); return true;
    }
    return false;
}
void server_peer_bridge_event_stats(ServerPeerBridge *b, ServerPeerEventStats *out) {
    pthread_mutex_lock(&b->mu);
    *out = (ServerPeerEventStats){.sequence=b->event_sequence, .lost_reads=b->event_lost_reads,
        .capacity=EVENT_CAPACITY, .journal_bytes=sizeof b->events, .exhausted=b->event_exhausted};
    for (uint32_t i = 0; i < b->count; ++i) out->subscriptions += LOAD(&b->endpoints[i].watchers);
    pthread_mutex_unlock(&b->mu);
}
static bool status_command(Endpoint *e, Vm *vm, Port *p, char *text) {
    if (watch_command(e, vm, p, text) || drain_command(e, vm, p, text)) return true;
    if (!strcmp(text, "load")) {
        ServerPeerBridge *b = e->bridge; ServerPeerDomainInfo d;
        pthread_mutex_lock(&b->mu);
        bool active = !b->stopping && !b->draining && domain_info(b, e->index, &d);
        pthread_mutex_unlock(&b->mu);
        if (!active) { port_code(vm, p, GOGO_E_CLOSED); return true; }
        /* Only this VM's owner traverses its queue. No shared VM pointers,
         * sampler thread, extra VM fields, or periodic wire announcements. */
        uint32_t runnable = 0;
        for (const Actor *a = vm->runq_head; a; a = a->next) runnable++;
        char domain[192], answer[256]; info_text(&d, domain);
        snprintf(answer, sizeof answer, "%s|%u/%u/%016llx/%016llx", domain, vm->live, runnable,
            (unsigned long long)va_used_bytes(vm), (unsigned long long)vm->va.limit);
        port_text(vm, p, answer); return true;
    }
    if (!strcmp(text, "directory-bind")) { directory_bind(e, vm, p); return true; }
    if (!strcmp(text, "directory-local")) {
        pthread_mutex_lock(&e->bridge->mu); uint64_t actor = e->directory; pthread_mutex_unlock(&e->bridge->mu);
        if (actor && service_actor(e, actor)) { PeerActor address = service_address(e, actor); port_pid(vm, p, &address); }
        else port_no_pid(vm, p);
        return true;
    }
    if (!strcmp(text, "ready/0") || !strcmp(text, "ready/1")) {
        ServerPeerBridge *b = e->bridge; pthread_mutex_lock(&b->mu);
        /* Ready cannot be restored once the application drain began. */
        bool active = e->online && !b->stopping && !b->draining && !(e->app_draining && text[6] == '1');
        if (active && e->business_ready != (text[6] == '1')) {
            e->business_ready = text[6] == '1'; event_local_locked(e, EVENT_CHANGED); wake_shards(b);
        }
        pthread_mutex_unlock(&b->mu); port_code(vm, p, active ? GOGO_E_OK : GOGO_E_CLOSED); return true;
    }
    if (!strncmp(text, "peers/", 6)) {
        uint32_t cursor; ServerPeerNameInfo d;
        if (!number32(text+6, &cursor)) port_code(vm, p, GOGO_E_BADARG);
        else if (!server_peer_bridge_name_next(e->bridge, &cursor, &d)) port_text(vm, p, "");
        else { char result[128]; snprintf(result, sizeof result, "%u|%s/%s/%s/%u", cursor,
            d.peer_id, d.peer_boot, d.name, d.local); port_text(vm, p, result); }
        return true;
    }
    if (!strncmp(text, "diag/", 5)) {
        uint32_t cursor; ServerPeerDiag d;
        if (!number32(text+5, &cursor)) port_code(vm, p, GOGO_E_BADARG);
        else if (!server_peer_bridge_diag_next(e->bridge, &cursor, &d)) port_text(vm, p, "");
        else { char line[640], result[656]; server_peer_diag_format(&d, now_ms(), line, sizeof line);
            snprintf(result, sizeof result, "%u|%s", cursor, line); port_text(vm, p, result); }
        return true;
    }
    if (!strncmp(text, "next/", 5)) {
        uint32_t cursor; ServerPeerDomainInfo d;
        if (!number32(text+5, &cursor)) port_code(vm, p, GOGO_E_BADARG);
        else if (!server_peer_bridge_domain_next(e->bridge, &cursor, &d)) port_text(vm, p, "");
        else { char info[192], result[208]; info_text(&d, info); snprintf(result, sizeof result, "%u|%s", cursor, info); port_text(vm, p, result); }
        return true;
    }
    char *query; bool by_name = false, need_ready = false, status = false, directory = false;
    if (!strncmp(text, "resolve/", 8)) { query = text+8; by_name = true; }
    else if (!strncmp(text, "resolve-ready/", 14)) { query = text+14; by_name = need_ready = true; }
    else if (!strncmp(text, "ready-door/", 11)) { query = text+11; need_ready = true; }
    else if (!strncmp(text, "directory/", 10)) { query = text+10; directory = true; }
    else if (!strncmp(text, "directory-name/", 15)) { query = text+15; by_name = directory = true; }
    else if (!strncmp(text, "status/", 7)) { query = text+7; status = true; }
    else return false;
    char *slash = strchr(query, '/'); uint32_t domain; ServerPeerDomainInfo d;
    if (!slash || !number32(slash+1, &domain)) { port_code(vm, p, GOGO_E_BADARG); return true; }
    *slash = 0; int code = GOGO_E_OK;
    if (by_name) code = server_peer_bridge_resolve(e->bridge, query, domain, need_ready, &d);
    else { Peer128 id;
        if (!server_peer_id_parse(query, &id)) code = GOGO_E_BADARG;
        else if (!info_find(e->bridge, &id, domain, &d)) code = GOGO_E_NOCONNECTION;
        else if (need_ready && !d.business_ready) code = GOGO_E_BUSY;
    }
    if (code) port_code(vm, p, code);
    else if (status) { char info[192]; info_text(&d, info); port_text(vm, p, info); }
    else { PeerActor address;
        if (directory && !d.directory) port_code(vm, p, GOGO_E_NOTFOUND);
        else if (info_door(e, &d, &address)) { if (directory) address.actor = d.directory; port_pid(vm, p, &address); }
        else port_code(vm, p, GOGO_E_NOCONNECTION);
    }
    return true;
}
static void door_command(Vm *vm, const Actor *from, Port *port, term request) {
    Endpoint *e = endpoint(vm); if (!e || from->id != port->owner) return;
    if (service_command(e, vm, port, from, request)) return;
    const uint32_t *obj = obj_of(vm, from, request);
    if (!obj || hdr_kind(obj[0]) != K_STRING || obj[1] > 96) { port_code(vm, port, GOGO_E_BADARG); return; }
    char command[97]; memcpy(command, obj+2, obj[1]); command[obj[1]] = 0;
    if (memchr(command, 0, obj[1])) { port_code(vm, port, GOGO_E_BADARG); return; }
    if (status_command(e, vm, port, command)) return;
    if (obj[1] < 34 || obj[1] > 43) return;
    const char *data = (const char *)(obj+2); if (data[32] != '/') return;
    char text[33]; memcpy(text, data, 32); text[32] = 0; Peer128 id;
    if (!server_peer_id_parse(text, &id)) return;
    uint64_t domain = 0;
    for (uint32_t i = 33; i < obj[1]; i++) {
        if (data[i] < '0' || data[i] > '9') return;
        domain = domain*10+(uint32_t)(data[i]-'0'); if (domain > UINT32_MAX) return;
    }
    PeerActor address = {0}; bool found = false;
    if (domain == e->id && peer128_equal(&id, server_peer_host_id(e->bridge->host))) {
        pthread_mutex_lock(&e->bridge->mu); found = e->online && !e->bridge->stopping;
        address.domain = (PeerDomain){id, *server_peer_host_boot(e->bridge->host), e->id, e->boot};
        pthread_mutex_unlock(&e->bridge->mu);
    }
    for (uint32_t k = 0; k < e->installed.count; k++) {
        OwnerRoute *r = &e->routes[e->installed.at[k]];
        if (r->spec.remote.domain == domain && peer128_equal(&r->spec.remote.peer, &id) && ready(e, &r->spec)) {
            address.domain = r->spec.remote; found = true; break;
        }
    }
    Msg *m = msg_new(vm, found ? WIDE_ID_WORDS : 0);
    Actor *owner = port_owner(vm, port);
    if (!m) { if (owner) actor_mark_exit(vm, owner, R_OUT_OF_MEMORY, T_EMPTYSTR); return; }
    m->root = T_ZEROPID;
    if (found) {
        m->root = term_from_ref(0); m->data[0] = hdr_make(WIDE_ID_WORDS, K_PID);
        (void)peer_actor_write(&address, (uint8_t *)(m->data+1), PEER_IDENTITY_BYTES);
    }
    if (!owner || !msg_try_enqueue(vm, owner, m)) {
        msg_free(vm, m); if (owner) actor_mark_exit(vm, owner, R_OUT_OF_MEMORY, T_EMPTYSTR);
    }
}
const PortDriver server_peer_driver = {.name = PORT_NAME_PEER, .cfg_type = TYPE_HOST, .open_term = door_open, .command_term = door_command,
    .close = directory_close, .handoff = directory_close, .can_event = watch_live};
#endif
