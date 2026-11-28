/* Board ports (board_ports.h): the GOGO_BOARD_PORT entries of a build,
 * registered at boot with the host-port layer. */
#include "board_ports.h"
#include "ports.h"
#include "params.h"
#include <string.h>
#include <stdio.h>

/* What GOGO_BOARD_PORT refers to, so a registration in a build without
 * this layer fails to link instead of being silently left out. */
const char gogo_board_ports_enabled = 1;

/* This layer's own entry (NULL, skipped): the section exists in every
 * build, so its bounds are always defined. */
static const gogo_board_port *const no_port GOGO_BOARD_PORT_ATTR = NULL;

#if defined(__APPLE__)
extern const gogo_board_port *const bp_start[] __asm__("section$start$__DATA$gogo_bport");
extern const gogo_board_port *const bp_stop[] __asm__("section$end$__DATA$gogo_bport");
#elif defined(ESP_PLATFORM) || defined(__XTENSA__)
/* linker.lf: SURROUND(gogo_board_ports) (gogo.h's section on Xtensa) */
extern const gogo_board_port *const _gogo_board_ports_start[];
extern const gogo_board_port *const _gogo_board_ports_end[];
#define bp_start _gogo_board_ports_start
#define bp_stop _gogo_board_ports_end
#else
extern const gogo_board_port *const __start_gogo_board_port[];
extern const gogo_board_port *const __stop_gogo_board_port[];
#define bp_start __start_gogo_board_port
#define bp_stop __stop_gogo_board_port
#endif

/* The bytes of posts a board's inbox queues at most (ports.post_bytes):
 * the platform's default (16 KB: the ESP's internal heap is shared with
 * Wi-Fi and TLS; gogovm's build gives more). */
#ifndef GOGO_BOARD_POST_BYTES
#define GOGO_BOARD_POST_BYTES 16384u
#endif
#define POST_BYTES_KEY "ports.post_bytes"
#define POST_BYTES_MAX (64u << 20)
/* The least: a post's node alone is a few dozen bytes, so a budget much
 * smaller would refuse (GOGO_E2BIG) every post of every driver. */
#define POST_BYTES_MIN 1024u

/* ports.post_bytes from h's store: a size (K, M), 0 or unset the
 * default; a bad or too large value is said and the default kept; one
 * under 1K is said and raised to 1K. */
static size_t post_bytes(const gogo_host *h) {
    char v[24];
    int32_t n = h->config_get ? h->config_get(NULL, (const uint8_t *)POST_BYTES_KEY, sizeof POST_BYTES_KEY - 1u,
                                              (uint8_t *)v, sizeof v) : -1;
    if (n <= 0) return GOGO_BOARD_POST_BYTES;
    params_num x = 0;
    if (n >= (int32_t)sizeof v || params_parse(v, (uint32_t)n, true, &x) != (uint32_t)n || x > POST_BYTES_MAX) {
        static const char m[] = "gogo: bad " POST_BYTES_KEY " (a size up to 64M); using the default\n";
        if (h->write) h->write(NULL, 2, m, sizeof m - 1u);
        return GOGO_BOARD_POST_BYTES;
    }
    if (x && x < POST_BYTES_MIN) {
        static const char m[] = "gogo: " POST_BYTES_KEY " is under 1K; using 1K\n";
        if (h->write) h->write(NULL, 2, m, sizeof m - 1u);
        return POST_BYTES_MIN;
    }
    return x ? (size_t)x : GOGO_BOARD_POST_BYTES;
}

static size_t entries(void) {
    (void)no_port;
    return (size_t)(bp_stop - bp_start);
}

/* gogo_board_port's first size, which never changes. */
#define ENTRY_SIZE_V1 (offsetof(gogo_board_port, ctx) + sizeof(void *))

/* Entry e's name, or NULL: none, or an entry too small to have one (its
 * size is checked before its name is read). */
static const char *entry_name(const gogo_board_port *e) { return e->size >= ENTRY_SIZE_V1 ? e->name : NULL; }

static const char *name_of(size_t i) { return entry_name(bp_start[i]) ? entry_name(bp_start[i]) : ""; }

/* True if entry i comes before entry j: by name, then in link order. */
static bool before(size_t i, size_t j) {
    int c = strcmp(name_of(i), name_of(j));
    return c < 0 || (c == 0 && i < j);
}

/* The entry after entry prev (SIZE_MAX: the first) in registration
 * order, or SIZE_MAX after the last. A handful of entries: a scan each. */
static size_t next_entry(size_t prev) {
    size_t n = entries(), best = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        if (!bp_start[i] || (prev != SIZE_MAX && !before(prev, i))) continue;
        if (best == SIZE_MAX || before(i, best)) best = i;
    }
    return best;
}

/* Verdicts of their own: another entry has the same name; the name has
 * no vendor prefix. */
#define BP_TWICE 1
#define BP_NODOT 2
#define BP_VERSION 3

/* Whether a driver compiled against gogo.h version api runs here: the
 * same major and, during 0.x, the same minor (gogo_version's rule; a
 * patch changes no interface). */
static bool api_ok(uint32_t api) {
    if (api >> 16 != GOGO_VERSION_MAJOR) return false;
    return GOGO_VERSION_MAJOR != 0 || (api >> 8 & 0xFFu) == GOGO_VERSION_MINOR;
}

/* True if an entry other than i has i's name. */
static bool named_twice(size_t i) {
    size_t n = entries();
    const char *a = entry_name(bp_start[i]);
    if (!a) return false;
    for (size_t k = 0; k < n; k++) {
        const char *b = k != i && bp_start[k] ? entry_name(bp_start[k]) : NULL;
        if (b && !strcmp(a, b)) return true;
    }
    return false;
}

/* Whether gogo_register_port takes entry e on board b, with the names
 * accepted before it: 0, or the GOGO_E* it returns, or BP_TWICE (no
 * entry of a name two have is taken: which one would win is the link
 * order's, which no driver controls). */
static int verdict(const VmBoard *b, const gogo_board_port *e, const char *const *acc, uint32_t na) {
    const gogo_port_driver *d = e->driver;
    if (e->size < ENTRY_SIZE_V1 || !e->name || !e->name[0] || !d || d->size < EMBED_DRIVER_SIZE_V1 || d->reserved)
        return GOGO_EINVAL;
    if (!api_ok(e->api)) return BP_VERSION;
    size_t nl = 0;
    while (nl <= GOGO_PORT_NAME_MAX && e->name[nl]) nl++;   /* stops past the longest name */
    int nc = embed_name_check(e->name, nl, false);
    if (nc) return nc;
    if (embed_name_check(e->name, nl, true)) return BP_NODOT;
    if (embed_name_reserved(b->ports, e->name)) return GOGO_EEXIST;
    for (uint32_t k = 0; k < na; k++)
        if (!strcmp(acc[k], e->name)) return GOGO_EEXIST;
    uint32_t nb = 0;
    for (const PortDriver *const *p = b->ports; p && *p; p++) nb++;
    if (na == EMBED_HOST_PORTS || nb > EMBED_BOARD_PORTS_MAX) return GOGO_EFULL;
    return 0;
}

typedef void (*EachFn)(void *ctx, const gogo_board_port *e, int v);

/* Calls fn for every entry in registration order with its verdict. */
static void each(const VmBoard *b, EachFn fn, void *ctx) {
    const char *acc[EMBED_HOST_PORTS];
    uint32_t na = 0;
    for (size_t i = next_entry(SIZE_MAX); i != SIZE_MAX; i = next_entry(i)) {
        const gogo_board_port *e = bp_start[i];
        int v = verdict(b, e, acc, na);
        if (v == 0 && named_twice(i)) v = BP_TWICE;
        if (v == 0) acc[na++] = e->name;
        fn(ctx, e, v);
    }
}

typedef struct Names {
    const char **out;
    uint32_t cap, n;
} Names;

static void put_name(void *ctx, const gogo_board_port *e, int v) {
    Names *s = ctx;
    if (v) return;
    if (s->n < s->cap) s->out[s->n] = e->name;
    s->n++;
}

uint32_t board_ports_names(const VmBoard *b, const char **out, uint32_t cap) {
    Names s = { out, cap, 0 };
    each(b, put_name, &s);
    return s.n;
}

void board_ports_expect(const VmBoard *b, const char *names, const gogo_host *h) {
    const char *got[EMBED_HOST_PORTS];
    uint32_t n = board_ports_names(b, got, EMBED_HOST_PORTS);
    for (const char *p = names; p && *p;) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        bool found = false;
        for (uint32_t k = 0; k < n && k < EMBED_HOST_PORTS; k++)
            found = found || (strlen(got[k]) == l && !memcmp(got[k], p, l));
        if (l && !found) {
            char m[200];
            int k = snprintf(m, sizeof m,
                             "gogo: board port \"%.*s\" expected but not registered: is its component linked whole "
                             "(WHOLE_ARCHIVE), and its GOGO_BOARD_PORT named as its gogo-driver.json says?\n",
                             (int)(l < 40u ? l : 40u), p);
            if (k > 0) h->write(NULL, 2, m, (size_t)k < sizeof m ? (size_t)k : sizeof m - 1u);
        }
        p = e ? e + 1 : p + l;
    }
}

struct EmbedPorts *board_ports_new(const gogo_host *h, const gogo_host *ph) {
    if (next_entry(SIZE_MAX) == SIZE_MAX) return NULL;
    EmbedPorts *ep = ph->alloc(NULL, sizeof *ep);
    if (!ep) {
        static const char m[] = "gogo: out of memory for the board ports; none registered\n";
        h->write(NULL, 2, m, sizeof m - 1u);
        return NULL;
    }
    memset(ep, 0, sizeof *ep);
    ep->uh = ph;
    ep->refs = 1;                /* the board's, never dropped */
    ep->inbox.cap_bytes = post_bytes(h);
    ep->board = true;
    return ep;
}

typedef struct Reg {
    EmbedPorts *ep;
    const gogo_host *h;
} Reg;

/* Registers e (v: its verdict) or says why not. */
static void reg_one(void *ctx, const gogo_board_port *e, int v) {
    Reg *r = ctx;
    if (v == 0) v = gogo_register_port(embed_handle(r->ep), e->name, strlen(e->name), e->driver, e->ctx);
    if (v == 0) return;
    char m[200];
    if (v == BP_VERSION) {
        int n = snprintf(m, sizeof m, "gogo: board port \"%.40s\" not registered: built against gogo.h %u.%u.%u, which this %u.%u.%u does not run (rebuild it against this gogo.h)\n",
                         e->name, (unsigned)(e->api >> 16), (unsigned)(e->api >> 8 & 0xFFu), (unsigned)(e->api & 0xFFu),
                         (unsigned)GOGO_VERSION_MAJOR, (unsigned)GOGO_VERSION_MINOR, (unsigned)GOGO_VERSION_PATCH);
        if (n > 0) r->h->write(NULL, 2, m, (size_t)n < sizeof m ? (size_t)n : sizeof m - 1u);
        return;
    }
    const char *why = v == BP_TWICE   ? "two board ports have this name (none of them is registered)"
                      : v == GOGO_EEXIST ? "the name is taken (by a driver of the runtime or the board)"
                      : v == BP_NODOT ? "a board port's name needs a vendor prefix and a '.' (\"acme.sensor\")"
                      : v == GOGO_E2BIG ? "the name is too long (31 bytes at most)"
                      : v == GOGO_EFULL ? "too many board ports"
                      : v == GOGO_EINVAL ? "a bad name (letters, digits, '_', '-', '.') or entry (its size or driver)"
                                         : "refused";
    int n = snprintf(m, sizeof m, "gogo: board port \"%.40s\" not registered: %s\n", entry_name(e) ? entry_name(e) : "", why);
    if (n > 0) r->h->write(NULL, 2, m, (size_t)n < sizeof m ? (size_t)n : sizeof m - 1u);
}

int board_ports_attach(struct EmbedPorts *ep, struct Vm *vm, const gogo_host *h) {
    ep->vm = vm;
    ep->closed_msg = NULL;       /* vm_init starts the allocator over */
    ep->closed_n = 0;
    if (!ep->registered) {
        ep->registered = true;
        Reg r = { ep, h };
        each(vm->board, reg_one, &r);
    }
    if (!ep->n_host_ports) return 0;   /* none taken: the board as it is */
    embed_ports_install(ep);
    return port_add_source(vm, &inbox_source, ep) ? 0 : -1;
}

void board_ports_loaded(struct EmbedPorts *ep) { ep->loaded = true; }

void board_ports_end(struct EmbedPorts *ep) {
    embed_set_state(ep, EMBED_CLOSED);
    /* As gogo_free: a post that saw the state LIVE finishes its push (a
     * copy and a CAS) before the inbox is cleared, so none is left in it;
     * after a while, let a preempted poster run. */
    for (unsigned spins = 0; __atomic_load_n(&ep->posting, __ATOMIC_SEQ_CST) != 0; spins++) {
        if (spins >= 1000u && ep->uh->wait) ep->uh->wait(ep->uctx, 1);
    }
    inbox_clear(&ep->inbox, ep->uh, ep->uctx);
}
