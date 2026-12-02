/* The "ble" port: a Bluetooth Low Energy peripheral (a GATT server) whose
 * services the program declares when it opens the port (gogo/ble).
 * Chip-independent C99; a board gives it a BleHal (the radio: NimBLE on
 * the ESP32-S3, a local socket in gogovm) and lists BLE_DRIVER(&hal).
 *
 * The port speaks the generic host-port types, so no reserved type or
 * image format is involved (book section 22.14):
 *  - cfg: port.Host{Arg: BLE_CFG_FORMAT, Data: the encoded Config, below};
 *  - commands: port.Post{Kind: BLE_CMD_* | char << 8, Data};
 *  - events: port.Post{From: the port, Kind: BLE_EV_* | arg << 8, Data},
 *    and port.Done{From, Seq} for each Notify (stream/'s rules: at most
 *    two in flight, a Done never lost to a full mailbox).
 * gogo/ble encodes and decodes them; lib/ble/ble.gg is the other half of
 * this header and must change with it.
 *
 * Threads: every driver callback and the event source run on the VM's
 * thread. The radio side (a NimBLE callback, a socket thread) reports with
 * ble_post, under the HAL's lock, and wakes the VM; it reads the values
 * that a phone's read returns from its own store (BleHal.set_value), so a
 * read never wakes the VM. One port per board: the radio is the board's
 * (BleBoard, board storage), not a VM's.
 *
 * Open and close do not wait for the radio (docs/plans/2026-12-02-board-
 * async-design.md 8.6): the radio's start and stop run on the board's I/O
 * helper (VmBoard.io; without one, on the VM thread as before). Open makes
 * the quick checks (BleHal.check) and returns; advertising begins when the
 * start job is done (to the program: no phone yet). Close returns at once;
 * the stop runs after. An Open while a stop is pending starts after it (one
 * FIFO). A start that fails in its job is told to the port's owner as
 * port.Closed{Reason} (IO, NoMemory, Busy...), and the port stays inert
 * until closed. Each start is a session: events are queued only while the
 * radio's session is the open port's (BleBoard.accepting), so an event of
 * an earlier session (a Disconnected during its stop) never reaches a new
 * port. Values (SetValue's store) are dropped only on the VM thread, at
 * open and close, never by a job. */
#ifndef GOGO_BLE_H
#define GOGO_BLE_H

#include <stdint.h>
#include <stdbool.h>
#include "port.h"
#include "opcodes.h"
#include "stream.h"
#include "iohelper.h"

/* ---- limits (gogo/ble documents them) ---- */
#define BLE_MAX_SERVICES  4u
#define BLE_MAX_CHARS     16u    /* in all services together */
#define BLE_MAX_PER_SVC   8u
#define BLE_NAME_MAX      26u    /* bytes: the name goes in the 31-byte advertisement, with the flags */
#define BLE_VALUE_MAX     512u   /* ATT's longest attribute value: a SetValue, a write */
#define BLE_QUEUE_BYTES   2048u  /* the radio side's event queue */
#define BLE_PEER_MAX      17u    /* "aa:bb:cc:dd:ee:ff" */

/* Characteristic flags (gogo/ble Read, Write, WriteNoResp, Notify). */
enum { BLE_F_READ = 1, BLE_F_WRITE = 2, BLE_F_WRITE_NR = 4, BLE_F_NOTIFY = 8, BLE_F_ALL = 15 };

/* port.Host.Arg: the encoding of Data. Data is
 *   name_len u8, name (1..BLE_NAME_MAX bytes, no NUL),
 *   nsvc u8 (1..BLE_MAX_SERVICES), then per service:
 *     uuid_len u8 (2 or 16), uuid (little-endian: the order on air),
 *     nchr u8 (1..BLE_MAX_PER_SVC), then per characteristic:
 *       uuid_len u8, uuid, flags u8 (1..BLE_F_ALL)
 * with BLE_MAX_CHARS characteristics at most, nothing after. Characteristic
 * k is the k-th in this order, from 0 (gogo/ble's Char). */
#define BLE_CFG_FORMAT 1

/* port.Post.Kind of a command, low byte; bits 8..15: the characteristic. */
enum { BLE_CMD_SET_VALUE = 1, BLE_CMD_NOTIFY = 2 };
/* port.Post.Kind of an event, low byte; the rest:
 *   CONNECTED     MTU << 8, Data: the peer's address as text
 *   DISCONNECTED  reason << 8 (an HCI reason code: 0x13 the peer ended it,
 *                 0x08 the link timed out, 0x16 this side ended it)
 *   WRITTEN       char << 8, Data: the bytes written
 *   SUBSCRIBED    char << 8 | on << 16
 *   MTU           MTU << 8: the ATT MTU changed (a Notify carries MTU - 3 bytes)
 *   NOTIFY_FAILED char << 8 | reason << 16: why the Notify of char that is
 *                 answered next with Done{-1} failed, a GOGO_E_* code:
 *                 BADARG (no such char, no Notify flag, empty, over the
 *                 MTU), CLOSED (no phone connected, or it went away),
 *                 REFUSED (the phone has not subscribed), TOOMANY (two
 *                 already in flight), or the stack's own (IO). Sent by the
 *                 driver itself, not the radio side, just before the
 *                 Done; dropped if the owner's mailbox has no room (the
 *                 Done is not: it is owed). */
enum { BLE_EV_CONNECTED = 1, BLE_EV_DISCONNECTED = 2, BLE_EV_WRITTEN = 3, BLE_EV_SUBSCRIBED = 4, BLE_EV_MTU = 5,
       BLE_EV_NOTIFY_FAILED = 6 };

/* The default ATT MTU before an exchange. */
#define BLE_MTU_MIN 23u

typedef struct { uint8_t len; uint8_t b[16]; } BleUuid;   /* len 2 or 16; b little-endian */

/* A decoded Config: what BleHal.start builds the GATT server from. */
typedef struct BleConfig {
    char name[BLE_NAME_MAX + 1u];              /* NUL-terminated */
    uint8_t nsvc, nchr;
    uint8_t first[BLE_MAX_SERVICES + 1u];      /* service s has characteristics first[s] .. first[s+1]-1 */
    BleUuid svc[BLE_MAX_SERVICES];
    BleUuid chr[BLE_MAX_CHARS];
    uint8_t flags[BLE_MAX_CHARS];
} BleConfig;

/* Decodes a port.Host Data (BLE_CFG_FORMAT). 0, or GOGO_E_BADARG
 * (malformed, a name or a flag or UUID length out of range, no services
 * or characteristics) or GOGO_E_TOOMANY (more services or characteristics
 * than the limits above). */
int ble_config_decode(const uint8_t *d, uint32_t len, BleConfig *c);

/* ---- the board's state ---- */

/* Fixed storage, the board's (one radio, one port at a time): the queue
 * the radio side writes (under BleHal.lock) and the driver reads on the
 * VM thread, then the driver's own state of the open port. */
typedef struct BleBoard {
    /* the queue: records [ev u8, 0, len u16, arg u32, data padded to 4];
     * a record never wraps (ev 0 at the end: the rest is skipped) */
    uint8_t ring[BLE_QUEUE_BYTES];
    uint32_t head, tail;        /* byte offsets; head == tail: empty */
    uint32_t lost;              /* events the radio side could not queue */
    bool accepting;             /* radio_gen == port_gen != 0: ble_post queues, else it drops */
    uint32_t port_gen;          /* the open port's session (0: none); set by the VM thread */
    uint32_t radio_gen;         /* the session the radio runs (0: none); set by the jobs */
    uint32_t posted;            /* records queued that change the connection's state */
    /* the driver's (VM thread only) */
    Port *port;                 /* the open port, NULL: none; its StreamOut is port->state */
    BleConfig cfg;
    uint16_t mtu;               /* as the events so far said */
    uint16_t subs;              /* bit k: the phone subscribed to characteristic k */
    bool connected;
    bool seen;                  /* the record at tail has updated the state above */
    uint32_t applied;           /* of posted, how many have updated it: a Notify waits while they differ */
    uint8_t chr[STREAM_OUT_MAX];   /* the characteristic of each Notify in flight */
    uint64_t retry_at;          /* vm_now: the next try of a held event, notify or owed Done (0: none) */
    /* the radio's start and stop (VM thread, but job_cfg / job_gen / job_r,
     * which the job reads or writes while it runs) */
    IoJob job;
    const struct BleHal *hal;   /* the job's */
    BleConfig job_cfg;          /* the start job's own copy of the config */
    uint32_t job_gen;           /* the session it starts */
    int job_r;                  /* its result */
    uint8_t job_op;             /* BLE_JOB_*: the job submitted, 0 none */
    uint8_t radio;              /* BLE_RADIO_* as the VM side knows it */
    uint32_t on_gen;            /* the session the radio runs (BLE_RADIO_ON) */
    uint32_t next_gen;
    bool want;                  /* the open port wants the radio up */
    bool failed;                /* its start failed: inert */
    bool closed_owed;           /* its port.Closed did not fit the owner's mailbox yet */
    bool opening;               /* in ble_open: a start that fails at once is Open's error */
    int32_t closed_reason;
    bool src;                   /* the event source is registered (ctx: the BleHal) on src_vm */
    struct Vm *src_vm;          /* the Vm it was registered on (checked against its sources) */
    bool draining;              /* inside its drain: kick does not remove the source */
    bool src_drop;              /* idle, to be removed at the next kick outside a drain */
} BleBoard;
enum { BLE_JOB_START = 1, BLE_JOB_STOP = 2 };
enum { BLE_RADIO_OFF = 0, BLE_RADIO_ON = 1 };

/* Bytes a record of len data bytes takes. */
#define BLE_REC_BYTES(len) (8u + (((uint32_t)(len) + 3u) & ~3u))
/* Room kept for the small events: a write is queued only if this much
 * stays free after it, so a Connected, Disconnected or MTU is never lost
 * behind a burst of writes. */
#define BLE_QUEUE_SPARE 128u

/* The radio side: queues event ev (BLE_EV_*) with its argument word
 * (Post.Kind >> 8) and data (len <= BLE_VALUE_MAX). Call with the HAL's
 * lock held, then wake the VM (vm_wake, platform_notify). False if it
 * does not fit (counted in b->lost) or no port is open: a write with a
 * response is then answered with an error, so the phone retries. */
bool ble_post(BleBoard *b, uint32_t ev, uint32_t arg, const uint8_t *data, uint32_t len);

/* ---- the hardware layer ---- */

/* BleHal.notify's "no buffer now, try again shortly". */
#define BLE_AGAIN (-1)

/* A board's radio. Every hook runs on the VM's thread, except where said.
 * start and stop pair up and run one at a time, in order, on the board's
 * I/O helper (or on the VM thread without one). */
typedef struct BleHal {
    void *ctx;
    BleBoard *board;           /* the board's state */
    /* VM thread, at Open: the quick checks, nothing started. 0, or a
     * GOGO_E_* code (> 0) Open returns: BUSY (the radio is taken: Wi-Fi
     * provisioning is running), NOMEMORY, BADPATH... stopping: a stop of
     * an earlier session is still pending (whose resources come back
     * before this start runs: checks that it would fail are skipped and
     * left to start). */
    int  (*check)(void *ctx, bool stopping);
    /* Helper: starts the GATT server built from cfg (copied: cfg goes away
     * after the call) and advertising. 0, or a GOGO_E_* code (> 0):
     * BUSY, NOMEMORY, IO (the stack did not start). Never touches the
     * values. */
    int  (*start)(void *ctx, const BleConfig *cfg);
    /* Helper: ends any connection, stops advertising and the stack. After
     * it no ble_post comes until the next start. Never touches the values. */
    void (*stop)(void *ctx);
    /* VM thread: drops every value (at open and close). */
    void (*clear)(void *ctx);
    /* The value a phone's read of characteristic chr returns from now on
     * (copied; len <= BLE_VALUE_MAX). 0 or GOGO_E_NOMEMORY. */
    int  (*set_value)(void *ctx, uint32_t chr, const uint8_t *d, uint32_t len);
    /* Sends a notification of characteristic chr to the connected phone
     * (len <= MTU - 3, checked by the driver). 0 when the stack took it,
     * BLE_AGAIN when it has no buffer now (the driver tries again in
     * BLE_RETRY_MS), else a GOGO_E_* code (> 0): not sent. */
    int  (*notify)(void *ctx, uint32_t chr, const uint8_t *d, uint32_t len);
    /* The queue's lock; any thread. */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
} BleHal;

/* An owner whose mailbox is full holds the events back (they stay queued,
 * and a phone's writes are then answered with an error); they are tried
 * again this often, as are notifications the stack had no buffer for. A
 * notification waits for a buffer as long as the connection lasts: a dead
 * link always ends in a Disconnected, which fails every one in flight. */
#define BLE_RETRY_MS 5u

/* A board's mbuf reserve (ble_esp.c): a notification's value is put in
 * mbufs first; free_after_value is what their pool has left then, and the
 * ATT header still takes one block. True if BLE_MSYS_SPARE blocks stay
 * for the stack's own replies (a read's or write's response), which a
 * burst of notifications must not starve; false: drop the value and
 * answer BLE_AGAIN. */
#define BLE_MSYS_SPARE 4
static inline bool ble_msys_spare_ok(int free_after_value) { return free_after_value - 1 >= (int)BLE_MSYS_SPARE; }

/* The driver (ble.c). */
int  ble_open(struct Vm *vm, const struct Actor *owner, Port *p, uint16_t index, term cfg);
void ble_command(struct Vm *vm, const struct Actor *from, Port *p, term msg);
void ble_close(struct Vm *vm, Port *p);
bool ble_can_event(const struct Vm *vm, const Port *p);

#define BLE_DRIVER(hal) { .name = PORT_NAME_BLE, .cfg_type = TYPE_HOST, .event_type = TYPE_POST, \
    .close = ble_close, .can_event = ble_can_event, .command_term = ble_command, .open_term = ble_open, .hw = (hal) }

/* Events the radio side could not queue since boot (BleBoard.lost). */
uint32_t ble_lost(const BleHal *hal);

#endif
