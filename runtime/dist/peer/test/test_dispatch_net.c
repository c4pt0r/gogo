/* Real compiled gogo Actors over authenticated sessions and fragmented TCP.
 * The bounded transport adapter below is test controller glue, not the
 * unfinished production server listener/domain-mux integration. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "value_fixture.h"
#include "dispatch.h"
#include "session.h"
#include "reactor.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct End {
    PeerSession session;
    ServerConnection connection;
    PeerRouteToken route;
    uint64_t token;
    unsigned remote;
    bool used, terminal, routed;
} End;
typedef struct Node {
    ValueFixture value; /* first: allocator context */
    PeerDispatch *dispatch;
    PeerDomain domain;
    Actor *door;
    ServerInbox *in;
    ServerReactor *reactor;
    PeerSessionLease leases[3];
    End ends[2];
    unsigned id, attempt;
    char output[4096]; size_t output_n;
    bool reserved;
    bool allow_disconnect_crash;
    unsigned disconnect_crashes;
    uint8_t payload[PEER_FRAME_MAX];
} Node;
static uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static uint64_t host_now(void *ctx) { (void)ctx; return now_ms(); }
static void host_write(void *ctx, int stream, const char *p, size_t n) {
    Node *node = ctx;
    if (stream == 2) {
        char line[160]; CHECK(n < sizeof line); memcpy(line, p, n); line[n] = 0;
        if (node->allow_disconnect_crash && strstr(line, "crashed: noconnection\n")) {
            CHECK(++node->disconnect_crashes == 1); return; /* non-trapping linked worker on B */
        }
        fprintf(stderr, "node %u output before crash: %s", node->id, node->output);
        fwrite(p, 1, n, stderr); CHECK(false);
    }
    CHECK(n < sizeof node->output-node->output_n);
    memcpy(node->output+node->output_n, p, n); node->output_n += n; node->output[node->output_n] = 0;
}
static ssize_t fragment(void *ctx, int fd, const void *data, size_t n) {
    (void)ctx; if (n > 7) n = 7;
#ifdef MSG_NOSIGNAL
    return send(fd, data, n, MSG_NOSIGNAL);
#else
    return send(fd, data, n, 0);
#endif
}
static End *endpoint(Node *n, const PeerRouteSpec *s) {
    for (unsigned i = 0; i < 2; i++) {
        End *e = &n->ends[i];
        PeerDomain remote = value_domain(e->remote);
        if (e->used && e->token == s->connection && peer_session_active(&e->session) &&
            peer128_equal(&e->session.remote.peer, &s->remote.peer) &&
            peer128_equal(&e->session.remote.boot, &s->remote.boot) &&
            peer128_equal(&e->session.wire.negotiated.session, &s->session) && peer_domain_equal(&remote, &s->remote)) return e;
    }
    return NULL;
}
static bool transport_ready(void *ctx, const PeerRouteSpec *s) { return endpoint(ctx, s) != NULL; }
static PeerResult reserve(void *ctx, const PeerRouteSpec *s, uint32_t cap, PeerReservation *out) {
    Node *n = ctx; CHECK(!n->reserved && endpoint(n, s) && cap <= sizeof n->payload);
    n->reserved = true; *out = (PeerReservation){n->payload, sizeof n->payload, n}; return PEER_OK;
}
static PeerResult publish(void *ctx, const PeerRouteSpec *s, PeerReservation *reservation, const PeerFrame *frame) {
    Node *n = ctx; End *e = endpoint(n, s); CHECK(n->reserved && e && reservation->ticket == n);
    n->reserved = false;
    uint8_t out[PEER_FRAME_MAX]; size_t len;
    PeerResult rc = peer_session_write(&e->session, frame, out, sizeof out, &len);
    if (rc != PEER_OK) {
        peer_session_fail(&e->session, rc); server_reactor_close(n->reactor, e->connection); return rc;
    }
    if (server_reactor_write(n->reactor, e->connection, out, len) != SERVER_OK) {
        peer_session_fail(&e->session, PEER_CLOSED); server_reactor_close(n->reactor, e->connection); return PEER_CLOSED;
    }
    CHECK(peer_session_sent(&e->session) == PEER_OK); return PEER_OK;
}
static void cancel(void *ctx, PeerReservation *reservation) {
    Node *n = ctx; CHECK(n->reserved && reservation->ticket == n); n->reserved = false;
}
static void transport_fail(void *ctx, const PeerRouteSpec *s, PeerResult reason) {
    Node *n = ctx;
    for (unsigned i = 0; i < 2; i++) {
        End *e = &n->ends[i];
        /* A failed wire may no longer be ACTIVE, but its exact socket
         * still needs closing. A reused endpoint token must not match. */
        if (e->used && e->token == s->connection &&
            peer128_equal(&e->session.remote.peer, &s->remote.peer) &&
            peer128_equal(&e->session.remote.boot, &s->remote.boot) &&
            peer128_equal(&e->session.wire.negotiated.session, &s->session)) {
            peer_session_fail(&e->session, reason); server_reactor_close(n->reactor, e->connection);
        }
    }
}
static void node_init(Node *n, ValueImage image, unsigned id, ServerPollBackend backend) {
    memset(n, 0, sizeof *n); n->id = id; n->domain = value_domain(id);
    const gogo_host host = {.size = sizeof host, .alloc = value_alloc, .free = value_free,
        .now_ms = host_now, .write = host_write};
    gogo_config config = GOGO_CONFIG_INIT; config.max_actors = 64; config.max_ports = 16;
    CHECK(gogo_new(&host, n, &config, &n->value.g) == GOGO_OK);
    gogo_wide_identity identity = GOGO_WIDE_IDENTITY_INIT;
    memcpy(identity.peer_id, n->domain.peer.bytes, 16); memcpy(identity.peer_boot, n->domain.boot.bytes, 16);
    identity.domain_id = n->domain.domain; identity.domain_boot = n->domain.generation;
    CHECK(gogo_set_wide_identity(n->value.g, &identity) == GOGO_OK);
    CHECK(gogo_load(n->value.g, image.data, image.size, GOGO_LOAD_COPY) == GOGO_OK);
    PeerDispatchConfig dc = {4, 16, {n, transport_ready, reserve, publish, cancel, transport_fail}, 64, false};
    CHECK(peer_dispatch_install(&n->value.g->vm, &dc, &n->dispatch) == PEER_OK);
    CHECK(gogo_start(n->value.g) == GOGO_OK); n->door = n->value.g->vm.runq_head;
    CHECK(wide_bind_door(&n->value.g->vm, n->door) == GOGO_OK);
    for (unsigned i = 1; i <= 3; i++) { Peer128 peer = value_id(i); CHECK(peer_lease_init(&n->leases[i-1], &peer) == PEER_OK); }
    ServerInboxLimits limits = {.generation = 1, .max_items = 64, .max_bytes = 128*1024,
        .max_payload = PEER_FRAME_MAX, .max_producers = 4, .max_sessions = 2};
    CHECK(server_inbox_new(&limits, NULL, &n->in) == SERVER_OK);
    ServerReactorConfig c; server_reactor_defaults(&c); c.max_connections = 2;
    c.prefix_bytes = 4; c.max_frame_bytes = PEER_FRAME_MAX; c.backend = backend;
    c.io_bytes_per_pass = 17; c.socket_ops.write = fragment;
    CHECK(server_reactor_new(&c, &n->reactor) == SERVER_OK);
}
static void tcp_pair(int pair[2]) {
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
    CHECK(!bind(listener, (struct sockaddr *)&addr, sizeof addr) && !listen(listener, 1));
    socklen_t len = sizeof addr; CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len));
    pair[0] = socket(AF_INET, SOCK_STREAM, 0); CHECK(pair[0] >= 0);
    CHECK(!connect(pair[0], (struct sockaddr *)&addr, sizeof addr));
    pair[1] = accept(listener, NULL, NULL); CHECK(pair[1] >= 0); close(listener);
    int one = 1;
    for (unsigned i = 0; i < 2; i++) CHECK(!setsockopt(pair[i], IPPROTO_TCP, TCP_NODELAY, &one, sizeof one));
}
static void attach(Node *n, unsigned slot, unsigned remote, int fd) {
    End *e = &n->ends[slot]; uint64_t token = e->token+1;
    memset(e, 0, sizeof *e); e->used = true; e->token = token; e->remote = remote;
    PeerHello h = {.role = n->id < remote ? PEER_DIALER : PEER_ACCEPTOR, .auth = PEER_HMAC,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE, .required = PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE, .max_frame = PEER_FRAME_MAX,
        .cluster = value_id(9), .peer = n->domain.peer, .boot = n->domain.boot};
    memset(h.nonce, (int)(n->id+20+ ++n->attempt), sizeof h.nonce);
    uint8_t key[32]; memset(key, 0x42, sizeof key);
    CHECK(peer_session_init(&e->session, &n->leases[remote-1], &h, key, now_ms(), 5000) == PEER_OK);
    CHECK(server_inbox_session_open(n->in, slot, token) == SERVER_OK);
    ServerProducer *producer; CHECK(server_producer_new(n->in, 1, &producer) == SERVER_OK);
    ServerTag tag = {.session_slot = slot, .session_generation = token, .target_generation = 1};
    CHECK(server_reactor_attach(n->reactor, fd, producer, &tag, &e->connection) == SERVER_OK);
    server_reactor_resume(n->reactor, e->connection);
}
static void connect_nodes(Node *a, unsigned sa, Node *b, unsigned sb) {
    CHECK(a->id < b->id); int fds[2]; tcp_pair(fds);
    attach(a, sa, b->id, fds[0]); attach(b, sb, a->id, fds[1]);
}
static void route_up(Node *n, End *e) {
    if (!peer_session_active(&e->session) || e->routed) return;
    PeerNegotiated *p = &e->session.wire.negotiated;
    PeerRouteSpec s = {.remote = value_domain(e->remote), .session = p->session,
        .connection = e->token, .capabilities = p->capabilities, .max_frame = p->max_frame, .ref_bits = p->ref_bits};
    CHECK(peer_dispatch_route_up(n->dispatch, &s, &e->route) == PEER_OK); e->routed = true;
}
static void route_down(Node *n, End *e) {
    peer_session_fail(&e->session, PEER_CLOSED);
    if (e->routed) {
        PeerResult result = peer_dispatch_route_down(n->dispatch, e->route);
        CHECK(result == PEER_OK || result == PEER_STALE); e->routed = false;
    }
}
static void pump(Node *n) {
    ServerTerminal t;
    while (server_inbox_terminal_take(n->in, &t)) {
        CHECK(t.session_slot < 2); End *e = &n->ends[t.session_slot];
        if (e->token != t.session_generation) continue;
        route_down(n, e); e->terminal = true;
    }
    ServerMessage *m;
    while ((m = server_inbox_take(n->in, 1, SIZE_MAX))) {
        const ServerTag *tag = server_message_tag(m); CHECK(tag->session_slot < 2);
        End *e = &n->ends[tag->session_slot];
        if (server_message_current(m) && tag->session_generation == e->token && e->session.phase != PEER_SESSION_FAILED) {
            PeerFrame frame; bool has;
            CHECK(peer_session_receive(&e->session, server_message_data(m), server_message_length(m), &frame, &has) == PEER_OK);
            route_up(n, e);
            if (has) {
                PeerResult result = peer_dispatch_receive(n->dispatch, e->route, &frame);
                CHECK(result == PEER_OK || result == PEER_STALE);
            }
        }
        server_message_release(m);
    }
    server_reactor_kick(n->reactor);
    for (unsigned i = 0; i < 2; i++) {
        End *e = &n->ends[i]; if (!e->used || e->session.phase == PEER_SESSION_FAILED) continue;
        CHECK(peer_session_tick(&e->session, now_ms()) == PEER_OK);
        uint8_t data[4096]; size_t len;
        CHECK(peer_session_output(&e->session, data, sizeof data, &len) == PEER_OK);
        if (len) {
            CHECK(server_reactor_write(n->reactor, e->connection, data, len) == SERVER_OK);
            CHECK(peer_session_sent(&e->session) == PEER_OK);
        }
        route_up(n, e);
    }
    server_inbox_ack(n->in);
    int rc = gogo_step(n->value.g, 64); CHECK(rc == GOGO_RUNNABLE || rc == GOGO_IDLE);
}
static void advance(Node nodes[3]) {
    for (unsigned i = 0; i < 3; i++) pump(&nodes[i]);
    struct timespec t = {.tv_nsec = 1000000}; nanosleep(&t, NULL);
}
static unsigned occurrences(const char *text, const char *needle) {
    unsigned count = 0; while ((text = strstr(text, needle))) { count++; text += strlen(needle); } return count;
}
static void expect(Node nodes[3], unsigned node, const char *text, unsigned count) {
    uint64_t until = now_ms()+10000;
    while (occurrences(nodes[node].output, text) < count) { CHECK(now_ms() < until); advance(nodes); }
}
static void bootstrap(Node *node, Node *target, unsigned mode) {
    Vm *vm = &node->value.g->vm; uint8_t address[52]; term pid;
    CHECK(wide_actor_address(&target->value.g->vm, target->door, address));
    CHECK(wide_new(vm, node->door, K_PID, address, &pid) == R_NORMAL);
    CHECK(msg_send(vm, node->door, node->door->id, pid) == 0);
    CHECK(msg_send(vm, node->door, node->door->id, term_from_int((int32_t)mode)) == 0);
}
static void network(ValueImage image, ServerPollBackend backend) {
    Node nodes[3]; for (unsigned i = 0; i < 3; i++) node_init(&nodes[i], image, i+1, backend);
    Node *a = &nodes[0], *b = &nodes[1], *c = &nodes[2];
    connect_nodes(a, 0, b, 0); connect_nodes(a, 1, c, 0); connect_nodes(b, 1, c, 1);
    uint64_t until = now_ms()+5000;
    while (!(a->ends[0].routed && a->ends[1].routed && b->ends[0].routed && b->ends[1].routed && c->ends[0].routed && c->ends[1].routed)) {
        CHECK(now_ms() < until); advance(nodes);
    }
    bootstrap(a, b, 0); bootstrap(b, c, 0); bootstrap(c, a, 0);
    for (unsigned i = 0; i < 3; i++) expect(nodes, i, "round trip ok\n", 1);
    bootstrap(a, b, 5); bootstrap(b, c, 5); bootstrap(c, a, 5);
    for (unsigned i = 0; i < 3; i++) expect(nodes, i, "signals ok\n", 1);
    bootstrap(a, b, 2); expect(nodes, 0, "timeout ok\n", 1); CHECK(!peer_dispatch_pending(a->dispatch));
    bootstrap(a, b, 3); expect(nodes, 0, "timeout ok\n", 2); CHECK(!peer_dispatch_pending(a->dispatch));
    bootstrap(a, b, 6); expect(nodes, 0, "watch waiting\n", 1); CHECK(peer_dispatch_watches(a->dispatch) == 2);
    bootstrap(a, b, 1); until = now_ms()+5000;
    while (!peer_dispatch_pending(a->dispatch)) { CHECK(now_ms() < until); advance(nodes); }
    b->allow_disconnect_crash = true;
    server_reactor_close(b->reactor, b->ends[0].connection); server_reactor_close(b->reactor, b->ends[1].connection);
    expect(nodes, 0, "disconnect ok\n", 1); CHECK(!peer_dispatch_pending(a->dispatch));
    expect(nodes, 0, "watch disconnect ok\n", 1); CHECK(!peer_dispatch_watches(a->dispatch));
    until = now_ms()+5000;
    while (!a->ends[0].terminal || !b->ends[0].terminal || !b->ends[1].terminal || !c->ends[1].terminal) {
        CHECK(now_ms() < until); advance(nodes);
    }
    CHECK(b->disconnect_crashes == 1);
    bootstrap(a, c, 0); expect(nodes, 0, "round trip ok\n", 2);
    bootstrap(a, c, 5); expect(nodes, 0, "signals ok\n", 2);
    bootstrap(a, b, 4); expect(nodes, 0, "stale domain ok\n", 1);
    for (unsigned i = 0; i < 3; i++) {
        Node *n = &nodes[i]; CHECK(!peer_dispatch_pending(n->dispatch) && !peer_dispatch_watches(n->dispatch) && !n->reserved);
        ServerReactorStats st; server_reactor_stats(n->reactor, &st); CHECK(st.partial_writes && st.rx_frames && st.tx_bytes);
        for (unsigned j = 0; j < 2; j++) route_down(n, &n->ends[j]);
        server_reactor_free(n->reactor); server_inbox_free(n->in);
        peer_dispatch_stop(n->dispatch); CHECK(gogo_step(n->value.g, 64) == GOGO_DONE);
        value_finish(&n->value);
    }
}
int main(void) {
    ValueImage image = value_image(); network(image, SERVER_POLL_AUTO); network(image, SERVER_POLL_PORTABLE);
    free(image.data); puts("peer native Actors TCP/reactor: 2 backend groups passed"); return 0;
}
