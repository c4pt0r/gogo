/* White-box tests of the bridge's route admission (ready/reserve/publish/
 * fail), its word protocol (design docs/plans/2026-12-02-server-scaling-
 * design.md §6.2) and its drain, on a hand-built route table: no I/O
 * thread, no VM. The production file is compiled into this test unit so its
 * static helpers are reachable; the dispatcher and mux calls are replaced
 * by the stubs below through the file's test seams. */
#define _POSIX_C_SOURCE 200809L /* as the bridge file: before any system header */
#include "../dist/peer/dispatch.h"
#include "../peer_mux.h"
static PeerResult stub_route_up(void *e, const PeerRouteSpec *spec, PeerRouteToken *token);
static PeerResult stub_route_down(void *e, PeerRouteToken token);
static PeerResult stub_receive(void *e, PeerRouteToken token, const PeerFrame *f);
static uint64_t stub_late(void *e);
static PeerResult stub_cleaned(void *x, const ServerPeerRouteToken *t);
static PeerResult stub_try_send(void *x, const ServerPeerRouteToken *t, const PeerFrame *f);
static PeerResult stub_mux_fail(void *x, const ServerPeerRouteToken *t, PeerResult why);
static void event_hook(void *b, const void *event);
static void credit_hook(void *b);
static void live_hook(void *b, uint32_t slot);
#define BRIDGE_ROUTE_UP(e, spec, token) stub_route_up((e), (spec), (token))
#define BRIDGE_ROUTE_DOWN(e, token) stub_route_down((e), (token))
#define BRIDGE_RECEIVE(e, token, frame) stub_receive((e), (token), (frame))
#define BRIDGE_LATE(e) stub_late(e)
#define BRIDGE_MUX_CLEANED(x, token) stub_cleaned((x), (token))
#define BRIDGE_MUX_TRY_SEND(x, token, frame) stub_try_send((x), (token), (frame))
#define BRIDGE_MUX_FAIL(x, token, why) stub_mux_fail((x), (token), (why))
#define BRIDGE_EVENT_HOOK(b, event) event_hook((b), (event))
#define BRIDGE_CREDIT_HOOK(x) credit_hook(x)
#define BRIDGE_LIVE_HOOK(b, slot) live_hook((b), (slot))
#include "../peer_bridge_posix.c"
#include <poll.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x); abort(); } } while (0)

enum { NETWORK = 8, DOMAINS = 2, CONNS = 4, MAX_DOMAINS = 16 };
static Peer128 id128(uint8_t n) { Peer128 p; memset(p.bytes, n, sizeof p.bytes); return p; }
/* The host is opaque here; local_routes reads only its id, boot and config,
 * which stay zero in this blob. */
static uint64_t host_blob[1u << 17];
/* shards: I/O shards whose TX inboxes, lists and flow tables are built by
 * the bridge's own shard_init/endpoint_shards_init. */
static ServerPeerBridge *fake_k(uint32_t count, uint32_t network, uint32_t items, uint32_t shards) {
    CHECK(sizeof(ServerPeerConfig)+4096 < sizeof host_blob);
    ServerPeerBridge *b = calloc(1, sizeof *b); CHECK(b);
    CHECK(!pthread_mutex_init(&b->mu, NULL));
    b->host = (ServerPeerHost *)(void *)host_blob;
    b->budget.bridge_tx_items = items; b->budget.bridge_tx_bytes = 1u << 22; b->budget.domain_rx_bytes = 1u << 22;
    b->budget.channel_items = items; b->budget.channel_bytes = 1u << 21;
    b->count = count; b->network_capacity = network; b->capacity = network+count*(count-1); b->shards = shards;
    b->routes = calloc(b->capacity, sizeof *b->routes); b->endpoints = endpoints_alloc(count);
    b->peer_conns = CONNS; b->conn_capacity = CONNS+count*(count-1)/2;
    b->route_words = calloc(b->capacity, sizeof *b->route_words); b->conn_words = calloc(b->conn_capacity, sizeof *b->conn_words);
    b->endpoint_words = calloc(count, sizeof *b->endpoint_words);
    b->shard = calloc(shards, sizeof *b->shard); b->names = calloc(1, sizeof *b->names);
    CHECK(b->routes && b->endpoints && b->route_words && b->conn_words && b->endpoint_words && b->shard && b->names);
    CHECK(list_init(&b->active, b->capacity) && list_init(&b->retiring, b->capacity));
    for (uint32_t x = 0; x < shards; ++x) CHECK(shard_init(b, &b->shard[x], x, NULL, 4) == SERVER_OK);
    uint32_t slot = network;
    for (uint32_t i = 0; i < count; ++i) for (uint32_t j = i+1; j < count; ++j, slot += 2) {
        b->routes[slot] = (SharedRoute){.local=true, .owner=i, .target=j, .reverse=slot+1};
        b->routes[slot+1] = (SharedRoute){.local=true, .owner=j, .target=i, .reverse=slot};
    }
    ServerInboxLimits limits = {.generation = 1, .max_items = items, .max_bytes = 1u << 22,
        .max_payload = sizeof(Record)+PEER_FRAME_MAX, .max_producers = 1,
        .max_channels = FLOW_SLOTS, .channel_items = items, .channel_bytes = 1u << 21};
    for (uint32_t i = 0; i < count; ++i) {
        Endpoint *e = &b->endpoints[i]; e->bridge = b; e->id = i+1; e->index = i;
        e->online = e->attached = true; e->boot = 100+i; b->endpoint_words[i] = e->boot;
        e->dispatch = (PeerDispatch *)(void *)e; /* never dereferenced: the stubs replace it */
        e->cleaned = calloc(b->capacity, sizeof *e->cleaned); e->pending = calloc(b->capacity, sizeof *e->pending);
        e->routes = calloc(b->capacity, sizeof *e->routes);
        e->sync_scratch = calloc(b->capacity, sizeof *e->sync_scratch);
        CHECK(e->cleaned && e->pending && e->routes && e->sync_scratch && list_init(&e->installed, b->capacity));
        CHECK(server_inbox_new(&limits, NULL, &e->rx) == SERVER_OK);
        CHECK(server_producer_new(e->rx, 1, &e->rx_producer) == SERVER_OK);
        CHECK(endpoint_shards_init(b, e) == SERVER_OK);
    }
    return b;
}
static ServerPeerBridge *fake_n(uint32_t count, uint32_t network, uint32_t items) { return fake_k(count, network, items, 1); }
static ServerPeerBridge *fake(void) { return fake_n(DOMAINS, NETWORK, 64); }
static void fake_free(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->count; ++i) {
        Endpoint *e = &b->endpoints[i];
        endpoint_shards_free(b, e); server_producer_free(e->rx_producer); server_inbox_free(e->rx);
        free(e->cleaned); free(e->pending); free(e->routes); free(e->sync_scratch); list_free(&e->installed);
    }
    for (uint32_t x = 0; x < b->shards; ++x) shard_free(&b->shard[x]);
    list_free(&b->active); list_free(&b->retiring);
    free(b->route_words); free(b->conn_words); free(b->endpoint_words); free(b->shard); free(b->names);
    free(b->routes); free(b->endpoints);
    pthread_mutex_destroy(&b->mu); free(b);
}

/* ---- stubs and hooks ---- */
static PeerResult stub_route_up(void *e, const PeerRouteSpec *spec, PeerRouteToken *token) {
    *token = (PeerRouteToken){spec->transport_slot, spec->transport_generation};
    return ready(e, spec) ? PEER_OK : PEER_AUTH; /* as peer_dispatch_route_up */
}
static PeerResult stub_route_down(void *e, PeerRouteToken token) { (void)e; (void)token; return PEER_OK; }
static uint64_t delivered[MAX_DOMAINS]; /* per endpoint, written by its owner */
static void stress_received(Endpoint *e, PeerRouteToken token);
static bool receive_checks_reuse;
static PeerResult stub_receive(void *ctx, PeerRouteToken token, const PeerFrame *f) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; (void)f;
    if (receive_checks_reuse) {
        /* A slot is never reused while a record of it is being delivered. */
        pthread_mutex_lock(&b->mu); CHECK(b->routes[token.slot].value.token.generation == token.generation);
        pthread_mutex_unlock(&b->mu);
    }
    delivered[e->index]++; stress_received(e, token); return PEER_OK;
}
static uint64_t stub_late(void *e) { (void)e; return 0; }
/* The mux's sends always succeed here (counted); fail is counted. */
static uint64_t mux_sends, mux_fails;
static PeerResult stub_try_send(void *x, const ServerPeerRouteToken *t, const PeerFrame *f) {
    (void)x; (void)t; (void)f; __atomic_add_fetch(&mux_sends, 1, __ATOMIC_RELAXED); return PEER_OK;
}
static PeerResult stub_mux_fail(void *x, const ServerPeerRouteToken *t, PeerResult why) {
    (void)x; (void)t; (void)why; __atomic_add_fetch(&mux_fails, 1, __ATOMIC_RELAXED); return PEER_OK;
}
/* Terminals are reported exactly once: a (slot, generation) is cleaned once. */
static uint64_t cleaned_generation[NETWORK*4];
static uint64_t cleaned_count;
static PeerResult stub_cleaned(void *xp, const ServerPeerRouteToken *t) {
    IoShard *x = xp; ServerPeerBridge *b = x->bridge;
    /* Only the shard that controls the route reports it cleaned (§7.3). */
    pthread_mutex_lock(&b->mu); CHECK(b->routes[t->slot].shard == x->index);
    /* CLEANED may free the lease and a new connection may bring the slot
     * up at once: the route must have stopped retiring before it. */
    CHECK(!b->routes[t->slot].retiring && !(LOAD(&b->route_words[t->slot]) & WORD_RETIRING)); pthread_mutex_unlock(&b->mu);
    CHECK(t->slot < NETWORK*4 && __atomic_load_n(&cleaned_generation[t->slot], __ATOMIC_RELAXED) < t->generation);
    __atomic_store_n(&cleaned_generation[t->slot], t->generation, __ATOMIC_RELAXED);
    __atomic_add_fetch(&cleaned_count, 1, __ATOMIC_RELAXED); return PEER_OK;
}
/* Event order (design §6.2): when a DOWN is appended, no bound route of
 * that connection is live any more; when an UP is appended, the route is.
 * Single-threaded tests only: it reads the endpoints' owner-only routes. */
static bool event_checks;
static uint32_t events_checked;
static void event_hook(void *bp, const void *ev) {
    ServerPeerBridge *b = bp; const BridgeEvent *event = ev;
    if (!event_checks) return;
    events_checked++;
    if (event->domain.local) {
        uint32_t i = event->domain.identity.domain_id-1; CHECK(i < b->count);
        if (event->kind == EVENT_UP) CHECK(LOAD(&b->endpoint_words[i]) == event->domain.identity.domain_boot);
        if (event->kind == EVENT_DOWN) CHECK(LOAD(&b->endpoint_words[i]) == 0);
        return;
    }
    if (event->kind == EVENT_DOWN) {
        for (uint32_t d = 0; d < b->count; ++d) for (uint32_t slot = 0; slot < b->network_capacity; ++slot) {
            OwnerRoute *o = &b->endpoints[d].routes[slot];
            if (o->bound && peer128_equal(&o->spec.session, &event->session)) CHECK(!route_live(b, slot, o));
        }
    } else if (event->kind == EVENT_UP) {
        bool found = false;
        for (uint32_t slot = 0; slot < b->network_capacity; ++slot) {
            SharedRoute *s = &b->routes[slot];
            if (!peer128_equal(&s->value.token.session, &event->session) || s->value.token.generation != event->route) continue;
            CHECK(LOAD(&b->route_words[slot]) == route_word(event->route, WORD_ACTIVE));
            CHECK(LOAD(&b->conn_words[s->conn]) == event->connection << 1); found = true;
        }
        CHECK(found);
    }
}
static ServerMessage *credit_hold; /* released by the hook, between the flag store and the retry */
static uint32_t credit_hooks;
static void credit_hook(void *xp) {
    IoShard *x = xp; credit_hooks++;
    CHECK(LOAD(&x->credit_blocked)); /* stored before the retry */
    if (credit_hold) { server_message_cancel(credit_hold); credit_hold = NULL; }
}
static int64_t expect_charged = -1; /* a slot whose reserve must be charged before validation */
static uint32_t live_checked;
static int64_t drain_in_window = -1; /* an endpoint drained inside one charge window */
static void live_hook(void *bp, uint32_t slot) {
    ServerPeerBridge *b = bp;
    if (expect_charged == (int64_t)slot) { CHECK(LOAD(&b->routes[slot].pending) > 0); live_checked++; }
    if (drain_in_window >= 0) { uint32_t i = (uint32_t)drain_in_window; drain_in_window = -1; server_peer_bridge_drain(b, i); }
}

/* ---- helpers ---- */
/* A network route at slot for a remote domain on connection {peer, conn}. */
static ServerPeerRoute remote_route_on(uint32_t slot, uint64_t generation, uint8_t session, uint32_t domain,
                                       uint32_t peer, uint64_t conn) {
    ServerPeerRoute r = {.token = {slot, generation, id128(session)}};
    r.connection.token = (ServerPeerToken){peer, conn, id128(session)};
    r.connection.negotiated.max_frame = PEER_FRAME_MAX;
    r.remote = (PeerDomain){id128(9), id128(10), domain, 55};
    return r;
}
static ServerPeerRoute remote_route(uint32_t slot, uint64_t generation, uint8_t session, uint32_t domain) {
    return remote_route_on(slot, generation, session, domain, 0, 7);
}
/* Installs a route value at its slot without mux_up's checks (a test may
 * keep a stale reservation's pending charge across the reuse). mu held. */
static void route_install(ServerPeerBridge *b, const ServerPeerRoute *value) {
    SharedRoute *s = &b->routes[value->token.slot];
    s->value = *value; s->fenced = s->retiring = s->fail_requested = false; s->conn = value->connection.token.peer;
    uint64_t *cw = &b->conn_words[s->conn];
    if (LOAD(cw) >> 1 < value->connection.token.generation) STORE(cw, value->connection.token.generation << 1);
    set_active(b, s, true);
}
static void local_pair_up(ServerPeerBridge *b, uint64_t generation) {
    uint32_t conn = b->peer_conns;
    for (uint32_t i = NETWORK; i < NETWORK+2; ++i) {
        SharedRoute *r = &b->routes[i]; Peer128 session = id128((uint8_t)(0x40+generation));
        r->value = (ServerPeerRoute){.token = {i, generation, session}};
        r->value.connection.token = (ServerPeerToken){UINT32_MAX, generation, session};
        r->value.connection.negotiated.max_frame = PEER_FRAME_MAX;
        r->value.remote = (PeerDomain){id128(1), id128(2), b->endpoints[r->target].id, b->endpoints[r->target].boot};
        r->conn = conn; r->fenced = false; r->source_boot = b->endpoints[r->owner].boot;
    }
    STORE(&b->conn_words[conn], generation << 1);
    set_active(b, &b->routes[NETWORK], true); set_active(b, &b->routes[NETWORK+1], true);
}
/* Every endpoint binds and installs the routes it owns (as after UP). */
static void bind_all(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->count; ++i) { STORE(&b->endpoints[i].dirty, true); sync_routes(&b->endpoints[i]); }
}
/* Words follow the control copy after every transition. */
static void words_match(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->capacity; ++i) {
        SharedRoute *s = &b->routes[i];
        uint64_t flags = (s->active ? WORD_ACTIVE : 0) | (s->fenced ? WORD_FENCED : 0) | (s->retiring ? WORD_RETIRING : 0);
        CHECK(LOAD(&b->route_words[i]) == route_word(s->value.token.generation, flags));
        /* An active, unfenced route has a live connection word of its generation. */
        if (s->active && !s->fenced) CHECK(LOAD(&b->conn_words[s->conn]) == s->value.connection.token.generation << 1);
    }
    for (uint32_t i = 0; i < b->count; ++i)
        CHECK(LOAD(&b->endpoint_words[i]) == (b->endpoints[i].online ? b->endpoints[i].boot : 0));
}
static PeerFrame frame_for(Endpoint *e, const PeerRouteSpec *spec, uint8_t *payload) {
    return (PeerFrame){.type = PEER_SEND, .source = e->id, .source_boot = e->boot, .target = spec->remote.domain,
        .target_boot = spec->remote.generation, .payload = payload, .payload_bytes = 8};
}
static PeerResult send_one(Endpoint *e, const PeerRouteSpec *spec) {
    PeerReservation r; PeerResult rc = reserve(e, spec, 8, &r);
    if (rc != PEER_OK) return rc;
    memset(r.data, 0x5a, 8); PeerFrame f = frame_for(e, spec, r.data);
    return publish(e, spec, &r, &f);
}
static OwnerRoute *installed_at(Endpoint *e, uint32_t slot) { return e->routes[slot].active ? &e->routes[slot] : NULL; }

/* 1.1: the spec's slot/generation is a lookup key, never authority. */
static void stale_token_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    ServerPeerRoute a = remote_route(3, 5, 0x11, 1), other = remote_route(4, 2, 0x11, 2);
    route_install(b, &a); route_install(b, &other); bind_all(b);
    PeerRouteSpec spec = route_spec(&a);
    CHECK(spec.transport_slot == 3 && spec.transport_generation == 5);
    CHECK(ready(e, &spec));
    /* Another live route's slot, an out-of-range slot, an old generation. */
    PeerRouteSpec wrong = spec; wrong.transport_slot = 4; CHECK(!ready(e, &wrong));
    wrong = spec; wrong.transport_slot = b->capacity; CHECK(!ready(e, &wrong));
    wrong = spec; wrong.transport_slot = UINT32_MAX; CHECK(!ready(e, &wrong));
    wrong = spec; wrong.transport_generation = 4; CHECK(!ready(e, &wrong));
    /* Same slot reused by a new incarnation: the old spec is refused by
     * ready, reserve and publish, and fail cannot fence the replacement. */
    PeerReservation held; CHECK(reserve(e, &spec, 64, &held) == PEER_OK);
    CHECK(b->routes[3].pending == 1 && e->hot.tx_pending == 1);
    ServerPeerRoute reused = remote_route_on(3, 6, 0x12, 1, 1, 1); /* a new connection (lease) */
    pthread_mutex_lock(&b->mu); set_active(b, &b->routes[3], false); route_install(b, &reused); pthread_mutex_unlock(&b->mu);
    CHECK(b->routes[3].pending == 1);
    CHECK(!ready(e, &spec));
    PeerReservation r; CHECK(reserve(e, &spec, 64, &r) == PEER_CLOSED);
    PeerFrame f = {.type = PEER_SEND, .source = e->id, .source_boot = e->boot, .target = 1, .target_boot = 55,
        .payload = held.data, .payload_bytes = 8};
    CHECK(publish(e, &spec, &held, &f) == PEER_CLOSED);
    CHECK(b->routes[3].pending == 0 && e->hot.tx_pending == 0);
    fail(e, &spec, PEER_CLOSED);
    CHECK(!b->routes[3].fenced && !b->routes[3].fail_requested);
    PeerRouteSpec fresh = route_spec(&reused); CHECK(!ready(e, &fresh)); /* not bound until synced */
    bind_all(b); CHECK(ready(e, &fresh) && !ready(e, &spec));
    /* Only the current incarnation can fence. */
    fail(e, &fresh, PEER_CLOSED); CHECK(b->routes[3].fenced && b->routes[3].fail_requested && !ready(e, &fresh));
    words_match(b); fake_free(b);
}
/* 1.1 for local pairs: a pair's spec is valid only from its owner, and a
 * re-paired slot (new generation, new session) refuses the old spec. */
static void local_token_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e0 = &b->endpoints[0], *e1 = &b->endpoints[1];
    local_pair_up(b, 1); bind_all(b);
    PeerRouteSpec s0 = route_spec(&b->routes[NETWORK].value), s1 = route_spec(&b->routes[NETWORK+1].value);
    CHECK(ready(e0, &s0) && ready(e1, &s1));
    CHECK(!ready(e1, &s0) && !ready(e0, &s1)); /* not the owner */
    /* The target restarts: the pair is stale until it is re-paired. */
    e1->boot++; STORE(&b->endpoint_words[1], e1->boot); CHECK(!ready(e0, &s0));
    local_pair_up(b, 2); CHECK(!ready(e0, &s0));
    bind_all(b);
    PeerRouteSpec n0 = route_spec(&b->routes[NETWORK].value); CHECK(ready(e0, &n0));
    PeerReservation r; CHECK(reserve(e0, &n0, 16, &r) == PEER_OK);
    CHECK(b->routes[NETWORK].pending == 1 && e1->pending[NETWORK+1] == 1);
    cancel(e0, &r); CHECK(!b->routes[NETWORK].pending && !e1->pending[NETWORK+1]);
    words_match(b); fake_free(b);
}

/* 1.3: every list holds exactly the slots whose flag is set. */
static void lists_match(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->capacity; ++i) {
        SharedRoute *s = &b->routes[i];
        CHECK(s->active == (b->active.pos[i] != 0) && s->retiring == (b->retiring.pos[i] != 0));
        /* A network route is on its own shard's lists only. */
        if (i < b->network_capacity) for (uint32_t x = 0; x < b->shards; ++x) {
            bool own = b->routes[i].shard == x;
            CHECK((own && s->fail_requested) == (b->shard[x].failing.pos[i] != 0));
            CHECK((own && s->retiring) == (b->shard[x].retiring.pos[i] != 0));
        }
    }
    for (uint32_t k = 0; k < b->active.count; ++k) CHECK(b->active.pos[b->active.at[k]] == k+1);
    for (uint32_t x = 0; x < b->shards; ++x) {
        IoShard *io = &b->shard[x];
        CHECK(io->failing_count == io->failing.count && io->retiring_count == io->retiring.count);
        for (uint32_t i = 0; i < FLOW_SLOTS; ++i) CHECK(io->egress[i].used == (io->egress_used.pos[i] != 0));
        for (uint32_t d = 0; d < b->count; ++d)
            for (uint32_t i = 0; i < FLOW_SLOTS; ++i) CHECK(b->endpoints[d].ingress[x].flows[i].used == (io->ingress_used.pos[d*FLOW_SLOTS+i] != 0));
    }
    for (uint32_t d = 0; d < b->count; ++d) {
        Endpoint *e = &b->endpoints[d];
        for (uint32_t i = 0; i < b->capacity; ++i) CHECK(e->routes[i].active == (e->installed.pos[i] != 0));
    }
    words_match(b);
}
static void lists_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0]; IoShard *x = &b->shard[0];
    ServerPeerRoute r3 = remote_route(3, 1, 0x21, 1), r5 = remote_route(5, 1, 0x21, 2);
    CHECK(mux_up(x, NULL, &r3) == PEER_OK && mux_up(x, NULL, &r5) == PEER_OK); lists_match(b);
    CHECK(b->active.count == 2);
    /* A worker fails the connection: one slot is queued for terminals(), all
     * routes of the connection are fenced. */
    PeerRouteSpec spec = route_spec(&r3); fail(e, &spec, PEER_CLOSED); lists_match(b);
    CHECK(x->failing.count == 1 && b->routes[3].fenced && b->routes[5].fenced);
    uint64_t fails = mux_fails;
    terminals(x); lists_match(b); /* the request is taken once */
    CHECK(!x->failing.count && !b->routes[3].fail_requested && mux_fails == fails+1);
    mux_down(x, NULL, &r3, PEER_CLOSED); mux_down(x, NULL, &r5, PEER_CLOSED); lists_match(b);
    CHECK(!b->active.count && b->retiring.count == 2 && x->retiring.count == 2);
    /* Flows: created ones are listed, dead ones are cleaned and unlisted. */
    Ingress *in = ingress(x, e, &r3.token, e->boot, true); Egress *out = egress(x, e, &r5.token, e->boot, true);
    CHECK(in && out && x->ingress_used.count == 1 && x->egress_used.count == 1); lists_match(b);
    flows_clean(x); lists_match(b); CHECK(!x->ingress_used.count && !x->egress_used.count);
    /* Many flows freed in one pass, from the middle of the list. */
    ServerPeerRoute live = remote_route_on(6, 1, 0x22, 3, 1, 1); CHECK(mux_up(x, NULL, &live) == PEER_OK);
    for (uint32_t i = 0; i < 8; ++i) {
        ServerPeerRouteToken t = {i < 4 ? 6 : 3, i < 4 ? 1 : 1, id128(i < 4 ? 0x22 : 0x21)};
        Ingress *f = ingress(x, &b->endpoints[i%2], &t, b->endpoints[i%2].boot, true); CHECK(f);
        f->token.generation = i < 4 ? 1 : 100+i; /* the dead ones never match a route */
    }
    lists_match(b); CHECK(x->ingress_used.count == 6); /* one live flow per endpoint */
    flows_clean(x); lists_match(b); CHECK(x->ingress_used.count == 2);
    fake_free(b);
}
/* 1.3b: flow lookups by index. Fill every egress and ingress slot with
 * keys that share index buckets, free them in a scrambled order with
 * lookups in between: each lookup finds exactly its own flow, a full table
 * refuses creation, freed slots are reused. */
static void flow_index_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0]; IoShard *x = &b->shard[0];
    for (int round = 0; round < 3; ++round) {
        Egress *out[FLOW_SLOTS]; Ingress *in[FLOW_SLOTS];
        for (uint32_t i = 0; i < FLOW_SLOTS; ++i) {
            ServerPeerRouteToken t = {i % 7, 1+i/7, id128((uint8_t)(i % 3))};
            out[i] = egress(x, e, &t, 5, true); in[i] = ingress(x, e, &t, 5, true);
            CHECK(out[i] && in[i] && egress(x, e, &t, 5, false) == out[i] && ingress(x, e, &t, 5, false) == in[i]);
            CHECK(!egress(x, &b->endpoints[1], &t, 5, false) && !ingress(x, e, &t, 6, false));
        }
        ServerPeerRouteToken extra = {99, 1, id128(9)};
        CHECK(!egress(x, e, &extra, 5, true) && !ingress(x, e, &extra, 5, true)); lists_match(b);
        for (uint32_t n = 0; n < FLOW_SLOTS; ++n) {
            uint32_t i = (n*97+(uint32_t)round*31) % FLOW_SLOTS; /* 97 is odd: a permutation */
            egress_free(x, out[i]); ingress_free(x, e, in[i]); out[i] = NULL; in[i] = NULL;
            for (uint32_t j = 0; j < FLOW_SLOTS; j += 13) {
                ServerPeerRouteToken t = {j % 7, 1+j/7, id128((uint8_t)(j % 3))};
                CHECK(egress(x, e, &t, 5, false) == out[j] && ingress(x, e, &t, 5, false) == in[j]);
            }
        }
        CHECK(!x->egress_used.count && !x->ingress_used.count); lists_match(b);
    }
    fake_free(b);
}

/* Event order (design §6.2): the words are stored before the event, so a
 * program that has seen DOWN cannot send on any route of that connection,
 * and one that has seen UP can. The hook checks it at the moment each event
 * is appended. */
static void event_order_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    event_checks = true; events_checked = 0;
    ServerPeerRoute a = remote_route_on(1, 1, 0x31, 1, 2, 4), z = remote_route_on(2, 1, 0x31, 2, 2, 4);
    IoShard *x = &b->shard[0];
    CHECK(mux_up(x, NULL, &a) == PEER_OK && mux_up(x, NULL, &z) == PEER_OK);
    bind_all(b); words_match(b);
    PeerRouteSpec sa = route_spec(&a), sz = route_spec(&z);
    CHECK(ready(e, &sa) && ready(e, &sz) && ready(&b->endpoints[1], &sz));
    /* One fence closes both routes before the first DOWN (connection word). */
    fail(e, &sa, PEER_CLOSED);
    CHECK(!ready(e, &sz) && send_one(e, &sz) == PEER_CLOSED && send_one(&b->endpoints[1], &sz) == PEER_CLOSED);
    /* A route that comes up on the fenced connection comes up fenced. */
    ServerPeerRoute late = remote_route_on(3, 1, 0x31, 3, 2, 4); CHECK(mux_up(x, NULL, &late) == PEER_CLOSED);
    words_match(b);
    /* A domain going down on a live connection: its word before its DOWN. */
    ServerPeerRoute c = remote_route_on(4, 1, 0x32, 1, 3, 9); CHECK(mux_up(x, NULL, &c) == PEER_OK); bind_all(b);
    PeerRouteSpec sc = route_spec(&c); CHECK(ready(e, &sc));
    mux_down(x, NULL, &c, PEER_CLOSED); CHECK(!ready(e, &sc)); words_match(b);
    /* A newer connection on the same index: the old one's routes stay closed. */
    ServerPeerRoute d = remote_route_on(5, 1, 0x33, 2, 3, 10); CHECK(mux_up(x, NULL, &d) == PEER_OK); bind_all(b);
    PeerRouteSpec sd = route_spec(&d); CHECK(ready(e, &sd) && !ready(e, &sc));
    /* Local endpoint events: the endpoint word before DOWN and before UP. */
    Endpoint *e1 = &b->endpoints[1]; e1->dispatch = NULL;
    server_peer_bridge_detach(b, 1); words_match(b);
    server_peer_bridge_online(b, 1); words_match(b);
    CHECK(events_checked >= 7);
    event_checks = false; fake_free(b);
}
/* Charge before validating (design §6.2): when reserve checks the words,
 * the route's pending already counts the reservation, live or refused. */
static void charge_first_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    ServerPeerRoute a = remote_route(3, 1, 0x41, 1); route_install(b, &a); local_pair_up(b, 1); bind_all(b);
    PeerRouteSpec spec = route_spec(&a), pair = route_spec(&b->routes[NETWORK].value);
    PeerReservation r; live_checked = 0;
    expect_charged = 3; CHECK(reserve(e, &spec, 8, &r) == PEER_OK); cancel(e, &r);
    expect_charged = NETWORK; CHECK(reserve(e, &pair, 8, &r) == PEER_OK); cancel(e, &r);
    pthread_mutex_lock(&b->mu); fence_locked(b, 3, PEER_CLOSED); fence_locked(b, NETWORK, PEER_CLOSED); pthread_mutex_unlock(&b->mu);
    expect_charged = 3; CHECK(reserve(e, &spec, 8, &r) == PEER_CLOSED);
    expect_charged = NETWORK; CHECK(reserve(e, &pair, 8, &r) == PEER_CLOSED);
    expect_charged = -1;
    CHECK(live_checked == 4 && !b->routes[3].pending && !b->routes[NETWORK].pending && !e->hot.tx_pending &&
        !b->endpoints[1].pending[NETWORK+1]);
    fake_free(b);
}
/* A local pair comes up and its first frames reach a receiver whose dirty
 * flag is not visible yet: the record's word is current, so drain forces a
 * sync and delivers it (design §6.2, review finding 1). A record whose
 * route is fenced is dropped and its charges return. */
static void new_pair_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e0 = &b->endpoints[0], *e1 = &b->endpoints[1];
    memset(delivered, 0, sizeof delivered);
    local_routes(b);
    CHECK(b->routes[NETWORK].active && b->routes[NETWORK+1].active && b->local_stats.active_channels == 1); words_match(b);
    sync_routes(e0); STORE(&e1->dirty, false);
    OwnerRoute *o = installed_at(e0, NETWORK); CHECK(o && !installed_at(e1, NETWORK+1));
    for (int i = 0; i < 3; ++i) CHECK(send_one(e0, &o->spec) == PEER_OK);
    server_peer_bridge_drain(b, 1);
    CHECK(delivered[1] == 3 && installed_at(e1, NETWORK+1));
    CHECK(!e1->pending[NETWORK+1] && !b->routes[NETWORK].pending);
    /* Fenced after publishing: the receiver drops it. */
    CHECK(send_one(e0, &o->spec) == PEER_OK);
    fail(e0, &o->spec, PEER_CLOSED); words_match(b);
    server_peer_bridge_drain(b, 1);
    CHECK(delivered[1] == 3 && !e1->pending[NETWORK+1] && !b->routes[NETWORK].pending);
    /* Down, cleaned by both owners, then a new generation comes up. */
    local_routes(b); CHECK(b->routes[NETWORK].retiring && !b->routes[NETWORK].active); words_match(b);
    /* The cleaned[] handshake: an owner that still has the route installed
     * (no sync yet) does not mark it cleaned, and owes another pass. */
    cleaned_pass(e0); CHECK(e0->cleaned[NETWORK] != 1 && e0->retire_left);
    server_peer_bridge_drain(b, 0); server_peer_bridge_drain(b, 1);
    CHECK(e0->cleaned[NETWORK] == 1 && e1->cleaned[NETWORK+1] == 1);
    local_routes(b); CHECK(b->routes[NETWORK].active && b->routes[NETWORK].value.token.generation == 2); words_match(b);
    server_peer_bridge_drain(b, 0); o = installed_at(e0, NETWORK); CHECK(o && o->generation == 2);
    CHECK(send_one(e0, &o->spec) == PEER_OK); server_peer_bridge_drain(b, 1); CHECK(delivered[1] == 4);
    fake_free(b);
}
static bool fd_readable(int fd) { struct pollfd p = {.fd = fd, .events = POLLIN}; return poll(&p, 1, 0) == 1; }
/* Review finding (liveness): a retiring local pair whose receiver drains
 * once, inside a refused reserve's charge window, sees its RX pending
 * charged and owes another cleaned[] pass; nothing is queued for it, so
 * only a wake makes it run. The releasing sender wakes the receiver when
 * the RX pending it returns reaches zero on a retiring route, and
 * local_routes wakes an owner that still owes a pass with nothing pending
 * (backstop). Each wake is checked on its own with the receiver idle. */
static void retiring_pair_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e0 = &b->endpoints[0], *e1 = &b->endpoints[1];
    local_routes(b); bind_all(b);
    OwnerRoute *o = installed_at(e0, NETWORK); CHECK(o); PeerRouteSpec spec = o->spec;
    fail(e0, &spec, PEER_CLOSED); local_routes(b); /* fenced, retired: epoch bumped, owners woken */
    CHECK(b->routes[NETWORK].retiring && b->routes[NETWORK+1].retiring);
    /* e0 has not synced yet and sends: its refused reserve charges e1's RX
     * pending, and e1 drains (the wake from the retire) in that window. */
    drain_in_window = 1; PeerReservation r; CHECK(reserve(e0, &spec, 8, &r) == PEER_CLOSED); CHECK(drain_in_window < 0);
    CHECK(e1->retire_left && e1->cleaned[NETWORK+1] != 1 && !e1->pending[NETWORK+1]);
    CHECK(fd_readable(server_inbox_fd(e1->rx))); /* the uncharge woke it */
    /* Backstop, on its own: e1's wake consumed without a drain; e0 cleans;
     * the I/O pass wakes e1, which still owes its pass. */
    server_inbox_ack(e1->rx); CHECK(!fd_readable(server_inbox_fd(e1->rx)));
    server_peer_bridge_drain(b, 0); CHECK(e0->cleaned[NETWORK] == 1);
    local_routes(b); CHECK(b->routes[NETWORK].retiring);
    CHECK(fd_readable(server_inbox_fd(e1->rx)));
    /* e1 drains only because it was woken; then the pair comes back. */
    server_peer_bridge_drain(b, 1); CHECK(e1->cleaned[NETWORK+1] == 1 && !e1->retire_left);
    local_routes(b);
    CHECK(b->routes[NETWORK].active && b->routes[NETWORK].value.token.generation == 2);
    server_peer_bridge_drain(b, 0); server_peer_bridge_drain(b, 1);
    o = installed_at(e0, NETWORK); CHECK(o && o->generation == 2);
    memset(delivered, 0, sizeof delivered);
    CHECK(send_one(e0, &o->spec) == PEER_OK); server_peer_bridge_drain(b, 1); CHECK(delivered[1] == 1);
    fake_free(b);
}
/* credit_blocked (design §6.2): the I/O owner stores the flag before it
 * retries the reservation, so storage released in between is used; a
 * worker that releases RX storage afterwards clears it and wakes the owner. */
static void credit_blocked_test(void) {
    ServerPeerBridge *b = fake_n(DOMAINS, NETWORK, 2); Endpoint *e = &b->endpoints[0]; IoShard *x = &b->shard[0];
    ServerPeerRoute a = remote_route(3, 1, 0x51, 1); route_install(b, &a);
    ServerTag tag = {.session_slot = SERVER_NO_SESSION, .channel = 77, .channel_generation = 1,
        .source_generation = 1, .target_generation = e->boot};
    ServerMessage *held[2];
    for (int i = 0; i < 2; ++i) CHECK(server_message_reserve(e->rx_producer, &tag, sizeof(Record)+8, &held[i]) == SERVER_OK);
    Ingress *in = ingress(x, e, &a.token, e->boot, true); CHECK(in); in->pending = 1;
    credit_hold = held[0]; credit_hooks = 0;
    credits(x);
    CHECK(credit_hooks == 1 && in->granted == 1 && e->pending[3] == 1);
    /* Still full: the flag stays set until a worker releases RX storage. */
    in->pending = 1; credits(x);
    CHECK(credit_hooks == 2 && in->granted == 1 && LOAD(&x->credit_blocked));
    Record stale = {.token = {3, 99, id128(0x51)}, .reserved_slot = UINT32_MAX, .target_boot = e->boot};
    memcpy(server_message_buffer(held[1]), &stale, sizeof stale); ADD(&e->pending[3], 1);
    CHECK(server_message_publish(held[1]) == SERVER_OK);
    server_inbox_ack(x->commands); CHECK(!fd_readable(server_inbox_fd(x->commands)));
    server_peer_bridge_drain(b, 0);
    CHECK(!LOAD(&x->credit_blocked) && fd_readable(server_inbox_fd(x->commands)) && e->pending[3] == 1);
    in->pending = 0; flows_clean(x); /* the route is still live: the granted buffer stays */
    pthread_mutex_lock(&b->mu); fence_locked(b, 3, PEER_CLOSED); pthread_mutex_unlock(&b->mu);
    flows_clean(x); CHECK(!e->pending[3] && !x->ingress_used.count);
    fake_free(b);
}

/* Each shard has its own credit_blocked flag; a worker that releases RX
 * storage wakes every shard whose flag is set (word model 7). */
static void credit_blocked_shards_test(void) {
    ServerPeerBridge *b = fake_k(DOMAINS, NETWORK, 64, 3); Endpoint *e = &b->endpoints[0];
    local_pair_up(b, 1); bind_all(b);
    OwnerRoute *o = installed_at(&b->endpoints[1], NETWORK+1); CHECK(o);
    CHECK(send_one(&b->endpoints[1], &o->spec) == PEER_OK); /* one record to release in e's RX */
    for (uint32_t x = 0; x < 3; ++x) server_inbox_ack(b->shard[x].commands);
    STORE(&b->shard[0].credit_blocked, true); STORE(&b->shard[2].credit_blocked, true);
    server_peer_bridge_drain(b, 0);
    CHECK(!LOAD(&b->shard[0].credit_blocked) && !LOAD(&b->shard[2].credit_blocked));
    CHECK(fd_readable(server_inbox_fd(b->shard[0].commands)) && fd_readable(server_inbox_fd(b->shard[2].commands)));
    CHECK(!fd_readable(server_inbox_fd(b->shard[1].commands)));
    (void)e; fake_free(b);
}
/* The I/O side's per-frame path takes no bridge lock (design §3 C, §7):
 * with mu held by this thread, another thread runs a shard's credit
 * request, grant pass, data frame, TX pass and flow cleanup to the end. */
static bool io_done;
static void *io_pass(void *arg) {
    IoShard *x = arg; ServerPeerBridge *b = x->bridge; Endpoint *e = &b->endpoints[0];
    const ServerPeerRoute *v = &b->routes[3].value; /* written before this thread started */
    uint8_t request[8] = {CREDIT_REQUEST, 0, 0, 0, 1, 0, 0, 0}, data[8] = {0};
    PeerFrame f = {.type = PEER_CREDIT, .source = v->remote.domain, .source_boot = v->remote.generation,
        .target = e->id, .target_boot = e->boot, .payload = request, .payload_bytes = sizeof request};
    CHECK(mux_credit(x, NULL, v, &f) == PEER_OK);
    credits(x);
    f.type = PEER_SEND; f.payload = data; CHECK(mux_frame(x, NULL, v, &f) == PEER_OK);
    outgoing(x); flows_clean(x);
    STORE(&io_done, true); return NULL;
}
static void io_unlocked_test(void) {
    ServerPeerBridge *b = fake(); IoShard *x = &b->shard[0]; Endpoint *e = &b->endpoints[0];
    ServerPeerRoute a = remote_route(3, 1, 0x61, 1); CHECK(mux_up(x, NULL, &a) == PEER_OK); bind_all(b);
    PeerRouteSpec spec = route_spec(&a); CHECK(send_one(e, &spec) == PEER_OK); /* a TX record for outgoing() */
    uint64_t sends = mux_sends; io_done = false;
    pthread_mutex_lock(&b->mu);
    pthread_t t; CHECK(!pthread_create(&t, NULL, io_pass, x));
    for (uint64_t until = now_ms()+3000; !LOAD(&io_done);) {
        CHECK(now_ms() < until); struct timespec nap = {0, 1000000}; nanosleep(&nap, NULL);
    }
    pthread_mutex_unlock(&b->mu); CHECK(!pthread_join(t, NULL));
    ServerInboxStats st; server_inbox_stats(e->rx, &st);
    CHECK(st.used_items == 1 && mux_sends >= sends+2 && x->egress_used.count == 1); /* grant + request sent, frame queued */
    memset(delivered, 0, sizeof delivered); server_peer_bridge_drain(b, 0); CHECK(delivered[0] == 1 && !e->pending[3]);
    pthread_mutex_lock(&b->mu); fence_locked(b, 3, PEER_CLOSED); pthread_mutex_unlock(&b->mu);
    flows_clean(x); CHECK(!x->egress_used.count && !e->hot.tx_pending && !b->routes[3].pending);
    fake_free(b);
}
/* The I/O probe is acknowledged once every shard has seen it (design
 * §7.2): the statistics report the smallest shard acknowledgment. */
static void probe_test(void) {
    ServerPeerBridge *b = fake_k(DOMAINS, NETWORK, 64, 3);
    uint64_t acks[] = {7, 5, 9};
    for (uint32_t x = 0; x < 3; ++x) { b->shard[x].stats.probe_ack = acks[x]; b->shard[x].stats.tx_bytes = 10*(x+1); }
    ServerReactorStats io; server_peer_bridge_stats(b, &io); CHECK(io.probe_ack == 5 && io.tx_bytes == 60);
    ServerPeerNetworkStats net; server_peer_bridge_network_stats(b, &net); CHECK(net.io.probe_ack == 5);
    ServerPeerShardStats one; server_peer_bridge_shard_stats(b, 2, &one); CHECK(one.probe_ack == 9 && one.tx_bytes == 30);
    fake_free(b);
}

/* Fence under load with I/O shards (design §6.5, §7): 16 domains send on
 * their local pair and on network routes, and drain, while one control
 * thread per I/O shard runs that shard's connections. Each delivers
 * network frames into the domains' RX through the credit path without the
 * bridge lock (mux_credit, credits, mux_frame), consumes its own TX inbox,
 * fences, downs, cleans and reuses its connections, and hands a retired
 * connection to the next shard, which brings it up again on the same slots
 * (as a reconnect that lands on another shard). Shard 0 also runs the local
 * pairs. Checked: a domain that has seen DOWN for a session never gets a
 * send accepted on it and never receives a frame of it; a slot is never
 * reused while one of its records is being delivered; every terminal is
 * cleaned once, by the shard that controls its route; network sends reach
 * the TX inbox of their route's shard; all charges return to zero. Meant
 * for TSan. GOGO_BRIDGE_STRESS_SHARDS sets the shard count (default 2). */
enum { S_DOMAINS = 16, S_CONNS = 4, S_PER_CONN = 4, S_NETWORK = S_CONNS*S_PER_CONN, S_SHARDS_MAX = 4 };
enum { C_UP, C_DOWN, C_NEW };
typedef struct Stress {
    ServerPeerBridge *b;
    uint32_t shards;
    bool quiesce, done, control_done; /* atomic */
    uint64_t local_ok[S_DOMAINS], network_ok[S_DOMAINS], seen_refused[S_DOMAINS], received[S_DOMAINS];
    Peer128 down[S_DOMAINS][256]; uint32_t downs[S_DOMAINS]; /* each domain's own */
    /* Connection c is run by shard owner[c] (atomic); the rest of its row is
     * written by that shard's thread only, handed over with owner. */
    uint32_t owner[S_CONNS]; int state[S_CONNS]; uint64_t conn[S_CONNS];
    uint64_t generations[S_NETWORK]; ServerPeerRoute routes[S_NETWORK];
    uint64_t cycles[S_SHARDS_MAX], frames[S_SHARDS_MAX], moves[S_SHARDS_MAX];
} Stress;
static Stress stress;
static uint64_t rng_next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }
static uint32_t pair_slot(ServerPeerBridge *b, uint32_t owner, uint32_t target) {
    for (uint32_t s = b->network_capacity; s < b->capacity; ++s)
        if (b->routes[s].owner == owner && b->routes[s].target == target) return s;
    abort();
}
static bool seen_down(uint32_t domain, const Peer128 *session) {
    for (uint32_t k = 0; k < stress.downs[domain] && k < 256; ++k) if (peer128_equal(&stress.down[domain][k], session)) return true;
    return false;
}
/* Runs inside a domain's drain: no network frame of a session whose DOWN
 * that domain has seen. */
static bool receive_checks_down;
static void stress_received(Endpoint *e, PeerRouteToken token) {
    if (!receive_checks_down || token.slot >= S_NETWORK) return;
    OwnerRoute *o = &e->routes[token.slot];
    CHECK(o->active && !seen_down(e->index, &o->spec.session));
    stress.received[e->index]++;
}
static void *stress_domain(void *arg) {
    uint32_t i = (uint32_t)(uintptr_t)arg; ServerPeerBridge *b = stress.b; Endpoint *e = &b->endpoints[i];
    uint32_t mine = pair_slot(b, i, i^1u); uint64_t rng = 0x9E3779B97F4A7C15ull*(i+1), cursor = 0;
    while (!LOAD(&stress.done)) {
        server_peer_bridge_drain(b, i);
        /* Watch the journal like a program would (under the lock). */
        pthread_mutex_lock(&b->mu);
        if (b->event_sequence-cursor > EVENT_CAPACITY) cursor = b->event_sequence;
        while (cursor < b->event_sequence) {
            BridgeEvent *ev = &b->events[++cursor % EVENT_CAPACITY];
            if (ev->kind == EVENT_DOWN && !ev->domain.local) stress.down[i][stress.downs[i]++ % 256] = ev->session;
        }
        pthread_mutex_unlock(&b->mu);
        if (LOAD(&stress.quiesce)) continue;
        OwnerRoute *o = installed_at(e, mine);
        if (o) {
            PeerRouteSpec spec = o->spec;
            if (send_one(e, &spec) == PEER_OK) stress.local_ok[i]++;
            if (rng_next(&rng) % 509 == 0) fail(e, &spec, PEER_CLOSED);
        }
        o = installed_at(e, (uint32_t)(rng_next(&rng) % S_NETWORK));
        if (o) {
            PeerRouteSpec spec = o->spec; bool seen = seen_down(i, &spec.session);
            PeerResult rc = send_one(e, &spec);
            if (seen) { CHECK(rc != PEER_OK); stress.seen_refused[i]++; }
            else if (rc == PEER_OK) stress.network_ok[i]++;
        }
    }
    return NULL;
}
static Peer128 conn_session(uint32_t c, uint64_t generation) {
    Peer128 p = id128(0x70); p.bytes[0] = (uint8_t)c; memcpy(p.bytes+1, &generation, sizeof generation); return p;
}
/* A shard's TX inbox holds sends of its own routes only (design §7.4). */
static void stress_consume(IoShard *x) {
    ServerPeerBridge *b = x->bridge;
    ServerMessage *m = server_inbox_take(x->commands, DRAIN_ITEMS, b->budget.bridge_tx_bytes);
    if (!m) return;
    /* A queued record's charge keeps its route from retiring, so the
     * route's shard is stable while the batch is checked. */
    pthread_mutex_lock(&b->mu);
    for (ServerMessage *k = m; k; k = server_message_next(k)) {
        Record r; memcpy(&r, server_message_data(k), sizeof r);
        CHECK(r.shard == x->index && r.token.slot < S_NETWORK && b->routes[r.token.slot].shard == x->index);
    }
    pthread_mutex_unlock(&b->mu);
    while (m) { ServerMessage *next = server_message_next(m); outgoing_release(b, m); m = next; }
}
static bool stress_retired(ServerPeerBridge *b, uint32_t c) {
    pthread_mutex_lock(&b->mu); bool done = true;
    for (uint32_t r = 0; r < S_PER_CONN; ++r) if (b->routes[c*S_PER_CONN+r].retiring || b->routes[c*S_PER_CONN+r].active) done = false;
    pthread_mutex_unlock(&b->mu); return done;
}
static void stress_up(IoShard *x, uint32_t c) {
    uint64_t conn = ++stress.conn[c];
    for (uint32_t r = 0; r < S_PER_CONN; ++r) {
        uint32_t slot = c*S_PER_CONN+r; Peer128 session = conn_session(c, conn);
        ServerPeerRoute v = {.token = {slot, ++stress.generations[slot], session}};
        v.connection.token = (ServerPeerToken){c, conn, session}; v.connection.negotiated.max_frame = PEER_FRAME_MAX;
        v.remote = (PeerDomain){id128(9), id128(10), 1000+slot, conn};
        stress.routes[slot] = v;
        /* A full queue may fence the connection between two ups: the later
         * routes then come up fenced, as in the mux. */
        PeerResult up = mux_up(x, NULL, &v); CHECK(up == PEER_OK || up == PEER_CLOSED);
    }
}
static void stress_down(IoShard *x, uint32_t c) {
    ServerPeerBridge *b = x->bridge;
    pthread_mutex_lock(&b->mu); ServerPeerRoute values[S_PER_CONN]; bool active[S_PER_CONN];
    if (b->routes[c*S_PER_CONN].active) (void)fence_locked(b, c*S_PER_CONN, PEER_CLOSED);
    for (uint32_t r = 0; r < S_PER_CONN; ++r) { values[r] = b->routes[c*S_PER_CONN+r].value; active[r] = b->routes[c*S_PER_CONN+r].active; }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t r = 0; r < S_PER_CONN; ++r) if (active[r]) mux_down(x, NULL, &values[r], PEER_CLOSED);
}
/* One network frame for a random domain on one of connection c's routes:
 * a credit request, the shard's grant pass, then the frame itself. */
static void stress_deliver(IoShard *x, uint32_t c, uint64_t *rng) {
    ServerPeerBridge *b = x->bridge; const ServerPeerRoute *v = &stress.routes[c*S_PER_CONN+rng_next(rng)%S_PER_CONN];
    Endpoint *e = &b->endpoints[rng_next(rng) % S_DOMAINS];
    uint8_t request[8] = {CREDIT_REQUEST, 0, 0, 0, 1, 0, 0, 0}, data[8] = {0};
    PeerFrame f = {.type = PEER_CREDIT, .source = v->remote.domain, .source_boot = v->remote.generation,
        .target = e->id, .target_boot = e->boot, .payload = request, .payload_bytes = sizeof request};
    (void)mux_credit(x, NULL, v, &f);
    credits(x);
    f.type = PEER_SEND; f.payload = data;
    if (mux_frame(x, NULL, v, &f) == PEER_OK) stress.frames[x->index]++;
}
static void *stress_shard(void *arg) {
    IoShard *x = arg; ServerPeerBridge *b = x->bridge; uint64_t rng = 12345+x->index;
    while (!LOAD(&stress.control_done)) {
        struct timespec pause = {0, 20000}; nanosleep(&pause, NULL); /* leaves the lock to the domains */
        stress_consume(x); flows_clean(x); terminals(x); if (!x->index) local_routes(b);
        bool quiesce = LOAD(&stress.quiesce);
        for (uint32_t c = 0; c < S_CONNS; ++c) {
            if (LOAD(&stress.owner[c]) != x->index) continue;
            int *state = &stress.state[c];
            if (*state == C_NEW && !quiesce) { stress_up(x, c); *state = C_UP; stress.cycles[x->index]++; continue; }
            if (*state == C_UP && (quiesce || rng_next(&rng) % 64 == 0)) { stress_down(x, c); *state = C_DOWN; continue; }
            if (*state == C_UP) {
                stress_deliver(x, c, &rng);
                /* A connection may also have been fenced by a full queue or
                 * a domain's fail: retire it. */
                pthread_mutex_lock(&b->mu); bool fenced = b->routes[c*S_PER_CONN].active && b->routes[c*S_PER_CONN].fenced;
                pthread_mutex_unlock(&b->mu);
                if (fenced) { stress_down(x, c); *state = C_DOWN; }
                continue;
            }
            if (*state == C_DOWN && !quiesce && stress_retired(b, c)) {
                /* Retired on this shard: the next connection lands on another. */
                *state = C_NEW; stress.moves[x->index]++;
                STORE(&stress.owner[c], (x->index+1) % stress.shards);
            }
        }
    }
    return NULL;
}
static void stress_test(void) {
    const char *env = getenv("GOGO_BRIDGE_STRESS_MS"), *shards_env = getenv("GOGO_BRIDGE_STRESS_SHARDS");
    uint64_t ms = env ? strtoull(env, NULL, 10) : 1500; uint32_t shards = shards_env ? (uint32_t)strtoul(shards_env, NULL, 10) : 2;
    CHECK(shards >= 1 && shards <= S_SHARDS_MAX);
    ServerPeerBridge *b = fake_k(S_DOMAINS, S_NETWORK, 256, shards); memset(&stress, 0, sizeof stress); stress.b = b; stress.shards = shards;
    memset(delivered, 0, sizeof delivered); memset(cleaned_generation, 0, sizeof cleaned_generation); cleaned_count = 0;
    receive_checks_reuse = receive_checks_down = true;
    for (uint32_t c = 0; c < S_CONNS; ++c) { stress.owner[c] = c % shards; stress_up(&b->shard[c % shards], c); stress.state[c] = C_UP; }
    local_routes(b);
    pthread_t threads[S_DOMAINS], control[S_SHARDS_MAX];
    for (uint32_t i = 0; i < S_DOMAINS; ++i) CHECK(!pthread_create(&threads[i], NULL, stress_domain, (void *)(uintptr_t)i));
    for (uint32_t x = 0; x < shards; ++x) CHECK(!pthread_create(&control[x], NULL, stress_shard, &b->shard[x]));
    struct timespec run = {(time_t)(ms/1000), (long)(ms%1000)*1000000L}; nanosleep(&run, NULL);
    /* Quiesce: no new sends or connections; every shard takes its
     * connections down and the domains drain and clean until every charge
     * is back. */
    STORE(&stress.quiesce, true);
    for (uint64_t t0 = now_ms();;) {
        bool quiet = true;
        for (uint32_t c = 0; c < S_CONNS; ++c) if (!stress_retired(b, c)) quiet = false;
        for (uint32_t s = 0; s < b->capacity; ++s) if (LOAD(&b->routes[s].pending)) quiet = false;
        /* A retired route holds no granted RX buffer (terminals needs every
         * endpoint's pending at zero); the shards' own flow lists are left
         * to them and cleaned once they have stopped. */
        if (quiet) break;
        CHECK(now_ms()-t0 < 20000);
        struct timespec nap = {0, 1000000}; nanosleep(&nap, NULL);
    }
    STORE(&stress.control_done, true);
    for (uint32_t x = 0; x < shards; ++x) CHECK(!pthread_join(control[x], NULL));
    STORE(&stress.done, true);
    for (uint32_t i = 0; i < S_DOMAINS; ++i) CHECK(!pthread_join(threads[i], NULL));
    for (uint32_t x = 0; x < shards; ++x) { stress_consume(&b->shard[x]); flows_clean(&b->shard[x]); }
    uint64_t local = 0, network = 0, refused = 0, got = 0, received = 0, frames = 0, cycles = 0, moves = 0;
    for (uint32_t i = 0; i < S_DOMAINS; ++i) {
        Endpoint *e = &b->endpoints[i];
        local += stress.local_ok[i]; network += stress.network_ok[i]; refused += stress.seen_refused[i];
        got += delivered[i]; received += stress.received[i];
        CHECK(!e->hot.tx_pending);
        for (uint32_t s = 0; s < b->capacity; ++s) CHECK(!e->pending[s]);
        ServerInboxStats st; server_inbox_stats(e->rx, &st); CHECK(!st.used_items);
    }
    for (uint32_t x = 0; x < shards; ++x) {
        ServerInboxStats st; server_inbox_stats(b->shard[x].commands, &st); CHECK(!st.used_items);
        frames += stress.frames[x]; cycles += stress.cycles[x]; moves += stress.moves[x];
    }
    CHECK(local > 0 && network > 0 && got > 0 && received <= frames && got-received <= local && cleaned_count > 0 && cycles > 0);
    if (shards > 1) CHECK(moves > 0 && received > 0);
    words_match(b);
    printf("peer bridge: stress %llu ms, %u I/O shards: %llu local + %llu network sends, %llu network frames delivered of %llu, "
        "%llu refused after DOWN, %llu connection cycles (%llu moved shard), %llu terminals\n", (unsigned long long)ms, shards,
        (unsigned long long)local, (unsigned long long)network, (unsigned long long)received, (unsigned long long)frames,
        (unsigned long long)refused, (unsigned long long)cycles, (unsigned long long)moves, (unsigned long long)cleaned_count);
    receive_checks_reuse = receive_checks_down = false; fake_free(b);
}
int main(void) {
    stale_token_test(); puts("peer bridge: stale or reused route slot tokens refused PASS");
    local_token_test(); puts("peer bridge: local pair tokens bound to owner and incarnation PASS");
    lists_test(); puts("peer bridge: active, retiring, failing and flow lists follow their flags PASS");
    flow_index_test(); puts("peer bridge: indexed egress/ingress lookups through fill, collisions and frees PASS");
    event_order_test(); puts("peer bridge: words stored before UP/DOWN events, one connection fence closes all its routes PASS");
    charge_first_test(); puts("peer bridge: reservations charged before the word check PASS");
    new_pair_test(); puts("peer bridge: valid but not installed record forces a sync and is delivered PASS");
    credit_blocked_test(); puts("peer bridge: credit_blocked before the retry, cleared by the releasing worker PASS");
    retiring_pair_test(); puts("peer bridge: a retiring pair's idle receiver is woken to finish cleaning PASS");
    credit_blocked_shards_test(); puts("peer bridge: a worker wakes every shard whose credit_blocked is set PASS");
    io_unlocked_test(); puts("peer bridge: the I/O side's per-frame path takes no bridge lock PASS");
    probe_test(); puts("peer bridge: the I/O probe is acknowledged by the slowest shard PASS");
    stress_test(); puts("peer bridge: fence, down, reuse and shard moves under 16 sending domains and I/O shards PASS");
    return 0;
}
