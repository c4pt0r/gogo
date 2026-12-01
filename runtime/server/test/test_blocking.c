#define _POSIX_C_SOURCE 200809L
#include "blocking.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static void sleep_ms(unsigned ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&ts, NULL); }

/* A gate the "block" op waits on; counts entries and runs. */
typedef struct Gate {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool open;
    int entered, runs, saw_cancel;
} Gate;
static Gate gate = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, 0, 0, 0 };
static void gate_reset(void) {
    pthread_mutex_lock(&gate.mu); gate.open = false; gate.entered = gate.runs = gate.saw_cancel = 0; pthread_mutex_unlock(&gate.mu);
}
static void gate_open(void) {
    pthread_mutex_lock(&gate.mu); gate.open = true; pthread_cond_broadcast(&gate.cv); pthread_mutex_unlock(&gate.mu);
}
static void gate_wait_entered(int n) {
    pthread_mutex_lock(&gate.mu);
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 5;
    while (gate.entered < n) CHECK(pthread_cond_timedwait(&gate.cv, &gate.mu, &until) == 0);
    pthread_mutex_unlock(&gate.mu);
}
/* Reverses the input into the output. */
static int op_echo(void *ctx, const ServerBlockingWork *w, size_t *n) {
    (void)ctx;
    const unsigned char *in = w->input; unsigned char *out = w->output;
    size_t k = w->input_length < w->output_capacity ? w->input_length : w->output_capacity;
    for (size_t i = 0; i < k; i++) out[i] = in[w->input_length - 1 - i];
    *n = k;
    return 7;
}
/* Blocks until the gate opens (or the task is cancelled, if asked). */
static int op_block(void *ctx, const ServerBlockingWork *w, size_t *n) {
    bool honour_cancel = ctx != NULL;
    pthread_mutex_lock(&gate.mu);
    gate.entered++; gate.runs++; pthread_cond_broadcast(&gate.cv);
    while (!gate.open) {
        if (honour_cancel && server_blocking_canceled(w->task)) { gate.saw_cancel++; break; }
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 2000000; if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&gate.cv, &gate.mu, &until);
    }
    pthread_mutex_unlock(&gate.mu);
    memset(w->output, 0xab, w->output_capacity); *n = w->output_capacity;
    return 1;
}

/* Wake counter for clients. */
typedef struct Waker { pthread_mutex_t mu; pthread_cond_t cv; int wakes; } Waker;
static void waker_init(Waker *w) { pthread_mutex_init(&w->mu, NULL); pthread_cond_init(&w->cv, NULL); w->wakes = 0; }
static void waker_end(Waker *w) { pthread_cond_destroy(&w->cv); pthread_mutex_destroy(&w->mu); }
static void wake(void *ctx) { Waker *w = ctx; pthread_mutex_lock(&w->mu); w->wakes++; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->mu); }
static int wakes(Waker *w) { pthread_mutex_lock(&w->mu); int n = w->wakes; pthread_mutex_unlock(&w->mu); return n; }
static ServerBlockingTask *take_wait(ServerBlockingClient *c, Waker *w) {
    pthread_mutex_lock(&w->mu);
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 5;
    ServerBlockingTask *t;
    for (;;) {
        pthread_mutex_unlock(&w->mu);
        t = server_blocking_take(c);
        pthread_mutex_lock(&w->mu);
        if (t) break;
        int r = pthread_cond_timedwait(&w->cv, &w->mu, &until);
        CHECK(r == 0 || server_blocking_ready(c));
    }
    pthread_mutex_unlock(&w->mu);
    return t;
}
static ServerBlockingStats stats(ServerBlockingPool *p) { ServerBlockingStats s; server_blocking_stats(p, &s); return s; }
static void wait_running(ServerBlockingPool *p, size_t n) {
    for (int i = 0; i < 5000 && stats(p).running != n; i++) sleep_ms(1);
    CHECK(stats(p).running == n);
}

/* Budget hook: counts outstanding charge; refuses beyond a limit. */
typedef struct Budget { pthread_mutex_t mu; size_t used, limit; uint64_t charges, uncharges; } Budget;
static bool charge(void *ctx, uint32_t client, size_t bytes) {
    (void)client; Budget *b = ctx; bool ok;
    pthread_mutex_lock(&b->mu);
    ok = bytes <= b->limit - b->used;
    if (ok) { b->used += bytes; b->charges++; }
    pthread_mutex_unlock(&b->mu);
    return ok;
}
static void uncharge(void *ctx, uint32_t client, size_t bytes) {
    (void)client; Budget *b = ctx;
    pthread_mutex_lock(&b->mu); CHECK(b->used >= bytes); b->used -= bytes; b->uncharges++; pthread_mutex_unlock(&b->mu);
}

static int own_refusals;
static void refused(void *ctx, uint32_t client, size_t bytes) { (void)ctx; (void)client; CHECK(bytes > 0); own_refusals++; }
static ServerBlockingConfig config(uint32_t threads, uint32_t queue) {
    ServerBlockingConfig c; server_blocking_defaults(&c);
    c.threads = threads; c.queue_capacity = queue; c.client_tasks = queue + threads;
    c.client_threads = threads; /* share tests set their own */
    c.ops[0] = (ServerBlockingOp){ .fn = op_echo };
    c.ops[1] = (ServerBlockingOp){ .fn = op_block };
    c.ops[2] = (ServerBlockingOp){ .fn = op_block, .ctx = (void *)1 };
    return c;
}

static void basic(void) {
    ServerBlockingConfig c = config(2, 4);
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 3, 9, wake, &w, &cl) == SERVER_OK);
    char input[] = "abc"; uint64_t id; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(cl, 0, input, 3, 8, 0, 42, &id, &why) == SERVER_OK && why == SERVER_BLOCKING_ACCEPTED && id);
    input[0] = 'z'; /* the pool owns a copy */
    ServerBlockingTask *t = take_wait(cl, &w);
    CHECK(server_blocking_task_id(t) == id && server_blocking_task_cookie(t) == 42 && server_blocking_task_generation(t) == 9);
    CHECK(server_blocking_task_result(t) == SERVER_OK && server_blocking_task_code(t) == 7);
    size_t n; const char *out = server_blocking_task_output(t, &n);
    CHECK(n == 3 && !memcmp(out, "cba", 3));
    CHECK(stats(p).held_bytes > 0 && server_blocking_outstanding(cl) == 0);
    server_blocking_release(t);
    CHECK(!server_blocking_cancel(cl, id)); /* taken: unknown */
    ServerBlockingStats s = stats(p);
    CHECK(s.held_bytes == 0 && s.submitted == 1 && s.finished == 1 && s.taken == 1 && s.clients == 1);
    server_blocking_client_close(cl);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&w);
}

static void bounds(void) {
    gate_reset();
    Budget b = { PTHREAD_MUTEX_INITIALIZER, 0, SIZE_MAX, 0, 0 };
    ServerBlockingConfig c = config(1, 2);
    c.client_tasks = 3; c.max_input = 16; c.max_output = 16;
    own_refusals = 0; c.refused = refused;
    c.budget_ctx = &b; c.charge = charge; c.uncharge = uncharge;
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *a, *x;
    CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &a) == SERVER_OK);
    CHECK(server_blocking_client_new(p, 1, 1, wake, &w, &x) == SERVER_OK);
    uint64_t id; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(a, 9, NULL, 0, 0, 0, 0, &id, &why) == SERVER_INVALID && why == SERVER_BLOCKING_ARGUMENT);
    CHECK(server_blocking_submit(a, 0, "0123456789abcdefg", 17, 0, 0, 0, &id, &why) == SERVER_INVALID && why == SERVER_BLOCKING_ARGUMENT);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 17, 0, 0, &id, &why) == SERVER_INVALID);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    wait_running(p, 1);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    /* Client limit before queue limit: a has 3 outstanding. */
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_BUSY && why == SERVER_BLOCKING_CLIENT);
    CHECK(server_blocking_submit(x, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_FULL && why == SERVER_BLOCKING_QUEUE);
    ServerBlockingStats s = stats(p);
    CHECK(s.queued == 2 && s.running == 1 && s.peak_queued == 2 && s.refused_client == 1 && s.refused_queue == 1 && s.refused_argument == 3);
    CHECK(b.used == s.held_bytes && b.charges == 3);
    CHECK(own_refusals == 2); /* CLIENT and QUEUE, not ARGUMENT */
    gate_open();
    for (int i = 0; i < 3; i++) { ServerBlockingTask *t = take_wait(a, &w); CHECK(server_blocking_task_code(t) == 1); server_blocking_release(t); }
    CHECK(stats(p).held_bytes == 0 && b.used == 0 && b.uncharges == 3);
    /* Budget refusal and bytes refusal allocate nothing. */
    b.limit = 1;
    CHECK(server_blocking_submit(x, 0, "a", 1, 1, 0, 0, &id, &why) == SERVER_FULL && why == SERVER_BLOCKING_BUDGET);
    CHECK(own_refusals == 2); /* a budget refusal is the budget's own */
    b.limit = SIZE_MAX;
    server_blocking_client_close(a); server_blocking_client_close(x);
    CHECK(server_blocking_free(p, -1) == 0);
    c = config(1, 4); c.max_bytes = 200; c.max_output = 1000;
    CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &a) == SERVER_OK);
    CHECK(server_blocking_submit(a, 0, NULL, 0, 300, 0, 0, &id, &why) == SERVER_FULL && why == SERVER_BLOCKING_BYTES);
    CHECK(stats(p).refused_bytes == 1 && stats(p).held_bytes == 0);
    server_blocking_client_close(a);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&w);
    /* Invalid configurations. */
    ServerBlockingPool *none;
    c = config(0, 1); CHECK(server_blocking_new(&c, &none) == SERVER_INVALID && !none);
    c = config(1, 1); c.client_tasks = 3; CHECK(server_blocking_new(&c, &none) == SERVER_INVALID);
    c = config(1, 1); c.charge = charge; CHECK(server_blocking_new(&c, &none) == SERVER_INVALID);
    c = config(2, 1); c.client_threads = 3; CHECK(server_blocking_new(&c, &none) == SERVER_INVALID);
    c = config(1, 1); c.max_input = SIZE_MAX; CHECK(server_blocking_new(&c, &none) == SERVER_INVALID);
    c = config(1, 1); c.max_output = SERVER_BLOCKING_MAX_IO + 1; CHECK(server_blocking_new(&c, &none) == SERVER_INVALID);
    c = config(1, 1); c.max_input = c.max_output = SERVER_BLOCKING_MAX_IO; CHECK(server_blocking_new(&c, &none) == SERVER_OK);
    ServerBlockingClient *cl; uint64_t big;
    CHECK(server_blocking_client_new(none, 0, 1, NULL, NULL, &cl) == SERVER_OK);
    /* Sizes near SIZE_MAX are refused before any cost arithmetic. */
    CHECK(server_blocking_submit(cl, 0, "x", SIZE_MAX, 1, 0, 0, &big, &why) == SERVER_INVALID && why == SERVER_BLOCKING_ARGUMENT);
    CHECK(server_blocking_submit(cl, 0, NULL, 0, SIZE_MAX - 8, 0, 0, &big, &why) == SERVER_INVALID);
    server_blocking_client_close(cl); CHECK(server_blocking_free(none, -1) == 0);
}

static void cancellation(void) {
    gate_reset();
    ServerBlockingConfig c = config(1, 4);
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &cl) == SERVER_OK);
    uint64_t running, queued, done; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(cl, 2, NULL, 0, 4, 0, 0, &running, &why) == SERVER_OK);
    gate_wait_entered(1);
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 0, &queued, &why) == SERVER_OK);
    CHECK(server_blocking_cancel(cl, queued));
    CHECK(!server_blocking_cancel(cl, queued));
    CHECK(server_blocking_cancel(cl, running)); /* op honours the flag and returns early */
    for (int i = 0; i < 5000 && stats(p).late_dropped != 1; i++) sleep_ms(1);
    ServerBlockingStats s = stats(p);
    CHECK(s.late_dropped == 1 && s.canceled_queued == 1 && s.canceled_running == 1 && s.held_bytes == 0);
    pthread_mutex_lock(&gate.mu); CHECK(gate.saw_cancel == 1 && gate.runs == 1); pthread_mutex_unlock(&gate.mu);
    CHECK(wakes(&w) == 0 && !server_blocking_ready(cl) && server_blocking_outstanding(cl) == 0);
    /* Cancel a completed, not yet taken task. */
    CHECK(server_blocking_submit(cl, 0, "x", 1, 1, 0, 0, &done, &why) == SERVER_OK);
    for (int i = 0; i < 5000 && !server_blocking_ready(cl); i++) sleep_ms(1);
    CHECK(server_blocking_cancel(cl, done) && !server_blocking_ready(cl) && !server_blocking_take(cl));
    CHECK(stats(p).canceled_completed == 1 && stats(p).held_bytes == 0);
    server_blocking_client_close(cl);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&w);
}

static void deadlines(void) {
    gate_reset();
    ServerBlockingConfig c = config(1, 2);
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &cl) == SERVER_OK);
    uint64_t first, late, other; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 1, &first, &why) == SERVER_OK);
    gate_wait_entered(1);
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 20, 2, &late, &why) == SERVER_OK);
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 20, 3, &other, &why) == SERVER_OK);
    sleep_ms(40);
    /* Full queue: expired tasks are completed with TIMEOUT to make room.
     * They still count against their own client until taken. */
    ServerBlockingClient *second; CHECK(server_blocking_client_new(p, 1, 1, wake, &w, &second) == SERVER_OK);
    uint64_t fresh;
    CHECK(server_blocking_submit(cl, 0, "q", 1, 1, 0, 4, &fresh, &why) == SERVER_BUSY && why == SERVER_BLOCKING_CLIENT);
    CHECK(server_blocking_submit(second, 0, "q", 1, 1, 0, 4, &fresh, &why) == SERVER_OK);
    CHECK(stats(p).expired == 2);
    gate_open();
    ServerBlockingTask *q = take_wait(second, &w); CHECK(server_blocking_task_result(q) == SERVER_OK); server_blocking_release(q);
    server_blocking_client_close(second);
    int timeouts = 0, ok = 0;
    for (int i = 0; i < 3; i++) {
        ServerBlockingTask *t = take_wait(cl, &w);
        if (server_blocking_task_result(t) == SERVER_TIMEOUT) {
            timeouts++; CHECK(server_blocking_task_cookie(t) == 2 || server_blocking_task_cookie(t) == 3);
            size_t n; (void)server_blocking_task_output(t, &n); CHECK(n == 0);
        } else { CHECK(server_blocking_task_result(t) == SERVER_OK); ok++; }
        server_blocking_release(t);
    }
    CHECK(timeouts == 2 && ok == 1 && stats(p).expired == 2);
    pthread_mutex_lock(&gate.mu); CHECK(gate.runs == 1); pthread_mutex_unlock(&gate.mu); /* expired never ran */
    server_blocking_client_close(cl);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&w);
}

static void generations(void) {
    gate_reset();
    ServerBlockingConfig c = config(1, 4);
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker old, fresh; waker_init(&old); waker_init(&fresh);
    ServerBlockingClient *a; CHECK(server_blocking_client_new(p, 5, 1, wake, &old, &a) == SERVER_OK);
    uint64_t id; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    gate_wait_entered(1);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK); /* queued */
    server_blocking_client_close(a); /* domain incarnation 1 stops */
    CHECK(stats(p).closed_dropped == 1 && stats(p).clients == 0);
    ServerBlockingClient *b; CHECK(server_blocking_client_new(p, 5, 2, wake, &fresh, &b) == SERVER_OK);
    gate_open();
    for (int i = 0; i < 5000 && stats(p).late_dropped != 1; i++) sleep_ms(1);
    CHECK(stats(p).late_dropped == 1);
    CHECK(!server_blocking_ready(b) && !server_blocking_take(b) && wakes(&fresh) == 0 && wakes(&old) == 0);
    CHECK(server_blocking_submit(b, 0, "k", 1, 1, 0, 0, &id, &why) == SERVER_OK);
    ServerBlockingTask *t = take_wait(b, &fresh); CHECK(server_blocking_task_generation(t) == 2); server_blocking_release(t);
    CHECK(stats(p).held_bytes == 0);
    server_blocking_client_close(b);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&old); waker_end(&fresh);
}

static void shutdown_in_flight(void) {
    gate_reset();
    ServerBlockingConfig c = config(2, 4);
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &cl) == SERVER_OK);
    uint64_t id; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    gate_wait_entered(2);
    CHECK(server_blocking_submit(cl, 0, "q", 1, 1, 0, 0, &id, &why) == SERVER_OK); /* queued behind two blocked ops */
    server_blocking_stop(p);
    ServerBlockingTask *t = take_wait(cl, &w); CHECK(server_blocking_task_result(t) == SERVER_CLOSED); server_blocking_release(t);
    CHECK(server_blocking_submit(cl, 0, "q", 1, 1, 0, 0, &id, &why) == SERVER_CLOSED && why == SERVER_BLOCKING_STOPPED);
    ServerBlockingClient *none; CHECK(server_blocking_client_new(p, 1, 1, wake, &w, &none) == SERVER_CLOSED && !none);
    server_blocking_client_close(cl);
    /* Two threads are stuck in an uninterruptible op: free detaches them. */
    CHECK(server_blocking_free(p, 20) == 2);
    CHECK(server_blocking_detached() == 2);
    gate_open();
    for (int i = 0; i < 5000 && server_blocking_detached(); i++) sleep_ms(1);
    CHECK(server_blocking_detached() == 0); /* the last thread out freed the pool */
    /* Grace that is long enough joins everything. */
    gate_reset();
    CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &cl) == SERVER_OK);
    CHECK(server_blocking_submit(cl, 2, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    gate_wait_entered(1);
    server_blocking_client_close(cl); /* flags the op; it returns early */
    CHECK(server_blocking_free(p, 5000) == 0);
    waker_end(&w);
}

/* Concurrent owners submit, cancel and take while pool threads run. */
typedef struct Owner { ServerBlockingPool *pool; uint32_t id; uint64_t accepted, taken, canceled; } Owner;
static void *owner_run(void *ctx) {
    Owner *o = ctx;
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(o->pool, o->id, 1, wake, &w, &cl) == SERVER_OK);
    uint64_t ids[16] = {0}; unsigned seed = o->id * 7919u + 1;
    for (int i = 0; i < 3000; i++) {
        seed = seed * 1103515245u + 12345u;
        unsigned k = (seed >> 16) % 16;
        ServerBlockingRefusal why;
        if (!ids[k]) {
            char in[8]; memset(in, (int)k, sizeof in);
            if (server_blocking_submit(cl, 0, in, sizeof in, sizeof in, (seed & 1) ? 1 : 0, k, &ids[k], &why) == SERVER_OK) o->accepted++;
            else { CHECK(why == SERVER_BLOCKING_QUEUE || why == SERVER_BLOCKING_CLIENT); ids[k] = 0; }
        } else if ((seed >> 8) % 3 == 0 && server_blocking_cancel(cl, ids[k])) { ids[k] = 0; o->canceled++; }
        ServerBlockingTask *t;
        while ((t = server_blocking_take(cl))) {
            uint64_t cookie = server_blocking_task_cookie(t);
            CHECK(cookie < 16 && ids[cookie] == server_blocking_task_id(t) && server_blocking_task_generation(t) == 1);
            ids[cookie] = 0; o->taken++; server_blocking_release(t);
        }
    }
    server_blocking_client_close(cl);
    waker_end(&w);
    return NULL;
}
static void concurrent(void) {
    ServerBlockingConfig c = config(3, 32); c.client_tasks = 16;
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Owner owners[4]; pthread_t threads[4];
    for (uint32_t i = 0; i < 4; i++) { owners[i] = (Owner){ p, i, 0, 0, 0 }; CHECK(pthread_create(&threads[i], NULL, owner_run, &owners[i]) == 0); }
    for (uint32_t i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    /* A task cancelled while running stays held until its pool thread
     * returns; under load that can happen after the owners have closed. */
    for (int i = 0; i < 5000 && (stats(p).running || stats(p).held_bytes || stats(p).completed); i++) sleep_ms(1);
    ServerBlockingStats s = stats(p);
    uint64_t accepted = 0, settled = 0;
    for (uint32_t i = 0; i < 4; i++) { accepted += owners[i].accepted; settled += owners[i].taken + owners[i].canceled; }
    CHECK(accepted == s.submitted && accepted > 0);
    CHECK(s.held_bytes == 0 && s.queued == 0 && s.completed == 0 && s.clients == 0);
    CHECK(settled + s.closed_dropped + s.late_dropped >= accepted - s.canceled_running);
    CHECK(server_blocking_free(p, -1) == 0);
}

/* free settles every charge on the caller's thread; a thread still stuck
 * in an operation never calls the hooks again, so the budget may be freed
 * right after free returns (ASan reports any late access). */
static bool budget_dead;
static void uncharge_checked(void *ctx, uint32_t client, size_t bytes) {
    CHECK(!__atomic_load_n(&budget_dead, __ATOMIC_ACQUIRE));
    uncharge(ctx, client, bytes);
}
static void budget_after_free(void) {
    gate_reset();
    Budget *b = malloc(sizeof *b); CHECK(b);
    *b = (Budget){ PTHREAD_MUTEX_INITIALIZER, 0, SIZE_MAX, 0, 0 };
    ServerBlockingConfig c = config(1, 2);
    c.budget_ctx = b; c.charge = charge; c.uncharge = uncharge_checked;
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 0, 1, NULL, NULL, &cl) == SERVER_OK);
    uint64_t id; ServerBlockingRefusal why;
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK); /* ignores cancel */
    CHECK(server_blocking_submit(cl, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK); /* queued */
    gate_wait_entered(1);
    server_blocking_client_close(cl);
    CHECK(server_blocking_free(p, 0) == 1);
    pthread_mutex_lock(&b->mu);
    CHECK(b->used == 0 && b->charges == 2 && b->uncharges == 2); /* settled before free returned */
    pthread_mutex_unlock(&b->mu);
    __atomic_store_n(&budget_dead, true, __ATOMIC_RELEASE);
    free(b);
    gate_open();
    for (int i = 0; i < 5000 && server_blocking_detached(); i++) sleep_ms(1);
    CHECK(server_blocking_detached() == 0);
    __atomic_store_n(&budget_dead, false, __ATOMIC_RELEASE);
}

/* One domain cannot occupy every thread, not even with cancelled
 * operations that keep running or with a restarted incarnation. */
static void thread_share(void) {
    gate_reset();
    ServerBlockingConfig c = config(3, 8); c.client_threads = 0; /* automatic: 2 of 3 */
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK);
    Waker w; waker_init(&w);
    ServerBlockingClient *a, *b;
    CHECK(server_blocking_client_new(p, 0, 1, wake, &w, &a) == SERVER_OK);
    CHECK(server_blocking_client_new(p, 1, 1, wake, &w, &b) == SERVER_OK);
    uint64_t ids[3]; ServerBlockingRefusal why;
    for (int i = 0; i < 3; i++) CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &ids[i], &why) == SERVER_OK);
    gate_wait_entered(2);
    sleep_ms(20);
    ServerBlockingStats s = stats(p); CHECK(s.running == 2 && s.queued == 1);
    pthread_mutex_lock(&gate.mu); CHECK(gate.entered == 2); pthread_mutex_unlock(&gate.mu);
    /* The other domain still gets the third thread. */
    uint64_t id; CHECK(server_blocking_submit(b, 0, "b", 1, 1, 0, 0, &id, &why) == SERVER_OK);
    ServerBlockingTask *t = take_wait(b, &w); CHECK(server_blocking_task_result(t) == SERVER_OK); server_blocking_release(t);
    /* Cancelled running tasks keep their thread and keep counting. */
    int cancelled = 0;
    for (int i = 0; i < 3; i++) cancelled += server_blocking_cancel(a, ids[i]);
    CHECK(cancelled == 3 && stats(p).canceled_running == 2 && stats(p).canceled_queued == 1);
    CHECK(server_blocking_outstanding(a) == 2);
    CHECK(server_blocking_submit(a, 1, NULL, 0, 4, 0, 0, &id, &why) == SERVER_OK);
    sleep_ms(20);
    CHECK(stats(p).running == 2 && stats(p).queued == 1);
    /* A new incarnation of domain 0 inherits the share of the old one's
     * abandoned operations; domain 1 still runs. */
    server_blocking_client_close(a);
    ServerBlockingClient *again; CHECK(server_blocking_client_new(p, 0, 2, wake, &w, &again) == SERVER_OK);
    CHECK(server_blocking_submit(again, 0, "r", 1, 1, 0, 0, &id, &why) == SERVER_OK);
    sleep_ms(20);
    CHECK(stats(p).running == 2 && stats(p).queued == 1 && !server_blocking_ready(again));
    CHECK(server_blocking_submit(b, 0, "b", 1, 1, 0, 0, &id, &why) == SERVER_OK);
    t = take_wait(b, &w); server_blocking_release(t);
    gate_open();
    t = take_wait(again, &w); CHECK(server_blocking_task_result(t) == SERVER_OK); server_blocking_release(t);
    for (int i = 0; i < 5000 && stats(p).late_dropped != 2; i++) sleep_ms(1);
    s = stats(p); CHECK(s.late_dropped == 2 && s.held_bytes == 0 && s.running == 0);
    server_blocking_client_close(again); server_blocking_client_close(b);
    CHECK(server_blocking_free(p, -1) == 0);
    waker_end(&w);
}

/* The release hook: exactly once per accepted task, outside the pool lock
 * (it may call back into the pool), with ran telling whether the operation
 * function was called: taken, cancelled queued/completed, dropped by a
 * client close (queued, completed) and late (running when cancelled). */
static pthread_mutex_t rel_mu = PTHREAD_MUTEX_INITIALIZER;
static int rel_ran, rel_not_ran;
static ServerBlockingPool *rel_pool;
static void op_release(void *ctx, const void *input, size_t n, bool ran) {
    (void)ctx; CHECK(n == 1 && ((const char *)input)[0] == 'r');
    ServerBlockingStats s; server_blocking_stats(rel_pool, &s); /* not under the pool lock */
    pthread_mutex_lock(&rel_mu); if (ran) rel_ran++; else rel_not_ran++; pthread_mutex_unlock(&rel_mu);
}
static void rel_counts(int *ran, int *not_ran) {
    pthread_mutex_lock(&rel_mu); *ran = rel_ran; *not_ran = rel_not_ran; pthread_mutex_unlock(&rel_mu);
}
static void release_hook(void) {
    gate_reset();
    ServerBlockingConfig c = config(1, 8);
    c.ops[0].release = op_release; c.ops[2].release = op_release;
    ServerBlockingPool *p; CHECK(server_blocking_new(&c, &p) == SERVER_OK); rel_pool = p;
    Waker w; waker_init(&w);
    ServerBlockingClient *cl; CHECK(server_blocking_client_new(p, 1, 1, wake, &w, &cl) == SERVER_OK);
    uint64_t id, blocked, queued; int ran, not_ran;
    CHECK(server_blocking_submit(cl, 0, "r", 1, 4, 0, 0, &id, NULL) == SERVER_OK);
    ServerBlockingTask *t = take_wait(cl, &w);
    rel_counts(&ran, &not_ran); CHECK(ran == 0 && not_ran == 0); /* held until release */
    server_blocking_release(t);
    rel_counts(&ran, &not_ran); CHECK(ran == 1 && not_ran == 0);
    /* A running task holds the only thread; one waits behind it. */
    CHECK(server_blocking_submit(cl, 2, "r", 1, 4, 0, 0, &blocked, NULL) == SERVER_OK);
    gate_wait_entered(1);
    CHECK(server_blocking_submit(cl, 0, "r", 1, 4, 0, 0, &queued, NULL) == SERVER_OK);
    CHECK(server_blocking_cancel(cl, queued));                 /* queued: released at once, not ran */
    rel_counts(&ran, &not_ran); CHECK(ran == 1 && not_ran == 1);
    CHECK(server_blocking_cancel(cl, blocked));                /* running: released when it returns */
    rel_counts(&ran, &not_ran); CHECK(ran == 1 && not_ran == 1);
    for (int i = 0; i < 5000 && (rel_counts(&ran, &not_ran), ran < 2); i++) sleep_ms(1);
    CHECK(ran == 2 && not_ran == 1 && stats(p).late_dropped == 1);
    /* Client close drops a completed and a queued task (and a running one). */
    gate_reset();
    CHECK(server_blocking_submit(cl, 0, "r", 1, 4, 0, 0, &id, NULL) == SERVER_OK);
    for (int i = 0; i < 5000 && !server_blocking_ready(cl); i++) sleep_ms(1);
    CHECK(server_blocking_submit(cl, 2, "r", 1, 4, 0, 0, &blocked, NULL) == SERVER_OK);
    gate_wait_entered(1);
    CHECK(server_blocking_submit(cl, 0, "r", 1, 4, 0, 0, &queued, NULL) == SERVER_OK);
    server_blocking_client_close(cl);
    rel_counts(&ran, &not_ran); CHECK(ran == 3 && not_ran == 2);
    gate_open();
    CHECK(server_blocking_free(p, -1) == 0);
    rel_counts(&ran, &not_ran); CHECK(ran == 4 && not_ran == 2);
    waker_end(&w);
}

int main(void) {
    release_hook();
    basic(); bounds(); cancellation(); deadlines(); generations(); shutdown_in_flight(); concurrent();
    budget_after_free(); thread_share();
    puts("server blocking pool: 10 passed, 0 failed");
    return 0;
}
