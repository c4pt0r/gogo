/* Peer v2 wire primitives. Host-only; independent of VM layout and v1.
 * All integers are little-endian, with explicit field encoding (no structs
 * copied to the wire). No parser allocates memory. See README.md. */
#ifndef GOGO_PEER_PROTOCOL_H
#define GOGO_PEER_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../hmac.h"

typedef enum PeerResult {
    PEER_OK, PEER_INVALID, PEER_VERSION, PEER_CAPABILITY, PEER_CLUSTER,
    PEER_CONFLICT, PEER_AUTH, PEER_SIZE, PEER_SEQUENCE, PEER_CLOSED,
    PEER_EXHAUSTED, PEER_FULL, PEER_STALE, PEER_UNKNOWN_ROUTE, PEER_FORGED,
    PEER_BUSY, PEER_NOMEM, PEER_BAD_VALUE, PEER_BAD_CODE, PEER_QUOTA, PEER_TIMEOUT,
    PEER_PROFILE /* compact/wide identity profile mismatch or an inconsistent wide claim */
} PeerResult;
typedef struct Peer128 { uint8_t bytes[16]; } Peer128;
typedef struct PeerDomain {
    Peer128 peer, boot;
    uint32_t domain;
    uint64_t generation;
} PeerDomain;
typedef struct PeerActor { PeerDomain domain; uint64_t actor; } PeerActor;
typedef struct PeerRef { PeerDomain domain; uint64_t serial; } PeerRef;

#define PEER_DOMAIN_BYTES 44u
#define PEER_IDENTITY_BYTES 52u
#define PEER_FRAME_MAX 4096u /* total, including length prefix and optional MAC */
#define PEER_FRAME_MIN 256u /* smallest negotiable maximum */
#define PEER_FRAME_HEADER 40u
#define PEER_MAC_BYTES 16u
#define PEER_HELLO_BYTES 112u
#define PEER_REF48_MAX UINT64_C(0xffffffffffff)

bool peer128_valid(const Peer128 *id);
bool peer128_equal(const Peer128 *a, const Peer128 *b);
int peer128_compare(const Peer128 *a, const Peer128 *b); /* bytewise; NOT boot freshness */
bool peer_domain_valid(const PeerDomain *id);
bool peer_domain_equal(const PeerDomain *a, const PeerDomain *b);
bool peer_actor_equal(const PeerActor *a, const PeerActor *b);
PeerResult peer_domain_write(const PeerDomain *id, uint8_t *out, size_t size);
PeerResult peer_domain_read(const uint8_t *data, size_t size, PeerDomain *out);
PeerResult peer_actor_write(const PeerActor *id, uint8_t *out, size_t size);
PeerResult peer_actor_read(const uint8_t *data, size_t size, PeerActor *out);
PeerResult peer_ref_write(const PeerRef *id, uint8_t *out, size_t size);
PeerResult peer_ref_read(const uint8_t *data, size_t size, PeerRef *out);

#define PEER_CAP_IDENTITY UINT64_C(1)
#define PEER_CAP_REF48 UINT64_C(2)
#define PEER_CAP_REF64 UINT64_C(4)
#define PEER_CAP_DOMAIN_MUX UINT64_C(8)
#define PEER_CAP_FLOAT UINT64_C(16)
#define PEER_CAP_HEARTBEAT UINT64_C(32)
#define PEER_CAP_MEMBERS UINT64_C(64)
#define PEER_CAP_CREDIT UINT64_C(128)
#define PEER_CAP_LEAVE UINT64_C(256)
#define PEER_CAP_DOMAIN_STATUS UINT64_C(512)
#define PEER_CAP_DIRECTORY UINT64_C(1024)
/* Identity profile. Set: every domain behind this HELLO uses the native wide
 * representation (full 52-byte PID/Ref objects, no proxy/origin tables,
 * Ref64 serials). Clear: the compact profile (bounded proxy/origin tables,
 * Ref48). A wide HELLO must also REQUIRE this bit and REQUIRE Ref64, so a
 * wide endpoint can never negotiate an optional, Ref48 or compact session.
 * Profiles never mix: a mismatch is PEER_PROFILE, never a downgrade. */
#define PEER_CAP_WIDE UINT64_C(2048)
#define PEER_CAP_KNOWN UINT64_C(4095)
enum { PEER_DIALER = 1, PEER_ACCEPTOR = 2 };
enum { PEER_TLS = 1, PEER_HMAC = 2 };
typedef struct PeerHello {
    uint8_t role, auth;
    uint64_t capabilities, required;
    uint32_t max_frame;
    Peer128 cluster, peer, boot;
    uint8_t nonce[32];
} PeerHello;
typedef struct PeerNegotiated {
    uint64_t capabilities;
    uint32_t max_frame;
    uint8_t auth, ref_bits;
    Peer128 session;
} PeerNegotiated;

/* HELLO is a bounded transcript input, NOT an authentication proof. The
 * caller must authenticate BOTH complete hellos before using negotiation
 * to activate a session. Unknown optional capabilities are ignored; unknown
 * required ones fail. CSPRNG, certificates and READY belong to the host.
 * Write and negotiate return PEER_PROFILE for a wide HELLO that does not
 * require both PEER_CAP_WIDE and PEER_CAP_REF64, and negotiation returns it
 * when exactly one side is wide. Read accepts a structurally valid HELLO
 * regardless of profile so that cluster, PeerID, role and auth-mode errors
 * keep priority; negotiation checks the profile after those and before
 * generic capabilities. */
PeerResult peer_hello_write(const PeerHello *hello, uint8_t *out, size_t size);
PeerResult peer_hello_read(const uint8_t *data, size_t size, PeerHello *out);
PeerResult peer_negotiate(const PeerHello *local, const PeerHello *remote, PeerNegotiated *out);

enum {
    PEER_SEND = 1, PEER_REPLY = 2, PEER_LINK = 3, PEER_UNLINK = 4,
    PEER_EXIT = 5, PEER_MONITOR = 6, PEER_DEMONITOR = 7, PEER_DOWN = 8,
    PEER_GONE = 9, PEER_KILL = 10,
    PEER_READY = 16, PEER_PING = 17, PEER_PONG = 18, PEER_MEMBERS = 19,
    PEER_DOMAIN_UP = 20, PEER_DOMAIN_DOWN = 21, PEER_LEAVE = 22,
    PEER_CREDIT = 23, PEER_DOMAIN_STATUS = 24, PEER_DIRECTORY = 25
};
/* CREDIT (capability bit 7): nonzero source/target boots, exact announced
 * domains. Payload: kind:u8 (1=request, 2=grant), zero[3], count:u32 LE
 * (1..16). One unit reserves one negotiated-maximum payload at the receiver.
 * Grant headers reverse the requested direction. This is buffer admission,
 * not Actor mailbox admission or a delivery acknowledgment. */
typedef struct PeerFrame {
    uint8_t type;
    uint32_t source, target;
    uint64_t source_boot, target_boot, sequence;
    const uint8_t *payload;
    uint32_t payload_bytes;
} PeerFrame;
typedef struct PeerWire {
    PeerNegotiated negotiated;
    HmacKey key;
    uint64_t tx_next, rx_next;
    bool dialer, failed;
} PeerWire;

/* One owner (the reactor) serializes these operations. TLS mode must only
 * receive authenticated TLS application data. HMAC requires a session key
 * established by the authenticated handshake; it provides no encryption.
 * This API does NOT implement or assert peer authentication or READY. */
PeerResult peer_wire_init(PeerWire *wire, const PeerNegotiated *negotiated,
                          bool dialer, const HmacKey *key);
void peer_wire_fail(PeerWire *wire);
/* Assigns the next sequence only on success. Output capacity errors leave
 * it unchanged. Once any bytes are submitted, a transport failure MUST
 * call peer_wire_fail, with no retry/replay in this or a new session.
 * Input payload and output buffer must not overlap. */
PeerResult peer_frame_write(PeerWire *wire, const PeerFrame *frame, uint8_t *out,
                            size_t capacity, size_t *written);
/* Exactly one full frame. Any bad frame poisons the wire, including a
 * truncated frame: stream assembly belongs to the bounded reactor. On
 * success payload borrows input storage. No output on failure. */
PeerResult peer_frame_read(PeerWire *wire, const uint8_t *data, size_t size, PeerFrame *out);
#endif
