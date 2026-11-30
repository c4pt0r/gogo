/* Real sockets in separate VMs must never share a connection slot. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "test.h"
#include "hostnet.h"
#include "actor.h"
#include "msg.h"
#include "signals.h"
#include "opcodes.h"
#include "host.h"
#include "dist.h"
#include "wide.h"
#include "../../../runtime/server/reactor.h"
#include <netinet/in.h>
#include <pthread.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* A per-fixture host: unlike test_host's shared allocation counters this
 * can also be used by separate owner threads. Reclaim allocator chunks
 * after the fixture's actors and ports have ended. */
typedef struct Block { struct Block *next; size_t size; } Block;
typedef struct Fixture { Vm vm; Actor *owner; Block *blocks; } Fixture;

static void *h_alloc(void *ctx, size_t n) {
    Fixture *f = ctx;
    Block *b = malloc(sizeof *b + n);
    if (!b) return NULL;
    b->next = f->blocks;
    b->size = n;
    f->blocks = b;
    return b + 1;
}

static void h_free(void *ctx, void *p, size_t n) {
    (void)n;
    Fixture *f = ctx;
    Block *b = (Block *)p - 1, **at = &f->blocks;
    while (*at && *at != b) at = &(*at)->next;
    if (!*at) abort();
    *at = b->next;
    free(b);
}

static uint64_t h_now(void *ctx) {
    (void)ctx;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static const gogo_host host = { .size = sizeof(gogo_host), .alloc = h_alloc, .free = h_free, .now_ms = h_now };
static const VmBoard board;

static bool fixture_init(Fixture *f) {
    memset(f, 0, sizeof *f);
    if (vm_init(&f->vm, &host, f, &board, 8) != 0) return false;
    f->owner = actor_new(&f->vm, 32);
    if (!f->owner) return false;
    return hostnet_install(&f->vm);
}

static void fixture_free(Fixture *f) {
    if (f->owner) actor_exit(&f->vm, f->owner, R_NORMAL, T_EMPTYSTR);
    vm_reserve_release(&f->vm);
    if (!hostnet_uninstall(&f->vm)) abort();
    while (f->blocks) {
        Block *b = f->blocks;
        f->blocks = b->next;
        free(b);
    }
}

static int listener(uint16_t *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    if (bind(fd, (struct sockaddr *)&a, n) || listen(fd, 8) || getsockname(fd, (struct sockaddr *)&a, &n)) {
        close(fd);
        return -1;
    }
    *port = ntohs(a.sin_port);
    return fd;
}

static int accept_wait(int fd) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    return poll(&p, 1, 2000) > 0 ? accept(fd, NULL, NULL) : -1;
}

static term dial(Fixture *f, uint16_t port) {
    int32_t cfg[] = { 0x7F000001, port, 2000 };
    return port_open_with(&f->vm, f->owner, &hostnet_tcp_driver, cfg, 3);
}

/* Native helpers inspect mailbox blocks without treating their offsets as
 * Actor heap references. Compact fixtures still exercise the v1 layout. */
static term message_port(Vm *vm, const Msg *m, term t) {
#if GOGO_WIDE_IDENTITY
    if (wide_state(vm)) {
        if (!term_is_ref(t) || term_ref_off(t) + WIDE_ID_WORDS > m->words) return T_NIL;
        const uint32_t *object = m->data + term_ref_off(t);
        const uint8_t *id = wide_body(object);
        if (!id || hdr_kind(object[0]) != K_PORT_PID) return T_NIL;
        Port *p = wide_port_lookup(vm, id);
        return p ? p->id : T_NIL;
    }
#else
    (void)vm; (void)m;
#endif
    return t;
}

static bool chunk_wait(Fixture *f, term from, char value) {
    uint64_t until = h_now(NULL) + 2000u;
    do {
        if (port_due_now(&f->vm)) port_drain(&f->vm, vm_now(&f->vm));
        for (Msg *m = f->owner->mbox_head; m; m = m->next) {
            if (m->words < 7 || m->data[1] != TYPE_CHUNK) continue;
            if (message_port(&f->vm, m, m->data[2]) != from || !term_is_ref(m->data[6])) return false;
            uint32_t off = term_ref_off(m->data[6]);
            return off + 2u < m->words && m->data[off + 1u] == 1u && *(char *)&m->data[off + 2u] == value;
        }
        struct timespec pause = { .tv_nsec = 1000000 };
        nanosleep(&pause, NULL);
    } while (h_now(NULL) < until);
    return false;
}

TEST(hostnet_two_vms_same_slot) {
    Fixture a, b;
    CHECK(fixture_init(&a));
    CHECK(fixture_init(&b));
    uint16_t port = 0;
    int srv = listener(&port);
    CHECK(srv >= 0);
    if (srv < 0) return;
    term ca = dial(&a, port);
    int pa = accept_wait(srv);
    term cb = dial(&b, port);
    int pb = accept_wait(srv);
    CHECK(ca != T_NIL && cb != T_NIL && pa >= 0 && pb >= 0);
    CHECK_EQ(ca, cb);   /* equal numeric port PIDs, different VM owners */
    if (pa >= 0 && pb >= 0) {
        CHECK_EQ(write(pa, "a", 1), 1);
        CHECK_EQ(write(pb, "b", 1), 1);
        CHECK(chunk_wait(&a, ca, 'a'));
        CHECK(chunk_wait(&b, cb, 'b'));
    }
    fixture_free(&a);
    /* Removing a's source and freeing its tables must not close b. */
    if (pb >= 0) {
        term value;
        while (msg_receive(&b.vm, b.owner, &value)) {}
        CHECK_EQ(write(pb, "c", 1), 1);
        CHECK(chunk_wait(&b, cb, 'c'));
    }
    fixture_free(&b);
    if (pa >= 0) close(pa);
    if (pb >= 0) close(pb);
    close(srv);
}

static const Msg *event_wait(Fixture *f, uint32_t type) {
    uint64_t until = h_now(NULL) + 2000u;
    do {
        if (port_due_now(&f->vm)) port_drain(&f->vm, vm_now(&f->vm));
        for (Msg *m = f->owner->mbox_head; m; m = m->next) {
            if (m->words >= 2 && m->data[1] == type) return m;
        }
        struct timespec pause = { .tv_nsec = 1000000 };
        nanosleep(&pause, NULL);
    } while (h_now(NULL) < until);
    return NULL;
}

static bool read_byte(int fd, char want) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    char got = 0;
    return poll(&p, 1, 2000) > 0 && read(fd, &got, 1) == 1 && got == want;
}

/* tcp_listen doesn't expose bind(0). Reserve a candidate through the
 * kernel, then retry if another process binds it before the VM does. */
static term listen_vm(Fixture *f, uint16_t *port) {
    for (int i = 0; i < 8; i++) {
        int fd = listener(port);
        if (fd < 0) return T_NIL;
        close(fd);
        int32_t cfg[] = { *port };
        term p = port_open_with(&f->vm, f->owner, &hostnet_listen_driver, cfg, 1);
        if (p != T_NIL) return p;
    }
    return T_NIL;
}

static int connect_to(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) return fd;
    close(fd);
    return -1;
}

static term accept_vm(Fixture *f) {
    const Msg *m = event_wait(f, TYPE_NET_ACCEPTED);
    if (!m || m->words < 3) return T_NIL;
    term conn = message_port(&f->vm, m, m->data[2]);
    return port_handoff(&f->vm, f->owner, conn, f->owner->id) ? conn : T_NIL;
}

#if GOGO_WIDE_IDENTITY
static bool fixture_wide(Fixture *f, uint8_t domain) {
    memset(f, 0, sizeof *f);
    if (vm_init(&f->vm, &host, f, &board, 8) != 0) return false;
    const uint8_t id[WIDE_DOMAIN_BYTES] = {[0] = 1, [16] = 2, [32] = domain, [36] = 1};
    if (wide_vm_init(&f->vm, id) != GOGO_E_OK) return false;
    f->owner = actor_new(&f->vm, 32);
    return f->owner && hostnet_install(&f->vm);
}
TEST(hostnet_wide_port_messages) {
    Fixture a, b; CHECK(fixture_wide(&a, 1)); CHECK(fixture_wide(&b, 2));
    uint16_t port; CHECK(listen_vm(&a, &port) != T_NIL);
    term client = dial(&b, port); CHECK(client != T_NIL);
    const Msg *connected = event_wait(&b, TYPE_NET_CONNECTED); CHECK(connected && connected->words == 2);
    term server = accept_vm(&a); CHECK(server != T_NIL);
    const Msg *accepted = event_wait(&a, TYPE_NET_ACCEPTED);
    CHECK(accepted && accepted->words == 3u+WIDE_ID_WORDS);
    if (!accepted) abort();
    const uint8_t *address = wide_body(accepted->data+term_ref_off(accepted->data[2])); CHECK(address);
    uint8_t saved[WIDE_ID_BYTES]; memcpy(saved, address, sizeof saved);
    CHECK(wide_port_lookup(&a.vm, saved) && !wide_port_lookup(&b.vm, saved));
    /* The native transport writes the data, but all emitted language
     * addresses must resolve through their complete owner domain. */
    Port *cp = port_at(&b.vm, term_pid_slot(client)-b.vm.port_base);
    CHECK(hostnet_tcp_driver.command_term);
    uint32_t out[] = {hdr_make(3, K_STRUCT), TYPE_OUT, term_from_ref(3), hdr_make(3, K_BYTES), 1, 'w'};
    memcpy(b.owner->mem, out, sizeof out); b.owner->hp = sizeof out/4;
    hostnet_tcp_driver.command_term(&b.vm, b.owner, cp, term_from_ref(0));
    const Msg *done = event_wait(&b, TYPE_DONE); CHECK(done && done->words == 4u+WIDE_ID_WORDS);
    CHECK(done && message_port(&b.vm, done, done->data[2]) == client);
    CHECK(chunk_wait(&a, server, 'w'));
    port_close(&b.vm, client);
    const Msg *closed = event_wait(&a, TYPE_CLOSED); CHECK(closed && closed->words == 4u+WIDE_ID_WORDS);
    CHECK(closed && message_port(&a.vm, closed, closed->data[2]) == server);
    port_close(&a.vm, server); CHECK(!wide_port_lookup(&a.vm, saved));
    if (closed) CHECK(!memcmp(wide_body(closed->data+term_ref_off(closed->data[2])), saved, sizeof saved));
    fixture_free(&a); fixture_free(&b);
}
#endif

TEST(hostnet_two_listeners) {
    Fixture a, b;
    CHECK(fixture_init(&a));
    CHECK(fixture_init(&b));
    uint16_t ap = 0, bp = 0;
    CHECK(listen_vm(&a, &ap) != T_NIL);
    CHECK(listen_vm(&b, &bp) != T_NIL);
    CHECK(ap != bp);
    int pa = connect_to(ap), pb = connect_to(bp);
    CHECK(pa >= 0 && pb >= 0);
    if (pa >= 0 && pb >= 0) {
        term ca = accept_vm(&a), cb = accept_vm(&b);
        CHECK(ca != T_NIL && cb != T_NIL);
        CHECK_EQ(ca, cb);
        CHECK_EQ(write(pa, "a", 1), 1);
        CHECK_EQ(write(pb, "b", 1), 1);
        CHECK(chunk_wait(&a, ca, 'a'));
        CHECK(chunk_wait(&b, cb, 'b'));
    }
    fixture_free(&a);
    fixture_free(&b);
    if (pa >= 0) close(pa);
    if (pb >= 0) close(pb);
}

/* A small carrier owner: the real hostnet transport, without a node
 * handshake/codec (those are covered by tests/dist). */
static int node_open(Vm *vm, Port *p, uint16_t i, const int32_t *cfg, uint32_t n) {
    (void)vm; (void)p; (void)i; (void)cfg; (void)n;
    return 0;
}

static void node_close(Vm *vm, Port *p) {
    if (p->state[0]) hostnet_carrier.release(vm, (void *)(uintptr_t)port_index(vm, p));
}

static const PortDriver node_driver = { .name = "carrier-owner", .open = node_open, .close = node_close };

static term carry(Fixture *f, term conn, void **ctx) {
    if (!event_wait(f, TYPE_NET_CONNECTED)) return T_NIL;
    term np = port_open_with(&f->vm, f->owner, &node_driver, NULL, 0);
    if (np == T_NIL) return T_NIL;
    Port *p = port_at(&f->vm, term_pid_slot(np) - f->vm.port_base);
    if (hostnet_carrier.take(&f->vm, conn, p, ctx)) {
        p->state[0] = 1;
        return np;
    }
    port_close(&f->vm, np);
    return T_NIL;
}

static void carriers_same_context_index(unsigned reactor) {
    Fixture a, b;
    CHECK(fixture_init(&a));
    CHECK(fixture_init(&b));
    ServerReactor *shared = NULL;
    if (reactor == 2) {
        ServerReactorConfig config;
        server_reactor_defaults(&config);
        CHECK(server_reactor_new(&config, &shared) == SERVER_OK);
        CHECK(hostnet_share_reactor(&a.vm, shared, 11, 100));
        CHECK(hostnet_share_reactor(&b.vm, shared, 22, 200));
    } else if (reactor) {
        CHECK(hostnet_enable_reactor(&a.vm, NULL));
        CHECK(hostnet_enable_reactor(&b.vm, NULL));
    }
    uint16_t port = 0;
    int srv = listener(&port);
    CHECK(srv >= 0);
    if (srv < 0) return;
    term ca = dial(&a, port);
    int pa = accept_wait(srv);
    term cb = dial(&b, port);
    int pb = accept_wait(srv);
    void *xa = NULL, *xb = NULL;
    CHECK(carry(&a, ca, &xa) != T_NIL);
    CHECK(carry(&b, cb, &xb) != T_NIL);
    CHECK(xa == xb);
    CHECK(!hostnet_uninstall(&a.vm));
    CHECK(!hostnet_uninstall(&b.vm));
    CHECK(hostnet_carrier.write(&a.vm, xa, (const uint8_t *)"a", 1));
    CHECK(hostnet_carrier.write(&b.vm, xb, (const uint8_t *)"b", 1));
    CHECK(read_byte(pa, 'a'));
    CHECK(read_byte(pb, 'b'));
    if (reactor) {
        ServerReactorStats stats;
        CHECK(hostnet_reactor_stats(&a.vm, &stats));
        CHECK_EQ(stats.accepted, shared ? 2 : 1);
        CHECK_EQ(stats.active, shared ? 2 : 1);
        CHECK(hostnet_reactor_stats(&b.vm, &stats));
        CHECK_EQ(stats.accepted, shared ? 2 : 1);
    }
    fixture_free(&a);
    CHECK(hostnet_carrier.write(&b.vm, xb, (const uint8_t *)"c", 1));
    CHECK(read_byte(pb, 'c'));
    fixture_free(&b);
    server_reactor_free(shared);
    if (pa >= 0) close(pa);
    if (pb >= 0) close(pb);
    close(srv);
}

TEST(hostnet_carriers_same_context_index) { carriers_same_context_index(false); }
TEST(hostnet_reactor_carriers_isolated) { carriers_same_context_index(true); }
TEST(hostnet_shared_reactor_owner_exit) { carriers_same_context_index(2); }

TEST(hostnet_install_lifecycle) {
    Fixture f;
    CHECK(fixture_init(&f));
    CHECK(hostnet_install(&f.vm));
    CHECK_EQ(hostnet_pollfds(&f.vm, NULL, 0), 0);
    CHECK(hostnet_uninstall(&f.vm));
    CHECK(hostnet_uninstall(&f.vm));
    CHECK_EQ(hostnet_pollfds(&f.vm, NULL, 0), 0);
    CHECK(dial(&f, 1) == T_NIL);
    CHECK_EQ(f.vm.open_err, GOGO_E_UNSUPPORTED);
    CHECK(hostnet_install(&f.vm));
    uint16_t port = 0;
    term lp = listen_vm(&f, &port);
    CHECK(lp != T_NIL);
    CHECK(hostnet_install(&f.vm));
    CHECK_EQ(hostnet_pollfds(&f.vm, NULL, 0), 1);
    CHECK(!hostnet_uninstall(&f.vm));
    port_close(&f.vm, lp);
    CHECK(hostnet_uninstall(&f.vm));
    fixture_free(&f);
}

TEST(hostnet_source_limit_rollback) {
    Fixture f;
    CHECK(fixture_init(&f));
    CHECK(hostnet_uninstall(&f.vm));
    PortSource dummy[GOGO_MAX_SOURCES];
    memset(dummy, 0, sizeof dummy);
    for (uint32_t i = 0; i < GOGO_MAX_SOURCES; i++) CHECK(port_add_source(&f.vm, &dummy[i], NULL));
    CHECK(!hostnet_install(&f.vm));
    CHECK(hostnet_uninstall(&f.vm));
    for (uint32_t i = 0; i < GOGO_MAX_SOURCES; i++) port_remove_source(&f.vm, &dummy[i]);
    CHECK(hostnet_install(&f.vm));
    fixture_free(&f);
}

TEST(hostnet_table_growth_keeps_carrier) {
    enum { N = 24 };
    Fixture f;
    CHECK(fixture_init(&f));
    CHECK_EQ(vm_set_max_ports(&f.vm, 64), 0);
    uint16_t port = 0;
    int srv = listener(&port), peers[N];
    CHECK(srv >= 0);
    if (srv < 0) return;
    term first = dial(&f, port);
    peers[0] = accept_wait(srv);
    void *ctx = NULL;
    CHECK(carry(&f, first, &ctx) != T_NIL);
    for (int i = 1; i < N; i++) {
        CHECK(dial(&f, port) != T_NIL);
        peers[i] = accept_wait(srv);
        CHECK(peers[i] >= 0);
    }
    struct pollfd out[2];
    out[1].fd = -42;
    CHECK_EQ(hostnet_pollfds(&f.vm, out, 1), 1);
    CHECK_EQ(out[1].fd, -42);
    CHECK_EQ(hostnet_pollfds(&f.vm, out, 0), 0);
    CHECK_EQ(hostnet_pollfds(&f.vm, NULL, 0), N - 1);
    hostnet_carrier.resume(&f.vm, ctx);
    CHECK_EQ(hostnet_pollfds(&f.vm, NULL, 0), N);
    CHECK(hostnet_carrier.write(&f.vm, ctx, (const uint8_t *)"g", 1));
    CHECK(read_byte(peers[0], 'g'));
    fixture_free(&f);
    for (int i = 0; i < N; i++) if (peers[i] >= 0) close(peers[i]);
    close(srv);
}

typedef struct Gate { pthread_mutex_t mu; pthread_cond_t cv; bool go; } Gate;
typedef struct Worker { Gate *gate; char value; bool ok, reactor; } Worker;

static bool thread_round(char value, bool reactor) {
    Fixture f;
    bool ok = fixture_init(&f);
    if (ok && reactor) ok = hostnet_enable_reactor(&f.vm, NULL);
    uint16_t port = 0;
    int srv = ok ? listener(&port) : -1, peer = -1;
    term conn = srv >= 0 ? dial(&f, port) : T_NIL;
    if (conn != T_NIL) peer = accept_wait(srv);
    ok = ok && peer >= 0 && write(peer, &value, 1) == 1 && chunk_wait(&f, conn, value);
    void *ctx = NULL;
    if (ok) ok = carry(&f, conn, &ctx) != T_NIL;
    if (ok) ok = hostnet_carrier.write(&f.vm, ctx, (const uint8_t *)&value, 1) && read_byte(peer, value);
    fixture_free(&f);
    if (peer >= 0) close(peer);
    if (srv >= 0) close(srv);
    return ok;
}

static void *worker_run(void *arg) {
    Worker *w = arg;
    pthread_mutex_lock(&w->gate->mu);
    while (!w->gate->go) pthread_cond_wait(&w->gate->cv, &w->gate->mu);
    pthread_mutex_unlock(&w->gate->mu);
    w->ok = true;
    for (int i = 0; i < 32 && w->ok; i++) w->ok = thread_round(w->value, w->reactor);
    return NULL;
}

static void independent_owner_threads(bool reactor) {
    Gate gate = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
    pthread_t threads[4];
    Worker workers[4];
    int started = 0;
    for (int i = 0; i < 4; i++) {
        workers[i] = (Worker){ .gate = &gate, .value = (char)('a' + i), .reactor = reactor };
        int rc = pthread_create(&threads[i], NULL, worker_run, &workers[i]);
        CHECK_EQ(rc, 0);
        if (rc) break;
        started++;
    }
    pthread_mutex_lock(&gate.mu);
    gate.go = true;
    pthread_cond_broadcast(&gate.cv);
    pthread_mutex_unlock(&gate.mu);
    for (int i = 0; i < started; i++) {
        CHECK_EQ(pthread_join(threads[i], NULL), 0);
        CHECK(workers[i].ok);
    }
    pthread_cond_destroy(&gate.cv);
    pthread_mutex_destroy(&gate.mu);
}

TEST(hostnet_independent_owner_threads) { independent_owner_threads(false); }
TEST(hostnet_reactor_owner_threads) { independent_owner_threads(true); }
