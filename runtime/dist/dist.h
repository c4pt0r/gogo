/* Distributed actors (docs/design.md §5.13): the "node" port driver.
 *
 * A node link is a "node" port (cfg net.NodeLink{Self, Peer, Relay,
 * Agent, Name, Key}) that gogo/node opens once its handshake over TCP
 * succeeded. Its owner (the link actor) pumps bytes: what the peer sent
 * goes to the port as port.Out{Data} commands, and every frame for the
 * peer comes out as one port.Chunk event, which the owner writes to TCP.
 * The driver does the rest in C: the frame MACs, the wire codec, the proxy
 * table that makes remote PIDs ordinary PID terms (term.h,
 * DIST_SLOT_BASE), the export table (the local PIDs a peer can reach,
 * besides the door at PID 0), remote links, monitors and Kill, the Calls
 * in flight, and the relay of frames between links (the server of a
 * star), with NODEUP / NODEDOWN / GONE news.
 *
 * The VM core knows only the hook table (VmDist, actor.h), which the first
 * open installs as vm->dist; the state is allocated then (the VM's
 * allocator) and lives as long as the VM, so a stale proxy stays stale.
 *
 * Wire format (little-endian):
 *   frame   u16 len, then len bytes: u8 type, u8 flags (0), u16 dst node,
 *           u16 src node, the type's fields, then a 16-byte MAC:
 *           HMAC-SHA-256(session key, frame number (u64) || sender id (u16)
 *           || body), truncated (DIST_FRAME_MAX in all; a bad MAC ends
 *           the link)
 *   SEND    u32 dst PID (0: the door), term
 *   REPLY   u32 dst PID, u64 Ref serial, term
 *   LINK, UNLINK   u32 from, u32 to
 *   EXIT, KILL     u32 from, u32 to, u32 code
 *   MONITOR, DEMONITOR   u32 watcher, u32 target, u64 serial
 *   DOWN    u32 watcher, u32 target, u64 serial, u32 code
 *   NODEDOWN   u16 node; NODEUP   u16 node, name (from the relay)
 *   GONE    u32 pid (an answer to a SEND: the sender's pid names no live
 *           actor; for the frame's dst only, which the relay routes to)
 * Terms: a tag byte (DT_*, dist.c) and its payload; LEB128 varints, ints
 * zigzag. PIDs travel as (node id, that node's term), Refs as (node id,
 * 48-bit serial; a peer may not send this node's own). Ints, int64, bool,
 * string, Bytes, []byte, slices, nil, actor PIDs, Refs, reserved structs
 * and a module's own structs cross; an own struct goes by its qualified
 * name, field count and shape hash (the kinds of its fields) and the
 * receiver drops it unless its module has the same type. Anything else (a
 * closure, a Buffer, a pointer's target or a map, a port PID, nesting
 * deeper than DIST_DEPTH, a frame over DIST_FRAME_MAX) crashes the sender
 * with R_BAD_MSG, as at a module boundary.
 *
 * Scheduler thread only, like every port callback. */
#ifndef GOGO_DIST_H
#define GOGO_DIST_H

#include <stdint.h>
#include <stdbool.h>
#include "term.h"
#include "port.h"
#include "config.h"

struct Vm;

#define DIST_FRAME_MAX 4096u   /* bytes of a frame, its length prefix included */
#define DIST_LINKS     GOGO_MAX_LINKS   /* node links of a VM whose max_links is 0 (config.h; gogovm: 512) */
#define DIST_NAME_MAX  32u     /* bytes of a node name */
/* The tables scale with the link cap n (state_new): 48 + 2n remote PIDs
 * known at once (at most the remote PID slots below the ports'), 48 + 2n
 * local PIDs given out, 16 + 2n remote links and monitors, 8 + n Calls in
 * flight: with 8 links 64, 64, 32 and 16. */
/* Their bytes, at most, for a cap of n links: DIST_TABLE_FIXED +
 * n * DIST_TABLE_PER_LINK on either word size (dist.c checks it; each
 * link in use then takes a Link of its own). params.c cuts node.max_links
 * so that they fit a board's arena. */
#define DIST_TABLE_FIXED    2048u
#define DIST_TABLE_PER_LINK 104u
#define DIST_DEPTH     16u     /* nesting of a term on the wire */
#define DIST_WORDS_PER_BYTE 2u /* most heap words a received term may take per frame byte */

extern const PortDriver dist_node_driver;

/* A board's stream connection a node port can take over (VmBoard
 * .dist_carrier): then the link costs one port, not two (the "tcp" port
 * closes), and the node port reads and writes the connection itself.
 *  - take: if conn is a port of the board's that it can carry, detaches
 *    its connection for node port `node`, closes conn and sets *ctx; else
 *    false (the link keeps conn and its owner pumps, as without a carrier).
 *    Data conn had not sent yet goes out first; nothing is read until
 *    resume.
 *  - write: accepts all n bytes for ordered delivery, or returns false
 *    (no room or a transport error, possibly after a partial write).
 *    False makes the link unusable immediately and schedules its owner's
 *    exit; release then closes the transport. Never discard accepted bytes
 *    while keeping a healthy link: report asynchronous failures with
 *    dist_carried_end instead.
 *  - resume: starts reading (dist_carried_input).
 *  - release: the node port closed: the connection ends. */
typedef struct DistCarrier {
    bool (*take)(struct Vm *vm, term conn, Port *node, void **ctx);
    bool (*write)(struct Vm *vm, void *ctx, const uint8_t *d, uint32_t n);
    void (*resume)(struct Vm *vm, void *ctx);
    void (*release)(struct Vm *vm, void *ctx);
} DistCarrier;

/* The carrier of node port `node` read n bytes of the peer's stream. */
void dist_carried_input(struct Vm *vm, Port *node, const uint8_t *d, uint32_t n);
/* Owner-thread handoff at resume: copies and clears any unfinished frame
 * left by the old stream pump. buffer must hold DIST_FRAME_MAX bytes. A
 * framed asynchronous carrier must prepend these bytes before new reads;
 * failure to accept them must end the link. Returns bytes copied. */
uint32_t dist_carried_pending_take(struct Vm *vm, Port *node, uint8_t *buffer);
/* Its connection ended (EOF or an error): the owner gets port.Closed and
 * the port closes. */
void dist_carried_end(struct Vm *vm, Port *node);

/* Counters, for tests and diagnostics. */
typedef struct DistStats {
    uint32_t sent;       /* frames handed to a link's owner */
    uint32_t received;   /* frames taken from a link */
    uint32_t relayed;    /* frames passed from one link to another */
    uint32_t dropped;    /* messages lost: no route, stale proxy, a full table or mailbox */
    uint32_t bad;        /* frames refused: malformed, unknown, spoofed or not allowed */
} DistStats;

/* The counters, or NULL if the VM never opened a node link. */
const DistStats *dist_stats(const struct Vm *vm);

#endif
