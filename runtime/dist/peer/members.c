#include "members.h"
#include <string.h>

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (uint16_t)p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return r16(p) | (uint32_t)r16(p+2) << 16; }
static uint64_t r64(const uint8_t *p) { return r32(p) | (uint64_t)r32(p+4) << 32; }
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, (uint16_t)v); w16(p+2, (uint16_t)(v >> 16)); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p+4, (uint32_t)(v >> 32)); }
static bool zero(const uint8_t *p, size_t n) {
    uint8_t bits = 0; for (size_t i = 0; i < n; ++i) bits |= p[i]; return !bits;
}
static bool alnum_ascii(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}
static int name_length(const char name[32]) {
    for (int i = 0; i < 32; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!c) return i;
        if (!alnum_ascii(c) && (!i || (c != '_' && c != '-' && c != '.'))) return -1;
    }
    return -1;
}
static int address_compare(const PeerMemberAddress *a, const PeerMemberAddress *b) {
    int c = memcmp(a->ip, b->ip, 4);
    return c ? c : (a->port > b->port) - (a->port < b->port);
}
static bool record_valid(const PeerMemberRecord *r) {
    if (!r || !peer128_valid(&r->peer) || !peer128_valid(&r->boot) || !r->revision ||
        !(r->capabilities & PEER_CAP_IDENTITY) || !(r->capabilities & (PEER_CAP_REF48 | PEER_CAP_REF64)) ||
        !r->ttl_ms || r->ttl_ms > PEER_MEMBERS_TTL_MAX || name_length(r->name) < 0 ||
        !r->address_count || r->address_count > PEER_MEMBER_ADDRS || r->hint_count > PEER_MEMBER_HINTS ||
        r->total_domains < r->hint_count || r->total_domains > 256) return false;
    for (unsigned i = 0; i < r->address_count; ++i) {
        const PeerMemberAddress *a = &r->addresses[i];
        if (!a->port || !a->ip[0] || a->ip[0] >= 224 ||
            (i && address_compare(&r->addresses[i-1], a) >= 0)) return false;
    }
    for (unsigned i = 0; i < r->hint_count; ++i)
        if (!r->hints[i].boot || (i && r->hints[i-1].domain >= r->hints[i].domain)) return false;
    return true;
}
int peer_member_compare(const PeerMemberRecord *a, const PeerMemberRecord *b) {
    int c = peer128_compare(&a->peer, &b->peer);
    return c ? c : peer128_compare(&a->boot, &b->boot);
}
PeerResult peer_member_write(const PeerMemberRecord *r, uint8_t *out, size_t size) {
    if (!out || !record_valid(r)) return PEER_INVALID;
    if (size < PEER_MEMBER_BYTES) return PEER_SIZE;
    memset(out, 0, PEER_MEMBER_BYTES);
    memcpy(out, r->peer.bytes, 16); memcpy(out+16, r->boot.bytes, 16);
    w64(out+32, r->revision); w64(out+40, r->capabilities);
    out[49] = r->address_count; out[50] = r->hint_count;
    out[51] = (uint8_t)name_length(r->name); memcpy(out+52, r->name, out[51]);
    for (unsigned i = 0; i < r->address_count; ++i) {
        memcpy(out+84+i*8, r->addresses[i].ip, 4); w16(out+88+i*8, r->addresses[i].port);
    }
    w32(out+116, r->ttl_ms); w16(out+120, r->total_domains);
    for (unsigned i = 0; i < r->hint_count; ++i) {
        w32(out+128+i*12, r->hints[i].domain); w64(out+132+i*12, r->hints[i].boot);
    }
    return PEER_OK;
}
PeerResult peer_member_read(const uint8_t *in, size_t size, PeerMemberRecord *out) {
    if (!in || !out) return PEER_INVALID;
    if (size != PEER_MEMBER_BYTES) return PEER_SIZE;
    if (in[48] || !in[49] || in[49] > PEER_MEMBER_ADDRS || in[50] > PEER_MEMBER_HINTS || in[51] > 31 ||
        !zero(in+52+in[51], 32-in[51]) || !zero(in+122, 6) ||
        !zero(in+84+in[49]*8, (PEER_MEMBER_ADDRS-in[49])*8) ||
        !zero(in+128+in[50]*12, (PEER_MEMBER_HINTS-in[50])*12)) return PEER_INVALID;
    PeerMemberRecord r = {0};
    memcpy(r.peer.bytes, in, 16); memcpy(r.boot.bytes, in+16, 16);
    r.revision = r64(in+32); r.capabilities = r64(in+40);
    r.address_count = in[49]; r.hint_count = in[50]; memcpy(r.name, in+52, in[51]);
    if (name_length(r.name) != in[51]) return PEER_INVALID;
    for (unsigned i = 0; i < r.address_count; ++i) {
        if (!zero(in+90+i*8, 2)) return PEER_INVALID;
        memcpy(r.addresses[i].ip, in+84+i*8, 4); r.addresses[i].port = r16(in+88+i*8);
    }
    r.ttl_ms = r32(in+116); r.total_domains = r16(in+120);
    for (unsigned i = 0; i < r.hint_count; ++i) {
        r.hints[i].domain = r32(in+128+i*12); r.hints[i].boot = r64(in+132+i*12);
    }
    if (!record_valid(&r)) return PEER_INVALID;
    *out = r; return PEER_OK;
}
PeerResult peer_members_digest(const PeerMemberRecord *r, uint16_t count, uint8_t out[32]) {
    if (!out || (count && !r)) return PEER_INVALID;
    if (count > PEER_MEMBERS_MAX) return PEER_SIZE;
    Sha256 sha; sha256_init(&sha);
    static const uint8_t domain[] = "gogo-peer-members-v1";
    sha256_update(&sha, domain, sizeof domain-1);
    for (unsigned i = 0; i < count; ++i) {
        uint8_t wire[PEER_MEMBER_BYTES];
        PeerResult rc = peer_member_write(&r[i], wire, sizeof wire);
        if (rc != PEER_OK) return rc;
        if (i && peer_member_compare(&r[i-1], &r[i]) >= 0) return PEER_SEQUENCE;
        memset(wire+116, 0, 4); sha256_update(&sha, wire, sizeof wire);
    }
    sha256_final(&sha, out); return PEER_OK;
}
static bool header_valid(const PeerMembersHeader *h) {
    if (!h || !h->epoch || h->count > PEER_MEMBERS_PAGE || h->total > PEER_MEMBERS_MAX || h->first > h->total) return false;
    switch (h->kind) {
    case PEER_MEMBERS_SUMMARY: return !h->count && !h->first;
    case PEER_MEMBERS_REQUEST: return !h->count;
    case PEER_MEMBERS_PAGE_DATA:
        return (!h->total && !h->count && !h->first) || (h->count && h->first+h->count <= h->total);
    case PEER_MEMBERS_DELTA: return h->count && !h->first && h->total == h->count;
    case PEER_MEMBERS_SELF: return h->count == 1 && !h->first && h->total == 1;
    case PEER_MEMBERS_ACK: return !h->count && h->first == h->total;
    default: return false;
    }
}
static PeerResult packet_records(const PeerMembersHeader *h, const PeerMemberRecord *r) {
    if (!header_valid(h)) return PEER_INVALID;
    uint8_t digest[32]; PeerResult rc = peer_members_digest(r, h->count, digest);
    if (rc != PEER_OK) return rc;
    if ((h->kind == PEER_MEMBERS_DELTA || h->kind == PEER_MEMBERS_SELF) && memcmp(digest, h->digest, 32)) return PEER_AUTH;
    return PEER_OK;
}
PeerResult peer_members_write(const PeerMembersHeader *h, const PeerMemberRecord *r,
                              uint8_t *out, size_t capacity, size_t *written) {
    if (!out || !written) return PEER_INVALID;
    PeerResult rc = packet_records(h, r); if (rc != PEER_OK) return rc;
    size_t size = PEER_MEMBERS_HEADER+(size_t)h->count*PEER_MEMBER_BYTES;
    if (capacity < size) return PEER_SIZE;
    memset(out, 0, PEER_MEMBERS_HEADER); memcpy(out, "GGM1", 4);
    out[4] = h->kind; out[5] = 1; w16(out+6, h->count); w64(out+8, h->epoch);
    w16(out+16, h->first); w16(out+18, h->total); memcpy(out+32, h->digest, 32);
    for (unsigned i = 0; i < h->count; ++i)
        (void)peer_member_write(&r[i], out+PEER_MEMBERS_HEADER+i*PEER_MEMBER_BYTES, PEER_MEMBER_BYTES);
    *written = size; return PEER_OK;
}
PeerResult peer_members_read(const uint8_t *in, size_t size, PeerMembersHeader *out,
                             PeerMemberRecord *records, uint16_t capacity) {
    if (!in || !out) return PEER_INVALID;
    if (size < PEER_MEMBERS_HEADER) return PEER_SIZE;
    if (memcmp(in, "GGM1", 4) || in[5] != 1) return PEER_VERSION;
    if (!zero(in+20, 12)) return PEER_INVALID;
    PeerMembersHeader h = {0};
    h.kind = in[4]; h.count = r16(in+6); h.epoch = r64(in+8);
    h.first = r16(in+16); h.total = r16(in+18); memcpy(h.digest, in+32, 32);
    if (!header_valid(&h)) return PEER_INVALID;
    if (size != PEER_MEMBERS_HEADER+(size_t)h.count*PEER_MEMBER_BYTES || capacity < h.count) return PEER_SIZE;
    if (h.count && !records) return PEER_INVALID;
    PeerMemberRecord batch[PEER_MEMBERS_PAGE];
    for (unsigned i = 0; i < h.count; ++i) {
        PeerResult rc = peer_member_read(in+PEER_MEMBERS_HEADER+i*PEER_MEMBER_BYTES, PEER_MEMBER_BYTES, &batch[i]);
        if (rc != PEER_OK) return rc;
    }
    PeerResult rc = packet_records(&h, h.count ? batch : NULL); if (rc != PEER_OK) return rc;
    if (h.count) memcpy(records, batch, h.count*sizeof *records);
    *out = h; return PEER_OK;
}

static bool source_valid(const PeerMemberSource *s) { return s && peer128_valid(&s->peer) && peer128_valid(&s->boot); }
static bool source_matches(const PeerMemberSource *s, const PeerMemberRecord *r) {
    return s && peer128_equal(&s->peer, &r->peer) && peer128_equal(&s->boot, &r->boot);
}
static bool content_equal(const PeerMemberRecord *a, const PeerMemberRecord *b) {
    uint8_t x[PEER_MEMBER_BYTES], y[PEER_MEMBER_BYTES];
    (void)peer_member_write(a, x, sizeof x); (void)peer_member_write(b, y, sizeof y);
    memset(x+116, 0, 4); memset(y+116, 0, 4); return !memcmp(x, y, sizeof x);
}
static bool book_valid(const PeerMembers *b) {
    return b && b->entries && b->scratch && b->entries != b->scratch && b->epoch && b->capacity &&
        b->capacity <= PEER_MEMBERS_MAX && b->max_ttl_ms && b->max_ttl_ms <= PEER_MEMBERS_TTL_MAX;
}
PeerResult peer_members_init(PeerMembers *b, PeerMemberEntry *entries, PeerMemberEntry *scratch,
                             uint16_t capacity, uint32_t ttl) {
    if (!b || !entries || !scratch || entries == scratch || !capacity || capacity > PEER_MEMBERS_MAX ||
        !ttl || ttl > PEER_MEMBERS_TTL_MAX) return PEER_INVALID;
    memset(entries, 0, capacity*sizeof *entries); memset(scratch, 0, capacity*sizeof *scratch);
    *b = (PeerMembers){.entries = entries, .scratch = scratch, .epoch = 1, .max_ttl_ms = ttl, .capacity = capacity};
    return PEER_OK;
}
static PeerResult publish(PeerMembers *b, bool changed, uint64_t now) {
    if (changed) {
        if (b->epoch == UINT64_MAX) return PEER_EXHAUSTED;
        memcpy(b->entries, b->scratch, b->capacity*sizeof *b->entries); ++b->epoch;
    }
    b->last_now = now; return PEER_OK;
}
static void prepare(PeerMembers *b, uint64_t now, bool *changed) {
    memcpy(b->scratch, b->entries, b->capacity*sizeof *b->entries);
    for (unsigned i = 0; i < b->capacity; ++i) {
        PeerMemberEntry *e = &b->scratch[i];
        if (e->used && !e->connected && e->expires <= now) { memset(e, 0, sizeof *e); *changed = true; }
    }
}
static PeerResult merge_one(PeerMembers *b, const PeerMemberRecord *r, bool owner, uint64_t now, bool *changed) {
    int exact = -1, free_slot = -1, victim = -1, same_victim = -1; unsigned same = 0;
    for (unsigned i = 0; i < b->capacity; ++i) {
        PeerMemberEntry *e = &b->scratch[i];
        if (!e->used) { if (free_slot < 0) free_slot = (int)i; continue; }
        bool same_peer = peer128_equal(&e->record.peer, &r->peer);
        if (same_peer) { ++same; if (peer128_equal(&e->record.boot, &r->boot)) exact = (int)i; }
        if (!e->connected && !e->verified) {
            if (victim < 0 || e->expires < b->scratch[victim].expires) victim = (int)i;
            if (same_peer && (same_victim < 0 || e->expires < b->scratch[same_victim].expires)) same_victim = (int)i;
        }
    }
    PeerMemberEntry *e;
    if (exact >= 0) {
        e = &b->scratch[exact];
        if (e->verified && !owner) return PEER_OK;
        if ((!owner || e->verified) && r->revision < e->record.revision) return PEER_OK;
        if (e->left && r->revision <= e->record.revision) return PEER_OK;
        if ((!owner || e->verified) && r->revision == e->record.revision) {
            if (!content_equal(r, &e->record)) return PEER_CONFLICT;
            if (!owner) return PEER_OK;
        }
    } else {
        int slot = same >= 2 ? (owner ? same_victim : -1) : free_slot;
        if (slot < 0 && same < 2 && owner) slot = victim;
        if (slot < 0) return PEER_FULL;
        e = &b->scratch[slot]; memset(e, 0, sizeof *e);
    }
    uint32_t ttl = r->ttl_ms < b->max_ttl_ms ? r->ttl_ms : b->max_ttl_ms;
    if (now > UINT64_MAX-ttl) return PEER_EXHAUSTED;
    uint64_t expires = now+ttl;
    bool different = !e->used || e->verified != owner || e->left || e->expires != expires ||
        e->record.ttl_ms != ttl || !content_equal(r, &e->record);
    /* Canonicalize unused fields/padding before storing caller data. */
    uint8_t wire[PEER_MEMBER_BYTES]; (void)peer_member_write(r, wire, sizeof wire);
    (void)peer_member_read(wire, sizeof wire, &e->record); e->record.ttl_ms = ttl;
    e->used = true; e->verified = owner; e->left = false; e->expires = expires;
    *changed |= different; return PEER_OK;
}
PeerResult peer_members_merge(PeerMembers *b, const PeerMemberRecord *records, uint16_t count,
                              const PeerMemberSource *source, uint64_t now) {
    if (!book_valid(b) || (source && !source_valid(source))) return PEER_INVALID;
    if (now < b->last_now) return PEER_STALE;
    uint8_t digest[32]; PeerResult rc = peer_members_digest(records, count, digest);
    if (rc != PEER_OK) return rc;
    bool changed = false; prepare(b, now, &changed);
    for (unsigned i = 0; i < count; ++i) {
        rc = merge_one(b, &records[i], source_matches(source, &records[i]), now, &changed);
        if (rc != PEER_OK) return rc;
    }
    return publish(b, changed, now);
}
static PeerMemberEntry *find_entry(PeerMembers *b, const PeerMemberSource *s) {
    for (unsigned i = 0; i < b->capacity; ++i)
        if (b->scratch[i].used && source_matches(s, &b->scratch[i].record)) return &b->scratch[i];
    return NULL;
}
PeerResult peer_members_pin(PeerMembers *b, const PeerMemberSource *s, bool connected, uint64_t now) {
    if (!book_valid(b) || !source_valid(s)) return PEER_INVALID;
    if (now < b->last_now) return PEER_STALE;
    bool changed = false; prepare(b, now, &changed);
    PeerMemberEntry *e = find_entry(b, s);
    if (!e) return PEER_UNKNOWN_ROUTE;
    if (!e->verified || e->left) return PEER_AUTH;
    changed |= e->connected != connected; e->connected = connected;
    return publish(b, changed, now);
}
PeerResult peer_members_leave(PeerMembers *b, const PeerMemberSource *source,
                              const PeerMemberSource *target, uint64_t revision, uint64_t now) {
    if (!book_valid(b) || !source_valid(source) || !source_valid(target) || !revision) return PEER_INVALID;
    if (!peer128_equal(&source->peer, &target->peer) || !peer128_equal(&source->boot, &target->boot)) return PEER_AUTH;
    if (now < b->last_now) return PEER_STALE;
    /* Preserve the exact just-unpinned entry even if its metadata TTL already
     * elapsed while connected; an owner's LEAVE must still leave a tombstone. */
    bool changed = false; memcpy(b->scratch, b->entries, b->capacity*sizeof *b->entries);
    PeerMemberEntry *e = find_entry(b, target);
    if (!e) return PEER_UNKNOWN_ROUTE;
    if (e->connected) return PEER_BUSY;
    if (e->verified && revision < e->record.revision) return PEER_STALE;
    if (e->left && revision == e->record.revision) return publish(b, changed, now);
    if (now > UINT64_MAX-b->max_ttl_ms) return PEER_EXHAUSTED;
    e->verified = true; e->left = true; e->record.revision = revision; e->expires = now+b->max_ttl_ms;
    return publish(b, true, now);
}
PeerResult peer_members_name(const PeerMembers *b, const char *name, PeerMemberRecord *out) {
    if (!book_valid(b) || !name || !name[0] || !out) return PEER_INVALID;
    const PeerMemberRecord *found = NULL;
    for (unsigned i = 0; i < b->capacity; ++i) {
        const PeerMemberEntry *e = &b->entries[i];
        if (e->used && e->verified && e->connected && !e->left && !strcmp(e->record.name, name)) {
            if (found) return PEER_CONFLICT;
            found = &e->record;
        }
    }
    if (!found) return PEER_UNKNOWN_ROUTE;
    *out = *found; return PEER_OK;
}
bool peer_members_conflict(const PeerMembers *b, const Peer128 *peer, uint64_t now) {
    if (!book_valid(b) || !peer128_valid(peer)) return false;
    unsigned count = 0;
    for (unsigned i = 0; i < b->capacity; ++i) {
        const PeerMemberEntry *e = &b->entries[i];
        if (e->used && e->verified && !e->left && (e->connected || e->expires > now) &&
            peer128_equal(&e->record.peer, peer) && ++count > 1) return true;
    }
    return false;
}

static void swap_records(PeerMemberRecord *a, PeerMemberRecord *b) {
    PeerMemberRecord tmp = *a; *a = *b; *b = tmp;
}
static void sift(PeerMemberRecord *r, unsigned root, unsigned count) {
    while (root*2+1 < count) {
        unsigned child = root*2+1;
        if (child+1 < count && peer_member_compare(&r[child], &r[child+1]) < 0) ++child;
        if (peer_member_compare(&r[root], &r[child]) >= 0) break;
        swap_records(&r[root], &r[child]); root = child;
    }
}
static void sort_records(PeerMemberRecord *r, unsigned count) {
    for (unsigned i = count/2; i; --i) sift(r, i-1, count);
    for (unsigned i = count; i > 1; --i) { swap_records(&r[0], &r[i-1]); sift(r, 0, i-1); }
}
static bool visible(const PeerMemberEntry *e, uint64_t now) {
    return e->used && !e->left && (e->connected || e->expires > now);
}
PeerResult peer_members_snapshot(PeerMembers *b, uint64_t now, PeerMemberRecord *records,
                                 uint16_t capacity, PeerMembersSnapshot *out) {
    if (!book_valid(b) || !out || (capacity && !records)) return PEER_INVALID;
    if (now < b->last_now) return PEER_STALE;
    uint16_t count = 0;
    for (unsigned i = 0; i < b->capacity; ++i) if (visible(&b->entries[i], now)) ++count;
    if (count > capacity) return PEER_SIZE;
    PeerResult rc = peer_members_merge(b, NULL, 0, NULL, now); if (rc != PEER_OK) return rc;
    PeerMembersSnapshot s = {.records = records, .epoch = b->epoch, .captured = now, .count = count,
                             .min_ttl = PEER_MEMBERS_TTL_MAX};
    unsigned at = 0;
    for (unsigned i = 0; i < b->capacity; ++i) {
        const PeerMemberEntry *e = &b->entries[i];
        if (!visible(e, now)) continue;
        records[at] = e->record;
        records[at].ttl_ms = e->connected ? e->record.ttl_ms : (uint32_t)(e->expires-now);
        if (records[at].ttl_ms < s.min_ttl) s.min_ttl = records[at].ttl_ms;
        ++at;
    }
    sort_records(records, count);
    (void)peer_members_digest(records, count, s.digest); *out = s; return PEER_OK;
}
PeerResult peer_members_page(const PeerMembersSnapshot *s, uint16_t first, uint64_t now,
                             uint8_t *out, size_t capacity, size_t *written) {
    if (!s || !out || !written || !s->epoch || s->count > PEER_MEMBERS_MAX || (s->count && !s->records) ||
        (s->count ? first >= s->count : first != 0)) return PEER_INVALID;
    if (now < s->captured) return PEER_STALE;
    uint64_t age = now-s->captured;
    if (s->count && age >= s->min_ttl) return PEER_STALE;
    if (capacity < PEER_MEMBERS_HEADER || (s->count && capacity-PEER_MEMBERS_HEADER < PEER_MEMBER_BYTES)) return PEER_SIZE;
    size_t room = (capacity-PEER_MEMBERS_HEADER)/PEER_MEMBER_BYTES;
    if (room > PEER_MEMBERS_PAGE) room = PEER_MEMBERS_PAGE;
    uint16_t count = (uint16_t)(s->count-first);
    if (count > room) count = (uint16_t)room;
    PeerMemberRecord batch[PEER_MEMBERS_PAGE];
    for (unsigned i = 0; i < count; ++i) {
        batch[i] = s->records[first+i]; batch[i].ttl_ms -= (uint32_t)age;
    }
    PeerMembersHeader h = {.epoch = s->epoch, .first = first, .total = s->count,
                           .count = count, .kind = PEER_MEMBERS_PAGE_DATA};
    memcpy(h.digest, s->digest, 32); return peer_members_write(&h, count ? batch : NULL, out, capacity, written);
}
PeerResult peer_members_receiver_init(PeerMembersReceiver *rx, PeerMemberRecord *records, uint16_t capacity) {
    if (!rx || !records || !capacity || capacity > PEER_MEMBERS_MAX) return PEER_INVALID;
    *rx = (PeerMembersReceiver){.records = records, .capacity = capacity}; return PEER_OK;
}
static bool receiver_valid(const PeerMembersReceiver *rx) {
    return rx && rx->records && rx->capacity && rx->capacity <= PEER_MEMBERS_MAX;
}
void peer_members_discard(PeerMembersReceiver *rx) {
    if (rx) { rx->active = false; rx->complete = false; rx->received = 0; }
}
bool peer_members_receiver_expire(PeerMembersReceiver *rx, uint64_t now) {
    if (rx && now >= rx->last_now) rx->last_now = now;
    if (rx && rx->active && now >= rx->deadline) { peer_members_discard(rx); return true; }
    return false;
}
PeerResult peer_members_begin(PeerMembersReceiver *rx, const PeerMembersHeader *h,
                              uint64_t now, uint32_t timeout) {
    if (!receiver_valid(rx) || !header_valid(h) || h->kind != PEER_MEMBERS_SUMMARY ||
        !timeout || timeout > PEER_MEMBERS_TIMEOUT_MAX) return PEER_INVALID;
    if (now < rx->last_now || h->epoch < rx->last_epoch) return PEER_STALE;
    if (h->epoch == rx->last_epoch && memcmp(h->digest, rx->last_digest, 32)) return PEER_CONFLICT;
    if (h->total > rx->capacity) return PEER_SIZE;
    if (now > UINT64_MAX-timeout) return PEER_EXHAUSTED;
    (void)peer_members_receiver_expire(rx, now);
    if (rx->active) return PEER_BUSY;
    rx->summary = *h; rx->started = rx->last_now = now; rx->deadline = now+timeout;
    rx->received = 0; rx->active = true; rx->complete = false; return PEER_OK;
}
PeerResult peer_members_request(const PeerMembersReceiver *rx, PeerMembersHeader *out) {
    if (!receiver_valid(rx) || !out) return PEER_INVALID;
    if (!rx->active || rx->complete) return PEER_BUSY;
    *out = rx->summary; out->kind = PEER_MEMBERS_REQUEST; out->first = rx->received; return PEER_OK;
}
static PeerResult receiver_time(PeerMembersReceiver *rx, uint64_t now) {
    if (!receiver_valid(rx)) return PEER_INVALID;
    if (!rx->active) return PEER_BUSY;
    if (now < rx->last_now) { peer_members_discard(rx); return PEER_STALE; }
    if (peer_members_receiver_expire(rx, now)) return PEER_TIMEOUT;
    rx->last_now = now; return PEER_OK;
}
PeerResult peer_members_receive(PeerMembersReceiver *rx, const PeerMembersHeader *h,
                                const PeerMemberRecord *records, uint64_t now) {
    PeerResult rc = receiver_time(rx, now); if (rc != PEER_OK) return rc;
    rc = packet_records(h, records);
    if (rc != PEER_OK) { peer_members_discard(rx); return rc; }
    if (rx->complete || h->kind != PEER_MEMBERS_PAGE_DATA || h->epoch != rx->summary.epoch ||
        h->total != rx->summary.total || h->first != rx->received || memcmp(h->digest, rx->summary.digest, 32)) {
        peer_members_discard(rx); return PEER_SEQUENCE;
    }
    if (h->count) memcpy(rx->records+rx->received, records, h->count*sizeof *records);
    rx->received = (uint16_t)(rx->received+h->count);
    if (rx->received == rx->summary.total) {
        uint8_t digest[32]; rc = peer_members_digest(rx->records, rx->received, digest);
        if (rc == PEER_OK && memcmp(digest, rx->summary.digest, 32)) rc = PEER_AUTH;
        if (rc != PEER_OK) { peer_members_discard(rx); return rc; }
        rx->complete = true;
    }
    return PEER_OK;
}
PeerResult peer_members_commit(PeerMembersReceiver *rx, PeerMembers *b, const PeerMemberSource *source, uint64_t now) {
    PeerResult rc = receiver_time(rx, now); if (rc != PEER_OK) return rc;
    if (!rx->complete) return PEER_BUSY;
    if (!book_valid(b)) { peer_members_discard(rx); return PEER_INVALID; }
    uint64_t age = now-rx->started; uint16_t count = 0;
    for (unsigned i = 0; i < rx->received; ++i) {
        uint32_t ttl = rx->records[i].ttl_ms < b->max_ttl_ms ? rx->records[i].ttl_ms : b->max_ttl_ms;
        if (ttl <= age) continue;
        PeerMemberRecord r = rx->records[i]; r.ttl_ms = ttl-(uint32_t)age; rx->records[count++] = r;
    }
    rc = peer_members_merge(b, rx->records, count, source, now);
    if (rc == PEER_OK) { rx->last_epoch = rx->summary.epoch; memcpy(rx->last_digest, rx->summary.digest, 32); }
    peer_members_discard(rx); return rc;
}
