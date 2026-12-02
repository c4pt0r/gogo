#ifndef PEER_DISPATCH_FIXTURE_H
#define PEER_DISPATCH_FIXTURE_H
/* Dispatcher unit tests: a bounded, non-reentrant transport with injected
 * admission failures. Authentication/TCP are exercised separately. */
#include "value_fixture.h"
#include "dispatch.h"
#include "../../../vm/signals.h"

typedef struct DispatchFixture {
    ValueFixture value;
    PeerDispatch *dispatch;
    PeerDomain domain;
    PeerRouteSpec specs[4];
    PeerRouteToken routes[4];
    bool live[4], reserved;
    PeerResult reserve_error, publish_error;
    uint32_t reserves, publishes, cancels;
    uint32_t failures;
    uint32_t readies; /* transport ready() calls made by the dispatcher */
    uint8_t payload[PEER_FRAME_MAX];
    PeerFrame sent;
    bool capture;
    uint32_t captured_n;
    PeerFrame captured[8];
    uint8_t captured_payload[8][PEER_CONTROL_BYTES];
} DispatchFixture;
static inline bool transport_live(void *ctx, const PeerRouteSpec *s) {
    DispatchFixture *f = ctx;
    for (unsigned i = 0; i < 4; i++) {
        const PeerRouteSpec *t = &f->specs[i];
        if (f->live[i] && peer_domain_equal(&t->remote, &s->remote) &&
            t->connection == s->connection && peer128_equal(&t->session, &s->session)) return true;
    }
    return false;
}
static inline bool transport_ready(void *ctx, const PeerRouteSpec *s) {
    ((DispatchFixture *)ctx)->readies++; return transport_live(ctx, s);
}
static inline PeerResult reserve(void *ctx, const PeerRouteSpec *s, uint32_t n, PeerReservation *out) {
    DispatchFixture *f = ctx; CHECK(transport_live(ctx, s) && !f->reserved && n <= sizeof f->payload);
    f->reserves++;
    if (f->reserve_error) return f->reserve_error;
    f->reserved = true; *out = (PeerReservation){f->payload, sizeof f->payload, f}; return PEER_OK;
}
static inline PeerResult publish(void *ctx, const PeerRouteSpec *s, PeerReservation *r, const PeerFrame *frame) {
    DispatchFixture *f = ctx; CHECK(transport_live(ctx, s) && f->reserved && r->ticket == f);
    f->reserved = false; f->publishes++;
    if (f->publish_error) return f->publish_error;
    f->sent = *frame; CHECK(frame->payload == f->payload);
    if (f->capture) {
        CHECK(f->captured_n < 8 && frame->payload_bytes <= PEER_CONTROL_BYTES);
        uint32_t i = f->captured_n++;
        f->captured[i] = *frame; memcpy(f->captured_payload[i], frame->payload, frame->payload_bytes);
        f->captured[i].payload = f->captured_payload[i];
    }
    return PEER_OK;
}
static inline void cancel(void *ctx, PeerReservation *r) {
    DispatchFixture *f = ctx; CHECK(f->reserved && r->ticket == f); f->reserved = false; f->cancels++;
}
static inline void transport_fail(void *ctx, const PeerRouteSpec *s, PeerResult reason) {
    DispatchFixture *f = ctx; CHECK(reason != PEER_OK); f->failures++;
    for (unsigned i = 0; i < 4; i++)
        if (f->specs[i].connection == s->connection && peer128_equal(&f->specs[i].session, &s->session) &&
            peer128_equal(&f->specs[i].remote.peer, &s->remote.peer)) f->live[i] = false;
}
static inline void init(DispatchFixture *f, ValueImage image, unsigned n, uint32_t max_calls) {
    memset(f, 0, sizeof *f); value_vm(&f->value, image); f->domain = value_domain(n);
    uint8_t domain[44]; CHECK(peer_domain_write(&f->domain, domain, sizeof domain) == PEER_OK);
    Vm *vm = &f->value.g->vm; CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    PeerDispatchConfig c = {4, max_calls, {f, transport_ready, reserve, publish, cancel, transport_fail}, 32, false};
    size_t used = va_used_bytes(vm); va_set_limit(vm, used);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_NOMEM && !wide_state(vm)->dispatch);
    va_set_limit(vm, 0);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_OK);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_BUSY);
    for (unsigned i = 0; i < 3; i++) { f->value.actor[i] = actor_new(vm, 8192); CHECK(f->value.actor[i]); }
    CHECK(wide_bind_door(vm, f->value.actor[0]) == GOGO_OK);
}
static inline void route(DispatchFixture *f, unsigned n) {
    PeerRouteSpec *s = &f->specs[n-1];
    *s = (PeerRouteSpec){ .remote = value_domain(n), .session = value_id(100+n), .connection = 1,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE | PEER_CAP_FLOAT,
        .max_frame = PEER_FRAME_MAX, .ref_bits = 64 };
    CHECK(peer_dispatch_route_up(f->dispatch, s, &f->routes[n-1]) == PEER_AUTH);
    f->live[n-1] = true;
    CHECK(peer_dispatch_route_up(f->dispatch, s, &f->routes[n-1]) == PEER_OK);
    PeerRouteToken t;
    CHECK(peer_dispatch_route_up(f->dispatch, s, &t) == PEER_CONFLICT);
}
static inline void address(DispatchFixture *f, unsigned actor, uint8_t out[52]) {
    CHECK(wide_actor_address(&f->value.g->vm, f->value.actor[actor], out));
}
static inline uint64_t id_number(const uint8_t p[52]) {
    uint64_t n = 0; for (unsigned i = 52; i > 44; i--) n = n << 8 | p[i-1]; return n;
}
static inline uint64_t actor_id(DispatchFixture *f, unsigned actor) {
    uint8_t out[52]; address(f, actor, out); return id_number(out);
}
static inline term pid(DispatchFixture *f, DispatchFixture *owner, unsigned actor) {
    uint8_t out[52]; address(owner, actor, out); term t;
    CHECK(wide_new(&f->value.g->vm, f->value.actor[1], K_PID, out, &t) == R_NORMAL); return t;
}
static inline int send_to(DispatchFixture *from, unsigned caller, DispatchFixture *to, unsigned actor, uint64_t serial, term body, unsigned kind) {
    uint8_t out[52]; address(to, actor, out);
    return wide_message(&from->value.g->vm, from->value.actor[caller], out, serial, body, kind);
}
static inline PeerResult deliver(DispatchFixture *from, DispatchFixture *to) {
    return peer_dispatch_receive(to->dispatch, to->routes[from->domain.domain-1], &from->sent);
}
static inline term take(DispatchFixture *f, unsigned actor) {
    term out; CHECK(msg_receive(&f->value.g->vm, f->value.actor[actor], &out)); return out;
}
static inline void finish_fixture(DispatchFixture *f) {
    f->capture = false;
    CHECK(!f->reserved); peer_dispatch_stop(f->dispatch); peer_dispatch_stop(f->dispatch);
    CHECK(!peer_dispatch_pending(f->dispatch) && !peer_dispatch_watches(f->dispatch));
    value_finish(&f->value);
}
#endif
