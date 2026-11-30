#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_host_fixture.h"
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

static const char valid_config[] =
    "# independent, explicit static peer inputs\n"
    "cluster=123456789abcdef0123456789abcdef0\n"
    "state-dir=/var/lib/gogo/one\nlisten=0.0.0.0:4371\nadvertise=127.0.0.1:4371\n"
    "security=experimental-hmac\npsk-file=/var/lib/gogo/key\n"
    "peer=10000000000000000000000000000000@127.0.0.1:4372\n";
static void test_config(void) {
    ServerPeerConfig c, untouched; memset(&untouched, 0xa5, sizeof untouched);
    ServerPeerError e;
    CHECK(server_peer_config_parse(valid_config, sizeof valid_config-1, &c, &e) == SERVER_OK);
    CHECK(c.peer_count == 1 && c.peers[0].id.bytes[0] == 16 && c.max_pending == 64);
    CHECK(c.listen.port == 4371 && c.listen.ip[0] == 0 && c.handshake_ms == 5000);
    CHECK(c.heartbeat_ms == 1000 && c.heartbeat_timeout_ms == 5000 && c.drain_ms == 1000 && c.app_drain_ms == 5000);
    static const char *const bad[] = {
        "cluster=123456789abcdef0123456789abcdef0\n", "security=experimental-hmac\n", "unknown=secret\n",
        "peer=10000000000000000000000000000000@127.0.0.1:4373\n",
        "peer=20000000000000000000000000000000@127.0.0.1:4372\n",
        "peer=20000000000000000000000000000000@127.0.0.1:4371\n",
        "peer=20000000000000000000000000000000@0.0.0.0:4374\n",
        "peer=20000000000000000000000000000000@224.0.0.1:4374\n",
        "peer=20000000000000000000000000000000@localhost:4374\n",
        "peer=20000000000000000000000000000000@127.0.0.1:65536\n",
        "peer=00000000000000000000000000000000@127.0.0.1:4374\n",
        "max-pending=257\n", "max-pending=0\n", "connect-ms=-1\n", "handshake-ms=60001\n",
        "connect-ms=99999999999999999999999\n", "peer=x@y\n",
        "heartbeat-ms=0\n", "heartbeat-ms=60001\n", "heartbeat-timeout-ms=-1\n",
        "heartbeat-timeout-ms=60001\n", "heartbeat-ms=20\nheartbeat-ms=30\n",
        "drain-ms=0\n", "drain-ms=60001\n", "drain-ms=100\ndrain-ms=200\n",
        "app-drain-ms=0\n", "app-drain-ms=600001\n", "app-drain-ms=100\napp-drain-ms=200\n"
    };
    for (unsigned i = 0; i < sizeof bad/sizeof *bad; i++) {
        char buf[2048]; snprintf(buf, sizeof buf, "%s%s", valid_config, bad[i]); c = untouched;
        CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_INVALID && e.field && e.line);
        CHECK(!memcmp(&c, &untouched, sizeof c));
    }
    char buf[2048]; snprintf(buf, sizeof buf, "%s", valid_config);
    snprintf(buf, sizeof buf, "%speer-name=worker-a\n", valid_config);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_OK && !strcmp(c.peer_name, "worker-a"));
    snprintf(buf, sizeof buf, "%sdrain-ms=250\n", valid_config);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_OK && c.drain_ms == 250);
    c.drain_ms = 0; CHECK(server_peer_config_validate(&c, &e) == SERVER_OK);
    c.drain_ms = 60001; CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID && !strcmp(e.field, "drain-ms"));
    snprintf(buf, sizeof buf, "%sapp-drain-ms=600000\n", valid_config);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_OK && c.app_drain_ms == 600000);
    c.app_drain_ms = 0; CHECK(server_peer_config_validate(&c, &e) == SERVER_OK);
    c.app_drain_ms = 600001; CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID && !strcmp(e.field, "app-drain-ms"));
    snprintf(buf, sizeof buf, "%s", valid_config);
    char *mode = strstr(buf, "experimental-hmac"); memcpy(mode, "tls              ", 17);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_INVALID && !strcmp(e.field, "security"));
    CHECK(server_peer_config_parse("cluster=x", 9, &c, &e) == SERVER_INVALID);
    CHECK(server_peer_config_parse(valid_config, sizeof valid_config, &c, &e) == SERVER_INVALID); /* embedded NUL */
    CHECK(server_peer_config_parse(valid_config, SERVER_PEER_CONFIG_BYTES+1, &c, &e) == SERVER_INVALID);
    memset(buf, 'x', sizeof buf);
    CHECK(server_peer_config_parse(buf, sizeof buf, &c, &e) == SERVER_INVALID && e.line == 1);
    CHECK(server_peer_config_parse(valid_config, sizeof valid_config-1, &c, &e) == SERVER_OK);
    snprintf(buf, sizeof buf, "%sheartbeat-ms=50\nheartbeat-timeout-ms=500\n", valid_config);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_OK && c.heartbeat_ms == 50 && c.heartbeat_timeout_ms == 500);
    snprintf(buf, sizeof buf, "%sheartbeat-ms=5000\nheartbeat-timeout-ms=5000\n", valid_config);
    CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_INVALID && !strcmp(e.field, "heartbeat-timeout-ms"));
    c.heartbeat_ms = c.heartbeat_timeout_ms = 0;
    CHECK(server_peer_config_validate(&c, &e) == SERVER_OK); /* programmatic defaults */
    c.heartbeat_timeout_ms = 500;
    CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    c.heartbeat_ms = 50;
    static const char *const bad_paths[] = {"/", "/tmp/state/", "/tmp//state", "/tmp/./state", "/tmp/state/.."};
    for (unsigned i = 0; i < sizeof bad_paths/sizeof *bad_paths; i++) {
        strcpy(c.state_dir, bad_paths[i]); CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    }
    strcpy(c.state_dir, "relative"); CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    memset(c.state_dir, 'x', sizeof c.state_dir); CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    Peer128 id = {{1}}, before = id; char text[33]; server_peer_id_format(&id, text);
    CHECK(server_peer_id_parse(text, &id) && peer128_equal(&id, &before));
    CHECK(!server_peer_id_parse("00000000000000000000000000000000", &id) && peer128_equal(&id, &before));
    HostFixture f; fixture_new(&f); char path[2048]; snprintf(path, sizeof path, "%s/config", f.root);
    put_file(path, valid_config, sizeof valid_config-1);
    CHECK(server_peer_config_load(path, &c, &e) == SERVER_OK);
    CHECK(!chmod(path, 0666)); CHECK(server_peer_config_load(path, &c, &e) == SERVER_IO && e.system_errno == EACCES);
    CHECK(!unlink(path) && !symlink(f.key, path)); CHECK(server_peer_config_load(path, &c, &e) == SERVER_IO);
    CHECK(!unlink(path) && !mkfifo(path, 0600));
    CHECK(server_peer_config_load(path, &c, &e) == SERVER_IO); /* must not block */
    remove_tree(f.root);
}
static void test_config_capacity(void) {
    char *text = calloc(1, SERVER_PEER_CONFIG_BYTES+1); CHECK(text);
    strcpy(text, valid_config); size_t n = strlen(text);
    for (unsigned i = 1; i < SERVER_PEER_LIMIT; i++) {
        Peer128 id = {{0}}; id.bytes[14] = (uint8_t)(i >> 8); id.bytes[15] = (uint8_t)i;
        char hex[33]; server_peer_id_format(&id, hex);
        n += (size_t)snprintf(text+n, SERVER_PEER_CONFIG_BYTES+1-n, "peer=%s@127.0.0.1:%u\n", hex, 5000+i);
    }
    ServerPeerConfig c; ServerPeerError e;
    CHECK(server_peer_config_parse(text, n, &c, &e) == SERVER_OK && c.peer_count == SERVER_PEER_LIMIT);
    n += (size_t)snprintf(text+n, SERVER_PEER_CONFIG_BYTES+1-n, "peer=99000000000000000000000000000000@127.0.0.1:6000\n");
    CHECK(server_peer_config_parse(text, n, &c, &e) == SERVER_INVALID && !strcmp(e.field, "peer"));
    free(text);
}
static void test_identity(void) {
    HostFixture f; fixture_new(&f); ServerPeerHost *h = open_host(&f.config), *other = (void *)1;
    Peer128 id = *server_peer_host_id(h), boot = *server_peer_host_boot(h); ServerPeerError e;
    CHECK(peer128_valid(&id) && peer128_valid(&boot) && !peer128_equal(&id, &boot));
    CHECK(server_peer_host_open(&f.config, &other, &e) == SERVER_BUSY && !other);
    char path[2048]; fixture_path(&f, "peer.id", path); struct stat before, after;
    CHECK(!stat(path, &before) && (before.st_mode & 0777) == 0600);
    server_peer_host_close(h);
    for (unsigned i = 0; i < 16; i++) {
        h = open_host(&f.config);
        CHECK(peer128_equal(&id, server_peer_host_id(h)) && !peer128_equal(&boot, server_peer_host_boot(h)));
        CHECK(!stat(path, &after) && before.st_ino == after.st_ino);
        boot = *server_peer_host_boot(h); server_peer_host_close(h);
    }
    /* Equivalent paths lock the same inode. A prior crash's publication
     * temp hardlink preserves the identity rather than forcing a reset. */
    char tmp[2048]; fixture_path(&f, "peer.id.tmp.crash", tmp); CHECK(!link(path, tmp));
    h = open_host(&f.config); CHECK(peer128_equal(&id, server_peer_host_id(h))); server_peer_host_close(h);
    f.config.peer_count = 1; f.config.peers[0] = (ServerPeerSeed){id, {{127,0,0,1},4372}};
    CHECK(server_peer_host_open(&f.config, &other, &e) == SERVER_INVALID && !strcmp(e.field, "peer-self") && !other);
    CHECK(!stat(path, &after) && before.st_ino == after.st_ino);
    remove_tree(f.root);
}
static void expect_open_failure(HostFixture *f, const char *field) {
    ServerPeerHost *h = (void *)1; ServerPeerError e;
    CHECK(server_peer_host_open(&f->config, &h, &e) == SERVER_IO && !h && e.system_errno);
    CHECK(!strcmp(e.field, field));
}
static void test_files(void) {
    HostFixture f; fixture_new(&f); char path[2048], other[2048];
    CHECK(!chmod(f.key, 0644)); expect_open_failure(&f, "psk-file"); CHECK(!chmod(f.key, 0600));
    CHECK(!chmod(f.config.state_dir, 0755)); expect_open_failure(&f, "state-dir"); CHECK(!chmod(f.config.state_dir, 0700));
    fixture_path(&f, "peer.id", path); put_file(path, "broken", 6); expect_open_failure(&f, "peer.id");
    struct stat before, after; CHECK(!stat(path, &before)); expect_open_failure(&f, "peer.id");
    CHECK(!stat(path, &after) && before.st_ino == after.st_ino && after.st_size == 6);
    CHECK(!unlink(path) && !symlink(f.key, path)); expect_open_failure(&f, "peer.id");
    CHECK(!unlink(path) && !mkfifo(path, 0600)); expect_open_failure(&f, "peer.id"); CHECK(!unlink(path));
    fixture_path(&f, "peer.lock", path); CHECK(!unlink(path) && !symlink(f.key, path)); expect_open_failure(&f, "identity-lock"); CHECK(!unlink(path));
    snprintf(other, sizeof other, "%s/key-link", f.root); CHECK(!link(f.key, other)); expect_open_failure(&f, "psk-file"); CHECK(!unlink(other));
    CHECK(!unlink(f.key) && !mkfifo(f.key, 0600)); expect_open_failure(&f, "psk-file"); CHECK(!unlink(f.key));
    put_file(f.key, "password\n", 9); expect_open_failure(&f, "psk-file");
    char zeros[65]; memset(zeros, '0', 64); zeros[64] = '\n'; put_file(f.key, zeros, 65); expect_open_failure(&f, "psk-file");
    /* A valid PSK can have a zero half; it is not parsed as two nonzero IDs. */
    zeros[0] = '1'; put_file(f.key, zeros, 65); ServerPeerHost *h = open_host(&f.config); server_peer_host_close(h);
    char state[SERVER_PEER_PATH]; strcpy(state, f.config.state_dir);
    snprintf(f.config.state_dir, sizeof f.config.state_dir, "%s/state-link", f.root);
    CHECK(!symlink(state, f.config.state_dir)); expect_open_failure(&f, "state-dir");
    strcpy(f.config.state_dir, state);
    remove_tree(f.root);
}
typedef struct Contest {
    pthread_mutex_t mu; pthread_cond_t cv;
    ServerPeerConfig *config;
    unsigned arrived, finished, winners; bool go, release;
} Contest;
static void *contest(void *arg) {
    Contest *c = arg;
    pthread_mutex_lock(&c->mu); c->arrived++; pthread_cond_broadcast(&c->cv);
    while (!c->go) pthread_cond_wait(&c->cv, &c->mu);
    pthread_mutex_unlock(&c->mu);
    ServerPeerHost *h; ServerPeerError e; ServerResult result = server_peer_host_open(c->config, &h, &e);
    CHECK(result == SERVER_OK || result == SERVER_BUSY);
    pthread_mutex_lock(&c->mu); c->finished++; c->winners += result == SERVER_OK; pthread_cond_broadcast(&c->cv);
    while (!c->release) pthread_cond_wait(&c->cv, &c->mu);
    pthread_mutex_unlock(&c->mu); server_peer_host_close(h); return NULL;
}
static void test_concurrent_start(void) {
    HostFixture f; fixture_new(&f); Contest c = {.config = &f.config};
    CHECK(!pthread_mutex_init(&c.mu, NULL) && !pthread_cond_init(&c.cv, NULL));
    pthread_t threads[8]; for (unsigned i = 0; i < 8; i++) CHECK(!pthread_create(&threads[i], NULL, contest, &c));
    struct timespec until; CHECK(!clock_gettime(CLOCK_REALTIME, &until)); until.tv_sec += 10;
    pthread_mutex_lock(&c.mu);
    while (c.arrived != 8) CHECK(!pthread_cond_timedwait(&c.cv, &c.mu, &until));
    c.go = true; pthread_cond_broadcast(&c.cv);
    while (c.finished != 8) CHECK(!pthread_cond_timedwait(&c.cv, &c.mu, &until));
    CHECK(c.winners == 1); c.release = true; pthread_cond_broadcast(&c.cv); pthread_mutex_unlock(&c.mu);
    for (unsigned i = 0; i < 8; i++) CHECK(!pthread_join(threads[i], NULL));
    pthread_cond_destroy(&c.cv); pthread_mutex_destroy(&c.mu);
    ServerPeerHost *h = open_host(&f.config); server_peer_host_close(h); remove_tree(f.root);
}
static void test_process_crash(void) {
    HostFixture f; fixture_new(&f); int pipefd[2]; CHECK(!pipe(pipefd)); pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        alarm(10);
        close(pipefd[0]); ServerPeerHost *h = open_host(&f.config);
        Peer128 ids[2] = {*server_peer_host_id(h), *server_peer_host_boot(h)};
        CHECK(write(pipefd[1], ids, sizeof ids) == sizeof ids); close(pipefd[1]);
        for (;;) pause();
    }
    close(pipefd[1]); Peer128 ids[2]; CHECK(read(pipefd[0], ids, sizeof ids) == sizeof ids); close(pipefd[0]);
    ServerPeerHost *h; CHECK(server_peer_host_open(&f.config, &h, NULL) == SERVER_BUSY && !h);
    CHECK(!kill(child, SIGKILL)); int status; CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    h = open_host(&f.config);
    CHECK(peer128_equal(&ids[0], server_peer_host_id(h)) && !peer128_equal(&ids[1], server_peer_host_boot(h)));
    server_peer_host_close(h); remove_tree(f.root);
}
static void test_exec_release(const char *program) {
    HostFixture f; fixture_new(&f); int pipefd[2]; CHECK(!pipe(pipefd)); pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        alarm(10); close(pipefd[0]); ServerPeerHost *h = open_host(&f.config);
        Peer128 id = *server_peer_host_id(h); CHECK(write(pipefd[1], &id, sizeof id) == sizeof id);
        char fd[24]; snprintf(fd, sizeof fd, "%d", pipefd[1]);
        execl(program, program, "--exec-child", fd, (char *)NULL); _exit(1);
    }
    close(pipefd[1]); Peer128 id; char ready;
    CHECK(read(pipefd[0], &id, sizeof id) == sizeof id);
    CHECK(read(pipefd[0], &ready, 1) == 1 && ready == 'R'); close(pipefd[0]);
    /* Child is still alive after exec: only CLOEXEC, not process exit,
     * permits the same persistent identity to be acquired again. */
    ServerPeerHost *h = open_host(&f.config); CHECK(peer128_equal(&id, server_peer_host_id(h)));
    int status; CHECK(waitpid(child, &status, WNOHANG) == 0 && !kill(child, SIGKILL));
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    server_peer_host_close(h); remove_tree(f.root);
}
static void exchange(PeerSession *from, PeerSession *to) {
    uint8_t data[PEER_FRAME_MAX]; size_t n = 0; bool has; PeerFrame frame;
    CHECK(peer_session_output(from, data, sizeof data, &n) == PEER_OK && n);
    CHECK(peer_session_sent(from) == PEER_OK);
    CHECK(peer_session_receive(to, data, n, &frame, &has) == PEER_OK && !has);
}
static void test_sessions(void) {
    HostFixture a, b; fixture_new(&a); fixture_new(&b);
    /* Explicit cluster PSK file shared by both hosts, with separate state. */
    strcpy(b.config.psk_file, a.key); b.config.listen.port = b.config.advertise.port = 4372;
    ServerPeerHost *ha = open_host(&a.config), *hb = open_host(&b.config);
    Peer128 aid = *server_peer_host_id(ha), bid = *server_peer_host_id(hb);
    server_peer_host_close(ha); server_peer_host_close(hb);
    a.config.peers[0] = (ServerPeerSeed){bid, b.config.advertise}; a.config.peer_count = 1;
    b.config.peers[0] = (ServerPeerSeed){aid, a.config.advertise}; b.config.peer_count = 1;
    ha = open_host(&a.config); hb = open_host(&b.config);
    PeerSessionLease al, bl; CHECK(peer_lease_init(&al, &bid) == PEER_OK && peer_lease_init(&bl, &aid) == PEER_OK);
    Peer128 previous = {{0}}; uint8_t old_nonce[32] = {0};
    for (unsigned i = 0; i < 64; i++) {
        PeerSession as, bs;
        CHECK(server_peer_host_session_init(ha, &al, 7, 1000, &as) == PEER_OK);
        CHECK(server_peer_host_session_init(hb, &bl, 7, 1000, &bs) == PEER_OK);
        CHECK(memcmp(as.local.nonce, old_nonce, sizeof old_nonce)); memcpy(old_nonce, as.local.nonce, sizeof old_nonce);
        CHECK(peer128_equal(&as.local.boot, server_peer_host_boot(ha)) && as.local.role != bs.local.role);
        exchange(&as, &bs); exchange(&bs, &as); exchange(&as, &bs); exchange(&bs, &as);
        CHECK(!peer_session_active(&as) && !peer_session_active(&bs));
        exchange(&as, &bs); exchange(&bs, &as);
        CHECK(peer_session_active(&as) && peer_session_active(&bs));
        CHECK(peer128_equal(&as.wire.negotiated.session, &bs.wire.negotiated.session));
        CHECK(!peer128_equal(&previous, &as.wire.negotiated.session)); previous = as.wire.negotiated.session;
        peer_session_fail(&as, PEER_CLOSED); peer_session_fail(&bs, PEER_CLOSED);
        CHECK(peer_lease_cleaned(&al, as.generation, &previous) == PEER_OK);
        CHECK(peer_lease_cleaned(&bl, bs.generation, &previous) == PEER_OK);
    }
    PeerSession s; PeerSessionLease unknown; Peer128 id = {{0xff}}; CHECK(peer_lease_init(&unknown, &id) == PEER_OK);
    CHECK(server_peer_host_session_init(ha, &unknown, 7, 0, &s) == PEER_UNKNOWN_ROUTE);
    CHECK(server_peer_host_session_init(ha, &al, PEER_CAP_IDENTITY, 0, &s) == PEER_INVALID);
    CHECK(!unknown.dial && !unknown.next_dial);
    CHECK(server_peer_host_config(ha)->peer_count == 1 && server_peer_host_find(ha, &bid));
    server_peer_host_close(ha); server_peer_host_close(hb); remove_tree(a.root); remove_tree(b.root);
}
static void test_tls_config_and_provisioning(void) {
    const char text[] = "cluster=123456789abcdef0123456789abcdef0\nstate-dir=/tmp/gogo/state\n"
        "listen=127.0.0.1:4371\nadvertise=127.0.0.1:4371\nsecurity=mutual-tls\n"
        "tls-cert-file=/tmp/gogo/cert\ntls-key-file=/tmp/gogo/key\ntls-ca-file=/tmp/gogo/ca\n";
    ServerPeerConfig c; ServerPeerError e;
    CHECK(server_peer_config_parse(text, sizeof text-1, &c, &e) == SERVER_OK && c.security == PEER_TLS && !c.psk_file[0]);
    static const char *const bad[] = {"tls-key-file=/tmp/duplicate\n", "tls-ca-file=\n", "psk-file=/tmp/key\n", "security=experimental-hmac\n"};
    for (unsigned i = 0; i < sizeof bad/sizeof *bad; i++) {
        char buf[1024]; snprintf(buf, sizeof buf, "%s%s", text, bad[i]);
        CHECK(server_peer_config_parse(buf, strlen(buf), &c, &e) == SERVER_INVALID);
    }
    CHECK(server_peer_config_parse(text, sizeof text-1, &c, &e) == SERVER_OK);
    strcpy(c.tls_key_file, "relative"); CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    strcpy(c.tls_key_file, "/tmp/key"); c.tls_ca_file[0] = 0; CHECK(server_peer_config_validate(&c, &e) == SERVER_INVALID);
    HostFixture f; fixture_new(&f); Peer128 id, second;
    CHECK(server_peer_identity_init(f.config.state_dir, &id, &e) == SERVER_OK);
    CHECK(server_peer_identity_init(f.config.state_dir, &second, &e) == SERVER_OK && peer128_equal(&id, &second));
    ServerPeerHost *h = open_host(&f.config);
    CHECK(peer128_equal(server_peer_host_id(h), &id));
    CHECK(server_peer_identity_init(f.config.state_dir, &second, &e) == SERVER_BUSY);
    server_peer_host_close(h);
    char path[2048]; fixture_path(&f, "peer.id", path);
    put_file(path, "damaged", 7); second = id;
    CHECK(server_peer_identity_init(f.config.state_dir, &second, &e) == SERVER_IO && peer128_equal(&id, &second));
#if !GOGO_PEER_TLS
    f.config.security = PEER_TLS; f.config.psk_file[0] = 0;
    strcpy(f.config.tls_cert_file, "/not/present/cert"); strcpy(f.config.tls_key_file, "/not/present/key"); strcpy(f.config.tls_ca_file, "/not/present/ca");
    CHECK(server_peer_host_open(&f.config, &h, &e) == SERVER_INVALID && !h && !strcmp(e.field, "tls-build"));
#endif
    remove_tree(f.root);
}
int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--exec-child")) {
        alarm(10); int fd = atoi(argv[2]); CHECK(write(fd, "R", 1) == 1); close(fd);
        for (;;) pause();
    }
    test_config(); test_config_capacity(); test_identity(); test_files(); test_concurrent_start(); test_process_crash();
    test_exec_release(argv[0]); test_sessions(); test_tls_config_and_provisioning();
    puts("peer host configuration/identity: 9 groups passed"); return 0;
}
