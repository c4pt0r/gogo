#include "protocol.h"
#include <stdlib.h>
#include <string.h>

/* Allocation-free parsers: arbitrary inputs cannot create a route or VM
 * object. Accepted inputs must re-encode identically, with no trailing data. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t out[PEER_FRAME_MAX];
    PeerHello hello;
    if (peer_hello_read(data, size, &hello) == PEER_OK) {
        if (peer_hello_write(&hello, out, sizeof out) != PEER_OK || memcmp(out, data, size)) abort();
        PeerHello other = hello;
        other.role = hello.role == PEER_DIALER ? PEER_ACCEPTOR : PEER_DIALER;
        other.peer.bytes[0] ^= 1;
        PeerNegotiated a, b;
        PeerResult ra = peer_negotiate(&hello, &other, &a), rb = peer_negotiate(&other, &hello, &b);
        if (ra != rb || (ra == PEER_OK && !peer128_equal(&a.session, &b.session))) abort();
    }
    PeerActor actor;
    if (peer_actor_read(data, size, &actor) == PEER_OK)
        if (peer_actor_write(&actor, out, sizeof out) != PEER_OK || memcmp(out, data, size)) abort();
    PeerRef ref;
    if (peer_ref_read(data, size, &ref) == PEER_OK)
        if (peer_ref_write(&ref, out, sizeof out) != PEER_OK || memcmp(out, data, size)) abort();
    for (unsigned mode = PEER_TLS; mode <= PEER_HMAC; mode++) {
        PeerNegotiated n = { .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48, .ref_bits = 48,
            .max_frame = PEER_FRAME_MAX, .auth = (uint8_t)mode, .session = {{1}} };
        PeerWire receive, send; HmacKey key; hmac_key(&key, (const uint8_t *)"fuzz", 4);
        if (peer_wire_init(&receive, &n, false, &key) != PEER_OK) abort();
        PeerFrame frame;
        if (peer_frame_read(&receive, data, size, &frame) == PEER_OK) {
            size_t written = 0;
            if (peer_wire_init(&send, &n, true, &key) != PEER_OK ||
                peer_frame_write(&send, &frame, out, sizeof out, &written) != PEER_OK ||
                written != size || memcmp(out, data, size)) abort();
            if (peer_frame_read(&receive, data, size, &frame) != PEER_SEQUENCE || !receive.failed) abort();
        }
    }
    return 0;
}
