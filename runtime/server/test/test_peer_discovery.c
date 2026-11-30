#include "peer_tls_fixture.h"
#include "peer_discovery.h"

typedef struct DiscoveryNode {
    ServerPeerTLSConnection *tls;
    int fd;
    ServerReactor *reactor;
    ServerInbox *inbox;
    ServerConnection connection;
    PeerMembers members;
    PeerMemberEntry entries[32], scratch[32];
    PeerMemberRecord records[32], local;
    ServerPeerDiscovery exchange;
} DiscoveryNode;
typedef struct DiscoveryPair { DiscoveryNode nodes[2]; } DiscoveryPair;
static PeerMemberRecord member(Peer128 id, unsigned boot) {
    PeerMemberRecord r = {.peer=id, .boot={{0}}, .revision=1, .capabilities=PEER_CAP_IDENTITY|PEER_CAP_REF64,
        .ttl_ms=60000, .address_count=1, .hint_count=1, .total_domains=1};
    r.boot.bytes[0] = (uint8_t)boot;
    r.addresses[0] = (PeerMemberAddress){{127,0,0,1}, (uint16_t)(7000+boot)};
    r.hints[0] = (PeerMemberHint){1, 1}; snprintf(r.name, sizeof r.name, "peer%u", boot); return r;
}
static PeerResult admit(void *ctx, const PeerMemberRecord *r) {
    (void)ctx;
    for (unsigned i = 0; i < r->address_count; ++i) if (r->addresses[i].ip[0] != 127) return PEER_AUTH;
    return PEER_OK;
}
static PeerResult send_frame(void *ctx, const uint8_t *data, size_t size) {
    DiscoveryNode *n = ctx;
    return server_reactor_write(n->reactor, n->connection, data, size) == SERVER_OK ? PEER_OK : PEER_FULL;
}
static ServerPeerTLSConnection *by_fd(void *ctx, int fd) {
    DiscoveryPair *p = ctx;
    for (unsigned i = 0; i < 2; ++i) if (p->nodes[i].fd == fd) return p->nodes[i].tls;
    CHECK(false); return NULL;
}
static ssize_t read_tls(void *ctx, int fd, void *data, size_t size) { return server_peer_tls_read(by_fd(ctx, fd), data, size); }
static ssize_t write_tls(void *ctx, int fd, const void *data, size_t size) { return server_peer_tls_write(by_fd(ctx, fd), data, size); }
static uint32_t events(void *ctx, int fd, uint32_t mask) { return server_peer_tls_events(by_fd(ctx, fd), mask); }
static uint32_t ready(void *ctx, int fd, uint32_t mask) { return server_peer_tls_ready(by_fd(ctx, fd), mask); }
static bool pending(void *ctx, int fd) { return server_peer_tls_pending(by_fd(ctx, fd)); }
static unsigned count(DiscoveryNode *n) {
    unsigned count = 0; for (unsigned i = 0; i < 32; ++i) count += n->entries[i].used; return count;
}
static void exchange(ServerPollBackend backend, unsigned client) {
    TLSFixture f; fixture_new(&f); fixture_discovery(&f, 0); fixture_discovery(&f, 1);
    DiscoveryPair *pair = calloc(1, sizeof *pair); CHECK(pair); DiscoveryNode *n = pair->nodes;
    int fd[2]; tcp_pair(fd); n[client].fd = fd[0]; n[1-client].fd = fd[1];
    CHECK(server_peer_tls_seed_new(f.tls[client], fd[0], NULL, NULL, &n[client].tls) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1-client], fd[1], false, NULL, NULL, &n[1-client].tls) == SERVER_OK);
    handshake(n[client].tls, n[1-client].tls, true);
    ServerReactorConfig config; server_reactor_defaults(&config);
    config.backend = backend; config.max_connections = 2; config.prefix_bytes = 4;
    config.max_frame_bytes = config.max_write_bytes = PEER_FRAME_MAX;
    config.socket_ops = (ServerSocketOps){pair, read_tls, write_tls};
    config.map_events = events; config.map_ready = ready; config.pending = pending;
    ServerReactor *reactor; CHECK(server_reactor_new_owned(&config, 0, &reactor) == SERVER_OK);
    uint64_t now = now_ms();
    for (unsigned i = 0; i < 2; ++i) {
        n[i].reactor = reactor;
        CHECK(peer_members_init(&n[i].members, n[i].entries, n[i].scratch, 32, 60000) == PEER_OK);
        n[i].local = member(f.id[i], 10+i); PeerMemberSource own = {f.id[i], n[i].local.boot};
        CHECK(peer_members_merge(&n[i].members, &n[i].local, 1, &own, now) == PEER_OK);
        ServerInboxLimits limits = {.generation=1, .max_items=2, .max_bytes=16384, .max_payload=4096, .max_producers=1, .max_sessions=1};
        CHECK(server_inbox_new(&limits, NULL, &n[i].inbox) == SERVER_OK);
        CHECK(server_inbox_session_open(n[i].inbox, 0, 1) == SERVER_OK);
        ServerProducer *producer; CHECK(server_producer_new(n[i].inbox, 1, &producer) == SERVER_OK);
        ServerTag tag = {.session_slot=0, .session_generation=1};
        CHECK(server_reactor_attach(reactor, n[i].fd, producer, &tag, &n[i].connection) == SERVER_OK);
        server_reactor_resume(reactor, n[i].connection);
        ServerPeerDiscoveryConfig c = {.credentials=f.tls[i], .channel=n[i].tls, .members=&n[i].members,
            .local=n[i].local, .storage=n[i].records, .capacity=32, .timeout_ms=3000,
            .client=i == client, .ctx=&n[i], .admit=admit, .send=send_frame};
        CHECK(server_peer_discovery_init(&n[i].exchange, &c, now) == PEER_OK);
    }
    /* Seed has other candidates; paging must make these available to the
     * joiner without granting any of them direct authentication or routes. */
    for (unsigned i = 3; i < 15; ++i) {
        Peer128 id = {{0}}; id.bytes[0] = (uint8_t)i; PeerMemberRecord r = member(id, i);
        CHECK(peer_members_merge(&n[1-client].members, &r, 1, NULL, now) == PEER_OK);
    }
    bool delta_sent = false; uint64_t until = now+5000;
    while (!n[1-client].exchange.acknowledged) {
        for (unsigned i = 0; i < 2; ++i) {
            PeerResult rc = server_peer_discovery_step(&n[i].exchange, now_ms());
            CHECK(rc == PEER_OK || rc == PEER_BUSY);
        }
        if (!delta_sent && n[1-client].exchange.summary_sent) {
            /* A newer owner statement during frozen snapshot transfer must
             * survive the older snapshot's later commit. */
            PeerMemberRecord r = n[1-client].local; r.revision = 2;
            CHECK(server_peer_discovery_delta(&n[1-client].exchange, &r, 1, now_ms()) == PEER_OK);
            delta_sent = true;
        }
        uint32_t received; CHECK(server_reactor_poll(reactor, 1, NULL, 0, &received) == SERVER_OK);
        for (unsigned i = 0; i < 2; ++i) {
            ServerTerminal terminal; CHECK(!server_inbox_terminal_take(n[i].inbox, &terminal));
            ServerMessage *message;
            while ((message = server_inbox_take(n[i].inbox, 1, 4096))) {
                CHECK(server_peer_discovery_receive(&n[i].exchange, server_message_data(message), server_message_length(message), now_ms()) == PEER_OK);
                server_message_release(message);
                if (i == client && !n[i].exchange.committed) CHECK(count(&n[i]) <= 2);
            }
        }
        CHECK(now_ms() < until);
    }
    CHECK(n[client].exchange.committed && n[client].exchange.ack_sent && delta_sent);
    CHECK(n[client].exchange.delta_batches == 1 && count(&n[client]) == 14 && count(&n[1-client]) == 14);
    for (unsigned i = 0; i < 32; ++i) if (n[client].entries[i].used) {
        PeerMemberEntry *e = &n[client].entries[i];
        CHECK(!e->connected); /* metadata never establishes a business route */
        if (peer128_equal(&e->record.peer, &f.id[1-client])) CHECK(e->verified && e->record.revision == 2);
        else if (!peer128_equal(&e->record.peer, &f.id[client])) CHECK(!e->verified);
    }
    server_reactor_free(reactor);
    for (unsigned i = 0; i < 2; ++i) { server_peer_tls_connection_free(n[i].tls); server_inbox_free(n[i].inbox); }
    free(pair); fixture_free(&f);
}
int main(void) {
    exchange(SERVER_POLL_PORTABLE, 0); exchange(SERVER_POLL_AUTO, 1);
    puts("peer discovery TLS exchange: 2 basic groups passed"); return 0;
}
