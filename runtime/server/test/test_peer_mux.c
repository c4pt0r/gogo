#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_host_fixture.h"
#include "peer_mux.h"
#include "inbox_posix.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>

#define BOOT0 UINT64_C(0x8000000000000001)
#define BOOT7 UINT64_C(0xffffffffffffffff)
typedef struct Record {
    ServerPeerRoute route, down;
    unsigned ups, downs, frames, statuses;
    bool active;
    uint32_t source, target;
    char last[64];
} Record;
typedef struct View {
    Record records[3][3];
    ServerPeerInfo raw[3];
    ServerPeerMuxStats stats;
    unsigned done;
    PeerResult result;
} View;
typedef struct Node {
    HostFixture disk;
    ServerPeerHost *host;
    ServerPeerMux *mux;
    ServerPeerNetwork *raw;
    ServerInbox *commands;
    ServerProducer *producer;
    pthread_t thread;
    pthread_mutex_t mu;
    View view;
    ServerPeerMuxConfig config;
    unsigned id;
    bool raw_mode, hold, reject_frame;
    PeerResult reject_up;
    int fail_alloc;
} Node;
enum { CMD_SEND, CMD_UP, CMD_DOWN, CMD_STATUS, CMD_DIRECTORY, CMD_ACK, CMD_FAIL, CMD_HOLD, CMD_REJECT_UP, CMD_REJECT_FRAME, CMD_OOM, CMD_BARRIER, CMD_STOP };
typedef struct Command {
    unsigned kind, remote;
    ServerPeerRouteToken token;
    uint32_t domain, target;
    uint64_t boot, target_boot;
    uint8_t type;
    uint32_t size;
    char payload[64];
} Command;
static uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t)); return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static void pause_short(void) { struct timespec t = {.tv_nsec = 1000000}; nanosleep(&t, NULL); }
static unsigned pid(const Peer128 *peer) { CHECK(peer->bytes[0] >= 1 && peer->bytes[0] <= 3); return peer->bytes[0]-1; }
static unsigned did(uint32_t d) { return d == 0 ? 0 : d == 7 ? 1 : 2; }
static View view(Node *n) { pthread_mutex_lock(&n->mu); View v = n->view; pthread_mutex_unlock(&n->mu); return v; }
static void *allocate(void *ctx, size_t size) {
    Node *n = ctx; return __atomic_exchange_n(&n->fail_alloc, 0, __ATOMIC_RELAXED) ? NULL : malloc(size);
}
static void deallocate(void *ctx, void *p, size_t size) { (void)ctx; (void)size; free(p); }
static ssize_t fragment(void *ctx, int fd, const void *data, size_t size) {
    (void)ctx; if (size > 7) size = 7;
#ifdef MSG_NOSIGNAL
    return send(fd, data, size, MSG_NOSIGNAL);
#else
    return send(fd, data, size, 0);
#endif
}
static PeerResult up(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route) {
    Node *n = ctx; ServerPeerRoute found;
    CHECK(peer_domain_valid(&route->remote) && peer128_equal(&route->remote.boot, &route->connection.boot));
    CHECK(server_peer_mux_find(mux, &route->remote.peer, route->remote.domain, &found));
    CHECK(found.token.slot == route->token.slot && found.token.generation == route->token.generation);
    CHECK(server_peer_mux_route(mux, &route->token, &found));
    pthread_mutex_lock(&n->mu); Record *r = &n->view.records[pid(&route->remote.peer)][did(route->remote.domain)];
    CHECK(!r->active); r->active = true; r->route = *route; r->ups++; pthread_mutex_unlock(&n->mu);
    return n->reject_up;
}
static PeerResult frame(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, const PeerFrame *f) {
    Node *n = ctx; (void)mux; CHECK(f->type == PEER_SEND && f->payload_bytes < 64);
    CHECK(f->source == route->remote.domain && f->source_boot == route->remote.generation);
    pthread_mutex_lock(&n->mu); Record *r = &n->view.records[pid(&route->remote.peer)][did(route->remote.domain)];
    CHECK(r->active); r->frames++; r->source = f->source; r->target = f->target;
    memcpy(r->last, f->payload, f->payload_bytes); r->last[f->payload_bytes] = 0;
    pthread_mutex_unlock(&n->mu); return n->reject_frame ? PEER_QUOTA : PEER_OK;
}
static void down(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, PeerResult why) {
    Node *n = ctx; CHECK(why != PEER_OK);
    ServerPeerRoute value; CHECK(!server_peer_mux_route(mux, &route->token, &value));
    pthread_mutex_lock(&n->mu); Record *r = &n->view.records[pid(&route->remote.peer)][did(route->remote.domain)];
    CHECK(r->active && r->route.token.generation == route->token.generation);
    r->active = false; r->down = *route; r->downs++; pthread_mutex_unlock(&n->mu);
    if (!n->hold) CHECK(server_peer_mux_cleaned(mux, &route->token) == PEER_OK);
}
static PeerResult raw_up(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info) {
    Node *n = ctx; (void)net;
    pthread_mutex_lock(&n->mu); n->view.raw[pid(&info->peer)] = *info; pthread_mutex_unlock(&n->mu); return PEER_OK;
}
static void status(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route) {
    Node *n = ctx; ServerPeerRoute found;
    CHECK(server_peer_mux_route(mux, &route->token, &found));
    pthread_mutex_lock(&n->mu); Record *r = &n->view.records[pid(&route->remote.peer)][did(route->remote.domain)];
    CHECK(r->active); r->route = *route; r->statuses++; pthread_mutex_unlock(&n->mu);
}
static PeerResult raw_frame(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, const PeerFrame *f) {
    (void)ctx; (void)net; (void)info; (void)f; return PEER_OK;
}
static void raw_down(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, PeerResult why) {
    (void)ctx; (void)why; CHECK(server_peer_network_cleaned(net, &info->token) == PEER_OK);
}
static void snapshot(Node *n) {
    ServerPeerMuxStats stats = {0};
    if (n->raw_mode) server_peer_network_stats(n->raw, &stats.network); else server_peer_mux_stats(n->mux, &stats);
    pthread_mutex_lock(&n->mu); n->view.stats = stats; pthread_mutex_unlock(&n->mu);
}
static PeerResult execute(Node *n, const Command *c) {
    if (c->kind == CMD_BARRIER) return PEER_OK;
    if (c->kind == CMD_HOLD) { n->hold = c->boot != 0; return PEER_OK; }
    if (c->kind == CMD_REJECT_UP) { n->reject_up = (PeerResult)c->boot; return PEER_OK; }
    if (c->kind == CMD_REJECT_FRAME) { n->reject_frame = c->boot != 0; return PEER_OK; }
    if (c->kind == CMD_OOM) { __atomic_store_n(&n->fail_alloc, 1, __ATOMIC_RELAXED); return PEER_OK; }
    if (c->kind == CMD_UP) return server_peer_mux_local_up(n->mux, c->domain, c->boot);
    if (c->kind == CMD_DOWN) return server_peer_mux_local_down(n->mux, c->domain, c->boot);
    if (c->kind == CMD_STATUS) return server_peer_mux_local_status(n->mux, c->domain, c->boot, c->payload, c->target != 0);
    if (c->kind == CMD_DIRECTORY) return server_peer_mux_local_directory(n->mux, c->domain, c->boot, c->target_boot);
    if (c->kind == CMD_ACK) return server_peer_mux_cleaned(n->mux, &c->token);
    if (c->kind == CMD_FAIL) return server_peer_mux_fail(n->mux, &c->token, PEER_CLOSED);
    CHECK(c->kind == CMD_SEND);
    PeerFrame f = {.type = c->type, .source = c->domain, .source_boot = c->boot, .target = c->target,
        .target_boot = c->target_boot, .payload = (const uint8_t *)c->payload, .payload_bytes = c->size};
    if (n->raw_mode) {
        ServerPeerInfo info = view(n).raw[c->remote];
        return server_peer_network_send(n->raw, &info.token, &f);
    }
    return server_peer_mux_send(n->mux, &c->token, &f);
}
static void *run(void *ctx) {
    Node *n = ctx; bool stopped = false;
    while (!stopped) {
        ServerMessage *m = server_inbox_take(n->commands, 16, SIZE_MAX);
        while (m) {
            ServerMessage *next = server_message_next(m); Command c;
            CHECK(server_message_length(m) == sizeof c); memcpy(&c, server_message_data(m), sizeof c);
            PeerResult r = PEER_OK;
            if (c.kind == CMD_STOP) stopped = true; else r = execute(n, &c);
            snapshot(n);
            pthread_mutex_lock(&n->mu); n->view.done++; n->view.result = r; pthread_mutex_unlock(&n->mu);
            server_message_release(m); m = next;
        }
        server_inbox_ack(n->commands);
        if (stopped) break;
        CHECK((n->raw_mode ? server_peer_network_step(n->raw, 1000) : server_peer_mux_step(n->mux, 1000)) == SERVER_OK);
        snapshot(n);
    }
    if (n->raw_mode) server_peer_network_free(n->raw);
    else { server_peer_mux_stop(n->mux); CHECK(server_peer_mux_step(n->mux, 0) == SERVER_CLOSED); server_peer_mux_free(n->mux); }
    return NULL;
}
static PeerResult command(Node *n, Command c) {
    unsigned done = view(n).done; ServerTag tag = {.session_slot = SERVER_NO_SESSION};
    CHECK(server_inbox_post(n->producer, &tag, &c, sizeof c) == SERVER_OK);
    uint64_t until = now_ms()+10000;
    for (;;) { View v = view(n); if (v.done > done) return v.result; CHECK(now_ms() < until); pause_short(); }
}
static void start(Node *n) {
    n->host = open_host(&n->disk.config);
    ServerInboxLimits limits = {.generation = 1, .max_items = 16, .max_bytes = 65536, .max_payload = sizeof(Command), .max_producers = 1};
    CHECK(server_inbox_new(&limits, NULL, &n->commands) == SERVER_OK && server_producer_new(n->commands, 1, &n->producer) == SERVER_OK);
    ServerPeerMuxConfig c = n->config; c.network.command_fd = server_inbox_fd(n->commands);
    c.network.reactor.io_bytes_per_pass = 17; c.network.reactor.socket_ops.write = fragment;
    ServerAllocator a = {n, allocate, deallocate}; c.network.reactor.allocator = &a;
    if (n->raw_mode) {
        ServerPeerCallbacks cb = {n, raw_up, raw_frame, raw_down};
        CHECK(server_peer_network_new(n->host, &c.network, &cb, &n->raw) == SERVER_OK);
    } else {
        ServerPeerMuxCallbacks cb = {n, up, frame, down, NULL, status};
        CHECK(server_peer_mux_new(n->host, &c, &cb, &n->mux) == SERVER_OK);
        CHECK(server_peer_mux_local_up(n->mux, 0, BOOT0) == PEER_OK);
        CHECK(server_peer_mux_local_up(n->mux, 7, BOOT7) == PEER_OK);
    }
    CHECK(!pthread_create(&n->thread, NULL, run, n));
}
static void stop(Node *n) {
    CHECK(command(n, (Command){.kind = CMD_STOP}) == PEER_OK && !pthread_join(n->thread, NULL));
    server_producer_free(n->producer); server_inbox_free(n->commands); server_peer_host_close(n->host);
    n->mux = NULL; n->raw = NULL; n->host = NULL;
}
static void prepare(Node *nodes, unsigned count, ServerPollBackend backend) {
    int reserved[3]; uint16_t ports[3];
    for (unsigned i = 0; i < count; i++) {
        Node *n = &nodes[i]; memset(n, 0, sizeof *n); n->id = i+1; fixture_new(&n->disk); CHECK(!pthread_mutex_init(&n->mu, NULL));
        server_peer_mux_defaults(&n->config); n->config.max_local_domains = 3; n->config.max_peer_domains = 3; n->config.max_routes = 16;
        n->config.network.reactor.backend = backend;
        Peer128 id = {{i+1}}; char path[2048], text[64]; fixture_path(&n->disk, "peer.id", path); id_text(&id, text); put_file(path, text, strlen(text));
        reserved[i] = socket(AF_INET, SOCK_STREAM, 0); CHECK(reserved[i] >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}}; socklen_t len = sizeof addr;
        CHECK(!bind(reserved[i], (struct sockaddr *)&addr, sizeof addr) && !getsockname(reserved[i], (struct sockaddr *)&addr, &len)); ports[i] = ntohs(addr.sin_port);
    }
    for (unsigned i = 0; i < count; i++) {
        ServerPeerConfig *c = &nodes[i].disk.config; c->listen.port = c->advertise.port = ports[i]; c->handshake_ms = 3000;
        strcpy(c->psk_file, nodes[0].disk.key);
        for (unsigned j = 0; j < count; j++) if (i != j) c->peers[c->peer_count++] = (ServerPeerSeed){{{j+1}}, {{127,0,0,1},ports[j]}};
        close(reserved[i]);
    }
}
static void destroy(Node *nodes, unsigned count) {
    for (unsigned i = 0; i < count; i++) { if (nodes[i].host) stop(&nodes[i]); CHECK(!pthread_mutex_destroy(&nodes[i].mu)); remove_tree(nodes[i].disk.root); }
}
static Record await_record(Node *n, unsigned peer, uint32_t domain, unsigned ups, unsigned downs, bool active) {
    uint64_t until = now_ms()+10000;
    for (;;) {
        Record r = view(n).records[peer][did(domain)];
        if (r.ups >= ups && r.downs >= downs && r.active == active) return r;
        CHECK(now_ms() < until); pause_short();
    }
}
static void await_connections(Node *n, unsigned count) {
    uint64_t until = now_ms()+10000;
    while (view(n).stats.network.active != count) { CHECK(now_ms() < until); pause_short(); }
}
static void await_mesh(Node nodes[3]) {
    for (unsigned i = 0; i < 3; i++) for (unsigned j = 0; j < 3; j++) if (i != j) {
        await_record(&nodes[i], j, 0, 1, 0, true); await_record(&nodes[i], j, 7, 1, 0, true);
    }
    for (unsigned i = 0; i < 3; i++) await_connections(&nodes[i], 2);
}
static PeerResult send_text(Node *n, const ServerPeerRoute *route, uint32_t source, uint64_t boot, const char *text) {
    Command c = {.kind = CMD_SEND, .type = PEER_SEND, .token = route->token, .domain = source, .boot = boot,
        .target = route->remote.domain, .target_boot = route->remote.generation, .size = (uint32_t)strlen(text)};
    CHECK(c.size < sizeof c.payload); memcpy(c.payload, text, c.size); return command(n, c);
}
static void expect_text(Node *n, unsigned peer, uint32_t source, uint32_t target, const char *text) {
    uint64_t until = now_ms()+10000;
    for (;;) {
        Record r = view(n).records[peer][did(source)]; if (!strcmp(r.last, text)) { CHECK(r.target == target); return; }
        CHECK(now_ms() < until); pause_short();
    }
}
static void mesh(ServerPollBackend backend) {
    Node nodes[3]; prepare(nodes, 3, backend); for (unsigned i = 0; i < 3; i++) start(&nodes[i]); await_mesh(nodes);
    Node *a = &nodes[0], *b = &nodes[1], *c = &nodes[2];
    ServerPeerRoute b0 = view(a).records[1][0].route, b7 = view(a).records[1][1].route;
    CHECK(b0.connection.token.generation == b7.connection.token.generation &&
        peer128_equal(&b0.connection.token.session, &b7.connection.token.session));
    CHECK(send_text(a, &b7, 0, BOOT0, "A0-B7") == PEER_OK); expect_text(b, 0, 0, 7, "A0-B7");
    ServerPeerRoute a7 = view(b).records[0][1].route;
    CHECK(send_text(b, &a7, 7, BOOT7, "B7-A7") == PEER_OK); expect_text(a, 1, 7, 7, "B7-A7");
    CHECK(send_text(a, &b7, 0, 17, "wrong local boot") == PEER_STALE);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = b7.token}) == PEER_BUSY);
    CHECK(command(a, (Command){.kind = CMD_HOLD, .boot = 1}) == PEER_OK);
    CHECK(command(b, (Command){.kind = CMD_DOWN, .domain = 7, .boot = BOOT7}) == PEER_OK);
    await_record(a, 1, 7, 1, 1, false); await_record(c, 1, 7, 1, 1, false);
    CHECK(send_text(a, &b7, 0, BOOT0, "ended") == PEER_STALE);
    CHECK(send_text(a, &b0, 7, BOOT7, "A7-B0 survives") == PEER_OK); expect_text(b, 0, 7, 0, "A7-B0 survives");
    /* Opaque boot values: a smaller new boot is valid after exact DOWN. */
    CHECK(command(b, (Command){.kind = CMD_UP, .domain = 7, .boot = 77}) == PEER_OK);
    ServerPeerRoute replacement = await_record(a, 1, 7, 2, 1, true).route;
    await_record(c, 1, 7, 2, 1, true);
    CHECK(replacement.remote.generation == 77 && replacement.token.slot != b7.token.slot);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = b7.token}) == PEER_OK);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = b7.token}) == PEER_STALE);
    CHECK(command(a, (Command){.kind = CMD_FAIL, .token = b7.token}) == PEER_STALE);
    CHECK(send_text(a, &replacement, 0, BOOT0, "new domain") == PEER_OK); expect_text(b, 0, 0, 7, "new domain");
    CHECK(command(b, (Command){.kind = CMD_DOWN, .domain = 7, .boot = BOOT7}) == PEER_STALE);
    CHECK(command(b, (Command){.kind = CMD_UP, .domain = 7, .boot = 78}) == PEER_CONFLICT);
    stop(b); Record dead0 = await_record(a, 1, 0, 1, 1, false), dead7 = await_record(a, 1, 7, 2, 2, false);
    await_record(c, 1, 0, 1, 1, false); await_record(c, 1, 7, 2, 2, false);
    ServerPeerRoute c7 = view(a).records[2][1].route;
    CHECK(send_text(a, &c7, 0, BOOT0, "A-C independent") == PEER_OK); expect_text(c, 0, 0, 7, "A-C independent");
    start(b); await_record(c, 1, 0, 2, 1, true); await_record(c, 1, 7, 3, 2, true);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = dead0.down.token}) == PEER_OK);
    CHECK(view(a).stats.retiring_routes == 1 && !view(a).records[1][0].active);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = dead7.down.token}) == PEER_OK);
    ServerPeerRoute reboot = await_record(a, 1, 0, 2, 1, true).route;
    await_record(a, 1, 7, 3, 2, true);
    CHECK(!peer128_equal(&reboot.remote.boot, &b0.remote.boot));
    ServerPeerRouteToken wrong = reboot.token; wrong.session.bytes[0] ^= 1;
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = wrong}) == PEER_STALE);
    CHECK(command(a, (Command){.kind = CMD_FAIL, .token = b0.token}) == PEER_STALE);
    CHECK(send_text(a, &reboot, 0, BOOT0, "fresh peer boot") == PEER_OK); expect_text(b, 0, 0, 0, "fresh peer boot");
    destroy(nodes, 3);
}
static Command domain_frame(unsigned kind, uint32_t id, uint64_t boot) {
    Command c = {.kind = CMD_SEND, .type = (uint8_t)kind, .size = 12};
    for (unsigned i = 0; i < 4; i++) c.payload[i] = (char)(id >> (8*i));
    for (unsigned i = 0; i < 8; i++) c.payload[i+4] = (char)(boot >> (8*i));
    return c;
}
static void raw_pair(Node nodes[2], ServerPollBackend backend) {
    prepare(nodes, 2, backend); nodes[1].raw_mode = true;
}
static void start_pair(Node nodes[2]) {
    start(&nodes[0]); start(&nodes[1]); await_connections(&nodes[0], 1); await_connections(&nodes[1], 1);
}
static void protocol(ServerPollBackend backend) {
    Node n[2]; raw_pair(n, backend); start_pair(n); Node *a = &n[0], *b = &n[1];
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0)) == PEER_OK);
    await_record(a, 1, 0, 1, 0, true);
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0)) == PEER_OK);
    CHECK(command(b, domain_frame(PEER_DOMAIN_DOWN, 0, BOOT0-1)) == PEER_OK);
    Command f = {.kind = CMD_SEND, .type = PEER_SEND, .domain = 7, .boot = BOOT7, .target = 0, .target_boot = BOOT0};
    CHECK(command(b, f) == PEER_OK); f.domain = 0; f.boot = BOOT0; f.target_boot--;
    CHECK(command(b, f) == PEER_OK); f.target_boot = BOOT0; strcpy(f.payload, "barrier"); f.size = 7;
    CHECK(command(b, f) == PEER_OK); expect_text(a, 1, 0, 0, "barrier");
    CHECK(command(a, (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(a).records[1][0].ups == 1 && view(a).records[1][0].frames == 1 && view(a).stats.stale_frames == 3);
    CHECK(command(a, (Command){.kind = CMD_HOLD, .boot = 1}) == PEER_OK);
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0+1)) == PEER_OK);
    Record dead = await_record(a, 1, 0, 1, 1, false);
    CHECK(command(a, (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = dead.down.token}) == PEER_OK);
    destroy(n, 2);
}
static void limits_and_failures(ServerPollBackend backend, unsigned mode) {
    Node n[2]; raw_pair(n, backend); Node *a = &n[0], *b = &n[1];
    if (mode == 0) a->config.max_routes = 1;
    if (mode == 1) a->config.max_peer_domains = 1;
    if (mode == 2) a->reject_up = PEER_NOMEM;
    if (mode == 7) a->reject_up = PEER_STALE;
    if (mode == 3) a->reject_frame = true;
    a->hold = true; start_pair(n);
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0)) == PEER_OK);
    if (mode != 2 && mode != 7) await_record(a, 1, 0, 1, 0, true);
    if (mode <= 1) CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 7, BOOT7)) == PEER_OK);
    if (mode == 3) {
        Command f = {.kind = CMD_SEND, .type = PEER_SEND, .domain = 0, .boot = BOOT0, .target_boot = BOOT0};
        CHECK(command(b, f) == PEER_OK);
    }
    if (mode >= 4 && mode <= 6) {
        Command malformed = domain_frame(PEER_DOMAIN_UP, 7, mode == 4 ? 0 : BOOT7);
        if (mode == 5) malformed.size--;
        if (mode == 6) malformed.size++;
        CHECK(command(b, malformed) == PEER_OK);
    }
    Record dead = await_record(a, 1, 0, 1, 1, false);
    CHECK(command(a, (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(a).stats.retiring_routes == 1 && !view(a).records[1][1].ups);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = dead.down.token}) == PEER_OK);
    destroy(n, 2);
}
static void capability(ServerPollBackend backend) {
    Node n[2]; raw_pair(n, backend);
    n[1].config.network.capabilities &= ~PEER_CAP_DOMAIN_MUX; n[1].config.network.required = PEER_CAP_IDENTITY;
    start(&n[0]); start(&n[1]); uint64_t until = now_ms()+10000;
    while (!view(&n[0]).stats.network.rejected) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!view(&n[0]).stats.network.authenticated && !view(&n[1]).stats.network.authenticated);
    destroy(n, 2);
}
static void local_and_oom(ServerPollBackend backend) {
    Node n[2]; prepare(n, 2, backend); start(&n[0]); start(&n[1]);
    await_record(&n[0], 1, 0, 1, 0, true); await_record(&n[1], 0, 0, 1, 0, true);
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 99, .boot = 0}) == PEER_INVALID);
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 0, .boot = BOOT0}) == PEER_OK);
    CHECK(command(&n[0], (Command){.kind = CMD_OOM}) == PEER_OK);
    /* Committing local readiness survives announcement allocation failure. */
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 99, .boot = 1}) == PEER_OK);
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 100, .boot = 1}) == PEER_FULL);
    await_record(&n[1], 0, 99, 1, 0, true);
    CHECK(command(&n[0], (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(&n[0]).stats.local_domains == 3 && view(&n[0]).stats.network.disconnected == 1);
    CHECK(command(&n[0], (Command){.kind = CMD_DOWN, .domain = 99, .boot = 1}) == PEER_OK);
    await_record(&n[1], 0, 99, 1, 1, false);
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 99, .boot = 1}) == PEER_STALE);
    CHECK(command(&n[0], (Command){.kind = CMD_UP, .domain = 100, .boot = 2}) == PEER_FULL);
    destroy(n, 2);
}
static void retirement(ServerPollBackend backend) {
    Node n[2]; raw_pair(n, backend); Node *a = &n[0], *b = &n[1];
    a->config.max_routes = a->config.max_peer_domains = 1; start_pair(n);
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0)) == PEER_OK);
    ServerPeerRoute old = await_record(a, 1, 0, 1, 0, true).route;
    CHECK(command(b, domain_frame(PEER_DOMAIN_DOWN, 0, BOOT0)) == PEER_OK);
    await_record(a, 1, 0, 1, 1, false);
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, BOOT0)) == PEER_OK); /* no resurrection */
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 0, 2)) == PEER_OK);
    ServerPeerRoute fresh = await_record(a, 1, 0, 2, 1, true).route;
    CHECK(fresh.token.slot == old.token.slot && fresh.token.generation > old.token.generation);
    CHECK(command(a, (Command){.kind = CMD_ACK, .token = old.token}) == PEER_STALE);
    CHECK(command(a, (Command){.kind = CMD_FAIL, .token = old.token}) == PEER_STALE);
    CHECK(command(b, domain_frame(PEER_DOMAIN_DOWN, 0, BOOT0)) == PEER_OK);
    Command f = {.kind = CMD_SEND, .type = PEER_SEND, .domain = 0, .boot = 2, .target_boot = BOOT0,
        .size = 3, .payload = "new"};
    CHECK(command(b, f) == PEER_OK); expect_text(a, 1, 0, 0, "new");
    CHECK(command(a, (Command){.kind = CMD_BARRIER}) == PEER_OK);
    CHECK(view(a).records[1][0].ups == 2 && view(a).stats.stale_frames == 2);
    CHECK(command(b, domain_frame(PEER_DOMAIN_DOWN, 0, 2)) == PEER_OK);
    await_record(a, 1, 0, 2, 2, false);
    /* Retired routes free capacity, but distinct domain IDs stay bounded
     * for the session, even when no instance is currently active. */
    CHECK(command(b, domain_frame(PEER_DOMAIN_UP, 7, 1)) == PEER_OK);
    uint64_t until = now_ms()+10000;
    while (!view(a).stats.network.disconnected) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!view(a).records[1][1].ups && !view(a).stats.retiring_routes);
    destroy(n, 2);
}
static void domain_status_test(ServerPollBackend backend) {
    Node nodes[2]; prepare(nodes, 2, backend); Node *a = &nodes[0], *b = &nodes[1];
    for (unsigned i = 0; i < 2; ++i) {
        nodes[i].config.network.capabilities |= PEER_CAP_DOMAIN_STATUS;
        start(&nodes[i]);
    }
    Record initial = await_record(a, 1, 0, 1, 0, true);
    CHECK(!initial.route.status_known && !initial.route.business_ready);
    Command update = {.kind=CMD_STATUS, .domain=0, .boot=BOOT0, .target=1, .payload="worker"};
    CHECK(command(b, update) == PEER_OK); uint64_t until = now_ms()+10000;
    while (!view(a).records[1][0].statuses) { CHECK(now_ms() < until); pause_short(); }
    Record ready = view(a).records[1][0];
    CHECK(ready.route.business_ready && !strcmp(ready.route.name, "worker") && ready.route.token.generation == initial.route.token.generation);
    /* Reconnecting a peer republishes the existing owner's status. */
    stop(a); await_record(b, 0, 0, 1, 1, false); start(a);
    await_record(a, 1, 0, 2, 1, true);
    while (view(a).records[1][0].statuses < 2) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(a).records[1][0].route.business_ready);
    CHECK(command(b, (Command){.kind=CMD_DOWN, .domain=0, .boot=BOOT0}) == PEER_OK);
    await_record(a, 1, 0, 2, 2, false);
    CHECK(command(b, (Command){.kind=CMD_UP, .domain=0, .boot=3}) == PEER_OK);
    Record fresh = await_record(a, 1, 0, 3, 2, true);
    CHECK(!fresh.route.status_known && !fresh.route.business_ready);
    CHECK(command(b, update) == PEER_STALE);
    update.boot = 3; update.target = 0; strcpy(update.payload, "renamed"); CHECK(command(b, update) == PEER_CONFLICT);
    strcpy(update.payload, "worker"); CHECK(command(b, update) == PEER_OK);
    while (view(a).records[1][0].statuses < 3) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!view(a).records[1][0].route.business_ready);
    destroy(nodes, 2);
}
static void directory_test(ServerPollBackend backend) {
    Node nodes[2]; prepare(nodes, 2, backend); Node *a = &nodes[0], *b = &nodes[1];
    for (unsigned i = 0; i < 2; ++i) {
        nodes[i].config.network.capabilities |= PEER_CAP_DIRECTORY;
        start(&nodes[i]);
    }
    Record initial = await_record(a, 1, 0, 1, 0, true);
    CHECK(!initial.route.directory);
    Command update = {.kind=CMD_DIRECTORY, .domain=0, .boot=BOOT0, .target_boot=UINT64_MAX-7};
    CHECK(command(b, update) == PEER_OK); uint64_t until = now_ms()+10000;
    while (view(a).records[1][0].route.directory != update.target_boot) { CHECK(now_ms() < until); pause_short(); }
    CHECK(view(a).records[1][0].route.token.generation == initial.route.token.generation);
    CHECK(!view(a).records[1][0].route.status_known); /* independent of name/Ready */
    stop(a); await_record(b, 0, 0, 1, 1, false); start(a);
    await_record(a, 1, 0, 2, 1, true);
    while (view(a).records[1][0].route.directory != update.target_boot) { CHECK(now_ms() < until); pause_short(); }
    update.target_boot = 0; CHECK(command(b, update) == PEER_OK);
    while (view(a).records[1][0].route.directory) { CHECK(now_ms() < until); pause_short(); }
    update.target_boot = 65537; CHECK(command(b, update) == PEER_OK);
    while (!view(a).records[1][0].route.directory) { CHECK(now_ms() < until); pause_short(); }
    CHECK(command(b, (Command){.kind=CMD_DOWN, .domain=0, .boot=BOOT0}) == PEER_OK);
    await_record(a, 1, 0, 2, 2, false);
    CHECK(command(b, (Command){.kind=CMD_UP, .domain=0, .boot=3}) == PEER_OK);
    Record fresh = await_record(a, 1, 0, 3, 2, true);
    CHECK(!fresh.route.directory && command(b, update) == PEER_STALE);
    update.boot = 3; update.target_boot = 131073; CHECK(command(b, update) == PEER_OK);
    while (view(a).records[1][0].route.directory != update.target_boot) { CHECK(now_ms() < until); pause_short(); }
    destroy(nodes, 2);
}
static void construction(void) {
    Node n; prepare(&n, 1, SERVER_POLL_AUTO); n.host = open_host(&n.disk.config);
    ServerPeerMuxConfig c = n.config; c.max_local_domains = 1;
    ServerPeerMuxCallbacks cb = {&n, up, frame, down, NULL, NULL}; ServerPeerMux *mux = NULL, *other = NULL;
    c.network.required = 0;
    CHECK(server_peer_mux_new(n.host, &c, &cb, &mux) == SERVER_INVALID && !mux);
    c.network.required = PEER_CAP_IDENTITY | PEER_CAP_DOMAIN_MUX;
    c.network.capabilities &= ~PEER_CAP_DOMAIN_MUX;
    CHECK(server_peer_mux_new(n.host, &c, &cb, &mux) == SERVER_INVALID && !mux);
    c.network.capabilities |= PEER_CAP_DOMAIN_MUX; c.max_routes = 0;
    CHECK(server_peer_mux_new(n.host, &c, &cb, &mux) == SERVER_INVALID && !mux);
    c.max_routes = 1;
    CHECK(server_peer_mux_new(n.host, &c, &cb, &mux) == SERVER_OK);
    CHECK(server_peer_mux_new(n.host, &c, &cb, &other) == SERVER_IO && !other);
    CHECK(server_peer_mux_local_up(mux, 0, 0) == PEER_INVALID);
    CHECK(server_peer_mux_local_up(mux, 0, UINT64_MAX) == PEER_OK);
    CHECK(server_peer_mux_local_up(mux, 0, UINT64_MAX) == PEER_OK);
    CHECK(server_peer_mux_local_up(mux, 0, 1) == PEER_CONFLICT);
    CHECK(server_peer_mux_local_down(mux, 0, 1) == PEER_STALE);
    CHECK(server_peer_mux_local_down(mux, 0, UINT64_MAX) == PEER_OK);
    CHECK(server_peer_mux_local_up(mux, 0, UINT64_MAX) == PEER_STALE);
    CHECK(server_peer_mux_local_up(mux, 0, 1) == PEER_OK);
    CHECK(server_peer_mux_local_up(mux, UINT32_MAX, 1) == PEER_FULL);
    ServerPeerRoute output, before; memset(&output, 0x5a, sizeof output); memcpy(&before, &output, sizeof before);
    Peer128 missing = {{9}};
    CHECK(!server_peer_mux_find(mux, &missing, 0, &output) && !memcmp(&output, &before, sizeof before));
    server_peer_mux_stop(mux);
    CHECK(server_peer_mux_local_up(mux, 0, 2) == PEER_CLOSED && server_peer_mux_step(mux, 0) == SERVER_CLOSED);
    server_peer_mux_free(mux); server_peer_host_close(n.host); n.host = NULL; destroy(&n, 1);
}
/* Node B runs two I/O shards (two muxes over one control), stepped by this
 * thread; A is an ordinary node. B's routes for A take the fixed slot range
 * of A's peer slot (design §7.2), and when A's connection moves to the other
 * shard (accept 0 lands on shard 1, accept 1 on shard 0) the new routes reuse
 * that range with higher generations, from the shared generation table. */
typedef struct ShardMux { ServerPeerMux *mux; unsigned index, ups, downs; ServerPeerRoute last[2]; } ShardMux;
static PeerResult shard_up(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route) {
    ShardMux *x = ctx; CHECK(x->mux == mux && pid(&route->remote.peer) == 0);
    x->last[did(route->remote.domain)] = *route; x->ups++; return PEER_OK;
}
static PeerResult shard_frame(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, const PeerFrame *f) {
    (void)ctx; (void)mux; (void)route; (void)f; return PEER_OK;
}
static void shard_down(void *ctx, ServerPeerMux *mux, const ServerPeerRoute *route, PeerResult why) {
    ShardMux *x = ctx; (void)why; CHECK(x->mux == mux); x->downs++;
    CHECK(server_peer_mux_cleaned(mux, &route->token) == PEER_OK);
}
static void sharded_routes(ServerPollBackend backend) {
    Node nodes[2]; prepare(nodes, 2, backend); Node *a = &nodes[0], *b = &nodes[1];
    enum { PER_PEER = 4 };
    /* A is B's peer slot 1, after an unreachable peer, so its range is [4, 8). */
    ServerPeerConfig *bc = &b->disk.config; bc->peers[1] = bc->peers[0]; bc->peer_count = 2;
    bc->peers[0] = (ServerPeerSeed){{{3}}, {{127,0,0,1}, 1}};
    b->host = open_host(&b->disk.config);
    ServerPeerMuxConfig c = b->config; c.routes_per_peer = PER_PEER; c.max_routes = 2*PER_PEER;
    uint64_t generations[2*PER_PEER] = {0}; c.route_generations = generations;
    ServerPeerControl *control; CHECK(server_peer_control_new(b->host, &c.network, 2, &control) == SERVER_OK);
    ShardMux shard[2] = {{.index = 0}, {.index = 1}};
    for (unsigned s = 0; s < 2; ++s) {
        c.network.control = control; c.network.shard = s;
        ServerPeerMuxCallbacks cb = {&shard[s], shard_up, shard_frame, shard_down, NULL, NULL};
        CHECK(server_peer_mux_new(b->host, &c, &cb, &shard[s].mux) == SERVER_OK);
        CHECK(server_peer_mux_local_up(shard[s].mux, 0, BOOT0) == PEER_OK); /* every shard announces local domains */
    }
    ServerPeerMuxConfig narrow = b->config; narrow.routes_per_peer = 17; ServerPeerMux *bad = (void *)1;
    narrow.network.control = control; narrow.network.shard = 1;
    ServerPeerMuxCallbacks none = {NULL, shard_up, shard_frame, shard_down, NULL, NULL};
    CHECK(server_peer_mux_new(b->host, &narrow, &none, &bad) == SERVER_INVALID); /* two peers * 17 > 16 */
    start(a);
    uint64_t first[2] = {0};
    for (unsigned round = 0; round < 3; ++round) {
        unsigned on = server_peer_shard_for(2, round), other = 1-on; /* accept index = round */
        uint64_t until = now_ms()+10000;
        while (shard[on].last[0].connection.token.generation != (uint64_t)round+1 ||
               shard[on].last[1].connection.token.generation != (uint64_t)round+1) {
            for (unsigned s = 0; s < 2; ++s) CHECK(server_peer_mux_step(shard[s].mux, 5) == SERVER_OK);
            CHECK(now_ms() < until);
        }
        for (unsigned d = 0; d < 2; ++d) {
            const ServerPeerRoute *r = &shard[on].last[d];
            CHECK(r->token.slot >= PER_PEER && r->token.slot < 2*PER_PEER);
            CHECK(r->token.generation > first[d]); first[d] = r->token.generation;
            CHECK(generations[r->token.slot] == r->token.generation);
        }
        ServerPeerInfo info; CHECK(server_peer_network_peer(server_peer_mux_network(shard[on].mux), 1, &info));
        CHECK(!server_peer_network_peer(server_peer_mux_network(shard[other].mux), 1, &info));
        unsigned downs = shard[on].downs;
        CHECK(server_peer_mux_fail(shard[on].mux, &shard[on].last[0].token, PEER_CLOSED) == PEER_OK);
        while (shard[on].downs < downs+2) { for (unsigned s = 0; s < 2; ++s) CHECK(server_peer_mux_step(shard[s].mux, 5) == SERVER_OK); CHECK(now_ms() < until); }
    }
    for (unsigned s = 0; s < 2; ++s) server_peer_mux_free(shard[s].mux);
    server_peer_control_free(control); server_peer_host_close(b->host); b->host = NULL;
    destroy(nodes, 2);
}
int main(void) {
    construction(); unsigned count = 1;
    sharded_routes(SERVER_POLL_AUTO); count++;
    for (unsigned b = 0; b < 2; b++) {
        ServerPollBackend backend = b ? SERVER_POLL_PORTABLE : SERVER_POLL_AUTO;
        mesh(backend); count++;
        protocol(backend); count++;
        for (unsigned mode = 0; mode < 8; mode++) { limits_and_failures(backend, mode); count++; }
        capability(backend); count++;
        local_and_oom(backend); count++;
        retirement(backend); count++;
        domain_status_test(backend); count++;
        directory_test(backend); count++;
    }
    printf("peer mux: %u passed\n", count); return 0;
}
