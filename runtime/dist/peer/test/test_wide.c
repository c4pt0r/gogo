#include "value_fixture.h"
#include "../../../vm/wide.h"
#include "../../../vm/strs.h"
#include "../../../vm/interp.h"
#include "../../../vm/out.h"
#include "../../../vm/bytes.h"
#include "../../../vm/timer.h"
#include "../../../stream/stream.h"
#include "../../../embed/inbox.h"
#include "../../../gpio/gpio.h"
#include "../../../include/gogo_errors.h"

#if !GOGO_WIDE_IDENTITY
#error "this test requires wide value kernels"
#endif

static ValueImage program(const uint32_t *code, uint32_t n, uint32_t regs) {
    uint32_t *w = calloc(19+n, 4); CHECK(w);
    w[0] = IMAGE_MAGIC; w[1] = IMAGE_VERSION; w[2] = 1;
    w[4] = 3; w[5] = n; w[9] = regs << 16;
    w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(w+13, "main", 4);
    memcpy(w+14, code, n*4); w[14+n] = 1; /* constant object-start map */
    w[16+n] = 1; /* one main export; offsets/function zero */
    return (ValueImage){w, (19+n)*4};
}
static void number(uint8_t *p, uint64_t n, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) { p[i] = (uint8_t)n; n >>= 8; }
}
static void identity(uint8_t id[WIDE_ID_BYTES], uint64_t generation, uint64_t serial) {
    memset(id, 0xa5, WIDE_ID_BYTES);
    /* If raw payload were scanned as terms, these would be out-of-bounds
     * heap refs and Bytes handles. All identity bytes must stay opaque. */
    number(id, 0xfffffffcu, 4); number(id+4, 0xfffffffeu, 4);
    number(id+32, UINT32_MAX, 4); number(id+36, generation, 8); number(id+44, serial, 8);
}
static term make(ValueFixture *f, Actor *a, uint32_t kind, const uint8_t *id) {
    term out = T_NIL; CHECK(wide_new(&f->g->vm, a, kind, id, &out) == R_NORMAL); return out;
}
static void check_value(const Vm *vm, const Actor *a, term t, uint32_t kind, const uint8_t *id) {
    const uint32_t *o = obj_of(vm, a, t); CHECK(o && hdr_kind(o[0]) == kind);
    const uint8_t *body = wide_body(o); CHECK(body && !memcmp(body, id, WIDE_ID_BYTES));
}
static void valid_and_gc_source(ValueImage image) {
    ValueFixture f; value_fixture(&f, image, 1); Vm *vm = &f.g->vm;
    uint8_t id[WIDE_ID_BYTES], bad[WIDE_ID_BYTES]; identity(id, UINT64_MAX, UINT64_MAX);
    static const uint32_t kinds[] = {K_PID, K_PORT_PID, K_WIDE_REF};
    for (unsigned k = 0; k < 3; k++) {
        CHECK(wide_valid(kinds[k], id));
        term t = make(&f, f.actor[1], kinds[k], id); check_value(vm, f.actor[1], t, kinds[k], id);
        uint32_t starts[] = {0, 16, 36}, sizes[] = {16, 16, 8};
        for (unsigned i = 0; i < 3; i++) {
            memcpy(bad, id, sizeof bad); memset(bad+starts[i], 0, sizes[i]);
            uint32_t hp = f.actor[1]->hp; term sentinel = T_TRUE;
            CHECK(wide_new(vm, f.actor[1], kinds[k], bad, &sentinel) == R_BAD_CODE);
            CHECK(sentinel == T_TRUE && hp == f.actor[1]->hp);
        }
    }
    memcpy(bad, id, sizeof bad); memset(bad+44, 0, 8);
    CHECK(wide_valid(K_PID, bad) && !wide_valid(K_PORT_PID, bad) && !wide_valid(K_WIDE_REF, bad));
    CHECK(!wide_valid(K_REF, id) && !wide_valid(K_PID, NULL));
    /* Input can point into the heap being collected, without being a root. */
    Actor *a = actor_new(vm, 32); CHECK(a);
    term first = make(&f, a, K_PID, id);
    uint32_t off = heap_alloc(vm, a, 6, NULL, 0); CHECK(off != UINT32_MAX);
    a->mem[off] = hdr_make(6, K_STRING); a->mem[off+1] = 0;
    const uint8_t *moving = wide_body(obj_of(vm, a, first)); term copy = T_NIL;
    CHECK(wide_new(vm, a, K_PID, moving, &copy) == R_NORMAL);
    check_value(vm, a, copy, K_PID, id); CHECK(a->hp == WIDE_ID_WORDS);
    /* Quota failure leaves the output and allocator's identity data alone. */
    CHECK(heap_push_frame(vm, a, 1, -1)); a->mem[a->fp] = copy;
    heap_gc_tight(vm, a, 0, NULL, 0); a->max_words = a->mem_words;
    uint32_t hp = a->hp; term sentinel = T_TRUE;
    CHECK(wide_new(vm, a, K_PID, id, &sentinel) == R_OUT_OF_MEMORY);
    CHECK(sentinel == T_TRUE && a->hp == hp);
    actor_free(vm, a); value_finish(&f);
}

static void interpreter_values(void) {
    const uint32_t code[] = {
        OP_MAKE(OP_EQ, 3, 0, 1), OP_MAKE(OP_NE, 4, 0, 1),
        OP_MAKE(OP_TYPEIS, 5, 0, 0), TY_PID, OP_MAKE(OP_TYPEIS, 6, 0, 0), TY_REF,
        OP_MAKE(OP_BUILTIN, 7, 0, 2), B_CMP,
        OP_MAKE(OP_BUILTIN, 8, 0, 4), B_CMP,
        OP_MAKE(OP_BUILTIN, 9, 0, 0), B_RECEIVE, OP_MAKE(OP_RET, 0, 0, 0)
    };
    ValueImage image = program(code, sizeof code/4, 10);
    ValueFixture f; value_fixture(&f, image, 1); Actor *a = f.actor[1]; Vm *vm = &f.g->vm;
    CHECK(heap_push_frame(vm, a, 10, -1));
    uint8_t id[WIDE_ID_BYTES], other[WIDE_ID_BYTES]; identity(id, UINT64_MAX, UINT64_MAX);
    for (uint32_t kind = K_PID; kind <= K_WIDE_REF; kind++) {
        for (unsigned change = 0; change <= WIDE_ID_BYTES; change++) {
            memcpy(other, id, sizeof other); if (change) other[change-1] ^= 0x10;
            term value = make(&f, a, kind, id); a->mem[a->fp] = value;
            value = make(&f, a, kind, other); a->mem[a->fp+1] = value;
            a->pc = vm->mods[0]->img.code; CHECK(interp_run(vm, a) == RUN_WAIT);
            term *r = a->mem+a->fp;
            CHECK(r[3] == term_from_bool(!change) && r[4] == term_from_bool(change));
            CHECK(r[5] == term_from_bool(kind != K_WIDE_REF) && r[6] == term_from_bool(kind == K_WIDE_REF));
            CHECK((r[7] == term_from_int(0)) == !change && r[7] == r[8]);
        }
    }
    /* Same bytes in separate namespaces are different, as are compact/zero
     * values; they cannot become equal by using only the serial's low word. */
    term x = make(&f, a, K_PID, id); a->mem[a->fp] = x;
    term y = make(&f, a, K_PORT_PID, id); a->mem[a->fp+1] = y;
    bool equal = true; CHECK(wide_equal(vm, a, a->mem[a->fp], y, &equal) && !equal);
    term legacy = heap_new_ref(vm, a, NULL); CHECK(legacy != T_NIL);
    term zero[] = {T_ZEROPID, T_ZEROREF, legacy, a->id};
    for (unsigned i = 0; i < 4; i++) {
        CHECK(wide_equal(vm, a, zero[i], a->mem[a->fp], &equal) && !equal);
        CHECK(wide_equal(vm, a, a->mem[a->fp], zero[i], &equal) && !equal);
    }
    /* Printing includes both 128-bit identities and all unsigned counters. */
    char text[192]; Out out = {.stream = 0, .dst = text, .cap = sizeof text};
    CHECK(term_text(&out, vm, a, a->mem[a->fp])); CHECK(out.n < sizeof text); text[out.n] = 0;
    CHECK(strstr(text, "fcfffffffeffffffa5a5a5a5a5a5a5a5/") == text+5);
    CHECK(strstr(text, "/4294967295:18446744073709551615/18446744073709551615>"));
    value_finish(&f); free(image.data);
}

static void mailbox_gc_and_modules(ValueImage image) {
    ValueFixture f; value_fixture(&f, image, 1); Vm *vm = &f.g->vm; Actor *src = f.actor[1];
    uint8_t *bytes; term code = bytes_new(vm, src, (uint32_t)image.size, &bytes); CHECK(code != T_NIL);
    memcpy(bytes, image.data, image.size); uint32_t handle;
    vm->mod_cap = (uint32_t)image.size*2; /* this test explicitly enables native module loading */
    CHECK(module_load(vm, src, code, &handle, NULL) == 0); CHECK(handle >> 16);
    Actor *dst = actor_new_in(vm, 128, (uint8_t)(handle >> 16)); CHECK(dst && dst->mod != src->mod);
    CHECK(heap_push_frame(vm, src, 4, -1));
    uint8_t ids[3][WIDE_ID_BYTES];
    for (unsigned i = 0; i < 3; i++) {
        identity(ids[i], UINT64_MAX-i, UINT64_MAX-100-i);
        term value = make(&f, src, K_PID+i, ids[i]); src->mem[src->fp+i] = value;
    }
    uint32_t at = heap_alloc(vm, src, 6, NULL, 0); CHECK(at != UINT32_MAX);
    src->mem[at] = hdr_make(6, K_ARRAY); src->mem[at+1] = 4;
    for (unsigned i = 0; i < 3; i++) src->mem[at+2+i] = src->mem[src->fp+i];
    src->mem[at+5] = src->mem[src->fp]; /* shared wide PID: copied only once */
    src->mem[src->fp+3] = term_from_ref(at);
    at = heap_alloc(vm, src, 5, NULL, 0); CHECK(at != UINT32_MAX);
    src->mem[at] = hdr_make(5, K_SLICE); src->mem[at+1] = 0; src->mem[at+2] = src->mem[at+3] = 4;
    src->mem[at+4] = src->mem[src->fp+3]; src->mem[src->fp+3] = term_from_ref(at);
    uint32_t why; Msg *message = msg_build(vm, src, src->mem[src->fp+3], dst->mod, &why); CHECK(message);
    CHECK(message->words == 11+3*WIDE_ID_WORDS && !(message->flags & MSG_HANDLES));
    CHECK(msg_try_enqueue(vm, dst, message));
    heap_gc_tight(vm, src, 0, NULL, 0);
    /* The message owns a byte copy, independent of the source heap/module. */
    actor_exit(vm, src, R_NORMAL, T_EMPTYSTR); f.actor[1] = NULL;
    term received; CHECK(msg_receive(vm, dst, &received));
    heap_gc_tight(vm, dst, 0, &received, 1);
    const uint32_t *slice = obj_of(vm, dst, received); const uint32_t *array = obj_of(vm, dst, slice[4]);
    CHECK(array && array[2] == array[5]);
    for (unsigned i = 0; i < 3; i++) check_value(vm, dst, array[2+i], K_PID+i, ids[i]);
    /* Ordinary Reply copies preserve the full values as well. */
    CHECK(msg_send_reply(vm, dst, f.actor[2]->id, UINT64_MAX, received) == 0);
    CHECK(msg_take_reply(vm, f.actor[2], UINT64_MAX, &received) == 1);
    heap_gc_tight(vm, f.actor[2], 0, &received, 1);
    slice = obj_of(vm, f.actor[2], received); array = obj_of(vm, f.actor[2], slice[4]);
    for (unsigned i = 0; i < 3; i++) check_value(vm, f.actor[2], array[2+i], K_PID+i, ids[i]);
    actor_exit(vm, dst, R_NORMAL, T_EMPTYSTR); value_finish(&f);
}

static void capacity(ValueImage image) {
    ValueFixture f; value_fixture(&f, image, 1); Vm *vm = &f.g->vm; Actor *a = f.actor[1];
    a->max_words = 2u*1024*1024; CHECK(heap_push_frame(vm, a, 1, -1));
    const uint32_t counts[] = {5000, 65537};
    uint8_t id[WIDE_ID_BYTES];
    for (unsigned pass = 0; pass < 2; pass++) {
        uint32_t n = counts[pass], kind = pass ? K_WIDE_REF : K_PID;
        a->mem[a->fp] = T_NIL; heap_gc_tight(vm, a, 0, NULL, 0);
        uint32_t off = heap_alloc(vm, a, n+2, NULL, 0); CHECK(off != UINT32_MAX);
        a->mem[off] = hdr_make(n+2, K_ARRAY); a->mem[off+1] = n;
        for (uint32_t i = 0; i < n; i++) a->mem[off+2+i] = T_NIL;
        a->mem[a->fp] = term_from_ref(off);
        for (uint32_t i = 0; i < n; i++) {
            identity(id, i+1, UINT64_MAX-i); term value = make(&f, a, kind, id);
            off = term_ref_off(a->mem[a->fp]); a->mem[off+2+i] = value;
        }
        heap_gc_tight(vm, a, 0, NULL, 0);
        CHECK(a->hp == n*(WIDE_ID_WORDS+1)+2);
        const uint32_t *array = obj_of(vm, a, a->mem[a->fp]);
        for (uint32_t i = 0; i < n; i++) {
            identity(id, i+1, UINT64_MAX-i); check_value(vm, a, array[i+2], kind, id);
        }
        CHECK(f.registry.origin_count == 0 && f.registry.next_export == 1);
    }
    value_finish(&f);
}

static void image_cannot_forge(void) {
    /* Runtime identities are never accepted as bytecode constants. */
    uint32_t w[40] = {IMAGE_MAGIC, IMAGE_VERSION, 1, 0, 17, 1, 0, 0, 0, 1u<<16, 0};
    w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(w+13, "main", 4);
    identity((uint8_t *)(w+15), 1, 1);
    w[28] = OP_MAKE(OP_RET, 0, 0, 0); w[29] = 9; /* cmap: offsets 0, 3 */
    Image loaded;
    for (uint32_t kind = K_PID; kind <= K_WIDE_REF; kind++) {
        w[14] = hdr_make(WIDE_ID_WORDS, kind);
        CHECK(image_load(&loaded, w, 32) == IMG_ERR_BOUNDS);
    }
}

static void native_fixture(ValueFixture *f, ValueImage image, unsigned actors) {
    value_vm(f, image);
    uint8_t id[WIDE_ID_BYTES]; identity(id, 1, 1);
    CHECK(wide_vm_init(&f->g->vm, id) == GOGO_E_OK);
    for (unsigned i = 0; i < actors; i++) {
        f->actor[i] = actor_new(&f->g->vm, 8192); CHECK(f->actor[i]);
    }
}
static void native_init(ValueImage image) {
    ValueFixture f; value_vm(&f, image); Vm *vm = &f.g->vm;
    uint8_t id[WIDE_ID_BYTES], bad[WIDE_ID_BYTES] = {0}; identity(id, 1, 1);
    size_t allocated = f.allocated;
    CHECK(wide_vm_init(vm, bad) == GOGO_E_BADARG && !vm->identity);
    Actor *a = actor_new(vm, 32); CHECK(a);
    CHECK(wide_vm_init(vm, id) == GOGO_E_BUSY && !vm->identity);
    actor_free(vm, a);
    vm->next_ref = 2;
    CHECK(wide_vm_init(vm, id) == GOGO_E_BUSY && !vm->identity);
    vm->next_ref = 1; vm->run_state = 1;
    CHECK(wide_vm_init(vm, id) == GOGO_E_BUSY && !vm->identity);
    vm->run_state = 0; f.fail_alloc = true;
    CHECK(wide_vm_init(vm, id) == GOGO_E_NOMEMORY && !vm->identity);
    CHECK(f.allocated == allocated); f.fail_alloc = false;
    size_t used = vm->va.used;
    CHECK(wide_vm_init(vm, id) == GOGO_E_OK);
    CHECK(vm->va.used-used == sizeof(VmWide) + (vm->table_cap+vm->port_max)*sizeof(uint64_t));
    CHECK(wide_vm_init(vm, id) == GOGO_E_BUSY);
    CHECK(vm_set_max_ports(vm, vm->port_max+1) == -1);
    CHECK(vm_set_max_ports(vm, vm->port_max) == 0);
    value_finish(&f);
    value_fixture(&f, image, 1);
    CHECK(wide_vm_init(&f.g->vm, id) == GOGO_E_BUSY && !wide_state(&f.g->vm));
    value_finish(&f);
}
static void native_actor_churn(ValueImage image) {
    ValueFixture f, other; native_fixture(&f, image, 2); native_fixture(&other, image, 1);
    Vm *vm = &f.g->vm; Actor *a = f.actor[0], *owner = f.actor[1]; term private = a->id;
    uint8_t old[WIDE_ID_BYTES], now[WIDE_ID_BYTES], bad[WIDE_ID_BYTES];
    CHECK(wide_actor_address(vm, a, old)); CHECK(wide_actor_lookup(vm, old) == a);
    CHECK(heap_push_frame(vm, owner, 1, -1));
    term value = make(&f, owner, K_PID, old); owner->mem[owner->fp] = value;
    CHECK(wide_actor_value(vm, owner, value) == a);
    CHECK(!wide_actor_value(vm, other.actor[0], value));
    term cross = make(&other, other.actor[0], K_PID, old);
    CHECK(!pid_is_value(vm, other.actor[0], cross));
    CHECK(!wide_actor_value(vm, owner, a->id));
    for (unsigned i = 0; i < WIDE_DOMAIN_BYTES; i++) {
        memcpy(bad, old, sizeof bad); bad[i] ^= 0x10;
        CHECK(!wide_actor_lookup(vm, bad));
    }
    CHECK(wide_bind_door(vm, a) == GOGO_E_BUSY); /* address already published */
    for (unsigned i = 0; i < 4095; i++) {
        actor_free(vm, a); CHECK(!wide_actor_lookup(vm, old));
        a = actor_new(vm, 32); CHECK(a && term_pid_slot(a->id) == 0);
        CHECK(wide_actor_address(vm, a, now)); CHECK(wide_actor_lookup(vm, now) == a);
        CHECK(!wide_actor_lookup(vm, old));
    }
    CHECK(a->id == private); /* deliberately reached a compact PID alias */
    heap_gc_tight(vm, owner, 0, NULL, 0);
    CHECK(!wide_actor_value(vm, owner, owner->mem[owner->fp]));
    a->flags |= AF_EXIT_PENDING; CHECK(!wide_actor_lookup(vm, now));
    CHECK(wide_actor_address(vm, a, bad) && !memcmp(bad, now, sizeof bad));
    a->flags &= (uint8_t)~AF_EXIT_PENDING; a->state = A_EXITED;
    CHECK(!wide_actor_lookup(vm, now)); a->state = A_RUNNABLE;
    value_finish(&other); value_finish(&f);

    native_fixture(&f, image, 1); vm = &f.g->vm; a = f.actor[0];
    CHECK(wide_bind_door(vm, a) == GOGO_E_OK);
    CHECK(wide_actor_address(vm, a, old));
    for (unsigned i = 44; i < WIDE_ID_BYTES; i++) CHECK(old[i] == 0);
    CHECK(wide_actor_lookup(vm, old) == a);
    memcpy(bad, old, sizeof bad); number(bad+44, wide_state(vm)->door, 8);
    CHECK(!wide_actor_lookup(vm, bad)); /* no alternate address for the door */
    actor_free(vm, a); CHECK(!wide_actor_lookup(vm, old));
    a = actor_new(vm, 32); CHECK(a);
    CHECK(wide_bind_door(vm, a) == GOGO_E_BUSY && !wide_actor_lookup(vm, old));
    value_finish(&f);
}
static void native_actor_limits(ValueImage image) {
    ValueFixture f; native_fixture(&f, image, 0); Vm *vm = &f.g->vm; VmWide *w = wide_state(vm);
    uint32_t why = 0;
    vm->va.limit = vm->va.used; /* also rejects cached allocator blocks */
    CHECK(!actor_new_in_reason(vm, 32, 0, &why) && why == R_OUT_OF_MEMORY);
    CHECK(!w->generations[0] && vm->live == 0); vm->va.limit = 0;
    /* Fault injection at the boundary avoids 2^48 allocations. */
    w->generations[0] = WIDE_GENERATION_MAX-1;
    Actor *a = actor_new(vm, 32); CHECK(a && term_pid_slot(a->id) == 0);
    uint8_t last[WIDE_ID_BYTES]; CHECK(wide_actor_address(vm, a, last));
    CHECK(wide_actor_lookup(vm, last) == a); actor_free(vm, a);
    a = actor_new(vm, 32); CHECK(a && term_pid_slot(a->id) == 1);
    CHECK(!wide_actor_lookup(vm, last)); actor_free(vm, a);
    for (uint32_t i = 0; i < w->actors; i++) w->generations[i] = WIDE_GENERATION_MAX;
    CHECK(!actor_new_in_reason(vm, 32, 0, &why) && why == R_SYSTEM_LIMIT);
    term pid = T_TRUE;
    CHECK(vm_spawn_fn(vm, NULL, 0, 0, T_NIL, false, 0, false, &pid) == R_SYSTEM_LIMIT);
    CHECK(pid == T_TRUE && !vm->live);
    value_finish(&f);
}

/* Even a refused driver open can have exposed its address to async code.
 * Copy that address into the owning Actor's spare raw heap storage here. */
static int native_open(Vm *vm, Port *p, uint16_t index, const int32_t *cfg, uint32_t n) {
    (void)index;
    Actor *owner = actor_lookup(vm, p->owner); CHECK(owner && !owner->hp);
    CHECK(wide_port_address(vm, p, (uint8_t *)owner->mem));
    return n && cfg[0] ? GOGO_E_REFUSED : 0;
}
static const PortDriver native_driver = { .name = "wide-test", .open = native_open };
static void native_port_churn(ValueImage image) {
    ValueFixture f; native_fixture(&f, image, 2); Vm *vm = &f.g->vm;
    Actor *owner = f.actor[0], *reader = f.actor[1]; VmWide *w = wide_state(vm);
    CHECK(heap_push_frame(vm, reader, 1, -1));
    term pid = port_open_with(vm, owner, &native_driver, NULL, 0); CHECK(pid != T_NIL);
    term private = pid; uint8_t old[WIDE_ID_BYTES], now[WIDE_ID_BYTES], failed[WIDE_ID_BYTES];
    memcpy(old, owner->mem, sizeof old); CHECK(wide_port_lookup(vm, old) == port_at(vm, 0));
    term value = make(&f, reader, K_PORT_PID, old); reader->mem[reader->fp] = value;
    CHECK(wide_port_value(vm, reader, value) == port_at(vm, 0));
    CHECK(!wide_actor_value(vm, reader, value) && !wide_port_value(vm, reader, pid));
    for (unsigned i = 0; i < 4096; i++) {
        port_close(vm, pid); CHECK(!wide_port_lookup(vm, old));
        pid = port_open_with(vm, owner, &native_driver, NULL, 0); CHECK(pid != T_NIL);
        CHECK(wide_port_lookup(vm, (const uint8_t *)owner->mem) == port_at(vm, 0));
        CHECK(!wide_port_lookup(vm, old));
    }
    CHECK(pid == private); heap_gc_tight(vm, reader, 0, NULL, 0);
    CHECK(!wide_port_value(vm, reader, reader->mem[reader->fp]));
    port_close(vm, pid);
    int32_t reject = 1;
    CHECK(port_open_with(vm, owner, &native_driver, &reject, 1) == T_NIL && vm->open_err == GOGO_E_REFUSED);
    memcpy(failed, owner->mem, sizeof failed); CHECK(!wide_port_lookup(vm, failed));
    pid = port_open_with(vm, owner, &native_driver, NULL, 0); CHECK(pid != T_NIL);
    CHECK(!wide_port_lookup(vm, failed)); port_close(vm, pid);
    w->generations[w->actors] = WIDE_GENERATION_MAX-1;
    pid = port_open_with(vm, owner, &native_driver, NULL, 0); CHECK(pid != T_NIL);
    memcpy(now, owner->mem, sizeof now); CHECK(wide_port_lookup(vm, now)); port_close(vm, pid);
    pid = port_open_with(vm, owner, &native_driver, NULL, 0);
    CHECK(pid != T_NIL && term_pid_slot(pid) == vm->port_base+1);
    CHECK(!wide_port_lookup(vm, now)); port_close(vm, pid);
    CHECK(vm->port_n == vm->port_max); /* fixture fits one allocated chunk */
    for (uint32_t i = 0; i < w->ports; i++) w->generations[w->actors+i] = WIDE_GENERATION_MAX;
    CHECK(port_open_with(vm, owner, &native_driver, NULL, 0) == T_NIL && vm->open_err == GOGO_E_TOOMANY);
    value_finish(&f);
}
static void native_refs(ValueImage image) {
    ValueFixture f, other; native_fixture(&f, image, 1); native_fixture(&other, image, 1);
    Vm *vm = &f.g->vm; Actor *a = f.actor[0]; uint32_t why;
    uint64_t serial = 42; uint8_t id[WIDE_ID_BYTES]; identity(id, 1, UINT64_MAX);
    CHECK(heap_push_frame(vm, a, 1, -1));
    vm->next_ref = UINT64_MAX;
    term ref = wide_ref_new(vm, a, &why); CHECK(ref != T_NIL); a->mem[a->fp] = ref;
    check_value(vm, a, ref, K_WIDE_REF, id);
    CHECK(wide_ref_local(vm, a, ref, &serial) && serial == UINT64_MAX);
    CHECK(!wide_ref_local(vm, other.actor[0], ref, &serial));
    CHECK(wide_ref_new(vm, a, &why) == T_NIL && why == R_SYSTEM_LIMIT && !vm->next_ref);
    heap_gc_tight(vm, a, 0, NULL, 0);
    CHECK(wide_ref_local(vm, a, a->mem[a->fp], &serial) && serial == UINT64_MAX);
    /* A foreign origin must not cancel a local timer/monitor with the same serial. */
    for (unsigned i = 0; i < WIDE_DOMAIN_BYTES; i++) {
        id[i] ^= 0x10; ref = make(&f, a, K_WIDE_REF, id); serial = 42;
        CHECK(!wide_ref_local(vm, a, ref, &serial) && serial == 42); id[i] ^= 0x10;
    }
    CHECK(wide_ref_local(vm, a, T_ZEROREF, &serial) && !serial);
    /* Failed allocation does not consume the next serial. */
    heap_gc_tight(vm, a, 0, NULL, 0); a->max_words = a->mem_words;
    vm->next_ref = 7;
    CHECK(wide_ref_new(vm, a, &why) == T_NIL && why == R_OUT_OF_MEMORY && vm->next_ref == 7);
    a->max_words = 8192;
    ref = wide_ref_new(vm, a, &why);
    CHECK(ref != T_NIL && vm->next_ref == 8 && wide_ref_local(vm, a, ref, &serial) && serial == 7);
    value_finish(&other); value_finish(&f);
}

/* Each builtin is followed by a backward jump that yields without
 * consuming a mailbox or allocating a sleep timer. All use r0..r2 inputs
 * and r4/r5 outputs; r6/r7 remain roots for assertions across allocation. */
enum { REF_MAKE, REF_MONITOR, REF_DEMONITOR, REF_TIMER, REF_CANCEL, REF_REPLY, REF_CALL, REF_CALL_ERR,
       PID_SELF, PID_SPAWN, PID_SEND, PID_MEMORY, PID_LIMIT, PID_LINK, PID_UNLINK, PID_KILL,
       PID_WHEREIS, PID_REGISTER, PID_UNREGISTER, PID_OPEN, PID_CLOSE, PID_HANDOFF, PID_CODE, PID_SPAWN_LINK };
static ValueImage ref_program(void) {
    const uint32_t ops[] = {B_MAKE_REF, B_MONITOR, B_DEMONITOR, B_SEND_AFTER,
                           B_CANCEL_TIMER, B_REPLY, B_CALL, B_CALL_ERR,
                           B_SELF, B_SPAWN, B_SEND, B_MEMORY, B_LIMIT, B_LINK, B_UNLINK, B_KILL,
                           B_WHEREIS, B_REGISTER_ERR, B_UNREGISTER, B_PORT_OPEN, B_PORT_CLOSE, B_PORT_HANDOFF, B_CODE, B_SPAWN_LINK};
    const uint32_t args[] = {0, 1, 1, 3, 1, 2, 3, 3, 0, 1, 2, 1, 1, 1, 1, 2, 1, 2, 1, 2, 1, 2, 4, 1};
    uint32_t code[4*(sizeof ops/sizeof ops[0])];
    for (unsigned i = 0; i < sizeof ops/sizeof ops[0]; i++) {
        code[4*i] = OP_MAKE(OP_BUILTIN, 4, 0, args[i]); code[4*i+1] = ops[i];
        code[4*i+2] = OP_MAKE(OP_JMP, 0, 0, 0); code[4*i+3] = 4*i+2;
    }
    return program(code, sizeof code/sizeof code[0], 8);
}
static void ref_fixture(ValueFixture *f, ValueImage image) {
    native_fixture(f, image, 3);
    for (unsigned i = 0; i < 3; i++) CHECK(heap_push_frame(&f->g->vm, f->actor[i], 8, -1));
}
#define REG(a, n) ((a)->mem[(a)->fp+(n)])
static void reg_pid(Vm *vm, Actor *owner, unsigned reg, const Actor *target) {
    term value; CHECK(pid_box(vm, owner, target->id, &value) == R_NORMAL); REG(owner, reg) = value;
}
static void ref_run(Vm *vm, Actor *a, unsigned op) {
    a->pc = vm->mods[0]->img.code+4*op; CHECK(interp_run(vm, a) == RUN_YIELD);
}
static uint64_t ref_number(Vm *vm, Actor *a, term t) {
    uint64_t serial; CHECK(wide_ref_local(vm, a, t, &serial)); return serial;
}
static void ref_monitors(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm;
    Actor *watcher = f.actor[0], *target = f.actor[1];
    vm->next_ref = (UINT64_C(1)<<63) + 31;
    ref_run(vm, watcher, REF_MAKE);
    CHECK(ref_number(vm, watcher, REG(watcher, 4)) == (UINT64_C(1)<<63)+31);
    reg_pid(vm, watcher, 0, target); ref_run(vm, watcher, REF_MONITOR);
    REG(watcher, 6) = REG(watcher, 4);
    uint64_t serial = ref_number(vm, watcher, REG(watcher, 6));
    uint32_t charge = actor_extra_charged(watcher); CHECK(charge && !actor_extra_charged(target));
    /* Foreign Ref and zero Ref are typed no-ops, not an exit or a cancel. */
    uint8_t foreign[WIDE_ID_BYTES]; CHECK(wide_ref_address(vm, serial, foreign)); foreign[36] ^= 0x10;
    term ref = make(&f, watcher, K_WIDE_REF, foreign); REG(watcher, 0) = ref;
    ref_run(vm, watcher, REF_DEMONITOR); CHECK(actor_extra_charged(watcher) == charge);
    REG(watcher, 0) = T_ZEROREF; ref_run(vm, watcher, REF_DEMONITOR);
    CHECK(actor_extra_charged(watcher) == charge);
    REG(watcher, 0) = REG(watcher, 6); ref_run(vm, watcher, REF_DEMONITOR);
    CHECK(!actor_extra_charged(watcher));
    /* Preallocation survives a hard allocator limit and an over-limit
     * watcher. Delivery is guaranteed; only receiving can need heap room. */
    reg_pid(vm, watcher, 0, target); ref_run(vm, watcher, REF_MONITOR);
    REG(watcher, 6) = REG(watcher, 4);
    serial = ref_number(vm, watcher, REG(watcher, 6));
    uint32_t limit = watcher->max_words; watcher->max_words = watcher->mem_words;
    vm->va.limit = vm->va.used;
    actor_exit(vm, target, R_NORMAL, T_EMPTYSTR); f.actor[1] = NULL;
    CHECK(!actor_extra_charged(watcher) && watcher->mbox_head && !watcher->mbox_head->next);
    CHECK(watcher->mbox_head->words == 11+2*WIDE_ID_WORDS);
    CHECK(watcher->mbox_words == msg_footprint_words(11+2*WIDE_ID_WORDS));
    vm->va.limit = 0; watcher->max_words = limit;
    term down; CHECK(msg_receive(vm, watcher, &down)); REG(watcher, 7) = down;
    heap_gc_tight(vm, watcher, 0, NULL, 0);
    const uint32_t *obj = obj_of(vm, watcher, REG(watcher, 7)); CHECK(obj && obj[1] == TYPE_DOWNMSG);
    CHECK(ref_number(vm, watcher, obj[2]) == serial);
    bool equal; CHECK(wide_equal(vm, watcher, obj[2], REG(watcher, 6), &equal) && equal);
    CHECK(!watcher->mbox_words);
    /* Immediate NoProc notices and self-monitor have the same Ref shape. */
    uint8_t missing[WIDE_ID_BYTES]; identity(missing, 1, (UINT64_C(1)<<16)|20);
    term absent = make(&f, watcher, K_PID, missing); REG(watcher, 0) = absent; ref_run(vm, watcher, REF_MONITOR);
    serial = ref_number(vm, watcher, REG(watcher, 4)); CHECK(msg_receive(vm, watcher, &down));
    obj = obj_of(vm, watcher, down); CHECK(ref_number(vm, watcher, obj[2]) == serial);
    const uint32_t *reason = obj_of(vm, watcher, obj[4]); CHECK(reason[2] == term_from_int(R_NO_PROC));
    reg_pid(vm, watcher, 0, watcher); ref_run(vm, watcher, REF_MONITOR);
    CHECK(ref_number(vm, watcher, REG(watcher, 4)) && !watcher->mbox_head && !actor_extra_charged(watcher));
    /* Once charged exactly to the limit, a second monitor cannot sneak
     * its larger notification past the quota. */
    target = f.actor[2]; uint32_t why;
    CHECK(sig_monitor(vm, watcher, target->id, &why) != T_NIL);
    charge = actor_extra_charged(watcher); CHECK(charge);
    watcher->max_words = watcher->mem_words+charge;
    CHECK(sig_monitor(vm, watcher, target->id, &why) == T_NIL && why == R_OUT_OF_MEMORY);
    CHECK(actor_extra_charged(watcher) == charge && !actor_extra_charged(target));
    actor_exit(vm, watcher, R_NORMAL, T_EMPTYSTR); f.actor[0] = NULL;
    CHECK(!actor_extra_charged(target)); value_finish(&f);
}
static void ref_timers(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm;
    Actor *creator = f.actor[0], *target = f.actor[1], *other = f.actor[2];
    vm->next_ref = UINT64_MAX-1;
    REG(creator, 0) = term_from_int(100); reg_pid(vm, creator, 1, target); REG(creator, 2) = term_from_int(73);
    ref_run(vm, creator, REF_TIMER); REG(creator, 6) = REG(creator, 4);
    CHECK(ref_number(vm, creator, REG(creator, 6)) == UINT64_MAX-1);
    CHECK(timer_pending(vm) == 1 && vm->timers[0]->serial == UINT64_MAX-1);
    uint32_t charge = actor_extra_charged(creator);
    uint8_t foreign[WIDE_ID_BYTES]; CHECK(wide_ref_address(vm, UINT64_MAX-1, foreign)); foreign[0] ^= 0x10;
    term value = make(&f, creator, K_WIDE_REF, foreign); REG(creator, 0) = value;
    ref_run(vm, creator, REF_CANCEL); CHECK(REG(creator, 4) == T_FALSE && timer_pending(vm) == 1);
    CHECK(actor_extra_charged(creator) == charge);
    /* A genuine local Ref can be copied to another actor to cancel. */
    CHECK(msg_send(vm, creator, other->id, REG(creator, 6)) == 0);
    CHECK(msg_receive(vm, other, &value)); REG(other, 0) = value;
    heap_gc_tight(vm, other, 0, NULL, 0); ref_run(vm, other, REF_CANCEL);
    CHECK(REG(other, 4) == T_TRUE && !timer_pending(vm) && !actor_extra_charged(creator));
    ref_run(vm, other, REF_CANCEL); CHECK(REG(other, 4) == T_FALSE);
    REG(other, 0) = T_ZEROREF; ref_run(vm, other, REF_CANCEL); CHECK(REG(other, 4) == T_FALSE);
    REG(creator, 0) = term_from_int(100); ref_run(vm, creator, REF_TIMER);
    CHECK(ref_number(vm, creator, REG(creator, 4)) == UINT64_MAX && !vm->next_ref);
    CHECK(vm->timers[0]->serial == UINT64_MAX);
    uint32_t why;
    CHECK(timer_add_send(vm, creator, 100, target->id, T_TRUE, &why) == T_NIL && why == R_SYSTEM_LIMIT);
    CHECK(timer_pending(vm) == 1 && actor_extra_charged(creator) == charge);
    timer_fire_due(vm, 100);
    CHECK(msg_receive(vm, target, &value) && value == term_from_int(73));
    CHECK(!timer_pending(vm) && !actor_extra_charged(creator) && !actor_timer_has(target));
    value_finish(&f);
}
static void ref_calls(ValueImage image) {
    for (unsigned op = REF_CALL; op <= REF_CALL_ERR; op++) {
        ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm;
        Actor *caller = f.actor[0], *server = f.actor[1]; vm->next_ref = UINT64_MAX;
        reg_pid(vm, caller, 0, server); REG(caller, 1) = term_from_int(71); REG(caller, 2) = term_from_int(100);
        caller->pc = vm->mods[0]->img.code+4*op; CHECK(interp_run(vm, caller) == RUN_WAIT);
        CHECK(ref_number(vm, caller, REG(caller, 4)) == UINT64_MAX && !vm->next_ref);
        term request; CHECK(msg_receive(vm, server, &request)); REG(server, 0) = request;
        heap_gc_tight(vm, server, 0, NULL, 0);
        const uint32_t *req = obj_of(vm, server, REG(server, 0)); CHECK(req && req[1] == TYPE_REQUEST);
        CHECK(wide_actor_value(vm, server, req[2]) == caller && req[4] == term_from_int(71));
        CHECK(ref_number(vm, server, req[3]) == UINT64_MAX); REG(server, 6) = req[3];
        /* While pending, retrying the instruction must not resend. */
        CHECK(interp_run(vm, caller) == RUN_WAIT && !server->mbox_head);
        uint8_t foreign[WIDE_ID_BYTES]; CHECK(wide_ref_address(vm, UINT64_MAX, foreign)); foreign[16] ^= 0x10;
        term value = make(&f, server, K_WIDE_REF, foreign);
        server->mem[term_ref_off(REG(server, 0))+3] = value; REG(server, 1) = term_from_int(72);
        ref_run(vm, server, REF_REPLY); CHECK(!caller->mbox_head); /* same serial, wrong full origin */
        server->mem[term_ref_off(REG(server, 0))+3] = REG(server, 6);
        heap_gc_tight(vm, server, 0, NULL, 0); ref_run(vm, server, REF_REPLY);
        CHECK(caller->mbox_head && (caller->mbox_head->flags & MSG_REPLY));
        heap_gc_tight(vm, caller, 0, NULL, 0);
        CHECK(interp_run(vm, caller) == RUN_YIELD);
        CHECK(REG(caller, 4) == term_from_int(72));
        CHECK(REG(caller, 5) == (op == REF_CALL ? T_TRUE : term_from_int(GOGO_E_OK)));
        CHECK(!caller->mbox_head && !timer_pending(vm) && !(caller->flags & AF_CALL_PENDING));
        value_finish(&f);
    }
}
static void ref_exhaustion(ValueImage image) {
    const unsigned ops[] = {REF_MAKE, REF_MONITOR, REF_TIMER, REF_CALL, REF_CALL_ERR};
    for (unsigned i = 0; i < sizeof ops/sizeof ops[0]; i++) {
        ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm;
        Actor *observer = f.actor[0], *a = f.actor[1], *target = f.actor[2]; term pid = a->id;
        CHECK(sig_monitor(vm, observer, pid, NULL) != T_NIL);
        vm->next_ref = UINT64_MAX; ref_run(vm, a, REF_MAKE);
        CHECK(ref_number(vm, a, REG(a, 4)) == UINT64_MAX && !vm->next_ref);
        if (ops[i] == REF_TIMER) {
            REG(a, 0) = term_from_int(10); reg_pid(vm, a, 1, target); REG(a, 2) = T_TRUE;
        } else {
            reg_pid(vm, a, 0, target); REG(a, 1) = T_TRUE; REG(a, 2) = term_from_int(10);
        }
        a->pc = vm->mods[0]->img.code+4*ops[i]; CHECK(interp_run(vm, a) == RUN_EXIT); f.actor[1] = NULL;
        CHECK(!actor_lookup(vm, pid) && !vm->next_ref && !timer_pending(vm));
        CHECK(!target->mbox_head && !actor_extra_charged(target));
        term down; CHECK(msg_receive(vm, observer, &down));
        const uint32_t *obj = obj_of(vm, observer, down); CHECK(obj && obj[1] == TYPE_DOWNMSG);
        CHECK(ref_number(vm, observer, obj[2]) == 1);
        const uint32_t *reason = obj_of(vm, observer, obj[4]);
        CHECK(reason && reason[2] == term_from_int(R_SYSTEM_LIMIT));
        value_finish(&f);
    }
}

static void pid_delivery(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm; Actor *a = f.actor[0], *b = f.actor[1];
    ref_run(vm, a, PID_SELF); REG(a, 6) = REG(a, 4);
    heap_gc_tight(vm, a, 0, NULL, 0); ref_run(vm, a, PID_SELF);
    bool equal; CHECK(wide_equal(vm, a, REG(a, 4), REG(a, 6), &equal) && equal);
    CHECK(wide_actor_value(vm, a, REG(a, 4)) == a);
    reg_pid(vm, a, 0, b); REG(a, 1) = term_from_int(83); ref_run(vm, a, PID_SEND);
    term value; CHECK(msg_receive(vm, b, &value) && value == term_from_int(83));
    ref_run(vm, a, PID_MEMORY); int32_t memory; CHECK(int_val(vm, a, REG(a, 4), &memory) && memory > 0);
    ref_run(vm, a, PID_LIMIT); CHECK(int_val(vm, a, REG(a, 4), &memory) && memory == (int32_t)actor_max_words(b)*4);
    /* An immediate native PID is not a language alias in the wide policy. */
    term native = b->id; REG(a, 0) = native; ref_run(vm, a, PID_SEND); CHECK(!b->mbox_head);
    reg_pid(vm, a, 0, b); REG(a, 6) = REG(a, 0);
    actor_exit(vm, b, R_NORMAL, T_EMPTYSTR); f.actor[1] = NULL;
    for (unsigned i = 0; i < 4096; i++) {
        b = actor_new(vm, 32); CHECK(b);
        if (i != 4095) actor_free(vm, b);
    }
    CHECK(b->id == native); heap_gc_tight(vm, a, 0, NULL, 0);
    ref_run(vm, a, PID_SEND); CHECK(!b->mbox_head);
    REG(a, 2) = term_from_int(100); ref_run(vm, a, REF_CALL_ERR);
    CHECK(REG(a, 4) == T_NIL && REG(a, 5) == term_from_int(GOGO_E_NOPROC) && !timer_pending(vm));
    uint8_t remote[WIDE_ID_BYTES]; CHECK(wide_actor_address(vm, b, remote)); remote[36] ^= 0x10;
    value = make(&f, a, K_PID, remote); REG(a, 0) = value; ref_run(vm, a, REF_CALL_ERR);
    CHECK(REG(a, 5) == term_from_int(GOGO_E_NOCONNECTION) && !b->mbox_head);
    reg_pid(vm, a, 0, b); ref_run(vm, a, PID_SEND);
    CHECK(msg_receive(vm, b, &value) && value == term_from_int(83));
    /* WhereIs boxes in the reader's heap; the name table stores no heap offset. */
    reg_pid(vm, a, 1, b); REG(a, 0) = T_EMPTYSTR; ref_run(vm, a, PID_REGISTER);
    CHECK(REG(a, 4) == term_from_int(GOGO_E_OK));
    Actor *reader = f.actor[2]; REG(reader, 0) = T_EMPTYSTR;
    heap_gc_tight(vm, reader, 0, NULL, 0); ref_run(vm, reader, PID_WHEREIS);
    CHECK(REG(reader, 5) == T_TRUE && wide_actor_value(vm, reader, REG(reader, 4)) == b);
    ref_run(vm, a, PID_UNREGISTER); ref_run(vm, reader, PID_WHEREIS);
    CHECK(REG(reader, 4) == T_ZEROPID && REG(reader, 5) == T_FALSE);
    value_finish(&f);
}
static void closure_reg(Vm *vm, Actor *a) {
    uint32_t off = heap_alloc(vm, a, 2, NULL, 0); CHECK(off != UINT32_MAX);
    a->mem[off] = hdr_make(2, K_CLOSURE); a->mem[off+1] = module_tag(vm, a->mod); REG(a, 0) = term_from_ref(off);
}
static void pid_spawning(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    closure_reg(vm, a); heap_gc_tight(vm, a, 0, NULL, 0);
    ref_run(vm, a, PID_SPAWN);
    Actor *child = wide_actor_value(vm, a, REG(a, 4)); CHECK(child && child != a && runq_pop(vm) == child);
    CHECK(!vm->runq_head && !vm->runq_tail); actor_exit(vm, child, R_NORMAL, T_EMPTYSTR);
    sig_set_trap(a, true); heap_gc_tight(vm, a, 0, NULL, 0); ref_run(vm, a, PID_SPAWN_LINK);
    child = wide_actor_value(vm, a, REG(a, 4)); CHECK(child && runq_pop(vm) == child && sig_is_linked(a, child->id));
    REG(a, 6) = REG(a, 4); actor_exit(vm, child, R_NORMAL, T_EMPTYSTR);
    term notice; CHECK(msg_receive(vm, a, &notice));
    const uint32_t *obj = obj_of(vm, a, notice); bool equal;
    CHECK(obj[1] == TYPE_EXITMSG && wide_equal(vm, a, obj[2], REG(a, 6), &equal) && equal);
    CHECK(!actor_extra_charged(a));
    for (unsigned i = 1; i < 8; i++) REG(a, i) = T_NIL;
    heap_gc_tight(vm, a, 0, NULL, 0); a->max_words = a->mem_words;
    uint32_t live = vm->live; term output = T_TRUE;
    CHECK(vm_spawn_fn(vm, a, 0, 0, REG(a, 0), true, 0, true, &output) == R_OUT_OF_MEMORY);
    CHECK(output == T_TRUE && vm->live == live && !vm->runq_head && !actor_extra_charged(a));
    value_finish(&f);
}
static void pid_module_spawn(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    uint8_t *data; term code = bytes_new(vm, a, (uint32_t)image.size, &data); CHECK(code != T_NIL);
    memcpy(data, image.data, image.size); vm->mod_cap = (uint32_t)image.size*2;
    uint32_t handle; CHECK(module_load(vm, a, code, &handle, NULL) == GOGO_E_OK);
    uint32_t off = heap_alloc(vm, a, 4, NULL, 0); CHECK(off != UINT32_MAX);
    a->mem[off] = hdr_make(4, K_STRUCT); a->mem[off+1] = TYPE_CODE_MODULE;
    a->mem[off+2] = term_from_int((int32_t)handle+1); a->mem[off+3] = T_EMPTYSTR;
    REG(a, 0) = term_from_int(CODE_OP_SPAWN); REG(a, 1) = term_from_ref(off);
    REG(a, 2) = term_from_const(0); REG(a, 3) = T_NIL;
    heap_gc_tight(vm, a, 0, NULL, 0); ref_run(vm, a, PID_CODE);
    CHECK(REG(a, 5) == term_from_int(GOGO_E_OK));
    Actor *child = wide_actor_value(vm, a, REG(a, 4));
    CHECK(child && child->mod == handle>>16 && runq_pop(vm) == child);
    actor_exit(vm, child, R_NORMAL, T_EMPTYSTR); value_finish(&f);
}
static void check_notice(Vm *vm, Actor *a, uint32_t type, unsigned from, uint32_t reason) {
    term note; CHECK(msg_receive(vm, a, &note));
    /* Receive may collect, so from is a register index, not a cached term. */
    const uint32_t *obj = obj_of(vm, a, note); CHECK(obj && obj[1] == type);
    unsigned at = type == TYPE_EXITMSG ? 2 : 3; bool equal;
    CHECK(wide_equal(vm, a, obj[at], REG(a, from), &equal) && equal);
    const uint32_t *r = obj_of(vm, a, obj[at+1]); CHECK(r && r[2] == term_from_int((int32_t)reason));
}
static void pid_signals(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm; Actor *a = f.actor[0], *b = f.actor[1];
    sig_set_trap(a, true); sig_set_trap(b, true); reg_pid(vm, a, 0, b); REG(a, 6) = REG(a, 0);
    ref_run(vm, a, PID_LINK); CHECK(sig_is_linked(a, b->id));
    reg_pid(vm, b, 6, a); REG(a, 1) = term_from_int(77); ref_run(vm, a, PID_KILL);
    check_notice(vm, b, TYPE_EXITMSG, 6, 77);
    ref_run(vm, a, PID_UNLINK); CHECK(!sig_is_linked(a, b->id) && !actor_extra_charged(a));
    ref_run(vm, a, PID_LINK); vm->va.limit = vm->va.used;
    actor_exit(vm, b, R_NORMAL, T_EMPTYSTR); f.actor[1] = NULL; vm->va.limit = 0;
    CHECK(a->mbox_head && a->mbox_head->words == 10+WIDE_ID_WORDS);
    check_notice(vm, a, TYPE_EXITMSG, 6, R_NORMAL);
    heap_gc_tight(vm, a, 0, NULL, 0); ref_run(vm, a, REF_MONITOR);
    check_notice(vm, a, TYPE_DOWNMSG, 6, R_NO_PROC);
    ref_run(vm, a, PID_LINK); check_notice(vm, a, TYPE_EXITMSG, 6, R_NO_PROC);
    uint8_t remote[WIDE_ID_BYTES]; identity(remote, 2, 123);
    term value = make(&f, a, K_PID, remote); REG(a, 0) = REG(a, 6) = value;
    ref_run(vm, a, REF_MONITOR); check_notice(vm, a, TYPE_DOWNMSG, 6, R_NO_CONNECTION);
    ref_run(vm, a, PID_LINK); check_notice(vm, a, TYPE_EXITMSG, 6, R_NO_CONNECTION);
    REG(a, 0) = T_ZEROPID; ref_run(vm, a, REF_MONITOR);
    term note; CHECK(msg_receive(vm, a, &note)); const uint32_t *obj = obj_of(vm, a, note);
    CHECK(obj[3] == T_ZEROPID); heap_gc_tight(vm, a, 0, &note, 1);
    value_finish(&f);
}
static int pid_driver_open(Vm *vm, Port *p, uint16_t index, const int32_t *cfg, uint32_t n) {
    (void)vm; (void)p; (void)index; (void)cfg; CHECK(n == 1); return 0;
}
static void pid_driver_close(Vm *vm, Port *p) { (void)vm; p->state[1]++; }
static void pid_driver_command(Vm *vm, const Actor *from, Port *p, term value) {
    (void)vm; (void)from; CHECK(value == term_from_int(44)); p->state[0]++;
}
static const PortDriver pid_driver = { .name = "main", .cfg_type = TYPE_OPTIONS, .open = pid_driver_open,
    .close = pid_driver_close, .command_term = pid_driver_command };
static const PortDriver *const pid_drivers[] = {&pid_driver, NULL};
static void port_args(Vm *vm, Actor *a) {
    uint32_t off = heap_alloc(vm, a, 3, NULL, 0); CHECK(off != UINT32_MAX);
    a->mem[off] = hdr_make(3, K_STRUCT); a->mem[off+1] = TYPE_OPTIONS; a->mem[off+2] = term_from_int(0);
    REG(a, 0) = term_from_const(0); REG(a, 1) = term_from_ref(off);
}
static void pid_ports(ValueImage image) {
    ValueFixture f; ref_fixture(&f, image); Vm *vm = &f.g->vm; Actor *a = f.actor[0], *b = f.actor[1];
    vm->drivers = pid_drivers; port_args(vm, a); heap_gc_tight(vm, a, 0, NULL, 0); ref_run(vm, a, PID_OPEN);
    CHECK(REG(a, 5) == T_TRUE); REG(a, 6) = REG(a, 4); Port *p = wide_port_value(vm, a, REG(a, 6)); CHECK(p);
    REG(a, 0) = REG(a, 6); REG(a, 1) = term_from_int(44); ref_run(vm, a, PID_SEND); CHECK(p->state[0] == 1);
    ref_run(vm, a, REF_MONITOR); check_notice(vm, a, TYPE_DOWNMSG, 6, R_NO_PROC);
    reg_pid(vm, a, 1, b); ref_run(vm, a, PID_HANDOFF); CHECK(REG(a, 4) == T_TRUE && p->owner == b->id);
    ref_run(vm, a, PID_CLOSE); CHECK(!p->drv && p->state[1] == 1);
    ref_run(vm, a, PID_CLOSE); CHECK(p->state[1] == 1);
    /* A successful driver open followed by boxing OOM is rolled back. */
    CHECK(sig_monitor(vm, b, a->id, NULL) != T_NIL);
    port_args(vm, a); heap_gc_tight(vm, a, 0, NULL, 0); a->max_words = a->mem_words;
    term native = a->id; uint16_t generation = p->gen; a->pc = vm->mods[0]->img.code+4*PID_OPEN;
    CHECK(interp_run(vm, a) == RUN_EXIT && !actor_lookup(vm, native)); f.actor[0] = NULL;
    CHECK(!p->drv && p->state[1] == 1 && p->gen == (uint16_t)((generation+1u)&0xfffu));
    term down; CHECK(msg_receive(vm, b, &down)); const uint32_t *obj = obj_of(vm, b, down);
    const uint32_t *reason = obj_of(vm, b, obj[4]); CHECK(reason[2] == term_from_int(R_OUT_OF_MEMORY));
    value_finish(&f);
}
static int event_open(Vm *vm, Port *p, uint16_t index, const int32_t *cfg, uint32_t n) {
    PortEvent event = {.port = index, .gen = port_event_generation(vm, p), .a = 17, .b = 23};
    CHECK(evq_push(vm, &event));
    return n && cfg[0] ? GOGO_E_REFUSED : 0;
}
static void event_deliver(Vm *vm, Port *p, const PortEvent *e, uint64_t now) {
    (void)now; CHECK(e->gen == port_event_generation(vm, p));
    CHECK(e->a == 17 && e->b == 23); p->state[0]++;
}
static const PortDriver event_driver = {.name = "event", .open = event_open, .event = event_deliver};
static void io_events(ValueImage image) {
    ValueFixture f; native_fixture(&f, image, 1); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    term pid = port_open_with(vm, a, &event_driver, NULL, 0); CHECK(pid != T_NIL);
    PortEvent old, current; CHECK(evq_pop(vm, &old)); CHECK(old.gen == 1);
    term original = pid; Port *p = port_at(vm, 0);
    for (unsigned i = 0; i < 4096; i++) {
        port_close(vm, pid); pid = port_open_with(vm, a, &event_driver, NULL, 0);
        CHECK(pid != T_NIL && evq_pop(vm, &current));
    }
    CHECK(pid == original && current.gen == 4097);
    CHECK(evq_push(vm, &old)); port_drain(vm, 0); CHECK(p->state[0] == 0);
    CHECK(evq_push(vm, &current)); port_drain(vm, 0); CHECK(p->state[0] == 1);
    port_close(vm, pid);
    int32_t refuse = 1; CHECK(port_open_with(vm, a, &event_driver, &refuse, 1) == T_NIL);
    CHECK(evq_pop(vm, &old)); CHECK(old.gen == 4098);
    pid = port_open_with(vm, a, &event_driver, NULL, 0); CHECK(pid != T_NIL && evq_pop(vm, &current));
    CHECK(evq_push(vm, &old)); port_drain(vm, 0); CHECK(p->state[0] == 0);
    CHECK(evq_push(vm, &current)); port_drain(vm, 0); CHECK(p->state[0] == 1);
    port_close(vm, pid);
    VmWide *w = wide_state(vm); w->generations[w->actors] = WIDE_GENERATION_MAX-1;
    pid = port_open_with(vm, a, &event_driver, NULL, 0); CHECK(pid != T_NIL && evq_pop(vm, &old));
    CHECK(old.gen == WIDE_GENERATION_MAX); CHECK(evq_push(vm, &old)); port_drain(vm, 0);
    CHECK(p->state[0] == 1); port_close(vm, pid);
    pid = port_open_with(vm, a, &event_driver, NULL, 0); CHECK(pid != T_NIL && evq_pop(vm, &current));
    CHECK(current.port == 1 && current.gen == 1); CHECK(evq_push(vm, &old));
    port_drain(vm, 0); CHECK(port_at(vm, 1)->state[0] == 0);
    CHECK(evq_push(vm, &current)); port_drain(vm, 0); CHECK(port_at(vm, 1)->state[0] == 1);
    value_finish(&f);
}
static int gpio_config(void *ctx, uint32_t pin, int mode, bool watch, int level, uint16_t *deb) {
    (void)ctx; (void)level; CHECK(pin == 0 && mode == GPIO_INPUT && watch); *deb = 0; return 0;
}
static int gpio_read(void *ctx, uint32_t pin) { (void)ctx; CHECK(pin == 0); return 0; }
static void gpio_release(void *ctx, uint32_t pin, int mode, bool watch) {
    (void)ctx; CHECK(pin == 0 && mode == GPIO_INPUT && watch);
}
static void io_gpio(ValueImage image) {
    ValueFixture f; native_fixture(&f, image, 1); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    GpioPin pin = {0}; GpioHal hal = {.npins = 1, .pins = &pin, .config = gpio_config,
        .read = gpio_read, .release = gpio_release, .raw_edges = true};
    PortDriver driver = GPIO_DRIVER(&hal); int32_t cfg[] = {0, GPIO_INPUT, GPIO_BOTH, 0};
    term pid = port_open_with(vm, a, &driver, cfg, 4); CHECK(pid != T_NIL);
    CHECK(pin.gen == 1 && gpio_edge(&hal, 0, 1, 1)); PortEvent old; CHECK(evq_pop(vm, &old));
    for (unsigned i = 0; i < 4096; i++) {
        port_close(vm, pid); pid = port_open_with(vm, a, &driver, cfg, 4); CHECK(pid != T_NIL);
    }
    CHECK(pin.gen == 4097); CHECK(evq_push(vm, &old)); port_drain(vm, 1); CHECK(!a->mbox_head);
    CHECK(gpio_edge(&hal, 0, 1, 2)); port_drain(vm, 2);
    term event; CHECK(msg_receive(vm, a, &event)); const uint32_t *o = obj_of(vm, a, event);
    CHECK(o && o[1] == TYPE_GPIO_EDGE && o[2] == term_from_int(0) && o[3] == term_from_int(1));
    port_close(vm, pid); CHECK(!gpio_edge(&hal, 0, 0, 3));
    value_finish(&f);
}
static term io_receive(Vm *vm, Actor *a, uint32_t type, const uint8_t *id) {
    term result; CHECK(msg_receive(vm, a, &result));
    heap_gc_tight(vm, a, 0, &result, 1);
    const uint32_t *o = obj_of(vm, a, result); CHECK(o && o[1] == type);
    if (id) check_value(vm, a, o[2], K_PORT_PID, id);
    else CHECK(o[2] == T_ZEROPID);
    return result;
}
static void io_messages(ValueImage image) {
    ValueFixture f; native_fixture(&f, image, 2); Vm *vm = &f.g->vm; Actor *a = f.actor[0], *b = f.actor[1];
    int32_t cfg = 0; term pid = port_open_with(vm, a, &pid_driver, &cfg, 1); CHECK(pid != T_NIL);
    Port *p = port_at(vm, 0); uint8_t id[WIDE_ID_BYTES]; CHECK(wide_port_address(vm, p, id));
    int32_t fields[] = {(int32_t)pid, (int32_t)T_TRUE, INT32_MAX, (int32_t)pid};
    CHECK(port_deliver_ints(vm, p, TYPE_OPTIONS, fields, 4, PORT_RAW(0)|PORT_RAW(1)|PORT_RAW(3)));
    CHECK(a->mbox_head->words == 6u + 2u + 2u*WIDE_ID_WORDS);
    term result = io_receive(vm, a, TYPE_OPTIONS, id); const uint32_t *o = obj_of(vm, a, result);
    CHECK(o[3] == T_TRUE); int32_t num; CHECK(int_val(vm, a, o[4], &num) && num == INT32_MAX);
    check_value(vm, a, o[5], K_PORT_PID, id);
    /* Mailbox accounting includes the identity; one word short fails without killing the owner. */
    uint32_t limit = a->max_words; a->max_words = a->mem_words + 4u + WIDE_ID_WORDS - 1u;
    int32_t done[] = {(int32_t)pid, 1}; CHECK(!port_deliver_ints(vm, p, TYPE_DONE, done, 2, PORT_RAW(0)));
    CHECK(!(a->flags & AF_EXIT_PENDING) && !a->mbox_head); a->max_words = limit;
    uint8_t *data; Msg *chunk = stream_chunk_new(vm, pid, INT32_MAX, UINT32_MAX, INT32_MAX, 5, &data);
    CHECK(chunk && data && chunk->words == 7u + WIDE_ID_WORDS + 6u + 4u); memcpy(data, "hello", 5);
    CHECK(msg_try_enqueue(vm, a, chunk)); result = io_receive(vm, a, TYPE_CHUNK, id); o = obj_of(vm, a, result);
    for (unsigned k = 3; k < 6; k++) CHECK(int_val(vm, a, o[k], &num) && num == INT32_MAX);
    const uint8_t *view; uint32_t len; CHECK(bytes_view(vm, a, o[6], &view, &len) && len == 5 && !memcmp(view, "hello", 5));
    chunk = stream_chunk_new(vm, pid, 1, 0, 0, 0, &data); CHECK(chunk && !data);
    CHECK(msg_try_enqueue(vm, a, chunk)); result = io_receive(vm, a, TYPE_CHUNK, id); o = obj_of(vm, a, result);
    CHECK(o[6] == T_EMPTYBYTES);
    Msg *post = embed_post_msg(vm, pid, INT32_MAX, (const uint8_t *)"post!", 5, T_NIL);
    CHECK(post && msg_try_enqueue(vm, a, post)); result = io_receive(vm, a, TYPE_POST, id); o = obj_of(vm, a, result);
    CHECK(int_val(vm, a, o[3], &num) && num == INT32_MAX);
    CHECK(bytes_view(vm, a, o[4], &view, &len) && len == 5 && !memcmp(view, "post!", 5));
    term handle = bytes_new(vm, b, 5, &data); CHECK(handle != T_NIL); memcpy(data, "bytes", 5);
    post = embed_post_msg(vm, pid, 3, NULL, 5, handle); CHECK(post && (post->flags & MSG_HANDLES));
    bytes_release(vm, b, handle); CHECK(msg_try_enqueue(vm, a, post));
    result = io_receive(vm, a, TYPE_POST, id); o = obj_of(vm, a, result);
    CHECK(bytes_view(vm, a, o[4], &view, &len) && len == 5 && !memcmp(view, "bytes", 5));
    post = embed_post_msg(vm, T_ZEROPID, 0, NULL, 0, T_NIL); CHECK(post && post->words == 5);
    CHECK(msg_try_enqueue(vm, a, post)); (void)io_receive(vm, a, TYPE_POST, NULL);
    /* The public maximum still fits named posts. A full wide From reduces
     * the inline capacity; never truncate the message's u16 word count. */
    uint8_t *large = calloc(1, GOGO_POST_DATA_MAX); CHECK(large);
    post = embed_post_msg(vm, T_ZEROPID, INT32_MAX, large, GOGO_POST_DATA_MAX, T_NIL);
    CHECK(post && post->words == 65529); msg_free(vm, post);
    uint32_t inline_max = (65535u - 5u - WIDE_ID_WORDS - 2u - 2u)*4u;
    post = embed_post_msg(vm, pid, INT32_MAX, large, inline_max, T_NIL);
    CHECK(post && post->words == 65535); msg_free(vm, post);
    CHECK(!embed_post_msg(vm, pid, INT32_MAX, large, inline_max+1u, T_NIL));
    CHECK(!embed_post_msg(vm, pid, INT32_MAX, large, UINT32_MAX, T_NIL));
    CHECK(!stream_chunk_new(vm, pid, 1, 0, 0, UINT32_MAX, &data)); free(large);
    Msg *closed = embed_closed_msg(vm, pid); CHECK(closed && closed->words == 4u+WIDE_ID_WORDS);
    /* Reserved terminal keeps the old identity even after compact handle reuse. */
    term old = pid;
    for (unsigned i = 0; i < 4096; i++) {
        port_close(vm, pid); pid = port_open_with(vm, a, &pid_driver, &cfg, 1); CHECK(pid != T_NIL);
    }
    CHECK(pid == old); closed->data[3] = term_from_int(GOGO_E_RESET);
    CHECK(msg_try_enqueue(vm, a, closed)); result = io_receive(vm, a, TYPE_CLOSED, id); o = obj_of(vm, a, result);
    CHECK(o[3] == term_from_int(GOGO_E_RESET) && !wide_port_value(vm, a, o[2]));
    /* Both allocation failure and a closed native source free the partial block. */
    size_t allocated = vm->va.used, va_limit = vm->va.limit; va_set_limit(vm, allocated);
    CHECK(!stream_chunk_new(vm, pid, 1, 0, 0, 1, &data));
    CHECK(!embed_post_msg(vm, pid, 1, NULL, 0, T_NIL)); CHECK(!embed_closed_msg(vm, pid));
    CHECK(!port_deliver_ints(vm, p, TYPE_DONE, done, 2, PORT_RAW(0))); va_set_limit(vm, va_limit);
    CHECK(vm->va.used == allocated); port_close(vm, pid); allocated = vm->va.used;
    CHECK(!stream_chunk_new(vm, pid, 1, 0, 0, 1, &data));
    CHECK(!embed_post_msg(vm, pid, 1, NULL, 0, T_NIL)); CHECK(!embed_closed_msg(vm, pid));
    CHECK(vm->va.used == allocated); value_finish(&f);
}
int main(void) {
    const uint32_t idle[] = {OP_MAKE(OP_BUILTIN, 0, 0, 0), B_RECEIVE, OP_MAKE(OP_RET, 0, 0, 0)};
    ValueImage image = program(idle, sizeof idle/4, 4);
    valid_and_gc_source(image); interpreter_values(); mailbox_gc_and_modules(image); capacity(image); image_cannot_forge();
    native_init(image); native_actor_churn(image); native_actor_limits(image); native_port_churn(image); native_refs(image);
    ValueImage refs = ref_program(); ref_monitors(refs); ref_timers(refs); ref_calls(refs); ref_exhaustion(refs);
    pid_delivery(refs); pid_spawning(refs); pid_module_spawn(refs); pid_signals(refs); pid_ports(refs); free(refs.data);
    io_events(image); io_gpio(image); io_messages(image);
    free(image.data); puts("wide identity values/lifecycle/Ref/PID/I/O operations: 22 passed, 0 failed"); return 0;
}
