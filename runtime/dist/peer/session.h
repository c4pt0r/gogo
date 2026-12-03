/* Peer v2 authenticated connection lifecycle, without sockets or VM access.
 * All sessions using a lease have ONE owner (transport/controller context).
 * A lease is retained for the runtime lifetime, including disconnects. */
#ifndef GOGO_PEER_SESSION_H
#define GOGO_PEER_SESSION_H
#include "protocol.h"

#define PEER_PSK_BYTES 32u
#define PEER_AUTH_BYTES 60u
typedef enum PeerLeaseState { PEER_LEASE_FREE, PEER_LEASE_CLAIMED, PEER_LEASE_ACTIVE, PEER_LEASE_FENCED } PeerLeaseState;
/* A lease shared by several owner threads (gogo-server's I/O shards, each
 * driving its own sessions) names a guard, a lock the owners share. Every
 * lease write below happens between enter and leave, and so does every lease
 * read except one: the session that holds the lease (its claimed generation,
 * phase ACTIVE) reads it without the guard on every frame, which is safe
 * because no other session writes a held lease (a rival only reads it, and
 * claims only a FREE lease). The guard is never entered twice by one call;
 * callers must not hold it around these functions. NULL: one owner thread. */
typedef struct PeerLeaseGuard { void (*enter)(void *ctx); void (*leave)(void *ctx); void *ctx; } PeerLeaseGuard;
typedef struct PeerSessionLease {
    Peer128 peer, boot, session;
    uint64_t generation; /* never wraps; exhausted leases permanently refuse */
    uint64_t next_dial, dial; /* one canonical outbound attempt, including authentication */
    PeerLeaseState state;
    const PeerLeaseGuard *guard; /* set after init; peer is fixed while a session uses the lease */
} PeerSessionLease;
typedef enum PeerSessionPhase { PEER_SESSION_HELLO, PEER_SESSION_AUTH, PEER_SESSION_READY,
                               PEER_SESSION_ACTIVE, PEER_SESSION_FAILED } PeerSessionPhase;
typedef struct PeerSession {
    PeerHello local, remote;
    PeerWire wire;
    PeerSessionLease *lease;
    uint64_t generation, deadline, dial;
    HmacKey auth_key;
    uint8_t psk[PEER_PSK_BYTES]; /* erased immediately after deriving session keys */
    uint8_t flags, pending;
    PeerSessionPhase phase;
    PeerResult error;
} PeerSession;

/* Initialize a NEW lease once per configured remote PeerID. The owner must
 * not create parallel leases for the same peer, or reset one on reconnect.
 * Boot identifiers are opaque, never ordered as a freshness test. Clears
 * the guard. Fence and cleaned enter the guard themselves. */
PeerResult peer_lease_init(PeerSessionLease *lease, const Peer128 *peer);
/* Reliable termination fences admission before worker cleanup. The exact
 * generation+SessionID must match; repeated fencing is harmless. With a
 * guard, only the holder's thread may fence a held lease. */
PeerResult peer_lease_fence(PeerSessionLease *lease, uint64_t generation, const Peer128 *session);
/* Only after ALL affected domains acknowledge cleanup, including queued
 * frames and pending/watch/export state. Old callbacks cannot free a new
 * lease. A new socket may authenticate while fenced, but cannot send READY. */
PeerResult peer_lease_cleaned(PeerSessionLease *lease, uint64_t generation, const Peer128 *session);

/* Fresh storage, one connection. local.peer < lease.peer MUST be the dialer.
 * This backend is explicitly HMAC-only: no encryption/forward secrecy or
 * certificate identity binding. All PSK holders share the same trust domain.
 * PSK must be 32 random bytes, NOT a password. Both nonce fields must come
 * from a CSPRNG, fresh for EVERY attempt, including retries. The caller
 * supplies time from a monotonic clock and must service tick until ACTIVE.
 * TLS is rejected here; the separate init_tls entry requires a verified channel.
 * Does not claim a business lease before authentication. A dialer reserves
 * one outbound attempt at init (PEER_BUSY if another exists), released by
 * fail. Every successfully initialized session MUST be failed before its
 * storage is destroyed, including sockets that never complete HELLO.
 * Dial attempt counters also never wrap. No allocations. */
PeerResult peer_session_init(PeerSession *session, PeerSessionLease *lease,
                             const PeerHello *local, const uint8_t psk[PEER_PSK_BYTES],
                             uint64_t now, uint32_t timeout_ms);
/* Transport adapter only: the channel has ALREADY mutually authenticated
 * local.cluster/local.peer and authenticated_peer from its certificates.
 * Every HELLO/READY/frame must remain inside that SAME TLS connection; this
 * pure state machine cannot inspect sockets. No PSK/AUTH record or frame MAC
 * is used. Both HELLOs, READYs, capabilities and cleanup lease gates remain.
 * Passing a peer identity learned from an unauthenticated HELLO is forbidden. */
PeerResult peer_session_init_tls(PeerSession *session, PeerSessionLease *lease,
                                 const PeerHello *local, const Peer128 *authenticated_peer,
                                 uint64_t now, uint32_t timeout_ms);
/* Prepare the next HELLO/AUTH/READY record; PEER_OK with *written=0 means
 * waiting for the peer, PEER_BUSY means waiting for old-session cleanup.
 * After nonempty output the caller MUST enqueue ALL bytes once, then call
 * sent; any failure/partial submission calls fail, never retry/replay.
 * Only one prepared output at a time. Output must not alias session state.
 * Capacity failure leaves the session unchanged and may be retried. */
PeerResult peer_session_output(PeerSession *session, uint8_t *out, size_t capacity, size_t *written);
PeerResult peer_session_sent(PeerSession *session);
/* One complete immutable record, assembled under the hard frame limit.
 * Both READY records are required before any non-handshake frame is exposed.
 * On success *has_frame says whether frame is set (payload borrows input).
 * The dispatcher still checks domain/Actor/export permissions. Any malformed
 * or out-of-order record fails/fences the session. Outputs unchanged on error. */
PeerResult peer_session_receive(PeerSession *session, const uint8_t *data, size_t size,
                                PeerFrame *frame, bool *has_frame);
/* Active-session frame encoding, same submit/sent/fail contract as output.
 * READY cannot be injected through this entry point. */
PeerResult peer_session_write(PeerSession *session, const PeerFrame *frame,
                              uint8_t *out, size_t capacity, size_t *written);
PeerResult peer_session_tick(PeerSession *session, uint64_t now);
/* Idempotent local failure: fence this lease, release this dial reservation,
 * erase keys. The caller must also close transport admission and discard
 * queued/in-flight records for this connection before acknowledging cleanup.
 * This socket-independent module cannot close a descriptor itself. */
void peer_session_fail(PeerSession *session, PeerResult reason);
bool peer_session_active(const PeerSession *session);
#endif
