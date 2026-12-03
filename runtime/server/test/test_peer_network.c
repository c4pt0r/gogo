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

enum { SHARDS = 16 };
typedef struct View {
    ServerPeerInfo info[3], down[3];
    unsigned ups[3], downs[3], frames[3], command_done[SHARDS];
    unsigned shard[3], down_shard[3]; /* the shard of the last up/down per peer */
    PeerResult command_result[SHARDS];
    bool active[3], drained[SHARDS];
    char last[3][96];
    ServerPeerNetworkStats stats, shard_stats[SHARDS];
} View;
typedef struct Node Node;
/* One I/O shard of a node: its network, thread and command inbox. */
typedef struct Shard {
    Node *node; unsigned index;
    ServerPeerNetwork *net;
    ServerInbox *commands;
    ServerProducer *producer;
    pthread_t thread;
    int fail_alloc;
    ServerPeerDiag diag[128]; /* guarded by node mu, refreshed by the owner */
    unsigned diag_count;
} Shard;
struct Node {
    HostFixture disk;
    ServerPeerHost *host;
    ServerPeerControl *control; /* NULL with one shard: the network's own */
    unsigned shards; /* I/O shards (design section 7), 1 by default */
    Shard shard[SHARDS];
    pthread_mutex_t mu;
    View view;
    unsigned id;
    bool hold[3]; /* atomic: set by the test, read by down */
    bool wide; /* advertise and require the wide identity profile */
};
enum { CMD_SEND, CMD_FAIL, CMD_ACK, CMD_OOM_SEND, CMD_LEAVE, CMD_QUIESCE, CMD_STOP };
typedef struct Command { unsigned kind, target; ServerPeerToken token; char text[96]; } Command;
static uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t)); return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static void pause_short(void) { struct timespec t = {.tv_nsec = 1000000}; nanosleep(&t, NULL); }
static unsigned peer_id(const ServerPeerInfo *info) { CHECK(info->peer.bytes[0] >= 1 && info->peer.bytes[0] <= 3); return info->peer.bytes[0]-1; }
static unsigned shard_of(Node *n, ServerPeerNetwork *net) {
    for (unsigned s = 0; s < n->shards; ++s) if (n->shard[s].net == net) return s;
    CHECK(!"callback from an unknown network"); return 0;
}
static void *allocate(void *ctx, size_t bytes) { Shard *s = ctx; return __atomic_exchange_n(&s->fail_alloc, 0, __ATOMIC_RELAXED) ? NULL : malloc(bytes); }
static void deallocate(void *ctx, void *p, size_t bytes) { (void)ctx; (void)bytes; free(p); }
static ssize_t fragment(void *ctx, int fd, const void *data, size_t size) {
    (void)ctx; if (size > 7) size = 7;
#ifdef MSG_NOSIGNAL
    return send(fd, data, size, MSG_NOSIGNAL);
#else
    return send(fd, data, size, 0);
#endif
}
static PeerResult send_text(Node *n, ServerPeerNetwork *net, const ServerPeerToken *t, const char *text) {
    PeerFrame f = {.type = PEER_SEND, .source = n->id, .target = 100, .source_boot = 1, .target_boot = 2,
        .payload = (const uint8_t *)text, .payload_bytes = (uint32_t)strlen(text)};
    return server_peer_network_send(net, t, &f);
}
static PeerResult up(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info) {
    Node *n = ctx; unsigned id = peer_id(info), shard = shard_of(n, net);
    pthread_mutex_lock(&n->mu); CHECK(!n->view.active[id]); n->view.info[id] = *info; n->view.ups[id]++; n->view.active[id] = true;
    n->view.shard[id] = shard; pthread_mutex_unlock(&n->mu);
    return send_text(n, net, &info->token, "hello");
}
static PeerResult frame(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, const PeerFrame *f) {
    Node *n = ctx; unsigned id = peer_id(info), shard = shard_of(n, net);
    CHECK(f->type == PEER_SEND && f->source == id+1 && f->source_boot == 1 && f->target_boot == 2 && f->payload_bytes < 96);
    pthread_mutex_lock(&n->mu); CHECK(n->view.active[id] && n->view.shard[id] == shard); n->view.frames[id]++;
    memcpy(n->view.last[id], f->payload, f->payload_bytes); n->view.last[id][f->payload_bytes] = 0;
    pthread_mutex_unlock(&n->mu); return PEER_OK;
}
static void down(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, PeerResult why) {
    (void)why; Node *n = ctx; unsigned id = peer_id(info), shard = shard_of(n, net);
    pthread_mutex_lock(&n->mu); CHECK(n->view.active[id] && n->view.shard[id] == shard); n->view.down[id] = *info; n->view.downs[id]++;
    n->view.active[id] = false; n->view.down_shard[id] = shard; pthread_mutex_unlock(&n->mu);
    if (!__atomic_load_n(&n->hold[id], __ATOMIC_SEQ_CST)) CHECK(server_peer_network_cleaned(net, &info->token) == PEER_OK);
}
static View view(Node *n) {
    pthread_mutex_lock(&n->mu); View v = n->view; pthread_mutex_unlock(&n->mu);
    memset(&v.stats, 0, sizeof v.stats);
    for (unsigned s = 0; s < n->shards; ++s) server_peer_network_stats_add(&v.stats, &v.shard_stats[s]);
    return v;
}
static bool drained(Node *n) {
    View v = view(n); for (unsigned s = 0; s < n->shards; ++s) if (!v.drained[s]) return false;
    return true;
}
static void *run(void *ctx) {
    Shard *x = ctx; Node *n = x->node; bool stopped = false;
    while (!stopped) {
        ServerMessage *m = server_inbox_take(x->commands, 16, SIZE_MAX);
        while (m) {
            ServerMessage *next = server_message_next(m); Command local;
            CHECK(server_message_length(m) == sizeof local); memcpy(&local, server_message_data(m), sizeof local);
            const Command *c = &local; PeerResult r = PEER_OK;
            if (c->kind == CMD_STOP) stopped = true;
            else if (c->kind == CMD_ACK) r = server_peer_network_cleaned(x->net, &c->token);
            else if (c->kind == CMD_FAIL) r = server_peer_network_fail(x->net, &c->token, PEER_CLOSED);
            else if (c->kind == CMD_QUIESCE) { server_peer_network_quiesce(x->net); server_peer_network_leave(x->net); }
            else if (c->kind == CMD_LEAVE) {
                server_peer_network_quiesce(x->net);
                CHECK(send_text(n, x->net, &c->token, "before leave") == PEER_OK);
                server_peer_network_leave(x->net); server_peer_network_leave(x->net);
                CHECK(send_text(n, x->net, &c->token, "after leave") == PEER_CLOSED);
            }
            else {
                if (c->kind == CMD_OOM_SEND) __atomic_store_n(&x->fail_alloc, 1, __ATOMIC_RELAXED);
                r = send_text(n, x->net, &c->token, c->text);
            }
            pthread_mutex_lock(&n->mu); n->view.command_result[x->index] = r; n->view.command_done[x->index]++; pthread_mutex_unlock(&n->mu);
            server_message_release(m); m = next;
        }
        server_inbox_ack(x->commands);
        if (stopped) break;
        /* Other shards' changes do not wake shard 0, which reports the
         * shared diagnostics: it refreshes them often. */
        CHECK(server_peer_network_step(x->net, n->shards > 1 && !x->index ? 20 : 1000) == SERVER_OK);
        ServerPeerNetworkStats stats; server_peer_network_stats(x->net, &stats);
        bool done = server_peer_network_drained(x->net);
        uint32_t cursor = 0, capacity = server_peer_network_diag_capacity(x->net); ServerPeerDiag d;
        pthread_mutex_lock(&n->mu); n->view.shard_stats[x->index] = stats; n->view.drained[x->index] = done; x->diag_count = 0;
        while (server_peer_network_diag_next(x->net, &cursor, &d)) {
            CHECK(x->diag_count < 128 && cursor <= capacity); x->diag[x->diag_count++] = d;
            CHECK(!x->index || d.kind == SERVER_PEER_DIAG_PENDING); /* other shards report their pending ends only */
        }
        pthread_mutex_unlock(&n->mu);
    }
    server_peer_network_stop(x->net);
    CHECK(server_peer_network_step(x->net, 0) == SERVER_CLOSED);
    return NULL;
}
static PeerResult command_on(Node *n, unsigned shard, unsigned kind, unsigned target, const ServerPeerToken *token, const char *text) {
    Shard *x = &n->shard[shard];
    Command c = {.kind = kind, .target = target}; if (token) c.token = *token; if (text) strcpy(c.text, text);
    unsigned done = view(n).command_done[shard]; ServerTag tag = {.session_slot = SERVER_NO_SESSION};
    CHECK(server_inbox_post(x->producer, &tag, &c, sizeof c) == SERVER_OK);
    uint64_t until = now_ms()+10000;
    for (;;) { View v = view(n); if (v.command_done[shard] > done) return v.command_result[shard]; CHECK(now_ms() < until); pause_short(); }
}
/* A token's commands run on the shard its session lives (or lived) on. */
static unsigned token_shard(Node *n, unsigned target, const ServerPeerToken *token) {
    View v = view(n);
    if (token && v.ups[target] && v.info[target].token.generation == token->generation &&
        peer128_equal(&v.info[target].token.session, &token->session)) return v.shard[target];
    if (token && v.downs[target] && v.down[target].token.generation == token->generation &&
        peer128_equal(&v.down[target].token.session, &token->session)) return v.down_shard[target];
    return v.shard[target];
}
static PeerResult command(Node *n, unsigned kind, unsigned target, const ServerPeerToken *token, const char *text) {
    if (kind == CMD_LEAVE) { /* the token's shard sends; every shard leaves */
        unsigned home = token_shard(n, target, token); PeerResult r = command_on(n, home, kind, target, token, text);
        for (unsigned s = 0; s < n->shards; ++s) if (s != home) CHECK(command_on(n, s, CMD_QUIESCE, 0, NULL, NULL) == PEER_OK);
        return r;
    }
    return command_on(n, token_shard(n, target, token), kind, target, token, text);
}
static void hold(Node *n, unsigned target) { __atomic_store_n(&n->hold[target], true, __ATOMIC_SEQ_CST); }
static void start(Node *n, ServerPollBackend backend) {
    n->host = open_host(&n->disk.config);
    if (!n->shards) n->shards = 1;
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c); c.reactor.backend = backend;
    c.reactor.io_bytes_per_pass = 17; c.reactor.socket_ops.write = fragment;
    if (n->wide) { c.capabilities |= PEER_CAP_WIDE; c.required |= PEER_CAP_WIDE | PEER_CAP_REF64; }
    n->control = NULL;
    if (n->shards > 1) CHECK(server_peer_control_new(n->host, &c, n->shards, &n->control) == SERVER_OK);
    for (unsigned s = 0; s < n->shards; ++s) {
        Shard *x = &n->shard[s]; x->node = n; x->index = s;
        ServerInboxLimits limits = {.generation = 1, .max_items = 16, .max_bytes = 65536, .max_payload = sizeof(Command), .max_producers = 1};
        CHECK(server_inbox_new(&limits, NULL, &x->commands) == SERVER_OK && server_producer_new(x->commands, 1, &x->producer) == SERVER_OK);
        ServerAllocator a = {x, allocate, deallocate}; c.reactor.allocator = &a;
        c.command_fd = server_inbox_fd(x->commands); c.control = n->control; c.shard = s;
        ServerPeerCallbacks callbacks = {n, up, frame, down};
        CHECK(server_peer_network_new(n->host, &c, &callbacks, &x->net) == SERVER_OK);
    }
    for (unsigned s = 0; s < n->shards; ++s) CHECK(!pthread_create(&n->shard[s].thread, NULL, run, &n->shard[s]));
}
static void stop(Node *n) {
    for (unsigned s = 0; s < n->shards; ++s) CHECK(command_on(n, s, CMD_STOP, 0, NULL, NULL) == PEER_OK && !pthread_join(n->shard[s].thread, NULL));
    for (unsigned s = 0; s < n->shards; ++s) {
        Shard *x = &n->shard[s]; server_peer_network_free(x->net); x->net = NULL;
        server_producer_free(x->producer); server_inbox_free(x->commands);
    }
    server_peer_control_free(n->control); n->control = NULL;
    server_peer_host_close(n->host); n->host = NULL;
}
static unsigned shards = 1; /* of every node a test prepares */
static void prepare(Node nodes[3]) {
    int reserved[3]; uint16_t ports[3];
    for (unsigned i = 0; i < 3; i++) {
        Node *n = &nodes[i]; memset(n, 0, sizeof *n); n->id = i+1; n->shards = shards; fixture_new(&n->disk); CHECK(!pthread_mutex_init(&n->mu, NULL));
        Peer128 id = {{i+1}}; char path[2048], text[64]; fixture_path(&n->disk, "peer.id", path); id_text(&id, text); put_file(path, text, strlen(text));
        reserved[i] = socket(AF_INET, SOCK_STREAM, 0); CHECK(reserved[i] >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}}; socklen_t len = sizeof addr;
        CHECK(!bind(reserved[i], (struct sockaddr *)&addr, sizeof addr) && !getsockname(reserved[i], (struct sockaddr *)&addr, &len)); ports[i] = ntohs(addr.sin_port);
    }
    for (unsigned i = 0; i < 3; i++) {
        ServerPeerConfig *c = &nodes[i].disk.config; c->listen.port = c->advertise.port = ports[i]; c->handshake_ms = 2000;
        strcpy(c->psk_file, nodes[0].disk.key);
        for (unsigned j = 0; j < 3; j++) if (i != j) c->peers[c->peer_count++] = (ServerPeerSeed){{{j+1}}, {{127,0,0,1},ports[j]}};
        close(reserved[i]);
    }
}
static void await_mesh(Node nodes[3]) {
    uint64_t until = now_ms()+10000;
    for (;;) {
        bool ready = true;
        for (unsigned i = 0; i < 3; i++) { View v = view(&nodes[i]); for (unsigned j = 0; j < 3; j++) if (i != j && (!v.active[j] || !v.frames[j])) ready = false; }
        if (ready) return;
        CHECK(now_ms() < until); pause_short();
    }
}
static void expect_text(Node *n, unsigned from, const char *text) {
    uint64_t until = now_ms()+10000;
    while (strcmp(view(n).last[from], text)) { CHECK(now_ms() < until); pause_short(); }
}
static void await_down(Node *n, unsigned from, unsigned count) {
    uint64_t until = now_ms()+10000;
    while (view(n).downs[from] < count) { CHECK(now_ms() < until); pause_short(); }
}
static int raw_connect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
    CHECK(!connect(fd, (struct sockaddr *)&addr, sizeof addr)); return fd;
}
static void invalid_peer(Node *n, unsigned id) {
    int fd = raw_connect(n->disk.config.listen.port);
    PeerHello h = {.role = PEER_DIALER, .auth = PEER_HMAC, .capabilities = 7, .required = 1, .max_frame = PEER_FRAME_MAX,
        .cluster = n->disk.config.cluster, .peer = {{id}}, .boot = {{17}}, .nonce = {1}};
    uint8_t data[PEER_HELLO_BYTES]; CHECK(peer_hello_write(&h, data, sizeof data) == PEER_OK);
    CHECK(write(fd, data, sizeof data) == sizeof data);
    struct pollfd p = {.fd = fd, .events = POLLIN}; CHECK(poll(&p, 1, 5000) == 1);
    CHECK(read(fd, data, sizeof data) <= 0); close(fd);
}
static void mesh(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); for (unsigned i = 0; i < 3; i++) start(&nodes[i], backend); await_mesh(nodes);
    Node *a = &nodes[0], *b = &nodes[1], *c = &nodes[2]; View av = view(a), cv = view(c);
    CHECK(command(a, CMD_SEND, 1, &av.info[1].token, "A-B direct") == PEER_OK); expect_text(b, 0, "A-B direct");
    CHECK(command(c, CMD_SEND, 0, &cv.info[0].token, "C-A direct") == PEER_OK); expect_text(a, 2, "C-A direct");
    invalid_peer(b, 99); invalid_peer(b, 1); /* unknown and duplicate; preserve healthy A-B */
    CHECK(view(a).ups[1] == 1 && !view(a).downs[1]);
    /* Keep A's old routes deliberately uncleared across B's process boot. */
    hold(a, 1); ServerPeerInfo old_b = view(a).info[1];
    stop(b); await_down(a, 1, 1); await_down(c, 1, 1);
    CHECK(command(a, CMD_SEND, 2, &av.info[2].token, "A-C survives") == PEER_OK); expect_text(c, 0, "A-C survives");
    start(b, backend);
    uint64_t until = now_ms()+200; while (now_ms() < until) pause_short();
    CHECK(!view(a).active[1] && view(a).ups[1] == 1);
    CHECK(command(a, CMD_ACK, 1, &old_b.token, NULL) == PEER_OK); await_mesh(nodes);
    View fresh = view(a); CHECK(!peer128_equal(&old_b.boot, &fresh.info[1].boot));
    CHECK(fresh.info[1].token.generation > old_b.token.generation && !peer128_equal(&old_b.token.session, &fresh.info[1].token.session));
    CHECK(command(a, CMD_ACK, 1, &old_b.token, NULL) == PEER_STALE);
    CHECK(command(a, CMD_FAIL, 1, &old_b.token, NULL) == PEER_STALE);
    CHECK(command(a, CMD_SEND, 1, &old_b.token, "stale") == PEER_STALE);
    CHECK(command(a, CMD_SEND, 1, &fresh.info[1].token, "new B") == PEER_OK); expect_text(b, 0, "new B");
    /* Allocation rejection fences only A-B and publishes reliable down. */
    CHECK(command(a, CMD_OOM_SEND, 1, &fresh.info[1].token, "drop-me") == PEER_CLOSED); await_down(a, 1, 2);
    CHECK(view(a).active[2] && !view(a).downs[2]);
    CHECK(command(a, CMD_SEND, 2, &av.info[2].token, "A-C after OOM") == PEER_OK); expect_text(c, 0, "A-C after OOM");
    for (unsigned i = 0; i < 3; i++) { View v = view(&nodes[i]); CHECK(v.stats.io.partial_writes && v.stats.io.rx_frames); stop(&nodes[i]); }
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
/* An idle mesh plans no dials: a plan that changes nothing must not move
 * the control serial, or every shard's plan makes the others plan again
 * (taking the control lock and scanning every peer on every pass). */
static void idle_plans(void) {
    Node nodes[3]; prepare(nodes); for (unsigned i = 0; i < 3; i++) start(&nodes[i], SERVER_POLL_AUTO); await_mesh(nodes);
    uint64_t settle = now_ms()+2500; while (now_ms() < settle) pause_short();
    uint64_t before[3]; for (unsigned i = 0; i < 3; i++) before[i] = view(&nodes[i]).stats.dial_plans;
    uint64_t until = now_ms()+2500; while (now_ms() < until) pause_short();
    for (unsigned i = 0; i < 3; i++) {
        uint64_t plans = view(&nodes[i]).stats.dial_plans-before[i];
        if (plans) { fprintf(stderr, "idle_plans: node %u planned %llu times idle\n", i, (unsigned long long)plans); CHECK(false); }
    }
    for (unsigned i = 0; i < 3; i++) stop(&nodes[i]);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static void pending_limit(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *n = &nodes[2]; n->disk.config.peer_count = 0; n->disk.config.max_pending = 2; n->disk.config.handshake_ms = 120;
    start(n, backend); int sockets[12];
    for (unsigned i = 0; i < 12; i++) {
        sockets[i] = raw_connect(n->disk.config.listen.port);
        if (i < 2) CHECK(write(sockets[i], "\154\000", 2) == 2); /* incomplete HELLO length */
    }
    uint64_t until = now_ms()+5000;
    while (view(n).stats.rejected < 12) { CHECK(now_ms() < until && view(n).stats.pending <= 2); pause_short(); }
    for (unsigned i = 0; i < 12; i++) close(sockets[i]);
    CHECK(!view(n).stats.active && !view(n).stats.authenticated);
    stop(n);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static void refused_and_wrong_key(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1;
    strcpy(b->disk.config.psk_file, b->disk.key);
    start(a, backend); uint64_t until = now_ms()+5000;
    while (!view(a).stats.rejected) { CHECK(now_ms() < until); pause_short(); } /* SO_ERROR refusal */
    start(b, backend); until = now_ms()+5000;
    while (!view(b).stats.rejected) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!view(a).stats.authenticated && !view(b).stats.authenticated && !view(a).ups[1] && !view(b).ups[0]);
    stop(b); strcpy(b->disk.config.psk_file, a->disk.key); start(b, backend);
    until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(a).ups[1] == 1 && view(b).ups[0] == 1);
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
/* Compact and wide identity profiles never form a session, in either
 * dial direction; the refusal is counted and no Actor route is announced. */
static void profile_mismatch(ServerPollBackend backend) {
    for (unsigned wide_dialer = 0; wide_dialer < 2; wide_dialer++) {
        Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
        a->disk.config.peer_count = b->disk.config.peer_count = 1;
        a->wide = wide_dialer; b->wide = !wide_dialer; /* A (lower PeerID) dials */
        start(b, backend); start(a, backend); /* B listens first: every rejection is a handshake */
        uint64_t until = now_ms()+5000;
        /* The acceptor reads the dialer's HELLO before sending its own, so it
         * diagnoses PEER_PROFILE; the dialer only sees the connection close. */
        while (view(b).stats.profile_rejected < 2 || view(a).stats.rejected < 2) { CHECK(now_ms() < until); pause_short(); }
        View av = view(a), bv = view(b);
        CHECK(bv.stats.rejected >= bv.stats.profile_rejected && !av.stats.profile_rejected);
        /* An inconsistent wide claim from the wrong cluster fails on the
         * cluster check first: not counted as a profile refusal. */
        stop(a); /* no concurrent retries while B's counters are compared */
        uint64_t before = view(b).stats.profile_rejected, rejected = view(b).stats.rejected;
        int fd = raw_connect(b->disk.config.listen.port);
        PeerHello h = {.role = PEER_DIALER, .auth = PEER_HMAC, .capabilities = 7 | PEER_CAP_WIDE, .required = 1,
            .max_frame = PEER_FRAME_MAX, .cluster = {{0x5a}}, .peer = {{1}}, .boot = {{17}}, .nonce = {1}};
        uint8_t data[PEER_HELLO_BYTES]; CHECK(peer_hello_write(&h, data, sizeof data) == PEER_PROFILE);
        h.capabilities &= ~PEER_CAP_WIDE; CHECK(peer_hello_write(&h, data, sizeof data) == PEER_OK);
        data[13] |= (uint8_t)(PEER_CAP_WIDE >> 8);
        CHECK(write(fd, data, sizeof data) == sizeof data);
        struct pollfd p = {.fd = fd, .events = POLLIN}; CHECK(poll(&p, 1, 5000) == 1);
        CHECK(read(fd, data, sizeof data) <= 0); close(fd);
        while (view(b).stats.rejected == rejected) { CHECK(now_ms() < until); pause_short(); }
        CHECK(view(b).stats.profile_rejected == before);
        start(a, backend);
        CHECK(!av.stats.authenticated && !bv.stats.authenticated && !av.ups[1] && !bv.ups[0]);
        CHECK(!av.stats.active && !bv.stats.active);
        stop(b); b->wide = a->wide; start(b, backend); until = now_ms()+10000;
        while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) { CHECK(now_ms() < until); pause_short(); }
        CHECK(view(a).ups[1] == 1 && view(b).ups[0] == 1);
        CHECK(!!(view(a).info[1].negotiated.capabilities & PEER_CAP_WIDE) == a->wide);
        if (a->wide) CHECK(view(a).info[1].negotiated.ref_bits == 64);
        stop(a); stop(b);
        for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
    }
}
static void setup_rollback(void) {
    Node nodes[3]; prepare(nodes); Node *n = &nodes[0]; n->disk.config.peer_count = 0;
    n->host = open_host(&n->disk.config);
    int busy = socket(AF_INET, SOCK_STREAM, 0); CHECK(busy >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(n->disk.config.listen.port), .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
    CHECK(!bind(busy, (struct sockaddr *)&addr, sizeof addr) && !listen(busy, 1));
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c); ServerPeerCallbacks cb = {n, up, frame, down};
    ServerPeerNetwork *net = (void *)1;
    CHECK(server_peer_network_new(n->host, &c, &cb, &net) == SERVER_IO && !net);
    CHECK(fcntl(busy, F_GETFD) >= 0); close(busy);
    c.rx_bytes = 1; CHECK(server_peer_network_new(n->host, &c, &cb, &net) == SERVER_INVALID && !net);
    server_peer_network_defaults(&c);
    CHECK(server_peer_network_new(n->host, &c, &cb, &net) == SERVER_OK); server_peer_network_free(net);
    CHECK(server_peer_network_new(n->host, &c, &cb, &net) == SERVER_OK); server_peer_network_free(net);
    server_peer_host_close(n->host);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static void incoming_cleanup_gate(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1; start(a, backend); start(b, backend);
    uint64_t until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) { CHECK(now_ms() < until); pause_short(); }
    ServerPeerInfo old_a = view(b).info[0], old_b = view(a).info[1]; unsigned frames = view(b).frames[0];
    hold(b, 0); stop(a); await_down(b, 0, 1); start(a, backend);
    until = now_ms()+5000;
    while (!view(b).stats.pending) { CHECK(now_ms() < until); pause_short(); }
    /* Canonical dialer is already reconnecting while the acceptor's old
     * workers have not ACKed. Authentication alone cannot publish routes. */
    until = now_ms()+150; while (now_ms() < until) pause_short();
    CHECK(!view(a).active[1] && !view(b).active[0] && view(b).frames[0] == frames);
    CHECK(command(b, CMD_ACK, 0, &old_a.token, NULL) == PEER_OK);
    until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || view(b).frames[0] == frames) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(b).info[0].token.generation > old_a.token.generation && !peer128_equal(&view(b).info[0].boot, &old_a.boot));
    CHECK(command(a, CMD_FAIL, 1, &old_b.token, NULL) == PEER_STALE); /* new controller may reuse generation 1, but never SessionID */
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static void owner_leave(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1; start(a, backend); start(b, backend);
    uint64_t until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) {
        CHECK(now_ms() < until); pause_short();
    }
    ServerPeerInfo old = view(a).info[1];
    CHECK(command(a, CMD_LEAVE, 1, &old.token, NULL) == PEER_OK);
    while (!drained(a) || !view(b).stats.leave_received) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(a).stats.leave_sent == 1 && view(b).stats.leave_received == 1);
    CHECK(!view(b).active[0] && view(b).downs[0] == 1 && !strcmp(view(b).last[0], "before leave"));
    CHECK(!view(a).stats.io.tx_held_bytes);
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
typedef bool (*DiagMatch)(const ServerPeerDiag *, const void *);
static bool diag_find(Node *n, DiagMatch match, const void *arg, ServerPeerDiag *out, unsigned *total) {
    pthread_mutex_lock(&n->mu); bool found = false; unsigned count = 0;
    for (unsigned s = 0; s < n->shards; ++s) for (unsigned i = 0; i < n->shard[s].diag_count; ++i) {
        const ServerPeerDiag *d = &n->shard[s].diag[i];
        if (match(d, arg)) { if (!found && out) *out = *d; found = true; count++; }
    }
    pthread_mutex_unlock(&n->mu); if (total) *total = count; return found;
}
static ServerPeerDiag diag_wait(Node *n, DiagMatch match, const void *arg) {
    uint64_t until = now_ms()+10000; ServerPeerDiag d;
    while (!diag_find(n, match, arg, &d, NULL)) { CHECK(now_ms() < until); pause_short(); }
    return d;
}
static bool is_kind(const ServerPeerDiag *d, const void *kind) { return d->kind == *(const uint8_t *)kind; }
typedef struct RivalQuery { Peer128 peer, rival; uint8_t state; } RivalQuery;
static bool rival_match(const ServerPeerDiag *d, const void *arg) {
    const RivalQuery *q = arg;
    return d->kind == SERVER_PEER_DIAG_CONFLICT && d->role == SERVER_PEER_CONFLICT_PEER && peer128_equal(&d->peer, &q->peer) &&
        peer128_equal(&d->other_boot, &q->rival) && (!q->state || d->state == q->state);
}
static bool rival_match_any(const ServerPeerDiag *d, const void *arg) {
    return d->kind == SERVER_PEER_DIAG_CONFLICT && d->role == SERVER_PEER_CONFLICT_PEER &&
        peer128_equal(&d->peer, &((const RivalQuery *)arg)->peer);
}
static void send_hello(Node *n, unsigned id, uint8_t boot) {
    int fd = raw_connect(n->disk.config.listen.port);
    PeerHello h = {.role = PEER_DIALER, .auth = PEER_HMAC, .capabilities = 7, .required = 1, .max_frame = PEER_FRAME_MAX,
        .cluster = n->disk.config.cluster, .peer = {{id}}, .boot = {{boot}}, .nonce = {1}};
    uint8_t data[PEER_HELLO_BYTES]; CHECK(peer_hello_write(&h, data, sizeof data) == PEER_OK);
    CHECK(write(fd, data, sizeof data) == sizeof data);
    struct pollfd p = {.fd = fd, .events = POLLIN}; CHECK(poll(&p, 1, 5000) == 1);
    CHECK(read(fd, data, sizeof data) <= 0); close(fd);
}
/* A rival HELLO for an active PeerID is diagnosed with both instances and
 * never evicts the healthy session. A matching PONG for a probe issued after
 * the rival appeared proves the active side alive; because an HMAC HELLO is
 * unauthenticated the rival is UNVERIFIED, never CONCURRENT. Otherwise an
 * ended, then replaced active session reads as a restart. Unverified rivals
 * use half the table, and one-shot floods cannot displace a recurring rival. */
static void identity_diagnostics(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1;
    a->disk.config.heartbeat_ms = b->disk.config.heartbeat_ms = 20;
    a->disk.config.heartbeat_timeout_ms = b->disk.config.heartbeat_timeout_ms = 2000;
    start(a, backend); start(b, backend);
    uint64_t until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) { CHECK(now_ms() < until); pause_short(); }
    ServerPeerInfo healthy = view(b).info[0];
    send_hello(b, 1, 17);
    RivalQuery q = {.peer = {{1}}, .rival = {{17}}, .state = SERVER_PEER_CONFLICT_UNVERIFIED};
    ServerPeerDiag d = diag_wait(b, rival_match, &q);
    CHECK(peer128_equal(&d.boot, &healthy.boot) && !d.verified && d.count == 1 && d.first_ms && d.last_ms >= d.first_ms);
    CHECK(view(b).stats.identity_conflicts == 1 && view(b).stats.conflicts_unverified == 1 && !view(b).stats.conflicts_concurrent);
    send_hello(b, 1, 17); send_hello(b, 1, 17); /* a recurring rival */
    CHECK(view(b).ups[0] == 1 && !view(b).downs[0] && view(a).ups[1] == 1 && !view(a).downs[1]);
    CHECK(command(b, CMD_SEND, 0, &healthy.token, "still healthy") == PEER_OK); expect_text(a, 1, "still healthy");
    uint8_t kind = SERVER_PEER_DIAG_CANDIDATE; d = diag_wait(b, is_kind, &kind);
    CHECK(d.state == SERVER_PEER_CAND_ACTIVE && d.connected && d.source == SERVER_PEER_SOURCE_STATIC &&
          peer128_equal(&d.boot, &healthy.boot) && d.result == PEER_OK);
    /* Churn: forty one-shot claims stay within the unverified half. */
    for (unsigned i = 0; i < 40; ++i) send_hello(b, 1, (uint8_t)(100+i));
    until = now_ms()+5000;
    while (view(b).stats.identity_conflicts < 43) { CHECK(now_ms() < until); pause_short(); }
    uint8_t conflict = SERVER_PEER_DIAG_CONFLICT, decision = SERVER_PEER_DIAG_DECISION; unsigned rivals = 0, decisions = 0;
    until = now_ms()+5000;
    while (rivals != SERVER_PEER_RIVALS/2) {
        CHECK(now_ms() < until); pause_short();
        (void)diag_find(b, is_kind, &conflict, NULL, &rivals); (void)diag_find(b, is_kind, &decision, NULL, &decisions);
        CHECK(rivals <= SERVER_PEER_RIVALS && decisions <= SERVER_PEER_DECISIONS);
    }
    CHECK(view(b).stats.conflicts_dropped >= 33 && !view(b).stats.conflicts_concurrent);
    q.state = 0; d = diag_wait(b, rival_match, &q); CHECK(d.count == 3); /* recurring rival survives */
    CHECK(view(b).ups[0] == 1 && !view(b).downs[0] && view(b).active[0]);
    stop(a); stop(b);
    /* Restart: no probe completes between the rival and the end of the active
     * session, so the rival is not proven concurrent; a new boot replaces it. */
    for (unsigned i = 0; i < 2; ++i) {
        nodes[i].disk.config.heartbeat_ms = 5000; nodes[i].disk.config.heartbeat_timeout_ms = 10000;
        memset(&nodes[i].view, 0, sizeof nodes[i].view);
    }
    start(a, backend); start(b, backend); until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0]) { CHECK(now_ms() < until); pause_short(); }
    ServerPeerInfo old = view(b).info[0];
    send_hello(b, 1, 18); q = (RivalQuery){.peer = {{1}}, .rival = {{18}}, .state = SERVER_PEER_CONFLICT_SUSPECT};
    d = diag_wait(b, rival_match, &q); CHECK(peer128_equal(&d.boot, &old.boot));
    stop(a); await_down(b, 0, 1);
    q.state = SERVER_PEER_CONFLICT_ENDED; (void)diag_wait(b, rival_match, &q);
    start(a, backend); until = now_ms()+10000;
    while (!view(b).active[0]) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!peer128_equal(&view(b).info[0].boot, &old.boot));
    q.state = SERVER_PEER_CONFLICT_REPLACED; (void)diag_wait(b, rival_match, &q);
    CHECK(view(b).stats.conflicts_replaced == 1 && !view(b).stats.conflicts_concurrent && !view(b).stats.conflicts_unverified);
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static size_t read_record(int fd, uint8_t *data, size_t capacity) {
    size_t have = 0, need = 4;
    while (have < need) {
        struct pollfd p = {.fd = fd, .events = POLLIN}; CHECK(poll(&p, 1, 5000) == 1);
        ssize_t r = read(fd, data+have, need-have); CHECK(r > 0); have += (size_t)r;
        if (have == 4) { need = 4+((size_t)data[0] | (size_t)data[1] << 8 | (size_t)data[2] << 16 | (size_t)data[3] << 24); CHECK(need <= capacity); }
    }
    return have;
}
/* A genuine PSK holder claiming PeerID 1 completes HELLO and AUTH, so the
 * acceptor claims the lease and sends READY, then freezes. Returns the socket. */
static int frozen_claim(Node *n, const char *key_path, uint8_t boot, PeerSession *s, PeerSessionLease *l) {
    char text[65] = {0}; FILE *f = fopen(key_path, "r"); CHECK(f && fread(text, 1, 64, f) == 64); fclose(f);
    uint8_t psk[PEER_PSK_BYTES];
    for (unsigned i = 0; i < 32; ++i) { unsigned v; CHECK(sscanf(text+2*i, "%2x", &v) == 1); psk[i] = (uint8_t)v; }
    Peer128 acceptor = {{2}}; CHECK(peer_lease_init(l, &acceptor) == PEER_OK);
    ServerPeerNetworkConfig defaults; server_peer_network_defaults(&defaults);
    PeerHello h = {.role = PEER_DIALER, .auth = PEER_HMAC, .capabilities = defaults.capabilities, .required = PEER_CAP_IDENTITY,
        .max_frame = PEER_FRAME_MAX, .cluster = n->disk.config.cluster, .peer = {{1}}, .boot = {{boot}}};
    CHECK(!getentropy(h.nonce, sizeof h.nonce));
    CHECK(peer_session_init(s, l, &h, psk, now_ms(), 10000) == PEER_OK);
    int fd = raw_connect(n->disk.config.listen.port); uint8_t data[PEER_FRAME_MAX]; size_t size;
    for (unsigned received = 0; received < 3;) {
        CHECK(peer_session_output(s, data, sizeof data, &size) == PEER_OK);
        if (size) {
            CHECK(write(fd, data, size) == (ssize_t)size && peer_session_sent(s) == PEER_OK);
            if (size == PEER_AUTH_BYTES) { while (received < 3) { (void)read_record(fd, data, sizeof data); received++; } break; }
            continue;
        }
        size = read_record(fd, data, sizeof data); received++;
        PeerFrame frame; bool has; CHECK(peer_session_receive(s, data, size, &frame, &has) == PEER_OK && !has);
    }
    return fd; /* HELLO, AUTH and the acceptor's READY have arrived: lease is CLAIMED */
}
/* A rival seen while the lease is only CLAIMED is attributed to the claimant
 * boot. When the claimant times out and the rival's own boot then becomes
 * active, it reads as REPLACED and later PONGs never make it a duplicate. */
static void claimed_rival(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1; b->disk.config.handshake_ms = 700;
    a->disk.config.heartbeat_ms = b->disk.config.heartbeat_ms = 20;
    a->disk.config.heartbeat_timeout_ms = b->disk.config.heartbeat_timeout_ms = 2000;
    start(b, backend);
    PeerSession claimant; PeerSessionLease lease; int fd = frozen_claim(b, nodes[0].disk.key, 21, &claimant, &lease);
    start(a, backend); /* A dials B while the frozen claim holds the lease */
    RivalQuery any = {.peer = {{1}}}; ServerPeerDiag d;
    uint64_t until = now_ms()+10000;
    for (;;) {
        if (diag_find(b, rival_match_any, &any, &d, NULL)) break;
        CHECK(now_ms() < until && !view(b).active[0]); pause_short();
    }
    Peer128 claim = {{21}};
    CHECK(peer128_equal(&d.boot, &claim) && peer128_valid(&d.other_boot) && d.state == SERVER_PEER_CONFLICT_SUSPECT);
    while (!view(b).active[0]) { CHECK(now_ms() < until); pause_short(); }
    ServerPeerInfo active = view(b).info[0]; CHECK(peer128_equal(&active.boot, &d.other_boot));
    uint64_t pongs = view(b).stats.pongs_received;
    while (view(b).stats.pongs_received < pongs+5) { CHECK(now_ms() < until); pause_short(); }
    RivalQuery replaced = {.peer = {{1}}, .rival = active.boot, .state = SERVER_PEER_CONFLICT_REPLACED};
    (void)diag_wait(b, rival_match, &replaced);
    CHECK(!view(b).stats.conflicts_concurrent && !view(b).stats.conflicts_unverified && view(b).stats.conflicts_replaced >= 1);
    CHECK(view(b).ups[0] == 1);
    peer_session_fail(&claimant, PEER_CLOSED); close(fd);
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
typedef struct CandidateQuery { Peer128 peer; uint8_t decision, reason; } CandidateQuery;
static bool candidate_match(const ServerPeerDiag *d, const void *arg) {
    const CandidateQuery *q = arg;
    return d->kind == SERVER_PEER_DIAG_CANDIDATE && peer128_equal(&d->peer, &q->peer) &&
        (!q->decision || (d->decision == q->decision && d->reason == q->reason));
}
static bool pending_handshake(const ServerPeerDiag *d, const void *arg) {
    (void)arg; return d->kind == SERVER_PEER_DIAG_PENDING && d->state == SERVER_PEER_PEND_HANDSHAKE &&
        d->role == SERVER_PEER_ROLE_DIAL && d->deadline_ms > d->first_ms;
}
static bool timeout_outcome(const ServerPeerDiag *d, const void *arg) {
    (void)arg; return d->kind == SERVER_PEER_DIAG_DECISION && d->decision == SERVER_PEER_DECISION_FAILED &&
        d->result == PEER_TIMEOUT && d->role == SERVER_PEER_ROLE_DIAL;
}
/* Two silent listeners accept TCP but never answer HELLO. With one pending
 * slot the second candidate is visibly deferred by the dial budget, and the
 * first attempt's handshake deadline and timeout outcome are observable. */
static void dial_budget_diagnostics(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0]; int silent[2];
    for (unsigned i = 0; i < 2; ++i) {
        silent[i] = socket(AF_INET, SOCK_STREAM, 0); CHECK(silent[i] >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}}; socklen_t len = sizeof addr;
        CHECK(!bind(silent[i], (struct sockaddr *)&addr, sizeof addr) && !listen(silent[i], 8) &&
              !getsockname(silent[i], (struct sockaddr *)&addr, &len));
        a->disk.config.peers[i] = (ServerPeerSeed){{{(uint8_t)(5+i)}}, {{127,0,0,1}, ntohs(addr.sin_port)}};
    }
    a->disk.config.peer_count = 2; a->disk.config.max_pending = 1; a->disk.config.handshake_ms = 300;
    start(a, backend);
    ServerPeerDiag pending = diag_wait(a, pending_handshake, NULL);
    /* One deadline: connect_ms (fixture 1000) then handshake_ms from connect. */
    CHECK(pending.deadline_ms-pending.first_ms <= 1300 && (pending.peer.bytes[0] == 5 || pending.peer.bytes[0] == 6));
    CandidateQuery other = {.peer = {{(uint8_t)(pending.peer.bytes[0] == 5 ? 6 : 5)}},
        .decision = SERVER_PEER_DECISION_DEFERRED, .reason = SERVER_PEER_REASON_PENDING_FULL};
    ServerPeerDiag d = diag_wait(a, candidate_match, &other);
    CHECK(d.source == SERVER_PEER_SOURCE_STATIC && d.state != SERVER_PEER_CAND_ACTIVE && view(a).stats.dial_deferred);
    (void)diag_wait(a, timeout_outcome, NULL);
    CHECK(view(a).stats.pending_timeouts && view(a).stats.pending <= 1 && !view(a).stats.authenticated);
    CandidateQuery first = {.peer = pending.peer}; d = diag_wait(a, candidate_match, &first);
    uint64_t until = now_ms()+5000;
    while (d.result != PEER_TIMEOUT || !d.failures) {
        CHECK(now_ms() < until); pause_short(); CHECK(diag_find(a, candidate_match, &first, &d, NULL));
    }
    stop(a); close(silent[0]); close(silent[1]);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
/* I/O shards (design §7.2): the dialer's connection lives on the shard its
 * peer slot maps to, an accepted one on the shard server_peer_shard_for
 * names for its accept index, both for the whole session; a reconnect is a
 * new connection and lands on the next shard, taking over the peer's lease
 * from the old shard. */
static void shard_placement(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes); Node *a = &nodes[0], *b = &nodes[1];
    a->disk.config.peer_count = b->disk.config.peer_count = 1;
    start(b, backend); start(a, backend); /* B listens first: A's first dial is B's accept 0 */
    uint64_t until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || !view(a).frames[1] || !view(b).frames[0]) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(a).shard[1] == server_peer_shard_for(shards, 0) && view(b).shard[0] == server_peer_shard_for(shards, 0));
    ServerPeerInfo old = view(b).info[0]; unsigned first = view(b).shard[0];
    stop(a); await_down(b, 0, 1); CHECK(view(b).down_shard[0] == first);
    memset(&a->view, 0, sizeof a->view); start(a, backend);
    until = now_ms()+10000;
    while (!view(a).active[1] || !view(b).active[0] || view(b).frames[0] < 2) { CHECK(now_ms() < until); pause_short(); }
    View bv = view(b);
    CHECK(bv.shard[0] == server_peer_shard_for(shards, 1) && bv.info[0].token.generation > old.token.generation);
    if (shards > 1) CHECK(bv.shard[0] != first); /* the lease moved between shards */
    CHECK(command(b, CMD_SEND, 0, &bv.info[0].token, "after move") == PEER_OK); expect_text(a, 1, "after move");
    CHECK(command(b, CMD_SEND, 0, &old.token, "stale") == PEER_STALE);
    stop(a); stop(b);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
static bool readable_eof(int fd, int ms) {
    struct pollfd p = {.fd = fd, .events = POLLIN}; if (poll(&p, 1, ms) != 1) return false;
    char byte; return read(fd, &byte, 1) == 0;
}
/* An accepted descriptor passed to a shard that stops taking connections
 * before it read a byte is closed there, and its admission is returned: with
 * max_pending 1, the next connection is admitted again. Driven by hand, no
 * threads, so the hand-off is still queued when shard 1 quiesces. */
static void handoff_dropped(void) {
    Node nodes[3]; prepare(nodes); Node *n = &nodes[0]; n->disk.config.peer_count = 0; n->disk.config.max_pending = 1;
    n->host = open_host(&n->disk.config);
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c); ServerPeerCallbacks cb = {n, up, frame, down};
    ServerPeerControl *control; CHECK(server_peer_control_new(n->host, &c, 2, &control) == SERVER_OK);
    CHECK(server_peer_control_shards(control) == 2); ServerPeerNetwork *net[2];
    for (unsigned s = 0; s < 2; ++s) {
        c.control = control; c.shard = s; CHECK(server_peer_network_new(n->host, &c, &cb, &net[s]) == SERVER_OK);
        n->shard[s].net = net[s];
    }
    n->shards = 2;
    c.shard = 1; ServerPeerNetwork *twin = (void *)1; CHECK(server_peer_network_new(n->host, &c, &cb, &twin) == SERVER_BUSY && !twin);
    c.shard = 2; CHECK(server_peer_network_new(n->host, &c, &cb, &twin) == SERVER_INVALID);
    int first = raw_connect(n->disk.config.listen.port);
    ServerPeerNetworkStats s0, s1; uint64_t until = now_ms()+5000;
    do { CHECK(server_peer_network_step(net[0], 10) == SERVER_OK); server_peer_network_stats(net[0], &s0); CHECK(now_ms() < until); }
    while (!s0.accepted);
    CHECK(!s0.pending && !s0.rejected); /* passed to shard 1 (accept 0), not started here */
    int second = raw_connect(n->disk.config.listen.port); /* the admission is still held: refused */
    do { CHECK(server_peer_network_step(net[0], 10) == SERVER_OK); server_peer_network_stats(net[0], &s0); CHECK(now_ms() < until); }
    while (s0.accepted < 2);
    CHECK(s0.accept_refused == 1 && readable_eof(second, 2000)); close(second);
    CHECK(!readable_eof(first, 50)); /* queued, unread, open */
    server_peer_network_quiesce(net[1]); /* shard 1 closes its queue before taking it */
    CHECK(readable_eof(first, 2000)); close(first);
    server_peer_network_stats(net[1], &s1); CHECK(!s1.pending && !s1.accepted);
    int third = raw_connect(n->disk.config.listen.port); /* accept 1 maps to shard 0 */
    do { CHECK(server_peer_network_step(net[0], 10) == SERVER_OK); server_peer_network_stats(net[0], &s0); CHECK(now_ms() < until); }
    while (s0.accepted < 3);
    CHECK(s0.pending == 1 && s0.accept_refused == 1); /* admitted: the dropped hand-off returned its admission */
    close(third);
    for (unsigned s = 0; s < 2; ++s) server_peer_network_free(net[s]);
    server_peer_control_free(control); server_peer_host_close(n->host);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
/* A hand-off published while shard 1 is between taking its RX messages and
 * acknowledging its inbox wake (the ack consumes the wake that signalled
 * it) must be taken before that pass polls: the client has already sent
 * bytes, so the poll returns at once if the socket is watched, and waits
 * the full second if the hand-off still sits in the queue. */
extern void (*server_peer_network_test_before_ack)(ServerPeerNetwork *);
static ServerPeerNetwork *wake_nets[2];
static int wake_fd = -1; static uint16_t wake_port;
static void publish_before_ack(ServerPeerNetwork *net) {
    if (net != wake_nets[1] || wake_fd >= 0) return;
    wake_fd = raw_connect(wake_port);
    static const uint8_t junk[16] = {0xff}; CHECK(send(wake_fd, junk, sizeof junk, 0) == (ssize_t)sizeof junk);
    ServerPeerNetworkStats s0; uint64_t until = now_ms()+5000;
    do { CHECK(server_peer_network_step(wake_nets[0], 10) == SERVER_OK); server_peer_network_stats(wake_nets[0], &s0); CHECK(now_ms() < until); }
    while (!s0.accepted);
    CHECK(!s0.pending && !s0.rejected); /* passed to shard 1 */
}
static void handoff_wake(void) {
    Node nodes[3]; prepare(nodes); Node *n = &nodes[0]; n->disk.config.peer_count = 0;
    n->host = open_host(&n->disk.config);
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c); ServerPeerCallbacks cb = {n, up, frame, down};
    ServerPeerControl *control; CHECK(server_peer_control_new(n->host, &c, 2, &control) == SERVER_OK);
    for (unsigned s = 0; s < 2; ++s) {
        c.control = control; c.shard = s; CHECK(server_peer_network_new(n->host, &c, &cb, &wake_nets[s]) == SERVER_OK);
    }
    CHECK(server_peer_network_step(wake_nets[1], 0) == SERVER_OK); /* settle the first pass */
    wake_port = n->disk.config.listen.port; wake_fd = -1;
    server_peer_network_test_before_ack = publish_before_ack;
    uint64_t began = now_ms();
    CHECK(server_peer_network_step(wake_nets[1], 1000) == SERVER_OK);
    uint64_t took = now_ms()-began;
    server_peer_network_test_before_ack = NULL;
    CHECK(wake_fd >= 0);
    if (took >= 500) { fprintf(stderr, "handoff_wake: the pass polled %llu ms with a hand-off queued\n", (unsigned long long)took); CHECK(false); }
    close(wake_fd);
    for (unsigned s = 0; s < 2; ++s) server_peer_network_free(wake_nets[s]);
    server_peer_control_free(control); server_peer_host_close(n->host);
    for (unsigned i = 0; i < 3; i++) { pthread_mutex_destroy(&nodes[i].mu); remove_tree(nodes[i].disk.root); }
}
int main(void) {
    mesh(SERVER_POLL_AUTO); mesh(SERVER_POLL_PORTABLE);
    pending_limit(SERVER_POLL_AUTO); pending_limit(SERVER_POLL_PORTABLE);
    refused_and_wrong_key(SERVER_POLL_AUTO); refused_and_wrong_key(SERVER_POLL_PORTABLE); setup_rollback();
    incoming_cleanup_gate(SERVER_POLL_AUTO); incoming_cleanup_gate(SERVER_POLL_PORTABLE);
    owner_leave(SERVER_POLL_AUTO); owner_leave(SERVER_POLL_PORTABLE);
    profile_mismatch(SERVER_POLL_AUTO); profile_mismatch(SERVER_POLL_PORTABLE);
    identity_diagnostics(SERVER_POLL_AUTO); identity_diagnostics(SERVER_POLL_PORTABLE);
    claimed_rival(SERVER_POLL_AUTO); claimed_rival(SERVER_POLL_PORTABLE);
    dial_budget_diagnostics(SERVER_POLL_AUTO); dial_budget_diagnostics(SERVER_POLL_PORTABLE);
    shard_placement(SERVER_POLL_AUTO); idle_plans();
    puts("static peer network: 21 groups passed");
    /* The same suites with 2, 4 and 16 I/O shards per node (design §9). */
    handoff_dropped(); handoff_wake();
    static const unsigned counts[] = {2, 4, 16};
    for (unsigned k = 0; k < 3; ++k) {
        shards = counts[k];
        mesh(SERVER_POLL_AUTO); pending_limit(SERVER_POLL_AUTO); incoming_cleanup_gate(SERVER_POLL_AUTO);
        owner_leave(SERVER_POLL_AUTO); identity_diagnostics(SERVER_POLL_AUTO); claimed_rival(SERVER_POLL_AUTO);
        dial_budget_diagnostics(SERVER_POLL_AUTO); shard_placement(SERVER_POLL_AUTO); idle_plans();
        printf("static peer network: %u shards, 9 groups passed\n", shards);
    }
    shards = 1;
    return 0;
}
