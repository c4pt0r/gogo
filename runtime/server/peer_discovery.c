#include "peer_discovery.h"
#include <string.h>

static uint32_t r32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void w32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) { p[i] = (uint8_t)v; v >>= 8; } }
static PeerResult fail(ServerPeerDiscovery *d, PeerResult rc) {
    if (!d->failed) { d->failed = true; d->failure = rc; peer_members_discard(&d->receiver); }
    return d->failure;
}
void server_peer_discovery_fail(ServerPeerDiscovery *d, PeerResult rc) {
    if (d && d->initialized && !d->busy) (void)fail(d, rc == PEER_OK || rc == PEER_BUSY ? PEER_CLOSED : rc);
}
static PeerResult enter(ServerPeerDiscovery *d, uint64_t now) {
    if (!d || !d->initialized) return PEER_INVALID;
    if (d->busy) return PEER_BUSY;
    if (d->failed) return d->failure;
    if (now < d->last_now) return fail(d, PEER_STALE);
    if (now >= d->deadline) return fail(d, PEER_TIMEOUT);
    Peer128 peer;
    if (!server_peer_tls_discovery_channel(d->config.channel, d->config.credentials, &peer) ||
        !peer128_equal(&peer, &d->remote.peer)) return fail(d, PEER_AUTH);
    d->last_now = now; d->busy = true; return PEER_OK;
}
static PeerResult finish(ServerPeerDiscovery *d, PeerResult rc) {
    if (rc != PEER_OK && rc != PEER_BUSY) rc = fail(d, rc);
    d->busy = false; return rc;
}
PeerResult server_peer_discovery_init(ServerPeerDiscovery *out, const ServerPeerDiscoveryConfig *c, uint64_t now) {
    if (!out || !c || !c->members || !c->members->entries || !c->members->scratch ||
        !c->members->epoch || !c->members->max_ttl_ms || c->members->max_ttl_ms > PEER_MEMBERS_TTL_MAX ||
        !c->storage || !c->capacity || c->capacity > PEER_MEMBERS_MAX || c->capacity != c->members->capacity ||
        !c->timeout_ms || c->timeout_ms > PEER_MEMBERS_TIMEOUT_MAX || !c->admit || !c->send) return PEER_INVALID;
    if (now > UINT64_MAX-c->timeout_ms) return PEER_EXHAUSTED;
    if (now < c->members->last_now) return PEER_STALE;
    Peer128 remote;
    if (!server_peer_tls_discovery_channel(c->channel, c->credentials, &remote)) return PEER_AUTH;
    uint8_t bytes[PEER_MEMBER_BYTES]; PeerResult rc = peer_member_write(&c->local, bytes, sizeof bytes);
    if (rc != PEER_OK) return rc;
    if (peer128_equal(&remote, &c->local.peer)) return PEER_CONFLICT;
    ServerPeerDiscovery d = {.config = *c, .remote = {.peer = remote}, .deadline = now+c->timeout_ms,
                             .last_now = now, .initialized = true};
    if (c->client) {
        rc = peer_members_receiver_init(&d.receiver, c->storage, c->capacity); if (rc != PEER_OK) return rc;
    }
    *out = d; return PEER_OK;
}
static PeerResult send_frame(ServerPeerDiscovery *d, uint8_t *frame, size_t payload) {
    w32(frame, (uint32_t)payload);
    PeerResult rc = d->config.send(d->config.ctx, frame, payload+4);
    if (rc != PEER_OK) return fail(d, rc == PEER_BUSY ? PEER_FULL : rc);
    ++d->tx_frames; return PEER_OK;
}
static PeerResult send_packet(ServerPeerDiscovery *d, const PeerMembersHeader *h, const PeerMemberRecord *records) {
    uint8_t frame[PEER_FRAME_MAX]; size_t size;
    PeerResult rc = peer_members_write(h, records, frame+4, sizeof frame-4, &size);
    return rc == PEER_OK ? send_frame(d, frame, size) : rc;
}
static PeerResult self(ServerPeerDiscovery *d) {
    PeerMembersHeader h = {.kind = PEER_MEMBERS_SELF, .epoch = d->config.members->epoch, .count = 1, .total = 1};
    PeerResult rc = peer_members_digest(&d->config.local, 1, h.digest);
    if (rc == PEER_OK) rc = send_packet(d, &h, &d->config.local);
    if (rc == PEER_OK) d->self_sent = true;
    return rc;
}
static PeerResult summary(ServerPeerDiscovery *d, uint64_t now) {
    PeerMemberSource local = {d->config.local.peer, d->config.local.boot};
    PeerResult rc = peer_members_merge(d->config.members, &d->config.local, 1, &local, now);
    if (rc != PEER_OK) return rc;
    rc = peer_members_snapshot(d->config.members, now, d->config.storage, d->config.capacity, &d->snapshot);
    if (rc != PEER_OK) return rc;
    PeerMembersHeader h = {.kind = PEER_MEMBERS_SUMMARY, .epoch = d->snapshot.epoch, .total = d->snapshot.count};
    memcpy(h.digest, d->snapshot.digest, 32); rc = send_packet(d, &h, NULL);
    if (rc == PEER_OK) d->summary_sent = true;
    return rc;
}
static PeerResult step(ServerPeerDiscovery *d, uint64_t now) {
    if (!d->self_sent) return self(d);
    if (!d->self_received) return PEER_BUSY;
    if (d->config.client) {
        if (d->committed && !d->ack_sent) {
            PeerResult rc = send_packet(d, &d->acknowledgement, NULL);
            if (rc == PEER_OK) d->ack_sent = true;
            return rc;
        }
        if (d->receiver.active && !d->request_sent) {
            PeerMembersHeader h; PeerResult rc = peer_members_request(&d->receiver, &h);
            if (rc == PEER_OK) rc = send_packet(d, &h, NULL);
            if (rc == PEER_OK) d->request_sent = true;
            return rc;
        }
    } else {
        if (!d->summary_sent) return summary(d, now);
        if (d->page_pending) {
            uint8_t frame[PEER_FRAME_MAX]; size_t size;
            PeerResult rc = peer_members_page(&d->snapshot, d->cursor, now, frame+4, sizeof frame-4, &size);
            if (rc == PEER_OK) rc = send_frame(d, frame, size);
            if (rc == PEER_OK) {
                d->cursor = (uint16_t)(d->cursor+(size-PEER_MEMBERS_HEADER)/PEER_MEMBER_BYTES);
                d->all_pages_sent = d->cursor == d->snapshot.count; d->page_pending = false;
            }
            return rc;
        }
    }
    return PEER_BUSY;
}
PeerResult server_peer_discovery_step(ServerPeerDiscovery *d, uint64_t now) {
    PeerResult rc = enter(d, now); return rc == PEER_OK ? finish(d, step(d, now)) : rc;
}
static PeerResult admit(ServerPeerDiscovery *d, const PeerMemberRecord *records, uint16_t count) {
    for (unsigned i = 0; i < count; ++i) {
        PeerResult rc = d->config.admit(d->config.ctx, &records[i]);
        if (rc != PEER_OK) return rc == PEER_BUSY ? PEER_QUOTA : rc;
    }
    return PEER_OK;
}
static bool matches(const PeerMembersHeader *h, const PeerMembersSnapshot *s) {
    return h->epoch == s->epoch && h->total == s->count && !memcmp(h->digest, s->digest, 32);
}
static PeerResult receive(ServerPeerDiscovery *d, const uint8_t *frame, size_t size, uint64_t now) {
    if (!frame) return PEER_INVALID;
    if (size < 4+PEER_MEMBERS_HEADER || size > PEER_FRAME_MAX || r32(frame) != size-4) return PEER_SIZE;
    PeerMembersHeader h; PeerMemberRecord records[PEER_MEMBERS_PAGE];
    PeerResult rc = peer_members_read(frame+4, size-4, &h, records, PEER_MEMBERS_PAGE);
    if (rc != PEER_OK) return rc;
    ++d->rx_frames;
    if (h.kind == PEER_MEMBERS_SELF) {
        if (d->self_received) return PEER_SEQUENCE;
        if (!peer128_equal(&records[0].peer, &d->remote.peer)) return PEER_AUTH;
        rc = admit(d, records, 1); if (rc != PEER_OK) return rc;
        PeerMemberSource remote = {records[0].peer, records[0].boot};
        rc = peer_members_merge(d->config.members, records, 1, &remote, now);
        if (rc == PEER_OK) { d->remote = remote; d->self_received = true; }
        return rc;
    }
    if (!d->self_received || !d->self_sent || d->acknowledged) return PEER_SEQUENCE;
    switch (h.kind) {
    case PEER_MEMBERS_DELTA:
        rc = admit(d, records, h.count);
        if (rc == PEER_OK) rc = peer_members_merge(d->config.members, records, h.count, &d->remote, now);
        if (rc == PEER_OK) ++d->delta_batches;
        return rc;
    case PEER_MEMBERS_SUMMARY:
        if (!d->config.client || d->receiver.active || d->committed) return PEER_SEQUENCE;
        return peer_members_begin(&d->receiver, &h, now, (uint32_t)(d->deadline-now));
    case PEER_MEMBERS_REQUEST:
        if (d->config.client || !d->summary_sent || d->page_pending || d->all_pages_sent ||
            !matches(&h, &d->snapshot) || h.first != d->cursor) return PEER_SEQUENCE;
        d->page_pending = true; return PEER_OK;
    case PEER_MEMBERS_PAGE_DATA:
        if (!d->config.client || !d->request_sent || d->committed) return PEER_SEQUENCE;
        rc = peer_members_receive(&d->receiver, &h, records, now);
        if (rc != PEER_OK) return rc;
        d->request_sent = false;
        if (d->receiver.complete) {
            rc = admit(d, d->receiver.records, d->receiver.received); if (rc != PEER_OK) return rc;
            d->acknowledgement = d->receiver.summary; d->acknowledgement.kind = PEER_MEMBERS_ACK;
            d->acknowledgement.first = d->acknowledgement.total;
            rc = peer_members_commit(&d->receiver, d->config.members, &d->remote, now);
            if (rc == PEER_OK) d->committed = true;
        }
        return rc;
    case PEER_MEMBERS_ACK:
        if (d->config.client || !d->all_pages_sent || !matches(&h, &d->snapshot)) return PEER_SEQUENCE;
        d->acknowledged = true; return PEER_OK;
    default: return PEER_INVALID;
    }
}
PeerResult server_peer_discovery_receive(ServerPeerDiscovery *d, const uint8_t *frame, size_t size, uint64_t now) {
    PeerResult rc = enter(d, now); return rc == PEER_OK ? finish(d, receive(d, frame, size, now)) : rc;
}
PeerResult server_peer_discovery_delta(ServerPeerDiscovery *d, const PeerMemberRecord *records, uint16_t count, uint64_t now) {
    PeerResult rc = enter(d, now); if (rc != PEER_OK) return rc;
    if (!count || count > PEER_MEMBERS_PAGE) return finish(d, PEER_SIZE);
    if (!d->self_sent || !d->self_received || d->ack_sent || d->acknowledged) return finish(d, PEER_BUSY);
    PeerMembersHeader h = {.kind = PEER_MEMBERS_DELTA, .epoch = d->config.members->epoch, .count = count, .total = count};
    rc = peer_members_digest(records, count, h.digest);
    if (rc == PEER_OK) rc = send_packet(d, &h, records);
    return finish(d, rc);
}
