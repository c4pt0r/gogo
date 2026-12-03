#include "session_fixture.h"

static void handshake(void) {
    SessionPair p; session_pair(&p); uint8_t out[4096]; size_t n;
    CHECK(peer_session_sent(&p.a) == PEER_INVALID);
    PeerSession before = p.a;
    CHECK(peer_session_output(&p.a, out, 111, &n) == PEER_SIZE && !memcmp(&p.a, &before, sizeof before));
    session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
    CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK && n == 60);
    check_hex(out, n, "38000000474741320100000096a8445fbff7a57d92c16768e0604ef07ec8f471f1e5a5e8c2c2d287a990e5578a763bd82bee4866a74bfb1702189fdb");
    CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_BUSY);
    session_receive(&p.b, out, n); CHECK(peer_session_sent(&p.a) == PEER_OK);
    session_transfer(&p.b, &p.a, out);
    check_hex(out, 60, "38000000474741320200000096a8445fbff7a57d92c16768e0604ef001df6d764fb9b4251613c048f2628512922d0e058ca3066a41850a3dcbaf1bc5");
    CHECK(peer_session_output(&p.a, out, 71, &n) == PEER_SIZE && p.la.state == PEER_LEASE_FREE);
    CHECK(session_transfer(&p.a, &p.b, out) == 72);
    check_hex(out, 72, "4400000010000000000000000000000000000000000000000000000000000000010000000000000096a8445fbff7a57d92c16768e0604ef0730d063e04f0789a945c56577dd11402");
    CHECK(!peer_session_active(&p.a) && !peer_session_active(&p.b));
    CHECK(peer_session_output(&p.b, out, sizeof out, &n) == PEER_OK && n == 72);
    check_hex(out, n, "4400000010000000000000000000000000000000000000000000000000000000010000000000000096a8445fbff7a57d92c16768e0604ef081fd7ccf813e93efa6592d4400fc8002");
    CHECK(!peer_session_active(&p.b)); // preparing READY is not submitting it
    session_receive(&p.a, out, n); CHECK(peer_session_active(&p.a));
    CHECK(peer_session_sent(&p.b) == PEER_OK && peer_session_active(&p.b));
    CHECK(peer_session_tick(&p.a, UINT64_MAX) == PEER_OK); // handshake timeout no longer applies
    uint8_t zeros[sizeof(HmacKey)] = {0};
    CHECK(!memcmp(p.a.psk, zeros, sizeof p.a.psk) && !memcmp(&p.a.auth_key, zeros, sizeof p.a.auth_key));
    CHECK(peer_lease_cleaned(&p.la, p.a.generation, &p.a.wire.negotiated.session) == PEER_BUSY);
}
static void auth_failures(void) {
    for (size_t i = 0; i < PEER_AUTH_BYTES; i++) {
        SessionPair p; session_pair(&p); uint8_t out[4096]; size_t n;
        session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
        CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK); out[i] ^= 1;
        PeerFrame frame = {.type = 0xab}; bool has = true;
        CHECK(peer_session_receive(&p.b, out, n, &frame, &has) == PEER_AUTH);
        CHECK(has && frame.type == 0xab && p.b.phase == PEER_SESSION_FAILED && p.lb.state == PEER_LEASE_FREE);
        CHECK(peer_session_receive(&p.b, out, n, &frame, &has) == PEER_CLOSED);
    }
    /* Every changed HELLO byte either fails validation/negotiation or makes
     * the complete-transcript AUTH disagree, including unknown capability bits. */
    for (size_t i = 0; i < PEER_HELLO_BYTES; i++) {
        SessionPair p; session_pair(&p); uint8_t out[4096]; size_t n; PeerFrame frame; bool has;
        CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK);
        CHECK(peer_session_sent(&p.a) == PEER_OK); out[i] ^= 1;
        PeerResult r = peer_session_receive(&p.b, out, n, &frame, &has);
        if (r == PEER_OK) {
            session_transfer(&p.b, &p.a, out);
            CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK);
            CHECK(peer_session_receive(&p.b, out, n, &frame, &has) == PEER_AUTH);
        }
        CHECK(p.b.phase == PEER_SESSION_FAILED);
    }
    SessionPair p; session_pair(&p); uint8_t out[4096], replay[60]; size_t n; PeerFrame frame; bool has;
    session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
    CHECK(peer_session_output(&p.a, replay, sizeof replay, &n) == PEER_OK);
    CHECK(peer_session_receive(&p.a, replay, n, &frame, &has) == PEER_AUTH); // reflection
    session_pair(&p); session_init(&p.b, &p.lb, 2, 1, 1);
    session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
    CHECK(peer_session_receive(&p.b, replay, sizeof replay, &frame, &has) == PEER_AUTH);
    session_pair(&p); p.b.psk[0] ^= 1;
    session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
    CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK);
    CHECK(peer_session_receive(&p.b, out, n, &frame, &has) == PEER_AUTH);
}
static void readiness(void) {
    SessionPair p; session_pair(&p); uint8_t out[4096]; size_t n; PeerFrame f, got; bool has;
    f = (PeerFrame){.type = PEER_SEND, .source_boot = 1, .target_boot = 2};
    CHECK(peer_session_write(&p.a, &f, out, sizeof out, &n) == PEER_BUSY);
    session_authenticated(&p.a, &p.b);
    /* Even a correctly authenticated early business frame is prohibited. */
    CHECK(peer_frame_write(&p.a.wire, &f, out, sizeof out, &n) == PEER_OK);
    CHECK(peer_session_receive(&p.b, out, n, &got, &has) == PEER_INVALID);
    for (size_t i = 0; i < 72; i++) {
        session_pair(&p); session_authenticated(&p.a, &p.b);
        CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_OK); out[i] ^= 1;
        CHECK(peer_session_receive(&p.b, out, n, &got, &has) != PEER_OK);
        CHECK(!peer_session_active(&p.b));
        peer_session_fail(&p.a, PEER_CLOSED); CHECK(p.la.state == PEER_LEASE_FENCED);
    }
    session_pair(&p); session_ready(&p.a, &p.b);
    f = (PeerFrame){.type = PEER_READY, .payload = p.a.wire.negotiated.session.bytes, .payload_bytes = 16};
    CHECK(peer_session_write(&p.a, &f, out, sizeof out, &n) == PEER_INVALID);
    CHECK(peer_frame_write(&p.a.wire, &f, out, sizeof out, &n) == PEER_OK);
    CHECK(peer_session_receive(&p.b, out, n, &got, &has) == PEER_INVALID);
    CHECK(p.lb.state == PEER_LEASE_FENCED);
}
static void duplicate_and_cleanup(void) {
    SessionPair p; session_pair(&p); session_ready(&p.a, &p.b);
    uint8_t out[4096]; size_t n; PeerSession a, b;
    for (unsigned reboot = 0; reboot < 2; reboot++) {
        /* An uncooperative remote can ignore its own dial lease. The
         * acceptor still rejects it without displacing its active session. */
        PeerSessionLease extra; Peer128 id = sid(2); CHECK(peer_lease_init(&extra, &id) == PEER_OK);
        session_init(&a, &extra, 1, 2, 1); session_init(&b, &p.lb, 2, 1, 1);
        if (reboot) a.local.boot = sid(3); // neither smaller nor larger boot replaces ACTIVE
        session_authenticated(&a, &b);
        CHECK(peer_session_output(&b, out, sizeof out, &n) == PEER_CONFLICT);
        peer_session_fail(&a, PEER_CLOSED);
        CHECK(peer_session_active(&p.a) && peer_session_active(&p.b));
    }
    Peer128 old = p.a.wire.negotiated.session; uint64_t ag = p.a.generation, bg = p.b.generation;
    peer_session_fail(&p.a, PEER_CLOSED); peer_session_fail(&p.b, PEER_CLOSED);
    session_init(&a, &p.la, 1, 2, 2); session_init(&b, &p.lb, 2, 1, 2);
    session_authenticated(&a, &b);
    CHECK(peer_session_output(&a, out, sizeof out, &n) == PEER_BUSY && !a.generation);
    CHECK(peer_session_output(&b, out, sizeof out, &n) == PEER_BUSY && !b.generation);
    CHECK(peer_lease_cleaned(&p.la, ag+1, &old) == PEER_STALE);
    CHECK(peer_lease_cleaned(&p.la, ag, &old) == PEER_OK);
    session_transfer(&a, &b, out); CHECK(!peer_session_active(&b));
    CHECK(peer_lease_cleaned(&p.lb, bg, &old) == PEER_OK); session_transfer(&b, &a, out);
    CHECK(peer_session_active(&a) && peer_session_active(&b));
    CHECK(a.generation == ag+1 && b.generation == bg+1 && !peer128_equal(&old, &a.wire.negotiated.session));
    CHECK(peer_lease_fence(&p.la, ag, &old) == PEER_STALE);
    CHECK(peer_lease_cleaned(&p.la, ag, &old) == PEER_STALE);
    peer_session_fail(&p.a, PEER_AUTH); CHECK(peer_session_active(&a)); // late callback
    CHECK(peer_lease_fence(&p.la, a.generation, &a.wire.negotiated.session) == PEER_OK);
    CHECK(!peer_session_active(&a) && peer_session_tick(&a, 101) == PEER_STALE);
}
static void limits_and_timeout(void) {
    SessionPair p; session_pair(&p); uint8_t out[4096], key[32]; memset(key, 1, sizeof key); size_t n;
    PeerSession untouched; memset(&untouched, 0x88, sizeof untouched); PeerSession copy = untouched;
    PeerHello h = session_hello(1, 2, 0); h.role = PEER_ACCEPTOR;
    CHECK(peer_session_init(&untouched, &p.la, &h, key, 0, 1) == PEER_CONFLICT);
    CHECK(!memcmp(&untouched, &copy, sizeof copy)); h.role = PEER_DIALER; h.auth = PEER_TLS;
    CHECK(peer_session_init(&untouched, &p.la, &h, key, 0, 1) == PEER_AUTH); h.auth = PEER_HMAC;
    CHECK(peer_session_init(&untouched, &p.la, &h, key, UINT64_MAX, 1) == PEER_INVALID);
    CHECK(peer_session_init(&untouched, &p.la, &h, key, 0, 1000) == PEER_BUSY);
    peer_session_fail(&p.a, PEER_CLOSED); CHECK(!p.la.dial);
    CHECK(peer_session_init(&untouched, &p.la, &h, key, 0, 1000) == PEER_OK);
    uint64_t dial = p.la.dial;
    peer_session_fail(&p.a, PEER_AUTH); CHECK(p.la.dial == dial); // old close cannot release a new attempt
    peer_session_fail(&untouched, PEER_CLOSED); p.la.next_dial = UINT64_MAX;
    CHECK(peer_session_init(&untouched, &p.la, &h, key, 0, 1000) == PEER_EXHAUSTED);
    for (unsigned stage = 0; stage < 3; stage++) {
        session_pair(&p);
        if (stage) session_authenticated(&p.a, &p.b);
        if (stage == 2) session_transfer(&p.a, &p.b, out);
        CHECK(peer_session_tick(&p.a, 1099) == PEER_OK);
        CHECK(peer_session_tick(&p.a, 1100) == PEER_TIMEOUT && p.a.phase == PEER_SESSION_FAILED);
        CHECK(p.la.state == (stage == 2 ? PEER_LEASE_FENCED : PEER_LEASE_FREE));
    }
    session_pair(&p); p.la.generation = UINT64_MAX-1; session_ready(&p.a, &p.b);
    CHECK(p.a.generation == UINT64_MAX);
    peer_session_fail(&p.a, PEER_CLOSED); peer_session_fail(&p.b, PEER_CLOSED);
    CHECK(peer_lease_cleaned(&p.la, p.a.generation, &p.a.wire.negotiated.session) == PEER_OK);
    CHECK(peer_lease_cleaned(&p.lb, p.b.generation, &p.b.wire.negotiated.session) == PEER_OK);
    session_init(&p.a, &p.la, 1, 2, 1); session_init(&p.b, &p.lb, 2, 1, 1);
    session_authenticated(&p.a, &p.b);
    CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_EXHAUSTED && !p.a.generation);
}
static void frames_and_capabilities(void) {
    SessionPair p; session_pair(&p); p.b.local.capabilities = 3; p.b.local.max_frame = 256;
    session_ready(&p.a, &p.b);
    CHECK(p.a.wire.negotiated.ref_bits == 48 && p.a.wire.negotiated.max_frame == 256);
    uint8_t out[4096]; size_t n; PeerFrame got; bool has;
    for (unsigned i = 1; i <= 22; i++) {
        if (i > 10 && i <= 16) continue;
        PeerFrame f = {.type = (uint8_t)i, .source = i <= 10 ? 3 : 0, .target = i <= 10 ? 4 : 0,
            .source_boot = i <= 10 ? UINT64_MAX : 0, .target_boot = i <= 10 ? 2 : 0,
            .payload = (const uint8_t *)"value", .payload_bytes = 5};
        CHECK(peer_session_write(&p.a, &f, out, sizeof out, &n) == PEER_OK);
        CHECK(peer_session_sent(&p.a) == PEER_OK);
        CHECK(peer_session_receive(&p.b, out, n, &got, &has) == PEER_OK && has);
        CHECK(got.type == i && got.payload_bytes == 5 && !memcmp(got.payload, "value", 5));
    }
    CHECK(peer_session_receive(&p.b, out, n, &got, &has) == PEER_SEQUENCE && p.lb.state == PEER_LEASE_FENCED);
    p.a.wire.tx_next = UINT64_MAX; PeerFrame f = {.type = PEER_PING};
    CHECK(peer_session_write(&p.a, &f, out, sizeof out, &n) == PEER_EXHAUSTED && p.la.state == PEER_LEASE_FENCED);
    session_pair(&p); p.b.local.capabilities = 3; p.a.local.required = 5;
    CHECK(peer_session_output(&p.b, out, sizeof out, &n) == PEER_OK);
    CHECK(peer_session_receive(&p.a, out, n, &got, &has) == PEER_CAPABILITY);
}
static void tls_pair(SessionPair *p, unsigned attempt) {
    PeerHello a = session_hello(1, 2, attempt), b = session_hello(2, 1, attempt);
    a.auth = b.auth = PEER_TLS;
    if (!attempt) {
        CHECK(peer_lease_init(&p->la, &b.peer) == PEER_OK && peer_lease_init(&p->lb, &a.peer) == PEER_OK);
    }
    CHECK(peer_session_init_tls(&p->a, &p->la, &a, &b.peer, 100, 1000) == PEER_OK);
    CHECK(peer_session_init_tls(&p->b, &p->lb, &b, &a.peer, 100, 1000) == PEER_OK);
}
static void tls_authenticated_channel(void) {
    SessionPair p; tls_pair(&p, 0); uint8_t out[4096]; size_t n; PeerFrame frame; bool has;
    CHECK(session_transfer(&p.a, &p.b, out) == PEER_HELLO_BYTES);
    CHECK(session_transfer(&p.b, &p.a, out) == PEER_HELLO_BYTES);
    CHECK(!peer_session_active(&p.a) && !peer_session_active(&p.b));
    CHECK(peer_session_output(&p.a, out, 55, &n) == PEER_SIZE && !p.a.generation);
    CHECK(session_transfer(&p.a, &p.b, out) == 56 && !peer_session_active(&p.b));
    CHECK(session_transfer(&p.b, &p.a, out) == 56);
    CHECK(peer_session_active(&p.a) && peer_session_active(&p.b));
    PeerFrame ping = {.type=PEER_PING, .payload=(const uint8_t *)"test", .payload_bytes=4};
    CHECK(peer_session_write(&p.a, &ping, out, sizeof out, &n) == PEER_OK && n == 44);
    CHECK(peer_session_sent(&p.a) == PEER_OK);
    CHECK(peer_session_receive(&p.b, out, n, &frame, &has) == PEER_OK && has);
    PeerSession old = p.a;
    peer_session_fail(&p.a, PEER_CLOSED); peer_session_fail(&p.b, PEER_CLOSED);
    tls_pair(&p, 1); session_transfer(&p.a, &p.b, out); session_transfer(&p.b, &p.a, out);
    CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_BUSY);
    CHECK(peer_lease_cleaned(&p.la, old.generation, &old.wire.negotiated.session) == PEER_OK);
    CHECK(session_transfer(&p.a, &p.b, out) == 56);
    CHECK(peer_session_output(&p.b, out, sizeof out, &n) == PEER_BUSY && !peer_session_active(&p.a));
    peer_session_fail(&p.a, PEER_CLOSED); peer_session_fail(&p.b, PEER_CLOSED);
}
static void tls_identity_binding(void) {
    for (unsigned which = 0; which < 4; which++) {
        SessionPair p; tls_pair(&p, 0);
        if (!which) p.b.local.peer = sid(3);
        if (which == 1) p.b.local.cluster = sid(3);
        if (which == 2) p.b.local.auth = PEER_HMAC;
        if (which == 3) p.b.local.required = PEER_CAP_DOMAIN_MUX, p.b.local.capabilities |= PEER_CAP_DOMAIN_MUX;
        uint8_t out[4096]; size_t n; PeerFrame f; bool has;
        CHECK(peer_session_output(&p.b, out, sizeof out, &n) == PEER_OK);
        CHECK(peer_session_receive(&p.a, out, n, &f, &has) != PEER_OK && p.la.state == PEER_LEASE_FREE);
        peer_session_fail(&p.b, PEER_CLOSED);
    }
    PeerHello h = session_hello(1, 2, 0); h.auth = PEER_TLS;
    PeerSession s, before; memset(&s, 0xa5, sizeof s); before = s;
    PeerSessionLease lease; Peer128 remote = sid(2), other = sid(3);
    CHECK(peer_lease_init(&lease, &remote) == PEER_OK);
    CHECK(peer_session_init_tls(&s, &lease, &h, &other, 1, 100) == PEER_AUTH && !memcmp(&s, &before, sizeof s) && !lease.dial);
    uint8_t key[32] = {1};
    CHECK(peer_session_init(&s, &lease, &h, key, 1, 100) == PEER_AUTH && !lease.dial);
}
/* Compact/wide identity profiles over both authentication backends. A
 * mismatch fails BOTH ends with PEER_PROFILE before any AUTH/READY record and
 * without claiming a lease; matching wide peers activate with Ref64. */
static void profile_pair(SessionPair *p, bool tls, uint64_t a_caps, uint64_t a_req, uint64_t b_caps, uint64_t b_req) {
    PeerHello a = session_hello(1, 2, 0), b = session_hello(2, 1, 0);
    a.capabilities = a_caps; a.required = a_req; b.capabilities = b_caps; b.required = b_req;
    CHECK(peer_lease_init(&p->la, &b.peer) == PEER_OK && peer_lease_init(&p->lb, &a.peer) == PEER_OK);
    uint8_t key[32]; memset(key, 0x42, sizeof key);
    if (tls) {
        a.auth = b.auth = PEER_TLS;
        CHECK(peer_session_init_tls(&p->a, &p->la, &a, &b.peer, 100, 1000) == PEER_OK);
        CHECK(peer_session_init_tls(&p->b, &p->lb, &b, &a.peer, 100, 1000) == PEER_OK);
    } else {
        CHECK(peer_session_init(&p->a, &p->la, &a, key, 100, 1000) == PEER_OK);
        CHECK(peer_session_init(&p->b, &p->lb, &b, key, 100, 1000) == PEER_OK);
    }
}
static void profiles(void) {
    const uint64_t wide = PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE;
    const uint64_t compact[3][2] = {{3, 1}, {7, 1}, {7, 5}}; /* Ref48; Ref48+64; Ref64 required */
    for (unsigned tls = 0; tls < 2; tls++) {
        SessionPair p; uint8_t out[4096]; size_t n; PeerFrame f; bool has;
        profile_pair(&p, tls, wide | PEER_CAP_REF48, wide, wide, wide);
        if (tls) {
            CHECK(session_transfer(&p.a, &p.b, out) == PEER_HELLO_BYTES);
            CHECK(session_transfer(&p.b, &p.a, out) == PEER_HELLO_BYTES);
            CHECK(session_transfer(&p.a, &p.b, out) == 56 && session_transfer(&p.b, &p.a, out) == 56);
        } else session_ready(&p.a, &p.b);
        CHECK(peer_session_active(&p.a) && peer_session_active(&p.b));
        CHECK(p.a.wire.negotiated.ref_bits == 64 && p.b.wire.negotiated.capabilities == wide);
        peer_session_fail(&p.a, PEER_CLOSED); peer_session_fail(&p.b, PEER_CLOSED);
        for (unsigned c = 0; c < 3; c++) for (unsigned wide_dialer = 0; wide_dialer < 2; wide_dialer++) {
            if (wide_dialer) profile_pair(&p, tls, wide, wide, compact[c][0], compact[c][1]);
            else profile_pair(&p, tls, compact[c][0], compact[c][1], wide, wide);
            uint8_t ha[PEER_HELLO_BYTES], hb[PEER_HELLO_BYTES];
            CHECK(peer_session_output(&p.a, ha, sizeof ha, &n) == PEER_OK && peer_session_sent(&p.a) == PEER_OK);
            CHECK(peer_session_output(&p.b, hb, sizeof hb, &n) == PEER_OK && peer_session_sent(&p.b) == PEER_OK);
            CHECK(peer_session_receive(&p.b, ha, sizeof ha, &f, &has) == PEER_PROFILE);
            CHECK(peer_session_receive(&p.a, hb, sizeof hb, &f, &has) == PEER_PROFILE);
            CHECK(p.a.error == PEER_PROFILE && p.b.error == PEER_PROFILE);
            CHECK(p.a.phase == PEER_SESSION_FAILED && p.b.phase == PEER_SESSION_FAILED);
            CHECK(p.la.state == PEER_LEASE_FREE && !p.la.generation && p.lb.state == PEER_LEASE_FREE && !p.lb.generation);
            CHECK(peer_session_output(&p.a, out, sizeof out, &n) == PEER_CLOSED); /* no AUTH/READY */
            CHECK(!p.la.dial); /* the dialer's attempt reservation is released */
        }
    }
    /* A received inconsistent wide claim (bit 11 offered, not required): the
     * PeerID check wins; from the expected peer it is PEER_PROFILE. */
    for (unsigned wrong = 0; wrong < 2; wrong++) {
        SessionPair p; session_pair(&p); PeerFrame f; bool has;
        PeerHello h = session_hello(2, 1, 0); if (wrong) h.peer = sid(3);
        uint8_t data[PEER_HELLO_BYTES]; CHECK(peer_hello_write(&h, data, sizeof data) == PEER_OK);
        data[13] |= (uint8_t)(PEER_CAP_WIDE >> 8);
        CHECK(peer_session_receive(&p.a, data, sizeof data, &f, &has) == (wrong ? PEER_AUTH : PEER_PROFILE));
        CHECK(p.a.error == (wrong ? PEER_AUTH : PEER_PROFILE) && p.la.state == PEER_LEASE_FREE);
        peer_session_fail(&p.b, PEER_CLOSED);
    }
    /* An inconsistent local wide claim is refused before any connection state. */
    PeerHello h = session_hello(1, 2, 0); PeerSession s; PeerSessionLease lease; Peer128 remote = sid(2);
    uint8_t key[32]; memset(key, 0x42, sizeof key); CHECK(peer_lease_init(&lease, &remote) == PEER_OK);
    h.capabilities = wide; h.required = PEER_CAP_IDENTITY | PEER_CAP_WIDE;
    CHECK(peer_session_init(&s, &lease, &h, key, 100, 1000) == PEER_PROFILE && !lease.dial && !lease.next_dial);
    h.required = PEER_CAP_IDENTITY | PEER_CAP_REF64;
    CHECK(peer_session_init(&s, &lease, &h, key, 100, 1000) == PEER_PROFILE && !lease.dial);
}
/* A guarded lease (design docs/plans/2026-12-02-server-scaling-design.md
 * §7.2: one lease, several I/O shards): every change a call makes to the
 * lease happens inside a guarded section, the guard is never nested, and a
 * call that leaves the lease unchanged may still enter it. Each call below
 * is wrapped: the lease before the call must equal the snapshot at the first
 * enter, each leave must equal the next enter, and the last leave the lease
 * after the call. */
enum { GUARD_MAX = 8 };
typedef struct GuardLog { PeerSessionLease at[2*GUARD_MAX]; unsigned marks, depth, entered; } GuardLog;
static GuardLog guard_log; static PeerSessionLease *guarded;
static void guard_enter(void *ctx) {
    CHECK(ctx == &guard_log && !guard_log.depth && guard_log.marks < 2*GUARD_MAX);
    guard_log.depth = 1; guard_log.entered++; guard_log.at[guard_log.marks++] = *guarded;
}
static void guard_leave(void *ctx) {
    CHECK(ctx == &guard_log && guard_log.depth == 1);
    guard_log.depth = 0; guard_log.at[guard_log.marks++] = *guarded;
}
static const PeerLeaseGuard lease_guard = {guard_enter, guard_leave, &guard_log};
static void guard_begin(PeerSessionLease *l) { guarded = l; guard_log.marks = guard_log.depth = 0; guard_log.at[0] = *l; }
static void guard_end(const PeerSessionLease *before) {
    CHECK(!guard_log.depth);
    PeerSessionLease now = *guarded;
    if (!guard_log.marks) { CHECK(!memcmp(before, &now, sizeof now)); return; }
    CHECK(!memcmp(before, &guard_log.at[0], sizeof now));
    for (unsigned i = 1; i+1 < guard_log.marks; i += 2) CHECK(!memcmp(&guard_log.at[i], &guard_log.at[i+1], sizeof now));
    CHECK(!memcmp(&guard_log.at[guard_log.marks-1], &now, sizeof now));
}
#define GUARDED(lease, call) do { PeerSessionLease before_ = *(lease); guard_begin(lease); call; guard_end(&before_); } while (0)
static void guarded_lease(void) {
    SessionPair p; Peer128 a = sid(1), b = sid(2); uint8_t out[4096], key[32]; size_t n; PeerFrame f; bool has;
    memset(key, 0x42, sizeof key);
    CHECK(peer_lease_init(&p.la, &b) == PEER_OK && peer_lease_init(&p.lb, &a) == PEER_OK);
    p.la.guard = p.lb.guard = &lease_guard; guard_log.entered = 0;
    PeerHello ha = session_hello(1, 2, 0), hb = session_hello(2, 1, 0); PeerResult r;
    GUARDED(&p.la, CHECK(peer_session_init(&p.a, &p.la, &ha, key, 100, 1000) == PEER_OK));
    CHECK(guard_log.entered == 1 && p.la.dial); /* the dialer's reservation is a lease write */
    GUARDED(&p.lb, CHECK(peer_session_init(&p.b, &p.lb, &hb, key, 100, 1000) == PEER_OK));
    PeerSession *from[] = {&p.a, &p.b, &p.a, &p.b, &p.a, &p.b}, *to[] = {&p.b, &p.a, &p.b, &p.a, &p.b, &p.a};
    PeerSessionLease *lf[] = {&p.la, &p.lb, &p.la, &p.lb, &p.la, &p.lb}, *lt[] = {&p.lb, &p.la, &p.lb, &p.la, &p.lb, &p.la};
    for (unsigned i = 0; i < 6; ++i) { /* HELLO, AUTH, READY: claim and ACTIVE are lease writes */
        GUARDED(lf[i], CHECK(peer_session_output(from[i], out, sizeof out, &n) == PEER_OK && n));
        GUARDED(lf[i], CHECK(peer_session_sent(from[i]) == PEER_OK));
        GUARDED(lt[i], CHECK(peer_session_receive(to[i], out, n, &f, &has) == PEER_OK && !has));
    }
    CHECK(peer_session_active(&p.a) && peer_session_active(&p.b) && p.la.state == PEER_LEASE_ACTIVE);
    unsigned entered = guard_log.entered; /* the holder's frames take no guard */
    PeerFrame data = {.type = PEER_SEND, .source = 1, .target = 2, .source_boot = 3, .target_boot = 4};
    GUARDED(&p.la, CHECK(peer_session_write(&p.a, &data, out, sizeof out, &n) == PEER_OK));
    GUARDED(&p.la, CHECK(peer_session_sent(&p.a) == PEER_OK));
    GUARDED(&p.lb, CHECK(peer_session_receive(&p.b, out, n, &f, &has) == PEER_OK && has));
    GUARDED(&p.la, CHECK(peer_session_tick(&p.a, 500) == PEER_OK));
    CHECK(guard_log.entered == entered);
    /* A rival for the held lease is refused at its claim, reading the lease
     * inside the guard and writing nothing. */
    PeerSession rival, dialer; PeerSessionLease extra; CHECK(peer_lease_init(&extra, &b) == PEER_OK);
    hb = session_hello(2, 1, 1); ha = session_hello(1, 2, 1);
    GUARDED(&p.lb, CHECK(peer_session_init(&rival, &p.lb, &hb, key, 100, 1000) == PEER_OK));
    CHECK(peer_session_init(&dialer, &extra, &ha, key, 100, 1000) == PEER_OK);
    for (unsigned i = 0; i < 4; ++i) {
        PeerSession *x = i % 2 ? &rival : &dialer, *y = i % 2 ? &dialer : &rival;
        CHECK(peer_session_output(x, out, sizeof out, &n) == PEER_OK && n); CHECK(peer_session_sent(x) == PEER_OK);
        CHECK(peer_session_receive(y, out, n, &f, &has) == PEER_OK);
    }
    entered = guard_log.entered;
    GUARDED(&p.lb, CHECK(peer_session_output(&rival, out, sizeof out, &n) == PEER_CONFLICT));
    CHECK(guard_log.entered == entered+1 && peer_session_active(&p.b));
    /* Failing a held session fences inside the guard; cleaned frees it;
     * a failed dial releases its reservation inside the guard. */
    uint64_t generation = p.a.generation; Peer128 session = p.a.wire.negotiated.session;
    GUARDED(&p.la, peer_session_fail(&p.a, PEER_CLOSED));
    CHECK(p.la.state == PEER_LEASE_FENCED && !p.la.dial);
    GUARDED(&p.la, r = peer_lease_cleaned(&p.la, generation, &session)); CHECK(r == PEER_OK && p.la.state == PEER_LEASE_FREE);
    ha = session_hello(1, 2, 2);
    GUARDED(&p.la, CHECK(peer_session_init(&p.a, &p.la, &ha, key, 100, 1000) == PEER_OK)); CHECK(p.la.dial);
    GUARDED(&p.la, peer_session_fail(&p.a, PEER_TIMEOUT)); CHECK(!p.la.dial);
    GUARDED(&p.lb, peer_session_fail(&p.b, PEER_CLOSED));
    GUARDED(&p.lb, r = peer_lease_fence(&p.lb, p.b.generation, &p.b.wire.negotiated.session)); CHECK(r == PEER_OK);
    CHECK(p.lb.state == PEER_LEASE_FENCED);
}
int main(void) {
    handshake(); auth_failures(); readiness(); duplicate_and_cleanup(); limits_and_timeout(); frames_and_capabilities();
    tls_authenticated_channel(); tls_identity_binding(); profiles(); guarded_lease();
    puts("peer sessions: 10 groups passed"); return 0;
}
