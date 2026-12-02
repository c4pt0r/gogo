#define _POSIX_C_SOURCE 200809L
#include "inbox_posix.h"
#include "budget.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { SESSION_UNUSED, SESSION_LIVE, SESSION_DOWN };
enum { MESSAGE_RESERVED, MESSAGE_QUEUED, MESSAGE_TAKEN };

typedef struct Session {
    uint64_t generation;
    size_t held;
    int state;
    int32_t reason;
    bool pending;
} Session;
typedef struct Channel {
    uint64_t key, generation, source_generation, target_generation;
    size_t items, bytes;
    ServerMessage *head, *tail;
    uint32_t next_ready; /* ready FIFO link, UINT32_MAX ends it */
} Channel;

struct ServerInbox {
    pthread_mutex_t mu;
    ServerAllocator allocator;
    ServerInboxLimits limits;
    ServerInboxStats stats;
    ServerMessage *head, *tail;
    Channel *channels;
    /* Channel lookup without a table scan: open addressing over channel
     * index+1 (0: empty), index_mask+1 = a power of two >= 2*max_channels,
     * and a stack of the slots with no items. */
    uint32_t *index, index_mask, *free_slots, free_count;
    ServerBudget *budget;
    size_t refs, allocation;
    int pipe[2];
    uint32_t terminal_cursor;
    /* Channels with queued frames, in round-robin order: take pops the
     * first and requeues it at the end while it still has frames. */
    uint32_t ready_head, ready_tail;
    bool latched;
    /* server_inbox_bind: wakes made by the bound consumer thread itself
     * set self_wake instead of writing the pipe (it polls
     * server_inbox_ready before it blocks). */
    bool bound, self_wake;
    pthread_t consumer;
    Session sessions[];
};

struct ServerProducer { ServerInbox *in; };
struct ServerMessage {
    ServerMessage *next;
    ServerInbox *in;
    ServerTag tag;
    size_t length;
    uint32_t channel_slot;
    int state;
    unsigned char data[];
};

static void *default_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void default_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }

size_t server_message_cost(size_t payload) {
    return payload > SIZE_MAX - sizeof(ServerMessage) ? SIZE_MAX : sizeof(ServerMessage) + payload;
}

/* All state except exclusively-owned payloads is protected by this mutex.
 * A coalesced byte supplies level-triggered readiness to any POSIX poller.
 * Allocation/free and application callbacks never run under the lock. */
static void wake_locked(ServerInbox *in) {
    if (in->latched) return;
    if (in->bound && pthread_equal(in->consumer, pthread_self())) { in->self_wake = true; return; }
    in->latched = true;
    char byte = 1;
    ssize_t n;
    do { n = write(in->pipe[1], &byte, 1); } while (n < 0 && errno == EINTR);
    /* Both endpoints are privately owned and live while refs > 0. */
    if (n != 1 && !(n < 0 && errno == EAGAIN)) abort();
}

static void destroy(ServerInbox *in) {
    ServerAllocator a = in->allocator;
    size_t bytes = in->allocation;
    close(in->pipe[0]);
    close(in->pipe[1]);
    pthread_mutex_destroy(&in->mu);
    server_budget_free(in->budget); /* every charged buffer held a reference */
    if (in->channels) a.free(a.ctx, in->channels, (size_t)in->limits.max_channels*sizeof(Channel));
    if (in->index) a.free(a.ctx, in->index, ((size_t)in->index_mask+1)*sizeof *in->index);
    if (in->free_slots) a.free(a.ctx, in->free_slots, (size_t)in->limits.max_channels*sizeof *in->free_slots);
    a.free(a.ctx, in, bytes);
}

static uint32_t channel_hash(const ServerInbox *in, const ServerTag *t) {
    uint64_t h = t->channel*0x9E3779B97F4A7C15ull ^ t->channel_generation*0xC2B2AE3D27D4EB4Full ^
        t->source_generation*0x165667B19E3779F9ull ^ t->target_generation*0x27D4EB2F165667C5ull;
    h ^= h >> 31; h *= 0x94D049BB133111EBull; h ^= h >> 29;
    return (uint32_t)h & in->index_mask;
}
static bool channel_matches(const Channel *c, const ServerTag *t) {
    return c->key == t->channel && c->generation == t->channel_generation &&
        c->source_generation == t->source_generation && c->target_generation == t->target_generation;
}
static ServerTag channel_tag(const Channel *c) {
    return (ServerTag){.channel = c->key, .channel_generation = c->generation,
        .source_generation = c->source_generation, .target_generation = c->target_generation};
}
/* mu held. Backward-shift deletion keeps every probe chain intact. */
static void index_remove(ServerInbox *in, uint32_t slot) {
    ServerTag t = channel_tag(&in->channels[slot]);
    uint32_t i = channel_hash(in, &t);
    while (in->index[i] != slot+1) { assert(in->index[i]); i = (i+1) & in->index_mask; }
    for (uint32_t j = i;;) {
        j = (j+1) & in->index_mask;
        if (!in->index[j]) break;
        ServerTag other = channel_tag(&in->channels[in->index[j]-1]);
        uint32_t home = channel_hash(in, &other);
        /* Move j back to the hole at i unless its home lies in (i, j]. */
        if (i <= j ? (home <= i || home > j) : (home <= i && home > j)) { in->index[i] = in->index[j]; i = j; }
    }
    in->index[i] = 0;
}

static void unref(ServerInbox *in) {
    pthread_mutex_lock(&in->mu);
    assert(in->refs);
    bool last = --in->refs == 0;
    pthread_mutex_unlock(&in->mu);
    if (last) destroy(in);
}

static void tables_free(ServerInbox *in, const ServerAllocator *a) {
    if (!in->channels) return;
    a->free(a->ctx, in->channels, (size_t)in->limits.max_channels*sizeof(Channel));
    a->free(a->ctx, in->index, ((size_t)in->index_mask+1)*sizeof *in->index);
    a->free(a->ctx, in->free_slots, (size_t)in->limits.max_channels*sizeof *in->free_slots);
}

ServerResult server_inbox_new(const ServerInboxLimits *l, const ServerAllocator *a, ServerInbox **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    size_t producers = l ? l->max_producers : 0;
    size_t sessions = l ? l->max_sessions : 0;
    if (!l || !l->generation || !l->max_items || !l->max_producers ||
        l->max_bytes < sizeof(ServerMessage) || server_message_cost(l->max_payload) == SIZE_MAX ||
        producers == SIZE_MAX || l->max_items > SIZE_MAX - producers - 1u ||
        (sessions && sizeof(Session) > (SIZE_MAX - sizeof(ServerInbox)) / sessions) ||
        l->max_channels > 65536 ||
        (l->max_channels && (!l->channel_items || l->channel_items > l->max_items ||
            l->channel_bytes < sizeof(ServerMessage) || l->channel_bytes > l->max_bytes)) ||
        (!l->max_channels && (l->channel_items || l->channel_bytes)) ||
        (a && (!a->alloc || !a->free)) ||
        (l->budget_name && l->budget_class != SERVER_BUDGET_DATA && l->budget_class != SERVER_BUDGET_CONTROL))
        return SERVER_INVALID;
    ServerAllocator use = a ? *a : (ServerAllocator){ NULL, default_alloc, default_free };
    size_t bytes = sizeof(ServerInbox) + (size_t)l->max_sessions * sizeof(Session);
    ServerInbox *in = use.alloc(use.ctx, bytes);
    if (!in) return SERVER_NOMEM;
    memset(in, 0, bytes);
    in->allocator = use;
    in->limits = *l;
    in->limits.budget_name = NULL; /* copied by the node */
    in->allocation = bytes;
    in->refs = 1;
    in->ready_head = in->ready_tail = UINT32_MAX;
    if (l->budget_name) {
        ServerBudgetLimits b = { .bytes = l->max_bytes, .items = l->max_items,
            .control_bytes = l->budget_control_bytes, .control_items = l->budget_control_items };
        ServerResult r = server_budget_new(l->budget_parent, l->budget_name, &b, &in->budget);
        if (r != SERVER_OK) { use.free(use.ctx, in, bytes); return r; }
    }
    if (l->max_channels) {
        size_t channel_bytes = (size_t)l->max_channels*sizeof(Channel);
        uint32_t size = 1;
        while (size < 2*l->max_channels) size <<= 1;
        in->index_mask = size-1;
        in->channels = use.alloc(use.ctx, channel_bytes);
        in->index = use.alloc(use.ctx, (size_t)size*sizeof *in->index);
        in->free_slots = use.alloc(use.ctx, (size_t)l->max_channels*sizeof *in->free_slots);
        if (!in->channels || !in->index || !in->free_slots) {
            if (in->channels) use.free(use.ctx, in->channels, channel_bytes);
            if (in->index) use.free(use.ctx, in->index, (size_t)size*sizeof *in->index);
            if (in->free_slots) use.free(use.ctx, in->free_slots, (size_t)l->max_channels*sizeof *in->free_slots);
            server_budget_free(in->budget); use.free(use.ctx, in, bytes); return SERVER_NOMEM;
        }
        memset(in->channels, 0, channel_bytes);
        memset(in->index, 0, (size_t)size*sizeof *in->index);
        /* Lowest slots on top, as the old first-empty scan chose them. */
        for (uint32_t i = 0; i < l->max_channels; i++) in->free_slots[i] = l->max_channels-1-i;
        in->free_count = l->max_channels;
    }
    if (pthread_mutex_init(&in->mu, NULL) != 0) {
        tables_free(in, &use);
        server_budget_free(in->budget);
        use.free(use.ctx, in, bytes);
        return SERVER_NOMEM;
    }
    if (pipe(in->pipe) != 0) {
        pthread_mutex_destroy(&in->mu);
        tables_free(in, &use);
        server_budget_free(in->budget);
        use.free(use.ctx, in, bytes);
        return SERVER_IO;
    }
    for (int i = 0; i < 2; i++) {
        int f = fcntl(in->pipe[i], F_GETFL);
        if (f < 0 || fcntl(in->pipe[i], F_SETFL, f | O_NONBLOCK) < 0 ||
            fcntl(in->pipe[i], F_SETFD, FD_CLOEXEC) < 0) {
            destroy(in);
            return SERVER_IO;
        }
    }
    *out = in;
    return SERVER_OK;
}

ServerResult server_producer_new(ServerInbox *in, uint64_t generation, ServerProducer **out) {
    if (!in || !out) return SERVER_INVALID;
    *out = NULL;
    pthread_mutex_lock(&in->mu);
    ServerResult r = SERVER_OK;
    if (generation != in->limits.generation) r = SERVER_STALE;
    else if (in->stats.closed) r = SERVER_CLOSED;
    else if (in->stats.producers == in->limits.max_producers) r = SERVER_FULL;
    if (r == SERVER_OK) { in->stats.producers++; in->refs++; }
    pthread_mutex_unlock(&in->mu);
    if (r != SERVER_OK) return r;
    ServerProducer *p = in->allocator.alloc(in->allocator.ctx, sizeof *p);
    if (!p) {
        pthread_mutex_lock(&in->mu);
        in->stats.producers--;
        pthread_mutex_unlock(&in->mu);
        unref(in);
        return SERVER_NOMEM;
    }
    p->in = in;
    *out = p;
    return SERVER_OK;
}

void server_producer_free(ServerProducer *p) {
    if (!p) return;
    ServerInbox *in = p->in;
    in->allocator.free(in->allocator.ctx, p, sizeof *p);
    pthread_mutex_lock(&in->mu);
    assert(in->stats.producers);
    in->stats.producers--;
    pthread_mutex_unlock(&in->mu);
    unref(in);
}

static ServerResult admissible(const ServerInbox *in, const ServerTag *t) {
    if (in->stats.closed) return SERVER_CLOSED;
    if (t->session_slot == SERVER_NO_SESSION) return t->session_generation ? SERVER_INVALID : SERVER_OK;
    if (t->session_slot >= in->limits.max_sessions) return SERVER_INVALID;
    const Session *s = &in->sessions[t->session_slot];
    return s->state == SESSION_LIVE && s->generation == t->session_generation ? SERVER_OK : SERVER_STALE;
}

static void rejected(ServerInbox *in, ServerResult r) {
    if (r == SERVER_FULL) in->stats.rejected_full++;
    else if (r == SERVER_CLOSED) in->stats.rejected_closed++;
    else if (r == SERVER_STALE) in->stats.rejected_stale++;
    else if (r == SERVER_NOMEM) in->stats.rejected_oom++;
}

static void uncharge(ServerInbox *in, const ServerTag *t, uint32_t channel, size_t cost) {
    pthread_mutex_lock(&in->mu);
    assert(in->stats.used_items && in->stats.used_bytes >= cost);
    in->stats.used_items--;
    in->stats.used_bytes -= cost;
    if (channel != UINT32_MAX) {
        Channel *c = &in->channels[channel];
        assert(c->items && c->bytes >= cost);
        c->items--; c->bytes -= cost;
        if (!c->items) {
            assert(!c->head && !c->tail && !c->bytes); in->stats.used_channels--;
            index_remove(in, channel); in->free_slots[in->free_count++] = channel;
        }
    }
    if (t->session_slot != SERVER_NO_SESSION) {
        Session *s = &in->sessions[t->session_slot];
        assert(s->held && s->generation == t->session_generation);
        s->held--;
    }
    server_budget_release(in->budget, cost, 1);
    pthread_mutex_unlock(&in->mu);
    unref(in);
}

/* Called under mu, before allocating payload storage: the channel's slot,
 * else the slot a new channel would take (the top of the free stack). Empty
 * slots return to that stack only after the last reserved or detached
 * buffer releases them. */
static uint32_t channel_slot(ServerInbox *in, const ServerTag *t) {
    for (uint32_t i = channel_hash(in, t); in->index[i]; i = (i+1) & in->index_mask)
        if (channel_matches(&in->channels[in->index[i]-1], t)) return in->index[i]-1;
    return in->free_count ? in->free_slots[in->free_count-1] : UINT32_MAX;
}

static ServerResult reserve_message(ServerProducer *p, const ServerTag *t, size_t length, int klass, ServerMessage **out);
ServerResult server_message_reserve(ServerProducer *p, const ServerTag *t, size_t length, ServerMessage **out) {
    return reserve_message(p, t, length, p ? p->in->limits.budget_class : SERVER_BUDGET_DATA, out);
}
ServerResult server_message_reserve_class(ServerProducer *p, const ServerTag *t, size_t length, int klass,
                                          ServerMessage **out) {
    if (klass != SERVER_BUDGET_DATA && klass != SERVER_BUDGET_CONTROL) { if (out) *out = NULL; return SERVER_INVALID; }
    return reserve_message(p, t, length, klass, out);
}
static ServerResult reserve_message(ServerProducer *p, const ServerTag *t, size_t length, int klass, ServerMessage **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!p || !t) return SERVER_INVALID;
    ServerInbox *in = p->in;
    size_t cost = server_message_cost(length);
    if (length > in->limits.max_payload || cost == SIZE_MAX || cost > in->limits.max_bytes) return SERVER_INVALID;
    pthread_mutex_lock(&in->mu);
    ServerResult r = admissible(in, t);
    uint32_t channel = UINT32_MAX;
    if (r == SERVER_OK && (in->stats.used_items == in->limits.max_items ||
        cost > in->limits.max_bytes - in->stats.used_bytes)) r = SERVER_FULL;
    if (r == SERVER_OK && in->limits.max_channels) {
        channel = channel_slot(in, t);
        if (channel == UINT32_MAX || in->channels[channel].items == in->limits.channel_items ||
            cost > in->limits.channel_bytes - in->channels[channel].bytes) {
            r = SERVER_FULL; in->stats.rejected_channel++;
        }
    }
    ServerBudgetClass budget_class = (ServerBudgetClass)klass;
    if (r == SERVER_FULL) server_budget_refused(in->budget, budget_class, cost);
    else if (r == SERVER_OK && server_budget_reserve(in->budget, budget_class, cost, 1) != SERVER_OK) {
        r = SERVER_FULL; in->stats.rejected_budget++;
    }
    if (r == SERVER_OK) {
        if (channel != UINT32_MAX) {
            Channel *c = &in->channels[channel];
            if (!c->items) {
                *c = (Channel){.key=t->channel, .generation=t->channel_generation,
                    .source_generation=t->source_generation, .target_generation=t->target_generation};
                assert(in->free_count && in->free_slots[in->free_count-1] == channel); in->free_count--;
                uint32_t i = channel_hash(in, t);
                while (in->index[i]) i = (i+1) & in->index_mask;
                in->index[i] = channel+1;
                in->stats.used_channels++;
                if (in->stats.used_channels > in->stats.peak_channels) in->stats.peak_channels = in->stats.used_channels;
            }
            c->items++; c->bytes += cost;
        }
        in->stats.used_items++;
        in->stats.used_bytes += cost;
        if (in->stats.used_items > in->stats.peak_items) in->stats.peak_items = in->stats.used_items;
        if (in->stats.used_bytes > in->stats.peak_bytes) in->stats.peak_bytes = in->stats.used_bytes;
        in->refs++;
        if (t->session_slot != SERVER_NO_SESSION) in->sessions[t->session_slot].held++;
    } else rejected(in, r);
    pthread_mutex_unlock(&in->mu);
    if (r != SERVER_OK) return r;
    ServerMessage *m = in->allocator.alloc(in->allocator.ctx, cost);
    if (!m) {
        pthread_mutex_lock(&in->mu);
        rejected(in, SERVER_NOMEM);
        pthread_mutex_unlock(&in->mu);
        uncharge(in, t, channel, cost);
        return SERVER_NOMEM;
    }
    m->next = NULL;
    m->in = in;
    m->tag = *t;
    m->length = length;
    m->channel_slot = channel;
    m->state = MESSAGE_RESERVED;
    *out = m;
    return SERVER_OK;
}

static void message_free(ServerMessage *m) {
    ServerInbox *in = m->in;
    ServerTag t = m->tag;
    uint32_t channel = m->channel_slot;
    size_t cost = server_message_cost(m->length);
    in->allocator.free(in->allocator.ctx, m, cost);
    /* Return credit only AFTER memory is actually released. */
    uncharge(in, &t, channel, cost);
}

void *server_message_buffer(ServerMessage *m) {
    assert(m->state == MESSAGE_RESERVED);
    return m->data;
}

static void ready_push(ServerInbox *in, uint32_t slot) {
    in->channels[slot].next_ready = UINT32_MAX;
    if (in->ready_tail == UINT32_MAX) in->ready_head = slot;
    else in->channels[in->ready_tail].next_ready = slot;
    in->ready_tail = slot;
}

ServerResult server_message_publish(ServerMessage *m) {
    assert(m->state == MESSAGE_RESERVED);
    ServerInbox *in = m->in;
    pthread_mutex_lock(&in->mu);
    ServerResult r = admissible(in, &m->tag);
    if (r == SERVER_OK) {
        m->state = MESSAGE_QUEUED;
        ServerMessage **head = &in->head, **tail = &in->tail;
        if (m->channel_slot != UINT32_MAX) {
            Channel *c = &in->channels[m->channel_slot]; head = &c->head; tail = &c->tail;
        }
        if (*tail) (*tail)->next = m;
        else {
            *head = m;
            if (m->channel_slot != UINT32_MAX) ready_push(in, m->channel_slot); /* the channel had no frame */
        }
        *tail = m;
        in->stats.queued++;
        in->stats.published++;
        wake_locked(in);
    } else rejected(in, r);
    pthread_mutex_unlock(&in->mu);
    if (r != SERVER_OK) message_free(m);
    return r;
}

void server_message_cancel(ServerMessage *m) {
    if (!m) return;
    assert(m->state == MESSAGE_RESERVED);
    message_free(m);
}

ServerResult server_inbox_post(ServerProducer *p, const ServerTag *t, const void *data, size_t length) {
    if (length && !data) return SERVER_INVALID;
    ServerMessage *m;
    ServerResult r = server_message_reserve(p, t, length, &m);
    if (r != SERVER_OK) return r;
    if (length) memcpy(m->data, data, length);
    return server_message_publish(m);
}

ServerMessage *server_inbox_take(ServerInbox *in, size_t max_items, size_t max_bytes) {
    if (!max_items || !max_bytes) return NULL;
    pthread_mutex_lock(&in->mu);
    if (in->limits.max_channels) {
        ServerMessage *head = NULL, *tail = NULL;
        size_t count = 0, bytes = 0;
        while (in->stats.queued && count < max_items) {
            uint32_t slot = in->ready_head; assert(slot != UINT32_MAX);
            Channel *c = &in->channels[slot]; ServerMessage *m = c->head;
            size_t cost = server_message_cost(m->length);
            if (count && (bytes >= max_bytes || cost > max_bytes-bytes)) break;
            c->head = m->next; if (!c->head) c->tail = NULL;
            m->next = NULL; m->state = MESSAGE_TAKEN;
            if (tail) tail->next = m; else head = m;
            tail = m; count++; bytes += cost; in->stats.queued--;
            in->ready_head = c->next_ready; if (in->ready_head == UINT32_MAX) in->ready_tail = UINT32_MAX;
            if (c->head) ready_push(in, slot);
        }
        pthread_mutex_unlock(&in->mu); return head;
    }
    ServerMessage *head = in->head, *last = NULL, *m = head;
    size_t count = 0, bytes = 0;
    while (m && count < max_items) {
        size_t cost = server_message_cost(m->length);
        if (count && (bytes >= max_bytes || cost > max_bytes - bytes)) break;
        bytes += cost;   /* total <= the already-checked inbox byte budget */
        count++;
        m->state = MESSAGE_TAKEN;
        last = m;
        m = m->next;
    }
    if (last) last->next = NULL;
    in->head = m;
    if (!m) in->tail = NULL;
    in->stats.queued -= count;
    pthread_mutex_unlock(&in->mu);
    return head;
}

ServerMessage *server_message_next(const ServerMessage *m) { return m->next; }
void server_message_chain(ServerMessage *m, ServerMessage *next) {
    assert(m->state == MESSAGE_TAKEN);
    m->next = next;
}
const ServerTag *server_message_tag(const ServerMessage *m) { return &m->tag; }
const void *server_message_data(const ServerMessage *m) { return m->data; }
size_t server_message_length(const ServerMessage *m) { return m->length; }
uint64_t server_message_generation(const ServerMessage *m) { return m->in->limits.generation; }
void server_message_release(ServerMessage *m) {
    if (!m) return;
    assert(m->state == MESSAGE_TAKEN);
    message_free(m);
}

ServerResult server_inbox_session_open(ServerInbox *in, uint32_t slot, uint64_t generation) {
    if (slot >= in->limits.max_sessions || !generation) return SERVER_INVALID;
    pthread_mutex_lock(&in->mu);
    Session *s = &in->sessions[slot];
    ServerResult r = SERVER_OK;
    if (in->stats.closed) r = SERVER_CLOSED;
    else if (generation <= s->generation) r = SERVER_STALE;
    else if (s->state == SESSION_LIVE || s->pending || s->held) r = SERVER_BUSY;
    if (r == SERVER_OK) { s->generation = generation; s->state = SESSION_LIVE; s->reason = 0; }
    pthread_mutex_unlock(&in->mu);
    return r;
}

ServerResult server_producer_terminal(ServerProducer *p, uint32_t slot, uint64_t generation, int32_t reason) {
    return server_inbox_session_end(p->in, slot, generation, reason);
}

ServerResult server_inbox_session_end(ServerInbox *in, uint32_t slot, uint64_t generation, int32_t reason) {
    if (slot >= in->limits.max_sessions || !generation) return SERVER_INVALID;
    pthread_mutex_lock(&in->mu);
    Session *s = &in->sessions[slot];
    ServerResult r = SERVER_OK;
    if (in->stats.closed) r = SERVER_CLOSED;
    else if (s->state == SESSION_UNUSED || s->generation != generation) r = SERVER_STALE;
    else if (s->state == SESSION_LIVE) {
        s->state = SESSION_DOWN;
        s->pending = true;
        s->reason = reason;
        in->stats.pending_terminals++;
        wake_locked(in);
    }
    pthread_mutex_unlock(&in->mu);
    return r;
}

bool server_inbox_terminal_take(ServerInbox *in, ServerTerminal *out) {
    if (!out) return false;
    pthread_mutex_lock(&in->mu);
    if (!in->stats.pending_terminals) { pthread_mutex_unlock(&in->mu); return false; }
    for (uint32_t n = 0; n < in->limits.max_sessions; n++) {
        uint32_t i = in->terminal_cursor++;
        if (in->terminal_cursor == in->limits.max_sessions) in->terminal_cursor = 0;
        Session *s = &in->sessions[i];
        if (!s->pending) continue;
        *out = (ServerTerminal){ i, s->generation, s->reason };
        s->pending = false;
        in->stats.pending_terminals--;
        pthread_mutex_unlock(&in->mu);
        return true;
    }
    abort();   /* pending_terminals and slot flags changed under the same lock */
}

bool server_message_current(const ServerMessage *m) {
    ServerInbox *in = m->in;
    pthread_mutex_lock(&in->mu);
    bool ok = admissible(in, &m->tag) == SERVER_OK;
    pthread_mutex_unlock(&in->mu);
    return ok;
}

size_t server_inbox_session_held(ServerInbox *in, uint32_t slot, uint64_t generation) {
    pthread_mutex_lock(&in->mu);
    size_t held = slot < in->limits.max_sessions && in->sessions[slot].generation == generation ?
        in->sessions[slot].held : SIZE_MAX;
    pthread_mutex_unlock(&in->mu);
    return held;
}

void server_inbox_close(ServerInbox *in, int32_t reason) {
    pthread_mutex_lock(&in->mu);
    if (!in->stats.closed) {
        in->stats.closed = true;
        in->stats.close_reason = reason;
        wake_locked(in);
    }
    pthread_mutex_unlock(&in->mu);
}

void server_inbox_free(ServerInbox *in) {
    if (!in) return;
    server_inbox_close(in, 0);
    ServerMessage *m = server_inbox_take(in, SIZE_MAX, SIZE_MAX);
    while (m) {
        ServerMessage *next = m->next;
        pthread_mutex_lock(&in->mu);
        in->stats.discarded++;
        pthread_mutex_unlock(&in->mu);
        server_message_release(m);
        m = next;
    }
    unref(in);
}

void server_inbox_stats(ServerInbox *in, ServerInboxStats *out) {
    pthread_mutex_lock(&in->mu);
    *out = in->stats;
    pthread_mutex_unlock(&in->mu);
}

void server_inbox_wake(ServerInbox *in) {
    pthread_mutex_lock(&in->mu);
    wake_locked(in);
    pthread_mutex_unlock(&in->mu);
}

void server_inbox_ack(ServerInbox *in) {
    pthread_mutex_lock(&in->mu);
    /* Only wake_locked writes, one byte per latch: the pipe holds a byte
     * exactly while latched. Skip the syscall otherwise, and stop at the
     * first short read (owners ack on every pass, often with nothing). */
    if (in->latched) {
        char buf[64];
        ssize_t n;
        do { n = read(in->pipe[0], buf, sizeof buf); } while (n == (ssize_t)sizeof buf || (n < 0 && errno == EINTR));
        if (!n || (n < 0 && errno != EAGAIN)) abort();
        in->latched = false;
    }
    in->self_wake = false;
    if (in->stats.queued || in->stats.pending_terminals || in->stats.closed) wake_locked(in);
    pthread_mutex_unlock(&in->mu);
}

int server_inbox_fd(const ServerInbox *in) { return in->pipe[0]; }
ServerBudget *server_inbox_budget(ServerInbox *in) { return in ? in->budget : NULL; }

static uint64_t monotonic_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

void server_inbox_bind(ServerInbox *in) {
    pthread_mutex_lock(&in->mu);
    in->consumer = pthread_self(); in->bound = true;
    pthread_mutex_unlock(&in->mu);
}

bool server_inbox_ready(ServerInbox *in) {
    pthread_mutex_lock(&in->mu);
    bool ready = in->self_wake || in->stats.queued || in->stats.pending_terminals || in->stats.closed;
    pthread_mutex_unlock(&in->mu);
    return ready;
}

ServerResult server_inbox_wait(ServerInbox *in, int timeout_ms) {
    pthread_mutex_lock(&in->mu);
    bool self = in->self_wake;
    pthread_mutex_unlock(&in->mu);
    if (self) return SERVER_OK; /* a bound consumer's own wake has no pipe byte */
    struct pollfd p = { .fd = in->pipe[0], .events = POLLIN };
    uint64_t until = timeout_ms < 0 ? 0 : monotonic_ms() + (unsigned)timeout_ms;
    for (;;) {
        int rc = poll(&p, 1, timeout_ms);
        if (rc > 0) return (p.revents & POLLIN) ? SERVER_OK : SERVER_IO;
        if (rc == 0) return SERVER_TIMEOUT;
        if (errno != EINTR) return SERVER_IO;
        if (timeout_ms >= 0) {
            uint64_t now = monotonic_ms();
            if (now >= until) return SERVER_TIMEOUT;
            timeout_ms = (int)(until - now);
        }
    }
}

int server_thread_signals_block(sigset_t *old) {
    sigset_t all;
    sigfillset(&all);
    static const int faults[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT,
#ifdef SIGTRAP
        SIGTRAP,
#endif
#ifdef SIGSYS
        SIGSYS,
#endif
    };
    for (unsigned i = 0; i < sizeof faults / sizeof *faults; i++) sigdelset(&all, faults[i]);
    return pthread_sigmask(SIG_BLOCK, &all, old);
}
int server_thread_create(pthread_t *thread, void *(*run)(void *), void *arg) {
    sigset_t old;
    int err = server_thread_signals_block(&old);
    if (err) return err;
    err = pthread_create(thread, NULL, run, arg);
    int restore = pthread_sigmask(SIG_SETMASK, &old, NULL);
    return err ? err : restore;
}
