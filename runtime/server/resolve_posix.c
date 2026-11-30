#define _POSIX_C_SOURCE 200809L
#include "resolve.h"
#include "../vm/actor.h"
#include "../vm/heap.h"
#include "../vm/bytes.h"
#include "../vm/msg.h"
#include "../vm/opcodes.h"
#include "../vm/port_names.h"
#include "../embed/inbox.h"
#include "../include/gogo_errors.h"
#include <netdb.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* ---- pool side: host memory only ---- */

static int system_resolve(const char *name, uint32_t *ipv4, size_t cap, size_t *count) {
    struct addrinfo hints, *list = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(name, NULL, &hints, &list);
    if (rc) {
        switch (rc) {
        case EAI_NONAME:
#if defined(EAI_NODATA) && EAI_NODATA != EAI_NONAME
        case EAI_NODATA:
#endif
            return GOGO_E_NOTFOUND;
        case EAI_AGAIN: return GOGO_E_TIMEOUT;
        case EAI_MEMORY: return GOGO_E_NOMEMORY;
        default: return GOGO_E_IO;
        }
    }
    size_t n = 0;
    for (const struct addrinfo *a = list; a && n < cap; a = a->ai_next) {
        if (a->ai_family != AF_INET || a->ai_addrlen < sizeof(struct sockaddr_in)) continue;
        const struct sockaddr_in *in = (const struct sockaddr_in *)(const void *)a->ai_addr;
        uint32_t ip = ntohl(in->sin_addr.s_addr);
        bool seen = false;
        for (size_t i = 0; i < n; i++) seen |= ipv4[i] == ip;
        if (!seen) ipv4[n++] = ip;
    }
    freeaddrinfo(list);
    *count = n;
    return 0;
}

int server_resolve_op(void *ctx, const ServerBlockingWork *w, size_t *output_length) {
    const ServerResolveHook *hook = ctx;
    char name[SERVER_RESOLVE_NAME_MAX + 1];
    if (!w->input_length || w->input_length > SERVER_RESOLVE_NAME_MAX) return GOGO_E_BADARG;
    memcpy(name, w->input, w->input_length);
    name[w->input_length] = 0;
    uint32_t ips[SERVER_RESOLVE_ADDRESSES];
    size_t cap = w->output_capacity / 4u, count = 0;
    if (cap > SERVER_RESOLVE_ADDRESSES) cap = SERVER_RESOLVE_ADDRESSES;
    int code = hook && hook->fn ? hook->fn(hook->ctx, name, ips, cap, &count) : system_resolve(name, ips, cap, &count);
    if (code) return code;
    if (!count) return GOGO_E_NOTFOUND;
    if (count > cap) count = cap;
    uint8_t *out = w->output;
    for (size_t i = 0; i < count; i++) {
        out[4*i] = (uint8_t)(ips[i] >> 24); out[4*i+1] = (uint8_t)(ips[i] >> 16);
        out[4*i+2] = (uint8_t)(ips[i] >> 8); out[4*i+3] = (uint8_t)ips[i];
    }
    *output_length = count * 4u;
    return 0;
}

/* ---- owner side: runs only on the VM's worker thread ---- */

typedef struct Slot {
    uint64_t task, deadline; /* deadline in vm_now ms */
    PortGeneration generation;
    uint32_t index;
    bool used;
} Slot;
typedef struct Endpoint {
    ServerBlockingClient *client;
    uint32_t count, used;
    Slot slots[];
} Endpoint;

static bool source_pending(const Vm *vm, void *ctx);
static void source_drain(Vm *vm, void *ctx, uint64_t now);
static bool source_live(const Vm *vm, void *ctx) { (void)vm; return ((const Endpoint *)ctx)->used != 0; }
static bool source_deadline(const Vm *vm, void *ctx, uint64_t *deadline);
static const PortSource resolve_source = { .pending = source_pending, .drain = source_drain,
    .any_live = source_live, .next_deadline = source_deadline };

static Endpoint *endpoint(const Vm *vm) {
    for (uint32_t i = 0; i < GOGO_MAX_SOURCES && vm->sources[i].s; i++)
        if (vm->sources[i].s == &resolve_source) return vm->sources[i].ctx;
    return NULL;
}

bool server_resolve_attach(Vm *vm, ServerBlockingClient *client, uint32_t slots) {
    if (!client || !slots || endpoint(vm)) { server_blocking_client_close(client); return false; }
    Endpoint *e = calloc(1, sizeof *e + (size_t)slots * sizeof(Slot));
    if (!e) { server_blocking_client_close(client); return false; }
    e->client = client; e->count = slots;
    if (!port_add_source(vm, &resolve_source, e)) { server_blocking_client_close(client); free(e); return false; }
    return true;
}
void server_resolve_detach(Vm *vm) {
    Endpoint *e = endpoint(vm);
    if (!e) return;
    port_remove_source(vm, &resolve_source);
    server_blocking_client_close(e->client); /* any request still in flight is dropped */
    free(e);
}

/* port.Post{From: the port, Kind: code, Data} to the owner. A post over
 * the owner's quota is dropped (the library then reports Timeout). */
static void answer(Vm *vm, Port *p, int32_t code, const uint8_t *data, uint32_t length) {
    Actor *owner = port_owner(vm, p);
    if (!owner) return;
    (void)embed_enqueue_post(vm, owner, embed_post_msg(vm, p->id, code, data, length, T_NIL));
}
static void slot_free(Endpoint *e, Port *p, uint32_t slot) {
    e->slots[slot].used = false; e->used--;
    if (p) p->state[0] = 0;
}

static int resolve_open(Vm *vm, const Actor *owner, Port *p, uint16_t index, term cfg) {
    (void)index;
    if (!endpoint(vm)) return GOGO_E_UNSUPPORTED;
    const uint32_t *o = obj_of(vm, owner, cfg);
    if (!o || hdr_kind(o[0]) != K_STRUCT || o[1] != TYPE_HOST || hdr_words(o[0]) != 4 ||
        o[2] != term_from_int(0) || o[3] != T_EMPTYBYTES) return GOGO_E_BADARG;
    p->state[0] = 0;
    return 0;
}

static void resolve_command(Vm *vm, const Actor *from, Port *p, term msg) {
    Endpoint *e = endpoint(vm);
    if (!e || from->id != p->owner) return;
    const uint32_t *o = obj_of(vm, from, msg);
    int32_t timeout;
    const uint8_t *name;
    uint32_t length;
    if (!o || hdr_kind(o[0]) != K_STRUCT || o[1] != TYPE_POST || hdr_words(o[0]) != 5u ||
        !int_val(vm, from, o[3], &timeout) || !bytes_view(vm, from, o[4], &name, &length) ||
        timeout < 1 || timeout > 60000 || !length || length > SERVER_RESOLVE_NAME_MAX || memchr(name, 0, length)) {
        answer(vm, p, GOGO_E_BADARG, NULL, 0); return;
    }
    if (p->state[0]) { answer(vm, p, GOGO_E_BUSY, NULL, 0); return; }
    uint32_t slot = 0;
    while (slot < e->count && e->slots[slot].used) slot++;
    if (slot == e->count) { answer(vm, p, GOGO_E_BUSY, NULL, 0); return; }
    uint64_t id;
    ServerBlockingRefusal why;
    ServerResult r = server_blocking_submit(e->client, SERVER_RESOLVE_OP, name, length, SERVER_RESOLVE_ADDRESSES * 4u,
                                            (uint32_t)timeout, slot, &id, &why);
    if (r != SERVER_OK) {
        /* The pool's own limits are transient contention: Busy. A refusal
         * by the process budget (or host allocation) is memory: NoMemory. */
        int code = r == SERVER_CLOSED ? GOGO_E_CLOSED :
            r == SERVER_NOMEM || why == SERVER_BLOCKING_BUDGET ? GOGO_E_NOMEMORY :
            r == SERVER_INVALID ? GOGO_E_BADARG : GOGO_E_BUSY; /* FULL (queue, bytes) or BUSY (domain) */
        answer(vm, p, code, NULL, 0); return;
    }
    e->slots[slot] = (Slot){ .task = id, .deadline = vm_now(vm) + (uint64_t)timeout,
        .generation = port_event_generation(vm, p), .index = port_index(vm, p), .used = true };
    e->used++;
    p->state[0] = slot + 1u;
}

static void resolve_close(Vm *vm, Port *p) {
    Endpoint *e = endpoint(vm);
    if (!e || !p->state[0]) return;
    uint32_t slot = p->state[0] - 1u;
    (void)server_blocking_cancel(e->client, e->slots[slot].task); /* never delivered afterwards */
    slot_free(e, p, slot);
}
static bool resolve_live(const Vm *vm, const Port *p) { (void)vm; return p->state[0] != 0; }

/* The port a slot was submitted for, if it is still that exact port. */
static Port *slot_port(Vm *vm, const Slot *s, uint32_t slot) {
    if (s->index >= vm->port_n) return NULL;
    Port *p = port_at(vm, s->index);
    return p->drv == &server_resolve_driver && port_event_generation(vm, p) == s->generation &&
        p->state[0] == slot + 1u ? p : NULL;
}

static bool source_pending(const Vm *vm, void *ctx) {
    Endpoint *e = ctx;
    if (server_blocking_ready(e->client)) return true;
    uint64_t deadline;
    return source_deadline(vm, ctx, &deadline) && deadline <= vm_now(vm);
}
static bool source_deadline(const Vm *vm, void *ctx, uint64_t *deadline) {
    (void)vm;
    const Endpoint *e = ctx;
    bool any = false;
    for (uint32_t i = 0; i < e->count && e->used; i++) {
        if (!e->slots[i].used) continue;
        if (!any || e->slots[i].deadline < *deadline) *deadline = e->slots[i].deadline;
        any = true;
    }
    return any;
}
static void source_drain(Vm *vm, void *ctx, uint64_t now) {
    Endpoint *e = ctx;
    /* pending and drain read the same clock (vm_now), later here than in
     * pending, so a deadline pending saw due is always expired below. */
    (void)now;
    now = vm_now(vm);
    ServerBlockingTask *t;
    while ((t = server_blocking_take(e->client))) {
        uint64_t slot = server_blocking_task_cookie(t);
        Slot *s = slot < e->count ? &e->slots[slot] : NULL;
        if (s && s->used && s->task == server_blocking_task_id(t)) {
            Port *p = slot_port(vm, s, (uint32_t)slot);
            slot_free(e, p, (uint32_t)slot);
            if (p) {
                ServerResult r = server_blocking_task_result(t);
                size_t length = 0;
                const uint8_t *data = server_blocking_task_output(t, &length);
                int32_t code = r == SERVER_TIMEOUT ? GOGO_E_TIMEOUT : r == SERVER_CLOSED ? GOGO_E_CLOSED :
                    server_blocking_task_code(t);
                if (code) length = 0;
                answer(vm, p, code, data, (uint32_t)length);
            }
        }
        server_blocking_release(t);
    }
    for (uint32_t i = 0; i < e->count && e->used; i++) {
        Slot *s = &e->slots[i];
        if (!s->used || s->deadline > now) continue;
        (void)server_blocking_cancel(e->client, s->task);
        Port *p = slot_port(vm, s, i);
        slot_free(e, p, i);
        if (p) answer(vm, p, GOGO_E_TIMEOUT, NULL, 0);
    }
}

const PortDriver server_resolve_driver = { .name = PORT_NAME_RESOLVE, .cfg_type = TYPE_HOST,
    .open_term = resolve_open, .command_term = resolve_command, .close = resolve_close, .can_event = resolve_live };
