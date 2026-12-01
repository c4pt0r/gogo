/* Identity capacity: table/counter boundaries, sustained remote Actor and
 * origin churn across VMs and peers, and measured memory per entry.
 * White-box: includes dispatch.c to reach route generations and the sizes
 * of its private tables. GOGO_PEER_CHURN_SCALE (default 1) multiplies the
 * long loops; CI uses the default. */
#include "../dispatch.c"
#include "dispatch_fixture.h"
#include <time.h>

static unsigned scale = 1;
static double seconds(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ---- compact registry: proxy/export/origin tables at their documented limits ---- */
typedef struct Compact {
    PeerRegistry r;
    Peer128 session;
    uint32_t dead;
} Compact;
static bool compact_route(void *ctx, const PeerDomain *d, Peer128 *s) { (void)d; *s = ((Compact *)ctx)->session; return true; }
static bool compact_alive(void *ctx, uint32_t local) { return local != ((Compact *)ctx)->dead; }
static PeerActor remote_actor(uint32_t k) { return (PeerActor){ value_domain(2 + k % 8), (uint64_t)k + 1 }; }
static void compact_tables(void) {
    enum { PORTS = 1024, PROXIES = 0x10000 - PORTS - DIST_SLOT_BASE, EXPORTS = 4096, ORIGINS = UINT16_MAX };
    Compact c = {.session = value_id(100)};
    PeerProxy *proxies = calloc(PROXIES, sizeof *proxies); PeerExport *exports = calloc(EXPORTS, sizeof *exports);
    PeerDomain *origins = calloc(ORIGINS, sizeof *origins); uint32_t *terms = calloc(PROXIES, sizeof *terms);
    CHECK(proxies && exports && origins && terms && PROXIES == 3072);
    PeerRegistryConfig config = { .self = value_domain(1), .door = term_make_pid(0, 1), .local_slots = DIST_SLOT_BASE,
        .port_base = 0x10000 - PORTS, .proxies = proxies, .proxy_capacity = PROXIES, .exports = exports,
        .export_capacity = EXPORTS, .origins = origins, .origin_capacity = ORIGINS, .ctx = &c,
        .route = compact_route, .alive = compact_alive };
    CHECK(peer_registry_init(&c.r, &config) == PEER_OK);
    config.proxy_capacity++; PeerRegistry spare; CHECK(peer_registry_init(&spare, &config) == PEER_INVALID);
    /* Proxy table: fill, refuse without eviction, churn whole generations. */
    unsigned rounds = 4 * scale; uint32_t local; PeerActor wire;
    for (unsigned round = 0; round <= rounds; round++) {
        for (uint32_t k = 0; k < PROXIES; k++) {
            PeerActor a = remote_actor(k);
            CHECK(peer_actor_import(&c.r, &a, &local) == PEER_OK);
            CHECK(term_pid_slot(local) == DIST_SLOT_BASE + k && term_pid_gen(local) == round + 1);
            if (round) CHECK(local != terms[k] && peer_actor_export(&c.r, terms[k], &wire) == PEER_STALE);
            terms[k] = local;
        }
        PeerActor extra = remote_actor(PROXIES);
        CHECK(peer_actor_import(&c.r, &extra, &local) == PEER_FULL);
        PeerActor again = remote_actor(7);
        CHECK(peer_actor_import(&c.r, &again, &local) == PEER_OK && local == terms[7]);
        CHECK(peer_registry_session_down(&c.r, &c.session) == PROXIES);
        c.session.bytes[0]++;
    }
    /* Retirement: the last generation is usable once, then the slot is gone. */
    for (uint32_t k = 0; k < PROXIES; k++) { CHECK(!proxies[k].active); proxies[k].generation = 4095; }
    for (uint32_t k = 0; k < PROXIES; k++) {
        PeerActor a = remote_actor(k);
        CHECK(peer_actor_import(&c.r, &a, &terms[k]) == PEER_OK && term_pid_gen(terms[k]) == 4095);
    }
    CHECK(peer_registry_session_down(&c.r, &c.session) == PROXIES && c.r.retired_proxies == PROXIES);
    for (uint32_t k = 0; k < PROXIES; k += 97) {
        PeerActor a = remote_actor(k);
        CHECK(peer_actor_import(&c.r, &a, &local) == PEER_FULL && peer_actor_export(&c.r, terms[k], &wire) == PEER_STALE);
    }
    CHECK(peer_registry_session_down(&c.r, &c.session) == 0);
    /* Export table: monotonically assigned IDs, never reused, then exhausted. */
    for (uint32_t i = 1; i <= EXPORTS; i++) {
        CHECK(peer_actor_export(&c.r, term_make_pid((uint16_t)i, 1), &wire) == PEER_OK && wire.actor == i);
    }
    CHECK(peer_actor_export(&c.r, term_make_pid(EXPORTS + 1, 1), &wire) == PEER_FULL);
    CHECK(peer_actor_export(&c.r, term_make_pid(5, 1), &wire) == PEER_OK && wire.actor == 5);
    uint64_t last = EXPORTS;
    for (uint32_t i = 1; i <= EXPORTS; i += 2) {
        CHECK(peer_export_forget(&c.r, term_make_pid((uint16_t)i, 1)) == PEER_OK);
        CHECK(peer_actor_export(&c.r, term_make_pid((uint16_t)(EXPORTS + i), 1), &wire) == PEER_OK && wire.actor == ++last);
    }
    PeerActor old = {value_domain(1), 1};
    CHECK(peer_actor_import(&c.r, &old, &local) == PEER_STALE); /* forgotten ID never names the new local */
    c.r.next_export = UINT64_MAX - 1;
    CHECK(peer_export_forget(&c.r, term_make_pid(2, 1)) == PEER_OK);
    CHECK(peer_actor_export(&c.r, term_make_pid(20000, 1), &wire) == PEER_OK && wire.actor == UINT64_MAX - 1);
    CHECK(peer_export_forget(&c.r, term_make_pid(4, 1)) == PEER_OK);
    CHECK(peer_actor_export(&c.r, term_make_pid(20001, 1), &wire) == PEER_EXHAUSTED);
    CHECK(peer_actor_export(&c.r, term_make_pid(20001, 1), &wire) == PEER_EXHAUSTED && c.r.next_export == UINT64_MAX);
    /* Origin table: append-only for the VM lifetime, including disconnects. */
    uint32_t real = scale >= 16 ? ORIGINS : 4096; uint64_t compact; PeerRef ref, back;
    double started = seconds();
    for (uint32_t i = 0; i < real; i++) {
        ref = (PeerRef){ value_domain(2), 1 }; ref.domain.generation = (uint64_t)i + 10;
        CHECK(peer_ref_import(&c.r, &ref, &compact) == PEER_OK && compact >> 48 == i + 1);
    }
    double origin_seconds = seconds() - started;
    for (uint32_t i = real; i < ORIGINS - 1; i++) { origins[i] = value_domain(2); origins[i].generation = (uint64_t)i + 10; }
    c.r.origin_count = ORIGINS - 1;
    ref.domain.generation = UINT64_MAX; ref.serial = PEER_REF48_MAX;
    CHECK(peer_ref_import(&c.r, &ref, &compact) == PEER_OK && compact == UINT64_MAX);
    CHECK(peer_ref_export(&c.r, compact, &back) == PEER_OK && peer_domain_equal(&back.domain, &ref.domain));
    ref.domain.boot.bytes[0] ^= 1; CHECK(peer_ref_import(&c.r, &ref, &compact) == PEER_FULL);
    ref.domain = value_domain(2); ref.domain.generation = 10; ref.serial = 3;
    CHECK(peer_ref_import(&c.r, &ref, &compact) == PEER_OK && compact == (UINT64_C(1) << 48 | 3));
    CHECK(peer_registry_session_down(&c.r, &c.session) == 0 && c.r.origin_count == ORIGINS);
    printf("compact tables: %u proxy rounds x %u slots, all retired; %u real origin imports in %.2fs\n",
           rounds + 2, PROXIES, real, origin_seconds);
    printf("compact cost: proxy %zu B (x%u = %zu B), export %zu B, origin %zu B (x%u = %zu B, never freed)\n",
           sizeof(PeerProxy), PROXIES, sizeof(PeerProxy) * PROXIES, sizeof(PeerExport),
           sizeof(PeerDomain), ORIGINS, sizeof(PeerDomain) * ORIGINS);
    free(proxies); free(exports); free(origins); free(terms);
}

/* ---- wide fixtures with explicit domain instances and sessions ---- */
static void init_instance(DispatchFixture *f, ValueImage image, unsigned n, uint64_t boot, uint32_t routes) {
    memset(f, 0, sizeof *f); value_vm(&f->value, image); f->domain = value_domain(n); f->domain.generation = boot;
    uint8_t domain[44]; CHECK(peer_domain_write(&f->domain, domain, sizeof domain) == PEER_OK);
    Vm *vm = &f->value.g->vm; CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    PeerDispatchConfig c = {routes, 8, {f, transport_ready, reserve, publish, cancel, transport_fail}, 32, false};
    CHECK(peer_dispatch_install(vm, &c, &f->dispatch) == PEER_OK);
    for (unsigned i = 0; i < 3; i++) { f->value.actor[i] = actor_new(vm, 8192); CHECK(f->value.actor[i]); }
    CHECK(wide_bind_door(vm, f->value.actor[0]) == GOGO_OK);
}
static void connect_to(DispatchFixture *f, const PeerDomain *remote, unsigned epoch) {
    PeerRouteSpec *s = &f->specs[remote->domain - 1];
    *s = (PeerRouteSpec){ .remote = *remote, .session = value_id(100 + remote->domain), .connection = epoch,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF64 | PEER_CAP_WIDE | PEER_CAP_FLOAT,
        .max_frame = PEER_FRAME_MAX, .ref_bits = 64 };
    s->session.bytes[1] = (uint8_t)epoch; s->session.bytes[2] = (uint8_t)(epoch >> 8); s->session.bytes[3] = (uint8_t)(epoch >> 16);
    f->live[remote->domain - 1] = true;
    CHECK(peer_dispatch_route_up(f->dispatch, s, &f->routes[remote->domain - 1]) == PEER_OK);
}
static void disconnect_from(DispatchFixture *f, unsigned remote) {
    f->live[remote - 1] = false;
    CHECK(peer_dispatch_route_down(f->dispatch, f->routes[remote - 1]) == PEER_OK);
}
static void drain(DispatchFixture *f) {
    Vm *vm = &f->value.g->vm; term t;
    for (unsigned i = 0; i < 3; i++) {
        Actor *a = f->value.actor[i]; if (!a) continue;
        while (msg_receive(vm, a, &t)) {}
        heap_gc_tight(vm, a, 0, NULL, 0);
    }
}
static size_t used(DispatchFixture *f) { return va_used_bytes(&f->value.g->vm); }
static uint64_t slot_incarnation(DispatchFixture *f, unsigned actor) { return actor_id(f, actor) >> 16; }
static void put64(uint8_t *p, uint64_t n) { for (unsigned i = 0; i < 8; i++) { p[i] = (uint8_t)n; n >>= 8; } }

/* ActorIDs: actual slot reuse, the 48-bit incarnation ceiling and table exhaustion. */
static void wide_actor_ids(ValueImage image) {
    DispatchFixture a, b; init_instance(&a, image, 1, 2, 4); init_instance(&b, image, 2, 3, 4);
    connect_to(&a, &b.domain, 1); connect_to(&b, &a.domain, 1);
    Vm *vm = &b.value.g->vm; VmWide *w = wide_state(vm);
    uint64_t first = actor_id(&b, 2), previous = first; uint32_t slot = (uint16_t)first;
    unsigned cycles = 4096 * scale;
    for (unsigned i = 0; i < cycles; i++) {
        actor_exit(vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR);
        b.value.actor[2] = actor_new(vm, 32); CHECK(b.value.actor[2]);
        uint64_t id = actor_id(&b, 2);
        CHECK((uint16_t)id == slot && (id >> 16) == (previous >> 16) + 1); /* strictly increasing, same slot */
        CHECK(peer_dispatch_publish_actor(b.dispatch, b.value.actor[2]) == PEER_OK && peer_dispatch_exported(b.dispatch, id));
        CHECK(!peer_dispatch_exported(b.dispatch, previous));
        if (!(i % 1024)) {
            uint8_t stale[52]; address(&b, 2, stale); put64(stale + 44, first);
            CHECK(wide_message(&a.value.g->vm, a.value.actor[1], stale, 0, T_TRUE, WIDE_SEND) == 0);
            CHECK(deliver(&a, &b) == PEER_STALE && b.sent.type == PEER_GONE && deliver(&b, &a) == PEER_OK);
        }
        previous = id;
    }
    /* Last incarnation: usable, exported, then the slot retires permanently. */
    actor_exit(vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR);
    w->generations[slot] = WIDE_GENERATION_MAX - 1;
    b.value.actor[2] = actor_new(vm, 32); CHECK(b.value.actor[2] && slot_incarnation(&b, 2) == WIDE_GENERATION_MAX);
    uint64_t last = actor_id(&b, 2);
    CHECK(peer_dispatch_publish_actor(b.dispatch, b.value.actor[2]) == PEER_OK);
    CHECK(send_to(&a, 1, &b, 2, 0, term_from_int(7), WIDE_SEND) == 0 && deliver(&a, &b) == PEER_OK);
    CHECK(take(&b, 2) == term_from_int(7));
    uint8_t retired[52]; address(&b, 2, retired);
    actor_exit(vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR);
    CHECK(!wide_actor_available(vm, slot) && !peer_dispatch_exported(b.dispatch, last) && !b.dispatch->exports[slot]);
    b.value.actor[2] = actor_new(vm, 32); CHECK(b.value.actor[2] && (uint16_t)actor_id(&b, 2) != slot);
    CHECK(wide_message(&a.value.g->vm, a.value.actor[1], retired, 0, T_TRUE, WIDE_SEND) == 0);
    CHECK(deliver(&a, &b) == PEER_STALE && deliver(&b, &a) == PEER_OK);
    /* Retire every free slot: creation fails instead of wrapping any ID. */
    uint32_t live = 0; /* free table words carry the low tag bit (actor.c) */
    for (uint32_t s = 0; s < w->actors; s++) {
        if (vm->table[s] & 1u) w->generations[s] = WIDE_GENERATION_MAX; else live++;
    }
    uint32_t why = 0; CHECK(!actor_new_in_reason(vm, 32, 0, &why) && live == 3);
    printf("wide ActorIDs: %u reuses of one slot, last incarnation 2^48-1 retired, table exhaustion refuses (why %u)\n",
           cycles, why);
    finish_fixture(&a); finish_fixture(&b);
}

/* Ref64 serials, Link edge serials and route generations at UINT64_MAX. */
static void wide_counters(ValueImage image) {
    DispatchFixture a, b; init_instance(&a, image, 1, 2, 4); init_instance(&b, image, 2, 3, 4);
    connect_to(&a, &b.domain, 1); connect_to(&b, &a.domain, 1);
    Vm *va = &a.value.g->vm; Actor *watcher = a.value.actor[1];
    CHECK(peer_dispatch_publish_actor(b.dispatch, b.value.actor[2]) == PEER_OK);
    va->next_ref = UINT64_MAX - 1; uint32_t why = 0; term refs[2]; uint64_t serial;
    for (unsigned i = 0; i < 2; i++) {
        refs[i] = sig_monitor_value(va, watcher, pid(&a, &b, 2), &why); CHECK(refs[i] != T_NIL);
        CHECK(wide_ref_local(va, watcher, refs[i], &serial) && serial == UINT64_MAX - 1 + i);
        CHECK(deliver(&a, &b) == PEER_OK);
    }
    CHECK(sig_monitor_value(va, watcher, pid(&a, &b, 2), &why) == T_NIL && why == R_SYSTEM_LIMIT);
    CHECK(peer_dispatch_watches(a.dispatch) == 2 && peer_dispatch_watches(b.dispatch) == 2);
    CHECK(wide_ref_new(va, watcher, &why) == T_NIL && why == R_SYSTEM_LIMIT); /* never wraps to 0/1 */
    /* Existing Refs still travel after the allocator is exhausted. */
    uint8_t last_ref[52]; CHECK(wide_ref_address(va, UINT64_MAX, last_ref));
    term held; CHECK(wide_new(va, watcher, K_WIDE_REF, last_ref, &held) == R_NORMAL);
    CHECK(send_to(&a, 1, &b, 2, 0, held, WIDE_SEND) == 0 && deliver(&a, &b) == PEER_OK);
    b.capture = true; b.captured_n = 0;
    actor_exit(&b.value.g->vm, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
    CHECK(b.captured_n == 2);
    for (unsigned i = 0; i < 2; i++) CHECK(peer_dispatch_receive(a.dispatch, a.routes[1], &b.captured[i]) == PEER_OK);
    CHECK(!peer_dispatch_watches(a.dispatch) && !peer_dispatch_watches(b.dispatch)); b.capture = false;
    b.value.actor[2] = actor_new(&b.value.g->vm, 8192); CHECK(b.value.actor[2]);
    CHECK(peer_dispatch_publish_actor(b.dispatch, b.value.actor[2]) == PEER_OK);
    /* Link edge serials: the last one is used, then new links are refused. */
    a.dispatch->next_link = UINT64_MAX;
    uint8_t target[52]; address(&b, 2, target); term linked; /* the PID must live in the linker's heap */
    CHECK(wide_new(va, a.value.actor[2], K_PID, target, &linked) == R_NORMAL);
    CHECK(sig_link_value(va, a.value.actor[2], linked) && a.payload[16] == 0xff && a.payload[23] == 0xff);
    CHECK(deliver(&a, &b) == PEER_OK && !a.dispatch->next_link);
    CHECK(!sig_link_value(va, watcher, pid(&a, &b, 2)) && peer_dispatch_watches(a.dispatch) == 1);
    /* Route generations: the last token is valid; the slot then retires. */
    Route *r = &a.dispatch->routes[a.routes[1].slot]; uint32_t first = a.routes[1].slot;
    disconnect_from(&a, 2); CHECK(!peer_dispatch_watches(a.dispatch)); drain(&a);
    r->generation = UINT64_MAX - 1;
    connect_to(&a, &b.domain, 2); CHECK(a.routes[1].slot == first && a.routes[1].generation == UINT64_MAX);
    PeerRouteToken last = a.routes[1];
    disconnect_from(&a, 2); CHECK(peer_dispatch_route_down(a.dispatch, last) == PEER_STALE);
    connect_to(&a, &b.domain, 3); CHECK(a.routes[1].slot != first);
    disconnect_from(&a, 2);
    for (uint32_t i = 0; i < a.dispatch->nroutes; i++) if (!a.dispatch->routes[i].active) a.dispatch->routes[i].generation = UINT64_MAX;
    a.live[1] = true; a.specs[1].connection = 4;
    CHECK(peer_dispatch_route_up(a.dispatch, &a.specs[1], &a.routes[1]) == PEER_FULL);
    a.live[1] = false;
    puts("wide counters: Ref64 2^64-1 then SystemLimit with forwarding intact, last Link serial, retired route slots");
    finish_fixture(&a); finish_fixture(&b);
}

/* Sustained create/exit churn across three VMs, session churn across peers
 * and domain restarts (new origin instances), with memory checkpoints. */
static void sustained_churn(ValueImage image) {
    DispatchFixture a, b, c; uint64_t c_boot = 100;
    init_instance(&a, image, 1, 2, 4); init_instance(&b, image, 2, 3, 4); init_instance(&c, image, 3, c_boot, 4);
    unsigned epoch = 1;
    connect_to(&a, &b.domain, epoch); connect_to(&a, &c.domain, epoch); connect_to(&b, &a.domain, epoch);
    connect_to(&b, &c.domain, epoch); connect_to(&c, &a.domain, epoch); connect_to(&c, &b.domain, epoch);
    unsigned rounds = 2048 * scale, restarts = 0, reconnects = 0;
    /* Checkpoints alternate between C freshly restarted (phase 0) and C after
     * 128 rounds of work (phase 1). Every later checkpoint must equal the
     * first one of its phase exactly: VM allocator bytes of A, B and C, and
     * host bytes of all three VMs together. Every C instance must also reach
     * its teardown with exactly the first instance's bytes, and free all of
     * them (value_finish checks zero host bytes). */
    size_t first[2][4] = {{0}}, deviation = 0, checkpoints = 0, c_end[2] = {0};
    bool seen[2] = {false, false};
    uint64_t sent_messages = 0; double started = seconds();
    for (unsigned round = 1; round <= rounds; round++) {
        Vm *vb = &b.value.g->vm, *vc = &c.value.g->vm;
        /* B creates and publishes an Actor; A and C learn its PID from messages. */
        b.value.actor[2] = actor_new(vb, 64); CHECK(b.value.actor[2]);
        CHECK(peer_dispatch_publish_actor(b.dispatch, b.value.actor[2]) == PEER_OK);
        uint8_t x[52]; address(&b, 2, x);
        CHECK(send_to(&b, 1, &a, 0, 0, pid(&b, &b, 2), WIDE_SEND) == 0 && deliver(&b, &a) == PEER_OK);
        CHECK(send_to(&a, 1, &b, 2, 0, term_from_int((int32_t)round), WIDE_SEND) == 0 && deliver(&a, &b) == PEER_OK);
        CHECK(send_to(&a, 1, &c, 0, 0, pid(&a, &b, 2), WIDE_SEND) == 0 && deliver(&a, &c) == PEER_OK);
        CHECK(send_to(&c, 1, &b, 2, 0, T_TRUE, WIDE_SEND) == 0 && deliver(&c, &b) == PEER_OK);
        uint32_t why = 0;
        CHECK(sig_monitor_value(vc, c.value.actor[1], pid(&c, &b, 2), &why) != T_NIL && deliver(&c, &b) == PEER_OK);
        CHECK(peer_dispatch_watches(b.dispatch) == 1);
        actor_exit(vb, b.value.actor[2], R_NORMAL, T_EMPTYSTR); b.value.actor[2] = NULL;
        CHECK(b.sent.type == PEER_DOWN && deliver(&b, &c) == PEER_OK);
        CHECK(!peer_dispatch_watches(b.dispatch) && !peer_dispatch_watches(c.dispatch));
        CHECK(wide_message(&a.value.g->vm, a.value.actor[1], x, 0, T_TRUE, WIDE_SEND) == 0);
        CHECK(deliver(&a, &b) == PEER_STALE && b.sent.type == PEER_GONE && deliver(&b, &a) == PEER_OK);
        sent_messages += 7;
        drain(&a); drain(&b); drain(&c);
        if (!(round % 64)) { /* session churn A<->B: new connection/session generation */
            epoch++; reconnects++;
            disconnect_from(&a, 2); disconnect_from(&b, 1);
            connect_to(&a, &b.domain, epoch); connect_to(&b, &a.domain, epoch);
        }
        if (!(round % 256)) { /* restart C: a new domain instance (origin) for A and B */
            size_t end_used = used(&c), end_host = c.value.allocated;
            if (!restarts) { c_end[0] = end_used; c_end[1] = end_host; }
            CHECK(end_used == c_end[0] && end_host == c_end[1]);
            disconnect_from(&a, 3); disconnect_from(&b, 3); finish_fixture(&c);
            init_instance(&c, image, 3, ++c_boot, 4); restarts++;
            connect_to(&c, &a.domain, epoch); connect_to(&c, &b.domain, epoch);
            connect_to(&a, &c.domain, epoch); connect_to(&b, &c.domain, epoch);
        }
        if (!(round % 128)) {
            CHECK(!peer_dispatch_pending(a.dispatch) && !peer_dispatch_pending(b.dispatch));
            size_t now[4] = {used(&a), used(&b), used(&c), a.value.allocated + b.value.allocated + c.value.allocated};
            unsigned phase = (round / 128) % 2; checkpoints++;
            if (!seen[phase]) { memcpy(first[phase], now, sizeof now); seen[phase] = true; }
            for (unsigned k = 0; k < 4; k++) {
                size_t d = now[k] > first[phase][k] ? now[k] - first[phase][k] : first[phase][k] - now[k];
                if (d > deviation) deviation = d;
            }
            CHECK(!memcmp(now, first[phase], sizeof now)); /* no per-Actor/origin/session growth */
        }
    }
    double elapsed = seconds() - started;
    printf("wide churn: %u rounds, %u remote Actors created/exited, %llu frames, %u session reconnects, "
           "%u domain restarts in %.1f ms\n", rounds, rounds, (unsigned long long)sent_messages, reconnects, restarts, elapsed * 1e3);
    printf("wide churn memory: %zu checkpoints, max deviation %zu B; VM bytes A %zu, B %zu, C %zu/%zu (fresh/working); "
           "host bytes A+B+C %zu/%zu; each C instance ends at %zu VM / %zu host B and frees all\n",
           checkpoints, deviation, first[1][0], first[1][1], first[0][2], first[1][2], first[0][3], first[1][3],
           c_end[0], c_end[1]);
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}

/* Measured bytes per configured route/call/watch and per queued remote PID. */
static size_t install_bytes(ValueImage image, uint32_t routes, uint32_t calls, uint32_t watches) {
    DispatchFixture f; memset(&f, 0, sizeof f); value_vm(&f.value, image);
    PeerDomain d = value_domain(9); uint8_t domain[44]; CHECK(peer_domain_write(&d, domain, sizeof domain) == PEER_OK);
    Vm *vm = &f.value.g->vm; CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    PeerDispatchConfig c = {routes, calls, {&f, transport_ready, reserve, publish, cancel, transport_fail}, watches, false};
    size_t before = va_used_bytes(vm);
    CHECK(peer_dispatch_install(vm, &c, &f.dispatch) == PEER_OK);
    size_t bytes = va_used_bytes(vm) - before;
    peer_dispatch_stop(f.dispatch); value_finish(&f.value); return bytes;
}
static void memory_costs(ValueImage image) {
    size_t base = install_bytes(image, 1, 1, 0);
    double route = (double)(install_bytes(image, 1025, 1, 0) - base) / 1024;
    double call = (double)(install_bytes(image, 1, 1025, 0) - base) / 1024;
    double watch = (double)(install_bytes(image, 1, 1, 1024) - base) / 1024;
    CHECK(route >= sizeof(Route) && call >= sizeof(Pending) && watch >= sizeof(Watch));
    /* N messages to C's door, each carrying a distinct remote (B-domain) PID. */
    DispatchFixture a, b, c; init_instance(&a, image, 1, 2, 4); init_instance(&b, image, 2, 3, 4); init_instance(&c, image, 3, 4, 4);
    connect_to(&a, &b.domain, 1); connect_to(&a, &c.domain, 1); connect_to(&c, &b.domain, 1); connect_to(&c, &a.domain, 1);
    enum { N = 1024 };
    uint8_t remote[52]; address(&b, 1, remote); Vm *va = &a.value.g->vm;
    size_t before = used(&c), host_before = c.value.allocated;
    for (uint64_t i = 0; i < N; i++) {
        put64(remote + 44, (i + 1000) << 16 | 7); term t;
        CHECK(wide_new(va, a.value.actor[1], K_PID, remote, &t) == R_NORMAL);
        CHECK(send_to(&a, 1, &c, 0, 0, t, WIDE_SEND) == 0 && deliver(&a, &c) == PEER_OK);
        if (!(i % 64)) heap_gc_tight(va, a.value.actor[1], 0, NULL, 0);
    }
    double queued = (double)(used(&c) - before) / N;
    drain(&c);
    size_t after = used(&c);
    CHECK(!peer_dispatch_pending(c.dispatch) && !peer_dispatch_watches(c.dispatch));
    printf("wide cost: route %.1f B (sizeof %zu), pending call %.1f B (sizeof %zu), watch %.1f B (sizeof %zu), "
           "export+incarnation %zu B per local Actor slot, dispatcher base %zu B\n",
           route, sizeof(Route), call, sizeof(Pending), watch, sizeof(Watch),
           sizeof(uint64_t) * 2, base);
    long vm_delta = (long)after - (long)before, host_delta = (long)c.value.allocated - (long)host_before;
    printf("wide cost: queued message with one remote PID %.1f B; after receiving all %u and GC: %+ld B VM, "
           "%+ld B host (%.1f B retained per remote Actor)\n",
           queued, (unsigned)N, vm_delta, host_delta, vm_delta > 0 ? (double)vm_delta / N : 0.0);
    CHECK(vm_delta <= 0 && host_delta <= 0); /* nothing retained per remote identity */
    finish_fixture(&a); finish_fixture(&b); finish_fixture(&c);
}

int main(void) {
    const char *s = getenv("GOGO_PEER_CHURN_SCALE");
    if (s && *s) { long n = strtol(s, NULL, 10); CHECK(n >= 1 && n <= 100000); scale = (unsigned)n; }
    ValueImage image = value_image();
    compact_tables(); wide_actor_ids(image); wide_counters(image); sustained_churn(image); memory_costs(image);
    free(image.data); printf("peer identity churn/capacity (scale %u): 5 groups passed\n", scale); return 0;
}
