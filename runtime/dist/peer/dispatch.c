#include "dispatch.h"
#if GOGO_WIDE_IDENTITY
#include "../../vm/msg.h"
#include "../../vm/signals.h"
#include <string.h>

typedef struct Route {
    PeerRouteSpec spec;
    uint8_t domain[PEER_DOMAIN_BYTES];
    uint64_t generation;
    bool active;
} Route;
typedef struct Pending {
    Actor *caller; /* owner-local; released hook clears before actor_free */
    Msg *failure;
    uint64_t actor, serial, generation;
    uint32_t route;
} Pending;
struct PeerDispatch {
    WideDispatch hooks; /* VmWide.dispatch points here for the VM lifetime */
    Vm *vm;
    PeerDomain self;
    PeerTransport transport;
    uint32_t nroutes, ncalls, pending;
    bool accepting;
    Route *routes;
    Pending *calls;
    uint64_t *exports; /* full incarnation indexed by native actor slot */
};
typedef struct Admission {
    PeerDispatch *dispatch;
    Route *route;
    uint64_t exports[PEER_TXN_MAX+1]; /* body identities plus Call.From */
    uint32_t count;
    bool active;
} Admission;
static uint64_t read64(const uint8_t *p) {
    uint64_t n = 0;
    for (unsigned i = 8; i; i--) n = n << 8 | p[i-1];
    return n;
}
static void write64(uint8_t *p, uint64_t n) {
    for (unsigned i = 0; i < 8; i++) { p[i] = (uint8_t)n; n >>= 8; }
}
static PeerDispatch *state(Vm *vm) {
    return (PeerDispatch *)(uintptr_t)wide_state(vm)->dispatch;
}
static bool ready(PeerDispatch *d, Route *r) {
    return d->accepting && r->active && d->transport.ready(d->transport.ctx, &r->spec);
}
static Route *route_of(PeerDispatch *d, const uint8_t domain[PEER_DOMAIN_BYTES]) {
    for (uint32_t i = 0; i < d->nroutes; i++)
        if (!memcmp(d->routes[i].domain, domain, PEER_DOMAIN_BYTES) && ready(d, &d->routes[i])) return &d->routes[i];
    return NULL;
}
static Route *route_token(PeerDispatch *d, PeerRouteToken token) {
    if (!d || token.slot >= d->nroutes) return NULL;
    Route *r = &d->routes[token.slot];
    return r->active && token.generation == r->generation ? r : NULL;
}
bool peer_dispatch_exported(const PeerDispatch *d, uint64_t actor) {
    if (!d) return false;
    if (!actor) return wide_state(d->vm)->door != 0;
    uint32_t slot = (uint16_t)actor;
    return slot < d->vm->table_cap && d->exports[slot] == actor;
}
uint32_t peer_dispatch_pending(const PeerDispatch *d) { return d ? d->pending : 0; }
static PeerResult stage(Admission *a, uint64_t actor) {
    if (!actor || peer_dispatch_exported(a->dispatch, actor)) return PEER_OK;
    for (uint32_t i = 0; i < a->count; i++) if (a->exports[i] == actor) return PEER_OK;
    if (a->count == PEER_TXN_MAX+1) return PEER_SIZE;
    a->exports[a->count++] = actor; return PEER_OK;
}
static PeerResult begin(void *ctx, bool incoming) {
    Admission *a = ctx; (void)incoming;
    if (a->active) return PEER_BUSY;
    if (!ready(a->dispatch, a->route)) return PEER_CLOSED;
    a->active = true; return PEER_OK;
}
static PeerResult identity(void *ctx, bool incoming, uint32_t kind, const uint8_t id[52]) {
    Admission *a = ctx; PeerDispatch *d = a->dispatch;
    if (kind == K_WIDE_REF) return PEER_OK; /* bytes grant no reply authority */
    if (kind != K_PID) return PEER_BAD_VALUE;
    if (!memcmp(id, wide_state(d->vm)->domain, PEER_DOMAIN_BYTES)) {
        uint64_t actor = read64(id+44);
        return incoming ? (peer_dispatch_exported(d, actor) ? PEER_OK : PEER_FORGED) : stage(a, actor);
    }
    return route_of(d, id) ? PEER_OK : PEER_UNKNOWN_ROUTE;
}
static void finish(void *ctx, bool commit) {
    Admission *a = ctx;
    if (!commit) a->count = 0;
    a->active = false;
    /* finish(true) commits into this signal's private admission journal.
     * Publishing the complete transport reservation commits that journal
     * to the dispatcher. No other VM operation can run between the two. */
}
static void commit(Admission *a) {
    for (uint32_t i = 0; i < a->count; i++) a->dispatch->exports[(uint16_t)a->exports[i]] = a->exports[i];
    a->count = 0;
}
static uint32_t call_words(void) {
    return (uint32_t)((sizeof(Pending)+3)/4) + msg_footprint_words(MSG_REPLY_HDR);
}
static void forget(PeerDispatch *d, Pending *p, bool failed) {
    Actor *a = p->caller; Msg *message = p->failure;
    actor_uncharge(a, call_words());
    p->caller = NULL; p->failure = NULL; d->pending--;
    if (failed && a->state != A_EXITED && !(a->flags & AF_EXIT_PENDING)) {
        message->flags = MSG_REPLY | MSG_FAILED; message->root = T_NIL;
        message->data[0] = (uint32_t)p->serial; message->data[1] = (uint32_t)(p->serial >> 32);
        (void)msg_enqueue(d->vm, a, message, false);
    } else msg_free(d->vm, message);
}
static PeerResult remember(PeerDispatch *d, Route *r, Actor *caller, uint64_t actor, uint64_t serial, Pending **out) {
    Pending *slot = NULL;
    for (uint32_t i = 0; i < d->ncalls; i++) {
        Pending *p = &d->calls[i];
        if (p->caller == caller) return PEER_BUSY; /* one blocking Call per Actor */
        if (!p->caller && !slot) slot = p;
    }
    if (!slot) return PEER_FULL;
    if (!actor_fits(caller, call_words())) return PEER_QUOTA;
    Msg *failure = msg_new(d->vm, MSG_REPLY_HDR);
    if (!failure) return PEER_NOMEM;
    if (!actor_charge(d->vm, caller, call_words())) { msg_free(d->vm, failure); return PEER_NOMEM; }
    *slot = (Pending){caller, failure, actor, serial, r->generation, (uint32_t)(r-d->routes)};
    d->pending++; *out = slot; return PEER_OK;
}
static void call_done(Vm *vm, Actor *caller, uint64_t serial) {
    PeerDispatch *d = state(vm);
    for (uint32_t i = 0; i < d->ncalls; i++)
        if (d->calls[i].caller == caller && d->calls[i].serial == serial) forget(d, &d->calls[i], false);
}
static void released(Vm *vm, Actor *actor, uint64_t id) {
    PeerDispatch *d = state(vm);
    for (uint32_t i = 0; i < d->ncalls; i++)
        if (d->calls[i].caller == actor) forget(d, &d->calls[i], false);
    if (id && (uint16_t)id < vm->table_cap && d->exports[(uint16_t)id] == id) d->exports[(uint16_t)id] = 0;
}
static PeerCodec codec(PeerDispatch *d, Route *r, uint32_t prefix, PeerValuePolicy *policy) {
    return (PeerCodec){ .vm = d->vm, .capabilities = r->spec.capabilities,
        .max_value_bytes = r->spec.max_frame - PEER_FRAME_HEADER - PEER_MAC_BYTES - prefix,
        .ref_bits = r->spec.ref_bits, .policy = policy };
}
static int send_error(PeerResult r) {
    switch (r) {
    case PEER_OK: return 0;
    case PEER_BAD_CODE: return -R_BAD_CODE;
    case PEER_NOMEM: case PEER_QUOTA: return -R_OUT_OF_MEMORY;
    case PEER_SIZE: case PEER_BAD_VALUE: case PEER_CAPABILITY: case PEER_FORGED: return -R_BAD_MSG;
    default: return 1;
    }
}
static int message(Vm *vm, Actor *from, const uint8_t to[52], uint64_t serial, term body, unsigned kind) {
    PeerDispatch *d = state(vm);
    if (!wide_valid(K_PID, to) || kind > WIDE_REPLY || ((kind != WIDE_SEND) != (serial != 0))) return -R_BAD_MSG;
    Route *r = route_of(d, to);
    if (!r) return msg_send(vm, from, T_ZEROPID, body);
    if (r->spec.ref_bits == 48 && serial > PEER_REF48_MAX) return -R_BAD_MSG;
    uint8_t caller[52];
    if (!wide_actor_address(vm, from, caller)) return -R_BAD_CODE;
    uint32_t prefix = kind == WIDE_REPLY ? PEER_REPLY_PREFIX : PEER_SEND_PREFIX;
    uint32_t capacity = r->spec.max_frame - PEER_FRAME_HEADER - PEER_MAC_BYTES;
    PeerReservation reservation = {0};
    PeerResult result = d->transport.reserve(d->transport.ctx, &r->spec, capacity, &reservation);
    if (result != PEER_OK) return send_error(result);
    if (!reservation.data || reservation.capacity < capacity) {
        d->transport.cancel(d->transport.ctx, &reservation); return -R_BAD_CODE;
    }
    Pending *pending = NULL;
    Admission admission = { .dispatch = d, .route = r };
    PeerValuePolicy policy = { &admission, begin, identity, finish };
    PeerCodec c = codec(d, r, prefix, &policy);
    if (kind == WIDE_CALL) {
        result = remember(d, r, from, read64(caller+44), serial, &pending);
        if (result != PEER_OK) goto abort;
        result = stage(&admission, read64(caller+44));
        if (result != PEER_OK) goto abort;
    }
    uint32_t written;
    result = peer_value_encode(&c, from, body, reservation.data+prefix, capacity-prefix, &written);
    if (result != PEER_OK) goto abort;
    uint8_t *out = reservation.data;
    if (kind == WIDE_REPLY) {
        write64(out, read64(to+44)); write64(out+8, serial);
    } else {
        memset(out, 0, 4); out[0] = kind == WIDE_CALL ? PEER_MESSAGE_CALL : PEER_MESSAGE_SEND;
        /* Ordinary Send does not publish or confer authority on its sender. */
        write64(out+4, kind == WIDE_CALL ? read64(caller+44) : 0);
        write64(out+12, read64(to+44)); write64(out+20, serial);
    }
    PeerFrame frame = { .type = kind == WIDE_REPLY ? PEER_REPLY : PEER_SEND,
        .source = d->self.domain, .target = r->spec.remote.domain,
        .source_boot = d->self.generation, .target_boot = r->spec.remote.generation,
        .payload = out, .payload_bytes = prefix+written };
    if (!ready(d, r)) { result = PEER_CLOSED; goto abort; }
    result = d->transport.publish(d->transport.ctx, &r->spec, &reservation, &frame);
    if (result == PEER_OK) commit(&admission);
    else if (pending) forget(d, pending, false);
    return send_error(result);
abort:
    if (pending) forget(d, pending, false);
    d->transport.cancel(d->transport.ctx, &reservation);
    return send_error(result);
}
static bool source_pending(const Vm *vm, void *ctx) { (void)vm; (void)ctx; return false; }
static void source_drain(Vm *vm, void *ctx, uint64_t now) { (void)vm; (void)ctx; (void)now; }
static bool source_live(const Vm *vm, void *ctx) { return vm->live && ((PeerDispatch *)ctx)->accepting; }
static const PortSource source = {.pending = source_pending, .drain = source_drain, .any_live = source_live};
PeerResult peer_dispatch_install(Vm *vm, const PeerDispatchConfig *c, PeerDispatch **out) {
    VmWide *w = wide_state(vm);
    if (!w || !c || !out || !c->max_routes || !c->max_calls || !c->transport.ready ||
        !c->transport.reserve || !c->transport.publish || !c->transport.cancel) return PEER_INVALID;
    if (w->dispatch || vm->live || vm->run_state || vm->dist) return PEER_BUSY;
    uint64_t bytes = sizeof(PeerDispatch) + (uint64_t)c->max_routes*sizeof(Route) +
        (uint64_t)c->max_calls*sizeof(Pending) + (uint64_t)vm->table_cap*sizeof(uint64_t);
    if (bytes > SIZE_MAX || bytes > UINT32_MAX) return PEER_SIZE;
    PeerDispatch *d = va_alloc(vm, (size_t)bytes);
    if (!d) return PEER_NOMEM;
    memset(d, 0, (size_t)bytes);
    d->hooks = (WideDispatch){message, call_done, released}; d->vm = vm;
    (void)peer_domain_read(w->domain, PEER_DOMAIN_BYTES, &d->self);
    d->transport = c->transport; d->nroutes = c->max_routes; d->ncalls = c->max_calls;
    d->routes = (Route *)(d+1); d->calls = (Pending *)(d->routes+d->nroutes);
    d->exports = (uint64_t *)(d->calls+d->ncalls);
    if (!port_add_source(vm, &source, d)) { va_free(vm, d, (size_t)bytes); return PEER_FULL; }
    d->accepting = true;
    w->dispatch = &d->hooks; *out = d; return PEER_OK;
}
PeerResult peer_dispatch_route_up(PeerDispatch *d, const PeerRouteSpec *s, PeerRouteToken *out) {
    if (!d || !s || !out || !peer_domain_valid(&s->remote) || !peer128_valid(&s->session) || !s->connection ||
        peer_domain_equal(&d->self, &s->remote) || s->max_frame < PEER_FRAME_MIN || s->max_frame > PEER_FRAME_MAX)
        return PEER_INVALID;
    if (!(s->capabilities & PEER_CAP_IDENTITY) || (s->ref_bits != 48 && s->ref_bits != 64) ||
        !(s->capabilities & (s->ref_bits == 48 ? PEER_CAP_REF48 : PEER_CAP_REF64))) return PEER_CAPABILITY;
    if (!d->accepting) return PEER_CLOSED;
    if (!d->transport.ready(d->transport.ctx, s)) return PEER_AUTH;
    Route *slot = NULL;
    for (uint32_t i = 0; i < d->nroutes; i++) {
        Route *r = &d->routes[i];
        if (r->active && peer128_equal(&r->spec.remote.peer, &s->remote.peer) && r->spec.remote.domain == s->remote.domain)
            return PEER_CONFLICT;
        if (!r->active && r->generation != UINT64_MAX && !slot) slot = r;
    }
    if (!slot) return PEER_FULL;
    slot->spec = *s; (void)peer_domain_write(&s->remote, slot->domain, sizeof slot->domain);
    slot->generation++; slot->active = true;
    *out = (PeerRouteToken){ (uint32_t)(slot-d->routes), slot->generation }; return PEER_OK;
}
PeerResult peer_dispatch_route_down(PeerDispatch *d, PeerRouteToken token) {
    Route *r = route_token(d, token); if (!r) return PEER_STALE;
    r->active = false;
    for (uint32_t i = 0; i < d->ncalls; i++) {
        Pending *p = &d->calls[i];
        if (p->caller && p->route == token.slot && p->generation == token.generation) forget(d, p, true);
    }
    return PEER_OK;
}
void peer_dispatch_stop(PeerDispatch *d) {
    if (!d || !d->accepting) return;
    d->accepting = false;
    for (uint32_t i = 0; i < d->nroutes; i++)
        if (d->routes[i].active) (void)peer_dispatch_route_down(d, (PeerRouteToken){i, d->routes[i].generation});
}
PeerResult peer_dispatch_receive(PeerDispatch *d, PeerRouteToken token, const PeerFrame *f) {
    Route *r = route_token(d, token); if (!r) return PEER_STALE;
    if (!ready(d, r)) return PEER_CLOSED;
    if (!f || !f->payload || f->source != r->spec.remote.domain || f->source_boot != r->spec.remote.generation ||
        f->target != d->self.domain || f->target_boot != d->self.generation) return PEER_FORGED;
    uint32_t prefix;
    if (f->type == PEER_SEND) prefix = PEER_SEND_PREFIX;
    else if (f->type == PEER_REPLY) prefix = PEER_REPLY_PREFIX;
    else return PEER_INVALID; /* watches/control have their own later handlers */
    if (f->payload_bytes <= prefix || f->payload_bytes > r->spec.max_frame-PEER_FRAME_HEADER-PEER_MAC_BYTES)
        return PEER_SIZE;
    const uint8_t *data = f->payload;
    uint64_t actor, serial;
    bool call = false;
    if (f->type == PEER_SEND) {
        if (data[0] > PEER_MESSAGE_CALL || data[1] || data[2] || data[3]) return PEER_BAD_VALUE;
        call = data[0] == PEER_MESSAGE_CALL;
        actor = read64(data+12); serial = read64(data+20);
        if (call != (serial != 0) || (!call && read64(data+4))) return PEER_BAD_VALUE;
    } else { actor = read64(data); serial = read64(data+8); if (!serial) return PEER_BAD_VALUE; }
    if (r->spec.ref_bits == 48 && serial > PEER_REF48_MAX) return PEER_CAPABILITY;
    uint8_t address[52]; memcpy(address, wide_state(d->vm)->domain, PEER_DOMAIN_BYTES); write64(address+44, actor);
    Actor *to = wide_actor_lookup(d->vm, address);
    if (!to) return PEER_STALE;
    Pending *pending = NULL;
    if (f->type == PEER_REPLY) {
        for (uint32_t i = 0; i < d->ncalls; i++) {
            Pending *p = &d->calls[i];
            if (p->caller == to && p->actor == actor && p->serial == serial &&
                p->route == token.slot && p->generation == token.generation) { pending = p; break; }
        }
        if (!pending) return PEER_FORGED;
    } else if (!peer_dispatch_exported(d, actor)) return PEER_FORGED;
    Admission admission = { .dispatch = d, .route = r };
    PeerValuePolicy policy = { &admission, begin, identity, finish };
    PeerCodec c = codec(d, r, prefix, &policy);
    PeerResult result;
    if (call) {
        memcpy(address, r->domain, PEER_DOMAIN_BYTES); write64(address+44, read64(data+4));
        result = peer_value_request(&c, to, address, serial, data+prefix, f->payload_bytes-prefix);
    } else result = peer_value_receive(&c, to, data+prefix, f->payload_bytes-prefix, pending ? serial : 0);
    if (result == PEER_OK && pending) forget(d, pending, false);
    return result;
}
#endif
