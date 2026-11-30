#include "wide_value_fixture.h"

static term object(WideValueFixture *f, uint32_t kind, const uint32_t *body, uint32_t count) {
    Actor *a = f->value.actor[1]; CHECK(count+1 < a->sp-a->hp);
    uint32_t off = a->hp; a->hp += count+1; a->mem[off] = hdr_make(count+1, kind);
    memcpy(a->mem+off+1, body, count*sizeof *body); return term_from_ref(off);
}
static term slice(WideValueFixture *f, const term *items, uint32_t n) {
    uint32_t body[128]; CHECK(n < 127); body[0] = n; memcpy(body+1, items, n*4);
    term array = object(f, K_ARRAY, body, n+1);
    uint32_t fields[] = {0, n, n, array}; return object(f, K_SLICE, fields, 4);
}
static void actor_wire(PeerDomain domain, uint64_t serial, uint8_t out[53]) {
    PeerActor actor = {domain, serial}; out[0] = 11; CHECK(peer_actor_write(&actor, out+1, 52) == PEER_OK);
}
static void ref_wire(PeerDomain domain, uint64_t serial, uint8_t out[53]) {
    PeerRef ref = {domain, serial}; out[0] = 13; CHECK(peer_ref_write(&ref, out+1, 52) == PEER_OK);
}
static void no_delivery(WideValueFixture *f, uint32_t admitted) {
    wv_idle(f); CHECK(f->admitted == admitted && !f->value.actor[1]->mbox_head);
    CHECK(!(f->value.actor[1]->flags & AF_EXIT_PENDING));
}
static void pid_lifecycle(ValueImage image) {
    WideValueFixture a, b, c; wv_init(&a, image, 1); wv_init(&b, image, 2); wv_init(&c, image, 3);
    Vm *vm = &a.value.g->vm; CHECK(wide_bind_door(vm, a.value.actor[0]) == GOGO_OK);
    uint8_t first[4096], next[4096]; term pid = wv_pid(&a, 2);
    CHECK(wv_encode(&a, pid, first) == 53);
    term bp = wv_receive(&b, first, 53); heap_gc_tight(&b.value.g->vm, b.value.actor[1], 0, &bp, 1);
    CHECK(wv_encode(&b, bp, next) == 53 && !memcmp(first, next, 53));
    term cp = wv_receive(&c, next, 53); CHECK(wv_encode(&c, cp, next) == 53 && !memcmp(first, next, 53));
    term back = wv_receive(&a, next, 53); wv_check(&a, back, K_PID, first+1);
    CHECK(wide_actor_value(vm, a.value.actor[1], back) == a.value.actor[2]);
    /* Returning a local address still passes through the permission policy. */
    a.deny = true;
    CHECK(peer_value_receive(&a.value.codec, a.value.actor[1], next, 53, 0) == PEER_AUTH);
    a.deny = false;
    b.enabled[0] = false; uint32_t n;
    CHECK(peer_value_encode(&b.value.codec, b.value.actor[1], bp, next, sizeof next, &n) == PEER_UNKNOWN_ROUTE);
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], first, 53, 0) == PEER_UNKNOWN_ROUTE);
    b.enabled[0] = true;
    /* A new domain boot cannot admit the old address just because its
     * stable peer/domain ID still matches. */
    b.routes[0].generation++;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], first, 53, 0) == PEER_UNKNOWN_ROUTE);
    b.routes[0] = value_domain(1);
    term original = a.value.actor[2]->id;
    for (unsigned i = 0; i < 4096; i++) {
        actor_exit(vm, a.value.actor[2], R_NORMAL, T_EMPTYSTR);
        a.value.actor[2] = actor_new(vm, 32); CHECK(a.value.actor[2]);
        CHECK(peer_value_receive(&a.value.codec, a.value.actor[1], first, 53, 0) == PEER_STALE);
    }
    CHECK(a.value.actor[2]->id == original);
    CHECK(peer_value_encode(&a.value.codec, a.value.actor[1], back, next, sizeof next, &n) == PEER_STALE);
    CHECK(wv_encode(&a, wv_pid(&a, 2), next) == 53 && memcmp(first, next, 53));
    CHECK(wv_encode(&a, wv_pid(&a, 0), next) == 53);
    for (unsigned i = 45; i < 53; i++) CHECK(next[i] == 0);
    (void)wv_receive(&a, next, 53); (void)wv_receive(&b, next, 53);
    actor_exit(vm, a.value.actor[0], R_NORMAL, T_EMPTYSTR); a.value.actor[0] = NULL;
    CHECK(peer_value_receive(&a.value.codec, a.value.actor[1], next, 53, 0) == PEER_STALE);
    wv_finish(&a); wv_finish(&b); wv_finish(&c);
}
static void ref64_and_reply(ValueImage image) {
    WideValueFixture a, b, c; wv_init(&a, image, 1); wv_init(&b, image, 2); wv_init(&c, image, 3);
    Vm *vm = &a.value.g->vm; Actor *owner = a.value.actor[1]; vm->next_ref = UINT64_MAX;
    term ref = wide_ref_new(vm, owner, NULL); CHECK(ref != T_NIL && vm->next_ref == 0);
    uint8_t data[4096], next[4096]; CHECK(wv_encode(&a, ref, data) == 53);
    for (unsigned i = 45; i < 53; i++) CHECK(data[i] == 255);
    term value = wv_receive(&b, data, 53); wv_check(&b, value, K_WIDE_REF, data+1);
    CHECK(wv_encode(&b, value, next) == 53 && !memcmp(next, data, 53));
    value = wv_receive(&c, next, 53); CHECK(wv_encode(&c, value, next) == 53 && !memcmp(next, data, 53));
    CHECK(b.value.g->vm.next_ref == 1 && c.value.g->vm.next_ref == 1);
    CHECK(peer_value_receive(&a.value.codec, owner, data, 53, 0) == PEER_FORGED);
    CHECK(peer_value_receive(&a.value.codec, owner, data, 53, UINT64_MAX) == PEER_FORGED);
    /* The outer serial is dispatcher authorization, never a Ref payload. */
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, 53, UINT64_MAX) == PEER_OK);
    heap_gc_tight(&b.value.g->vm, b.value.actor[1], 0, NULL, 0);
    CHECK(msg_take_reply(&b.value.g->vm, b.value.actor[1], UINT64_MAX, &value) == 1);
    heap_gc_tight(&b.value.g->vm, b.value.actor[1], 0, &value, 1); wv_check(&b, value, K_WIDE_REF, data+1);
    const uint8_t truth[] = {2};
    CHECK(peer_value_receive(&a.value.codec, owner, truth, 1, UINT64_MAX) == PEER_OK);
    CHECK(msg_take_reply(vm, owner, UINT64_MAX, &value) == 1 && value == T_TRUE);
    a.value.codec.ref_bits = b.value.codec.ref_bits = 48; uint32_t n = 17;
    CHECK(peer_value_encode(&a.value.codec, owner, ref, next, sizeof next, &n) == PEER_CAPABILITY && n == 17);
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, 53, 0) == PEER_CAPABILITY);
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], truth, 1, UINT64_MAX) == PEER_CAPABILITY);
    ref_wire(a.self, PEER_REF48_MAX, data); value = wv_receive(&b, data, 53);
    CHECK(wv_encode(&b, value, next) == 53 && !memcmp(next, data, 53));
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], truth, 1, PEER_REF48_MAX) == PEER_OK);
    CHECK(msg_take_reply(&b.value.g->vm, b.value.actor[1], PEER_REF48_MAX, &value) == 1 && value == T_TRUE);
    wv_finish(&a); wv_finish(&b); wv_finish(&c);
}
static void structured_and_gc(ValueImage image) {
    WideValueFixture a, b; wv_init(&a, image, 1); wv_init(&b, image, 2);
    uint32_t type = 0; const Image *img = &a.value.g->vm.mods[0]->img;
    for (uint32_t row = img->n_reserved; row < img->n_types; row++) {
        const uint32_t *name = img->consts+img->types[row*2+1];
        if (name[1] == 6 && !memcmp(name+2, "Packet", 6)) type = TYPE_OWN_BASE+row-img->n_reserved;
    }
    CHECK(type); term pid = wv_pid(&a, 2); uint8_t id[53]; ref_wire(a.self, UINT64_MAX, id);
    term ref = wv_new(&a, K_WIDE_REF, id+1);
    uint32_t fp[] = {0, 0x80000000}, string[] = {4, 0x72656570};
    term items[] = {pid, ref, T_ZEROPID, T_ZEROREF, object(&a, K_FLOAT, fp, 2), object(&a, K_STRING, string, 2)};
    uint32_t fields[] = {type, pid, ref, slice(&a, items, 6)}; term packet = object(&a, K_STRUCT, fields, 4);
    uint8_t first[4096], second[4096]; uint32_t n = wv_encode(&a, packet, first);
    CHECK(first[0] == 0x12 && a.checks == 2 && a.admitted == 2);
    term value = wv_receive(&b, first, n); CHECK(b.checks == 2 && b.admitted == 2);
    heap_gc_tight(&b.value.g->vm, b.value.actor[1], 0, &value, 1);
    wv_finish(&a); /* forwarding cannot depend on the source's heap/module */
    CHECK(wv_encode(&b, value, second) == n && !memcmp(first, second, n));
    const uint32_t *o = obj_of(&b.value.g->vm, b.value.actor[1], value); CHECK(o && o[1] == type);
    wv_check(&b, o[3], K_WIDE_REF, id+1);
    /* Shape failures never admit nested addresses. */
    uint32_t admitted = b.admitted, checks = b.checks; first[1] ^= 1;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], first, n, 0) == PEER_BAD_VALUE);
    no_delivery(&b, admitted); CHECK(b.checks == checks);
    first[1] ^= 1; b.value.codec.capabilities &= ~PEER_CAP_FLOAT;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], first, n, 0) == PEER_CAPABILITY);
    no_delivery(&b, admitted); CHECK(b.checks == checks+2); wv_finish(&b);
}
static void rollback_and_reentry(ValueImage image) {
    WideValueFixture a, b; wv_init(&a, image, 1); wv_init(&b, image, 2);
    term pid = wv_pid(&a, 2); term items[] = {pid, pid}; term value = slice(&a, items, 2);
    uint8_t data[4096], out[4096]; uint32_t n = wv_encode(&a, value, data); CHECK(a.checks == 1);
    for (uint32_t i = 1; i < n; i++) {
        CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, i, 0) != PEER_OK); no_delivery(&b, 0);
    }
    data[n] = 0;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n+1, 0) == PEER_BAD_VALUE); no_delivery(&b, 0);
    uint32_t save = data[n-53]; data[n-53] = 255;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n, 0) == PEER_BAD_VALUE); no_delivery(&b, 0);
    data[n-53] = (uint8_t)save;
    Vm *vm = &b.value.g->vm; size_t old_limit = vm->va.limit; va_set_limit(vm, vm->va.used);
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n, 0) == PEER_NOMEM); no_delivery(&b, 0);
    va_set_limit(vm, old_limit);
    uint32_t max = b.value.actor[1]->max_words; b.value.actor[1]->max_words = b.value.actor[1]->mem_words;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n, 0) == PEER_QUOTA); no_delivery(&b, 0);
    b.value.actor[1]->max_words = max; b.deny = true;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n, 0) == PEER_AUTH); no_delivery(&b, 0);
    b.deny = false; b.reenter = true; b.fail_begin = true; uint32_t ends = b.aborts+b.commits;
    CHECK(peer_value_receive(&b.value.codec, b.value.actor[1], data, n, 0) == PEER_FULL);
    no_delivery(&b, 0); CHECK(b.aborts+b.commits == ends && b.busy == 1);
    b.fail_begin = false; (void)wv_receive(&b, data, n);
    CHECK(b.admitted == 1 && b.busy == 4); /* begin, one identity, finish */
    a.reenter = true; memset(out, 0xa5, sizeof out); uint32_t written = 123;
    CHECK(peer_value_encode(&a.value.codec, a.value.actor[1], value, out, 1, &written) == PEER_SIZE);
    CHECK(written == 123 && a.admitted == 1 && a.busy == 3); wv_idle(&a);
    for (unsigned i = 0; i < sizeof out; i++) CHECK(out[i] == 0xa5);
    CHECK(wv_encode(&a, value, out) == n && a.admitted == 2 && a.busy == 6);
    wv_finish(&a); wv_finish(&b);
}
static void profile_boundaries(ValueImage image) {
    WideValueFixture f; wv_init(&f, image, 1); PeerCodec *c = &f.value.codec; Actor *a = f.value.actor[1];
    uint8_t data[4096]; uint32_t n = 0; PeerCodec saved = *c;
    c->policy = NULL; CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_INVALID); *c = saved;
    f.policy.identity = NULL; CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_INVALID);
    f.policy.identity = wv_identity; c->registry = &f.value.registry;
    CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_INVALID); *c = saved;
    c->capabilities &= ~PEER_CAP_REF64;
    CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_CAPABILITY); *c = saved;
    c->ref_bits = 32; CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_CAPABILITY); *c = saved;
    c->capabilities &= ~PEER_CAP_IDENTITY;
    CHECK(peer_value_encode(c, a, T_TRUE, data, sizeof data, &n) == PEER_CAPABILITY); *c = saved;
    CHECK(peer_value_encode(c, a, a->id, data, sizeof data, &n) == PEER_BAD_VALUE);
    uint32_t compact_ref[] = {1, 0}; term ref = object(&f, K_REF, compact_ref, 2);
    CHECK(peer_value_encode(c, a, ref, data, sizeof data, &n) == PEER_BAD_VALUE);
    actor_wire(value_domain(2), 1, data); term port = wv_new(&f, K_PORT_PID, data+1);
    CHECK(peer_value_encode(c, a, port, data, sizeof data, &n) == PEER_BAD_VALUE);
    CHECK(wv_encode(&f, T_ZEROPID, data) == 1 && data[0] == 12 && wv_receive(&f, data, 1) == T_ZEROPID);
    CHECK(wv_encode(&f, T_ZEROREF, data) == 1 && data[0] == 14 && wv_receive(&f, data, 1) == T_ZEROREF);
    actor_wire(value_domain(2), 1, data); memset(data+1, 0, 16);
    CHECK(peer_value_receive(c, a, data, 53, 0) == PEER_BAD_VALUE);
    ref_wire(value_domain(2), 1, data); memset(data+45, 0, 8);
    CHECK(peer_value_receive(c, a, data, 53, 0) == PEER_BAD_VALUE);
    CHECK(!f.checks); wv_finish(&f);
}
static void compact_interop(ValueImage image) {
    ValueFixture compact, third; value_fixture(&compact, image, 1); value_fixture(&third, image, 3);
    WideValueFixture wide; wv_init(&wide, image, 2); wide.value.codec.ref_bits = 48;
    uint8_t data[4096], next[4096]; uint32_t n;
    CHECK(peer_value_encode(&compact.codec, compact.actor[1], compact.actor[2]->id, data, sizeof data, &n) == PEER_OK);
    term pid = wv_receive(&wide, data, n); CHECK(wv_encode(&wide, pid, next) == n && !memcmp(data, next, n));
    term value; CHECK(peer_value_receive(&compact.codec, compact.actor[1], next, n, 0) == PEER_OK);
    CHECK(msg_receive(&compact.g->vm, compact.actor[1], &value) && value == compact.actor[2]->id);
    CHECK(wv_encode(&wide, wv_pid(&wide, 2), data) == 53);
    CHECK(peer_value_receive(&compact.codec, compact.actor[1], data, 53, 0) == PEER_OK);
    CHECK(msg_receive(&compact.g->vm, compact.actor[1], &value) && term_is_pid(value));
    CHECK(peer_value_encode(&compact.codec, compact.actor[1], value, next, sizeof next, &n) == PEER_OK);
    CHECK(n == 53 && !memcmp(data, next, n)); pid = wv_receive(&wide, next, n);
    CHECK(wide_actor_value(&wide.value.g->vm, wide.value.actor[1], pid) == wide.value.actor[2]);
    compact.g->vm.next_ref = PEER_REF48_MAX;
    term ref = heap_new_ref(&compact.g->vm, compact.actor[1], NULL); CHECK(ref != T_NIL);
    CHECK(peer_value_encode(&compact.codec, compact.actor[1], ref, data, sizeof data, &n) == PEER_OK);
    value = wv_receive(&wide, data, n); CHECK(wv_encode(&wide, value, next) == n && !memcmp(data, next, n));
    CHECK(peer_value_receive(&third.codec, third.actor[1], next, n, 0) == PEER_OK);
    CHECK(msg_receive(&third.g->vm, third.actor[1], &value));
    CHECK(peer_value_encode(&third.codec, third.actor[1], value, next, sizeof next, &n) == PEER_OK && !memcmp(data, next, n));
    CHECK(peer_value_receive(&compact.codec, compact.actor[1], next, n, 0) == PEER_FORGED);
    CHECK(wide.value.g->vm.next_ref == 1); wv_finish(&wide); value_finish(&compact); value_finish(&third);
}
static void frame_budget(ValueImage image) {
    WideValueFixture f; wv_init(&f, image, 2);
    uint8_t data[4096], next[4096]; term items[78];
    for (uint32_t i = 0; i < 78; i++) {
        actor_wire(value_domain(1), i+1, data); items[i] = wv_new(&f, K_PID, data+1);
    }
    term value = slice(&f, items, 77); uint32_t n = wv_encode(&f, value, data);
    CHECK(n == 77*53+2 && f.checks == 77 && f.admitted == 77);
    term copy = wv_receive(&f, data, n); CHECK(f.checks == 154 && f.admitted == 154);
    CHECK(wv_encode(&f, copy, next) == n && !memcmp(data, next, n));
    /* The application must subtract operation fields/MAC/header from its
     * actual frame budget; the codec enforces that smaller limit. */
    uint32_t admitted = f.admitted, written = 27; f.value.codec.max_value_bytes = n-1;
    memset(next, 0xa5, sizeof next);
    CHECK(peer_value_encode(&f.value.codec, f.value.actor[1], value, next, sizeof next, &written) == PEER_SIZE);
    CHECK(written == 27); for (unsigned i = 0; i < sizeof next; i++) CHECK(next[i] == 0xa5);
    CHECK(peer_value_receive(&f.value.codec, f.value.actor[1], data, n, 0) == PEER_SIZE); no_delivery(&f, admitted);
    f.value.codec.max_value_bytes = 4096;
    value = slice(&f, items, 78);
    CHECK(peer_value_encode(&f.value.codec, f.value.actor[1], value, next, sizeof next, &written) == PEER_SIZE);
    no_delivery(&f, admitted);
    /* PID and Ref with identical address bytes require separate policy
     * checks: they have different authority and routing semantics. */
    actor_wire(value_domain(1), 42, data);
    term pair[] = {wv_new(&f, K_PID, data+1), wv_new(&f, K_WIDE_REF, data+1)};
    uint32_t checks = f.checks; value = slice(&f, pair, 2); n = wv_encode(&f, value, data);
    CHECK(f.checks == checks+2); (void)wv_receive(&f, data, n); CHECK(f.checks == checks+4);
    wv_finish(&f);
}
static void capacity(ValueImage image) {
    WideValueFixture f; wv_init(&f, image, 2); Vm *vm = &f.value.g->vm; Actor *a = f.value.actor[1];
    a->max_words = 2u*1024*1024; CHECK(heap_push_frame(vm, a, 1, -1));
    const uint32_t counts[] = {5000, 65537};
    uint8_t data[53], next[4096];
    for (unsigned pass = 0; pass < 2; pass++) {
        uint32_t count = counts[pass]; a->mem[a->fp] = T_NIL; heap_gc_tight(vm, a, 0, NULL, 0);
        uint32_t off = heap_alloc(vm, a, count+2, NULL, 0); CHECK(off != UINT32_MAX);
        a->mem[off] = hdr_make(count+2, K_ARRAY); a->mem[off+1] = count;
        for (uint32_t i = 0; i < count; i++) a->mem[off+2+i] = T_NIL;
        a->mem[a->fp] = term_from_ref(off);
        for (uint32_t i = 0; i < count; i++) {
            PeerDomain domain = value_domain(1); domain.domain = i;
            if (pass) ref_wire(domain, UINT64_MAX-i, data);
            else actor_wire(value_domain(1), i+1, data);
            term value = wv_receive(&f, data, sizeof data);
            off = term_ref_off(a->mem[a->fp]); a->mem[off+2+i] = value;
        }
        heap_gc_tight(vm, a, 0, NULL, 0); CHECK(a->hp == count*(WIDE_ID_WORDS+1)+2);
        const uint32_t *array = obj_of(vm, a, a->mem[a->fp]);
        for (uint32_t i = 0; i < count; i++) {
            PeerDomain domain = value_domain(1); domain.domain = i;
            if (pass) ref_wire(domain, UINT64_MAX-i, data);
            else actor_wire(value_domain(1), i+1, data);
            wv_check(&f, array[i+2], pass ? K_WIDE_REF : K_PID, data+1);
            CHECK(wv_encode(&f, array[i+2], next) == sizeof data && !memcmp(next, data, sizeof data));
        }
        CHECK(vm->next_ref == 1 && f.value.codec.registry == NULL);
    }
    CHECK(f.admitted == 2*(5000+65537)); wv_finish(&f);
}
int main(void) {
    ValueImage image = value_image();
    pid_lifecycle(image); ref64_and_reply(image); structured_and_gc(image); rollback_and_reentry(image);
    profile_boundaries(image); compact_interop(image); frame_budget(image); capacity(image); free(image.data);
    puts("peer v2 wide VM codec: 8 passed, 0 failed"); return 0;
}
