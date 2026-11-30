#ifndef PEER_WIDE_VALUE_FIXTURE_H
#define PEER_WIDE_VALUE_FIXTURE_H
#include "value_fixture.h"
#include "../../../vm/wide.h"

/* Test admission only: four exact domain instances, a reversible counter
 * standing in for staged permissions, and injected failures/reentry. This
 * is deliberately not a peer authentication or production routing policy. */
typedef struct WideValueFixture {
    ValueFixture value;
    PeerValuePolicy policy;
    PeerDomain self, routes[4];
    bool enabled[4], active, incoming, deny, fail_begin, reenter;
    uint32_t staged, admitted, begins, commits, aborts, checks, busy;
} WideValueFixture;

static inline void wv_probe(WideValueFixture *f) {
    if (!f->reenter) return;
    PeerCodec other = f->value.codec;
    uint8_t data[1] = {2}; uint32_t n = 19;
    CHECK(peer_value_encode(&other, f->value.actor[1], T_TRUE, data, 1, &n) == PEER_BUSY);
    CHECK(peer_value_receive(&other, f->value.actor[1], data, 1, 0) == PEER_BUSY);
    CHECK(n == 19 && data[0] == 2); f->busy++;
}
static inline PeerResult wv_begin(void *ctx, bool incoming) {
    WideValueFixture *f = ctx; CHECK(!f->active && !f->staged);
    f->begins++; wv_probe(f);
    if (f->fail_begin) return PEER_FULL;
    f->active = true; f->incoming = incoming; return PEER_OK;
}
static inline PeerResult wv_identity(void *ctx, bool incoming, uint32_t kind, const uint8_t id[52]) {
    WideValueFixture *f = ctx; CHECK(f->active && f->incoming == incoming);
    f->checks++; wv_probe(f);
    if (f->deny) return PEER_AUTH;
    if (kind == K_PID) {
        PeerActor actor; CHECK(peer_actor_read(id, 52, &actor) == PEER_OK);
        bool found = peer_domain_equal(&actor.domain, &f->self);
        for (unsigned i = 0; i < 4; i++)
            found |= f->enabled[i] && peer_domain_equal(&actor.domain, &f->routes[i]);
        if (!found) return PEER_UNKNOWN_ROUTE;
    } else CHECK(kind == K_WIDE_REF);
    f->staged++; return PEER_OK;
}
static inline void wv_end(void *ctx, bool commit) {
    WideValueFixture *f = ctx; CHECK(f->active); wv_probe(f);
    if (commit) { f->admitted += f->staged; f->commits++; }
    else f->aborts++;
    f->active = false; f->staged = 0;
}
static inline void wv_init(WideValueFixture *f, ValueImage image, unsigned n) {
    memset(f, 0, sizeof *f); value_vm(&f->value, image); f->self = value_domain(n);
    uint8_t domain[44]; CHECK(peer_domain_write(&f->self, domain, sizeof domain) == PEER_OK);
    CHECK(wide_vm_init(&f->value.g->vm, domain) == GOGO_OK);
    for (unsigned i = 0; i < 3; i++) {
        f->value.actor[i] = actor_new(&f->value.g->vm, 8192); CHECK(f->value.actor[i]);
    }
    for (unsigned i = 0; i < 4; i++) { f->enabled[i] = true; f->routes[i] = value_domain(i+1); }
    f->policy = (PeerValuePolicy){ f, wv_begin, wv_identity, wv_end };
    f->value.codec = (PeerCodec){ .vm = &f->value.g->vm,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48 | PEER_CAP_REF64 | PEER_CAP_FLOAT,
        .max_value_bytes = 4096, .ref_bits = 64, .policy = &f->policy };
}
static inline void wv_idle(const WideValueFixture *f) {
    CHECK(!f->active && !f->staged && !wide_state(&f->value.g->vm)->codec_busy);
}
static inline void wv_finish(WideValueFixture *f) { wv_idle(f); value_finish(&f->value); }
static inline uint32_t wv_encode(WideValueFixture *f, term t, uint8_t data[4096]) {
    uint32_t n; CHECK(peer_value_encode(&f->value.codec, f->value.actor[1], t, data, 4096, &n) == PEER_OK);
    wv_idle(f); return n;
}
static inline term wv_receive(WideValueFixture *f, const uint8_t *data, uint32_t n) {
    term t; CHECK(peer_value_receive(&f->value.codec, f->value.actor[1], data, n, 0) == PEER_OK);
    CHECK(msg_receive(&f->value.g->vm, f->value.actor[1], &t)); wv_idle(f); return t;
}
static inline term wv_new(WideValueFixture *f, uint32_t kind, const uint8_t id[52]) {
    term t; CHECK(wide_new(&f->value.g->vm, f->value.actor[1], kind, id, &t) == R_NORMAL); return t;
}
static inline term wv_pid(WideValueFixture *f, unsigned i) {
    uint8_t id[52]; CHECK(wide_actor_address(&f->value.g->vm, f->value.actor[i], id)); return wv_new(f, K_PID, id);
}
static inline void wv_check(WideValueFixture *f, term t, uint32_t kind, const uint8_t id[52]) {
    const uint32_t *o = obj_of(&f->value.g->vm, f->value.actor[1], t);
    CHECK(o && hdr_kind(o[0]) == kind && wide_body(o) && !memcmp(wide_body(o), id, 52));
}
#endif
