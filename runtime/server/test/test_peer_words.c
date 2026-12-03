/* Exhaustive interleaving check of the bridge's word protocol (design
 * docs/plans/2026-12-02-server-scaling-design.md §6.2, §6.5). A small model
 * of the protocol, not the bridge itself: every step below is one atomic
 * action (one seq_cst load or store, or one critical section of the control
 * lock), and a depth-first search runs every interleaving of 2 writers and
 * 2 readers. That is valid because the bridge uses seq_cst for every
 * protocol word, so its executions are interleavings of these steps; a
 * relaxed order would need a C11 model checker instead.
 *
 * Each rule has a switch that breaks it. The test requires no violation
 * with every rule kept, and a violation for each broken rule, so a model
 * that stopped exercising a rule would fail here too. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x); abort(); } } while (0)

enum { V_EVENT_ORDER = 1, V_REUSE = 2, V_LOST_FRAME = 4, V_LOST_WAKE = 8, V_LEAK = 16, V_STUCK = 32 };
typedef struct Rules {
    bool event_first;      /* break: DOWN appended before the words are stored */
    bool inc_after_check;  /* break: pending incremented after validating */
    bool no_cleaned;       /* break: a slot is reused without the cleaned[] handshake */
    bool per_route_fence;  /* break: no connection word, routes fenced one by one */
    bool no_force_sync;    /* break: a valid but not installed record is dropped */
    bool flag_after_retry; /* break: credit_blocked stored after the last reservation attempt */
    bool no_release_wake;  /* break: a refused reserve's uncharge does not wake the receiver */
    bool no_backstop;      /* break: local_routes does not wake an owner that owes a cleaned pass */
    bool no_drain_check;   /* break: the receiver trusts the I/O thread's lock-free check */
    bool private_generation; /* break: a shard starts a slot's generations from its own counter */
    bool one_flag;         /* break: one credit_blocked flag for all shards, its waker wakes one shard */
} Rules;
static Rules rules;
static unsigned found;   /* union of violations over all interleavings */
static uint64_t visited; /* distinct states explored */

/* Explored-state set: every interleaving reaching the same state continues
 * identically, so each state is expanded once (states are compared as
 * bytes; they start zeroed and are copied with memcpy). */
static struct { uint8_t *at; size_t size, used, cap; } seen;
static uint64_t state_hash(const void *p, size_t n) {
    const uint8_t *b = p; uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static void seen_reset(size_t size) {
    free(seen.at); seen.size = size; seen.used = 0; seen.cap = 1u << 16;
    seen.at = calloc(seen.cap, size+1); CHECK(seen.at);
}
/* True when the state was not seen before (and records it). */
static bool seen_add(const void *state) {
    if (2*(seen.used+1) > seen.cap) {
        uint8_t *old = seen.at; size_t cap = seen.cap;
        seen.cap *= 2; seen.at = calloc(seen.cap, seen.size+1); CHECK(seen.at); seen.used = 0;
        for (size_t i = 0; i < cap; ++i) if (old[i*(seen.size+1)]) (void)seen_add(old+i*(seen.size+1)+1);
        free(old);
    }
    for (size_t i = state_hash(state, seen.size) & (seen.cap-1);; i = (i+1) & (seen.cap-1)) {
        uint8_t *e = seen.at+i*(seen.size+1);
        if (!e[0]) { e[0] = 1; memcpy(e+1, state, seen.size); seen.used++; visited++; return true; }
        if (!memcmp(e+1, state, seen.size)) return false;
    }
}

/* ---- model 1: fence, events, slot reuse (2 routes on one connection) ----
 * Writers: F (a worker's fail(): fences the connection) and D (the control
 * thread: route down, then reclaims slot A for generation 2 once cleaned).
 * Readers: S (sender: watches events, sends on A then B, then syncs) and
 * R (receiver: watches events, drains, syncs). */
enum { A, B, ROUTES };
#define LIVE(g) ((uint32_t)(g) << 2 | 1u)   /* route word: active, not fenced */
#define CONN(g) ((uint32_t)(g) << 1)        /* connection word: live */
#define FENCED(w) ((w) | 2u)
typedef struct M1 {
    uint32_t word[ROUTES], conn; int gen[ROUTES];
    int pending[ROUTES];
    int queue[4], queued;           /* frames: route*16+generation */
    int journal[8], events;         /* DOWN events: route+1 */
    int cleaned_s[ROUTES], cleaned_r[ROUTES];
    bool installed_s[ROUTES], installed_r[ROUTES];
    /* thread program counters and locals */
    int f_pc, d_pc, s_pc, r_pc;
    int s_route, s_seen, s_seen_at_check, s_c, s_w, s_inc;
    int r_seen, r_seen_at_check, r_frame, r_c, r_w;
    int published, delivered;
    unsigned violation;
} M1;
static bool m1_down_seen(int seen_mask, int route) { return seen_mask & (1 << route); }
static int m1_observe(const M1 *m) { int mask = 0; for (int i = 0; i < m->events; ++i) mask |= 1 << (m->journal[i]-1); return mask; }
/* Seen DOWN for route, or for any route of its connection (one connection here). */
static bool m1_connection_down(int seen_mask) { return seen_mask != 0; }
static bool m1_fenced(const M1 *m) {
    return rules.per_route_fence ? (m->word[A] & 2u) && (m->word[B] & 2u) : (m->conn & 1u);
}
static bool m1_step(M1 *m, int t) {
    switch (t) {
    case 0: { /* F: fence the connection; each store and append is its own step */
        enum { STORE_CONN, STORE_A, STORE_B, EV_A, EV_B, END };
        static const int keep[] = {STORE_CONN, EV_A, EV_B, END}, first[] = {EV_A, EV_B, STORE_CONN, END},
            per_route[] = {STORE_A, EV_A, STORE_B, EV_B, END};
        const int *script = rules.event_first ? first : rules.per_route_fence ? per_route : keep;
        switch (script[m->f_pc]) {
        case STORE_CONN: m->conn |= 1u; break;
        case STORE_A: m->word[A] = FENCED(m->word[A]); break;
        case STORE_B: m->word[B] = FENCED(m->word[B]); break;
        case EV_A: m->journal[m->events++] = A+1; break;
        case EV_B: m->journal[m->events++] = B+1; break;
        default: return false;
        }
        m->f_pc++; return true;
    }
    case 1: /* D: route down once fenced, then reclaim slot A */
        if (m->d_pc == 0) {
            if (!m1_fenced(m) || m->events < ROUTES) return false;
            for (int i = 0; i < ROUTES; ++i) m->word[i] = (uint32_t)m->gen[i] << 2 | 4u | 2u; /* retiring, fenced */
            m->d_pc = 1; return true;
        }
        /* Reuse is three steps, as in the bridge: terminals() takes the
         * snapshot under the lock, the mux is told the slot is cleaned
         * outside it, and only a later mux_up stores the new word. */
        if (m->d_pc == 1) { /* terminals snapshot */
            if (m->pending[A]) return false;
            if (!rules.no_cleaned && (m->cleaned_s[A] != m->gen[A] || m->cleaned_r[A] != m->gen[A])) return false;
            m->d_pc = 2; return true;
        }
        if (m->d_pc == 2) { m->d_pc = 3; return true; } /* mux_cleaned */
        if (m->d_pc == 3) { /* mux_up of a new connection on the slot */
            for (int i = 0; i < m->queued; ++i) if (m->queue[i] == A*16+m->gen[A]) m->violation |= V_REUSE;
            m->gen[A]++; m->conn = CONN(2); m->word[A] = LIVE(m->gen[A]);
            m->d_pc = 4; return true;
        }
        return false;
    case 2: { /* S */
        int x = m->s_route;
        switch (m->s_pc) {
        case 0: m->s_seen = m1_observe(m); m->s_pc = 1; return true;
        case 1: m->s_seen_at_check = m->s_seen; m->s_inc = 0;
            if (!rules.inc_after_check) { m->pending[x]++; m->s_inc = 1; }
            m->s_pc = 2; return true;
        case 2: m->s_c = (int)m->conn; m->s_pc = 3; return true;
        case 3: m->s_w = (int)m->word[x]; m->s_pc = 4; return true;
        case 4: {
            bool ok = (uint32_t)m->s_c == CONN(1) && (uint32_t)m->s_w == LIVE(1);
            if (!ok) { if (m->s_inc) m->pending[x]--; m->s_pc = 6; return true; }
            m->s_pc = 5;
            if (rules.inc_after_check) { m->pending[x]++; m->s_inc = 1; }
            return true;
        }
        case 5: /* publish */
            if (m1_connection_down(m->s_seen_at_check)) m->violation |= V_EVENT_ORDER;
            if (m->gen[x] != 1) m->violation |= V_REUSE;
            m->queue[m->queued++] = x*16+1; m->published++; m->s_pc = 6; return true;
        case 6: /* next route, or sync */
            if (x == A) { m->s_route = B; m->s_pc = 0; return true; }
            m->s_pc = 7; return true;
        case 7: /* sync: uninstall dead routes, then mark them cleaned */
            if (!(m->word[A] & 4u)) return false; /* waits for the down */
            for (int i = 0; i < ROUTES; ++i) { m->installed_s[i] = false; m->cleaned_s[i] = 1; }
            m->s_pc = 8; return true;
        }
        return false;
    }
    case 3: /* R: observe, then drain one frame or sync */
        switch (m->r_pc) {
        case 0: m->r_seen = m1_observe(m); m->r_pc = 1; return true;
        case 1:
            if (m->queued) {
                m->r_frame = m->queue[0]; memmove(m->queue, m->queue+1, (size_t)--m->queued*sizeof *m->queue);
                m->r_seen_at_check = m->r_seen; m->r_pc = 2; return true;
            }
            if (m->installed_r[A] && (m->word[A] & 4u) && !m->pending[A] && !m->pending[B]) {
                for (int i = 0; i < ROUTES; ++i) { m->installed_r[i] = false; m->cleaned_r[i] = 1; }
                m->r_pc = 0; return true;
            }
            return false; /* keeps draining: a late frame is dropped, never left queued */
        case 2: m->r_c = (int)m->conn; m->r_pc = 3; return true;
        case 3: m->r_w = (int)m->word[m->r_frame/16]; m->r_pc = 4; return true;
        case 4: {
            int x = m->r_frame/16, g = m->r_frame%16;
            if ((uint32_t)m->r_c == CONN(1) && g == 1 && (uint32_t)m->r_w == LIVE(1)) {
                if (m1_down_seen(m->r_seen_at_check, x)) m->violation |= V_EVENT_ORDER;
                m->delivered++;
            }
            m->pending[x]--; m->r_pc = 0; return true;
        }
        }
        return false;
    }
    return false;
}
static void m1_search(const M1 *m) {
    if (!seen_add(m)) return;
    bool any = false;
    for (int t = 0; t < 4; ++t) {
        M1 next; memcpy(&next, m, sizeof next);
        if (!m1_step(&next, t)) continue;
        any = true;
        if (next.violation) { found |= next.violation; continue; }
        m1_search(&next);
    }
    if (!any && (m->pending[A] || m->pending[B])) found |= V_LEAK;
}
static unsigned m1_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M1));
    M1 m; memset(&m, 0, sizeof m);
    m.word[A] = m.word[B] = LIVE(1); m.conn = CONN(1); m.gen[A] = m.gen[B] = 1;
    m.installed_s[A] = m.installed_s[B] = m.installed_r[A] = m.installed_r[B] = true;
    m1_search(&m); return found;
}

/* ---- model 2: a frame sent the moment a local pair comes up ----
 * C (control) stores the pair's word, then marks the receiver dirty. S
 * syncs as soon as the word is live and sends one frame. R drains; a record
 * for a route it has not installed forces a sync of that slot when its word
 * is current (the rule), or is dropped (broken). Nothing fences the pair, so
 * every published frame must be delivered. */
typedef struct M2 {
    uint32_t word; bool dirty_r, installed_s, installed_r;
    int queued, published, delivered, pending;
    int c_pc, s_pc, r_pc, r_frame; uint32_t r_w;
    unsigned violation;
} M2;
static bool m2_step(M2 *m, int t) {
    switch (t) {
    case 0:
        if (m->c_pc == 0) { m->word = LIVE(1); m->c_pc = 1; return true; }
        if (m->c_pc == 1) { m->dirty_r = true; m->c_pc = 2; return true; }
        return false;
    case 1:
        if (m->s_pc == 0) { if (m->word != LIVE(1)) return false; m->installed_s = true; m->s_pc = 1; return true; }
        if (m->s_pc == 1) { m->pending++; m->s_pc = 2; return true; }
        if (m->s_pc == 2) { if (m->word != LIVE(1)) { m->pending--; m->s_pc = 4; return true; } m->s_pc = 3; return true; }
        if (m->s_pc == 3) { m->queued++; m->published++; m->s_pc = 4; return true; }
        return false;
    case 2:
        if (m->r_pc == 0) {
            if (m->dirty_r) { m->dirty_r = false; m->installed_r = m->word == LIVE(1); return true; }
            if (!m->queued) return false;
            m->queued--; m->r_pc = 1; return true;
        }
        if (m->r_pc == 1) { /* not installed: decide */
            if (m->installed_r) { m->r_pc = 3; return true; }
            m->r_w = m->word; m->r_pc = 2; return true;
        }
        if (m->r_pc == 2) {
            if (!rules.no_force_sync && m->r_w == LIVE(1)) m->installed_r = true;
            m->r_pc = 3; return true;
        }
        if (m->r_pc == 3) {
            if (m->installed_r && m->word == LIVE(1)) m->delivered++;
            m->pending--; m->r_pc = 0; return true;
        }
        return false;
    }
    return false;
}
static void m2_search(const M2 *m) {
    if (!seen_add(m)) return;
    bool any = false;
    for (int t = 0; t < 3; ++t) {
        M2 next; memcpy(&next, m, sizeof next);
        if (!m2_step(&next, t)) continue;
        any = true; m2_search(&next);
    }
    if (!any) {
        if (m->delivered != m->published) found |= V_LOST_FRAME;
        if (m->pending) found |= V_LEAK;
    }
}
static unsigned m2_run(Rules r) { rules = r; found = 0; visited = 0; seen_reset(sizeof(M2)); M2 m; memset(&m, 0, sizeof m); m2_search(&m); return found; }

/* ---- model 3: credit_blocked ----
 * RX storage holds one buffer, held by a queued frame. The I/O thread tries
 * to reserve for a grant; on failure it stores credit_blocked and retries
 * (the rule) or only stores it (broken), then sleeps until woken. A worker
 * releases the frame, then reads the flag and wakes the I/O thread if set.
 * No interleaving may leave the I/O thread asleep with free storage. */
typedef struct M3 {
    int used; bool flag, wake, granted;
    int io_pc, w_pc;
} M3;
static bool m3_step(M3 *m, int t) {
    if (t == 0) switch (m->io_pc) {
        case 0: if (!m->used) { m->used = 1; m->granted = true; m->io_pc = 9; } else m->io_pc = 1; return true;
        case 1: m->flag = true; m->io_pc = rules.flag_after_retry ? 3 : 2; return true;
        case 2: if (!m->used) { m->used = 1; m->granted = true; m->io_pc = 9; } else m->io_pc = 3; return true;
        case 3: if (!m->wake) return false; m->wake = false; m->io_pc = 0; return true; /* asleep */
        default: return false;
    }
    switch (m->w_pc) {
    case 0: m->used = 0; m->w_pc = 1; return true;
    case 1: if (m->flag) { m->flag = false; m->wake = true; } m->w_pc = 2; return true;
    default: return false;
    }
}
static void m3_search(const M3 *m) {
    if (!seen_add(m)) return;
    bool any = false;
    for (int t = 0; t < 2; ++t) { M3 next; memcpy(&next, m, sizeof next); if (m3_step(&next, t)) { any = true; m3_search(&next); } }
    if (!any && !m->granted) found |= V_LOST_WAKE;
}
static unsigned m3_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M3)); M3 m; memset(&m, 0, sizeof m); m.used = 1; m3_search(&m); return found;
}

/* ---- model 4: a retiring local pair with an idle receiver ----
 * The pair a/z is fenced and retiring; the retire bumped the epoch and woke
 * R once. S has not synced and sends twice: each reserve charges the
 * route's pending and R's RX pending, sees the dead word and uncharges;
 * then S syncs and marks a cleaned. R runs only when woken (wake_r, its
 * inbox's wake): it syncs (uninstalls z), then its cleaned[] pass, gated as
 * in the code by the epoch or an owed slot (left), checks its RX pending.
 * Control reclaims the pair once both pendings are zero and both owners
 * cleaned; its timed pass may also wake R as a backstop. No interleaving
 * may leave the pair retiring with nothing left to run. */
typedef struct M4 {
    int pend_route, pend_rx, sends;
    bool cleaned_s, cleaned_r, installed_r, wake_r, left, reclaimed;
    int epoch, seen;
    int s_pc, r_pc;
} M4;
static bool m4_step(M4 *m, int t) {
    switch (t) {
    case 0: /* S */
        if (m->s_pc == 0) { if (m->sends == 2) { m->s_pc = 3; return true; } m->pend_route++; m->pend_rx++; m->s_pc = 1; return true; }
        if (m->s_pc == 1) { m->s_pc = 2; return true; } /* loads the word: retiring, refused */
        if (m->s_pc == 2) {
            if (--m->pend_rx == 0 && !rules.no_release_wake) m->wake_r = true; /* the route is retiring */
            m->pend_route--; m->sends++; m->s_pc = 0; return true;
        }
        if (m->s_pc == 3) { m->cleaned_s = true; m->s_pc = 4; return true; } /* sync, cleaned pass */
        return false;
    case 1: /* R */
        if (m->r_pc == 0) { if (!m->wake_r) return false; m->wake_r = false; m->installed_r = false; m->r_pc = 1; return true; }
        if (m->r_pc == 1) {
            if (m->left || m->epoch != m->seen) {
                m->seen = m->epoch; m->left = false;
                if (!m->cleaned_r) { if (!m->pend_rx && !m->installed_r) m->cleaned_r = true; else m->left = true; }
            }
            m->r_pc = 0; return true;
        }
        return false;
    case 2: /* control: reclaim, or the backstop wake */
        if (m->reclaimed) return false;
        if (!m->pend_route && !m->pend_rx && m->cleaned_s && m->cleaned_r) { m->reclaimed = true; return true; }
        if (!rules.no_backstop && !m->pend_rx && !m->cleaned_r && !m->wake_r) { m->wake_r = true; return true; }
        return false;
    }
    return false;
}
static void m4_search(const M4 *m) {
    if (!seen_add(m)) return;
    bool any = false;
    for (int t = 0; t < 3; ++t) { M4 next; memcpy(&next, m, sizeof next); if (m4_step(&next, t)) { any = true; m4_search(&next); } }
    if (!any && !m->reclaimed) found |= V_STUCK;
}
static unsigned m4_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M4)); M4 m; memset(&m, 0, sizeof m);
    m.installed_r = m.wake_r = true; m.epoch = 1; m4_search(&m); return found;
}

/* ---- model 5: an I/O thread delivers a network frame without the lock ----
 * I (an I/O shard) checks the route word (a load), then publishes the frame
 * into R's queue (design §6.2 on the I/O side: no bridge lock per frame). F
 * fences the connection: the connection word, the route word, then DOWN. R
 * watches the journal and drains: it re-checks the words for every record
 * (the rule) or trusts the I/O thread's check (broken). A frame published
 * after its check raced with the fence must not reach a program that has
 * seen DOWN. */
typedef struct M5 {
    uint32_t word, conn; int events, queued, delivered;
    int i_pc, f_pc, r_pc, r_seen, r_c, r_w;
    unsigned violation;
} M5;
static bool m5_step(M5 *m, int t) {
    switch (t) {
    case 0: /* I */
        if (m->i_pc == 0) { m->i_pc = m->word == LIVE(1) ? 1 : 2; return true; }
        if (m->i_pc == 1) { m->queued++; m->i_pc = 2; return true; }
        return false;
    case 1: /* F */
        if (m->f_pc == 0) { m->conn |= 1u; m->f_pc = 1; return true; }
        if (m->f_pc == 1) { m->word = FENCED(m->word); m->f_pc = 2; return true; }
        if (m->f_pc == 2) { m->events++; m->f_pc = 3; return true; }
        return false;
    case 2: /* R: observe, take, check (two loads), deliver */
        if (m->r_pc == 0) { if (!m->queued) return false; m->r_seen = m->events; m->queued--; m->r_pc = 1; return true; }
        if (m->r_pc == 1) { m->r_c = (int)m->conn; m->r_pc = 2; return true; }
        if (m->r_pc == 2) { m->r_w = (int)m->word; m->r_pc = 3; return true; }
        if (m->r_pc == 3) {
            if (rules.no_drain_check || ((uint32_t)m->r_c == CONN(1) && (uint32_t)m->r_w == LIVE(1))) {
                if (m->r_seen) m->violation |= V_EVENT_ORDER;
                m->delivered++;
            }
            m->r_pc = 0; return true;
        }
        return false;
    }
    return false;
}
static void m5_search(const M5 *m) {
    if (!seen_add(m)) return;
    for (int t = 0; t < 3; ++t) {
        M5 next; memcpy(&next, m, sizeof next);
        if (!m5_step(&next, t)) continue;
        if (next.violation) { found |= next.violation; continue; }
        m5_search(&next);
    }
}
static unsigned m5_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M5)); M5 m; memset(&m, 0, sizeof m);
    m.word = LIVE(1); m.conn = CONN(1); m5_search(&m); return found;
}

/* ---- model 6: a route slot moves between I/O shards ----
 * Shard A holds the slot's route (generation 1) and its connection's lease.
 * W, a worker, has the route installed; it uninstalls it and marks the slot
 * cleaned for the generation it saw. A retires the route once W's cleaned
 * matches, releases the lease, and B (another shard) claims it and brings
 * the slot up with the next generation: from the shared counter (the rule)
 * or from its own, which starts at 0 (broken). The worker then installs B's
 * route. A's terminals check for B's later retirement compares cleaned with
 * B's generation: a repeated generation would find W's old mark and reuse
 * the slot while W still has the new route installed. */
typedef struct M6 {
    int shared, own_b, gen, word_live, cleaned, installed, retiring, lease; /* lease: 0 A, 1 free, 2 B */
    int a_pc, b_pc, w_pc;
    unsigned violation;
} M6;
static bool m6_step(M6 *m, int t) {
    switch (t) {
    case 0: /* A: down, then retire once cleaned, then release */
        if (m->a_pc == 0) { m->word_live = 0; m->retiring = 1; m->a_pc = 1; return true; }
        if (m->a_pc == 1) { if (m->cleaned != m->gen) return false; m->retiring = 0; m->a_pc = 2; return true; }
        if (m->a_pc == 2) { m->lease = 1; m->a_pc = 3; return true; }
        return false;
    case 1: /* B: claim, up with the next generation, later down and retire */
        if (m->b_pc == 0) { if (m->lease != 1) return false; m->lease = 2; m->b_pc = 1; return true; }
        if (m->b_pc == 1) {
            m->gen = rules.private_generation ? ++m->own_b : ++m->shared;
            m->word_live = 1; m->b_pc = 2; return true;
        }
        if (m->b_pc == 2) { m->word_live = 0; m->retiring = 1; m->b_pc = 3; return true; }
        if (m->b_pc == 3) { /* terminals: reuse once every endpoint cleaned this generation */
            if (m->cleaned != m->gen) return false;
            if (m->installed) m->violation |= V_REUSE;
            m->retiring = 0; m->b_pc = 4; return true;
        }
        return false;
    case 2: /* W (w_pc: the generation it has installed, or last uninstalled):
             * uninstall a dead route, then mark it cleaned; install a live one */
        if (m->installed && !m->word_live) { m->installed = 0; return true; }
        if (!m->installed && m->cleaned != m->w_pc) { m->cleaned = m->w_pc; return true; }
        if (!m->installed && m->word_live && m->b_pc >= 2) { m->installed = 1; m->w_pc = m->gen; return true; }
        return false;
    }
    return false;
}
static void m6_search(const M6 *m) {
    if (!seen_add(m)) return;
    for (int t = 0; t < 3; ++t) {
        M6 next; memcpy(&next, m, sizeof next);
        if (!m6_step(&next, t)) continue;
        if (next.violation) { found |= next.violation; continue; }
        m6_search(&next);
    }
}
static unsigned m6_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M6)); M6 m; memset(&m, 0, sizeof m);
    m.shared = m.gen = 1; m.word_live = 1; m.installed = 1; m.w_pc = 1; m6_search(&m); return found;
}

/* ---- model 7: credit_blocked with two I/O shards ----
 * A worker's RX storage holds two buffers, both used by queued frames. Each
 * shard fails to reserve for a grant, stores its own flag, retries, and
 * sleeps until woken. The worker releases the frames one by one and after
 * each release wakes every shard whose flag is set (the rule). Broken: one
 * flag for all shards, cleared by the worker, which wakes one shard. No
 * shard may sleep with free storage. */
typedef struct M7 {
    int used; bool flag[2], wake[2], granted[2];
    int pc[2], w_pc;
} M7;
static bool m7_step(M7 *m, int t) {
    if (t < 2) switch (m->pc[t]) {
        case 0: if (m->used < 2) { m->used++; m->granted[t] = true; m->pc[t] = 9; } else m->pc[t] = 1; return true;
        case 1: m->flag[rules.one_flag ? 0 : t] = true; m->pc[t] = 2; return true;
        case 2: if (m->used < 2) { m->used++; m->granted[t] = true; m->pc[t] = 9; } else m->pc[t] = 3; return true;
        case 3: if (!m->wake[t]) return false; m->wake[t] = false; m->pc[t] = 0; return true;
        default: return false;
    }
    switch (m->w_pc) {
    case 0: case 2: m->used--; m->w_pc++; return true;
    case 1: case 3:
        if (rules.one_flag) { if (m->flag[0]) { m->flag[0] = false; m->wake[0] = true; } }
        else for (int s = 0; s < 2; ++s) if (m->flag[s]) { m->flag[s] = false; m->wake[s] = true; }
        m->w_pc++; return true;
    default: return false;
    }
}
static void m7_search(const M7 *m) {
    if (!seen_add(m)) return;
    bool any = false;
    for (int t = 0; t < 3; ++t) { M7 next; memcpy(&next, m, sizeof next); if (m7_step(&next, t)) { any = true; m7_search(&next); } }
    if (!any) for (int s = 0; s < 2; ++s) if (!m->granted[s] && m->used < 2) found |= V_LOST_WAKE;
}
static unsigned m7_run(Rules r) {
    rules = r; found = 0; visited = 0; seen_reset(sizeof(M7)); M7 m; memset(&m, 0, sizeof m); m.used = 2; m7_search(&m); return found;
}

int main(void) {
    Rules keep = {0}, r;
    CHECK(m1_run(keep) == 0); uint64_t n1 = visited;
    r = keep; r.event_first = true; CHECK(m1_run(r) & V_EVENT_ORDER);
    r = keep; r.per_route_fence = true; CHECK(m1_run(r) & V_EVENT_ORDER);
    /* Either guard alone prevents reuse with a frame in flight (the
     * cleaned[] handshake is what the bridge relies on; increment before
     * validate makes zero pending mean nothing queued); without both, a
     * frame of the old generation is published into the reused slot. */
    r = keep; r.inc_after_check = true; CHECK(m1_run(r) == 0);
    r = keep; r.no_cleaned = true; CHECK(m1_run(r) == 0);
    r = keep; r.inc_after_check = r.no_cleaned = true; CHECK(m1_run(r) & V_REUSE);
    printf("peer words: fence, event order and slot reuse over %llu states PASS\n", (unsigned long long)n1);
    CHECK(m2_run(keep) == 0); uint64_t n2 = visited;
    r = keep; r.no_force_sync = true; CHECK(m2_run(r) & V_LOST_FRAME);
    printf("peer words: valid but not installed record forces a sync, %llu states PASS\n", (unsigned long long)n2);
    CHECK(m3_run(keep) == 0); uint64_t n3 = visited;
    r = keep; r.flag_after_retry = true; CHECK(m3_run(r) & V_LOST_WAKE);
    printf("peer words: credit_blocked before the retry loses no wake-up, %llu states PASS\n", (unsigned long long)n3);
    CHECK(m4_run(keep) == 0); uint64_t n4 = visited;
    r = keep; r.no_backstop = true; CHECK(m4_run(r) == 0);   /* either wake alone suffices */
    r = keep; r.no_release_wake = true; CHECK(m4_run(r) == 0);
    r = keep; r.no_release_wake = r.no_backstop = true; CHECK(m4_run(r) & V_STUCK);
    printf("peer words: a retiring pair's idle receiver is woken to finish cleaning, %llu states PASS\n", (unsigned long long)n4);
    CHECK(m5_run(keep) == 0); uint64_t n5 = visited;
    r = keep; r.no_drain_check = true; CHECK(m5_run(r) & V_EVENT_ORDER);
    printf("peer words: lock-free I/O delivery is safe because the drain checks again, %llu states PASS\n", (unsigned long long)n5);
    CHECK(m6_run(keep) == 0); uint64_t n6 = visited;
    r = keep; r.private_generation = true; CHECK(m6_run(r) & V_REUSE);
    printf("peer words: a slot moving between shards keeps rising generations, %llu states PASS\n", (unsigned long long)n6);
    CHECK(m7_run(keep) == 0); uint64_t n7 = visited;
    r = keep; r.one_flag = true; CHECK(m7_run(r) & V_LOST_WAKE);
    printf("peer words: a worker wakes every shard whose credit_blocked is set, %llu states PASS\n", (unsigned long long)n7);
    free(seen.at);
    return 0;
}
