#include "peer_tls_fixture.h"
#include "peer_network.h"

typedef struct Node {
    ServerPeerConfig config;
    ServerPeerHost *host;
    ServerPeerNetwork *net; /* shard 0 */
    ServerPeerNetwork *shard1; /* with two I/O shards (design §7), stepped by the same thread */
    ServerPeerControl *control;
    unsigned shards;
    ServerPeerInfo info, ended;
    unsigned ups, downs, frames;
    bool active, hold;
    TLSFault fault;
} Node;
static unsigned port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0);
    struct sockaddr_in a = { .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK) };
    CHECK(!bind(fd, (struct sockaddr *)&a, sizeof a)); socklen_t n = sizeof a;
    CHECK(!getsockname(fd, (struct sockaddr *)&a, &n)); close(fd); return ntohs(a.sin_port);
}
static PeerResult up(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info) {
    (void)net; Node *n = ctx; CHECK(!n->active && info->negotiated.auth == PEER_TLS);
    n->info = *info; n->active = true; n->ups++; return PEER_OK;
}
static PeerResult frame(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, const PeerFrame *f) {
    (void)net; Node *n = ctx; CHECK(n->active && peer128_equal(&n->info.token.session, &info->token.session));
    CHECK(f->type == PEER_SEND && f->source_boot == 1 && f->target_boot == 2 && f->payload_bytes == 6 && !memcmp(f->payload, "secret", 6));
    n->frames++; return PEER_OK;
}
static void down(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, PeerResult why) {
    (void)why; Node *n = ctx; CHECK(n->active); n->active = false; n->downs++; n->ended = *info;
    if (!n->hold) CHECK(server_peer_network_cleaned(net, &info->token) == PEER_OK);
}
static ServerPeerNetworkStats stats(Node *n) {
    ServerPeerNetworkStats s; server_peer_network_stats(n->net, &s);
    if (n->shard1) { ServerPeerNetworkStats x; server_peer_network_stats(n->shard1, &x); server_peer_network_stats_add(&s, &x); }
    return s;
}
static void node_start(Node *n, ServerPollBackend backend) {
    ServerPeerError e; CHECK(server_peer_host_open(&n->config, &n->host, &e) == SERVER_OK);
    ServerPeerNetworkConfig c; server_peer_network_defaults(&c); c.reactor.backend = backend;
    c.reactor.io_bytes_per_pass = 17; c.reactor.socket_ops = (ServerSocketOps){ .ctx=&n->fault, .write=fault_write };
    ServerPeerCallbacks cb = {n, up, frame, down};
    if (n->shards == 2) { CHECK(server_peer_control_new(n->host, &c, 2, &n->control) == SERVER_OK); c.control = n->control; }
    CHECK(server_peer_network_new(n->host, &c, &cb, &n->net) == SERVER_OK);
    if (n->shards == 2) { c.shard = 1; CHECK(server_peer_network_new(n->host, &c, &cb, &n->shard1) == SERVER_OK); }
}
static void node_stop(Node *n) {
    server_peer_network_free(n->net); n->net = NULL;
    server_peer_network_free(n->shard1); n->shard1 = NULL;
    server_peer_control_free(n->control); n->control = NULL;
    server_peer_host_close(n->host); n->host = NULL;
}
static void nodes_new(TLSFixture *f, Node n[2], ServerPollBackend backend) {
    fixture_new(f); memset(n, 0, 2*sizeof *n);
    unsigned ports[2] = {port(), port()}; while (ports[1] == ports[0]) ports[1] = port();
    for (unsigned i = 0; i < 2; i++) {
        ServerPeerConfig *c = &n[i].config;
        c->cluster = f->cluster; c->security = PEER_TLS; c->max_pending = 4; c->handshake_ms = c->connect_ms = 1000;
        c->heartbeat_ms = 50; c->heartbeat_timeout_ms = 500;
        c->listen = c->advertise = (ServerPeerAddress){{127,0,0,1}, (uint16_t)ports[i]};
        c->peer_count = 1; c->peers[0] = (ServerPeerSeed){f->id[1-i], {{127,0,0,1}, (uint16_t)ports[1-i]}};
        snprintf(c->state_dir, sizeof c->state_dir, "%s/state%u", f->dir, i); CHECK(!mkdir(c->state_dir, 0700));
        char path[1200], id[33]; snprintf(path, sizeof path, "%s/peer.id", c->state_dir); server_peer_id_format(&f->id[i], id);
        FILE *out = fopen(path, "w"); CHECK(out && fprintf(out, "gogo-peer-id-v1\n%s\n", id) > 0 && !fclose(out)); CHECK(!chmod(path, 0600));
        strcpy(c->tls_cert_file, f->cert[i]); strcpy(c->tls_key_file, f->key[i]); strcpy(c->tls_ca_file, f->ca);
        n[i].fault = (TLSFault){ .chunk=7, .alternate=true };
        node_start(&n[i], backend);
    }
}
static void nodes_free(TLSFixture *f, Node n[2]) {
    for (unsigned i = 0; i < 2; i++) {
        if (n[i].net) node_stop(&n[i]);
        char path[1200]; snprintf(path, sizeof path, "%s/peer.id", n[i].config.state_dir); CHECK(!unlink(path));
        snprintf(path, sizeof path, "%s/peer.lock", n[i].config.state_dir); CHECK(!unlink(path)); CHECK(!rmdir(n[i].config.state_dir));
    }
    fixture_free(f);
}
static void step(Node n[2]) {
    for (unsigned i = 0; i < 2; i++) {
        if (n[i].net) CHECK(server_peer_network_step(n[i].net, 0) == SERVER_OK);
        if (n[i].shard1) CHECK(server_peer_network_step(n[i].shard1, 0) == SERVER_OK);
    }
}
static void active(Node n[2], unsigned count) {
    uint64_t until = now_ms()+5000;
    while (!n[0].active || !n[1].active || n[0].ups < count || n[1].ups < count) { step(n); CHECK(now_ms() < until); }
}
static PeerFrame message(void) {
    return (PeerFrame){ .type=PEER_SEND, .source=1, .target=2, .source_boot=1, .target_boot=2,
        .payload=(const uint8_t *)"secret", .payload_bytes=6 };
}
static void lifecycle(ServerPollBackend backend) {
    TLSFixture f; Node n[2]; nodes_new(&f, n, backend); active(n, 1);
    PeerFrame m = message();
    for (unsigned i = 0; i < 2; i++) CHECK(server_peer_network_send(n[i].net, &n[i].info.token, &m) == PEER_OK);
    uint64_t until = now_ms()+5000;
    while (!n[0].frames || !n[1].frames || !stats(&n[0]).pongs_received || !stats(&n[1]).pongs_received) { step(n); CHECK(now_ms() < until); }
    Peer128 boot = n[1].info.boot, rebooted = n[0].info.boot; ServerPeerToken old = n[0].info.token;
    n[0].hold = n[1].hold = true;
    CHECK(server_peer_network_fail(n[0].net, &old, PEER_CLOSED) == PEER_OK);
    while (!n[1].downs) { step(n); CHECK(now_ms() < until); }
    for (unsigned i = 0; i < 2; i++) CHECK(stats(&n[i]).cleanup_waiting == 1);
    CHECK(server_peer_network_cleaned(n[0].net, &n[0].ended.token) == PEER_OK);
    /* Receiver can authenticate TLS while its old lease remains fenced. */
    uint64_t pause = now_ms()+400;
    while (now_ms() < pause) step(n);
    CHECK(!n[0].active && !n[1].active);
    CHECK(server_peer_network_cleaned(n[1].net, &n[1].ended.token) == PEER_OK);
    n[0].hold = n[1].hold = false; active(n, 2);
    CHECK(!peer128_equal(&old.session, &n[0].info.token.session));
    CHECK(server_peer_network_send(n[0].net, &old, &m) == PEER_STALE);
    CHECK(server_peer_network_cleaned(n[0].net, &old) == PEER_STALE);
    CHECK(server_peer_network_send(n[0].net, &n[0].info.token, &m) == PEER_OK);
    while (n[1].frames < 2) { step(n); CHECK(now_ms() < until); }
    node_stop(&n[1]); node_start(&n[1], backend); active(n, 3);
    CHECK(peer128_equal(&boot, &n[1].info.boot) && !peer128_equal(&rebooted, &n[0].info.boot));
    /* A partial SSL_write stays pending; heartbeat still retires it safely. */
    unsigned downs = n[0].downs; n[0].fault.stall = true;
    until = now_ms()+4000;
    while (n[0].downs == downs) { step(n); CHECK(now_ms() < until); }
    CHECK(stats(&n[0]).heartbeat_timeouts + stats(&n[1]).heartbeat_timeouts > 0);
    n[0].fault.stall = false; active(n, 4);
    nodes_free(&f, n);
}
static int connect_to(const Node *n) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0);
    struct sockaddr_in a = { .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK), .sin_port=htons(n->config.listen.port) };
    CHECK(!connect(fd, (struct sockaddr *)&a, sizeof a) && !fcntl(fd, F_SETFL, O_NONBLOCK)); return fd;
}
static void raw_handshake(Node *n, ServerPeerTLSConnection *raw) {
    uint64_t until = now_ms()+3000;
    for (;;) {
        CHECK(server_peer_network_step(n->net, 0) == SERVER_OK);
        PeerResult r = server_peer_tls_handshake(raw);
        if (r == PEER_OK) return;
        CHECK(r == PEER_BUSY && now_ms() < until);
    }
}
/* connect() returning does not mean the listener is readable: macOS
 * loopback completes the passive open asynchronously, so a zero-timeout step
 * may not see it yet. Step until this node has accepted one more socket. */
static void accepted_one(Node *n) {
    uint64_t accepted = stats(n).accepted, until = now_ms()+3000;
    while (stats(n).accepted == accepted) { CHECK(server_peer_network_step(n->net, 10) == SERVER_OK); CHECK(now_ms() < until); }
}
/* Owner-thread scan for one certificate-authenticated rival entry. */
static bool tls_rival(Node *n, const Peer128 *peer, uint8_t state, ServerPeerDiag *out) {
    uint32_t cursor = 0; ServerPeerDiag d;
    while (server_peer_network_diag_next(n->net, &cursor, &d))
        if (d.kind == SERVER_PEER_DIAG_CONFLICT && d.role == SERVER_PEER_CONFLICT_PEER && peer128_equal(&d.peer, peer) &&
            d.state == state) { *out = d; return true; }
    return false;
}
static void rejection(ServerPollBackend backend) {
    TLSFixture f; Node n[2]; nodes_new(&f, n, backend); active(n, 1);
    int fd = connect_to(&n[1]); ServerPeerTLSConnection *raw;
    CHECK(server_peer_tls_connection_new(f.tls[0], fd, true, &f.id[1], NULL, &raw) == SERVER_OK);
    uint64_t rejected = stats(&n[1]).rejected; raw_handshake(&n[1], raw);
    PeerSessionLease other_lease; PeerSession other_session;
    CHECK(peer_lease_init(&other_lease, &f.id[1]) == PEER_OK);
    CHECK(server_peer_host_session_tls(n[0].host, &other_lease, raw, PEER_CAP_IDENTITY|PEER_CAP_REF64,
        PEER_CAP_IDENTITY, now_ms(), &other_session) == PEER_AUTH && !other_lease.dial);
    uint64_t until = now_ms()+3000;
    while (stats(&n[1]).rejected == rejected) { step(n); CHECK(now_ms() < until); }
    CHECK(n[1].active && !n[1].downs); server_peer_tls_connection_free(raw); close(fd);
    /* A second TLS connection for an active PeerID is an authenticated rival:
     * unknown boot (rejected before HELLO), then CONCURRENT after a PONG. */
    ServerPeerDiag rival;
    while (!tls_rival(&n[1], &f.id[0], SERVER_PEER_CONFLICT_CONCURRENT, &rival)) { step(n); CHECK(now_ms() < until); }
    CHECK(rival.verified && !peer128_valid(&rival.other_boot) && peer128_equal(&rival.boot, &n[1].info.boot));
    CHECK(stats(&n[1]).conflicts_concurrent == 1 && !stats(&n[1]).conflicts_unverified && n[1].active && !n[1].downs);
    node_stop(&n[0]); while (n[1].active) { step(n); CHECK(now_ms() < until); }
    /* Same verified certificate, forged HELLO identity inside TLS. */
    rejected = stats(&n[1]).rejected; fd = connect_to(&n[1]);
    CHECK(server_peer_tls_connection_new(f.tls[0], fd, true, &f.id[1], NULL, &raw) == SERVER_OK);
    raw_handshake(&n[1], raw);
    PeerHello hello = { .role=PEER_DIALER, .auth=PEER_TLS, .cluster=f.cluster, .peer={{3}}, .boot={{4}},
        .capabilities=PEER_CAP_IDENTITY|PEER_CAP_REF64, .required=PEER_CAP_IDENTITY, .max_frame=PEER_FRAME_MAX };
    memset(hello.nonce, 1, sizeof hello.nonce); uint8_t bytes[PEER_HELLO_BYTES];
    CHECK(peer_hello_write(&hello, bytes, sizeof bytes) == PEER_OK && server_peer_tls_write(raw, bytes, sizeof bytes) == sizeof bytes);
    until = now_ms()+3000;
    while (stats(&n[1]).rejected == rejected) { step(n); CHECK(now_ms() < until); }
    CHECK(n[1].ups == 1); server_peer_tls_connection_free(raw); close(fd);
    /* Trusted certificate absent from the configured allowlist. The TLS
     * handshake must complete first, so keep the normal handshake budget. */
    node_stop(&n[1]); n[1].config.peer_count = 0; node_start(&n[1], backend);
    fd = connect_to(&n[1]); CHECK(server_peer_tls_connection_new(f.tls[0], fd, true, &f.id[1], NULL, &raw) == SERVER_OK);
    raw_handshake(&n[1], raw); until = now_ms()+3000;
    while (!stats(&n[1]).rejected) { step(n); CHECK(now_ms() < until); }
    CHECK(!n[1].active); server_peer_tls_connection_free(raw); close(fd);
    /* The remaining cases never finish a handshake: a short budget. */
    node_stop(&n[1]); n[1].config.handshake_ms = 100; node_start(&n[1], backend);
    /* Plaintext HELLO and half a TLS record never reach application framing. */
    for (unsigned i = 0; i < 2; i++) {
        rejected = stats(&n[1]).rejected; fd = connect_to(&n[1]);
        CHECK(write(fd, i ? "\x16" : (const char *)bytes, i ? 1 : sizeof bytes) > 0);
        until = now_ms()+2000;
        while (stats(&n[1]).rejected == rejected) { step(n); CHECK(now_ms() < until); }
        CHECK(!n[1].active && stats(&n[1]).pending == 0); close(fd);
    }
    int slow[6]; rejected = stats(&n[1]).rejected;
    for (unsigned i = 0; i < 6; i++) {
        slow[i] = connect_to(&n[1]); CHECK(write(slow[i], "\x16", 1) == 1);
        /* Drain accept between synchronous test connects; the listener's
         * intentionally small kernel backlog is not the pending-TLS quota. */
        accepted_one(&n[1]);
    }
    until = now_ms()+2000;
    while (stats(&n[1]).rejected < rejected+6) {
        CHECK(server_peer_network_step(n[1].net, -1) == SERVER_OK);
        CHECK(stats(&n[1]).pending <= 4 && now_ms() < until);
    }
    CHECK(!stats(&n[1]).pending && !n[1].active);
    for (unsigned i = 0; i < 6; i++) close(slow[i]);
    /* Expired BEFORE entering step: no kernel readiness and no framed RX
     * terminal exists to wake an infinite wait after the initial pump. */
    fd = connect_to(&n[1]); CHECK(write(fd, "\x16", 1) == 1);
    accepted_one(&n[1]); CHECK(stats(&n[1]).pending == 1);
    CHECK(server_peer_network_step(n[1].net, 0) == SERVER_OK && stats(&n[1]).pending == 1);
    struct timespec delay = {.tv_nsec=150000000}; CHECK(!nanosleep(&delay, NULL));
    CHECK(server_peer_network_step(n[1].net, -1) == SERVER_OK && !stats(&n[1]).pending);
    close(fd);
    nodes_free(&f, n);
}
/* Two I/O shards on node 1 (design §7.2, §9): its session for node 0 lives
 * on shard 1 (accept 0, or peer slot 0 when it dials). Two certificate-
 * authenticated rivals arrive next; whichever placement applies, one runs
 * its TLS handshake on shard 0 and one on shard 1, and both read the lease
 * the active session holds: both are refused as one CONCURRENT rival entry,
 * and the session stays up. Its data still flows, and after node 0 restarts
 * the lease is taken over wherever the new connection lands. */
static void sharded_rival(ServerPollBackend backend) {
    TLSFixture f; Node n[2]; fixture_new(&f); memset(n, 0, sizeof n);
    unsigned ports[2] = {port(), port()}; while (ports[1] == ports[0]) ports[1] = port();
    for (unsigned i = 0; i < 2; i++) {
        ServerPeerConfig *c = &n[i].config;
        c->cluster = f.cluster; c->security = PEER_TLS; c->max_pending = 4; c->handshake_ms = c->connect_ms = 1000;
        c->heartbeat_ms = 50; c->heartbeat_timeout_ms = 500;
        c->listen = c->advertise = (ServerPeerAddress){{127,0,0,1}, (uint16_t)ports[i]};
        c->peer_count = 1; c->peers[0] = (ServerPeerSeed){f.id[1-i], {{127,0,0,1}, (uint16_t)ports[1-i]}};
        snprintf(c->state_dir, sizeof c->state_dir, "%s/state%u", f.dir, i); CHECK(!mkdir(c->state_dir, 0700));
        char path[1200], id[33]; snprintf(path, sizeof path, "%s/peer.id", c->state_dir); server_peer_id_format(&f.id[i], id);
        FILE *out = fopen(path, "w"); CHECK(out && fprintf(out, "gogo-peer-id-v1\n%s\n", id) > 0 && !fclose(out)); CHECK(!chmod(path, 0600));
        strcpy(c->tls_cert_file, f.cert[i]); strcpy(c->tls_key_file, f.key[i]); strcpy(c->tls_ca_file, f.ca);
        n[i].fault = (TLSFault){ .chunk=7, .alternate=true };
    }
    n[1].shards = 2; node_start(&n[1], backend); node_start(&n[0], backend); active(n, 1);
    ServerPeerInfo info; CHECK(server_peer_network_peer(n[1].shard1, 0, &info) && !server_peer_network_peer(n[1].net, 0, &info));
    PeerFrame m = message(); CHECK(server_peer_network_send(n[1].shard1, &n[1].info.token, &m) == PEER_OK);
    CHECK(server_peer_network_send(n[1].net, &n[1].info.token, &m) == PEER_STALE); /* not this shard's session */
    for (unsigned r = 0; r < 2; ++r) {
        uint64_t rejected = stats(&n[1]).rejected;
        int fd = connect_to(&n[1]); ServerPeerTLSConnection *raw;
        CHECK(server_peer_tls_connection_new(f.tls[0], fd, true, &f.id[1], NULL, &raw) == SERVER_OK);
        uint64_t until = now_ms()+3000;
        for (;;) {
            step(n); PeerResult x = server_peer_tls_handshake(raw);
            if (x != PEER_BUSY) { CHECK(x == PEER_OK); break; }
            CHECK(now_ms() < until);
        }
        while (stats(&n[1]).rejected == rejected) { step(n); CHECK(now_ms() < until); }
        server_peer_tls_connection_free(raw); close(fd);
    }
    ServerPeerDiag rival; uint64_t until = now_ms()+3000;
    while (!tls_rival(&n[1], &f.id[0], SERVER_PEER_CONFLICT_CONCURRENT, &rival)) { step(n); CHECK(now_ms() < until); }
    CHECK(rival.verified && rival.count == 2 && peer128_equal(&rival.boot, &n[1].info.boot));
    CHECK(stats(&n[1]).identity_conflicts == 2 && n[1].active && n[1].ups == 1 && !n[1].downs);
    while (!n[0].frames) { step(n); CHECK(now_ms() < until); }
    node_stop(&n[0]); while (n[1].active) { step(n); CHECK(now_ms() < until); }
    node_start(&n[0], backend); active(n, 2);
    CHECK(server_peer_network_peer(n[1].net, 0, &info) || server_peer_network_peer(n[1].shard1, 0, &info));
    CHECK(peer128_equal(&info.token.session, &n[1].info.token.session));
    nodes_free(&f, n);
}
/* Shard 0 reconciles membership on every pass; a pass that changes no
 * candidate must not move the control serial, or shard 1 plans its dials
 * again on every pass (control lock and a scan of every peer slot). */
static void idle_reconcile(ServerPollBackend backend) {
    TLSFixture f; Node n[1]; fixture_new(&f); memset(n, 0, sizeof n);
    ServerPeerConfig *c = &n[0].config;
    c->cluster = f.cluster; c->security = PEER_TLS; c->max_pending = 4; c->handshake_ms = c->connect_ms = 1000;
    c->listen = c->advertise = (ServerPeerAddress){{127,0,0,1}, (uint16_t)port()};
    c->discovery = SERVER_DISCOVERY_BOOTSTRAP; c->range_count = 1; c->ranges[0] = (ServerPeerRange){{127,0,0,0}, 8};
    snprintf(c->state_dir, sizeof c->state_dir, "%s/state0", f.dir); CHECK(!mkdir(c->state_dir, 0700));
    char path[1200], id[33]; snprintf(path, sizeof path, "%s/peer.id", c->state_dir); server_peer_id_format(&f.id[0], id);
    FILE *out = fopen(path, "w"); CHECK(out && fprintf(out, "gogo-peer-id-v1\n%s\n", id) > 0 && !fclose(out)); CHECK(!chmod(path, 0600));
    strcpy(c->tls_cert_file, f.cert[0]); strcpy(c->tls_key_file, f.key[0]); strcpy(c->tls_ca_file, f.ca);
    n[0].shards = 2; node_start(&n[0], backend);
    for (unsigned i = 0; i < 20; ++i) { CHECK(server_peer_network_step(n[0].net, 0) == SERVER_OK); CHECK(server_peer_network_step(n[0].shard1, 0) == SERVER_OK); }
    ServerPeerNetworkStats before, after; server_peer_network_stats(n[0].shard1, &before);
    for (unsigned i = 0; i < 200; ++i) { CHECK(server_peer_network_step(n[0].net, 0) == SERVER_OK); CHECK(server_peer_network_step(n[0].shard1, 0) == SERVER_OK); }
    server_peer_network_stats(n[0].shard1, &after);
    if (after.dial_plans != before.dial_plans) {
        fprintf(stderr, "idle_reconcile: shard 1 planned %llu times in 200 idle passes\n", (unsigned long long)(after.dial_plans-before.dial_plans));
        CHECK(false);
    }
    node_stop(&n[0]);
    CHECK(!unlink(path)); snprintf(path, sizeof path, "%s/peer.lock", c->state_dir); CHECK(!unlink(path)); CHECK(!rmdir(c->state_dir));
    fixture_free(&f);
}
int main(void) {
    lifecycle(SERVER_POLL_PORTABLE); lifecycle(SERVER_POLL_AUTO);
    rejection(SERVER_POLL_PORTABLE); rejection(SERVER_POLL_AUTO);
    sharded_rival(SERVER_POLL_PORTABLE); sharded_rival(SERVER_POLL_AUTO);
    idle_reconcile(SERVER_POLL_AUTO);
    puts("peer TLS network: 7 groups passed"); return 0;
}
