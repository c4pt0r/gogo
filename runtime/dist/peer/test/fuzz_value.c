#include "value_fixture.h"

static ValueImage image;
static void image_free(void) { free(image.data); }
int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc; (void)argv; image = value_image(); CHECK(!atexit(image_free)); return 0;
}
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > PEER_FRAME_MAX) return 0;
    ValueFixture f; value_fixture(&f, image, 2);
    uint64_t serial = size && (data[0] & 1) ? 42 : 0;
    PeerResult result = peer_value_receive(&f.codec, f.actor[1], data, (uint32_t)size, serial);
    CHECK(!f.registry.transaction);
    if (result == PEER_OK) {
        term value;
        if (serial) CHECK(msg_take_reply(&f.g->vm, f.actor[1], serial, &value) == 1);
        else CHECK(msg_receive(&f.g->vm, f.actor[1], &value));
        heap_gc_tight(&f.g->vm, f.actor[1], 0, &value, 1);
        uint8_t first[4096], second[4096]; uint32_t n, m;
        CHECK(peer_value_encode(&f.codec, f.actor[1], value, first, sizeof first, &n) == PEER_OK);
        CHECK(peer_value_receive(&f.codec, f.actor[1], first, n, 0) == PEER_OK);
        CHECK(msg_receive(&f.g->vm, f.actor[1], &value));
        CHECK(peer_value_encode(&f.codec, f.actor[1], value, second, sizeof second, &m) == PEER_OK);
        CHECK(n == m && !memcmp(first, second, n));
    } else {
        CHECK(f.actor[1]->mbox_head == NULL && !f.registry.origin_count && f.registry.next_export == 1);
        for (unsigned i = 0; i < 8; i++) CHECK(!f.proxies[i].active && f.proxies[i].generation == 1 && !f.exports[i].local);
    }
    value_finish(&f); return 0;
}
