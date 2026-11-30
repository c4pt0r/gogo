/* Worker-owned compact PID/Ref adapter. Fixed caller-owned storage, no
 * allocation, no eviction, no VM pointers retained. Not shared by workers.
 * Wide host terms are a separate VM/GC/ABI task; this adapter has explicit
 * finite admission limits, not a promise of production-scale capacity. */
#ifndef GOGO_PEER_REGISTRY_H
#define GOGO_PEER_REGISTRY_H
#include "protocol.h"

typedef struct PeerProxy {
    PeerActor actor;
    Peer128 session;
    uint16_t generation; /* 1..4095; 4096 means permanently retired */
    bool active;
} PeerProxy;
typedef struct PeerExport { uint64_t actor; uint32_t local; } PeerExport;
typedef struct PeerRegistryConfig {
    PeerDomain self;
    uint32_t door, local_slots, port_base;
    PeerProxy *proxies;
    PeerExport *exports;
    PeerDomain *origins;
    uint32_t proxy_capacity, export_capacity, origin_capacity;
    void *ctx;
    /* Must describe a fully authenticated, READY, unfenced direct route
     * for this exact domain instance (including third-party PID imports). */
    bool (*route)(void *ctx, const PeerDomain *domain, Peer128 *session);
    bool (*alive)(void *ctx, uint32_t local);
} PeerRegistryConfig;
typedef struct PeerRegistry {
    PeerRegistryConfig config;
    uint64_t next_export; /* monotonically increases; UINT64_MAX exhausted */
    uint32_t origin_count, retired_proxies;
    struct PeerTransaction *transaction;
} PeerRegistry;

/* At most this many new full identities fit a 4096-byte value. A transaction
 * tentatively changes owner-local tables, journaling old slots and counters.
 * Nothing derived from it may escape until commit. Abort restores all slots
 * and counters, so rejected/over-quota/OOM messages burn no identity budget.
 * No scheduler yield, callback reentry, or concurrent mutation is permitted.
 * Ordinary mutators reject while a transaction is open. */
#define PEER_TXN_MAX (PEER_FRAME_MAX / (PEER_IDENTITY_BYTES + 1u))
typedef struct PeerUndo {
    uint32_t kind, index;
    union { PeerProxy proxy; PeerExport exported; PeerDomain origin; } old;
} PeerUndo;
typedef struct PeerTransaction {
    PeerRegistry *registry;
    uint64_t next_export;
    uint32_t origin_count, count;
    PeerUndo undo[PEER_TXN_MAX];
} PeerTransaction;
PeerResult peer_transaction_begin(PeerRegistry *registry, PeerTransaction *transaction);
PeerResult peer_transaction_commit(PeerTransaction *transaction);
void peer_transaction_abort(PeerTransaction *transaction);
PeerResult peer_transaction_export(PeerTransaction *transaction, uint32_t local, PeerActor *out);
PeerResult peer_transaction_import(PeerTransaction *transaction, const PeerActor *actor, uint32_t *out);
PeerResult peer_transaction_ref(PeerTransaction *transaction, const PeerRef *ref, uint64_t *out);

/* Initialize once for a fresh VM/domain lifetime. Reinitialization while
 * any old PID/Ref may survive would violate non-reuse; node reconnect is
 * NOT a new registry lifetime. Storage/callbacks must outlive the registry. */
PeerResult peer_registry_init(PeerRegistry *registry, const PeerRegistryConfig *config);
/* Ordinary zero PID is handled by the value codec, not exported as a door.
 * ActorID 0 names only config.door. Local exports must name live Actors.
 * Returned PIDs from this exact domain resolve through its export table. */
PeerResult peer_actor_export(PeerRegistry *registry, uint32_t local, PeerActor *out);
PeerResult peer_actor_import(PeerRegistry *registry, const PeerActor *actor, uint32_t *out);
/* Call on the owner thread BEFORE a local slot can be reused. A forgotten
 * door stays invalid for this domain instance, including across slot wrap. */
PeerResult peer_export_forget(PeerRegistry *registry, uint32_t local);
/* Call only AFTER failing/removing all watches and pending calls using
 * these proxies. No generation is reused, even when old terms live in a
 * heap/mailbox. Session cleanup does NOT remove Ref origins or exports. */
PeerResult peer_proxy_forget(PeerRegistry *registry, uint32_t local);
uint32_t peer_registry_session_down(PeerRegistry *registry, const Peer128 *session);
uint32_t peer_registry_domain_down(PeerRegistry *registry, const PeerDomain *domain);
/* The two *_down functions return UINT32_MAX if a transaction is open. */

/* Compact K_REF raw u64: high16 = VM-lifetime origin handle, low48 = serial.
 * Handle 0 is self, remote handles are append-only. No slot is reclaimed at
 * disconnect. Normal-value imports of self's Ref are always FORGED; explicit
 * REPLY must independently match caller/serial/instance/session in the host.
 * The VM integration MUST stop local serial allocation before bit48 is set;
 * this adapter cannot distinguish a wrapped local serial from a handle. */
PeerResult peer_ref_export(const PeerRegistry *registry, uint64_t compact, PeerRef *out);
PeerResult peer_ref_import(PeerRegistry *registry, const PeerRef *ref, uint64_t *out);
#endif
