/* Deterministic short-write/allocation failures in the POSIX carrier. */
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include <sys/socket.h>
#include <stdlib.h>
#include <errno.h>
#include "test.h"
#include "test_host.h"

static ssize_t write_result;
static int write_errno, send_calls;
static bool realloc_fails;
static ssize_t test_send(int fd, const void *d, size_t n, int flags) {
    (void)fd; (void)d; (void)n; (void)flags;
    send_calls++;
    errno = write_errno;
    return write_result;
}
static void *test_realloc(void *p, size_t n) {
    return realloc_fails ? NULL : realloc(p, n);
}
#define send test_send
#define realloc test_realloc
/* glibc normalized this to 1; hostnet defines it before its headers. */
#undef _DEFAULT_SOURCE
#include "../hostnet.c"
#undef send
#undef realloc

static Vm carrier_vm;
static HostNet *carrier_state;

static void reset(void) {
    realloc_fails = false;
    if (carrier_state) {
        for (uint32_t i = 0; i < carrier_state->nconns; i++) free(carrier_state->conns[i].out);
        CHECK(hostnet_uninstall(&carrier_vm));
    }
    memset(&carrier_vm, 0, sizeof carrier_vm);
    CHECK(hostnet_install(&carrier_vm));
    carrier_state = hostnet_of(&carrier_vm);
    CHECK(conns_reach(carrier_state, 1));
    send_calls = write_errno = 0;
}

TEST(carrier_full_write) {
    reset();
    write_result = 4;
    CHECK(car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(carrier_state->conns[0].out_len, 0);
}

TEST(carrier_partial_write_oom) {
    reset();
    write_result = 2;
    realloc_fails = true;
    CHECK(!car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK_EQ(send_calls, 1);
    CHECK_EQ(carrier_state->conns[0].out_len, 0);
}

TEST(carrier_partial_write_queued) {
    reset();
    write_result = 2;
    CHECK(car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK_EQ(carrier_state->conns[0].out_len, 2);
    CHECK(memcmp(carrier_state->conns[0].out, "cd", 2) == 0);
}

TEST(carrier_send_errors) {
    const int retryable[] = { EAGAIN, EWOULDBLOCK, EINTR };
    for (uint32_t i = 0; i < sizeof retryable / sizeof retryable[0]; i++) {
        reset();
        write_result = -1; write_errno = retryable[i];
        CHECK(car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
        CHECK_EQ(carrier_state->conns[0].out_len, 4);
        CHECK(memcmp(carrier_state->conns[0].out, "abcd", 4) == 0);
    }
    reset();
    write_result = -1; write_errno = EPIPE;
    CHECK(!car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK_EQ(carrier_state->conns[0].out_len, 0);
}

TEST(carrier_zero_write) {
    reset();
    write_result = 0;
    CHECK(!car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK(carried_queue(&carrier_state->conns[0], (const uint8_t *)"abcd", 4));
    CHECK(!carried_flush(&carrier_state->conns[0]));
    CHECK_EQ(carrier_state->conns[0].out_len, 4);
}

TEST(carrier_queue_full) {
    reset();
    carrier_state->conns[0].out = calloc(1, CARRY_OUT_MAX);
    CHECK(carrier_state->conns[0].out != NULL);
    carrier_state->conns[0].out_cap = carrier_state->conns[0].out_len = CARRY_OUT_MAX;
    CHECK(!car_write(&carrier_vm, NULL, (const uint8_t *)"abcd", 4));
    CHECK_EQ(send_calls, 0);
    CHECK_EQ(carrier_state->conns[0].out_len, CARRY_OUT_MAX);
}

static int node_open(Vm *vm, Port *p, uint16_t i, const int32_t *cfg, uint32_t n) {
    (void)vm; (void)p; (void)i; (void)cfg; (void)n;
    return 0;
}
static const PortDriver node_driver = { .name = "test-node", .open = node_open };

TEST(carrier_take_rollback) {
    reset();
    static Vm vm;
    CHECK_EQ(test_vm_init(&vm, NULL, 8), 0);
    Actor *owner = actor_new(&vm, 32);
    CHECK(owner != NULL);
    int sockets[2];
    CHECK_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
    CHECK(hostnet_install(&vm));
    hostnet_of(&vm)->accept_fd = sockets[0];
    term conn = port_open_with(&vm, owner, &hostnet_tcp_driver, NULL, 0);
    term np = port_open_with(&vm, owner, &node_driver, NULL, 0);
    CHECK(conn != T_NIL && np != T_NIL);
    Port *cp = port_at(&vm, term_pid_slot(conn) - vm.port_base);
    Port *node = port_at(&vm, term_pid_slot(np) - vm.port_base);
    HConn *c = conn_of(&vm, cp), *n = conn_of(&vm, node);
    CHECK_EQ(stream_out_accept_data(&vm, cp, &c->so, T_NIL, (const uint8_t *)"hello", 5), 1);
    c->off = 2;
    void *ctx = NULL;
    realloc_fails = true;
    CHECK(!car_take(&vm, conn, node, &ctx));
    CHECK_EQ(c->fd, sockets[0]);
    CHECK(fcntl(c->fd, F_GETFD) >= 0);
    CHECK_EQ(c->so.n, 1);
    CHECK(cp->drv == &hostnet_tcp_driver);
    CHECK_EQ(n->kind, K_FREE);
    CHECK_EQ(n->fd, -1);
    /* The original stream can still be taken successfully, with its
     * unsent suffix intact and no duplicate already-written bytes. */
    realloc_fails = false;
    CHECK(car_take(&vm, conn, node, &ctx));
    CHECK_EQ(n->out_len, 3);
    CHECK(memcmp(n->out, "llo", 3) == 0);
    car_release(&vm, ctx);
    actor_exit(&vm, owner, R_NORMAL, T_EMPTYSTR);
    vm_reserve_release(&vm);
    CHECK(hostnet_uninstall(&vm));
    close(sockets[1]);
}
