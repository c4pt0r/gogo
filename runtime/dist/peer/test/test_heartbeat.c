#include "../heartbeat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
static void lifecycle(void) {
    PeerHeartbeat a, b; uint8_t ping[8], pong[8];
    CHECK(peer_heartbeat_init(&a, 100, 10, 50) == PEER_OK);
    CHECK(peer_heartbeat_init(&b, 100, 20, 80) == PEER_OK);
    CHECK(peer_heartbeat_probe(&a, 109, ping) == PEER_BUSY);
    CHECK(peer_heartbeat_probe(&a, 110, ping) == PEER_OK && a.pending == 1 && a.deadline == 160);
    CHECK(peer_heartbeat_probe(&a, 140, pong) == PEER_BUSY && a.deadline == 160);
    CHECK(peer_heartbeat_receive(&b, PEER_PING, ping, 8, 115) == PEER_OK);
    CHECK(peer_heartbeat_receive(&a, PEER_PONG, ping, 8, 117) == PEER_OK && !a.pending && a.last_rtt == 7 && a.last_pong == 117);
    CHECK(peer_heartbeat_probe(&a, 126, ping) == PEER_BUSY);
    CHECK(peer_heartbeat_probe(&a, 127, ping) == PEER_OK && ping[0] == 2);
    CHECK(peer_heartbeat_receive(&b, PEER_PING, ping, 8, 128) == PEER_OK);
    CHECK(!peer_heartbeat_expired(&a, 176) && peer_heartbeat_expired(&a, 177));
}
static void wrong_pong(void) {
    PeerHeartbeat h; uint8_t payload[8] = {1};
    CHECK(peer_heartbeat_init(&h, 0, 10, 50) == PEER_OK);
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 1) == PEER_STALE);
    CHECK(peer_heartbeat_probe(&h, 10, payload) == PEER_OK);
    PeerHeartbeat before = h; payload[0] = 2;
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 12) == PEER_STALE && !memcmp(&h, &before, sizeof h));
    payload[0] = 1;
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 13) == PEER_OK);
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 15) == PEER_STALE);
    CHECK(peer_heartbeat_probe(&h, 23, payload) == PEER_OK);
    payload[0] = 1; CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 70) == PEER_STALE);
    CHECK(peer_heartbeat_expired(&h, 73));
}
static void grace(void) {
    PeerHeartbeat h; uint8_t payload[8]; CHECK(peer_heartbeat_init(&h, 0, 10, 50) == PEER_OK);
    peer_heartbeat_grace(&h, 999); CHECK(!h.grace_ms);
    CHECK(peer_heartbeat_probe(&h, 10, payload) == PEER_OK);
    peer_heartbeat_grace(&h, 20); CHECK(h.grace_ms == 20 && h.deadline == 80);
    peer_heartbeat_grace(&h, UINT64_MAX); CHECK(h.grace_ms == 50 && h.deadline == 110);
    peer_heartbeat_grace(&h, 999); CHECK(h.deadline == 110 && peer_heartbeat_expired(&h, 110));
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 100) == PEER_OK);
    CHECK(peer_heartbeat_probe(&h, 110, payload) == PEER_OK && !h.grace_ms && h.deadline == 160);
}
static void malformed(void) {
    PeerHeartbeat h; uint8_t payload[9] = {0}; CHECK(peer_heartbeat_init(&h, 0, 10, 50) == PEER_OK);
    PeerHeartbeat before = h;
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 8, 0) == PEER_INVALID);
    payload[0] = 1;
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 7, 0) == PEER_INVALID);
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 9, 0) == PEER_INVALID);
    CHECK(peer_heartbeat_receive(&h, PEER_SEND, payload, 8, 0) == PEER_INVALID);
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, NULL, 8, 0) == PEER_INVALID);
    CHECK(!memcmp(&h, &before, sizeof h));
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 8, 0) == PEER_OK);
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 8, 0) == PEER_SEQUENCE);
    payload[0] = 3; CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 8, 0) == PEER_SEQUENCE);
}
static void boundaries(void) {
    PeerHeartbeat h; uint8_t payload[8]; CHECK(peer_heartbeat_init(&h, 0, 10, 50) == PEER_OK);
    h.sent_serial = UINT64_MAX-2;
    CHECK(peer_heartbeat_probe(&h, 10, payload) == PEER_OK);
    CHECK(payload[0] == 0xfe && payload[7] == 0xff);
    CHECK(peer_heartbeat_receive(&h, PEER_PONG, payload, 8, 11) == PEER_OK);
    CHECK(peer_heartbeat_probe(&h, 21, payload) == PEER_EXHAUSTED && !h.pending && h.sent_serial == UINT64_MAX-1);
    memset(payload, 0xff, sizeof payload);
    CHECK(peer_heartbeat_receive(&h, PEER_PING, payload, 8, 21) == PEER_EXHAUSTED);
    CHECK(peer_heartbeat_init(&h, UINT64_MAX-5, 10, 50) == PEER_OK && h.next_probe == UINT64_MAX);
    CHECK(peer_heartbeat_probe(&h, UINT64_MAX, payload) == PEER_OK && h.deadline == UINT64_MAX);
    peer_heartbeat_grace(&h, 50); CHECK(h.deadline == UINT64_MAX && peer_heartbeat_expired(&h, UINT64_MAX));
    PeerHeartbeat before = h;
    CHECK(peer_heartbeat_init(&h, 0, 0, 50) == PEER_INVALID);
    CHECK(peer_heartbeat_init(&h, 0, 50, 50) == PEER_INVALID);
    CHECK(peer_heartbeat_init(&h, 0, 100, 60001) == PEER_INVALID && !memcmp(&h, &before, sizeof h));
}
int main(void) { lifecycle(); wrong_pong(); grace(); malformed(); boundaries(); puts("peer heartbeat state: 5 passed"); return 0; }
