/* Peer controller and in-memory channels between fixed VM owners.
 * Only host buffers/control state cross threads. */
#ifndef GOGO_SERVER_PEER_BRIDGE_H
#define GOGO_SERVER_PEER_BRIDGE_H
#include "peer_network.h"
#include "budget.h"
#include "../include/gogo.h"
#include "../vm/actor.h"
#if GOGO_WIDE_IDENTITY
typedef struct ServerPeerBridge ServerPeerBridge;
/* Explicit capacity, also bounding historical domain IDs per session. */
#define SERVER_PEER_DOMAINS 32u
/* Queue, network and dispatch capacities come from the budget config; its
 * buffers are charged to nodes under process (optional; must outlive the
 * bridge). Validated with server_budget_config_check(frame_cost()).
 * shards: I/O threads, 1..SERVER_PEER_SHARDS_MAX (design docs/plans/
 * 2026-12-02-server-scaling-design.md §7). Each owns its connections from
 * the first byte and has its own TX inbox; with more than one, the TX,
 * network RX/TX and TLS budgets get one node per shard with the full
 * limits under a parent with the configured total. */
ServerResult server_peer_bridge_new(const ServerPeerConfig *, const ServerReactorConfig *,
                                    const ServerBudgetConfig *, ServerBudget *process,
                                    const uint32_t *domains, uint32_t count, uint32_t shards, ServerPeerBridge **out);
size_t server_peer_bridge_frame_cost(void); /* largest queued worker frame */
/* Before start: domains attached later do not stay alive for peers
 * (PeerDispatchConfig.passive; gogo-server's local mode). */
void server_peer_bridge_passive(ServerPeerBridge *);
/* VM memory each domain spends on its max-calls/max-watches tables. */
uint64_t server_peer_bridge_vm_tables(const ServerBudgetConfig *);
ServerResult server_peer_bridge_start(ServerPeerBridge *);
/* An I/O shard's thread once started (gogo-io, or gogo-ioN with several),
 * for placement; server_peer_bridge_thread is shard 0's. */
#include <pthread.h>
uint32_t server_peer_bridge_shards(const ServerPeerBridge *);
bool server_peer_bridge_shard_thread(ServerPeerBridge *, uint32_t shard, pthread_t *out);
bool server_peer_bridge_thread(ServerPeerBridge *, pthread_t *out);
void server_peer_bridge_free(ServerPeerBridge *); /* workers must be joined */
void server_peer_bridge_stop(ServerPeerBridge *);
void server_peer_bridge_join(ServerPeerBridge *); /* controller only, after stop */
/* Acknowledged (stats probe_ack) once every shard has seen it. */
ServerResult server_peer_bridge_probe(ServerPeerBridge *, uint64_t *);
/* Sums over the shards; probe_ack is the smallest shard acknowledgment. */
void server_peer_bridge_stats(ServerPeerBridge *, ServerReactorStats *);
struct ServerPeerShardStats;
void server_peer_bridge_shard_stats(ServerPeerBridge *, uint32_t shard, struct ServerPeerShardStats *);
void server_peer_bridge_network_stats(ServerPeerBridge *, ServerPeerNetworkStats *);
struct ServerLocalStats;
void server_peer_bridge_local_stats(ServerPeerBridge *, struct ServerLocalStats *);
struct ServerPeerQueueStats;
void server_peer_bridge_queue_stats(ServerPeerBridge *, struct ServerPeerQueueStats *);
struct ServerPeerDrainStats;
void server_peer_bridge_drain_stats(ServerPeerBridge *, struct ServerPeerDrainStats *);
struct ServerPeerEventStats;
void server_peer_bridge_event_stats(ServerPeerBridge *, struct ServerPeerEventStats *);
struct ServerPeerDomainInfo;
bool server_peer_bridge_domain_next(ServerPeerBridge *, uint32_t *, struct ServerPeerDomainInfo *);
int server_peer_bridge_resolve(ServerPeerBridge *, const char *, uint32_t, bool, struct ServerPeerDomainInfo *);
/* Live paged diagnostics snapshot; cursor indexes the current snapshot. */
bool server_peer_bridge_diag_next(ServerPeerBridge *, uint32_t *, ServerPeerDiag *);
struct ServerPeerNameInfo;
bool server_peer_bridge_name_next(ServerPeerBridge *, uint32_t *, struct ServerPeerNameInfo *);
void server_peer_bridge_identity(ServerPeerBridge *, uint32_t index, uint64_t boot, gogo_wide_identity *);
/* These operations run only on the corresponding VM owner. attach is
 * after load/before start; online is after binding main as the door. */
int server_peer_bridge_attach(ServerPeerBridge *, uint32_t index, Vm *, uint64_t boot);
void server_peer_bridge_online(ServerPeerBridge *, uint32_t index);
void server_peer_bridge_drain(ServerPeerBridge *, uint32_t index);
void server_peer_bridge_detach(ServerPeerBridge *, uint32_t index);
/* Application drain of an online domain instance: withdraws and locks Ready,
 * refuses new participants and notifies joined ones stage by stage. Repeated
 * calls keep the earliest absolute monotonic deadline. Both return the
 * participants still to acknowledge (closing a participant port counts as
 * acknowledging); drain_all covers every online domain (any thread), while
 * drain_begin runs on the domain's VM owner and also enables notification. */
uint32_t server_peer_bridge_drain_begin(ServerPeerBridge *, uint32_t index, uint64_t deadline_ms);
uint32_t server_peer_bridge_drain_all(ServerPeerBridge *, uint64_t deadline_ms);
uint32_t server_peer_bridge_drain_pending(ServerPeerBridge *, uint32_t index);
/* No reserved/queued remote send and no unconsumed local send from this
 * domain remains in host queues (accepted sends reached the network layer). */
bool server_peer_bridge_flushed(ServerPeerBridge *, uint32_t index);
int server_peer_bridge_fd(ServerPeerBridge *, uint32_t index);
bool server_peer_bridge_failed(ServerPeerBridge *);
extern const PortDriver server_peer_driver;
#endif
#endif
