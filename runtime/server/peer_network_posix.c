#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "peer_network.h"
#include "inbox_posix.h"
#include "budget.h"
#include "../dist/peer/heartbeat.h"
#if GOGO_PEER_TLS
#include "peer_discovery.h"
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { END_FREE, END_CONNECTING, END_TLS, END_UNKNOWN, END_HANDSHAKE, END_DISCOVERY, END_ACTIVE, END_CLOSING };
#define NONE UINT32_MAX
typedef struct PeerEnd {
    uint64_t generation, deadline, started;
    ServerPeerAddress address; /* dial target, seed contact or accepted source */
    uint32_t state, peer;
    uint8_t role; /* SERVER_PEER_ROLE_*, diagnostics only */
    int fd;
    bool initialized, prepared, attached, terminal, announced, cleaned, leave_sent;
    PeerSession session;
    PeerHeartbeat heartbeat;
    ServerConnection connection;
    ServerPeerInfo info;
#if GOGO_PEER_TLS
    ServerPeerTLSConnection *tls;
    int tls_fd; /* retained after reactor takes fd ownership */
    ServerPeerNetwork *network;
    ServerPeerDiscovery discovery;
    PeerMemberRecord *discovery_storage;
    size_t tls_charge, discovery_charge; /* budget charges held by this end */
    uint32_t seed_index;
    bool seed_dial, sync_counted, member_self;
#endif
} PeerEnd;
/* Last observed outcome and dial decision, diagnostics only. */
typedef struct Outcome {
    int32_t result; /* -1 until the first terminal outcome */
    uint8_t decision, reason;
    uint64_t result_at, decision_at;
} Outcome;
/* outbound: an end id (shard*capacity+slot) of shard 0. */
typedef struct SeedState { uint32_t outbound, failures; uint64_t retry_at; Outcome seen; } SeedState;
typedef struct MemberVersion { uint8_t digest[32]; uint64_t serial; } MemberVersion;
/* One per peer slot, in the control block (under its mu). outbound and
 * active are end ids (shard*capacity+slot); refs counts the ends of every
 * shard whose peer is this slot, until they are reaped. */
typedef struct Remote {
    PeerSessionLease lease;
    uint32_t outbound, active, failures, refs;
    uint64_t retry_at;
    bool dialer, used, fixed;
    ServerPeerAddress address;
    SeedState sync;
    Outcome seen;
    uint8_t source; /* SERVER_PEER_SOURCE_* of address */
    Peer128 active_boot; /* the active session's remote boot */
} Remote;
typedef struct Rival {
    Peer128 peer, active, rival; /* rival boot zero when rejected before HELLO */
    ServerPeerAddress address;
    uint64_t first, last, count;
    uint64_t proven_from; /* first observation against an ACTIVE first party */
    uint8_t state;
    bool authenticated; /* PeerID proven by the channel certificate */
    bool claimed; /* first party was an authenticating claimant, not active */
} Rival;
typedef struct Decision {
    Peer128 peer;
    ServerPeerAddress address;
    uint64_t first, last, count;
    int32_t result;
    uint8_t decision, reason, role;
} Decision;
/* An accepted descriptor passed from shard 0's listener to another shard
 * before anything was read from it; it holds one pending admission. */
typedef struct Handoff { int fd; ServerPeerAddress address; } Handoff;
/* Peer-keyed state of the process, shared by its I/O shards (design §7.2).
 * Everything here is guarded by mu unless marked otherwise; mu is also the
 * guard of every lease. A shard never holds mu while it calls a session
 * function (they enter the guard themselves) or a callback. */
struct ServerPeerControl {
    pthread_mutex_t mu;
    PeerLeaseGuard guard;
    const ServerPeerHost *host;
    const ServerPeerConfig *peers;
    uint32_t shards, peer_capacity, capacity; /* capacity: ends per shard */
    bool owned; /* created by its only network */
    uint64_t serial; /* atomic, bumped by unlock_changed: a shard re-plans its dials when it moved */
    uint64_t diag_serial; /* atomic */
    uint64_t diag_woken; /* mu: the diag_serial shard 0 was last woken for */
    uint64_t members_epoch; /* atomic copy of members.epoch */
    Remote *remote;
    Rival rivals[SERVER_PEER_RIVALS];
    Decision decisions[SERVER_PEER_DECISIONS];
    ServerPeerNetworkStats stats; /* counters changed under mu; reported by shard 0 */
    uint32_t pending; /* admitted handshakes on every shard, at most max_pending */
    uint32_t accepted; /* placement counter of accepted connections */
    ServerPeerNetwork *networks[SERVER_PEER_SHARDS_MAX];
    bool closed[SERVER_PEER_SHARDS_MAX]; /* takes no more hand-offs */
    Handoff *handoff; /* shards*max_pending */
    uint32_t handoff_count[SERVER_PEER_SHARDS_MAX]; /* atomic reads, written under mu */
    ServerBudget *rx_parent, *tx_parent, *tls_parent, *discovery_budget;
#if GOGO_PEER_TLS
    PeerMembers members;
    PeerMemberEntry *member_entries, *member_scratch;
    PeerMemberRecord local_member;
    SeedState seeds[SERVER_PEER_SEEDS];
    MemberVersion *member_versions;
    uint64_t *member_seen; /* per peer slot: the member versions its session has */
    uint64_t gossip_serial, gossip_epoch, peer_sync_at, members_now;
    uint64_t gossip_round; /* atomic: bumped when every shard has gossip to send */
    uint32_t discovery_live, seed_cursor;
#endif
};
struct ServerPeerNetwork {
    const ServerPeerHost *host;
    const ServerPeerConfig *peers;
    ServerPeerControl *control;
    ServerPeerNetworkConfig config;
    ServerPeerCallbacks callbacks;
    ServerReactor *reactor;
    ServerInbox *rx;
    PeerEnd *ends;
    uint32_t *active_end; /* per peer slot: this shard's active end, or NONE */
    Handoff *handoff_scratch; /* max_pending */
    ServerPollEvent *events;
    uint32_t shard, capacity, peer_capacity, watch_count, dial_cursor;
    int listener;
    uint64_t accept_at;
    bool stopped, stepping, failed, terminal_changed, quiesced, leaving;
    uint64_t leave_revision;
    uint32_t heartbeat_ms, heartbeat_timeout_ms;
    uint64_t last_return;
    uint64_t dial_seen, dial_due; /* control serial of the last dial plan, and its next deadline */
    bool dial_recheck; /* the last plan was limited by slots or admissions: plan every step */
    ServerPeerNetworkStats stats; /* this shard's counters, owner only */
#if GOGO_PEER_TLS
    uint64_t gossip_at, gossip_round_seen;
    uint32_t gossip_cursor;
    bool gossip_pending;
    ServerBudget *tls_budget;
    /* fd -> end slot of a TLS end, for the reactor's per-call callbacks:
     * open addressing, key -1 empty, tls_mask+1 >= 4*capacity. Entries are
     * hints checked against the end (state, tls, tls_fd), so an entry left
     * behind by a closed fd never answers for a reused one. */
    int *tls_keys;
    uint32_t *tls_slots, tls_mask;
#endif
};
static PeerResult write_frame(ServerPeerNetwork *, uint32_t slot, const PeerFrame *);
static PeerResult try_frame(ServerPeerNetwork *, PeerEnd *, const PeerFrame *, bool data);
static void leave_output(ServerPeerNetwork *);
static void pending_done_locked(ServerPeerNetwork *);
static uint64_t monotonic_ms(void) {
    struct timespec t; if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec*1000u + (uint64_t)t.tv_nsec/1000000u;
}
static uint64_t after(uint64_t now, uint32_t ms) { return now > UINT64_MAX-ms ? UINT64_MAX : now+ms; }
#define LOAD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
static void lock(ServerPeerControl *c) { pthread_mutex_lock(&c->mu); }
/* mu held. Shard 0 reports the shared diagnostics: another shard's change
 * to them wakes it (under mu, so shard 0's inbox cannot be freed meanwhile;
 * a shard leaves the block before freeing its inbox). */
static void diag_wake_locked(ServerPeerControl *c) {
    if (c->shards < 2 || !c->networks[0]) return;
    uint64_t serial = __atomic_load_n(&c->diag_serial, __ATOMIC_RELAXED);
    if (serial == c->diag_woken) return;
    c->diag_woken = serial; server_inbox_wake(c->networks[0]->rx);
}
static void unlock(ServerPeerControl *c) { diag_wake_locked(c); pthread_mutex_unlock(&c->mu); }
/* After a change that can start or stop a dial (a lease, a candidate's
 * address or attempts, the admission count): every shard re-plans. Only
 * such changes bump the serial; an unlock without one must not, or every
 * shard's plan would make every other shard plan again. */
static void unlock_changed(ServerPeerControl *c) {
    __atomic_add_fetch(&c->serial, 1, __ATOMIC_SEQ_CST);
    unlock(c);
}
static void guard_enter(void *ctx) { lock(ctx); }
static void guard_leave(void *ctx) { unlock_changed(ctx); }
uint32_t server_peer_shard_for(uint32_t shards, uint32_t index) {
    if (shards <= 1) return 0;
    uint32_t i = index % (2*shards-1);
    return i < shards-1 ? i+1 : i == shards-1 ? 0 : i-shards+1;
}
static uint32_t end_id(const ServerPeerNetwork *n, uint32_t slot) { return n->shard*n->capacity+slot; }
static bool own_peer(const ServerPeerNetwork *n, uint32_t peer) {
    return server_peer_shard_for(n->control->shards, peer) == n->shard;
}
#if GOGO_PEER_TLS
/* mu held: members times must not decrease across shards. */
static uint64_t members_now(ServerPeerControl *c) {
    uint64_t now = monotonic_ms(); if (now < c->members_now) now = c->members_now;
    c->members_now = now; return now;
}
static void members_touched(ServerPeerControl *c) { STORE(&c->members_epoch, c->members.epoch); }
#endif
/* mu held. */
static uint32_t remote_find(ServerPeerControl *c, const Peer128 *id) {
    for (uint32_t i = 0; i < c->peer_capacity; ++i)
        if (c->remote[i].used && peer128_equal(&c->remote[i].lease.peer, id)) return i;
    return NONE;
}
/* Diagnostics are bounded observations. Nothing below changes admission,
 * dialing or session state; it only records what those paths decided. */
static void diag_changed(ServerPeerControl *c) { __atomic_add_fetch(&c->diag_serial, 1, __ATOMIC_RELAXED); }
/* mu held. Aggregate by peer/decision/reason/result/role/IP; the least
 * recently seen entry is replaced when full. Periodic re-evaluations
 * refresh last only. */
static void decision_log(ServerPeerControl *c, const Peer128 *peer, const ServerPeerAddress *a, uint8_t role,
                         uint8_t decision, uint8_t reason, int32_t result, bool periodic, uint64_t now) {
    static const Peer128 none_peer; static const ServerPeerAddress none_address;
    if (!peer) peer = &none_peer;
    if (!a) a = &none_address;
    Decision *slot = NULL, *victim = NULL;
    for (unsigned i = 0; i < SERVER_PEER_DECISIONS && !slot; i++) {
        Decision *d = &c->decisions[i];
        if (d->count && d->decision == decision && d->reason == reason && d->result == result && d->role == role &&
            peer128_equal(&d->peer, peer) && !memcmp(d->address.ip, a->ip, 4)) slot = d;
        else if (!victim || (victim->count && (!d->count || d->last < victim->last))) victim = d;
    }
    if (!slot) {
        slot = victim;
        *slot = (Decision){.peer=*peer, .first=now, .result=result, .decision=decision, .reason=reason, .role=role};
    } else if (periodic) { slot->last = now; return; }
    slot->address = *a; slot->last = now;
    if (slot->count < UINT64_MAX) slot->count++;
    diag_changed(c);
}
/* mu held. A candidate's decision is logged when it changes; every allowed
 * dial is an event. */
static void candidate_decide(ServerPeerControl *c, uint32_t peer, uint8_t decision, uint8_t reason, uint64_t now) {
    Remote *p = &c->remote[peer];
    if (decision != SERVER_PEER_DECISION_ALLOWED && p->seen.decision == decision && p->seen.reason == reason) return;
    p->seen.decision = decision; p->seen.reason = reason; p->seen.decision_at = now;
    if (decision == SERVER_PEER_DECISION_DEFERRED) c->stats.dial_deferred++;
    if (decision == SERVER_PEER_DECISION_REFUSED) c->stats.dial_refused++;
    decision_log(c, &p->lease.peer, &p->address, SERVER_PEER_ROLE_DIAL, decision, reason, -1, false, now);
}
static void outcome(Outcome *o, PeerResult why, uint64_t now) { o->result = (int32_t)why; o->result_at = now; }
static bool rival_match(const Rival *r, const Peer128 *peer, const Peer128 *active, const Peer128 *rival,
                        const ServerPeerAddress *a) {
    return r->count && peer128_equal(&r->peer, peer) && peer128_equal(&r->active, active) &&
        peer128_equal(&r->rival, rival) && (peer128_valid(rival) || !memcmp(r->address.ip, a->ip, 4));
}
/* mu held. A connection claiming a PeerID whose lease is active or claimed.
 * The caller rejects it exactly as before; this records both instances. A
 * rival boot is known only after HELLO (HMAC, unauthenticated claim); mutual
 * TLS authenticates the PeerID but rejects before HELLO, so its boot is zero.
 * While the lease is only claimed, the first party is the authenticating
 * claimant (its boot is the lease's, on whichever shard it runs); such an
 * observation never proves concurrency by itself. Unauthenticated (HMAC)
 * rivals use at most half of the table and never evict an authenticated
 * entry; when that half is full they replace the least recently seen
 * unauthenticated entry, preferring one-shot claims. */
static void rival_seen(ServerPeerControl *c, uint32_t peer, const Peer128 *boot, bool authenticated,
                       const ServerPeerAddress *a, uint64_t now) {
    Remote *p = &c->remote[peer]; Peer128 active = {{0}}, rival = {{0}}; bool claimed = p->active == NONE;
    if (!claimed) active = p->active_boot;
    else if (p->lease.state == PEER_LEASE_CLAIMED || p->lease.state == PEER_LEASE_ACTIVE) active = p->lease.boot;
    if (boot) rival = *boot;
    c->stats.identity_conflicts++;
    Rival *slot = NULL, *empty = NULL, *old_single = NULL, *old_unverified = NULL, *old_verified = NULL;
    unsigned unverified = 0;
    for (unsigned i = 0; i < SERVER_PEER_RIVALS && !slot; ++i) {
        Rival *r = &c->rivals[i];
        if (rival_match(r, &p->lease.peer, &active, &rival, a) && r->authenticated == authenticated) { slot = r; break; }
        if (!r->count) { if (!empty) empty = r; continue; }
        Rival **oldest = r->authenticated ? &old_verified : &old_unverified;
        if (!*oldest || r->last < (*oldest)->last) *oldest = r;
        if (!r->authenticated && r->count == 1 && (!old_single || r->last < old_single->last)) old_single = r;
        unverified += !r->authenticated;
    }
    if (!slot) {
        /* One-shot unverified claims go first, so a flood of random boots
         * cannot displace a rival that keeps reconnecting. */
        Rival *unverified_victim = old_single ? old_single : old_unverified;
        if (authenticated) slot = empty ? empty : unverified_victim ? unverified_victim : old_verified;
        else slot = unverified >= SERVER_PEER_RIVALS/2 || !empty ? unverified_victim : empty;
        if (!slot) { c->stats.conflicts_dropped++; diag_changed(c); return; } /* never evict a verified entry */
        if (slot->count) c->stats.conflicts_dropped++;
        *slot = (Rival){.peer=p->lease.peer, .active=active, .rival=rival, .first=now, .claimed=claimed,
            .authenticated=authenticated,
            .state = peer128_valid(&rival) && peer128_equal(&rival, &active) ? SERVER_PEER_CONFLICT_SAME_BOOT : SERVER_PEER_CONFLICT_SUSPECT};
    }
    /* Only an observation against an ACTIVE first party can start a proof. */
    if (!claimed && !slot->proven_from) slot->proven_from = now;
    slot->address = *a; slot->last = now;
    if (slot->count < UINT64_MAX) slot->count++;
    diag_changed(c);
}
/* mu held. Called on an exact matching PONG: the probe left after the rival
 * was seen against this active session, so both were alive at once. A rival
 * whose claimed identity is only an unauthenticated HELLO is marked
 * UNVERIFIED, never CONCURRENT, and a rival with the active boot is not a
 * duplicate. */
static void rival_alive(ServerPeerControl *c, const ServerPeerInfo *info, uint64_t probe_sent) {
    for (unsigned i = 0; i < SERVER_PEER_RIVALS; ++i) {
        Rival *r = &c->rivals[i];
        if (!r->count || r->state != SERVER_PEER_CONFLICT_SUSPECT || !r->proven_from || probe_sent < r->proven_from ||
            !peer128_equal(&r->peer, &info->peer) || !peer128_equal(&r->active, &info->boot) ||
            (peer128_valid(&r->rival) && peer128_equal(&r->rival, &r->active))) continue;
        if (r->authenticated) { r->state = SERVER_PEER_CONFLICT_CONCURRENT; c->stats.conflicts_concurrent++; }
        else { r->state = SERVER_PEER_CONFLICT_UNVERIFIED; c->stats.conflicts_unverified++; }
        diag_changed(c);
    }
}
/* mu held. */
static void rival_session(ServerPeerControl *c, const ServerPeerInfo *info, bool up) {
    for (unsigned i = 0; i < SERVER_PEER_RIVALS; ++i) {
        Rival *r = &c->rivals[i];
        if (!r->count || !peer128_equal(&r->peer, &info->peer)) continue;
        bool suspect = r->state == SERVER_PEER_CONFLICT_SUSPECT || r->state == SERVER_PEER_CONFLICT_ENDED;
        if (!up) {
            if (r->state != SERVER_PEER_CONFLICT_SUSPECT || !peer128_equal(&r->active, &info->boot)) continue;
            r->state = SERVER_PEER_CONFLICT_ENDED;
        } else if (peer128_valid(&r->rival) && peer128_equal(&r->rival, &info->boot)) {
            /* The rival instance itself became active: a restart/takeover,
             * never a concurrent duplicate of itself. */
            r->claimed = false;
            if (!suspect) continue;
            r->state = SERVER_PEER_CONFLICT_REPLACED; c->stats.conflicts_replaced++;
        } else if (r->claimed && (!peer128_valid(&r->active) || peer128_equal(&r->active, &info->boot))) {
            /* The claimant activated. The rival was never seen against an
             * active session, so a later PONG proves nothing about it. */
            r->active = info->boot; r->claimed = false;
        } else if (!peer128_equal(&r->active, &info->boot) && suspect) {
            r->claimed = false; r->state = SERVER_PEER_CONFLICT_REPLACED; c->stats.conflicts_replaced++;
        } else continue;
        diag_changed(c);
    }
}
#if GOGO_PEER_TLS
/* mu held. */
static uint32_t remote_admit(ServerPeerControl *c, const Peer128 *id) {
    uint32_t found = remote_find(c, id); if (found != NONE) return found;
    if (!c->peers->discovery || peer128_equal(id, server_peer_host_id(c->host))) return NONE;
    for (uint32_t i = 0; i < c->peer_capacity; ++i) {
        Remote *p = &c->remote[i]; if (p->used || p->refs || p->lease.generation == UINT64_MAX || p->lease.next_dial == UINT64_MAX) continue;
        uint64_t generation = p->lease.generation, next_dial = p->lease.next_dial;
        memset(p, 0, sizeof *p); p->used = true; p->outbound = p->active = p->sync.outbound = NONE;
        p->lease = (PeerSessionLease){.peer=*id, .generation=generation, .next_dial=next_dial, .guard=&c->guard};
        p->seen.result = p->sync.seen.result = -1; p->source = SERVER_PEER_SOURCE_INBOUND; diag_changed(c);
        p->dialer = peer128_compare(server_peer_host_id(c->host), id) < 0; return i;
    }
    c->stats.member_rejected++;
    decision_log(c, id, NULL, SERVER_PEER_ROLE_DIAL, SERVER_PEER_DECISION_REFUSED, SERVER_PEER_REASON_PEER_SLOTS, -1, true, monotonic_ms());
    return NONE;
}
static PeerResult member_admit(const ServerPeerConfig *peers, const PeerMemberRecord *r) {
    for (unsigned i = 0; i < r->address_count; ++i)
        if (!server_peer_address_allowed(peers, r->addresses[i].ip)) return PEER_AUTH;
    return PEER_OK;
}
static PeerResult discovery_admit(void *ctx, const PeerMemberRecord *r) { return member_admit(((PeerEnd *)ctx)->network->peers, r); }
static PeerResult discovery_send(void *ctx, const uint8_t *data, size_t size) {
    PeerEnd *e = ctx;
    return server_reactor_write(e->network->reactor, e->connection, data, size) == SERVER_OK ? PEER_OK : PEER_FULL;
}
/* mu held. */
static bool candidate(ServerPeerControl *c, const Peer128 *id, uint64_t now) {
    for (unsigned i = 0; i < c->members.capacity; ++i) {
        PeerMemberEntry *e = &c->member_entries[i];
        if (e->used && !e->left && (e->connected || e->expires > now) && peer128_equal(&e->record.peer, id)) return true;
    }
    return false;
}
static uint64_t candidates_hash(const ServerPeerControl *c) {
    uint64_t h = 1469598103934665603u;
    for (uint32_t i = 0; i < c->peer_capacity; ++i) {
        const Remote *p = &c->remote[i];
        uint8_t key[8] = {p->used, p->source, p->address.ip[0], p->address.ip[1], p->address.ip[2], p->address.ip[3],
            (uint8_t)p->address.port, (uint8_t)(p->address.port >> 8)};
        for (unsigned j = 0; j < sizeof key; ++j) h = (h ^ key[j])*1099511628211u;
    }
    return h;
}
/* Shard 0: wakes the other shards to send the gossip a version change made. */
static void gossip_all(ServerPeerControl *c) {
    __atomic_add_fetch(&c->gossip_round, 1, __ATOMIC_SEQ_CST);
    for (uint32_t s = 1; s < c->shards; ++s) if (c->networks[s]) server_inbox_wake(c->networks[s]->rx);
}
/* Shard 0 only. */
static void reconcile(ServerPeerNetwork *n) {
    ServerPeerControl *c = n->control;
    if (!n->peers->discovery) return;
    lock(c); uint64_t now = members_now(c);
    if (peer_members_merge(&c->members, NULL, 0, NULL, now) != PEER_OK) { c->stats.member_rejected++; unlock(c); return; }
    members_touched(c); uint64_t start = candidates_hash(c);
    for (uint32_t i = 0; i < c->peer_capacity; ++i) {
        Remote *p = &c->remote[i];
        if (!p->used || p->fixed || p->outbound != NONE || p->active != NONE || p->sync.outbound != NONE ||
            p->lease.state != PEER_LEASE_FREE || p->lease.dial || candidate(c, &p->lease.peer, now)) continue;
        /* Seed dials (shard 0's own ends) keep a learned contact too. */
        bool retained = p->refs != 0;
        for (uint32_t j = 0; !retained && j < n->capacity; ++j) {
            PeerEnd *end = &n->ends[j];
            if (end->state && end->seed_dial && end->seed_index == n->peers->seed_count+i) retained = true;
        }
        if (!retained) { p->used = false; diag_changed(c); } /* keep lease counters even across PeerID reuse */
    }
    c->stats.members = 0; uint64_t before = candidates_hash(c);
    for (unsigned i = 0; i < c->members.capacity; ++i) {
        PeerMemberEntry *e = &c->member_entries[i];
        if (!e->used || e->left || (!e->connected && e->expires <= now)) continue;
        c->stats.members++;
        if (peer128_equal(&e->record.peer, server_peer_host_id(c->host))) continue;
        uint32_t slot = remote_admit(c, &e->record.peer); if (slot == NONE) continue;
        Remote *p = &c->remote[slot];
        bool exact_active = p->active != NONE && peer128_equal(&e->record.boot, &p->active_boot);
        if (!p->fixed && (exact_active || (p->active == NONE && p->outbound == NONE))) {
            memcpy(p->address.ip, e->record.addresses[0].ip, 4); p->address.port = e->record.addresses[0].port;
            p->source = e->verified ? SERVER_PEER_SOURCE_OWNER : SERVER_PEER_SOURCE_RELAY;
        }
    }
    if (candidates_hash(c) != before) diag_changed(c); /* two boots may rewrite one slot within a pass */
    bool changed = false;
    if (c->gossip_epoch != c->members.epoch) {
        c->gossip_epoch = c->members.epoch;
        for (unsigned i = 0; i < c->members.capacity; ++i) {
            PeerMemberEntry *e = &c->member_entries[i]; MemberVersion *v = &c->member_versions[i];
            if (!e->used || e->left || (!e->connected && e->expires <= now)) { memset(v->digest, 0, 32); continue; }
            uint8_t digest[32];
            if (peer_members_digest(&e->record, 1, digest) != PEER_OK || !memcmp(digest, v->digest, 32)) continue;
            if (c->gossip_serial == UINT64_MAX) continue; /* no aliasing of delivered versions */
            memcpy(v->digest, digest, 32); v->serial = ++c->gossip_serial;
            changed = true;
        }
    }
    if (changed) { n->gossip_pending = true; gossip_all(c); }
    /* Only a candidate that came, went or moved can start or stop a dial. */
    if (candidates_hash(c) != start) unlock_changed(c);
    else unlock(c);
}
/* mu held. */
static SeedState *sync_state(ServerPeerControl *c, uint32_t index) {
    if (index < c->peers->seed_count) return &c->seeds[index];
    index -= c->peers->seed_count;
    return index < c->peer_capacity ? &c->remote[index].sync : NULL;
}
/* mu held. */
static bool sync_contact(ServerPeerControl *c, uint32_t index, ServerPeerSeed *out) {
    if (index < c->peers->seed_count) { *out = c->peers->seeds[index]; return true; }
    index -= c->peers->seed_count;
    if (index >= c->peer_capacity) return false;
    Remote *p = &c->remote[index]; if (!p->used || !p->address.port) return false;
    /* A configured seed already provides periodic synchronization for this
     * exact endpoint. A changed learned endpoint remains eligible. */
    for (uint32_t i = 0; i < c->peers->seed_count; ++i) {
        const ServerPeerSeed *s = &c->peers->seeds[i];
        if (s->address.port == p->address.port && !memcmp(s->address.ip, p->address.ip, 4) &&
            (!peer128_valid(&s->id) || peer128_equal(&s->id, &p->lease.peer))) return false;
    }
    *out = (ServerPeerSeed){p->lease.peer, p->address}; return true;
}
/* mu held. */
static void seed_retry(ServerPeerNetwork *n, PeerEnd *e) {
    ServerPeerControl *c = n->control;
    if (!e->seed_dial) return;
    SeedState *s = sync_state(c, e->seed_index); if (!s) return;
    if (s->outbound != end_id(n, (uint32_t)(e-n->ends))) return;
    s->outbound = NONE;
    uint32_t delay;
    if (e->discovery.committed) { s->failures = 0; delay = server_peer_discovery_interval(n->peers); }
    else { if (s->failures < 8) ++s->failures; delay = 250u << (s->failures-1); if (delay > 30000) delay = 30000; }
    uint32_t phase = server_peer_host_boot(n->host)->bytes[0]+e->seed_index*17+s->failures;
    s->retry_at = after(monotonic_ms(), delay/2+phase%(delay/2+1));
}
#endif
#if GOGO_PEER_TLS
static uint32_t tls_home(const ServerPeerNetwork *n, int fd) {
    return (uint32_t)(((uint64_t)(uint32_t)fd*0x9E3779B97F4A7C15ull) >> 32) & n->tls_mask;
}
/* The newest TLS end for this fd (a reused fd replaces the old entry). */
static void tls_index_put(ServerPeerNetwork *n, int fd, uint32_t slot) {
    uint32_t i = tls_home(n, fd);
    while (n->tls_keys[i] != -1 && n->tls_keys[i] != fd) i = (i+1) & n->tls_mask;
    n->tls_keys[i] = fd; n->tls_slots[i] = slot;
}
/* Only if the entry still names this end; backward-shift deletion. */
static void tls_index_drop(ServerPeerNetwork *n, int fd, uint32_t slot) {
    uint32_t i = tls_home(n, fd);
    while (n->tls_keys[i] != fd) { if (n->tls_keys[i] == -1) return; i = (i+1) & n->tls_mask; }
    if (n->tls_slots[i] != slot) return;
    for (uint32_t j = i;;) {
        j = (j+1) & n->tls_mask;
        if (n->tls_keys[j] == -1) break;
        uint32_t h = tls_home(n, n->tls_keys[j]);
        if (i <= j ? (h <= i || h > j) : (h <= i && h > j)) { n->tls_keys[i] = n->tls_keys[j]; n->tls_slots[i] = n->tls_slots[j]; i = j; }
    }
    n->tls_keys[i] = -1;
}
static ServerPeerTLSConnection *tls_fd(ServerPeerNetwork *n, int fd) {
    for (uint32_t i = tls_home(n, fd); n->tls_keys[i] != -1; i = (i+1) & n->tls_mask) {
        if (n->tls_keys[i] != fd) continue;
        PeerEnd *e = &n->ends[n->tls_slots[i]];
        /* Retiring TLS objects can outlive their fd, which may be reused. */
        return e->state != END_FREE && e->state != END_CLOSING && e->tls && e->tls_fd == fd ? e->tls : NULL;
    }
    return NULL;
}
static ssize_t tls_read(void *ctx, int fd, void *data, size_t size) { return server_peer_tls_read(tls_fd(ctx, fd), data, size); }
static ssize_t tls_write(void *ctx, int fd, const void *data, size_t size) { return server_peer_tls_write(tls_fd(ctx, fd), data, size); }
static uint32_t tls_events(void *ctx, int fd, uint32_t app) { return server_peer_tls_events(tls_fd(ctx, fd), app); }
static uint32_t tls_ready(void *ctx, int fd, uint32_t events) { return server_peer_tls_ready(tls_fd(ctx, fd), events); }
static bool tls_pending(void *ctx, int fd) { return server_peer_tls_pending(tls_fd(ctx, fd)); }
#endif
static bool token_equal(const ServerPeerToken *a, const ServerPeerToken *b) {
    return a && b && a->peer == b->peer && a->generation && a->generation == b->generation && peer128_equal(&a->session, &b->session);
}
static int socket_flags(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || fcntl(fd, F_SETFD, FD_CLOEXEC)) return -1;
    return 0;
}
static int new_socket(void) {
#ifdef __linux__
    return socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && socket_flags(fd)) { int err = errno; close(fd); errno = err; return -1; }
    return fd;
#endif
}
static struct sockaddr_in address(const ServerPeerAddress *a) {
    struct sockaddr_in s = {.sin_family = AF_INET, .sin_port = htons(a->port)};
    memcpy(&s.sin_addr, a->ip, 4); return s;
}
void server_peer_network_defaults(ServerPeerNetworkConfig *c) {
    memset(c, 0, sizeof *c); server_reactor_defaults(&c->reactor);
    c->reactor.prefix_bytes = 4; c->reactor.max_frame_bytes = c->reactor.max_write_bytes = PEER_FRAME_MAX;
    c->rx_items = 4096; c->rx_bytes = 16u*1024u*1024u;
    c->capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48 | PEER_CAP_REF64 | PEER_CAP_HEARTBEAT | PEER_CAP_LEAVE;
    c->required = PEER_CAP_IDENTITY;
    c->command_fd = -1;
}
/* mu held. */
static void retry(ServerPeerNetwork *n, uint32_t peer) {
    Remote *p = &n->control->remote[peer];
    if (p->failures < 8) p->failures++;
    /* Bounded exponential backoff with per-process/peer phase jitter. This
     * scheduling hash is not used for identities, nonce or authentication. */
    uint32_t cap = 250u << (p->failures-1), hash = p->failures;
    if (cap > 30000) cap = 30000;
    const Peer128 *boot = server_peer_host_boot(n->host);
    for (unsigned i = 0; i < 16; i++) hash = (hash ^ boot->bytes[i] ^ p->lease.peer.bytes[i])*16777619u;
    p->retry_at = after(monotonic_ms(), cap/2 + hash % (cap/2+1));
}
static void end_fail(ServerPeerNetwork *n, uint32_t slot, PeerResult why) {
    ServerPeerControl *c = n->control; PeerEnd *e = &n->ends[slot];
    if (e->state == END_FREE || e->state == END_CLOSING) return;
    if (why == PEER_PROFILE) n->stats.profile_rejected++;
    uint64_t now = monotonic_ms(); diag_changed(c);
    bool was_active = e->state == END_ACTIVE;
    if (!was_active) {
        assert(n->stats.pending); n->stats.pending--;
        if (why == PEER_TIMEOUT) n->stats.pending_timeouts++;
    } else {
        assert(n->stats.active); n->stats.active--;
        if (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT) n->stats.heartbeat_active--;
    }
    e->state = END_CLOSING;
    if (e->fd >= 0) {
        (void)server_reactor_watch(n->reactor, slot+1, e->fd, e->generation, 0);
        close(e->fd); e->fd = -1;
    }
    if (e->attached) server_reactor_close(n->reactor, e->connection);
    if (e->initialized) peer_session_fail(&e->session, why); /* enters the lease guard */
    if (e->peer < n->peer_capacity && n->active_end[e->peer] == slot) n->active_end[e->peer] = NONE;
    uint32_t id = end_id(n, slot);
    lock(c);
    if (!was_active) pending_done_locked(n);
#if GOGO_PEER_TLS
    else if (n->peers->discovery && e->member_self) {
        PeerMemberSource source = {e->info.peer, e->info.boot};
        (void)peer_members_pin(&c->members, &source, false, members_now(c)); members_touched(c);
    }
#endif
    if (e->peer < n->peer_capacity) {
        Remote *p = &c->remote[e->peer];
        if (p->outbound == id) { p->outbound = NONE; retry(n, e->peer); }
        if (p->active == id) p->active = NONE;
        if (p->outbound == NONE && p->active == NONE) outcome(&p->seen, why, now);
    }
    if (e->announced) {
        n->stats.disconnected++; n->stats.cleanup_waiting++;
        rival_session(c, &e->info, false);
    } else {
        bool failed = true;
#if GOGO_PEER_TLS
        bool synced = e->discovery.committed || e->discovery.acknowledged;
        failed = !synced;
        if (!synced) n->stats.rejected++;
        if ((e->seed_dial || e->discovery.initialized) && !synced) n->stats.discovery_failed++;
        if (e->seed_dial) {
            SeedState *s = sync_state(c, e->seed_index);
            if (s && s->outbound == id) outcome(&s->seen, synced ? PEER_OK : why, now);
        }
        seed_retry(n, e);
#else
        n->stats.rejected++;
#endif
        if (failed) {
            const Peer128 *peer_id = e->peer < n->peer_capacity ? &c->remote[e->peer].lease.peer : NULL;
#if GOGO_PEER_TLS
            Peer128 learned;
            if (!peer_id && e->tls && server_peer_tls_identity(e->tls, &learned)) peer_id = &learned;
#endif
            decision_log(c, peer_id, &e->address, e->role, SERVER_PEER_DECISION_FAILED, SERVER_PEER_REASON_RESULT, (int32_t)why, false, now);
        }
    }
    unlock_changed(c);
    if (e->announced) n->callbacks.down(n->callbacks.ctx, n, &e->info, why);
    /* Raw TLS/connect failures have no framed inbox terminal. A reactor
     * wake alone is drained at poll entry, so retain this owner-side latch. */
    n->terminal_changed = true;
}
#if GOGO_PEER_TLS
/* Charged before allocation, returned after the TLS object/storage is freed. */
static void end_uncharge(ServerPeerNetwork *n, PeerEnd *e) {
    if (e->tls_charge) server_budget_release(n->tls_budget, e->tls_charge, 1);
    if (e->discovery_charge) server_budget_release(n->control->discovery_budget, e->discovery_charge, 1);
    e->tls_charge = e->discovery_charge = 0;
}
#endif
/* Actor frames (SEND..KILL) are DATA; handshake, heartbeat, credit, LEAVE,
 * membership and discovery frames are CONTROL. The type is the first body
 * byte of a v2 frame; HELLO and discovery bodies start with 'G'. */
static bool rx_data(uint8_t type) { return type >= PEER_SEND && type <= PEER_KILL; }
static void reap(ServerPeerNetwork *n) {
    ServerPeerControl *c = n->control;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i]; if (e->state != END_CLOSING) continue;
        if (e->prepared && (!e->terminal || server_inbox_session_held(n->rx, i, e->generation))) continue;
        if (e->attached && !server_reactor_retired(n->reactor, e->connection)) continue;
        if (e->announced && !e->cleaned) continue;
        if (e->initialized && e->session.generation) {
            PeerResult r = peer_lease_cleaned(e->session.lease, e->session.generation, &e->session.wire.negotiated.session);
            assert(r == PEER_OK); (void)r;
        }
        if (e->announced) { assert(n->stats.cleanup_waiting); n->stats.cleanup_waiting--; }
        bool shared = e->peer < n->peer_capacity;
#if GOGO_PEER_TLS
        if (e->tls) tls_index_drop(n, e->tls_fd, i);
        server_peer_tls_connection_free(e->tls);
        if (e->discovery_storage) { free(e->discovery_storage); shared = true; }
        end_uncharge(n, e);
#endif
        if (shared) {
            lock(c);
            if (e->peer < n->peer_capacity) { assert(c->remote[e->peer].refs); c->remote[e->peer].refs--; }
#if GOGO_PEER_TLS
            if (e->discovery_storage) { assert(c->discovery_live); --c->discovery_live; }
#endif
            unlock(c);
        }
        uint64_t generation = e->generation;
        memset(e, 0, sizeof *e); e->generation = generation; e->fd = -1; diag_changed(c);
    }
}
/* mu held. A new end on this shard. reserved: the admission was counted
 * already (an accepted descriptor passed from shard 0). */
static uint32_t end_new_locked(ServerPeerNetwork *n, uint32_t state, uint32_t peer, uint64_t now, bool reserved) {
    ServerPeerControl *c = n->control;
    if (!reserved && c->pending >= n->peers->max_pending) return NONE;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state || e->generation == UINT64_MAX) continue;
        e->generation++; e->state = state; e->peer = peer; e->fd = -1; e->started = now;
        e->role = state == END_CONNECTING ? SERVER_PEER_ROLE_DIAL : SERVER_PEER_ROLE_ACCEPT;
        if (peer < n->peer_capacity) { e->address = c->remote[peer].address; c->remote[peer].refs++; }
        diag_changed(c);
#if GOGO_PEER_TLS
        e->network = n; e->seed_index = NONE;
#endif
        e->deadline = after(now, state == END_CONNECTING ? n->peers->connect_ms : n->peers->handshake_ms);
        if (!reserved) c->pending++;
        n->stats.pending++; return i;
    }
    return NONE;
}
/* mu held: one admission ends. A shard whose dial plan waited for a free
 * admission re-plans at its next step; wake the others for it. */
static void pending_done_locked(ServerPeerNetwork *n) {
    ServerPeerControl *c = n->control; assert(c->pending);
    if (c->pending-- < n->peers->max_pending) return;
    for (uint32_t s = 0; s < c->shards; ++s) if (s != n->shard && c->networks[s]) server_inbox_wake(c->networks[s]->rx);
}
/* mu held: e->peer becomes a slot, so the slot stays used while e lives. */
static void end_peer_locked(ServerPeerNetwork *n, PeerEnd *e, uint32_t peer) {
    assert(e->peer == NONE && peer < n->peer_capacity); e->peer = peer; n->control->remote[peer].refs++;
}
static bool attach(ServerPeerNetwork *n, uint32_t slot, int fd) {
    PeerEnd *e = &n->ends[slot]; ServerProducer *producer = NULL; int one = 1;
    if (socket_flags(fd) || setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one)) goto fail;
    if (server_inbox_session_open(n->rx, slot, e->generation) != SERVER_OK) goto fail;
    e->prepared = true;
    if (server_producer_new(n->rx, 1, &producer) != SERVER_OK) goto prepared;
    ServerTag tag = {.session_slot = slot, .session_generation = e->generation};
    if (server_reactor_attach(n->reactor, fd, producer, &tag, &e->connection) != SERVER_OK) goto prepared;
    e->attached = true; server_reactor_resume(n->reactor, e->connection); return true;
prepared:
    (void)server_inbox_session_end(n->rx, slot, e->generation, SERVER_END_LOCAL);
    server_producer_free(producer);
fail:
    close(fd); end_fail(n, slot, PEER_CLOSED); return false;
}
#if GOGO_PEER_TLS
static void discovery_start(ServerPeerNetwork *n, uint32_t slot) {
    ServerPeerControl *c = n->control; PeerEnd *e = &n->ends[slot];
    if (!n->peers->discovery) { end_fail(n, slot, PEER_FULL); return; }
    size_t storage = c->members.capacity*sizeof *e->discovery_storage;
    PeerResult r = PEER_OK;
    lock(c);
    if (c->discovery_live >= server_peer_discovery_capacity(n->peers)) r = PEER_FULL;
    else if (c->discovery_budget && server_budget_reserve(c->discovery_budget, SERVER_BUDGET_CONTROL, storage, 1) != SERVER_OK) r = PEER_FULL;
    else {
        if (c->discovery_budget) e->discovery_charge = storage;
        e->discovery_storage = calloc(c->members.capacity, sizeof *e->discovery_storage);
        if (!e->discovery_storage) r = PEER_NOMEM;
        else {
            ++c->discovery_live;
            ServerPeerDiscoveryConfig dc = {.credentials=server_peer_host_tls(n->host), .channel=e->tls,
                .members=&c->members, .local=c->local_member, .storage=e->discovery_storage,
                .capacity=c->members.capacity, .timeout_ms=n->peers->handshake_ms,
                .client=e->seed_dial, .ctx=e, .admit=discovery_admit, .send=discovery_send};
            r = server_peer_discovery_init(&e->discovery, &dc, members_now(c));
        }
    }
    unlock(c);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    e->state = END_DISCOVERY; e->deadline = e->discovery.deadline; diag_changed(c);
    int fd = e->fd;
    (void)server_reactor_watch(n->reactor, slot+1, fd, e->generation, 0); e->fd = -1;
    (void)attach(n, slot, fd);
}
static void tls_progress(ServerPeerNetwork *n, uint32_t slot, uint64_t now) {
    ServerPeerControl *c = n->control; PeerEnd *e = &n->ends[slot];
    if (now >= e->deadline) { end_fail(n, slot, PEER_TIMEOUT); return; }
    PeerResult r = server_peer_tls_handshake(e->tls);
    now = monotonic_ms();
    if (now >= e->deadline) { end_fail(n, slot, PEER_TIMEOUT); return; }
    if (r == PEER_BUSY) {
        if (server_reactor_watch(n->reactor, slot+1, e->fd, e->generation,
            server_peer_tls_handshake_events(e->tls)) != SERVER_OK) end_fail(n, slot, PEER_CLOSED);
        return;
    }
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    if (server_peer_tls_mode(e->tls) == SERVER_PEER_TLS_DISCOVERY) { discovery_start(n, slot); return; }
    Peer128 identity;
    if (!server_peer_tls_identity(e->tls, &identity)) { end_fail(n, slot, PEER_AUTH); return; }
    lock(c);
    if (e->peer == NONE) {
        uint32_t peer = remote_admit(c, &identity);
        if (peer == NONE || c->remote[peer].dialer) r = PEER_AUTH;
        else end_peer_locked(n, e, peer);
    }
    PeerSessionLease *lease = NULL;
    if (r == PEER_OK) {
        lease = &c->remote[e->peer].lease;
        /* The lease is read under the guard: the active session may live on
         * another shard (design §7.2). */
        if (lease->state == PEER_LEASE_ACTIVE || lease->state == PEER_LEASE_CLAIMED) {
            rival_seen(c, e->peer, NULL, true, &e->address, now); r = PEER_CONFLICT;
        }
    }
    unlock(c);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    r = server_peer_host_session_tls(n->host, lease, e->tls, n->config.capabilities, n->config.required, now, &e->session);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    e->initialized = true; e->state = END_HANDSHAKE; diag_changed(c);
    e->session.deadline = e->deadline; /* one deadline covers TLS and HELLO/READY */
    int fd = e->fd;
    (void)server_reactor_watch(n->reactor, slot+1, fd, e->generation, 0); e->fd = -1;
    (void)attach(n, slot, fd);
}
static void tls_start(ServerPeerNetwork *n, uint32_t slot, int fd, bool dialer, uint64_t now) {
    ServerPeerControl *c = n->control;
    PeerEnd *e = &n->ends[slot]; e->fd = fd; e->tls_fd = fd; e->state = END_TLS; diag_changed(c);
    e->deadline = after(now, n->peers->handshake_ms);
    int one = 1;
    ServerResult result = SERVER_IO;
    size_t charge = n->config.tls_connection_bytes;
    if (n->tls_budget && charge && server_budget_reserve(n->tls_budget, SERVER_BUDGET_CONTROL, charge, 1) != SERVER_OK) {
        end_fail(n, slot, PEER_FULL); return; /* end_fail closes the fd */
    }
    if (n->tls_budget) e->tls_charge = charge;
    if (!socket_flags(fd) && !setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one)) {
        if (e->seed_dial) {
            ServerPeerSeed contact; lock(c); bool known = sync_contact(c, e->seed_index, &contact); unlock(c);
            if (known)
                result = server_peer_tls_seed_new(server_peer_host_tls(n->host), fd, peer128_valid(&contact.id) ? &contact.id : NULL,
                    &n->config.reactor.socket_ops, &e->tls);
        } else {
            Peer128 expected = {{0}};
            if (dialer) { lock(c); expected = c->remote[e->peer].lease.peer; unlock(c); }
            result = server_peer_tls_connection_new(server_peer_host_tls(n->host), fd, dialer,
                dialer ? &expected : NULL, &n->config.reactor.socket_ops, &e->tls);
        }
    }
    if (result != SERVER_OK) {
        end_fail(n, slot, PEER_CLOSED); return;
    }
    tls_index_put(n, fd, slot);
    tls_progress(n, slot, now);
}
#endif
static void connected(ServerPeerNetwork *n, uint32_t slot, uint64_t now) {
    PeerEnd *e = &n->ends[slot]; int fd = e->fd;
    (void)server_reactor_watch(n->reactor, slot+1, fd, e->generation, 0); e->fd = -1;
#if GOGO_PEER_TLS
    if (n->peers->security == PEER_TLS) { tls_start(n, slot, fd, true, now); return; }
#endif
    /* The lease pointer is stable; init enters its guard. */
    PeerResult result = server_peer_host_session_init_required(n->host, &n->control->remote[e->peer].lease,
        n->config.capabilities, n->config.required, now, &e->session);
    if (result != PEER_OK) { close(fd); end_fail(n, slot, result); return; }
    e->initialized = true; e->state = END_HANDSHAKE; e->deadline = e->session.deadline; diag_changed(n->control);
    (void)attach(n, slot, fd);
}
static bool dialable(const Remote *p) {
    return p->used && p->address.port && p->dialer && p->outbound == NONE && p->lease.state == PEER_LEASE_FREE;
}
/* This shard's peers (server_peer_shard_for). Planned under one lock only
 * when the control block changed since the last plan or a deadline came;
 * the sockets are opened after it. Round-robin start, at most eight new
 * attempts per pass: an inbound flood cannot consume the whole owner pass
 * or trigger unbounded dials. */
static void dial(ServerPeerNetwork *n, uint64_t now) {
    ServerPeerControl *c = n->control;
    if (!n->dial_recheck && LOAD(&c->serial) == n->dial_seen && now < n->dial_due) return;
    uint32_t count = n->peer_capacity, start = n->dial_cursor, started = 0, slots[8];
    uint8_t blocked = SERVER_PEER_REASON_NONE;
    bool available = false;
    for (uint32_t i = 0; i < n->capacity; i++) if (!n->ends[i].state && n->ends[i].generation != UINT64_MAX) available = true;
    lock(c); n->stats.dial_plans++;
    for (uint32_t j = 0; j < count; j++) {
        uint32_t peer = (start+j) % count; Remote *p = &c->remote[peer];
        if (!own_peer(n, peer)) continue;
        if (!blocked && started == 8) blocked = SERVER_PEER_REASON_PASS_LIMIT;
        if (!blocked) n->dial_cursor = (peer+1) % count;
        if (!p->used || !p->address.port || !p->dialer || p->outbound != NONE || p->active != NONE) continue;
        /* Once the budget stops this pass, only record why the rest wait;
         * the dial order and cursor stay exactly as before. */
        if (p->lease.state != PEER_LEASE_FREE) { candidate_decide(c, peer, SERVER_PEER_DECISION_DEFERRED, SERVER_PEER_REASON_CLEANUP, now); continue; }
        if (now < p->retry_at) { candidate_decide(c, peer, SERVER_PEER_DECISION_DEFERRED, SERVER_PEER_REASON_BACKOFF, now); continue; }
        if (blocked) { candidate_decide(c, peer, SERVER_PEER_DECISION_DEFERRED, blocked, now); continue; }
        uint32_t slot = end_new_locked(n, END_CONNECTING, peer, now, false);
        if (slot == NONE) {
            blocked = c->pending >= n->peers->max_pending ? SERVER_PEER_REASON_PENDING_FULL : SERVER_PEER_REASON_SLOTS_FULL;
            candidate_decide(c, peer, SERVER_PEER_DECISION_DEFERRED, blocked, now); continue;
        }
        candidate_decide(c, peer, SERVER_PEER_DECISION_ALLOWED, SERVER_PEER_REASON_NONE, now);
        p->outbound = end_id(n, slot); n->stats.dial_attempts++; slots[started++] = slot;
    }
    /* The next deadline of a waiting peer, as the step's wait used to scan. */
    uint64_t due = UINT64_MAX;
    bool open = available && c->pending < n->peers->max_pending;
    n->dial_recheck = blocked || !open;
    if (blocked) due = now;
    else if (open)
        for (uint32_t i = 0; i < count; i++)
            if (own_peer(n, i) && dialable(&c->remote[i]) && c->remote[i].retry_at < due) due = c->remote[i].retry_at;
    /* A started dial took an admission and an outbound end: the others
     * re-plan. The serial is read under the lock, so a change by another
     * shard after it still moves it past dial_seen. */
    if (started) __atomic_add_fetch(&c->serial, 1, __ATOMIC_SEQ_CST);
    n->dial_due = due; n->dial_seen = LOAD(&c->serial); unlock(c);
    for (uint32_t k = 0; k < started; k++) {
        uint32_t slot = slots[k]; PeerEnd *e = &n->ends[slot];
        e->fd = new_socket();
        if (e->fd < 0) { end_fail(n, slot, PEER_CLOSED); continue; }
        struct sockaddr_in addr = address(&e->address);
        if (connect(e->fd, (struct sockaddr *)&addr, sizeof addr) == 0) connected(n, slot, now);
        else if (errno != EINPROGRESS || server_reactor_watch(n->reactor, slot+1, e->fd, e->generation, SERVER_WRITE) != SERVER_OK)
            end_fail(n, slot, PEER_CLOSED);
    }
}
#if GOGO_PEER_TLS
/* mu held; shard 0, which owns every seed dial. */
static bool seed_available(ServerPeerNetwork *n) {
    ServerPeerControl *c = n->control;
    if (!n->peers->discovery || c->discovery_live >= server_peer_discovery_capacity(n->peers)) return false;
    uint32_t attempts = 0;
    for (uint32_t i = 0; i < n->capacity; ++i)
        if (n->ends[i].state && n->ends[i].state != END_CLOSING && n->ends[i].seed_dial) ++attempts;
    return attempts < server_peer_discovery_capacity(n->peers);
}
/* mu held. Decisions are recorded for configured seeds; learned anti-entropy
 * contacts report through their candidate entry instead of flooding the
 * journal. */
static void seed_decide(ServerPeerControl *c, uint32_t index, uint8_t decision, uint8_t reason, uint64_t now) {
    if (index >= c->peers->seed_count) return;
    SeedState *s = &c->seeds[index]; const ServerPeerSeed *x = &c->peers->seeds[index];
    if (decision != SERVER_PEER_DECISION_ALLOWED && s->seen.decision == decision && s->seen.reason == reason) return;
    s->seen.decision = decision; s->seen.reason = reason; s->seen.decision_at = now;
    if (decision == SERVER_PEER_DECISION_DEFERRED) c->stats.dial_deferred++;
    decision_log(c, &x->id, &x->address, SERVER_PEER_ROLE_SEED, decision, reason, -1, false, now);
}
/* Shard 0 only. */
static void dial_seeds(ServerPeerNetwork *n, uint64_t now) {
    ServerPeerControl *c = n->control;
    if (!n->peers->discovery) return;
    lock(c);
    if (!seed_available(n)) {
        for (uint32_t i = 0; i < n->peers->seed_count; ++i)
            if (c->seeds[i].outbound == NONE && now >= c->seeds[i].retry_at)
                seed_decide(c, i, SERVER_PEER_DECISION_DEFERRED, SERVER_PEER_REASON_DISCOVERY_FULL, now);
        unlock(c); return;
    }
    uint32_t count = n->peers->seed_count+n->peer_capacity, start = c->seed_cursor, slot = NONE;
    ServerPeerSeed contact;
    for (uint32_t j = 0; j < count; ++j) {
        uint32_t i = (start+j)%count; SeedState *s = sync_state(c, i);
        c->seed_cursor = (i+1)%count;
        if (i >= n->peers->seed_count && now < c->peer_sync_at) continue;
        if (!sync_contact(c, i, &contact)) continue;
        if (s->outbound != NONE) continue;
        if (now < s->retry_at) { seed_decide(c, i, SERVER_PEER_DECISION_DEFERRED, SERVER_PEER_REASON_BACKOFF, now); continue; }
        slot = end_new_locked(n, END_CONNECTING, NONE, now, false);
        if (slot == NONE) {
            seed_decide(c, i, SERVER_PEER_DECISION_DEFERRED, c->pending >= n->peers->max_pending ?
                SERVER_PEER_REASON_PENDING_FULL : SERVER_PEER_REASON_SLOTS_FULL, now);
            break;
        }
        seed_decide(c, i, SERVER_PEER_DECISION_ALLOWED, SERVER_PEER_REASON_NONE, now);
        PeerEnd *e = &n->ends[slot]; e->seed_dial = true; e->seed_index = i; s->outbound = end_id(n, slot);
        e->role = SERVER_PEER_ROLE_SEED; e->address = contact.address;
        n->stats.discovery_attempts++;
        if (i >= n->peers->seed_count) {
            uint32_t interval = (server_peer_discovery_interval(n->peers)+2)/3;
            c->peer_sync_at = after(now, interval); n->stats.anti_entropy_attempts++;
        }
        break; /* configured seeds and learned contacts share one bounded pool */
    }
    unlock(c);
    if (slot == NONE) return;
    PeerEnd *e = &n->ends[slot]; e->fd = new_socket();
    if (e->fd < 0) { end_fail(n, slot, PEER_CLOSED); return; }
    struct sockaddr_in a = address(&e->address);
    if (!connect(e->fd, (struct sockaddr *)&a, sizeof a)) connected(n, slot, now);
    else if (errno != EINPROGRESS || server_reactor_watch(n->reactor, slot+1, e->fd, e->generation, SERVER_WRITE) != SERVER_OK)
        end_fail(n, slot, PEER_CLOSED);
}
#endif
/* An accepted descriptor on this shard: nothing has been read from it. */
static void accepted_start(ServerPeerNetwork *n, uint32_t slot, int fd, uint64_t now) {
#if GOGO_PEER_TLS
    if (n->peers->security == PEER_TLS) { tls_start(n, slot, fd, false, now); return; }
#endif
    (void)now; (void)attach(n, slot, fd);
}
/* Shard 0's listener. Each accepted descriptor goes, before any byte is
 * read, to the shard server_peer_shard_for names (design §7.2): shard 0
 * starts it here, another shard gets it with its admission counted. */
static void accept_ready(ServerPeerNetwork *n, uint64_t now) {
    ServerPeerControl *c = n->control;
    for (unsigned i = 0; i < 16; i++) {
        struct sockaddr_in remote_address; socklen_t remote_size = sizeof remote_address;
#ifdef __linux__
        int fd = accept4(n->listener, (struct sockaddr *)&remote_address, &remote_size, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        int fd = accept(n->listener, (struct sockaddr *)&remote_address, &remote_size);
#endif
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) return;
            n->stats.listener_errno = errno;
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK) { n->failed = true; return; }
            /* Resource pressure must not make a readable listener spin. */
            n->accept_at = after(now, 100);
            (void)server_reactor_watch(n->reactor, 0, n->listener, 1, 0); return;
        }
        n->stats.accepted++;
        ServerPeerAddress source = {.port = ntohs(remote_address.sin_port)};
        memcpy(source.ip, &remote_address.sin_addr, 4);
        if (!server_peer_address_allowed(n->peers, source.ip)) {
            close(fd); n->stats.rejected++; n->stats.accept_refused++;
            lock(c);
            decision_log(c, NULL, &source, SERVER_PEER_ROLE_ACCEPT, SERVER_PEER_DECISION_REFUSED, SERVER_PEER_REASON_ADDRESS, -1, false, now);
            unlock(c); continue;
        }
        lock(c);
        uint32_t target = server_peer_shard_for(c->shards, c->accepted), slot = NONE;
        uint8_t refused = SERVER_PEER_REASON_NONE;
        if (target && (c->closed[target] || !c->networks[target])) target = 0; /* a stopped shard takes none */
        if (c->pending >= n->peers->max_pending) refused = SERVER_PEER_REASON_PENDING_FULL;
        else if (!target) {
            slot = end_new_locked(n, END_UNKNOWN, NONE, now, false);
            if (slot == NONE) refused = SERVER_PEER_REASON_SLOTS_FULL;
        } else {
            c->pending++;
            c->handoff[(size_t)target*n->peers->max_pending+c->handoff_count[target]] = (Handoff){fd, source};
            STORE(&c->handoff_count[target], c->handoff_count[target]+1);
            server_inbox_wake(c->networks[target]->rx);
        }
        if (!refused) c->accepted++;
        else decision_log(c, NULL, &source, SERVER_PEER_ROLE_ACCEPT, SERVER_PEER_DECISION_REFUSED, refused, -1, false, now);
        unlock(c);
        if (refused) { close(fd); n->stats.rejected++; n->stats.accept_refused++; continue; }
        if (slot == NONE) continue; /* passed on */
        n->ends[slot].address = source;
        accepted_start(n, slot, fd, now);
    }
}
/* mu held: drops this shard's queued descriptors (stop, quiesce, free). */
static void handoff_close_locked(ServerPeerControl *c, uint32_t shard) {
    uint32_t count = c->handoff_count[shard];
    for (uint32_t k = 0; k < count; ++k) { close(c->handoff[(size_t)shard*c->peers->max_pending+k].fd); assert(c->pending); c->pending--; }
    STORE(&c->handoff_count[shard], 0);
}
/* Descriptors shard 0 passed to this shard. An end slot is all they still
 * need: their admission was counted when they were accepted. */
static void handoffs(ServerPeerNetwork *n, uint64_t now) {
    ServerPeerControl *c = n->control;
    if (!n->shard || !LOAD(&c->handoff_count[n->shard])) return;
    lock(c);
    uint32_t count = c->handoff_count[n->shard];
    memcpy(n->handoff_scratch, &c->handoff[(size_t)n->shard*n->peers->max_pending], count*sizeof *n->handoff_scratch);
    STORE(&c->handoff_count[n->shard], 0);
    unlock(c);
    for (uint32_t k = 0; k < count; ++k) {
        Handoff h = n->handoff_scratch[k];
        lock(c);
        uint32_t slot = n->quiesced || n->stopped ? NONE : end_new_locked(n, END_UNKNOWN, NONE, now, true);
        if (slot == NONE) {
            pending_done_locked(n);
            decision_log(c, NULL, &h.address, SERVER_PEER_ROLE_ACCEPT, SERVER_PEER_DECISION_REFUSED, SERVER_PEER_REASON_SLOTS_FULL, -1, false, now);
        }
        unlock(c);
        if (slot == NONE) { close(h.fd); n->stats.rejected++; n->stats.accept_refused++; continue; }
        n->ends[slot].address = h.address;
        accepted_start(n, slot, h.fd, now);
    }
}
#if GOGO_PEER_TLS
static PeerResult announce_member(ServerPeerNetwork *n, uint32_t slot) {
    ServerPeerControl *c = n->control;
    uint8_t payload[PEER_MEMBERS_HEADER+PEER_MEMBER_BYTES]; size_t size;
    lock(c);
    PeerMembersHeader h = {.kind=PEER_MEMBERS_SELF, .epoch=c->members.epoch, .count=1, .total=1};
    PeerResult r = peer_members_digest(&c->local_member, 1, h.digest);
    if (r == PEER_OK) r = peer_members_write(&h, &c->local_member, payload, sizeof payload, &size);
    unlock(c);
    if (r != PEER_OK) return r;
    PeerFrame frame = {.type=PEER_MEMBERS, .payload=payload, .payload_bytes=(uint32_t)size};
    return write_frame(n, slot, &frame);
}
static PeerResult member_frame(ServerPeerNetwork *n, PeerEnd *e, const PeerFrame *frame) {
    ServerPeerControl *c = n->control;
    if (!n->peers->discovery || !(e->info.negotiated.capabilities & PEER_CAP_MEMBERS)) return PEER_CAPABILITY;
    if (frame->source || frame->target || frame->source_boot || frame->target_boot) return PEER_INVALID;
    PeerMembersHeader h; PeerMemberRecord records[PEER_MEMBERS_PAGE];
    PeerResult r = peer_members_read(frame->payload, frame->payload_bytes, &h, records, PEER_MEMBERS_PAGE);
    if (r != PEER_OK) return r;
    PeerMemberSource source = {e->info.peer, e->info.boot};
    if (h.kind == PEER_MEMBERS_SELF) {
        if (!peer128_equal(&records[0].peer, &source.peer) || !peer128_equal(&records[0].boot, &source.boot)) return PEER_AUTH;
        /* Protocol ordering is independent of metadata admission. A full
         * table must not turn this owner's next DELTA into a fatal sequence
         * error on its otherwise healthy business session. */
        e->member_self = true; n->gossip_pending = true;
    } else if (h.kind != PEER_MEMBERS_DELTA || !e->member_self) return PEER_SEQUENCE;
    lock(c);
    for (unsigned i = 0; i < h.count; ++i) if (member_admit(n->peers, &records[i]) != PEER_OK) { c->stats.member_rejected++; unlock(c); return PEER_OK; }
    uint64_t now = members_now(c);
    r = peer_members_merge(&c->members, records, h.count, &source, now);
    if (r != PEER_OK) { c->stats.member_rejected++; unlock(c); return PEER_OK; } /* metadata pressure never fences a healthy Actor session */
    /* An owner record retried in DELTA after earlier admission pressure is
     * just as authoritative as SELF. Unknown source records simply do not pin. */
    (void)peer_members_pin(&c->members, &source, true, now); members_touched(c);
    if (h.kind == PEER_MEMBERS_DELTA) c->stats.delta_received++;
    unlock(c);
    return PEER_OK;
}
/* Reserving before the sequence-changing encoder makes metadata pressure a
 * harmless refusal. Once committed, normal transport failure semantics apply. */
static PeerResult write_delta(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *frame) {
    PeerEnd *e = &n->ends[slot]; size_t size = PEER_FRAME_HEADER+frame->payload_bytes, written = 0;
    assert(e->info.negotiated.auth == PEER_TLS);
    ServerMessage *m = NULL;
    ServerResult reserved = server_reactor_reserve_data(n->reactor, e->connection, size, &m);
    if (reserved == SERVER_FULL || reserved == SERVER_NOMEM) { n->stats.delta_dropped++; return PEER_FULL; }
    if (reserved != SERVER_OK) { end_fail(n, slot, PEER_CLOSED); return PEER_CLOSED; }
    PeerResult r = peer_session_write(&e->session, frame, server_message_buffer(m), size, &written);
    if (r != PEER_OK || written != size) {
        server_reactor_cancel(n->reactor, m);
        if (r == PEER_BUSY) return r;
        end_fail(n, slot, r == PEER_OK ? PEER_INVALID : r); return PEER_CLOSED;
    }
    if (server_reactor_commit(n->reactor, m) != SERVER_OK) { end_fail(n, slot, PEER_CLOSED); return PEER_CLOSED; }
    r = peer_session_sent(&e->session);
    if (r != PEER_OK) end_fail(n, slot, r);
    else { n->stats.tx_frames++; n->stats.delta_sent++; }
    return r;
}
/* Each shard sends DELTAs on its own connections, built from the shared
 * table under the lock and written after it. */
static void gossip(ServerPeerNetwork *n, uint64_t now) {
    ServerPeerControl *c = n->control;
    if (!n->peers->discovery || now < n->gossip_at) return;
    uint64_t round = LOAD(&c->gossip_round);
    if (!n->gossip_pending && round == n->gossip_round_seen) return;
    uint32_t budget = 3, start = n->gossip_cursor;
    uint32_t interval = server_peer_discovery_interval(n->peers)/20;
    if (interval < 10) interval = 10;
    if (interval > 250) interval = 250;
    n->gossip_at = after(now, interval); n->gossip_pending = false; n->gossip_round_seen = round;
    for (uint32_t j = 0; j < n->capacity; ++j) {
        uint32_t slot = (start+j)%n->capacity; PeerEnd *e = &n->ends[slot];
        if (e->state != END_ACTIVE || !e->member_self) continue;
        unsigned limit = (e->info.negotiated.max_frame-PEER_FRAME_HEADER-PEER_MEMBERS_HEADER)/PEER_MEMBER_BYTES;
        if (limit > PEER_MEMBERS_PAGE) limit = PEER_MEMBERS_PAGE;
        if (!limit) continue;
        PeerMemberRecord batch[PEER_MEMBERS_PAGE]; uint16_t indices[PEER_MEMBERS_PAGE], count = 0;
        uint64_t serials[PEER_MEMBERS_PAGE], epoch;
        lock(c); uint64_t at = members_now(c); epoch = c->members.epoch;
        uint64_t *seen = c->member_seen+(size_t)e->peer*c->members.capacity;
        for (uint16_t i = 0; i < c->members.capacity; ++i) {
            PeerMemberEntry *entry = &c->member_entries[i]; uint64_t serial = c->member_versions[i].serial;
            if (!serial || seen[i] == serial || !entry->used || entry->left || (!entry->connected && entry->expires <= at)) continue;
            if (peer128_equal(&entry->record.peer, &e->info.peer) && peer128_equal(&entry->record.boot, &e->info.boot)) {
                seen[i] = serial; continue; /* that exact owner already supplied this record */
            }
            if (count == limit) { n->gossip_pending = true; break; }
            unsigned k = count++;
            while (k && peer_member_compare(&entry->record, &batch[k-1]) < 0) {
                batch[k] = batch[k-1]; indices[k] = indices[k-1]; serials[k] = serials[k-1]; --k;
            }
            batch[k] = entry->record; indices[k] = i; serials[k] = serial;
            batch[k].ttl_ms = entry->connected ? entry->record.ttl_ms : (uint32_t)(entry->expires-at);
        }
        unlock(c);
        if (!count) continue;
        if (!budget) { n->gossip_pending = true; break; }
        --budget; n->gossip_cursor = (slot+1)%n->capacity;
        PeerMembersHeader header = {.kind=PEER_MEMBERS_DELTA, .epoch=epoch, .count=count, .total=count};
        uint8_t payload[PEER_MEMBERS_HEADER+PEER_MEMBERS_PAGE*PEER_MEMBER_BYTES]; size_t bytes;
        PeerResult r = peer_members_digest(batch, count, header.digest);
        if (r == PEER_OK) r = peer_members_write(&header, batch, payload, sizeof payload, &bytes);
        if (r != PEER_OK) { n->stats.delta_dropped++; continue; }
        PeerFrame frame = {.type=PEER_MEMBERS, .payload=payload, .payload_bytes=(uint32_t)bytes};
        uint32_t peer = e->peer;
        r = write_delta(n, slot, &frame);
        if (r == PEER_OK) {
            lock(c); uint64_t *row = c->member_seen+(size_t)peer*c->members.capacity;
            for (unsigned i = 0; i < count; ++i) row[indices[i]] = serials[i];
            unlock(c);
        } else if (r == PEER_FULL || r == PEER_BUSY) n->gossip_pending = true;
    }
}
#endif
static void activated(ServerPeerNetwork *n, uint32_t slot) {
    ServerPeerControl *c = n->control; PeerEnd *e = &n->ends[slot];
    if (e->state != END_HANDSHAKE || !peer_session_active(&e->session)) return;
    e->state = END_ACTIVE; e->announced = true;
    e->info = (ServerPeerInfo){.token = {e->peer, e->session.generation, e->session.wire.negotiated.session},
        .peer = e->session.remote.peer, .boot = e->session.remote.boot, .negotiated = e->session.wire.negotiated};
    n->active_end[e->peer] = slot;
    lock(c);
    Remote *p = &c->remote[e->peer]; assert(p->active == NONE);
    p->active = end_id(n, slot); p->active_boot = e->info.boot; p->failures = 0; outcome(&p->seen, PEER_OK, monotonic_ms());
    rival_session(c, &e->info, true);
#if GOGO_PEER_TLS
    if (n->peers->discovery) memset(c->member_seen+(size_t)e->peer*c->members.capacity, 0,
                                   c->members.capacity*sizeof *c->member_seen);
#endif
    pending_done_locked(n);
    diag_changed(c);
    unlock_changed(c);
    assert(n->stats.pending); n->stats.pending--; n->stats.active++; n->stats.authenticated++;
    if (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT) {
        PeerResult result = peer_heartbeat_init(&e->heartbeat, monotonic_ms(), n->heartbeat_ms, n->heartbeat_timeout_ms);
        assert(result == PEER_OK); (void)result; n->stats.heartbeat_active++;
    }
    PeerResult r = n->callbacks.up(n->callbacks.ctx, n, &e->info);
    if (r != PEER_OK) end_fail(n, slot, r);
#if GOGO_PEER_TLS
    else if (n->peers->discovery && e->state == END_ACTIVE) {
        r = announce_member(n, slot); if (r != PEER_OK) end_fail(n, slot, r);
    }
#endif
}
static void output(ServerPeerNetwork *n, uint32_t slot) {
    PeerEnd *e = &n->ends[slot];
#if GOGO_PEER_TLS
    if (e->state == END_DISCOVERY) {
        ServerPeerControl *c = n->control;
        lock(c); PeerResult r = server_peer_discovery_step(&e->discovery, members_now(c)); members_touched(c); unlock(c);
        if (r != PEER_OK && r != PEER_BUSY) end_fail(n, slot, r);
        return;
    }
#endif
    if (e->state != END_HANDSHAKE) return;
    uint8_t data[PEER_FRAME_MAX]; size_t size = 0;
    PeerResult r = peer_session_output(&e->session, data, sizeof data, &size);
    if (r == PEER_BUSY) return; /* fenced old session awaits explicit cleanup */
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    if (size) {
        if (server_reactor_write(n->reactor, e->connection, data, size) != SERVER_OK) { end_fail(n, slot, PEER_CLOSED); return; }
        r = peer_session_sent(&e->session);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
    }
    activated(n, slot);
}
static PeerResult write_frame(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *f) {
    PeerEnd *e = &n->ends[slot]; uint8_t data[PEER_FRAME_MAX]; size_t size;
    PeerResult r = peer_session_write(&e->session, f, data, sizeof data, &size);
    if (r == PEER_OK && server_reactor_write(n->reactor, e->connection, data, size) != SERVER_OK) r = PEER_CLOSED;
    if (r == PEER_OK) r = peer_session_sent(&e->session);
    if (r != PEER_OK) end_fail(n, slot, r);
    else n->stats.tx_frames++;
    return r;
}
static PeerResult heartbeat_frame(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *f) {
    PeerEnd *e = &n->ends[slot];
    if (!(e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT)) return PEER_CAPABILITY;
    PeerResult r = peer_heartbeat_receive(&e->heartbeat, f->type, f->payload, f->payload_bytes, monotonic_ms());
    if (r == PEER_STALE) { n->stats.pongs_stale++; return PEER_OK; }
    if (r != PEER_OK) return r;
    if (f->type == PEER_PONG) {
        n->stats.pongs_received++;
        lock(n->control); rival_alive(n->control, &e->info, e->heartbeat.sent_at); unlock(n->control);
        if (e->heartbeat.last_rtt > n->stats.heartbeat_rtt_max_ms) n->stats.heartbeat_rtt_max_ms = e->heartbeat.last_rtt;
        return PEER_OK;
    }
    n->stats.heartbeat_received++;
    PeerFrame pong = {.type = PEER_PONG, .payload = f->payload, .payload_bytes = f->payload_bytes};
    return write_frame(n, slot, &pong);
}
static PeerResult leave_frame(ServerPeerNetwork *n, uint32_t slot, const PeerFrame *f) {
    PeerEnd *e = &n->ends[slot];
    if (!(e->info.negotiated.capabilities & PEER_CAP_LEAVE)) return PEER_CAPABILITY;
    if (f->payload_bytes != 40 || !f->payload || f->source || f->source_boot || f->target || f->target_boot)
        return PEER_INVALID;
    if (memcmp(f->payload, e->info.peer.bytes, 16) || memcmp(f->payload+16, e->info.boot.bytes, 16)) return PEER_AUTH;
    uint64_t revision = 0; for (unsigned i = 0; i < 8; ++i) revision |= (uint64_t)f->payload[32+i] << (8*i);
    if (!revision) return PEER_INVALID;
#if GOGO_PEER_TLS
    PeerMemberSource source = {e->info.peer, e->info.boot};
#endif
    n->stats.leave_received++;
    end_fail(n, slot, PEER_CLOSED); /* fence the exact active session, then change metadata */
#if GOGO_PEER_TLS
    if (n->peers->discovery) {
        ServerPeerControl *c = n->control; lock(c);
        PeerResult r = peer_members_leave(&c->members, &source, &source, revision, members_now(c)); members_touched(c);
        if (r == PEER_OK) c->stats.leave_tombstones++;
        else c->stats.leave_unrecorded++; /* a rejected/missing owner record need not block session retirement */
        unlock(c);
    }
#endif
    return PEER_OK;
}
static void receive(ServerPeerNetwork *n, uint32_t slot, const uint8_t *data, size_t size) {
    ServerPeerControl *c = n->control; PeerEnd *e = &n->ends[slot]; PeerResult r;
#if GOGO_PEER_TLS
    if (e->state == END_DISCOVERY) {
        lock(c);
        r = server_peer_discovery_receive(&e->discovery, data, size, members_now(c)); members_touched(c);
        bool synced = r == PEER_OK && e->discovery.committed && !e->sync_counted;
        if (synced && c->stats.discovery_state == 1) c->stats.discovery_state = 2;
        unlock(c);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        if (synced) {
            e->sync_counted = true; n->stats.discovery_syncs++;
            if (e->seed_index >= n->peers->seed_count) n->stats.anti_entropy_syncs++;
        }
        if (e->discovery.acknowledged) { n->stats.discovery_served++; end_fail(n, slot, PEER_CLOSED); }
        return;
    }
#endif
    if (e->state == END_UNKNOWN) {
        PeerHello hello;
        r = peer_hello_read(data, size, &hello);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        lock(c);
        uint32_t peer = remote_find(c, &hello.peer); PeerSessionLease *lease = NULL;
        if (peer == NONE || c->remote[peer].dialer || hello.role != PEER_DIALER ||
            !peer128_equal(&hello.cluster, &n->peers->cluster)) r = PEER_AUTH;
        else {
            /* Read under the guard: the active session may live on another shard. */
            lease = &c->remote[peer].lease;
            if (lease->state == PEER_LEASE_ACTIVE || lease->state == PEER_LEASE_CLAIMED) {
                rival_seen(c, peer, &hello.boot, false, &e->address, monotonic_ms()); r = PEER_CONFLICT;
            } else end_peer_locked(n, e, peer);
        }
        unlock(c);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        r = server_peer_host_session_init_required(n->host, lease, n->config.capabilities,
            n->config.required, monotonic_ms(), &e->session);
        if (r != PEER_OK) { end_fail(n, slot, r); return; }
        /* Accept deadline covers the initial untrusted HELLO too. */
        e->session.deadline = e->deadline; e->initialized = true; e->state = END_HANDSHAKE; diag_changed(c);
    }
    PeerFrame f; bool has;
    r = peer_session_receive(&e->session, data, size, &f, &has);
    if (r != PEER_OK) { end_fail(n, slot, r); return; }
    activated(n, slot);
    if (has && e->state == END_ACTIVE) {
        n->stats.rx_frames++;
        if (f.type == PEER_LEAVE) r = leave_frame(n, slot, &f);
        else if (n->leaving) r = PEER_STALE; /* LEAVE is our final application frame */
        else if (f.type == PEER_PING || f.type == PEER_PONG) r = heartbeat_frame(n, slot, &f);
#if GOGO_PEER_TLS
        else if (f.type == PEER_MEMBERS) r = member_frame(n, e, &f);
#endif
        else r = n->callbacks.frame(n->callbacks.ctx, n, &e->info, &f);
        if (r != PEER_OK && r != PEER_STALE) end_fail(n, slot, r);
    }
}
#ifdef SERVER_PEER_NETWORK_TEST_HOOKS
void (*server_peer_network_test_before_ack)(ServerPeerNetwork *);
#define BEFORE_ACK(n) do { if (server_peer_network_test_before_ack) server_peer_network_test_before_ack(n); } while (0)
#else
#define BEFORE_ACK(n) ((void)0)
#endif
static void pump(ServerPeerNetwork *n, uint64_t now) {
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state >= END_CONNECTING && e->state <= END_DISCOVERY && now >= e->deadline) end_fail(n, i, PEER_TIMEOUT);
    }
    ServerTerminal t;
    while (server_inbox_terminal_take(n->rx, &t)) {
        PeerEnd *e = &n->ends[t.session_slot];
        if (e->generation != t.session_generation) continue;
        e->terminal = true; end_fail(n, t.session_slot, PEER_CLOSED);
    }
    ServerMessage *m = server_inbox_take(n->rx, 256, 512u*1024u);
    while (m) {
        ServerMessage *next = server_message_next(m); const ServerTag *t = server_message_tag(m); PeerEnd *e = &n->ends[t->session_slot];
        if (server_message_current(m) && e->generation == t->session_generation && e->state >= END_UNKNOWN && e->state <= END_ACTIVE)
            receive(n, t->session_slot, server_message_data(m), server_message_length(m));
        server_message_release(m); m = next;
    }
    BEFORE_ACK(n);
    server_inbox_ack(n->rx);
    /* After the ack: shard 0 signals a hand-off through this inbox's wake,
     * which the ack consumes; one stored before it is taken here, one
     * stored after it wakes the next poll. */
    handoffs(n, now);
    reap(n);
    for (uint32_t i = 0; i < n->capacity; i++) output(n, i);
#if GOGO_PEER_TLS
    if (!n->quiesced) { if (!n->shard) reconcile(n); gossip(n, monotonic_ms()); }
#endif
    if (n->leaving) leave_output(n);
}
static int shorten(int wait, uint64_t now, uint64_t deadline) {
    uint64_t delay = deadline > now ? deadline-now : 0;
    int bounded = delay > INT_MAX ? INT_MAX : (int)delay;
    return wait < 0 || bounded < wait ? bounded : wait;
}
static void owner_lag(ServerPeerNetwork *n, uint64_t delay) {
    if (delay <= n->heartbeat_ms) return;
    n->stats.owner_lag_events++;
    n->stats.owner_lag_ms = n->stats.owner_lag_ms > UINT64_MAX-delay ? UINT64_MAX : n->stats.owner_lag_ms+delay;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state == END_ACTIVE && (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT))
            peer_heartbeat_grace(&e->heartbeat, delay);
    }
}
static void heartbeats(ServerPeerNetwork *n, uint64_t now) {
    if (n->leaving) return;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state != END_ACTIVE || !(e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT)) continue;
        if (peer_heartbeat_expired(&e->heartbeat, now)) {
            n->stats.heartbeat_timeouts++; end_fail(n, i, PEER_TIMEOUT); continue;
        }
        uint8_t payload[PEER_HEARTBEAT_BYTES];
        PeerResult r = peer_heartbeat_probe(&e->heartbeat, now, payload);
        if (r == PEER_BUSY) continue;
        if (r != PEER_OK) { end_fail(n, i, r); continue; }
        PeerFrame ping = {.type = PEER_PING, .payload = payload, .payload_bytes = sizeof payload};
        if (write_frame(n, i, &ping) == PEER_OK) n->stats.heartbeat_sent++;
    }
}
ServerResult server_peer_network_step(ServerPeerNetwork *n, int wait) {
    if (!n || n->stepping) return SERVER_INVALID;
    if (n->stopped) return SERVER_CLOSED;
    n->stepping = true; uint64_t now = monotonic_ms();
    if (n->last_return && now >= n->last_return) owner_lag(n, now-n->last_return);
    uint64_t work_start = now;
    pump(n, now); now = monotonic_ms(); owner_lag(n, now-work_start); if (!n->quiesced) dial(n, now);
#if GOGO_PEER_TLS
    if (!n->quiesced && !n->shard) dial_seeds(n, now);
#endif
    if (n->accept_at && now >= n->accept_at) {
        n->accept_at = 0;
        if (server_reactor_watch(n->reactor, 0, n->listener, 1, SERVER_READ) != SERVER_OK) goto fatal;
    }
    if (n->accept_at) wait = shorten(wait, now, n->accept_at);
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state >= END_CONNECTING && e->state <= END_DISCOVERY) wait = shorten(wait, now, e->deadline);
        if (!n->leaving && e->state == END_ACTIVE && (e->info.negotiated.capabilities & PEER_CAP_HEARTBEAT))
            wait = shorten(wait, now, e->heartbeat.pending ? e->heartbeat.deadline : e->heartbeat.next_probe);
        if (e->state == END_CLOSING && e->attached && !server_reactor_retired(n->reactor, e->connection)) wait = 0;
    }
    if (!n->quiesced) wait = shorten(wait, now, n->dial_due);
#if GOGO_PEER_TLS
    if (!n->quiesced && (n->gossip_pending || LOAD(&n->control->gossip_round) != n->gossip_round_seen))
        wait = shorten(wait, now, n->gossip_at);
    if (!n->quiesced && !n->shard && n->peers->discovery) {
        ServerPeerControl *c = n->control;
        bool available = false;
        for (uint32_t i = 0; i < n->capacity; i++) if (!n->ends[i].state && n->ends[i].generation != UINT64_MAX) available = true;
        lock(c);
        if (available && c->pending < n->peers->max_pending && seed_available(n))
            for (uint32_t i = 0; i < n->peers->seed_count+n->peer_capacity; ++i) {
                ServerPeerSeed contact; SeedState *s = sync_state(c, i);
                if (s->outbound != NONE || !sync_contact(c, i, &contact)) continue;
                uint64_t deadline = s->retry_at;
                if (i >= n->peers->seed_count && deadline < c->peer_sync_at) deadline = c->peer_sync_at;
                wait = shorten(wait, now, deadline);
            }
        unlock(c);
    }
#endif
    if (n->terminal_changed) { wait = 0; n->terminal_changed = false; }
    uint32_t count; uint64_t poll_start = monotonic_ms();
    if (server_reactor_poll(n->reactor, wait, n->events, n->watch_count, &count) != SERVER_OK) goto fatal;
    now = monotonic_ms();
    if (wait >= 0 && now-poll_start > (unsigned)wait) owner_lag(n, now-poll_start-(unsigned)wait);
    for (uint32_t i = 0; i < count; i++) {
        ServerPollEvent event = n->events[i];
        if (!event.slot) { if (!n->quiesced && !n->accept_at && n->listener >= 0) accept_ready(n, now); continue; }
        if (event.slot > n->capacity) continue; /* RX or external controller inbox */
        uint32_t slot = event.slot-1; PeerEnd *e = &n->ends[slot];
        if (e->generation != event.generation) continue;
#if GOGO_PEER_TLS
        if (e->state == END_TLS) { tls_progress(n, slot, now); continue; }
#endif
        if (e->state != END_CONNECTING) continue;
        int error = 0; socklen_t len = sizeof error;
        if (now >= e->deadline || getsockopt(e->fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) end_fail(n, slot, PEER_CLOSED);
        else connected(n, slot, now);
    }
    if (n->failed) goto fatal;
    work_start = now; pump(n, now); now = monotonic_ms(); owner_lag(n, now-work_start);
    /* Drain already queued socket responses before deciding timeouts. A
     * local owner stall must not discard a PONG waiting in the kernel. */
    heartbeats(n, now); n->last_return = monotonic_ms(); n->stepping = false; return SERVER_OK;
fatal:
    n->stepping = false; server_peer_network_stop(n); return SERVER_IO;
}
bool server_peer_network_peer(ServerPeerNetwork *n, uint32_t peer, ServerPeerInfo *out) {
    if (!n || !out || peer >= n->peer_capacity || n->active_end[peer] == NONE) return false;
    PeerEnd *e = &n->ends[n->active_end[peer]];
    if (n->stopped || e->state != END_ACTIVE || !peer_session_active(&e->session)) return false;
    *out = e->info; return true;
}
/* This shard's active end for the token: no lock, the index is the shard's own. */
static PeerEnd *find_active(ServerPeerNetwork *n, const ServerPeerToken *t) {
    if (!n || !t || n->stopped || t->peer >= n->peer_capacity) return NULL;
    uint32_t slot = n->active_end[t->peer];
    if (slot == NONE) return NULL;
    PeerEnd *e = &n->ends[slot];
    return e->state == END_ACTIVE && token_equal(&e->info.token, t) ? e : NULL;
}
PeerResult server_peer_network_send(ServerPeerNetwork *n, const ServerPeerToken *t, const PeerFrame *f) {
    PeerEnd *e = find_active(n, t); if (!e) return PEER_STALE;
    if (n->leaving) return PEER_CLOSED;
    if (f && (f->type == PEER_PING || f->type == PEER_PONG || f->type == PEER_MEMBERS || f->type == PEER_LEAVE)) return PEER_INVALID; /* controller-owned */
    return write_frame(n, (uint32_t)(e-n->ends), f);
}
PeerResult server_peer_network_try_send(ServerPeerNetwork *n, const ServerPeerToken *t, const PeerFrame *f) {
    PeerEnd *e = find_active(n, t); if (!e) return PEER_STALE;
    if (n->leaving) return PEER_CLOSED;
    bool data = f && f->type >= PEER_SEND && f->type <= PEER_KILL;
    if (!f || (!data && f->type != PEER_CREDIT)) return PEER_INVALID;
    return try_frame(n, e, f, data);
}
static PeerResult try_frame(ServerPeerNetwork *n, PeerEnd *e, const PeerFrame *f, bool data) {
    size_t size = PEER_FRAME_HEADER+(size_t)f->payload_bytes+(e->info.negotiated.auth == PEER_HMAC ? PEER_MAC_BYTES : 0);
    if (size > e->info.negotiated.max_frame) return PEER_SIZE;
    ServerMessage *m = NULL; size_t written = 0;
    ServerResult reserved = data ? server_reactor_reserve_data(n->reactor, e->connection, size, &m) :
        server_reactor_reserve(n->reactor, e->connection, size, &m);
    if (reserved == SERVER_FULL) return PEER_FULL;
    if (reserved == SERVER_NOMEM) return PEER_NOMEM;
    if (reserved != SERVER_OK) { end_fail(n, (uint32_t)(e-n->ends), PEER_CLOSED); return PEER_CLOSED; }
    PeerResult r = peer_session_write(&e->session, f, server_message_buffer(m), size, &written);
    if (r != PEER_OK || written != size) {
        server_reactor_cancel(n->reactor, m);
        if (r == PEER_BUSY) return r;
        end_fail(n, (uint32_t)(e-n->ends), r == PEER_OK ? PEER_INVALID : r); return PEER_CLOSED;
    }
    if (server_reactor_commit(n->reactor, m) != SERVER_OK) r = PEER_CLOSED;
    else r = peer_session_sent(&e->session);
    if (r != PEER_OK) end_fail(n, (uint32_t)(e-n->ends), r);
    else n->stats.tx_frames++;
    return r;
}
static void leave_output(ServerPeerNetwork *n) {
    uint8_t payload[40]; memcpy(payload, server_peer_host_id(n->host)->bytes, 16);
    memcpy(payload+16, server_peer_host_boot(n->host)->bytes, 16);
    for (unsigned j = 0; j < 8; ++j) payload[32+j] = (uint8_t)(n->leave_revision >> (8*j));
    PeerFrame f = {.type=PEER_LEAVE, .payload=payload, .payload_bytes=sizeof payload};
    for (uint32_t i = 0; i < n->capacity; ++i) {
        PeerEnd *e = &n->ends[i]; if (e->state != END_ACTIVE || e->leave_sent) continue;
        if (!(e->info.negotiated.capabilities & PEER_CAP_LEAVE)) { end_fail(n, i, PEER_CAPABILITY); continue; }
        if (try_frame(n, e, &f, false) == PEER_OK) { e->leave_sent = true; n->stats.leave_sent++; }
    }
}
/* This shard takes no new connection: shard 0 closes the listener, every
 * shard its queued descriptors. */
static void close_admission(ServerPeerNetwork *n) {
    ServerPeerControl *c = n->control;
    if (n->listener >= 0) {
        (void)server_reactor_watch(n->reactor, 0, n->listener, 1, 0); close(n->listener); n->listener = -1;
    }
    lock(c);
    if (c->networks[n->shard] == n) { c->closed[n->shard] = true; handoff_close_locked(c, n->shard); }
    unlock(c);
}
void server_peer_network_quiesce(ServerPeerNetwork *n) {
    if (!n || n->stopped || n->quiesced) return;
    assert(!n->stepping); n->quiesced = true; n->accept_at = 0;
    close_admission(n);
    for (uint32_t i = 0; i < n->capacity; ++i) if (n->ends[i].state != END_ACTIVE) end_fail(n, i, PEER_CLOSED);
}
void server_peer_network_leave(ServerPeerNetwork *n) {
    if (!n || n->stopped || n->leaving) return;
    server_peer_network_quiesce(n); n->leaving = true; n->leave_revision = 1;
#if GOGO_PEER_TLS
    if (n->peers->discovery) {
        lock(n->control); n->leave_revision = n->control->local_member.revision; unlock(n->control);
        if (n->leave_revision < UINT64_MAX) n->leave_revision++;
    }
#endif
    leave_output(n);
}
bool server_peer_network_drained(ServerPeerNetwork *n) {
    if (!n || !n->leaving) return false;
    /* Keep sockets readable until the receiver closes in response to LEAVE.
     * Closing immediately after the last write can coalesce LEAVE with EOF;
     * the receiver's terminal-first dispatch would then discard that tail.
     * A close can also mean failure, so this is not a delivery ACK. */
    for (uint32_t i = 0; i < n->capacity; ++i)
        if (n->ends[i].state == END_ACTIVE) return false;
    ServerReactorStats stats; server_reactor_stats(n->reactor, &stats); return !stats.tx_held_bytes;
}
PeerResult server_peer_network_fail(ServerPeerNetwork *n, const ServerPeerToken *t, PeerResult reason) {
    PeerEnd *e = find_active(n, t); if (!e) return PEER_STALE;
    end_fail(n, (uint32_t)(e-n->ends), reason); return PEER_OK;
}
PeerResult server_peer_network_cleaned(ServerPeerNetwork *n, const ServerPeerToken *t) {
    if (!n || !t) return PEER_INVALID;
    for (uint32_t i = 0; i < n->capacity; i++) {
        PeerEnd *e = &n->ends[i];
        if (e->state == END_CLOSING && e->announced && token_equal(&e->info.token, t)) { e->cleaned = true; return PEER_OK; }
    }
    return PEER_STALE;
}
static uint32_t diag_seeds(const ServerPeerNetwork *n) {
#if GOGO_PEER_TLS
    if (n->peers->discovery) return n->peers->seed_count;
#endif
    (void)n; return 0;
}
static uint32_t diag_members(const ServerPeerNetwork *n) {
#if GOGO_PEER_TLS
    if (n->peers->discovery) return n->control->members.capacity;
#endif
    (void)n; return 0;
}
uint32_t server_peer_diag_pending_capacity(const ServerPeerConfig *c) { return server_peer_capacity(c)+c->max_pending; }
uint32_t server_peer_diag_capacity(const ServerPeerConfig *c) {
    uint32_t peers = server_peer_capacity(c), members = 0, seeds = 0;
#if GOGO_PEER_TLS
    if (c->discovery) { members = 2*peers+1 < PEER_MEMBERS_MAX ? 2*peers+1 : PEER_MEMBERS_MAX; seeds = c->seed_count; }
#endif
    return peers+seeds+2*members+server_peer_diag_pending_capacity(c)+SERVER_PEER_RIVALS+SERVER_PEER_DECISIONS;
}
uint32_t server_peer_network_diag_capacity(const ServerPeerNetwork *n) {
    if (n->shard) return n->capacity;
    uint32_t total = n->peer_capacity+diag_seeds(n)+2*diag_members(n)+n->capacity+SERVER_PEER_RIVALS+SERVER_PEER_DECISIONS;
    assert(total <= server_peer_diag_capacity(n->peers)); return total;
}
uint64_t server_peer_network_diag_version(const ServerPeerNetwork *n) {
    return LOAD(&n->control->diag_serial)+LOAD(&n->control->members_epoch);
}
/* mu held for the shared sections below. */
static bool diag_candidate(ServerPeerControl *c, uint32_t i, uint64_t now, ServerPeerDiag *d) {
    Remote *p = &c->remote[i]; if (!p->used) return false;
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_CANDIDATE, .slot=i, .peer=p->lease.peer, .address=p->address,
        .source=p->fixed ? SERVER_PEER_SOURCE_STATIC : p->source, .result=p->seen.result, .last_ms=p->seen.result_at,
        .decision=p->seen.decision, .reason=p->seen.reason, .first_ms=p->seen.decision_at,
        .failures=p->failures, .deadline_ms=p->retry_at};
    if (p->active != NONE) { d->state = SERVER_PEER_CAND_ACTIVE; d->connected = true; d->boot = p->active_boot; }
    else if (p->outbound != NONE) d->state = SERVER_PEER_CAND_DIALING;
    else if (p->lease.state != PEER_LEASE_FREE) d->state = SERVER_PEER_CAND_CLEANUP;
    else if (!p->address.port) d->state = SERVER_PEER_CAND_NO_ADDRESS;
    else if (!p->dialer) d->state = SERVER_PEER_CAND_INBOUND;
    else if (now < p->retry_at) d->state = SERVER_PEER_CAND_BACKOFF;
    else d->state = SERVER_PEER_CAND_IDLE;
    return true;
}
/* This shard's own end; the peer's id is read under mu. */
static bool diag_pending(ServerPeerNetwork *n, uint32_t i, ServerPeerDiag *d) {
    static const uint8_t states[] = {[END_CONNECTING]=SERVER_PEER_PEND_CONNECTING, [END_TLS]=SERVER_PEER_PEND_TLS,
        [END_UNKNOWN]=SERVER_PEER_PEND_HELLO, [END_HANDSHAKE]=SERVER_PEER_PEND_HANDSHAKE, [END_DISCOVERY]=SERVER_PEER_PEND_DISCOVERY};
    PeerEnd *e = &n->ends[i]; if (e->state < END_CONNECTING || e->state > END_DISCOVERY) return false;
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_PENDING, .state=states[e->state], .role=e->role, .slot=end_id(n, i),
        .address=e->address, .first_ms=e->started, .deadline_ms=e->deadline, .result=-1};
    if (e->peer < n->peer_capacity) { lock(n->control); d->peer = n->control->remote[e->peer].lease.peer; unlock(n->control); }
    if (e->initialized && peer128_valid(&e->session.remote.boot)) d->boot = e->session.remote.boot;
    return true;
}
#if GOGO_PEER_TLS
static bool diag_seed(ServerPeerControl *c, uint32_t i, uint64_t now, ServerPeerDiag *d) {
    SeedState *s = &c->seeds[i]; const ServerPeerSeed *x = &c->peers->seeds[i];
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_SEED, .slot=i, .peer=x->id, .address=x->address, .source=SERVER_PEER_SOURCE_SEED,
        .result=s->seen.result, .last_ms=s->seen.result_at, .decision=s->seen.decision, .reason=s->seen.reason,
        .first_ms=s->seen.decision_at, .failures=s->failures, .deadline_ms=s->retry_at,
        .state=s->outbound != NONE ? SERVER_PEER_CAND_DIALING : now < s->retry_at ? SERVER_PEER_CAND_BACKOFF : SERVER_PEER_CAND_IDLE};
    return true;
}
static void diag_record(const PeerMemberRecord *r, Peer128 *boot, char name[32], ServerPeerAddress *a) {
    *boot = r->boot; memcpy(name, r->name, 32);
    if (r->address_count) { memcpy(a->ip, r->addresses[0].ip, 4); a->port = r->addresses[0].port; }
}
static bool member_live(const PeerMemberEntry *e, uint64_t now) { return e->used && !e->left && (e->connected || e->expires > now); }
static bool diag_member(ServerPeerControl *c, uint32_t i, ServerPeerDiag *d) {
    PeerMemberEntry *e = &c->member_entries[i]; if (!e->used) return false;
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_MEMBER, .slot=i, .peer=e->record.peer, .revision=e->record.revision,
        .verified=e->verified, .connected=e->connected, .left=e->left, .result=-1,
        .deadline_ms=e->connected ? 0 : e->expires, .count=e->record.address_count};
    diag_record(&e->record, &d->boot, d->name, &d->address); return true;
}
/* Two verified, live owner instances of one PeerID; at most two boots exist. */
static bool diag_boots(ServerPeerControl *c, uint32_t i, uint64_t now, ServerPeerDiag *d) {
    PeerMemberEntry *a = &c->member_entries[i];
    if (!a->verified || !member_live(a, now)) return false;
    for (uint32_t j = i+1; j < c->members.capacity; ++j) {
        PeerMemberEntry *b = &c->member_entries[j];
        if (!b->verified || !member_live(b, now) || !peer128_equal(&a->record.peer, &b->record.peer)) continue;
        *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_CONFLICT, .role=SERVER_PEER_CONFLICT_BOOT, .state=SERVER_PEER_CONFLICT_LIVE,
            .slot=i, .peer=a->record.peer, .other_peer=b->record.peer, .revision=a->record.revision, .count=1,
            .verified=true, .connected=a->connected || b->connected, .result=-1};
        diag_record(&a->record, &d->boot, d->name, &d->address);
        diag_record(&b->record, &d->other_boot, d->other_name, &d->other_address);
        return true;
    }
    return false;
}
#endif
static bool diag_rival(ServerPeerControl *c, uint32_t i, ServerPeerDiag *d) {
    Rival *r = &c->rivals[i]; if (!r->count) return false;
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_CONFLICT, .role=SERVER_PEER_CONFLICT_PEER, .state=r->state, .slot=i,
        .peer=r->peer, .boot=r->active, .other_peer=r->peer, .other_boot=r->rival, .other_address=r->address,
        .first_ms=r->first, .last_ms=r->last, .count=r->count, .verified=r->authenticated, .result=PEER_CONFLICT};
    uint32_t peer = remote_find(c, &r->peer);
    if (peer != NONE) d->address = c->remote[peer].address;
    return true;
}
static bool diag_decision(ServerPeerControl *c, uint32_t i, ServerPeerDiag *d) {
    Decision *x = &c->decisions[i]; if (!x->count) return false;
    *d = (ServerPeerDiag){.kind=SERVER_PEER_DIAG_DECISION, .decision=x->decision, .reason=x->reason, .role=x->role,
        .result=x->result, .slot=i, .peer=x->peer, .address=x->address, .first_ms=x->first, .last_ms=x->last, .count=x->count};
    return true;
}
bool server_peer_network_diag_next(ServerPeerNetwork *n, uint32_t *cursor, ServerPeerDiag *out) {
    if (!n || !cursor || !out) return false;
    ServerPeerControl *c = n->control;
    uint64_t now = monotonic_ms(); uint32_t seeds = diag_seeds(n), members = diag_members(n);
    uint32_t capacity = server_peer_network_diag_capacity(n);
    (void)seeds; (void)members;
    while (*cursor < capacity) {
        uint32_t i = (*cursor)++; ServerPeerDiag d; bool found;
        if (n->shard) found = diag_pending(n, i, &d);
        else {
            /* The pending section is this shard's own; the rest is shared. */
            uint32_t pending = n->peer_capacity+seeds+2*members;
            if (i >= pending && i-pending < n->capacity) found = diag_pending(n, i-pending, &d);
            else {
                lock(c);
                if (i < n->peer_capacity) found = diag_candidate(c, i, now, &d);
#if GOGO_PEER_TLS
                else if ((i -= n->peer_capacity) < seeds) found = diag_seed(c, i, now, &d);
                else if ((i -= seeds) < members) found = diag_member(c, i, &d);
                else if ((i -= members) < members) found = diag_boots(c, i, now, &d);
                else if ((i -= members+n->capacity) < SERVER_PEER_RIVALS) found = diag_rival(c, i, &d);
#else
                else if ((i -= n->peer_capacity+n->capacity) < SERVER_PEER_RIVALS) found = diag_rival(c, i, &d);
#endif
                else found = diag_decision(c, i-SERVER_PEER_RIVALS, &d);
                unlock(c);
            }
        }
        if (found) { *out = d; return true; }
    }
    return false;
}
static const char *diag_name(const char *const *names, size_t count, unsigned value) {
    return value < count && names[value] ? names[value] : "-";
}
#define DIAG_NAME(table, value) diag_name(table, sizeof table/sizeof *table, value)
void server_peer_diag_format(const ServerPeerDiag *d, uint64_t now, char *out, size_t size) {
    static const char *const kinds[] = {NULL, "candidate", "seed", "member", "pending", "conflict", "decision"};
    static const char *const sources[] = {NULL, "static", "seed", "owner", "relay", "inbound"};
    static const char *const candidate[] = {NULL, "idle", "backoff", "dialing", "active", "cleanup", "inbound", "no-address"};
    static const char *const pending[] = {NULL, "connecting", "tls", "hello", "handshake", "discovery"};
    static const char *const roles[] = {NULL, "dial", "accept", "seed"};
    static const char *const conflicts[] = {NULL, "peer-id", "boot", "name"};
    static const char *const conflict[] = {NULL, "suspect", "concurrent", "replaced", "ended", "same-boot", "live",
        "unverified"};
    static const char *const decisions[] = {NULL, "allowed", "deferred", "refused", "failed"};
    static const char *const reasons[] = {"none", "backoff", "pass-limit", "pending-full", "slots-full", "cleanup",
        "discovery-full", "pacing", "peer-slots", "address", "result"};
    static const char *const results[] = {"ok", "invalid", "version", "capability", "cluster", "conflict", "auth", "size",
        "sequence", "closed", "exhausted", "full", "stale", "unknown-route", "forged", "busy", "nomem", "bad-value",
        "bad-code", "quota", "timeout"};
    char peer[33], boot[33], other_peer[33], other_boot[33];
    server_peer_id_format(&d->peer, peer); server_peer_id_format(&d->boot, boot);
    server_peer_id_format(&d->other_peer, other_peer); server_peer_id_format(&d->other_boot, other_boot);
    const char *state = d->kind == SERVER_PEER_DIAG_PENDING ? DIAG_NAME(pending, d->state) :
        d->kind == SERVER_PEER_DIAG_CONFLICT ? DIAG_NAME(conflict, d->state) :
        d->kind == SERVER_PEER_DIAG_MEMBER || d->kind == SERVER_PEER_DIAG_DECISION ? "-" : DIAG_NAME(candidate, d->state);
    const char *role = d->kind == SERVER_PEER_DIAG_CONFLICT ? DIAG_NAME(conflicts, d->role) : DIAG_NAME(roles, d->role);
    long long age = d->last_ms ? (long long)(now >= d->last_ms ? now-d->last_ms : 0) : -1;
    long long since = d->first_ms ? (long long)(now >= d->first_ms ? now-d->first_ms : 0) : -1;
    long long left = d->deadline_ms ? (long long)(d->deadline_ms > now ? d->deadline_ms-now : 0) : -1;
    snprintf(out, size, "kind=%s state=%s role=%s source=%s decision=%s reason=%s result=%s peer=%s boot=%s name=%s "
        "addr=%u.%u.%u.%u:%u other_peer=%s other_boot=%s other_name=%s other_addr=%u.%u.%u.%u:%u verified=%u "
        "connected=%u left=%u revision=%llu count=%llu failures=%u since_ms=%lld age_ms=%lld due_ms=%lld",
        DIAG_NAME(kinds, d->kind), state, role, DIAG_NAME(sources, d->source), DIAG_NAME(decisions, d->decision),
        d->decision ? DIAG_NAME(reasons, d->reason) : "-", d->result < 0 ? "-" : DIAG_NAME(results, (unsigned)d->result),
        peer, boot, d->name[0] ? d->name : "-", d->address.ip[0], d->address.ip[1], d->address.ip[2], d->address.ip[3],
        d->address.port, other_peer, other_boot, d->other_name[0] ? d->other_name : "-", d->other_address.ip[0],
        d->other_address.ip[1], d->other_address.ip[2], d->other_address.ip[3], d->other_address.port, d->verified,
        d->connected, d->left, (unsigned long long)d->revision, (unsigned long long)d->count, d->failures, since, age, left);
}
static void reactor_stats_add(ServerReactorStats *s, const ServerReactorStats *x) {
    s->accepted += x->accepted; s->closed += x->closed; s->rx_frames += x->rx_frames; s->rx_bytes += x->rx_bytes;
    s->tx_bytes += x->tx_bytes; s->partial_writes += x->partial_writes; s->rx_full += x->rx_full; s->failures += x->failures;
    s->tx_held_bytes += x->tx_held_bytes; s->probe_ack += x->probe_ack;
    if (x->tx_connection_peak > s->tx_connection_peak) s->tx_connection_peak = x->tx_connection_peak;
    s->tx_refused_connection += x->tx_refused_connection; s->tx_refused_shared += x->tx_refused_shared;
    s->active += x->active; if (!s->backend) s->backend = x->backend;
}
void server_peer_network_stats_add(ServerPeerNetworkStats *s, const ServerPeerNetworkStats *x) {
    s->dial_attempts += x->dial_attempts; s->accepted += x->accepted; s->rejected += x->rejected;
    s->authenticated += x->authenticated; s->disconnected += x->disconnected; s->rx_frames += x->rx_frames;
    s->tx_frames += x->tx_frames; s->active += x->active; s->pending += x->pending; s->cleanup_waiting += x->cleanup_waiting;
    if (!s->listener_errno) s->listener_errno = x->listener_errno;
    reactor_stats_add(&s->io, &x->io);
    s->heartbeat_sent += x->heartbeat_sent; s->heartbeat_received += x->heartbeat_received;
    s->pongs_received += x->pongs_received; s->pongs_stale += x->pongs_stale; s->heartbeat_timeouts += x->heartbeat_timeouts;
    if (x->heartbeat_rtt_max_ms > s->heartbeat_rtt_max_ms) s->heartbeat_rtt_max_ms = x->heartbeat_rtt_max_ms;
    s->owner_lag_events += x->owner_lag_events; s->owner_lag_ms += x->owner_lag_ms; s->heartbeat_active += x->heartbeat_active;
    s->discovery_attempts += x->discovery_attempts; s->discovery_syncs += x->discovery_syncs;
    s->discovery_served += x->discovery_served; s->discovery_failed += x->discovery_failed; s->member_rejected += x->member_rejected;
    s->anti_entropy_attempts += x->anti_entropy_attempts; s->anti_entropy_syncs += x->anti_entropy_syncs;
    s->delta_sent += x->delta_sent; s->delta_received += x->delta_received; s->delta_dropped += x->delta_dropped;
    s->members += x->members; if (!s->discovery_state) s->discovery_state = x->discovery_state;
    s->leave_sent += x->leave_sent; s->leave_received += x->leave_received;
    s->leave_tombstones += x->leave_tombstones; s->leave_unrecorded += x->leave_unrecorded;
    s->profile_rejected += x->profile_rejected; s->dial_deferred += x->dial_deferred; s->dial_refused += x->dial_refused;
    s->accept_refused += x->accept_refused; s->pending_timeouts += x->pending_timeouts;
    s->identity_conflicts += x->identity_conflicts; s->conflicts_concurrent += x->conflicts_concurrent;
    s->conflicts_replaced += x->conflicts_replaced; s->conflicts_dropped += x->conflicts_dropped;
    s->conflicts_unverified += x->conflicts_unverified; s->dial_plans += x->dial_plans;
}
void server_peer_network_stats(ServerPeerNetwork *n, ServerPeerNetworkStats *out) {
    *out = n->stats; server_reactor_stats(n->reactor, &out->io);
    if (n->shard) return;
    lock(n->control); ServerPeerNetworkStats shared = n->control->stats; pthread_mutex_unlock(&n->control->mu);
    server_peer_network_stats_add(out, &shared);
}
void server_peer_network_stop(ServerPeerNetwork *n) {
    if (!n || n->stopped) return;
    assert(!n->stepping); n->stopped = true;
    close_admission(n);
    for (uint32_t i = 0; i < n->capacity; i++) end_fail(n, i, PEER_CLOSED);
    server_reactor_stop(n->reactor);
}
uint32_t server_peer_control_shards(const ServerPeerControl *c) { return c->shards; }
void server_peer_control_free(ServerPeerControl *c) {
    if (!c) return;
    for (uint32_t s = 0; s < c->shards; ++s) { assert(!c->networks[s]); if (c->handoff) handoff_close_locked(c, s); }
    server_budget_free(c->discovery_budget);
    server_budget_free(c->tls_parent); server_budget_free(c->tx_parent); server_budget_free(c->rx_parent);
#if GOGO_PEER_TLS
    free(c->member_entries); free(c->member_scratch); free(c->member_versions); free(c->member_seen);
#endif
    free(c->handoff); free(c->remote);
    pthread_mutex_destroy(&c->mu); free(c);
}
ServerResult server_peer_control_new(const ServerPeerHost *h, const ServerPeerNetworkConfig *config,
                                     uint32_t shards, ServerPeerControl **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!h || !config || !shards || shards > SERVER_PEER_SHARDS_MAX) return SERVER_INVALID;
    ServerPeerControl *c = calloc(1, sizeof *c); if (!c) return SERVER_NOMEM;
    if (pthread_mutex_init(&c->mu, NULL)) { free(c); return SERVER_NOMEM; }
    c->guard = (PeerLeaseGuard){guard_enter, guard_leave, c};
    c->host = h; c->peers = server_peer_host_config(h); c->shards = shards;
    c->peer_capacity = server_peer_capacity(c->peers); c->capacity = c->peer_capacity+c->peers->max_pending;
    ServerResult r = SERVER_NOMEM;
    c->remote = calloc(c->peer_capacity+1, sizeof *c->remote);
    c->handoff = calloc((size_t)shards*(c->peers->max_pending ? c->peers->max_pending : 1), sizeof *c->handoff);
    if (!c->remote || !c->handoff) goto fail;
    for (uint32_t i = 0; i < c->peer_capacity; i++) {
        c->remote[i].outbound = c->remote[i].active = c->remote[i].sync.outbound = NONE;
        c->remote[i].seen.result = c->remote[i].sync.seen.result = -1;
    }
    for (uint32_t i = 0; i < c->peers->peer_count; i++) {
        Remote *p = &c->remote[i]; p->used = p->fixed = true; p->address = c->peers->peers[i].address;
        p->source = SERVER_PEER_SOURCE_STATIC;
        (void)peer_lease_init(&p->lease, &c->peers->peers[i].id); p->lease.guard = &c->guard;
        p->dialer = peer128_compare(server_peer_host_id(h), &p->lease.peer) < 0;
    }
    r = SERVER_INVALID;
    if (!c->peers->discovery && (config->capabilities & PEER_CAP_MEMBERS)) goto fail;
#if GOGO_PEER_TLS
    if (c->peers->discovery) {
        uint32_t capacity = 2*c->peer_capacity+1;
        if (capacity > PEER_MEMBERS_MAX) capacity = PEER_MEMBERS_MAX;
        c->member_entries = calloc(capacity, sizeof *c->member_entries);
        c->member_scratch = calloc(capacity, sizeof *c->member_scratch);
        c->member_versions = calloc(capacity, sizeof *c->member_versions);
        c->member_seen = calloc((size_t)c->peer_capacity*capacity, sizeof *c->member_seen);
        if (!c->member_entries || !c->member_scratch || !c->member_versions || !c->member_seen) { r = SERVER_NOMEM; goto fail; }
        uint32_t ttl = server_peer_member_ttl(c->peers);
        if (peer_members_init(&c->members, c->member_entries, c->member_scratch, (uint16_t)capacity, ttl) != PEER_OK) goto fail;
        c->local_member = (PeerMemberRecord){.peer=*server_peer_host_id(h), .boot=*server_peer_host_boot(h),
            .revision=1, .capabilities=config->capabilities | PEER_CAP_MEMBERS, .ttl_ms=ttl, .address_count=1};
        memcpy(c->local_member.name, c->peers->peer_name, sizeof c->local_member.name);
        memcpy(c->local_member.addresses[0].ip, c->peers->advertise.ip, 4);
        c->local_member.addresses[0].port = c->peers->advertise.port;
        PeerMemberSource local = {c->local_member.peer, c->local_member.boot}; uint64_t now = members_now(c);
        if (peer_members_merge(&c->members, &c->local_member, 1, &local, now) != PEER_OK ||
            peer_members_pin(&c->members, &local, true, now) != PEER_OK) goto fail;
        members_touched(c);
        c->stats.members = 1;
        c->stats.discovery_state = c->peers->discovery == SERVER_DISCOVERY_JOIN ? 1 : 3;
        for (uint32_t i = 0; i < c->peers->seed_count; ++i) { c->seeds[i].outbound = NONE; c->seeds[i].seen.result = -1; }
    }
#else
    if (c->peers->discovery) goto fail;
#endif
    if (shards > 1 && config->budget) {
        ServerBudgetLimits rl = {config->rx_bytes, config->rx_items, config->rx_bytes/8, config->rx_items/8};
        r = server_budget_new(config->budget, "net.rx", &rl, &c->rx_parent); if (r != SERVER_OK) goto fail;
#if GOGO_PEER_TLS
        if (c->peers->security == PEER_TLS) {
            ServerBudgetLimits tl = {.bytes = config->tls_connection_bytes ? config->tls_connection_bytes*c->capacity : SERVER_BUDGET_UNLIMITED,
                .items = c->capacity};
            r = server_budget_new(config->budget, "tls", &tl, &c->tls_parent); if (r != SERVER_OK) goto fail;
        }
#endif
    }
    if (shards > 1 && config->reactor.budget_name) {
        const ServerReactorConfig *x = &config->reactor;
        ServerBudgetLimits xl = {x->tx_bytes, x->tx_items, x->control_tx_bytes, x->control_tx_items};
        r = server_budget_new(x->budget_parent, x->budget_name, &xl, &c->tx_parent); if (r != SERVER_OK) goto fail;
    }
    *out = c; return SERVER_OK;
fail:
    server_peer_control_free(c); return r;
}
void server_peer_network_free(ServerPeerNetwork *n) {
    if (!n) return;
    if (n->reactor) server_peer_network_stop(n);
    else if (n->listener >= 0) close(n->listener);
    ServerPeerControl *c = n->control;
    /* Unregistered before the RX inbox goes: other shards wake it (hand-offs,
     * gossip, admissions) through the control block. */
    if (c) {
        lock(c);
        if (c->networks[n->shard] == n) { c->networks[n->shard] = NULL; c->closed[n->shard] = true; handoff_close_locked(c, n->shard); }
        unlock(c);
    }
    server_reactor_free(n->reactor); server_inbox_free(n->rx);
#if GOGO_PEER_TLS
    if (n->ends) for (uint32_t i = 0; i < n->capacity; i++) {
        server_peer_tls_connection_free(n->ends[i].tls); end_uncharge(n, &n->ends[i]);
        if (n->ends[i].discovery_storage) {
            free(n->ends[i].discovery_storage);
            lock(n->control); assert(n->control->discovery_live); n->control->discovery_live--; unlock(n->control);
        }
    }
    server_budget_free(n->tls_budget);
    free(n->tls_keys); free(n->tls_slots);
#endif
    if (c && c->owned) server_peer_control_free(c);
    free(n->ends); free(n->active_end); free(n->handoff_scratch); free(n->events); free(n);
}
ServerResult server_peer_network_new(const ServerPeerHost *h, const ServerPeerNetworkConfig *c,
                                     const ServerPeerCallbacks *cb, ServerPeerNetwork **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!h || !c || !cb || !cb->up || !cb->frame || !cb->down || c->command_fd < -1 ||
        (c->capabilities & ~PEER_CAP_KNOWN) ||
        !(c->required & PEER_CAP_IDENTITY) || (c->required & ~c->capabilities) ||
        (c->capabilities & (PEER_CAP_IDENTITY | PEER_CAP_REF64)) != (PEER_CAP_IDENTITY | PEER_CAP_REF64) ||
        c->rx_bytes < server_message_cost(PEER_FRAME_MAX) ||
        c->reactor.prefix_bytes != 4 || c->reactor.max_frame_bytes != PEER_FRAME_MAX || c->reactor.max_write_bytes < PEER_FRAME_MAX ||
        (c->control && (c->shard >= c->control->shards || c->control->host != h)) || (!c->control && c->shard))
        return SERVER_INVALID;
    ServerPeerNetwork *n = calloc(1, sizeof *n); if (!n) return SERVER_NOMEM;
    n->host = h; n->peers = server_peer_host_config(h); n->config = *c; n->callbacks = *cb; n->listener = -1;
    n->shard = c->shard;
    n->heartbeat_ms = n->peers->heartbeat_ms ? n->peers->heartbeat_ms : 1000;
    n->heartbeat_timeout_ms = n->peers->heartbeat_timeout_ms ? n->peers->heartbeat_timeout_ms : 5000;
    n->config.reactor.allocator = NULL; /* both inboxes copy the callbacks */
    n->peer_capacity = server_peer_capacity(n->peers);
    n->capacity = n->peer_capacity + n->peers->max_pending; n->watch_count = n->capacity+3;
    n->dial_due = 0; n->dial_seen = UINT64_MAX;
    ServerResult r = SERVER_NOMEM;
    if (c->control) n->control = c->control;
    else {
        r = server_peer_control_new(h, c, 1, &n->control);
        if (r != SERVER_OK) { free(n); return r; }
        n->control->owned = true;
    }
    ServerPeerControl *x = n->control;
    n->ends = calloc(n->capacity, sizeof *n->ends); n->active_end = calloc(n->peer_capacity+1, sizeof *n->active_end);
    n->handoff_scratch = calloc(n->peers->max_pending ? n->peers->max_pending : 1, sizeof *n->handoff_scratch);
#if GOGO_PEER_TLS
    n->tls_mask = 1; while (n->tls_mask+1 < 4*n->capacity) n->tls_mask = n->tls_mask*2+1;
    n->tls_keys = malloc(((size_t)n->tls_mask+1)*sizeof *n->tls_keys);
    n->tls_slots = malloc(((size_t)n->tls_mask+1)*sizeof *n->tls_slots);
    if (n->tls_keys) for (uint32_t i = 0; i <= n->tls_mask; i++) n->tls_keys[i] = -1;
#endif
    n->events = calloc(n->watch_count, sizeof *n->events); r = SERVER_NOMEM;
    if (!n->ends || !n->active_end || !n->handoff_scratch || !n->events) goto fail;
#if GOGO_PEER_TLS
    if (!n->tls_keys || !n->tls_slots) goto fail;
#endif
    for (uint32_t i = 0; i < n->capacity; i++) n->ends[i].fd = -1;
    for (uint32_t i = 0; i <= n->peer_capacity; i++) n->active_end[i] = NONE;
    if (n->peers->discovery) { n->config.capabilities |= PEER_CAP_MEMBERS; n->config.required |= PEER_CAP_MEMBERS; }
    char name[SERVER_BUDGET_NAME]; bool sharded = x->shards > 1;
#if GOGO_PEER_TLS
    if (c->budget && n->peers->security == PEER_TLS) {
        ServerBudgetLimits tl = {.bytes = c->tls_connection_bytes ? c->tls_connection_bytes*n->capacity : SERVER_BUDGET_UNLIMITED,
            .items = n->capacity};
        snprintf(name, sizeof name, sharded ? "tls.%u" : "tls", n->shard);
        r = server_budget_new(sharded ? x->tls_parent : c->budget, name, &tl, &n->tls_budget); if (r != SERVER_OK) goto fail;
    }
    if (c->budget && n->peers->discovery && !n->shard) {
        uint32_t live = server_peer_discovery_capacity(n->peers);
        ServerBudgetLimits dl = {.bytes = (size_t)live*x->members.capacity*sizeof(PeerMemberRecord), .items = live};
        r = server_budget_new(c->budget, "discovery", &dl, &x->discovery_budget); if (r != SERVER_OK) goto fail;
    }
#endif
    snprintf(name, sizeof name, sharded ? "net.rx.%u" : "net.rx", n->shard);
    ServerInboxLimits l = {.generation = 1, .max_items = c->rx_items, .max_bytes = c->rx_bytes,
        .max_payload = PEER_FRAME_MAX, .max_producers = n->capacity, .max_sessions = n->capacity,
        .budget_parent = sharded ? x->rx_parent : c->budget, .budget_name = c->budget ? name : NULL, .budget_class = SERVER_BUDGET_DATA,
        .budget_control_bytes = c->budget ? c->rx_bytes/8 : 0, .budget_control_items = c->budget ? c->rx_items/8 : 0};
    r = server_inbox_new(&l, c->reactor.allocator, &n->rx); if (r != SERVER_OK) goto fail;
    ServerReactorConfig rc = c->reactor; rc.max_connections = n->capacity;
    char tx_name[SERVER_BUDGET_NAME];
    if (sharded && rc.budget_name) {
        snprintf(tx_name, sizeof tx_name, "%s.%u", rc.budget_name, n->shard);
        rc.budget_parent = x->tx_parent; rc.budget_name = tx_name;
    }
    if (c->budget) rc.rx_data = rx_data;
#if GOGO_PEER_TLS
    if (n->peers->security == PEER_TLS) {
        if (!server_peer_host_tls(h) || rc.map_events || rc.map_ready || rc.pending) { r = SERVER_INVALID; goto fail; }
        rc.socket_ops = (ServerSocketOps){n, tls_read, tls_write};
        rc.map_events = tls_events; rc.map_ready = tls_ready; rc.pending = tls_pending;
    }
#endif
    r = server_reactor_new_owned(&rc, n->watch_count, &n->reactor); if (r != SERVER_OK) goto fail;
    r = server_reactor_own_inbox(n->reactor, n->rx); if (r != SERVER_OK) goto fail;
    if (!n->shard) {
        r = SERVER_IO; n->listener = new_socket(); if (n->listener < 0) goto fail;
        int one = 1; struct sockaddr_in addr = address(&n->peers->listen);
        if (setsockopt(n->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
            bind(n->listener, (struct sockaddr *)&addr, sizeof addr) || listen(n->listener, (int)n->peers->max_pending)) goto fail;
        r = server_reactor_watch(n->reactor, 0, n->listener, 1, SERVER_READ); if (r != SERVER_OK) goto fail;
    }
    r = server_reactor_watch(n->reactor, n->capacity+1, server_inbox_fd(n->rx), 1, SERVER_READ); if (r != SERVER_OK) goto fail;
    if (c->command_fd >= 0) { r = server_reactor_watch(n->reactor, n->capacity+2, c->command_fd, 1, SERVER_READ); if (r != SERVER_OK) goto fail; }
    lock(x);
    if (x->networks[n->shard]) r = SERVER_BUSY;
    else { x->networks[n->shard] = n; x->closed[n->shard] = false; }
    unlock(x);
    if (r != SERVER_OK) goto fail;
    *out = n; return SERVER_OK;
fail:
    { int saved = errno; server_peer_network_free(n); errno = saved; return r; }
}
