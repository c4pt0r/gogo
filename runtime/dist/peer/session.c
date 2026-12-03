#include "session.h"
#include <string.h>

enum { TX_HELLO=1, RX_HELLO=2, TX_AUTH=4, RX_AUTH=8, TX_READY=16, RX_READY=32 };
enum { PENDING_NONE, PENDING_HELLO, PENDING_AUTH, PENDING_READY, PENDING_FRAME };
static void erase(void *p, size_t n) { volatile uint8_t *v = p; while (n--) *v++ = 0; }
static bool equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0; for (size_t i = 0; i < n; i++) diff |= a[i]^b[i]; return !diff;
}
static void enter(const PeerSessionLease *l) { if (l->guard) l->guard->enter(l->guard->ctx); }
static void leave(const PeerSessionLease *l) { if (l->guard) l->guard->leave(l->guard->ctx); }
static bool lease_matches(const PeerSessionLease *l, uint64_t generation, const Peer128 *id) {
    return l && id && generation && l->generation == generation &&
           l->state != PEER_LEASE_FREE && peer128_equal(&l->session, id);
}
PeerResult peer_lease_init(PeerSessionLease *l, const Peer128 *peer) {
    if (!l || !peer128_valid(peer)) return PEER_INVALID;
    memset(l, 0, sizeof *l); l->peer = *peer; return PEER_OK;
}
/* Guard held. */
static PeerResult lease_fence(PeerSessionLease *l, uint64_t generation, const Peer128 *id) {
    if (!lease_matches(l, generation, id)) return PEER_STALE;
    l->state = PEER_LEASE_FENCED; return PEER_OK;
}
PeerResult peer_lease_fence(PeerSessionLease *l, uint64_t generation, const Peer128 *id) {
    if (!l) return PEER_STALE;
    enter(l); PeerResult r = lease_fence(l, generation, id); leave(l); return r;
}
static PeerResult lease_cleaned(PeerSessionLease *l, uint64_t generation, const Peer128 *id) {
    if (!lease_matches(l, generation, id)) return PEER_STALE;
    if (l->state != PEER_LEASE_FENCED) return PEER_BUSY;
    l->state = PEER_LEASE_FREE;
    memset(&l->boot, 0, sizeof l->boot); memset(&l->session, 0, sizeof l->session);
    return PEER_OK;
}
PeerResult peer_lease_cleaned(PeerSessionLease *l, uint64_t generation, const Peer128 *id) {
    if (!l) return PEER_STALE;
    enter(l); PeerResult r = lease_cleaned(l, generation, id); leave(l); return r;
}
void peer_session_fail(PeerSession *s, PeerResult why) {
    if (!s || s->phase == PEER_SESSION_FAILED) return;
    if (s->generation || s->dial) {
        enter(s->lease);
        if (s->generation) (void)lease_fence(s->lease, s->generation, &s->wire.negotiated.session);
        if (s->dial && s->lease->dial == s->dial) s->lease->dial = 0;
        leave(s->lease);
    }
    s->phase = PEER_SESSION_FAILED; s->error = why == PEER_OK ? PEER_CLOSED : why;
    s->pending = PENDING_NONE; peer_wire_fail(&s->wire);
    erase(s->psk, sizeof s->psk); erase(&s->auth_key, sizeof s->auth_key);
    erase(&s->wire.key, sizeof s->wire.key);
}
static PeerResult fail(PeerSession *s, PeerResult why) { peer_session_fail(s, why); return why; }
static PeerResult init(PeerSession *s, PeerSessionLease *l, const PeerHello *local,
                        uint64_t now, uint32_t timeout) {
    uint8_t hello[PEER_HELLO_BYTES];
    if (!s || !l || !local || !peer128_valid(&l->peer) || !timeout || now > UINT64_MAX-timeout)
        return PEER_INVALID;
    PeerResult valid = peer_hello_write(local, hello, sizeof hello);
    if (valid != PEER_OK) return valid == PEER_PROFILE ? valid : PEER_INVALID;
    int cmp = peer128_compare(&local->peer, &l->peer);
    if (!cmp || local->role != (cmp < 0 ? PEER_DIALER : PEER_ACCEPTOR)) return PEER_CONFLICT;
    uint64_t dial = 0;
    if (local->role == PEER_DIALER) {
        enter(l);
        PeerResult r = l->dial ? PEER_BUSY : l->next_dial == UINT64_MAX ? PEER_EXHAUSTED : PEER_OK;
        if (r == PEER_OK) { dial = ++l->next_dial; l->dial = dial; }
        leave(l);
        if (r != PEER_OK) return r;
    }
    memset(s, 0, sizeof *s); s->local = *local; s->lease = l;
    s->deadline = now+timeout; s->dial = dial;
    return PEER_OK;
}
PeerResult peer_session_init(PeerSession *s, PeerSessionLease *l, const PeerHello *local,
                             const uint8_t psk[PEER_PSK_BYTES], uint64_t now, uint32_t timeout) {
    if (!local || !psk) return PEER_INVALID;
    if (local->auth != PEER_HMAC) return PEER_AUTH;
    uint8_t any = 0;
    for (unsigned i = 0; i < PEER_PSK_BYTES; i++) any |= psk[i];
    if (!any) return PEER_INVALID;
    PeerResult r = init(s, l, local, now, timeout);
    if (r == PEER_OK) memcpy(s->psk, psk, sizeof s->psk);
    return r;
}
PeerResult peer_session_init_tls(PeerSession *s, PeerSessionLease *l, const PeerHello *local,
                                 const Peer128 *authenticated, uint64_t now, uint32_t timeout) {
    if (!local || !l || !authenticated) return PEER_INVALID;
    if (local->auth != PEER_TLS || !peer128_equal(authenticated, &l->peer)) return PEER_AUTH;
    return init(s, l, local, now, timeout);
}

/* RFC 5869 HKDF-SHA256. Extract salt is a domain-separated transcript hash;
 * each Expand produces one SHA256 block with a distinct info label. This
 * code never treats the 128-bit SessionID as the entire transcript. */
static void expand(const HmacKey *prk, const char *label, const uint8_t hash[32], HmacKey *out) {
    uint8_t info[96], key[32]; size_t n = strlen(label);
    memcpy(info, label, n); memcpy(info+n, hash, 32); info[n+32] = 1;
    hmac_mac(prk, info, n+33, NULL, 0, key); hmac_key(out, key, sizeof key); erase(key, sizeof key);
}
static PeerResult keys(PeerSession *s) {
    PeerNegotiated n; PeerResult r = peer_negotiate(&s->local, &s->remote, &n);
    if (r != PEER_OK) return r;
    if (s->local.auth == PEER_TLS) return peer_wire_init(&s->wire, &n, s->local.role == PEER_DIALER, NULL);
    uint8_t hello[PEER_HELLO_BYTES], hash[32], prk_bytes[32]; Sha256 sha;
    static const uint8_t label[] = "gogo-peer-v2-handshake-keys";
    sha256_init(&sha); sha256_update(&sha, label, sizeof label-1);
    peer_hello_write(s->local.role == PEER_DIALER ? &s->local : &s->remote, hello, sizeof hello);
    sha256_update(&sha, hello, sizeof hello);
    peer_hello_write(s->local.role == PEER_DIALER ? &s->remote : &s->local, hello, sizeof hello);
    sha256_update(&sha, hello, sizeof hello); sha256_final(&sha, hash);
    HmacKey salt, prk, frame;
    hmac_key(&salt, hash, sizeof hash); hmac_mac(&salt, s->psk, sizeof s->psk, NULL, 0, prk_bytes);
    hmac_key(&prk, prk_bytes, sizeof prk_bytes);
    expand(&prk, "gogo-peer-v2-auth-key", hash, &s->auth_key);
    expand(&prk, "gogo-peer-v2-frame-key", hash, &frame);
    r = peer_wire_init(&s->wire, &n, s->local.role == PEER_DIALER, &frame);
    erase(s->psk, sizeof s->psk); erase(prk_bytes, sizeof prk_bytes);
    erase(&salt, sizeof salt); erase(&prk, sizeof prk); erase(&frame, sizeof frame);
    return r;
}
static void auth_record(const PeerSession *s, uint8_t role, uint8_t out[PEER_AUTH_BYTES]) {
    static const uint8_t label[] = "gogo-peer-v2-auth";
    memset(out, 0, PEER_AUTH_BYTES); out[0] = PEER_AUTH_BYTES-4;
    memcpy(out+4, "GGA2", 4); out[8] = role;
    memcpy(out+12, s->wire.negotiated.session.bytes, 16);
    hmac_mac(&s->auth_key, label, sizeof label-1, out, 28, out+28);
}
static void progress(PeerSession *s) {
    if ((s->flags & (TX_AUTH|RX_AUTH)) == (TX_AUTH|RX_AUTH)) {
        erase(&s->auth_key, sizeof s->auth_key); s->phase = PEER_SESSION_READY;
    } else if (s->flags & RX_HELLO) s->phase = PEER_SESSION_AUTH;
    if ((s->flags & (TX_READY|RX_READY)) == (TX_READY|RX_READY)) {
        enter(s->lease);
        bool held = lease_matches(s->lease, s->generation, &s->wire.negotiated.session) &&
            s->lease->state == PEER_LEASE_CLAIMED;
        if (held) s->lease->state = PEER_LEASE_ACTIVE;
        leave(s->lease);
        if (!held) { peer_session_fail(s, PEER_STALE); return; }
        s->phase = PEER_SESSION_ACTIVE;
    }
}
bool peer_session_active(const PeerSession *s) {
    return s && s->phase == PEER_SESSION_ACTIVE && s->lease->state == PEER_LEASE_ACTIVE &&
           lease_matches(s->lease, s->generation, &s->wire.negotiated.session);
}
/* Guard held. */
static PeerResult claim_locked(PeerSession *s) {
    PeerSessionLease *l = s->lease;
    if (s->generation) return lease_matches(l, s->generation, &s->wire.negotiated.session) &&
        l->state == PEER_LEASE_CLAIMED ? PEER_OK : PEER_STALE;
    if (l->state == PEER_LEASE_FENCED) return PEER_BUSY;
    if (l->state != PEER_LEASE_FREE) return PEER_CONFLICT;
    if (l->generation == UINT64_MAX) return PEER_EXHAUSTED;
    l->generation++; l->boot = s->remote.boot; l->session = s->wire.negotiated.session;
    l->state = PEER_LEASE_CLAIMED; s->generation = l->generation; return PEER_OK;
}
static PeerResult claim(PeerSession *s) {
    enter(s->lease); PeerResult r = claim_locked(s); leave(s->lease); return r;
}
PeerResult peer_session_output(PeerSession *s, uint8_t *out, size_t cap, size_t *written) {
    if (!s || !out || !written) return PEER_INVALID;
    if (s->phase == PEER_SESSION_FAILED) return PEER_CLOSED;
    if (s->pending) return PEER_BUSY;
    if (!(s->flags & TX_HELLO)) {
        PeerResult r = peer_hello_write(&s->local, out, cap); if (r != PEER_OK) return r;
        s->pending = PENDING_HELLO; *written = PEER_HELLO_BYTES;
    } else if ((s->flags & RX_HELLO) && !(s->flags & TX_AUTH)) {
        if (cap < PEER_AUTH_BYTES) return PEER_SIZE;
        auth_record(s, s->local.role, out); s->pending = PENDING_AUTH; *written = PEER_AUTH_BYTES;
    } else if ((s->flags & (TX_AUTH|RX_AUTH)) == (TX_AUTH|RX_AUTH) && !(s->flags & TX_READY)) {
        if (cap < PEER_FRAME_HEADER+(s->local.auth == PEER_HMAC ? PEER_MAC_BYTES : 0)+16u) return PEER_SIZE;
        PeerResult r = claim(s);
        if (r != PEER_OK) return r == PEER_BUSY ? r : fail(s, r);
        PeerFrame ready = {.type = PEER_READY, .payload = s->wire.negotiated.session.bytes, .payload_bytes = 16};
        r = peer_frame_write(&s->wire, &ready, out, cap, written);
        if (r != PEER_OK) return fail(s, r);
        s->pending = PENDING_READY;
    } else *written = 0;
    return PEER_OK;
}
PeerResult peer_session_sent(PeerSession *s) {
    if (!s) return PEER_INVALID;
    if (s->phase == PEER_SESSION_FAILED) return PEER_CLOSED;
    if (!s->pending) return PEER_INVALID;
    if (s->pending == PENDING_HELLO) s->flags |= TX_HELLO;
    else if (s->pending == PENDING_AUTH) s->flags |= TX_AUTH;
    else if (s->pending == PENDING_READY) s->flags |= TX_READY;
    bool handshake = s->pending != PENDING_FRAME;
    s->pending = PENDING_NONE;
    if (handshake) progress(s);
    return s->phase == PEER_SESSION_FAILED ? s->error : PEER_OK;
}
PeerResult peer_session_receive(PeerSession *s, const uint8_t *data, size_t size, PeerFrame *out, bool *has_frame) {
    if (!s || !data || !out || !has_frame) return PEER_INVALID;
    if (s->phase == PEER_SESSION_FAILED) return PEER_CLOSED;
    if (!(s->flags & RX_HELLO)) {
        PeerHello remote; PeerResult r = peer_hello_read(data, size, &remote);
        if (r != PEER_OK) return fail(s, r);
        if (!peer128_equal(&remote.peer, &s->lease->peer)) return fail(s, PEER_AUTH);
        s->remote = remote; r = keys(s); if (r != PEER_OK) return fail(s, r);
        /* TLS authenticated the channel before initialization. The remote
         * HELLO must still match that certificate's exact peer and cluster. */
        if (s->local.auth == PEER_TLS) s->flags |= TX_AUTH | RX_AUTH;
        s->flags |= RX_HELLO; progress(s);
    } else if (!(s->flags & RX_AUTH)) {
        if (size != PEER_AUTH_BYTES) return fail(s, PEER_SIZE);
        uint8_t expected[PEER_AUTH_BYTES]; auth_record(s, s->remote.role, expected);
        bool ok = equal(expected, data, sizeof expected); erase(expected, sizeof expected);
        if (!ok) return fail(s, PEER_AUTH);
        s->flags |= RX_AUTH; progress(s);
    } else {
        bool active = peer_session_active(s);
        if (s->phase == PEER_SESSION_ACTIVE && !active) return fail(s, PEER_STALE);
        PeerFrame f; PeerResult r = peer_frame_read(&s->wire, data, size, &f);
        if (r != PEER_OK) return fail(s, r);
        if (!active) {
            if (!(s->flags & TX_HELLO) || !(s->flags & TX_AUTH) || (s->flags & RX_READY) || f.type != PEER_READY ||
                f.payload_bytes != 16 || !equal(f.payload, s->wire.negotiated.session.bytes, 16))
                return fail(s, PEER_INVALID);
            s->flags |= RX_READY; progress(s);
            if (s->phase == PEER_SESSION_FAILED) return s->error;
        } else {
            if (f.type == PEER_READY) return fail(s, PEER_INVALID);
            *out = f; *has_frame = true; return PEER_OK;
        }
    }
    *has_frame = false; return PEER_OK;
}
PeerResult peer_session_write(PeerSession *s, const PeerFrame *f, uint8_t *out, size_t cap, size_t *written) {
    if (!s || !f || !out || !written || f->type == PEER_READY) return PEER_INVALID;
    if (s->phase == PEER_SESSION_FAILED) return PEER_CLOSED;
    if (!peer_session_active(s)) return s->phase == PEER_SESSION_ACTIVE ? fail(s, PEER_STALE) : PEER_BUSY;
    if (s->pending) return PEER_BUSY;
    PeerResult r = peer_frame_write(&s->wire, f, out, cap, written);
    if (s->wire.failed) return fail(s, r);
    if (r == PEER_OK) s->pending = PENDING_FRAME;
    return r;
}
PeerResult peer_session_tick(PeerSession *s, uint64_t now) {
    if (!s) return PEER_INVALID;
    if (s->phase == PEER_SESSION_FAILED) return PEER_CLOSED;
    if (s->phase == PEER_SESSION_ACTIVE) return peer_session_active(s) ? PEER_OK : fail(s, PEER_STALE);
    return now < s->deadline ? PEER_OK : fail(s, PEER_TIMEOUT);
}
