#include "dispatch_fixture.h"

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
    /* Compact-profile and Ref48 sessions are refused at admission: no
     * route, so no frame of either kind reaches this wide VM. */
    a.specs[1].connection++; a.specs[1].session = value_id(220);
    PeerRouteSpec wide = a.specs[1], *s = &a.specs[1];
    s->ref_bits = 48; s->capabilities |= PEER_CAP_REF48;
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_PROFILE);
    *s = wide; s->capabilities &= ~PEER_CAP_WIDE;
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_PROFILE);
    *s = wide; s->capabilities &= ~PEER_CAP_REF64; s->capabilities |= PEER_CAP_REF48;
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_PROFILE);
    *s = wide; s->ref_bits = 32;
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_PROFILE);
    *s = wide; s->capabilities &= ~PEER_CAP_IDENTITY;
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_CAPABILITY);
    uint32_t published = a.publishes; *s = wide;
    CHECK(send_to(&a, 1, &b, 0, UINT64_MAX, T_TRUE, WIDE_CALL) == 1 && a.publishes == published);
    CHECK(peer_dispatch_route_up(a.dispatch, s, &a.routes[1]) == PEER_OK);
    CHECK(send_to(&a, 1, &b, 0, UINT64_MAX, T_TRUE, WIDE_CALL) == 0);
    CHECK(peer_dispatch_pending(a.dispatch) == 1);
    peer_dispatch_stop(a.dispatch);
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_CLOSED);
    CHECK(send_to(&a, 1, &b, 0, 0, T_TRUE, WIDE_SEND) == 1);
    finish_fixture(&a); finish_fixture(&b);
}
/* A Reply that arrives after its Call timed out (or a duplicate) names a
 * serial this VM issued but no longer waits for. It is dropped as STALE, not
 * treated as forged: failing the route would fail every other Call and watch
 * on the session. A serial never issued here, or one still pending on
 * another route, remains FORGED. */
static void late_reply(ValueImage image) {
    DispatchFixture a, b; init(&a, image, 1, 8); init(&b, image, 2, 8); route(&a, 2); route(&b, 1);
    Vm *vm = &a.value.g->vm; term out;
    CHECK(wide_ref_new(vm, a.value.actor[1], NULL) != T_NIL);
    uint64_t late = vm->next_ref - 1;
    CHECK(send_to(&a, 1, &b, 0, late, T_TRUE, WIDE_CALL) == 0 && deliver(&a, &b) == PEER_OK);
    (void)take(&b, 0);
    wide_call_done(vm, a.value.actor[1], late); /* the Call timed out */
    CHECK(!peer_dispatch_pending(a.dispatch));
    CHECK(send_to(&b, 1, &a, 1, late, T_TRUE, WIDE_REPLY) == 0 && deliver(&b, &a) == PEER_STALE);
    CHECK(msg_take_reply(vm, a.value.actor[1], late, &out) == 0 && !a.value.actor[1]->mbox_head);
    CHECK(deliver(&b, &a) == PEER_STALE); /* duplicate */
    CHECK(peer_dispatch_late_replies(a.dispatch) == 2);
    /* The next Call is already pending when the late Reply arrives. */
    CHECK(wide_ref_new(vm, a.value.actor[1], NULL) != T_NIL);
    uint64_t next = vm->next_ref - 1;
    CHECK(send_to(&a, 1, &b, 0, next, T_TRUE, WIDE_CALL) == 0 && peer_dispatch_pending(a.dispatch) == 1);
    CHECK(deliver(&b, &a) == PEER_STALE && peer_dispatch_pending(a.dispatch) == 1);
    CHECK(send_to(&b, 1, &a, 1, next, term_from_int(7), WIDE_REPLY) == 0 && deliver(&b, &a) == PEER_OK);
    CHECK(msg_take_reply(vm, a.value.actor[1], next, &out) == 1 && out == term_from_int(7));
    wide_call_done(vm, a.value.actor[1], next);
    CHECK(!peer_dispatch_pending(a.dispatch));
    CHECK(peer_dispatch_late_replies(a.dispatch) == 3);
    CHECK(send_to(&b, 1, &a, 1, vm->next_ref, T_TRUE, WIDE_REPLY) == 0 && deliver(&b, &a) == PEER_FORGED);
    CHECK(peer_dispatch_late_replies(a.dispatch) == 3); /* forged is not counted as late */
    finish_fixture(&a); finish_fixture(&b);
}
/* One transport check per route per admission: the target route once (its
 * reserve/publish check it again in the transport), each other route named
 * by a body PID once; a body PID whose route is down is still refused. */
static void admission_checks(ValueImage image) {
    DispatchFixture a, b, c; init(&a, image, 1, 8); init(&b, image, 2, 8); init(&c, image, 3, 8);
    route(&a, 2); route(&a, 3); route(&b, 1); route(&b, 3); route(&c, 1); route(&c, 2);
    a.readies = 0;
    CHECK(send_to(&a, 1, &b, 0, 0, T_TRUE, WIDE_SEND) == 0 && a.readies == 1);
    b.readies = 0; CHECK(deliver(&a, &b) == PEER_OK && b.readies == 1); (void)take(&b, 0);
    a.readies = 0; /* the sender's own PID: on B, a PID of the entry route */
    CHECK(send_to(&a, 1, &b, 0, 0, pid(&a, &a, 1), WIDE_SEND) == 0 && a.readies == 1);
    b.readies = 0; CHECK(deliver(&a, &b) == PEER_OK && b.readies == 1); (void)take(&b, 0);
    a.readies = 0; /* a PID on another route: one more */
    CHECK(send_to(&a, 1, &b, 0, 0, pid(&a, &c, 1), WIDE_SEND) == 0 && a.readies == 2);
    b.readies = 0; CHECK(deliver(&a, &b) == PEER_OK && b.readies == 2); (void)take(&b, 0);
    a.readies = 0; /* a Call: the reply route is the target route */
    CHECK(send_to(&a, 1, &b, 0, 7, T_TRUE, WIDE_CALL) == 0 && a.readies == 1);
    CHECK(deliver(&a, &b) == PEER_OK); (void)take(&b, 0);
    wide_call_done(&a.value.g->vm, a.value.actor[1], 7);
    a.live[2] = false; uint32_t publishes = a.publishes; /* route to C down */
    CHECK(send_to(&a, 1, &b, 0, 0, pid(&a, &c, 1), WIDE_SEND) == 1 && a.publishes == publishes);
    a.live[2] = true;
    CHECK(send_to(&a, 1, &b, 0, 0, pid(&a, &c, 1), WIDE_SEND) == 0); b.live[2] = false;
    CHECK(deliver(&a, &b) == PEER_UNKNOWN_ROUTE);
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}
int main(void) {
    ValueImage image = value_image();
    round_trip(image); permissions(image); failed_admission(image); disconnect_and_fencing(image); receive_failures(image);
    late_reply(image); admission_checks(image);
    free(image.data); puts("peer native Actor dispatcher: 7 passed, 0 failed"); return 0;
}
