/* Worker-only peer v2 values, using real VM terms and mailbox blocks.
 * Compact mode requires peer_vm_attach. Native wide mode uses the full
 * identity objects and an explicit admission policy, without registry slots.
 * Wire identity and registry logic never runs on the I/O reactor. */
#ifndef GOGO_PEER_VALUE_H
#define GOGO_PEER_VALUE_H
#include "registry.h"
#include "../../vm/actor.h"

#define PEER_VALUE_DEPTH 16u
/* Owner-thread transaction hooks for a wide VM. All three are required.
 * begin must roll itself back if it fails; finish cannot fail or allocate.
 * identity is called once per distinct kind/address in a value, before
 * output writes/allocation. It may stage permissions/route references;
 * finish(false) must undo them, finish(true) commits them. It must check
 * authenticated READY/session/instance/export policy for every PID (also
 * returned local PIDs), including third-party addresses. Ref bytes grant
 * no routing/reply authority. Self Ref payloads are rejected by the codec.
 * No hook may yield, mutate VM heaps/entities or recursively use a codec;
 * a VM-wide busy guard rejects codec reentry, including another PeerCodec.
 * The caller admits the signal/transport and reserves its budget first.
 * This interface is not an implementation of network authentication. */
typedef struct PeerValuePolicy {
    void *ctx;
    PeerResult (*begin)(void *ctx, bool incoming);
    PeerResult (*identity)(void *ctx, bool incoming, uint32_t kind, const uint8_t id[PEER_IDENTITY_BYTES]);
    void (*finish)(void *ctx, bool commit);
} PeerValuePolicy;
typedef struct PeerCodec {
    Vm *vm;
    PeerRegistry *registry; /* compact only; NULL in native wide mode */
    uint64_t capabilities;
    uint32_t max_value_bytes; /* caller deducts signal/header/MAC overhead; <=4096 */
    uint8_t ref_bits; /* compact: 48; wide: negotiated 48 or 64, never truncate */
    const PeerValuePolicy *policy; /* native wide only; NULL in compact mode */
} PeerCodec;

/* Two-pass encoding, bounded before writes. New exports are committed only
 * after the complete value is encoded. No output or registry change on
 * sizing/capacity failure; on any failure discard output. Source and output
 * must not alias. No yielding, reentrant VM/registry calls or mutations in
 * registry route/alive callbacks. */
PeerResult peer_value_encode(PeerCodec *codec, const Actor *from, term value,
                              uint8_t *out, uint32_t capacity, uint32_t *written);
/* Parses one entire immutable value, stages identities, allocates one Msg,
 * decodes then enqueues with the receiver's quota. Any failure restores all
 * staged identities/counters and frees the Msg without killing the receiver.
 * reply_serial=0: ordinary value; otherwise an explicit reply block. The
 * dispatcher MUST authenticate/match caller, pending serial, remote instance
 * and session BEFORE calling with a nonzero serial. Ordinary self Ref values
 * remain forbidden even inside a reply payload. */
PeerResult peer_value_receive(PeerCodec *codec, Actor *to, const uint8_t *data,
                               uint32_t size, uint64_t reply_serial);
#if GOGO_WIDE_IDENTITY
/* Native wide Call only: atomically builds Request{From,Ref,Body} in one
 * mailbox allocation. Caller is the authenticated source domain's Actor;
 * serial belongs to that domain, never the receiving VM. The dispatcher
 * checks caller/session and target export admission before entry. Wrapper
 * identities use the same policy and Ref-width validation as the body. */
PeerResult peer_value_request(PeerCodec *codec, Actor *to, const uint8_t caller[PEER_IDENTITY_BYTES],
                               uint64_t serial, const uint8_t *data, uint32_t size);
#endif
#endif
