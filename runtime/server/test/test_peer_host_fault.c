/* Compile the exact host implementation with local syscall wrappers. Fault
 * switches exist only in this test TU, never in the production host API. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_host_fixture.h"
static unsigned operation, fail_at, interrupts;
static bool zero_entropy, short_write;
static bool injected(void) {
    operation++;
    if (interrupts) { interrupts--; errno = EINTR; return true; }
    if (fail_at && operation == fail_at) { errno = EIO; return true; }
    return false;
}
static int fault_entropy(void *p, size_t n) {
    if (injected()) return -1;
    if (zero_entropy) { memset(p, 0, n); return 0; }
    return getentropy(p, n);
}
static ssize_t fault_write(int fd, const void *p, size_t n) {
    if (injected()) return -1;
    return write(fd, p, short_write && n > 1 ? 1 : n);
}
static int fault_sync(int fd) { return injected() ? -1 : fsync(fd); }
static int fault_link(int a, const char *b, int c, const char *d, int flags) {
    return injected() ? -1 : linkat(a, b, c, d, flags);
}
static int fault_unlink(int fd, const char *s, int flags) { return injected() ? -1 : unlinkat(fd, s, flags); }
#define getentropy fault_entropy
#define write fault_write
#define fsync fault_sync
#define linkat fault_link
#define unlinkat fault_unlink
#include "../peer_host_posix.c"
#undef getentropy
#undef write
#undef fsync
#undef linkat
#undef unlinkat

static void test_startup_failures(void) {
    unsigned covered = 0;
    for (unsigned i = 1; i < 32; i++) {
        HostFixture f; fixture_new(&f); ServerPeerHost *h = (void *)1; ServerPeerError e;
        operation = 0; fail_at = i;
        ServerResult result = server_peer_host_open(&f.config, &h, &e);
        unsigned count = operation; fail_at = 0;
        if (result == SERVER_OK) {
            CHECK(count < i); server_peer_host_close(h); remove_tree(f.root); break;
        }
        CHECK(result == SERVER_IO && !h && e.system_errno == EIO); covered++;
        /* Failure after atomic publication keeps the SAME persistent ID.
         * Failure before publication leaves no partially readable peer.id. */
        char path[2048], expected[64] = {0}; fixture_path(&f, "peer.id", path);
        int fd = open(path, O_RDONLY); ssize_t size = 0; struct stat st = {0};
        if (fd >= 0) { CHECK(!fstat(fd, &st)); size = read(fd, expected, sizeof expected-1); CHECK(size > 0); close(fd); }
        else CHECK(errno == ENOENT);
        h = open_host(&f.config);
        if (size) {
            char actual[64]; id_text(server_peer_host_id(h), actual);
            CHECK((size_t)size == strlen(actual) && !memcmp(actual, expected, (size_t)size));
            struct stat current; CHECK(!stat(path, &current) && current.st_ino == st.st_ino);
        }
        server_peer_host_close(h); remove_tree(f.root);
    }
    CHECK(covered >= 9);
}
static void test_entropy_and_partial_io(void) {
    HostFixture f; fixture_new(&f); ServerPeerHost *h; ServerPeerError e;
    zero_entropy = true;
    CHECK(server_peer_host_open(&f.config, &h, &e) == SERVER_IO && !h && e.system_errno == EIO);
    zero_entropy = false; short_write = true; interrupts = 3;
    h = open_host(&f.config); CHECK(!interrupts); server_peer_host_close(h); short_write = false;
    Peer128 remote = {{0xff}};
    f.config.peers[0] = (ServerPeerSeed){remote, {{127,0,0,1},4372}}; f.config.peer_count = 1;
    h = open_host(&f.config);
    PeerSessionLease l, before; CHECK(peer_lease_init(&l, &remote) == PEER_OK); before = l;
    PeerSession s, untouched; memset(&untouched, 0xa5, sizeof untouched); s = untouched;
    operation = 0; fail_at = 1;
    CHECK(server_peer_host_session_init(h, &l, 7, 1, &s) == PEER_AUTH);
    CHECK(!memcmp(&s, &untouched, sizeof s) && !memcmp(&l, &before, sizeof l));
    fail_at = 0; zero_entropy = true;
    CHECK(server_peer_host_session_init(h, &l, 7, 1, &s) == PEER_AUTH);
    CHECK(!memcmp(&s, &untouched, sizeof s) && !memcmp(&l, &before, sizeof l));
    zero_entropy = false;
    CHECK(server_peer_host_session_init(h, &l, 7, 1, &s) == PEER_OK);
    peer_session_fail(&s, PEER_CLOSED); server_peer_host_close(h); remove_tree(f.root);
}
int main(void) {
    test_startup_failures(); test_entropy_and_partial_io();
    puts("peer host startup failures: 2 groups passed"); return 0;
}
