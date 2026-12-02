/* Host-owned bounded messages for the server runtime. No VM/heap/term
 * pointers cross this boundary. This API is independent of the poller. */
#ifndef GOGO_SERVER_INBOX_H
#define GOGO_SERVER_INBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ServerInbox ServerInbox;
typedef struct ServerProducer ServerProducer;
typedef struct ServerMessage ServerMessage;

typedef enum ServerResult {
    SERVER_OK, SERVER_FULL, SERVER_CLOSED, SERVER_STALE, SERVER_NOMEM,
    SERVER_INVALID, SERVER_BUSY, SERVER_TIMEOUT, SERVER_IO
} ServerResult;

/* Optional thread-safe host allocator; neither callback may access a VM.
 * Its context must outlive the owner, every producer and every message.
 * NULL uses malloc/free. Each free receives the original allocation size. */
typedef struct ServerAllocator {
    void *ctx;
    void *(*alloc)(void *ctx, size_t bytes);
    void (*free)(void *ctx, void *ptr, size_t bytes);
} ServerAllocator;

typedef struct ServerInboxLimits {
    uint64_t generation;       /* nonzero; immutable for this inbox lifetime */
    size_t max_items, max_bytes, max_payload;
    uint32_t max_producers, max_sessions;
    /* Optional fair channels. Zero disables them and preserves global FIFO.
     * Channel slots are assigned on demand, remain charged while any buffer
     * is reserved/queued/detached, and are reclaimed after the last release.
     * Limits include the message header and supplement the inbox limits. */
    uint32_t max_channels;
    size_t channel_items, channel_bytes;
    /* Optional accounting (budget.h). A non-NULL budget_name creates a node
     * with this inbox's item/byte limits under budget_parent (NULL: a new
     * root), charged as budget_class (ServerBudgetClass) together with its
     * ancestors under the same before-allocation/after-free rules. An
     * ancestor refusal is SERVER_FULL. The node lives until the last inbox
     * reference; budget_parent must outlive it. The name is copied. */
    struct ServerBudget *budget_parent;
    const char *budget_name;
    int budget_class;
    /* Node headroom that DATA reservations may not use (below the limits). */
    size_t budget_control_bytes, budget_control_items;
} ServerInboxLimits;

#define SERVER_NO_SESSION UINT32_MAX
typedef struct ServerTag {
    uint32_t kind, session_slot;
    uint64_t session_generation;
    uint32_t source_domain, target_domain;
    uint64_t source_generation, target_generation;
    /* Scheduling keys, NOT routing authorization. With channels enabled,
     * (channel, channel_generation, source_generation, target_generation)
     * identifies one ordered stream. All kinds, including Actor signals,
     * must use the same key for the same logical channel. */
    uint64_t channel, channel_generation;
} ServerTag;

typedef struct ServerTerminal {
    uint32_t session_slot;
    uint64_t session_generation;
    int32_t reason;
} ServerTerminal;

typedef struct ServerInboxStats {
    size_t used_items, used_bytes, peak_items, peak_bytes, queued;
    uint32_t producers, pending_terminals;
    uint32_t used_channels, peak_channels;
    uint64_t published, rejected_full, rejected_closed, rejected_stale, rejected_oom, discarded;
    uint64_t rejected_channel; /* subset of rejected_full: per-channel/table limit */
    uint64_t rejected_budget;  /* subset of rejected_full: an ancestor budget refused */
    bool closed;
    int32_t close_reason;
} ServerInboxStats;

/* One consumer owns the inbox and calls take/terminal_take/ack/wait/free.
 * Producer operations and close are thread-safe. The owner must exist
 * when producer_new runs. All callers must hold a live owner/producer or
 * message reference; no API permits calls through a freed pointer. */
ServerResult server_inbox_new(const ServerInboxLimits *limits, const ServerAllocator *allocator,
                              ServerInbox **out);
ServerResult server_producer_new(ServerInbox *in, uint64_t generation, ServerProducer **out);
void server_producer_free(ServerProducer *producer);

/* Reserve accounts for the message header AND payload before allocation.
 * Successful reservations own an inbox reference independently of their
 * producer. Only their exclusive owner may fill the buffer; ownership may
 * transfer with external synchronization (never concurrent use). Publish always
 * consumes the reservation, even on CLOSED/STALE: success transfers it to
 * the inbox, failure frees it. Cancel also consumes it. After publication
 * the payload is immutable. A producer handle must not be freed while a
 * call using that handle is in progress. */
size_t server_message_cost(size_t payload); /* SIZE_MAX on overflow */
/* Payload storage is a byte buffer, not guaranteed aligned for arbitrary
 * host structs. Decode bytewise or memcpy into an aligned local object. */
ServerResult server_message_reserve(ServerProducer *producer, const ServerTag *tag,
                                    size_t length, ServerMessage **out);
/* As reserve, but charges the budget as budget_class (a ServerBudgetClass)
 * instead of the inbox default; for producers that classify each frame. */
ServerResult server_message_reserve_class(ServerProducer *producer, const ServerTag *tag,
                                          size_t length, int budget_class, ServerMessage **out);
void *server_message_buffer(ServerMessage *message);
ServerResult server_message_publish(ServerMessage *message);
void server_message_cancel(ServerMessage *message);
ServerResult server_inbox_post(ServerProducer *producer, const ServerTag *tag,
                               const void *data, size_t length);

/* FIFO by publication order, or one frame per channel in round-robin order
 * when channels are enabled. Publication order within a channel is always
 * preserved, including across bounded take calls. Round-robin is by frame,
 * not by byte; callers should also bound max_payload.
 * take detaches at most max_items, with a soft max_bytes limit:
 * the first message is always allowed to avoid starving a large frame.
 * Zero limits return no messages. The detached batch remains charged
 * until release, INCLUDING time spent decoding/writing a partial frame.
 * Save next before release; release consumes just that one message. */
ServerMessage *server_inbox_take(ServerInbox *in, size_t max_items, size_t max_bytes);
ServerMessage *server_message_next(const ServerMessage *message);
/* The sole consumer may rearrange detached chains (e.g. per socket TX
 * queues). Only linkage changes; payload stays immutable and charged. */
void server_message_chain(ServerMessage *message, ServerMessage *next);
const ServerTag *server_message_tag(const ServerMessage *message);
const void *server_message_data(const ServerMessage *message);
size_t server_message_length(const ServerMessage *message);
uint64_t server_message_generation(const ServerMessage *message);
void server_message_release(ServerMessage *message);

/* Terminal storage is reserved at inbox creation, outside the data budget.
 * A slot may reopen only after terminal_take AND release of every old
 * reservation/queued/in-flight message, and only with a larger generation.
 * Down is sticky and idempotent (first reason wins); no allocation or
 * data-queue capacity is needed. Consumer handles terminals before data
 * and checks message_current before delivery. A frame already being
 * processed is not rolled back by a concurrent terminal notification.
 * Taking a terminal is not VM cleanup: the owner must finish failing its
 * old-session operations before it calls session_open for a replacement. */
ServerResult server_inbox_session_open(ServerInbox *in, uint32_t slot, uint64_t generation);
/* Owner can retire a prepared session even if allocating its producer failed. */
ServerResult server_inbox_session_end(ServerInbox *in, uint32_t slot, uint64_t generation, int32_t reason);
ServerResult server_producer_terminal(ServerProducer *producer, uint32_t slot,
                                      uint64_t generation, int32_t reason);
bool server_inbox_terminal_take(ServerInbox *in, ServerTerminal *out);
/* Includes reserved/queued/detached buffers; SIZE_MAX for a stale slot.
 * Lets a consumer drain pre-EOF frames before observing orderly EOF. */
size_t server_inbox_session_held(ServerInbox *in, uint32_t slot, uint64_t generation);
bool server_message_current(const ServerMessage *message);

/* close is an allocation-free, sticky shutdown signal and admission gate;
 * it does not free anything. free closes, discards queued messages and
 * relinquishes the owner's reference. Producers/reservations/consumer
 * messages may outlive it: all later publishing is rejected, and final
 * reclamation waits for the last reference. No waiting or thread cancel. */
void server_inbox_close(ServerInbox *in, int32_t reason);
void server_inbox_free(ServerInbox *in);
void server_inbox_stats(ServerInbox *in, ServerInboxStats *out);
/* The inbox's own budget node, or NULL; valid while a reference is held. */
struct ServerBudget *server_inbox_budget(ServerInbox *in);

/* Latched wake integrates timers/external work. Consumer acknowledges
 * AFTER a bounded drain; pending data/terminals/close immediately rearm
 * readiness. A concurrent publication cannot be slept through. wait
 * does not consume readiness; timeout_ms < 0 waits indefinitely.
 * For external state not represented in the inbox, acknowledge BEFORE
 * checking that state: ack cannot rearm an unknown external predicate. */
void server_inbox_wake(ServerInbox *in);
void server_inbox_ack(ServerInbox *in);
ServerResult server_inbox_wait(ServerInbox *in, int timeout_ms);
/* Opt-in for a consumer that also publishes into its own inbox (a reactor
 * thread's TX and RX inboxes): after bind, wakes made BY the calling thread
 * write no pipe byte; they are remembered instead, and that thread must
 * call server_inbox_ready before it blocks on the fd and not block while it
 * returns true. Wakes from other threads still write the pipe. ready is
 * also true while frames, terminals or close are pending. Consumer only. */
void server_inbox_bind(ServerInbox *in);
bool server_inbox_ready(ServerInbox *in);

#endif
