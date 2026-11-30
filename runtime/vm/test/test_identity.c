#include "test.h"
#include "test_host.h"
#include "heap.h"
#include "interp.h"
#include "timer.h"

TEST(ref_serial_exhaustion) {
    Vm vm; CHECK_EQ(test_vm_init(&vm, NULL, 4), 0);
    Actor *a = actor_new(&vm, 32); CHECK(a);
    uint32_t why = 0;
    vm.next_ref = UINT64_MAX;
    term last = heap_new_ref(&vm, a, &why); CHECK(last != T_NIL);
    const uint32_t *obj = obj_of(&vm, a, last); CHECK(obj && hdr_kind(obj[0]) == K_REF);
    uint64_t serial = (uint64_t)obj[1] | (uint64_t)obj[2] << 32;
    CHECK(serial == UINT64_MAX && vm.next_ref == 0);
    uint32_t hp = a->hp;
    CHECK_EQ(heap_new_ref(&vm, a, &why), T_NIL);
    CHECK_EQ(why, R_SYSTEM_LIMIT); CHECK_EQ(a->hp, hp); CHECK_EQ(vm.next_ref, 0);
    actor_free(&vm, a);
}

TEST(ref_policy_oom_does_not_consume) {
    Vm vm; CHECK_EQ(test_vm_init(&vm, NULL, 4), 0);
    const VmIdentity identity = { .ref_max = 1 };
    vm.identity = &identity;
    Actor *a = actor_new(&vm, 32); CHECK(a); a->max_words = 32;
    CHECK(heap_push_frame(&vm, a, 30, -1));
    uint32_t why = 0;
    CHECK_EQ(heap_new_ref(&vm, a, &why), T_NIL);
    CHECK_EQ(why, R_OUT_OF_MEMORY); CHECK_EQ(vm.next_ref, 1);
    a->max_words = 64;
    CHECK(heap_new_ref(&vm, a, &why) != T_NIL); CHECK_EQ(vm.next_ref, 2);
    CHECK_EQ(heap_new_ref(&vm, a, &why), T_NIL); CHECK_EQ(why, R_SYSTEM_LIMIT);
    CHECK_EQ(vm.next_ref, 2);
    actor_free(&vm, a);
}

typedef struct SeenExit { uint32_t reason, releases; term pid; } SeenExit;
static void exited(Vm *vm, Actor *a, uint32_t reason) {
    SeenExit *seen = vm->host_ctx; seen->reason = reason; seen->pid = a->id;
}
static void released(Vm *vm, term pid) {
    SeenExit *seen = vm->host_ctx;
    CHECK_EQ(pid, seen->pid); CHECK(actor_lookup(vm, pid));
    CHECK_EQ(seen->reason, R_SYSTEM_LIMIT); seen->releases++;
}
static void quiet(void *ctx, int stream, const char *p, size_t n) {
    (void)ctx; (void)stream; (void)p; (void)n;
}

/* Run real instructions: every Ref-producing builtin reports the namespace
 * limit, releases its actor and leaves no timer/mailbox/monitor behind. */
TEST(ref_builtins_exhaustion) {
    static const uint32_t ops[] = {B_MAKE_REF, B_MONITOR, B_CALL, B_CALL_ERR, B_SEND_AFTER};
    for (unsigned i = 0; i < sizeof ops / sizeof *ops; i++) {
        uint32_t w[32] = {IMAGE_MAGIC, IMAGE_VERSION, 1, 0, 3, 9, 0, 0,
                         0, 6u << 16, 0};
        w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(w+13, "main", 4);
        w[14] = OP_MAKE(OP_BUILTIN, 0, 0, 0); w[15] = B_SELF;
        w[16] = OP_MAKE(OP_LOADK, 1, 0, 0); w[17] = T_TRUE;
        w[18] = OP_MAKE(OP_LOADK, 2, 0, 0); w[19] = term_from_int(0);
        uint32_t arity = ops[i] == B_MAKE_REF ? 0 : ops[i] == B_MONITOR ? 1 : 3;
        w[20] = OP_MAKE(OP_BUILTIN, 3, 0, arity); w[21] = ops[i];
        w[22] = OP_MAKE(OP_RET, 0, 0, 0);
        if (ops[i] == B_SEND_AFTER) {
            w[14] = OP_MAKE(OP_LOADK, 0, 0, 0); w[15] = term_from_int(10);
            w[16] = OP_MAKE(OP_BUILTIN, 1, 0, 0); w[17] = B_SELF;
        }
        Image image; CHECK_EQ(image_load(&image, w, img_seal(w)), IMG_OK);
        Vm vm; CHECK_EQ(test_vm_init(&vm, &image, 4), 0);
        SeenExit seen = {0}; gogo_host host = test_host; host.write = quiet;
        const VmIdentity identity = {1, released};
        const VmDist hooks = { .exited = exited };
        vm.host = &host; vm.host_ctx = &seen; vm.identity = &identity; vm.dist = &hooks; vm.next_ref = 2;
        Actor *a = actor_new(&vm, 64); CHECK(a); CHECK(heap_push_frame(&vm, a, 6, -1)); a->pc = image.code;
        CHECK_EQ(interp_run(&vm, a), RUN_EXIT);
        CHECK_EQ(seen.reason, R_SYSTEM_LIMIT); CHECK_EQ(seen.releases, 1);
        CHECK_EQ(vm.live, 0); CHECK_EQ(timer_pending(&vm), 0); CHECK_EQ(vm.next_ref, 2);
    }
}
