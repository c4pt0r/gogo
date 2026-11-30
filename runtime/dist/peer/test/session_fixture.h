#ifndef PEER_SESSION_FIXTURE_H
#define PEER_SESSION_FIXTURE_H
#include "session.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
static inline Peer128 sid(unsigned n) { Peer128 p; memset(p.bytes, (int)n, sizeof p.bytes); return p; }
static inline PeerHello session_hello(unsigned peer, unsigned remote, unsigned attempt) {
    PeerHello h = {.role = peer < remote ? PEER_DIALER : PEER_ACCEPTOR, .auth = PEER_HMAC,
        .capabilities = 7, .required = 1, .max_frame = 4096,
        .cluster = sid(9), .peer = sid(peer), .boot = sid(peer+10)};
    memset(h.nonce, (int)(peer+20+attempt), sizeof h.nonce); return h;
}
static inline void session_init(PeerSession *s, PeerSessionLease *l, unsigned self, unsigned remote, unsigned attempt) {
    PeerHello h = session_hello(self, remote, attempt); uint8_t key[32]; memset(key, 0x42, sizeof key);
    CHECK(peer_session_init(s, l, &h, key, 100, 1000) == PEER_OK);
}
typedef struct SessionPair { PeerSession a, b; PeerSessionLease la, lb; } SessionPair;
static inline void session_pair(SessionPair *p) {
    Peer128 a = sid(1), b = sid(2);
    CHECK(peer_lease_init(&p->la, &b) == PEER_OK && peer_lease_init(&p->lb, &a) == PEER_OK);
    session_init(&p->a, &p->la, 1, 2, 0); session_init(&p->b, &p->lb, 2, 1, 0);
}
static inline void session_receive(PeerSession *s, const uint8_t *data, size_t n) {
    PeerFrame f; bool has = true;
    CHECK(peer_session_receive(s, data, n, &f, &has) == PEER_OK && !has);
}
static inline size_t session_transfer(PeerSession *from, PeerSession *to, uint8_t out[4096]) {
    size_t n = 9999;
    CHECK(peer_session_output(from, out, 4096, &n) == PEER_OK && n);
    CHECK(peer_session_sent(from) == PEER_OK); session_receive(to, out, n); return n;
}
static inline void session_authenticated(PeerSession *a, PeerSession *b) {
    uint8_t out[4096];
    CHECK(session_transfer(a, b, out) == PEER_HELLO_BYTES);
    CHECK(session_transfer(b, a, out) == PEER_HELLO_BYTES);
    CHECK(session_transfer(a, b, out) == PEER_AUTH_BYTES);
    CHECK(session_transfer(b, a, out) == PEER_AUTH_BYTES);
    CHECK(!peer_session_active(a) && !peer_session_active(b));
}
static inline void session_ready(PeerSession *a, PeerSession *b) {
    uint8_t out[4096]; session_authenticated(a, b);
    CHECK(session_transfer(a, b, out) == 72); CHECK(session_transfer(b, a, out) == 72);
    CHECK(peer_session_active(a) && peer_session_active(b));
}
static inline void check_hex(const uint8_t *out, size_t n, const char *hex) {
    const char *digits = "0123456789abcdef"; CHECK(strlen(hex) == n*2);
    for (size_t i = 0; i < n; i++) CHECK(hex[2*i] == digits[out[i]>>4] && hex[2*i+1] == digits[out[i]&15]);
}
#endif
