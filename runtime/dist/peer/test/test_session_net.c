/* Three direct peers over real loopback TCP and the production reactor.
 * Session/controller work stays outside the I/O thread; no VM/Actor routing
 * is claimed by this test. Every read/write is deliberately fragmented. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "session_fixture.h"
#include "reactor.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct End {
    PeerSession session;
    PeerSessionLease extra; /* a misbehaving remote bypassing its dial guard in negative tests */
    ServerConnection connection;
    uint64_t token, frames;
    unsigned remote;
    bool used, terminal;
    char last[64];
} End;
typedef struct Node {
    ServerInbox *in;
    ServerReactor *reactor;
    PeerSessionLease leases[3];
    End ends[4];
    unsigned id, boot, attempt;
} Node;
static uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static ssize_t fragment(void *ctx, int fd, const void *data, size_t n) {
    (void)ctx; if (n > 7) n = 7;
#ifdef MSG_NOSIGNAL
    return send(fd, data, n, MSG_NOSIGNAL);
#else
    return send(fd, data, n, 0);
#endif
}
static void node_init(Node *n, unsigned id, ServerPollBackend backend) {
    memset(n, 0, sizeof *n); n->id = id; n->boot = id+10;
    for (unsigned i = 1; i <= 3; i++) { Peer128 peer = sid(i); CHECK(peer_lease_init(&n->leases[i-1], &peer) == PEER_OK); }
    ServerInboxLimits limits = {.generation = 1, .max_items = 64, .max_bytes = 128*1024,
        .max_payload = PEER_FRAME_MAX, .max_producers = 8, .max_sessions = 4};
    CHECK(server_inbox_new(&limits, NULL, &n->in) == SERVER_OK);
    ServerReactorConfig c; server_reactor_defaults(&c); c.max_connections = 4;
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
    PeerHello h = session_hello(n->id, remote, ++n->attempt); h.boot = sid(n->boot);
    uint8_t key[32]; memset(key, 0x42, sizeof key);
    PeerSessionLease *lease = &n->leases[remote-1];
    if (slot >= 2 && n->id < remote) { Peer128 id = sid(remote); CHECK(peer_lease_init(&e->extra, &id) == PEER_OK); lease = &e->extra; }
    CHECK(peer_session_init(&e->session, lease, &h, key, now_ms(), 5000) == PEER_OK);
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
static bool submit(Node *n, End *e, const uint8_t *data, size_t len) {
    if (server_reactor_write(n->reactor, e->connection, data, len) != SERVER_OK) {
        peer_session_fail(&e->session, PEER_CLOSED);
        server_reactor_close(n->reactor, e->connection); return false;
    }
    CHECK(peer_session_sent(&e->session) == PEER_OK); return true;
}
static void pump(Node *n) {
    ServerTerminal t;
    while (server_inbox_terminal_take(n->in, &t)) {
        CHECK(t.session_slot < 4); End *e = &n->ends[t.session_slot];
        if (e->token != t.session_generation) continue;
        peer_session_fail(&e->session, PEER_CLOSED); e->terminal = true;
    }
    ServerMessage *m;
    while ((m = server_inbox_take(n->in, 1, SIZE_MAX))) {
        const ServerTag *tag = server_message_tag(m); CHECK(tag->session_slot < 4);
        End *e = &n->ends[tag->session_slot];
        if (server_message_current(m) && tag->session_generation == e->token && e->session.phase != PEER_SESSION_FAILED) {
            PeerFrame frame; bool has;
            PeerResult rc = peer_session_receive(&e->session, server_message_data(m), server_message_length(m), &frame, &has);
            if (rc != PEER_OK) server_reactor_close(n->reactor, e->connection);
            else if (has) {
                CHECK(frame.type == PEER_SEND && frame.source_boot == 1 && frame.target_boot == 1);
                CHECK(frame.payload_bytes < sizeof e->last);
                memcpy(e->last, frame.payload, frame.payload_bytes); e->last[frame.payload_bytes] = 0; e->frames++;
            }
        }
        server_message_release(m);
    }
    server_reactor_kick(n->reactor);
    for (unsigned i = 0; i < 4; i++) {
        End *e = &n->ends[i]; if (!e->used || e->session.phase == PEER_SESSION_FAILED) continue;
        if (peer_session_tick(&e->session, now_ms()) != PEER_OK) { server_reactor_close(n->reactor, e->connection); continue; }
        uint8_t data[4096]; size_t len;
        PeerResult rc = peer_session_output(&e->session, data, sizeof data, &len);
        if (rc == PEER_BUSY) continue;
        if (rc != PEER_OK) { server_reactor_close(n->reactor, e->connection); continue; }
        if (len) (void)submit(n, e, data, len); // a rejected duplicate may close during this enqueue
    }
    server_inbox_ack(n->in);
}
static bool active(const Node *n, unsigned i) { return peer_session_active(&n->ends[i].session); }
static void advance(Node nodes[3]) {
    for (unsigned i = 0; i < 3; i++) pump(&nodes[i]);
    struct timespec t = {.tv_nsec = 1000000}; nanosleep(&t, NULL);
}
static void await_active(Node nodes[3]) {
    uint64_t until = now_ms()+5000;
    while (!(active(&nodes[0], 0) && active(&nodes[0], 1) && active(&nodes[1], 0) &&
             active(&nodes[1], 1) && active(&nodes[2], 0) && active(&nodes[2], 1))) {
        CHECK(now_ms() < until); advance(nodes);
    }
}
static void send_value(Node *n, unsigned slot, const char *value) {
    PeerFrame f = {.type = PEER_SEND, .source_boot = 1, .target_boot = 1,
        .payload = (const uint8_t *)value, .payload_bytes = (uint32_t)strlen(value)};
    uint8_t out[4096]; size_t len; End *e = &n->ends[slot];
    CHECK(peer_session_write(&e->session, &f, out, sizeof out, &len) == PEER_OK);
    CHECK(submit(n, e, out, len));
}
static void expect(Node nodes[3], unsigned node, unsigned slot, const char *value) {
    uint64_t until = now_ms()+5000;
    while (strcmp(nodes[node].ends[slot].last, value)) { CHECK(now_ms() < until); advance(nodes); }
}
static void await_terminal(Node nodes[3], unsigned node, unsigned slot) {
    uint64_t until = now_ms()+5000;
    while (!nodes[node].ends[slot].terminal) { CHECK(now_ms() < until); advance(nodes); }
}
static void network(ServerPollBackend backend) {
    Node nodes[3]; for (unsigned i = 0; i < 3; i++) node_init(&nodes[i], i+1, backend);
    Node *a = &nodes[0], *b = &nodes[1], *c = &nodes[2];
    connect_nodes(a, 0, b, 0); connect_nodes(a, 1, c, 0); connect_nodes(b, 1, c, 1);
    await_active(nodes);
    send_value(a, 0, "A to B"); send_value(a, 1, "A to C"); send_value(b, 1, "B to C");
    expect(nodes, 1, 0, "A to B"); expect(nodes, 2, 0, "A to C"); expect(nodes, 2, 1, "B to C");
    /* Duplicate socket authenticates, but cannot take over either ACTIVE endpoint. */
    connect_nodes(a, 2, c, 2); await_terminal(nodes, 0, 2); await_terminal(nodes, 2, 2);
    CHECK(active(a, 1) && active(c, 0));
    CHECK(a->ends[2].session.error == PEER_CONFLICT || c->ends[2].session.error == PEER_CONFLICT);
    /* Losing B cannot clear A<->C, or reset peer/lease identities. */
    PeerSessionLease old[4] = {a->leases[1], b->leases[0], b->leases[2], c->leases[1]};
    server_reactor_close(b->reactor, b->ends[0].connection); server_reactor_close(b->reactor, b->ends[1].connection);
    await_terminal(nodes, 0, 0); await_terminal(nodes, 1, 0); await_terminal(nodes, 1, 1); await_terminal(nodes, 2, 1);
    send_value(a, 1, "A C survives B"); expect(nodes, 2, 0, "A C survives B");
    CHECK(a->leases[1].state == PEER_LEASE_FENCED && c->leases[1].state == PEER_LEASE_FENCED);
    b->boot = 4; // an opaque reboot ID, deliberately smaller than before
    connect_nodes(a, 0, b, 0); connect_nodes(b, 1, c, 1);
    uint64_t until = now_ms()+5000;
    while (a->ends[0].session.phase != PEER_SESSION_READY || b->ends[0].session.phase != PEER_SESSION_READY ||
           b->ends[1].session.phase != PEER_SESSION_READY || c->ends[1].session.phase != PEER_SESSION_READY) {
        CHECK(now_ms() < until); advance(nodes);
    }
    CHECK(!active(a, 0) && !active(b, 0) && !active(b, 1) && !active(c, 1));
    CHECK(server_inbox_session_held(a->in, 0, a->ends[0].token) == 0);
    CHECK(peer_lease_cleaned(&a->leases[1], old[0].generation, &old[0].session) == PEER_OK);
    CHECK(peer_lease_cleaned(&b->leases[0], old[1].generation, &old[1].session) == PEER_OK);
    CHECK(peer_lease_cleaned(&b->leases[2], old[2].generation, &old[2].session) == PEER_OK);
    CHECK(peer_lease_cleaned(&c->leases[1], old[3].generation, &old[3].session) == PEER_OK);
    await_active(nodes); CHECK(a->ends[0].session.remote.boot.bytes[0] == 4);
    CHECK(peer_lease_fence(&a->leases[1], old[0].generation, &old[0].session) == PEER_STALE);
    send_value(b, 0, "new B to A"); expect(nodes, 0, 0, "new B to A");
    /* Wrong-key attempt does not disturb the already authenticated pair. */
    connect_nodes(a, 3, b, 3); b->ends[3].session.psk[0] ^= 1;
    await_terminal(nodes, 0, 3); await_terminal(nodes, 1, 3);
    CHECK(active(a, 0) && active(b, 0));
    send_value(c, 0, "C to A still live"); expect(nodes, 0, 1, "C to A still live");
    for (unsigned i = 0; i < 3; i++) {
        ServerReactorStats st; server_reactor_stats(nodes[i].reactor, &st);
        CHECK(st.partial_writes && st.rx_frames && st.tx_bytes);
        for (unsigned j = 0; j < 4; j++) if (nodes[i].ends[j].used) peer_session_fail(&nodes[i].ends[j].session, PEER_CLOSED);
        server_reactor_free(nodes[i].reactor); server_inbox_free(nodes[i].in);
    }
}
int main(void) {
    network(SERVER_POLL_AUTO); network(SERVER_POLL_PORTABLE);
    puts("peer sessions TCP/reactor: 2 backend groups passed"); return 0;
}
