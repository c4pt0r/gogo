/* Public host tokens retain full incarnations without changing the v1 ABI. */
#include "value_fixture.h"
#include "../../../vm/wide.h"
#include "../../../vm/bytes.h"
#include "../../../embed/ports.h"
#include <pthread.h>
#include <sched.h>

#if !GOGO_WIDE_IDENTITY
#error "wide host API tests require wide identity"
#endif

typedef struct Host {
    gogo_port64 port, peer;
    unsigned opens, commands, closes, nested_closed;
    bool emit_open, post_open, refuse;
    gogo_poster *poster;
} Host;
static int opened(void *ctx, gogo_vm *g, gogo_port64 port, int32_t arg, const uint8_t *data, size_t len) {
    (void)data; Host *h = ctx; h->port = port; h->opens++;
    CHECK(arg == 7 && len == 0);
    CHECK(gogo_port_close64(g, port, GOGO_E_IO) == GOGO_EBUSY);
    if (h->emit_open) CHECK(gogo_port_emit64(g, port, 11, "open", 4) == GOGO_OK);
    if (h->post_open) CHECK(gogo_poster_port_post64(h->poster, port, 12, "queued", 6) == GOGO_OK);
    return h->refuse ? -GOGO_E_REFUSED : GOGO_OK;
}
static void command(void *ctx, gogo_vm *g, gogo_port64 port, int32_t kind, const uint8_t *data, size_t len) {
    Host *h = ctx; CHECK(port == h->port && len == 0); (void)data; h->commands++;
    if (kind == 99) { CHECK(gogo_port_close64(g, port, GOGO_E_IO) == GOGO_OK); return; }
    CHECK(kind == 23);
    CHECK(gogo_port_emit64(g, port, 24, "command", 7) == GOGO_OK);
}
static void closed(void *ctx, gogo_vm *g, gogo_port64 port) {
    Host *h = ctx; h->closes++;
    CHECK(gogo_port_emit64(g, port, 0, NULL, 0) == GOGO_ECLOSED);
    CHECK(gogo_port_close64(g, port, GOGO_E_IO) == GOGO_ECLOSED);
    if (h->peer && h->peer != port) {
        gogo_port64 peer = h->peer; h->peer = port;
        int rc = gogo_port_close64(g, peer, GOGO_E_IO);
        CHECK(rc == GOGO_OK || rc == GOGO_ECLOSED);
        if (rc == GOGO_ECLOSED) h->nested_closed++;
        h->peer = 0;
    }
}
static const gogo_port_driver64 driver = {.size = sizeof driver, .open = opened, .command = command, .close = closed};
static ValueImage image_new(void) {
    uint32_t *w = calloc(20, 4); CHECK(w);
    w[0] = IMAGE_MAGIC; w[1] = IMAGE_VERSION; w[2] = 1; w[4] = 3; w[5] = 1; w[9] = 4u << 16;
    w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(w+13, "main", 4);
    w[14] = OP_MAKE(OP_RET, 0, 0, 0); w[15] = 1; w[17] = 1;
    return (ValueImage){w, 80};
}
static void fixture(ValueFixture *f, Host *h, ValueImage image, bool native) {
    memset(h, 0, sizeof *h); value_init(f);
    CHECK(gogo_register_port64(f->g, "main", 4, &driver, h) == GOGO_OK);
    static const gogo_port_driver legacy = GOGO_PORT_DRIVER_INIT;
    CHECK(gogo_register_port(f->g, "legacy", 6, &legacy, h) == GOGO_OK);
    if (native) {
        gogo_wide_identity identity = GOGO_WIDE_IDENTITY_INIT;
        identity.peer_id[0] = 1; identity.peer_boot[0] = 2; identity.domain_boot = 3;
        CHECK(gogo_set_wide_identity(f->g, &identity) == GOGO_OK);
    }
    CHECK(gogo_load(f->g, image.data, image.size, GOGO_LOAD_COPY) == GOGO_OK);
    f->actor[0] = actor_new(&f->g->vm, 8192); CHECK(f->actor[0]);
    f->actor[1] = actor_new(&f->g->vm, 8192); CHECK(f->actor[1]);
    h->poster = gogo_poster_new(f->g); CHECK(h->poster);
}
static void finish(ValueFixture *f, Host *h) {
    gogo_poster_free(h->poster); h->poster = NULL; value_finish(f);
}
static term open_port(ValueFixture *f, Actor *owner, bool legacy) {
    Vm *vm = &f->g->vm;
    uint32_t at = heap_alloc(vm, owner, legacy ? 8 : 4, NULL, 0); CHECK(at != UINT32_MAX);
    owner->mem[at] = hdr_make(4, K_STRUCT); owner->mem[at+1] = TYPE_HOST;
    owner->mem[at+2] = term_from_int(7); owner->mem[at+3] = T_EMPTYBYTES;
    term name = term_from_const(0);
    if (legacy) {
        owner->mem[at+4] = hdr_make(4, K_STRING); owner->mem[at+5] = 6;
        memcpy(owner->mem+at+6, "legacy\0", 7); name = term_from_ref(at+4);
    }
    return port_open(vm, owner, name, term_from_ref(at));
}
static term receive(ValueFixture *f, Actor *a, uint32_t type, const uint8_t *id, int32_t kind,
                    const char *data) {
    Vm *vm = &f->g->vm; term result; CHECK(msg_receive(vm, a, &result));
    heap_gc_tight(vm, a, 0, &result, 1);
    const uint32_t *o = obj_of(vm, a, result); CHECK(o && o[1] == type);
    const uint32_t *from = obj_of(vm, a, o[2]); CHECK(from && hdr_kind(from[0]) == K_PORT_PID);
    CHECK(wide_body(from) && !memcmp(wide_body(from), id, WIDE_ID_BYTES));
    int32_t got; CHECK(int_val(vm, a, o[3], &got) && got == kind);
    if (data) {
        const uint8_t *bytes; uint32_t n;
        CHECK(bytes_view(vm, a, o[4], &bytes, &n) && n == strlen(data) && !memcmp(bytes, data, n));
    }
    return result;
}
static void registration(ValueImage image) {
    ValueFixture f; value_init(&f); Host h = {0}; gogo_port_driver64 d = driver;
    d.size--; CHECK(gogo_register_port64(f.g, "main", 4, &d, &h) == GOGO_EINVAL);
    d = driver; d.reserved = 1; CHECK(gogo_register_port64(f.g, "main", 4, &d, &h) == GOGO_EINVAL);
    CHECK(gogo_register_port64(f.g, "tcp", 3, &driver, &h) == GOGO_EEXIST);
    CHECK(gogo_register_port64(f.g, "bad..name", 9, &driver, &h) == GOGO_EINVAL);
    CHECK(f.g->ports.n_host_ports == 0); value_finish(&f);
    fixture(&f, &h, image, false);
    CHECK(open_port(&f, f.actor[0], false) == T_NIL && f.g->vm.open_err == GOGO_E_UNSUPPORTED);
    CHECK(h.opens == 0); CHECK(open_port(&f, f.actor[0], true) != T_NIL); finish(&f, &h);
    fixture(&f, &h, image, true);
    CHECK(open_port(&f, f.actor[0], true) == T_NIL && f.g->vm.open_err == GOGO_E_UNSUPPORTED);
    CHECK(gogo_register_port64(f.g, "later", 5, &driver, &h) == GOGO_ESTATE);
    CHECK(gogo_port_emit64(f.g, 0, 0, NULL, 0) == GOGO_EINVAL);
    CHECK(gogo_port_emit64(f.g, UINT64_C(1)<<16, 0, NULL, 1) == GOGO_EINVAL);
    CHECK(gogo_port_emit64(f.g, UINT64_C(1)<<16, 0, "x", GOGO_POST_DATA_MAX+1u) == GOGO_E2BIG);
    CHECK(gogo_port_close64(f.g, UINT64_C(1)<<16, 0) == GOGO_EINVAL);
    CHECK(gogo_poster_port_post64(h.poster, 0, 0, NULL, 0) == GOGO_EINVAL);
    finish(&f, &h);
}
static void lifecycle(ValueImage image) {
    ValueFixture f; Host h; fixture(&f, &h, image, true); Vm *vm = &f.g->vm; Actor *a = f.actor[0], *b = f.actor[1];
    h.emit_open = true; term native = open_port(&f, a, false); CHECK(native != T_NIL);
    Port *p = port_at(vm, 0); uint8_t id[WIDE_ID_BYTES]; CHECK(wide_port_address(vm, p, id));
    CHECK(p->charge_words == msg_footprint_words(4u+WIDE_ID_WORDS));
    CHECK(actor_extra_charged(a) == p->charge_words);
    receive(&f, a, TYPE_POST, id, 11, "open"); h.emit_open = false;
    char large[301]; memset(large, 'x', sizeof large-1); large[sizeof large-1] = 0;
    CHECK(gogo_port_emit64(f.g, h.port, 22, large, sizeof large-1) == GOGO_OK);
    CHECK(a->mbox_head && (a->mbox_head->flags & MSG_HANDLES));
    receive(&f, a, TYPE_POST, id, 22, large);
    uint32_t at = heap_alloc(vm, a, 5, NULL, 0); CHECK(at != UINT32_MAX);
    a->mem[at] = hdr_make(5, K_STRUCT); a->mem[at+1] = TYPE_POST; a->mem[at+2] = T_ZEROPID;
    a->mem[at+3] = term_from_int(23); a->mem[at+4] = T_EMPTYBYTES;
    port_command(vm, a, native, term_from_ref(at)); CHECK(h.commands == 1);
    receive(&f, a, TYPE_POST, id, 24, "command");
    CHECK(gogo_poster_port_post64(h.poster, h.port, 30, "handoff", 7) == GOGO_OK);
    CHECK(port_handoff(vm, a, native, b->id)); embed_inbox_drain(&f.g->ports);
    CHECK(!actor_extra_charged(a) && actor_extra_charged(b) == p->charge_words);
    CHECK(!a->mbox_head); receive(&f, b, TYPE_POST, id, 30, "handoff");
    CHECK(gogo_poster_port_post64(h.poster, h.port, 31, "first", 5) == GOGO_OK);
    CHECK(gogo_poster_port_post64(h.poster, h.port, 32, "second", 6) == GOGO_OK);
    CHECK(gogo_port_close64(f.g, h.port, GOGO_E_IO) == GOGO_OK && h.closes == 1);
    CHECK(!actor_extra_charged(b));
    receive(&f, b, TYPE_POST, id, 31, "first"); receive(&f, b, TYPE_POST, id, 32, "second");
    receive(&f, b, TYPE_CLOSED, id, GOGO_E_IO, NULL); CHECK(!b->mbox_head);
    CHECK(gogo_port_emit64(f.g, h.port, 0, NULL, 0) == GOGO_ECLOSED);
    h.refuse = h.emit_open = h.post_open = true;
    CHECK(open_port(&f, a, false) == T_NIL && vm->open_err == GOGO_E_REFUSED);
    gogo_port64 refused = h.port; CHECK(!a->mbox_head && h.closes == 1);
    h.refuse = h.emit_open = h.post_open = false;
    CHECK(open_port(&f, a, false) != T_NIL && h.port != refused);
    uint64_t dropped = f.g->ports.inbox.dropped; embed_inbox_drain(&f.g->ports);
    CHECK(f.g->ports.inbox.dropped == dropped+1 && !a->mbox_head);
    /* Close remains deliverable when its owner cannot take another ordinary event. */
    CHECK(wide_port_address(vm, p, id)); a->max_words = a->mem_words;
    CHECK(gogo_port_emit64(f.g, h.port, 0, NULL, 0) == GOGO_EFULL);
    CHECK(gogo_port_close64(f.g, h.port, GOGO_E_IO) == GOGO_OK);
    CHECK(a->mbox_head && a->mbox_head->data[1] == TYPE_CLOSED); a->max_words = 8192;
    receive(&f, a, TYPE_CLOSED, id, GOGO_E_IO, NULL);
    at = heap_alloc(vm, a, 4, NULL, 0); CHECK(at != UINT32_MAX);
    a->mem[at] = hdr_make(4, K_STRUCT); a->mem[at+1] = TYPE_HOST;
    a->mem[at+2] = term_from_int(7); a->mem[at+3] = T_EMPTYBYTES;
    size_t used = vm->va.used, limit = vm->va.limit; unsigned opens = h.opens;
    uint64_t generation = wide_state(vm)->generations[wide_state(vm)->actors];
    va_set_limit(vm, used);
    CHECK(port_open(vm, a, term_from_const(0), term_from_ref(at)) == T_NIL && vm->open_err == GOGO_E_NOMEMORY);
    CHECK(h.opens == opens && !p->drv && vm->va.used == used);
    CHECK(wide_state(vm)->generations[wide_state(vm)->actors] == generation+1);
    va_set_limit(vm, limit);
    CHECK(open_port(&f, a, false) != T_NIL); gogo_port64 first = h.port;
    CHECK(open_port(&f, a, false) != T_NIL); h.peer = h.port; unsigned closes = h.closes;
    CHECK(gogo_port_close64(f.g, first, GOGO_E_IO) == GOGO_OK);
    CHECK(h.closes == closes+2 && h.nested_closed == 1);
    finish(&f, &h);
}
static void churn(ValueImage image) {
    ValueFixture f; Host h; fixture(&f, &h, image, true); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    term native = open_port(&f, a, false); CHECK(native != T_NIL);
    term old_native = native; gogo_port64 old = h.port;
    CHECK(gogo_poster_port_post64(h.poster, old, 1, NULL, 0) == GOGO_OK);
    for (unsigned i = 0; i < 4096; i++) {
        port_close(vm, native); native = open_port(&f, a, false); CHECK(native != T_NIL);
    }
    CHECK(native == old_native && old != h.port);
    CHECK(gogo_port_emit64(f.g, old, 1, NULL, 0) == GOGO_ECLOSED);
    CHECK(gogo_port_close64(f.g, old, GOGO_E_IO) == GOGO_ECLOSED);
    CHECK(gogo_poster_port_post64(h.poster, old, 2, NULL, 0) == GOGO_OK);
    embed_inbox_drain(&f.g->ports); CHECK(!a->mbox_head && f.g->ports.inbox.dropped == 2);
    port_close(vm, native);
    /* Exactly the same numeric bits as a legacy token, but a distinct
     * namespace in the inbox. Never infer width from a token's value. */
    VmWide *w = wide_state(vm); w->generations[w->actors] = 32767;
    native = open_port(&f, a, false); CHECK(native != T_NIL && h.port == UINT64_C(0x80000000));
    CHECK(gogo_port_emit(f.g, (gogo_port)h.port, 1, NULL, 0) == GOGO_ECLOSED);
    CHECK(gogo_port_close(f.g, (gogo_port)h.port, GOGO_E_IO) == GOGO_ECLOSED);
    CHECK(gogo_poster_port_post(h.poster, (gogo_port)h.port, 1, NULL, 0) == GOGO_OK);
    CHECK(gogo_poster_port_post64(h.poster, h.port, 2, NULL, 0) == GOGO_OK);
    embed_inbox_drain(&f.g->ports); CHECK(f.g->ports.inbox.dropped == 3 && a->mbox_head && !a->mbox_head->next);
    term result; CHECK(msg_receive(vm, a, &result)); port_close(vm, native);
    w->generations[w->actors] = WIDE_GENERATION_MAX-1;
    native = open_port(&f, a, false); CHECK(native != T_NIL && h.port == UINT64_C(0xffffffffffff0000));
    old = h.port; CHECK(gogo_port_emit64(f.g, old, 0, NULL, 0) == GOGO_OK);
    CHECK(msg_receive(vm, a, &result));
    CHECK(gogo_poster_port_post64(h.poster, old, 0, NULL, 0) == GOGO_OK);
    embed_inbox_drain(&f.g->ports); CHECK(msg_receive(vm, a, &result)); port_close(vm, native);
    CHECK(open_port(&f, a, false) != T_NIL && (uint16_t)h.port == 1);
    CHECK(gogo_port_close64(f.g, old, GOGO_E_IO) == GOGO_ECLOSED);
    CHECK(gogo_poster_port_post64(h.poster, old, 0, NULL, 0) == GOGO_OK);
    embed_inbox_drain(&f.g->ports); CHECK(!a->mbox_head);
    finish(&f, &h);
}
static void reservation_quota(ValueImage image) {
    ValueFixture f; Host h; fixture(&f, &h, image, true); Vm *vm = &f.g->vm; Actor *a = f.actor[0];
    uint32_t at = heap_alloc(vm, a, 4, NULL, 0); CHECK(at != UINT32_MAX);
    a->mem[at] = hdr_make(4, K_STRUCT); a->mem[at+1] = TYPE_HOST;
    a->mem[at+2] = term_from_int(7); a->mem[at+3] = T_EMPTYBYTES;
    uint32_t reserve = msg_footprint_words(4u+WIDE_ID_WORDS);
    uint32_t event = msg_footprint_words(5u+WIDE_ID_WORDS+3u); /* Post{..., "open"} */
    a->max_words = a->mem_words + reserve - 1u;
    CHECK(port_open(vm, a, term_from_const(0), term_from_ref(at)) == T_NIL);
    CHECK(vm->open_err == GOGO_E_NOMEMORY && !h.opens && !actor_extra_charged(a));
    a->max_words = a->mem_words + reserve + event - 1u; h.emit_open = true;
    CHECK(port_open(vm, a, term_from_const(0), term_from_ref(at)) != T_NIL);
    CHECK(h.opens == 1 && !h.closes && !a->mbox_head && actor_extra_charged(a) == reserve);
    a->max_words = 8192; finish(&f, &h);
}
typedef struct Race { gogo_poster *poster; gogo_port64 port; unsigned accepted; } Race;
static void *post_until_closed(void *ctx) {
    Race *r = ctx;
    for (;;) {
        int rc = gogo_poster_port_post64(r->poster, r->port, 1, "late", 4);
        if (rc == GOGO_ECLOSED) return NULL;
        CHECK(rc == GOGO_OK || rc == GOGO_EFULL);
        if (rc == GOGO_OK) __atomic_fetch_add(&r->accepted, 1, __ATOMIC_RELEASE);
        else sched_yield();
    }
}
static void poster_lifetime(ValueImage image) {
    for (unsigned i = 0; i < 24; i++) {
        ValueFixture f; Host h; fixture(&f, &h, image, true);
        CHECK(open_port(&f, f.actor[0], false) != T_NIL);
        Race r = {h.poster, h.port, 0}; pthread_t producer;
        CHECK(!pthread_create(&producer, NULL, post_until_closed, &r));
        while (!__atomic_load_n(&r.accepted, __ATOMIC_ACQUIRE)) sched_yield();
        gogo_free(f.g); CHECK(!pthread_join(producer, NULL));
        CHECK(gogo_poster_port_post64(h.poster, h.port, 0, NULL, 0) == GOGO_ECLOSED);
        if (i == 0) {
            ValueFixture next; Host nh; fixture(&next, &nh, image, true);
            CHECK(open_port(&next, next.actor[0], false) != T_NIL && nh.port == h.port);
            CHECK(gogo_poster_port_post64(h.poster, h.port, 0, NULL, 0) == GOGO_ECLOSED);
            CHECK(gogo_poster_port_post64(nh.poster, nh.port, 0, NULL, 0) == GOGO_OK);
            embed_inbox_drain(&next.g->ports); CHECK(next.actor[0]->mbox_head);
            finish(&next, &nh);
        }
        gogo_poster_free(h.poster); CHECK(f.allocated == 0);
    }
}
static void compiled_program(void) {
    const char *path = getenv("GOGO_WIDE_HOST_IMAGE"); CHECK(path);
    FILE *file = fopen(path, "rb"); CHECK(file);
    CHECK(!fseek(file, 0, SEEK_END)); long n = ftell(file); CHECK(n > 0); rewind(file);
    void *data = malloc((size_t)n); CHECK(data);
    CHECK(fread(data, 1, (size_t)n, file) == (size_t)n); fclose(file);
    ValueFixture f; value_init(&f); Host h = {.emit_open = true, .post_open = true};
    CHECK(gogo_register_port64(f.g, "wide.test", 9, &driver, &h) == GOGO_OK);
    gogo_wide_identity identity = GOGO_WIDE_IDENTITY_INIT;
    identity.peer_id[0] = 1; identity.peer_boot[0] = 2; identity.domain_boot = 4;
    CHECK(gogo_set_wide_identity(f.g, &identity) == GOGO_OK);
    CHECK(gogo_load(f.g, data, (size_t)n, GOGO_LOAD_COPY) == GOGO_OK); free(data);
    h.poster = gogo_poster_new(f.g); CHECK(h.poster);
    CHECK(gogo_start(f.g) == GOGO_OK);
    int rc = GOGO_OK;
    for (unsigned i = 0; i < 1000 && rc != GOGO_DONE; i++) {
        rc = gogo_step(f.g, 32); CHECK(rc >= 0);
    }
    CHECK(rc == GOGO_DONE && h.opens == 1 && h.commands == 2 && h.closes == 1);
    finish(&f, &h);
}
int main(void) {
    ValueImage image = image_new();
    registration(image); lifecycle(image); churn(image); reservation_quota(image); poster_lifetime(image);
    compiled_program(); free(image.data); puts("wide host port API: 6 passed, 0 failed"); return 0;
}
