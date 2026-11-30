#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_host_fixture.h"
#include "peer_network.h"
#include "inbox_posix.h"
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>

typedef struct View {
    ServerPeerInfo info[3], down[3];
    PeerResult reason[3], result;
    unsigned ups[3], downs[3], frames[3], done;
    ServerPeerNetworkStats stats;
} View;
typedef struct Node {
    HostFixture disk;
    ServerPeerHost *host;
    ServerPeerNetwork *net;
    ServerInbox *commands;
    ServerProducer *producer;
    pthread_mutex_t mu;
    pthread_t thread;
    View view;
    unsigned mode;
    bool hold, fail_alloc, legacy;
    ServerPollBackend backend;
} Node;
enum { PASS, DROP, BLOCK };
enum { CMD_MODE, CMD_HOLD, CMD_ACK, CMD_SEND, CMD_PAUSE, CMD_OOM, CMD_BARRIER, CMD_STOP };
typedef struct Command { unsigned kind, value; ServerPeerToken token; } Command;
static uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t)); return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static void pause_ms(unsigned ms) {
    struct timespec t = {.tv_sec = ms/1000, .tv_nsec = (long)(ms%1000)*1000000};
    while (nanosleep(&t, &t)) CHECK(errno == EINTR);
}
static unsigned peer_id(const ServerPeerInfo *i) { CHECK(i->peer.bytes[0] >= 1 && i->peer.bytes[0] <= 3); return i->peer.bytes[0]-1; }
static View view(Node *n) { pthread_mutex_lock(&n->mu); View v = n->view; pthread_mutex_unlock(&n->mu); return v; }
static void *allocate(void *ctx, size_t size) { Node *n = ctx; if (n->fail_alloc) { n->fail_alloc = false; return NULL; } return malloc(size); }
static void deallocate(void *ctx, void *p, size_t size) { (void)ctx; (void)size; free(p); }
static ssize_t write_socket(void *ctx, int fd, const void *data, size_t size) {
    Node *n = ctx;
    if (n->mode == DROP) return (ssize_t)size; /* bytes lost without EOF/RST */
    if (n->mode == BLOCK) { errno = EAGAIN; return -1; }
    if (size > 7) size = 7;
#ifdef MSG_NOSIGNAL
    return send(fd, data, size, MSG_NOSIGNAL);
#else
    return send(fd, data, size, 0);
#endif
}
static PeerResult up(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *i) {
    Node *n = ctx; (void)net; unsigned id = peer_id(i);
    pthread_mutex_lock(&n->mu); n->view.info[id] = *i; n->view.ups[id]++; pthread_mutex_unlock(&n->mu); return PEER_OK;
}
static PeerResult frame(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *i, const PeerFrame *f) {
    Node *n = ctx; (void)net; CHECK(f->type == PEER_SEND); /* heartbeat must stay on I/O owner */
    pthread_mutex_lock(&n->mu); n->view.frames[peer_id(i)]++; pthread_mutex_unlock(&n->mu); return PEER_OK;
}
static void down(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *i, PeerResult reason) {
    Node *n = ctx; unsigned id = peer_id(i);
    pthread_mutex_lock(&n->mu); n->view.down[id] = *i; n->view.downs[id]++; n->view.reason[id] = reason; pthread_mutex_unlock(&n->mu);
    if (!n->hold) CHECK(server_peer_network_cleaned(net, &i->token) == PEER_OK);
}
static void snapshot(Node *n) {
    ServerPeerNetworkStats stats; server_peer_network_stats(n->net, &stats);
    pthread_mutex_lock(&n->mu); n->view.stats = stats; pthread_mutex_unlock(&n->mu);
}
static void *run(void *ctx) {
    Node *n = ctx; bool stopped = false;
    while (!stopped) {
        ServerMessage *m = server_inbox_take(n->commands, 16, SIZE_MAX);
        while (m) {
            ServerMessage *next = server_message_next(m); Command c;
            CHECK(server_message_length(m) == sizeof c); memcpy(&c, server_message_data(m), sizeof c);
            PeerResult r = PEER_OK;
            if (c.kind == CMD_STOP) stopped = true;
            else if (c.kind == CMD_MODE) n->mode = c.value;
            else if (c.kind == CMD_HOLD) n->hold = c.value != 0;
            else if (c.kind == CMD_ACK) r = server_peer_network_cleaned(n->net, &c.token);
            else if (c.kind == CMD_PAUSE) pause_ms(c.value);
            else if (c.kind == CMD_OOM) n->fail_alloc = true;
            else if (c.kind == CMD_SEND) {
                PeerFrame f = {.type = (uint8_t)c.value, .source_boot = c.value == PEER_SEND ? 1 : 0,
                    .target_boot = c.value == PEER_SEND ? 1 : 0};
                r = server_peer_network_send(n->net, &c.token, &f);
            }
            snapshot(n);
            pthread_mutex_lock(&n->mu); n->view.result = r; n->view.done++; pthread_mutex_unlock(&n->mu);
            server_message_release(m); m = next;
        }
        server_inbox_ack(n->commands);
        if (stopped) break;
        /* No periodic test polling: the controller must schedule its own
         * deadlines while idle, even with an infinite caller timeout. */
        CHECK(server_peer_network_step(n->net, -1) == SERVER_OK); snapshot(n);
    }
    server_peer_network_free(n->net); n->net = NULL; return NULL;
}
static PeerResult command(Node *n, Command c) {
    unsigned done = view(n).done; ServerTag tag = {.session_slot = SERVER_NO_SESSION};
    CHECK(server_inbox_post(n->producer, &tag, &c, sizeof c) == SERVER_OK);
    uint64_t until = now_ms()+10000;
    for (;;) { View v = view(n); if (v.done > done) return v.result; CHECK(now_ms() < until); pause_ms(1); }
}
static int listener(uint16_t *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0); int one = 1;
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}, .sin_port = htons(*port)};
    socklen_t size = sizeof addr;
    CHECK(!bind(fd, (struct sockaddr *)&addr, sizeof addr) && !getsockname(fd, (struct sockaddr *)&addr, &size));
    *port = ntohs(addr.sin_port); CHECK(!listen(fd, 8)); return fd;
}
static void prepare(Node *nodes, unsigned count, ServerPollBackend backend) {
    int reserved[3]; uint16_t ports[3] = {0};
    for (unsigned i = 0; i < count; i++) {
        Node *n = &nodes[i]; memset(n, 0, sizeof *n); n->backend = backend;
        CHECK(!pthread_mutex_init(&n->mu, NULL)); fixture_new(&n->disk);
        Peer128 id = {{i+1}}; char path[2048], text[64]; fixture_path(&n->disk, "peer.id", path); id_text(&id, text); put_file(path, text, strlen(text));
        reserved[i] = listener(&ports[i]);
    }
    for (unsigned i = 0; i < count; i++) {
        ServerPeerConfig *c = &nodes[i].disk.config; c->listen.port = c->advertise.port = ports[i]; c->handshake_ms = 3000;
        c->heartbeat_ms = 50; c->heartbeat_timeout_ms = 600;
        strcpy(c->psk_file, nodes[0].disk.key);
        for (unsigned j = 0; j < count; j++) if (i != j) c->peers[c->peer_count++] = (ServerPeerSeed){{{j+1}}, {{127,0,0,1},ports[j]}};
        close(reserved[i]);
    }
}
static void start(Node *n) {
    n->host = open_host(&n->disk.config);
    ServerInboxLimits l = {.generation = 1, .max_items = 16, .max_bytes = 65536, .max_payload = sizeof(Command), .max_producers = 1};
    CHECK(server_inbox_new(&l, NULL, &n->commands) == SERVER_OK && server_producer_new(n->commands, 1, &n->producer) == SERVER_OK);
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c);
    c.reactor.backend = n->backend; c.command_fd = server_inbox_fd(n->commands); c.reactor.io_bytes_per_pass = 17;
    c.reactor.socket_ops = (ServerSocketOps){.ctx = n, .write = write_socket};
    ServerAllocator a = {n, allocate, deallocate}; c.reactor.allocator = &a;
    if (n->legacy) c.capabilities &= ~PEER_CAP_HEARTBEAT;
    ServerPeerCallbacks cb = {n, up, frame, down};
    CHECK(server_peer_network_new(n->host, &c, &cb, &n->net) == SERVER_OK && !pthread_create(&n->thread, NULL, run, n));
}
static void stop(Node *n) {
    CHECK(command(n, (Command){.kind = CMD_STOP}) == PEER_OK && !pthread_join(n->thread, NULL));
    server_producer_free(n->producer); server_inbox_free(n->commands); server_peer_host_close(n->host); n->host = NULL;
}
static void destroy(Node *nodes, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        if (nodes[i].host) stop(&nodes[i]);
        CHECK(!pthread_mutex_destroy(&nodes[i].mu)); remove_tree(nodes[i].disk.root);
    }
}
static void await_pongs(Node *n, uint64_t count) {
    uint64_t until = now_ms()+10000;
    while (view(n).stats.pongs_received < count) { CHECK(now_ms() < until); pause_ms(1); }
}
static View await_up(Node *n, unsigned peer, unsigned count) {
    uint64_t until = now_ms()+10000;
    for (;;) { View v = view(n); if (v.ups[peer] >= count) return v; CHECK(now_ms() < until); pause_ms(1); }
}
static View await_down(Node *n, unsigned peer, unsigned count) {
    uint64_t until = now_ms()+10000;
    for (;;) { View v = view(n); if (v.downs[peer] >= count) return v; CHECK(now_ms() < until); pause_ms(1); }
}
static void outage(ServerPollBackend backend, unsigned mode) {
    Node n[2]; prepare(n, 2, backend); start(&n[0]); start(&n[1]);
    await_pongs(&n[0], 2); await_pongs(&n[1], 2);
    View a = view(&n[0]), b = view(&n[1]);
    CHECK(!a.frames[1] && !b.frames[0] && a.stats.heartbeat_active == 1 && b.stats.heartbeat_active == 1);
    CHECK(command(&n[0], (Command){.kind = CMD_SEND, .value = PEER_PING, .token = a.info[1].token}) == PEER_INVALID);
    CHECK(command(&n[0], (Command){.kind = CMD_HOLD, .value = 1}) == PEER_OK);
    CHECK(command(&n[1], (Command){.kind = CMD_HOLD, .value = 1}) == PEER_OK);
    CHECK(command(&n[0], (Command){.kind = CMD_MODE, .value = mode == 2 ? BLOCK : DROP}) == PEER_OK);
    if (!mode) CHECK(command(&n[1], (Command){.kind = CMD_MODE, .value = DROP}) == PEER_OK);
    if (mode == 1) {
        /* Opposite-direction application traffic is alive throughout the
         * first part of the outage; it must not satisfy the pending probe. */
        /* A slow host may reach the 600 ms timeout before all 20 sends:
         * a refused send is fine once that session is already down. */
        for (unsigned j = 0; j < 20; j++) {
            PeerResult r = command(&n[1], (Command){.kind = CMD_SEND, .value = PEER_SEND, .token = b.info[0].token});
            if (r != PEER_OK) { CHECK(j && view(&n[1]).downs[0] >= 1); break; }
            pause_ms(5);
        }
        CHECK(view(&n[0]).frames[1] > a.frames[1]);
    }
    a = await_down(&n[0], 1, 1); b = await_down(&n[1], 0, 1);
    CHECK(a.reason[1] == PEER_TIMEOUT || b.reason[0] == PEER_TIMEOUT);
    CHECK(command(&n[0], (Command){.kind = CMD_BARRIER}) == PEER_OK && command(&n[1], (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(&n[0]).stats.heartbeat_timeouts + view(&n[1]).stats.heartbeat_timeouts >= 1);
    CHECK(!view(&n[0]).stats.active && !view(&n[1]).stats.active);
    CHECK(command(&n[0], (Command){.kind = CMD_MODE, .value = PASS}) == PEER_OK &&
        command(&n[1], (Command){.kind = CMD_MODE, .value = PASS}) == PEER_OK);
    CHECK(command(&n[0], (Command){.kind = CMD_ACK, .token = a.down[1].token}) == PEER_OK);
    CHECK(command(&n[1], (Command){.kind = CMD_ACK, .token = b.down[0].token}) == PEER_OK);
    View fresh = await_up(&n[0], 1, 2); await_up(&n[1], 0, 2);
    CHECK(!peer128_equal(&fresh.info[1].token.session, &a.info[1].token.session));
    await_pongs(&n[0], a.stats.pongs_received+2);
    CHECK(command(&n[0], (Command){.kind = CMD_ACK, .token = a.down[1].token}) == PEER_STALE);
    destroy(n, 2);
}
static void isolation(ServerPollBackend backend) {
    Node n[3]; prepare(n, 3, backend); for (unsigned i = 0; i < 3; i++) start(&n[i]);
    for (unsigned i = 0; i < 3; i++) { await_pongs(&n[i], 4); CHECK(command(&n[i], (Command){.kind = CMD_HOLD, .value = 1}) == PEER_OK); }
    CHECK(command(&n[1], (Command){.kind = CMD_MODE, .value = DROP}) == PEER_OK);
    await_down(&n[0], 1, 1); await_down(&n[2], 1, 1);
    View a = view(&n[0]); await_pongs(&n[0], a.stats.pongs_received+2);
    CHECK(!view(&n[0]).downs[2] && !view(&n[2]).downs[0]);
    CHECK(command(&n[0], (Command){.kind = CMD_SEND, .value = PEER_SEND, .token = a.info[2].token}) == PEER_OK);
    uint64_t until = now_ms()+10000;
    while (!view(&n[2]).frames[0]) { CHECK(now_ms() < until); pause_ms(1); }
    destroy(n, 3);
}
static void local_pause(ServerPollBackend backend) {
    Node n[2]; prepare(n, 2, backend); n[1].disk.config.heartbeat_timeout_ms = 3000;
    start(&n[0]); start(&n[1]); await_pongs(&n[0], 2); await_pongs(&n[1], 2);
    uint64_t sent = view(&n[0]).stats.heartbeat_sent, until = now_ms()+10000;
    while (view(&n[0]).stats.heartbeat_sent == sent) { CHECK(now_ms() < until); pause_ms(1); }
    CHECK(command(&n[0], (Command){.kind = CMD_PAUSE, .value = 850}) == PEER_OK);
    View before = view(&n[0]); await_pongs(&n[0], before.stats.pongs_received+2);
    View after = view(&n[0]);
    CHECK(after.stats.owner_lag_events && after.stats.owner_lag_ms >= 800 && !after.downs[1] && !view(&n[1]).downs[0]);
    destroy(n, 2);
}
static void legacy(ServerPollBackend backend) {
    Node n[2]; prepare(n, 2, backend); n[1].legacy = true; start(&n[0]); start(&n[1]);
    View a = await_up(&n[0], 1, 1); await_up(&n[1], 0, 1);
    CHECK(command(&n[0], (Command){.kind = CMD_SEND, .value = PEER_SEND, .token = a.info[1].token}) == PEER_OK);
    uint64_t until = now_ms()+10000;
    while (!view(&n[1]).frames[0]) { CHECK(now_ms() < until); pause_ms(1); }
    CHECK(!(a.info[1].negotiated.capabilities & PEER_CAP_HEARTBEAT));
    CHECK(command(&n[0], (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(!view(&n[0]).stats.heartbeat_active && !view(&n[0]).stats.heartbeat_sent);
    destroy(n, 2);
}
/* An authenticated raw peer deliberately violates liveness semantics.
 * This exercises the actual frame/session boundary, not the pure timer. */
typedef struct Raw {
    Node nodes[2]; ServerPeerHost *host; PeerSession session; PeerSessionLease lease;
    int listener, fd; uint8_t buffer[PEER_FRAME_MAX];
} Raw;
static void socket_ready(int fd, short events) {
    struct pollfd p = {.fd = fd, .events = events}; int r;
    do { r = poll(&p, 1, 5000); } while (r < 0 && errno == EINTR);
    CHECK(r == 1);
}
static void raw_write(Raw *r, const uint8_t *data, size_t size) {
    while (size) {
        socket_ready(r->fd, POLLOUT);
#ifdef MSG_NOSIGNAL
        ssize_t n = send(r->fd, data, size, MSG_NOSIGNAL);
#else
        ssize_t n = send(r->fd, data, size, 0);
#endif
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        CHECK(n > 0); data += n; size -= (size_t)n;
    }
    CHECK(peer_session_sent(&r->session) == PEER_OK);
}
static void raw_read_bytes(Raw *r, uint8_t *data, size_t size) {
    while (size) {
        socket_ready(r->fd, POLLIN); ssize_t n = read(r->fd, data, size);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        CHECK(n > 0); data += n; size -= (size_t)n;
    }
}
static bool raw_read(Raw *r, PeerFrame *frame) {
    raw_read_bytes(r, r->buffer, 4);
    uint32_t size = 0; for (unsigned i = 0; i < 4; i++) size |= (uint32_t)r->buffer[i] << (8*i);
    CHECK(size >= 4 && size <= PEER_FRAME_MAX-4); raw_read_bytes(r, r->buffer+4, size);
    bool has; CHECK(peer_session_receive(&r->session, r->buffer, (size_t)size+4, frame, &has) == PEER_OK); return has;
}
static void raw_send(Raw *r, uint8_t type, const uint8_t *payload, uint32_t bytes) {
    uint8_t data[PEER_FRAME_MAX]; size_t size;
    PeerFrame frame = {.type = type, .payload = payload, .payload_bytes = bytes,
        .source_boot = type == PEER_SEND ? 1 : 0, .target_boot = type == PEER_SEND ? 1 : 0};
    CHECK(peer_session_write(&r->session, &frame, data, sizeof data, &size) == PEER_OK); raw_write(r, data, size);
}
static void raw_init(Raw *r, ServerPollBackend backend, bool capable) {
    memset(r, 0, sizeof *r); prepare(r->nodes, 2, backend);
    r->nodes[0].disk.config.heartbeat_ms = 100; r->nodes[0].disk.config.heartbeat_timeout_ms = 1500;
    r->listener = listener(&r->nodes[1].disk.config.listen.port); r->host = open_host(&r->nodes[1].disk.config);
    start(&r->nodes[0]); socket_ready(r->listener, POLLIN); r->fd = accept(r->listener, NULL, NULL); CHECK(r->fd >= 0);
    CHECK(!fcntl(r->fd, F_SETFL, O_NONBLOCK));
    Peer128 other = {{1}}; CHECK(peer_lease_init(&r->lease, &other) == PEER_OK);
    uint64_t caps = PEER_CAP_IDENTITY | PEER_CAP_REF64 | (capable ? PEER_CAP_HEARTBEAT : 0);
    CHECK(server_peer_host_session_init(r->host, &r->lease, caps, now_ms(), &r->session) == PEER_OK);
    while (!peer_session_active(&r->session)) {
        uint8_t data[PEER_FRAME_MAX]; size_t size;
        CHECK(peer_session_output(&r->session, data, sizeof data, &size) == PEER_OK);
        if (size) raw_write(r, data, size);
        if (!peer_session_active(&r->session)) { PeerFrame f; CHECK(!raw_read(r, &f)); }
    }
    await_up(&r->nodes[0], 1, 1);
}
static void raw_free(Raw *r) {
    close(r->fd); close(r->listener); peer_session_fail(&r->session, PEER_CLOSED);
    if (r->session.generation) CHECK(peer_lease_cleaned(&r->lease, r->session.generation, &r->session.wire.negotiated.session) == PEER_OK);
    server_peer_host_close(r->host); destroy(r->nodes, 2);
}
static void await_frames(Node *n, unsigned count) {
    uint64_t until = now_ms()+10000;
    while (view(n).frames[1] < count) { CHECK(now_ms() < until); pause_ms(1); }
    CHECK(command(n, (Command){.kind = CMD_BARRIER}) == PEER_OK);
}
static void raw_replies(ServerPollBackend backend) {
    Raw r; raw_init(&r, backend, true); PeerFrame ping; CHECK(raw_read(&r, &ping) && ping.type == PEER_PING && ping.payload_bytes == 8);
    uint8_t correct[8], wrong[8]; memcpy(correct, ping.payload, 8); memcpy(wrong, correct, 8); wrong[0]++;
    raw_send(&r, PEER_PONG, wrong, 8); raw_send(&r, PEER_PONG, wrong, 8); raw_send(&r, PEER_SEND, NULL, 0);
    await_frames(&r.nodes[0], 1); CHECK(view(&r.nodes[0]).stats.pongs_stale == 2 && !view(&r.nodes[0]).stats.pongs_received);
    raw_send(&r, PEER_PONG, correct, 8); raw_send(&r, PEER_PONG, correct, 8); raw_send(&r, PEER_SEND, NULL, 0);
    await_frames(&r.nodes[0], 2);
    View v = view(&r.nodes[0]); CHECK(v.stats.pongs_stale == 3 && v.stats.pongs_received == 1 && !v.downs[1]);
    uint8_t request[8] = {1}; raw_send(&r, PEER_PING, request, 8);
    for (;;) {
        PeerFrame f; CHECK(raw_read(&r, &f));
        if (f.type == PEER_PING) { raw_send(&r, PEER_PONG, f.payload, f.payload_bytes); continue; }
        CHECK(f.type == PEER_PONG && f.payload_bytes == 8 && !memcmp(f.payload, request, 8)); break;
    }
    CHECK(command(&r.nodes[0], (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(&r.nodes[0]).stats.heartbeat_received == 1 && view(&r.nodes[0]).frames[1] == 2);
    raw_free(&r);
}
static void raw_bad(ServerPollBackend backend, unsigned mode) {
    Raw r; raw_init(&r, backend, mode != 6); uint8_t payload[9] = {1}; uint32_t size = 8;
    if (mode == 0 || mode == 5) payload[0] = 0;
    if (mode == 1) size = 7;
    if (mode == 2) size = 9;
    if (mode == 3) payload[0] = 2;
    if (mode == 4) memset(payload, 0xff, 8);
    if (mode == 7) raw_send(&r, PEER_PING, payload, size);
    raw_send(&r, mode == 5 ? PEER_PONG : PEER_PING, payload, size);
    View v = await_down(&r.nodes[0], 1, 1);
    PeerResult expected = mode == 3 || mode == 7 ? PEER_SEQUENCE : mode == 4 ? PEER_EXHAUSTED : mode == 6 ? PEER_CAPABILITY : PEER_INVALID;
    CHECK(v.reason[1] == expected); raw_free(&r);
}
static void raw_oom(ServerPollBackend backend) {
    Raw r; raw_init(&r, backend, true);
    CHECK(command(&r.nodes[0], (Command){.kind = CMD_HOLD, .value = 1}) == PEER_OK);
    CHECK(command(&r.nodes[0], (Command){.kind = CMD_OOM}) == PEER_OK);
    View v = await_down(&r.nodes[0], 1, 1); CHECK(v.reason[1] == PEER_CLOSED);
    CHECK(command(&r.nodes[0], (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(!view(&r.nodes[0]).stats.heartbeat_timeouts); raw_free(&r);
}
static void raw_no_pong(ServerPollBackend backend) {
    Raw r; raw_init(&r, backend, true); PeerFrame probe; CHECK(raw_read(&r, &probe) && probe.type == PEER_PING);
    for (unsigned i = 1; i <= 8; i++) {
        uint8_t payload[8] = {(uint8_t)i}; raw_send(&r, PEER_PING, payload, 8); raw_send(&r, PEER_SEND, NULL, 0); pause_ms(20);
    }
    await_frames(&r.nodes[0], 8); CHECK(view(&r.nodes[0]).stats.heartbeat_received == 8);
    View v = await_down(&r.nodes[0], 1, 1); CHECK(v.reason[1] == PEER_TIMEOUT && !v.stats.pongs_received);
    raw_free(&r);
}
int main(void) {
    unsigned tests = 0;
    for (unsigned b = 0; b < 2; b++) {
        ServerPollBackend backend = b ? SERVER_POLL_PORTABLE : SERVER_POLL_AUTO;
        for (unsigned mode = 0; mode < 3; mode++) { outage(backend, mode); tests++; }
        isolation(backend); tests++; local_pause(backend); tests++; legacy(backend); tests++;
        raw_replies(backend); tests++;
        for (unsigned mode = 0; mode < 8; mode++) { raw_bad(backend, mode); tests++; }
        raw_oom(backend); tests++; raw_no_pong(backend); tests++;
    }
    printf("peer heartbeat network: %u passed\n", tests); return 0;
}
