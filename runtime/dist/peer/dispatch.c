#include "dispatch.h"
#if GOGO_WIDE_IDENTITY
#include "../../vm/msg.h"
#include "../../vm/signals.h"
#include <string.h>

typedef struct Route {
    PeerRouteSpec spec;
    uint8_t domain[PEER_DOMAIN_BYTES];
    uint64_t generation;
    uint32_t prev, next; /* active-route list, UINT32_MAX ends it */
    bool active;
} Route;
typedef struct Pending {
    Actor *caller; /* owner-local; released hook clears before actor_free */
    Msg *failure;
    uint64_t actor, serial, generation, target;
    uint32_t route;
} Pending;
enum { WATCH_FREE, MON_OUT, MON_IN, LINK_OUT, LINK_IN };
typedef struct Watch {
    Actor *local; /* released/exited hooks clear before this Actor is freed */
    Msg *notice;
    uint64_t actor, remote, serial, generation;
    uint32_t route, prev, next, charge;
    uint8_t kind;
} Watch;
struct PeerDispatch {
    WideDispatch hooks; /* VmWide.dispatch points here for the VM lifetime */
    Vm *vm;
    PeerDomain self;
    PeerTransport transport;
    uint32_t nroutes, ncalls, pending, nwatches, watching, watch_head;
    uint32_t route_head; /* active routes: lookups cost O(active), not O(max_routes) */
    uint64_t next_link;
    uint64_t late_replies; /* Replies dropped because their Call had completed */
    bool accepting, passive;
    Route *routes;
    Pending *calls;
    Watch *watches;
    uint64_t *exports; /* full incarnation indexed by native actor slot */
};
enum { ADMISSION_CHECKED = 4 };
/* One encode or decode. Routes whose transport check passed during this
 * admission are not checked again (begin, every PID of the body); a PID on
 * another route costs one check per distinct route. The transport's own
 * reserve/publish keep their checks, so a fence still wins at publish. */
typedef struct Admission {
    PeerDispatch *dispatch;
    Route *route;
    uint64_t exports[PEER_TXN_MAX+1]; /* body identities plus Call.From */
    uint32_t count, nchecked;
    Route *checked[ADMISSION_CHECKED];
    bool active;
} Admission;
static uint64_t read64(const uint8_t *p) {
    uint64_t n = 0;
    for (unsigned i = 8; i; i--) n = n << 8 | p[i-1];
    return n;
}
static uint32_t read32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void write32(uint8_t *p, uint32_t n) {
    for (unsigned i = 0; i < 4; i++) { p[i] = (uint8_t)n; n >>= 8; }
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
/* At most one active route has these exact domain bytes (route_up refuses
 * a second route to one peer/domain). */
static Route *route_find(PeerDispatch *d, const uint8_t domain[PEER_DOMAIN_BYTES]) {
    for (uint32_t i = d->route_head; i != UINT32_MAX; i = d->routes[i].next)
        if (!memcmp(d->routes[i].domain, domain, PEER_DOMAIN_BYTES)) return &d->routes[i];
    return NULL;
}
static Route *route_of(PeerDispatch *d, const uint8_t domain[PEER_DOMAIN_BYTES]) {
    Route *r = route_find(d, domain);
    return r && ready(d, r) ? r : NULL;
}
static bool admission_checked(Admission *a, Route *r) {
    for (uint32_t i = 0; i < a->nchecked; i++) if (a->checked[i] == r) return true;
    return false;
}
static void admission_check(Admission *a, Route *r) {
    if (a->nchecked < ADMISSION_CHECKED && !admission_checked(a, r)) a->checked[a->nchecked++] = r;
}
/* ready() once per route per admission. */
static bool admission_ready(Admission *a, Route *r) {
    if (admission_checked(a, r)) return true;
    if (!ready(a->dispatch, r)) return false;
    admission_check(a, r); return true;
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
uint64_t peer_dispatch_late_replies(const PeerDispatch *d) { return d ? d->late_replies : 0; }
PeerResult peer_dispatch_publish_actor(PeerDispatch *d, Actor *a) {
    uint8_t address[PEER_IDENTITY_BYTES];
    if (!d || !d->accepting || !a || actor_lookup_live(d->vm, a->id) != a || !wide_actor_address(d->vm, a, address)) return PEER_STALE;
    uint64_t id = read64(address+44); if (id) d->exports[(uint16_t)id] = id;
    return PEER_OK;
}
uint32_t peer_dispatch_watches(const PeerDispatch *d) { return d ? d->watching : 0; }
static PeerResult stage(Admission *a, uint64_t actor) {
    if (!actor || peer_dispatch_exported(a->dispatch, actor)) return PEER_OK;
    for (uint32_t i = 0; i < a->count; i++) if (a->exports[i] == actor) return PEER_OK;
    if (a->count == PEER_TXN_MAX+1) return PEER_SIZE;
    a->exports[a->count++] = actor; return PEER_OK;
}
static PeerResult begin(void *ctx, bool incoming) {
    Admission *a = ctx; (void)incoming;
    if (a->active) return PEER_BUSY;
    if (!admission_ready(a, a->route)) return PEER_CLOSED;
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
    Route *r = route_find(d, id);
    return r && admission_ready(a, r) ? PEER_OK : PEER_UNKNOWN_ROUTE;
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
static PeerResult remember(PeerDispatch *d, Route *r, Actor *caller, uint64_t actor, uint64_t serial, uint64_t target, Pending **out) {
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
    *slot = (Pending){ .caller = caller, .failure = failure, .actor = actor, .serial = serial,
        .generation = r->generation, .target = target, .route = (uint32_t)(r-d->routes) };
    d->pending++; *out = slot; return PEER_OK;
}
static void call_done(Vm *vm, Actor *caller, uint64_t serial) {
    PeerDispatch *d = state(vm);
    for (uint32_t i = 0; i < d->ncalls; i++)
        if (d->calls[i].caller == caller && d->calls[i].serial == serial) forget(d, &d->calls[i], false);
}
/* Critical controls either enter the ordered transport queue in full or
 * terminate the exact session. Continuing after losing Down/Unlink would
 * leave an unbounded wait or a relationship present on only one endpoint. */
static void connection_fail(PeerDispatch *d, Route *r, PeerResult reason) {
    PeerRouteSpec failed = r->spec;
    d->transport.fail(d->transport.ctx, &failed, reason);
    for (uint32_t i = 0; i < d->nroutes; i++) {
        Route *other = &d->routes[i];
        if (other->active && other->spec.connection == failed.connection &&
            peer128_equal(&other->spec.session, &failed.session) &&
            peer128_equal(&other->spec.remote.peer, &failed.remote.peer) &&
            peer128_equal(&other->spec.remote.boot, &failed.remote.boot))
            (void)peer_dispatch_route_down(d, (PeerRouteToken){i, other->generation});
    }
}
static PeerResult control_send(PeerDispatch *d, Route *r, uint8_t type, const uint8_t *data, uint32_t bytes) {
    if (!r->active) return PEER_CLOSED;
    PeerResult result = PEER_CLOSED;
    if (!ready(d, r)) goto fail;
    PeerReservation reservation = {0};
    result = d->transport.reserve(d->transport.ctx, &r->spec, bytes, &reservation);
    if (result != PEER_OK) goto fail;
    if (!reservation.data || reservation.capacity < bytes || !ready(d, r)) {
        d->transport.cancel(d->transport.ctx, &reservation); result = PEER_CLOSED; goto fail;
    }
    memcpy(reservation.data, data, bytes);
    PeerFrame frame = { .type = type, .source = d->self.domain, .target = r->spec.remote.domain,
        .source_boot = d->self.generation, .target_boot = r->spec.remote.generation,
        .payload = reservation.data, .payload_bytes = bytes };
    result = d->transport.publish(d->transport.ctx, &r->spec, &reservation, &frame);
    if (result == PEER_OK) return result;
fail:
    connection_fail(d, r, result); return result;
}
static PeerResult control(PeerDispatch *d, Route *r, uint8_t type, uint64_t from, uint64_t to,
                           uint64_t serial, uint32_t code, bool source_origin) {
    uint8_t payload[PEER_CONTROL_BYTES] = {0};
    write64(payload, from); write64(payload+8, to); write64(payload+16, serial);
    write32(payload+24, code); payload[28] = source_origin;
    return control_send(d, r, type, payload, sizeof payload);
}
static bool is_link(const Watch *w) { return w->kind == LINK_OUT || w->kind == LINK_IN; }
static uint64_t local_id(PeerDispatch *d, Actor *a) {
    uint8_t id[52]; bool ok = wide_actor_address(d->vm, a, id); GOGO_ASSERT(ok); (void)ok;
    return read64(id+44);
}
static void publish_actor(PeerDispatch *d, uint64_t id) { if (id) d->exports[(uint16_t)id] = id; }
static Watch *watch_find(PeerDispatch *d, Route *r, uint8_t kind, uint64_t actor, uint64_t remote, uint64_t serial) {
    for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next) {
        Watch *w = &d->watches[i];
        if (w->kind == kind && w->route == (uint32_t)(r-d->routes) && w->generation == r->generation &&
            w->actor == actor && w->remote == remote && w->serial == serial) return w;
    }
    return NULL;
}
static bool same_pair(const Watch *w, const Watch *other) {
    return w->local == other->local && w->remote == other->remote &&
        w->route == other->route && w->generation == other->generation;
}
static void watch_erase(PeerDispatch *d, Watch *w) {
    if (w->prev == UINT32_MAX) d->watch_head = w->next;
    else d->watches[w->prev].next = w->next;
    if (w->next != UINT32_MAX) d->watches[w->next].prev = w->prev;
    actor_uncharge(w->local, w->charge);
    w->kind = WATCH_FREE; d->watching--;
}
static void watch_drop(PeerDispatch *d, Watch *w, bool notify, uint32_t code) {
    Watch copy = *w; watch_erase(d, w);
    /* Crossed Link calls create two independently identified edges, but
     * one remote Actor death/disconnect delivers only one ExitMsg. */
    if (notify && is_link(&copy)) {
        for (uint32_t i = 0; i < d->nwatches; i++) {
            Watch *other = &d->watches[i];
            if (is_link(other) && same_pair(other, &copy)) {
                watch_erase(d, other); msg_free(d->vm, other->notice);
            }
        }
    }
    if (!copy.notice) return;
    if (notify) {
        uint8_t address[52]; memcpy(address, d->routes[copy.route].domain, PEER_DOMAIN_BYTES);
        write64(address+44, copy.remote);
        sig_wide_notice_send(d->vm, copy.local, copy.notice, address, code, false);
    } else msg_free(d->vm, copy.notice);
}
static PeerResult watch_new(PeerDispatch *d, Route *r, uint8_t kind, Actor *actor, uint64_t remote, uint64_t serial) {
    Watch *w = NULL;
    for (uint32_t i = 0; i < d->nwatches; i++) if (!d->watches[i].kind) { w = &d->watches[i]; break; }
    if (!w) return PEER_FULL;
    Msg *notice = kind == MON_IN ? NULL : sig_wide_notice_new(d->vm, kind == MON_OUT ? serial : 0);
    if (kind != MON_IN && !notice) return PEER_NOMEM;
    uint32_t charge = (uint32_t)((sizeof(Watch)+3)/4) + (notice ? msg_footprint_words(notice->words) : 0);
    if (!actor_fits(actor, charge) || !actor_charge(d->vm, actor, charge)) {
        if (notice) msg_free(d->vm, notice);
        return PEER_QUOTA;
    }
    *w = (Watch){ .local = actor, .notice = notice, .actor = local_id(d, actor), .remote = remote,
        .serial = serial, .generation = r->generation, .route = (uint32_t)(r-d->routes),
        .prev = UINT32_MAX, .next = d->watch_head, .charge = charge, .kind = kind };
    uint32_t index = (uint32_t)(w-d->watches);
    if (d->watch_head != UINT32_MAX) d->watches[d->watch_head].prev = index;
    d->watch_head = index; d->watching++; return PEER_OK;
}
static bool immediate(PeerDispatch *d, Actor *a, const uint8_t target[52], uint64_t serial, uint32_t code) {
    Msg *m = sig_wide_notice_new(d->vm, serial); if (!m) return false;
    if (!actor_fits(a, msg_footprint_words(m->words))) { msg_free(d->vm, m); return false; }
    sig_wide_notice_send(d->vm, a, m, target, code, false); return true;
}
static uint32_t monitor(Vm *vm, Actor *a, const uint8_t to[52], uint64_t serial) {
    PeerDispatch *d = state(vm); Route *r = route_of(d, to);
    if (!r) return immediate(d, a, to, serial, R_NO_CONNECTION) ? R_NORMAL : R_OUT_OF_MEMORY;
    uint64_t self = local_id(d, a), remote = read64(to+44);
    PeerResult result = watch_new(d, r, MON_OUT, a, remote, serial);
    if (result != PEER_OK) return R_OUT_OF_MEMORY;
    if (control(d, r, PEER_MONITOR, self, remote, serial, 0, true) == PEER_OK) publish_actor(d, self);
    /* Failed critical submit fences the route and delivers the reserved Down. */
    return R_NORMAL;
}
static void demonitor(Vm *vm, Actor *a, uint64_t serial) {
    PeerDispatch *d = state(vm);
    for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next) {
        Watch *w = &d->watches[i];
        if (w->kind == MON_OUT && w->local == a && w->serial == serial) {
            Watch copy = *w; watch_drop(d, w, false, 0);
            (void)control(d, &d->routes[copy.route], PEER_DEMONITOR, copy.actor, copy.remote, serial, 0, true);
            return;
        }
    }
}
static bool link_actor(Vm *vm, Actor *a, const uint8_t to[52], bool on) {
    PeerDispatch *d = state(vm); Route *r = route_of(d, to); uint64_t remote = read64(to+44);
    /* Unlink is local cancellation even after the transport stops being
     * ready, before its terminal event is consumed. Its failed control
     * submission then fences all remaining state on that connection. */
    if (!r && !on) r = route_find(d, to);
    if (!r) return !on || immediate(d, a, to, 0, R_NO_CONNECTION);
    if (on && !remote) return immediate(d, a, to, 0, R_NO_PROC); /* door cannot be linked */
    bool found;
    do {
        found = false;
        for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next) {
            Watch *w = &d->watches[i];
            if (is_link(w) && w->local == a && w->remote == remote &&
                w->route == (uint32_t)(r-d->routes) && w->generation == r->generation) {
                if (on) return true;
                Watch copy = *w; watch_drop(d, w, false, 0);
                (void)control(d, r, PEER_UNLINK, copy.actor, remote, copy.serial, 0, copy.kind == LINK_OUT);
                found = true; break; /* control failure may have cleaned other entries */
            }
        }
    } while (found);
    if (!on) return true;
    if (!d->next_link) return false;
    uint64_t self = local_id(d, a), serial = d->next_link;
    if (watch_new(d, r, LINK_OUT, a, remote, serial) != PEER_OK) return false;
    d->next_link++;
    if (control(d, r, PEER_LINK, self, remote, serial, 0, true) == PEER_OK) publish_actor(d, self);
    return true;
}
static bool kill_actor(Vm *vm, Actor *a, const uint8_t to[52], uint32_t code) {
    PeerDispatch *d = state(vm); Route *r = route_of(d, to); uint64_t remote = read64(to+44);
    if (r && remote) {
        uint64_t self = local_id(d, a);
        if (control(d, r, PEER_KILL, self, remote, 0, code, false) == PEER_OK) publish_actor(d, self);
    }
    return true;
}
static void exited(Vm *vm, Actor *actor, uint32_t code) {
    PeerDispatch *d = state(vm);
    for (;;) {
        Watch *w = NULL;
        for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next)
            if (d->watches[i].local == actor) { w = &d->watches[i]; break; }
        if (!w) break;
        Watch copy = *w; watch_drop(d, w, false, 0);
        uint8_t type = copy.kind == MON_IN ? PEER_DOWN : copy.kind == MON_OUT ? PEER_DEMONITOR : PEER_EXIT;
        (void)control(d, &d->routes[copy.route], type, copy.actor, copy.remote, copy.serial,
                      type == PEER_DEMONITOR ? 0 : code, copy.kind == MON_OUT || copy.kind == LINK_OUT);
    }
}
static void released(Vm *vm, Actor *actor, uint64_t id) {
    PeerDispatch *d = state(vm);
    /* Direct destruction must not enqueue this Actor while a failed exit
     * control fences its other relationships. It is about to be freed. */
    actor->state = A_EXITED;
    exited(vm, actor, R_NO_PROC); /* direct actor_free without actor_exit also cannot leave watches */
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
    /* route_of just checked r; reserve and publish check it again. */
    Admission admission = { .dispatch = d, .route = r, .nchecked = 1, .checked = {r} };
    PeerValuePolicy policy = { &admission, begin, identity, finish };
    PeerCodec c = codec(d, r, prefix, &policy);
    if (kind == WIDE_CALL) {
        result = remember(d, r, from, read64(caller+44), serial, read64(to+44), &pending);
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
    /* No ready() here: publish re-verifies the route (PeerTransport). */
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
static bool source_live(const Vm *vm, void *ctx) {
    const PeerDispatch *d = ctx;
    return vm->live && d->accepting && !d->passive;
}
static const PortSource source = {.pending = source_pending, .drain = source_drain, .any_live = source_live};
uint64_t peer_dispatch_table_bytes(uint32_t calls, uint32_t watches) {
    return (uint64_t)calls*sizeof(Pending) + (uint64_t)watches*sizeof(Watch);
}
PeerResult peer_dispatch_install(Vm *vm, const PeerDispatchConfig *c, PeerDispatch **out) {
    VmWide *w = wide_state(vm);
    if (!w || !c || !out || !c->max_routes || !c->max_calls || !c->transport.ready ||
        !c->transport.reserve || !c->transport.publish || !c->transport.cancel || !c->transport.fail) return PEER_INVALID;
    if (w->dispatch || vm->live || vm->run_state || vm->dist) return PEER_BUSY;
    uint64_t bytes = sizeof(PeerDispatch) + (uint64_t)c->max_routes*sizeof(Route) +
        (uint64_t)c->max_calls*sizeof(Pending) + (uint64_t)c->max_watches*sizeof(Watch) +
        (uint64_t)vm->table_cap*sizeof(uint64_t);
    if (bytes > SIZE_MAX || bytes > UINT32_MAX) return PEER_SIZE;
    PeerDispatch *d = va_alloc(vm, (size_t)bytes);
    if (!d) return PEER_NOMEM;
    memset(d, 0, (size_t)bytes);
    d->hooks = (WideDispatch){message, call_done, released, monitor, link_actor, demonitor, kill_actor, exited}; d->vm = vm;
    (void)peer_domain_read(w->domain, PEER_DOMAIN_BYTES, &d->self);
    d->transport = c->transport; d->nroutes = c->max_routes; d->ncalls = c->max_calls;
    d->routes = (Route *)(d+1); d->calls = (Pending *)(d->routes+d->nroutes);
    d->nwatches = c->max_watches; d->watch_head = UINT32_MAX; d->next_link = 1; d->route_head = UINT32_MAX;
    d->watches = (Watch *)(d->calls+d->ncalls);
    d->exports = (uint64_t *)(d->watches+d->nwatches);
    if (!port_add_source(vm, &source, d)) { va_free(vm, d, (size_t)bytes); return PEER_FULL; }
    d->accepting = true; d->passive = c->passive;
    w->dispatch = &d->hooks; *out = d; return PEER_OK;
}
PeerResult peer_dispatch_route_up(PeerDispatch *d, const PeerRouteSpec *s, PeerRouteToken *out) {
    if (!d || !s || !out || !peer_domain_valid(&s->remote) || !peer128_valid(&s->session) || !s->connection ||
        peer_domain_equal(&d->self, &s->remote) || s->max_frame < PEER_FRAME_MIN || s->max_frame > PEER_FRAME_MAX)
        return PEER_INVALID;
    if (!(s->capabilities & PEER_CAP_IDENTITY)) return PEER_CAPABILITY;
    /* Production admission: a compact session, or a wide one that did not
     * negotiate Ref64, never reaches a wide VM (no downgrade, no truncation). */
    if (!(s->capabilities & PEER_CAP_WIDE) || !(s->capabilities & PEER_CAP_REF64) || s->ref_bits != 64)
        return PEER_PROFILE;
    if (!d->accepting) return PEER_CLOSED;
    if (!d->transport.ready(d->transport.ctx, s)) return PEER_AUTH;
    Route *slot = NULL;
    for (uint32_t i = d->route_head; i != UINT32_MAX; i = d->routes[i].next) {
        Route *r = &d->routes[i];
        if (peer128_equal(&r->spec.remote.peer, &s->remote.peer) && r->spec.remote.domain == s->remote.domain)
            return PEER_CONFLICT;
    }
    for (uint32_t i = 0; i < d->nroutes && !slot; i++)
        if (!d->routes[i].active && d->routes[i].generation != UINT64_MAX) slot = &d->routes[i];
    if (!slot) return PEER_FULL;
    slot->spec = *s; (void)peer_domain_write(&s->remote, slot->domain, sizeof slot->domain);
    slot->generation++; slot->active = true;
    uint32_t index = (uint32_t)(slot-d->routes);
    slot->prev = UINT32_MAX; slot->next = d->route_head;
    if (d->route_head != UINT32_MAX) d->routes[d->route_head].prev = index;
    d->route_head = index;
    *out = (PeerRouteToken){ (uint32_t)(slot-d->routes), slot->generation }; return PEER_OK;
}
PeerResult peer_dispatch_route_down(PeerDispatch *d, PeerRouteToken token) {
    Route *r = route_token(d, token); if (!r) return PEER_STALE;
    r->active = false;
    if (r->prev == UINT32_MAX) d->route_head = r->next; else d->routes[r->prev].next = r->next;
    if (r->next != UINT32_MAX) d->routes[r->next].prev = r->prev;
    for (uint32_t i = 0; i < d->ncalls; i++) {
        Pending *p = &d->calls[i];
        if (p->caller && p->route == token.slot && p->generation == token.generation) forget(d, p, true);
    }
    for (;;) {
        Watch *w = NULL;
        for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next)
            if (d->watches[i].route == token.slot && d->watches[i].generation == token.generation) { w = &d->watches[i]; break; }
        if (!w) break;
        watch_drop(d, w, true, R_NO_CONNECTION);
    }
    return PEER_OK;
}
void peer_dispatch_stop(PeerDispatch *d) {
    if (!d || !d->accepting) return;
    d->accepting = false;
    while (d->route_head != UINT32_MAX)
        (void)peer_dispatch_route_down(d, (PeerRouteToken){d->route_head, d->routes[d->route_head].generation});
}
static PeerResult receive_control(PeerDispatch *d, Route *r, const PeerFrame *f) {
    const uint8_t *p = f->payload;
    if (f->type == PEER_GONE) {
        if (f->payload_bytes != 8) return PEER_SIZE;
        uint64_t gone = read64(p); uint32_t route = (uint32_t)(r-d->routes);
        for (uint32_t i = 0; i < d->ncalls; i++) {
            Pending *call = &d->calls[i];
            if (call->caller && call->route == route && call->generation == r->generation && call->target == gone)
                forget(d, call, true);
        }
        for (;;) {
            Watch *w = NULL;
            for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next)
                if (d->watches[i].route == route && d->watches[i].generation == r->generation &&
                    d->watches[i].remote == gone) { w = &d->watches[i]; break; }
            if (!w) break;
            watch_drop(d, w, true, R_NO_PROC);
        }
        return PEER_OK; /* no historical tombstone table; future sends recheck the owner */
    }
    if (f->type < PEER_LINK || f->type > PEER_KILL || f->payload_bytes != PEER_CONTROL_BYTES) return PEER_INVALID;
    if (p[28] > 1 || p[29] || p[30] || p[31]) return PEER_BAD_VALUE;
    uint64_t from = read64(p), to = read64(p+8), serial = read64(p+16);
    uint32_t code = read32(p+24); bool origin = p[28] != 0;
    if (f->type == PEER_KILL ? (serial || origin) : !serial) return PEER_BAD_VALUE;
    if (f->type != PEER_KILL && f->type != PEER_DOWN && f->type != PEER_EXIT && code) return PEER_BAD_VALUE;
    if (((f->type == PEER_MONITOR || f->type == PEER_DEMONITOR || f->type == PEER_LINK) && !origin) ||
        (f->type == PEER_DOWN && origin)) return PEER_BAD_VALUE;
    uint8_t address[52]; memcpy(address, wide_state(d->vm)->domain, PEER_DOMAIN_BYTES); write64(address+44, to);
    Actor *a = wide_actor_lookup(d->vm, address);
    if (f->type == PEER_MONITOR || f->type == PEER_LINK) {
        bool link = f->type == PEER_LINK;
        uint8_t response = link ? PEER_EXIT : PEER_DOWN, kind = link ? LINK_IN : MON_IN;
        if (!a || (link && !to)) return control(d, r, response, to, from, serial, R_NO_PROC, false);
        if (!peer_dispatch_exported(d, to)) return PEER_FORGED;
        if (watch_find(d, r, kind, to, from, serial)) return PEER_OK;
        /* Only one edge initiated at the remote end can name this pair.
         * Ordered Unlink precedes its replacement Link. A second token
         * without that cancellation is not an independent relationship. */
        if (link) {
            for (uint32_t i = d->watch_head; i != UINT32_MAX; i = d->watches[i].next) {
                Watch *w = &d->watches[i];
                if (w->kind == LINK_IN && w->local == a && w->remote == from &&
                    w->route == (uint32_t)(r-d->routes) && w->generation == r->generation) return PEER_CONFLICT;
            }
        }
        PeerResult result = watch_new(d, r, kind, a, from, serial);
        return result == PEER_OK ? PEER_OK : control(d, r, response, to, from, serial, R_NO_CONNECTION, false);
    }
    if (f->type == PEER_KILL) {
        if (!to) return PEER_FORGED;
        if (!a) return PEER_STALE;
        if (!peer_dispatch_exported(d, to)) return PEER_FORGED;
        if (code == R_NORMAL && !(a->flags & AF_TRAP_EXIT)) return PEER_OK;
        if (code == R_KILLED || !(a->flags & AF_TRAP_EXIT)) {
            actor_mark_exit(d->vm, a, code, T_EMPTYSTR); return PEER_OK;
        }
        Msg *notice = sig_wide_notice_new(d->vm, 0);
        if (!notice) { connection_fail(d, r, PEER_NOMEM); return PEER_NOMEM; }
        memcpy(address, r->domain, PEER_DOMAIN_BYTES); write64(address+44, from);
        sig_wide_notice_send(d->vm, a, notice, address, code, true); return PEER_OK;
    }
    uint8_t kind = f->type == PEER_DOWN ? MON_OUT : f->type == PEER_DEMONITOR ? MON_IN : origin ? LINK_IN : LINK_OUT;
    Watch *w = watch_find(d, r, kind, to, from, serial);
    if (!w) return PEER_STALE; /* cancelled edge, stale Down/Exit: never touch its replacement */
    watch_drop(d, w, f->type == PEER_DOWN || f->type == PEER_EXIT, code);
    return PEER_OK;
}
PeerResult peer_dispatch_receive(PeerDispatch *d, PeerRouteToken token, const PeerFrame *f) {
    Route *r = route_token(d, token); if (!r) return PEER_STALE;
    if (!ready(d, r)) return PEER_CLOSED;
    if (!f || !f->payload || f->source != r->spec.remote.domain || f->source_boot != r->spec.remote.generation ||
        f->target != d->self.domain || f->target_boot != d->self.generation) return PEER_FORGED;
    if (f->type != PEER_SEND && f->type != PEER_REPLY) return receive_control(d, r, f);
    uint32_t prefix;
    if (f->type == PEER_SEND) prefix = PEER_SEND_PREFIX;
    else if (f->type == PEER_REPLY) prefix = PEER_REPLY_PREFIX;
    else return PEER_INVALID;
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
    uint8_t address[52]; memcpy(address, wide_state(d->vm)->domain, PEER_DOMAIN_BYTES); write64(address+44, actor);
    Actor *to = wide_actor_lookup(d->vm, address);
    if (!to) {
        uint8_t gone[8]; write64(gone, actor);
        (void)control_send(d, r, PEER_GONE, gone, sizeof gone);
        return PEER_STALE;
    }
    Pending *pending = NULL;
    if (f->type == PEER_REPLY) {
        for (uint32_t i = 0; i < d->ncalls; i++) {
            Pending *p = &d->calls[i];
            if (p->caller == to && p->actor == actor && p->serial == serial &&
                p->route == token.slot && p->generation == token.generation) { pending = p; break; }
        }
        if (!pending) {
            /* A Reply after its Call timed out, or a duplicate, names a
             * serial this VM issued and no longer waits for: drop it
             * without failing the session's other Calls and watches. A
             * serial never issued here, or still pending elsewhere, is not
             * an answer to any Call of this caller. */
            bool issued = !d->vm->next_ref || serial < d->vm->next_ref;
            for (uint32_t i = 0; issued && i < d->ncalls; i++)
                if (d->calls[i].caller == to && d->calls[i].serial == serial) issued = false;
            if (!issued) return PEER_FORGED;
            d->late_replies++; return PEER_STALE;
        }
    } else if (!peer_dispatch_exported(d, actor)) return PEER_FORGED;
    Admission admission = { .dispatch = d, .route = r, .nchecked = 1, .checked = {r} }; /* checked at entry */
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
