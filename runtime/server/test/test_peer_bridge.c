/* White-box tests of the bridge's route admission (ready/reserve/publish/
 * fail) on a hand-built route table: no I/O thread, no VM. The production
 * file is compiled into this test unit so its static helpers are reachable. */
#include "../peer_bridge_posix.c"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x); abort(); } } while (0)

enum { NETWORK = 8, DOMAINS = 2 };
static Peer128 id128(uint8_t n) { Peer128 p; memset(p.bytes, n, sizeof p.bytes); return p; }
static ServerPeerBridge *fake(void) {
    ServerPeerBridge *b = calloc(1, sizeof *b); CHECK(b);
    CHECK(!pthread_mutex_init(&b->mu, NULL));
    b->budget.bridge_tx_items = 64; b->budget.bridge_tx_bytes = 1u << 20;
    b->count = DOMAINS; b->network_capacity = NETWORK; b->capacity = NETWORK+DOMAINS*(DOMAINS-1);
    b->routes = calloc(b->capacity, sizeof *b->routes); b->endpoints = calloc(DOMAINS, sizeof *b->endpoints);
    flow_table_init(&b->egress_table);
    b->terminal_work = calloc(NETWORK, sizeof *b->terminal_work); b->io_scratch = calloc(DOMAINS*FLOW_SLOTS, sizeof *b->io_scratch);
    CHECK(b->routes && b->endpoints && b->terminal_work && b->io_scratch);
    CHECK(list_init(&b->active, b->capacity) && list_init(&b->retiring, b->capacity) && list_init(&b->failing, NETWORK) &&
        list_init(&b->egress_used, FLOW_SLOTS) && list_init(&b->ingress_used, DOMAINS*FLOW_SLOTS));
    b->routes[NETWORK] = (SharedRoute){.local=true, .owner=0, .target=1, .reverse=NETWORK+1};
    b->routes[NETWORK+1] = (SharedRoute){.local=true, .owner=1, .target=0, .reverse=NETWORK};
    ServerInboxLimits limits = {.generation = 1, .max_items = 64, .max_bytes = 1u << 20,
        .max_payload = sizeof(Record)+PEER_FRAME_MAX, .max_producers = DOMAINS,
        .max_channels = FLOW_SLOTS, .channel_items = 16, .channel_bytes = 1u << 19};
    CHECK(server_inbox_new(&limits, NULL, &b->commands) == SERVER_OK);
    for (uint32_t i = 0; i < DOMAINS; ++i) {
        Endpoint *e = &b->endpoints[i]; e->bridge = b; e->id = i+1; e->index = i;
        e->online = e->attached = true; e->boot = 100+i;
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
static void fake_free(ServerPeerBridge *b) {
    for (uint32_t i = 0; i < DOMAINS; ++i) {
        Endpoint *e = &b->endpoints[i];
        server_producer_free(e->rx_producer); server_producer_free(e->tx_producer); server_inbox_free(e->rx);
        free(e->cleaned); free(e->pending); free(e->routes); free(e->ingress); free(e->sync_scratch); list_free(&e->installed);
        free(e->ingress_table); free(e->ingress_home);
    }
    list_free(&b->active); list_free(&b->retiring); list_free(&b->failing); list_free(&b->egress_used); list_free(&b->ingress_used);
    free(b->terminal_work); free(b->io_scratch);
    server_inbox_free(b->commands); free(b->routes); free(b->endpoints);
    pthread_mutex_destroy(&b->mu); free(b);
}
/* A network route at slot for a remote domain on one connection. */
static ServerPeerRoute remote_route(uint32_t slot, uint64_t generation, uint8_t session, uint32_t domain) {
    ServerPeerRoute r = {.token = {slot, generation, id128(session)}};
    r.connection.token = (ServerPeerToken){0, 7, id128(session)};
    r.connection.negotiated.max_frame = PEER_FRAME_MAX;
    r.remote = (PeerDomain){id128(9), id128(10), domain, 55};
    return r;
}
static void route_install(ServerPeerBridge *b, const ServerPeerRoute *value) {
    b->routes[value->token.slot] = (SharedRoute){.value = *value}; set_active(b, &b->routes[value->token.slot], true);
}
static void local_pair_up(ServerPeerBridge *b, uint64_t generation) {
    for (uint32_t i = NETWORK; i < NETWORK+2; ++i) {
        SharedRoute *r = &b->routes[i]; Peer128 session = id128((uint8_t)(0x40+generation));
        r->value = (ServerPeerRoute){.token = {i, generation, session}};
        r->value.connection.token = (ServerPeerToken){UINT32_MAX, generation, session};
        r->value.connection.negotiated.max_frame = PEER_FRAME_MAX;
        r->value.remote = (PeerDomain){id128(1), id128(2), b->endpoints[r->target].id, b->endpoints[r->target].boot};
        set_active(b, r, true); r->fenced = false; r->source_boot = b->endpoints[r->owner].boot;
    }
}

/* 1.1: the spec's slot/generation is a lookup key, never authority. */
static void stale_token_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e = &b->endpoints[0];
    ServerPeerRoute a = remote_route(3, 5, 0x11, 1), other = remote_route(4, 2, 0x11, 2);
    route_install(b, &a); route_install(b, &other);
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
    CHECK(b->routes[3].pending == 1 && e->tx_pending == 1);
    ServerPeerRoute reused = remote_route(3, 6, 0x12, 1);
    pthread_mutex_lock(&b->mu); size_t pending = b->routes[3].pending; route_install(b, &reused);
    b->routes[3].pending = pending; pthread_mutex_unlock(&b->mu);
    CHECK(!ready(e, &spec));
    PeerReservation r; CHECK(reserve(e, &spec, 64, &r) == PEER_CLOSED);
    PeerFrame f = {.type = PEER_SEND, .source = e->id, .source_boot = e->boot, .target = 1, .target_boot = 55,
        .payload = held.data, .payload_bytes = 8};
    CHECK(publish(e, &spec, &held, &f) == PEER_CLOSED);
    CHECK(b->routes[3].pending == 0 && e->tx_pending == 0);
    fail(e, &spec, PEER_CLOSED);
    CHECK(!b->routes[3].fenced && !b->routes[3].fail_requested);
    PeerRouteSpec fresh = route_spec(&reused); CHECK(ready(e, &fresh));
    /* Only the current incarnation can fence. */
    fail(e, &fresh, PEER_CLOSED); CHECK(b->routes[3].fenced && b->routes[3].fail_requested && !ready(e, &fresh));
    fake_free(b);
}
/* 1.1 for local pairs: a pair's spec is valid only from its owner, and a
 * re-paired slot (new generation, new session) refuses the old spec. */
static void local_token_test(void) {
    ServerPeerBridge *b = fake(); Endpoint *e0 = &b->endpoints[0], *e1 = &b->endpoints[1];
    local_pair_up(b, 1);
    PeerRouteSpec s0 = route_spec(&b->routes[NETWORK].value), s1 = route_spec(&b->routes[NETWORK+1].value);
    CHECK(ready(e0, &s0) && ready(e1, &s1));
    CHECK(!ready(e1, &s0) && !ready(e0, &s1)); /* not the owner */
    /* The target restarts: the pair is stale until it is re-paired. */
    e1->boot++; CHECK(!ready(e0, &s0));
    local_pair_up(b, 2); CHECK(!ready(e0, &s0));
    PeerRouteSpec n0 = route_spec(&b->routes[NETWORK].value); CHECK(ready(e0, &n0));
    PeerReservation r; CHECK(reserve(e0, &n0, 16, &r) == PEER_OK);
    CHECK(b->routes[NETWORK].pending == 1 && e1->pending[NETWORK+1] == 1);
    cancel(e0, &r); CHECK(!b->routes[NETWORK].pending && !e1->pending[NETWORK+1]);
    fake_free(b);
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
    ServerPeerRoute live = remote_route(6, 1, 0x22, 3); CHECK(mux_up(b, NULL, &live) == PEER_OK);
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
int main(void) {
    stale_token_test(); puts("peer bridge: stale or reused route slot tokens refused PASS");
    local_token_test(); puts("peer bridge: local pair tokens bound to owner and incarnation PASS");
    lists_test(); puts("peer bridge: active, retiring, failing and flow lists follow their flags PASS");
    flow_index_test(); puts("peer bridge: indexed egress/ingress lookups through fill, collisions and frees PASS");
    return 0;
}
