#define _GNU_SOURCE
#include "worker.h"
#include "peer_network.h"
#include "peer_bridge.h"
#include "peer_host_fixture.h"
#include "term.h"
#include "image.h"
#include "opcodes.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#ifdef __linux__
#include <dirent.h>
#include <sched.h>
#endif

typedef struct Capture {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    char text[131072];
    size_t used;
    bool block, entered, release;
    const char *block_at;
} Capture;
typedef struct Node {
    HostFixture fixture;
    ServerRuntime *runtime;
    Capture capture;
    Peer128 id;
} Node;
/* GOGO_TEST_IO_THREADS: the I/O shards of every runtime these tests build
 * (design docs/plans/2026-12-02-server-scaling-design.md §9: the suites
 * also run with more than one). */
static uint32_t io_threads = 1;
static void runtime_defaults(ServerRuntimeConfig *c) { server_runtime_defaults(c); c->io_threads = io_threads; }
static uint64_t now(void) { struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t)); return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000; }
static void nap(void) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
static void capture(void *ctx, uint32_t domain, uint64_t boot, int stream, const char *data, size_t n) {
    (void)domain; (void)boot; (void)stream; Capture *c = ctx;
    pthread_mutex_lock(&c->mu);
    CHECK(n < sizeof c->text-c->used); memcpy(c->text+c->used, data, n); c->used += n; c->text[c->used] = 0;
    if (domain == 1 && c->block && strstr(c->text, c->block_at ? c->block_at : "block worker")) {
        c->entered = true;
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 15;
        while (!c->release) CHECK(!pthread_cond_timedwait(&c->cv, &c->mu, &until));
    }
    pthread_mutex_unlock(&c->mu);
}
static unsigned occurrences(Capture *c, const char *text) {
    pthread_mutex_lock(&c->mu);
    if (strstr(c->text, "FAIL") || strstr(c->text, "crashed")) fprintf(stderr, "worker output:\n%s\n", c->text);
    CHECK(!strstr(c->text, "FAIL") && !strstr(c->text, "crashed"));
    unsigned n = 0; for (const char *p = c->text; (p = strstr(p, text)); p += strlen(text)) n++;
    pthread_mutex_unlock(&c->mu); return n;
}
static void wait_text(Capture *c, const char *text) {
    uint64_t until = now()+12000;
    while (!occurrences(c, text)) {
        if (now() >= until) { fprintf(stderr, "waiting for %s; output:\n%s\n", text, c->text); abort(); }
        nap();
    }
}
static uint16_t free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(!bind(fd, (struct sockaddr *)&a, sizeof a)); socklen_t n = sizeof a;
    CHECK(!getsockname(fd, (struct sockaddr *)&a, &n)); CHECK(!close(fd)); return ntohs(a.sin_port);
}
static void setup_n(Node *nodes, unsigned count) {
    memset(nodes, 0, sizeof(Node)*count);
    for (unsigned i = 0; i < count; i++) {
        Node *n = &nodes[i]; fixture_new(&n->fixture); n->id.bytes[0] = (uint8_t)(i+1);
        char text[64], path[2048]; id_text(&n->id, text); fixture_path(&n->fixture, "peer.id", path); put_file(path, text, strlen(text));
        n->fixture.config.listen.port = n->fixture.config.advertise.port = free_port();
        strcpy(n->fixture.config.psk_file, nodes[0].fixture.key);
        CHECK(!pthread_mutex_init(&n->capture.mu, NULL)); CHECK(!pthread_cond_init(&n->capture.cv, NULL));
    }
    for (unsigned i = 0; i < count; i++) for (unsigned j = 0; j < count; j++) if (i != j) {
        ServerPeerConfig *c = &nodes[i].fixture.config;
        c->peers[c->peer_count++] = (ServerPeerSeed){nodes[j].id, nodes[j].fixture.config.listen};
    }
}
static void setup(Node nodes[3]) { setup_n(nodes, 3); }
/* second: optional mode for domain 2 (same target), else the defaults. */
static void start_modes(Node *n, const void *image, size_t bytes, const char *mode, const char *second,
                        const Peer128 *target, const ServerBudgetConfig *budget) {
    char target_text[33]; server_peer_id_format(target, target_text);
    ServerSetting settings[] = {{"test.mode", mode}, {"test.target", target_text}};
    ServerSetting probe_settings[] = {{"test.mode", second ? second : "probe"}, {"test.target", target_text}};
    ServerDomainConfig d[2];
    for (unsigned i = 0; i < 2; i++) {
        server_domain_defaults(&d[i]); d[i].id = i+1; d[i].image = image; d[i].image_bytes = bytes;
        if (!i) { d[i].settings = settings; d[i].setting_count = 2; }
        else if (second || !strcmp(mode, "credit-client")) { d[i].settings = probe_settings; d[i].setting_count = 2; }
    }
    ServerRuntimeConfig config; runtime_defaults(&config);
    config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
    if (budget) config.budget = *budget;
    CHECK(server_runtime_new(&config, d, 2, &n->runtime) == SERVER_OK);
    CHECK(server_runtime_start(n->runtime) == SERVER_OK);
}
static void start_budget(Node *n, const void *image, size_t bytes, const char *mode, const Peer128 *target,
                         const ServerBudgetConfig *budget) {
    start_modes(n, image, bytes, mode, NULL, target, budget);
}
static void start(Node *n, const void *image, size_t bytes, const char *mode, const Peer128 *target) {
    start_budget(n, image, bytes, mode, target, NULL);
}
static ServerDomainStats stats(Node *n, unsigned index) {
    ServerDomainStats s; CHECK(server_domain_stats(n->runtime, index, &s) == SERVER_OK); return s;
}
static void probe(Node *n, unsigned index) {
    uint64_t serial, until = now()+5000; ServerDomainStats s = stats(n, index);
    CHECK(server_domain_probe(n->runtime, index, s.boot, &serial) == SERVER_OK);
    while (stats(n, index).probe_ack < serial) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_io_probe(n->runtime, &serial) == SERVER_OK);
    ServerReactorStats io;
    do { server_runtime_io_stats(n->runtime, &io); CHECK(now() < until); nap(); } while (io.probe_ack < serial);
}
static void stop(Node *n) { server_runtime_free(n->runtime); n->runtime = NULL; }
static void finish_n(Node *nodes, unsigned count) {
    for (unsigned i = 0; i < count; i++) { stop(&nodes[i]); CHECK(!pthread_cond_destroy(&nodes[i].capture.cv)); CHECK(!pthread_mutex_destroy(&nodes[i].capture.mu)); }
    for (unsigned i = 0; i < count; i++) remove_tree(nodes[i].fixture.root);
}
static void finish(Node nodes[3]) { finish_n(nodes, 3); }
static void restart_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    start(&nodes[1], image, bytes, "serve", &nodes[0].id);
    start(&nodes[0], image, bytes, "client", &nodes[1].id);
    start(&nodes[2], image, bytes, "probe", &nodes[0].id);
    wait_text(&nodes[0].capture, "waiting 0"); wait_text(&nodes[2].capture, "probe ok");
    for (unsigned i = 0; i < 3; i++) {
        probe(&nodes[i], 1); ServerReactorStats io;
        uint64_t until = now()+5000;
        do { server_runtime_io_stats(nodes[i].runtime, &io); CHECK(now() < until); nap(); } while (io.active != 2);
        CHECK(io.active == 2); /* one connection per peer, not per domain */
    }
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[1], 0).state)) { CHECK(now() < until); nap(); }
    probe(&nodes[1], 1); probe(&nodes[2], 0);
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_STALE);
    wait_text(&nodes[0].capture, "recovered 0"); wait_text(&nodes[0].capture, "waiting 1");
    unsigned before = occurrences(&nodes[2].capture, "probe ok");
    stop(&nodes[1]); start(&nodes[1], image, bytes, "serve", &nodes[0].id);
    wait_text(&nodes[0].capture, "client pass");
    until = now()+5000;
    while (occurrences(&nodes[2].capture, "probe ok") <= before) { CHECK(now() < until); nap(); }
    for (unsigned i = 0; i < 3; i++) { probe(&nodes[i], 0); CHECK(stats(&nodes[i], 0).state != SERVER_DOMAIN_FAILED); }
    finish(nodes); puts("peer worker: domain restart, peer reboot, pending Call/Monitor/Link, stale identities, neighbour isolation PASS");
}
static void probes_continue(Node *clients, unsigned count, unsigned more) {
    unsigned before[8]; for (unsigned i = 0; i < count; i++) before[i] = occurrences(&clients[i].capture, "probe ok");
    uint64_t until = now()+10000;
    for (unsigned i = 0; i < count; i++)
        while (occurrences(&clients[i].capture, "probe ok") < before[i]+more) { CHECK(now() < until); nap(); }
}
/* A hub with four peers, all accepted (the hub has the highest ID): with
 * I/O shards its connections are spread over them, so the hub's domains
 * reply through several shards at once, and a client that reconnects
 * while the others keep calling is handed to a shard that is busy. */
static void hub_test(const void *image, size_t bytes) {
    Node nodes[5]; setup_n(nodes, 5); Node *hub = &nodes[4];
    start(hub, image, bytes, "serve", &nodes[0].id);
    for (unsigned i = 0; i < 4; i++) start(&nodes[i], image, bytes, "probe", &hub->id);
    for (unsigned i = 0; i < 4; i++) wait_text(&nodes[i].capture, "probe ok");
    probes_continue(nodes, 4, 3);
    uint32_t shards = server_runtime_io_shards(hub->runtime), used = 0; CHECK(shards == io_threads);
    for (uint32_t s = 0; s < shards; s++) {
        ServerPeerShardStats x; CHECK(server_runtime_io_shard_stats(hub->runtime, s, &x));
        if (x.connections) { used++; CHECK(x.rx_frames && x.tx_frames); }
    }
    CHECK(shards == 1 ? used == 1 : used >= 2); /* 4 accepts, weighted round robin */
    for (unsigned r = 0; r < 2; r++) {
        stop(&nodes[1]); start(&nodes[1], image, bytes, "probe", &hub->id);
        probes_continue(nodes, 4, 3);
    }
    for (unsigned i = 0; i < 5; i++) probe(&nodes[i], 0);
    finish_n(nodes, 5); puts("peer worker: a hub's peers over I/O shards, a reconnect handed to a busy shard PASS");
}
static void overflow_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); nodes[1].capture.block = true;
    start(&nodes[1], image, bytes, "blocked", &nodes[0].id);
    start(&nodes[0], image, bytes, "flood", &nodes[1].id);
    start(&nodes[2], image, bytes, "probe", &nodes[0].id);
    wait_text(&nodes[0].capture, "overflow pass"); wait_text(&nodes[2].capture, "probe ok");
    /* A blocked owner cannot ACK the old route. Control, I/O and the
     * unrelated peer/domain still make progress with RX admission fenced. */
    probe(&nodes[1], 1); probe(&nodes[2], 0); probe(&nodes[0], 1);
    pthread_mutex_lock(&nodes[1].capture.mu); CHECK(nodes[1].capture.entered);
    nodes[1].capture.release = true; pthread_cond_broadcast(&nodes[1].capture.cv); pthread_mutex_unlock(&nodes[1].capture.mu);
    probe(&nodes[1], 0); finish(nodes); puts("peer worker: bounded queue saturation and delayed owner cleanup PASS");
}
static void failed_start_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    ServerDomainConfig d[2];
    for (unsigned i = 0; i < 2; i++) {
        server_domain_defaults(&d[i]); d[i].id = i+1; d[i].image = image; d[i].image_bytes = bytes;
    }
    d[0].vm.mem_limit = 1024;
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &nodes[0].fixture.config;
    c.write = capture; c.ctx = &nodes[0].capture;
    /* Default dispatch tables cannot fit half of 1 KiB: startup rejects them. */
    const char *field;
    CHECK(server_runtime_new(&c, d, 2, &nodes[0].runtime) == SERVER_INVALID);
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_INVALID && strstr(field, "max-calls"));
    c.budget.max_calls = c.budget.max_watches = 1; /* tiny tables: the VM itself fails to start */
    CHECK(server_runtime_new(&c, d, 2, &nodes[0].runtime) == SERVER_OK);
    CHECK(server_runtime_start(nodes[0].runtime) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[0], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(stats(&nodes[0], 0).state == SERVER_DOMAIN_FAILED && stats(&nodes[0], 0).error);
    wait_text(&nodes[0].capture, "serving"); probe(&nodes[0], 1);
    CHECK(server_runtime_restart(nodes[0].runtime, 0) == SERVER_OK);
    while (!server_domain_terminal(stats(&nodes[0], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(stats(&nodes[0], 0).state == SERVER_DOMAIN_FAILED);
    finish(nodes); puts("peer worker: partial VM startup OOM and failed-domain restart cleanup PASS");
}
static void local_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); Node *n = &nodes[0]; n->fixture.config.peer_count = 0;
    ServerDomainConfig domains[3]; ServerSetting mode = {"test.mode", "local"};
    for (unsigned i = 0; i < 3; ++i) {
        server_domain_defaults(&domains[i]); domains[i].id = i+1;
        domains[i].image = image; domains[i].image_bytes = bytes;
    }
    domains[0].settings = &mode; domains[0].setting_count = 1;
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &n->fixture.config;
    c.write = capture; c.ctx = &n->capture;
    CHECK(server_runtime_new(&c, domains, 3, &n->runtime) == SERVER_OK);
    CHECK(server_runtime_start(n->runtime) == SERVER_OK);
    wait_text(&n->capture, "local basic pass"); wait_text(&n->capture, "local waiting");
    ServerLocalStats local; CHECK(server_runtime_local_stats(n->runtime, &local));
    CHECK(local.active_channels == 3 && local.sent_frames > 20 && local.sent_bytes && !local.rejected_frames);
    ServerPeerQueueStats queues; CHECK(server_runtime_peer_queue_stats(n->runtime, &queues));
    CHECK(!queues.channel_rejected && queues.held_frames <= 4*256 && queues.held_bytes <= 4*2*1024*1024);
    ServerReactorStats io; server_runtime_io_stats(n->runtime, &io);
    CHECK(!io.active && !io.rx_frames && !io.tx_bytes); /* no loopback transport */
    CHECK(server_domain_stop(n->runtime, 1, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(n, 1).state)) { CHECK(now() < until); nap(); }
    probe(n, 2);
    CHECK(server_runtime_restart(n->runtime, 1) == SERVER_OK);
    wait_text(&n->capture, "local restart pass");
    for (unsigned i = 0; i < 3; ++i) { probe(n, i); CHECK(stats(n, i).state != SERVER_DOMAIN_FAILED); }
    server_runtime_io_stats(n->runtime, &io); CHECK(!io.active && !io.rx_frames && !io.tx_bytes);
    finish(nodes); puts("peer worker: direct in-memory domains, Actor messages/signals and domain restart PASS");
}
static void credit_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    nodes[1].capture.block = nodes[0].capture.block = true;
    nodes[0].capture.block_at = "credit first batch";
    start(&nodes[1], image, bytes, "credit-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "credit-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "credit first batch");
    uint64_t until = now()+10000; ServerPeerQueueStats sender, receiver;
    do {
        CHECK(server_runtime_peer_queue_stats(nodes[1].runtime, &receiver)); CHECK(now() < until); nap();
    } while (receiver.held_frames < 48);
    pthread_mutex_lock(&nodes[0].capture.mu); nodes[0].capture.release = true;
    pthread_cond_broadcast(&nodes[0].capture.cv); pthread_mutex_unlock(&nodes[0].capture.mu);
    do {
        CHECK(server_runtime_peer_queue_stats(nodes[0].runtime, &sender));
        CHECK(server_runtime_peer_queue_stats(nodes[1].runtime, &receiver)); CHECK(now() < until); nap();
    } while (!sender.credit_waiting || receiver.held_frames < 60);
    unsigned before = occurrences(&nodes[0].capture, "probe ok");
    while (occurrences(&nodes[0].capture, "probe ok") == before) { CHECK(now() < until); nap(); }
    ServerPeerNetworkStats peers; CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers));
    CHECK(peers.active == 1 && !peers.disconnected); /* another channel on this same session progresses */
    pthread_mutex_lock(&nodes[1].capture.mu); CHECK(nodes[1].capture.entered); nodes[1].capture.release = true;
    pthread_cond_broadcast(&nodes[1].capture.cv); pthread_mutex_unlock(&nodes[1].capture.mu);
    wait_text(&nodes[0].capture, "credit pass");
    CHECK(server_runtime_peer_queue_stats(nodes[0].runtime, &sender)); CHECK(sender.credit_received >= 80);
    CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers)); CHECK(peers.active == 1 && !peers.disconnected);
    finish(nodes); puts("peer worker: wire credits pause/resume, FIFO and same-session channel progress PASS");
}
static void release_capture(Capture *c) {
    pthread_mutex_lock(&c->mu); CHECK(c->entered); c->release = true;
    pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu);
}
static void drain_test(const void *image, size_t bytes, bool timeout) {
    Node nodes[3]; setup(nodes);
    nodes[0].fixture.config.drain_ms = timeout ? 200 : 2000;
    nodes[1].capture.block = nodes[0].capture.block = true;
    nodes[0].capture.block_at = "drain first batch";
    start(&nodes[1], image, bytes, "credit-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "drain-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "drain first batch");
    uint64_t until = now()+10000; ServerPeerQueueStats sender, receiver;
    do { CHECK(server_runtime_peer_queue_stats(nodes[1].runtime, &receiver)); CHECK(now() < until); nap(); }
    while (receiver.held_frames < 48);
    release_capture(&nodes[0].capture); wait_text(&nodes[0].capture, "drain queued");
    do {
        CHECK(server_runtime_peer_queue_stats(nodes[0].runtime, &sender));
        CHECK(server_runtime_peer_queue_stats(nodes[1].runtime, &receiver)); CHECK(now() < until); nap();
    } while (!sender.credit_waiting || receiver.held_frames < 60);
    uint64_t begin = now(); server_runtime_stop(nodes[0].runtime);
    ServerPeerDrainStats first, final;
    CHECK(server_runtime_peer_drain_stats(nodes[0].runtime, &first) && first.started);
    server_runtime_stop(nodes[0].runtime);
    if (!timeout) release_capture(&nodes[1].capture);
    server_runtime_join(nodes[0].runtime);
    CHECK(server_runtime_peer_drain_stats(nodes[0].runtime, &final));
    CHECK(first.deadline_ms == final.deadline_ms && final.timed_out == timeout && final.done == !timeout);
    CHECK(now()-begin < 4000);
    if (timeout) {
        CHECK(now() >= first.deadline_ms && final.unflushed_frames > 0);
        release_capture(&nodes[1].capture);
    } else {
        CHECK(!final.unflushed_frames && !final.unflushed_wire_bytes);
        ServerPeerNetworkStats peers;
        do { CHECK(server_runtime_peer_stats(nodes[1].runtime, &peers)); CHECK(now() < until); nap(); }
        while (!peers.leave_received);
        CHECK(peers.leave_received == 1);
    }
    CHECK(server_runtime_peer_queue_stats(nodes[0].runtime, &sender) && !sender.held_frames && !sender.held_bytes);
    finish(nodes);
    puts(timeout ? "peer worker: absolute transport drain deadline and buffer reclamation PASS" :
        "peer worker: accepted credit-waiting sends drain after worker stop, then owner LEAVE PASS");
}
static void wait_no_subscribers(Node *n) {
    ServerPeerEventStats stats; uint64_t until = now()+5000;
    do { CHECK(server_runtime_peer_event_stats(n->runtime, &stats)); CHECK(now() < until); nap(); }
    while (stats.subscriptions);
    CHECK(stats.capacity == 512 && stats.journal_bytes > stats.capacity && !stats.exhausted);
}
static void factory_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    start(&nodes[1], image, bytes, "factory-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "factory-restart", &nodes[1].id);
    wait_text(&nodes[0].capture, "factory restart waiting");
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[1], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    wait_text(&nodes[0].capture, "factory pass");
    finish(nodes); puts("peer worker: factory key/load/affinity placement, bounded admission, owner cleanup and restart PASS");
}
static void events_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    strcpy(nodes[0].fixture.config.peer_name, "client"); strcpy(nodes[1].fixture.config.peer_name, "worker");
    start(&nodes[1], image, bytes, "events-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "events-restart", &nodes[1].id);
    wait_text(&nodes[0].capture, "events remote waiting");
    ServerPeerEventStats event; CHECK(server_runtime_peer_event_stats(nodes[0].runtime, &event) && event.subscriptions == 2);
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_OK);
    wait_text(&nodes[0].capture, "events remote down");
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[1], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    wait_text(&nodes[0].capture, "events local waiting");
    CHECK(server_domain_stop(nodes[0].runtime, 1, 1) == SERVER_OK);
    wait_text(&nodes[0].capture, "events local down");
    until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[0], 1).state)) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_restart(nodes[0].runtime, 1) == SERVER_OK);
    wait_text(&nodes[0].capture, "events pass"); wait_no_subscribers(&nodes[0]);
    CHECK(server_runtime_peer_event_stats(nodes[0].runtime, &event) && !event.lost_reads);
    finish(nodes); puts("peer worker: exact-instance event subscriptions, Ready/directory changes, domain restart and cleanup PASS");
}
static void events_gap_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); Node *n = &nodes[0]; n->fixture.config.peer_count = 0;
    n->capture.block = true; n->capture.block_at = "events paused";
    start(n, image, bytes, "events-gap", &n->id);
    wait_text(&n->capture, "event burst done");
    pthread_mutex_lock(&n->capture.mu); CHECK(n->capture.entered); n->capture.release = true;
    pthread_cond_signal(&n->capture.cv); pthread_mutex_unlock(&n->capture.mu);
    wait_text(&n->capture, "events gap pass"); wait_no_subscribers(n);
    ServerPeerEventStats event; CHECK(server_runtime_peer_event_stats(n->runtime, &event) && event.lost_reads == 2);
    finish(nodes); puts("peer worker: fixed event journal overflow reports a gap, stops observers and permits explicit resubscription PASS");
}
static void node_facade_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    strcpy(nodes[0].fixture.config.peer_name, "client"); strcpy(nodes[1].fixture.config.peer_name, "worker");
    start(&nodes[1], image, bytes, "node-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "node-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "node facade pass");
    finish(nodes); puts("peer worker: node facade registration, qualified lookup, topology and legacy mode rejection PASS");
}
static void node_anonymous_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); nodes[0].fixture.config.peer_count = 0;
    start(&nodes[0], image, bytes, "node-anonymous", &nodes[0].id);
    wait_text(&nodes[0].capture, "anonymous node pass"); finish(nodes);
    puts("peer worker: unnamed node Self/Nodes use qualified persistent PeerIDs PASS");
}
static void services_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    strcpy(nodes[0].fixture.config.peer_name, "client"); strcpy(nodes[1].fixture.config.peer_name, "worker");
    start(&nodes[1], image, bytes, "services-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "services-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "services pass");
    ServerPeerDomainInfo d;
    CHECK(server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) == GOGO_E_OK && d.directory);
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[1], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    do { CHECK(now() < until); nap(); }
    while (server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) != GOGO_E_OK || d.identity.domain_boot != 2);
    CHECK(!d.directory); /* no names or directory survive a VM restart */
    finish(nodes); puts("peer worker: public service directory, local/remote lookup, bounded names and lifecycle PASS");
}
static void status_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    strcpy(nodes[0].fixture.config.peer_name, "client"); strcpy(nodes[1].fixture.config.peer_name, "worker");
    start(&nodes[1], image, bytes, "status-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "status-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "status pass");
    ServerPeerDomainInfo d; CHECK(server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, true, &d) == GOGO_E_OK);
    CHECK(!d.local && d.status_known && d.business_ready && d.identity.domain_boot == 1);
    CHECK(!memcmp(d.identity.peer_id, nodes[1].id.bytes, 16));
    uint32_t cursor = 0, count = 0;
    while (server_runtime_peer_domain_next(nodes[0].runtime, &cursor, &d)) count++;
    CHECK(count == 4);
    CHECK(server_domain_stop(nodes[1].runtime, 0, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    while (!server_domain_terminal(stats(&nodes[1], 0).state)) { CHECK(now() < until); nap(); }
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    do { CHECK(now() < until); nap(); }
    while (server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) != GOGO_E_OK || d.identity.domain_boot != 2);
    CHECK(d.status_known && !d.business_ready);
    CHECK(server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, true, &d) == GOGO_E_BUSY);
    finish(nodes); puts("peer worker: named domains, paged status, independent readiness and restart reset PASS");
}
static void name_conflict_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    strcpy(nodes[0].fixture.config.peer_name, "client");
    strcpy(nodes[1].fixture.config.peer_name, "worker"); strcpy(nodes[2].fixture.config.peer_name, "worker");
    start(&nodes[1], image, bytes, "status-server", &nodes[0].id);
    start(&nodes[2], image, bytes, "status-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "conflict-client", &nodes[1].id);
    wait_text(&nodes[0].capture, "conflict pass");
    ServerPeerDomainInfo d; memset(&d, 0xa5, sizeof d); ServerPeerDomainInfo before = d;
    CHECK(server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) == GOGO_E_EXISTS);
    CHECK(!memcmp(&d, &before, sizeof d));
    ServerPeerNetworkStats peers; CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers));
    CHECK(peers.active == 2 && !peers.disconnected);
    uint32_t diag_cursor = 0, name_conflicts = 0, candidates = 0; ServerPeerDiag diag;
    while (server_runtime_peer_diag_next(nodes[0].runtime, &diag_cursor, &diag)) {
        if (diag.kind == SERVER_PEER_DIAG_CANDIDATE) { candidates++; CHECK(diag.state == SERVER_PEER_CAND_ACTIVE && diag.connected); }
        if (diag.kind != SERVER_PEER_DIAG_CONFLICT || diag.role != SERVER_PEER_CONFLICT_NAME) continue;
        name_conflicts++;
        CHECK(!strcmp(diag.name, "worker") && !strcmp(diag.other_name, "worker") && !peer128_equal(&diag.peer, &diag.other_peer));
        CHECK((peer128_equal(&diag.peer, &nodes[1].id) || peer128_equal(&diag.peer, &nodes[2].id)) &&
              (peer128_equal(&diag.other_peer, &nodes[1].id) || peer128_equal(&diag.other_peer, &nodes[2].id)));
    }
    CHECK(name_conflicts == 1 && candidates == 2);
    for (unsigned i = 0; i < 2; ++i) CHECK(server_domain_stop(nodes[2].runtime, i, 1) == SERVER_OK);
    uint64_t until = now()+5000;
    for (;;) {
        uint32_t cursor = 0, count = 0;
        while (server_runtime_peer_domain_next(nodes[0].runtime, &cursor, &d)) count++;
        if (count == 4) break;
        CHECK(now() < until); nap();
    }
    CHECK(server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) == GOGO_E_EXISTS);
    uint32_t cursor = 0, named = 0; ServerPeerNameInfo peer;
    while (server_runtime_peer_name_next(nodes[0].runtime, &cursor, &peer)) if (!strcmp(peer.name, "worker")) named++;
    CHECK(named == 2); /* an active peer keeps its name even with no domains */
    stop(&nodes[2]); until = now()+5000;
    do { CHECK(now() < until); nap(); }
    while (server_runtime_peer_resolve(nodes[0].runtime, "worker", 1, false, &d) != GOGO_E_OK);
    CHECK(!memcmp(d.identity.peer_id, nodes[1].id.bytes, 16));
    probe(&nodes[1], 0); finish(nodes);
    puts("peer worker: duplicate owner names remain connected, explicit IDs work, LEAVE clears conflict PASS");
}
static void status_high_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); Node *n = &nodes[0]; n->fixture.config.peer_count = 0;
    strcpy(n->fixture.config.peer_name, "worker");
    ServerSetting mode = {"test.mode", "status-high"}; ServerDomainConfig d; server_domain_defaults(&d);
    d.id = UINT32_MAX; d.image = image; d.image_bytes = bytes; d.settings = &mode; d.setting_count = 1;
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &n->fixture.config; c.write = capture; c.ctx = &n->capture;
    CHECK(server_runtime_new(&c, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
    wait_text(&n->capture, "high status pass"); finish(nodes);
    puts("peer worker: full uint32 domain identity in status and named resolution PASS");
}
static bool budget_node(Node *n, const char *name, ServerBudgetStats *out) {
    uint32_t cursor = 0;
    while (server_runtime_budget_next(n->runtime, &cursor, out)) if (!strcmp(out->name, name)) return true;
    return false;
}
/* One sample: children sum to the process node, and bridge queue nodes equal
 * the inboxes' own byte counts. Charges move leaf-first, so equality is only
 * expected at quiescent points; callers retry until it holds. */
static bool budget_consistent(Node *n) {
    uint32_t cursor = 0; ServerBudgetStats s, process = {0}; size_t children = 0, queues = 0;
    while (server_runtime_budget_next(n->runtime, &cursor, &s)) {
        CHECK(s.used_bytes <= s.limits.bytes && s.peak_bytes <= s.limits.bytes && s.used_items <= s.limits.items);
        if (!s.parent[0]) process = s;
        else if (strcmp(s.parent, "process")) {
            /* An I/O shard's node under its parent: "net.rx.1" under "net.rx". */
            size_t len = strlen(s.parent); CHECK(!strncmp(s.name, s.parent, len) && s.name[len] == '.');
        } else {
            children += s.used_bytes;
            if (!strcmp(s.name, "bridge.tx") || !strncmp(s.name, "domain.", 7)) queues += s.used_bytes;
        }
    }
    ServerPeerQueueStats q; CHECK(server_runtime_peer_queue_stats(n->runtime, &q));
    return !strcmp(process.name, "process") && process.used_bytes == children && queues == q.held_bytes;
}
static void budget_settled(Node *n) {
    uint64_t until = now()+5000;
    while (!budget_consistent(n)) { CHECK(now() < until); nap(); }
}
static void budget_zero(Node *n) {
    uint32_t cursor = 0; ServerBudgetStats s; unsigned nodes = 0;
    while (server_runtime_budget_next(n->runtime, &cursor, &s)) {
        if (s.used_bytes || s.used_items) fprintf(stderr, "budget %s still holds %zu bytes\n", s.name, s.used_bytes);
        CHECK(!s.used_bytes && !s.used_items); nodes++;
    }
    /* After join the transport has freed net.* (and tls/discovery) nodes;
     * freeing aborts on a leaked charge. The queue nodes remain until free. */
    CHECK(nodes >= 4);
}
/* Configured capacities reach the enforcing queues; every charge is owned by
 * a live buffer during RPC traffic and returns to zero after stop. */
static void budget_ownership_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    ServerBudgetConfig b; server_budget_config_defaults(&b);
    const char *items[] = { "process-bytes=64m", "domain-rx-items=128", "domain-rx-bytes=1m", "bridge-tx-items=200",
        "bridge-tx-bytes=1536k", "channel-items=48", "channel-bytes=200k", "net-rx-items=2048", "net-rx-bytes=8m",
        "net-tx-items=4096", "net-tx-bytes=16m", "connection-tx-bytes=128k", "max-calls=512", "max-watches=1024" };
    for (unsigned i = 0; i < sizeof items/sizeof *items; i++) CHECK(server_budget_config_set(&b, items[i], NULL) == SERVER_OK);
    start(&nodes[1], image, bytes, "serve", &nodes[0].id);
    start_budget(&nodes[0], image, bytes, "probe", &nodes[1].id, &b);
    wait_text(&nodes[0].capture, "probe ok");
    struct { const char *name; size_t limit, items, control; } expect[] = {
        {"process", 64u<<20, SERVER_BUDGET_UNLIMITED, 8u<<20}, {"bridge.tx", 1536u<<10, 200, 0},
        {"domain.1.rx", 1u<<20, 128, 0}, {"domain.2.rx", 1u<<20, 128, 0},
        {"net.rx", 8u<<20, 2048, 1u<<20}, {"net.tx", 16u<<20, 4096, 2u<<20} };
    for (unsigned i = 0; i < sizeof expect/sizeof *expect; i++) {
        ServerBudgetStats s; CHECK(budget_node(&nodes[0], expect[i].name, &s));
        CHECK(s.limits.bytes == expect[i].limit && s.limits.items == expect[i].items && s.limits.control_bytes == expect[i].control);
    }
    /* Several I/O shards (design §7.4): each shard's TX, net.rx and net.tx
     * node has the full limits, under a parent with the configured total. */
    uint32_t shards = server_runtime_io_shards(nodes[0].runtime);
    for (uint32_t x = 0; shards > 1 && x < shards; ++x) for (unsigned i = 0; i < sizeof expect/sizeof *expect; i++) {
        if (strcmp(expect[i].name, "bridge.tx") && strncmp(expect[i].name, "net.", 4)) continue;
        char name[32]; snprintf(name, sizeof name, "%s.%u", expect[i].name, x);
        ServerBudgetStats s; CHECK(budget_node(&nodes[0], name, &s) && !strcmp(s.parent, expect[i].name));
        CHECK(s.limits.bytes == expect[i].limit && s.limits.items == expect[i].items && s.limits.control_bytes == expect[i].control);
    }
    ServerBudgetStats s; CHECK(!budget_node(&nodes[0], "tls", &s)); /* HMAC: no TLS sessions */
    CHECK(budget_node(&nodes[0], "blocking", &s) && !strcmp(s.parent, "process") && s.limits.bytes == 1u << 20);
    unsigned before = occurrences(&nodes[0].capture, "probe ok"); uint64_t until = now()+5000;
    while (occurrences(&nodes[0].capture, "probe ok") < before+3) { CHECK(now() < until); nap(); }
    budget_settled(&nodes[0]); budget_settled(&nodes[1]);
    CHECK(budget_node(&nodes[0], "net.tx", &s) && s.peak_bytes);
    /* The probe is acknowledged once every shard has seen it (design §7.2). */
    uint64_t serial; CHECK(server_runtime_io_probe(nodes[0].runtime, &serial) == SERVER_OK);
    for (until = now()+5000;;) {
        ServerReactorStats io; server_runtime_io_stats(nodes[0].runtime, &io); bool all = true;
        for (uint32_t x = 0; x < shards; ++x) {
            ServerPeerShardStats st; CHECK(server_runtime_io_shard_stats(nodes[0].runtime, x, &st));
            if (st.probe_ack < serial) all = false;
            CHECK(io.probe_ack <= st.probe_ack || io.probe_ack < serial);
        }
        if (all && io.probe_ack >= serial) break;
        CHECK(now() < until); nap();
    }
    CHECK(budget_node(&nodes[1], "domain.2.rx", &s) && s.peak_bytes); /* RPC requests were charged */
    ServerBudgetRefusal r; CHECK(!server_runtime_budget_refusal(nodes[0].runtime, &r));
    server_runtime_stop(nodes[0].runtime); server_runtime_join(nodes[0].runtime);
    budget_zero(&nodes[0]);
    server_runtime_stop(nodes[1].runtime); server_runtime_join(nodes[1].runtime);
    budget_zero(&nodes[1]);
    finish(nodes); puts("peer worker: configured budgets reach their queues, charges follow buffers and return to zero PASS");
}
/* A process cap below the channel limits ends the flooded session with a
 * process refusal; control (probes, heartbeats, credit, the unrelated peer)
 * keeps progressing, and every charge is returned at teardown. */
static void budget_pressure_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); nodes[1].capture.block = true;
    ServerBudgetConfig b; server_budget_config_defaults(&b);
    CHECK(server_budget_config_set(&b, "process-bytes=160k", NULL) == SERVER_OK);
    start(&nodes[1], image, bytes, "blocked", &nodes[0].id);
    start_budget(&nodes[0], image, bytes, "flood", &nodes[1].id, &b);
    start(&nodes[2], image, bytes, "probe", &nodes[0].id);
    wait_text(&nodes[0].capture, "overflow pass"); wait_text(&nodes[2].capture, "probe ok");
    ServerBudgetStats process; CHECK(budget_node(&nodes[0], "process", &process));
    CHECK(process.refused_data && process.peak_bytes <= process.limits.bytes);
    CHECK(process.peak_bytes > process.limits.bytes-process.limits.control_bytes-server_peer_bridge_frame_cost());
    ServerPeerQueueStats q; CHECK(server_runtime_peer_queue_stats(nodes[0].runtime, &q));
    CHECK(q.budget_rejected && q.fenced_full && !q.channel_rejected);
    ServerBudgetRefusal r; CHECK(server_runtime_budget_refusal(nodes[0].runtime, &r));
    CHECK(!strcmp(r.node, "process") && r.budget_class == SERVER_BUDGET_DATA);
    /* Control still progresses on the pressured process and its peers. */
    probe(&nodes[0], 0); probe(&nodes[0], 1); probe(&nodes[2], 0);
    unsigned before = occurrences(&nodes[2].capture, "probe ok"); uint64_t until = now()+5000;
    while (occurrences(&nodes[2].capture, "probe ok") < before+2) { CHECK(now() < until); nap(); }
    ServerPeerNetworkStats peers; CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers));
    CHECK(peers.active >= 1 && !peers.heartbeat_timeouts);
    budget_settled(&nodes[0]);
    release_capture(&nodes[1].capture);
    server_runtime_stop(nodes[0].runtime); server_runtime_join(nodes[0].runtime);
    budget_zero(&nodes[0]);
    finish(nodes); puts("peer worker: process cap ends the flooded session with a reason while control progresses PASS");
}
/* Inbound and outbound data pressure together under a process cap: node 1
 * floods node 0's blocked domain while node 0 floods node 3. Inbound Actor
 * frames are DATA, so they cannot take the control reserve: no control
 * reservation is refused, heartbeats keep the sessions alive and the
 * unrelated peer (node 2) keeps completing RPCs to node 0. */
static void budget_inbound_test(const void *image, size_t bytes) {
    Node nodes[4]; setup_n(nodes, 4); nodes[0].capture.block = true;
    ServerBudgetConfig b; server_budget_config_defaults(&b);
    CHECK(server_budget_config_set(&b, "process-bytes=160k", NULL) == SERVER_OK);
    start(&nodes[3], image, bytes, "serve", &nodes[0].id);
    start_modes(&nodes[0], image, bytes, "blocked", "flood", &nodes[3].id, &b);
    start(&nodes[1], image, bytes, "flood", &nodes[0].id);
    start(&nodes[2], image, bytes, "probe", &nodes[0].id);
    wait_text(&nodes[0].capture, "overflow pass"); wait_text(&nodes[1].capture, "overflow pass");
    wait_text(&nodes[2].capture, "probe ok");
    unsigned before = occurrences(&nodes[2].capture, "probe ok"); uint64_t until = now()+5000;
    while (occurrences(&nodes[2].capture, "probe ok") < before+3) { CHECK(now() < until); nap(); }
    ServerBudgetStats process, rx; CHECK(budget_node(&nodes[0], "process", &process) && budget_node(&nodes[0], "net.rx", &rx));
    CHECK(process.refused_data && !process.refused_control && !rx.refused_control);
    CHECK(process.peak_bytes <= process.limits.bytes && rx.limits.control_bytes == rx.limits.bytes/8);
    ServerPeerNetworkStats peers;
    for (unsigned i = 0; i < 3; i += 2) {
        CHECK(server_runtime_peer_stats(nodes[i].runtime, &peers)); CHECK(!peers.heartbeat_timeouts);
    }
    probe(&nodes[0], 1); probe(&nodes[2], 0);
    release_capture(&nodes[0].capture);
    server_runtime_stop(nodes[0].runtime); server_runtime_join(nodes[0].runtime);
    budget_zero(&nodes[0]);
    finish_n(nodes, 4); puts("peer worker: inbound and outbound floods under a process cap leave control and an unrelated peer alive PASS");
}
/* Startup validation of budgets that could never admit: a TLS session must
 * fit the control reserve, dispatch tables must fit VM memory and a total
 * cannot cover an uncapped VM. */
static void budget_validation_test(void) {
    ServerPeerConfig peer; memset(&peer, 0, sizeof peer); ServerDomainConfig d[2]; const char *field;
    for (unsigned i = 0; i < 2; i++) server_domain_defaults(&d[i]);
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &peer;
    CHECK(server_budget_config_set(&c.budget, "process-bytes=160k", NULL) == SERVER_OK);
    peer.security = PEER_HMAC;
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_OK);
    peer.security = PEER_TLS; /* 20 KiB reserve < 64 KiB per session */
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_INVALID);
    CHECK(strstr(field, "process-control-bytes") && strstr(field, "tls-connection-bytes"));
    CHECK(server_budget_config_set(&c.budget, "process-bytes=1m", NULL) == SERVER_OK);
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_OK); /* 128 KiB reserve */
    CHECK(server_budget_config_set(&c.budget, "tls-connection-bytes=124k", NULL) == SERVER_OK);
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_INVALID); /* no room for handshake frames */
    CHECK(server_budget_config_set(&c.budget, "tls-connection-bytes=64k", NULL) == SERVER_OK);
    CHECK(server_budget_config_set(&c.budget, "max-watches=1048576", NULL) == SERVER_OK);
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_INVALID && strstr(field, "max-watches"));
    d[0].vm.mem_limit = 0; d[1].vm.mem_limit = 0; /* uncapped VMs take any table size */
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_OK);
    CHECK(server_budget_config_set(&c.budget, "total-bytes=1g", NULL) == SERVER_OK);
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_INVALID && strstr(field, "total-bytes"));
    d[0].vm.mem_limit = d[1].vm.mem_limit = 64u<<20; c.budget.max_watches = 4096;
    CHECK(server_runtime_budget_check(&c, d, 2, &field) == SERVER_OK);
    puts("peer worker: budget startup validation (TLS reserve, VM tables, uncapped total) PASS");
}
/* Minimal valid image whose requirement list is n driver names followed by
 * wide_identity last (as the compiler orders it) when wide is set. */
static uint32_t *requirements_image(unsigned n, bool wide, size_t *bytes) {
    unsigned total = n + (wide ? 1 : 0), nc = 3 + n * 4u + (wide ? 6u : 0u); /* "drvNN": 4 words; wide_identity: 6 */
    unsigned cmap = (nc + 31) / 32, words = 11 + nc + 1 + cmap + 1 + total + 1 + 2;
    uint32_t *w = calloc(words, 4); CHECK(w);
    w[0] = IMAGE_MAGIC; w[1] = IMAGE_VERSION; w[2] = 1; w[4] = nc; w[5] = 1; w[9] = 4u << 16;
    uint32_t *c = w + 11, at = 0, offsets[64]; CHECK(total < 64);
    uint32_t *bits = w + 11 + nc + 1;
    c[at] = hdr_make(3, K_STRING); c[at+1] = 4; memcpy(c+at+2, "main", 4); bits[0] |= 1; at += 3;
    for (unsigned i = 0; i < total; i++) {
        char name[16]; int len = i < n ? snprintf(name, sizeof name, "drv%02u", i) : snprintf(name, sizeof name, "wide_identity");
        uint32_t size = 2 + ((uint32_t)len + 3) / 4;
        bits[at / 32] |= 1u << (at % 32); offsets[i] = at;
        c[at] = hdr_make(size, K_STRING); c[at+1] = (uint32_t)len; memcpy(c+at+2, name, (size_t)len); at += size;
    }
    CHECK(at == nc);
    uint32_t pos = 11 + nc; w[pos] = OP_MAKE(OP_RET, 0, 0, 0); pos += 1 + cmap;
    w[pos++] = total; for (unsigned i = 0; i < total; i++) w[pos++] = offsets[i];
    w[pos++] = 1; pos += 2; CHECK(pos == words);
    *bytes = words * 4u; return w;
}
/* A compact-profile image never starts in a wide peer runtime. */
static void compact_image_test(const void *wide, size_t wide_bytes) {
    const char *path = getenv("GOGO_PEER_COMPACT_IMAGE"); CHECK(path);
    FILE *f = fopen(path, "rb"); CHECK(f); CHECK(!fseek(f, 0, SEEK_END)); long n = ftell(f); CHECK(n > 0); rewind(f);
    void *image = malloc((size_t)n); CHECK(image && fread(image, 1, (size_t)n, f) == (size_t)n); fclose(f);
    CHECK(!server_image_wide(image, (size_t)n) && server_image_wide(wide, wide_bytes));
    CHECK(!server_image_wide(image, 8) && !server_image_wide(NULL, 0));
    for (unsigned n = 0; n <= 40; n += (n < 18 ? 1 : 11)) { /* wide_identity after 16+ driver names */
        size_t size; uint32_t *built = requirements_image(n, true, &size);
        gogo_name first; uint32_t count;
        CHECK(gogo_image_requires(built, size, &first, 1, &count) == GOGO_OK && count == n + 1);
        CHECK(server_image_wide(built, size)); free(built);
        built = requirements_image(n, false, &size); CHECK(!server_image_wide(built, size)); free(built);
    }
    Node nodes[3]; setup(nodes); ServerDomainConfig d[2];
    for (unsigned i = 0; i < 2; i++) {
        server_domain_defaults(&d[i]); d[i].id = i+1; d[i].image = i ? image : wide; d[i].image_bytes = i ? (size_t)n : wide_bytes;
    }
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &nodes[0].fixture.config;
    c.write = capture; c.ctx = &nodes[0].capture;
    nodes[0].runtime = (ServerRuntime *)&c;
    CHECK(server_runtime_new(&c, d, 2, &nodes[0].runtime) == SERVER_INVALID && !nodes[0].runtime);
    free(image); finish(nodes);
    puts("peer worker: compact-profile image refused at setup PASS");
}
static void wait_terminal(Node *n, unsigned index) {
    uint64_t until = now()+10000;
    while (!server_domain_terminal(stats(n, index).state)) { CHECK(now() < until); nap(); }
}
static void wait_lifecycle(Node *n, unsigned index, ServerLifecycle at_least) {
    uint64_t until = now()+10000;
    while (stats(n, index).lifecycle < at_least) { CHECK(now() < until); nap(); }
}
/* Domain drain and controlled rebuild: Ready withdrawn and observed remotely,
 * the in-flight Call completes, new work and factory Create are refused with
 * Closed, stages run in order (main, then the factory waiting for its child),
 * the domain stops before its deadline; the rebuilt boot rejects old PIDs and
 * receives no replay. Budgets return to zero. */
static void lifecycle_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    start(&nodes[1], image, bytes, "lifecycle-server", &nodes[0].id);
    start(&nodes[0], image, bytes, "lifecycle-client", &nodes[1].id);
    wait_text(&nodes[1].capture, "lifecycle slow accepted");
    ServerDomainStats s = stats(&nodes[1], 0);
    CHECK(s.boot == 1 && s.lifecycle == SERVER_LIFECYCLE_RUNNING && !s.drain_deadline_ms);
    CHECK(server_domain_drain(nodes[1].runtime, 0, 2, 3000) == SERVER_STALE);
    uint64_t begin = now();
    CHECK(server_domain_drain(nodes[1].runtime, 0, 1, 4000) == SERVER_OK);
    CHECK(server_domain_drain(nodes[1].runtime, 0, 1, 60000) == SERVER_OK); /* cannot extend */
    wait_lifecycle(&nodes[1], 0, SERVER_LIFECYCLE_DRAINING);
    s = stats(&nodes[1], 0); CHECK(s.drain_deadline_ms && s.drain_deadline_ms <= begin+4000+50);
    wait_terminal(&nodes[1], 0);
    s = stats(&nodes[1], 0);
    CHECK(s.state == SERVER_DOMAIN_STOPPED && s.lifecycle == SERVER_LIFECYCLE_STOPPED && !s.error);
    CHECK(!s.drain_timed_out && !s.drain_pending && now()-begin < 4000);
    CHECK(now()-begin >= 300); /* stage 0 waited for the in-flight reply */
    CHECK(server_domain_drain(nodes[1].runtime, 0, 1, 0) == SERVER_CLOSED);
    CHECK(stats(&nodes[1], 1).lifecycle == SERVER_LIFECYCLE_RUNNING); /* other domain unaffected */
    wait_text(&nodes[1].capture, "lifecycle acknowledged"); wait_text(&nodes[0].capture, "lifecycle down");
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    wait_text(&nodes[0].capture, "lifecycle pass 2");
    CHECK(stats(&nodes[1], 0).boot == 2 && stats(&nodes[1], 0).lifecycle == SERVER_LIFECYCLE_RUNNING);
    for (unsigned i = 0; i < 2; ++i) {
        budget_settled(&nodes[i]);
        server_runtime_stop(nodes[i].runtime); server_runtime_join(nodes[i].runtime); budget_zero(&nodes[i]);
    }
    finish(nodes);
    puts("peer worker: domain drain withdraws Ready, completes in-flight Calls, refuses new work/Create, rebuilds without replay PASS");
}
/* Deadlines: a participant that never acknowledges, an Actor trapping exits
 * (it survived Shutdown) and a CPU-bound Actor all end with the VM teardown
 * at the deadline, for a domain drain and for a process stop. In the process
 * stop a peer observes the Ready withdrawal before the owner LEAVE. */
static void lifecycle_deadline_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    nodes[1].fixture.config.app_drain_ms = 700;
    start(&nodes[1], image, bytes, "lifecycle-stuck", &nodes[0].id);
    start(&nodes[0], image, bytes, "lifecycle-watch", &nodes[1].id);
    wait_text(&nodes[1].capture, "lifecycle trap survived"); wait_text(&nodes[0].capture, "lifecycle watching 1");
    uint64_t begin = now();
    CHECK(server_domain_drain(nodes[1].runtime, 0, 1, 300) == SERVER_OK);
    wait_terminal(&nodes[1], 0);
    ServerDomainStats s = stats(&nodes[1], 0);
    CHECK(s.state == SERVER_DOMAIN_STOPPED && s.drain_timed_out && s.drain_pending == 1);
    CHECK(now()-begin >= 290 && now()-begin < 3000);
    wait_text(&nodes[1].capture, "lifecycle stuck notified");
    wait_text(&nodes[0].capture, "lifecycle ready withdrawn 1"); wait_text(&nodes[0].capture, "lifecycle remote down 1");
    CHECK(server_runtime_restart(nodes[1].runtime, 0) == SERVER_OK);
    wait_text(&nodes[0].capture, "lifecycle watching 2");
    ServerPeerNetworkStats peers; CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers) && !peers.leave_received);
    begin = now(); server_runtime_stop(nodes[1].runtime);
    ServerPeerDrainStats drain; CHECK(server_runtime_peer_drain_stats(nodes[1].runtime, &drain));
    CHECK(drain.app_started && !drain.started && drain.app_deadline_ms);
    server_runtime_stop(nodes[1].runtime); /* repeated: same deadline */
    ServerPeerDrainStats again; CHECK(server_runtime_peer_drain_stats(nodes[1].runtime, &again));
    CHECK(again.app_deadline_ms == drain.app_deadline_ms);
    CHECK(server_runtime_restart(nodes[1].runtime, 1) == SERVER_CLOSED);
    wait_text(&nodes[0].capture, "lifecycle ready withdrawn 2");
    /* The stuck participant holds the application phase until its deadline:
     * no LEAVE can precede it (checked only while a slow run is still early). */
    CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers)); ServerDomainStats held = stats(&nodes[1], 0);
    if (now() < drain.app_deadline_ms) { CHECK(!peers.leave_received); CHECK(held.lifecycle <= SERVER_LIFECYCLE_DRAINING); }
    wait_lifecycle(&nodes[1], 1, SERVER_LIFECYCLE_QUIESCED); CHECK(!stats(&nodes[1], 1).drain_timed_out);
    server_runtime_join(nodes[1].runtime);
    CHECK(now()-begin >= 690 && now()-begin < 4000);
    CHECK(server_runtime_peer_drain_stats(nodes[1].runtime, &drain));
    CHECK(drain.app_started && drain.app_timed_out && drain.app_pending == 1 && drain.started && drain.done && !drain.timed_out);
    s = stats(&nodes[1], 0); CHECK(s.state == SERVER_DOMAIN_STOPPED && s.boot == 2 && s.drain_timed_out && s.drain_pending == 1);
    s = stats(&nodes[1], 1); CHECK(s.state == SERVER_DOMAIN_STOPPED && !s.drain_timed_out && !s.drain_pending);
    budget_zero(&nodes[1]);
    uint64_t until = now()+5000;
    do { CHECK(server_runtime_peer_stats(nodes[0].runtime, &peers)); CHECK(now() < until); nap(); } while (!peers.leave_received);
    CHECK(peers.leave_received == 1);
    /* Event order at the peer: the Ready withdrawal precedes the LEAVE's Down. */
    wait_text(&nodes[0].capture, "lifecycle remote down 2");
    pthread_mutex_lock(&nodes[0].capture.mu);
    const char *withdrawn = strstr(nodes[0].capture.text, "lifecycle ready withdrawn 2"), *down = strstr(nodes[0].capture.text, "lifecycle remote down 2");
    CHECK(withdrawn && down && withdrawn < down); pthread_mutex_unlock(&nodes[0].capture.mu);
    finish(nodes);
    puts("peer worker: drain deadline tears down stuck, trap-exit and busy Actors; Ready withdrawn before LEAVE PASS");
}
static volatile sig_atomic_t signal_hits;
static pthread_t signal_thread;
static void signal_hit(int sig) { (void)sig; signal_hits++; signal_thread = pthread_self(); }
/* Runtime threads block asynchronous signals whatever the caller's mask,
 * including workers created by a later rebuild: a process signal stays
 * pending until the controller accepts it. */
static void signal_mask_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes);
    struct sigaction action = {0}, old; action.sa_handler = signal_hit; sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGUSR1, &action, &old));
    sigset_t usr1; sigemptyset(&usr1); sigaddset(&usr1, SIGUSR1);
    CHECK(!pthread_sigmask(SIG_UNBLOCK, &usr1, NULL)); /* like the CLI after start */
    start(&nodes[0], image, bytes, "serve", &nodes[1].id);
    wait_text(&nodes[0].capture, "serving"); probe(&nodes[0], 0);
    CHECK(server_domain_drain(nodes[0].runtime, 0, 1, 1000) == SERVER_OK);
    wait_terminal(&nodes[0], 0);
    CHECK(server_runtime_restart(nodes[0].runtime, 0) == SERVER_OK);
    probe(&nodes[0], 0); CHECK(stats(&nodes[0], 0).boot == 2);
    CHECK(!pthread_sigmask(SIG_BLOCK, &usr1, NULL));
    signal_hits = 0; CHECK(!kill(getpid(), SIGUSR1));
    for (unsigned i = 0; i < 100; ++i) nap();
    CHECK(signal_hits == 0); /* no worker or I/O thread accepted it */
    CHECK(!pthread_sigmask(SIG_UNBLOCK, &usr1, NULL));
    uint64_t until = now()+2000; while (!signal_hits) { CHECK(now() < until); nap(); }
    CHECK(signal_hits == 1 && pthread_equal(signal_thread, pthread_self()));
    CHECK(!sigaction(SIGUSR1, &old, NULL));
    finish(nodes); puts("peer worker: runtime and rebuilt worker threads leave process signals to the controller PASS");
}
/* Resolver for resolve_budget_test: names starting "slow" block until
 * released; anything else answers at once. Static: outlives the pool. */
static struct { pthread_mutex_t mu; pthread_cond_t cv; bool release; } slow_resolver = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false };
static int budget_resolve(void *ctx, const char *name, uint32_t *ip, size_t cap, size_t *count) {
    (void)ctx; (void)cap;
    if (!strncmp(name, "slow", 4)) {
        pthread_mutex_lock(&slow_resolver.mu);
        while (!slow_resolver.release) pthread_cond_wait(&slow_resolver.cv, &slow_resolver.mu);
        pthread_mutex_unlock(&slow_resolver.mu);
    }
    ip[0] = 0x0a000009u; *count = 1; return 0;
}
static const ServerResolveHook budget_hook = { budget_resolve, NULL };
/* The pool's tasks are charged to a "blocking" child of the process node.
 * Its own byte bound refuses as Busy (attributed to "blocking"); the
 * process cap refuses as NoMemory (attributed to "process"); every charge
 * returns to zero after stop. */
static void resolve_budget_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); Node *n = &nodes[0]; n->fixture.config.peer_count = 0;
    ServerSetting mode = {"test.mode", "resolve-budget"}; ServerDomainConfig d; server_domain_defaults(&d);
    d.id = 1; d.image = image; d.image_bytes = bytes; d.settings = &mode; d.setting_count = 1;
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &n->fixture.config; c.write = capture; c.ctx = &n->capture;
    CHECK(server_budget_config_set(&c.budget, "process-bytes=1m", NULL) == SERVER_OK);
    c.resolve = &budget_hook;
    size_t one = server_blocking_task_cost(SERVER_RESOLVE_NAME_MAX, SERVER_RESOLVE_ADDRESSES * 4u);
    ServerRuntime *none = NULL; c.blocking.max_bytes = one - 1; /* cannot hold one lookup */
    CHECK(server_runtime_new(&c, &d, 1, &none) == SERVER_INVALID && !none);
    c.blocking.max_bytes = one; /* exactly one long lookup */
    CHECK(server_runtime_new(&c, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
    ServerBudgetStats s; CHECK(budget_node(n, "blocking", &s));
    CHECK(!strcmp(s.parent, "process") && s.limits.bytes == one && s.limits.items == c.blocking.client_tasks + c.blocking.threads);
    wait_text(&n->capture, "budget busy");
    CHECK(budget_node(n, "blocking", &s) && s.refused_data >= 1 && s.used_items == 1);
    ServerBudgetRefusal refusal; CHECK(server_runtime_budget_refusal(n->runtime, &refusal) && !strcmp(refusal.node, "blocking"));
    /* Free the pool's bytes, then keep the process node's DATA room below
     * one lookup: top it up as the program's lookups return their bytes. */
    pthread_mutex_lock(&slow_resolver.mu); slow_resolver.release = true;
    pthread_cond_broadcast(&slow_resolver.cv); pthread_mutex_unlock(&slow_resolver.mu);
    wait_text(&n->capture, "budget slow done");
    ServerBudget *process = server_runtime_budget(n->runtime); size_t held = 0; uint64_t until = now()+12000;
    while (!occurrences(&n->capture, "budget nomemory")) {
        for (size_t step = (size_t)1 << 20; step >= 64; step /= 2)
            while (server_budget_reserve(process, SERVER_BUDGET_DATA, step, 0) == SERVER_OK) held += step;
        CHECK(now() < until); nap();
    }
    CHECK(server_runtime_budget_refusal(n->runtime, &refusal) && !strcmp(refusal.node, "process"));
    server_budget_release(process, held, 0);
    wait_text(&n->capture, "budget resolved");
    server_runtime_stop(n->runtime); server_runtime_join(n->runtime);
    budget_zero(n);
    finish(nodes);
    puts("peer worker: blocking pool charged to its budget node; Busy vs NoMemory refusals PASS");
}
static void resolve_test(const void *image, size_t bytes) {
    Node nodes[3]; setup(nodes); Node *n = &nodes[0]; n->fixture.config.peer_count = 0;
    ServerSetting mode = {"test.mode", "resolve"}; ServerDomainConfig d; server_domain_defaults(&d);
    d.id = 1; d.image = image; d.image_bytes = bytes; d.settings = &mode; d.setting_count = 1;
    ServerRuntimeConfig c; runtime_defaults(&c); c.peer = &n->fixture.config; c.write = capture; c.ctx = &n->capture;
    CHECK(server_runtime_new(&c, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
    wait_text(&n->capture, "resolve pass");
    ServerBlockingStats s; server_runtime_blocking_stats(n->runtime, &s);
    CHECK(s.taken == 1 && s.refused_argument == 0);
    finish(nodes);
    puts("peer worker: host name resolution on the blocking pool PASS");
}
/* --io-cpu in peer mode: a list the host refuses is refused by new, before
 * gogo-io starts or the listener binds; gogo-io runs on the listed CPU
 * (Linux). */
static void io_cpu_refused(const void *image, size_t bytes) {
    Node nodes[1]; setup_n(nodes, 1); Node *n = &nodes[0];
    ServerDomainConfig d; server_domain_defaults(&d); d.id = 1; d.image = image; d.image_bytes = bytes;
    ServerRuntimeConfig config; runtime_defaults(&config);
    config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
#ifdef __linux__
    cpu_set_t mask; CHECK(sched_getaffinity(0, sizeof mask, &mask) == 0);
    int outside = -1; for (int i = 0; i < 1024 && outside < 0; i++) if (i >= CPU_SETSIZE || !CPU_ISSET(i, &mask)) outside = i;
    char text[16]; snprintf(text, sizeof text, "%d", outside);
    CHECK(server_cpu_list_parse(text, &config.io_cpus));
#else
    CHECK(server_cpu_list_parse("0", &config.io_cpus));
#endif
    CHECK(server_runtime_new(&config, &d, 1, &n->runtime) == SERVER_INVALID && !n->runtime);
    /* A shard list for a shard that does not exist is refused too. */
    runtime_defaults(&config); config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
    config.io_threads = 2; CHECK(server_cpu_list_parse("0", &config.io_shard_cpus[2]));
    CHECK(server_runtime_new(&config, &d, 1, &n->runtime) == SERVER_INVALID && !n->runtime);
    config.io_threads = SERVER_IO_THREADS_MAX+1; memset(config.io_shard_cpus, 0, sizeof config.io_shard_cpus);
    CHECK(server_runtime_new(&config, &d, 1, &n->runtime) == SERVER_INVALID && !n->runtime);
    /* The listen port was never bound: a plain socket can take it. */
    int fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(n->fixture.config.listen.port)};
    CHECK(!bind(fd, (struct sockaddr *)&a, sizeof a)); close(fd);
    finish_n(nodes, 1); puts("peer worker: an unusable --io-cpu list is refused before gogo-io starts PASS");
}
static void io_cpu_test(const void *image, size_t bytes) {
    io_cpu_refused(image, bytes);
#ifdef __linux__
    Node nodes[1]; setup_n(nodes, 1); Node *n = &nodes[0];
    cpu_set_t mask; CHECK(sched_getaffinity(0, sizeof mask, &mask) == 0);
    int cpu = -1; for (int i = CPU_SETSIZE-1; i >= 0 && cpu < 0; i--) if (CPU_ISSET(i, &mask)) cpu = i;
    char want[16]; snprintf(want, sizeof want, "%d", cpu);
    ServerDomainConfig d; server_domain_defaults(&d); d.id = 1; d.image = image; d.image_bytes = bytes;
    ServerSetting idle = {"test.mode", "local"}; d.settings = &idle; d.setting_count = 1;
    ServerRuntimeConfig config; runtime_defaults(&config);
    config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
    config.io_threads = 1;
    CHECK(server_cpu_list_parse(want, &config.io_cpus));
    CHECK(server_runtime_new(&config, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
    DIR *dir = opendir("/proc/self/task"); CHECK(dir); bool found = false;
    for (struct dirent *t; (t = readdir(dir));) {
        char path[300], line[256]; snprintf(path, sizeof path, "/proc/self/task/%s/comm", t->d_name);
        FILE *f = fopen(path, "r"); if (!f) continue;
        bool io = fgets(line, sizeof line, f) && !strncmp(line, "gogo-io", 7); fclose(f);
        if (!io) continue;
        snprintf(path, sizeof path, "/proc/self/task/%s/status", t->d_name); f = fopen(path, "r"); CHECK(f);
        while (fgets(line, sizeof line, f)) if (!strncmp(line, "Cpus_allowed_list:", 18)) {
            char *v = line+18; while (*v == ' ' || *v == '\t') v++; v[strcspn(v, "\n")] = 0;
            CHECK(!strcmp(v, want)); found = true;
        }
        fclose(f);
    }
    closedir(dir); CHECK(found);
    finish_n(nodes, 1);
    /* One list per shard: gogo-io0 and gogo-io1 each run on their own. */
    int other = -1; for (int i = cpu-1; i >= 0 && other < 0; i--) if (CPU_ISSET(i, &mask)) other = i;
    if (other >= 0) {
        setup_n(nodes, 1); n = &nodes[0];
        runtime_defaults(&config); config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
        config.io_threads = 2; char lists[2][16]; snprintf(lists[0], 16, "%d", cpu); snprintf(lists[1], 16, "%d", other);
        CHECK(server_cpu_list_parse(lists[0], &config.io_shard_cpus[0]) && server_cpu_list_parse(lists[1], &config.io_shard_cpus[1]));
        CHECK(server_runtime_new(&config, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
        unsigned pinned = 0; dir = opendir("/proc/self/task"); CHECK(dir);
        for (struct dirent *t; (t = readdir(dir));) {
            char path[300], line[256]; snprintf(path, sizeof path, "/proc/self/task/%s/comm", t->d_name);
            FILE *f = fopen(path, "r"); if (!f) continue;
            int shard = -1; if (fgets(line, sizeof line, f) && !strncmp(line, "gogo-io", 7) && line[7] >= '0' && line[7] <= '1') shard = line[7]-'0';
            fclose(f); if (shard < 0) continue;
            snprintf(path, sizeof path, "/proc/self/task/%s/status", t->d_name); f = fopen(path, "r"); CHECK(f);
            while (fgets(line, sizeof line, f)) if (!strncmp(line, "Cpus_allowed_list:", 18)) {
                char *v = line+18; while (*v == ' ' || *v == '\t') v++; v[strcspn(v, "\n")] = 0;
                CHECK(!strcmp(v, lists[shard])); pinned |= 1u << shard;
            }
            fclose(f);
        }
        closedir(dir); CHECK(pinned == 3);
        finish_n(nodes, 1);
    }
    puts("peer worker: --io-cpu pins gogo-io, one list per I/O shard PASS");
#else
    (void)image; (void)bytes; puts("peer worker: --io-cpu skipped (Linux-only binding)");
#endif
}
int main(void) {
    const char *path = getenv("GOGO_PEER_WORKER_IMAGE"), *shards = getenv("GOGO_TEST_IO_THREADS"); CHECK(path);
    if (shards) { io_threads = (uint32_t)strtoul(shards, NULL, 10); CHECK(io_threads >= 1 && io_threads <= SERVER_IO_THREADS_MAX); }
    printf("peer worker: %u I/O shard(s)\n", io_threads);
    FILE *f = fopen(path, "rb"); CHECK(f); CHECK(!fseek(f, 0, SEEK_END)); long n = ftell(f); CHECK(n > 0); rewind(f);
    void *image = malloc((size_t)n); CHECK(image && fread(image, 1, (size_t)n, f) == (size_t)n); fclose(f);
    compact_image_test(image, (size_t)n);
    local_test(image, (size_t)n); credit_test(image, (size_t)n); failed_start_test(image, (size_t)n);
    restart_test(image, (size_t)n); hub_test(image, (size_t)n); overflow_test(image, (size_t)n);
    drain_test(image, (size_t)n, false); drain_test(image, (size_t)n, true);
    events_test(image, (size_t)n); events_gap_test(image, (size_t)n);
    factory_test(image, (size_t)n);
    node_anonymous_test(image, (size_t)n); node_facade_test(image, (size_t)n); services_test(image, (size_t)n); status_test(image, (size_t)n); name_conflict_test(image, (size_t)n); status_high_test(image, (size_t)n);
    budget_ownership_test(image, (size_t)n); budget_pressure_test(image, (size_t)n);
    budget_inbound_test(image, (size_t)n); budget_validation_test();
    lifecycle_test(image, (size_t)n); lifecycle_deadline_test(image, (size_t)n);
    signal_mask_test(image, (size_t)n);
    resolve_test(image, (size_t)n);
    resolve_budget_test(image, (size_t)n);
    io_cpu_test(image, (size_t)n);
    free(image); return 0;
}
