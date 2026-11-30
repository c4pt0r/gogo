#define _GNU_SOURCE
#include "worker.h"
#include "peer_network.h"
#include "peer_host_fixture.h"
#include "term.h"
#include "image.h"
#include "opcodes.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <time.h>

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
static void setup(Node nodes[3]) {
    memset(nodes, 0, sizeof(Node)*3);
    for (unsigned i = 0; i < 3; i++) {
        Node *n = &nodes[i]; fixture_new(&n->fixture); n->id.bytes[0] = (uint8_t)(i+1);
        char text[64], path[2048]; id_text(&n->id, text); fixture_path(&n->fixture, "peer.id", path); put_file(path, text, strlen(text));
        n->fixture.config.listen.port = n->fixture.config.advertise.port = free_port();
        strcpy(n->fixture.config.psk_file, nodes[0].fixture.key);
        CHECK(!pthread_mutex_init(&n->capture.mu, NULL)); CHECK(!pthread_cond_init(&n->capture.cv, NULL));
    }
    for (unsigned i = 0; i < 3; i++) for (unsigned j = 0; j < 3; j++) if (i != j) {
        ServerPeerConfig *c = &nodes[i].fixture.config;
        c->peers[c->peer_count++] = (ServerPeerSeed){nodes[j].id, nodes[j].fixture.config.listen};
    }
}
static void start(Node *n, const void *image, size_t bytes, const char *mode, const Peer128 *target) {
    char target_text[33]; server_peer_id_format(target, target_text);
    ServerSetting settings[] = {{"test.mode", mode}, {"test.target", target_text}};
    ServerSetting probe_settings[] = {{"test.mode", "probe"}, {"test.target", target_text}};
    ServerDomainConfig d[2];
    for (unsigned i = 0; i < 2; i++) {
        server_domain_defaults(&d[i]); d[i].id = i+1; d[i].image = image; d[i].image_bytes = bytes;
        if (!i) { d[i].settings = settings; d[i].setting_count = 2; }
        else if (!strcmp(mode, "credit-client")) { d[i].settings = probe_settings; d[i].setting_count = 2; }
    }
    ServerRuntimeConfig config; server_runtime_defaults(&config);
    config.peer = &n->fixture.config; config.write = capture; config.ctx = &n->capture;
    CHECK(server_runtime_new(&config, d, 2, &n->runtime) == SERVER_OK);
    CHECK(server_runtime_start(n->runtime) == SERVER_OK);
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
static void finish(Node nodes[3]) {
    for (unsigned i = 0; i < 3; i++) { stop(&nodes[i]); CHECK(!pthread_cond_destroy(&nodes[i].capture.cv)); CHECK(!pthread_mutex_destroy(&nodes[i].capture.mu)); }
    for (unsigned i = 0; i < 3; i++) remove_tree(nodes[i].fixture.root);
}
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
    ServerRuntimeConfig c; server_runtime_defaults(&c); c.peer = &nodes[0].fixture.config;
    c.write = capture; c.ctx = &nodes[0].capture;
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
    ServerRuntimeConfig c; server_runtime_defaults(&c); c.peer = &n->fixture.config;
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
    ServerRuntimeConfig c; server_runtime_defaults(&c); c.peer = &n->fixture.config; c.write = capture; c.ctx = &n->capture;
    CHECK(server_runtime_new(&c, &d, 1, &n->runtime) == SERVER_OK && server_runtime_start(n->runtime) == SERVER_OK);
    wait_text(&n->capture, "high status pass"); finish(nodes);
    puts("peer worker: full uint32 domain identity in status and named resolution PASS");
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
    ServerRuntimeConfig c; server_runtime_defaults(&c); c.peer = &nodes[0].fixture.config;
    c.write = capture; c.ctx = &nodes[0].capture;
    nodes[0].runtime = (ServerRuntime *)&c;
    CHECK(server_runtime_new(&c, d, 2, &nodes[0].runtime) == SERVER_INVALID && !nodes[0].runtime);
    free(image); finish(nodes);
    puts("peer worker: compact-profile image refused at setup PASS");
}
int main(void) {
    const char *path = getenv("GOGO_PEER_WORKER_IMAGE"); CHECK(path);
    FILE *f = fopen(path, "rb"); CHECK(f); CHECK(!fseek(f, 0, SEEK_END)); long n = ftell(f); CHECK(n > 0); rewind(f);
    void *image = malloc((size_t)n); CHECK(image && fread(image, 1, (size_t)n, f) == (size_t)n); fclose(f);
    compact_image_test(image, (size_t)n);
    local_test(image, (size_t)n); credit_test(image, (size_t)n); failed_start_test(image, (size_t)n);
    restart_test(image, (size_t)n); overflow_test(image, (size_t)n);
    drain_test(image, (size_t)n, false); drain_test(image, (size_t)n, true);
    events_test(image, (size_t)n); events_gap_test(image, (size_t)n);
    factory_test(image, (size_t)n);
    node_anonymous_test(image, (size_t)n); node_facade_test(image, (size_t)n); services_test(image, (size_t)n); status_test(image, (size_t)n); name_conflict_test(image, (size_t)n); status_high_test(image, (size_t)n);
    free(image); return 0;
}
