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
    uint8_t payload[PEER_FRAME_MAX];
    PeerFrame sent;
} DispatchFixture;
static bool transport_ready(void *ctx, const PeerRouteSpec *s) {
    DispatchFixture *f = ctx;
    for (unsigned i = 0; i < 4; i++) {
        const PeerRouteSpec *t = &f->specs[i];
        if (f->live[i] && peer_domain_equal(&t->remote, &s->remote) &&
            t->connection == s->connection && peer128_equal(&t->session, &s->session)) return true;
    }
    return false;
}
static PeerResult reserve(void *ctx, const PeerRouteSpec *s, uint32_t n, PeerReservation *out) {
    DispatchFixture *f = ctx; CHECK(transport_ready(ctx, s) && !f->reserved && n <= sizeof f->payload);
    f->reserves++;
    if (f->reserve_error) return f->reserve_error;
    f->reserved = true; *out = (PeerReservation){f->payload, sizeof f->payload, f}; return PEER_OK;
}
static PeerResult publish(void *ctx, const PeerRouteSpec *s, PeerReservation *r, const PeerFrame *frame) {
    DispatchFixture *f = ctx; CHECK(transport_ready(ctx, s) && f->reserved && r->ticket == f);
    f->reserved = false; f->publishes++;
    if (f->publish_error) return f->publish_error;
    f->sent = *frame; CHECK(frame->payload == f->payload); return PEER_OK;
}
static void cancel(void *ctx, PeerReservation *r) {
    DispatchFixture *f = ctx; CHECK(f->reserved && r->ticket == f); f->reserved = false; f->cancels++;
}
static void init(DispatchFixture *f, ValueImage image, unsigned n, uint32_t max_calls) {
    memset(f, 0, sizeof *f); value_vm(&f->value, image); f->domain = value_domain(n);
    uint8_t domain[44]; CHECK(peer_domain_write(&f->domain, domain, sizeof domain) == PEER_OK);
    Vm *vm = &f->value.g->vm; CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    PeerDispatchConfig c = {4, max_calls, {f, transport_ready, reserve, publish, cancel}};
    size_t used = va_used_bytes(vm); va_set_limit(vm, used);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_NOMEM && !wide_state(vm)->dispatch);
    va_set_limit(vm, 0);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_OK);
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_BUSY);
    for (unsigned i = 0; i < 3; i++) { f->value.actor[i] = actor_new(vm, 8192); CHECK(f->value.actor[i]); }
    CHECK(wide_bind_door(vm, f->value.actor[0]) == GOGO_OK);
}
static void route(DispatchFixture *f, unsigned n) {
    PeerRouteSpec *s = &f->specs[n-1];
    *s = (PeerRouteSpec){ .remote = value_domain(n), .session = value_id(100+n), .connection = 1,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48 | PEER_CAP_REF64 | PEER_CAP_FLOAT,
        .max_frame = PEER_FRAME_MAX, .ref_bits = 64 };
    CHECK(peer_dispatch_route_up(f->dispatch, s, &f->routes[n-1]) == PEER_AUTH);
    f->live[n-1] = true;
    CHECK(peer_dispatch_route_up(f->dispatch, s, &f->routes[n-1]) == PEER_OK);
    PeerRouteToken t;
    CHECK(peer_dispatch_route_up(f->dispatch, s, &t) == PEER_CONFLICT);
}
static void address(DispatchFixture *f, unsigned actor, uint8_t out[52]) {
    CHECK(wide_actor_address(&f->value.g->vm, f->value.actor[actor], out));
}
static uint64_t id_number(const uint8_t p[52]) {
    uint64_t n = 0; for (unsigned i = 52; i > 44; i--) n = n << 8 | p[i-1]; return n;
}
static uint64_t actor_id(DispatchFixture *f, unsigned actor) {
    uint8_t out[52]; address(f, actor, out); return id_number(out);
}
static term pid(DispatchFixture *f, DispatchFixture *owner, unsigned actor) {
    uint8_t out[52]; address(owner, actor, out); term t;
    CHECK(wide_new(&f->value.g->vm, f->value.actor[1], K_PID, out, &t) == R_NORMAL); return t;
}
static int send_to(DispatchFixture *from, unsigned caller, DispatchFixture *to, unsigned actor, uint64_t serial, term body, unsigned kind) {
    uint8_t out[52]; address(to, actor, out);
    return wide_message(&from->value.g->vm, from->value.actor[caller], out, serial, body, kind);
}
static PeerResult deliver(DispatchFixture *from, DispatchFixture *to) {
    return peer_dispatch_receive(to->dispatch, to->routes[from->domain.domain-1], &from->sent);
}
static term take(DispatchFixture *f, unsigned actor) {
    term out; CHECK(msg_receive(&f->value.g->vm, f->value.actor[actor], &out)); return out;
}
static void finish_fixture(DispatchFixture *f) {
    CHECK(!f->reserved); peer_dispatch_stop(f->dispatch); peer_dispatch_stop(f->dispatch);
    CHECK(!peer_dispatch_pending(f->dispatch));
    value_finish(&f->value);
}
static void round_trip(ValueImage image) {
    DispatchFixture a, b; init(&a, image, 1, 8); init(&b, image, 2, 8); route(&a, 2); route(&b, 1);
    CHECK(send_to(&a, 1, &b, 0, 0, term_from_int(42), WIDE_SEND) == 0);
    CHECK(deliver(&a, &b) == PEER_OK && take(&b, 0) == term_from_int(42));
    CHECK(!peer_dispatch_exported(a.dispatch, actor_id(&a, 1)));
    uint32_t before = actor_charged_words(a.value.actor[1]);
    CHECK(send_to(&a, 1, &b, 0, UINT64_MAX, T_TRUE, WIDE_CALL) == 0);
    CHECK(peer_dispatch_pending(a.dispatch) == 1 && actor_charged_words(a.value.actor[1]) > before);
    CHECK(peer_dispatch_exported(a.dispatch, actor_id(&a, 1)) && deliver(&a, &b) == PEER_OK);
    term req = take(&b, 0); Vm *vm = &b.value.g->vm; Actor *owner = b.value.actor[0];
    heap_gc_tight(vm, owner, 0, &req, 1);
    const uint32_t *o = obj_of(vm, owner, req); CHECK(o && o[1] == TYPE_REQUEST && o[4] == T_TRUE);
    uint8_t addr[52]; address(&a, 1, addr);
    const uint8_t *from = wide_body(obj_of(vm, owner, o[2])); CHECK(from && !memcmp(from, addr, 52));
    const uint8_t *ref = wide_body(obj_of(vm, owner, o[3]));
    CHECK(ref && !memcmp(ref, addr, 44) && id_number(ref) == UINT64_MAX);
    CHECK(send_to(&b, 1, &a, 1, UINT64_MAX, pid(&b, &a, 1), WIDE_REPLY) == 0);
    CHECK(deliver(&b, &a) == PEER_OK && !peer_dispatch_pending(a.dispatch));
    term result; CHECK(msg_take_reply(&a.value.g->vm, a.value.actor[1], UINT64_MAX, &result) == 1);
    CHECK(wide_actor_value(&a.value.g->vm, a.value.actor[1], result) == a.value.actor[1]);
    CHECK(actor_charged_words(a.value.actor[1]) == before);
    CHECK(deliver(&b, &a) == PEER_FORGED); /* duplicate Reply has no permission */
    wide_call_done(&a.value.g->vm, a.value.actor[1], UINT64_MAX);
    finish_fixture(&a); finish_fixture(&b);
}
static void permissions(ValueImage image) {
    DispatchFixture a, b, c; init(&a, image, 1, 8); init(&b, image, 2, 8); init(&c, image, 3, 8);
    route(&a, 2); route(&a, 3); route(&b, 1); route(&b, 3); route(&c, 1); route(&c, 2);
    CHECK(send_to(&b, 1, &a, 2, 0, T_TRUE, WIDE_SEND) == 0 && deliver(&b, &a) == PEER_FORGED);
    CHECK(send_to(&b, 1, &a, 0, 0, pid(&b, &a, 2), WIDE_SEND) == 0 && deliver(&b, &a) == PEER_FORGED);
    uint64_t old = actor_id(&a, 2);
    CHECK(send_to(&a, 1, &b, 0, 0, pid(&a, &a, 2), WIDE_SEND) == 0 && deliver(&a, &b) == PEER_OK);
    (void)take(&b, 0); CHECK(peer_dispatch_exported(a.dispatch, old));
    CHECK(send_to(&b, 1, &c, 0, 0, pid(&b, &a, 2), WIDE_SEND) == 0 && deliver(&b, &c) == PEER_OK);
    (void)take(&c, 0); /* third-party PID is transferable; C has direct route A */
    CHECK(send_to(&c, 1, &a, 2, 0, T_TRUE, WIDE_SEND) == 0 && deliver(&c, &a) == PEER_OK);
    CHECK(take(&a, 2) == T_TRUE);
    c.live[0] = false;
    CHECK(send_to(&b, 1, &c, 0, 0, pid(&b, &a, 2), WIDE_SEND) == 0 && deliver(&b, &c) == PEER_UNKNOWN_ROUTE);
    c.live[0] = true;
    CHECK(send_to(&b, 1, &a, 2, 0, T_TRUE, WIDE_SEND) == 0);
    Vm *vm = &a.value.g->vm;
    for (unsigned i = 0; i < 4096; i++) {
        actor_exit(vm, a.value.actor[2], R_NORMAL, T_EMPTYSTR);
        a.value.actor[2] = actor_new(vm, 32); CHECK(a.value.actor[2]);
        CHECK(deliver(&b, &a) == PEER_STALE && !peer_dispatch_exported(a.dispatch, old));
    }
    CHECK(actor_id(&a, 2) != old);
    CHECK(send_to(&b, 1, &a, 2, 0, T_TRUE, WIDE_SEND) == 0 && deliver(&b, &a) == PEER_FORGED);
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}
static void failed_admission(ValueImage image) {
    DispatchFixture a, b; init(&a, image, 1, 1); init(&b, image, 2, 1); route(&a, 2); route(&b, 1);
    uint64_t id = actor_id(&a, 2); term value = pid(&a, &a, 2); Vm *vm = &a.value.g->vm;
    a.reserve_error = PEER_FULL;
    CHECK(send_to(&a, 1, &b, 0, 1, value, WIDE_CALL) == 1);
    CHECK(!peer_dispatch_pending(a.dispatch) && !peer_dispatch_exported(a.dispatch, id) && !a.publishes);
    a.reserve_error = PEER_OK; a.publish_error = PEER_CLOSED;
    CHECK(send_to(&a, 1, &b, 0, 1, value, WIDE_CALL) == 1);
    CHECK(!peer_dispatch_pending(a.dispatch) && !peer_dispatch_exported(a.dispatch, id));
    CHECK(!peer_dispatch_exported(a.dispatch, actor_id(&a, 1)) && !actor_charged_words(a.value.actor[1]));
    a.publish_error = PEER_OK;
    size_t used = va_used_bytes(vm); va_set_limit(vm, used);
    CHECK(send_to(&a, 1, &b, 0, 1, value, WIDE_CALL) == -R_OUT_OF_MEMORY);
    CHECK(!peer_dispatch_pending(a.dispatch) && !peer_dispatch_exported(a.dispatch, id) && !a.reserved);
    va_set_limit(vm, 0);
    /* A local Ref in the Call body may be sent, but cannot come back as an
     * ordinary self Ref in a Reply even with the correct pending serial. */
    term ref = wide_ref_new(vm, a.value.actor[1], NULL); CHECK(ref != T_NIL);
    CHECK(send_to(&a, 1, &b, 0, 2, ref, WIDE_CALL) == 0 && deliver(&a, &b) == PEER_OK);
    CHECK(send_to(&a, 2, &b, 0, 3, T_TRUE, WIDE_CALL) == 1 && peer_dispatch_pending(a.dispatch) == 1);
    term req = take(&b, 0); const uint32_t *o = obj_of(&b.value.g->vm, b.value.actor[0], req);
    uint8_t addr[52]; address(&a, 1, addr);
    CHECK(wide_message(&b.value.g->vm, b.value.actor[0], addr, 2, o[4], WIDE_REPLY) == 0);
    CHECK(deliver(&b, &a) == PEER_FORGED && peer_dispatch_pending(a.dispatch) == 1);
    wide_call_done(vm, a.value.actor[1], 2);
    CHECK(!peer_dispatch_pending(a.dispatch) && !actor_charged_words(a.value.actor[1]));
    finish_fixture(&a); finish_fixture(&b);
}
static void disconnect_and_fencing(ValueImage image) {
    DispatchFixture a, b, c; init(&a, image, 1, 4); init(&b, image, 2, 4); init(&c, image, 3, 4);
    route(&a, 2); route(&a, 3); route(&b, 1); route(&c, 1);
    CHECK(send_to(&a, 1, &b, 0, 1, T_TRUE, WIDE_CALL) == 0);
    CHECK(send_to(&a, 2, &c, 0, 2, T_TRUE, WIDE_CALL) == 0);
    CHECK(send_to(&c, 1, &a, 1, 1, T_TRUE, WIDE_REPLY) == 0 && deliver(&c, &a) == PEER_FORGED);
    CHECK(peer_dispatch_pending(a.dispatch) == 2);
    PeerRouteToken old = a.routes[1]; a.live[1] = false;
    Vm *vm = &a.value.g->vm; va_set_limit(vm, va_used_bytes(vm)); a.value.fail_alloc = true;
    CHECK(peer_dispatch_route_down(a.dispatch, old) == PEER_OK && peer_dispatch_pending(a.dispatch) == 1);
    term out; CHECK(msg_take_reply(vm, a.value.actor[1], 1, &out) == 2);
    CHECK(!actor_charged_words(a.value.actor[1]));
    a.value.fail_alloc = false; va_set_limit(vm, 0);
    CHECK(send_to(&c, 1, &a, 2, 2, T_TRUE, WIDE_REPLY) == 0 && deliver(&c, &a) == PEER_OK);
    CHECK(msg_take_reply(vm, a.value.actor[2], 2, &out) == 1 && out == T_TRUE);
    a.specs[1].connection++; a.specs[1].session = value_id(222); a.live[1] = true;
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_OK);
    CHECK(a.routes[1].generation != old.generation);
    CHECK(send_to(&a, 1, &b, 0, 3, T_TRUE, WIDE_CALL) == 0);
    CHECK(send_to(&b, 1, &a, 1, 3, T_TRUE, WIDE_REPLY) == 0);
    CHECK(peer_dispatch_receive(a.dispatch, old, &b.sent) == PEER_STALE);
    CHECK(peer_dispatch_route_down(a.dispatch, old) == PEER_STALE && peer_dispatch_pending(a.dispatch) == 1);
    CHECK(deliver(&b, &a) == PEER_OK && msg_take_reply(vm, a.value.actor[1], 3, &out) == 1);
    CHECK(send_to(&a, 1, &b, 0, 4, T_TRUE, WIDE_CALL) == 0);
    actor_exit(vm, a.value.actor[1], R_NORMAL, T_EMPTYSTR); a.value.actor[1] = NULL;
    CHECK(!peer_dispatch_pending(a.dispatch));
    CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}
static void receive_failures(ValueImage image) {
    DispatchFixture a, b; init(&a, image, 1, 4); init(&b, image, 2, 4); route(&a, 2); route(&b, 1);
    CHECK(send_to(&a, 1, &b, 0, 1, T_TRUE, WIDE_CALL) == 0);
    PeerFrame good = a.sent;
    a.sent.source_boot++; CHECK(deliver(&a, &b) == PEER_FORGED); a.sent = good;
    a.sent.target_boot++; CHECK(deliver(&a, &b) == PEER_FORGED); a.sent = good;
    a.payload[1] = 1; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); a.payload[1] = 0;
    a.payload[PEER_SEND_PREFIX] = 255; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); a.payload[PEER_SEND_PREFIX] = 2;
    a.sent.payload_bytes++; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); a.sent = good;
    Vm *vm = &b.value.g->vm; Actor *to = b.value.actor[0];
    va_set_limit(vm, va_used_bytes(vm)); CHECK(deliver(&a, &b) == PEER_NOMEM); va_set_limit(vm, 0);
    CHECK(!to->mbox_head && !(to->flags & AF_EXIT_PENDING));
    uint32_t limit = to->max_words; to->max_words = to->mem_words;
    CHECK(deliver(&a, &b) == PEER_QUOTA && !to->mbox_head && !(to->flags & AF_EXIT_PENDING)); to->max_words = limit;
    CHECK(deliver(&a, &b) == PEER_OK); (void)take(&b, 0);
    CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    a.specs[1].ref_bits = 48; a.specs[1].connection++; a.specs[1].session = value_id(220);
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_OK);
    CHECK(send_to(&a, 1, &b, 0, UINT64_MAX, T_TRUE, WIDE_CALL) == -R_BAD_MSG);
    CHECK(send_to(&a, 1, &b, 0, PEER_REF48_MAX, T_TRUE, WIDE_CALL) == 0);
    CHECK(peer_dispatch_pending(a.dispatch) == 1);
    peer_dispatch_stop(a.dispatch);
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_CLOSED);
    CHECK(send_to(&a, 1, &b, 0, 0, T_TRUE, WIDE_SEND) == 1);
    finish_fixture(&a); finish_fixture(&b);
}
int main(void) {
    ValueImage image = value_image();
    round_trip(image); permissions(image); failed_admission(image); disconnect_and_fencing(image); receive_failures(image);
    free(image.data); puts("peer native Actor dispatcher: 5 passed, 0 failed"); return 0;
}
