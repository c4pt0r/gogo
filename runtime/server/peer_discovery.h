/* One bounded seed exchange over an already authenticated discovery TLS
 * channel. One I/O owner; no allocation, socket ownership, VM or Actor routes. */
#ifndef GOGO_SERVER_PEER_DISCOVERY_H
#define GOGO_SERVER_PEER_DISCOVERY_H
#include "peer_tls.h"
#include "../dist/peer/members.h"

typedef struct ServerPeerDiscoveryConfig {
    ServerPeerTLS *credentials;
    ServerPeerTLSConnection *channel;
    PeerMembers *members; /* shared owner-local candidate table */
    PeerMemberRecord local; /* exact local instance, immutable during exchange */
    PeerMemberRecord *storage; /* members->capacity records, distinct from table/scratch */
    uint16_t capacity;
    uint32_t timeout_ms; /* absolute exchange deadline, 1..60000 */
    bool client; /* seed dialer pulls the acceptor's snapshot */
    void *ctx;
    /* Mandatory explicit admission (e.g. address CIDRs/identity policy).
     * Pure validation only, no mutation/reentry; called before any batch merge.
     * Rejecting one record rejects the complete batch or snapshot. */
    PeerResult (*admit)(void *, const PeerMemberRecord *);
    /* Copy one complete u32-length-prefixed frame before returning. OK means
     * accepted, never delivered. Any other result fails this exchange; caller
     * retires the transport, never retries an accepted record. No reentry. */
    PeerResult (*send)(void *, const uint8_t *, size_t);
} ServerPeerDiscoveryConfig;
typedef struct ServerPeerDiscovery {
    ServerPeerDiscoveryConfig config;
    PeerMemberSource remote;
    PeerMembersSnapshot snapshot;
    PeerMembersReceiver receiver;
    PeerMembersHeader acknowledgement;
    uint64_t deadline, last_now, tx_frames, rx_frames, delta_batches;
    uint16_t cursor;
    PeerResult failure;
    bool initialized, failed, busy, self_sent, self_received;
    bool summary_sent, request_sent, page_pending, all_pages_sent;
    bool committed, ack_sent, acknowledged;
} ServerPeerDiscovery;

/* Mode/context/certificate verification is required, not inferred from SELF.
 * Init has no published-table effects and leaves output unchanged on failure.
 * All referenced objects outlive this exchange. Caller supplies monotonic
 * milliseconds, nondecreasing across all users of the shared members table. */
PeerResult server_peer_discovery_init(ServerPeerDiscovery *, const ServerPeerDiscoveryConfig *, uint64_t now);
/* One output frame at most per call; BUSY means no output currently due.
 * Both roles send SELF first. The acceptor then freezes/sends a summary;
 * client requests pages serially and ACKs only after atomic commit. */
PeerResult server_peer_discovery_step(ServerPeerDiscovery *, uint64_t now);
/* Exactly one complete authenticated frame FROM config.channel, prefix
 * included. First frame must be SELF matching its certificate PeerID. No
 * duplicate SELF or boot change within this channel. Malformed/unsolicited
 * messages and admission/quota failures fail only this discovery exchange. */
PeerResult server_peer_discovery_receive(ServerPeerDiscovery *, const uint8_t *, size_t, uint64_t now);
/* Optional complete incremental batch while exchanging; never marks joined.
 * Drops/refusals are explicit return values. Receiver merges atomically. */
PeerResult server_peer_discovery_delta(ServerPeerDiscovery *, const PeerMemberRecord *, uint16_t, uint64_t now);
void server_peer_discovery_fail(ServerPeerDiscovery *, PeerResult reason);
/* committed means a FULL remote snapshot was validated and published. It
 * remains evidence even if ACK submission or transport closure later fails.
 * The client waits for seed close after ACK, bounded by deadline; the acceptor
 * may close after acknowledged (all its pages were consumed and committed).
 * Do not close a client just because ACK was queued: it may not have flushed.
 * Controller owns join state, timeouts, reconnect/backoff and storage quotas. */
#endif
