#include "value_fixture.h"
#include "../../../vm/wide.h"
#include "../../../net/net_int.h"

/* Use the tracked embedding allocator: the legacy net test host deliberately
 * forgets live test arenas, so it cannot establish leak-free VM teardown. */
typedef struct NetFixture { ValueFixture value; uint64_t now; } NetFixture;
static uint64_t now(void *ctx) { return ((NetFixture *)ctx)->now; }
static bool mac(void *ctx, uint8_t out[6]) { (void)ctx; memset(out, 1, 6); out[0] = 2; return true; }
static bool link_up(void *ctx) { (void)ctx; return true; }
static int send_frame(void *ctx, const uint8_t *data, uint32_t n) { (void)ctx; (void)data; (void)n; return 0; }
static void report(void *ctx, bool up, uint32_t ip, uint32_t gw, uint32_t dns) {
    (void)ctx; (void)up; (void)ip; (void)gw; (void)dns;
}
static void set_address(Vm *vm, Actor *owner, term netif) {
    CHECK(owner->sp-owner->hp >= 6);
    uint32_t at = owner->hp; owner->hp += 6;
    owner->mem[at] = hdr_make(6, K_STRUCT); owner->mem[at+1] = TYPE_NET_SETADDR;
    owner->mem[at+2] = term_from_int(0x0a000002); owner->mem[at+3] = term_from_int(-256);
    owner->mem[at+4] = owner->mem[at+5] = term_from_int(0);
    port_command(vm, owner, netif, term_from_ref(at));
}
static unsigned messages(const Actor *a) {
    unsigned n = 0; for (const Msg *m = a->mbox_head; m; m = m->next) n++; return n;
}
static void subscriber(unsigned mode) {
    NetFixture f; value_init(&f.value); f.now = 1000; f.value.g->uh.now_ms = now;
    Vm *vm = &f.value.g->vm;
    uint8_t domain[44] = {0}; domain[0] = 1; domain[16] = 2; domain[36] = 3;
    CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    const NetIf nif = { .mac = mac, .link_up = link_up, .send = send_frame, .report = report };
    const VmBoard board = { .netif = &nif }; NetState ns;
    vm->board = &board; net_install(vm, &ns);
    Actor *owner = actor_new(vm, 256), *s = actor_new(vm, 256); CHECK(owner && s);
    term netif = port_open_with(vm, owner, &net_netif_driver, NULL, 0), old = s->id;
    CHECK(term_is_pid(netif) && netif != T_ZEROPID); CHECK(port_subscribe(vm, s));
    if (mode) {
        if (mode == 2) va_set_limit(vm, vm->va.used);
        set_address(vm, owner, netif); va_set_limit(vm, 0);
        CHECK(messages(s) == (mode == 1 ? 1u : 0u)); CHECK((ns.sub_owed != 0) == (mode == 2));
    }
    for (unsigned i = 0; i < 4096; i++) {
        actor_exit(vm, s, R_NORMAL, T_EMPTYSTR); s = actor_new(vm, 256); CHECK(s);
    }
    CHECK(s->id == old && net_subs_used(&ns) == 1);
    if (mode == 1) {
        CHECK(port_subscribe(vm, s)); /* establish new subscription, including initial Up */
    } else {
        if (!mode) set_address(vm, owner, netif);
        else { f.now += 50; CHECK(port_work_pending(vm)); port_drain(vm, f.now); }
        CHECK(!messages(s) && !net_subs_used(&ns) && !ns.sub_owed);
        CHECK(port_subscribe(vm, s));
    }
    CHECK(messages(s) == 1 && s->mbox_head->data[1] == TYPE_NET_UP);
    CHECK(port_subscribe(vm, s) && messages(s) == 1); /* current duplicate remains idempotent */
    net_uninstall(vm); value_finish(&f.value); /* allocator verifies every byte released */
}
int main(void) {
    subscriber(0); subscriber(1); subscriber(2);
    puts("wide native network subscriber: 3 passed, 0 failed"); return 0;
}
