/* Hierarchical host-buffer budgets for the server runtime. A node charges
 * itself and every ancestor, or nothing. Owners reserve BEFORE allocating
 * and release AFTER the memory is freed, so a node's usage is an upper bound
 * on the live host buffers it accounts for. Nodes never touch a VM. */
#ifndef GOGO_SERVER_BUDGET_H
#define GOGO_SERVER_BUDGET_H
#include "inbox.h"

typedef struct ServerBudget ServerBudget;
/* DATA may not cut into any level's control reserve; CONTROL may. Control
 * is the traffic that lets a session or the process make terminal progress:
 * transport handshakes, heartbeats, credit grants, LEAVE and connection
 * admission. Ordinary Actor payloads are DATA. */
typedef enum ServerBudgetClass { SERVER_BUDGET_DATA, SERVER_BUDGET_CONTROL } ServerBudgetClass;

#define SERVER_BUDGET_UNLIMITED SIZE_MAX
#define SERVER_BUDGET_NAME 32u
typedef struct ServerBudgetLimits {
    size_t bytes, items;                 /* SERVER_BUDGET_UNLIMITED disables a limit */
    size_t control_bytes, control_items; /* headroom DATA may not use; below its limit */
} ServerBudgetLimits;

typedef struct ServerBudgetStats {
    char name[SERVER_BUDGET_NAME], parent[SERVER_BUDGET_NAME];
    ServerBudgetLimits limits;
    size_t used_bytes, used_items, peak_bytes, peak_items;
    uint64_t refused_data, refused_control; /* refusals attributed to THIS node */
} ServerBudgetStats;

/* The most recent refusal anywhere in a tree: which node, for which class. */
typedef struct ServerBudgetRefusal {
    char node[SERVER_BUDGET_NAME];
    ServerBudgetClass budget_class;
    size_t bytes;
    uint64_t serial; /* total refusals in the tree; zero means none yet */
} ServerBudgetRefusal;

/* Creation, free and enumeration take one tree mutex; reserve and release
 * are lock-free (one CAS per level, rolled back on refusal), so they may be
 * called under an inbox or reactor lock. A concurrent rollback can refuse a
 * reservation that would have fit, but only within one frame of a limit;
 * nothing ever exceeds a limit. A NULL parent makes a new tree root. The
 * name is copied (truncated to 31 bytes). A child must be freed before its
 * parent and only after every charge is released; free aborts otherwise. */
ServerResult server_budget_new(ServerBudget *parent, const char *name, const ServerBudgetLimits *limits,
                               ServerBudget **out);
void server_budget_free(ServerBudget *budget);
/* SERVER_OK or SERVER_FULL; FULL changes no counter except the refusal
 * count of the refusing node and the tree's last refusal. Zero bytes and
 * zero items reserve nothing and always succeed. NULL budget: always OK. */
ServerResult server_budget_reserve(ServerBudget *budget, ServerBudgetClass budget_class, size_t bytes, size_t items);
void server_budget_release(ServerBudget *budget, size_t bytes, size_t items);
/* Records a refusal decided by the owner's own equivalent limit check, so
 * every refusal is attributed to exactly one node. NULL budget: no-op. */
void server_budget_refused(ServerBudget *budget, ServerBudgetClass budget_class, size_t bytes);
void server_budget_stats(ServerBudget *budget, ServerBudgetStats *out);
ServerBudget *server_budget_parent(ServerBudget *budget);
/* Thread-safe live enumeration of a tree in creation order; cursor starts
 * at 0. Any node of the tree may be passed. False ends the enumeration. */
bool server_budget_next(ServerBudget *tree, uint32_t *cursor, ServerBudgetStats *out);
bool server_budget_last_refusal(ServerBudget *tree, ServerBudgetRefusal *out);
const char *server_budget_class_name(ServerBudgetClass budget_class);

/* Host-runtime capacities (design §9.1/§10). Every queue keeps its own
 * limit; all of them, TLS sessions and discovery storage are also charged
 * to one process node. Defaults equal the previous compile-time constants,
 * with no process cap, so behaviour is unchanged unless configured. */
typedef struct ServerBudgetConfig {
    size_t process_bytes;         /* host-buffer cap; UNLIMITED by default */
    size_t process_control_bytes; /* headroom for control; UNLIMITED ("auto") = process_bytes/8 */
    size_t total_bytes;           /* optional: VM limits + host cap; 0 = unchecked */
    size_t domain_rx_items, domain_rx_bytes;   /* each worker RX inbox: 256, 2 MiB */
    size_t bridge_tx_items, bridge_tx_bytes;   /* process TX to the I/O owner: 256, 2 MiB */
    size_t channel_items, channel_bytes;       /* each logical channel: 64, 256 KiB */
    size_t net_rx_items, net_rx_bytes;         /* network RX inbox: 4096, 16 MiB; 1/8 control */
    size_t net_tx_items, net_tx_bytes;         /* socket TX (peer runtime): 8192, 32 MiB */
    size_t connection_tx_bytes;                /* each peer connection's TX */
    size_t tls_connection_bytes;               /* charged per TLS session: 64 KiB */
    /* Not host buffers: per-domain dispatch tables in VM memory (--memory-mb). */
    size_t max_calls, max_watches;             /* per domain: 1024, 4096 */
} ServerBudgetConfig;
void server_budget_config_defaults(ServerBudgetConfig *config);
/* One KEY=VALUE item. Values are decimal with an optional k, m or g binary
 * suffix (byte keys only); process-bytes also accepts "unlimited" and
 * process-control-bytes "auto" (process-bytes/8), both stored as SIZE_MAX.
 * On failure the config is unchanged and *field names the offending key. */
ServerResult server_budget_config_set(ServerBudgetConfig *config, const char *item, const char **field);
/* All keys as KEY=VALUE lines; returns the length that was needed. */
size_t server_budget_config_format(const ServerBudgetConfig *config, char *out, size_t size);
/* Structural checks. frame_cost is the largest single queued frame. */
ServerResult server_budget_config_check(const ServerBudgetConfig *config, size_t frame_cost, const char **field);
/* Effective process-node limits: control headroom resolved. */
ServerBudgetLimits server_budget_config_process(const ServerBudgetConfig *config);
#endif
