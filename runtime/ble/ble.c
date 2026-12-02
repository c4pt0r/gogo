/* The "ble" port (ble.h). */
#include "ble.h"
#include "actor.h"
#include "heap.h"
#include "msg.h"
#include "bytes.h"
#include "opcodes.h"
#include "host.h"
#include "wide.h"

#include <string.h>

/* ---- the Config ---- */

static bool take_uuid(const uint8_t *d, uint32_t len, uint32_t *at, BleUuid *u) {
    if (*at >= len) return false;
    uint8_t n = d[(*at)++];
    if ((n != 2u && n != 16u) || len - *at < n) return false;
    u->len = n;
    memcpy(u->b, d + *at, n);
    *at += n;
    return true;
}

int ble_config_decode(const uint8_t *d, uint32_t len, BleConfig *c) {
    uint32_t at = 0;
    memset(c, 0, sizeof *c);
    if (!d || len < 1u) return GOGO_E_BADARG;
    uint32_t nl = d[at++];
    if (nl < 1u || nl > BLE_NAME_MAX || len - at < nl) return GOGO_E_BADARG;
    for (uint32_t i = 0; i < nl; i++)
        if (d[at + i] == 0) return GOGO_E_BADARG;
    memcpy(c->name, d + at, nl);
    at += nl;
    if (at >= len) return GOGO_E_BADARG;
    uint32_t ns = d[at++];
    if (ns < 1u) return GOGO_E_BADARG;
    if (ns > BLE_MAX_SERVICES) return GOGO_E_TOOMANY;
    for (uint32_t s = 0; s < ns; s++) {
        if (!take_uuid(d, len, &at, &c->svc[s]) || at >= len) return GOGO_E_BADARG;
        uint32_t nc = d[at++];
        if (nc < 1u) return GOGO_E_BADARG;
        if (nc > BLE_MAX_PER_SVC || c->nchr + nc > BLE_MAX_CHARS) return GOGO_E_TOOMANY;
        c->first[s] = c->nchr;
        for (uint32_t k = 0; k < nc; k++) {
            if (!take_uuid(d, len, &at, &c->chr[c->nchr]) || at >= len) return GOGO_E_BADARG;
            uint8_t f = d[at++];
            if (f < 1u || f > BLE_F_ALL) return GOGO_E_BADARG;
            c->flags[c->nchr++] = f;
        }
    }
    if (at != len) return GOGO_E_BADARG;
    c->nsvc = (uint8_t)ns;
    c->first[ns] = c->nchr;
    return 0;
}

/* ---- the queue ---- */

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Where n contiguous bytes go, or -1: at head, or at 0 after a skip
 * mark; head never catches up with tail (that would read as empty). */
static int32_t fit(const BleBoard *b, uint32_t n) {
    uint32_t h = b->head, t = b->tail;
    if (h >= t) {
        if (n < BLE_QUEUE_BYTES - h || (n == BLE_QUEUE_BYTES - h && t != 0)) return (int32_t)h;
        return n < t ? 0 : -1;
    }
    return n < t - h ? (int32_t)h : -1;
}

bool ble_post(BleBoard *b, uint32_t ev, uint32_t arg, const uint8_t *data, uint32_t len) {
    if (!b->accepting || ev == 0 || ev > 255u || len > BLE_VALUE_MAX) return false;
    uint32_t n = BLE_REC_BYTES(len);
    int32_t at = fit(b, ev == BLE_EV_WRITTEN ? n + BLE_QUEUE_SPARE : n);
    if (at < 0) {
        b->lost++;
        return false;
    }
    if ((uint32_t)at != b->head) b->ring[b->head] = 0;   /* skip mark: the rest of the ring */
    uint8_t *r = b->ring + at;
    r[0] = (uint8_t)ev;
    r[1] = 0;
    r[2] = (uint8_t)len;
    r[3] = (uint8_t)(len >> 8);
    put32(r + 4, arg);
    if (len) memcpy(r + 8, data, len);
    b->head = ((uint32_t)at + n) % BLE_QUEUE_BYTES;
    if (ev != BLE_EV_WRITTEN) b->posted++;
    return true;
}

uint32_t ble_lost(const BleHal *hal) {
    hal->lock(hal->ctx);
    uint32_t n = hal->board->lost;
    hal->unlock(hal->ctx);
    return n;
}

/* The record at tail (skipping a mark), or NULL when empty. Under the
 * lock; its bytes stay put until ble_pop (the radio side writes only past
 * head), so the caller reads them unlocked. */
static const uint8_t *peek(BleBoard *b) {
    if (b->tail != b->head && b->ring[b->tail] == 0) b->tail = 0;
    return b->tail == b->head ? NULL : b->ring + b->tail;
}

static void pop(BleBoard *b, const uint8_t *r) {
    uint32_t len = (uint32_t)r[2] | (uint32_t)r[3] << 8;
    b->tail = (b->tail + BLE_REC_BYTES(len)) % BLE_QUEUE_BYTES;
}

/* ---- events ---- */

static BleBoard *board_of(const Port *p) { return ((const BleHal *)p->drv->hw)->board; }
static const BleHal *hal_of(const Port *p) { return (const BleHal *)p->drv->hw; }
static StreamOut *out_of(Port *p) { return (StreamOut *)(void *)p->state; }

/* An int field: immediate, or a K_INT box at d[*at]. */
static term put_int(uint32_t *d, uint32_t *at, int32_t v) {
    if (term_int_fits(v)) return term_from_int(v);
    d[*at] = hdr_make(2, K_INT);
    d[*at + 1u] = (uint32_t)v;
    term t = term_from_ref(*at);
    *at += 2u;
    return t;
}

/* Sends p's owner port.Post{From: p, Kind: kind, Data: data} (inline
 * Bytes), without ever marking it; once more after collecting a waiting
 * owner's heap slack. False if it did not fit (the caller keeps it). */
static bool deliver(struct Vm *vm, const Port *p, int32_t kind, const uint8_t *data, uint32_t len) {
    Actor *o = port_owner(vm, p);
    if (!o) return true;                  /* nobody to tell: done with it */
    uint32_t words = 5u + pid_msg_words(vm, p->id) + (term_int_fits(kind) ? 0u : 2u) +
                     (len ? 2u + (len + 3u) / 4u : 0u);
    Msg *m = msg_new(vm, words);
    if (!m) return false;
    uint32_t *d = m->data, at = 5;
    d[0] = hdr_make(5, K_STRUCT);
    d[1] = TYPE_POST;
    if (!pid_msg_put(vm, d, &at, p->id, &d[2])) { msg_free(vm, m); return false; }
    d[3] = put_int(d, &at, kind);
    if (len) {
        uint32_t bw = 2u + (len + 3u) / 4u;
        d[at] = hdr_make(bw, K_BYTES);
        d[at + 1u] = len;
        d[at + bw - 1u] = 0;              /* padding */
        memcpy(&d[at + 2u], data, len);
        d[4] = term_from_ref(at);
    } else {
        d[4] = T_EMPTYBYTES;
    }
    for (int k = 0; k < 2; k++) {
        if (msg_try_enqueue(vm, o, m)) return true;
        if (k || !heap_reclaim_waiting(vm, o)) break;
    }
    msg_free(vm, m);
    return false;
}

/* Tells the owner why the Notify of characteristic c is about to get
 * Done{-1} (BLE_EV_NOTIFY_FAILED; best effort: the Done is what counts). */
static void notify_failed(struct Vm *vm, const Port *p, uint32_t c, uint32_t reason) {
    (void)deliver(vm, p, (int32_t)(BLE_EV_NOTIFY_FAILED | (c & 0xFFu) << 8 | (reason & 0xFFu) << 16), NULL, 0);
}

/* The head Notify failed with reason: NotifyFailed, then its Done{-1}. */
static void fail_head(struct Vm *vm, Port *p, BleBoard *b, uint32_t reason) {
    notify_failed(vm, p, b->chr[0], reason);
    b->chr[0] = b->chr[1];
    (void)stream_out_fail(vm, p, out_of(p));
}

/* The connection ended: every Notify in flight fails. */
static void fail_all(struct Vm *vm, Port *p) {
    BleBoard *b = board_of(p);
    while (out_of(p)->n) fail_head(vm, p, b, GOGO_E_CLOSED);
}

/* What an event says about the connection, once per record. */
static void apply(struct Vm *vm, Port *p, BleBoard *b, uint32_t ev, uint32_t arg) {
    if (ev != BLE_EV_WRITTEN) b->applied++;
    switch (ev) {
    case BLE_EV_CONNECTED:
        b->connected = true;
        b->subs = 0;
        b->mtu = (uint16_t)(arg >= BLE_MTU_MIN && arg <= 0xFFFFu ? arg : BLE_MTU_MIN);
        break;
    case BLE_EV_DISCONNECTED:
        b->connected = false;
        b->subs = 0;
        b->mtu = BLE_MTU_MIN;
        fail_all(vm, p);
        break;
    case BLE_EV_SUBSCRIBED:
        if ((arg & 0xFFu) < BLE_MAX_CHARS) {
            uint16_t bit = (uint16_t)(1u << (arg & 0xFFu));
            b->subs = (uint16_t)(arg >> 8 & 1u ? b->subs | bit : b->subs & ~bit);
        }
        break;
    case BLE_EV_MTU:
        if (arg >= BLE_MTU_MIN && arg <= 0xFFFFu) b->mtu = (uint16_t)arg;
        break;
    default:
        break;
    }
}

/* ---- notifications ---- */

static uint32_t notify_check(const BleBoard *b, uint32_t c, uint32_t len);

/* Events that change the connection's state (Connected, Disconnected,
 * Subscribed, MTU) are queued but not applied yet: the state the driver
 * has may be an earlier phone's. */
static bool state_behind(const BleHal *hal) {
    hal->lock(hal->ctx);
    bool behind = hal->board->posted != hal->board->applied;
    hal->unlock(hal->ctx);
    return behind;
}

/* Hands the Notifies in flight to the stack, head first, while it takes
 * them; one it has no buffer for waits for BLE_RETRY_MS, for as long as
 * the connection lasts. Each is checked again against the state now (the
 * phone may have unsubscribed or changed while it waited). Call only when
 * the state is not behind the queue. */
static void push(struct Vm *vm, Port *p, BleBoard *b, uint64_t now) {
    const BleHal *hal = hal_of(p);
    StreamOut *o = out_of(p);
    while (o->n) {
        uint32_t len;
        const uint8_t *d = stream_out_head(vm, o, &len);
        uint32_t why = d ? notify_check(b, b->chr[0], len) : GOGO_E_BADARG;
        if (why) {
            fail_head(vm, p, b, why);
            continue;
        }
        int r = hal->notify(hal->ctx, b->chr[0], d, len);
        if (r == BLE_AGAIN) {
            if (!b->retry_at || b->retry_at > now + BLE_RETRY_MS) b->retry_at = now + BLE_RETRY_MS;
            return;
        }
        if (r == 0) {
            b->chr[0] = b->chr[1];
            (void)stream_out_done(vm, p, o);
        } else {
            fail_head(vm, p, b, r > 0 ? (uint32_t)r : GOGO_E_IO);   /* the stack refused it */
        }
    }
}

/* A Done the owner had no room for is owed (stream/): the source tries
 * it again in BLE_RETRY_MS. */
static void arm_owed(Port *p, BleBoard *b, uint64_t now) {
    if (out_of(p)->owed_n && (!b->retry_at || b->retry_at > now + BLE_RETRY_MS)) b->retry_at = now + BLE_RETRY_MS;
}

/* 0 if a Notify of characteristic c with len bytes can go now, else why
 * not (BLE_EV_NOTIFY_FAILED's reasons). */
static uint32_t notify_check(const BleBoard *b, uint32_t c, uint32_t len) {
    if (c >= b->cfg.nchr || !(b->cfg.flags[c] & BLE_F_NOTIFY) || len < 1u || len > BLE_VALUE_MAX) return GOGO_E_BADARG;
    if (!b->connected) return GOGO_E_CLOSED;
    if (!(b->subs >> c & 1u)) return GOGO_E_REFUSED;
    if (len + 3u > b->mtu) return GOGO_E_BADARG;
    return 0;
}

/* ---- the event source (registered while the port is open; ctx: the Port) ---- */

static bool queued(const BleHal *hal) {
    hal->lock(hal->ctx);
    bool any = hal->board->head != hal->board->tail;
    hal->unlock(hal->ctx);
    return any;
}

static void kick(struct Vm *vm, const BleHal *hal);
static bool job_waits(const BleBoard *b) { return b->job_op && io_job_done(&b->job); }

static bool src_pending(const struct Vm *vm, void *ctx) {
    const BleHal *hal = ctx;
    const BleBoard *b = hal->board;
    if (job_waits(b)) return true;
    if (!b->port) return false;
    if (b->retry_at) return vm_now(vm) >= b->retry_at;
    return queued(hal);
}

static void drain_queue(struct Vm *vm, Port *p, BleBoard *b, uint64_t now);

static bool post_closed(struct Vm *vm, Port *p, int32_t reason);

static void src_drain(struct Vm *vm, void *ctx, uint64_t now) {
    const BleHal *hal = ctx;
    BleBoard *b = hal->board;
    if (job_waits(b)) {
        b->draining = true;
        kick(vm, hal);                          /* hal stays; b->port says whether a port is left */
        b->draining = false;
    }
    Port *p = b->port;
    if (!p) return;
    if (b->closed_owed && post_closed(vm, p, b->closed_reason)) b->closed_owed = false;
    if (b->closed_owed && (!b->retry_at || b->retry_at > now + BLE_RETRY_MS)) b->retry_at = now + BLE_RETRY_MS;
    if (b->retry_at) {
        if (now < b->retry_at) return;
        b->retry_at = 0;
    }
    if (!stream_out_flush(vm, p, out_of(p))) b->retry_at = now + BLE_RETRY_MS;
    drain_queue(vm, p, b, now);
    /* After the events: a Notify waiting for a buffer fails, not goes out,
     * once the phone is gone or unsubscribed; while state events still
     * wait (the owner's mailbox is full, or more than one turn's worth),
     * it waits too. */
    if (!state_behind(hal)) push(vm, p, b, now);
    arm_owed(p, b, now);
}

/* The queue, in order, while the owner takes the events. */
static void drain_queue(struct Vm *vm, Port *p, BleBoard *b, uint64_t now) {
    const BleHal *hal = hal_of(p);
    for (int k = 0; k < 16; k++) {
        hal->lock(hal->ctx);
        const uint8_t *r = peek(b);
        hal->unlock(hal->ctx);
        if (!r) return;
        uint32_t ev = r[0], len = (uint32_t)r[2] | (uint32_t)r[3] << 8, arg = get32(r + 4);
        if (!b->seen) {
            apply(vm, p, b, ev, arg);
            b->seen = true;
        }
        if (!deliver(vm, p, (int32_t)(ev | arg << 8), r + 8, len)) {
            if (!b->retry_at || b->retry_at > now + BLE_RETRY_MS) b->retry_at = now + BLE_RETRY_MS;
            return;
        }
        hal->lock(hal->ctx);
        pop(b, r);
        hal->unlock(hal->ctx);
        b->seen = false;
    }
    /* more may wait: pending says so, and the scheduler comes back */
}

static bool src_any_live(const struct Vm *vm, void *ctx) { (void)vm; (void)ctx; return false; }

static bool src_deadline(const struct Vm *vm, void *ctx, uint64_t *d) {
    (void)vm;
    const BleBoard *b = ((const BleHal *)ctx)->board;
    if (!b->retry_at) return false;
    *d = b->retry_at;
    return true;
}

static const PortSource ble_source = { src_pending, src_drain, src_any_live, src_deadline, NULL };

/* The source is really on vm's list (BleBoard is board storage: its flags
 * may be an earlier Vm's, even one at the same address). */
static bool src_on(const struct Vm *vm, const BleHal *hal) {
    for (const PortSrcSlot *q = vm->sources; q->s; q++)
        if (q->s == &ble_source && q->ctx == (const void *)hal) return true;
    return false;
}

/* ---- the radio's start and stop (jobs on the I/O helper) ---- */

/* Under the lock: events are taken only for the open port's session. */
static void set_accepting(BleBoard *b) { b->accepting = b->radio_gen && b->radio_gen == b->port_gen; }

/* The start job (helper): its session first, so events of the new radio
 * are queued; none come before advertising. */
static void job_start(IoJob *j) {
    BleBoard *b = (BleBoard *)(void *)((char *)j - offsetof(BleBoard, job));
    const BleHal *hal = b->hal;
    hal->lock(hal->ctx);
    b->radio_gen = b->job_gen;
    set_accepting(b);
    hal->unlock(hal->ctx);
    int r = hal->start(hal->ctx, &b->job_cfg);
    if (r) {
        hal->lock(hal->ctx);
        b->radio_gen = 0;
        set_accepting(b);
        hal->unlock(hal->ctx);
    }
    b->job_r = r;
}

/* The stop job (helper): no event of this session is taken from here on. */
static void job_stop(IoJob *j) {
    BleBoard *b = (BleBoard *)(void *)((char *)j - offsetof(BleBoard, job));
    const BleHal *hal = b->hal;
    hal->lock(hal->ctx);
    b->radio_gen = 0;
    set_accepting(b);
    hal->unlock(hal->ctx);
    hal->stop(hal->ctx);
    b->job_r = 0;
}

/* port.Closed{From: p, Reason: reason} to p's owner; false if it did not
 * fit (tried again). */
static bool post_closed(struct Vm *vm, Port *p, int32_t reason) {
    if (!port_owner(vm, p)) return true;
    int32_t v[2] = { (int32_t)p->id, reason };
    return port_deliver_ints(vm, p, TYPE_CLOSED, v, 2, PORT_RAW(0));
}

static void submit(struct Vm *vm, BleBoard *b, uint8_t op) {
    b->job_op = op;
    b->job_r = 0;
    io_job_init(&b->job, op == BLE_JOB_START ? job_start : job_stop);
    io_submit(vm->board ? vm->board->io : NULL, &b->job);   /* without a running helper: here, now */
}

/* Brings the radio where the open port wants it, one job at a time (VM
 * thread): takes a finished job's result, then starts or stops. The
 * source is registered while there is a port or a job; with neither it
 * goes. */
static void kick(struct Vm *vm, const BleHal *hal) {
    BleBoard *b = hal->board;
    for (int k = 0; k < 4; k++) {               /* inline jobs finish at once: take them too */
        if (b->job_op) {
            if (!io_job_done(&b->job)) break;   /* its completion comes back here (or at the next Open) */
            uint8_t op = b->job_op;
            b->job_op = 0;
            if (op == BLE_JOB_STOP) {
                b->radio = BLE_RADIO_OFF;
            } else if (!b->job_r) {
                b->radio = BLE_RADIO_ON;
                b->on_gen = b->job_gen;
            } else {
                b->radio = BLE_RADIO_OFF;
                if (b->port && b->port_gen == b->job_gen && !b->failed) {   /* its own start: tell it */
                    b->failed = true;
                    b->closed_reason = b->job_r > 0 ? b->job_r : GOGO_E_IO;
                    /* Ran inline in Open (no helper): Open returns it, as before. */
                    if (!b->opening) b->closed_owed = !post_closed(vm, b->port, b->closed_reason);
                }
            }
        }
        bool up = b->port && b->want && !b->failed;
        if (b->radio == BLE_RADIO_ON && (!up || b->on_gen != b->port_gen)) {
            submit(vm, b, BLE_JOB_STOP);
        } else if (b->radio == BLE_RADIO_OFF && up) {
            b->job_cfg = b->cfg;                /* the job's own copy: the next Open rewrites b->cfg */
            b->job_gen = b->port_gen;
            submit(vm, b, BLE_JOB_START);
        } else {
            break;
        }
    }
    /* The source is needed while a port is open, or while a start job
     * runs (its radio must be stopped when it is done). A stop needs no
     * one to take its completion: the next Open's kick takes it, the VM's
     * exit drains the helper. So with no port and at most a stop left the
     * source goes, but never from inside its own drain (port_drain iterates
     * the sources, and a removal there would skip one for that pass): then
     * it is marked and goes at the next kick outside a drain (an Open
     * reuses it). */
    if (b->src && b->src_vm == vm && src_on(vm, hal) && !b->port && (!b->job_op || b->job_op == BLE_JOB_STOP)) {
        if (b->draining) {
            b->src_drop = true;
        } else {
            port_remove_source(vm, &ble_source);
            b->src = b->src_drop = false;
            b->src_vm = NULL;
        }
    }
}

/* ---- the driver ---- */

int ble_open(struct Vm *vm, const struct Actor *owner, Port *p, uint16_t index, term cfg) {
    (void)index;
    const BleHal *hal = hal_of(p);
    BleBoard *b = hal->board;
    const uint32_t *o = obj_of(vm, owner, cfg);   /* a port.Host: port_open checked */
    int32_t fmt;
    const uint8_t *d;
    uint32_t len;
    if (hdr_words(o[0]) != 4u || !int_val(vm, owner, o[2], &fmt) || !bytes_view(vm, owner, o[3], &d, &len) ||
        fmt != BLE_CFG_FORMAT)
        return GOGO_E_BADARG;
    if (b->port) return GOGO_E_BUSY;      /* one port per board */
    BleConfig c;
    int r = ble_config_decode(d, len, &c);
    if (r) return r;
    r = hal->check(hal->ctx, b->job_op != 0 || b->radio != BLE_RADIO_OFF);
    if (r) return r > 0 ? r : GOGO_E_IO;
    /* Registered on this Vm (b is board storage: a source left marked by
     * an earlier Vm of this process is not this Vm's). */
    if (!b->src || b->src_vm != vm || !src_on(vm, hal)) {
        if (!port_add_source(vm, &ble_source, (void *)(uintptr_t)hal)) return GOGO_E_BUSY;
        b->src = true;
        b->src_vm = vm;
    }
    b->src_drop = false;
    (void)io_start(vm->board ? vm->board->io : NULL);   /* the helper, before the stack's memory is taken */
    if (b->hal != hal) b->hal = hal;      /* once (a job may be reading it) */
    b->cfg = c;
    hal->clear(hal->ctx);
    hal->lock(hal->ctx);
    b->head = b->tail = 0;
    b->posted = b->applied = 0;
    if (!++b->next_gen) b->next_gen = 1;
    b->port_gen = b->next_gen;
    set_accepting(b);
    hal->unlock(hal->ctx);
    b->want = true;
    b->failed = b->closed_owed = false;
    b->port = p;
    b->mtu = BLE_MTU_MIN;
    b->subs = 0;
    b->connected = b->seen = false;
    b->retry_at = 0;
    memset(out_of(p), 0, sizeof(StreamOut));
    /* The largest event, a Written of BLE_VALUE_MAX bytes, must fit. */
    p->room_64w = (uint8_t)((5u + pid_msg_words(vm, p->id) + 2u + 2u + BLE_VALUE_MAX / 4u + 63u) / 64u);
    b->opening = true;
    kick(vm, hal);                        /* the start job (behind a pending stop) */
    b->opening = false;
    if (b->failed) {                      /* it ran here and failed: Open's error, as without a helper */
        int why = b->closed_reason;
        ble_close(vm, p);
        return why;
    }
    return 0;
}

void ble_command(struct Vm *vm, const struct Actor *from, Port *p, term msg) {
    BleBoard *b = board_of(p);
    const BleHal *hal = hal_of(p);
    const uint32_t *o = obj_of(vm, from, msg);
    int32_t kind;
    const uint8_t *d;
    uint32_t len;
    if (b->port != p || !o || hdr_kind(o[0]) != K_STRUCT || o[1] != TYPE_POST || hdr_words(o[0]) != 5u ||
        !int_val(vm, from, o[3], &kind) || !bytes_view(vm, from, o[4], &d, &len))
        return;
    uint32_t cmd = (uint32_t)kind & 0xFFu, c = (uint32_t)kind >> 8;
    if (cmd == BLE_CMD_SET_VALUE) {
        if (c < b->cfg.nchr && len <= BLE_VALUE_MAX) (void)hal->set_value(hal->ctx, c, d, len);
    } else if (cmd == BLE_CMD_NOTIFY) {
        StreamOut *so = out_of(p);
        uint32_t n = so->n;
        uint32_t why = kind < 0 ? GOGO_E_BADARG : notify_check(b, c, len);
        if (!why && !stream_out_has_room(so)) why = GOGO_E_TOOMANY;
        if (why) notify_failed(vm, p, c, why);
        uint64_t now = vm_now(vm);
        int r = stream_out_accept_data(vm, p, so, o[4], why ? NULL : d, len);
        if (r >= 0) b->chr[n] = (uint8_t)c;
        /* checked against the state so far; if events wait that may change
         * it (another phone, an unsubscribe), the source applies them
         * first and pushes then */
        if (r == 1) {
            if (!state_behind(hal)) push(vm, p, b, now);
            else if (!b->retry_at || b->retry_at > now) b->retry_at = now;
        }
        arm_owed(p, b, now);
    }
}

void ble_close(struct Vm *vm, Port *p) {
    const BleHal *hal = hal_of(p);
    BleBoard *b = hal->board;
    if (b->port != p) return;
    hal->lock(hal->ctx);
    b->port_gen = 0;
    set_accepting(b);
    b->head = b->tail = 0;
    b->posted = b->applied = 0;
    hal->unlock(hal->ctx);
    hal->clear(hal->ctx);
    stream_out_close(vm, p, out_of(p));
    b->port = NULL;
    b->want = false;
    b->connected = false;
    b->retry_at = 0;
    b->closed_owed = false;
    kick(vm, hal);                        /* the stop job; the source goes when it is done */
}

bool ble_can_event(const struct Vm *vm, const Port *p) {
    (void)vm;
    return board_of(p)->port == p;
}
