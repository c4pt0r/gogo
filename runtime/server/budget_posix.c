#define _POSIX_C_SOURCE 200809L
#include "budget.h"
#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One tree mutex guards membership and the last-refusal record only.
 * Counters are atomics: reserve/release never block and may run under the
 * caller's inbox/reactor lock (the tree mutex is a leaf lock). */
typedef struct Tree {
    pthread_mutex_t mu;
    ServerBudget **nodes;
    uint32_t count, capacity;
    ServerBudgetRefusal last;
} Tree;

struct ServerBudget {
    Tree *tree;
    ServerBudget *parent;
    char name[SERVER_BUDGET_NAME];
    ServerBudgetLimits limits;
    size_t used_bytes, used_items, peak_bytes, peak_items;
    uint64_t refused[2];
};

#define LOAD(p) __atomic_load_n((p), __ATOMIC_RELAXED)

static bool limits_valid(const ServerBudgetLimits *l) {
    if (l->bytes == SERVER_BUDGET_UNLIMITED ? l->control_bytes != 0 : (l->control_bytes && l->control_bytes >= l->bytes))
        return false;
    if (l->items == SERVER_BUDGET_UNLIMITED ? l->control_items != 0 : (l->control_items && l->control_items >= l->items))
        return false;
    return true;
}

ServerResult server_budget_new(ServerBudget *parent, const char *name, const ServerBudgetLimits *limits,
                               ServerBudget **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!name || !*name || !limits || !limits_valid(limits)) return SERVER_INVALID;
    ServerBudget *b = calloc(1, sizeof *b);
    if (!b) return SERVER_NOMEM;
    size_t n = strlen(name);
    if (n >= SERVER_BUDGET_NAME) n = SERVER_BUDGET_NAME-1;
    memcpy(b->name, name, n);
    b->limits = *limits;
    b->parent = parent;
    Tree *t;
    if (parent) t = parent->tree;
    else {
        t = calloc(1, sizeof *t);
        if (!t) { free(b); return SERVER_NOMEM; }
        if (pthread_mutex_init(&t->mu, NULL)) { free(t); free(b); return SERVER_NOMEM; }
    }
    b->tree = t;
    pthread_mutex_lock(&t->mu);
    ServerResult r = SERVER_OK;
    if (t->count == t->capacity) {
        uint32_t capacity = t->capacity ? t->capacity*2 : 16;
        ServerBudget **nodes = capacity > t->capacity ? realloc(t->nodes, capacity*sizeof *nodes) : NULL;
        if (nodes) { t->nodes = nodes; t->capacity = capacity; }
        else r = SERVER_NOMEM;
    }
    if (r == SERVER_OK) t->nodes[t->count++] = b;
    pthread_mutex_unlock(&t->mu);
    if (r != SERVER_OK) {
        if (!parent) { pthread_mutex_destroy(&t->mu); free(t->nodes); free(t); }
        free(b);
        return r;
    }
    *out = b;
    return SERVER_OK;
}

void server_budget_free(ServerBudget *b) {
    if (!b) return;
    /* A leaked charge or a live child is an accounting bug: fail loudly. */
    if (LOAD(&b->used_bytes) || LOAD(&b->used_items)) {
        fprintf(stderr, "gogo: budget %s freed with %zu bytes/%zu items charged\n",
            b->name, LOAD(&b->used_bytes), LOAD(&b->used_items));
        abort();
    }
    Tree *t = b->tree;
    pthread_mutex_lock(&t->mu);
    uint32_t i = 0;
    while (i < t->count && t->nodes[i] != b) i++;
    if (i == t->count) abort();
    for (uint32_t j = 0; j < t->count; j++) if (t->nodes[j]->parent == b) abort();
    memmove(&t->nodes[i], &t->nodes[i+1], (t->count-i-1)*sizeof *t->nodes);
    t->count--;
    bool last = !t->count;
    pthread_mutex_unlock(&t->mu);
    if (last) {
        assert(!b->parent);
        pthread_mutex_destroy(&t->mu);
        free(t->nodes); free(t);
    }
    free(b);
}

static void raise_peak(size_t *peak, size_t value) {
    size_t seen = LOAD(peak);
    while (value > seen && !__atomic_compare_exchange_n(peak, &seen, value, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static bool add(size_t *used, size_t *peak, size_t limit, size_t amount) {
    if (!amount) return true;
    size_t seen = LOAD(used);
    do {
        if (seen > limit || amount > limit-seen) return false;
    } while (!__atomic_compare_exchange_n(used, &seen, seen+amount, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    raise_peak(peak, seen+amount);
    return true;
}

static void sub(size_t *used, size_t amount) {
    if (!amount) return;
    size_t before = __atomic_fetch_sub(used, amount, __ATOMIC_ACQ_REL);
    if (before < amount) abort(); /* released more than was reserved */
}

static size_t usable(size_t limit, size_t control, ServerBudgetClass k) {
    return limit == SERVER_BUDGET_UNLIMITED || k == SERVER_BUDGET_CONTROL ? limit : limit-control;
}

static bool charge(ServerBudget *b, ServerBudgetClass k, size_t bytes, size_t items) {
    if (!add(&b->used_bytes, &b->peak_bytes, usable(b->limits.bytes, b->limits.control_bytes, k), bytes)) return false;
    if (!add(&b->used_items, &b->peak_items, usable(b->limits.items, b->limits.control_items, k), items)) {
        sub(&b->used_bytes, bytes);
        return false;
    }
    return true;
}

void server_budget_refused(ServerBudget *b, ServerBudgetClass k, size_t bytes) {
    if (!b) return;
    __atomic_fetch_add(&b->refused[k == SERVER_BUDGET_CONTROL], 1, __ATOMIC_RELAXED);
    Tree *t = b->tree;
    pthread_mutex_lock(&t->mu);
    memcpy(t->last.node, b->name, sizeof t->last.node);
    t->last.budget_class = k;
    t->last.bytes = bytes;
    t->last.serial++;
    pthread_mutex_unlock(&t->mu);
}

ServerResult server_budget_reserve(ServerBudget *b, ServerBudgetClass k, size_t bytes, size_t items) {
    if (!b || (!bytes && !items)) return SERVER_OK;
    for (ServerBudget *n = b; n; n = n->parent) {
        if (charge(n, k, bytes, items)) continue;
        for (ServerBudget *u = b; u != n; u = u->parent) { sub(&u->used_items, items); sub(&u->used_bytes, bytes); }
        server_budget_refused(n, k, bytes);
        return SERVER_FULL;
    }
    return SERVER_OK;
}

void server_budget_release(ServerBudget *b, size_t bytes, size_t items) {
    for (ServerBudget *n = b; n; n = n->parent) { sub(&n->used_items, items); sub(&n->used_bytes, bytes); }
}

static void snapshot(ServerBudget *b, ServerBudgetStats *out) {
    memset(out, 0, sizeof *out);
    memcpy(out->name, b->name, sizeof out->name);
    if (b->parent) memcpy(out->parent, b->parent->name, sizeof out->parent);
    out->limits = b->limits;
    out->used_bytes = LOAD(&b->used_bytes); out->used_items = LOAD(&b->used_items);
    out->peak_bytes = LOAD(&b->peak_bytes); out->peak_items = LOAD(&b->peak_items);
    out->refused_data = LOAD(&b->refused[0]); out->refused_control = LOAD(&b->refused[1]);
}

void server_budget_stats(ServerBudget *b, ServerBudgetStats *out) { snapshot(b, out); }
ServerBudget *server_budget_parent(ServerBudget *b) { return b ? b->parent : NULL; }

bool server_budget_next(ServerBudget *any, uint32_t *cursor, ServerBudgetStats *out) {
    if (!any || !cursor || !out) return false;
    Tree *t = any->tree;
    pthread_mutex_lock(&t->mu);
    bool found = *cursor < t->count;
    if (found) snapshot(t->nodes[(*cursor)++], out);
    pthread_mutex_unlock(&t->mu);
    return found;
}

bool server_budget_last_refusal(ServerBudget *any, ServerBudgetRefusal *out) {
    if (!any || !out) return false;
    Tree *t = any->tree;
    pthread_mutex_lock(&t->mu);
    *out = t->last;
    pthread_mutex_unlock(&t->mu);
    return out->serial != 0;
}

const char *server_budget_class_name(ServerBudgetClass k) { return k == SERVER_BUDGET_CONTROL ? "control" : "data"; }

/* ---- configuration ---- */

void server_budget_config_defaults(ServerBudgetConfig *c) {
    *c = (ServerBudgetConfig){
        .process_bytes = SERVER_BUDGET_UNLIMITED, .process_control_bytes = SERVER_BUDGET_UNLIMITED,
        .domain_rx_items = 256, .domain_rx_bytes = 2u*1024u*1024u,
        .bridge_tx_items = 256, .bridge_tx_bytes = 2u*1024u*1024u,
        .channel_items = 64, .channel_bytes = 256u*1024u,
        .net_rx_items = 4096, .net_rx_bytes = 16u*1024u*1024u,
        .net_tx_items = 8192, .net_tx_bytes = 32u*1024u*1024u,
        .connection_tx_bytes = server_message_cost(256u*1024u),
        .tls_connection_bytes = 64u*1024u,
        .max_calls = 1024, .max_watches = 4096 };
}

/* special: the word that stands for SIZE_MAX, if the key has one. */
typedef struct Key { const char *name; size_t offset; const char *special; bool count; } Key;
#define KEY(n, f, u, c) { n, offsetof(ServerBudgetConfig, f), u, c }
static const Key keys[] = {
    KEY("process-bytes", process_bytes, "unlimited", false),
    KEY("process-control-bytes", process_control_bytes, "auto", false),
    KEY("total-bytes", total_bytes, NULL, false),
    KEY("domain-rx-items", domain_rx_items, NULL, true),
    KEY("domain-rx-bytes", domain_rx_bytes, NULL, false),
    KEY("bridge-tx-items", bridge_tx_items, NULL, true),
    KEY("bridge-tx-bytes", bridge_tx_bytes, NULL, false),
    KEY("channel-items", channel_items, NULL, true),
    KEY("channel-bytes", channel_bytes, NULL, false),
    KEY("net-rx-items", net_rx_items, NULL, true),
    KEY("net-rx-bytes", net_rx_bytes, NULL, false),
    KEY("net-tx-items", net_tx_items, NULL, true),
    KEY("net-tx-bytes", net_tx_bytes, NULL, false),
    KEY("connection-tx-bytes", connection_tx_bytes, NULL, false),
    KEY("tls-connection-bytes", tls_connection_bytes, NULL, false),
    KEY("max-calls", max_calls, NULL, true),
    KEY("max-watches", max_watches, NULL, true),
};
#undef KEY
enum { BYTES_MAX_SHIFT = 40, ITEMS_MAX = 1u << 20 };

static bool parse_value(const char *s, const Key *k, size_t *out) {
    if (k->special && !strcmp(s, k->special)) { *out = SERVER_BUDGET_UNLIMITED; return true; }
    if (*s < '0' || *s > '9') return false;
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        if (v > (UINT64_MAX-9)/10) return false;
        v = v*10+(uint64_t)(*s-'0');
    }
    unsigned shift = 0;
    if (*s && !k->count) {
        if (*s == 'k' || *s == 'K') shift = 10;
        else if (*s == 'm' || *s == 'M') shift = 20;
        else if (*s == 'g' || *s == 'G') shift = 30;
        else return false;
        s++;
    }
    if (*s || v > ((uint64_t)1 << BYTES_MAX_SHIFT) >> shift) return false;
    v <<= shift;
    if (k->count ? v > ITEMS_MAX : v > (uint64_t)1 << BYTES_MAX_SHIFT) return false;
    if (v > SIZE_MAX) return false;
    *out = (size_t)v;
    return true;
}

ServerResult server_budget_config_set(ServerBudgetConfig *c, const char *item, const char **field) {
    if (field) *field = "limit";
    if (!c || !item) return SERVER_INVALID;
    const char *eq = strchr(item, '=');
    if (!eq) return SERVER_INVALID;
    for (size_t i = 0; i < sizeof keys/sizeof *keys; i++) {
        size_t n = strlen(keys[i].name);
        if ((size_t)(eq-item) != n || memcmp(item, keys[i].name, n)) continue;
        if (field) *field = keys[i].name;
        size_t value;
        if (!parse_value(eq+1, &keys[i], &value)) return SERVER_INVALID;
        *(size_t *)(void *)((char *)c+keys[i].offset) = value;
        return SERVER_OK;
    }
    return SERVER_INVALID;
}

size_t server_budget_config_format(const ServerBudgetConfig *c, char *out, size_t size) {
    size_t used = 0;
    for (size_t i = 0; i < sizeof keys/sizeof *keys; i++) {
        size_t v = *(const size_t *)(const void *)((const char *)c+keys[i].offset);
        char line[96];
        int n = v == SERVER_BUDGET_UNLIMITED && keys[i].special ? snprintf(line, sizeof line, "%s=%s\n", keys[i].name, keys[i].special) :
            snprintf(line, sizeof line, "%s=%zu\n", keys[i].name, v);
        if (n > 0 && used+(size_t)n < size) memcpy(out+used, line, (size_t)n+1);
        used += n > 0 ? (size_t)n : 0;
    }
    if (size && used >= size) out[size-1] = 0;
    return used;
}

ServerBudgetLimits server_budget_config_process(const ServerBudgetConfig *c) {
    ServerBudgetLimits l = { .bytes = c->process_bytes, .items = SERVER_BUDGET_UNLIMITED };
    if (l.bytes != SERVER_BUDGET_UNLIMITED)
        l.control_bytes = c->process_control_bytes == SERVER_BUDGET_UNLIMITED ? l.bytes/8 : c->process_control_bytes;
    return l;
}

ServerResult server_budget_config_check(const ServerBudgetConfig *c, size_t frame, const char **field) {
#define BAD(name) do { if (field) *field = name; return SERVER_INVALID; } while (0)
    if (!c) BAD("limit");
    if (c->process_bytes != SERVER_BUDGET_UNLIMITED) {
        ServerBudgetLimits p = server_budget_config_process(c);
        if (p.control_bytes >= p.bytes) BAD("process-control-bytes");
        if (p.bytes-p.control_bytes < frame) BAD("process-bytes");
    } else if (c->process_control_bytes != SERVER_BUDGET_UNLIMITED) BAD("process-control-bytes");
    if (!c->domain_rx_items) BAD("domain-rx-items");
    if (c->domain_rx_bytes < frame) BAD("domain-rx-bytes");
    if (!c->bridge_tx_items) BAD("bridge-tx-items");
    if (c->bridge_tx_bytes < frame) BAD("bridge-tx-bytes");
    if (!c->channel_items || c->channel_items > c->domain_rx_items || c->channel_items > c->bridge_tx_items)
        BAD("channel-items");
    if (c->channel_bytes < frame || c->channel_bytes > c->domain_rx_bytes || c->channel_bytes > c->bridge_tx_bytes)
        BAD("channel-bytes");
    if (!c->net_rx_items) BAD("net-rx-items");
    /* Actor frames may not use the network RX's 1/8 control headroom. */
    if (c->net_rx_bytes-c->net_rx_bytes/8 < frame) BAD("net-rx-bytes");
    /* The transport keeps 1/8 of its TX for control traffic. */
    if (c->net_tx_items < 8) BAD("net-tx-items");
    if (c->net_tx_bytes-c->net_tx_bytes/8 < frame) BAD("net-tx-bytes");
    if (c->connection_tx_bytes-c->connection_tx_bytes/8 < frame || c->connection_tx_bytes > c->net_tx_bytes)
        BAD("connection-tx-bytes");
    if (!c->max_calls) BAD("max-calls");
    if (!c->max_watches) BAD("max-watches");
    return SERVER_OK;
#undef BAD
}
