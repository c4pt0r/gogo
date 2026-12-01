/* Bounded blocking pool: host threads for operations that cannot be made
 * nonblocking (host name resolution today; file or extension work later).
 *
 * Ownership. A pool thread never sees a VM. A submit COPIES its input into
 * a host task and reserves the output buffer in the same allocation; the
 * operation reads only that input and writes only that output. The result
 * returns to the client that submitted it, and only that client's owner
 * thread takes it, re-checks the client generation and turns it into VM
 * messages. A client is one incarnation (domain boot) of one owner: a new
 * incarnation opens a new client, so an old completion can never reach it.
 *
 * Bounds. threads run tasks; queue_capacity tasks may wait for a thread;
 * max_bytes bounds the bytes held by every outstanding task (queued,
 * running and completed-but-not-taken; input + output + header);
 * client_tasks bounds one client's outstanding tasks. Every bound is
 * checked and charged BEFORE allocation, so a refused submit allocates
 * nothing; the charge is returned when the task's memory is freed.
 *
 * Terminal rule. Every accepted task ends exactly one way for its owner:
 * it is taken (server_blocking_take) with a result, or the owner cancels
 * it (server_blocking_cancel returns true) and will never see it, or the
 * owner closes the client and will never see any of its tasks.
 *
 * Cancellation and deadlines. Cancelling a queued or completed task frees
 * it at once. A running operation cannot be interrupted (getaddrinfo has
 * no cancel); it is flagged (server_blocking_canceled), the owner forgets
 * it, and its late result is dropped and counted when it returns. Until
 * it returns it still counts against its client (client_tasks) and its
 * domain (client_threads), even after the client closed, so one domain
 * cannot pin every thread with cancelled lookups. A task
 * whose deadline passes before a thread starts it completes with
 * SERVER_TIMEOUT without running; once running, the operation's own
 * limits and the owner's cancel apply. Owners enforce their deadline by
 * cancelling: the pool never preempts a thread.
 *
 * Shutdown (design §8.4). Close every client (owner threads, as each VM
 * stops), then server_blocking_free: admission stops, queued tasks are
 * dropped, running operations are flagged and get grace_ms to return.
 * Threads still inside an operation after that are detached, never
 * cancelled; the last one out frees the pool. Before free returns, the
 * charges of those stuck tasks are returned on the caller's thread and
 * the hooks are forgotten: no charge/uncharge runs after free, so the
 * budget may be freed right after. Operation contexts (ops[].ctx) must
 * still stay valid until server_blocking_detached() reaches zero (static
 * functions/contexts in a normal process).
 */
#ifndef GOGO_SERVER_BLOCKING_H
#define GOGO_SERVER_BLOCKING_H
#include "inbox.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ServerBlockingPool ServerBlockingPool;
typedef struct ServerBlockingClient ServerBlockingClient;
typedef struct ServerBlockingTask ServerBlockingTask;

/* What a pool thread gives an operation: borrowed for the call only. */
typedef struct ServerBlockingWork {
    const void *input;
    size_t input_length;
    void *output;
    size_t output_capacity;
    uint64_t deadline_ms; /* pool clock (server_blocking_now_ms) */
    const ServerBlockingTask *task; /* for server_blocking_canceled only */
} ServerBlockingWork;
/* Runs on a pool thread. Returns an operation code (0 = success; the
 * caller defines the rest) and stores the bytes written in *output_length
 * (at most output_capacity). Must not touch any VM, and should return
 * soon after server_blocking_canceled turns true. */
typedef int (*ServerBlockingFn)(void *ctx, const ServerBlockingWork *work, size_t *output_length);
/* Optional, per op: called exactly once for every accepted task, when its
 * memory is freed (taken and released, cancelled, dropped by a client
 * close or a pool stop, or late), with the task's input; ran tells whether
 * fn was called for it. It runs OUTSIDE the pool lock, on whichever thread
 * frees the task (an owner, a pool thread, or a detached thread when its
 * operation finally returns), so it may block briefly (an fs op closes a
 * file descriptor here when it drops the last reference) and may call the
 * pool's stats, but not submit, cancel or close. ctx is the op's ctx. */
typedef void (*ServerBlockingRelease)(void *ctx, const void *input, size_t input_length, bool ran);
typedef struct ServerBlockingOp {
    ServerBlockingFn fn;
    void *ctx;
    ServerBlockingRelease release;
} ServerBlockingOp;

#define SERVER_BLOCKING_MAX_OPS 8u
#define SERVER_BLOCKING_MAX_THREADS 64u
/* max_input, max_output cap: 64 KiB of data plus a request header (an fs
 * write chunk is 64 KiB behind its header, runtime/vfs/vfs.h). */
#define SERVER_BLOCKING_MAX_IO (64u * 1024u + 512u)

typedef struct ServerBlockingConfig {
    uint32_t threads;        /* 1..64 */
    uint32_t queue_capacity; /* tasks waiting for a thread, 1..65536 */
    uint32_t client_tasks;   /* outstanding tasks per client, 1..queue_capacity+threads */
    /* Running tasks per domain id, summed over its open and closing
     * clients (abandoned ones included), 1..threads. 0: threads - 1, at
     * least 1, so one domain always leaves a thread for the others. */
    uint32_t client_threads;
    size_t max_bytes;        /* bytes held by all outstanding tasks */
    size_t max_input, max_output; /* per task, 1..SERVER_BLOCKING_MAX_IO */
    ServerBlockingOp ops[SERVER_BLOCKING_MAX_OPS]; /* fn NULL = unused op */
    /* Unified budget hook (optional; NULL = none). charge runs before a
     * task is allocated, on the submitting owner thread; false refuses the
     * submit with SERVER_BLOCKING_BUDGET. uncharge runs exactly once per
     * successful charge, on whichever thread frees the task (an owner, a
     * pool thread or the pool's free), possibly concurrently. Both must be
     * thread-safe, non-blocking and must not call back into the pool.
     * Lifetime: budget_ctx must stay valid until server_blocking_free
     * returns, and no longer: free settles every outstanding charge
     * (detached threads included) before returning. */
    void *budget_ctx;
    bool (*charge)(void *ctx, uint32_t client, size_t bytes);
    void (*uncharge)(void *ctx, uint32_t client, size_t bytes);
    /* Optional: the pool refused a task by one of its OWN limits (QUEUE,
     * BYTES, CLIENT), so a budget can attribute that refusal to its node.
     * Same rules as charge; never called for a BUDGET refusal. */
    void (*refused)(void *ctx, uint32_t client, size_t bytes);
} ServerBlockingConfig;

/* Why a submit was refused (actionable detail beside the ServerResult). */
typedef enum ServerBlockingRefusal {
    SERVER_BLOCKING_ACCEPTED,
    SERVER_BLOCKING_QUEUE,    /* SERVER_FULL: queue_capacity tasks are waiting */
    SERVER_BLOCKING_BYTES,    /* SERVER_FULL: max_bytes would be exceeded */
    SERVER_BLOCKING_CLIENT,   /* SERVER_BUSY: this client has client_tasks outstanding */
    SERVER_BLOCKING_BUDGET,   /* SERVER_FULL: the charge hook refused */
    SERVER_BLOCKING_STOPPED,  /* SERVER_CLOSED: pool stopping or client closed */
    SERVER_BLOCKING_ARGUMENT, /* SERVER_INVALID: unknown op or input/output too large */
    SERVER_BLOCKING_MEMORY    /* SERVER_NOMEM: host allocation failed */
} ServerBlockingRefusal;

typedef struct ServerBlockingStats {
    uint32_t threads, clients, busy_threads;
    size_t queued, running, completed; /* completed: waiting for take */
    size_t held_bytes, peak_bytes, peak_queued;
    uint64_t submitted, finished, taken;
    uint64_t refused_queue, refused_bytes, refused_client, refused_budget, refused_stopped, refused_argument,
             refused_memory;
    uint64_t expired;          /* deadline passed before a thread started it */
    uint64_t canceled_queued, canceled_running, canceled_completed;
    uint64_t late_dropped;     /* finished after cancel or client close: dropped */
    uint64_t closed_dropped;   /* queued/completed tasks dropped by client close or pool stop */
    uint64_t detached_threads; /* threads left running at free (still inside an op) */
} ServerBlockingStats;

void server_blocking_defaults(ServerBlockingConfig *config);
ServerResult server_blocking_new(const ServerBlockingConfig *config, ServerBlockingPool **out);
/* Stops admission; queued tasks of live clients complete with
 * SERVER_CLOSED; running operations are flagged canceled. Idempotent. */
void server_blocking_stop(ServerBlockingPool *pool);
/* Every client must be closed. Stops, waits up to grace_ms (< 0: forever)
 * for running operations, joins idle threads and detaches the rest.
 * Returns the number of threads detached. */
uint32_t server_blocking_free(ServerBlockingPool *pool, int grace_ms);
void server_blocking_stats(ServerBlockingPool *pool, ServerBlockingStats *stats);
/* Detached pool threads still alive in this process (all pools). */
uint32_t server_blocking_detached(void);
uint64_t server_blocking_now_ms(void);
/* Bytes one task holds for the given input and output sizes (header
 * included), as charged and checked against max_bytes. */
size_t server_blocking_task_cost(size_t input_length, size_t output_capacity);

/* A client belongs to one owner thread (one VM incarnation). wake is
 * called, under the pool lock and possibly from a pool thread, when a
 * completion becomes takeable; it must be quick and non-blocking (e.g.
 * server_inbox_wake). No wake runs after client_close returns. */
ServerResult server_blocking_client_new(ServerBlockingPool *pool, uint32_t id, uint64_t generation,
                                        void (*wake)(void *ctx), void *wake_ctx, ServerBlockingClient **out);
/* Owner thread. Drops this client's queued and completed tasks, flags its
 * running ones (their results are dropped as late) and consumes the
 * handle. */
void server_blocking_client_close(ServerBlockingClient *client);

/* Owner thread. Copies input; reserves output_capacity bytes for the
 * result. timeout_ms 0 = no deadline. cookie is the owner's own tag,
 * returned with the result. *id (nonzero, unique per client) names the
 * task for cancel. On refusal *why says which limit refused it. */
ServerResult server_blocking_submit(ServerBlockingClient *client, uint32_t op, const void *input, size_t input_length,
                                    size_t output_capacity, uint32_t timeout_ms, uint64_t cookie, uint64_t *id,
                                    ServerBlockingRefusal *why);
/* Owner thread. True: the task existed and the owner will never take it
 * (freed now, or flagged and dropped when its operation returns). False:
 * unknown id (already taken, or never submitted). */
bool server_blocking_cancel(ServerBlockingClient *client, uint64_t id);
/* Owner thread. Cheap check: a completion is ready to take. */
bool server_blocking_ready(ServerBlockingClient *client);
size_t server_blocking_outstanding(ServerBlockingClient *client);
/* Owner thread. One completion in completion order, or NULL. The task
 * belongs to the caller until release; its generation equals the
 * client's. */
ServerBlockingTask *server_blocking_take(ServerBlockingClient *client);
uint64_t server_blocking_task_id(const ServerBlockingTask *task);
uint64_t server_blocking_task_cookie(const ServerBlockingTask *task);
uint64_t server_blocking_task_generation(const ServerBlockingTask *task);
/* SERVER_OK: the operation ran and returned task_code. SERVER_TIMEOUT:
 * the deadline passed before it started. SERVER_CLOSED: the pool stopped
 * before it started. */
ServerResult server_blocking_task_result(const ServerBlockingTask *task);
int server_blocking_task_code(const ServerBlockingTask *task);
const void *server_blocking_task_output(const ServerBlockingTask *task, size_t *length);
void server_blocking_release(ServerBlockingTask *task);
/* For operations: true once the task was cancelled, its client closed or
 * the pool stopped. Any thread. */
bool server_blocking_canceled(const ServerBlockingTask *task);

#endif
