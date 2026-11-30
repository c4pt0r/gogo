/* The post inbox (gogo_post): a lock-free multi-producer stack of posts.
 * Producers (any thread) push with a CAS; the VM thread takes the whole
 * stack with one exchange, reverses it (oldest first) and delivers each
 * post as port.Post{Kind, Data} to the actor registered under its name
 * (gogo_post) or to a host port's owner (gogo_poster_port_post).
 * The inbox is one of the Vm's event sources (port.h PortSource), so the
 * scheduler drains it before it goes idle, and a push after its last
 * check wakes the host (latched). */
#ifndef GOGO_INBOX_H
#define GOGO_INBOX_H

#include <stdint.h>
#include <stddef.h>
#include "port.h"

struct Vm;

#if GOGO_WIDE_IDENTITY
typedef uint64_t InboxPort;
#else
typedef uint32_t InboxPort;
#endif

typedef struct InboxNode {
    struct InboxNode *next;
    size_t bytes;                /* the allocation's size (host free) */
    int32_t kind;
#if GOGO_WIDE_IDENTITY
    bool wide_port;              /* explicit namespace: legacy tokens can overlap */
#endif
    InboxPort port;              /* 0: to the name; else a host port (hostport.c) */
    uint32_t name_len, data_len;
    uint8_t text[];              /* the name, then the data */
} InboxNode;

typedef struct Inbox {
    InboxNode *head;             /* atomic: newest first */
    int depth;                   /* atomic: posts accepted and not yet taken */
    /* The bytes of those posts' nodes (atomic), and their most (0: no
     * byte budget, libgogo's: GOGO_POST_MAX alone bounds it); a push past
     * it is GOGO_EFULL, and one larger than the whole budget GOGO_E2BIG
     * (it would never fit). A board's (board_ports.c: ports.postbytes). */
    size_t bytes, cap_bytes;
    uint64_t delivered, dropped; /* VM thread */
} Inbox;

/* The source; its ctx is the EmbedPorts (ports.h). */
extern const PortSource inbox_source;

/* Pushes a node (from the host's alloc) for the VM: 0, GOGO_EFULL (the
 * posts queued, or with cap_bytes their bytes, are at their most),
 * GOGO_ENOMEM. Any thread. Does not wake. */
int inbox_push(Inbox *in, const gogo_host *h, void *hctx, const char *name, size_t name_len,
               InboxPort port, bool wide_port, int32_t kind, const void *data, size_t len);

/* port.Post{from, kind, Data} as a message block (from: the sending port,
 * T_ZEROPID for a gogo_post), Data being the handle h (the
 * block takes a reference of its own) or, for T_NIL, data[0..len) copied
 * inline; NULL if memory is out, the block is too large or the native
 * source is gone. VM thread, while the sending port is still open;
 * wide VMs store its complete identity in the message. */
struct Msg *embed_post_msg(struct Vm *vm, term from, int32_t kind, const uint8_t *data, uint32_t len, term h);

/* port.Closed{from, Reason 0} as a message block, its reason (word 3, an
 * immediate int) to be set when it is sent; NULL if memory is out or the
 * native source is gone. Create before closing the source port. */
struct Msg *embed_closed_msg(struct Vm *vm, term from);

/* Delivers every queued post now, oldest first, as the VM's next step
 * would. VM thread. */
struct EmbedPorts;
void embed_inbox_drain(struct EmbedPorts *ep);

/* Queues m (NULL: out of memory) on `to` without ever marking it: 0, or
 * GOGO_ENOMEM, or GOGO_EFULL (over its quota, or exiting: m is freed). */
int embed_enqueue_post(struct Vm *vm, struct Actor *to, struct Msg *m);

/* Frees every node still queued, counting each as dropped: the VM has
 * finished or is going away. VM thread; producers may still push. */
void inbox_clear(Inbox *in, const gogo_host *h, void *hctx);

#endif
