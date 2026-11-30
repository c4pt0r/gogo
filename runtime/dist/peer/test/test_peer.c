#include "protocol.h"
#include "registry.h"
#include "../../../vm/term.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
static Peer128 id(unsigned n) { Peer128 value; memset(value.bytes, (int)n, sizeof value.bytes); return value; }
static PeerDomain domain(unsigned n) { return (PeerDomain){ id(n), id(n+32), n, n+1 }; }
static PeerHello hello(bool dialer) {
    PeerHello h = { .role = dialer ? PEER_DIALER : PEER_ACCEPTOR, .auth = PEER_HMAC,
        .capabilities = 3, .required = 1, .max_frame = dialer ? 4096 : 2048,
        .cluster = id(0x77), .peer = id(dialer ? 0x11 : 0x22), .boot = id(dialer ? 0x33 : 0x44) };
    memset(h.nonce, dialer ? 0x55 : 0x66, sizeof h.nonce); return h;
}
static void expect_hex(const uint8_t *bytes, size_t n, const char *hex) {
    static const char digits[] = "0123456789abcdef";
    CHECK(strlen(hex) == n*2);
    for (size_t i = 0; i < n; i++) { CHECK(hex[i*2] == digits[bytes[i] >> 4]); CHECK(hex[i*2+1] == digits[bytes[i] & 15]); }
}
static void identities(void) {
    PeerActor a = { domain(1), UINT64_MAX }, b;
    a.domain.domain = 0x01020304; a.domain.generation = UINT64_C(0x1122334455667788);
    uint8_t data[PEER_IDENTITY_BYTES+1]; memset(data, 0x99, sizeof data);
    CHECK(peer_actor_write(&a, data, sizeof data) == PEER_OK);
    CHECK(data[PEER_IDENTITY_BYTES] == 0x99);
    expect_hex(data, PEER_IDENTITY_BYTES,
        "0101010101010101010101010101010121212121212121212121212121212121"
        "040302018877665544332211ffffffffffffffff");
    CHECK(peer_actor_read(data, PEER_IDENTITY_BYTES, &b) == PEER_OK && peer_actor_equal(&a, &b));
    for (size_t i = 0; i < sizeof data; i++) {
        if (i != PEER_IDENTITY_BYTES) CHECK(peer_actor_read(data, i, &b) == PEER_SIZE);
    }
    CHECK(peer_actor_read(data, sizeof data, &b) == PEER_SIZE);
    a.actor = 0; CHECK(peer_actor_write(&a, data, sizeof data) == PEER_OK);
    CHECK(peer_actor_read(data, PEER_IDENTITY_BYTES, &b) == PEER_OK && b.actor == 0);
    PeerRef ref;
    CHECK(peer_ref_read(data, PEER_IDENTITY_BYTES, &ref) == PEER_INVALID);
    ref = (PeerRef){ a.domain, UINT64_MAX };
    CHECK(peer_ref_write(&ref, data, sizeof data) == PEER_OK);
    CHECK(peer_ref_read(data, PEER_IDENTITY_BYTES, &ref) == PEER_OK && ref.serial == UINT64_MAX);
    memset(data, 0, 16); CHECK(peer_actor_read(data, PEER_IDENTITY_BYTES, &b) == PEER_INVALID);
    a.domain.generation = 0; CHECK(peer_actor_write(&a, data, sizeof data) == PEER_INVALID);
}
static void negotiation(void) {
    PeerHello a = hello(true), b = hello(false), read;
    uint8_t data[PEER_HELLO_BYTES+1];
    CHECK(peer_hello_write(&a, data, sizeof data) == PEER_OK);
    expect_hex(data, PEER_HELLO_BYTES,
        "6c00000047475032020001020300000000000000010000000000000000100000"
        "7777777777777777777777777777777711111111111111111111111111111111"
        "3333333333333333333333333333333355555555555555555555555555555555"
        "55555555555555555555555555555555");
    CHECK(peer_hello_read(data, PEER_HELLO_BYTES, &read) == PEER_OK);
    CHECK(peer128_equal(&read.peer, &a.peer) && read.capabilities == 3);
    for (size_t i = 0; i < PEER_HELLO_BYTES; i++) CHECK(peer_hello_read(data, i, &read) == PEER_SIZE);
    CHECK(peer_hello_read(data, sizeof data, &read) == PEER_SIZE);
    data[4] ^= 1; CHECK(peer_hello_read(data, PEER_HELLO_BYTES, &read) == PEER_VERSION); data[4] ^= 1;
    data[8] = 1; CHECK(peer_hello_read(data, PEER_HELLO_BYTES, &read) == PEER_VERSION); data[8] = 2;
    memset(data+80, 0, 32); CHECK(peer_hello_read(data, PEER_HELLO_BYTES, &read) == PEER_INVALID);
    PeerNegotiated n, reverse;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && n.max_frame == 2048 && n.ref_bits == 48);
    CHECK(peer_negotiate(&b, &a, &reverse) == PEER_OK && peer128_equal(&n.session, &reverse.session));
    expect_hex(n.session.bytes, 16, "0c10ce971505cea62d6396c833dc4105");
    b.peer = a.peer; CHECK(peer_negotiate(&a, &b, &n) == PEER_CONFLICT); b = hello(false);
    b.cluster = id(99); CHECK(peer_negotiate(&a, &b, &n) == PEER_CLUSTER); b = hello(false);
    b.auth = PEER_TLS; CHECK(peer_negotiate(&a, &b, &n) == PEER_AUTH); b = hello(false);
    b.role = PEER_DIALER; CHECK(peer_negotiate(&a, &b, &n) == PEER_INVALID); b = hello(false);
    b.max_frame = PEER_FRAME_MAX+1; CHECK(peer_negotiate(&a, &b, &n) == PEER_INVALID); b = hello(false);
    b.max_frame = PEER_FRAME_MIN-1; CHECK(peer_negotiate(&a, &b, &n) == PEER_INVALID); b = hello(false);
    b.capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF64;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_CAPABILITY);
    a.capabilities |= PEER_CAP_REF64;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && n.ref_bits == 64);
    a = hello(true); b = hello(false);
    a.capabilities |= UINT64_C(1) << 63;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && n.capabilities == 3);
    CHECK(!peer128_equal(&n.session, &reverse.session)); /* ignored bit still transcript-bound */
    a.required |= UINT64_C(1) << 63; b.capabilities |= UINT64_C(1) << 63;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_CAPABILITY);
    a = hello(true); a.required |= PEER_CAP_FLOAT;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_INVALID); /* requiring unadvertised capability */
    a = hello(true); b = hello(false); a.capabilities |= PEER_CAP_CREDIT; a.required |= PEER_CAP_CREDIT;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_CAPABILITY);
    b.capabilities |= PEER_CAP_CREDIT;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && (n.capabilities & PEER_CAP_CREDIT));
}
#define WIDE_REQUIRED (PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE)
static PeerHello wide_hello(bool dialer) {
    PeerHello h = hello(dialer); h.capabilities = WIDE_REQUIRED | (dialer ? 0 : PEER_CAP_REF48);
    h.required = WIDE_REQUIRED; return h;
}
/* Compact (no bit 11) and wide profiles: wire vectors, every mismatch. */
static void profiles(void) {
    PeerHello a = wide_hello(true), b = wide_hello(false), c = hello(true), d = hello(false), read;
    uint8_t data[PEER_HELLO_BYTES]; PeerNegotiated n, reverse;
    CHECK(peer_hello_write(&a, data, sizeof data) == PEER_OK);
    expect_hex(data, PEER_HELLO_BYTES,
        "6c00000047475032020001020508000000000000050800000000000000100000"
        "7777777777777777777777777777777711111111111111111111111111111111"
        "3333333333333333333333333333333355555555555555555555555555555555"
        "55555555555555555555555555555555");
    CHECK(peer_hello_read(data, sizeof data, &read) == PEER_OK && read.required == WIDE_REQUIRED);
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && n.ref_bits == 64 && n.capabilities == WIDE_REQUIRED);
    CHECK(peer_negotiate(&b, &a, &reverse) == PEER_OK && peer128_equal(&n.session, &reverse.session));
    expect_hex(n.session.bytes, 16, "3073838f27aaf429ca1e5c099a14d115");
    PeerWire w; CHECK(peer_wire_init(&w, &n, true, NULL) == PEER_INVALID); /* HMAC needs a key */
    n.auth = PEER_TLS; CHECK(peer_wire_init(&w, &n, true, NULL) == PEER_OK);
    n.ref_bits = 48; n.capabilities |= PEER_CAP_REF48;
    CHECK(peer_wire_init(&w, &n, true, NULL) == PEER_INVALID); /* wide never runs Ref48 */
    /* compact <-> wide in both roles and both argument orders: explicit, no downgrade */
    CHECK(peer_negotiate(&a, &d, &n) == PEER_PROFILE && peer_negotiate(&d, &a, &n) == PEER_PROFILE);
    CHECK(peer_negotiate(&c, &b, &n) == PEER_PROFILE && peer_negotiate(&b, &c, &n) == PEER_PROFILE);
    /* A compact peer that offers Ref64 is still compact. */
    d.capabilities |= PEER_CAP_REF64; d.required |= PEER_CAP_REF64;
    CHECK(peer_negotiate(&a, &d, &n) == PEER_PROFILE);
    c.capabilities |= PEER_CAP_REF64;
    CHECK(peer_negotiate(&c, &d, &n) == PEER_OK && n.ref_bits == 64 && !(n.capabilities & PEER_CAP_WIDE));
    c = hello(true); d = hello(false);
    /* Inconsistent wide claims: optional profile, missing/optional Ref64. */
    PeerHello bad[3] = {a, a, a};
    bad[0].required &= ~PEER_CAP_WIDE;
    bad[1].required &= ~PEER_CAP_REF64;
    bad[2].capabilities &= ~PEER_CAP_REF64; bad[2].required &= ~PEER_CAP_REF64; bad[2].capabilities |= PEER_CAP_REF48;
    for (unsigned i = 0; i < 3; i++) {
        CHECK(peer_hello_write(&bad[i], data, sizeof data) == PEER_PROFILE);
        CHECK(peer_negotiate(&bad[i], &b, &n) == PEER_PROFILE && peer_negotiate(&b, &bad[i], &n) == PEER_PROFILE);
        CHECK(peer_negotiate(&bad[i], &d, &n) == PEER_PROFILE);
    }
    CHECK(peer_hello_write(&a, data, sizeof data) == PEER_OK);
    /* An inconsistent wide claim on the wire parses (read reports structure
     * only); negotiation refuses it, after cluster/PeerID/auth mismatches. */
    data[20] &= (uint8_t)~PEER_CAP_REF64; /* required Ref64 bit cleared on the wire */
    CHECK(peer_hello_read(data, sizeof data, &read) == PEER_OK);
    CHECK(peer_negotiate(&read, &b, &n) == PEER_PROFILE && peer_negotiate(&b, &read, &n) == PEER_PROFILE);
    PeerHello other = b; other.cluster = id(98);
    CHECK(peer_negotiate(&read, &other, &n) == PEER_CLUSTER);
    other = b; other.peer = read.peer; CHECK(peer_negotiate(&read, &other, &n) == PEER_CONFLICT);
    other = b; other.auth = PEER_TLS; CHECK(peer_negotiate(&read, &other, &n) == PEER_AUTH);
    data[20] |= PEER_CAP_REF64; data[21] &= (uint8_t)~(PEER_CAP_WIDE >> 8);
    CHECK(peer_hello_read(data, sizeof data, &read) == PEER_OK);
    CHECK(peer_negotiate(&b, &read, &n) == PEER_PROFILE);
    other = b; other.cluster = id(98); CHECK(peer_negotiate(&other, &read, &n) == PEER_CLUSTER);
    data[13] &= (uint8_t)~(PEER_CAP_WIDE >> 8); /* now an ordinary compact HELLO */
    CHECK(peer_hello_read(data, sizeof data, &read) == PEER_OK && !(read.capabilities & PEER_CAP_WIDE));
    /* Wrong version/magic is checked before any profile rule. */
    CHECK(peer_hello_write(&a, data, sizeof data) == PEER_OK);
    data[8] = 3; CHECK(peer_hello_read(data, sizeof data, &read) == PEER_VERSION); data[8] = 2;
    data[9] = 1; CHECK(peer_hello_read(data, sizeof data, &read) == PEER_VERSION); data[9] = 0;
    memcpy(data+4, "GGP1", 4); CHECK(peer_hello_read(data, sizeof data, &read) == PEER_VERSION);
    /* Missing required and unknown capabilities between two wide peers. */
    a.capabilities |= PEER_CAP_CREDIT; a.required |= PEER_CAP_CREDIT;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_CAPABILITY);
    b.capabilities |= PEER_CAP_CREDIT;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && (n.capabilities & PEER_CAP_CREDIT));
    a = wide_hello(true); b = wide_hello(false);
    a.capabilities |= UINT64_C(1) << 12; /* unknown optional: ignored, still transcript-bound */
    CHECK(peer_negotiate(&a, &b, &n) == PEER_OK && n.capabilities == WIDE_REQUIRED);
    a.required |= UINT64_C(1) << 12; b.capabilities |= UINT64_C(1) << 12;
    CHECK(peer_negotiate(&a, &b, &n) == PEER_CAPABILITY); /* unknown required */
    /* Other mismatches keep their earlier, more specific diagnosis. */
    a = wide_hello(true); d = hello(false);
    d.cluster = id(99); CHECK(peer_negotiate(&a, &d, &n) == PEER_CLUSTER); d = hello(false);
    d.auth = PEER_TLS; CHECK(peer_negotiate(&a, &d, &n) == PEER_AUTH); d = hello(false);
    d.peer = a.peer; CHECK(peer_negotiate(&a, &d, &n) == PEER_CONFLICT);
}
static void wires(bool tls, PeerWire *a, PeerWire *b) {
    PeerHello x = hello(true), y = hello(false); PeerNegotiated n;
    if (tls) x.auth = y.auth = PEER_TLS;
    CHECK(peer_negotiate(&x, &y, &n) == PEER_OK);
    HmacKey key; hmac_key(&key, (const uint8_t *)"peer-test-key", 13);
    CHECK(peer_wire_init(a, &n, true, tls ? NULL : &key) == PEER_OK);
    CHECK(peer_wire_init(b, &n, false, tls ? NULL : &key) == PEER_OK);
}
static PeerFrame message(void) {
    static const uint8_t payload[] = {2, 1};
    return (PeerFrame){ .type = PEER_SEND, .source = 0x01020304, .source_boot = UINT64_C(0x1122334455667788),
        .target = 0x05060708, .target_boot = UINT64_C(0x0102030405060708), .payload = payload, .payload_bytes = 2 };
}
static void frames(void) {
    PeerWire a, b; wires(false, &a, &b); PeerFrame f = message(), got;
    uint8_t data[PEER_FRAME_MAX]; size_t n = 0;
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK && n == 58);
    expect_hex(data, n, "3600000001000000040302018877665544332211080706050807060504030201"
        "01000000000000000201fc1df2228cbc883308470bff28d0064b");
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_OK && got.sequence == 1 && got.payload_bytes == 2);
    CHECK(got.source_boot == f.source_boot && got.target_boot == f.target_boot && got.payload == data+40);
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_SEQUENCE && b.failed);
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_CLOSED);
    CHECK(peer_frame_write(&b, &f, data, sizeof data, &n) == PEER_CLOSED);
    wires(false, &a, &b);
    CHECK(peer_frame_write(&a, &f, data, 57, &n) == PEER_SIZE && a.tx_next == 1 && !a.failed);
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK);
    /* Reflection, another session and every one-byte corruption fail closed. */
    PeerWire copy = a; CHECK(peer_frame_read(&copy, data, n, &got) == PEER_AUTH);
    copy = b; copy.negotiated.session.bytes[0] ^= 1;
    CHECK(peer_frame_read(&copy, data, n, &got) == PEER_AUTH);
    for (size_t i = 0; i < n; i++) {
        data[i] ^= 1; copy = b;
        CHECK(peer_frame_read(&copy, data, n, &got) != PEER_OK && copy.failed); data[i] ^= 1;
    }
    for (size_t i = 0; i < n; i++) { copy = b; CHECK(peer_frame_read(&copy, data, i, &got) == PEER_SIZE && copy.failed); }
    copy = b; CHECK(peer_frame_read(&copy, data, n+1, &got) == PEER_SIZE);
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK); /* seq 2 without 1 */
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_SEQUENCE);
    wires(false, &a, &b); a.tx_next = b.rx_next = UINT64_MAX-1;
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK);
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_OK && got.sequence == UINT64_MAX-1);
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_EXHAUSTED && a.failed);
    CHECK(a.tx_next == UINT64_MAX);
    /* Opposite direction has its own sequence and direction MAC. */
    wires(false, &a, &b); CHECK(peer_frame_write(&b, &f, data, sizeof data, &n) == PEER_OK);
    CHECK(peer_frame_read(&a, data, n, &got) == PEER_OK && got.sequence == 1);
}
static void frame_headers(void) {
    uint8_t data[PEER_FRAME_MAX+1], payload[PEER_FRAME_MAX]; memset(payload, 0, sizeof payload);
    PeerWire a, b; PeerFrame got, f = message(); size_t n;
    wires(true, &a, &b); f.payload = payload; f.payload_bytes = 2048 - PEER_FRAME_HEADER;
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK && n == 2048);
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_OK);
    f.payload_bytes++; CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_SIZE && !a.failed);
    for (unsigned type = 1; type <= PEER_CREDIT; type++) {
        wires(true, &a, &b); f = message(); f.type = (uint8_t)type;
        if (type >= PEER_READY && type != PEER_CREDIT) { f.source = f.target = 0; f.source_boot = f.target_boot = 0; }
        PeerResult result = peer_frame_write(&a, &f, data, sizeof data, &n);
        if (type > PEER_KILL && type < PEER_READY) { CHECK(result == PEER_INVALID); continue; }
        CHECK(result == PEER_OK && peer_frame_read(&b, data, n, &got) == PEER_OK && got.type == type);
    }
    for (unsigned which = 0; which < 7; which++) {
        wires(true, &a, &b); f = message();
        CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK);
        switch (which) {
        case 0: data[5] = 1; break;
        case 1: data[6] = 1; break;
        case 2: data[7] = 1; break;
        case 3: data[4] = 255; break;
        case 4: memset(data+12, 0, 8); break;
        case 5: memset(data+24, 0, 8); break;
        case 6: data[4] = PEER_PING; break; /* nonzero domain fields on control */
        }
        CHECK(peer_frame_read(&b, data, n, &got) == PEER_INVALID && b.failed);
    }
    wires(true, &a, &b); f = message();
    CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK);
    memset(data+32, 0xff, 8); b.rx_next = UINT64_MAX;
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_EXHAUSTED && b.failed);
    wires(true, &a, &b); CHECK(peer_frame_write(&a, &f, data, sizeof data, &n) == PEER_OK);
    memset(data, 0xff, 4); CHECK(peer_frame_read(&b, data, n, &got) == PEER_SIZE);
    wires(true, &a, &b); memset(data+32, 0, 8); data[0] = (uint8_t)n-4; data[1] = data[2] = data[3] = 0;
    CHECK(peer_frame_read(&b, data, n, &got) == PEER_SEQUENCE);
}

typedef struct Route { PeerDomain domain; Peer128 session; bool ready; } Route;
typedef struct Fixture {
    PeerRegistry registry;
    PeerProxy proxies[4]; PeerExport exports[4]; PeerDomain origins[4];
    Route routes[4]; uint32_t live[4];
} Fixture;
static bool alive(void *ctx, uint32_t local) {
    Fixture *f = ctx;
    for (unsigned i = 0; i < 4; i++) if (f->live[i] == local) return true;
    return false;
}
static bool route(void *ctx, const PeerDomain *domain, Peer128 *session) {
    Fixture *f = ctx;
    for (unsigned i = 0; i < 4; i++) if (f->routes[i].ready && peer_domain_equal(&f->routes[i].domain, domain)) {
        *session = f->routes[i].session; return true;
    }
    return false;
}
static void fixture(Fixture *f, unsigned n) {
    memset(f, 0, sizeof *f);
    for (unsigned i = 0; i < 4; i++) { f->live[i] = term_make_pid((uint16_t)i, 1); f->routes[i] = (Route){domain(i+1), id(i+101), true}; }
    PeerRegistryConfig c = { .self = domain(n), .door = f->live[0], .local_slots = 8, .port_base = 64512,
        .proxies = f->proxies, .proxy_capacity = 4, .exports = f->exports, .export_capacity = 4,
        .origins = f->origins, .origin_capacity = 4, .ctx = f, .alive = alive, .route = route };
    CHECK(peer_registry_init(&f->registry, &c) == PEER_OK);
}
static void actor_roundtrip(void) {
    Fixture a, b, c; fixture(&a, 1); fixture(&b, 2); fixture(&c, 3);
    PeerActor wire, next; uint32_t bp, cp, original;
    CHECK(peer_actor_export(&a.registry, a.live[1], &wire) == PEER_OK && wire.actor == 1);
    CHECK(peer_actor_import(&b.registry, &wire, &bp) == PEER_OK);
    CHECK(peer_actor_export(&b.registry, bp, &next) == PEER_OK && peer_actor_equal(&wire, &next));
    CHECK(peer_actor_import(&c.registry, &next, &cp) == PEER_OK);
    CHECK(peer_actor_export(&c.registry, cp, &next) == PEER_OK && peer_actor_equal(&wire, &next));
    CHECK(peer_actor_import(&a.registry, &next, &original) == PEER_OK && original == a.live[1]);
    CHECK(peer_actor_export(&a.registry, a.live[0], &wire) == PEER_OK && wire.actor == 0);
    CHECK(peer_actor_import(&a.registry, &wire, &original) == PEER_OK && original == a.live[0]);
    CHECK(peer_actor_import(&b.registry, &wire, &bp) == PEER_OK);
    CHECK(peer_actor_export(&b.registry, bp, &next) == PEER_OK && next.actor == 0);
    CHECK(peer_actor_export(&a.registry, T_ZEROPID, &wire) == PEER_INVALID);
    CHECK(peer_actor_export(&a.registry, term_make_pid(64512, 1), &wire) == PEER_INVALID); /* a port */
    CHECK(peer_actor_export(&a.registry, a.live[1], &wire) == PEER_OK);
    /* Third-party value is not authority to route through its sender. */
    c.routes[0].ready = false;
    CHECK(peer_actor_import(&c.registry, &wire, &cp) == PEER_UNKNOWN_ROUTE);
    c.routes[0].ready = true; wire.domain.boot = id(99);
    CHECK(peer_actor_import(&c.registry, &wire, &cp) == PEER_UNKNOWN_ROUTE);
}
static void exports_and_reconnect(void) {
    Fixture a, b; fixture(&a, 1); fixture(&b, 2);
    PeerActor old, fresh, wire; uint32_t p, again, local;
    CHECK(peer_actor_export(&a.registry, a.live[1], &old) == PEER_OK);
    CHECK(peer_actor_export(&a.registry, a.live[1], &fresh) == PEER_OK && fresh.actor == old.actor);
    peer_export_forget(&a.registry, a.live[1]);
    CHECK(peer_actor_import(&a.registry, &old, &local) == PEER_STALE);
    CHECK(peer_actor_export(&a.registry, a.live[1], &fresh) == PEER_OK && fresh.actor > old.actor);
    CHECK(peer_actor_import(&b.registry, &fresh, &p) == PEER_OK);
    CHECK(peer_actor_import(&b.registry, &fresh, &again) == PEER_OK && again == p);
    Peer128 session = b.routes[0].session; b.routes[0].session = id(111);
    CHECK(peer_actor_import(&b.registry, &fresh, &again) == PEER_STALE); /* worker cleanup not acknowledged */
    CHECK(peer_actor_export(&b.registry, p, &wire) == PEER_STALE);
    CHECK(peer_registry_session_down(&b.registry, &session) == 1);
    CHECK(peer_registry_session_down(&b.registry, &session) == 0);
    CHECK(peer_actor_import(&b.registry, &fresh, &again) == PEER_OK && again != p);
    CHECK(peer_actor_export(&b.registry, p, &wire) == PEER_STALE);
    CHECK(peer_actor_export(&b.registry, again, &wire) == PEER_OK);
    PeerDomain wrong = fresh.domain; wrong.generation++;
    CHECK(peer_registry_domain_down(&b.registry, &wrong) == 0);
    CHECK(peer_registry_domain_down(&b.registry, &fresh.domain) == 1);
    CHECK(peer_actor_export(&b.registry, again, &wire) == PEER_STALE);
    a.registry.next_export = UINT64_MAX-1;
    CHECK(peer_actor_export(&a.registry, a.live[2], &wire) == PEER_OK && wire.actor == UINT64_MAX-1);
    CHECK(peer_actor_export(&a.registry, a.live[3], &wire) == PEER_EXHAUSTED);
    a.live[2] = 0;
    CHECK(peer_actor_import(&a.registry, &wire, &local) == PEER_STALE); /* liveness is checked */
}
static void capacity_and_retirement(void) {
    Fixture f; fixture(&f, 1); f.registry.config.proxy_capacity = 1;
    PeerActor remote = {domain(2), 100}, other = {domain(3), 100}, wire; uint32_t p = 0, old = 0;
    for (unsigned gen = 1; gen <= 4095; gen++) {
        CHECK(peer_actor_import(&f.registry, &remote, &p) == PEER_OK && term_pid_gen(p) == gen);
        if (gen == 1) old = p;
        else CHECK(peer_actor_export(&f.registry, old, &wire) == PEER_STALE);
        CHECK(peer_actor_import(&f.registry, &other, &p) == PEER_FULL); /* no LRU */
        CHECK(peer_actor_export(&f.registry, p, &wire) == PEER_OK && peer_actor_equal(&remote, &wire));
        CHECK(peer_proxy_forget(&f.registry, p) == PEER_OK);
        CHECK(peer_proxy_forget(&f.registry, p) == PEER_STALE);
    }
    CHECK(f.registry.retired_proxies == 1 && f.proxies[0].generation == 4096);
    CHECK(peer_actor_import(&f.registry, &remote, &p) == PEER_FULL);
    CHECK(peer_actor_export(&f.registry, old, &wire) == PEER_STALE);
    f.registry.config.export_capacity = 1;
    CHECK(peer_actor_export(&f.registry, f.live[1], &wire) == PEER_OK);
    CHECK(peer_actor_export(&f.registry, f.live[2], &wire) == PEER_FULL);
    PeerRegistryConfig config = f.registry.config; config.proxy_capacity = 3073;
    CHECK(peer_registry_init(&f.registry, &config) == PEER_INVALID);
    config = f.registry.config; config.origin_capacity = 65536;
    CHECK(peer_registry_init(&f.registry, &config) == PEER_INVALID);
}
static void refs(void) {
    Fixture a, b, c; fixture(&a, 1); fixture(&b, 2); fixture(&c, 3);
    PeerRef r, wire; uint64_t br, cr, extra;
    CHECK(peer_ref_export(&a.registry, 42, &r) == PEER_OK);
    CHECK(peer_ref_import(&b.registry, &r, &br) == PEER_OK && br == (UINT64_C(1) << 48 | 42));
    wire = (PeerRef){ domain(4), 9 }; CHECK(peer_ref_import(&c.registry, &wire, &extra) == PEER_OK);
    CHECK(peer_ref_export(&b.registry, br, &wire) == PEER_OK);
    CHECK(peer_ref_import(&c.registry, &wire, &cr) == PEER_OK && cr == (UINT64_C(2) << 48 | 42));
    CHECK(peer_ref_export(&c.registry, cr, &wire) == PEER_OK);
    CHECK(wire.serial == r.serial && peer_domain_equal(&wire.domain, &r.domain));
    CHECK(peer_ref_import(&a.registry, &wire, &extra) == PEER_FORGED);
    CHECK(peer_registry_session_down(&b.registry, &b.routes[0].session) == 0);
    CHECK(peer_ref_export(&b.registry, br, &wire) == PEER_OK); /* origin retained offline */
    CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_OK && extra == br && b.registry.origin_count == 1);
    r.domain.generation++;
    CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_OK && extra != br && b.registry.origin_count == 2);
    r.serial = PEER_REF48_MAX;
    CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_OK && (extra & PEER_REF48_MAX) == r.serial);
    r.serial++; CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_CAPABILITY);
    CHECK(b.registry.origin_count == 2);
    r.serial = 1; b.registry.config.origin_capacity = 2; r.domain = domain(4);
    CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_FULL);
    CHECK(peer_ref_export(&b.registry, br, &wire) == PEER_OK && peer_domain_equal(&wire.domain, &a.registry.config.self));
    CHECK(peer_ref_export(&b.registry, UINT64_C(3) << 48 | 1, &wire) == PEER_STALE);
    CHECK(peer_ref_export(&b.registry, UINT64_C(1) << 48, &wire) == PEER_INVALID);
    /* Seed valid history to exercise the last handle without O(N^2) setup. */
    PeerDomain *history = calloc(UINT16_MAX, sizeof *history); CHECK(history);
    for (uint32_t i = 0; i < UINT16_MAX-1u; i++) { history[i] = domain(4); history[i].generation = i+1; }
    b.registry.config.origins = history; b.registry.config.origin_capacity = UINT16_MAX; b.registry.origin_count = UINT16_MAX-1u;
    r.domain.generation = UINT64_MAX;
    CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_OK && extra >> 48 == UINT16_MAX);
    CHECK(peer_ref_export(&b.registry, extra, &wire) == PEER_OK && peer_domain_equal(&wire.domain, &r.domain));
    r.domain.boot = id(99); CHECK(peer_ref_import(&b.registry, &r, &extra) == PEER_FULL);
    free(history);
}
static void transactions(void) {
    Fixture f; fixture(&f, 1); PeerTransaction t, nested;
    PeerActor remote = {domain(2), 11}, exported; PeerRef ref = {domain(3), 19}; uint32_t pid; uint64_t compact;
    CHECK(peer_transaction_begin(&f.registry, &t) == PEER_OK);
    CHECK(peer_transaction_begin(&f.registry, &nested) == PEER_BUSY);
    CHECK(peer_transaction_export(&t, f.live[1], &exported) == PEER_OK);
    CHECK(peer_transaction_import(&t, &remote, &pid) == PEER_OK);
    CHECK(peer_transaction_ref(&t, &ref, &compact) == PEER_OK);
    CHECK(peer_actor_export(&f.registry, f.live[2], &exported) == PEER_BUSY);
    CHECK(peer_actor_import(&f.registry, &remote, &pid) == PEER_BUSY);
    CHECK(peer_ref_import(&f.registry, &ref, &compact) == PEER_BUSY);
    CHECK(peer_export_forget(&f.registry, f.live[1]) == PEER_BUSY);
    CHECK(peer_proxy_forget(&f.registry, pid) == PEER_BUSY);
    CHECK(peer_registry_session_down(&f.registry, &f.routes[1].session) == UINT32_MAX);
    CHECK(peer_registry_domain_down(&f.registry, &remote.domain) == UINT32_MAX);
    peer_transaction_abort(&t); peer_transaction_abort(&t);
    CHECK(f.registry.next_export == 1 && f.registry.origin_count == 0 && !f.registry.transaction);
    CHECK(!f.proxies[0].active && f.proxies[0].generation == 1 && !f.exports[0].local);
    CHECK(peer_transaction_begin(&f.registry, &t) == PEER_OK);
    CHECK(peer_transaction_import(&t, &remote, &pid) == PEER_OK);
    CHECK(peer_transaction_import(&t, &remote, &pid) == PEER_OK && t.count == 1);
    CHECK(peer_transaction_commit(&t) == PEER_OK);
    CHECK(peer_transaction_commit(&t) == PEER_INVALID);
    CHECK(peer_actor_export(&f.registry, pid, &exported) == PEER_OK);
    PeerProxy *many = calloc(PEER_TXN_MAX+1, sizeof *many); CHECK(many);
    PeerRegistryConfig config = f.registry.config;
    config.proxies = many; config.proxy_capacity = PEER_TXN_MAX+1;
    PeerRegistry r; CHECK(peer_registry_init(&r, &config) == PEER_OK);
    CHECK(peer_transaction_begin(&r, &t) == PEER_OK);
    for (unsigned i = 0; i < PEER_TXN_MAX; i++) {
        remote.actor = i+1; CHECK(peer_transaction_import(&t, &remote, &pid) == PEER_OK);
    }
    remote.actor++; CHECK(peer_transaction_import(&t, &remote, &pid) == PEER_FULL);
    peer_transaction_abort(&t);
    for (unsigned i = 0; i <= PEER_TXN_MAX; i++) CHECK(!many[i].active && many[i].generation == 1);
    free(many);
}
int main(void) {
    identities(); negotiation(); profiles(); frames(); frame_headers();
    actor_roundtrip(); exports_and_reconnect(); capacity_and_retirement(); refs(); transactions();
    puts("peer v2 protocol/registry: 10 passed, 0 failed"); return 0;
}
