#include "dispatch_fixture.h"

static void export_to(DispatchFixture *owner, unsigned actor, DispatchFixture *peer) {
    CHECK(send_to(owner, 1, peer, 0, 0, pid(owner, owner, actor), WIDE_SEND) == 0);
    CHECK(deliver(owner, peer) == PEER_OK); (void)take(peer, 0);
}
static uint64_t monitor_pid(DispatchFixture *f, term target) {
    Vm *vm = &f->value.g->vm; Actor *a = f->value.actor[1]; uint32_t why = 99; uint64_t serial;
    term ref = sig_monitor_value(vm, a, target, &why); CHECK(ref != T_NIL);
    CHECK(wide_ref_local(vm, a, ref, &serial)); return serial;
}
static uint64_t monitor_actor(DispatchFixture *f, DispatchFixture *remote, unsigned actor) {
    return monitor_pid(f, pid(f, remote, actor));
}
static uint64_t notice_value(DispatchFixture *f, unsigned actor, term t, const uint8_t from[52], uint32_t code, bool down) {
    Vm *vm = &f->value.g->vm; Actor *a = f->value.actor[actor];
    heap_gc_tight(vm, a, 0, &t, 1);
    const uint32_t *o = obj_of(vm, a, t); CHECK(o && o[1] == (down ? TYPE_DOWNMSG : TYPE_EXITMSG));
    const uint32_t *p = obj_of(vm, a, o[down ? 3 : 2]);
    CHECK(p && hdr_kind(p[0]) == K_PID && !memcmp(wide_body(p), from, 52));
    const uint32_t *reason = obj_of(vm, a, o[down ? 4 : 3]); CHECK(reason && reason[1] == TYPE_REASON);
    term value = reason[2];
    if (term_is_int(value)) CHECK((uint32_t)term_to_int(value) == code);
    else { const uint32_t *boxed = obj_of(vm, a, value); CHECK(boxed && hdr_kind(boxed[0]) == K_INT && boxed[1] == code); }
    CHECK(reason[3] == T_EMPTYSTR);
    uint64_t serial = 0;
    if (down) CHECK(wide_ref_local(vm, a, o[2], &serial) && serial);
    return serial;
}
static uint64_t notice(DispatchFixture *f, unsigned actor, const uint8_t from[52], uint32_t code, bool down) {
    return notice_value(f, actor, take(f, actor), from, code, down);
}
static void pair(DispatchFixture *a, DispatchFixture *b, ValueImage image) {
    init(a, image, 1, 8); init(b, image, 2, 8); route(a, 2); route(b, 1);
}
static void monitor_lifetime(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    uint8_t from[52]; address(&b, 2, from);
    uint64_t serial = monitor_actor(&a, &b, 2);
    CHECK(peer_dispatch_watches(a.dispatch) == 1 && deliver(&a, &b) == PEER_OK);
    CHECK(peer_dispatch_watches(b.dispatch) == 1 && peer_dispatch_exported(a.dispatch, actor_id(&a, 1)));
    b.capture = true;
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(b.captured_n == 1 && b.sent.type == PEER_DOWN && deliver(&b, &a) == PEER_OK);
    CHECK(notice(&a, 1, from, R_NORMAL, true) == serial);
    CHECK(!peer_dispatch_watches(a.dispatch) && !peer_dispatch_watches(b.dispatch));
    CHECK(!actor_extra_charged(a.value.actor[1]) && deliver(&b, &a) == PEER_STALE);
    term dead; CHECK(wide_new(&a.value.g->vm, a.value.actor[1], K_PID, from, &dead) == R_NORMAL);
    serial = monitor_pid(&a, dead);
    CHECK(deliver(&a, &b) == PEER_OK && deliver(&b, &a) == PEER_OK);
    CHECK(notice(&a, 1, from, R_NO_PROC, true) == serial);
    /* An already sent Down is harmless after Demonitor returns. */
    b.capture = false; b.value.actor[2] = actor_new(&b.value.g->vm, 8192); CHECK(b.value.actor[2]);
    export_to(&b, 2, &a); address(&b, 2, from);
    serial = monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    b.capture = true; b.captured_n = 0;
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    sig_demonitor(&a.value.g->vm, a.value.actor[1], serial);
    CHECK(deliver(&a, &b) == PEER_STALE && deliver(&b, &a) == PEER_STALE);
    CHECK(!a.value.actor[1]->mbox_head && !peer_dispatch_watches(a.dispatch));
    finish_fixture(&a); finish_fixture(&b);
}
static void monitor_order_and_cleanup(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    uint8_t from[52]; address(&b, 2, from); uint64_t serials[3];
    for (unsigned i = 0; i < 3; i++) { serials[i] = monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK); }
    b.capture = true; actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(b.captured_n == 3);
    for (unsigned i = 0; i < 3; i++) {
        CHECK(peer_dispatch_receive(a.dispatch, a.routes[1], &b.captured[i]) == PEER_OK);
        CHECK(notice(&a, 1, from, R_NORMAL, true) == serials[2-i]);
    }
    b.capture = false; b.value.actor[2] = actor_new(&b.value.g->vm, 8192); CHECK(b.value.actor[2]);
    export_to(&b, 2, &a); (void)monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    actor_exit(&a.value.g->vm, a.value.actor[1], R_NORMAL, T_EMPTYSTR); a.value.actor[1] = NULL;
    CHECK(a.sent.type == PEER_DEMONITOR && deliver(&a, &b) == PEER_OK);
    CHECK(!peer_dispatch_watches(a.dispatch) && !peer_dispatch_watches(b.dispatch) && !actor_extra_charged(b.value.actor[2]));
    finish_fixture(&a); finish_fixture(&b);
}
static void monitor_admission(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    Vm *vm = &a.value.g->vm; uint32_t why = 0; term target = pid(&a, &b, 2);
    va_set_limit(vm, va_used_bytes(vm));
    CHECK(sig_monitor_value(vm, a.value.actor[1], target, &why) == T_NIL && why == R_OUT_OF_MEMORY);
    va_set_limit(vm, 0); CHECK(!peer_dispatch_watches(a.dispatch) && !a.value.actor[1]->mbox_head);
    /* The target cannot allocate its inbound state: an explicit terminal
     * Down replaces the request; target survives and no watch is retained. */
    uint8_t from[52]; address(&b, 2, from);
    uint64_t serial = monitor_actor(&a, &b, 2); Vm *bvm = &b.value.g->vm;
    va_set_limit(bvm, va_used_bytes(bvm)); CHECK(deliver(&a, &b) == PEER_OK); va_set_limit(bvm, 0);
    CHECK(deliver(&b, &a) == PEER_OK && notice(&a, 1, from, R_NO_CONNECTION, true) == serial);
    CHECK(!peer_dispatch_watches(b.dispatch) && !(b.value.actor[2]->flags & AF_EXIT_PENDING));
    uint32_t limit = b.value.actor[2]->max_words; b.value.actor[2]->max_words = b.value.actor[2]->mem_words;
    serial = monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    CHECK(deliver(&b, &a) == PEER_OK && notice(&a, 1, from, R_NO_CONNECTION, true) == serial);
    b.value.actor[2]->max_words = limit;
    for (unsigned i = 0; i < 32; i++) { (void)monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK); }
    CHECK(peer_dispatch_watches(a.dispatch) == 32 && peer_dispatch_watches(b.dispatch) == 32);
    target = pid(&a, &b, 2); why = 0;
    CHECK(sig_monitor_value(vm, a.value.actor[1], target, &why) == T_NIL && why == R_OUT_OF_MEMORY);
    CHECK(peer_dispatch_watches(a.dispatch) == 32);
    va_set_limit(vm, va_used_bytes(vm)); a.value.fail_alloc = true;
    CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    CHECK(!peer_dispatch_watches(a.dispatch) && !actor_extra_charged(a.value.actor[1]));
    a.value.fail_alloc = false; va_set_limit(vm, 0);
    for (unsigned i = 0; i < 32; i++) (void)notice(&a, 1, from, R_NO_CONNECTION, true);
    finish_fixture(&a); finish_fixture(&b);
}
static void link_replacement(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    Vm *vm = &a.value.g->vm; Actor *caller = a.value.actor[1]; sig_set_trap(caller, true);
    uint8_t from[52]; address(&b, 2, from);
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && deliver(&a, &b) == PEER_OK);
    uint32_t sent = a.publishes; CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && sent == a.publishes);
    a.capture = true;
    sig_unlink_value(vm, caller, pid(&a, &b, 2)); CHECK(!peer_dispatch_watches(a.dispatch));
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && a.captured_n == 2);
    /* B exits on the old link before seeing A's Unlink and replacement. */
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(deliver(&b, &a) == PEER_STALE && peer_dispatch_watches(a.dispatch) == 1 && !caller->mbox_head);
    CHECK(peer_dispatch_receive(b.dispatch, b.routes[0], &a.captured[0]) == PEER_STALE);
    CHECK(peer_dispatch_receive(b.dispatch, b.routes[0], &a.captured[1]) == PEER_OK);
    CHECK(deliver(&b, &a) == PEER_OK); (void)notice(&a, 1, from, R_NO_PROC, false);
    CHECK(!peer_dispatch_watches(a.dispatch) && !actor_extra_charged(caller));
    finish_fixture(&a); finish_fixture(&b);
}
static void crossed_links(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&a, 1, &b); export_to(&b, 1, &a);
    sig_set_trap(a.value.actor[1], true);
    CHECK(sig_link_value(&a.value.g->vm, a.value.actor[1], pid(&a, &b, 1)));
    CHECK(sig_link_value(&b.value.g->vm, b.value.actor[1], pid(&b, &a, 1)));
    CHECK(deliver(&a, &b) == PEER_OK && deliver(&b, &a) == PEER_OK);
    CHECK(peer_dispatch_watches(a.dispatch) == 2 && peer_dispatch_watches(b.dispatch) == 2);
    uint8_t from[52]; address(&b, 1, from); b.capture = true;
    actor_exit(&b.value.g->vm, b.value.actor[1], R_KILLED, T_EMPTYSTR); b.value.actor[1] = NULL;
    CHECK(b.captured_n == 2);
    CHECK(peer_dispatch_receive(a.dispatch, a.routes[1], &b.captured[0]) == PEER_OK);
    CHECK(peer_dispatch_receive(a.dispatch, a.routes[1], &b.captured[1]) == PEER_STALE);
    CHECK(!peer_dispatch_watches(a.dispatch) && !(a.value.actor[1]->flags & AF_EXIT_PENDING));
    (void)notice(&a, 1, from, R_KILLED, false); CHECK(!a.value.actor[1]->mbox_head);
    finish_fixture(&a); finish_fixture(&b);
}
static void control_failure_and_session(ValueImage image) {
    DispatchFixture a, b, c; pair(&a, &b, image); init(&c, image, 3, 8); route(&a, 3); route(&c, 1);
    export_to(&b, 2, &a); export_to(&c, 2, &a);
    uint8_t bpid[52], cpid[52]; address(&b, 2, bpid); address(&c, 2, cpid);
    uint64_t serial = monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    uint64_t kept = monitor_actor(&a, &c, 2); CHECK(deliver(&a, &c) == PEER_OK);
    /* A lost Demonitor must close its session even though its local watch
     * was already removed. Other routes' pending/watch state stays intact. */
    CHECK(send_to(&a, 1, &b, 0, 100, T_TRUE, WIDE_CALL) == 0);
    PeerRouteToken old = a.routes[1]; a.reserve_error = PEER_FULL;
    sig_demonitor(&a.value.g->vm, a.value.actor[1], serial);
    CHECK(a.failures == 1 && !a.live[1] && peer_dispatch_watches(a.dispatch) == 1);
    term result; CHECK(msg_take_reply(&a.value.g->vm, a.value.actor[1], 100, &result) == 2);
    CHECK(!a.value.actor[1]->mbox_head && a.live[2]); a.reserve_error = PEER_OK;
    actor_exit(&c.value.g->vm, c.value.actor[2], R_NORMAL, T_EMPTYSTR); c.value.actor[2] = NULL;
    CHECK(deliver(&c, &a) == PEER_OK && notice(&a, 1, cpid, R_NORMAL, true) == kept);
    a.specs[1].connection++; a.specs[1].session = value_id(222); a.live[1] = true;
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_OK);
    uint64_t fresh = monitor_actor(&a, &b, 2);
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(peer_dispatch_receive(a.dispatch, old, &b.sent) == PEER_STALE);
    CHECK(deliver(&b, &a) == PEER_STALE && peer_dispatch_watches(a.dispatch) == 1);
    CHECK(peer_dispatch_route_down(a.dispatch, old) == PEER_STALE);
    CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    CHECK(notice(&a, 1, bpid, R_NO_CONNECTION, true) == fresh);
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}
static void kill_and_gone(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image);
    Vm *vm = &a.value.g->vm, *bvm = &b.value.g->vm; Actor *caller = a.value.actor[1], *target = b.value.actor[2];
    CHECK(sig_kill_value(vm, caller, pid(&a, &b, 2), R_KILLED));
    CHECK(deliver(&a, &b) == PEER_FORGED && !(target->flags & AF_EXIT_PENDING));
    /* A raw authenticated peer cannot bypass the export check by using
     * MONITOR/LINK controls instead of KILL. */
    a.sent.type = PEER_MONITOR; a.payload[16] = 1; memset(a.payload+24, 0, 8); a.payload[28] = 1;
    CHECK(deliver(&a, &b) == PEER_FORGED && !peer_dispatch_watches(b.dispatch));
    a.sent.type = PEER_LINK;
    CHECK(deliver(&a, &b) == PEER_FORGED && !peer_dispatch_watches(b.dispatch));
    export_to(&b, 2, &a); sig_set_trap(target, true);
    uint8_t from[52]; address(&a, 1, from);
    CHECK(sig_kill_value(vm, caller, pid(&a, &b, 2), UINT32_C(0x80000000)) && deliver(&a, &b) == PEER_OK);
    (void)notice(&b, 2, from, UINT32_C(0x80000000), false);
    sig_set_trap(target, false);
    CHECK(sig_kill_value(vm, caller, pid(&a, &b, 2), R_NORMAL) && deliver(&a, &b) == PEER_OK);
    CHECK(!(target->flags & AF_EXIT_PENDING) && !target->mbox_head);
    sig_set_trap(target, true);
    CHECK(sig_kill_value(vm, caller, pid(&a, &b, 2), R_KILLED) && deliver(&a, &b) == PEER_OK);
    uint32_t code; term func; CHECK(actor_exit_pending(target, &code, &func) && code == R_KILLED);
    CHECK(!target->mbox_head); actor_exit(bvm, target, R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    b.value.actor[2] = actor_new(bvm, 8192); CHECK(b.value.actor[2]); export_to(&b, 2, &a);
    CHECK(send_to(&a, 1, &b, 2, 77, T_TRUE, WIDE_CALL) == 0);
    actor_exit(bvm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(deliver(&a, &b) == PEER_STALE && b.sent.type == PEER_GONE && deliver(&b, &a) == PEER_OK);
    term result; CHECK(msg_take_reply(vm, caller, 77, &result) == 2 && !peer_dispatch_pending(a.dispatch));
    uint32_t sent = a.publishes; sig_set_trap(caller, true);
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 0)) && sent == a.publishes);
    address(&b, 0, from); (void)notice(&a, 1, from, R_NO_PROC, false);
    CHECK(sig_kill_value(vm, caller, pid(&a, &b, 0), R_KILLED) && sent == a.publishes);
    CHECK(!(b.value.actor[0]->flags & AF_EXIT_PENDING));
    uint8_t control[PEER_CONTROL_BYTES] = {0}; address(&a, 1, from); memcpy(control, from+44, 8);
    control[24] = R_KILLED;
    PeerFrame malicious = {.type = PEER_KILL, .source = a.domain.domain, .target = b.domain.domain,
        .source_boot = a.domain.generation, .target_boot = b.domain.generation,
        .payload = control, .payload_bytes = sizeof control};
    CHECK(peer_dispatch_receive(b.dispatch, b.routes[0], &malicious) == PEER_FORGED);
    malicious.type = PEER_LINK; control[16] = 1; control[24] = 0; control[28] = 1;
    CHECK(peer_dispatch_receive(b.dispatch, b.routes[0], &malicious) == PEER_OK);
    CHECK(b.sent.type == PEER_EXIT && b.payload[24] == R_NO_PROC && !b.payload[28]);
    CHECK(!peer_dispatch_watches(b.dispatch) && !(b.value.actor[0]->flags & AF_EXIT_PENDING));
    finish_fixture(&a); finish_fixture(&b);
}
static void malformed_and_width(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    a.value.g->vm.next_ref = UINT64_MAX;
    uint64_t serial = monitor_actor(&a, &b, 2); CHECK(serial == UINT64_MAX);
    uint8_t good[32]; memcpy(good, a.payload, sizeof good);
    for (unsigned i = 29; i < 32; i++) {
        a.payload[i] = 1; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); a.payload[i] = 0;
    }
    a.payload[28] = 0; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); memcpy(a.payload, good, sizeof good);
    a.payload[24] = 1; CHECK(deliver(&a, &b) == PEER_BAD_VALUE); memcpy(a.payload, good, sizeof good);
    CHECK(!peer_dispatch_watches(b.dispatch));
    CHECK(deliver(&a, &b) == PEER_OK && peer_dispatch_watches(b.dispatch) == 1);
    uint8_t from[52]; address(&b, 2, from);
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(deliver(&b, &a) == PEER_OK && notice(&a, 1, from, R_NORMAL, true) == UINT64_MAX);
    finish_fixture(&a); finish_fixture(&b);
    pair(&a, &b, image); CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    a.specs[1].ref_bits = 48; a.specs[1].connection++; a.specs[1].session = value_id(221);
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_PROFILE); /* no Ref48 downgrade */
    a.specs[1].ref_bits = 64;
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_OK);
    a.value.g->vm.next_ref = PEER_REF48_MAX+1; uint32_t why = 0; /* beyond 48 bits is fine on Ref64 */
    term mon = sig_monitor_value(&a.value.g->vm, a.value.actor[1], pid(&a, &b, 0), &why);
    CHECK(mon != T_NIL && peer_dispatch_watches(a.dispatch) == 1 && a.sent.type == PEER_MONITOR);
    CHECK(a.payload[22] == 1 && !a.payload[23]); /* serial 2^48 travels without truncation */
    finish_fixture(&a); finish_fixture(&b);
}
static void unlink_unready_and_link_oom(ValueImage image) {
    DispatchFixture a, b; pair(&a, &b, image); export_to(&b, 2, &a);
    Vm *vm = &a.value.g->vm; Actor *caller = a.value.actor[1];
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && deliver(&a, &b) == PEER_OK);
    a.live[1] = false; /* terminal event has not reached this VM yet */
    sig_unlink_value(vm, caller, pid(&a, &b, 2));
    CHECK(!peer_dispatch_watches(a.dispatch) && a.failures == 1);
    CHECK(!caller->mbox_head && !(caller->flags & AF_EXIT_PENDING) && !actor_extra_charged(caller));
    finish_fixture(&a); finish_fixture(&b);
    pair(&a, &b, image); export_to(&b, 2, &a); vm = &a.value.g->vm; caller = a.value.actor[1];
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && deliver(&a, &b) == PEER_OK);
    va_set_limit(vm, va_used_bytes(vm)); a.value.fail_alloc = true;
    CHECK(peer_dispatch_route_down(a.dispatch, a.routes[1]) == PEER_OK);
    uint32_t code; term func; CHECK(actor_exit_pending(caller, &code, &func) && code == R_NO_CONNECTION);
    CHECK(!peer_dispatch_watches(a.dispatch) && !actor_extra_charged(caller));
    a.value.fail_alloc = false; va_set_limit(vm, 0);
    finish_fixture(&a); finish_fixture(&b);
    pair(&a, &b, image); export_to(&b, 2, &a); vm = &a.value.g->vm; caller = a.value.actor[1];
    (void)monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    CHECK(sig_link_value(vm, caller, pid(&a, &b, 2)) && deliver(&a, &b) == PEER_OK);
    CHECK(!vm->runq_head); caller->state = A_WAITING; a.reserve_error = PEER_FULL;
    actor_free(vm, caller); a.value.actor[1] = NULL;
    CHECK(a.failures == 1 && !peer_dispatch_watches(a.dispatch) && !vm->runq_head);
    finish_fixture(&a); finish_fixture(&b);
}
static void failed_notice_fences_domains(ValueImage image) {
    DispatchFixture a, b, c; pair(&a, &b, image); init(&c, image, 3, 8); route(&a, 3); route(&c, 1);
    export_to(&b, 2, &a); export_to(&c, 2, &a);
    uint8_t bpid[52], cpid[52]; address(&b, 2, bpid); address(&c, 2, cpid);
    uint64_t first = monitor_actor(&a, &b, 2); CHECK(deliver(&a, &b) == PEER_OK);
    uint64_t third = monitor_actor(&a, &c, 2); CHECK(deliver(&a, &c) == PEER_OK);
    /* Two domains of B share an authenticated physical connection. A
     * failed control fences both, while another peer's route stays live. */
    a.specs[3] = a.specs[1]; a.specs[3].remote.domain = 99; a.specs[3].remote.generation++;
    a.live[3] = true;
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[3], &a.routes[3]) == PEER_OK);
    PeerActor remote = {a.specs[3].remote, 0}; uint8_t address2[52];
    CHECK(peer_actor_write(&remote, address2, sizeof address2) == PEER_OK);
    term p; CHECK(wide_new(&a.value.g->vm, a.value.actor[1], K_PID, address2, &p) == R_NORMAL);
    uint64_t second = monitor_pid(&a, p);
    CHECK(peer_dispatch_watches(a.dispatch) == 3);
    a.publish_error = PEER_NOMEM;
    /* A new Link's failed submit must also terminally complete its own
     * reserved Exit, in addition to the previously established monitors. */
    sig_set_trap(a.value.actor[1], true);
    CHECK(sig_link_value(&a.value.g->vm, a.value.actor[1], pid(&a, &b, 2)));
    CHECK(a.failures == 1 && !a.live[1] && !a.live[3] && a.live[2]);
    CHECK(peer_dispatch_watches(a.dispatch) == 1);
    bool exit = false, down1 = false, down2 = false;
    for (unsigned i = 0; i < 3; i++) {
        term t = take(&a, 1); Vm *vm = &a.value.g->vm; Actor *caller = a.value.actor[1];
        const uint32_t *o = obj_of(vm, caller, t); CHECK(o);
        if (o[1] == TYPE_EXITMSG) {
            CHECK(!exit); exit = true; (void)notice_value(&a, 1, t, bpid, R_NO_CONNECTION, false);
        } else {
            CHECK(o[1] == TYPE_DOWNMSG); uint64_t serial;
            CHECK(wide_ref_local(vm, caller, o[2], &serial));
            if (serial == first) { CHECK(!down1); down1 = true; }
            else { CHECK(serial == second && !down2); down2 = true; }
            CHECK(notice_value(&a, 1, t, serial == first ? bpid : address2, R_NO_CONNECTION, true) == serial);
        }
    }
    CHECK(exit && down1 && down2); /* no global ordering claim across domains */
    a.publish_error = PEER_OK;
    actor_exit(&c.value.g->vm, c.value.actor[2], R_NORMAL, T_EMPTYSTR); c.value.actor[2] = NULL;
    CHECK(deliver(&c, &a) == PEER_OK && notice(&a, 1, cpid, R_NORMAL, true) == third);
    /* Losing a target's Down publication closes its session; it cannot
     * silently forget the monitor while leaving the watcher waiting. */
    b.reserve_error = PEER_FULL;
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(b.failures == 1 && !peer_dispatch_watches(b.dispatch));
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}
int main(void) {
    ValueImage image = value_image();
    monitor_lifetime(image); monitor_order_and_cleanup(image); monitor_admission(image); link_replacement(image);
    crossed_links(image); control_failure_and_session(image); kill_and_gone(image); malformed_and_width(image);
    unlink_unready_and_link_oom(image); failed_notice_fences_domains(image);
    free(image.data); puts("peer remote Actor signals: 10 passed, 0 failed"); return 0;
}
