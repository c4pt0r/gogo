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
static PeerResult stub_cleaned(void *b, const ServerPeerRouteToken *t);
static void event_hook(void *b, const void *event);
static void credit_hook(void *b);
static void live_hook(void *b, uint32_t slot);
#define BRIDGE_ROUTE_UP(e, spec, token) stub_route_up((e), (spec), (token))
#define BRIDGE_ROUTE_DOWN(e, token) stub_route_down((e), (token))
#define BRIDGE_RECEIVE(e, token, frame) stub_receive((e), (token), (frame))
#define BRIDGE_LATE(e) stub_late(e)
#define BRIDGE_MUX_CLEANED(b, token) stub_cleaned((b), (token))
#define BRIDGE_EVENT_HOOK(b, event) event_hook((b), (event))
#define BRIDGE_CREDIT_HOOK(b) credit_hook(b)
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
static ServerPeerBridge *fake_n(uint32_t count, uint32_t network, uint32_t items) {
    CHECK(sizeof(ServerPeerConfig)+4096 < sizeof host_blob);
    ServerPeerBridge *b = calloc(1, sizeof *b); CHECK(b);
    CHECK(!pthread_mutex_init(&b->mu, NULL));
    b->host = (ServerPeerHost *)(void *)host_blob;
    b->budget.bridge_tx_items = items; b->budget.bridge_tx_bytes = 1u << 22; b->budget.domain_rx_bytes = 1u << 22;
    b->count = count; b->network_capacity = network; b->capacity = network+count*(count-1);
    b->routes = calloc(b->capacity, sizeof *b->routes); b->endpoints = endpoints_alloc(count);
    b->peer_conns = CONNS; b->conn_capacity = CONNS+count*(count-1)/2;
    b->route_words = calloc(b->capacity, sizeof *b->route_words); b->conn_words = calloc(b->conn_capacity, sizeof *b->conn_words);
    b->endpoint_words = calloc(count, sizeof *b->endpoint_words);
    flow_table_init(&b->egress_table);
    b->terminal_work = calloc(network, sizeof *b->terminal_work); b->io_scratch = calloc(count*FLOW_SLOTS, sizeof *b->io_scratch);
    CHECK(b->routes && b->endpoints && b->terminal_work && b->io_scratch && b->route_words && b->conn_words && b->endpoint_words);
    CHECK(list_init(&b->active, b->capacity) && list_init(&b->retiring, b->capacity) && list_init(&b->failing, network) &&
        list_init(&b->egress_used, FLOW_SLOTS) && list_init(&b->ingress_used, count*FLOW_SLOTS));
    uint32_t slot = network;
    for (uint32_t i = 0; i < count; ++i) for (uint32_t j = i+1; j < count; ++j, slot += 2) {
        b->routes[slot] = (SharedRoute){.local=true, .owner=i, .target=j, .reverse=slot+1};
        b->routes[slot+1] = (SharedRoute){.local=true, .owner=j, .target=i, .reverse=slot};
    }
    ServerInboxLimits limits = {.generation = 1, .max_items = items, .max_bytes = 1u << 22,
        .max_payload = sizeof(Record)+PEER_FRAME_MAX, .max_producers = count,
        .max_channels = FLOW_SLOTS, .channel_items = items, .channel_bytes = 1u << 21};
    CHECK(server_inbox_new(&limits, NULL, &b->commands) == SERVER_OK);
    for (uint32_t i = 0; i < count; ++i) {
        Endpoint *e = &b->endpoints[i]; e->bridge = b; e->id = i+1; e->index = i;
        e->online = e->attached = true; e->boot = 100+i; b->endpoint_words[i] = e->boot;
        e->dispatch = (PeerDispatch *)(void *)e; /* never dereferenced: the stubs replace it */
        e->cleaned = calloc(b->capacity, sizeof *e->cleaned); e->pending = calloc(b->capacity, sizeof *e->pending);
        e->routes = calloc(b->capacity, sizeof *e->routes); e->ingress = calloc(FLOW_SLOTS, sizeof *e->ingress);
        e->sync_scratch = calloc(b->capacity, sizeof *e->sync_scratch);
        e->ingress_table = malloc(sizeof *e->ingress_table); e->ingress_home = calloc(FLOW_SLOTS, sizeof *e->ingress_home);
        CHECK(e->ingress_table && e->ingress_home); flow_table_init(e->ingress_table);
        CHECK(e->cleaned && e->pending && e->routes && e->ingress && e->sync_scratch && list_init(&e->installed, b->capacity));
        limits.max_producers = 1;
        CHECK(server_inbox_new(&limits, NULL, &e->rx) == SERVER_OK);
        CHECK(server_producer_new(e->rx, 1, &e->rx_producer) == SERVER_OK);
        CHECK(server_producer_new(b->commands, 1, &e->tx_producer) == SERVER_OK);
    }
    return b;
}
static ServerPeerBridge *fake(void) { return fake_n(DOMAINS, NETWORK, 64); }
static void fake_free(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < b->count; ++i) {
        Endpoint *e = &b->endpoints[i];
        server_producer_free(e->rx_producer); server_producer_free(e->tx_producer); server_inbox_free(e->rx);
        free(e->cleaned); free(e->pending); free(e->routes); free(e->ingress); free(e->sync_scratch); list_free(&e->installed);
        free(e->ingress_table); free(e->ingress_home);
    }
    list_free(&b->active); list_free(&b->retiring); list_free(&b->failing); list_free(&b->egress_used); list_free(&b->ingress_used);
    free(b->terminal_work); free(b->io_scratch); free(b->route_words); free(b->conn_words); free(b->endpoint_words);
    server_inbox_free(b->commands); free(b->routes); free(b->endpoints);
    pthread_mutex_destroy(&b->mu); free(b);
}

/* ---- stubs and hooks ---- */
static PeerResult stub_route_up(void *e, const PeerRouteSpec *spec, PeerRouteToken *token) {
    *token = (PeerRouteToken){spec->transport_slot, spec->transport_generation};
    return ready(e, spec) ? PEER_OK : PEER_AUTH; /* as peer_dispatch_route_up */
}
static PeerResult stub_route_down(void *e, PeerRouteToken token) { (void)e; (void)token; return PEER_OK; }
static uint64_t delivered[MAX_DOMAINS]; /* per endpoint, written by its owner */
static bool receive_checks_reuse;
static PeerResult stub_receive(void *ctx, PeerRouteToken token, const PeerFrame *f) {
    Endpoint *e = ctx; ServerPeerBridge *b = e->bridge; (void)f;
    if (receive_checks_reuse) {
        /* A slot is never reused while a record of it is being delivered. */
        pthread_mutex_lock(&b->mu); CHECK(b->routes[token.slot].value.token.generation == token.generation);
        pthread_mutex_unlock(&b->mu);
    }
    delivered[e->index]++; return PEER_OK;
}
static uint64_t stub_late(void *e) { (void)e; return 0; }
/* Terminals are reported exactly once: a (slot, generation) is cleaned once. */
static uint64_t cleaned_generation[NETWORK*4];
static uint64_t cleaned_count;
static PeerResult stub_cleaned(void *bp, const ServerPeerRouteToken *t) {
    (void)bp; CHECK(t->slot < NETWORK*4 && cleaned_generation[t->slot] < t->generation);
    cleaned_generation[t->slot] = t->generation; cleaned_count++; return PEER_OK;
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
static void credit_hook(void *bp) {
    ServerPeerBridge *b = bp; credit_hooks++;
    CHECK(LOAD(&b->credit_blocked)); /* stored before the retry */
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
        if (i < b->network_capacity) CHECK(s->fail_requested == (b->failing.pos[i] != 0));
    }
    for (uint32_t k = 0; k < b->active.count; ++k) CHECK(b->active.pos[b->active.at[k]] == k+1);
    for (uint32_t i = 0; i < FLOW_SLOTS; ++i) CHECK(b->egress[i].used == (b->egress_used.pos[i] != 0));
    for (uint32_t d = 0; d < b->count; ++d) {
        Endpoint *e = &b->endpoints[d];
        for (uint32_t i = 0; i < FLOW_SLOTS; ++i) CHECK(e->ingress[i].used == (b->ingress_used.pos[d*FLOW_SLOTS+i] != 0));
        for (uint32_t i = 0; i < b->capacity; ++i) CHECK(e->routes[i].active == (e->installed.pos[i] != 0));
    }
    words_match(b);
}
static void lists_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    ServerPeerRoute r3 = remote_route(3, 1, 0x21, 1), r5 = remote_route(5, 1, 0x21, 2);
    CHECK(mux_up(b, NULL, &r3) == PEER_OK && mux_up(b, NULL, &r5) == PEER_OK); lists_match(b);
    CHECK(b->active.count == 2);
    /* A worker fails the connection: one slot is queued for terminals(), all
     * routes of the connection are fenced. */
    PeerRouteSpec spec = route_spec(&r3); fail(e, &spec, PEER_CLOSED); lists_match(b);
    CHECK(b->failing.count == 1 && b->routes[3].fenced && b->routes[5].fenced);
    terminals(b); lists_match(b); /* no mux here: the request is taken once */
    CHECK(!b->failing.count && !b->routes[3].fail_requested);
    mux_down(b, NULL, &r3, PEER_CLOSED); mux_down(b, NULL, &r5, PEER_CLOSED); lists_match(b);
    CHECK(!b->active.count && b->retiring.count == 2);
    /* Flows: created ones are listed, dead ones are cleaned and unlisted. */
    Ingress *in = ingress(e, &r3.token, e->boot, true); Egress *out = egress(b, e, &r5.token, e->boot, true);
    CHECK(in && out && b->ingress_used.count == 1 && b->egress_used.count == 1); lists_match(b);
    flows_clean(b); lists_match(b); CHECK(!b->ingress_used.count && !b->egress_used.count);
    /* Many flows freed in one pass, from the middle of the list. */
    ServerPeerRoute live = remote_route_on(6, 1, 0x22, 3, 1, 1); CHECK(mux_up(b, NULL, &live) == PEER_OK);
    for (uint32_t i = 0; i < 8; ++i) {
        ServerPeerRouteToken t = {i < 4 ? 6 : 3, i < 4 ? 1 : 1, id128(i < 4 ? 0x22 : 0x21)};
        Ingress *f = ingress(&b->endpoints[i%2], &t, b->endpoints[i%2].boot, true); CHECK(f);
        f->token.generation = i < 4 ? 1 : 100+i; /* the dead ones never match a route */
    }
    lists_match(b); CHECK(b->ingress_used.count == 6); /* one live flow per endpoint */
    flows_clean(b); lists_match(b); CHECK(b->ingress_used.count == 2);
    fake_free(b);
}
/* 1.3b: flow lookups by index. Fill every egress and ingress slot with
 * keys that share index buckets, free them in a scrambled order with
 * lookups in between: each lookup finds exactly its own flow, a full table
 * refuses creation, freed slots are reused. */
static void flow_index_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    for (int round = 0; round < 3; ++round) {
        Egress *out[FLOW_SLOTS]; Ingress *in[FLOW_SLOTS];
        for (uint32_t i = 0; i < FLOW_SLOTS; ++i) {
            ServerPeerRouteToken t = {i % 7, 1+i/7, id128((uint8_t)(i % 3))};
            out[i] = egress(b, e, &t, 5, true); in[i] = ingress(e, &t, 5, true);
            CHECK(out[i] && in[i] && egress(b, e, &t, 5, false) == out[i] && ingress(e, &t, 5, false) == in[i]);
            CHECK(!egress(b, &b->endpoints[1], &t, 5, false) && !ingress(e, &t, 6, false));
        }
        ServerPeerRouteToken extra = {99, 1, id128(9)};
        CHECK(!egress(b, e, &extra, 5, true) && !ingress(e, &extra, 5, true)); lists_match(b);
        for (uint32_t n = 0; n < FLOW_SLOTS; ++n) {
            uint32_t i = (n*97+(uint32_t)round*31) % FLOW_SLOTS; /* 97 is odd: a permutation */
            egress_free(b, out[i]); ingress_free(e, in[i]); out[i] = NULL; in[i] = NULL;
            for (uint32_t j = 0; j < FLOW_SLOTS; j += 13) {
                ServerPeerRouteToken t = {j % 7, 1+j/7, id128((uint8_t)(j % 3))};
                CHECK(egress(b, e, &t, 5, false) == out[j] && ingress(e, &t, 5, false) == in[j]);
            }
        }
        CHECK(!b->egress_used.count && !b->ingress_used.count); lists_match(b);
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
    CHECK(mux_up(b, NULL, &a) == PEER_OK && mux_up(b, NULL, &z) == PEER_OK);
    bind_all(b); words_match(b);
    PeerRouteSpec sa = route_spec(&a), sz = route_spec(&z);
    CHECK(ready(e, &sa) && ready(e, &sz) && ready(&b->endpoints[1], &sz));
    /* One fence closes both routes before the first DOWN (connection word). */
    fail(e, &sa, PEER_CLOSED);
    CHECK(!ready(e, &sz) && send_one(e, &sz) == PEER_CLOSED && send_one(&b->endpoints[1], &sz) == PEER_CLOSED);
    /* A route that comes up on the fenced connection comes up fenced. */
    ServerPeerRoute late = remote_route_on(3, 1, 0x31, 3, 2, 4); CHECK(mux_up(b, NULL, &late) == PEER_CLOSED);
    words_match(b);
    /* A domain going down on a live connection: its word before its DOWN. */
    ServerPeerRoute c = remote_route_on(4, 1, 0x32, 1, 3, 9); CHECK(mux_up(b, NULL, &c) == PEER_OK); bind_all(b);
    PeerRouteSpec sc = route_spec(&c); CHECK(ready(e, &sc));
    mux_down(b, NULL, &c, PEER_CLOSED); CHECK(!ready(e, &sc)); words_match(b);
    /* A newer connection on the same index: the old one's routes stay closed. */
    ServerPeerRoute d = remote_route_on(5, 1, 0x33, 2, 3, 10); CHECK(mux_up(b, NULL, &d) == PEER_OK); bind_all(b);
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
    ServerPeerBridge *b = fake_n(DOMAINS, NETWORK, 2); Endpoint *e = &b->endpoints[0];
    ServerPeerRoute a = remote_route(3, 1, 0x51, 1); route_install(b, &a);
    ServerTag tag = {.session_slot = SERVER_NO_SESSION, .channel = 77, .channel_generation = 1,
        .source_generation = 1, .target_generation = e->boot};
    ServerMessage *held[2];
    for (int i = 0; i < 2; ++i) CHECK(server_message_reserve(e->rx_producer, &tag, sizeof(Record)+8, &held[i]) == SERVER_OK);
    Ingress *in = ingress(e, &a.token, e->boot, true); CHECK(in); in->pending = 1;
    credit_hold = held[0]; credit_hooks = 0;
    credits(b);
    CHECK(credit_hooks == 1 && in->granted == 1 && e->pending[3] == 1);
    /* Still full: the flag stays set until a worker releases RX storage. */
    in->pending = 1; credits(b);
    CHECK(credit_hooks == 2 && in->granted == 1 && LOAD(&b->credit_blocked));
    Record stale = {.token = {3, 99, id128(0x51)}, .reserved_slot = UINT32_MAX, .target_boot = e->boot};
    memcpy(server_message_buffer(held[1]), &stale, sizeof stale); ADD(&e->pending[3], 1);
    CHECK(server_message_publish(held[1]) == SERVER_OK);
    server_inbox_ack(b->commands); CHECK(!fd_readable(server_inbox_fd(b->commands)));
    server_peer_bridge_drain(b, 0);
    CHECK(!LOAD(&b->credit_blocked) && fd_readable(server_inbox_fd(b->commands)) && e->pending[3] == 1);
    in->pending = 0; flows_clean(b); /* the route is still live: the granted buffer stays */
    pthread_mutex_lock(&b->mu); fence_locked(b, 3, PEER_CLOSED); pthread_mutex_unlock(&b->mu);
    flows_clean(b); CHECK(!e->pending[3] && !b->ingress_used.count);
    fake_free(b);
}

/* Fence under load (design §6.5): 16 domains send on their local pair and
 * on network routes, and drain, while a control thread fences, downs,
 * cleans and reuses connections, and local pairs are fenced and re-paired.
 * Checked: a domain that has seen DOWN for a session never gets a send
 * accepted on it; a slot is never reused while one of its records is being
 * delivered; every terminal is cleaned once; all charges return to zero.
 * Meant for TSan. */
enum { S_DOMAINS = 16, S_CONNS = 4, S_PER_CONN = 4, S_NETWORK = S_CONNS*S_PER_CONN };
typedef struct Stress {
    ServerPeerBridge *b;
    bool quiesce, done; /* atomic */
    uint64_t local_ok[S_DOMAINS], network_ok[S_DOMAINS], seen_refused[S_DOMAINS];
} Stress;
static Stress stress;
static uint64_t rng_next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }
static uint32_t pair_slot(ServerPeerBridge *b, uint32_t owner, uint32_t target) {
    for (uint32_t s = b->network_capacity; s < b->capacity; ++s)
        if (b->routes[s].owner == owner && b->routes[s].target == target) return s;
    abort();
}
static void *stress_domain(void *arg) {
    uint32_t i = (uint32_t)(uintptr_t)arg; ServerPeerBridge *b = stress.b; Endpoint *e = &b->endpoints[i];
    uint32_t mine = pair_slot(b, i, i^1u); uint64_t rng = 0x9E3779B97F4A7C15ull*(i+1), cursor = 0;
    Peer128 down[256]; uint32_t downs = 0;
    while (!LOAD(&stress.done)) {
        server_peer_bridge_drain(b, i);
        /* Watch the journal like a program would (under the lock). */
        pthread_mutex_lock(&b->mu);
        if (b->event_sequence-cursor > EVENT_CAPACITY) cursor = b->event_sequence;
        while (cursor < b->event_sequence) {
            BridgeEvent *ev = &b->events[++cursor % EVENT_CAPACITY];
            if (ev->kind == EVENT_DOWN && !ev->domain.local) down[downs++ % 256] = ev->session;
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
            PeerRouteSpec spec = o->spec; bool seen = false;
            for (uint32_t k = 0; k < downs && k < 256; ++k) if (peer128_equal(&down[k], &spec.session)) seen = true;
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
static void stress_consume(ServerPeerBridge *b) {
    ServerMessage *m = server_inbox_take(b->commands, DRAIN_ITEMS, b->budget.bridge_tx_bytes);
    while (m) { ServerMessage *next = server_message_next(m); outgoing_release(b, m); m = next; }
}
static bool stress_retired(ServerPeerBridge *b, uint32_t c) {
    pthread_mutex_lock(&b->mu); bool done = true;
    for (uint32_t r = 0; r < S_PER_CONN; ++r) if (b->routes[c*S_PER_CONN+r].retiring || b->routes[c*S_PER_CONN+r].active) done = false;
    pthread_mutex_unlock(&b->mu); return done;
}
static void stress_up(ServerPeerBridge *b, uint32_t c, uint64_t conn, uint64_t *generations) {
    for (uint32_t r = 0; r < S_PER_CONN; ++r) {
        uint32_t slot = c*S_PER_CONN+r; Peer128 session = conn_session(c, conn);
        ServerPeerRoute v = {.token = {slot, ++generations[slot], session}};
        v.connection.token = (ServerPeerToken){c, conn, session}; v.connection.negotiated.max_frame = PEER_FRAME_MAX;
        v.remote = (PeerDomain){id128(9), id128(10), 1000+slot, conn};
        /* A full queue may fence the connection between two ups: the later
         * routes then come up fenced, as in the mux. */
        PeerResult up = mux_up(b, NULL, &v); CHECK(up == PEER_OK || up == PEER_CLOSED);
    }
}
static void stress_down(ServerPeerBridge *b, uint32_t c) {
    pthread_mutex_lock(&b->mu); ServerPeerRoute values[S_PER_CONN]; bool active[S_PER_CONN];
    if (b->routes[c*S_PER_CONN].active) (void)fence_locked(b, c*S_PER_CONN, PEER_CLOSED);
    for (uint32_t r = 0; r < S_PER_CONN; ++r) { values[r] = b->routes[c*S_PER_CONN+r].value; active[r] = b->routes[c*S_PER_CONN+r].active; }
    pthread_mutex_unlock(&b->mu);
    for (uint32_t r = 0; r < S_PER_CONN; ++r) if (active[r]) mux_down(b, NULL, &values[r], PEER_CLOSED);
}
static void stress_test(void) {
    const char *env = getenv("GOGO_BRIDGE_STRESS_MS"); uint64_t ms = env ? strtoull(env, NULL, 10) : 1500;
    ServerPeerBridge *b = fake_n(S_DOMAINS, S_NETWORK, 256); memset(&stress, 0, sizeof stress); stress.b = b;
    memset(delivered, 0, sizeof delivered); memset(cleaned_generation, 0, sizeof cleaned_generation); cleaned_count = 0;
    receive_checks_reuse = true;
    uint64_t conn[S_CONNS], generations[S_NETWORK] = {0}; enum { UP, DOWN } state[S_CONNS];
    for (uint32_t c = 0; c < S_CONNS; ++c) { conn[c] = 1; stress_up(b, c, conn[c], generations); state[c] = UP; }
    local_routes(b);
    pthread_t threads[S_DOMAINS];
    for (uint32_t i = 0; i < S_DOMAINS; ++i) CHECK(!pthread_create(&threads[i], NULL, stress_domain, (void *)(uintptr_t)i));
    uint64_t rng = 12345, start = now_ms(), cycles = 0;
    while (now_ms()-start < ms) {
        struct timespec pause = {0, 20000}; nanosleep(&pause, NULL); /* leaves the lock to the domains */
        stress_consume(b); terminals(b); local_routes(b);
        uint32_t c = (uint32_t)(rng_next(&rng) % S_CONNS);
        if (state[c] == UP && rng_next(&rng) % 64 == 0) { stress_down(b, c); state[c] = DOWN; }
        else if (state[c] == DOWN && stress_retired(b, c)) { stress_up(b, c, ++conn[c], generations); state[c] = UP; cycles++; }
        else if (state[c] == UP) {
            /* A connection may also have been fenced by a full queue: retire it. */
            pthread_mutex_lock(&b->mu); bool fenced = b->routes[c*S_PER_CONN].active && b->routes[c*S_PER_CONN].fenced;
            pthread_mutex_unlock(&b->mu);
            if (fenced) { stress_down(b, c); state[c] = DOWN; }
        }
    }
    /* Quiesce: no new sends; take every connection down and let the
     * domains drain and clean until every charge is back. */
    STORE(&stress.quiesce, true);
    for (uint32_t c = 0; c < S_CONNS; ++c) if (state[c] == UP) stress_down(b, c);
    for (uint64_t t0 = now_ms();;) {
        stress_consume(b); terminals(b); local_routes(b);
        bool quiet = true;
        for (uint32_t c = 0; c < S_CONNS; ++c) if (!stress_retired(b, c)) quiet = false;
        for (uint32_t s = 0; s < b->capacity; ++s) if (LOAD(&b->routes[s].pending)) quiet = false;
        if (quiet) break;
        CHECK(now_ms()-t0 < 20000);
        struct timespec nap = {0, 1000000}; nanosleep(&nap, NULL);
    }
    STORE(&stress.done, true);
    for (uint32_t i = 0; i < S_DOMAINS; ++i) CHECK(!pthread_join(threads[i], NULL));
    stress_consume(b);
    uint64_t local = 0, network = 0, refused = 0, got = 0;
    for (uint32_t i = 0; i < S_DOMAINS; ++i) {
        Endpoint *e = &b->endpoints[i];
        local += stress.local_ok[i]; network += stress.network_ok[i]; refused += stress.seen_refused[i]; got += delivered[i];
        CHECK(!e->hot.tx_pending);
        for (uint32_t s = 0; s < b->capacity; ++s) CHECK(!e->pending[s]);
        ServerInboxStats st; server_inbox_stats(e->rx, &st); CHECK(!st.used_items);
    }
    ServerInboxStats st; server_inbox_stats(b->commands, &st); CHECK(!st.used_items);
    CHECK(local > 0 && network > 0 && got > 0 && got <= local && cleaned_count > 0 && cycles > 0);
    words_match(b);
    printf("peer bridge: stress %llu ms: %llu local + %llu network sends, %llu delivered, %llu refused after DOWN, "
        "%llu connection cycles, %llu terminals\n", (unsigned long long)ms, (unsigned long long)local,
        (unsigned long long)network, (unsigned long long)got, (unsigned long long)refused, (unsigned long long)cycles,
        (unsigned long long)cleaned_count);
    receive_checks_reuse = false; fake_free(b);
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
    stress_test(); puts("peer bridge: fence, down and reuse under 16 sending domains PASS");
    return 0;
}
