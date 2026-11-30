/* Canonical wire round trips, parser rollback and bounded multi-page assembly.
 * Also accepts concatenated little-endian u16-length-prefixed packets to drive
 * the receiver state machine. No socket or authenticated route is created. */
#include "../members.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    PeerMemberRecord record, old_record; memset(&record, 0xa5, sizeof record); old_record = record;
    uint8_t wire[PEER_FRAME_MAX];
    if (peer_member_read(data, size, &record) == PEER_OK) {
        assert(size == PEER_MEMBER_BYTES);
        assert(peer_member_write(&record, wire, sizeof wire) == PEER_OK);
        assert(!memcmp(data, wire, size));
    } else assert(!memcmp(&record, &old_record, sizeof record));

    PeerMembersHeader h, old_h; memset(&h, 0xa5, sizeof h); old_h = h;
    PeerMemberRecord records[PEER_MEMBERS_PAGE], before[PEER_MEMBERS_PAGE];
    memset(records, 0x5a, sizeof records); memcpy(before, records, sizeof before);
    if (peer_members_read(data, size, &h, records, PEER_MEMBERS_PAGE) == PEER_OK) {
        size_t written = 0;
        assert(peer_members_write(&h, records, wire, sizeof wire, &written) == PEER_OK);
        assert(written == size && !memcmp(wire, data, size));
    } else assert(!memcmp(records, before, sizeof records) && !memcmp(&h, &old_h, sizeof h));

    PeerMemberEntry entries[14], scratch[14], saved[14]; PeerMembers book;
    PeerMemberRecord storage[14]; PeerMembersReceiver rx;
    assert(peer_members_init(&book, entries, scratch, 14, 1000) == PEER_OK);
    assert(peer_members_receiver_init(&rx, storage, 14) == PEER_OK);
    uint64_t now = 0; size_t cursor = 0;
    while (size-cursor >= 2 && now < 64) {
        size_t n = data[cursor] | (size_t)data[cursor+1] << 8; cursor += 2;
        if (n > size-cursor) break;
        if (peer_members_read(data+cursor, n, &h, records, PEER_MEMBERS_PAGE) == PEER_OK) {
            if (h.kind == PEER_MEMBERS_SUMMARY) (void)peer_members_begin(&rx, &h, now, 50);
            else if (h.kind == PEER_MEMBERS_PAGE_DATA) (void)peer_members_receive(&rx, &h, records, now);
            else if (h.kind == PEER_MEMBERS_DELTA || h.kind == PEER_MEMBERS_SELF) {
                memcpy(saved, entries, sizeof saved); uint64_t epoch = book.epoch, last = book.last_now;
                PeerMemberSource owner = {records[0].peer, records[0].boot};
                const PeerMemberSource *source = h.kind == PEER_MEMBERS_SELF ? &owner : NULL;
                if (peer_members_merge(&book, records, h.count, source, now) != PEER_OK)
                    assert(!memcmp(saved, entries, sizeof saved) && epoch == book.epoch && last == book.last_now);
                else if (source) {
                    if (peer_members_pin(&book, source, true, now) == PEER_OK) {
                        assert(peer_members_leave(&book, source, source, records[0].revision, now) == PEER_BUSY);
                        assert(peer_members_pin(&book, source, false, now) == PEER_OK);
                        (void)peer_members_leave(&book, source, source, records[0].revision, now);
                    }
                }
            }
            if (rx.complete) {
                memcpy(saved, entries, sizeof saved); uint64_t epoch = book.epoch, last = book.last_now;
                if (peer_members_commit(&rx, &book, NULL, now) != PEER_OK)
                    assert(!memcmp(saved, entries, sizeof saved) && epoch == book.epoch && last == book.last_now);
            }
        }
        ++now; cursor += n;
    }
    return 0;
}
