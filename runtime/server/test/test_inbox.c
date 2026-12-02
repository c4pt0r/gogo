#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "inbox_posix.h"
#include "budget.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static uint64_t now_ms(void) {
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static ServerInboxLimits limits(void) {
    return (ServerInboxLimits){ .generation = 10, .max_items = 4, .max_bytes = 4096,
        .max_payload = 1024, .max_producers = 8, .max_sessions = 2 };
}

static const ServerTag plain = { .kind = 7, .session_slot = SERVER_NO_SESSION,
    .source_domain = 3, .target_domain = 4, .source_generation = 100, .target_generation = 101 };

static ServerInbox *make_inbox(ServerInboxLimits l) {
    ServerInbox *in;
    CHECK(server_inbox_new(&l, NULL, &in) == SERVER_OK);
    return in;
}

static ServerProducer *producer(ServerInbox *in, uint64_t generation) {
    ServerProducer *p;
    CHECK(server_producer_new(in, generation, &p) == SERVER_OK);
    return p;
}

static ServerInboxStats stats(ServerInbox *in) {
    ServerInboxStats s;
    server_inbox_stats(in, &s);
    return s;
}

static void release_batch(ServerMessage *m) {
    while (m) {
        ServerMessage *next = server_message_next(m);
        server_message_release(m);
        m = next;
    }
}

/* The allocator can pause a call after the inbox reserved its credits, or
 * pause a free before memory is returned. No timing sleeps establish race
 * ordering: the test waits for the exact callback boundary. */
typedef struct FaultHeap {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t bytes, blocks;
    bool fail_next, pause_alloc, pause_free, entered, go;
} FaultHeap;

static void heap_init(FaultHeap *h) {
    memset(h, 0, sizeof *h);
    CHECK(pthread_mutex_init(&h->mu, NULL) == 0);
    CHECK(pthread_cond_init(&h->cv, NULL) == 0);
}

static void pause_here(FaultHeap *h, bool *flag) {
    if (!*flag) return;
    *flag = false;
    h->entered = true;
    pthread_cond_broadcast(&h->cv);
    while (!h->go) pthread_cond_wait(&h->cv, &h->mu);
}

static void *fault_alloc(void *ctx, size_t n) {
    FaultHeap *h = ctx;
    pthread_mutex_lock(&h->mu);
    pause_here(h, &h->pause_alloc);
    bool fail = h->fail_next;
    h->fail_next = false;
    void *p = fail ? NULL : malloc(n);
    if (p) { h->blocks++; h->bytes += n; }
    pthread_mutex_unlock(&h->mu);
    return p;
}

static void fault_free(void *ctx, void *p, size_t n) {
    FaultHeap *h = ctx;
    pthread_mutex_lock(&h->mu);
    pause_here(h, &h->pause_free);
    CHECK(h->blocks && h->bytes >= n);
    h->blocks--;
    h->bytes -= n;
    free(p);
    pthread_mutex_unlock(&h->mu);
}

static ServerInbox *fault_inbox(FaultHeap *h, ServerInboxLimits l) {
    ServerInbox *in;
    ServerAllocator a = { h, fault_alloc, fault_free };
    CHECK(server_inbox_new(&l, &a, &in) == SERVER_OK);
    return in;
}

static void heap_fail(FaultHeap *h) {
    pthread_mutex_lock(&h->mu);
    h->fail_next = true;
    pthread_mutex_unlock(&h->mu);
}

static void heap_wait(FaultHeap *h) {
    struct timespec until;
    CHECK(clock_gettime(CLOCK_REALTIME, &until) == 0);
    until.tv_sec += 5;
    pthread_mutex_lock(&h->mu);
    while (!h->entered) CHECK(pthread_cond_timedwait(&h->cv, &h->mu, &until) == 0);
    pthread_mutex_unlock(&h->mu);
}

static void heap_go(FaultHeap *h) {
    pthread_mutex_lock(&h->mu);
    h->go = true;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
}

static void heap_finish(FaultHeap *h) {
    CHECK(h->blocks == 0 && h->bytes == 0);
    CHECK(pthread_cond_destroy(&h->cv) == 0);
    CHECK(pthread_mutex_destroy(&h->mu) == 0);
}

static void validation(void) {
    ServerInboxLimits l = limits();
    ServerInbox *in = NULL;
    l.generation = 0;
    CHECK(server_inbox_new(&l, NULL, &in) == SERVER_INVALID && !in);
    l = limits(); l.max_items = SIZE_MAX;
    CHECK(server_inbox_new(&l, NULL, &in) == SERVER_INVALID && !in);
    l = limits(); l.max_payload = SIZE_MAX;
    CHECK(server_inbox_new(&l, NULL, &in) == SERVER_INVALID && !in);
    CHECK(server_message_cost(SIZE_MAX) == SIZE_MAX);
    l = limits(); l.max_producers = 1;
    in = make_inbox(l);
    CHECK(fcntl(server_inbox_fd(in), F_GETFL) & O_NONBLOCK);
    CHECK(fcntl(server_inbox_fd(in), F_GETFD) & FD_CLOEXEC);
    ServerProducer *p = NULL;
    CHECK(server_producer_new(in, 9, &p) == SERVER_STALE && !p);
    p = producer(in, 10);
    ServerProducer *other = NULL;
    CHECK(server_producer_new(in, 10, &other) == SERVER_FULL && !other);
    ServerMessage *m = NULL;
    CHECK(server_message_reserve(p, &plain, SIZE_MAX, &m) == SERVER_INVALID && !m);
    CHECK(server_inbox_post(p, &plain, NULL, 1) == SERVER_INVALID);
    ServerTag bad = plain; bad.session_slot = 0;
    CHECK(server_inbox_post(p, &bad, NULL, 0) == SERVER_STALE);
    bad.session_slot = 2;
    CHECK(server_inbox_post(p, &bad, NULL, 0) == SERVER_INVALID);
    server_producer_free(p);
    p = producer(in, 10);
    server_producer_free(p);
    int fd = server_inbox_fd(in);
    server_inbox_free(in);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

static void budget_and_ownership(void) {
    ServerInboxLimits l = limits();
    l.max_items = 3;
    l.max_bytes = 2 * server_message_cost(4);
    ServerInbox *in = make_inbox(l);
    ServerProducer *p = producer(in, 10);
    char payload[] = "abc";
    CHECK(server_inbox_post(p, &plain, payload, 4) == SERVER_OK);
    payload[0] = 'z'; /* queued bytes are a host-owned copy */
    CHECK(server_inbox_post(p, &plain, "def", 4) == SERVER_OK);
    CHECK(server_inbox_post(p, &plain, "ghi", 4) == SERVER_FULL); /* byte cap first */
    CHECK(server_inbox_take(in, 0, SIZE_MAX) == NULL);
    CHECK(server_inbox_take(in, 2, 0) == NULL);
    ServerMessage *m = server_inbox_take(in, 2, 1); /* first frame makes progress */
    CHECK(m && !server_message_next(m));
    CHECK(server_message_length(m) == 4 && !memcmp(server_message_data(m), "abc", 4));
    CHECK(server_message_generation(m) == 10);
    CHECK(server_message_tag(m)->target_generation == 101);
    CHECK(server_message_current(m));
    CHECK(stats(in).queued == 1 && stats(in).used_items == 2);
    CHECK(server_inbox_post(p, &plain, "ghi", 4) == SERVER_FULL); /* batch still charged */
    server_message_release(m);
    CHECK(server_inbox_post(p, &plain, "ghi", 4) == SERVER_OK);
    release_batch(server_inbox_take(in, 3, SIZE_MAX));
    CHECK(stats(in).used_items == 0 && stats(in).used_bytes == 0);
    CHECK(stats(in).peak_bytes == l.max_bytes);
    server_producer_free(p);
    server_inbox_free(in);
    l.max_bytes = 4096;
    in = make_inbox(l);
    p = producer(in, 10);
    for (int i = 0; i < 3; i++) CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_OK);
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_FULL); /* item cap first */
    release_batch(server_inbox_take(in, 3, SIZE_MAX));
    server_producer_free(p);
    server_inbox_free(in);
}

static void allocation_rollback(void) {
    FaultHeap h; heap_init(&h);
    ServerInboxLimits l = limits(); l.max_items = 1; l.max_producers = 1;
    ServerInbox *in = NULL;
    ServerAllocator a = { &h, fault_alloc, fault_free };
    heap_fail(&h);
    CHECK(server_inbox_new(&l, &a, &in) == SERVER_NOMEM && !in);
    in = fault_inbox(&h, l);
    ServerProducer *p = NULL;
    heap_fail(&h);
    CHECK(server_producer_new(in, 10, &p) == SERVER_NOMEM && !p);
    CHECK(stats(in).producers == 0);
    p = producer(in, 10);
    heap_fail(&h);
    CHECK(server_inbox_post(p, &plain, "test", 4) == SERVER_NOMEM);
    CHECK(stats(in).used_items == 0 && stats(in).used_bytes == 0);
    CHECK(stats(in).rejected_oom == 1);
    ServerMessage *m;
    CHECK(server_message_reserve(p, &plain, 4, &m) == SERVER_OK);
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_FULL);
    server_message_cancel(m);
    CHECK(server_inbox_post(p, &plain, "good", 4) == SERVER_OK);
    release_batch(server_inbox_take(in, 1, SIZE_MAX));
    server_producer_free(p);
    server_inbox_free(in);
    heap_finish(&h);
}

static void terminal_under_pressure(void) {
    FaultHeap h; heap_init(&h);
    ServerInboxLimits l = limits(); l.max_items = 2;
    ServerInbox *in = fault_inbox(&h, l);
    ServerProducer *p = producer(in, 10);
    CHECK(server_inbox_session_open(in, 0, 20) == SERVER_OK);
    CHECK(server_inbox_session_open(in, 1, UINT64_MAX) == SERVER_OK);
    ServerTag t = plain; t.session_slot = 0; t.session_generation = 20;
    CHECK(server_inbox_post(p, &t, "old", 4) == SERVER_OK);
    ServerMessage *reservation;
    CHECK(server_message_reserve(p, &t, 4, &reservation) == SERVER_OK);
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_FULL);
    heap_fail(&h);
    CHECK(server_producer_terminal(p, 0, 20, 41) == SERVER_OK);
    CHECK(server_producer_terminal(p, 0, 20, 99) == SERVER_OK);
    CHECK(server_producer_terminal(p, 1, UINT64_MAX, 42) == SERVER_OK);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK);
    CHECK(server_inbox_session_open(in, 0, 21) == SERVER_BUSY);
    ServerTerminal end;
    CHECK(server_inbox_terminal_take(in, &end) && end.session_slot == 0 && end.reason == 41);
    CHECK(server_inbox_terminal_take(in, &end) && end.session_slot == 1 && end.reason == 42);
    CHECK(!server_inbox_terminal_take(in, &end));
    CHECK(server_inbox_session_open(in, 1, UINT64_MAX) == SERVER_STALE); /* no wrap/reuse */
    CHECK(server_message_publish(reservation) == SERVER_STALE);
    ServerMessage *m = server_inbox_take(in, 1, SIZE_MAX);
    CHECK(m && !server_message_current(m));
    CHECK(server_inbox_session_open(in, 0, 21) == SERVER_BUSY); /* in-flight still holds old generation */
    server_message_release(m);
    CHECK(server_inbox_session_open(in, 0, 21) == SERVER_OK);
    CHECK(server_producer_terminal(p, 0, 20, 77) == SERVER_STALE);
    CHECK(server_inbox_post(p, &t, "old", 4) == SERVER_STALE);
    t.session_generation = 21;
    CHECK(server_inbox_post(p, &t, "new", 4) == SERVER_NOMEM); /* terminal path never allocated */
    CHECK(server_inbox_post(p, &t, "new", 4) == SERVER_OK);
    m = server_inbox_take(in, 1, SIZE_MAX);
    CHECK(m && server_message_current(m));
    server_message_release(m);
    server_producer_free(p);
    server_inbox_free(in);
    heap_finish(&h);
}

typedef struct PublishArg { ServerProducer *p; ServerResult result; } PublishArg;
static void *publish_one(void *ctx) {
    PublishArg *a = ctx;
    a->result = server_inbox_post(a->p, &plain, "data", 4);
    return NULL;
}

static void close_during_reservation(void) {
    FaultHeap h; heap_init(&h);
    ServerInbox *in = fault_inbox(&h, limits());
    ServerProducer *p = producer(in, 10);
    h.pause_alloc = true;
    PublishArg arg = { p, SERVER_INVALID };
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, publish_one, &arg) == 0);
    heap_wait(&h);
    CHECK(stats(in).used_items == 1);
    server_inbox_close(in, 17);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK);
    server_inbox_free(in); /* producer + reserved message keep the shell alive */
    heap_go(&h);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(arg.result == SERVER_CLOSED);
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_CLOSED);
    server_producer_free(p);
    heap_finish(&h);
}

static void *release_one(void *m) { server_message_release(m); return NULL; }

static void release_before_credit(void) {
    FaultHeap h; heap_init(&h);
    ServerInboxLimits l = limits(); l.max_items = 1;
    ServerInbox *in = fault_inbox(&h, l);
    ServerProducer *p = producer(in, 10);
    CHECK(server_inbox_post(p, &plain, "data", 4) == SERVER_OK);
    ServerMessage *m = server_inbox_take(in, 1, SIZE_MAX);
    h.pause_free = true;
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, release_one, m) == 0);
    heap_wait(&h);
    CHECK(stats(in).used_items == 1 && stats(in).used_bytes == server_message_cost(4));
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_FULL);
    heap_go(&h);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(server_inbox_post(p, &plain, NULL, 0) == SERVER_OK);
    server_producer_free(p);
    server_inbox_free(in);
    heap_finish(&h);
}

static void detached_lifetime_and_generation(void) {
    FaultHeap h; heap_init(&h);
    ServerInbox *old = fault_inbox(&h, limits());
    ServerProducer *p = producer(old, 10);
    CHECK(server_inbox_post(p, &plain, "read", 4) == SERVER_OK);
    ServerMessage *m = server_inbox_take(old, 1, SIZE_MAX), *reserved;
    CHECK(server_message_reserve(p, &plain, 4, &reserved) == SERVER_OK);
    server_inbox_free(old);
    server_producer_free(p); /* both message references are sufficient */
    CHECK(server_message_generation(m) == 10 && !server_message_current(m));
    CHECK(!memcmp(server_message_data(m), "read", 4));
    CHECK(server_message_publish(reserved) == SERVER_CLOSED);
    ServerInboxLimits l = limits(); l.generation = 11;
    ServerInbox *fresh = fault_inbox(&h, l);
    CHECK(server_producer_new(fresh, 10, &p) == SERVER_STALE);
    p = producer(fresh, 11);
    CHECK(server_inbox_post(p, &plain, "new", 4) == SERVER_OK);
    server_message_release(m);
    m = server_inbox_take(fresh, 1, SIZE_MAX);
    CHECK(server_message_current(m) && server_message_generation(m) == 11);
    server_message_release(m);
    server_producer_free(p);
    server_inbox_free(fresh);
    heap_finish(&h);
}

static void wake_latch(void) {
    ServerInbox *in = make_inbox(limits());
    ServerProducer *p = producer(in, 10);
    CHECK(server_inbox_wait(in, 0) == SERVER_TIMEOUT);
    server_inbox_wake(in);
    server_inbox_wake(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK);
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 2) == SERVER_TIMEOUT);
    CHECK(server_inbox_post(p, &plain, "a", 1) == SERVER_OK);
    CHECK(server_inbox_post(p, &plain, "b", 1) == SERVER_OK);
    release_batch(server_inbox_take(in, 1, SIZE_MAX));
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK); /* bounded drain left work */
    release_batch(server_inbox_take(in, 1, SIZE_MAX));
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_TIMEOUT);
    server_inbox_ack(in); /* acks without a latch: no byte to read */
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_TIMEOUT);
    server_inbox_wake(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK);
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_TIMEOUT);
    CHECK(server_inbox_session_open(in, 0, 1) == SERVER_OK);
    CHECK(server_producer_terminal(p, 0, 1, 1) == SERVER_OK);
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK); /* terminal alone is enough */
    ServerTerminal end;
    CHECK(server_inbox_terminal_take(in, &end));
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_TIMEOUT);
    server_inbox_close(in, 21);
    server_inbox_close(in, 22);
    server_inbox_ack(in);
    CHECK(server_inbox_wait(in, 0) == SERVER_OK); /* shutdown is sticky */
    CHECK(stats(in).close_reason == 21);
    server_producer_free(p);
    server_inbox_free(in);
}

enum { THREADS = 6, EACH = 2000 };
typedef struct Sample { uint32_t producer, sequence; uint64_t check; } Sample;
typedef struct ThreadArg { ServerProducer *p; uint32_t index; } ThreadArg;

static void *produce_many(void *ctx) {
    ThreadArg *a = ctx;
    uint64_t deadline = now_ms() + 15000;
    for (uint32_t i = 0; i < EACH; i++) {
        Sample sample = { a->index, i, ((uint64_t)a->index << 32) | i };
        ServerResult r;
        do {
            r = server_inbox_post(a->p, &plain, &sample, sizeof sample);
            CHECK(now_ms() < deadline);
            if (r == SERVER_FULL) {
                struct timespec pause = { .tv_nsec = 10000 };
                nanosleep(&pause, NULL);
            }
        } while (r == SERVER_FULL);
        CHECK(r == SERVER_OK);
    }
    server_producer_free(a->p);
    return NULL;
}

static void concurrent_fifo_and_wake(void) {
    FaultHeap h; heap_init(&h);
    ServerInboxLimits l = limits(); l.max_items = 32;
    l.max_bytes = 32 * server_message_cost(sizeof(Sample));
    ServerInbox *in = fault_inbox(&h, l);
    pthread_t threads[THREADS];
    ThreadArg args[THREADS];
    uint32_t expected[THREADS] = {0};
    for (uint32_t i = 0; i < THREADS; i++) {
        args[i] = (ThreadArg){ producer(in, 10), i };
        CHECK(pthread_create(&threads[i], NULL, produce_many, &args[i]) == 0);
    }
    uint32_t got = 0;
    uint64_t until = now_ms() + 15000;
    while (got < THREADS * EACH) {
        ServerMessage *m = server_inbox_take(in, 7, SIZE_MAX);
        while (m) {
            CHECK(server_message_length(m) == sizeof(Sample));
            Sample sample;
            memcpy(&sample, server_message_data(m), sizeof sample);
            CHECK(sample.producer < THREADS);
            CHECK(sample.sequence == expected[sample.producer]++);
            CHECK(sample.check == (((uint64_t)sample.producer << 32) | sample.sequence));
            ServerMessage *next = server_message_next(m);
            server_message_release(m);
            m = next;
            got++;
        }
        server_inbox_ack(in); /* races with publication on every pass */
        if (got < THREADS * EACH) {
            ServerResult r = server_inbox_wait(in, 100);
            CHECK(r == SERVER_OK || r == SERVER_TIMEOUT);
        }
        CHECK(now_ms() < until);
    }
    for (int i = 0; i < THREADS; i++) CHECK(pthread_join(threads[i], NULL) == 0);
    ServerInboxStats s = stats(in);
    CHECK(s.published == THREADS * EACH && s.used_items == 0 && s.used_bytes == 0);
    CHECK(s.peak_items <= l.max_items && s.peak_bytes <= l.max_bytes);
    server_inbox_free(in);
    heap_finish(&h);
}

static void *publish_until_close(void *ctx) {
    ServerProducer *p = ctx;
    uint64_t until = now_ms() + 15000;
    for (;;) {
        ServerResult r = server_inbox_post(p, &plain, "race", 4);
        if (r == SERVER_CLOSED) break;
        CHECK(r == SERVER_OK || r == SERVER_FULL);
        CHECK(now_ms() < until);
    }
    server_producer_free(p);
    return NULL;
}

static void concurrent_close(void) {
    for (int round = 0; round < 100; round++) {
        FaultHeap h; heap_init(&h);
        ServerInbox *in = fault_inbox(&h, limits());
        pthread_t threads[3];
        for (int i = 0; i < 3; i++) {
            ServerProducer *p = producer(in, 10);
            CHECK(pthread_create(&threads[i], NULL, publish_until_close, p) == 0);
        }
        server_inbox_free(in); /* races with reserve, allocate, publish and retry */
        for (int i = 0; i < 3; i++) CHECK(pthread_join(threads[i], NULL) == 0);
        heap_finish(&h);
    }
}

static ServerInboxLimits channel_limits(void) {
    ServerInboxLimits l = limits();
    l.max_items = 12; l.max_channels = 3; l.channel_items = 4; l.channel_bytes = 2048;
    return l;
}

static void fair_channels(void) {
    ServerInbox *in = make_inbox(channel_limits()); ServerProducer *p = producer(in, 10);
    ServerTag tag = plain;
    for (uint64_t key = 1; key <= 3; ++key) {
        tag.channel = key;
        for (unsigned seq = 0; seq < 4-key; ++seq) {
            tag.kind = seq; /* data and control kinds share publication order */
            CHECK(server_inbox_post(p, &tag, &seq, sizeof seq) == SERVER_OK);
        }
    }
    const uint64_t expected[] = {1, 2, 3, 1, 2, 1};
    unsigned sequence[4] = {0};
    for (unsigned batch = 0; batch < 3; ++batch) {
        ServerMessage *m = server_inbox_take(in, 2, SIZE_MAX);
        for (unsigned i = 0; i < 2; ++i) {
            CHECK(m); const ServerTag *t = server_message_tag(m);
            CHECK(t->channel == expected[batch*2+i] && t->kind == sequence[t->channel]++);
            unsigned seq; memcpy(&seq, server_message_data(m), sizeof seq); CHECK(seq == t->kind);
            ServerMessage *next = server_message_next(m); server_message_release(m); m = next;
        }
        CHECK(!m); server_inbox_ack(in);
        CHECK(server_inbox_wait(in, 0) == (batch < 2 ? SERVER_OK : SERVER_TIMEOUT));
    }
    CHECK(stats(in).used_items == 0 && stats(in).used_channels == 0 && stats(in).peak_channels == 3);
    server_producer_free(p); server_inbox_free(in);
}

static void channel_credits(void) {
    ServerInboxLimits l = channel_limits(); l.max_channels = 2; l.channel_items = 2;
    FaultHeap h; heap_init(&h); ServerInbox *in = fault_inbox(&h, l); ServerProducer *p = producer(in, 10);
    ServerTag a = plain, b = plain, c = plain; a.channel = 1; b.channel = 2; c.channel = 3;
    ServerMessage *reserved, *m;
    CHECK(server_message_reserve(p, &a, 4, &reserved) == SERVER_OK);
    CHECK(server_inbox_post(p, &a, "one", 4) == SERVER_OK);
    CHECK(server_inbox_post(p, &a, "two", 4) == SERVER_FULL);
    CHECK(server_inbox_post(p, &b, "two", 4) == SERVER_OK); /* independent channel credit */
    CHECK(server_inbox_post(p, &c, "new", 4) == SERVER_FULL); /* bounded channel table */
    m = server_inbox_take(in, 1, SIZE_MAX); CHECK(m && server_message_tag(m)->channel == 1);
    CHECK(server_inbox_post(p, &a, "two", 4) == SERVER_FULL); /* detached still charged */
    server_message_cancel(reserved);
    CHECK(server_inbox_post(p, &a, "two", 4) == SERVER_OK);
    server_message_release(m);
    release_batch(server_inbox_take(in, 12, SIZE_MAX));
    CHECK(stats(in).used_channels == 0 && stats(in).rejected_channel == 3);
    CHECK(server_inbox_post(p, &c, "new", 4) == SERVER_OK); /* reclaimed slot */
    c.channel_generation++;
    CHECK(server_inbox_post(p, &c, "new", 4) == SERVER_OK); /* new incarnation is a different stream */
    CHECK(stats(in).used_channels == 2);
    release_batch(server_inbox_take(in, 12, SIZE_MAX));
    CHECK(server_message_reserve(p, &a, 4, &reserved) == SERVER_OK);
    CHECK(server_inbox_post(p, &b, "two", 4) == SERVER_OK);
    m = server_inbox_take(in, 1, SIZE_MAX); CHECK(m);
    server_inbox_free(in); /* both channel charges outlive the consumer */
    server_message_cancel(reserved); server_message_release(m); server_producer_free(p); heap_finish(&h);
}

static void channel_byte_credits(void) {
    ServerInboxLimits l = channel_limits(); l.channel_bytes = 2*server_message_cost(4);
    ServerInbox *in = make_inbox(l); ServerProducer *p = producer(in, 10);
    ServerTag a = plain, b = plain; a.channel = 1; b.channel = 2;
    CHECK(server_inbox_post(p, &a, "one", 4) == SERVER_OK);
    CHECK(server_inbox_post(p, &a, "two", 4) == SERVER_OK);
    CHECK(server_inbox_post(p, &a, NULL, 0) == SERVER_FULL);
    CHECK(server_inbox_post(p, &b, "new", 4) == SERVER_OK);
    ServerMessage *m = server_inbox_take(in, 4, 1); /* soft byte budget takes exactly one frame */
    CHECK(m && !server_message_next(m) && server_message_tag(m)->channel == 1);
    CHECK(server_inbox_post(p, &a, NULL, 0) == SERVER_FULL);
    server_message_release(m);
    CHECK(server_inbox_post(p, &a, "tri", 4) == SERVER_OK);
    m = server_inbox_take(in, 4, 1); /* cursor carries over to the next bounded batch */
    CHECK(m && !server_message_next(m) && server_message_tag(m)->channel == 2); server_message_release(m);
    release_batch(server_inbox_take(in, 12, SIZE_MAX));
    CHECK(!stats(in).used_bytes && !stats(in).used_channels);
    server_producer_free(p); server_inbox_free(in);
}

static size_t node_count(ServerBudget *tree) {
    uint32_t cursor = 0; size_t n = 0; ServerBudgetStats s;
    while (server_budget_next(tree, &cursor, &s)) n++;
    return n;
}

static ServerBudgetStats node_stats(ServerBudget *b) { ServerBudgetStats s; server_budget_stats(b, &s); return s; }

/* Budget nodes mirror the inbox's own charge exactly: header + payload,
 * reserved before allocation, held while detached, returned after free. */
static void budget_accounting(void) {
    FaultHeap h; heap_init(&h);
    size_t cost = server_message_cost(100);
    ServerBudgetLimits pl = { 3*cost, SERVER_BUDGET_UNLIMITED, cost, 0 };
    ServerBudget *root; CHECK(server_budget_new(NULL, "process", &pl, &root) == SERVER_OK);
    ServerInboxLimits l = limits();
    l.budget_parent = root; l.budget_name = "a.rx"; l.budget_class = SERVER_BUDGET_DATA;
    ServerInbox *a = fault_inbox(&h, l);
    l.budget_name = "b.ctl"; l.budget_class = SERVER_BUDGET_CONTROL;
    ServerInbox *b = fault_inbox(&h, l);
    l.budget_name = "c.rx"; l.budget_class = SERVER_BUDGET_DATA; l.max_items = 1;
    ServerInbox *c = fault_inbox(&h, l);
    l.budget_class = 7;
    ServerInbox *bad = NULL; CHECK(server_inbox_new(&l, NULL, &bad) == SERVER_INVALID && !bad);
    ServerInbox *unbudgeted = make_inbox(limits());
    CHECK(node_count(root) == 4 && server_inbox_budget(a) && !server_inbox_budget(unbudgeted));
    server_inbox_free(unbudgeted);
    size_t baseline;
    ServerProducer *pa = producer(a, 10), *pb = producer(b, 10), *pc = producer(c, 10);
    pthread_mutex_lock(&h.mu); baseline = h.bytes; pthread_mutex_unlock(&h.mu);
    unsigned char data[100] = {0};
    ServerMessage *m;
    CHECK(server_message_reserve(pa, &plain, 100, &m) == SERVER_OK);
    CHECK(server_inbox_post(pa, &plain, data, 100) == SERVER_OK);
    /* Root has one more cost of room, but it is control headroom. */
    CHECK(server_inbox_post(pa, &plain, data, 100) == SERVER_FULL);
    CHECK(stats(a).rejected_full == 1 && stats(a).rejected_budget == 1 && node_stats(root).refused_data == 1);
    CHECK(server_inbox_post(pb, &plain, data, 100) == SERVER_OK);
    CHECK(server_inbox_post(pb, &plain, data, 100) == SERVER_FULL && node_stats(root).refused_control == 1);
    pthread_mutex_lock(&h.mu); size_t live = h.bytes-baseline; pthread_mutex_unlock(&h.mu);
    CHECK(node_stats(root).used_bytes == 3*cost && live == 3*cost && node_stats(root).used_items == 3);
    CHECK(node_stats(server_inbox_budget(a)).used_bytes == stats(a).used_bytes && stats(a).used_bytes == 2*cost);
    ServerBudgetRefusal r; CHECK(server_budget_last_refusal(root, &r) && !strcmp(r.node, "process"));
    CHECK(r.budget_class == SERVER_BUDGET_CONTROL && r.bytes == cost);
    /* Cancel and a detached batch: the charge follows the memory. */
    server_message_cancel(m);
    CHECK(node_stats(root).used_bytes == 2*cost);
    ServerMessage *taken = server_inbox_take(a, 1, SIZE_MAX); CHECK(taken);
    CHECK(node_stats(root).used_bytes == 2*cost);
    /* The node survives inbox_free while a detached message is held. */
    server_producer_free(pa); server_inbox_free(a);
    CHECK(node_count(root) == 4 && node_stats(root).used_bytes == 2*cost);
    server_message_release(taken);
    CHECK(node_count(root) == 3 && node_stats(root).used_bytes == cost);
    /* A local inbox limit is attributed to its own node, not the parent. */
    CHECK(server_inbox_post(pc, &plain, data, 100) == SERVER_OK);
    CHECK(server_inbox_post(pc, &plain, data, 100) == SERVER_FULL && !stats(c).rejected_budget);
    ServerBudgetStats cs = node_stats(server_inbox_budget(c));
    CHECK(cs.refused_data == 1 && cs.limits.items == 1 && cs.limits.bytes == l.max_bytes && !strcmp(cs.parent, "process"));
    CHECK(node_stats(root).refused_data == 1);
    /* Allocation failure returns the whole charge. */
    release_batch(server_inbox_take(c, 4, SIZE_MAX));
    heap_fail(&h);
    CHECK(server_inbox_post(pc, &plain, data, 100) == SERVER_NOMEM);
    CHECK(node_stats(root).used_bytes == cost && !node_stats(server_inbox_budget(c)).used_bytes);
    server_producer_free(pb); server_producer_free(pc);
    server_inbox_free(b); server_inbox_free(c);
    CHECK(node_count(root) == 1 && !node_stats(root).used_bytes && !node_stats(root).used_items);
    server_budget_free(root);
    heap_finish(&h);
}

/* Channel lookups after heavy churn of a full table: every frame goes to
 * its own stream (FIFO per key, round robin between keys), a new key is
 * refused exactly when every slot is taken, and slots come back. Keys share
 * hash buckets on purpose (only 2 bits differ in the generation). */
static void channel_index_churn(void) {
    enum { KEYS = 96, SLOTS = 32 };
    ServerInboxLimits l = limits(); l.max_items = 1024; l.max_bytes = 1u << 20; l.max_channels = SLOTS;
    l.channel_items = 64; l.channel_bytes = 1u << 16;
    ServerInbox *in = make_inbox(l); ServerProducer *p = producer(in, 10);
    unsigned queued[KEYS] = {0}, sent[KEYS] = {0}, seen[KEYS] = {0}, live = 0;
    uint64_t rng = 12345;
    for (unsigned round = 0; round < 20000; ++round) {
        rng = rng*6364136223846793005ull+1442695040888963407ull;
        unsigned key = (unsigned)(rng >> 33) % KEYS;
        if ((rng >> 20) % 4) {
            ServerTag t = plain; t.channel = key/4; t.channel_generation = key%4; t.kind = sent[key];
            ServerResult r = server_inbox_post(p, &t, &sent[key], sizeof sent[key]);
            bool table_full = !queued[key] && live == SLOTS;
            if (table_full || queued[key] == 64) { CHECK(r == SERVER_FULL); continue; }
            CHECK(r == SERVER_OK); if (!queued[key]++) live++; sent[key]++;
        } else {
            ServerMessage *m = server_inbox_take(in, (rng >> 40) % 64 + 1, SIZE_MAX);
            while (m) {
                const ServerTag *t = server_message_tag(m); unsigned k = (unsigned)(t->channel*4+t->channel_generation);
                CHECK(k < KEYS && t->kind == seen[k]++ && queued[k]);
                ServerMessage *next = server_message_next(m); server_message_release(m); m = next;
                if (!--queued[k]) live--;
            }
        }
        CHECK(stats(in).used_channels == live);
    }
    release_batch(server_inbox_take(in, SIZE_MAX, SIZE_MAX));
    CHECK(!stats(in).used_channels && !stats(in).used_items);
    server_producer_free(p); server_inbox_free(in);
}

/* Channels take turns in the order they got their first queued frame; a
 * channel that still has frames after its turn goes to the end of the
 * round, and one that becomes ready joins the end. No channel waits more
 * than one round, however sparse the table. */
static void ready_round_robin(void) {
    ServerInboxLimits l = channel_limits(); l.max_channels = 256;
    ServerInbox *in = make_inbox(l); ServerProducer *p = producer(in, 10);
    ServerTag a = plain, b = plain, c = plain; a.channel = 1; b.channel = 2; c.channel = 3;
    CHECK(server_inbox_post(p, &a, "a1", 3) == SERVER_OK && server_inbox_post(p, &a, "a2", 3) == SERVER_OK);
    CHECK(server_inbox_post(p, &b, "b1", 3) == SERVER_OK);
    ServerMessage *m = server_inbox_take(in, 1, SIZE_MAX); CHECK(m && !strcmp(server_message_data(m), "a1"));
    server_message_release(m);
    CHECK(server_inbox_post(p, &c, "c1", 3) == SERVER_OK);
    const char *order[] = {"b1", "a2", "c1"}; m = server_inbox_take(in, 8, SIZE_MAX);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(m && !strcmp(server_message_data(m), order[i]));
        ServerMessage *next = server_message_next(m); server_message_release(m); m = next;
    }
    CHECK(!m && !stats(in).used_channels);
    server_producer_free(p); server_inbox_free(in);
}

int main(void) {
    void (*tests[])(void) = { validation, budget_and_ownership, allocation_rollback,
        terminal_under_pressure, close_during_reservation, release_before_credit,
        detached_lifetime_and_generation, wake_latch, concurrent_fifo_and_wake, concurrent_close,
        fair_channels, channel_credits, channel_byte_credits, budget_accounting, channel_index_churn, ready_round_robin };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) tests[i]();
    puts("server inbox: 16 passed, 0 failed");
    return 0;
}
