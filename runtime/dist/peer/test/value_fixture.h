#ifndef PEER_VALUE_FIXTURE_H
#define PEER_VALUE_FIXTURE_H
#include "value.h"
#include "vm.h"
#include "../../../embed/embed.h"
#include "../../../vm/heap.h"
#include "../../../vm/msg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
typedef struct ValueImage { void *data; size_t size; } ValueImage;
typedef struct ValueFixture {
    gogo_vm *g;
    Actor *actor[3];
    PeerRegistry registry;
    PeerVm binding;
    PeerCodec codec;
    PeerProxy proxies[8]; PeerExport exports[8]; PeerDomain origins[8];
    bool routes[4], fail_alloc, reentry, saw_busy;
    size_t allocated;
} ValueFixture;
static inline Peer128 value_id(unsigned n) { Peer128 id; memset(id.bytes, (int)n, sizeof id.bytes); return id; }
static inline PeerDomain value_domain(unsigned n) { return (PeerDomain){ value_id(n), value_id(n+32), n, n+1 }; }
static inline ValueImage value_image(void) {
    const char *path = getenv("GOGO_PEER_VALUE_IMAGE"); CHECK(path);
    FILE *file = fopen(path, "rb"); CHECK(file);
    CHECK(!fseek(file, 0, SEEK_END)); long n = ftell(file); CHECK(n > 0); rewind(file);
    ValueImage image = {malloc((size_t)n), (size_t)n}; CHECK(image.data);
    CHECK(fread(image.data, 1, image.size, file) == image.size); fclose(file); return image;
}
static inline void *value_alloc(void *ctx, size_t n) {
    ValueFixture *f = ctx;
    if (f->reentry) {
        PeerActor id;
        CHECK(peer_actor_export(&f->registry, f->actor[1]->id, &id) == PEER_BUSY); f->saw_busy = true;
    }
    if (f->fail_alloc) return NULL;
    void *p = malloc(n); if (p) __atomic_fetch_add(&f->allocated, n, __ATOMIC_RELAXED); return p;
}
static inline void value_free(void *ctx, void *p, size_t n) {
    ValueFixture *f = ctx;
    CHECK(__atomic_fetch_sub(&f->allocated, n, __ATOMIC_RELAXED) >= n); free(p);
}
static inline uint64_t value_now(void *ctx) { (void)ctx; return 0; }
static inline void value_write(void *ctx, int stream, const char *p, size_t n) {
    (void)ctx; (void)stream; fwrite(p, 1, n, stderr);
}
static inline bool value_route(void *ctx, const PeerDomain *domain, Peer128 *session) {
    ValueFixture *f = ctx;
    for (unsigned i = 0; i < 4; i++) {
        PeerDomain d = value_domain(i+1);
        if (f->routes[i] && peer_domain_equal(&d, domain)) { *session = value_id(100+i); return true; }
    }
    return false;
}
static inline bool value_alive(void *ctx, uint32_t local) {
    ValueFixture *f = ctx; return actor_lookup_live(&f->g->vm, local) != NULL;
}
static inline void value_init(ValueFixture *f) {
    memset(f, 0, sizeof *f);
    const gogo_host host = { .size = sizeof(gogo_host), .alloc = value_alloc, .free = value_free,
        .now_ms = value_now, .write = value_write };
    gogo_config config = GOGO_CONFIG_INIT; config.max_actors = 64; config.max_ports = 16;
    CHECK(gogo_new(&host, f, &config, &f->g) == GOGO_OK);
}
static inline void value_vm(ValueFixture *f, ValueImage image) {
    value_init(f);
    CHECK(gogo_load(f->g, image.data, image.size, GOGO_LOAD_COPY) == GOGO_OK);
}
static inline void value_fixture_init(ValueFixture *f, ValueImage image, unsigned n, bool bind) {
    value_vm(f, image);
    for (unsigned i = 0; i < 3; i++) { f->actor[i] = actor_new(&f->g->vm, 8192); CHECK(f->actor[i]); }
    for (unsigned i = 0; i < 4; i++) f->routes[i] = true;
    PeerRegistryConfig c = { .self = value_domain(n), .door = f->actor[0]->id,
        .local_slots = f->g->vm.table_cap, .port_base = f->g->vm.port_base,
        .proxies = f->proxies, .proxy_capacity = 8, .exports = f->exports, .export_capacity = 8,
        .origins = f->origins, .origin_capacity = 8, .ctx = f, .route = value_route, .alive = value_alive };
    CHECK(peer_registry_init(&f->registry, &c) == PEER_OK);
    if (bind) CHECK(peer_vm_attach(&f->binding, &f->g->vm, &f->registry) == PEER_OK);
    f->codec = (PeerCodec){ .vm = &f->g->vm, .registry = &f->registry,
        .capabilities = PEER_CAP_IDENTITY | PEER_CAP_REF48 | PEER_CAP_FLOAT, .max_value_bytes = 4096, .ref_bits = 48 };
}
static inline void value_fixture(ValueFixture *f, ValueImage image, unsigned n) {
    value_fixture_init(f, image, n, true);
}
static inline void value_finish(ValueFixture *f) {
    f->fail_alloc = f->reentry = false;
    gogo_free(f->g); CHECK(f->allocated == 0);
}
#endif
