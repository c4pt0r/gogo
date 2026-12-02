#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "reactor.h"
#include "budget.h"
#include "inbox_posix.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
static uint64_t now_ms(void) {
    struct timespec t; CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void pause_short(void) { struct timespec t = { .tv_nsec = 1000000 }; nanosleep(&t, NULL); }
static void pair(int fd[2]) { CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0); }
static void write_all(int fd, const void *bytes, size_t n) {
    const char *p = bytes;
    while (n) { ssize_t k = write(fd, p, n); CHECK(k > 0); p += k; n -= (size_t)k; }
}
static void read_exact(int fd, void *bytes, size_t n) {
    char *p = bytes;
    uint64_t until = now_ms() + 3000;
    while (n) {
        struct pollfd f = { .fd = fd, .events = POLLIN };
        CHECK(now_ms() < until && poll(&f, 1, 100) >= 0);
        if (!(f.revents & (POLLIN | POLLHUP))) continue;
        ssize_t k = read(fd, p, n); CHECK(k > 0); p += k; n -= (size_t)k;
    }
}

static void poller_test(ServerPollBackend backend) {
    ServerPoller *p;
    CHECK(server_poller_new(3, backend, &p) == SERVER_OK);
    int fd[2]; pair(fd);
    uint64_t generation = (uint64_t)1 << 50;
    CHECK(server_poller_set(p, 1, fd[0], generation, SERVER_READ) == SERVER_OK);
    ServerPollEvent e[3];
    CHECK(server_poller_wait(p, e, 3, 0) == 0);
    write_all(fd[1], "x", 1);
    CHECK(server_poller_wait(p, e, 3, 1000) >= 1);
    CHECK(e[0].slot == 1 && e[0].generation == generation && (e[0].events & SERVER_READ));
    /* Replace a registration while the old one is still readable. */
    server_poller_remove(p, 1);
    int old = fd[0]; close(fd[0]); close(fd[1]);
    pair(fd);
    CHECK(fd[0] == old); /* lowest descriptor reused by this single-threaded test */
    CHECK(server_poller_set(p, 1, fd[0], generation + 1, SERVER_READ) == SERVER_OK);
    CHECK(server_poller_wait(p, e, 3, 0) == 0);
    write_all(fd[1], "y", 1);
    CHECK(server_poller_wait(p, e, 3, 1000) >= 1);
    CHECK(e[0].generation == generation + 1);
    CHECK(server_poller_set(p, 1, fd[0], generation + 1, 0) == SERVER_OK);
    CHECK(server_poller_wait(p, e, 3, 0) == 0);
    server_poller_free(p); close(fd[0]); close(fd[1]);
}

typedef struct Fault { int fail_alloc, bad_fd, stall, fail_write; size_t max_write, fail_after, written; } Fault;
static void *allocate(void *ctx, size_t n) {
    Fault *f = ctx;
    return __atomic_exchange_n(&f->fail_alloc, 0, __ATOMIC_RELAXED) ? NULL : malloc(n);
}
static void deallocate(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static ssize_t short_write(void *ctx, int fd, const void *data, size_t n) {
    Fault *f = ctx;
    if (fd == __atomic_load_n(&f->bad_fd, __ATOMIC_RELAXED)) {
        if (__atomic_load_n(&f->stall, __ATOMIC_RELAXED)) { errno = EAGAIN; return -1; }
        if (__atomic_exchange_n(&f->fail_write, 0, __ATOMIC_RELAXED)) { errno = EPIPE; return -1; }
        if (f->fail_after && f->written >= f->fail_after) { errno = EPIPE; return -1; }
        if (f->fail_after && n > f->fail_after - f->written) n = f->fail_after - f->written;
        if (f->max_write && n > f->max_write) n = f->max_write;
        f->written += n;
    }
#ifdef MSG_NOSIGNAL
    return send(fd, data, n, MSG_NOSIGNAL);
#else
    return send(fd, data, n, 0);
#endif
}

typedef struct Fixture { ServerInbox *in; ServerReactor *r; } Fixture;
static Fixture fixture_config(ServerPollBackend backend, size_t items, Fault *fault, size_t tx_cap,
                               uint32_t prefix, uint32_t budget) {
    ServerInboxLimits l = { .generation = 7, .max_items = items, .max_bytes = 128 * 1024,
        .max_payload = 4096, .max_producers = 8, .max_sessions = 8 };
    ServerAllocator a = { fault, allocate, deallocate };
    Fixture f;
    CHECK(server_inbox_new(&l, fault ? &a : NULL, &f.in) == SERVER_OK);
    ServerReactorConfig c;
    server_reactor_defaults(&c);
    c.max_connections = 4;
    c.backend = backend;
    c.prefix_bytes = prefix;
    c.io_bytes_per_pass = budget;
    if (tx_cap) c.per_connection_tx_bytes = tx_cap;
    if (fault) {
        c.socket_ops = (ServerSocketOps){ .ctx = fault, .write = short_write };
        c.allocator = &a;
    }
    CHECK(server_reactor_new(&c, &f.r) == SERVER_OK);
    return f;
}
static Fixture fixture(ServerPollBackend backend, size_t items, Fault *fault, size_t tx_cap) {
    return fixture_config(backend, items, fault, tx_cap, 2, 65536);
}
static ServerConnection attach(Fixture *f, int fd, uint32_t slot, uint64_t generation) {
    CHECK(server_inbox_session_open(f->in, slot, generation) == SERVER_OK);
    ServerProducer *p;
    CHECK(server_producer_new(f->in, 7, &p) == SERVER_OK);
    ServerTag tag = { .session_slot = slot, .session_generation = generation, .target_domain = 9,
        .target_generation = 7 };
    ServerConnection conn;
    CHECK(server_reactor_attach(f->r, fd, p, &tag, &conn) == SERVER_OK);
    return conn;
}
static ServerMessage *message(Fixture *f) {
    uint64_t until = now_ms() + 3000;
    ServerMessage *m;
    while (!(m = server_inbox_take(f->in, 1, SIZE_MAX))) {
        CHECK(now_ms() < until);
        server_inbox_ack(f->in);
        ServerResult r = server_inbox_wait(f->in, 20);
        CHECK(r == SERVER_OK || r == SERVER_TIMEOUT);
    }
    return m;
}
static ServerTerminal terminal(Fixture *f) {
    ServerTerminal t;
    uint64_t until = now_ms() + 3000;
    while (!server_inbox_terminal_take(f->in, &t)) {
        CHECK(now_ms() < until);
        server_inbox_ack(f->in);
        CHECK(server_inbox_wait(f->in, 20) != SERVER_IO);
    }
    return t;
}
static ServerReactorStats rstats(Fixture *f) { ServerReactorStats s; server_reactor_stats(f->r, &s); return s; }
static void finish(Fixture *f) { server_reactor_free(f->r); server_inbox_free(f->in); }

static void framing_and_eof(ServerPollBackend backend) {
    Fixture f = fixture(backend, 16, NULL, 0);
    int fd[2]; pair(fd);
    ServerConnection c = attach(&f, fd[0], 0, 123);
    const uint8_t frame[] = { 3, 0, 'a', 'b', 'c' };
    write_all(fd[1], frame, sizeof frame);
    CHECK(server_inbox_wait(f.in, 10) == SERVER_TIMEOUT); /* receive paused */
    server_reactor_resume(f.r, c);
    ServerMessage *m = message(&f);
    CHECK(server_message_current(m));
    CHECK(server_message_length(m) == sizeof frame && !memcmp(server_message_data(m), frame, sizeof frame));
    CHECK(server_message_tag(m)->target_domain == 9);
    CHECK(server_message_tag(m)->session_generation == 123);
    server_message_release(m);
    server_reactor_kick(f.r);
    CHECK(server_reactor_write(f.r, c, frame, sizeof frame) == SERVER_OK);
    uint8_t got[sizeof frame]; read_exact(fd[1], got, sizeof got);
    CHECK(!memcmp(got, frame, sizeof frame));
    write_all(fd[1], frame, 1);
    server_inbox_ack(f.in);
    CHECK(server_inbox_wait(f.in, 10) == SERVER_TIMEOUT); /* partial prefix not published */
    write_all(fd[1], frame + 1, 2);
    CHECK(server_inbox_wait(f.in, 10) == SERVER_TIMEOUT); /* partial body not published */
    write_all(fd[1], frame + 3, 2);
    m = message(&f);
    CHECK(!memcmp(server_message_data(m), frame, sizeof frame));
    server_message_release(m);
    CHECK(shutdown(fd[1], SHUT_WR) == 0);
    CHECK(terminal(&f).reason == SERVER_END_EOF);
    CHECK(server_reactor_write(f.r, c, frame, sizeof frame) == SERVER_CLOSED);
    close(fd[1]); finish(&f);
}

static void backpressure(void) {
    Fixture f = fixture(SERVER_POLL_AUTO, 1, NULL, 0);
    int fd[2]; pair(fd);
    ServerConnection c = attach(&f, fd[0], 0, 1);
    server_reactor_resume(f.r, c);
    const uint8_t frames[] = { 1, 0, 'a', 1, 0, 'b' };
    write_all(fd[1], frames, sizeof frames);
    ServerMessage *first = message(&f);
    uint64_t until = now_ms() + 3000;
    while (!rstats(&f).rx_full) { CHECK(now_ms() < until); pause_short(); }
    CHECK(server_inbox_take(f.in, 1, SIZE_MAX) == NULL);
    CHECK(server_message_current(first));
    server_message_release(first);
    server_reactor_kick(f.r);
    ServerMessage *second = message(&f);
    CHECK(((const uint8_t *)server_message_data(second))[2] == 'b');
    server_message_release(second);
    close(fd[1]); finish(&f);
}

static void write_fairness_and_fail_close(void) {
    Fault fault = { .bad_fd = -1, .max_write = 3 };
    Fixture f = fixture(SERVER_POLL_AUTO, 8, &fault, server_message_cost(16) * 2);
    int a[2], b[2]; pair(a); pair(b);
    __atomic_store_n(&fault.bad_fd, a[0], __ATOMIC_RELAXED);
    ServerConnection ca = attach(&f, a[0], 0, 1), cb = attach(&f, b[0], 1, 1);
    uint8_t data[16]; memset(data, 'x', sizeof data);
    CHECK(server_reactor_write(f.r, ca, data, sizeof data) == SERVER_OK);
    uint8_t got[16]; read_exact(a[1], got, sizeof got);
    CHECK(!memcmp(data, got, sizeof got) && rstats(&f).partial_writes >= 1);
    uint64_t until = now_ms() + 3000;
    while (rstats(&f).tx_held_bytes) { CHECK(now_ms() < until); pause_short(); }
    __atomic_store_n(&fault.stall, 1, __ATOMIC_RELAXED);
    CHECK(server_reactor_write(f.r, ca, data, sizeof data) == SERVER_OK);
    CHECK(server_reactor_write(f.r, ca, data, sizeof data) == SERVER_OK);
    CHECK(server_reactor_write(f.r, cb, data, sizeof data) == SERVER_OK);
    read_exact(b[1], got, sizeof got); /* blocked connection does not stop its neighbour */
    CHECK(server_reactor_write(f.r, ca, data, sizeof data) == SERVER_FULL);
    ServerTerminal end = terminal(&f);
    CHECK(end.session_slot == 0 && end.reason == SERVER_END_FULL);
    CHECK(server_reactor_write(f.r, ca, data, sizeof data) == SERVER_CLOSED);
    CHECK(server_reactor_write(f.r, cb, data, sizeof data) == SERVER_OK);
    read_exact(b[1], got, sizeof got);
    close(a[1]); close(b[1]); finish(&f);
}

static void io_error_and_oom(void) {
    Fault fault = { .bad_fd = -1 };
    Fixture f = fixture(SERVER_POLL_AUTO, 4, &fault, 0);
    int fd[2]; pair(fd);
    __atomic_store_n(&fault.bad_fd, fd[0], __ATOMIC_RELAXED);
    ServerConnection c = attach(&f, fd[0], 0, 1);
    __atomic_store_n(&fault.fail_write, 1, __ATOMIC_RELAXED);
    CHECK(server_reactor_write(f.r, c, "boom", 4) == SERVER_OK);
    CHECK(terminal(&f).reason == SERVER_END_IO);
    close(fd[1]); finish(&f);
    f = fixture(SERVER_POLL_AUTO, 4, &fault, 0);
    pair(fd); c = attach(&f, fd[0], 0, 1);
    server_reactor_resume(f.r, c);
    __atomic_store_n(&fault.fail_alloc, 1, __ATOMIC_RELAXED);
    const uint8_t frame[] = { 1, 0, 'x' }; write_all(fd[1], frame, sizeof frame);
    CHECK(terminal(&f).reason == SERVER_END_NOMEM);
    CHECK(server_reactor_write(f.r, c, "no", 2) == SERVER_CLOSED);
    close(fd[1]); finish(&f);
}

static void malformed_and_truncated(void) {
    for (int i = 0; i < 2; i++) {
        Fixture f = fixture(SERVER_POLL_AUTO, 4, NULL, 0);
        int fd[2]; pair(fd);
        ServerConnection c = attach(&f, fd[0], 0, 1);
        server_reactor_resume(f.r, c);
        const uint8_t frame[] = { i ? 3 : 255, i ? 0 : 255, 'x' };
        write_all(fd[1], frame, sizeof frame);
        CHECK(shutdown(fd[1], SHUT_WR) == 0);
        CHECK(terminal(&f).reason == SERVER_END_PROTOCOL);
        close(fd[1]); finish(&f);
    }
}

static void takeover_prefix(void) {
    for (unsigned prefix = 2; prefix <= 4; prefix += 2) {
        uint8_t frame[12] = {0};
        frame[0] = sizeof frame - prefix;
        memset(frame + prefix, 's', sizeof frame - prefix);
        for (size_t split = 1; split <= sizeof frame; split++) {
            /* One-byte budget also proves pending seed work cannot sleep
             * forever when the socket has no new readable data. */
            Fixture f = fixture_config(SERVER_POLL_AUTO, 2, NULL, 0, prefix, 1);
            int fd[2]; pair(fd);
            ServerConnection c = attach(&f, fd[0], 0, 1);
            CHECK(server_reactor_resume_prefix(f.r, c, frame, split) == SERVER_OK);
            server_reactor_resume(f.r, c); /* repeated empty resume is harmless */
            if (split < sizeof frame) write_all(fd[1], frame + split, sizeof frame - split);
            ServerMessage *m = message(&f);
            CHECK(server_message_length(m) == sizeof frame);
            CHECK(!memcmp(server_message_data(m), frame, sizeof frame));
            server_message_release(m);
            CHECK(rstats(&f).rx_bytes == sizeof frame - split);
            close(fd[1]); finish(&f);
        }
    }
    Fault fault = { .bad_fd = -1 };
    for (unsigned seed = 0; seed < 2; seed++) {
        Fixture f = fixture(SERVER_POLL_AUTO, 4, &fault, 0);
        int fd[2]; pair(fd);
        ServerConnection c = attach(&f, fd[0], 0, 1);
        __atomic_store_n(&fault.fail_alloc, 1, __ATOMIC_RELAXED);
        ServerResult result = seed ? server_reactor_resume_prefix(f.r, c, "x", 1) :
                                     server_reactor_write(f.r, c, "x", 1);
        CHECK(result == SERVER_NOMEM);
        CHECK(terminal(&f).reason == SERVER_END_NOMEM);
        CHECK(server_reactor_write(f.r, c, "late", 4) == SERVER_CLOSED);
        close(fd[1]); finish(&f);
    }
}

static void partial_write_error(void) {
    Fault fault = { .bad_fd = -1, .fail_after = 2 };
    Fixture f = fixture(SERVER_POLL_AUTO, 4, &fault, 0);
    int fd[2]; pair(fd);
    __atomic_store_n(&fault.bad_fd, fd[0], __ATOMIC_RELAXED);
    ServerConnection c = attach(&f, fd[0], 0, 1);
    CHECK(server_reactor_write(f.r, c, "hello", 5) == SERVER_OK);
    char got[2]; read_exact(fd[1], got, sizeof got);
    CHECK(!memcmp(got, "he", 2));
    CHECK(terminal(&f).reason == SERVER_END_IO);
    CHECK(server_reactor_write(f.r, c, "next", 4) == SERVER_CLOSED);
    CHECK(rstats(&f).tx_bytes == 2);
    close(fd[1]); finish(&f);
}

typedef struct Gate {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool armed, entered, released, seed;
    ServerReactor *r;
    ServerConnection c;
    ServerResult result;
} Gate;
static void *gated_alloc(void *ctx, size_t n) {
    Gate *g = ctx;
    pthread_mutex_lock(&g->mu);
    if (!g->armed) { pthread_mutex_unlock(&g->mu); return malloc(n); }
    g->entered = true;
    pthread_cond_signal(&g->cv);
    struct timespec until; CHECK(clock_gettime(CLOCK_REALTIME, &until) == 0); until.tv_sec += 3;
    while (!g->released) CHECK(pthread_cond_timedwait(&g->cv, &g->mu, &until) == 0);
    pthread_mutex_unlock(&g->mu);
    return malloc(n);
}
static void *late_submit(void *ctx) {
    Gate *g = ctx;
    g->result = g->seed ? server_reactor_resume_prefix(g->r, g->c, "x", 1) :
                         server_reactor_write(g->r, g->c, "x", 1);
    return NULL;
}
static void close_during_submission(void) {
    for (unsigned seed = 0; seed < 2; seed++) for (unsigned stop = 0; stop < 2; stop++) {
        Fixture f = fixture(SERVER_POLL_AUTO, 4, NULL, 0);
        server_reactor_free(f.r);
        Gate g = { .seed = seed };
        CHECK(pthread_mutex_init(&g.mu, NULL) == 0);
        CHECK(pthread_cond_init(&g.cv, NULL) == 0);
        ServerAllocator a = { &g, gated_alloc, deallocate };
        ServerReactorConfig config; server_reactor_defaults(&config);
        config.allocator = &a;
        CHECK(server_reactor_new(&config, &f.r) == SERVER_OK);
        int fd[2]; pair(fd);
        g.r = f.r; g.c = attach(&f, fd[0], 0, 1);
        g.armed = true;
        pthread_t sender;
        CHECK(pthread_create(&sender, NULL, late_submit, &g) == 0);
        pthread_mutex_lock(&g.mu);
        struct timespec until; CHECK(clock_gettime(CLOCK_REALTIME, &until) == 0); until.tv_sec += 3;
        while (!g.entered) CHECK(pthread_cond_timedwait(&g.cv, &g.mu, &until) == 0);
        pthread_mutex_unlock(&g.mu);
        if (stop) server_reactor_stop(f.r);
        else server_reactor_close(f.r, g.c);
        CHECK(terminal(&f).reason == (stop ? SERVER_END_SHUTDOWN : SERVER_END_LOCAL));
        pthread_mutex_lock(&g.mu);
        g.released = true;
        pthread_cond_signal(&g.cv);
        pthread_mutex_unlock(&g.mu);
        CHECK(pthread_join(sender, NULL) == 0);
        CHECK(g.result == SERVER_CLOSED || g.result == SERVER_STALE);
        CHECK(server_reactor_write(f.r, g.c, "late", 4) == SERVER_CLOSED);
        finish(&f); close(fd[1]);
        CHECK(pthread_cond_destroy(&g.cv) == 0);
        CHECK(pthread_mutex_destroy(&g.mu) == 0);
    }
}

static void reuse_and_shutdown(void) {
    Fixture f = fixture(SERVER_POLL_AUTO, 8, NULL, 0);
    ServerConnection old = {0};
    for (uint64_t generation = 1; generation <= 100; generation++) {
        int fd[2]; pair(fd);
        ServerConnection c = attach(&f, fd[0], 0, generation);
        if (old.generation) {
            server_reactor_close(f.r, old); /* never terminates the new generation */
            CHECK(server_reactor_write(f.r, old, "old", 3) != SERVER_OK);
        }
        CHECK(server_reactor_write(f.r, c, "new", 3) == SERVER_OK);
        char got[3]; read_exact(fd[1], got, sizeof got);
        CHECK(!memcmp(got, "new", 3));
        server_reactor_close(f.r, c);
        CHECK(terminal(&f).session_generation == generation);
        uint64_t until = now_ms() + 3000;
        while (rstats(&f).active) { CHECK(now_ms() < until); pause_short(); }
        close(fd[1]); old = c;
    }
    int fd[2]; pair(fd);
    ServerConnection c = attach(&f, fd[0], 0, 101);
    server_reactor_resume(f.r, c);
    server_inbox_free(f.in); /* event producer keeps its host shell alive */
    const uint8_t frame[] = {1, 0, 'x'}; write_all(fd[1], frame, sizeof frame);
    server_reactor_stop(f.r);
    CHECK(server_reactor_write(f.r, c, "end", 3) == SERVER_CLOSED);
    server_reactor_free(f.r);
    close(fd[1]);
}

static void attach_refusal_keeps_ownership(void) {
    Fixture f = fixture(SERVER_POLL_AUTO, 8, NULL, 0);
    int peers[4];
    for (uint32_t i = 0; i < 4; i++) {
        int fd[2]; pair(fd);
        (void)attach(&f, fd[0], i, 1);
        peers[i] = fd[1];
    }
    int fd[2]; pair(fd);
    CHECK(server_inbox_session_open(f.in, 4, 1) == SERVER_OK);
    ServerProducer *events;
    CHECK(server_producer_new(f.in, 7, &events) == SERVER_OK);
    ServerTag tag = { .session_slot = 4, .session_generation = 1 };
    ServerConnection out;
    CHECK(server_reactor_attach(f.r, fd[0], events, &tag, &out) == SERVER_FULL);
    write_all(fd[0], "owned", 5);
    char got[5]; read_exact(fd[1], got, sizeof got);
    CHECK(!memcmp(got, "owned", sizeof got));
    CHECK(server_producer_terminal(events, 4, 1, SERVER_END_LOCAL) == SERVER_OK);
    CHECK(terminal(&f).session_slot == 4);
    server_producer_free(events);
    close(fd[0]); close(fd[1]);
    finish(&f);
    for (unsigned i = 0; i < 4; i++) close(peers[i]);
}

static void owned_reactor(ServerPollBackend backend) {
    ServerInboxLimits limits = {.generation = 7, .max_items = 8, .max_bytes = 65536,
        .max_payload = 4096, .max_producers = 8, .max_sessions = 8};
    Fixture f; CHECK(server_inbox_new(&limits, NULL, &f.in) == SERVER_OK);
    ServerReactorConfig config; server_reactor_defaults(&config); config.max_connections = 2; config.backend = backend;
    config.tx_items = 2; config.control_tx_items = 1;
    config.tx_bytes = config.per_connection_tx_bytes = 2*server_message_cost(5);
    config.control_tx_bytes = config.per_connection_control_bytes = server_message_cost(5);
    CHECK(server_reactor_new_owned(&config, 1, &f.r) == SERVER_OK);
    int data[2], watch[2]; pair(data); pair(watch);
    ServerConnection connection = attach(&f, data[0], 0, 1); server_reactor_resume(f.r, connection);
    uint64_t generation = UINT64_C(1) << 52; uint32_t count; ServerPollEvent events[1];
    CHECK(server_reactor_watch(f.r, 0, watch[0], generation, SERVER_READ | SERVER_WRITE) == SERVER_OK);
    CHECK(server_reactor_poll(f.r, 0, events, 0, &count) == SERVER_INVALID);
    write_all(watch[1], "x", 1); write_all(data[1], "\003\000abc", 5);
    ServerMessage *reserved = NULL, *refused = NULL; ServerReactorStats stats;
    CHECK(server_reactor_reserve_data(f.r, connection, 5, &reserved) == SERVER_OK);
    server_reactor_stats(f.r, &stats); CHECK(stats.tx_held_bytes == server_message_cost(5));
    CHECK(server_reactor_reserve_data(f.r, connection, 5, &refused) == SERVER_FULL && !refused);
    ServerMessage *control;
    CHECK(server_reactor_reserve(f.r, connection, 5, &control) == SERVER_OK);
    CHECK(server_reactor_reserve(f.r, connection, 5, &refused) == SERVER_FULL && !refused);
    server_reactor_cancel(f.r, control);
    server_reactor_cancel(f.r, reserved);
    server_reactor_stats(f.r, &stats); CHECK(!stats.tx_held_bytes);
    CHECK(server_reactor_reserve(f.r, connection, 5, &reserved) == SERVER_OK);
    memcpy(server_message_buffer(reserved), "\003\000xyz", 5);
    CHECK(server_reactor_commit(f.r, reserved) == SERVER_OK);
    bool seen = false; ServerMessage *m = NULL; uint64_t until = now_ms()+3000;
    while (!seen || !m) {
        CHECK(now_ms() < until && server_reactor_poll(f.r, 10, events, 1, &count) == SERVER_OK);
        for (uint32_t i = 0; i < count; i++) { CHECK(!events[i].slot && events[i].generation == generation); seen = true; }
        if (!m) m = server_inbox_take(f.in, 1, SIZE_MAX);
    }
    CHECK(!memcmp(server_message_data(m), "\003\000abc", 5)); server_message_release(m);
    /* An owned reactor writes only while it is polled: keep polling until
     * the committed reply is readable (one turn may not reach it). */
    struct pollfd rf = { .fd = data[1], .events = POLLIN }; until = now_ms() + 3000;
    while (poll(&rf, 1, 0) == 0) {
        CHECK(now_ms() < until && server_reactor_poll(f.r, 10, events, 1, &count) == SERVER_OK);
        for (uint32_t i = 0; i < count; i++) CHECK(!events[i].slot && events[i].generation == generation);
    }
    char reply[5]; read_exact(data[1], reply, sizeof reply); CHECK(!memcmp(reply, "\003\000xyz", 5));
    CHECK(!server_reactor_retired(f.r, connection)); server_reactor_close(f.r, connection);
    CHECK(server_reactor_poll(f.r, 0, events, 1, &count) == SERVER_OK && server_reactor_retired(f.r, connection));
    CHECK(server_reactor_watch(f.r, 0, watch[0], generation, 0) == SERVER_OK);
    CHECK(server_reactor_watch(f.r, 0, watch[0], generation+1, SERVER_READ) == SERVER_OK);
    CHECK(server_reactor_poll(f.r, 0, events, 1, &count) == SERVER_OK && count == 1 && events[0].generation == generation+1);
    server_reactor_stop(f.r); CHECK(server_reactor_poll(f.r, 0, events, 1, &count) == SERVER_CLOSED);
    server_reactor_free(f.r); CHECK(fcntl(watch[0], F_GETFD) >= 0); /* borrowed watch */
    server_inbox_free(f.in); close(data[1]); close(watch[0]); close(watch[1]);
}

/* 1.4: the polling thread's own publications write no wake pipe, yet a
 * frame it published is never left waiting for the poll timeout. A seed
 * frame is published into the RX inbox before the poll blocks (as a frame
 * left in a TLS buffer is); a post by the polling thread itself; a post by
 * another thread still wakes through the pipe. */
static bool pipe_readable(ServerInbox *in) {
    struct pollfd p = { .fd = server_inbox_fd(in), .events = POLLIN }; return poll(&p, 1, 0) == 1;
}
static void *post_other(void *ctx) {
    ServerProducer *p = ctx; ServerTag tag = { .session_slot = SERVER_NO_SESSION };
    CHECK(server_inbox_post(p, &tag, "o", 1) == SERVER_OK); return NULL;
}
static void own_publications(ServerPollBackend backend) {
    ServerInboxLimits limits = {.generation = 7, .max_items = 8, .max_bytes = 65536,
        .max_payload = 4096, .max_producers = 8, .max_sessions = 8};
    Fixture f; CHECK(server_inbox_new(&limits, NULL, &f.in) == SERVER_OK);
    ServerReactorConfig config; server_reactor_defaults(&config); config.max_connections = 2; config.backend = backend;
    CHECK(server_reactor_new_owned(&config, 1, &f.r) == SERVER_OK);
    CHECK(server_reactor_own_inbox(f.r, f.in) == SERVER_OK);
    int data[2]; pair(data); uint32_t count; ServerPollEvent events[1];
    ServerConnection c = attach(&f, data[0], 0, 1);
    CHECK(server_reactor_resume_prefix(f.r, c, "\003\000abc", 5) == SERVER_OK);
    /* No socket byte and no foreign wake: only the seed frame is pending. */
    uint64_t start = now_ms();
    CHECK(server_reactor_poll(f.r, 3000, events, 1, &count) == SERVER_OK);
    ServerMessage *m = server_inbox_take(f.in, 4, SIZE_MAX);
    CHECK(m && !memcmp(server_message_data(m), "\003\000abc", 5) && !server_message_next(m));
    server_message_release(m);
    CHECK(!pipe_readable(f.in)); /* published by the polling thread: no pipe byte */
    server_inbox_ack(f.in);
    for (int i = 0; i < 3; i++) CHECK(server_reactor_poll(f.r, 0, events, 1, &count) == SERVER_OK);
    ServerProducer *p; CHECK(server_producer_new(f.in, 7, &p) == SERVER_OK);
    ServerTag tag = { .session_slot = SERVER_NO_SESSION };
    CHECK(server_inbox_post(p, &tag, "s", 1) == SERVER_OK && !pipe_readable(f.in) && server_inbox_ready(f.in));
    CHECK(server_reactor_poll(f.r, 3000, events, 1, &count) == SERVER_OK);
    CHECK(now_ms()-start < 1500); /* neither poll waited for its timeout */
    m = server_inbox_take(f.in, 4, SIZE_MAX); CHECK(m); server_message_release(m);
    server_inbox_ack(f.in); CHECK(!server_inbox_ready(f.in));
    pthread_t t; CHECK(!pthread_create(&t, NULL, post_other, p)); CHECK(!pthread_join(t, NULL));
    CHECK(pipe_readable(f.in)); /* another thread's publication wakes as before */
    m = server_inbox_take(f.in, 4, SIZE_MAX); CHECK(m); server_message_release(m); server_inbox_ack(f.in);
    CHECK(!pipe_readable(f.in));
    server_producer_free(p);
    server_reactor_free(f.r); server_inbox_free(f.in); close(data[1]);
}

/* The reactor charges a process budget as well as its own limits: data
 * reservations stop at the process control headroom, control traffic may
 * use it, and a refused write ends the connection with SERVER_END_FULL. */
static void process_budget(void) {
    size_t cost = server_message_cost(100);
    ServerBudgetLimits pl = { 4*cost, SERVER_BUDGET_UNLIMITED, 2*cost, 0 };
    ServerBudget *root; CHECK(server_budget_new(NULL, "process", &pl, &root) == SERVER_OK);
    ServerInboxLimits l = { .generation = 7, .max_items = 8, .max_bytes = 128 * 1024,
        .max_payload = 4096, .max_producers = 8, .max_sessions = 8 };
    Fault fault = { .bad_fd = -1, .stall = 1 };
    ServerAllocator a = { &fault, allocate, deallocate };
    Fixture f; CHECK(server_inbox_new(&l, NULL, &f.in) == SERVER_OK);
    ServerReactorConfig c; server_reactor_defaults(&c);
    c.max_connections = 4; c.socket_ops = (ServerSocketOps){ .ctx = &fault, .write = short_write }; c.allocator = &a;
    c.control_tx_items = 1; c.budget_parent = root; c.budget_name = "net.tx";
    CHECK(server_reactor_new(&c, &f.r) == SERVER_OK);
    ServerBudgetStats s; uint32_t cursor = 0; bool found = false;
    while (!found && server_budget_next(root, &cursor, &s)) found = !strcmp(s.name, "net.tx");
    CHECK(found && !strcmp(s.parent, "process") && s.limits.bytes == c.tx_bytes && s.limits.items == c.tx_items && s.limits.control_items == 1);
    int fd[2]; pair(fd); __atomic_store_n(&fault.bad_fd, fd[0], __ATOMIC_RELAXED);
    ServerConnection conn = attach(&f, fd[0], 0, 1);
    server_reactor_resume(f.r, conn);
    ServerMessage *m[5];
    CHECK(server_reactor_reserve_data(f.r, conn, 100, &m[0]) == SERVER_OK);
    CHECK(server_reactor_reserve_data(f.r, conn, 100, &m[1]) == SERVER_OK);
    CHECK(server_reactor_reserve_data(f.r, conn, 100, &m[4]) == SERVER_FULL);
    ServerBudgetStats ps; server_budget_stats(root, &ps);
    CHECK(ps.refused_data == 1 && rstats(&f).tx_refused_shared == 1 && !rstats(&f).tx_refused_connection);
    CHECK(server_reactor_reserve(f.r, conn, 100, &m[2]) == SERVER_OK);
    CHECK(server_reactor_reserve(f.r, conn, 100, &m[3]) == SERVER_OK);
    CHECK(server_reactor_reserve(f.r, conn, 100, &m[4]) == SERVER_FULL);
    server_budget_stats(root, &ps);
    CHECK(ps.refused_control == 1 && ps.used_bytes == 4*cost && rstats(&f).tx_held_bytes == 4*cost);
    CHECK(rstats(&f).tx_connection_peak == 4*cost);
    for (unsigned i = 0; i < 4; i++) {
        memset(server_message_buffer(m[i]), 'a'+(int)i, 100);
        CHECK(server_reactor_commit(f.r, m[i]) == SERVER_OK);
    }
    uint8_t data[100] = {0};
    CHECK(server_reactor_write(f.r, conn, data, sizeof data) == SERVER_FULL);
    ServerTerminal end = terminal(&f);
    CHECK(end.session_slot == 0 && end.reason == SERVER_END_FULL);
    uint64_t until = now_ms() + 3000;
    while (rstats(&f).tx_held_bytes) { CHECK(now_ms() < until); pause_short(); }
    server_budget_stats(root, &ps); CHECK(!ps.used_bytes && !ps.used_items && ps.peak_bytes == 4*cost);
    ServerBudgetRefusal r; CHECK(server_budget_last_refusal(root, &r) && !strcmp(r.node, "process") && r.serial == 3);
    close(fd[1]); finish(&f);
    cursor = 0; unsigned n = 0; while (server_budget_next(root, &cursor, &s)) n++;
    CHECK(n == 1); /* the reactor freed its node */
    server_budget_free(root);
}

/* With rx_data, the reactor reads the type byte before reserving: DATA
 * frames stop at the control headroom (reads pause, nothing fails) while a
 * CONTROL frame on another connection is still admitted from it. */
static bool data_frame(uint8_t type) { return type == 'D'; }
static void rx_classes(void) {
    size_t cost = server_message_cost(2+16);
    ServerBudgetLimits pl = { 3*cost, SERVER_BUDGET_UNLIMITED, 2*cost, 0 };
    ServerBudget *root; CHECK(server_budget_new(NULL, "process", &pl, &root) == SERVER_OK);
    ServerInboxLimits l = { .generation = 7, .max_items = 8, .max_bytes = 128 * 1024,
        .max_payload = 4096, .max_producers = 8, .max_sessions = 8,
        .budget_parent = root, .budget_name = "net.rx", .budget_class = SERVER_BUDGET_DATA };
    Fixture f; CHECK(server_inbox_new(&l, NULL, &f.in) == SERVER_OK);
    ServerReactorConfig c; server_reactor_defaults(&c); c.max_connections = 4; c.rx_data = data_frame;
    CHECK(server_reactor_new(&c, &f.r) == SERVER_OK);
    int a[2], b[2]; pair(a); pair(b);
    ServerConnection ca = attach(&f, a[0], 0, 1), cb = attach(&f, b[0], 1, 1);
    server_reactor_resume(f.r, ca); server_reactor_resume(f.r, cb);
    uint8_t frame[18] = { 16, 0, 'D' };
    write_all(a[1], frame, sizeof frame); write_all(a[1], frame, sizeof frame);
    ServerMessage *first = message(&f);
    CHECK(((const uint8_t *)server_message_data(first))[2] == 'D' && server_message_length(first) == 18);
    uint64_t until = now_ms() + 3000;
    while (!rstats(&f).rx_full) { CHECK(now_ms() < until); pause_short(); }
    CHECK(!server_inbox_take(f.in, 1, SIZE_MAX)); /* second DATA frame paused */
    frame[2] = 'C'; write_all(b[1], frame, sizeof frame);
    ServerMessage *control = message(&f);
    CHECK(((const uint8_t *)server_message_data(control))[2] == 'C');
    ServerBudgetStats s; server_budget_stats(root, &s);
    CHECK(s.used_bytes == 2*cost && s.refused_data && !s.refused_control);
    /* One-byte body: the class byte is the whole frame. */
    uint8_t tiny[3] = { 1, 0, 'C' }; write_all(b[1], tiny, sizeof tiny);
    ServerMessage *small = message(&f); CHECK(server_message_length(small) == 3);
    server_message_release(small);
    /* Headroom is measured on total use: data resumes once usage drops below it. */
    server_message_release(first); server_message_release(control); server_reactor_kick(f.r);
    ServerMessage *second = message(&f); CHECK(((const uint8_t *)server_message_data(second))[2] == 'D');
    server_message_release(second);
    CHECK(!rstats(&f).failures);
    server_reactor_close(f.r, ca); server_reactor_close(f.r, cb);
    close(a[1]); close(b[1]); finish(&f);
    server_budget_stats(root, &s); CHECK(!s.used_bytes);
    server_budget_free(root);
}

/* The reactor visits only occupied slots: closing a middle slot must not
 * drop or duplicate the others, and a reused slot joins the next pass. */
static void echo_check(Fixture *f, ServerConnection c, int peer, char tag) {
    const uint8_t frame[] = {1, 0, (uint8_t)tag};
    write_all(peer, frame, sizeof frame);
    ServerMessage *m = message(f);
    CHECK(server_message_length(m) == sizeof frame && ((const uint8_t *)server_message_data(m))[2] == (uint8_t)tag);
    server_message_release(m);
    CHECK(server_reactor_write(f->r, c, frame, sizeof frame) == SERVER_OK);
    uint8_t got[sizeof frame]; read_exact(peer, got, sizeof got);
    CHECK(!memcmp(got, frame, sizeof frame));
}
static void sparse_slots(void) {
    Fixture f = fixture(SERVER_POLL_AUTO, 16, NULL, 0);
    int fd[4][2]; ServerConnection c[4];
    for (uint32_t i = 0; i < 4; i++) {
        pair(fd[i]); c[i] = attach(&f, fd[i][0], i, 10 + i); server_reactor_resume(f.r, c[i]);
    }
    int extra[2]; pair(extra);
    ServerConnection refused;
    CHECK(server_reactor_attach(f.r, extra[0], NULL, NULL, &refused) == SERVER_INVALID);
    for (uint32_t i = 0; i < 4; i++) echo_check(&f, c[i], fd[i][1], (char)('a' + i));
    server_reactor_close(f.r, c[1]);
    CHECK(terminal(&f).session_generation == 11);
    uint64_t until = now_ms() + 3000;
    while (rstats(&f).active != 3) { CHECK(now_ms() < until); pause_short(); }
    for (uint32_t i = 0; i < 4; i += i == 0 ? 2 : 1) echo_check(&f, c[i], fd[i][1], (char)('e' + i));
    close(fd[1][1]);
    pair(fd[1]); c[1] = attach(&f, fd[1][0], 1, 21); server_reactor_resume(f.r, c[1]);
    CHECK(c[1].slot == 1);
    for (uint32_t i = 0; i < 4; i++) echo_check(&f, c[i], fd[i][1], (char)('i' + i));
    server_reactor_close(f.r, c[0]); server_reactor_close(f.r, c[3]);
    (void)terminal(&f); (void)terminal(&f);
    until = now_ms() + 3000;
    while (rstats(&f).active != 2) { CHECK(now_ms() < until); pause_short(); }
    echo_check(&f, c[1], fd[1][1], 'x'); echo_check(&f, c[2], fd[2][1], 'y');
    /* The peer can read the echo before the I/O thread releases its TX charge. */
    until = now_ms() + 3000;
    while (rstats(&f).tx_held_bytes != 0) { CHECK(now_ms() < until); pause_short(); }
    finish(&f);
    for (uint32_t i = 0; i < 4; i++) close(fd[i][1]);
    close(extra[0]); close(extra[1]);
}

int main(void) {
    poller_test(SERVER_POLL_PORTABLE);
    poller_test(SERVER_POLL_AUTO);
    framing_and_eof(SERVER_POLL_PORTABLE);
    framing_and_eof(SERVER_POLL_AUTO);
    backpressure();
    write_fairness_and_fail_close();
    io_error_and_oom();
    malformed_and_truncated();
    reuse_and_shutdown();
    takeover_prefix();
    partial_write_error();
    close_during_submission();
    attach_refusal_keeps_ownership();
    owned_reactor(SERVER_POLL_PORTABLE); owned_reactor(SERVER_POLL_AUTO);
    own_publications(SERVER_POLL_PORTABLE); own_publications(SERVER_POLL_AUTO);
    process_budget();
    rx_classes();
    sparse_slots();
    puts("server reactor: 20 passed, 0 failed");
    return 0;
}
