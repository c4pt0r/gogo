/* The post inbox (inbox.h). */
#include "ports.h"
#include "heap.h"
#include "msg.h"
#include "names.h"
#include "opcodes.h"
#include "bytes.h"
#include "wide.h"
#include <string.h>

/* Named posts have zero From and may inline the whole public maximum.
 * Host-port posts use a Bytes handle above GOGO_BYTES_INLINE. */
typedef char post_fits_block[5u + 2u + 2u + (GOGO_POST_DATA_MAX + 3u) / 4u <= 0xFFFFu ? 1 : -1];
typedef char port_post_fits_block[5u + GOGO_WIDE_IDENTITY * WIDE_ID_WORDS + 2u + 2u +
                                 (GOGO_BYTES_INLINE + 3u) / 4u <= 0xFFFFu ? 1 : -1];

int inbox_push(Inbox *in, const gogo_host *h, void *hctx, const char *name, size_t name_len,
               InboxPort port, bool wide_port, int32_t kind, const void *data, size_t len) {
    size_t bytes = sizeof(InboxNode) + name_len + len;
    if (in->cap_bytes && bytes > in->cap_bytes) return GOGO_E2BIG;   /* never fits, not even an empty inbox */
    if (__atomic_fetch_add(&in->depth, 1, __ATOMIC_RELAXED) >= GOGO_POST_MAX) {
        __atomic_fetch_sub(&in->depth, 1, __ATOMIC_RELAXED);
        return GOGO_EFULL;
    }
    if (in->cap_bytes && __atomic_add_fetch(&in->bytes, bytes, __ATOMIC_RELAXED) > in->cap_bytes) {
        __atomic_fetch_sub(&in->bytes, bytes, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&in->depth, 1, __ATOMIC_RELAXED);
        return GOGO_EFULL;
    }
    InboxNode *n = h->alloc(hctx, bytes);
    if (!n) {
        if (in->cap_bytes) __atomic_fetch_sub(&in->bytes, bytes, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&in->depth, 1, __ATOMIC_RELAXED);
        return GOGO_ENOMEM;
    }
    n->bytes = bytes;
    n->kind = kind;
    n->port = port;
#if GOGO_WIDE_IDENTITY
    n->wide_port = wide_port;
#else
    (void)wide_port;
#endif
    n->name_len = (uint32_t)name_len;
    n->data_len = (uint32_t)len;
    memcpy(n->text, name, name_len);
    if (len) memcpy(n->text + name_len, data, len);
    InboxNode *old = __atomic_load_n(&in->head, __ATOMIC_RELAXED);
    do {
        n->next = old;
    } while (!__atomic_compare_exchange_n(&in->head, &old, n, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    return 0;
}

/* Takes every queued node, oldest first. */
static InboxNode *take(Inbox *in) {
    InboxNode *n = __atomic_exchange_n(&in->head, NULL, __ATOMIC_ACQUIRE), *r = NULL;
    int k = 0;
    size_t b = 0;
    while (n) {
        InboxNode *next = n->next;
        n->next = r;
        r = n;
        b += n->bytes;
        n = next;
        k++;
    }
    if (k) __atomic_fetch_sub(&in->depth, k, __ATOMIC_RELAXED);
    if (b && in->cap_bytes) __atomic_fetch_sub(&in->bytes, b, __ATOMIC_RELAXED);
    return r;
}

void inbox_clear(Inbox *in, const gogo_host *h, void *hctx) {
    for (InboxNode *n = take(in), *next; n; n = next) {
        next = n->next;
        in->dropped++;
        h->free(hctx, n, n->bytes);
    }
}

/* An int field: immediate, or a K_INT box at d[*at]. */
static term put_int(uint32_t *d, uint32_t *at, int32_t v) {
    if (term_int_fits(v)) return term_from_int(v);
    d[*at] = hdr_make(2, K_INT);
    d[*at + 1u] = (uint32_t)v;
    term t = term_from_ref(*at);
    *at += 2u;
    return t;
}

/* port.Post{From, Kind, Data} as one message block: the struct, the Kind
 * box if it needs one, then Data: the handle h (a reference of the block's
 * own), or else data inline as a K_BYTES (none when empty), which the
 * receiver gets as an ordinary Bytes on its heap. From is the sending
 * port's PID, T_ZEROPID for a gogo_post. NULL if memory is out. */
static Msg *post_msg(Vm *vm, term from, int32_t kind, const uint8_t *data, uint32_t len, term h) {
    bool in = h == T_NIL && len;
    uint64_t words = 5u + pid_msg_words(vm, from) + (term_int_fits(kind) ? 0u : 2u) +
                     (in ? 2u + ((uint64_t)len + 3u) / 4u : 0u);
    if (words > 0xFFFFu) return NULL;
    Msg *m = msg_new(vm, words);
    if (!m) return NULL;
    uint32_t *d = m->data, at = 5;
    d[0] = hdr_make(5, K_STRUCT);
    d[1] = TYPE_POST;
    if (!pid_msg_put(vm, d, &at, from, &d[2])) { msg_free(vm, m); return NULL; }
    d[3] = put_int(d, &at, kind);
    if (h != T_NIL) {
        d[4] = h;
        m->flags = MSG_HANDLES;
        bytes_msg_ref(vm, h);
    } else if (in) {
        uint32_t bw = 2u + (len + 3u) / 4u;
        d[at] = hdr_make(bw, K_BYTES);
        d[at + 1u] = len;
        d[at + bw - 1u] = 0;            /* padding */
        memcpy(&d[at + 2u], data, len);
        d[4] = term_from_ref(at);
    } else {
        d[4] = T_EMPTYBYTES;
    }
    return m;
}

Msg *embed_post_msg(Vm *vm, term from, int32_t kind, const uint8_t *data, uint32_t len, term h) {
    return post_msg(vm, from, kind, data, len, h);
}

Msg *embed_closed_msg(Vm *vm, term from) {
    Msg *m = msg_new(vm, 4u + pid_msg_words(vm, from));
    if (!m) return NULL;
    m->data[0] = hdr_make(4, K_STRUCT);
    m->data[1] = TYPE_CLOSED;
    uint32_t at = 4;
    if (!pid_msg_put(vm, m->data, &at, from, &m->data[2])) { msg_free(vm, m); return NULL; }
    m->data[3] = term_from_int(0);   /* the reason, set when it is sent */
    return m;
}

int embed_enqueue_post(Vm *vm, Actor *to, Msg *m) {
    if (!m) return GOGO_ENOMEM;
    /* Like a port event: never marks the receiver; once more after
     * collecting a waiting receiver's heap slack. */
    for (int k = 0; k < 2; k++) {
        if (msg_try_enqueue(vm, to, m)) return 0;
        if (k || !heap_reclaim_waiting(vm, to)) break;
    }
    msg_free(vm, m);
    return GOGO_EFULL;
}

/* Delivers one post; false if it was dropped. */
static bool deliver(EmbedPorts *g, const InboxNode *n) {
    const uint8_t *data = n->text + n->name_len;
#if GOGO_WIDE_IDENTITY
    if (n->wide_port) return embed_port_send64(g, n->port, n->kind, data, n->data_len) == 0;
#endif
    if (n->port) return embed_port_send(g, n->port, n->kind, data, n->data_len) == 0;
    term pid;
    if (!names_whereis(g->vm, n->text, n->name_len, &pid)) return false;
    Actor *to = actor_lookup(g->vm, pid);
    return to && embed_enqueue_post(g->vm, to, post_msg(g->vm, T_ZEROPID, n->kind, data, n->data_len, T_NIL)) == 0;
}

static bool src_pending(const Vm *vm, void *ctx) {
    (void)vm;
    EmbedPorts *g = ctx;
    return __atomic_load_n(&g->inbox.head, __ATOMIC_ACQUIRE) != NULL;
}

static void src_drain(Vm *vm, void *ctx, uint64_t now) {
    (void)vm;
    (void)now;
    EmbedPorts *g = ctx;
    for (InboxNode *n = take(&g->inbox), *next; n; n = next) {
        next = n->next;
        if (deliver(g, n)) g->inbox.delivered++;
        else g->inbox.dropped++;
        g->uh->free(g->uctx, n, n->bytes);
    }
}

void embed_inbox_drain(EmbedPorts *g) { src_drain(g->vm, g, 0); }

/* Live while a post is queued, or (libgogo: names_live) while posts are
 * open and some actor holds a name a post can reach. A board's inbox
 * keeps no VM alive by itself: an open board port does (its driver's
 * can_event), as the board's own drivers' ports do. */
static bool src_any_live(const Vm *vm, void *ctx) {
    const EmbedPorts *g = ctx;
    return src_pending(vm, ctx) || (g->names_live && vm->names != NULL && embed_state(g) == EMBED_LIVE);
}

const PortSource inbox_source = { src_pending, src_drain, src_any_live, NULL, NULL };
