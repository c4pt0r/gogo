/* Authenticated transport liveness, driven only by the I/O owner.
 * A round trip proves I/O progress, not worker or application health. */
#ifndef GOGO_PEER_HEARTBEAT_H
#define GOGO_PEER_HEARTBEAT_H
#include "protocol.h"
#define PEER_HEARTBEAT_BYTES 8u /* nonzero, nonwrapping serial:u64 LE */
typedef struct PeerHeartbeat {
    uint64_t sent_serial, received_serial, pending;
    uint64_t next_probe, sent_at, deadline, last_pong, last_rtt;
    uint32_t interval_ms, timeout_ms, grace_ms;
} PeerHeartbeat;
/* Fresh state for one authenticated session. Timings: 1 <= interval <
 * timeout <= 60000 ms. No allocations, clocks, sockets or shared state. */
PeerResult peer_heartbeat_init(PeerHeartbeat *heartbeat, uint64_t now, uint32_t interval_ms, uint32_t timeout_ms);
/* Produces at most one outstanding probe. BUSY means not due. On OK the
 * caller must submit the complete PING or close the session, never retry. */
PeerResult peer_heartbeat_probe(PeerHeartbeat *heartbeat, uint64_t now, uint8_t payload[PEER_HEARTBEAT_BYTES]);
/* PING requests must be contiguous within the authenticated session; a
 * successful request is answered with the exact borrowed payload as PONG.
 * Unsolicited/old/mismatched PONG returns STALE without changing the probe.
 * Malformed records fail the session; no content reaches a VM callback. */
PeerResult peer_heartbeat_receive(PeerHeartbeat *heartbeat, uint8_t type, const uint8_t *payload, uint32_t size, uint64_t now);
/* Local owner scheduling delay may extend an outstanding probe by at most
 * ONE timeout in total. Repeated stalls cannot defer failure indefinitely. */
void peer_heartbeat_grace(PeerHeartbeat *heartbeat, uint64_t delay_ms);
bool peer_heartbeat_expired(const PeerHeartbeat *heartbeat, uint64_t now);
#endif
