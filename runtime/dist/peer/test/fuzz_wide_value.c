#include "wide_value_fixture.h"

static ValueImage image;
static void image_free(void) { free(image.data); }
int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc; (void)argv; image = value_image(); CHECK(!atexit(image_free)); return 0;
}
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > PEER_FRAME_MAX) return 0;
    for (unsigned mode = 0; mode < 2; mode++) {
        WideValueFixture f; wv_init(&f, image, 2);
        ValueFixture *v = &f.value; v->codec.ref_bits = mode ? 48 : 64;
        uint64_t serial = size && (data[0] & 1) ? (mode ? PEER_REF48_MAX : UINT64_MAX) : 0;
        uint32_t max = v->actor[1]->max_words;
        if (size && data[size-1] == 0xbe) va_set_limit(&v->g->vm, v->g->vm.va.used);
        if (size && data[size-1] == 0xef) v->actor[1]->max_words = v->actor[1]->mem_words;
        PeerResult result = peer_value_receive(&v->codec, v->actor[1], data, (uint32_t)size, serial);
        va_set_limit(&v->g->vm, 0); v->actor[1]->max_words = max; wv_idle(&f);
        CHECK(v->g->vm.next_ref == 1);
        if (result == PEER_OK) {
            CHECK(f.commits == 1 && f.admitted == f.checks);
            term value;
            if (serial) CHECK(msg_take_reply(&v->g->vm, v->actor[1], serial, &value) == 1);
            else CHECK(msg_receive(&v->g->vm, v->actor[1], &value));
            heap_gc_tight(&v->g->vm, v->actor[1], 0, &value, 1);
            uint8_t first[4096], second[4096]; uint32_t n = wv_encode(&f, value, first);
            value = wv_receive(&f, first, n);
            heap_gc_tight(&v->g->vm, v->actor[1], 0, &value, 1);
            CHECK(wv_encode(&f, value, second) == n && !memcmp(first, second, n));
        } else {
            CHECK(!v->actor[1]->mbox_head && !f.commits && !f.admitted && !(v->actor[1]->flags & AF_EXIT_PENDING));
        }
        wv_finish(&f);
    }
    return 0;
}
