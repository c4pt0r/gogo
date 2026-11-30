/* Public configuration, both loaders, and allocation-failure recovery.
 * Compile this file with and without the wide feature. */
#include "value_fixture.h"
#include "../../../vm/wide.h"
#include "../../../vm/bytes.h"
#include "../../../vm/port_names.h"

typedef struct Profile {
    ValueFixture f;
    size_t calls, fail_at, output_n;
    char output[1024];
} Profile;
static void *profile_alloc(void *ctx, size_t n) {
    Profile *p = ctx;
    if (++p->calls == p->fail_at) return NULL;
    return value_alloc(&p->f, n);
}
static void profile_write(void *ctx, int stream, const char *s, size_t n) {
    (void)stream; Profile *p = ctx;
    CHECK(n < sizeof p->output - p->output_n);
    memcpy(p->output+p->output_n, s, n); p->output_n += n; p->output[p->output_n] = 0;
}
static void init(Profile *p) {
    memset(p, 0, sizeof *p);
    const gogo_host host = {.size = sizeof host, .alloc = profile_alloc, .free = value_free,
        .write = profile_write, .now_ms = value_now};
    gogo_config cfg = GOGO_CONFIG_INIT;
    cfg.max_actors = 64; cfg.max_ports = 16; cfg.flags = GOGO_CONFIG_CODE_LOAD;
    CHECK(gogo_new(&host, p, &cfg, &p->f.g) == GOGO_OK);
}
static gogo_wide_identity config(void) {
    gogo_wide_identity c = GOGO_WIDE_IDENTITY_INIT;
    c.peer_id[0] = 1; c.peer_boot[0] = 2;
    c.domain_id = UINT32_C(0x12345678); c.domain_boot = UINT64_C(0x123456789abcdef0);
    return c;
}
static ValueImage small_image(const char *requirement) {
    uint32_t len = requirement ? (uint32_t)strlen(requirement) : 0;
    uint32_t nc = 3+(len ? 2+(len+3)/4 : 0), words = 17+nc+(len ? 1 : 0);
    uint32_t *w = calloc(words, 4); CHECK(w);
    w[0] = IMAGE_MAGIC; w[1] = IMAGE_VERSION; w[2] = 1; w[4] = nc; w[5] = 1; w[9] = 4u<<16;
    w[11] = hdr_make(3, K_STRING); w[12] = 4; memcpy(w+13, "main", 4);
    if (len) { w[14] = hdr_make(2+(len+3)/4, K_STRING); w[15] = len; memcpy(w+16, requirement, len); }
    uint32_t at = 11+nc;
    w[at++] = OP_MAKE(OP_RET, 0, 0, 0); w[at++] = 1u | (len ? 8u : 0);
    w[at++] = len ? 1 : 0; if (len) w[at++] = 3;
    w[at++] = 1; at += 2; CHECK(at == words);
    return (ValueImage){w, words*4u};
}
static const PortDriver fake_wide = {.name = PORT_REQ_WIDE_IDENTITY};
static const PortDriver fake_node = {.name = PORT_NAME_NODE};
static const PortDriver *const spoof_ports[] = {&fake_wide, &fake_node, NULL};
static const VmMount fake_mount = {.prefix = PORT_REQ_WIDE_IDENTITY};
static const VmMount *const spoof_mounts[] = {&fake_mount, NULL};
static const VmBoard spoof_board = {.ports = spoof_ports, .mounts = spoof_mounts};

static void arguments(void) {
    Profile p; init(&p); gogo_vm *g = p.f.g; gogo_wide_identity c = config();
    CHECK(sizeof c == 56);
    CHECK(gogo_set_wide_identity(NULL, &c) == GOGO_EINVAL);
    CHECK(gogo_set_wide_identity(g, NULL) == GOGO_EINVAL);
    c.size--; CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    c.reserved = 1; CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    c.reserved2 = 1; CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    g->ports.stepping = true; CHECK(gogo_set_wide_identity(g, &c) == GOGO_EBUSY); g->ports.stepping = false;
    static const gogo_port_driver driver = GOGO_PORT_DRIVER_INIT;
    CHECK(gogo_register_port(g, "wide_identity", 13, &driver, NULL) == GOGO_EEXIST);
#if GOGO_WIDE_IDENTITY
    memset(c.peer_id, 0, 16); CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    memset(c.peer_boot, 0, 16); CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    c.domain_boot = 0; CHECK(gogo_set_wide_identity(g, &c) == GOGO_EINVAL); c = config();
    size_t before = p.f.allocated; p.fail_at = p.calls+1;
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_ENOMEM);
    CHECK(!g->wide_configured && !g->vm.identity && before == p.f.allocated);
    p.fail_at = 0; c.domain_id = 0;
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_OK);
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_ESTATE);
    c.peer_id[0] = 9; CHECK(wide_state(&g->vm)->domain[0] == 1); // copied
#else
    CHECK(gogo_set_wide_identity(g, &c) == -GOGO_E_UNSUPPORTED);
#endif
    value_finish(&p.f);
}
static void boot_contract(ValueImage wide, ValueImage plain) {
    Profile p; init(&p); gogo_vm *g = p.f.g;
    g->vm.board = &spoof_board; // neither a board driver nor mount can supply the capability
    CHECK(gogo_load(g, wide.data, wide.size, 0) == GOGO_EREQUIRES);
    CHECK(strstr(p.output, "wide_identity")); CHECK(!g->ports.loaded);
    CHECK(gogo_load(g, plain.data, plain.size, 0) == GOGO_OK);
    gogo_wide_identity c = config();
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_ESTATE);
    value_finish(&p.f);
#if GOGO_WIDE_IDENTITY
    init(&p); g = p.f.g;
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_OK);
    ValueImage node = small_image("node"); g->vm.board = &spoof_board;
    CHECK(gogo_load(g, node.data, node.size, 0) == GOGO_EREQUIRES);
    CHECK(strstr(p.output, "requires node")); free(node.data);
    CHECK(gogo_load(g, wide.data, wide.size, 0) == GOGO_OK);
    CHECK(wide_state(&g->vm)); value_finish(&p.f);
#endif
}
static void hot_load(ValueImage wide, ValueImage plain) {
    for (unsigned native = 0; native <= GOGO_WIDE_IDENTITY; native++) {
        Profile p; init(&p); gogo_vm *g = p.f.g; Vm *vm = &g->vm;
        if (native) { gogo_wide_identity c = config(); CHECK(gogo_set_wide_identity(g, &c) == GOGO_OK); }
        CHECK(gogo_load(g, plain.data, plain.size, 0) == GOGO_OK);
        Actor *a = actor_new(vm, 8192); CHECK(a);
        uint8_t *data; term bytes = bytes_new(vm, a, (uint32_t)wide.size, &data); CHECK(bytes != T_NIL);
        memcpy(data, wide.data, wide.size); uint32_t h; char missing[MOD_MISSING_MAX];
        uint32_t mem = vm->mod_mem;
        int rc = module_load(vm, a, bytes, &h, missing);
        CHECK(rc == (native ? GOGO_E_OK : GOGO_E_UNSUPPORTED));
        if (native) module_release(vm, a, h);
        else CHECK(h == 13 && !memcmp(missing, "wide_identity", 13));
        CHECK(vm->mod_mem == mem); bytes_release(vm, a, bytes);
        ValueImage node = small_image("node");
        bytes = bytes_new(vm, a, (uint32_t)node.size, &data); CHECK(bytes != T_NIL);
        memcpy(data, node.data, node.size); vm->board = &spoof_board;
        rc = module_load(vm, a, bytes, &h, missing);
        CHECK(rc == (native ? GOGO_E_UNSUPPORTED : GOGO_E_OK));
        if (!native) module_release(vm, a, h);
        else CHECK(h == 4 && !memcmp(missing, "node", 4));
        CHECK(vm->mod_mem == mem); bytes_release(vm, a, bytes); free(node.data);
        value_finish(&p.f);
    }
}
#if GOGO_WIDE_IDENTITY
static void recovery(ValueImage wide) {
    unsigned failed_rebuilds = 0, failed_loads = 0;
    for (unsigned fail = 1; fail <= 24; fail++) {
        Profile p; init(&p); gogo_vm *g = p.f.g; gogo_wide_identity c = config();
        CHECK(gogo_set_wide_identity(g, &c) == GOGO_OK);
        uint8_t domain[44]; memcpy(domain, wide_state(&g->vm)->domain, sizeof domain);
        uint32_t bad[8] = {0}; p.fail_at = p.calls+fail;
        CHECK(gogo_load(g, bad, sizeof bad, 0) == GOGO_EIMAGE);
        CHECK(g->wide_configured);
        if (!g->vm.table) { failed_rebuilds++; CHECK(!g->vm.identity && !g->blocks); }
        p.fail_at = p.calls+fail;
        int rc = gogo_load(g, wide.data, wide.size, GOGO_LOAD_COPY);
        CHECK(rc == GOGO_OK || rc == GOGO_ENOMEM);
        if (rc == GOGO_ENOMEM) {
            failed_loads++; p.fail_at = 0;
            CHECK(gogo_load(g, wide.data, wide.size, GOGO_LOAD_COPY) == GOGO_OK);
        }
        CHECK(wide_state(&g->vm) && !memcmp(domain, wide_state(&g->vm)->domain, sizeof domain));
        p.fail_at = 0; value_finish(&p.f);
    }
    CHECK(failed_rebuilds && failed_loads);
}
static void real_program(void) {
    const char *path = getenv("GOGO_WIDE_PROFILE_IMAGE"); CHECK(path);
    FILE *file = fopen(path, "rb"); CHECK(file);
    CHECK(!fseek(file, 0, SEEK_END)); long n = ftell(file); CHECK(n > 0); rewind(file);
    void *image = malloc((size_t)n); CHECK(image && fread(image, 1, (size_t)n, file) == (size_t)n); fclose(file);
    gogo_name req[4]; uint32_t count;
    CHECK(gogo_image_requires(image, (size_t)n, req, 4, &count) == GOGO_OK && count == 1);
    CHECK(req[0].len == 13 && !memcmp(req[0].ptr, "wide_identity", 13));
    Profile p; init(&p); gogo_vm *g = p.f.g; gogo_wide_identity c = config();
    CHECK(gogo_set_wide_identity(g, &c) == GOGO_OK);
    CHECK(gogo_load(g, image, (size_t)n, GOGO_LOAD_COPY) == GOGO_OK); free(image);
    CHECK(gogo_start(g) == GOGO_OK);
    uint8_t id[WIDE_ID_BYTES]; CHECK(wide_actor_address(&g->vm, g->vm.runq_head, id));
    CHECK(id[0] == 1 && id[16] == 2 && id[32] == 0x78 && id[35] == 0x12 && id[36] == 0xf0 && id[43] == 0x12);
    int rc = GOGO_RUNNABLE;
    for (unsigned i = 0; i < 2000 && rc != GOGO_DONE; i++) { rc = gogo_step(g, 1); CHECK(rc >= 0 && rc != GOGO_IDLE); }
    CHECK(rc == GOGO_DONE && !strcmp(p.output, "wide profile ok\n"));
    value_finish(&p.f);
}
#endif
int main(void) {
    ValueImage wide = small_image("wide_identity"), plain = small_image(NULL);
    arguments(); boot_contract(wide, plain); hot_load(wide, plain);
#if GOGO_WIDE_IDENTITY
    recovery(wide); real_program();
    puts("wide profile: 5 groups passed");
#else
    puts("compact profile contract: 3 groups passed");
#endif
    free(wide.data); free(plain.data); return 0;
}
