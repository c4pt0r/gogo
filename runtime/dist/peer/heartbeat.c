#include "heartbeat.h"
#include <string.h>
static uint64_t after(uint64_t now, uint64_t delay) { return now > UINT64_MAX-delay ? UINT64_MAX : now+delay; }
PeerResult peer_heartbeat_init(PeerHeartbeat *h, uint64_t now, uint32_t interval, uint32_t timeout) {
    if (!h || !interval || interval >= timeout || timeout > 60000) return PEER_INVALID;
    memset(h, 0, sizeof *h); h->interval_ms = interval; h->timeout_ms = timeout;
    h->next_probe = after(now, interval); return PEER_OK;
}
PeerResult peer_heartbeat_probe(PeerHeartbeat *h, uint64_t now, uint8_t payload[PEER_HEARTBEAT_BYTES]) {
    if (!h || !h->interval_ms || !payload) return PEER_INVALID;
    if (h->pending || now < h->next_probe) return PEER_BUSY;
    if (h->sent_serial >= UINT64_MAX-1) return PEER_EXHAUSTED;
    h->pending = ++h->sent_serial; h->sent_at = now; h->deadline = after(now, h->timeout_ms); h->grace_ms = 0;
    for (unsigned i = 0; i < PEER_HEARTBEAT_BYTES; i++) payload[i] = (uint8_t)(h->pending >> (8*i));
    return PEER_OK;
}
PeerResult peer_heartbeat_receive(PeerHeartbeat *h, uint8_t type, const uint8_t *payload, uint32_t size, uint64_t now) {
    if (!h || !h->interval_ms || !payload || size != PEER_HEARTBEAT_BYTES ||
        (type != PEER_PING && type != PEER_PONG)) return PEER_INVALID;
    uint64_t serial = 0;
    for (unsigned i = 0; i < PEER_HEARTBEAT_BYTES; i++) serial |= (uint64_t)payload[i] << (8*i);
    if (!serial) return PEER_INVALID;
    if (serial == UINT64_MAX) return PEER_EXHAUSTED;
    if (type == PEER_PING) {
        if (h->received_serial >= UINT64_MAX-1 || serial != h->received_serial+1) return PEER_SEQUENCE;
        h->received_serial = serial; return PEER_OK;
    }
    if (!h->pending || serial != h->pending) return PEER_STALE;
    h->pending = 0; h->last_pong = now; h->last_rtt = now >= h->sent_at ? now-h->sent_at : 0;
    h->next_probe = after(now, h->interval_ms); return PEER_OK;
}
void peer_heartbeat_grace(PeerHeartbeat *h, uint64_t delay) {
    if (!h->pending) return;
    uint32_t remaining = h->timeout_ms-h->grace_ms;
    uint32_t grant = delay < remaining ? (uint32_t)delay : remaining;
    h->grace_ms += grant; h->deadline = after(h->deadline, grant);
}
bool peer_heartbeat_expired(const PeerHeartbeat *h, uint64_t now) { return h->pending && now >= h->deadline; }
