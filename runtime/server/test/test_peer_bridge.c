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
    CHECK(b->routes && b->endpoints);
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
        e->routes = calloc(b->capacity, sizeof *e->routes);
        CHECK(e->cleaned && e->pending && e->routes);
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
        free(e->cleaned); free(e->pending); free(e->routes);
    }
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
    b->routes[value->token.slot] = (SharedRoute){.value = *value, .active = true};
}
static void local_pair_up(ServerPeerBridge *b, uint64_t generation) {
    for (uint32_t i = NETWORK; i < NETWORK+2; ++i) {
        SharedRoute *r = &b->routes[i]; Peer128 session = id128((uint8_t)(0x40+generation));
        r->value = (ServerPeerRoute){.token = {i, generation, session}};
        r->value.connection.token = (ServerPeerToken){UINT32_MAX, generation, session};
        r->value.connection.negotiated.max_frame = PEER_FRAME_MAX;
        r->value.remote = (PeerDomain){id128(1), id128(2), b->endpoints[r->target].id, b->endpoints[r->target].boot};
        r->active = true; r->fenced = false; r->source_boot = b->endpoints[r->owner].boot;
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

int main(void) {
    stale_token_test(); puts("peer bridge: stale or reused route slot tokens refused PASS");
    local_token_test(); puts("peer bridge: local pair tokens bound to owner and incarnation PASS");
    return 0;
}
