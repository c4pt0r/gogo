/* Connected-socket transport. The reactor owns descriptors and stream
 * buffers; its thread never receives a Vm, Actor, Port or codec pointer. */
#ifndef GOGO_SERVER_REACTOR_H
#define GOGO_SERVER_REACTOR_H
#include "poller.h"
#include <sys/types.h>

typedef struct ServerReactor ServerReactor;
typedef struct ServerConnection { uint32_t slot; uint64_t generation; } ServerConnection;
enum { SERVER_RX_FRAME = 1 };
enum { SERVER_END_EOF = 1, SERVER_END_IO, SERVER_END_PROTOCOL, SERVER_END_FULL,
       SERVER_END_NOMEM, SERVER_END_LOCAL, SERVER_END_SHUTDOWN };

typedef struct ServerSocketOps {
    void *ctx;
    ssize_t (*read)(void *ctx, int fd, void *data, size_t size);
    ssize_t (*write)(void *ctx, int fd, const void *data, size_t size);
} ServerSocketOps;

typedef struct ServerReactorConfig {
    uint32_t max_connections;
    uint32_t prefix_bytes;              /* 2 (v1) or 4 (v2), little endian body length */
    uint32_t max_frame_bytes;           /* prefix included; checked before allocation */
    size_t tx_items, tx_bytes, per_connection_tx_bytes;
    /* Headroom unavailable to reserve_data; ordinary control writes may
     * use it. Zero preserves the original common TX budget. */
    size_t control_tx_items, control_tx_bytes, per_connection_control_bytes;
    size_t max_write_bytes;             /* max accepted write; may contain handshake bytes */
    uint32_t io_bytes_per_pass;         /* per-connection read AND write budgets */
    ServerPollBackend backend;
    const ServerAllocator *allocator;   /* optional TX buffer allocator, copied; thread-safe */
    ServerSocketOps socket_ops;         /* optional test/backend callbacks, reactor thread only */
    /* Optional encrypted transport readiness, same owner/context as socket_ops.
     * map_events translates desired application READ/WRITE into fd interests;
     * map_ready translates observed fd events into retryable application ops.
     * pending reports decoded application bytes available without fd readiness.
     * Callbacks never access VM state. All three are NULL for plain sockets. */
    uint32_t (*map_events)(void *ctx, int fd, uint32_t application_events);
    uint32_t (*map_ready)(void *ctx, int fd, uint32_t fd_events);
    bool (*pending)(void *ctx, int fd);
    /* Optional accounting (budget.h): a node named budget_name with the
     * tx_items/tx_bytes limits and control_tx_* headroom, created under
     * budget_parent (NULL: a new root) and freed with the reactor. Every TX
     * charge also charges it: reserve_data as DATA, the other writes as
     * CONTROL. An ancestor refusal is SERVER_FULL, like the local limits. */
    struct ServerBudget *budget_parent;
    const char *budget_name;
    /* Optional RX classification: the reactor reads the first body byte
     * before reserving and charges the frame as DATA when this returns true,
     * else CONTROL (server_message_reserve_class). NULL keeps the inbox's
     * default class. Pure function of the byte; called on the I/O thread. */
    bool (*rx_data)(uint8_t first_body_byte);
} ServerReactorConfig;

typedef struct ServerReactorStats {
    uint64_t accepted, closed, rx_frames, rx_bytes, tx_bytes, partial_writes, rx_full, failures;
    uint64_t tx_held_bytes; /* accepted/reserved data still charged, including takeover prefix */
    uint64_t probe_ack; /* advanced only by the I/O thread */
    uint64_t tx_connection_peak; /* largest charge held by one connection */
    uint64_t tx_refused_connection, tx_refused_shared; /* per-connection vs shared/budget limit */
    uint32_t active;
    ServerPollBackend backend;
} ServerReactorStats;

void server_reactor_defaults(ServerReactorConfig *config);
ServerResult server_reactor_new(const ServerReactorConfig *config, ServerReactor **out);

/* Same transport engine, driven by an external I/O owner instead of a new
 * thread. watch/poll are owner-only; ordinary submit/control APIs retain
 * their thread-safe contracts. Watches borrow descriptors (listener,
 * connecting sockets, controller inbox); caller removes before closing.
 * poll services framed sockets and returns readiness for external watches.
 * Returned watch slots are in 0..watch_capacity-1 with the supplied full
 * generation. Caller revalidates before using an event. At least
 * watch_capacity event entries are required; no readiness is truncated. */
ServerResult server_reactor_new_owned(const ServerReactorConfig *config, uint32_t watch_capacity, ServerReactor **out);
ServerResult server_reactor_watch(ServerReactor *reactor, uint32_t slot, int fd, uint64_t generation, uint32_t events);
/* Owned reactors, before the first poll: an inbox the polling thread
 * consumes and that this reactor publishes into (the owner's RX inbox, at
 * most two). Like the reactor's own TX inbox it is bound to the polling
 * thread (server_inbox_bind): frames the reactor publishes into it on that
 * thread write no wake pipe, and poll does not block while it holds work. */
ServerResult server_reactor_own_inbox(ServerReactor *reactor, ServerInbox *in);
ServerResult server_reactor_poll(ServerReactor *reactor, int timeout_ms,
                                 ServerPollEvent *events, uint32_t capacity, uint32_t *count);
/* True once the exact connection no longer owns a socket or reactor-owned
 * TX/RX buffers, including when its slot has since been reused. Published
 * consumer buffers and worker cleanup must still be checked separately. */
bool server_reactor_retired(ServerReactor *reactor, ServerConnection connection);

/* On success transfers fd AND events producer to the reactor. On failure
 * transfers neither. Caller has already opened tag's session on its inbox.
 * Sockets are connected, not listeners; accepted ownership is asynchronous.
 * Initially receive-paused; writes are accepted before resume (handshake).
 * tag contains the destination's session/domain generations, not VM pointers. */
ServerResult server_reactor_attach(ServerReactor *reactor, int fd, ServerProducer *events,
                                   const ServerTag *tag, ServerConnection *out);
/* Accept all bytes for ordered delivery or fail the whole connection.
 * The input is copied before returning. Successful acceptance is not an ACK.
 * Full/OOM/invalid write cannot leave a healthy session with a missing frame. */
ServerResult server_reactor_write(ServerReactor *reactor, ServerConnection conn, const void *data, size_t size);
/* Optional control traffic can reserve BEFORE assigning protocol sequence
 * numbers. Refusal leaves connection admission unchanged; reservation charges
 * both shared and per-connection budgets. Fill server_message_buffer(), then
 * commit once, or cancel without producing bytes, on this SAME reactor. These
 * calls consume the reservation. A failed commit closes the connection like write(); acceptance
 * is not delivery. Keep reactor alive until all reservations are consumed. */
ServerResult server_reactor_reserve(ServerReactor *, ServerConnection, size_t, ServerMessage **);
ServerResult server_reactor_reserve_data(ServerReactor *, ServerConnection, size_t, ServerMessage **);
ServerResult server_reactor_commit(ServerReactor *, ServerMessage *);
void server_reactor_cancel(ServerReactor *, ServerMessage *);
void server_reactor_resume(ServerReactor *reactor, ServerConnection conn);
/* One-time resume with stream bytes already read by the previous owner.
 * Copies before returning; charged against TX limits until consumed. Reads
 * this prefix before the socket, still publishing only complete RX frames.
 * Failure closes the connection. A repeated empty resume is idempotent. */
ServerResult server_reactor_resume_prefix(ServerReactor *reactor, ServerConnection conn,
                                          const void *data, size_t size);
void server_reactor_close(ServerReactor *reactor, ServerConnection conn);
/* Consumer calls after releasing RX frames: retries sockets paused on quota. */
void server_reactor_kick(ServerReactor *reactor);
void server_reactor_stats(ServerReactor *reactor, ServerReactorStats *stats);
ServerResult server_reactor_probe(ServerReactor *reactor, uint64_t *serial);
bool server_reactor_matches_framing(const ServerReactor *reactor, uint32_t prefix, uint32_t max_frame);

/* stop is thread-safe, closes admission immediately, emits reliable terminal
 * state and wakes the reactor. free stops and joins; external callers must
 * have stopped using reactor before free. Never cancels a running thread.
 * Event producers keep inbox shells alive after their owners leave. */
void server_reactor_stop(ServerReactor *reactor);
/* The reactor's own thread (server_reactor_new), for placement; false for
 * an owned reactor. */
#include <pthread.h>
bool server_reactor_thread(ServerReactor *reactor, pthread_t *out);
void server_reactor_free(ServerReactor *reactor);
#endif
