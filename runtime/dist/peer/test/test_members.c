#include "../members.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) CHECK((x) == PEER_OK)
typedef struct Fixture { PeerMembers book; PeerMemberEntry *entries, *scratch; } Fixture;
static Fixture fixture(unsigned cap, unsigned ttl) {
    Fixture f = {0}; f.entries = calloc(cap, sizeof *f.entries); f.scratch = calloc(cap, sizeof *f.scratch);
    CHECK(f.entries && f.scratch); OK(peer_members_init(&f.book, f.entries, f.scratch, (uint16_t)cap, ttl)); return f;
}
static void destroy(Fixture *f) { free(f->entries); free(f->scratch); }
static Peer128 id(unsigned n) { Peer128 p = {{0}}; p.bytes[0] = (uint8_t)(n >> 8); p.bytes[1] = (uint8_t)n; return p; }
static PeerMemberRecord record(unsigned peer, unsigned boot) {
    PeerMemberRecord r = {0}; r.peer = id(peer); r.boot = id(boot); r.revision = 1;
    r.capabilities = PEER_CAP_IDENTITY|PEER_CAP_REF64; r.ttl_ms = 1000;
    memcpy(r.name, "node", 5); r.address_count = 1; r.addresses[0] = (PeerMemberAddress){{127,0,0,1}, 9000};
    r.hint_count = 1; r.total_domains = 1; r.hints[0] = (PeerMemberHint){0, 7}; return r;
}
static PeerMemberSource source(const PeerMemberRecord *r) { return (PeerMemberSource){r->peer, r->boot}; }
static PeerMemberEntry *find(Fixture *f, const PeerMemberRecord *r) {
    for (unsigned i = 0; i < f->book.capacity; ++i)
        if (f->entries[i].used && !peer_member_compare(&f->entries[i].record, r)) return &f->entries[i];
    return NULL;
}
static unsigned used(Fixture *f) {
    unsigned n = 0; for (unsigned i = 0; i < f->book.capacity; ++i) n += f->entries[i].used; return n;
}
static void owner(Fixture *f, PeerMemberRecord r, uint64_t now) {
    PeerMemberSource s = source(&r); OK(peer_members_merge(&f->book, &r, 1, &s, now));
}
static bool record_equal(const PeerMemberRecord *a, const PeerMemberRecord *b) {
    uint8_t x[512], y[512]; OK(peer_member_write(a, x, sizeof x)); OK(peer_member_write(b, y, sizeof y));
    return !memcmp(x, y, sizeof x);
}
static void record_codec(void) {
    PeerMemberRecord r = record(1, 2), out; uint8_t wire[513], round[512], before[513];
    r.revision = UINT64_C(0x0807060504030201); r.capabilities |= UINT64_C(1) << 63;
    r.hint_count = 32; r.total_domains = 256; r.address_count = 4;
    for (unsigned i = 0; i < 4; ++i) r.addresses[i] = (PeerMemberAddress){{127,0,0,1}, (uint16_t)(9000+i)};
    for (unsigned i = 0; i < 32; ++i) r.hints[i] = (PeerMemberHint){i, UINT64_MAX-i};
    memset(r.name, 'x', 31); r.name[31] = 0;
    memset(wire, 0xaa, sizeof wire); OK(peer_member_write(&r, wire, sizeof wire));
    CHECK(wire[512] == 0xaa && wire[32] == 1 && wire[39] == 8 && wire[49] == 4 && wire[50] == 32 && wire[51] == 31);
    CHECK(wire[88] == 0x28 && wire[89] == 0x23 && wire[120] == 0 && wire[121] == 1);
    OK(peer_member_read(wire, 512, &out)); CHECK(record_equal(&r, &out));
    OK(peer_member_write(&out, round, sizeof round)); CHECK(!memcmp(wire, round, 512));
    memset(&out, 0xa5, sizeof out); PeerMemberRecord old = out;
    for (size_t n = 0; n < 512; ++n) {
        CHECK(peer_member_read(wire, n, &out) == PEER_SIZE); CHECK(!memcmp(&out, &old, sizeof out));
    }
    CHECK(peer_member_read(wire, 513, &out) == PEER_SIZE);
    memcpy(before, wire, sizeof wire); CHECK(peer_member_write(&r, wire, 511) == PEER_SIZE);
    CHECK(!memcmp(before, wire, sizeof wire));
    r.revision = 0; CHECK(peer_member_write(&r, wire, sizeof wire) == PEER_INVALID && !memcmp(before, wire, sizeof wire));
}
static void malformed_record(void) {
    PeerMemberRecord r = record(1, 2), out = r; uint8_t wire[512], bad[512]; OK(peer_member_write(&r, wire, sizeof wire));
    const unsigned padding[] = {48,56,83,90,91,92,115,122,127,140,511};
    for (unsigned i = 0; i < sizeof padding/sizeof padding[0]; ++i) {
        memcpy(bad, wire, 512); bad[padding[i]] = 1;
        CHECK(peer_member_read(bad, 512, &out) == PEER_INVALID && record_equal(&r, &out));
    }
    const unsigned zeros[] = {1,17,32,40,49,51,84,132};
    for (unsigned i = 0; i < sizeof zeros/sizeof zeros[0]; ++i) {
        memcpy(bad, wire, 512); bad[zeros[i]] = 0;
        CHECK(peer_member_read(bad, 512, &out) == PEER_INVALID);
    }
    memcpy(bad, wire, 512); bad[88] = bad[89] = 0; CHECK(peer_member_read(bad, 512, &out) == PEER_INVALID);
    memcpy(bad, wire, 512); memset(bad+116, 0, 4); CHECK(peer_member_read(bad, 512, &out) == PEER_INVALID);
    r.addresses[0].ip[0] = 224; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
    r = record(1, 2); r.address_count = 2; r.addresses[1] = r.addresses[0]; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
    r = record(1, 2); r.hint_count = 2; r.total_domains = 2; r.hints[1] = r.hints[0]; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
    r = record(1, 2); r.ttl_ms = PEER_MEMBERS_TTL_MAX+1; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
    r = record(1, 2); r.name[0] = '-'; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
    r = record(1, 2); r.total_domains = 0; CHECK(peer_member_write(&r, wire, 512) == PEER_INVALID);
}
static PeerMembersHeader header(unsigned kind, uint64_t epoch, const PeerMemberRecord *r, unsigned count) {
    PeerMembersHeader h = {.kind = (uint8_t)kind, .epoch = epoch, .total = (uint16_t)count};
    h.count = (kind == PEER_MEMBERS_SUMMARY || kind == PEER_MEMBERS_REQUEST) ? 0 : (uint16_t)count;
    OK(peer_members_digest(r, (uint16_t)count, h.digest)); return h;
}
static void packets(void) {
    PeerMemberRecord r[7], out[7], previous[7]; for (unsigned i = 0; i < 7; ++i) r[i] = record(i+1, 2);
    PeerMembersHeader h = header(PEER_MEMBERS_DELTA, 9, r, 7), parsed, old;
    uint8_t wire[4096], bad[4096], digest[32]; size_t n = 0;
    OK(peer_members_write(&h, r, wire, sizeof wire, &n)); CHECK(n == 3648 && !memcmp(wire, "GGM1", 4));
    OK(peer_members_read(wire, n, &parsed, out, 7)); CHECK(parsed.epoch == 9 && parsed.count == 7);
    for (unsigned i = 0; i < 7; ++i) CHECK(record_equal(&r[i], &out[i]));
    r[0].ttl_ms = 1; OK(peer_members_digest(r, 7, digest)); CHECK(!memcmp(digest, h.digest, 32));
    r[0].revision++; OK(peer_members_digest(r, 7, digest)); CHECK(memcmp(digest, h.digest, 32));
    memcpy(previous, out, sizeof out); old = parsed;
    for (size_t size = 0; size < n; ++size) {
        CHECK(peer_members_read(wire, size, &parsed, out, 7) != PEER_OK);
        CHECK(!memcmp(previous, out, sizeof out) && !memcmp(&old, &parsed, sizeof old));
    }
    CHECK(peer_members_read(wire, n+1, &parsed, out, 7) == PEER_SIZE);
    CHECK(peer_members_read(wire, n, &parsed, out, 6) == PEER_SIZE);
    memcpy(bad, wire, n); bad[32] ^= 1; CHECK(peer_members_read(bad, n, &parsed, out, 7) == PEER_AUTH);
    memcpy(bad, wire, n); bad[20] = 1; CHECK(peer_members_read(bad, n, &parsed, out, 7) == PEER_INVALID);
    memcpy(bad, wire, n); bad[5] = 2; CHECK(peer_members_read(bad, n, &parsed, out, 7) == PEER_VERSION);
    CHECK(!memcmp(previous, out, sizeof out) && !memcmp(&old, &parsed, sizeof old));
    h.count = 8; CHECK(peer_members_write(&h, r, bad, sizeof bad, &n) == PEER_INVALID);
    h = header(PEER_MEMBERS_SELF, 10, r, 1); OK(peer_members_write(&h, r, wire, sizeof wire, &n));
    OK(peer_members_read(wire, n, &parsed, out, 1)); CHECK(n == 576);
    h = header(PEER_MEMBERS_SUMMARY, 11, NULL, 0); OK(peer_members_write(&h, NULL, wire, 64, &n));
    OK(peer_members_read(wire, n, &parsed, NULL, 0)); CHECK(n == 64);
    r[1] = r[0]; CHECK(peer_members_digest(r, 2, digest) == PEER_SEQUENCE);
    /* Independent Python hashlib vectors of canonical bytes, TTL zeroed. */
    static const uint8_t one_digest[32] = {
        0x9f,0xb4,0xe5,0x41,0x5c,0x36,0x84,0xbb,0x62,0x60,0xfe,0x12,0xa8,0x37,0x12,0x6d,
        0xf1,0x50,0xf2,0x8e,0xdd,0x7b,0x1c,0xb3,0xd8,0xbc,0x0a,0x54,0x59,0xf2,0x49,0xcc};
    static const uint8_t empty_digest[32] = {
        0xa7,0x04,0x1a,0x98,0x42,0x07,0xb0,0x4d,0x98,0x98,0xd2,0x2b,0x10,0x76,0x09,0xf5,
        0x83,0x16,0x69,0x12,0x08,0x3f,0x57,0x82,0xdb,0x77,0x63,0x5d,0xd7,0x85,0xbe,0x9c};
    r[0] = record(1,2); OK(peer_members_digest(r, 1, digest)); CHECK(!memcmp(digest, one_digest, 32));
    OK(peer_members_digest(NULL, 0, digest)); CHECK(!memcmp(digest, empty_digest, 32));
    r[1] = r[0]; CHECK(peer_members_digest(r, 2, digest) == PEER_SEQUENCE && !memcmp(digest, empty_digest, 32));
    h = header(PEER_MEMBERS_SELF, 10, r, 1); h.digest[0] ^= 1;
    memcpy(bad, wire, sizeof wire); size_t old_n = n;
    CHECK(peer_members_write(&h, r, wire, sizeof wire, &n) == PEER_AUTH && n == old_n && !memcmp(wire, bad, sizeof wire));
}
static void revision_and_proof(void) {
    Fixture f = fixture(4, 1000); PeerMemberRecord r = record(1, 2), poison = r; poison.revision = UINT64_MAX;
    poison.addresses[0].port = 9999; OK(peer_members_merge(&f.book, &poison, 1, NULL, 0));
    CHECK(!find(&f, &r)->verified); PeerMemberSource s = source(&r);
    CHECK(peer_members_pin(&f.book, &s, true, 0) == PEER_AUTH);
    owner(&f, r, 10); CHECK(find(&f, &r)->verified && find(&f, &r)->record.revision == 1);
    OK(peer_members_pin(&f.book, &s, true, 10)); uint64_t epoch = f.book.epoch;
    OK(peer_members_merge(&f.book, &poison, 1, NULL, 20)); CHECK(f.book.epoch == epoch && find(&f, &r)->record.revision == 1);
    PeerMemberSource wrong_boot = {r.peer, id(3)};
    OK(peer_members_merge(&f.book, &poison, 1, &wrong_boot, 21)); CHECK(f.book.epoch == epoch);
    PeerMemberRecord conflict = r; conflict.addresses[0].port++;
    CHECK(peer_members_merge(&f.book, &conflict, 1, &s, 22) == PEER_CONFLICT);
    CHECK(f.book.last_now == 21 && f.book.epoch == epoch && find(&f, &r)->connected);
    r.revision = 2; owner(&f, r, 30); CHECK(find(&f, &r)->expires == 1030);
    r.revision = 1; owner(&f, r, 40); CHECK(find(&f, &r)->record.revision == 2 && find(&f, &r)->expires == 1030);
    r.revision = 2; owner(&f, r, 50); CHECK(find(&f, &r)->expires == 1050);
    r.revision = UINT64_MAX; owner(&f, r, 60); owner(&f, r, 61);
    r.revision = 1; owner(&f, r, 70); CHECK(find(&f, &r)->record.revision == UINT64_MAX);
    destroy(&f);
}
static void atomic_capacity(void) {
    Fixture f = fixture(2, 1000); PeerMemberRecord r[3] = {record(1,1), record(2,1), record(3,1)};
    OK(peer_members_merge(&f.book, r, 1, NULL, 0));
    PeerMemberEntry before[2]; memcpy(before, f.entries, sizeof before); uint64_t epoch = f.book.epoch;
    CHECK(peer_members_merge(&f.book, r+1, 2, NULL, 1) == PEER_FULL);
    CHECK(!memcmp(before, f.entries, sizeof before) && f.book.epoch == epoch && f.book.last_now == 0);
    OK(peer_members_merge(&f.book, r+1, 1, NULL, 2)); owner(&f, r[2], 3);
    CHECK(!find(&f, &r[0]) && find(&f, &r[2])->verified); owner(&f, r[1], 4);
    PeerMemberSource s = source(&r[2]); OK(peer_members_pin(&f.book, &s, true, 4));
    PeerMemberSource a = source(&r[0]); CHECK(peer_members_merge(&f.book, r, 1, &a, 5) == PEER_FULL);
    /* A later conflict leaves all earlier entries unchanged. */
    PeerMemberRecord batch[2] = {r[1], r[2]}; batch[0].revision++; batch[1].addresses[0].port++;
    memcpy(before, f.entries, sizeof before); epoch = f.book.epoch;
    CHECK(peer_members_merge(&f.book, batch, 2, &s, 6) == PEER_CONFLICT);
    CHECK(!memcmp(before, f.entries, sizeof before) && f.book.epoch == epoch);
    destroy(&f);
    /* In this fixture the first update succeeds in scratch before the second
     * conflicts; both must roll back in the published table. */
    f = fixture(3, 1000); OK(peer_members_merge(&f.book, r, 2, NULL, 0));
    PeerMemberRecord update[2] = {r[0], r[1]}; update[0].revision++; update[1].addresses[0].port++;
    PeerMemberEntry all[3]; memcpy(all, f.entries, sizeof all);
    CHECK(peer_members_merge(&f.book, update, 2, NULL, 1) == PEER_CONFLICT && !memcmp(all, f.entries, sizeof all));
    destroy(&f);
}
static void expiry_and_pins(void) {
    Fixture f = fixture(3, 100); PeerMemberRecord r = record(1,1); r.ttl_ms = 1000;
    OK(peer_members_merge(&f.book, &r, 1, NULL, 0)); CHECK(find(&f, &r)->expires == 100);
    OK(peer_members_merge(&f.book, &r, 1, NULL, 99)); CHECK(find(&f, &r)->expires == 100);
    OK(peer_members_merge(&f.book, NULL, 0, NULL, 100)); CHECK(!used(&f));
    owner(&f, r, 100); PeerMemberSource s = source(&r); OK(peer_members_pin(&f.book, &s, true, 100));
    OK(peer_members_merge(&f.book, NULL, 0, NULL, 10000)); CHECK(find(&f, &r)->connected);
    PeerMemberRecord frozen[3]; PeerMembersSnapshot snap;
    OK(peer_members_snapshot(&f.book, 10000, frozen, 3, &snap)); CHECK(snap.count == 1 && frozen[0].ttl_ms == 100);
    OK(peer_members_pin(&f.book, &s, false, 10000)); OK(peer_members_leave(&f.book, &s, &s, 1, 10000));
    CHECK(find(&f, &r)->left); OK(peer_members_merge(&f.book, &r, 1, NULL, 10001)); CHECK(find(&f, &r)->left);
    OK(peer_members_merge(&f.book, NULL, 0, NULL, 10100)); CHECK(!used(&f));
    destroy(&f);
}
static void conflicts_and_leave(void) {
    Fixture f = fixture(4, 1000); PeerMemberRecord a = record(1,1), b = record(1,2), c = record(1,3);
    owner(&f, a, 0); PeerMemberSource sa = source(&a), sb = source(&b), sc = source(&c);
    OK(peer_members_pin(&f.book, &sa, true, 0));
    OK(peer_members_merge(&f.book, &b, 1, NULL, 1)); CHECK(!peer_members_conflict(&f.book, &a.peer, 1));
    owner(&f, c, 2); CHECK(!find(&f, &b) && find(&f, &a)->connected && find(&f, &c)->verified);
    CHECK(peer_members_conflict(&f.book, &a.peer, 2));
    CHECK(peer_members_merge(&f.book, &b, 1, &sb, 3) == PEER_FULL);
    CHECK(peer_members_leave(&f.book, &sb, &sa, 99, 3) == PEER_AUTH);
    CHECK(peer_members_leave(&f.book, &sa, &sa, 2, 3) == PEER_BUSY && find(&f, &a)->connected);
    PeerMemberRecord out = record(99,99); OK(peer_members_name(&f.book, "node", &out)); CHECK(record_equal(&a, &out));
    OK(peer_members_pin(&f.book, &sc, true, 3)); out = record(99,99); PeerMemberRecord before = out;
    CHECK(peer_members_name(&f.book, "node", &out) == PEER_CONFLICT && record_equal(&out, &before));
    OK(peer_members_pin(&f.book, &sc, false, 4)); OK(peer_members_leave(&f.book, &sc, &sc, 5, 4));
    CHECK(!peer_members_conflict(&f.book, &a.peer, 4)); uint64_t expiry = find(&f, &c)->expires;
    OK(peer_members_leave(&f.book, &sc, &sc, 5, 10)); CHECK(find(&f, &c)->expires == expiry);
    CHECK(peer_members_leave(&f.book, &sc, &sc, 4, 10) == PEER_STALE);
    c.revision = UINT64_MAX; OK(peer_members_merge(&f.book, &c, 1, NULL, 11)); CHECK(find(&f, &c)->left);
    c.revision = 5; owner(&f, c, 12); CHECK(find(&f, &c)->left);
    c.revision = 6; owner(&f, c, 13); CHECK(!find(&f, &c)->left && !find(&f, &c)->connected);
    CHECK(peer_members_conflict(&f.book, &a.peer, 13));
    CHECK(peer_members_name(&f.book, "absent", &out) == PEER_UNKNOWN_ROUTE);
    CHECK(peer_members_name(&f.book, "", &out) == PEER_INVALID);
    destroy(&f);
    /* Names also conflict across different PeerIDs, independent of boot tests. */
    f = fixture(2, 1000); b = record(2,1); owner(&f, a, 0); owner(&f, b, 0); sb = source(&b);
    OK(peer_members_pin(&f.book, &sa, true, 0)); OK(peer_members_pin(&f.book, &sb, true, 0));
    CHECK(peer_members_name(&f.book, "node", &out) == PEER_CONFLICT); destroy(&f);
}
static void snapshots(void) {
    Fixture f = fixture(12, 1000); PeerMemberRecord frozen[12], out[7], too_small[2], before[2];
    for (unsigned i = 10; i; --i) { PeerMemberRecord r = record(i, 1); OK(peer_members_merge(&f.book, &r, 1, NULL, 0)); }
    PeerMembersSnapshot snap, old; memset(&snap, 0xa5, sizeof snap); old = snap;
    memset(too_small, 0x5a, sizeof too_small); memcpy(before, too_small, sizeof before); uint64_t epoch = f.book.epoch;
    CHECK(peer_members_snapshot(&f.book, 10, too_small, 2, &snap) == PEER_SIZE);
    CHECK(!memcmp(too_small, before, sizeof before) && !memcmp(&snap, &old, sizeof old) && f.book.epoch == epoch);
    OK(peer_members_snapshot(&f.book, 10, frozen, 12, &snap)); CHECK(snap.count == 10 && frozen[0].peer.bytes[1] == 1);
    CHECK(frozen[9].peer.bytes[1] == 10 && frozen[0].ttl_ms == 990);
    uint8_t wire[4096]; size_t n = 0; PeerMembersHeader h;
    OK(peer_members_page(&snap, 0, 20, wire, sizeof wire, &n));
    OK(peer_members_read(wire, n, &h, out, 7)); CHECK(h.count == 7 && h.first == 0 && out[0].ttl_ms == 980);
    OK(peer_members_page(&snap, 7, 30, wire, sizeof wire, &n));
    OK(peer_members_read(wire, n, &h, out, 7)); CHECK(h.count == 3 && h.first == 7);
    OK(peer_members_page(&snap, 0, 31, wire, 576, &n)); CHECK(n == 576);
    CHECK(peer_members_page(&snap, 0, 31, wire, 575, &n) == PEER_SIZE);
    CHECK(peer_members_page(&snap, 10, 31, wire, sizeof wire, &n) == PEER_INVALID);
    CHECK(peer_members_page(&snap, 0, 9, wire, sizeof wire, &n) == PEER_STALE);
    CHECK(peer_members_page(&snap, 0, 1000, wire, sizeof wire, &n) == PEER_STALE);
    OK(peer_members_snapshot(&f.book, 1000, NULL, 0, &snap)); CHECK(snap.count == 0 && snap.epoch > epoch);
    OK(peer_members_page(&snap, 0, 100000, wire, 64, &n)); CHECK(n == 64);
    OK(peer_members_read(wire, n, &h, NULL, 0)); CHECK(!h.total && !h.count);
    destroy(&f);
}
static PeerMembersHeader page_header(const PeerMembersHeader *summary, unsigned first, unsigned count) {
    PeerMembersHeader h = *summary; h.kind = PEER_MEMBERS_PAGE_DATA; h.first = (uint16_t)first; h.count = (uint16_t)count; return h;
}
static void receiver(void) {
    Fixture f = fixture(12, 1000); PeerMemberRecord r[10], storage[12];
    for (unsigned i = 0; i < 10; ++i) r[i] = record(i+1, 1);
    PeerMembersHeader sum = header(PEER_MEMBERS_SUMMARY, 7, r, 10), a = page_header(&sum, 0, 7), b = page_header(&sum, 7, 3), request;
    PeerMembersReceiver rx; OK(peer_members_receiver_init(&rx, storage, 12));
    CHECK(peer_members_receive(&rx, &a, r, 0) == PEER_BUSY);
    OK(peer_members_begin(&rx, &sum, 0, 100)); CHECK(peer_members_begin(&rx, &sum, 1, 100) == PEER_BUSY);
    OK(peer_members_request(&rx, &request)); CHECK(request.first == 0 && request.kind == PEER_MEMBERS_REQUEST && !request.count);
    OK(peer_members_receive(&rx, &a, r, 10)); CHECK(!used(&f) && !rx.complete);
    CHECK(peer_members_commit(&rx, &f.book, NULL, 11) == PEER_BUSY);
    OK(peer_members_request(&rx, &request)); CHECK(request.first == 7);
    OK(peer_members_receive(&rx, &b, r+7, 20)); CHECK(rx.complete && !used(&f));
    PeerMemberSource s = source(&r[0]); OK(peer_members_commit(&rx, &f.book, &s, 30));
    CHECK(used(&f) == 10 && rx.last_epoch == 7 && !rx.active && find(&f, &r[0])->verified);
    CHECK(!find(&f, &r[1])->verified && find(&f, &r[0])->expires == 1000);
    sum.epoch = 6; CHECK(peer_members_begin(&rx, &sum, 30, 100) == PEER_STALE);
    sum.epoch = 7; sum.digest[0] ^= 1; CHECK(peer_members_begin(&rx, &sum, 30, 100) == PEER_CONFLICT); sum.digest[0] ^= 1;
    /* Repeating the same snapshot cannot extend relay TTL; owner may refresh. */
    OK(peer_members_begin(&rx, &sum, 30, 100)); OK(peer_members_receive(&rx, &a, r, 30));
    OK(peer_members_receive(&rx, &b, r+7, 30)); OK(peer_members_commit(&rx, &f.book, &s, 40));
    CHECK(find(&f, &r[0])->expires == 1030 && find(&f, &r[1])->expires == 1000);
    /* An explicit empty complete snapshot never deletes absent local entries. */
    sum = header(PEER_MEMBERS_SUMMARY, 8, NULL, 0); a = page_header(&sum, 0, 0);
    OK(peer_members_begin(&rx, &sum, 40, 100)); OK(peer_members_receive(&rx, &a, NULL, 40));
    OK(peer_members_commit(&rx, &f.book, NULL, 40)); CHECK(used(&f) == 10 && rx.last_epoch == 8);
    destroy(&f);
}
static void receiver_rejection(void) {
    Fixture f = fixture(2, 1000); PeerMemberRecord r[3] = {record(1,1), record(2,1), record(3,1)}, storage[3];
    PeerMembersReceiver rx; OK(peer_members_receiver_init(&rx, storage, 3));
    PeerMembersHeader sum = header(PEER_MEMBERS_SUMMARY, 3, r, 3), a = page_header(&sum, 0, 2), b = page_header(&sum, 2, 1);
    OK(peer_members_begin(&rx, &sum, 0, 100)); CHECK(peer_members_receive(&rx, &b, r+2, 1) == PEER_SEQUENCE && !rx.active);
    OK(peer_members_begin(&rx, &sum, 1, 100)); OK(peer_members_receive(&rx, &a, r, 2));
    CHECK(peer_members_receive(&rx, &a, r, 3) == PEER_SEQUENCE && !rx.active);
    OK(peer_members_begin(&rx, &sum, 3, 100)); OK(peer_members_receive(&rx, &a, r, 4));
    b.epoch++; CHECK(peer_members_receive(&rx, &b, r+2, 5) == PEER_SEQUENCE); b.epoch--;
    OK(peer_members_begin(&rx, &sum, 5, 100)); OK(peer_members_receive(&rx, &a, r, 6));
    b.digest[0] ^= 1; CHECK(peer_members_receive(&rx, &b, r+2, 7) == PEER_SEQUENCE); b.digest[0] ^= 1;
    OK(peer_members_begin(&rx, &sum, 7, 100)); OK(peer_members_receive(&rx, &a, r, 8));
    PeerMemberRecord tampered = r[2]; tampered.revision++;
    CHECK(peer_members_receive(&rx, &b, &tampered, 9) == PEER_AUTH && !rx.active);
    OK(peer_members_begin(&rx, &sum, 9, 10)); OK(peer_members_receive(&rx, &a, r, 10));
    CHECK(peer_members_receive(&rx, &b, r+2, 19) == PEER_TIMEOUT && !rx.active);
    OK(peer_members_begin(&rx, &sum, 19, 10)); OK(peer_members_receive(&rx, &a, r, 20));
    OK(peer_members_receive(&rx, &b, r+2, 21)); CHECK(peer_members_commit(&rx, &f.book, NULL, 29) == PEER_TIMEOUT);
    CHECK(!used(&f) && !rx.last_epoch);
    OK(peer_members_begin(&rx, &sum, 29, 100)); OK(peer_members_receive(&rx, &a, r, 30)); OK(peer_members_receive(&rx, &b, r+2, 31));
    CHECK(peer_members_commit(&rx, &f.book, NULL, 32) == PEER_FULL && !used(&f) && !rx.last_epoch && !rx.active);
    /* Retrying the same epoch after a quota failure remains possible. */
    OK(peer_members_begin(&rx, &sum, 32, 100)); CHECK(peer_members_receiver_expire(&rx, 132));
    sum.total = 4; CHECK(peer_members_begin(&rx, &sum, 132, 100) == PEER_SIZE); sum.total = 3;
    /* Cross-page key ordering and duplicate keys are checked on completion. */
    OK(peer_members_begin(&rx, &sum, 132, 100)); OK(peer_members_receive(&rx, &a, r, 133));
    CHECK(peer_members_receive(&rx, &b, r, 134) == PEER_SEQUENCE);
    /* TTL elapsed while assembling is not resurrected at commit. */
    r[0].ttl_ms = 1; r[1].ttl_ms = 2; r[2].ttl_ms = 3;
    sum = header(PEER_MEMBERS_SUMMARY, 4, r, 3); a = page_header(&sum, 0, 3);
    OK(peer_members_begin(&rx, &sum, 134, 100)); OK(peer_members_receive(&rx, &a, r, 135));
    OK(peer_members_commit(&rx, &f.book, NULL, 137)); CHECK(!used(&f) && rx.last_epoch == 4);
    destroy(&f);
    /* Receiver TTL cap applies before subtracting assembly time. A huge
     * advertised TTL cannot obtain a new full local TTL after a slow transfer. */
    f = fixture(2, 10); r[0].ttl_ms = 1000;
    sum = header(PEER_MEMBERS_SUMMARY, 5, r, 1); a = page_header(&sum, 0, 1);
    OK(peer_members_begin(&rx, &sum, 140, 100)); OK(peer_members_receive(&rx, &a, r, 145));
    OK(peer_members_commit(&rx, &f.book, NULL, 149)); CHECK(find(&f, &r[0])->expires == 150);
    sum.epoch = a.epoch = 6;
    OK(peer_members_begin(&rx, &sum, 150, 100)); OK(peer_members_receive(&rx, &a, r, 155));
    OK(peer_members_commit(&rx, &f.book, NULL, 160)); CHECK(!used(&f)); destroy(&f);
}
static void boundaries(void) {
    Fixture f = fixture(1, 100); PeerMemberRecord r = record(1,1); PeerMemberSource s = source(&r);
    CHECK(peer_members_merge(&f.book, &r, 1, &s, UINT64_MAX) == PEER_EXHAUSTED && !used(&f));
    f.book.epoch = UINT64_MAX; CHECK(peer_members_merge(&f.book, &r, 1, &s, 0) == PEER_EXHAUSTED && !used(&f));
    f.book.epoch = 1; owner(&f, r, 100);
    CHECK(peer_members_merge(&f.book, NULL, 0, NULL, 99) == PEER_STALE);
    CHECK(peer_members_pin(&f.book, &s, true, 99) == PEER_STALE);
    CHECK(peer_members_leave(&f.book, &s, &s, 1, 99) == PEER_STALE);
    f.book.epoch = UINT64_MAX; PeerMemberEntry before = f.entries[0];
    CHECK(peer_members_pin(&f.book, &s, true, 100) == PEER_EXHAUSTED && !memcmp(&before, f.entries, sizeof before));
    CHECK(peer_members_leave(&f.book, &s, &s, 2, 100) == PEER_EXHAUSTED && !memcmp(&before, f.entries, sizeof before));
    CHECK(peer_members_merge(&f.book, NULL, 0, NULL, 200) == PEER_EXHAUSTED && used(&f) == 1);
    PeerMembersSnapshot snap; PeerMemberRecord frozen;
    CHECK(peer_members_snapshot(&f.book, 200, &frozen, 1, &snap) == PEER_EXHAUSTED);
    PeerMembersReceiver rx; PeerMemberRecord storage; PeerMembersHeader sum = header(PEER_MEMBERS_SUMMARY, UINT64_MAX, &r, 1);
    OK(peer_members_receiver_init(&rx, &storage, 1)); CHECK(peer_members_begin(&rx, &sum, UINT64_MAX, 1) == PEER_EXHAUSTED);
    OK(peer_members_begin(&rx, &sum, 100, 10)); PeerMembersHeader page = page_header(&sum, 0, 1);
    CHECK(peer_members_receive(&rx, &page, &r, 99) == PEER_STALE && !rx.active);
    CHECK(peer_members_init(&f.book, f.entries, f.entries, 1, 100) == PEER_INVALID);
    destroy(&f);
}
static void full_capacity(void) {
    Fixture a = fixture(512, 1000), b = fixture(512, 1000);
    PeerMemberRecord *frozen = calloc(512, sizeof *frozen), *storage = calloc(512, sizeof *storage);
    CHECK(frozen && storage);
    for (unsigned i = 512; i; --i) { PeerMemberRecord r = record(i, 1); OK(peer_members_merge(&a.book, &r, 1, NULL, 0)); }
    PeerMemberRecord extra = record(513, 1); CHECK(peer_members_merge(&a.book, &extra, 1, NULL, 0) == PEER_FULL);
    PeerMembersSnapshot snap; OK(peer_members_snapshot(&a.book, 10, frozen, 512, &snap));
    PeerMembersHeader sum = header(PEER_MEMBERS_SUMMARY, snap.epoch, frozen, snap.count), h;
    PeerMembersReceiver rx; OK(peer_members_receiver_init(&rx, storage, 512)); OK(peer_members_begin(&rx, &sum, 10, 500));
    unsigned pages = 0; uint8_t wire[4096]; PeerMemberRecord batch[7];
    while (!rx.complete) {
        size_t n = 0; OK(peer_members_page(&snap, rx.received, 11+pages, wire, sizeof wire, &n));
        OK(peer_members_read(wire, n, &h, batch, 7)); OK(peer_members_receive(&rx, &h, batch, 11+pages)); ++pages;
    }
    CHECK(pages == 74 && !used(&b)); OK(peer_members_commit(&rx, &b.book, NULL, 100)); CHECK(used(&b) == 512);
    OK(peer_members_snapshot(&b.book, 100, storage, 512, &snap)); CHECK(!memcmp(sum.digest, snap.digest, 32));
    CHECK(storage[0].peer.bytes[1] == 1 && storage[511].peer.bytes[0] == 2 && storage[511].peer.bytes[1] == 0);
    free(frozen); free(storage); destroy(&a); destroy(&b);
}
int main(void) {
    record_codec(); malformed_record(); packets(); revision_and_proof(); atomic_capacity(); expiry_and_pins();
    conflicts_and_leave(); snapshots(); receiver(); receiver_rejection(); boundaries(); full_capacity();
    puts("peer membership core: 12 passed"); return 0;
}
