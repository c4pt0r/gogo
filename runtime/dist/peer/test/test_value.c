#include "value_fixture.h"
#include "../../../vm/timer.h"
#include "../../../vm/bytes.h"

/* Fixture object construction never allocates or moves an existing object.
 * The codec, message copying and the explicit GC below use the real VM. */
static term object(ValueFixture *f, uint32_t kind, const uint32_t *body, uint32_t count) {
    Actor *a = f->actor[1]; CHECK(count+1 < a->sp-a->hp);
    uint32_t off = a->hp; a->hp += count+1; a->mem[off] = hdr_make(count+1, kind);
    memcpy(a->mem+off+1, body, count*sizeof *body); return term_from_ref(off);
}
static term text(ValueFixture *f, const char *text) {
    uint32_t body[128] = {0}; size_t n = strlen(text); CHECK(n < sizeof body-4);
    body[0] = (uint32_t)n; memcpy(body+1, text, n); return object(f, K_STRING, body, 1+((uint32_t)n+3)/4);
}
static term slice(ValueFixture *f, const term *values, uint32_t n) {
    uint32_t body[128]; CHECK(n < 127); body[0] = n; memcpy(body+1, values, n*4);
    term array = object(f, K_ARRAY, body, n+1);
    uint32_t fields[] = {0, n, n, array}; return object(f, K_SLICE, fields, 4);
}
static uint32_t own_type(ValueFixture *f) {
    const Image *img = &f->g->vm.mods[0]->img;
    for (uint32_t row = img->n_reserved; row < img->n_types; row++) {
        const uint32_t *name = img->consts+img->types[row*2+1];
        if (name[1] == 6 && !memcmp(name+2, "Packet", 6)) {
            CHECK(image_type_nfields(img, row) == 3); return TYPE_OWN_BASE+row-img->n_reserved;
        }
    }
    CHECK(false); return 0;
}
static term packet(ValueFixture *f, term pid, term ref, term body) {
    uint32_t fields[] = {own_type(f), pid, ref, body}; return object(f, K_STRUCT, fields, 4);
}
static uint32_t encoded(ValueFixture *f, term t, uint8_t *data) {
    uint32_t n; CHECK(peer_value_encode(&f->codec, f->actor[1], t, data, 4096, &n) == PEER_OK); return n;
}
static term received(ValueFixture *f, const uint8_t *data, uint32_t n) {
    term t; CHECK(peer_value_receive(&f->codec, f->actor[1], data, n, 0) == PEER_OK);
    CHECK(msg_receive(&f->g->vm, f->actor[1], &t)); return t;
}
static unsigned active(ValueFixture *f) {
    unsigned count = 0; for (unsigned i = 0; i < 8; i++) count += f->proxies[i].active; return count;
}
static void pristine(ValueFixture *f) {
    CHECK(!f->registry.transaction && !active(f) && f->registry.origin_count == 0 && f->registry.next_export == 1);
    for (unsigned i = 0; i < 8; i++) CHECK(f->proxies[i].generation == 1 && !f->exports[i].local);
    CHECK(f->actor[1]->mbox_head == NULL);
}
static void primitive_roundtrips(ValueImage image) {
    ValueFixture a, b; value_fixture(&a, image, 1); value_fixture(&b, image, 2);
    term values[20] = {T_NIL, T_FALSE, T_TRUE, T_NILSLICE, T_ZEROPID, T_ZEROREF, T_EMPTYSTR, T_EMPTYBYTES,
        term_from_int(TERM_INT_MIN), term_from_int(TERM_INT_MAX), term_from_int(-1)};
    uint32_t i32 = 0x80000000, i64[] = {0, 0x80000000}, f32 = 0x7fc12345, f64[] = {0, 0x80000000};
    values[11] = object(&a, K_INT, &i32, 1); values[12] = object(&a, K_INT64, i64, 2);
    values[13] = object(&a, K_FLOAT, &f32, 1); values[14] = object(&a, K_FLOAT, f64, 2);
    values[15] = text(&a, "peer\nvalue"); values[16] = slice(&a, values, 11);
    uint32_t bytes[] = {4, 0x04030201}; term arr = object(&a, K_BYTEARR, bytes, 2);
    uint32_t sh[] = {1, 2, 3, arr}; values[17] = object(&a, K_SLICE, sh, 4);
    values[18] = object(&a, K_BYTES, bytes, 2);
    uint8_t *owned; values[19] = bytes_new(&a.g->vm, a.actor[1], 1024, &owned);
    CHECK(values[19] != T_NIL); memset(owned, 0x33, 1024);
    uint8_t first[4096], second[4096];
    term offheap_copy = T_NIL;
    for (unsigned i = 0; i < 20; i++) {
        uint32_t n = encoded(&a, values[i], first); term copy = received(&b, first, n);
        uint32_t m = encoded(&b, copy, second); CHECK(n == m && !memcmp(first, second, n));
        if (i == 19) { offheap_copy = copy; CHECK(!term_is_handle(copy)); }
    }
    a.codec.capabilities &= ~PEER_CAP_FLOAT; uint32_t n;
    CHECK(peer_value_encode(&a.codec, a.actor[1], values[13], first, sizeof first, &n) == PEER_CAPABILITY);
    b.codec.capabilities &= ~PEER_CAP_FLOAT; uint8_t fp[] = {0x13, 0, 0, 0, 0};
    CHECK(peer_value_receive(&b.codec, b.actor[1], fp, sizeof fp, 0) == PEER_CAPABILITY);
    bytes_release(&a.g->vm, a.actor[1], values[19]); value_finish(&a);
    const uint8_t *copy_data; uint32_t copy_size;
    CHECK(bytes_view(&b.g->vm, b.actor[1], offheap_copy, &copy_data, &copy_size) && copy_size == 1024);
    for (unsigned i = 0; i < copy_size; i++) CHECK(copy_data[i] == 0x33);
    value_finish(&b);
}
static void nested_pid_and_gc(ValueImage image) {
    ValueFixture a, b, c; value_fixture(&a, image, 1); value_fixture(&b, image, 2); value_fixture(&c, image, 3);
    term items[] = {a.actor[2]->id, T_ZEROPID, text(&a, "nested")};
    term value = packet(&a, a.actor[2]->id, T_ZEROREF, slice(&a, items, 3));
    uint8_t first[4096], second[4096]; uint32_t n = encoded(&a, value, first);
    term bp = received(&b, first, n); CHECK(active(&b) == 1); /* duplicate PID uses one slot */
    heap_gc_tight(&b.g->vm, b.actor[1], 0, &bp, 1);
    CHECK(encoded(&b, bp, second) == n && !memcmp(first, second, n));
    term cp = received(&c, second, n);
    CHECK(encoded(&c, cp, second) == n && !memcmp(first, second, n));
    term back = received(&a, second, n);
    const uint32_t *o = obj_of(&a.g->vm, a.actor[1], back); CHECK(o && o[2] == a.actor[2]->id && o[3] == T_ZEROREF);
    CHECK(!active(&a));
    /* The current sender cannot confer reachability to the original owner. */
    c.routes[0] = false;
    CHECK(peer_value_receive(&c.codec, c.actor[1], first, n, 0) == PEER_UNKNOWN_ROUTE);
    c.routes[0] = true;
    Peer128 old_session = value_id(100); CHECK(peer_registry_session_down(&b.registry, &old_session) == 1);
    uint32_t size;
    CHECK(peer_value_encode(&b.codec, b.actor[1], bp, second, sizeof second, &size) == PEER_STALE);
    value_finish(&a); value_finish(&b); value_finish(&c);
}
static void nested_refs_and_reply(ValueImage image) {
    ValueFixture a, b, c; value_fixture(&a, image, 1); value_fixture(&b, image, 2); value_fixture(&c, image, 3);
    term ref = heap_new_ref(&a.g->vm, a.actor[1], NULL); CHECK(ref != T_NIL);
    term value = packet(&a, a.actor[2]->id, ref, T_TRUE);
    uint8_t data[4096], next[4096]; uint32_t n = encoded(&a, value, data);
    term bp = received(&b, data, n);
    CHECK(b.registry.origin_count == 1 && b.origins[0].domain == 1);
    PeerRef extra = {value_domain(4), 9}; uint64_t compact;
    CHECK(peer_ref_import(&c.registry, &extra, &compact) == PEER_OK);
    CHECK(encoded(&b, bp, next) == n && !memcmp(data, next, n));
    term cp = received(&c, next, n); CHECK(c.registry.origin_count == 2);
    CHECK(encoded(&c, cp, next) == n && !memcmp(data, next, n));
    CHECK(peer_value_receive(&a.codec, a.actor[1], next, n, 0) == PEER_FORGED);
    CHECK(peer_value_receive(&a.codec, a.actor[1], next, n, 42) == PEER_FORGED);
    const uint8_t truth[] = {2}; term body;
    CHECK(peer_value_receive(&a.codec, a.actor[1], truth, 1, 42) == PEER_OK);
    CHECK(msg_take_reply(&a.g->vm, a.actor[1], 42, &body) == 1 && body == T_TRUE);
    CHECK(peer_value_receive(&a.codec, a.actor[1], truth, 1, PEER_REF48_MAX+1) == PEER_CAPABILITY);
    value_finish(&a); value_finish(&b); value_finish(&c);
}
static void rollback(ValueImage image) {
    ValueFixture a, b; value_fixture(&a, image, 1); value_fixture(&b, image, 2);
    term ref = heap_new_ref(&a.g->vm, a.actor[1], NULL); CHECK(ref != T_NIL);
    /* Exceed the VM's small-block cache to exercise the host allocation
     * failure and reentry guard, not merely a free-list hit. */
    char last[301]; memset(last, 'x', sizeof last-1); last[sizeof last-1] = 0;
    term value = packet(&a, a.actor[2]->id, ref, text(&a, last));
    uint8_t data[4096]; uint32_t n = encoded(&a, value, data);
    size_t before = b.allocated;
    for (uint32_t i = 0; i < n; i++) {
        CHECK(peer_value_receive(&b.codec, b.actor[1], data, i, 0) != PEER_OK);
        pristine(&b); CHECK(b.allocated == before);
    }
    data[n] = 0; CHECK(peer_value_receive(&b.codec, b.actor[1], data, n+1, 0) == PEER_BAD_VALUE); pristine(&b);
    b.g->vm.va.limit = b.g->vm.va.used;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_NOMEM); pristine(&b);
    b.g->vm.va.limit = 0;
    b.fail_alloc = true; b.reentry = true;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_NOMEM && b.saw_busy);
    b.fail_alloc = b.reentry = false; pristine(&b); CHECK(b.allocated == before);
    b.actor[1]->max_words = b.actor[1]->mem_words;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_QUOTA);
    CHECK(!(b.actor[1]->flags & AF_EXIT_PENDING)); pristine(&b); CHECK(b.allocated == before);
    b.actor[1]->max_words = 65535;
    (void)received(&b, data, n); CHECK(active(&b) == 1 && b.registry.origin_count == 1);
    value_finish(&a); value_finish(&b);
}
static void full_tables(ValueImage image) {
    ValueFixture a, b; value_fixture(&a, image, 1); value_fixture(&b, image, 2);
    term pids[] = {a.actor[1]->id, a.actor[2]->id}; term value = slice(&a, pids, 2);
    uint8_t data[4096]; uint32_t n = encoded(&a, value, data);
    b.registry.config.proxy_capacity = 1;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_FULL); pristine(&b);
    b.registry.config.proxy_capacity = 8;
    (void)received(&b, data, n); CHECK(active(&b) == 2);
    b.registry.config.origin_capacity = 1;
    data[0] = 8; data[1] = 2; data[2] = 13; data[55] = 13;
    PeerRef one = {value_domain(1), 3}, two = {value_domain(3), 7};
    CHECK(peer_ref_write(&one, data+3, 52) == PEER_OK); CHECK(peer_ref_write(&two, data+56, 52) == PEER_OK);
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, 108, 0) == PEER_FULL);
    CHECK(active(&b) == 2 && b.registry.origin_count == 0 && !b.registry.transaction);
    value_finish(&a); value_finish(&b);
}
static void encoder_rejection(ValueImage image) {
    ValueFixture a; value_fixture(&a, image, 1);
    uint32_t raw[] = {0, T_NIL}; term bad = object(&a, K_BUF, raw, 2);
    term fields[] = {a.actor[2]->id, bad}; term value = slice(&a, fields, 2);
    uint8_t data[4096]; memset(data, 0xa5, sizeof data); uint32_t n = 123;
    CHECK(peer_value_encode(&a.codec, a.actor[1], value, data, sizeof data, &n) == PEER_BAD_VALUE); pristine(&a);
    value = slice(&a, fields, 1);
    CHECK(peer_value_encode(&a.codec, a.actor[1], value, data, 1, &n) == PEER_SIZE); pristine(&a);
    for (unsigned i = 0; i < sizeof data; i++) CHECK(data[i] == 0xa5);
    CHECK(n == 123);
    uint32_t array_data[] = {1, T_NIL}; term array = object(&a, K_ARRAY, array_data, 2);
    uint32_t slice_data[] = {0, 1, 1, array}; term cycle = object(&a, K_SLICE, slice_data, 4);
    a.actor[1]->mem[term_ref_off(array)+2] = cycle;
    CHECK(peer_value_encode(&a.codec, a.actor[1], cycle, data, sizeof data, &n) == PEER_BAD_VALUE); pristine(&a);
    a.registry.next_export = UINT64_MAX;
    CHECK(peer_value_encode(&a.codec, a.actor[1], value, data, sizeof data, &n) == PEER_EXHAUSTED);
    a.registry.next_export = 1;
    uint32_t out;
    a.codec.ref_bits = 64; CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &out) == PEER_CAPABILITY);
    /* A compact VM bound to a wide session refuses both directions explicitly. */
    a.codec.ref_bits = 48; a.codec.capabilities |= PEER_CAP_WIDE | PEER_CAP_REF64;
    CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &out) == PEER_PROFILE);
    static const uint8_t yes[] = {2, 1};
    CHECK(peer_value_receive(&a.codec, a.actor[1], yes, sizeof yes, 0) == PEER_PROFILE && !a.actor[1]->mbox_head);
    a.codec.ref_bits = 64;
    CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &out) == PEER_PROFILE);
    a.codec.capabilities &= ~(PEER_CAP_WIDE | PEER_CAP_REF64);
    a.codec.ref_bits = 48; a.g->vm.next_ref = PEER_REF48_MAX+2;
    CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &out) == PEER_EXHAUSTED);
    value_finish(&a);
}
static void malformed_and_types(ValueImage image) {
    ValueFixture a, b; value_fixture(&a, image, 1); value_fixture(&b, image, 2);
    static const uint8_t malformed[][12] = {
        {3, 0x80, 0}, {3, 0xff, 0xff, 0xff, 0xff, 0x10}, {4, 0x80, 0},
        {5, 0xff, 0xff, 0xff, 0xff, 0x0f}, {8, 0xff, 0xff, 0xff, 0xff, 0x0f},
        {10, TYPE_REQUEST, 2}, {0x11, 0, 0}, {255}
    };
    for (unsigned i = 0; i < sizeof malformed/sizeof *malformed; i++) {
        CHECK(peer_value_receive(&b.codec, b.actor[1], malformed[i], sizeof malformed[i], 0) != PEER_OK); pristine(&b);
    }
    uint8_t deep[64]; for (unsigned i = 0; i < 20; i++) { deep[i*2] = 8; deep[i*2+1] = 1; } deep[40] = 0;
    CHECK(peer_value_receive(&b.codec, b.actor[1], deep, 41, 0) == PEER_BAD_VALUE); pristine(&b);
    term value = packet(&a, a.actor[2]->id, T_ZEROREF, T_TRUE); uint8_t data[4096]; uint32_t n = encoded(&a, value, data);
    CHECK(data[0] == 0x12); data[1] ^= 1;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_BAD_VALUE); pristine(&b);
    data[1] ^= 1;
    Image *img = &b.g->vm.mods[0]->img; uint32_t row = image_type_row(img, own_type(&b));
    uint32_t *types = (uint32_t *)(uintptr_t)img->types; types[row*2] |= STRUCT_MUT;
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_BAD_VALUE); pristine(&b);
    types[row*2] &= ~STRUCT_MUT;
    uint32_t *constants = (uint32_t *)(uintptr_t)img->consts;
    uint32_t offset = types[row*2+1], header = constants[offset];
    constants[offset] = hdr_make(hdr_words(header)-1, K_STRING); /* old image without shape metadata */
    CHECK(peer_value_receive(&b.codec, b.actor[1], data, n, 0) == PEER_BAD_VALUE); pristine(&b);
    constants[offset] = header;
    (void)received(&b, data, n);
    value_finish(&a); value_finish(&b);
}
static void lifetime_exports(ValueImage image) {
    ValueFixture a; value_fixture(&a, image, 1); Vm *vm = &a.g->vm;
    PeerActor old, fresh, door; uint32_t local;
    CHECK(peer_actor_export(&a.registry, a.actor[2]->id, &old) == PEER_OK);
    term original = a.actor[2]->id;
    /* A complete compact local generation wrap cannot resurrect a wire ID.
     * Wire IDs remain monotonic even when the raw local term aliases again. */
    for (unsigned i = 0; i < 4096; i++) {
        actor_exit(vm, a.actor[2], R_NORMAL, T_EMPTYSTR);
        a.actor[2] = actor_new(vm, 32); CHECK(a.actor[2]);
        CHECK(peer_actor_import(&a.registry, &old, &local) == PEER_STALE);
        CHECK(peer_actor_export(&a.registry, a.actor[2]->id, &fresh) == PEER_OK);
        CHECK(fresh.actor > old.actor);
    }
    CHECK(a.actor[2]->id == original);
    CHECK(peer_actor_export(&a.registry, a.actor[0]->id, &door) == PEER_OK && door.actor == 0);
    original = a.actor[0]->id;
    /* Slot zero skips generation zero: its cycle is 4095 generations. */
    for (unsigned i = 0; i < 4095; i++) {
        actor_exit(vm, a.actor[0], R_NORMAL, T_EMPTYSTR);
        a.actor[0] = actor_new(vm, 32); CHECK(a.actor[0]);
        CHECK(peer_actor_import(&a.registry, &door, &local) == PEER_STALE);
    }
    CHECK(a.actor[0]->id == original && a.registry.config.door == T_ZEROPID);
    CHECK(peer_actor_export(&a.registry, original, &fresh) == PEER_OK && fresh.actor != 0);
    /* Also covers the low-level release path used for failed spawns. */
    actor_free(vm, a.actor[0]); a.actor[0] = NULL;
    CHECK(peer_actor_import(&a.registry, &fresh, &local) == PEER_STALE);
    value_finish(&a);
}
static void lifetime_refs(ValueImage image) {
    ValueFixture a; value_fixture(&a, image, 1); Vm *vm = &a.g->vm; Actor *actor = a.actor[1];
    vm->next_ref = PEER_REF48_MAX;
    uint32_t why;
    term last = heap_new_ref(vm, actor, &why); CHECK(last != T_NIL);
    const uint32_t *obj = obj_of(vm, actor, last); CHECK(obj && hdr_kind(obj[0]) == K_REF);
    CHECK(((uint64_t)obj[1] | (uint64_t)obj[2] << 32) == PEER_REF48_MAX);
    uint32_t hp = actor->hp;
    CHECK(heap_new_ref(vm, actor, &why) == T_NIL && why == R_SYSTEM_LIMIT);
    CHECK(actor->hp == hp && vm->next_ref == PEER_REF48_MAX+1);
    CHECK(sig_monitor(vm, actor, a.actor[2]->id, &why) == T_NIL && why == R_SYSTEM_LIMIT);
    uint32_t charged = actor_charged_words(actor);
    CHECK(timer_add_send(vm, actor, 123, a.actor[2]->id, T_TRUE, &why) == T_NIL && why == R_SYSTEM_LIMIT);
    CHECK(!timer_pending(vm) && actor_charged_words(actor) == charged && !actor->mbox_head);
    CHECK(vm->next_ref == PEER_REF48_MAX+1);
    PeerRef remote = {value_domain(2), 77}, expanded; uint64_t before, after;
    CHECK(peer_ref_import(&a.registry, &remote, &before) == PEER_OK);
    PeerActor id = {value_domain(2), 100}; uint32_t proxy;
    CHECK(peer_actor_import(&a.registry, &id, &proxy) == PEER_OK);
    Peer128 session = value_id(101);
    CHECK(peer_registry_session_down(&a.registry, &session) == 1);
    a.routes[1] = false;
    CHECK(peer_ref_export(&a.registry, before, &expanded) == PEER_OK);
    CHECK(peer_domain_equal(&expanded.domain, &remote.domain) && expanded.serial == remote.serial);
    a.routes[1] = true;
    CHECK(peer_ref_import(&a.registry, &remote, &after) == PEER_OK && after == before);
    CHECK(a.registry.origin_count == 1 && peer_vm_matches(vm, &a.registry));
    uint8_t data[4096]; uint32_t n;
    CHECK(peer_value_encode(&a.codec, actor, last, data, sizeof data, &n) == PEER_OK);
    CHECK(vm->next_ref == PEER_REF48_MAX+1); /* no reset on disconnect */
    value_finish(&a);
}
static void lifetime_binding(ValueImage image) {
    ValueFixture a; value_fixture_init(&a, image, 1, false); Vm *vm = &a.g->vm;
    uint8_t data[4096]; uint32_t n;
    CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &n) == PEER_INVALID);
    vm->next_ref = PEER_REF48_MAX+2;
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_EXHAUSTED && !vm->identity);
    vm->next_ref = 0;
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_EXHAUSTED && !vm->identity);
    vm->next_ref = 1;
    const VmDist v1 = {0}; vm->dist = &v1;
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_BUSY && !vm->identity); vm->dist = NULL;
    a.registry.config.local_slots--;
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_INVALID && !vm->identity);
    a.registry.config.local_slots++;
    PeerTransaction txn; CHECK(peer_transaction_begin(&a.registry, &txn) == PEER_OK);
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_BUSY && !vm->identity);
    peer_transaction_abort(&txn);
    CHECK(peer_vm_attach(&a.binding, vm, &a.registry) == PEER_OK);
    PeerVm second;
    CHECK(peer_vm_attach(&second, vm, &a.registry) == PEER_BUSY);
    CHECK(peer_vm_matches(vm, &a.registry));
    CHECK(vm_set_max_ports(vm, vm->port_max+1) == -1);
    CHECK(vm_set_max_ports(vm, vm->port_max) == 0);
    CHECK(peer_value_encode(&a.codec, a.actor[1], T_TRUE, data, sizeof data, &n) == PEER_OK);
    value_finish(&a);
}
int main(void) {
    ValueImage image = value_image();
    primitive_roundtrips(image); nested_pid_and_gc(image); nested_refs_and_reply(image);
    rollback(image); full_tables(image); encoder_rejection(image); malformed_and_types(image);
    lifetime_exports(image); lifetime_refs(image); lifetime_binding(image);
    free(image.data); puts("peer v2 VM values: 10 passed, 0 failed"); return 0;
}
