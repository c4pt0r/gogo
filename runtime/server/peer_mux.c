#include "peer_mux.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct DomainEntry {
    uint32_t id, route;
    uint64_t boot;
    bool used, active;
    char name[32];
    bool status_known, business_ready;
    uint64_t directory;
} DomainEntry;
typedef struct RouteEntry { ServerPeerRoute value; bool used, active; } RouteEntry;
typedef struct MuxPeer {
    ServerPeerInfo info; uint32_t routes; bool active, retiring, named;
    char name[32];
} MuxPeer;
struct ServerPeerMux {
    ServerPeerNetwork *network;
    ServerPeerMuxConfig config;
    ServerPeerMuxCallbacks callbacks;
    DomainEntry *local, *remote;
    RouteEntry *routes;
    MuxPeer *peers;
    uint32_t peer_count;
    bool stopped, local_named;
    char local_name[32];
    ServerPeerMuxStats stats;
};
static uint64_t read_le(const uint8_t *p, unsigned n) {
    uint64_t v = 0; for (unsigned i = 0; i < n; i++) v |= (uint64_t)p[i] << (8*i); return v;
}
static void write_le(uint8_t *p, uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8*i));
}
static bool session_equal(const ServerPeerToken *a, const ServerPeerToken *b) {
    return a->peer == b->peer && a->generation == b->generation && peer128_equal(&a->session, &b->session);
}
static DomainEntry *domain_find(DomainEntry *entries, uint32_t count, uint32_t id, bool create) {
    DomainEntry *empty = NULL;
    for (uint32_t i = 0; i < count; i++) {
        if (entries[i].used && entries[i].id == id) return &entries[i];
        if (!entries[i].used && !empty) empty = &entries[i];
    }
    if (!create || !empty) return NULL;
    *empty = (DomainEntry){.id = id, .used = true}; return empty;
}
static DomainEntry *remote_find(ServerPeerMux *m, uint32_t peer, uint32_t domain, bool create) {
    return domain_find(m->remote + (size_t)peer*m->config.max_peer_domains, m->config.max_peer_domains, domain, create);
}
static RouteEntry *route_find(ServerPeerMux *m, const ServerPeerRouteToken *t) {
    if (!m || !t || t->slot >= m->config.max_routes || !t->generation) return NULL;
    RouteEntry *r = &m->routes[t->slot];
    return r->used && r->value.token.generation == t->generation &&
        peer128_equal(&r->value.token.session, &t->session) ? r : NULL;
}
static bool live(ServerPeerMux *m, const RouteEntry *r) {
    if (!r || !r->active || m->stopped) return false;
    const ServerPeerToken *t = &r->value.connection.token;
    MuxPeer *p = &m->peers[t->peer];
    return p->active && session_equal(&p->info.token, t);
}
static void peer_cleaned(ServerPeerMux *m, MuxPeer *p) {
    if (p->retiring && !p->routes) {
        p->retiring = false;
        PeerResult rc = server_peer_network_cleaned(m->network, &p->info.token);
        assert(rc == PEER_OK); (void)rc;
    }
}
static void route_down(ServerPeerMux *m, RouteEntry *r, PeerResult why) {
    if (!r->active) return;
    r->active = false; m->stats.active_routes--; m->stats.retiring_routes++;
    /* Copy because a callback may immediately ACK and retire this slot. */
    ServerPeerRoute value = r->value;
    m->callbacks.down(m->callbacks.ctx, m, &value, why);
}
static PeerResult announce(ServerPeerMux *m, const ServerPeerToken *t, uint8_t kind, const DomainEntry *d) {
    uint8_t payload[SERVER_PEER_DOMAIN_BYTES];
    write_le(payload, d->id, 4); write_le(payload+4, d->boot, 8);
    PeerFrame f = {.type = kind, .payload = payload, .payload_bytes = sizeof payload};
    return server_peer_network_send(m->network, t, &f);
}
static PeerResult announce_status(ServerPeerMux *m, const ServerPeerToken *t, const DomainEntry *d) {
    if (!d->status_known || !(m->peers[t->peer].info.negotiated.capabilities & PEER_CAP_DOMAIN_STATUS)) return PEER_OK;
    uint8_t payload[SERVER_PEER_STATUS_BYTES] = {0};
    write_le(payload, d->id, 4); write_le(payload+4, d->boot, 8);
    payload[12] = d->business_ready; memcpy(payload+16, d->name, strlen(d->name));
    PeerFrame f = {.type=PEER_DOMAIN_STATUS, .payload=payload, .payload_bytes=sizeof payload};
    return server_peer_network_send(m->network, t, &f);
}
static PeerResult announce_directory(ServerPeerMux *m, const ServerPeerToken *t, const DomainEntry *d) {
    if (!(m->peers[t->peer].info.negotiated.capabilities & PEER_CAP_DIRECTORY)) return PEER_OK;
    uint8_t payload[SERVER_PEER_DIRECTORY_BYTES];
    write_le(payload, d->id, 4); write_le(payload+4, d->boot, 8); write_le(payload+12, d->directory, 8);
    PeerFrame f = {.type=PEER_DIRECTORY, .payload=payload, .payload_bytes=sizeof payload};
    return server_peer_network_send(m->network, t, &f);
}
static PeerResult network_up(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info) {
    ServerPeerMux *m = ctx; (void)net;
    MuxPeer *p = &m->peers[info->token.peer];
    assert(!p->active && !p->retiring && !p->routes);
    p->info = *info; p->active = true; p->named = false;
    memset(m->remote + (size_t)info->token.peer*m->config.max_peer_domains, 0,
        (size_t)m->config.max_peer_domains*sizeof *m->remote);
    for (uint32_t i = 0; i < m->config.max_local_domains; i++) if (m->local[i].active) {
        PeerResult r = announce(m, &info->token, PEER_DOMAIN_UP, &m->local[i]);
        if (r != PEER_OK) return r;
        r = announce_status(m, &info->token, &m->local[i]); if (r != PEER_OK) return r;
        r = announce_directory(m, &info->token, &m->local[i]); if (r != PEER_OK) return r;
    }
    return PEER_OK;
}
/* The route slots a peer may use: its fixed range, or the whole table. */
static uint32_t range_first(const ServerPeerMux *m, uint32_t peer) {
    return m->config.routes_per_peer ? peer*m->config.routes_per_peer : 0;
}
static uint32_t range_end(const ServerPeerMux *m, uint32_t peer) {
    return m->config.routes_per_peer ? (peer+1)*m->config.routes_per_peer : m->config.max_routes;
}
static void network_down(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, PeerResult why) {
    ServerPeerMux *m = ctx; (void)net; MuxPeer *p = &m->peers[info->token.peer];
    assert(p->active && session_equal(&p->info.token, &info->token));
    p->active = false; p->retiring = true;
    for (uint32_t i = range_first(m, info->token.peer); i < range_end(m, info->token.peer); i++) {
        RouteEntry *r = &m->routes[i];
        if (r->used && session_equal(&r->value.connection.token, &info->token)) route_down(m, r, why);
    }
    peer_cleaned(m, p);
}
static PeerResult domain_event(ServerPeerMux *m, const ServerPeerInfo *info, const PeerFrame *f) {
    if (f->payload_bytes != SERVER_PEER_DOMAIN_BYTES || !f->payload ||
        f->source || f->source_boot || f->target || f->target_boot) return PEER_INVALID;
    uint32_t id = (uint32_t)read_le(f->payload, 4); uint64_t boot = read_le(f->payload+4, 8);
    if (!boot) return PEER_INVALID;
    DomainEntry *d = remote_find(m, info->token.peer, id, f->type == PEER_DOMAIN_UP);
    if (f->type == PEER_DOMAIN_DOWN) {
        if (!d || !d->active || d->boot != boot) return PEER_STALE;
        d->active = false; m->stats.domain_downs++;
        route_down(m, &m->routes[d->route], PEER_CLOSED); return PEER_OK;
    }
    if (!d) return PEER_FULL;
    if (d->active) return d->boot == boot ? PEER_OK : PEER_CONFLICT;
    if (d->boot == boot) return PEER_STALE; /* cannot resurrect an ended instance */
    for (uint32_t i = range_first(m, info->token.peer); i < range_end(m, info->token.peer); i++) {
        RouteEntry *r = &m->routes[i];
        uint64_t *last = m->config.route_generations ? &m->config.route_generations[i] : &r->value.token.generation;
        if (r->used || *last == UINT64_MAX) continue;
        uint64_t generation = ++*last;
        r->value = (ServerPeerRoute){.token = {i, generation, info->token.session}, .connection = *info,
            .remote = {info->peer, info->boot, id, boot}};
        r->used = r->active = true;
        d->boot = boot; d->route = i; d->active = true;
        m->peers[info->token.peer].routes++; m->stats.active_routes++; m->stats.domain_ups++;
        ServerPeerRoute value = r->value;
        PeerResult result = m->callbacks.up(m->callbacks.ctx, m, &value);
        /* STALE is benign for a late frame, but failure to publish a new
         * route must fence the session just like any other up failure. */
        return result == PEER_STALE ? PEER_CLOSED : result;
    }
    return PEER_FULL;
}
static PeerResult domain_status(ServerPeerMux *m, const ServerPeerInfo *info, const PeerFrame *f) {
    if (!(info->negotiated.capabilities & PEER_CAP_DOMAIN_STATUS)) return PEER_CAPABILITY;
    if (f->payload_bytes != SERVER_PEER_STATUS_BYTES || !f->payload ||
        f->source || f->source_boot || f->target || f->target_boot) return PEER_INVALID;
    const uint8_t *p = f->payload; char name[32]; memcpy(name, p+16, sizeof name);
    if (p[12] > 1 || p[13] || p[14] || p[15] || !server_peer_name_valid(name)) return PEER_INVALID;
    for (size_t i = strlen(name); i < sizeof name; ++i) if (name[i]) return PEER_INVALID;
    uint32_t id = (uint32_t)read_le(p, 4); uint64_t boot = read_le(p+4, 8);
    if (!boot) return PEER_INVALID;
    DomainEntry *d = remote_find(m, info->token.peer, id, false);
    if (!d || !d->active || d->boot != boot) return PEER_STALE;
    MuxPeer *peer = &m->peers[info->token.peer];
    if (peer->named && strcmp(peer->name, name)) return PEER_CONFLICT;
    memcpy(peer->name, name, sizeof name); peer->named = true;
    ServerPeerRoute *r = &m->routes[d->route].value;
    memcpy(r->name, name, sizeof name); r->status_known = true; r->business_ready = p[12] != 0;
    if (m->callbacks.status) { ServerPeerRoute copy = *r; m->callbacks.status(m->callbacks.ctx, m, &copy); }
    return PEER_OK;
}
static PeerResult directory_event(ServerPeerMux *m, const ServerPeerInfo *info, const PeerFrame *f) {
    if (!(info->negotiated.capabilities & PEER_CAP_DIRECTORY)) return PEER_CAPABILITY;
    if (f->payload_bytes != SERVER_PEER_DIRECTORY_BYTES || !f->payload ||
        f->source || f->source_boot || f->target || f->target_boot) return PEER_INVALID;
    uint32_t id = (uint32_t)read_le(f->payload, 4); uint64_t boot = read_le(f->payload+4, 8);
    if (!boot) return PEER_INVALID;
    DomainEntry *d = remote_find(m, info->token.peer, id, false);
    if (!d || !d->active || d->boot != boot) return PEER_STALE;
    ServerPeerRoute *r = &m->routes[d->route].value; r->directory = read_le(f->payload+12, 8);
    if (m->callbacks.status) { ServerPeerRoute copy = *r; m->callbacks.status(m->callbacks.ctx, m, &copy); }
    return PEER_OK;
}
static PeerResult network_frame(void *ctx, ServerPeerNetwork *net, const ServerPeerInfo *info, const PeerFrame *f) {
    ServerPeerMux *m = ctx; (void)net; PeerResult result;
    if (f->type == PEER_DOMAIN_UP || f->type == PEER_DOMAIN_DOWN) result = domain_event(m, info, f);
    else if (f->type == PEER_DOMAIN_STATUS) result = domain_status(m, info, f);
    else if (f->type == PEER_DIRECTORY) result = directory_event(m, info, f);
    else if ((f->type >= PEER_SEND && f->type <= PEER_KILL) || f->type == PEER_CREDIT) {
        DomainEntry *s = remote_find(m, info->token.peer, f->source, false);
        DomainEntry *t = domain_find(m->local, m->config.max_local_domains, f->target, false);
        if (!s || !s->active || s->boot != f->source_boot || !t || !t->active || t->boot != f->target_boot)
            result = PEER_STALE;
        else {
            ServerPeerRoute route = m->routes[s->route].value;
            if (f->type == PEER_CREDIT) result = m->callbacks.credit &&
                (info->negotiated.capabilities & PEER_CAP_CREDIT) ?
                m->callbacks.credit(m->callbacks.ctx, m, &route, f) : PEER_CAPABILITY;
            else result = m->callbacks.frame(m->callbacks.ctx, m, &route, f);
        }
    } else result = PEER_CAPABILITY; /* other control frames belong to the network owner */
    if (result == PEER_STALE) m->stats.stale_frames++;
    return result;
}
void server_peer_mux_defaults(ServerPeerMuxConfig *c) {
    memset(c, 0, sizeof *c); server_peer_network_defaults(&c->network);
    c->network.capabilities |= PEER_CAP_DOMAIN_MUX; c->network.required |= PEER_CAP_DOMAIN_MUX;
    c->network.required |= PEER_CAP_HEARTBEAT;
    c->max_local_domains = c->max_peer_domains = 256; c->max_routes = 4096;
}
ServerResult server_peer_mux_new(const ServerPeerHost *host, const ServerPeerMuxConfig *c,
                                 const ServerPeerMuxCallbacks *cb, ServerPeerMux **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!host || !c || !cb || !cb->up || !cb->down || !cb->frame ||
        !c->max_local_domains || c->max_local_domains > 256 || !c->max_peer_domains || c->max_peer_domains > 256 ||
        !c->max_routes || c->max_routes > 65536 || !(c->network.required & PEER_CAP_DOMAIN_MUX) ||
        (c->routes_per_peer && (uint64_t)c->routes_per_peer*server_peer_capacity(server_peer_host_config(host)) > c->max_routes) ||
        !(c->network.capabilities & PEER_CAP_DOMAIN_MUX) ||
        ((c->network.capabilities & PEER_CAP_CREDIT) && !cb->credit)) return SERVER_INVALID;
    ServerPeerMux *m = calloc(1, sizeof *m); if (!m) return SERVER_NOMEM;
    m->config = *c; m->config.network.reactor.allocator = NULL; m->callbacks = *cb;
    m->peer_count = server_peer_capacity(server_peer_host_config(host));
    m->local = calloc(c->max_local_domains, sizeof *m->local);
    m->remote = calloc((size_t)(m->peer_count+1)*c->max_peer_domains, sizeof *m->remote);
    m->peers = calloc(m->peer_count+1, sizeof *m->peers);
    m->routes = calloc(c->max_routes, sizeof *m->routes);
    ServerResult result = SERVER_NOMEM;
    if (!m->local || !m->remote || !m->peers || !m->routes) goto fail;
    ServerPeerCallbacks callbacks = {m, network_up, network_frame, network_down};
    result = server_peer_network_new(host, &c->network, &callbacks, &m->network);
    if (result != SERVER_OK) goto fail;
    *out = m; return SERVER_OK;
fail:
    server_peer_mux_free(m); return result;
}
ServerResult server_peer_mux_step(ServerPeerMux *m, int timeout) { return server_peer_network_step(m->network, timeout); }
PeerResult server_peer_mux_local_up(ServerPeerMux *m, uint32_t id, uint64_t boot) {
    if (!m || !boot) return PEER_INVALID;
    if (m->stopped) return PEER_CLOSED;
    DomainEntry *d = domain_find(m->local, m->config.max_local_domains, id, true);
    if (!d) return PEER_FULL;
    if (d->active) return d->boot == boot ? PEER_OK : PEER_CONFLICT;
    if (d->boot == boot) return PEER_STALE;
    d->boot = boot; d->active = true; d->status_known = d->business_ready = false; m->stats.local_domains++;
    d->directory = 0;
    for (uint32_t i = 0; i < m->peer_count; i++) if (m->peers[i].active)
        (void)announce(m, &m->peers[i].info.token, PEER_DOMAIN_UP, d);
    return PEER_OK;
}
PeerResult server_peer_mux_local_down(ServerPeerMux *m, uint32_t id, uint64_t boot) {
    if (!m || !boot) return PEER_INVALID;
    if (m->stopped) return PEER_CLOSED;
    DomainEntry *d = domain_find(m->local, m->config.max_local_domains, id, false);
    if (!d || !d->active || d->boot != boot) return PEER_STALE;
    d->active = false; m->stats.local_domains--;
    for (uint32_t i = 0; i < m->peer_count; i++) if (m->peers[i].active)
        (void)announce(m, &m->peers[i].info.token, PEER_DOMAIN_DOWN, d);
    return PEER_OK;
}
bool server_peer_mux_route(ServerPeerMux *m, const ServerPeerRouteToken *t, ServerPeerRoute *out) {
    RouteEntry *r = route_find(m, t);
    if (!out || !live(m, r)) return false;
    *out = r->value; return true;
}
PeerResult server_peer_mux_local_status(ServerPeerMux *m, uint32_t id, uint64_t boot,
                                        const char name[32], bool business_ready) {
    if (!m || !boot || !name || !server_peer_name_valid(name)) return PEER_INVALID;
    if (m->stopped) return PEER_CLOSED;
    DomainEntry *d = domain_find(m->local, m->config.max_local_domains, id, false);
    if (!d || !d->active || d->boot != boot) return PEER_STALE;
    if (d->status_known && d->business_ready == business_ready && !strcmp(d->name, name)) return PEER_OK;
    if (m->local_named && strcmp(m->local_name, name)) return PEER_CONFLICT;
    memset(m->local_name, 0, sizeof m->local_name); memcpy(m->local_name, name, strlen(name)); m->local_named = true;
    memset(d->name, 0, sizeof d->name); memcpy(d->name, name, strlen(name));
    d->business_ready = business_ready; d->status_known = true;
    for (uint32_t i = 0; i < m->peer_count; ++i) if (m->peers[i].active)
        (void)announce_status(m, &m->peers[i].info.token, d);
    return PEER_OK;
}
PeerResult server_peer_mux_local_directory(ServerPeerMux *m, uint32_t id, uint64_t boot, uint64_t actor) {
    if (!m || !boot) return PEER_INVALID;
    if (m->stopped) return PEER_CLOSED;
    DomainEntry *d = domain_find(m->local, m->config.max_local_domains, id, false);
    if (!d || !d->active || d->boot != boot) return PEER_STALE;
    if (d->directory == actor) return PEER_OK;
    d->directory = actor;
    for (uint32_t i = 0; i < m->peer_count; ++i) if (m->peers[i].active)
        (void)announce_directory(m, &m->peers[i].info.token, d);
    return PEER_OK;
}
bool server_peer_mux_find(ServerPeerMux *m, const Peer128 *peer, uint32_t domain, ServerPeerRoute *out) {
    if (!m || !peer || !out) return false;
    for (uint32_t i = 0; i < m->peer_count; i++) if (m->peers[i].active && peer128_equal(&m->peers[i].info.peer, peer)) {
        DomainEntry *d = remote_find(m, i, domain, false);
        if (d && d->active) return server_peer_mux_route(m, &m->routes[d->route].value.token, out);
    }
    return false;
}
bool server_peer_mux_peer_name(ServerPeerMux *m, uint32_t peer, ServerPeerInfo *out, char name[32]) {
    if (!m || m->stopped || peer >= m->peer_count || !m->peers[peer].active || !m->peers[peer].named) return false;
    *out = m->peers[peer].info; memcpy(name, m->peers[peer].name, 32); return true;
}
PeerResult server_peer_mux_send(ServerPeerMux *m, const ServerPeerRouteToken *t, const PeerFrame *f) {
    RouteEntry *r = route_find(m, t);
    if (!live(m, r)) return PEER_STALE;
    if (!f || f->type < PEER_SEND || f->type > PEER_KILL) return PEER_INVALID;
    DomainEntry *s = domain_find(m->local, m->config.max_local_domains, f->source, false);
    if (!s || !s->active || s->boot != f->source_boot || f->target != r->value.remote.domain ||
        f->target_boot != r->value.remote.generation) return PEER_STALE;
    return server_peer_network_send(m->network, &r->value.connection.token, f);
}
PeerResult server_peer_mux_try_send(ServerPeerMux *m, const ServerPeerRouteToken *t, const PeerFrame *f) {
    RouteEntry *r = route_find(m, t);
    if (!live(m, r)) return PEER_STALE;
    if (!f || !((f->type >= PEER_SEND && f->type <= PEER_KILL) || f->type == PEER_CREDIT)) return PEER_INVALID;
    if (f->type == PEER_CREDIT && !(r->value.connection.negotiated.capabilities & PEER_CAP_CREDIT)) return PEER_CAPABILITY;
    DomainEntry *s = domain_find(m->local, m->config.max_local_domains, f->source, false);
    if (!s || !s->active || s->boot != f->source_boot || f->target != r->value.remote.domain ||
        f->target_boot != r->value.remote.generation) return PEER_STALE;
    return server_peer_network_try_send(m->network, &r->value.connection.token, f);
}
PeerResult server_peer_mux_fail(ServerPeerMux *m, const ServerPeerRouteToken *t, PeerResult why) {
    RouteEntry *r = route_find(m, t);
    return live(m, r) ? server_peer_network_fail(m->network, &r->value.connection.token, why) : PEER_STALE;
}
PeerResult server_peer_mux_cleaned(ServerPeerMux *m, const ServerPeerRouteToken *t) {
    RouteEntry *r = route_find(m, t);
    if (!r) return PEER_STALE;
    if (r->active) return PEER_BUSY;
    MuxPeer *p = &m->peers[r->value.connection.token.peer];
    assert(p->routes && m->stats.retiring_routes);
    r->used = false; p->routes--; m->stats.retiring_routes--; peer_cleaned(m, p); return PEER_OK;
}
ServerPeerNetwork *server_peer_mux_network(ServerPeerMux *m) { return m->network; }
void server_peer_mux_stats(ServerPeerMux *m, ServerPeerMuxStats *out) {
    *out = m->stats; server_peer_network_stats(m->network, &out->network);
}
void server_peer_mux_stop(ServerPeerMux *m) {
    if (!m || m->stopped) return;
    m->stopped = true; server_peer_network_stop(m->network);
}
void server_peer_mux_quiesce(ServerPeerMux *m) { server_peer_network_quiesce(m->network); }
void server_peer_mux_leave(ServerPeerMux *m) { server_peer_network_leave(m->network); }
bool server_peer_mux_drained(ServerPeerMux *m) { return server_peer_network_drained(m->network); }
void server_peer_mux_free(ServerPeerMux *m) {
    if (!m) return;
    server_peer_mux_stop(m); server_peer_network_free(m->network);
    free(m->local); free(m->remote); free(m->routes); free(m->peers); free(m);
}
