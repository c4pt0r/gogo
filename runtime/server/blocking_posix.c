#define _POSIX_C_SOURCE 200809L
#include "blocking.h"
#include "thread_name.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* One mutex protects all pool, client and task state. Operations run
 * outside it on host copies; only the abandoned flag is read without it. */
enum { TASK_QUEUED, TASK_RUNNING, TASK_COMPLETED, TASK_TAKEN };

struct ServerBlockingTask {
    ServerBlockingPool *pool;
    ServerBlockingClient *client; /* NULL once taken or dropped; kept while running */
    ServerBlockingTask *next, *prev;   /* pool queue or client completed list */
    ServerBlockingTask *cnext, *cprev; /* client outstanding list */
    uint64_t id, cookie, generation, deadline;
    uint32_t op, state, client_id;
    int abandoned; /* atomic: cancelled, client closed */
    bool uncharged; /* the budget charge was returned early (pool free) */
    bool ran; /* the op's fn was called */
    ServerBlockingRelease release; void *release_ctx; /* the op's hook, copied at submit */
    ServerResult result;
    int code;
    size_t input_length, output_capacity, output_length, cost;
    unsigned char data[]; /* input, then output */
};

typedef struct List { ServerBlockingTask *head, *tail; } List;

struct ServerBlockingClient {
    ServerBlockingPool *pool;
    ServerBlockingClient *pnext, *pprev; /* pool client list, open or closing */
    uint32_t id, running; /* running: tasks on a thread, abandoned ones too */
    bool closed; /* freed when closed and nothing runs for it */
    uint64_t generation, next_id;
    void (*wake)(void *);
    void *wake_ctx;
    ServerBlockingTask *outstanding; /* cnext/cprev */
    size_t count; /* outstanding, including abandoned running tasks */
    List completed;
    size_t ready; /* atomic mirror of completed length */
};

typedef struct Thread {
    ServerBlockingPool *pool;
    pthread_t thread;
    ServerBlockingTask *task; /* while in_op */
    bool started, in_op, exited, detached;
} Thread;

struct ServerBlockingPool {
    pthread_mutex_t mu;
    pthread_cond_t work, idle;
    ServerBlockingConfig config;
    List queue;
    Thread threads[SERVER_BLOCKING_MAX_THREADS];
    ServerBlockingClient *clients; /* open and closing */
    uint32_t refs; /* owner + live threads */
    size_t taken; /* taken, not yet released */
    int stopping;  /* atomic read by server_blocking_canceled */
    ServerBlockingStats stats;
};

static uint32_t detached_live;

uint64_t server_blocking_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
uint32_t server_blocking_detached(void) { return __atomic_load_n(&detached_live, __ATOMIC_ACQUIRE); }
size_t server_blocking_task_cost(size_t input_length, size_t output_capacity) {
    return sizeof(ServerBlockingTask) + input_length + output_capacity;
}

static void list_push(List *l, ServerBlockingTask *t) {
    t->next = NULL; t->prev = l->tail;
    if (l->tail) l->tail->next = t; else l->head = t;
    l->tail = t;
}
static void list_remove(List *l, ServerBlockingTask *t) {
    if (t->prev) t->prev->next = t->next; else l->head = t->next;
    if (t->next) t->next->prev = t->prev; else l->tail = t->prev;
    t->next = t->prev = NULL;
}
static void outstanding_unlink(ServerBlockingClient *c, ServerBlockingTask *t) {
    if (t->cprev) t->cprev->cnext = t->cnext; else c->outstanding = t->cnext;
    if (t->cnext) t->cnext->cprev = t->cprev;
    t->cnext = t->cprev = NULL;
}
static void outstanding_remove(ServerBlockingClient *c, ServerBlockingTask *t) {
    outstanding_unlink(c, t);
    c->count--;
    t->client = NULL;
}
/* Locked. A closed client lives on while abandoned tasks still run for it,
 * so they keep counting against its domain's thread share. */
static void client_release(ServerBlockingPool *p, ServerBlockingClient *c) {
    if (!c->closed || c->running) return;
    if (c->pprev) c->pprev->pnext = c->pnext; else p->clients = c->pnext;
    if (c->pnext) c->pnext->pprev = c->pprev;
    free(c);
}
/* Locked. Tasks running for any incarnation of domain id. */
static uint32_t id_running(const ServerBlockingPool *p, uint32_t id) {
    uint32_t n = 0;
    for (const ServerBlockingClient *c = p->clients; c; c = c->pnext) if (c->id == id) n += c->running;
    return n;
}
static void ready_store(ServerBlockingClient *c, size_t n) { __atomic_store_n(&c->ready, n, __ATOMIC_RELEASE); }

/* Locked. Returns the task's charge; its memory goes now, or, when its op
 * has a release hook, onto *grave for bury() to free after the unlock. */
static void task_free(ServerBlockingPool *p, ServerBlockingTask *t, ServerBlockingTask **grave) {
    if (!t->uncharged) {
        p->stats.held_bytes -= t->cost;
        if (p->config.uncharge) p->config.uncharge(p->config.budget_ctx, t->client_id, t->cost);
    }
    if (!t->release) { free(t); return; }
    t->next = *grave; *grave = t;
}
/* Unlocked: the release hooks of the tasks task_free set aside, then their memory. */
static void bury(ServerBlockingTask *grave) {
    while (grave) {
        ServerBlockingTask *t = grave;
        grave = t->next;
        t->release(t->release_ctx, t->data, t->input_length, t->ran);
        free(t);
    }
}
/* Locked. Moves a queued/running task of a live client to its completed list. */
static void task_complete(ServerBlockingPool *p, ServerBlockingTask *t, ServerResult result) {
    ServerBlockingClient *c = t->client;
    t->state = TASK_COMPLETED; t->result = result;
    p->stats.finished++; p->stats.completed++;
    list_push(&c->completed, t);
    ready_store(c, c->ready + 1);
    if (c->wake) c->wake(c->wake_ctx);
}
/* Locked. Detaches t from its owner, who will never see it. Queued and
 * completed tasks are freed now; a running one is flagged and freed by
 * its thread when the operation returns. */
static void task_drop(ServerBlockingPool *p, ServerBlockingTask *t, bool closing, ServerBlockingTask **grave) {
    ServerBlockingClient *c = t->client;
    if (t->state == TASK_RUNNING) outstanding_unlink(c, t); /* still counted until it returns */
    else outstanding_remove(c, t);
    switch (t->state) {
    case TASK_QUEUED:
        list_remove(&p->queue, t); p->stats.queued--;
        if (closing) p->stats.closed_dropped++; else p->stats.canceled_queued++;
        task_free(p, t, grave); break;
    case TASK_COMPLETED:
        list_remove(&c->completed, t); p->stats.completed--; ready_store(c, c->ready - 1);
        if (closing) p->stats.closed_dropped++; else p->stats.canceled_completed++;
        task_free(p, t, grave); break;
    default: /* running */
        __atomic_store_n(&t->abandoned, 1, __ATOMIC_RELEASE);
        if (!closing) p->stats.canceled_running++;
        break;
    }
}

static void pool_destroy(ServerBlockingPool *p) {
    pthread_cond_destroy(&p->idle); pthread_cond_destroy(&p->work);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

static void *run(void *ctx) {
    server_thread_name("gogo-blocking");
    Thread *th = ctx;
    ServerBlockingPool *p = th->pool;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        /* The oldest task that is expired or whose domain is below its
         * thread share; others wait until a running task returns. */
        ServerBlockingTask *t;
        for (;;) {
            uint64_t now = server_blocking_now_ms();
            for (t = p->queue.head; t; t = t->next)
                if ((t->deadline && now >= t->deadline) || id_running(p, t->client_id) < p->config.client_threads) break;
            if (t || (p->stopping && !p->queue.head)) break;
            pthread_cond_wait(&p->work, &p->mu);
        }
        if (!t) break; /* stopping with an empty queue */
        list_remove(&p->queue, t); p->stats.queued--;
        if (t->deadline && server_blocking_now_ms() >= t->deadline) {
            p->stats.expired++; task_complete(p, t, SERVER_TIMEOUT); continue;
        }
        t->state = TASK_RUNNING; t->ran = true; p->stats.running++; p->stats.busy_threads++; th->in_op = true; th->task = t;
        t->client->running++;
        const ServerBlockingOp op = p->config.ops[t->op];
        ServerBlockingWork work = { .input = t->data, .input_length = t->input_length,
            .output = t->data + t->input_length, .output_capacity = t->output_capacity,
            .deadline_ms = t->deadline, .task = t };
        pthread_mutex_unlock(&p->mu);
        size_t length = 0;
        int code = op.fn(op.ctx, &work, &length);
        pthread_mutex_lock(&p->mu);
        th->in_op = false; th->task = NULL; p->stats.running--; p->stats.busy_threads--;
        ServerBlockingClient *c = t->client;
        c->running--;
        ServerBlockingTask *grave = NULL;
        if (__atomic_load_n(&t->abandoned, __ATOMIC_ACQUIRE)) {
            p->stats.late_dropped++; c->count--; t->client = NULL; task_free(p, t, &grave);
            client_release(p, c);
        } else {
            t->code = code; t->output_length = length > t->output_capacity ? t->output_capacity : length;
            task_complete(p, t, SERVER_OK);
        }
        pthread_cond_broadcast(&p->work); /* a domain may be below its share again */
        pthread_cond_broadcast(&p->idle);
        if (grave) { pthread_mutex_unlock(&p->mu); bury(grave); pthread_mutex_lock(&p->mu); }
    }
    th->exited = true;
    bool detached = th->detached, last = --p->refs == 0;
    pthread_cond_broadcast(&p->idle);
    pthread_mutex_unlock(&p->mu);
    if (last) pool_destroy(p);
    if (detached) __atomic_sub_fetch(&detached_live, 1, __ATOMIC_ACQ_REL);
    return NULL;
}

void server_blocking_defaults(ServerBlockingConfig *c) {
    memset(c, 0, sizeof *c);
    c->threads = 4;
    c->queue_capacity = 256;
    c->client_tasks = 64;
    c->max_bytes = 1024u * 1024u;
    c->max_input = 1024;
    c->max_output = 1024;
    c->client_threads = 0; /* automatic: threads - 1, at least 1 */
}

ServerResult server_blocking_new(const ServerBlockingConfig *c, ServerBlockingPool **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!c || !c->threads || c->threads > SERVER_BLOCKING_MAX_THREADS || !c->queue_capacity ||
        c->queue_capacity > 65536u || !c->client_tasks || c->client_tasks > c->queue_capacity + c->threads ||
        c->client_threads > c->threads || !c->max_bytes || !c->max_input || !c->max_output ||
        c->max_input > SERVER_BLOCKING_MAX_IO || c->max_output > SERVER_BLOCKING_MAX_IO ||
        (!c->charge != !c->uncharge)) return SERVER_INVALID;
    ServerBlockingPool *p = calloc(1, sizeof *p);
    if (!p) return SERVER_NOMEM;
    if (pthread_mutex_init(&p->mu, NULL)) { free(p); return SERVER_NOMEM; }
    if (pthread_cond_init(&p->work, NULL)) { pthread_mutex_destroy(&p->mu); free(p); return SERVER_NOMEM; }
    if (pthread_cond_init(&p->idle, NULL)) {
        pthread_cond_destroy(&p->work); pthread_mutex_destroy(&p->mu); free(p); return SERVER_NOMEM;
    }
    p->config = *c;
    if (!p->config.client_threads) p->config.client_threads = c->threads > 1 ? c->threads - 1 : 1;
    p->refs = 1;
    p->stats.threads = c->threads;
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < c->threads; i++) {
        Thread *th = &p->threads[i];
        th->pool = p;
        if (pthread_create(&th->thread, NULL, run, th)) {
            pthread_mutex_unlock(&p->mu);
            (void)server_blocking_free(p, -1);
            return SERVER_NOMEM;
        }
        th->started = true; p->refs++;
    }
    pthread_mutex_unlock(&p->mu);
    *out = p;
    return SERVER_OK;
}

/* Locked. */
static void stop_locked(ServerBlockingPool *p) {
    if (p->stopping) return;
    __atomic_store_n(&p->stopping, 1, __ATOMIC_RELEASE);
    while (p->queue.head) {
        ServerBlockingTask *t = p->queue.head;
        list_remove(&p->queue, t); p->stats.queued--;
        task_complete(p, t, SERVER_CLOSED);
    }
    pthread_cond_broadcast(&p->work);
}
void server_blocking_stop(ServerBlockingPool *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu); stop_locked(p); pthread_mutex_unlock(&p->mu);
}

uint32_t server_blocking_free(ServerBlockingPool *p, int grace_ms) {
    if (!p) return 0;
    pthread_mutex_lock(&p->mu);
    if (p->stats.clients || p->taken) abort(); /* owners close clients and release tasks first */
    stop_locked(p);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    if (grace_ms > 0) {
        until.tv_sec += grace_ms / 1000; until.tv_nsec += (long)(grace_ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    }
    while (p->stats.busy_threads) {
        if (grace_ms < 0) pthread_cond_wait(&p->idle, &p->mu);
        else if (!grace_ms || pthread_cond_timedwait(&p->idle, &p->mu, &until)) break;
    }
    /* Idle threads exit now (stopping, empty queue). Detach only those
     * still inside an operation; they cannot pick up new work. Their
     * tasks' charges are returned HERE, on the caller's thread, and the
     * hooks are forgotten: after free returns no hook runs again, so the
     * budget may be freed. The task memory stays private to its thread. */
    uint32_t detached = 0;
    bool join[SERVER_BLOCKING_MAX_THREADS] = {0};
    for (uint32_t i = 0; i < SERVER_BLOCKING_MAX_THREADS; i++) {
        Thread *th = &p->threads[i];
        if (!th->started) continue;
        if (th->in_op && !th->exited) {
            th->detached = true; detached++; p->stats.detached_threads++;
            __atomic_add_fetch(&detached_live, 1, __ATOMIC_ACQ_REL);
            pthread_detach(th->thread);
            ServerBlockingTask *t = th->task;
            p->stats.held_bytes -= t->cost;
            if (p->config.uncharge) p->config.uncharge(p->config.budget_ctx, t->client_id, t->cost);
            t->uncharged = true;
        } else join[i] = true;
    }
    p->config.charge = NULL; p->config.uncharge = NULL; p->config.refused = NULL; p->config.budget_ctx = NULL;
    pthread_mutex_unlock(&p->mu);
    for (uint32_t i = 0; i < SERVER_BLOCKING_MAX_THREADS; i++)
        if (join[i]) pthread_join(p->threads[i].thread, NULL);
    pthread_mutex_lock(&p->mu);
    bool last = --p->refs == 0;
    pthread_mutex_unlock(&p->mu);
    if (last) pool_destroy(p);
    return detached;
}

void server_blocking_stats(ServerBlockingPool *p, ServerBlockingStats *s) {
    pthread_mutex_lock(&p->mu); *s = p->stats; pthread_mutex_unlock(&p->mu);
}

ServerResult server_blocking_client_new(ServerBlockingPool *p, uint32_t id, uint64_t generation,
                                        void (*wake)(void *), void *wake_ctx, ServerBlockingClient **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!p || !generation) return SERVER_INVALID;
    ServerBlockingClient *c = calloc(1, sizeof *c);
    if (!c) return SERVER_NOMEM;
    c->pool = p; c->id = id; c->generation = generation; c->wake = wake; c->wake_ctx = wake_ctx;
    pthread_mutex_lock(&p->mu);
    ServerResult r = p->stopping ? SERVER_CLOSED : SERVER_OK;
    if (r == SERVER_OK) {
        p->stats.clients++;
        c->pnext = p->clients; if (p->clients) p->clients->pprev = c; p->clients = c;
    }
    pthread_mutex_unlock(&p->mu);
    if (r != SERVER_OK) { free(c); return r; }
    *out = c;
    return SERVER_OK;
}

void server_blocking_client_close(ServerBlockingClient *c) {
    if (!c) return;
    ServerBlockingPool *p = c->pool;
    ServerBlockingTask *grave = NULL;
    pthread_mutex_lock(&p->mu);
    while (c->outstanding) task_drop(p, c->outstanding, true, &grave);
    p->stats.clients--;
    c->closed = true; c->wake = NULL;
    client_release(p, c); /* now, or when its last abandoned task returns */
    pthread_mutex_unlock(&p->mu);
    bury(grave);
}

/* Locked: frees queued tasks whose deadline passed, making room. */
static void purge_expired(ServerBlockingPool *p, uint64_t now) {
    for (ServerBlockingTask *t = p->queue.head, *next; t; t = next) {
        next = t->next;
        if (!t->deadline || now < t->deadline) continue;
        list_remove(&p->queue, t); p->stats.queued--; p->stats.expired++;
        task_complete(p, t, SERVER_TIMEOUT);
    }
}

ServerResult server_blocking_submit(ServerBlockingClient *c, uint32_t op, const void *input, size_t input_length,
                                    size_t output_capacity, uint32_t timeout_ms, uint64_t cookie, uint64_t *id,
                                    ServerBlockingRefusal *why) {
    ServerBlockingRefusal unused;
    if (!why) why = &unused;
    *why = SERVER_BLOCKING_ARGUMENT;
    if (!c || !id || (input_length && !input)) return SERVER_INVALID;
    ServerBlockingPool *p = c->pool;
    const ServerBlockingConfig *cfg = &p->config;
    size_t cost = 0; /* computed once both sizes are within the creation caps */
    ServerResult r = SERVER_OK;
    bool own = false; /* refused by one of the pool's own limits */
    pthread_mutex_lock(&p->mu);
    uint64_t now = server_blocking_now_ms();
    if (op >= SERVER_BLOCKING_MAX_OPS || !cfg->ops[op].fn || input_length > cfg->max_input ||
        output_capacity > cfg->max_output) { r = SERVER_INVALID; *why = SERVER_BLOCKING_ARGUMENT; p->stats.refused_argument++; goto out; }
    cost = server_blocking_task_cost(input_length, output_capacity);
    if (p->stopping) { r = SERVER_CLOSED; *why = SERVER_BLOCKING_STOPPED; p->stats.refused_stopped++; goto out; }
    if (c->count >= cfg->client_tasks) { r = SERVER_BUSY; *why = SERVER_BLOCKING_CLIENT; p->stats.refused_client++; own = true; goto out; }
    if (p->stats.queued >= cfg->queue_capacity) purge_expired(p, now);
    if (p->stats.queued >= cfg->queue_capacity) { r = SERVER_FULL; *why = SERVER_BLOCKING_QUEUE; p->stats.refused_queue++; own = true; goto out; }
    if (cost > cfg->max_bytes - p->stats.held_bytes || p->stats.held_bytes > cfg->max_bytes) {
        r = SERVER_FULL; *why = SERVER_BLOCKING_BYTES; p->stats.refused_bytes++; own = true; goto out;
    }
    /* The single place where a unified process budget is charged. */
    if (cfg->charge && !cfg->charge(cfg->budget_ctx, c->id, cost)) {
        r = SERVER_FULL; *why = SERVER_BLOCKING_BUDGET; p->stats.refused_budget++; goto out;
    }
    ServerBlockingTask *t = malloc(cost);
    if (!t) {
        if (cfg->uncharge) cfg->uncharge(cfg->budget_ctx, c->id, cost);
        r = SERVER_NOMEM; *why = SERVER_BLOCKING_MEMORY; p->stats.refused_memory++; goto out;
    }
    memset(t, 0, sizeof *t);
    t->pool = p; t->client = c; t->client_id = c->id; t->id = ++c->next_id; t->cookie = cookie;
    t->generation = c->generation; t->op = op; t->state = TASK_QUEUED; t->cost = cost;
    t->deadline = timeout_ms ? now + timeout_ms : 0;
    t->input_length = input_length; t->output_capacity = output_capacity;
    t->release = cfg->ops[op].release; t->release_ctx = cfg->ops[op].ctx;
    if (input_length) memcpy(t->data, input, input_length);
    t->cnext = c->outstanding; if (c->outstanding) c->outstanding->cprev = t; c->outstanding = t; c->count++;
    list_push(&p->queue, t);
    p->stats.queued++; p->stats.submitted++;
    p->stats.held_bytes += cost;
    if (p->stats.held_bytes > p->stats.peak_bytes) p->stats.peak_bytes = p->stats.held_bytes;
    if (p->stats.queued > p->stats.peak_queued) p->stats.peak_queued = p->stats.queued;
    *id = t->id; *why = SERVER_BLOCKING_ACCEPTED;
    pthread_cond_signal(&p->work);
out:
    if (own && cfg->refused) cfg->refused(cfg->budget_ctx, c->id, cost);
    pthread_mutex_unlock(&p->mu);
    return r;
}

bool server_blocking_cancel(ServerBlockingClient *c, uint64_t id) {
    if (!c || !id) return false;
    ServerBlockingPool *p = c->pool;
    ServerBlockingTask *grave = NULL;
    pthread_mutex_lock(&p->mu);
    ServerBlockingTask *t = c->outstanding;
    while (t && t->id != id) t = t->cnext;
    if (t) task_drop(p, t, false, &grave);
    pthread_mutex_unlock(&p->mu);
    bury(grave);
    return t != NULL;
}

bool server_blocking_ready(ServerBlockingClient *c) {
    return c && __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) != 0;
}
size_t server_blocking_outstanding(ServerBlockingClient *c) {
    if (!c) return 0;
    pthread_mutex_lock(&c->pool->mu); size_t n = c->count; pthread_mutex_unlock(&c->pool->mu);
    return n;
}

ServerBlockingTask *server_blocking_take(ServerBlockingClient *c) {
    if (!server_blocking_ready(c)) return NULL;
    ServerBlockingPool *p = c->pool;
    pthread_mutex_lock(&p->mu);
    ServerBlockingTask *t = c->completed.head;
    if (t) {
        if (t->generation != c->generation) abort(); /* a client never holds another incarnation's task */
        list_remove(&c->completed, t); ready_store(c, c->ready - 1);
        outstanding_remove(c, t);
        t->state = TASK_TAKEN; p->stats.completed--; p->stats.taken++; p->taken++;
    }
    pthread_mutex_unlock(&p->mu);
    return t;
}
uint64_t server_blocking_task_id(const ServerBlockingTask *t) { return t->id; }
uint64_t server_blocking_task_cookie(const ServerBlockingTask *t) { return t->cookie; }
uint64_t server_blocking_task_generation(const ServerBlockingTask *t) { return t->generation; }
ServerResult server_blocking_task_result(const ServerBlockingTask *t) { return t->result; }
int server_blocking_task_code(const ServerBlockingTask *t) { return t->code; }
const void *server_blocking_task_output(const ServerBlockingTask *t, size_t *length) {
    if (length) *length = t->result == SERVER_OK ? t->output_length : 0;
    return t->data + t->input_length;
}
void server_blocking_release(ServerBlockingTask *t) {
    if (!t) return;
    ServerBlockingPool *p = t->pool;
    ServerBlockingTask *grave = NULL;
    pthread_mutex_lock(&p->mu); p->taken--; task_free(p, t, &grave); pthread_mutex_unlock(&p->mu);
    bury(grave);
}
bool server_blocking_canceled(const ServerBlockingTask *t) {
    return __atomic_load_n(&t->abandoned, __ATOMIC_ACQUIRE) || __atomic_load_n(&t->pool->stopping, __ATOMIC_ACQUIRE);
}
