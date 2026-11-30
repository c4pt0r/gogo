/* The embedding API (include/gogo.h) over the VM core: a gogo_vm wraps a
 * Vm, forwards its hooks to the host's table (tracking every block of
 * host memory, so gogo_free returns it all), runs the post inbox as one of
 * its event sources and keeps the handle alive for posting threads. */
#include "embed.h"
#include "interp.h"
#include "module.h"
#include "alloc.h"
#include "image.h"
#include "wide.h"
#include <string.h>

/* The handle is the host-port layer's too (ports.h embed_ports). */
typedef char ports_first[offsetof(gogo_vm, ports) == 0 ? 1 : -1];

typedef char steps_match[((int)GOGO_RUNNABLE == (int)VM_RUNNABLE && (int)GOGO_IDLE == (int)VM_IDLE &&
                          (int)GOGO_DONE == (int)VM_DONE) ? 1 : -1];

/* No board hardware: ports, input and network come from the host. The
 * mounts are /flash when fs_root serves it (and the grant has it). */
static const VmMount flash = { .prefix = "/flash" };   /* mounted by gogo_new (fs_dir) */
static const VmMount *const flash_mount[] = { &flash, NULL };
static const VmBoard embed_board = { 0 };
static const VmBoard embed_board_flash = { .mounts = flash_mount };

/* Scheduler passes gogo_run runs between checks for a stop. */
#define RUN_BUDGET 256u

/* ---- tracked host memory ---- */

static void *blk_alloc(gogo_vm *g, EmbedBlk **list, void *(*fn)(void *, size_t), size_t n) {
    if (n > (size_t)-1 - EMBED_BLK_HDR) return NULL;
    EmbedBlk *b = fn(g->uctx, n + EMBED_BLK_HDR);
    if (!b) return NULL;
    b->n = n + EMBED_BLK_HDR;
    b->prev = NULL;
    b->next = *list;
    if (b->next) b->next->prev = b;
    *list = b;
    return (char *)b + EMBED_BLK_HDR;
}

static void blk_free(gogo_vm *g, EmbedBlk **list, void (*fn)(void *, void *, size_t), void *p) {
    EmbedBlk *b = (EmbedBlk *)(void *)((char *)p - EMBED_BLK_HDR);
    if (b->prev) b->prev->next = b->next;
    else *list = b->next;
    if (b->next) b->next->prev = b->prev;
    fn(g->uctx, b, b->n);
}

static void blk_free_all(gogo_vm *g, EmbedBlk **list, void (*fn)(void *, void *, size_t)) {
    for (EmbedBlk *b = *list, *next; b; b = next) {
        next = b->next;
        fn(g->uctx, b, b->n);
    }
    *list = NULL;
}

/* ---- the Vm's hooks: forwarders to the host's table ---- */

static void f_write(void *c, int s, const char *p, size_t n) { gogo_vm *g = c; g->uh.write(g->uctx, s, p, n); }
static void *f_alloc(void *c, size_t n) { gogo_vm *g = c; return blk_alloc(g, &g->blocks, g->uh.alloc, n); }
static void f_free(void *c, void *p, size_t n) { (void)n; gogo_vm *g = c; blk_free(g, &g->blocks, g->uh.free, p); }
static uint64_t f_now(void *c) { gogo_vm *g = c; return g->uh.now_ms(g->uctx); }
static void f_wake(void *c) { gogo_vm *g = c; g->uh.wake(g->uctx); }
static void f_wait(void *c, uint32_t ms) { gogo_vm *g = c; g->uh.wait(g->uctx, ms); }
static int64_t f_unix(void *c) { gogo_vm *g = c; return g->uh.unix_time_ms(g->uctx); }
static int f_set_unix(void *c, int64_t ms) { gogo_vm *g = c; return g->uh.set_unix_time_ms(g->uctx, ms); }
static uint32_t f_random(void *c) { gogo_vm *g = c; return g->uh.random(g->uctx); }
/* The parameters set in the config first (params_overlay: they beat the
 * host's keys), then the host's store, if it has one. */
static int32_t f_config(void *c, const uint8_t *k, uint32_t kl, uint8_t *b, uint32_t cap) {
    gogo_vm *g = c;
    const char *t[PARAM_COUNT];
    for (int i = 0; i < PARAM_COUNT; i++) t[i] = g->ptext[i][0] ? g->ptext[i] : NULL;
    int32_t n = params_overlay(t, k, kl, b, cap);
    if (n >= 0 || !g->uh.config_get) return n;
    return g->uh.config_get(g->uctx, k, kl, b, cap);
}
static void *f_code_alloc(void *c, size_t n) { gogo_vm *g = c; return blk_alloc(g, &g->code_blocks, g->uh.code_alloc, n); }
static void f_code_free(void *c, void *p, size_t n) {
    (void)n;
    gogo_vm *g = c;
    blk_free(g, &g->code_blocks, g->uh.code_free, p);
}

static void make_fwd(gogo_vm *g) {
    const gogo_host *u = &g->uh;
    gogo_host *f = &g->fwd;
    f->size = sizeof *f;
    f->write = f_write;
    f->alloc = f_alloc;
    f->free = f_free;
    f->now_ms = f_now;
    f->wake = u->wake ? f_wake : NULL;
    f->wait = u->wait ? f_wait : NULL;
    f->unix_time_ms = u->unix_time_ms ? f_unix : NULL;
    f->set_unix_time_ms = u->set_unix_time_ms ? f_set_unix : NULL;
    f->random = u->random ? f_random : NULL;
    f->config_get = f_config;   /* the config's parameters, then the host's store */
    f->code_alloc = u->code_alloc ? f_code_alloc : NULL;
    f->code_free = u->code_free ? f_code_free : NULL;
}

/* ---- versions and errors ---- */

/* gogo.h's results are the shared codes negated (gogo_errors.h). */
typedef char shared_codes_end[GOGO_E_SHARED_LAST <= GOGO_E_SHARED_MAX && GOGO_E_SHARED_MAX < 36 ? 1 : -1];

/* By code: the shared meanings (lib/errors/errors.gg), then the API's own. */
static const char *const code_text[] = {
    "ok",
    "not found",
    "exists already",
    "out of memory",
    "too many: a fixed table is full",
    "busy",
    "bad argument",
    "closed",
    "I/O error",
    "timed out",
    "unsupported: a driver or mount is missing",
    "no space left",
    "bad path",
    "is a directory",
    "not a directory",
    "directory not empty",
    "not mounted",
    "bad image",
    "connection refused",
    "connection reset",
    "no route",
    "bad certificate",
    "wall clock not set",
    "TLS error",
    "too large",
    "bad URL",
    "bad format",
    "unsupported image format version",
    "no such actor",
    "remote actor unreachable",
};
typedef char code_text_complete[sizeof code_text / sizeof code_text[0] == GOGO_E_SHARED_LAST + 1 ? 1 : -1];

const char *gogo_strerror(int rc) {
    if (rc == GOGO_ESTATE) return "called out of order";
    if (rc == GOGO_IDLE) return "idle: nothing to do until a deadline or a wake";
    if (rc == GOGO_DONE) return "done: the program has finished";
    if (rc > 0) return "unknown error";
    unsigned c = 0u - (unsigned)rc;
    return c < sizeof code_text / sizeof code_text[0] ? code_text[c] : "unknown error";
}

/* The first sizes, which never change: up to the last field of v0.2. */
#define HOST_SIZE_V1 (offsetof(gogo_host, destroy) + sizeof(void (*)(void *)))
#define CONFIG_SIZE_V1 (offsetof(gogo_config, fs_quota) + sizeof(int64_t))
#define EMBED_MAX_PORTS 1024u   /* the default most ports of an embedded VM */

/* The output structs' first sizes, which never change (v0.2). */
#define STATS_SIZE_V1 (offsetof(gogo_stats, mem_peak) + sizeof(uint64_t))
#define IMAGE_INFO_SIZE_V1 (offsetof(gogo_image_info, n_exports) + sizeof(uint32_t))

/* An output struct's size: what the caller allows of what the library
 * fills; 0 below the struct's v0.2 size (v1), as for input structs, so
 * no size ends inside a field. */
static uint32_t out_size(uint32_t caller, size_t v1, size_t lib) {
    if (caller < v1) return 0;
    return caller < lib ? caller : (uint32_t)lib;
}

/* ---- inspecting an image ---- */

/* Validates the image as vm_boot does (image_load), into *img. */
static int image_check(Image *img, const void *image, size_t len) {
    if (!image || ((uintptr_t)image & 3u)) return GOGO_EINVAL;
    if (len == 0 || len % 4u || len / 4u > UINT32_MAX) return GOGO_EIMAGE;
    int rc = image_load(img, image, (uint32_t)(len / 4u));
    return rc == IMG_OK ? GOGO_OK : rc == IMG_ERR_VERSION ? GOGO_EVERSION : GOGO_EIMAGE;
}

/* Every field the caller's size covers is written, 0 where there is no
 * value (an error), and size says how much this library filled. */
int gogo_image_info_get(const void *image, size_t len, gogo_image_info *info) {
    uint32_t n = info ? out_size(info->size, IMAGE_INFO_SIZE_V1, sizeof(gogo_image_info)) : 0;
    if (!n) return GOGO_EINVAL;
    gogo_image_info r;
    memset(&r, 0, sizeof r);
    r.size = n;
    Image img;
    int rc = image_check(&img, image, len);
    if (rc == GOGO_OK) {
        r.n_requires = image_requires(&img)[0];
        r.n_exports = img.n_exports;
    }
    if (rc != GOGO_EINVAL && len >= 8u && ((const uint32_t *)image)[0] == IMAGE_MAGIC) r.format = ((const uint32_t *)image)[1];
    memcpy(info, &r, n);
    return rc;
}

int gogo_image_requires(const void *image, size_t len, gogo_name *out, uint32_t cap, uint32_t *n) {
    if (!n || (cap && !out)) return GOGO_EINVAL;
    *n = 0;
    Image img;
    int rc = image_check(&img, image, len);
    if (rc != GOGO_OK) return rc;
    const uint32_t *r = image_requires(&img);
    *n = r[0];
    for (uint32_t i = 0; i < r[0] && i < cap; i++) {
        const uint32_t *s = img.consts + r[1u + i];   /* a K_STRING: header, length, bytes (image_load checked) */
        out[i].ptr = (const char *)(s + 2);
        out[i].len = s[1];
    }
    return GOGO_OK;
}

/* ---- lifecycle ---- */

static bool host_ok(const gogo_host *h) {
    return h && h->write && h->alloc && h->free && h->now_ms && (h->wake || !h->wait) &&
           !h->unix_time_ms == !h->set_unix_time_ms && !h->code_alloc == !h->code_free;
}

/* The ports a VM of config c may open: c's max_ports, else the default,
 * EMBED_MAX_PORTS, or what the actor table leaves of the 65536 PID slots
 * (16 at the old most of 65520 actors). */
static uint32_t embed_max_ports(const gogo_config *c) {
    uint32_t actors = c->max_actors ? c->max_actors : GOGO_TABLE_CAP;
    if (c->max_ports) return c->max_ports;
    if (actors >= PORT_SLOT_TOP) return 1;
    return PORT_SLOT_TOP - actors < EMBED_MAX_PORTS ? PORT_SLOT_TOP - actors : EMBED_MAX_PORTS;
}

/* The N of the host's vm.handles key ("N" or "N/M"), copied to p, or
 * nothing (unset, no N, or too long to be one): the config's M alone
 * keeps it, as "N/M" (else "/M", the default N). */
static char *host_handles_n(gogo_vm *g, char *p) {
    static const char key[] = "vm.handles";
    char b[16];
    int32_t n = g->uh.config_get ? g->uh.config_get(g->uctx, (const uint8_t *)key, sizeof key - 1u, (uint8_t *)b, sizeof b)
                                 : -1;
    if (n <= 0 || n > (int32_t)sizeof b) return p;
    int k = 0;
    while (k < n && k < 10 && b[k] >= '0' && b[k] <= '9') k++;
    if (k < n && b[k] != '/') return p;   /* a bad key: "/M" (the line about it is the VM's own to say) */
    memcpy(p, b, (size_t)k);
    return p + k;
}

/* The parameters (params.h): the config's fields, then the host's keys
 * (its config_get), then the library's defaults. Once, in gogo_new: a bad
 * key is said once. */
static void params_resolve(gogo_vm *g) {
    const gogo_config *c = &g->cfg;
    /* A mem_limit past what a parameter holds (PARAMS_NUM_TOP: 2^48 on a
     * host) is no cap in practice: the most it holds, silently (a v0.2
     * host may pass UINT64_MAX for "no cap"; va_set_limit clamps to
     * SIZE_MAX). */
    uint64_t mem = c->mem_limit >= PARAMS_NUM_TOP ? (uint64_t)PARAMS_NUM_TOP - 1u : c->mem_limit;
    const uint64_t v[PARAM_COUNT] = { c->actor_memory, mem, c->max_actors, c->max_ports, c->max_links, 0,
                                      c->bytes_handles };
    for (int i = 0; i < PARAM_COUNT; i++) {
        char d[24], *p = g->ptext[i];
        int n = 0;
        for (uint64_t x = v[i]; x; x /= 10u) d[n++] = (char)('0' + x % 10u);
        while (n) *p++ = d[--n];
        if (i == PARAM_HANDLES && c->bytes_per_actor) {   /* M, with N given or kept: "N/M" or "/M" */
            if (!c->bytes_handles) p = host_handles_n(g, p);   /* the host's N, as "each beats its key" */
            *p++ = '/';
            for (uint32_t x = c->bytes_per_actor; x; x /= 10u) d[n++] = (char)('0' + x % 10u);
            while (n) *p++ = d[--n];
        }
        *p = 0;
    }
    vm_params_default(&g->params);
    g->params.max_ports = embed_max_ports(&g->cfg);
    vm_params_resolve(&g->fwd, g, &g->params);
}

/* vm_init with the parameters, then the memory cap (vm_init clears the
 * allocator) and the inbox. */
static int vm_setup(gogo_vm *g) {
    g->ports.closed_msg = NULL;      /* vm_init starts the allocator over */
    g->ports.closed_n = 0;
    if (vm_init(&g->vm, &g->fwd, g, g->fs ? &embed_board_flash : &embed_board, (uint16_t)g->params.max_actors) != 0 ||
        vm_params_apply(&g->vm, &g->params) != 0)   /* mem_limit too: params.memory */
        goto fail;
    vfs_init(&g->vm, &g->vfs);       /* no fs_root: no mounts, every gogo/fs call is NotMounted */
    embed_ports_install(&g->ports);
#if GOGO_WIDE_IDENTITY
    if (g->wide_configured && wide_vm_init(&g->vm, g->wide_domain) != GOGO_E_OK) goto fail;
#endif
    if (!port_add_source(&g->vm, &inbox_source, &g->ports)) goto fail;
    return 0;
fail:
    /* A failed rebuild must not leave a table that a retry mistakes for
     * a fully configured VM (especially an absent wide profile). */
    blk_free_all(g, &g->blocks, g->uh.free);
    memset(&g->vm, 0, sizeof g->vm);
    g->ports.closed_msg = NULL;
    g->ports.closed_n = 0;
    return -1;
}

int gogo_set_wide_identity(gogo_vm *g, const gogo_wide_identity *identity) {
    if (!g || !identity) return GOGO_EINVAL;
    if (g->ports.stepping) return GOGO_EBUSY;
    if (g->ports.loaded) return GOGO_ESTATE;
    if (identity->size != sizeof *identity || identity->reserved || identity->reserved2) return GOGO_EINVAL;
#if GOGO_WIDE_IDENTITY
    if (g->wide_configured || g->vm.identity) return GOGO_ESTATE;
    uint8_t domain[WIDE_DOMAIN_BYTES];
    memcpy(domain, identity->peer_id, 16); memcpy(domain+16, identity->peer_boot, 16);
    for (uint32_t i = 0; i < 4; i++) domain[32+i] = (uint8_t)(identity->domain_id >> (8*i));
    for (uint32_t i = 0; i < 8; i++) domain[36+i] = (uint8_t)(identity->domain_boot >> (8*i));
    if (!g->vm.table && vm_setup(g) != 0) return GOGO_ENOMEM;
    int rc = wide_vm_init(&g->vm, domain);
    if (rc != GOGO_E_OK) return -rc;
    memcpy(g->wide_domain, domain, sizeof domain);
    g->wide_configured = true;
    return GOGO_OK;
#else
    return -GOGO_E_UNSUPPORTED;
#endif
}

/* The last reference (the owner's at gogo_free, or a poster's) gives the
 * gogo_vm back and runs the host's destroy. */
static void free_shell(EmbedPorts *ep) {
    gogo_vm *g = (gogo_vm *)(void *)ep;
    void (*hfree)(void *, void *, size_t) = g->uh.free;
    void (*destroy)(void *) = g->uh.destroy;
    void *ctx = g->uctx;
    hfree(ctx, g, sizeof *g);
    if (destroy) destroy(ctx);
}

int gogo_new(const gogo_host *h, void *host_ctx, const gogo_config *cfg, gogo_vm **out) {
    gogo_host uh;
    gogo_config c;
    if (!out) return GOGO_EINVAL;
    *out = NULL;
    if (!h || !embed_copy_sized(&uh, sizeof uh, h, h->size, HOST_SIZE_V1) || uh.reserved || !host_ok(&uh))
        return GOGO_EINVAL;
    if (!cfg) {
        memset(&c, 0, sizeof c);
    } else if (!embed_copy_sized(&c, sizeof c, cfg, cfg->size, CONFIG_SIZE_V1) || c.reserved || c.reserved2 ||
               (c.flags & ~GOGO_CONFIG_CODE_LOAD) ||
               c.max_actors > 0xFFF0u || c.max_ports > PORT_MAX_CEILING || c.max_links > PORT_MAX_CEILING ||
               (c.max_actors ? c.max_actors : GOGO_TABLE_CAP) + embed_max_ports(&c) > PORT_SLOT_TOP ||
               c.fs_quota < 0) {
        return GOGO_EINVAL;
    }
    gogo_vm *g = uh.alloc(host_ctx, sizeof *g);
    if (!g) return GOGO_ENOMEM;
    memset(g, 0, sizeof *g);
    g->uh = uh;
    g->uctx = host_ctx;
    g->cfg = c;
    g->ports.vm = &g->vm;
    g->ports.uh = &g->uh;
    g->ports.uctx = host_ctx;
    g->ports.grant = c.grant;
    g->ports.last_ref = free_shell;
    g->ports.names_live = true;
    g->ports.refs = 1;
    make_fwd(g);
    /* fs_quota 0 is no quota (fs_dir: -1). */
    int rc = GOGO_OK;
    if (c.fs_root && embed_granted(&g->ports, "/flash")) {
        g->fs = fs_dir_open(&g->uh, host_ctx, c.fs_root, c.fs_quota ? c.fs_quota : -1, &rc);
        if (rc == GOGO_OK && !vfs_mount(&g->vfs, "/flash", fs_dir_vfs(g->fs), g->fs)) rc = GOGO_ENOMEM;
    }
    g->cfg.fs_root = NULL;           /* the caller's string is not kept */
    if (rc == GOGO_OK) params_resolve(g);
    if (rc == GOGO_OK && vm_setup(g) != 0) rc = GOGO_ENOMEM;
    if (rc != GOGO_OK) {
        blk_free_all(g, &g->blocks, uh.free);
        fs_dir_close(g->fs);
        uh.free(host_ctx, g, sizeof *g);
        return rc;
    }
    *out = g;
    return GOGO_OK;
}

static char *put_u(char *p, uint32_t v) {
    char d[10];
    int n = 0;
    do d[n++] = (char)('0' + v % 10u); while ((v /= 10u) != 0);
    while (n) *p++ = d[--n];
    return p;
}

static char *put_s(char *p, const char *s) {
    while (*s) *p++ = *s++;
    return p;
}

/* "gogo: unsupported image format M.m (this VM runs 15.0 to 15.x)\n" for
 * an image with version word ver; returns its length (buf: 80 bytes). */
static size_t version_msg(char *buf, uint32_t ver) {
    char *p = put_s(buf, "gogo: unsupported image format ");
    p = put_u(p, ver >> 16);
    *p++ = '.';
    p = put_u(p, ver & 0xFFFFu);
    p = put_s(p, " (this VM runs ");
    p = put_u(p, IMAGE_MAJOR);
    p = put_s(p, ".0 to ");
    p = put_u(p, IMAGE_MAJOR);
    *p++ = '.';
    p = put_u(p, IMAGE_MINOR);
    p = put_s(p, ")\n");
    return (size_t)(p - buf);
}

int gogo_load(gogo_vm *g, const void *image, size_t len, int flags) {
    if (!g || !image) return GOGO_EINVAL;
    if (g->ports.stepping) return GOGO_EBUSY;
    if (g->ports.loaded) return GOGO_ESTATE;
    if (len == 0 || len % 4u || len / 4u > UINT32_MAX) return GOGO_EIMAGE;
    if (!(flags & GOGO_LOAD_COPY) && ((uintptr_t)image & 3u)) return GOGO_EINVAL;
    if (!g->vm.table && vm_setup(g) != 0) return GOGO_ENOMEM;   /* after a failed load */
    const void *words = image;
    if (flags & GOGO_LOAD_COPY) {
        if (!(g->image_copy = g->uh.alloc(g->uctx, len))) return GOGO_ENOMEM;
        memcpy(g->image_copy, image, len);
        g->image_bytes = len;
        words = g->image_copy;
    }
    int rc = vm_boot(&g->vm, words, (uint32_t)(len / 4u));
    if (rc == VM_BOOT_OK) {
        g->ports.loaded = true;
        if (!(g->cfg.flags & GOGO_CONFIG_CODE_LOAD)) g->vm.mod_cap = 0;   /* every code.Load is NoMemory */
        return GOGO_OK;
    }
    if (rc == IMG_ERR_VERSION) {
        char msg[80];
        size_t n = version_msg(msg, ((const uint32_t *)words)[1]);
        g->uh.write(g->uctx, 2, msg, n);
    } else if (rc < 0) {
        static const char pre[] = "gogo: bad image: ";
        const char *why = image_err_str(rc);
        g->uh.write(g->uctx, 2, pre, sizeof pre - 1u);
        g->uh.write(g->uctx, 2, why, strlen(why));
        g->uh.write(g->uctx, 2, "\n", 1u);
    }
    if (g->image_copy) {
        g->uh.free(g->uctx, g->image_copy, g->image_bytes);
        g->image_copy = NULL;
    }
    /* Start over with a clean Vm (vm_boot gave its table back). */
    blk_free_all(g, &g->blocks, g->uh.free);
    if (vm_setup(g) != 0) g->vm.table = NULL;
    return rc == IMG_ERR_VERSION ? GOGO_EVERSION : rc < 0 ? GOGO_EIMAGE : rc == VM_BOOT_REFUSED ? GOGO_EREQUIRES : GOGO_ENOMEM;
}

int gogo_start(gogo_vm *g) {
    if (!g) return GOGO_EINVAL;
    if (g->ports.stepping) return GOGO_EBUSY;
    if (!g->ports.loaded) return GOGO_ESTATE;
    if (g->vm.run_state != VM_ST_NEW) return GOGO_ESTATE;
    if (!vm_start(&g->vm)) return GOGO_OK;
    uint32_t f;
    const ModEntry *m = g->vm.mods[0];
    return m && !image_export_find(&m->img, (const uint8_t *)"main", 4u, &f) ? GOGO_ENOTFOUND : GOGO_ENOMEM;
}

int gogo_step(gogo_vm *g, uint32_t budget) {
    if (!g) return GOGO_EINVAL;
    /* vm_step is not re-entrant: a hook it calls must not step again. */
    if (g->ports.stepping) return GOGO_EBUSY;
    if (g->vm.run_state == VM_ST_NEW) return GOGO_ESTATE;
    bool running = g->vm.run_state == VM_ST_RUN;
    g->ports.stepping = true;
    int r = vm_step(&g->vm, budget);
    if (r == VM_DONE && running) vm_stop(&g->vm);
    /* Done: later posts are refused (as after gogo_close_posts), and a
     * post that raced the end has no one to go to: it is counted as
     * dropped now rather than held until free. */
    if (r == VM_DONE) {
        embed_set_state(&g->ports, EMBED_CLOSED);
        inbox_clear(&g->ports.inbox, &g->uh, g->uctx);
    }
    g->ports.stepping = false;
    return r;
}

int64_t gogo_next_deadline(gogo_vm *g) {
    uint64_t t;
    if (!g || g->vm.run_state != VM_ST_RUN || !vm_next_deadline(&g->vm, &t)) return GOGO_NEVER;
    t = vm_host_ms(&g->vm, t);
    return t > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)t;
}

int gogo_run(gogo_vm *g) {
    if (!g || !g->uh.wait) return GOGO_EINVAL;
    if (g->ports.stepping) return GOGO_EBUSY;
    if (g->vm.run_state == VM_ST_NEW) {
        int r = gogo_start(g);
        if (r) return r;
    }
    for (;;) {
        if (embed_dead(g)) return GOGO_ECLOSED;
        int r = gogo_step(g, RUN_BUDGET);
        if (r < 0) return r;
        if (r == GOGO_DONE) return GOGO_OK;
        if (r != GOGO_IDLE) continue;
        /* Idle: wait for the deadline or a wake. A post or event after the
         * step's last check is not lost: it wakes the host, and the wait
         * is latched. */
        int64_t next = gogo_next_deadline(g);
        if (next == GOGO_NEVER) {
            g->uh.wait(g->uctx, UINT32_MAX);
        } else {
            uint64_t now = g->uh.now_ms(g->uctx);
            if ((uint64_t)next > now) {
                uint64_t d = (uint64_t)next - now;
                g->uh.wait(g->uctx, d > UINT32_MAX - 1u ? UINT32_MAX - 1u : (uint32_t)d);
            }
        }
    }
}

int gogo_get_stats(gogo_vm *g, gogo_stats *out) {
    uint32_t n = out ? out_size(out->size, STATS_SIZE_V1, sizeof(gogo_stats)) : 0;
    if (!g || !n) return GOGO_EINVAL;
    gogo_stats st;
    memset(&st, 0, sizeof st);
    st.size = n;
    st.posts_delivered = g->ports.inbox.delivered;
    st.posts_dropped = g->ports.inbox.dropped;
    st.mem_used = va_used_bytes(&g->vm);
    st.mem_peak = va_peak_bytes(&g->vm);
    memcpy(out, &st, n);
    return GOGO_OK;
}

void gogo_free(gogo_vm *g) {
    if (!g) return;
    embed_set_state(&g->ports, EMBED_DEAD);
    if (g->thread) embed_thread_stop(g);
    /* Posts in progress finish quickly (a copy and a push); later ones see
     * the state and leave the inbox alone. The read is seq_cst: the
     * handshake (gogo_post). After a while, let a preempted poster run. */
    for (unsigned spins = 0; __atomic_load_n(&g->ports.posting, __ATOMIC_SEQ_CST) != 0; spins++) {
        if (spins >= 1000u && g->uh.wait) g->uh.wait(g->uctx, 1);
    }
    inbox_clear(&g->ports.inbox, &g->uh, g->uctx);
    if (g->vm.run_state == VM_ST_RUN) {
        g->ports.stepping = true;              /* host port close callbacks are hooks */
        vm_stop(&g->vm);                 /* ports get their close (open files too) */
        g->ports.stepping = false;
    }
    fs_dir_close(g->fs);
    g->fs = NULL;
    blk_free_all(g, &g->code_blocks, g->uh.code_free);
    blk_free_all(g, &g->blocks, g->uh.free);
    if (g->image_copy) g->uh.free(g->uctx, g->image_copy, g->image_bytes);
    g->image_copy = NULL;
    embed_unref(&g->ports);
}
