/* Bounded membership metadata. One I/O owner, no allocations, clocks, sockets,
 * VM pointers or route callbacks. Discovery NEVER establishes an Actor route.
 * Buffers/objects passed to distinct arguments must not overlap. */
#ifndef GOGO_PEER_MEMBERS_H
#define GOGO_PEER_MEMBERS_H
#include "protocol.h"

#define PEER_MEMBERS_MAX 512u
#define PEER_MEMBER_ADDRS 4u
#define PEER_MEMBER_HINTS 32u
#define PEER_MEMBER_BYTES 512u
#define PEER_MEMBERS_HEADER 64u
#define PEER_MEMBERS_PAGE 7u
#define PEER_MEMBERS_TTL_MAX 600000u
#define PEER_MEMBERS_TIMEOUT_MAX 60000u

typedef struct PeerMemberAddress { uint8_t ip[4]; uint16_t port; } PeerMemberAddress;
typedef struct PeerMemberHint { uint32_t domain; uint64_t boot; } PeerMemberHint;
typedef struct PeerMemberRecord {
    Peer128 peer, boot;
    uint64_t revision, capabilities;
    char name[32];
    PeerMemberAddress addresses[PEER_MEMBER_ADDRS];
    PeerMemberHint hints[PEER_MEMBER_HINTS];
    uint32_t ttl_ms;
    uint16_t total_domains;
    uint8_t address_count, hint_count;
} PeerMemberRecord;
/* Numeric unicast IPv4 only; admission/CIDR policy belongs to the controller.
 * Addresses and hints must be sorted and unique. Unused logical fields are
 * ignored; unused wire bytes must be zero. No outputs change on failure. */
PeerResult peer_member_write(const PeerMemberRecord *, uint8_t *, size_t);
PeerResult peer_member_read(const uint8_t *, size_t, PeerMemberRecord *);
int peer_member_compare(const PeerMemberRecord *, const PeerMemberRecord *);
/* Strictly sorted exact-instance keys. TTL is excluded from the digest. */
PeerResult peer_members_digest(const PeerMemberRecord *, uint16_t, uint8_t out[32]);

enum { PEER_MEMBERS_SUMMARY = 1, PEER_MEMBERS_REQUEST, PEER_MEMBERS_PAGE_DATA,
       PEER_MEMBERS_DELTA, PEER_MEMBERS_SELF, PEER_MEMBERS_ACK };
typedef struct PeerMembersHeader {
    uint64_t epoch;
    uint16_t first, total, count;
    uint8_t kind, digest[32];
} PeerMembersHeader;
/* Payload only: callers enforce negotiated outer frame size/authentication.
 * DELTA/SELF validate their digest here; PAGE validates the full digest only
 * after assembly. Failed parsing leaves header and records unchanged. */
PeerResult peer_members_write(const PeerMembersHeader *, const PeerMemberRecord *,
                              uint8_t *, size_t, size_t *written);
PeerResult peer_members_read(const uint8_t *, size_t, PeerMembersHeader *,
                             PeerMemberRecord *, uint16_t record_capacity);

typedef struct PeerMemberSource { Peer128 peer, boot; } PeerMemberSource;
typedef struct PeerMemberEntry {
    PeerMemberRecord record;
    uint64_t expires;
    bool used, verified, connected, left;
} PeerMemberEntry;
typedef struct PeerMembers {
    PeerMemberEntry *entries, *scratch;
    uint64_t epoch, last_now;
    uint32_t max_ttl_ms;
    uint16_t capacity;
} PeerMembers;
/* Caller owns two distinct arrays, each capacity entries. Storage is cleared.
 * Epoch starts at 1 and never wraps. All times are monotonic milliseconds. */
PeerResult peer_members_init(PeerMembers *, PeerMemberEntry *, PeerMemberEntry *,
                             uint16_t capacity, uint32_t max_ttl_ms);
/* Atomic batch, including expiry: any failure leaves published state intact.
 * Source MUST be supplied from an authenticated channel by its controller;
 * only its matching exact-instance record is an owner statement. NULL means
 * relay only. Records are sorted/unique. Empty batch sweeps expired entries.
 * Relays never overwrite verified metadata or refresh identical versions.
 * At most two boots/PeerID; no boot ordering, eviction of pins or routing. */
PeerResult peer_members_merge(PeerMembers *, const PeerMemberRecord *, uint16_t,
                              const PeerMemberSource *, uint64_t now);
/* Controller-only active-session pin. Requires verified metadata. Unpin only
 * after that exact session has been fenced, independently of gossip. */
PeerResult peer_members_pin(PeerMembers *, const PeerMemberSource *, bool, uint64_t now);
/* Exact-owner tombstone; a live pin returns BUSY until controller unpins it.
 * Third-party LEAVE is AUTH. Relays cannot resurrect the tombstone. */
PeerResult peer_members_leave(PeerMembers *, const PeerMemberSource *authenticated,
                              const PeerMemberSource *target, uint64_t revision, uint64_t now);
/* Connected names / verified live duplicate identities only. No output on
 * failure, and no route or socket is changed by either lookup. */
PeerResult peer_members_name(const PeerMembers *, const char *, PeerMemberRecord *);
bool peer_members_conflict(const PeerMembers *, const Peer128 *, uint64_t now);

typedef struct PeerMembersSnapshot {
    const PeerMemberRecord *records;
    uint64_t epoch, captured;
    uint16_t count;
    uint32_t min_ttl;
    uint8_t digest[32];
} PeerMembersSnapshot;
/* Sweeps expiry before capture so changed content always has a new epoch.
 * Caller storage is frozen until transfer ends. SIZE leaves book/storage/output
 * unchanged. Missing records in a snapshot NEVER mean remote deletion. */
PeerResult peer_members_snapshot(PeerMembers *, uint64_t now,
                                 PeerMemberRecord *, uint16_t capacity, PeerMembersSnapshot *);
/* Decreases TTL by sender residence time; if ANY frozen record expired,
 * returns STALE so caller restarts with a fresh snapshot. Capacity includes
 * membership payload only, not an outer frame. Empty page is explicit. */
PeerResult peer_members_page(const PeerMembersSnapshot *, uint16_t first,
                             uint64_t now, uint8_t *, size_t capacity, size_t *written);

typedef struct PeerMembersReceiver {
    PeerMemberRecord *records;
    PeerMembersHeader summary;
    uint64_t started, deadline, last_now, last_epoch;
    uint8_t last_digest[32];
    uint16_t capacity, received;
    bool active, complete;
} PeerMembersReceiver;
/* One receiver per authenticated publisher INSTANCE/channel. Reinitialize
 * when the publisher boot changes, never transfer epoch ordering across boots.
 * Partial/duplicate/mixed/expired pages discard the tentative snapshot only. */
PeerResult peer_members_receiver_init(PeerMembersReceiver *, PeerMemberRecord *, uint16_t capacity);
PeerResult peer_members_begin(PeerMembersReceiver *, const PeerMembersHeader *,
                              uint64_t now, uint32_t timeout_ms);
PeerResult peer_members_request(const PeerMembersReceiver *, PeerMembersHeader *);
PeerResult peer_members_receive(PeerMembersReceiver *, const PeerMembersHeader *,
                                const PeerMemberRecord *, uint64_t now);
/* Checks timeout and subtracts assembly time before one atomic merge. Even
 * FULL/CONFLICT discards assembly; only OK advances the accepted epoch. */
PeerResult peer_members_commit(PeerMembersReceiver *, PeerMembers *, const PeerMemberSource *, uint64_t now);
void peer_members_discard(PeerMembersReceiver *);
bool peer_members_receiver_expire(PeerMembersReceiver *, uint64_t now);
#endif
