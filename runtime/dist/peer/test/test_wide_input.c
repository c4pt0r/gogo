#include "value_fixture.h"
#include "../../../vm/wide.h"
#include "../../../input/input_int.h"

typedef struct MicFixture { ValueFixture value; uint64_t now; uint32_t available, opens, closes; } MicFixture;
static uint64_t now(void *ctx) { return ((MicFixture *)ctx)->now; }
static int mic_open(void *ctx, uint32_t rate, uint8_t gain) {
    MicFixture *f = ctx; CHECK(rate == 8000 && !gain); f->opens++; return 0;
}
static void mic_close(void *ctx) { ((MicFixture *)ctx)->closes++; }
static int mic_read(void *ctx, uint8_t *out, uint32_t cap, uint32_t *lost) {
    MicFixture *f = ctx; CHECK(!*lost);
    uint32_t n = f->available < cap ? f->available : cap;
    memset(out, 0x42, n); f->available -= n; return (int)n;
}
static void microphone(bool wide) {
    MicFixture f = {0}; value_init(&f.value); f.value.g->uh.now_ms = now; Vm *vm = &f.value.g->vm;
    if (wide) {
        uint8_t domain[44] = {0}; domain[0] = 1; domain[16] = 2; domain[36] = 3;
        CHECK(wide_vm_init(vm, domain) == GOGO_OK);
    }
    InputState input; input_install(vm, &input);
    MicHal hal = { .ctx = &f, .open = mic_open, .read = mic_read, .close = mic_close };
    const PortDriver driver = INPUT_MIC_DRIVER(&hal);
    Actor *a = actor_new(vm, 256); CHECK(a);
    /* 27 ms at 8 kHz => 432 bytes/108 words. The compact Chunk fits
     * 128-word admission headroom, but the wide From requires 192. */
    const int32_t config[] = {8000, 27, 0}; a->max_words = 256+108+128;
    term pid = port_open_with(vm, a, &driver, config, 3);
    if (wide) {
        CHECK(pid == T_NIL && !input.au.mic && !input.au.buf && f.closes == 1);
        CHECK(!actor_charged_words(a) && !a->mbox_head && !actor_port_owns(a));
        a->max_words += 64; pid = port_open_with(vm, a, &driver, config, 3);
    }
    CHECK(term_is_pid(pid) && pid != T_ZEROPID);
    const Port *p = input.au.mic; CHECK(p && p->id == pid && p->room_64w == (wide ? 3 : 2));
    uint8_t id[52]; if (wide) CHECK(wide_port_address(vm, p, id));
    f.available = 432; f.now = 27; port_drain(vm, f.now);
    const Msg *m = a->mbox_head; CHECK(m && !m->next && m->data[1] == TYPE_CHUNK && !f.available);
    if (wide) {
        const uint32_t *from = m->data+term_ref_off(m->data[2]);
        CHECK(hdr_kind(from[0]) == K_PORT_PID && wide_body(from) && !memcmp(wide_body(from), id, 52));
    } else CHECK(m->data[2] == pid);
    port_close(vm, pid); CHECK(f.opens == f.closes && !input.au.mic && !input.au.buf);
    input_uninstall(vm); value_finish(&f.value);
}
int main(void) {
    microphone(false); microphone(true);
    puts("wide input Chunk admission: 2 passed, 0 failed"); return 0;
}
