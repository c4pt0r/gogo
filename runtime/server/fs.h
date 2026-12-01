/* gogo/fs on the server runtime: a domain's file requests (runtime/vfs/vfs.h,
 * "Non-blocking execution") run on the bounded blocking pool (blocking.h)
 * as op SERVER_FS_OP, beside the resolve port's lookups, under the same
 * per-domain thread share, byte bound and budget hook.
 *
 * Threading. The domain's owner thread makes every decision that reads its
 * slot table and submits a copy of the request (header + data, at most
 * SERVER_BLOCKING_MAX_IO bytes); a pool thread runs vfs_exec on that copy
 * and writes the result into the task's output; the owner takes it and
 * wakes the waiting actor. A pool thread never sees a VM.
 *
 * Mounts (server_fs_root_check): each domain may serve /flash and /sd from
 * host directories (fs_dir.h sandbox). At startup every root must be a
 * directory owned by the effective uid and not writable by group or
 * others, and no two roots of the process may be the same directory or
 * nest (the fs_dir sandbox holds against the program, not against another
 * domain moving a directory out of a walk). */
#ifndef GOGO_SERVER_FS_H
#define GOGO_SERVER_FS_H
#include "blocking.h"
#include "budget.h"
#include "vfs.h"

#define SERVER_FS_OP 1u
#define SERVER_FS_OPEN_DEFAULT 64u   /* --limit fs-open: files open per domain */
#define SERVER_FS_OPEN_MAX 4096u
#define SERVER_FS_TIMEOUT_MAX 3600000u   /* --limit fs-timeout-ms ceiling (one hour) */

/* The pool bytes (header included) of the largest fs request: a 64 KiB
 * piece with its header in, or out with its result header. A runtime with
 * mounts refuses a blocking.max_bytes below it. */
size_t server_fs_request_cost(void);

/* The pool op and its release hook (ctx unused). */
int server_fs_op(void *ctx, const ServerBlockingWork *work, size_t *output_length);
void server_fs_release(void *ctx, const void *input, size_t input_length, bool ran);

/* One domain incarnation's executor over its own pool client (taken over:
 * free closes it). budget: the node result buffers (ReadFile, ReadDir
 * pieces) are charged to, NULL for none. NULL: out of memory (the client
 * is closed). Owner thread only. */
typedef struct ServerFsClient ServerFsClient;
ServerFsClient *server_fs_client_new(ServerBlockingClient *client, ServerBudget *budget);
const VfsExecutor *server_fs_executor(ServerFsClient *c);
void server_fs_client_free(ServerFsClient *c);

/* One mount of a domain. */
typedef struct ServerFsMount {
    uint32_t domain;          /* domain id */
    char prefix[8];           /* "/flash" or "/sd" */
    const char *dir;          /* host directory (kept by the caller while the runtime exists) */
    int64_t quota;            /* bytes; < 0: none */
    bool ro;
    /* Tests and embedding hosts may serve a mount with their own backend
     * (dir unused then): it must be safe to call from any pool thread. */
    const VfsBackend *backend;
    void *backend_ctx;
    const VfsBackendAt *backend_at;
} ServerFsMount;

/* "ID:/flash=DIR[,quota=BYTES][,ro]" (quota takes k/m/g). False with *why. */
bool server_fs_mount_parse(const char *text, ServerFsMount *out, const char **why);
/* The startup checks of every root (dir mounts only): 0, or an errno-like
 * reason with *why naming the problem and *index the mount. */
int server_fs_root_check(const ServerFsMount *mounts, uint32_t count, const char **why, uint32_t *index);
#endif
