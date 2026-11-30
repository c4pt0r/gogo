#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "peer_network.h"
#include "inbox_posix.h"
#include "../dist/peer/heartbeat.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { END_FREE, END_CONNECTING, END_TLS, END_UNKNOWN, END_HANDSHAKE, END_ACTIVE, END_CLOSING };
typedef struct PeerEnd {
    uint64_t generation, deadline;
    uint32_t state, peer;
    int fd;
    bool initialized, prepared, attached, terminal, announced, cleaned;
    PeerSession session;
    PeerHeartbeat heartbeat;
    ServerConnection connection;
    ServerPeerInfo info;
#if GOGO_PEER_TLS
    ServerPeerTLSConnection *tls;
    int tls_fd; /* retained after reactor takes fd ownership */
#endif
} PeerEnd;
typedef struct Remote {
    PeerSessionLease lease;
    uint32_t outbound, active, failures;
    uint64_t retry_at;
    bool dialer;
} Remote;
struct ServerPeerNetwork {
    const ServerPeerHost *host;
    const ServerPeerConfig *peers;
    ServerPeerNetworkConfig config;
    ServerPeerCallbacks callbacks;
    ServerReactor *reactor;
    ServerInbox *rx;
    PeerEnd *ends;
    Remote *remote;
    ServerPollEvent *events;
    uint32_t capacity, watch_count, dial_cursor;
    int listener;
    uint64_t accept_at;
    bool stopped, stepping, failed, terminal_changed;
    uint32_t heartbeat_ms, heartbeat_timeout_ms;
    uint64_t last_return;
    ServerPeerNetworkStats stats;
};
static uint64_t monotonic_ms(void) {
    struct timespec t; if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec*1000u + (uint64_t)t.tv_nsec/1000000u;
}
static uint64_t after(uint64_t now, uint32_t ms) { return now > UINT64_MAX-ms ? UINT64_MAX : now+ms; }
#if GOGO_PEER_TLS
static ServerPeerTLSConnection *tls_fd(ServerPeerNetwork *n, int fd) {
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        /* Retiring TLS objects can outlive their fd, which may be reused. */
        if (e->state != END_FREE && e->state != END_CLOSING && e->tls && e->tls_fd == fd) return e->tls;
    }
    return NULL;
}
static ssize_t tls_read(void *ctx, int fd, void *data, size_t size) { return server_peer_tls_read(tls_fd(ctx, fd), data, size); }
static ssize_t tls_write(void *ctx, int fd, const void *data, size_t size) { return server_peer_tls_write(tls_fd(ctx, fd), data, size); }
static uint32_t tls_events(void *ctx, int fd, uint32_t app) { return server_peer_tls_events(tls_fd(ctx, fd), app); }
static uint32_t tls_ready(void *ctx, int fd, uint32_t events) { return server_peer_tls_ready(tls_fd(ctx, fd), events); }
static bool tls_pending(void *ctx, int fd) { return server_peer_tls_pending(tls_fd(ctx, fd)); }
#endif
static bool token_equal(const ServerPeerToken *a, const ServerPeerToken *b) {
    return a && b && a->peer == b->peer && a->generation && a->generation == b->generation && peer128_equal(&a->session, &b->session);
}
static int socket_flags(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || fcntl(fd, F_SETFD, FD_CLOEXEC)) return -1;
    return 0;
}
static int new_socket(void) {
#ifdef __linux__
    return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && socket_flags(fd)) { int err = errno; close(fd); errno = err; return -1; }
    return fd;
#endif
}
static struct sockaddr_in address(const ServerPeerAddress *a) {
    struct sockaddr_in s = {.sin_family = AF_INET, .sin_port = htons(a->port)};
    memcpy(&s.sin_addr, a->ip, 4); return s;
}
void server_peer_network_defaults(ServerPeerNetworkConfig *c) {
    memset(c, 0, sizeof *c); server_reactor_defaults(&c->reactor);
    c->reactor.prefix_bytes = 4; c->reactor.max_frame_bytes = c->reactor.max_write_bytes = PEER_FRAME_MAX;
    c->rx_items = 4096; c->rx_bytes = 16u*1024u*1024u;
    c->capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48 | PEER_CAP_REF64 | PEER_CAP_HEARTBEAT;
    c->required = PEER_CAP_IDENTITY;
    c->command_fd = -1;
}
static void retry(ServerPeerNetwork *n, uint32_t peer) {
    Remote *p = &n->remote[peer];
    if (p->failures < 8) p->failures++;
    /* Bounded exponential backoff with per-process/peer phase jitter. This
     * scheduling hash is not used for identities, nonce or authentication. */
    uint32_t cap = 250u << (p->failures-1), hash = p->failures;
    if (cap > 30000) cap = 30000;
    const Peer128 *boot = server_peer_host_boot(n->host);
    for (unsigned i = 0; i < 16; i++) hash = (hash ^ boot->bytes[i] ^ p->lease.peer.bytes[i])*16777619u;
    p->retry_at = after(monotonic_ms(), cap/2 + hash % (cap/2+1));
}
static void end_fail(ServerPeerNetwork *n, uint32_t slot, PeerResult why) {
    PeerEnd *e = &n->ends[slot];
    if (e->state == END_FREE || e->state == END_CLOSING) return;
    if (e->state != END_ACTIVE) { assert(n->stats.pending); n->stats.pending--; }
    else {
        assert(n->stats.active); n->stats.active--;
        if (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT) n->stats.heartbeat_active--;
    }
    e->state = END_CLOSING;
    if (e->fd >= 0) {
        (void)server_reactor_watch(n->reactor, slot+1, e->fd, e->generation, 0);
        close(e->fd); e->fd = -1;
    }
    if (e->attached) server_reactor_close(n->reactor, e->connection);
    if (e->initialized) peer_session_fail(&e->session, why);
    if (e->peer < n->peers->peer_count) {
        Remote *p = &n->remote[e->peer];
        if (p->outbound == slot) { p->outbound = UINT32_MAX; retry(n, e->peer); }
        if (p->active == slot) p->active = UINT32_MAX;
    }
    if (e->announced) {
        n->stats.disconnected++; n->stats.cleanup_waiting++;
        n->callbacks.down(n->callbacks.ctx, n, &e->info, why);
    } else n->stats.rejected++;
    /* Raw TLS/connect failures have no framed inbox terminal. A reactor
     * wake alone is drained at poll entry, so retain this owner-side latch. */
    n->terminal_changed = true;
}
static void reap(ServerPeerNetwork *n) {
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i]; if (e->state != END_CLOSING) continue;
        if (e->prepared && (!e->terminal || server_inbox_session_held(n->rx, i, e->generation))) continue;
        if (e->attached && !server_reactor_retired(n->reactor, e->connection)) continue;
        if (e->announced && !e->cleaned) continue;
        if (e->initialized && e->session.generation) {
            PeerResult r = peer_lease_cleaned(e->session.lease, e->session.generation, &e->session.wire.negotiated.session);
            assert(r == PEER_OK); (void)r;
        }
        if (e->announced) { assert(n->stats.cleanup_waiting); n->stats.cleanup_waiting--; }
#if GOGO_PEER_TLS
        server_peer_tls_connection_free(e->tls);
#endif
        uint64_t generation = e->generation;
        memset(e, 0, sizeof *e); e->generation = generation; e->fd = -1;
    }
}
static uint32_t end_new(ServerPeerNetwork *n, uint32_t state, uint32_t peer, uint64_t now) {
    if (n->stats.pending >= n->peers->max_pending) return UINT32_MAX;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state || e->generation == UINT64_MAX) continue;
        e->generation++; e->state = state; e->peer = peer; e->fd = -1;
        e->deadline = after(now, state == END_CONNECTING ? n->peers->connect_ms : n->peers->handshake_ms);
        n->stats.pending++; return i;
    }
    return UINT32_MAX;
}
static bool attach(ServerPeerNetwork *n, uint32_t slot, int fd) {
    PeerEnd *e = &n->ends[slot]; ServerProducer *producer = NULL; int one = 1;
    if (socket_flags(fd) || setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one)) goto fail;
    if (server_inbox_session_open(n->rx, slot, e->generation) != SERVER_OK) goto fail;
    e->prepared = true;
    if (server_producer_new(n->rx, 1, &producer) != SERVER_OK) goto prepared;
    ServerTag tag = {.session_slot = slot, .session_generation = e->generation};
    if (server_reactor_attach(n->reactor, fd, producer, &tag, &e->connection) != SERVER_OK) goto prepared;
    e->attached = true; server_reactor_resume(n->reactor, e->connection); return true;
prepared:
    (void)server_inbox_session_end(n->rx, slot, e->generation, SERVER_END_LOCAL);
    server_producer_free(producer);
fail:
    close(fd); end_fail(n, slot, PEER_CLOSED); return false;
}
#if GOGO_PEER_TLS
static void tls_progress(ServerPeerNetwork *n, uint32_t slot, uint64_t now) {
    PeerEnd *e = &n->ends[slot];
    if (now >= e->deadline) { end_fail(n, slot, PEER_TIMEOUT); return; }
    PeerResult r = server_peer_tls_handshake(e->tls);
    now = monotonic_ms();
    if (now >= e->deadline) { end_fail(n, slot, PEER_TIMEOUT); return; }
    if (r == PEER_BUSY) {
        if (server_reactor_watch(n->reactor, slot+1, e->fd, e->generation,
            server_peer_tls_handshake_events(e->tls)) != SERVER_OK) end_fail(n, slot, PEER_CLOSED);
        return;
    }
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    Peer128 identity;
    if (!server_peer_tls_identity(e->tls, &identity)) { end_fail(n, slot, PEER_AUTH); return; }
    if (e->peer == UINT32_MAX) {
        uint32_t peer;
        for (peer = 0; peer < n->peers->peer_count; peer++) if (peer128_equal(&identity, &n->remote[peer].lease.peer)) break;
        if (peer == n->peers->peer_count || n->remote[peer].dialer) { end_fail(n, slot, PEER_AUTH); return; }
        e->peer = peer;
    }
    PeerSessionLease *lease = &n->remote[e->peer].lease;
    if (lease->state == PEER_LEASE_ACTIVE || lease->state == PEER_LEASE_CLAIMED) { end_fail(n, slot, PEER_CONFLICT); return; }
    r = server_peer_host_session_tls(n->host, lease, e->tls, n->config.capabilities, n->config.required, now, &e->session);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    e->initialized = true; e->state = END_HANDSHAKE;
    e->session.deadline = e->deadline; /* one deadline covers TLS and HELLO/READY */
    int fd = e->fd;
    (void)server_reactor_watch(n->reactor, slot+1, fd, e->generation, 0); e->fd = -1;
    (void)attach(n, slot, fd);
}
static void tls_start(ServerPeerNetwork *n, uint32_t slot, int fd, bool dialer, uint64_t now) {
    PeerEnd *e = &n->ends[slot]; e->fd = fd; e->tls_fd = fd; e->state = END_TLS;
    e->deadline = after(now, n->peers->handshake_ms);
    int one = 1;
    if (socket_flags(fd) || setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) ||
        server_peer_tls_connection_new(server_peer_host_tls(n->host), fd, dialer,
            dialer ? &n->remote[e->peer].lease.peer : NULL, &n->config.reactor.socket_ops, &e->tls) != SERVER_OK) {
        end_fail(n, slot, PEER_CLOSED); return;
    }
    tls_progress(n, slot, now);
}
#endif
static void connected(ServerPeerNetwork *n, uint32_t slot, uint64_t now) {
    PeerEnd *e = &n->ends[slot]; int fd = e->fd;
    (void)server_reactor_watch(n->reactor, slot+1, fd, e->generation, 0); e->fd = -1;
#if GOGO_PEER_TLS
    if (n->peers->security == PEER_TLS) { tls_start(n, slot, fd, true, now); return; }
#endif
    PeerResult result = server_peer_host_session_init_required(n->host, &n->remote[e->peer].lease,
        n->config.capabilities, n->config.required, now, &e->session);
    if (result != PEER_OK) { close(fd); end_fail(n, slot, result); return; }
    e->initialized = true; e->state = END_HANDSHAKE; e->deadline = e->session.deadline;
    (void)attach(n, slot, fd);
}
static void dial(ServerPeerNetwork *n, uint64_t now) {
    /* Round-robin start, at most eight new attempts per pass. An inbound
     * flood cannot consume the whole owner pass or trigger unbounded dials. */
    uint32_t count = n->peers->peer_count, start = n->dial_cursor, started = 0;
    for (uint32_t j = 0; j < count && started < 8; j++) {
        uint32_t peer = (start+j) % count; Remote *p = &n->remote[peer];
        n->dial_cursor = (peer+1) % count;
        if (!p->dialer || p->outbound != UINT32_MAX || p->lease.state != PEER_LEASE_FREE || now < p->retry_at) continue;
        uint32_t slot = end_new(n, END_CONNECTING, peer, now); if (slot == UINT32_MAX) break;
        p->outbound = slot; n->stats.dial_attempts++; started++;
        PeerEnd *e = &n->ends[slot]; e->fd = new_socket();
        if (e->fd < 0) { end_fail(n, slot, PEER_CLOSED); continue; }
        struct sockaddr_in addr = address(&n->peers->peers[peer].address);
        if (connect(e->fd, (struct sockaddr *)&addr, sizeof addr) == 0) connected(n, slot, now);
        else if (errno != EINPROGRESS || server_reactor_watch(n->reactor, slot+1, e->fd, e->generation, SERVER_WRITE) != SERVER_OK)
            end_fail(n, slot, PEER_CLOSED);
    }
}
static void accept_ready(ServerPeerNetwork *n, uint64_t now) {
    for (unsigned i = 0; i < 16; i++) {
#ifdef __linux__
        int fd = accept4(n->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        int fd = accept(n->listener, NULL, NULL);
#endif
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) return;
            n->stats.listener_errno = errno;
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK) { n->failed = true; return; }
            /* Resource pressure must not make a readable listener spin. */
            n->accept_at = after(now, 100);
            (void)server_reactor_watch(n->reactor, 0, n->listener, 1, 0); return;
        }
        n->stats.accepted++;
        uint32_t slot = end_new(n, END_UNKNOWN, UINT32_MAX, now);
        if (slot == UINT32_MAX) { close(fd); n->stats.rejected++; continue; }
#if GOGO_PEER_TLS
        if (n->peers->security == PEER_TLS) { tls_start(n, slot, fd, false, now); continue; }
#endif
        (void)attach(n, slot, fd);
    }
}
static void activated(ServerPeerNetwork *n, uint32_t slot) {
    PeerEnd *e = &n->ends[slot];
    if (e->state != END_HANDSHAKE || !peer_session_active(&e->session)) return;
    Remote *p = &n->remote[e->peer]; assert(p->active == UINT32_MAX);
    e->state = END_ACTIVE; e->announced = true;
    e->info = (ServerPeerInfo){.token = {e->peer, e->session.generation, e->session.wire.negotiated.session},
        .peer = e->session.remote.peer, .boot = e->session.remote.boot, .negotiated = e->session.wire.negotiated};
    p->active = slot; p->failures = 0;
    assert(n->stats.pending); n->stats.pending--; n->stats.active++; n->stats.authenticated++;
    if (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT) {
        PeerResult result = peer_heartbeat_init(&e->heartbeat, monotonic_ms(), n->heartbeat_ms, n->heartbeat_timeout_ms);
        assert(result == PEER_OK); (void)result; n->stats.heartbeat_active++;
    }
    PeerResult r = n->callbacks.up(n->callbacks.ctx, n, &e->info);
    if (r != PEER_OK) end_fail(n, slot, r);
}
static void output(ServerPeerNetwork *n, uint32_t slot) {
    PeerEnd *e = &n->ends[slot];
    if (e->state != END_HANDSHAKE) return;
    uint8_t data[PEER_FRAME_MAX]; size_t size = 0;
    PeerResult r = peer_session_output(&e->session, data, sizeof data, &size);
    if (r == PEER_BUSY) return; /* fenced old session awaits explicit cleanup */
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    if (size) {
        if (server_reactor_write(n->reactor, e->connection, data, size) != SERVER_OK) { end_fail(n, slot, PEER_CLOSED); return; }
        r = peer_session_sent(&e->session);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
    }
    activated(n, slot);
}
static PeerResult write_frame(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *f) {
    PeerEnd *e = &n->ends[slot]; uint8_t data[PEER_FRAME_MAX]; size_t size;
    PeerResult r = peer_session_write(&e->session, f, data, sizeof data, &size);
    if (r == PEER_OK && server_reactor_write(n->reactor, e->connection, data, size) != SERVER_OK) r = PEER_CLOSED;
    if (r == PEER_OK) r = peer_session_sent(&e->session);
    if (r != PEER_OK) end_fail(n, slot, r);
    else n->stats.tx_frames++;
    return r;
}
static PeerResult heartbeat_frame(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *f) {
    PeerEnd *e = &n->ends[slot];
    if (!(e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT)) return PEER_CAPABILITY;
    PeerResult r = peer_heartbeat_receive(&e->heartbeat, f->type, f->payload, f->payload_bytes, monotonic_ms());
    if (r == PEER_STALE) { n->stats.pongs_stale++; return PEER_OK; }
    if (r != PEER_OK) return r;
    if (f->type == PEER_PONG) {
        n->stats.pongs_received++;
        if (e->heartbeat.last_rtt > n->stats.heartbeat_rtt_max_ms) n->stats.heartbeat_rtt_max_ms = e->heartbeat.last_rtt;
        return PEER_OK;
    }
    n->stats.heartbeat_received++;
    PeerFrame pong = {.type = PEER_PONG, .payload = f->payload, .payload_bytes = f->payload_bytes};
    return write_frame(n, slot, &pong);
}
static void receive(ServerPeerNetwork *n, uint32_t slot, const uint8_t *data, size_t size) {
    PeerEnd *e = &n->ends[slot]; PeerResult r;
    if (e->state == END_UNKNOWN) {
        PeerHello hello;
        r = peer_hello_read(data, size, &hello);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        uint32_t peer;
        for (peer = 0; peer < n->peers->peer_count; peer++) if (peer128_equal(&hello.peer, &n->remote[peer].lease.peer)) break;
        if (peer == n->peers->peer_count || n->remote[peer].dialer || hello.role != PEER_DIALER ||
            !peer128_equal(&hello.cluster, &n->peers->cluster)) { end_fail(n, slot, PEER_AUTH); return; }
        PeerSessionLease *lease = &n->remote[peer].lease;
        if (lease->state == PEER_LEASE_ACTIVE || lease->state == PEER_LEASE_CLAIMED) { end_fail(n, slot, PEER_CONFLICT); return; }
        e->peer = peer;
        r = server_peer_host_session_init_required(n->host, lease, n->config.capabilities,
            n->config.required, monotonic_ms(), &e->session);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        /* Accept deadline covers the initial untrusted HELLO too. */
        e->session.deadline = e->deadline; e->initialized = true; e->state = END_HANDSHAKE;
    }
    PeerFrame f; bool has;
    r = peer_session_receive(&e->session, data, size, &f, &has);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    activated(n, slot);
    if (has && e->state == END_ACTIVE) {
        n->stats.rx_frames++;
        r = f.type == PEER_PING || f.type == PEER_PONG ? heartbeat_frame(n, slot, &f) :
            n->callbacks.frame(n->callbacks.ctx, n, &e->info, &f);
        if (r != PEER_OK && r != PEER_STALE) end_fail(n, slot, r);
    }
}
static void pump(ServerPeerNetwork *n, uint64_t now) {
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state >= END_CONNECTING && e->state <= END_HANDSHAKE && now >= e->deadline) end_fail(n, i, PEER_TIMEOUT);
    }
    ServerTerminal t;
    while (server_inbox_terminal_take(n->rx, &t)) {
        PeerEnd *e = &n->ends[t.session_slot];
        if (e->generation != t.session_generation) continue;
        e->terminal = true; end_fail(n, t.session_slot, PEER_CLOSED);
    }
    ServerMessage *m = server_inbox_take(n->rx, 256, 512u*1024u);
    while (m) {
        ServerMessage *next = server_message_next(m); const ServerTag *t = server_message_tag(m); PeerEnd *e = &n->ends[t->session_slot];
        if (server_message_current(m) && e->generation == t->session_generation && e->state >= END_UNKNOWN && e->state <= END_ACTIVE)
            receive(n, t->session_slot, server_message_data(m), server_message_length(m));
        server_message_release(m); m = next;
    }
    server_inbox_ack(n->rx);
    reap(n);
    for (uint32_t i = 0; i < n->capacity; i++) output(n, i);
}
static int shorten(int wait, uint64_t now, uint64_t deadline) {
    uint64_t delay = deadline > now ? deadline-now : 0;
    int bounded = delay > INT_MAX ? INT_MAX : (int)delay;
    return wait < 0 || bounded < wait ? bounded : wait;
}
static void owner_lag(ServerPeerNetwork *n, uint64_t delay) {
    if (delay <= n->heartbeat_ms) return;
    n->stats.owner_lag_events++;
    n->stats.owner_lag_ms = n->stats.owner_lag_ms > UINT64_MAX-delay ? UINT64_MAX : n->stats.owner_lag_ms+delay;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state == END_ACTIVE && (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT))
            peer_heartbeat_grace(&e->heartbeat, delay);
    }
}
static void heartbeats(ServerPeerNetwork *n, uint64_t now) {
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state != END_ACTIVE || !(e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT)) continue;
        if (peer_heartbeat_expired(&e->heartbeat, now)) {
            n->stats.heartbeat_timeouts++; end_fail(n, i, PEER_TIMEOUT); continue;
        }
        uint8_t payload[PEER_HEARTBEAT_BYTES];
        PeerResult r = peer_heartbeat_probe(&e->heartbeat, now, payload);
        if (r == PEER_BUSY) continue;
        if (r != PEER_OK) { end_fail(n, i, r); continue; }
        PeerFrame ping = {.type = PEER_PING, .payload = payload, .payload_bytes = sizeof payload};
        if (write_frame(n, i, &ping) == PEER_OK) n->stats.heartbeat_sent++;
    }
}
ServerResult server_peer_network_step(ServerPeerNetwork *n, int wait) {
    if (!n || n->stepping) return SERVER_INVALID;
    if (n->stopped) return SERVER_CLOSED;
    n->stepping = true; uint64_t now = monotonic_ms();
    if (n->last_return && now >= n->last_return) owner_lag(n, now-n->last_return);
    uint64_t work_start = now;
    pump(n, now); now = monotonic_ms(); owner_lag(n, now-work_start); dial(n, now);
    if (n->accept_at && now >= n->accept_at) {
        n->accept_at = 0;
        if (server_reactor_watch(n->reactor, 0, n->listener, 1, SERVER_READ) != SERVER_OK) goto fatal;
    }
    if (n->accept_at) wait = shorten(wait, now, n->accept_at);
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state >= END_CONNECTING && e->state <= END_HANDSHAKE) wait = shorten(wait, now, e->deadline);
        if (e->state == END_ACTIVE && (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT))
            wait = shorten(wait, now, e->heartbeat.pending ? e->heartbeat.deadline : e->heartbeat.next_probe);
        if (e->state == END_CLOSING && e->attached && !server_reactor_retired(n->reactor, e->connection)) wait = 0;
    }
    bool available = false;
    for (uint32_t i = 0; i < n->capacity; i++) if (!n->ends[i].state && n->ends[i].generation != UINT64_MAX) available = true;
    if (available && n->stats.pending < n->peers->max_pending) for (uint32_t i = 0; i < n->peers->peer_count; i++) {
        Remote *p = &n->remote[i];
        if (p->dialer && p->outbound == UINT32_MAX && p->lease.state == PEER_LEASE_FREE) wait = shorten(wait, now, p->retry_at);
    }
    if (n->terminal_changed) { wait = 0; n->terminal_changed = false; }
    uint32_t count; uint64_t poll_start = monotonic_ms();
    if (server_reactor_poll(n->reactor, wait, n->events, n->watch_count, &count) != SERVER_OK) goto fatal;
    now = monotonic_ms();
    if (wait >= 0 && now-poll_start > (unsigned)wait) owner_lag(n, now-poll_start-(unsigned)wait);
    for (uint32_t i = 0; i < count; i++) {
        ServerPollEvent event = n->events[i];
        if (!event.slot) { if (!n->accept_at) accept_ready(n, now); continue; }
        if (event.slot > n->capacity) continue; /* RX or external controller inbox */
        uint32_t slot = event.slot-1; PeerEnd *e = &n->ends[slot];
        if (e->generation != event.generation) continue;
#if GOGO_PEER_TLS
        if (e->state == END_TLS) { tls_progress(n, slot, now); continue; }
#endif
        if (e->state != END_CONNECTING) continue;
        int error = 0; socklen_t len = sizeof error;
        if (now >= e->deadline || getsockopt(e->fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) end_fail(n, slot, PEER_CLOSED);
        else connected(n, slot, now);
    }
    if (n->failed) goto fatal;
    work_start = now; pump(n, now); now = monotonic_ms(); owner_lag(n, now-work_start);
    /* Drain already queued socket responses before deciding timeouts. A
     * local owner stall must not discard a PONG waiting in the kernel. */
    heartbeats(n, now); n->last_return = monotonic_ms(); n->stepping = false; return SERVER_OK;
fatal:
    n->stepping = false; server_peer_network_stop(n); return SERVER_IO;
}
bool server_peer_network_peer(ServerPeerNetwork *n, uint32_t peer, ServerPeerInfo *out) {
    if (!n || !out || peer >= n->peers->peer_count || n->remote[peer].active == UINT32_MAX) return false;
    PeerEnd *e = &n->ends[n->remote[peer].active];
    if (n->stopped || e->state != END_ACTIVE || !peer_session_active(&e->session)) return false;
    *out = e->info; return true;
}
static PeerEnd *find_active(ServerPeerNetwork *n, const ServerPeerToken *t) {
    if (!n || !t || n->stopped || t->peer >= n->peers->peer_count) return NULL;
    uint32_t slot = n->remote[t->peer].active;
    if (slot == UINT32_MAX) return NULL;
    PeerEnd *e = &n->ends[slot];
    return e->state == END_ACTIVE && token_equal(&e->info.token, t) ? e : NULL;
}
PeerResult server_peer_network_send(ServerPeerNetwork *n, const ServerPeerToken *t, const PeerFrame *f) {
    PeerEnd *e = find_active(n, t); if (!e) return PEER_STALE;
    if (f && (f->type == PEER_PING || f->type == PEER_PONG)) return PEER_INVALID; /* controller-owned */
    return write_frame(n, (uint32_t)(e-n->ends), f);
}
PeerResult server_peer_network_fail(ServerPeerNetwork *n, const ServerPeerToken *t, PeerResult reason) {
    PeerEnd *e = find_active(n, t); if (!e) return PEER_STALE;
    end_fail(n, (uint32_t)(e-n->ends), reason); return PEER_OK;
}
PeerResult server_peer_network_cleaned(ServerPeerNetwork *n, const ServerPeerToken *t) {
    if (!n || !t) return PEER_INVALID;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state == END_CLOSING && e->announced && token_equal(&e->info.token, t)) { e->cleaned = true; return PEER_OK; }
    }
    return PEER_STALE;
}
void server_peer_network_stats(ServerPeerNetwork *n, ServerPeerNetworkStats *out) {
    *out = n->stats; server_reactor_stats(n->reactor, &out->io);
}
void server_peer_network_stop(ServerPeerNetwork *n) {
    if (!n || n->stopped) return;
    assert(!n->stepping); n->stopped = true;
    if (n->listener >= 0) {
        (void)server_reactor_watch(n->reactor, 0, n->listener, 1, 0);
        close(n->listener); n->listener = -1;
    }
    for (uint32_t i = 0; i < n->capacity; i++) end_fail(n, i, PEER_CLOSED);
    server_reactor_stop(n->reactor);
}
void server_peer_network_free(ServerPeerNetwork *n) {
    if (!n) return;
    if (n->reactor) server_peer_network_stop(n);
    else if (n->listener >= 0) close(n->listener);
    server_reactor_free(n->reactor); server_inbox_free(n->rx);
#if GOGO_PEER_TLS
    if (n->ends) for (uint32_t i = 0; i < n->capacity; i++) server_peer_tls_connection_free(n->ends[i].tls);
#endif
    free(n->ends); free(n->remote); free(n->events); free(n);
}
ServerResult server_peer_network_new(const ServerPeerHost *h, const ServerPeerNetworkConfig *c,
                                     const ServerPeerCallbacks *cb, ServerPeerNetwork **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!h || !c || !cb || !cb->up || !cb->frame || !cb->down || c->command_fd < -1 ||
        (c->capabilities & ~PEER_CAP_KNOWN) ||
        !(c->required & PEER_CAP_IDENTITY) || (c->required & ~c->capabilities) ||
        (c->capabilities & (PEER_CAP_IDENTITY | PEER_CAP_REF64)) != (PEER_CAP_IDENTITY | PEER_CAP_REF64) ||
        c->rx_bytes < server_message_cost(PEER_FRAME_MAX) ||
        c->reactor.prefix_bytes != 4 || c->reactor.max_frame_bytes != PEER_FRAME_MAX || c->reactor.max_write_bytes < PEER_FRAME_MAX)
        return SERVER_INVALID;
    ServerPeerNetwork *n = calloc(1, sizeof *n); if (!n) return SERVER_NOMEM;
    n->host = h; n->peers = server_peer_host_config(h); n->config = *c; n->callbacks = *cb; n->listener = -1;
    n->heartbeat_ms = n->peers->heartbeat_ms ? n->peers->heartbeat_ms : 1000;
    n->heartbeat_timeout_ms = n->peers->heartbeat_timeout_ms ? n->peers->heartbeat_timeout_ms : 5000;
    n->config.reactor.allocator = NULL; /* both inboxes copy the callbacks */
    n->capacity = n->peers->peer_count + n->peers->max_pending; n->watch_count = n->capacity+3;
    n->ends = calloc(n->capacity, sizeof *n->ends); n->remote = calloc(n->peers->peer_count+1, sizeof *n->remote);
    n->events = calloc(n->watch_count, sizeof *n->events); ServerResult r = SERVER_NOMEM;
    if (!n->ends || !n->remote || !n->events) goto fail;
    for (uint32_t i = 0; i < n->capacity; i++) n->ends[i].fd = -1;
    for (uint32_t i = 0; i < n->peers->peer_count; i++) {
        Remote *p = &n->remote[i]; p->outbound = p->active = UINT32_MAX;
        (void)peer_lease_init(&p->lease, &n->peers->peers[i].id);
        p->dialer = peer128_compare(server_peer_host_id(h), &p->lease.peer) < 0;
    }
    ServerInboxLimits l = {.generation = 1, .max_items = c->rx_items, .max_bytes = c->rx_bytes,
        .max_payload = PEER_FRAME_MAX, .max_producers = n->capacity, .max_sessions = n->capacity};
    r = server_inbox_new(&l, c->reactor.allocator, &n->rx); if (r != SERVER_OK) goto fail;
    ServerReactorConfig rc = c->reactor; rc.max_connections = n->capacity;
#if GOGO_PEER_TLS
    if (n->peers->security == PEER_TLS) {
        if (!server_peer_host_tls(h) || rc.map_events || rc.map_ready || rc.pending) { r = SERVER_INVALID; goto fail; }
        rc.socket_ops = (ServerSocketOps){n, tls_read, tls_write};
        rc.map_events = tls_events; rc.map_ready = tls_ready; rc.pending = tls_pending;
    }
#endif
    r = server_reactor_new_owned(&rc, n->watch_count, &n->reactor); if (r != SERVER_OK) goto fail;
    r = SERVER_IO; n->listener = new_socket(); if (n->listener < 0) goto fail;
    int one = 1; struct sockaddr_in addr = address(&n->peers->listen);
    if (setsockopt(n->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
        bind(n->listener, (struct sockaddr *)&addr, sizeof addr) || listen(n->listener, (int)n->peers->max_pending)) goto fail;
    r = server_reactor_watch(n->reactor, 0, n->listener, 1, SERVER_READ); if (r != SERVER_OK) goto fail;
    r = server_reactor_watch(n->reactor, n->capacity+1, server_inbox_fd(n->rx), 1, SERVER_READ); if (r != SERVER_OK) goto fail;
    if (c->command_fd >= 0) { r = server_reactor_watch(n->reactor, n->capacity+2, c->command_fd, 1, SERVER_READ); if (r != SERVER_OK) goto fail; }
    *out = n; return SERVER_OK;
fail:
    { int saved = errno; server_peer_network_free(n); errno = saved; return r; }
}
