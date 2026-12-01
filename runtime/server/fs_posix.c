#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 /* realpath */
#include "fs.h"
#include "vfs_int.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- pool side ---- */

int server_fs_op(void *ctx, const ServerBlockingWork *w, size_t *output_length) {
    (void)ctx;
    if (w->input_length < sizeof(VfsReq) || w->output_capacity < sizeof(VfsRes)) return GOGO_E_BADARG;
    VfsReq q;   /* the task's input is not aligned for a VfsReq */
    memcpy(&q, w->input, sizeof q);
    *output_length = vfs_exec(&q, (const uint8_t *)w->input + sizeof q, (uint32_t)(w->input_length - sizeof q),
                              w->output, (uint32_t)w->output_capacity);
    return 0;
}

size_t server_fs_request_cost(void) {
    size_t in = server_blocking_task_cost(sizeof(VfsReq) + VFS_CHUNK, sizeof(VfsRes));
    size_t out = server_blocking_task_cost(sizeof(VfsReq), sizeof(VfsRes) + VFS_CHUNK);
    return in > out ? in : out;
}

void server_fs_release(void *ctx, const void *input, size_t input_length, bool ran) {
    (void)ctx;
    if (input_length < sizeof(VfsReq)) return;
    VfsReq q;
    memcpy(&q, input, sizeof q);
    vfs_req_release(&q, ran);
}

/* ---- owner side: the executor ---- */

struct ServerFsClient {
    VfsExecutor ex;
    ServerBlockingClient *client;
    ServerBudget *budget;
    uint8_t *scratch;   /* header + data of the request being submitted */
};

static int x_submit(void *ctx, const VfsReq *req, const uint8_t *data, uint32_t n, uint32_t cap, uint64_t cookie,
                    uint64_t *ticket) {
    ServerFsClient *c = ctx;
    size_t len = sizeof *req + n;
    if (len > SERVER_BLOCKING_MAX_IO || cap > SERVER_BLOCKING_MAX_IO) return VFS_X_NOMEM;
    memcpy(c->scratch, req, sizeof *req);
    if (n) memcpy(c->scratch + sizeof *req, data, n);
    ServerBlockingRefusal why;
    ServerResult r = server_blocking_submit(c->client, SERVER_FS_OP, c->scratch, len, cap, 0, cookie, ticket, &why);
    if (r == SERVER_OK) return VFS_X_OK;
    /* The pool's own limits are contention: wait for room. The budget, a
     * host allocation or a request the pool's caps can never take are
     * memory: NoMemory. A stopping pool: the domain is going away. */
    return why == SERVER_BLOCKING_BUDGET || why == SERVER_BLOCKING_MEMORY || why == SERVER_BLOCKING_ARGUMENT
        ? VFS_X_NOMEM : VFS_X_AGAIN;
}
static void x_cancel(void *ctx, uint64_t ticket) { (void)server_blocking_cancel(((ServerFsClient *)ctx)->client, ticket); }
static bool x_ready(void *ctx) { return server_blocking_ready(((ServerFsClient *)ctx)->client); }
static void *x_take(void *ctx, uint64_t *cookie, uint64_t *ticket, const uint8_t **out, uint32_t *n, bool *ran) {
    ServerBlockingTask *t = server_blocking_take(((ServerFsClient *)ctx)->client);
    if (!t) return NULL;
    size_t length = 0;
    *cookie = server_blocking_task_cookie(t);
    *ticket = server_blocking_task_id(t);
    *out = server_blocking_task_output(t, &length);
    *n = (uint32_t)length;
    *ran = server_blocking_task_result(t) == SERVER_OK;
    return t;
}
static void x_done(void *ctx, void *completion) { (void)ctx; server_blocking_release(completion); }
static bool x_charge(void *ctx, size_t bytes) {
    ServerFsClient *c = ctx;
    return server_budget_reserve(c->budget, SERVER_BUDGET_DATA, bytes, 1) == SERVER_OK;
}
static void x_uncharge(void *ctx, size_t bytes) { server_budget_release(((ServerFsClient *)ctx)->budget, bytes, 1); }
static uint64_t x_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static void *x_alloc(size_t n) { return malloc(n ? n : 1); }
static void x_free(void *p) { free(p); }

ServerFsClient *server_fs_client_new(ServerBlockingClient *client, ServerBudget *budget) {
    ServerFsClient *c = calloc(1, sizeof *c);
    uint8_t *scratch = malloc(SERVER_BLOCKING_MAX_IO);
    if (!c || !scratch || !client) {
        free(c); free(scratch);
        server_blocking_client_close(client);
        return NULL;
    }
    c->client = client;
    c->budget = budget;
    c->scratch = scratch;
    c->ex = (VfsExecutor){ .ctx = c, .submit = x_submit, .cancel = x_cancel, .ready = x_ready, .take = x_take,
        .done = x_done, .charge = x_charge, .uncharge = x_uncharge, .now_us = x_now_us, .file_alloc = x_alloc,
        .file_free = x_free };
    return c;
}
const VfsExecutor *server_fs_executor(ServerFsClient *c) { return &c->ex; }
void server_fs_client_free(ServerFsClient *c) {
    if (!c) return;
    server_blocking_client_close(c->client);   /* requests still queued or running are dropped */
    free(c->scratch);
    free(c);
}

/* ---- configuration ---- */

static bool size_value(const char *s, size_t n, int64_t *out) {
    if (!n || n > 20) return false;
    char text[24];
    memcpy(text, s, n); text[n] = 0;
    uint64_t mul = 1;
    char last = text[n - 1];
    if (last == 'k' || last == 'K') mul = 1024u;
    else if (last == 'm' || last == 'M') mul = 1024u * 1024u;
    else if (last == 'g' || last == 'G') mul = 1024u * 1024u * 1024u;
    if (mul != 1) text[--n] = 0;
    if (!n || text[0] < '0' || text[0] > '9') return false;
    errno = 0;
    char *end;
    unsigned long long v = strtoull(text, &end, 10);
    if (errno || *end || v > (uint64_t)INT64_MAX / mul) return false;
    *out = (int64_t)(v * mul);
    return true;
}

bool server_fs_mount_parse(const char *text, ServerFsMount *out, const char **why) {
    const char *unused;
    if (!why) why = &unused;
    memset(out, 0, sizeof *out);
    out->quota = -1;
    *why = "expected ID:/flash=DIR or ID:/sd=DIR";
    const char *colon = strchr(text, ':');
    if (!colon || colon == text || colon - text > 10) return false;
    char id[11];
    memcpy(id, text, (size_t)(colon - text)); id[colon - text] = 0;
    for (const char *p = id; *p; p++) if (*p < '0' || *p > '9') return false;
    errno = 0;
    unsigned long long v = strtoull(id, NULL, 10);
    if (errno || v > UINT32_MAX) return false;
    out->domain = (uint32_t)v;
    const char *mount = colon + 1, *eq = strchr(mount, '=');
    if (!eq) return false;
    size_t plen = (size_t)(eq - mount);
    if (!((plen == 6 && !memcmp(mount, "/flash", 6)) || (plen == 3 && !memcmp(mount, "/sd", 3)))) {
        *why = "the mount must be /flash or /sd"; return false;
    }
    memcpy(out->prefix, mount, plen); out->prefix[plen] = 0;
    const char *dir = eq + 1, *opt = strchr(dir, ',');
    if (!*dir || dir == opt) { *why = "empty directory"; return false; }
    out->dir = dir;   /* NUL-terminated by the caller's copy at the first ',' (server_main) */
    while (opt) {
        const char *item = opt + 1, *next = strchr(item, ',');
        size_t n = next ? (size_t)(next - item) : strlen(item);
        if (n == 2 && !memcmp(item, "ro", 2)) out->ro = true;
        else if (n > 6 && !memcmp(item, "quota=", 6)) {
            if (!size_value(item + 6, n - 6, &out->quota)) { *why = "bad quota"; return false; }
        } else { *why = "unknown mount option (quota=BYTES, ro)"; return false; }
        opt = next;
    }
    return true;
}

int server_fs_root_check(const ServerFsMount *m, uint32_t count, const char **why, uint32_t *index) {
    const char *unused; uint32_t idx;
    if (!why) why = &unused;
    if (!index) index = &idx;
    char **real = calloc(count ? count : 1, sizeof *real);
    if (!real) { *why = "out of memory"; return ENOMEM; }
    int rc = 0;
    for (uint32_t i = 0; i < count && !rc; i++) {
        *index = i;
        if (m[i].backend) continue;
        struct stat st;
        int fd = open(m[i].dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) { rc = errno; *why = "cannot open the directory"; break; }
        if (fstat(fd, &st) != 0) { rc = errno; *why = "cannot stat the directory"; }
        else if (!S_ISDIR(st.st_mode)) { rc = ENOTDIR; *why = "not a directory"; }
        else if (st.st_uid != geteuid()) { rc = EPERM; *why = "not owned by this user (the effective uid)"; }
        else if (st.st_mode & (S_IWGRP | S_IWOTH)) { rc = EPERM; *why = "writable by group or others"; }
        close(fd);
        if (rc) break;
        if (!(real[i] = realpath(m[i].dir, NULL))) { rc = errno; *why = "cannot resolve the directory"; break; }
        for (uint32_t j = 0; j < i && !rc; j++) {
            if (!real[j]) continue;
            size_t a = strlen(real[i]), b = strlen(real[j]);
            const char *s = a < b ? real[i] : real[j], *l = a < b ? real[j] : real[i];
            size_t n = a < b ? a : b;
            if (!strcmp(real[i], real[j])) { rc = EEXIST; *why = "the same directory as another mount"; }
            else if (!strncmp(s, l, n) && (l[n] == '/' || (n == 1 && s[0] == '/'))) {
                rc = EEXIST; *why = "nested inside (or around) another mount's directory";
            }
        }
    }
    for (uint32_t i = 0; i < count; i++) free(real[i]);
    free(real);
    return rc;
}
