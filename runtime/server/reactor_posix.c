#define _POSIX_C_SOURCE 200809L
#include "reactor.h"
#include "thread_name.h"
#include "inbox_posix.h"
#include "budget.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { CONN_UNUSED, CONN_PENDING, CONN_LIVE, CONN_CLOSING, CONN_CLOSED };
typedef struct Connection {
    /* Admission/control, protected by reactor.mu. */
    uint64_t generation;
    int state, pending_fd;
    bool resumed, resume_requested;
    ServerMessage *pending_seed;
    size_t tx_charge;
    ServerProducer *events;
    ServerTag tag;
    /* All following fields are reactor-thread-owned. */
    int fd;
    ServerMessage *tx_head, *tx_tail, *rx, *seed;
    size_t tx_offset, tx_retry_size, rx_offset, rx_size, seed_offset;
    uint32_t header_size;
    uint8_t header[8]; /* length prefix plus an optional class byte */
    bool rx_blocked;
} Connection;

struct ServerReactor {
    pthread_mutex_t mu;
    pthread_t thread;
    bool started, stopping, owned;
    uint32_t watches;
    uint64_t probe_request;
    ServerReactorConfig config;
    Connection *connections;
    ServerInbox *commands;
    ServerProducer *submit;
    ServerPoller *poller;
    ServerPollEvent *ready;
    ServerReactorStats stats;  /* counters atomic, active/peak under mu, backend immutable */
    size_t tx_items, tx_bytes; /* reservations included; protected by mu */
    ServerBudget *budget;      /* optional; mirrors tx_items/tx_bytes */
    /* Occupied (PENDING/LIVE/CLOSING) slots, dense, under mu; position+1
     * per slot (0: absent). Each pass copies it to the reactor-owned scan
     * array, so per-pass work and locking follow open connections, not
     * max_connections. */
    uint32_t *active, *active_pos, active_count;
    uint32_t *scan, scan_count;
    /* Inboxes the polling thread consumes and also publishes into: its own
     * TX commands plus up to two the owner adds (server_reactor_own_inbox).
     * They are bound to the polling thread, so its own publications write
     * no wake pipe; poll_once checks them before it blocks. */
    ServerInbox *own[3];
    uint32_t own_count;
    pthread_t bound_thread;
    bool bound;
};

#define COUNT(r, key, n) ((void)__atomic_fetch_add(&(r)->stats.key, (uint64_t)(n), __ATOMIC_RELAXED))

static ssize_t socket_read(void *ctx, int fd, void *data, size_t n) { (void)ctx; return recv(fd, data, n, 0); }
static ssize_t socket_write(void *ctx, int fd, const void *data, size_t n) {
    (void)ctx;
#ifdef MSG_NOSIGNAL
    return send(fd, data, n, MSG_NOSIGNAL);
#else
    return send(fd, data, n, 0); /* SO_NOSIGPIPE installed on macOS */
#endif
}

void server_reactor_defaults(ServerReactorConfig *c) {
    *c = (ServerReactorConfig){ .max_connections = 512, .prefix_bytes = 2, .max_frame_bytes = 4096,
        .tx_items = 8192, .tx_bytes = 32u * 1024u * 1024u, .per_connection_tx_bytes = 256u * 1024u,
        .max_write_bytes = 64u * 1024u, .io_bytes_per_pass = 64u * 1024u, .backend = SERVER_POLL_AUTO };
}

static Connection *lookup(ServerReactor *r, ServerConnection id) {
    if (id.slot >= r->config.max_connections) return NULL;
    Connection *c = &r->connections[id.slot];
    return c->generation == id.generation && id.generation ? c : NULL;
}

/* Closes admission at once even when the I/O thread is busy. Notifications
 * use preallocated inbox terminals; no allocation or data-queue slot needed. */
static void fail_locked(ServerReactor *r, uint32_t slot, int32_t reason) {
    Connection *c = &r->connections[slot];
    if (c->state != CONN_PENDING && c->state != CONN_LIVE) return;
    c->state = CONN_CLOSING;
    if (c->events) (void)server_producer_terminal(c->events, c->tag.session_slot, c->tag.session_generation, reason);
    (void)server_producer_terminal(r->submit, slot, c->generation, reason);
    COUNT(r, failures, reason != SERVER_END_EOF && reason != SERVER_END_LOCAL && reason != SERVER_END_SHUTDOWN);
    server_inbox_wake(r->commands);
}

static void fail(ServerReactor *r, uint32_t slot, int32_t reason) {
    pthread_mutex_lock(&r->mu);
    fail_locked(r, slot, reason);
    pthread_mutex_unlock(&r->mu);
}

ServerResult server_reactor_attach(ServerReactor *r, int fd, ServerProducer *events, const ServerTag *tag,
                                   ServerConnection *out) {
    if (fd < 0 || !events || !tag || !out || tag->session_slot == SERVER_NO_SESSION || !tag->session_generation)
        return SERVER_INVALID;
    pthread_mutex_lock(&r->mu);
    if (r->stopping) { pthread_mutex_unlock(&r->mu); return SERVER_CLOSED; }
    ServerResult result = SERVER_FULL;
    for (uint32_t i = 0; i < r->config.max_connections; i++) {
        Connection *c = &r->connections[i];
        if ((c->state != CONN_UNUSED && c->state != CONN_CLOSED) || c->tx_charge || c->generation == UINT64_MAX) continue;
        uint64_t generation = c->generation + 1;
        if (server_inbox_session_open(r->commands, i, generation) != SERVER_OK) continue;
        c->generation = generation;
        c->pending_fd = fd;
        c->events = events;
        c->tag = *tag;
        c->tag.kind = SERVER_RX_FRAME;
        c->resumed = false;
        c->resume_requested = false;
        c->state = CONN_PENDING;
        assert(!r->active_pos[i]);
        r->active[r->active_count++] = i;
        r->active_pos[i] = r->active_count;
        r->stats.active++;
        *out = (ServerConnection){ i, generation };
        COUNT(r, accepted, 1);
        result = SERVER_OK;
        server_inbox_wake(r->commands);
        break;
    }
    pthread_mutex_unlock(&r->mu);
    return result;
}

static void tx_uncharge(ServerReactor *r, ServerConnection id, size_t cost) {
    pthread_mutex_lock(&r->mu);
    Connection *c = lookup(r, id);
    assert(c && c->tx_charge >= cost);
    c->tx_charge -= cost;
    assert(r->tx_items && r->tx_bytes >= cost); r->tx_items--; r->tx_bytes -= cost;
    server_budget_release(r->budget, cost, 1);
    pthread_mutex_unlock(&r->mu);
}

/* mu held. Local limits were checked first; FULL from them is attributed to
 * this reactor's node, then the node chain (process cap) is charged. */
static ServerResult tx_admit(ServerReactor *r, Connection *c, ServerResult local, bool connection_full,
                             bool data, size_t cost) {
    ServerBudgetClass k = data ? SERVER_BUDGET_DATA : SERVER_BUDGET_CONTROL;
    if (local == SERVER_FULL) {
        COUNT(r, tx_refused_connection, connection_full);
        COUNT(r, tx_refused_shared, !connection_full);
        server_budget_refused(r->budget, k, cost);
        return local;
    }
    if (local != SERVER_OK) return local;
    if (server_budget_reserve(r->budget, k, cost, 1) != SERVER_OK) { COUNT(r, tx_refused_shared, 1); return SERVER_FULL; }
    c->tx_charge += cost; r->tx_items++; r->tx_bytes += cost;
    if (c->tx_charge > r->stats.tx_connection_peak) r->stats.tx_connection_peak = c->tx_charge;
    return SERVER_OK;
}

static ServerResult reserve_tx(ServerReactor *r, ServerConnection id, size_t n, bool data, ServerMessage **out) {
    if (!r || !out) return SERVER_INVALID;
    *out = NULL;
    size_t cost = server_message_cost(n);
    pthread_mutex_lock(&r->mu);
    Connection *c = lookup(r, id);
    ServerResult result = SERVER_OK;
    bool connection_full = false;
    if (!c) result = SERVER_STALE;
    else if (r->stopping || (c->state != CONN_LIVE && c->state != CONN_PENDING)) result = SERVER_CLOSED;
    else if (!n || n > r->config.max_write_bytes || cost == SIZE_MAX) result = SERVER_INVALID;
    else if (cost > r->config.per_connection_tx_bytes - c->tx_charge) { result = SERVER_FULL; connection_full = true; }
    else if (r->tx_items == r->config.tx_items || cost > r->config.tx_bytes-r->tx_bytes) result = SERVER_FULL;
    else if (data && (c->tx_charge > r->config.per_connection_tx_bytes-r->config.per_connection_control_bytes ||
        cost > r->config.per_connection_tx_bytes-r->config.per_connection_control_bytes-c->tx_charge)) {
        result = SERVER_FULL; connection_full = true;
    } else if (data && (r->tx_items >= r->config.tx_items-r->config.control_tx_items ||
        r->tx_bytes > r->config.tx_bytes-r->config.control_tx_bytes ||
        cost > r->config.tx_bytes-r->config.control_tx_bytes-r->tx_bytes)) result = SERVER_FULL;
    if (c) result = tx_admit(r, c, result, connection_full, data, cost);
    pthread_mutex_unlock(&r->mu);
    if (result != SERVER_OK) return result;
    ServerTag tag = { .session_slot = id.slot, .session_generation = id.generation };
    result = server_message_reserve(r->submit, &tag, n, out);
    if (result != SERVER_OK) tx_uncharge(r, id, cost);
    return result;
}
ServerResult server_reactor_reserve(ServerReactor *r, ServerConnection id, size_t n, ServerMessage **out) {
    return reserve_tx(r, id, n, false, out);
}
ServerResult server_reactor_reserve_data(ServerReactor *r, ServerConnection id, size_t n, ServerMessage **out) {
    return reserve_tx(r, id, n, true, out);
}
ServerResult server_reactor_commit(ServerReactor *r, ServerMessage *m) {
    if (!r || !m) return SERVER_INVALID;
    const ServerTag *tag = server_message_tag(m);
    ServerConnection id = {tag->session_slot, tag->session_generation};
    size_t cost = server_message_cost(server_message_length(m));
    ServerResult result = server_message_publish(m);
    if (result != SERVER_OK) {
        fail(r, id.slot, result == SERVER_NOMEM ? SERVER_END_NOMEM : SERVER_END_FULL);
        tx_uncharge(r, id, cost);
    }
    return result;
}
void server_reactor_cancel(ServerReactor *r, ServerMessage *m) {
    if (!r || !m) return;
    const ServerTag *tag = server_message_tag(m);
    ServerConnection id = {tag->session_slot, tag->session_generation};
    size_t cost = server_message_cost(server_message_length(m));
    server_message_cancel(m); tx_uncharge(r, id, cost);
}
ServerResult server_reactor_write(ServerReactor *r, ServerConnection id, const void *data, size_t n) {
    size_t cost = server_message_cost(n);
    pthread_mutex_lock(&r->mu);
    Connection *c = lookup(r, id);
    ServerResult result = SERVER_OK;
    if (!c) result = SERVER_STALE;
    else if (r->stopping || (c->state != CONN_LIVE && c->state != CONN_PENDING)) result = SERVER_CLOSED;
    else if (!data || !n || n > r->config.max_write_bytes || cost == SIZE_MAX) result = SERVER_INVALID;
    bool connection_full = result == SERVER_OK && cost > r->config.per_connection_tx_bytes - c->tx_charge;
    if (connection_full) result = SERVER_FULL;
    else if (result == SERVER_OK && (r->tx_items == r->config.tx_items || cost > r->config.tx_bytes-r->tx_bytes)) result = SERVER_FULL;
    if (c) result = tx_admit(r, c, result, connection_full, false, cost);
    if (result != SERVER_OK && c && result != SERVER_STALE && result != SERVER_CLOSED) fail_locked(r, id.slot, SERVER_END_FULL);
    pthread_mutex_unlock(&r->mu);
    if (result != SERVER_OK) return result;
    ServerTag tag = { .session_slot = id.slot, .session_generation = id.generation };
    result = server_inbox_post(r->submit, &tag, data, n);
    if (result != SERVER_OK) {
        fail(r, id.slot, result == SERVER_NOMEM ? SERVER_END_NOMEM : SERVER_END_FULL);
        tx_uncharge(r, id, cost);
    }
    return result;
}

void server_reactor_resume(ServerReactor *r, ServerConnection id) {
    (void)server_reactor_resume_prefix(r, id, NULL, 0);
}

ServerResult server_reactor_resume_prefix(ServerReactor *r, ServerConnection id, const void *data, size_t n) {
    size_t cost = n ? server_message_cost(n) : 0;
    pthread_mutex_lock(&r->mu);
    Connection *c = lookup(r, id);
    ServerResult result = SERVER_OK;
    if (!c) result = SERVER_STALE;
    else if (r->stopping || (c->state != CONN_PENDING && c->state != CONN_LIVE)) result = SERVER_CLOSED;
    else if (n && (!data || n > r->config.max_frame_bytes || c->resume_requested)) result = SERVER_INVALID;
    bool connection_full = result == SERVER_OK && cost > r->config.per_connection_tx_bytes - c->tx_charge;
    if (connection_full) result = SERVER_FULL;
    else if (result == SERVER_OK && n && (r->tx_items == r->config.tx_items || cost > r->config.tx_bytes-r->tx_bytes)) result = SERVER_FULL;
    if (c && n) result = tx_admit(r, c, result, connection_full, false, cost);
    if (result != SERVER_OK) {
        if (c && result != SERVER_STALE && result != SERVER_CLOSED) fail_locked(r, id.slot, SERVER_END_FULL);
        pthread_mutex_unlock(&r->mu);
        return result;
    }
    if (!n) {
        c->resume_requested = true;
        server_inbox_wake(r->commands);
        pthread_mutex_unlock(&r->mu);
        return SERVER_OK;
    }
    /* tx_admit charged; the charge prevents slot reuse while allocation runs. */
    pthread_mutex_unlock(&r->mu);
    ServerTag tag = { .session_slot = id.slot, .session_generation = id.generation };
    ServerMessage *seed = NULL;
    result = server_message_reserve(r->submit, &tag, n, &seed);
    if (result == SERVER_OK) memcpy(server_message_buffer(seed), data, n);
    pthread_mutex_lock(&r->mu);
    c = lookup(r, id);
    assert(c);
    if (result == SERVER_OK) {
        if (c->state != CONN_PENDING && c->state != CONN_LIVE) result = SERVER_CLOSED;
        else if (c->resume_requested) result = SERVER_INVALID;
        else {
            c->pending_seed = seed;
            c->resume_requested = true;
            server_inbox_wake(r->commands);
        }
    }
    if (result != SERVER_OK) fail_locked(r, id.slot, result == SERVER_NOMEM ? SERVER_END_NOMEM : SERVER_END_FULL);
    pthread_mutex_unlock(&r->mu);
    if (result != SERVER_OK) {
        if (seed) server_message_cancel(seed);
        tx_uncharge(r, id, cost);
    }
    return result;
}

void server_reactor_close(ServerReactor *r, ServerConnection id) {
    pthread_mutex_lock(&r->mu);
    if (lookup(r, id)) fail_locked(r, id.slot, SERVER_END_LOCAL);
    pthread_mutex_unlock(&r->mu);
}

void server_reactor_kick(ServerReactor *r) { server_inbox_wake(r->commands); }

static void release_tx(ServerReactor *r, ServerMessage *m) {
    ServerTag tag = *server_message_tag(m);
    size_t cost = server_message_cost(server_message_length(m));
    server_message_release(m);
    tx_uncharge(r, (ServerConnection){ tag.session_slot, tag.session_generation }, cost);
}

static bool alive(ServerReactor *r, uint32_t slot, bool *resumed) {
    pthread_mutex_lock(&r->mu);
    Connection *c = &r->connections[slot];
    bool ok = c->state == CONN_LIVE;
    if (resumed) *resumed = c->resumed;
    pthread_mutex_unlock(&r->mu);
    return ok;
}

static void release_seed(ServerReactor *r, uint32_t slot, ServerMessage *seed) {
    if (!seed) return;
    size_t cost = server_message_cost(server_message_length(seed));
    server_message_cancel(seed);
    tx_uncharge(r, (ServerConnection){ slot, r->connections[slot].generation }, cost);
}

static void close_connection(ServerReactor *r, uint32_t slot) {
    Connection *c = &r->connections[slot];
    server_poller_remove(r->poller, slot + 1);
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
    if (c->rx) { server_message_cancel(c->rx); c->rx = NULL; }
    release_seed(r, slot, c->seed);
    c->seed = NULL;
    c->seed_offset = 0;
    while (c->tx_head) {
        ServerMessage *m = c->tx_head;
        c->tx_head = server_message_next(m);
        release_tx(r, m);
    }
    c->tx_tail = NULL;
    c->header_size = 0;
    c->rx_size = c->rx_offset = c->tx_offset = c->tx_retry_size = 0;
    c->rx_blocked = false;
    pthread_mutex_lock(&r->mu);
    if (c->pending_fd >= 0) { close(c->pending_fd); c->pending_fd = -1; }
    ServerProducer *events = c->events;
    c->events = NULL;
    ServerMessage *pending_seed = c->pending_seed;
    c->pending_seed = NULL;
    c->state = CONN_CLOSED;
    assert(r->active_pos[slot] && r->active_count);
    uint32_t at = r->active_pos[slot] - 1, last = r->active[--r->active_count];
    r->active[at] = last;
    r->active_pos[last] = at + 1;
    r->active_pos[slot] = 0;
    assert(r->stats.active);
    r->stats.active--;
    pthread_mutex_unlock(&r->mu);
    release_seed(r, slot, pending_seed);
    server_producer_free(events);
    COUNT(r, closed, 1);
}

/* Snapshots the occupied slots for this pass. A slot attached later wakes
 * the commands latch, so the next pass visits it. */
static void controls(ServerReactor *r) {
    ServerTerminal terminal;
    while (server_inbox_terminal_take(r->commands, &terminal)) {} /* already reflected in connection state */
    pthread_mutex_lock(&r->mu);
    memcpy(r->scan, r->active, (size_t)r->active_count * sizeof *r->scan);
    r->scan_count = r->active_count;
    pthread_mutex_unlock(&r->mu);
    for (uint32_t k = 0; k < r->scan_count; k++) {
        uint32_t i = r->scan[k];
        Connection *c = &r->connections[i];
        pthread_mutex_lock(&r->mu);
        if (c->state == CONN_PENDING) {
            c->fd = c->pending_fd;
            c->pending_fd = -1;
            int flags = fcntl(c->fd, F_GETFL);
            bool ok = flags >= 0 && fcntl(c->fd, F_SETFL, flags | O_NONBLOCK) >= 0 &&
                fcntl(c->fd, F_SETFD, FD_CLOEXEC) >= 0;
#ifdef SO_NOSIGPIPE
            int one = 1;
            if (setsockopt(c->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) ok = false;
#endif
            if (ok) c->state = CONN_LIVE;
            else fail_locked(r, i, SERVER_END_IO);
        }
        bool closing = c->state == CONN_CLOSING;
        if (c->state == CONN_LIVE && c->resume_requested && !c->resumed) {
            c->seed = c->pending_seed;
            c->pending_seed = NULL;
            c->resumed = true;
        }
        pthread_mutex_unlock(&r->mu);
        if (closing) close_connection(r, i);
    }
    pthread_mutex_lock(&r->mu);
    r->stats.probe_ack = r->probe_request;
    pthread_mutex_unlock(&r->mu);
}

static void take_tx(ServerReactor *r) {
    ServerMessage *m = server_inbox_take(r->commands, 256, 1024u * 1024u);
    while (m) {
        ServerMessage *next = server_message_next(m);
        server_message_chain(m, NULL);
        uint32_t slot = server_message_tag(m)->session_slot;
        Connection *c = &r->connections[slot];
        /* Attach can arrive after controls() visited this slot. Accepted
         * writes must wait for activation, not disappear while PENDING. */
        pthread_mutex_lock(&r->mu);
        bool admitted = c->state == CONN_PENDING || c->state == CONN_LIVE;
        pthread_mutex_unlock(&r->mu);
        if (!server_message_current(m) || !admitted) release_tx(r, m);
        else {
            if (c->tx_tail) server_message_chain(c->tx_tail, m);
            else c->tx_head = m;
            c->tx_tail = m;
        }
        m = next;
    }
}

static uint32_t rx_header(const ServerReactor *r) { return r->config.prefix_bytes + (r->config.rx_data ? 1u : 0u); }

static bool reserve_rx(ServerReactor *r, uint32_t slot) {
    Connection *c = &r->connections[slot];
    uint32_t header = rx_header(r);
    if (c->rx || c->header_size < header) return true;
    ServerResult result = r->config.rx_data ?
        server_message_reserve_class(c->events, &c->tag, c->rx_size,
            r->config.rx_data(c->header[r->config.prefix_bytes]) ? SERVER_BUDGET_DATA : SERVER_BUDGET_CONTROL, &c->rx) :
        server_message_reserve(c->events, &c->tag, c->rx_size, &c->rx);
    c->rx_blocked = result == SERVER_FULL;
    if (result == SERVER_FULL) { COUNT(r, rx_full, 1); return false; }
    if (result != SERVER_OK) {
        fail(r, slot, result == SERVER_NOMEM ? SERVER_END_NOMEM : SERVER_END_LOCAL);
        return false;
    }
    memcpy(server_message_buffer(c->rx), c->header, header);
    c->rx_offset = header;
    return true;
}

static bool finish_rx(ServerReactor *r, uint32_t slot) {
    Connection *c = &r->connections[slot];
    ServerMessage *m = c->rx;
    c->rx = NULL;
    c->header_size = 0;
    c->rx_offset = c->rx_size = 0;
    if (server_message_publish(m) != SERVER_OK) { fail(r, slot, SERVER_END_LOCAL); return false; }
    COUNT(r, rx_frames, 1);
    return true;
}

static void read_ready(ServerReactor *r, uint32_t slot) {
    Connection *c = &r->connections[slot];
    size_t budget = r->config.io_bytes_per_pass;
    for (unsigned frames = 0; frames < 16 && budget; ) {
        bool resumed;
        if (!alive(r, slot, &resumed) || !resumed || !reserve_rx(r, slot)) return;
        if (c->rx && c->rx_offset == c->rx_size) { /* the class byte was the whole body */
            if (!finish_rx(r, slot)) return;
            frames++;
            continue;
        }
        void *buffer;
        size_t wanted;
        if (!c->rx) { buffer = c->header + c->header_size; wanted = rx_header(r) - c->header_size; }
        else { buffer = (uint8_t *)server_message_buffer(c->rx) + c->rx_offset; wanted = c->rx_size - c->rx_offset; }
        if (wanted > budget) wanted = budget;
        ssize_t n;
        if (c->seed) {
            size_t left = server_message_length(c->seed) - c->seed_offset;
            n = (ssize_t)(left < wanted ? left : wanted);
            memcpy(buffer, (const uint8_t *)server_message_buffer(c->seed) + c->seed_offset, (size_t)n);
            c->seed_offset += (size_t)n;
            if (c->seed_offset == server_message_length(c->seed)) {
                release_seed(r, slot, c->seed);
                c->seed = NULL;
                c->seed_offset = 0;
            }
        } else {
            n = r->config.socket_ops.read(r->config.socket_ops.ctx, c->fd, buffer, wanted);
            if (n > 0) COUNT(r, rx_bytes, n);
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) fail(r, slot, SERVER_END_IO);
            return;
        }
        if (!n) {
            fail(r, slot, c->header_size || c->rx ? SERVER_END_PROTOCOL : SERVER_END_EOF);
            return;
        }
        assert((size_t)n <= wanted);
        budget -= (size_t)n;
        if (!c->rx) {
            c->header_size += (uint32_t)n;
            if (c->header_size >= r->config.prefix_bytes && !c->rx_size) {
                uint64_t body = 0;
                for (uint32_t i = 0; i < r->config.prefix_bytes; i++) body |= (uint64_t)c->header[i] << (8u * i);
                if (!body || body > r->config.max_frame_bytes - r->config.prefix_bytes) {
                    fail(r, slot, SERVER_END_PROTOCOL);
                    return;
                }
                c->rx_size = (size_t)body + r->config.prefix_bytes;
            }
        } else {
            c->rx_offset += (size_t)n;
            if (c->rx_offset == c->rx_size) {
                if (!finish_rx(r, slot)) return;
                frames++;
            }
        }
    }
}

static void write_ready(ServerReactor *r, uint32_t slot) {
    Connection *c = &r->connections[slot];
    size_t budget = r->config.io_bytes_per_pass;
    while (c->tx_head && budget && alive(r, slot, NULL)) {
        ServerMessage *m = c->tx_head;
        size_t left = server_message_length(m) - c->tx_offset;
        size_t wanted = c->tx_retry_size ? c->tx_retry_size : (left < budget ? left : budget);
        ssize_t n = r->config.socket_ops.write(r->config.socket_ops.ctx, c->fd,
            (const uint8_t *)server_message_data(m) + c->tx_offset, wanted);
        if (n < 0) {
            /* SSL_write must retry the same bytes AND length after WANT.
             * The previous pass may have had only part of its budget left. */
            c->tx_retry_size = wanted;
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) fail(r, slot, SERVER_END_IO);
            return;
        }
        c->tx_retry_size = 0;
        if (!n) { fail(r, slot, SERVER_END_IO); return; }
        assert((size_t)n <= wanted);
        if ((size_t)n < left) COUNT(r, partial_writes, 1);
        COUNT(r, tx_bytes, n);
        budget -= (size_t)n;
        c->tx_offset += (size_t)n;
        if (c->tx_offset == server_message_length(m)) {
            c->tx_head = server_message_next(m);
            if (!c->tx_head) c->tx_tail = NULL;
            c->tx_offset = 0;
            release_tx(r, m);
        }
    }
}

static ServerResult poll_once(ServerReactor *r, int timeout_ms, ServerPollEvent *events, uint32_t *count) {
    *count = 0;
    if (!r->bound || !pthread_equal(r->bound_thread, pthread_self())) {
        for (uint32_t i = 0; i < r->own_count; i++) server_inbox_bind(r->own[i]);
        r->bound_thread = pthread_self(); r->bound = true;
    }
    /* Consume the external-work latch BEFORE checking control state.
     * A resume/attach/credit wake after this point survives until poll. */
    server_inbox_ack(r->commands);
    controls(r);
    take_tx(r);
    for (uint32_t k = 0; k < r->scan_count; k++) {
        uint32_t i = r->scan[k];
        Connection *c = &r->connections[i];
        bool resumed;
        if (!alive(r, i, &resumed)) continue;
        if (c->rx_blocked) (void)reserve_rx(r, i);
        if (c->seed && resumed && !c->rx_blocked) {
            read_ready(r, i);
            if (c->seed && !c->rx_blocked) server_inbox_wake(r->commands);
        }
        if (resumed && !c->rx_blocked && r->config.pending && r->config.pending(r->config.socket_ops.ctx, c->fd)) {
            read_ready(r, i);
            /* A bounded read may leave decrypted bytes in the TLS engine.
             * A socket readiness edge is not required to consume those. */
            if (alive(r, i, NULL) && !c->rx_blocked && r->config.pending(r->config.socket_ops.ctx, c->fd)) timeout_ms = 0;
        }
        if (!alive(r, i, &resumed)) continue;
        uint32_t interest = (resumed && !c->rx_blocked ? SERVER_READ : 0) | (c->tx_head ? SERVER_WRITE : 0);
        if (r->config.map_events) interest = r->config.map_events(r->config.socket_ops.ctx, c->fd, interest);
        if (server_poller_set(r->poller, i + 1, c->fd, c->generation, interest) != SERVER_OK) fail(r, i, SERVER_END_IO);
    }
    pthread_mutex_lock(&r->mu);
    bool stopping = r->stopping;
    pthread_mutex_unlock(&r->mu);
    if (stopping) return SERVER_CLOSED;
    /* This thread's own publications (an RX frame read from a seed or TLS
     * buffer above, a TX commit, a terminal) wrote no wake pipe: never
     * block while one of them is queued. */
    for (uint32_t i = 0; timeout_ms && i < r->own_count; i++) if (server_inbox_ready(r->own[i])) timeout_ms = 0;
    int n = server_poller_wait(r->poller, r->ready, r->config.max_connections + 1 + r->watches, timeout_ms);
    if (n < 0) { server_reactor_stop(r); return SERVER_IO; }
    for (int i = 0; i < n; i++) {
        ServerPollEvent e = r->ready[i];
        if (!e.slot) continue; /* commands are drained at the next loop */
        if (e.slot > r->config.max_connections) {
            e.slot -= r->config.max_connections + 1;
            /* kqueue can return separate READ and WRITE filters for one
             * watch. Coalesce before writing the caller's watch-sized array. */
            uint32_t j;
            for (j = 0; j < *count; j++) if (events[j].slot == e.slot && events[j].generation == e.generation) break;
            if (j < *count) events[j].events |= e.events;
            else events[(*count)++] = e;
            continue;
        }
        uint32_t slot = e.slot - 1;
        Connection *c = &r->connections[slot];
        pthread_mutex_lock(&r->mu);
        bool current = c->generation == e.generation && c->state == CONN_LIVE;
        pthread_mutex_unlock(&r->mu);
        if (!current) continue;
        uint32_t ready = r->config.map_ready ? r->config.map_ready(r->config.socket_ops.ctx, c->fd, e.events) : e.events;
        if (ready & SERVER_WRITE) write_ready(r, slot);
        if (ready & (SERVER_READ | SERVER_END)) read_ready(r, slot);
        if ((e.events & SERVER_END) && alive(r, slot, NULL)) {
            int error = 0;
            socklen_t length = sizeof error;
            if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error)
                fail(r, slot, SERVER_END_IO);
            /* HUP can accompany more than one read budget of bytes.
             * Keep draining on later passes until recv returns EOF. */
        }
    }
    return SERVER_OK;
}

static void finish(ServerReactor *r) {
    /* stop closes admission before join. All sockets/pending transfers and
     * already published TX buffers are reclaimed on their owning thread. */
    controls(r);
    while (true) {
        ServerInboxStats s;
        server_inbox_stats(r->commands, &s);
        if (!s.queued) break;
        take_tx(r);
    }
}

static void *run(void *ctx) {
    server_thread_name("gogo-reactor");
    ServerReactor *r = ctx;
    uint32_t count;
    while (poll_once(r, -1, NULL, &count) == SERVER_OK) {}
    finish(r);
    return NULL;
}

ServerResult server_reactor_own_inbox(ServerReactor *r, ServerInbox *in) {
    if (!r || !in || !r->owned || r->bound || r->own_count == sizeof r->own/sizeof *r->own) return SERVER_INVALID;
    r->own[r->own_count++] = in; return SERVER_OK;
}
ServerResult server_reactor_watch(ServerReactor *r, uint32_t slot, int fd, uint64_t generation, uint32_t events) {
    if (!r || !r->owned || slot >= r->watches) return SERVER_INVALID;
    return server_poller_set(r->poller, r->config.max_connections + 1 + slot, fd, generation, events);
}
ServerResult server_reactor_poll(ServerReactor *r, int timeout_ms, ServerPollEvent *events, uint32_t capacity, uint32_t *count) {
    if (!r || !r->owned || !count || capacity < r->watches || (r->watches && !events)) return SERVER_INVALID;
    ServerResult result = poll_once(r, timeout_ms, events, count);
    if (result != SERVER_OK) finish(r);
    return result;
}
bool server_reactor_retired(ServerReactor *r, ServerConnection id) {
    pthread_mutex_lock(&r->mu);
    Connection *c = lookup(r, id);
    bool retired = !c || ((c->state == CONN_CLOSED || c->state == CONN_UNUSED) && !c->tx_charge);
    pthread_mutex_unlock(&r->mu);
    return retired;
}

static ServerResult create(const ServerReactorConfig *config, uint32_t watches, bool owned, ServerReactor **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!config || !config->max_connections || config->max_connections >= INT_MAX || watches >= (uint32_t)INT_MAX - config->max_connections ||
        (config->prefix_bytes != 2 && config->prefix_bytes != 4) ||
        config->max_frame_bytes <= config->prefix_bytes || !config->io_bytes_per_pass ||
        !config->max_write_bytes || config->per_connection_tx_bytes < server_message_cost(1) ||
        config->per_connection_tx_bytes > config->tx_bytes ||
        config->control_tx_items >= config->tx_items || config->control_tx_bytes >= config->tx_bytes ||
        config->per_connection_control_bytes >= config->per_connection_tx_bytes) return SERVER_INVALID;
    ServerReactor *r = calloc(1, sizeof *r);
    if (!r) return SERVER_NOMEM;
    r->config = *config;
    r->owned = owned; r->watches = watches;
    r->config.allocator = NULL; /* inbox_new copies the allocator */
    if (!r->config.socket_ops.read) r->config.socket_ops.read = socket_read;
    if (!r->config.socket_ops.write) r->config.socket_ops.write = socket_write;
    r->config.budget_name = NULL; /* copied by the node */
    if (pthread_mutex_init(&r->mu, NULL) != 0) { free(r); return SERVER_NOMEM; }
    ServerResult result = SERVER_NOMEM;
    if (config->budget_name) {
        ServerBudgetLimits b = { config->tx_bytes, config->tx_items, config->control_tx_bytes, config->control_tx_items };
        result = server_budget_new(config->budget_parent, config->budget_name, &b, &r->budget);
        if (result != SERVER_OK) goto fail;
        result = SERVER_NOMEM;
    }
    r->connections = calloc(config->max_connections, sizeof *r->connections);
    r->ready = calloc((size_t)config->max_connections + 1 + watches, sizeof *r->ready);
    r->active = calloc(config->max_connections, sizeof *r->active);
    r->active_pos = calloc(config->max_connections, sizeof *r->active_pos);
    r->scan = calloc(config->max_connections, sizeof *r->scan);
    if (!r->connections || !r->ready || !r->active || !r->active_pos || !r->scan) goto fail;
    for (uint32_t i = 0; i < config->max_connections; i++) r->connections[i].fd = r->connections[i].pending_fd = -1;
    ServerInboxLimits l = { .generation = 1, .max_items = config->tx_items, .max_bytes = config->tx_bytes,
        .max_payload = config->max_write_bytes > config->max_frame_bytes ? config->max_write_bytes : config->max_frame_bytes,
        .max_producers = 1, .max_sessions = config->max_connections };
    result = server_inbox_new(&l, config->allocator, &r->commands);
    if (result != SERVER_OK) goto fail;
    result = server_producer_new(r->commands, 1, &r->submit);
    if (result != SERVER_OK) goto fail;
    r->own[r->own_count++] = r->commands;
    result = server_poller_new(config->max_connections + 1 + watches, config->backend, &r->poller);
    if (result != SERVER_OK) goto fail;
    result = server_poller_set(r->poller, 0, server_inbox_fd(r->commands), 1, SERVER_READ);
    if (result != SERVER_OK) goto fail;
    r->stats.backend = server_poller_backend(r->poller);
    if (!owned) {
        if (server_thread_create(&r->thread, run, r) != 0) { result = SERVER_NOMEM; goto fail; }
        r->started = true;
    }
    *out = r;
    return SERVER_OK;
fail:
    server_poller_free(r->poller);
    server_producer_free(r->submit);
    server_inbox_free(r->commands);
    free(r->connections); free(r->ready); free(r->active); free(r->active_pos); free(r->scan);
    server_budget_free(r->budget);
    pthread_mutex_destroy(&r->mu);
    free(r);
    return result;
}

ServerResult server_reactor_new(const ServerReactorConfig *config, ServerReactor **out) { return create(config, 0, false, out); }
ServerResult server_reactor_new_owned(const ServerReactorConfig *config, uint32_t watches, ServerReactor **out) {
    return create(config, watches, true, out);
}

bool server_reactor_thread(ServerReactor *r, pthread_t *out) {
    if (!r || !r->started) return false;
    *out = r->thread; return true;
}

void server_reactor_stop(ServerReactor *r) {
    pthread_mutex_lock(&r->mu);
    if (!r->stopping) {
        r->stopping = true;
        for (uint32_t i = 0; i < r->config.max_connections; i++) fail_locked(r, i, SERVER_END_SHUTDOWN);
        server_inbox_close(r->commands, SERVER_END_SHUTDOWN);
    }
    pthread_mutex_unlock(&r->mu);
}

void server_reactor_stats(ServerReactor *r, ServerReactorStats *out) {
#define LOAD(k) out->k = __atomic_load_n(&r->stats.k, __ATOMIC_RELAXED)
    LOAD(accepted); LOAD(closed); LOAD(rx_frames); LOAD(rx_bytes); LOAD(tx_bytes);
    LOAD(partial_writes); LOAD(rx_full); LOAD(failures); LOAD(tx_refused_connection); LOAD(tx_refused_shared);
#undef LOAD
    pthread_mutex_lock(&r->mu);
    out->active = r->stats.active;
    out->backend = r->stats.backend;
    out->probe_ack = r->stats.probe_ack;
    out->tx_connection_peak = r->stats.tx_connection_peak;
    out->tx_held_bytes = r->tx_bytes; /* the sum of every connection's tx_charge */
    pthread_mutex_unlock(&r->mu);
}

ServerResult server_reactor_probe(ServerReactor *r, uint64_t *serial) {
    if (!serial) return SERVER_INVALID;
    pthread_mutex_lock(&r->mu);
    ServerResult result = r->stopping ? SERVER_CLOSED : r->probe_request == UINT64_MAX ? SERVER_FULL : SERVER_OK;
    if (result == SERVER_OK) {
        *serial = ++r->probe_request;
        server_inbox_wake(r->commands);
    }
    pthread_mutex_unlock(&r->mu);
    return result;
}

bool server_reactor_matches_framing(const ServerReactor *r, uint32_t prefix, uint32_t max_frame) {
    return r && r->config.prefix_bytes == prefix && r->config.max_frame_bytes == max_frame;
}

void server_reactor_free(ServerReactor *r) {
    if (!r) return;
    server_reactor_stop(r);
    if (r->started) pthread_join(r->thread, NULL);
    else finish(r);
    server_poller_free(r->poller);
    server_producer_free(r->submit);
    server_inbox_free(r->commands);
    free(r->connections); free(r->ready); free(r->active); free(r->active_pos); free(r->scan);
    server_budget_free(r->budget); /* every TX charge was consumed before free */
    pthread_mutex_destroy(&r->mu);
    free(r);
}
