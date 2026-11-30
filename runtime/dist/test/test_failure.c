/* White-box fault injection: use the real codec/hooks at sequence boundaries
 * without billions of packets. Built both with host and ESP/MCU word limits. */
#include "test.h"
#include "test_host.h"
#include "../dist.c"

static Vm v;
static VmBoard board;
static DistState ds;
static Link link, *links[1];
static Watch watch;
static Pending pending;
static Proxy proxy;
static term exported_pid;
static uint8_t scratch[DIST_FRAME_MAX];
static Actor *owner, *client;
static int writes, closes;
static bool accepts;

static bool write_frame(Vm *vm, void *ctx, const uint8_t *d, uint32_t n) {
    (void)vm; (void)ctx; (void)d; (void)n;
    writes++;
    return accepts;
}
static void release_frame(Vm *vm, void *ctx) { (void)vm; (void)ctx; }
static const DistCarrier carrier = { .write = write_frame, .release = release_frame };
static int open_port(Vm *vm, Port *p, uint16_t i, const int32_t *cfg, uint32_t n) {
    (void)vm; (void)p; (void)i; (void)cfg; (void)n;
    return 0;
}
static void close_port(Vm *vm, Port *p) { closes++; n_close(vm, p); }
static const PortDriver driver = { .name = "test-node", .open = open_port, .close = close_port };

static void setup(bool carried) {
    memset(&ds, 0, sizeof ds);
    memset(&link, 0, sizeof link);
    memset(&watch, 0, sizeof watch);
    memset(&pending, 0, sizeof pending);
    memset(&proxy, 0, sizeof proxy);
    writes = closes = 0;
    accepts = true;
    CHECK_EQ(test_vm_init(&v, NULL, 8), 0);
    board = test_board;
    board.dist_carrier = &carrier;
    v.board = &board;
    owner = actor_new(&v, 32);
    client = actor_new(&v, 32);
    CHECK(owner && client);
    /* Allocate exit-code storage before the failure injection. */
    CHECK(actor_charge(&v, owner, 0));
    CHECK(actor_charge(&v, client, 0));
    term p = port_open_with(&v, owner, &driver, NULL, 0);
    CHECK(p != T_NIL);
    link.port = port_at(&v, term_pid_slot(p) - v.port_base);
    link.peer = 2;
    link.self = 1;
    link.carried = carried;
    hmac_key(&link.key, (const uint8_t *)"test-key", 8);
    links[0] = &link;
    exported_pid = client->id;
    ds.exports = &exported_pid; ds.nexp = 1;
    ds.self = 1; ds.links = links; ds.nlinks = 1;
    ds.watches = &watch; ds.nwatch = 1;
    ds.calls = &pending; ds.ncalls = 1;
    ds.proxies = &proxy; ds.nprox = 1;
    ds.scratch = scratch;
    ds.hooks.exited = h_exited;
    v.dist = &ds.hooks;
}

static void finish(void) {
    v.va.limit = 0;
    v.runq_head = v.runq_tail = NULL;
    actor_exit(&v, owner, R_NORMAL, T_EMPTYSTR);
    actor_exit(&v, client, R_NORMAL, T_EMPTYSTR);
    vm_reserve_release(&v);
}

static void down(void) {
    watch = (Watch){ .kind = W_MON_IN, .node = 2, .local = client->id,
                     .peer = term_make_pid(3, 1), .serial = 42 };
    h_exited(&v, client, R_NORMAL);
}

static void failed(void) {
    CHECK(owner->flags & AF_EXIT_PENDING);
    CHECK(route(&ds, 2) == NULL);
    CHECK_EQ(closes, 0);           /* never close recursively in a send */
}

TEST(dist_carrier_pending_handoff) {
    uint8_t frame[66] = {64, 0}, prefix[DIST_FRAME_MAX];
    memset(frame + 2, 'p', sizeof frame - 2);
    setup(true);
    for (uint32_t cut = 1; cut < sizeof frame; cut++) {
        CHECK(feed(&v, &ds, &link, frame, cut));
        CHECK_EQ(dist_carried_pending_take(&v, link.port, prefix), cut);
        CHECK(memcmp(prefix, frame, cut) == 0);
        CHECK_EQ(link.hb_n, 0);
        CHECK(link.rx == NULL);
        CHECK_EQ(dist_carried_pending_take(&v, link.port, prefix), 0);
        /* The VM parser is reset: a future complete reactor frame starts
         * at its own length prefix, not the old partial body. */
        CHECK(feed(&v, &ds, &link, frame, 1));
        CHECK_EQ(link.hb_n, 1);
        CHECK_EQ(dist_carried_pending_take(&v, link.port, prefix), 1);
    }
    finish();
}

TEST(dist_control_carrier_refusal) {
    setup(true);
    accepts = false;
    down();
    CHECK_EQ(watch.kind, W_FREE);
    CHECK_EQ(writes, 1);
    failed();
    accepts = true;
    down();
    CHECK_EQ(writes, 1);           /* failed route cannot revive */
    CHECK(feed(&v, &ds, &link, (const uint8_t *)"\xff\xff", 2));
    CHECK_EQ(link.rx_last, 0);     /* no input after local failure */
    finish();
    CHECK_EQ(closes, 1);

    setup(true);
    accepts = false;
    proxy = (Proxy){ .node = 2, .remote = term_make_pid(3, 1), .gen = 1 };
    watch = (Watch){ .kind = W_LINK, .node = 2, .local = client->id,
                     .peer = proxy_term(&ds, &proxy) };
    h_exited(&v, client, R_KILLED); /* EXIT takes the same fail-close path */
    CHECK_EQ(writes, 1);
    failed();
    finish();
}

TEST(dist_control_success) {
    setup(true);
    down();
    CHECK_EQ(writes, 1);
    CHECK(!(owner->flags & AF_EXIT_PENDING));
    CHECK(route(&ds, 2) == &link);
    finish();
}

TEST(dist_chunk_mailbox_full) {
    setup(false);
    owner->max_words = owner->mem_words; /* no space for a Chunk */
    down();
    failed();
    finish();
}

TEST(dist_chunk_allocation_failure) {
    setup(false);
    v.va.limit = v.va.used;
    down();
    failed();
    finish();
}

TEST(dist_sequence_boundary) {
    for (int accept = 0; accept < 2; accept++) {
        for (int carried = 0; carried < 2; carried++) {
            setup(carried != 0);
            accepts = accept != 0;
            link.tx = UINT32_MAX - 1u;
            down();
            failed();
            CHECK_EQ(writes, 0);   /* no terminal frame needed to end locally */
            CHECK_EQ(link.tx, UINT32_MAX - 1u);
            CHECK(owner->mbox_head == NULL);
            finish();
        }
    }
}

TEST(dist_sequence_already_exhausted) {
    setup(true);
    link.tx = UINT32_MAX;
    down();
    failed();
    CHECK_EQ(writes, 0);
    finish();
}

TEST(dist_down_oom_fails_watcher) {
    setup(true);
    v.va.limit = v.va.used;
    CHECK(!down_to(&v, client, 42, term_make_pid(DIST_SLOT_BASE, 1), R_NO_CONNECTION));
    CHECK(client->flags & AF_EXIT_PENDING);
    finish();
}

TEST(dist_call_oom_fails_caller) {
    setup(true);
    pending = (Pending){ .caller = client->id, .node = 2, .serial = 42 };
    v.va.limit = v.va.used;
    calls_fail(&v, &ds, 2);
    CHECK_EQ(pending.caller, 0);
    CHECK(client->flags & AF_EXIT_PENDING);
    finish();
}

TEST(dist_exit_oom_fails_trapping_actor) {
    setup(true);
    sig_set_trap(client, true);
    v.va.limit = v.va.used;
    CHECK(!exit_to(&v, client, term_make_pid(DIST_SLOT_BASE, 1), R_NO_CONNECTION));
    CHECK(client->flags & AF_EXIT_PENDING);
    finish();
}

TEST(dist_hello_refusal) {
    setup(true);
    accepts = false;
    hello(&v, &link, (const uint8_t *)"hello", 5);
    failed();
    finish();
}

TEST(dist_monitor_request_refusal) {
    setup(true);
    accepts = false;
    proxy = (Proxy){ .node = 2, .remote = term_make_pid(3, 1), .gen = 1 };
    CHECK(h_monitor(&v, client, proxy_term(&ds, &proxy), 42));
    failed();
    finish();
}

TEST(dist_relay_control_refusal) {
    setup(true);
    accepts = false;
    Link incoming = { .peer = 3 };
    uint8_t frame[HDR + 20] = { F_DOWN, 0 };
    wr16(frame + 2, 2); wr16(frame + 4, 3);
    frame_in(&v, &ds, &incoming, frame, sizeof frame);
    CHECK_EQ(writes, 1);
    failed();
    finish();
}

TEST(dist_sequence_last_usable) {
    setup(true);
    link.tx = UINT32_MAX - 2u;
    down();
    CHECK_EQ(writes, 1);
    CHECK_EQ(link.tx, UINT32_MAX - 1u);
    CHECK(route(&ds, 2) == &link);
    down();
    failed();
    CHECK_EQ(writes, 1);
    finish();
}

TEST(dist_failure_fans_out_on_owner_exit) {
    setup(true);
    accepts = false;
    proxy = (Proxy){ .node = 2, .remote = term_make_pid(3, 1), .gen = 1 };
    term peer = proxy_term(&ds, &proxy);
    watch = (Watch){ .kind = W_MON_OUT, .node = 2, .local = client->id, .peer = peer, .serial = 42 };
    pending = (Pending){ .caller = client->id, .node = 2, .serial = 43 };
    uint32_t fields[] = { client->id, proxy.remote, 42, 0 };
    control(&v, &ds, 2, F_MONITOR, fields, 4);
    failed();
    CHECK(client->mbox_head == NULL);
    /* Exactly the deferred owner teardown the scheduler performs. */
    actor_exit(&v, owner, R_NORMAL, T_EMPTYSTR);
    CHECK_EQ(closes, 1);
    CHECK_EQ(watch.kind, W_FREE);
    CHECK_EQ(pending.caller, 0);
    CHECK_EQ(proxy.node, 0);
    CHECK(client->mbox_head && client->mbox_head->next);
    Msg *m = client->mbox_head;
    CHECK_EQ(m->data[1], TYPE_DOWNMSG);
    CHECK_EQ(term_to_int(m->data[7]), R_NO_CONNECTION);
    CHECK(m->next->flags & MSG_FAILED);
    actor_exit(&v, client, R_NORMAL, T_EMPTYSTR);
    vm_reserve_release(&v);
}

TEST(dist_closed_oom_fails_owner) {
    setup(true);
    v.va.limit = v.va.used;
    link_ended(&v, link.port, GOGO_E_RESET);
    CHECK(owner->flags & AF_EXIT_PENDING);
    CHECK_EQ(closes, 1);
    finish();
}
