#include "registry.h"
#include "../../vm/term.h"
#include <string.h>

enum { UNDO_PROXY, UNDO_EXPORT, UNDO_ORIGIN };
static bool journal(PeerRegistry *r, uint32_t kind, uint32_t index) {
    PeerTransaction *t = r->transaction;
    if (!t) return true;
    if (t->count == PEER_TXN_MAX) return false;
    PeerUndo *u = &t->undo[t->count++]; u->kind = kind; u->index = index;
    if (kind == UNDO_PROXY) u->old.proxy = r->config.proxies[index];
    else if (kind == UNDO_EXPORT) u->old.exported = r->config.exports[index];
    else u->old.origin = r->config.origins[index];
    return true;
}
PeerResult peer_transaction_begin(PeerRegistry *r, PeerTransaction *t) {
    if (!r || !t) return PEER_INVALID;
    if (r->transaction) return PEER_BUSY;
    t->registry = r; t->count = 0; t->next_export = r->next_export; t->origin_count = r->origin_count;
    r->transaction = t; return PEER_OK;
}
PeerResult peer_transaction_commit(PeerTransaction *t) {
    if (!t || !t->registry || t->registry->transaction != t) return PEER_INVALID;
    t->registry->transaction = NULL; t->registry = NULL; return PEER_OK;
}
void peer_transaction_abort(PeerTransaction *t) {
    if (!t || !t->registry || t->registry->transaction != t) return;
    PeerRegistry *r = t->registry;
    while (t->count) {
        PeerUndo *u = &t->undo[--t->count];
        if (u->kind == UNDO_PROXY) r->config.proxies[u->index] = u->old.proxy;
        else if (u->kind == UNDO_EXPORT) r->config.exports[u->index] = u->old.exported;
        else r->config.origins[u->index] = u->old.origin;
    }
    r->next_export = t->next_export; r->origin_count = t->origin_count;
    r->transaction = NULL; t->registry = NULL;
}

static bool local_pid(const PeerRegistryConfig *c, uint32_t local) {
    return term_is_pid(local) && local != T_ZEROPID && term_pid_slot(local) < c->local_slots;
}
PeerResult peer_registry_init(PeerRegistry *r, const PeerRegistryConfig *c) {
    if (!r || !c || !peer_domain_valid(&c->self) || !c->route || !c->alive ||
        c->local_slots > DIST_SLOT_BASE || c->port_base < DIST_SLOT_BASE || c->port_base > 0x10000u ||
        c->proxy_capacity > c->port_base - DIST_SLOT_BASE || c->origin_capacity > UINT16_MAX ||
        c->export_capacity > c->local_slots || !local_pid(c, c->door) ||
        (c->proxy_capacity && !c->proxies) || (c->export_capacity && !c->exports) ||
        (c->origin_capacity && !c->origins)) return PEER_INVALID;
    /* Config may alias r->config; take a copy before clearing the owner. */
    PeerRegistryConfig copy = *c;
    memset(r, 0, sizeof *r); r->config = copy; r->next_export = 1;
    for (uint32_t i = 0; i < copy.proxy_capacity; i++) copy.proxies[i] = (PeerProxy){ .generation = 1 };
    for (uint32_t i = 0; i < copy.export_capacity; i++) copy.exports[i] = (PeerExport){0};
    for (uint32_t i = 0; i < copy.origin_capacity; i++) copy.origins[i] = (PeerDomain){0};
    return PEER_OK;
}
static uint32_t proxy_term(const PeerRegistry *r, const PeerProxy *p) {
    return term_make_pid((uint16_t)(DIST_SLOT_BASE + (p - r->config.proxies)), p->generation);
}
static PeerProxy *proxy_of(PeerRegistry *r, uint32_t local) {
    if (!term_is_pid(local) || term_pid_slot(local) < DIST_SLOT_BASE) return NULL;
    uint32_t at = term_pid_slot(local) - DIST_SLOT_BASE;
    if (at >= r->config.proxy_capacity) return NULL;
    PeerProxy *p = &r->config.proxies[at];
    return p->active && p->generation == term_pid_gen(local) ? p : NULL;
}
static PeerResult route(const PeerRegistry *r, const PeerDomain *domain, Peer128 *session) {
    memset(session, 0, sizeof *session);
    return r->config.route(r->config.ctx, domain, session) && peer128_valid(session) ? PEER_OK : PEER_UNKNOWN_ROUTE;
}
static PeerResult actor_export(PeerRegistry *r, uint32_t local, PeerActor *out) {
    if (!r || !out || !term_is_pid(local) || local == T_ZEROPID) return PEER_INVALID;
    if (term_pid_slot(local) >= r->config.port_base) return PEER_INVALID;
    if (term_pid_slot(local) >= DIST_SLOT_BASE) {
        PeerProxy *p = proxy_of(r, local);
        if (!p) return PEER_STALE;
        Peer128 session;
        PeerResult result = route(r, &p->actor.domain, &session);
        if (result != PEER_OK) return result;
        if (!peer128_equal(&p->session, &session)) return PEER_STALE;
        *out = p->actor; return PEER_OK;
    }
    if (!local_pid(&r->config, local)) return PEER_INVALID;
    if (!r->config.alive(r->config.ctx, local)) return PEER_STALE;
    PeerActor actor = { .domain = r->config.self };
    if (local == r->config.door) { *out = actor; return PEER_OK; }
    PeerExport *empty = NULL;
    for (uint32_t i = 0; i < r->config.export_capacity; i++) {
        PeerExport *e = &r->config.exports[i];
        if (e->local == local) { actor.actor = e->actor; *out = actor; return PEER_OK; }
        if (!e->local && !empty) empty = e;
    }
    if (!r->next_export || r->next_export == UINT64_MAX) return PEER_EXHAUSTED;
    if (!empty) return PEER_FULL;
    if (!journal(r, UNDO_EXPORT, (uint32_t)(empty - r->config.exports))) return PEER_FULL;
    actor.actor = r->next_export++;
    *empty = (PeerExport){ .actor = actor.actor, .local = local };
    *out = actor; return PEER_OK;
}
static PeerResult actor_import(PeerRegistry *r, const PeerActor *actor, uint32_t *out) {
    if (!r || !out || !actor || !peer_domain_valid(&actor->domain)) return PEER_INVALID;
    if (peer_domain_equal(&actor->domain, &r->config.self)) {
        uint32_t local = actor->actor ? 0 : r->config.door;
        for (uint32_t i = 0; !local && i < r->config.export_capacity; i++)
            if (r->config.exports[i].actor == actor->actor) local = r->config.exports[i].local;
        if (!local || !r->config.alive(r->config.ctx, local)) return PEER_STALE;
        *out = local; return PEER_OK;
    }
    Peer128 session;
    PeerResult result = route(r, &actor->domain, &session);
    if (result != PEER_OK) return result;
    PeerProxy *empty = NULL;
    for (uint32_t i = 0; i < r->config.proxy_capacity; i++) {
        PeerProxy *p = &r->config.proxies[i];
        if (p->active && peer_actor_equal(&p->actor, actor)) {
            if (!peer128_equal(&p->session, &session)) return PEER_STALE; /* cleanup fence */
            *out = proxy_term(r, p); return PEER_OK;
        }
        if (!p->active && p->generation <= 4095 && !empty) empty = p;
    }
    if (!empty) return PEER_FULL;
    if (!journal(r, UNDO_PROXY, (uint32_t)(empty - r->config.proxies))) return PEER_FULL;
    empty->active = true; empty->actor = *actor; empty->session = session;
    *out = proxy_term(r, empty); return PEER_OK;
}
PeerResult peer_export_forget(PeerRegistry *r, uint32_t local) {
    if (r->transaction) return PEER_BUSY;
    if (r->config.door == local) r->config.door = T_ZEROPID;
    for (uint32_t i = 0; i < r->config.export_capacity; i++)
        if (r->config.exports[i].local == local) r->config.exports[i] = (PeerExport){0};
    return PEER_OK;
}
static void proxy_clear(PeerRegistry *r, PeerProxy *p) {
    p->active = false;
    if (++p->generation == 4096) r->retired_proxies++;
}
PeerResult peer_proxy_forget(PeerRegistry *r, uint32_t local) {
    if (r->transaction) return PEER_BUSY;
    PeerProxy *p = proxy_of(r, local);
    if (!p) return PEER_STALE;
    proxy_clear(r, p); return PEER_OK;
}
uint32_t peer_registry_session_down(PeerRegistry *r, const Peer128 *session) {
    if (r->transaction) return UINT32_MAX;
    uint32_t count = 0;
    for (uint32_t i = 0; i < r->config.proxy_capacity; i++) {
        PeerProxy *p = &r->config.proxies[i];
        if (p->active && peer128_equal(&p->session, session)) { proxy_clear(r, p); count++; }
    }
    return count;
}
uint32_t peer_registry_domain_down(PeerRegistry *r, const PeerDomain *domain) {
    if (r->transaction) return UINT32_MAX;
    uint32_t count = 0;
    for (uint32_t i = 0; i < r->config.proxy_capacity; i++) {
        PeerProxy *p = &r->config.proxies[i];
        if (p->active && peer_domain_equal(&p->actor.domain, domain)) { proxy_clear(r, p); count++; }
    }
    return count;
}
PeerResult peer_ref_export(const PeerRegistry *r, uint64_t compact, PeerRef *out) {
    if (!r || !out || !(compact & PEER_REF48_MAX)) return PEER_INVALID;
    uint32_t origin = (uint32_t)(compact >> 48);
    if (origin > r->origin_count) return PEER_STALE;
    *out = (PeerRef){ origin ? r->config.origins[origin-1] : r->config.self, compact & PEER_REF48_MAX };
    return PEER_OK;
}
static PeerResult ref_import(PeerRegistry *r, const PeerRef *ref, uint64_t *out) {
    if (!r || !out || !ref || !peer_domain_valid(&ref->domain) || !ref->serial) return PEER_INVALID;
    if (peer_domain_equal(&ref->domain, &r->config.self)) return PEER_FORGED;
    if (ref->serial > PEER_REF48_MAX) return PEER_CAPABILITY;
    uint32_t origin = 0;
    for (uint32_t i = 0; i < r->origin_count; i++)
        if (peer_domain_equal(&r->config.origins[i], &ref->domain)) { origin = i+1; break; }
    if (!origin) {
        if (r->origin_count == r->config.origin_capacity) return PEER_FULL;
        if (!journal(r, UNDO_ORIGIN, r->origin_count)) return PEER_FULL;
        r->config.origins[r->origin_count++] = ref->domain; origin = r->origin_count;
    }
    *out = (uint64_t)origin << 48 | ref->serial; return PEER_OK;
}

PeerResult peer_actor_export(PeerRegistry *r, uint32_t local, PeerActor *out) {
    return !r ? PEER_INVALID : r->transaction ? PEER_BUSY : actor_export(r, local, out);
}
PeerResult peer_actor_import(PeerRegistry *r, const PeerActor *actor, uint32_t *out) {
    return !r ? PEER_INVALID : r->transaction ? PEER_BUSY : actor_import(r, actor, out);
}
PeerResult peer_ref_import(PeerRegistry *r, const PeerRef *ref, uint64_t *out) {
    return !r ? PEER_INVALID : r->transaction ? PEER_BUSY : ref_import(r, ref, out);
}
PeerResult peer_transaction_export(PeerTransaction *t, uint32_t local, PeerActor *out) {
    return !t || !t->registry || t->registry->transaction != t ? PEER_INVALID : actor_export(t->registry, local, out);
}
PeerResult peer_transaction_import(PeerTransaction *t, const PeerActor *actor, uint32_t *out) {
    return !t || !t->registry || t->registry->transaction != t ? PEER_INVALID : actor_import(t->registry, actor, out);
}
PeerResult peer_transaction_ref(PeerTransaction *t, const PeerRef *ref, uint64_t *out) {
    return !t || !t->registry || t->registry->transaction != t ? PEER_INVALID : ref_import(t->registry, ref, out);
}
