#include "protocol.h"
#include <string.h>

static uint32_t r32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p+4) << 32; }
static void w32(uint8_t *p, uint32_t n) {
    for (unsigned i = 0; i < 4; i++) { p[i] = (uint8_t)n; n >>= 8; }
}
static void w64(uint8_t *p, uint64_t n) { w32(p, (uint32_t)n); w32(p+4, (uint32_t)(n >> 32)); }
static bool nonzero(const uint8_t *p, size_t n) {
    uint8_t bits = 0;
    for (size_t i = 0; i < n; i++) bits |= p[i];
    return bits != 0;
}
bool peer128_valid(const Peer128 *id) { return id && nonzero(id->bytes, 16); }
bool peer128_equal(const Peer128 *a, const Peer128 *b) { return !memcmp(a->bytes, b->bytes, 16); }
int peer128_compare(const Peer128 *a, const Peer128 *b) { return memcmp(a->bytes, b->bytes, 16); }
bool peer_domain_valid(const PeerDomain *id) {
    return id && peer128_valid(&id->peer) && peer128_valid(&id->boot) && id->generation;
}
bool peer_domain_equal(const PeerDomain *a, const PeerDomain *b) {
    return a->domain == b->domain && a->generation == b->generation &&
        peer128_equal(&a->peer, &b->peer) && peer128_equal(&a->boot, &b->boot);
}
bool peer_actor_equal(const PeerActor *a, const PeerActor *b) {
    return a->actor == b->actor && peer_domain_equal(&a->domain, &b->domain);
}
PeerResult peer_domain_write(const PeerDomain *id, uint8_t *out, size_t size) {
    if (!out || !peer_domain_valid(id)) return PEER_INVALID;
    if (size < PEER_DOMAIN_BYTES) return PEER_SIZE;
    memcpy(out, id->peer.bytes, 16); memcpy(out+16, id->boot.bytes, 16);
    w32(out+32, id->domain); w64(out+36, id->generation);
    return PEER_OK;
}
PeerResult peer_domain_read(const uint8_t *data, size_t size, PeerDomain *out) {
    if (!data || !out) return PEER_INVALID;
    if (size != PEER_DOMAIN_BYTES) return PEER_SIZE;
    PeerDomain id;
    memcpy(id.peer.bytes, data, 16); memcpy(id.boot.bytes, data+16, 16);
    id.domain = r32(data+32); id.generation = r64(data+36);
    if (!peer_domain_valid(&id)) return PEER_INVALID;
    *out = id; return PEER_OK;
}
PeerResult peer_actor_write(const PeerActor *id, uint8_t *out, size_t size) {
    if (!id || !out) return PEER_INVALID;
    if (size < PEER_IDENTITY_BYTES) return PEER_SIZE;
    PeerResult r = peer_domain_write(&id->domain, out, size);
    if (r == PEER_OK) w64(out+44, id->actor); /* zero is the door */
    return r;
}
PeerResult peer_actor_read(const uint8_t *data, size_t size, PeerActor *out) {
    if (!data || !out) return PEER_INVALID;
    if (size != PEER_IDENTITY_BYTES) return PEER_SIZE;
    PeerActor id;
    PeerResult r = peer_domain_read(data, PEER_DOMAIN_BYTES, &id.domain);
    if (r == PEER_OK) { id.actor = r64(data+44); *out = id; }
    return r;
}
PeerResult peer_ref_write(const PeerRef *id, uint8_t *out, size_t size) {
    if (!id || !id->serial) return PEER_INVALID;
    PeerActor value = { id->domain, id->serial };
    return peer_actor_write(&value, out, size);
}
PeerResult peer_ref_read(const uint8_t *data, size_t size, PeerRef *out) {
    if (!out) return PEER_INVALID;
    PeerActor value;
    PeerResult r = peer_actor_read(data, size, &value);
    if (r != PEER_OK) return r;
    if (!value.actor) return PEER_INVALID;
    *out = (PeerRef){ value.domain, value.actor }; return PEER_OK;
}

static bool hello_valid(const PeerHello *h) {
    return h && (h->role == PEER_DIALER || h->role == PEER_ACCEPTOR) &&
        (h->auth == PEER_TLS || h->auth == PEER_HMAC) &&
        h->max_frame >= PEER_FRAME_MIN && h->max_frame <= PEER_FRAME_MAX &&
        !(h->required & ~h->capabilities) && (h->capabilities & PEER_CAP_IDENTITY) &&
        (h->capabilities & (PEER_CAP_REF48 | PEER_CAP_REF64)) &&
        peer128_valid(&h->cluster) && peer128_valid(&h->peer) && peer128_valid(&h->boot) &&
        nonzero(h->nonce, sizeof h->nonce);
}
/* Structurally valid HELLOs only. Absence of the bit is the compact
 * profile; existing compact HELLOs are unchanged on the wire. */
static bool profile_valid(const PeerHello *h) {
    const uint64_t wide = PEER_CAP_WIDE | PEER_CAP_REF64;
    return !(h->capabilities & PEER_CAP_WIDE) || (h->required & wide) == wide;
}
PeerResult peer_hello_write(const PeerHello *h, uint8_t *out, size_t size) {
    if (!out || !hello_valid(h)) return PEER_INVALID;
    if (!profile_valid(h)) return PEER_PROFILE;
    if (size < PEER_HELLO_BYTES) return PEER_SIZE;
    w32(out, PEER_HELLO_BYTES - 4); memcpy(out+4, "GGP2", 4);
    out[8] = 2; out[9] = 0; out[10] = h->role; out[11] = h->auth;
    w64(out+12, h->capabilities); w64(out+20, h->required); w32(out+28, h->max_frame);
    memcpy(out+32, h->cluster.bytes, 16); memcpy(out+48, h->peer.bytes, 16);
    memcpy(out+64, h->boot.bytes, 16); memcpy(out+80, h->nonce, 32);
    return PEER_OK;
}
PeerResult peer_hello_read(const uint8_t *data, size_t size, PeerHello *out) {
    if (!data || !out) return PEER_INVALID;
    if (size != PEER_HELLO_BYTES || r32(data) != PEER_HELLO_BYTES - 4) return PEER_SIZE;
    if (memcmp(data+4, "GGP2", 4) || data[8] != 2 || data[9]) return PEER_VERSION;
    PeerHello h;
    h.role = data[10]; h.auth = data[11]; h.capabilities = r64(data+12);
    h.required = r64(data+20); h.max_frame = r32(data+28);
    memcpy(h.cluster.bytes, data+32, 16); memcpy(h.peer.bytes, data+48, 16);
    memcpy(h.boot.bytes, data+64, 16); memcpy(h.nonce, data+80, 32);
    if (!hello_valid(&h)) return PEER_INVALID;
    /* Profile consistency is checked by negotiation, after the caller's
     * cluster/known-peer/PeerID checks and negotiation's own identity checks. */
    *out = h; return PEER_OK;
}
PeerResult peer_negotiate(const PeerHello *a, const PeerHello *b, PeerNegotiated *out) {
    if (!out || !hello_valid(a) || !hello_valid(b) || a->role == b->role) return PEER_INVALID;
    if (!peer128_equal(&a->cluster, &b->cluster)) return PEER_CLUSTER;
    if (peer128_equal(&a->peer, &b->peer)) return PEER_CONFLICT; /* either boot: no ordering */
    if (a->auth != b->auth) return PEER_AUTH; /* no downgrade */
    if (!profile_valid(a) || !profile_valid(b) ||
        ((a->capabilities ^ b->capabilities) & PEER_CAP_WIDE)) return PEER_PROFILE; /* never mixed */
    PeerNegotiated n = {0};
    n.capabilities = a->capabilities & b->capabilities & PEER_CAP_KNOWN;
    if (((a->required | b->required) & ~n.capabilities) ||
        !(n.capabilities & (PEER_CAP_REF48 | PEER_CAP_REF64))) return PEER_CAPABILITY;
    n.auth = a->auth;
    n.ref_bits = n.capabilities & PEER_CAP_REF64 ? 64 : 48;
    n.max_frame = a->max_frame < b->max_frame ? a->max_frame : b->max_frame;
    /* Canonical full transcript, including unknown optional capability bits.
     * Session derivation is NOT authentication; it binds later frame MACs
     * to the exact transcript that the host must authenticate. */
    uint8_t data[PEER_HELLO_BYTES], hash[32];
    static const uint8_t label[] = "gogo-peer-v2-session";
    Sha256 sha; sha256_init(&sha); sha256_update(&sha, label, sizeof label - 1);
    peer_hello_write(a->role == PEER_DIALER ? a : b, data, sizeof data);
    sha256_update(&sha, data, sizeof data);
    peer_hello_write(a->role == PEER_DIALER ? b : a, data, sizeof data);
    sha256_update(&sha, data, sizeof data); sha256_final(&sha, hash);
    memcpy(n.session.bytes, hash, 16);
    if (!peer128_valid(&n.session)) return PEER_INVALID;
    *out = n; return PEER_OK;
}

static bool frame_valid(const PeerFrame *f) {
    if (!f || (f->payload_bytes && !f->payload)) return false;
    if ((f->type >= PEER_SEND && f->type <= PEER_KILL) || f->type == PEER_CREDIT)
        return f->source_boot && f->target_boot;
    return ((f->type >= PEER_READY && f->type <= PEER_LEAVE) || f->type == PEER_DOMAIN_STATUS || f->type == PEER_DIRECTORY) &&
        !f->source && !f->target && !f->source_boot && !f->target_boot;
}
PeerResult peer_wire_init(PeerWire *w, const PeerNegotiated *n, bool dialer, const HmacKey *key) {
    if (!w || !n || !peer128_valid(&n->session) || n->max_frame < PEER_FRAME_MIN ||
        n->max_frame > PEER_FRAME_MAX || (n->auth != PEER_TLS && n->auth != PEER_HMAC) ||
        (n->auth == PEER_HMAC && !key) || (n->ref_bits != 48 && n->ref_bits != 64) ||
        (n->capabilities & ~PEER_CAP_KNOWN) || !(n->capabilities & PEER_CAP_IDENTITY) ||
        !(n->capabilities & (n->ref_bits == 48 ? PEER_CAP_REF48 : PEER_CAP_REF64)) ||
        ((n->capabilities & PEER_CAP_WIDE) && n->ref_bits != 64)) return PEER_INVALID;
    memset(w, 0, sizeof *w); w->negotiated = *n; w->dialer = dialer;
    if (key) w->key = *key;
    w->tx_next = w->rx_next = 1;
    return PEER_OK;
}
void peer_wire_fail(PeerWire *w) { if (w) w->failed = true; }
static void frame_mac(const PeerWire *w, bool from_dialer, const uint8_t *data, size_t n, uint8_t out[32]) {
    static const uint8_t label[] = "gogo-peer-v2-frame";
    uint8_t context[sizeof label - 1 + 16 + 1];
    memcpy(context, label, sizeof label - 1);
    memcpy(context + sizeof label - 1, w->negotiated.session.bytes, 16);
    context[sizeof context - 1] = from_dialer ? PEER_DIALER : PEER_ACCEPTOR;
    hmac_mac(&w->key, context, sizeof context, data, n, out);
}
PeerResult peer_frame_write(PeerWire *w, const PeerFrame *f, uint8_t *out, size_t capacity, size_t *written) {
    if (!w || !out || !written || !frame_valid(f)) return PEER_INVALID;
    if (w->failed) return PEER_CLOSED;
    if (!w->tx_next || w->tx_next == UINT64_MAX) { w->failed = true; return PEER_EXHAUSTED; }
    size_t mac = w->negotiated.auth == PEER_HMAC ? PEER_MAC_BYTES : 0;
    if (f->payload_bytes > w->negotiated.max_frame - PEER_FRAME_HEADER - mac) return PEER_SIZE;
    size_t size = PEER_FRAME_HEADER + (size_t)f->payload_bytes + mac;
    if (capacity < size) return PEER_SIZE;
    w32(out, (uint32_t)size - 4); out[4] = f->type; out[5] = out[6] = out[7] = 0;
    w32(out+8, f->source); w64(out+12, f->source_boot);
    w32(out+20, f->target); w64(out+24, f->target_boot); w64(out+32, w->tx_next);
    if (f->payload_bytes) memcpy(out+40, f->payload, f->payload_bytes);
    if (mac) { uint8_t tag[32]; frame_mac(w, w->dialer, out, size - mac, tag); memcpy(out+size-mac, tag, mac); }
    w->tx_next++; *written = size; return PEER_OK;
}
PeerResult peer_frame_read(PeerWire *w, const uint8_t *data, size_t size, PeerFrame *out) {
    if (!w || !data || !out) return PEER_INVALID;
    if (w->failed) return PEER_CLOSED;
    PeerResult error = PEER_SIZE;
    size_t mac = w->negotiated.auth == PEER_HMAC ? PEER_MAC_BYTES : 0;
    if (size < PEER_FRAME_HEADER + mac || size > w->negotiated.max_frame || r32(data) != size - 4) goto fail;
    if (mac) {
        uint8_t tag[32], diff = 0; frame_mac(w, !w->dialer, data, size-mac, tag);
        for (size_t i = 0; i < mac; i++) diff |= tag[i] ^ data[size-mac+i];
        if (diff) { error = PEER_AUTH; goto fail; }
    }
    PeerFrame f = { .type = data[4], .source = r32(data+8), .source_boot = r64(data+12),
        .target = r32(data+20), .target_boot = r64(data+24), .sequence = r64(data+32),
        .payload = data+40, .payload_bytes = (uint32_t)(size - PEER_FRAME_HEADER - mac) };
    error = PEER_INVALID;
    if (data[5] || data[6] || data[7] || !frame_valid(&f)) goto fail;
    error = PEER_SEQUENCE;
    if (!w->rx_next || f.sequence != w->rx_next) goto fail;
    error = PEER_EXHAUSTED;
    if (w->rx_next == UINT64_MAX) goto fail;
    w->rx_next++; *out = f; return PEER_OK;
fail:
    w->failed = true; return error;
}
