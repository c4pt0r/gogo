#include "peer_tls_fixture.h"
#include <poll.h>
#include <sys/ioctl.h>
#include <pthread.h>

static void startup(void) {
    TLSFixture f; fixture_new(&f);
    ServerPeerTLSConfig c = config(&f, 0); ServerPeerTLS *tls; ServerPeerTLSError e;
    c.max_connections = 0; CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID && !tls);
    c = config(&f, 0); c.peer = f.id[1]; CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    c = config(&f, 0); c.private_key_file = f.key[1]; CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    c = config(&f, 0);
    CHECK(!chmod(f.key[0], 0644)); CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO && e.system_errno == EACCES); CHECK(!chmod(f.key[0], 0600));
    CHECK(!chmod(f.ca, 0666)); CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO); CHECK(!chmod(f.ca, 0600));
    CHECK(!symlink(f.key[0], f.scratch)); c.private_key_file = f.scratch;
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO); CHECK(!unlink(f.scratch));
    CHECK(!mkfifo(f.scratch, 0600)); CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO); CHECK(!unlink(f.scratch));
    CHECK(!link(f.key[0], f.scratch)); CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO); CHECK(!unlink(f.scratch));
    save_key(f.scratch, f.keys[0], true); CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    save_key(f.scratch, f.keys[0], false);
    FILE *out = fopen(f.scratch, "a"); CHECK(out && fputs("garbage", out) >= 0 && !fclose(out));
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    c = config(&f, 0); c.ca_file = f.scratch;
    out = fopen(f.scratch, "w"); CHECK(out); for (unsigned i = 0; i <= 65536; i++) CHECK(fputc('x', out) != EOF); CHECK(!fclose(out));
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_IO);
    save_cert(f.scratch, f.root); out = fopen(f.scratch, "a"); CHECK(out && fputs("garbage", out) >= 0 && !fclose(out));
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    out = fopen(f.scratch, "w"); CHECK(out); for (unsigned i = 0; i < 33; i++) CHECK(PEM_write_X509(out, f.root)); CHECK(!fclose(out));
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    c = config(&f, 0); c.certificate_file = f.scratch;
    out = fopen(f.scratch, "w"); CHECK(out); for (unsigned i = 0; i < 9; i++) CHECK(PEM_write_X509(out, f.leaves[0])); CHECK(!fclose(out));
    CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID);
    fixture_free(&f);
}
static void certificates_rejected(void) {
    TLSFixture f; fixture_new(&f); char san[256]; uri(&f, 0, san, sizeof san);
    ServerPeerTLSConfig c = config(&f, 0); c.certificate_file = f.scratch;
    for (unsigned i = 0; i < 6; i++) {
        char altered[512]; strcpy(altered, san);
        if (i == 1) snprintf(altered, sizeof altered, "%s,%s", san, san);
        if (i == 2) altered[18] = 'A'; /* uppercase cluster nibble */
        X509 *cert = certificate(f.keys[0], f.root, f.ca_key, i == 0 ? "DNS:localhost" : altered,
            i == 3 ? "clientAuth" : "serverAuth,clientAuth", i == 4);
        if (i == 5) { extension(cert, f.root, NID_subject_alt_name, san); CHECK(X509_sign(cert, f.ca_key, EVP_sha256()) > 0); }
        save_cert(f.scratch, cert); X509_free(cert);
        ServerPeerTLS *tls; ServerPeerTLSError e;
        CHECK(server_peer_tls_new(&c, &tls, &e) == SERVER_INVALID && !tls && e.field);
    }
    fixture_free(&f);
}
static void basic_and_retry(void) {
    TLSFixture f; fixture_new(&f); int fd[2]; tcp_pair(fd);
    TLSFault fault = { .chunk=7, .alternate=true }; ServerSocketOps raw = { .ctx=&fault, .write=fault_write };
    ServerPeerTLSConnection *a, *b;
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], &raw, &a) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
    Peer128 id; CHECK(!server_peer_tls_identity(a, &id));
    CHECK(server_peer_tls_free(f.tls[0]) == SERVER_BUSY);
    handshake(a, b, true);
    CHECK(server_peer_tls_identity(a, &id) && peer128_equal(&id, &f.id[1]));
    CHECK(server_peer_tls_identity(b, &id) && peer128_equal(&id, &f.id[0]));
    unsigned char data[4096], got[4096]; for (unsigned i = 0; i < sizeof data; i++) data[i] = (unsigned char)i;
    size_t sent = 0, read = 0; uint64_t until = now_ms()+5000;
    while (sent < sizeof data || read < sizeof got) {
        if (!sent) {
            ssize_t n = server_peer_tls_write(a, data, sizeof data);
            if (n < 0) CHECK(errno == EAGAIN); else sent = (size_t)n;
        }
        ssize_t n = server_peer_tls_read(b, got+read, 1);
        if (n < 0) CHECK(errno == EAGAIN); else { CHECK(n == 1); read++; }
        CHECK(now_ms() < until);
        if (read && read < sizeof got) CHECK(server_peer_tls_pending(b));
    }
    CHECK(!memcmp(data, got, sizeof data));
    fault.stall = true;
    CHECK(server_peer_tls_write(a, data, 7) == -1 && errno == EAGAIN);
    CHECK(server_peer_tls_events(a, SERVER_READ | SERVER_WRITE) == SERVER_WRITE);
    CHECK(server_peer_tls_read(a, got, 1) == -1 && errno == EAGAIN);
    CHECK(server_peer_tls_write(a, data, 8) == -1 && errno == EINVAL);
    ServerPeerTLSError e; server_peer_tls_error(a, &e); CHECK(e.field && !strcmp(e.field, "write-retry"));
    CHECK(!server_peer_tls_identity(a, &id) && !server_peer_tls_events(a, SERVER_READ));
    server_peer_tls_connection_free(a); server_peer_tls_connection_free(b);
    CHECK(fcntl(fd[0], F_GETFD) >= 0 && fcntl(fd[1], F_GETFD) >= 0); close(fd[0]); close(fd[1]); fixture_free(&f);
}
static void wrong_identity(bool discovery) {
    TLSFixture f; fixture_new(&f);
    if (discovery) { fixture_discovery(&f, 0); fixture_discovery(&f, 1); }
    for (unsigned i = 0; i < 3; i++) {
        int fd[2]; tcp_pair(fd); ServerPeerTLSConnection *a, *b; Peer128 expected = f.id[1];
        ServerPeerTLS *other = NULL;
        if (!i) expected.bytes[1] = 1;
        if (i == 1) {
            ServerPeerTLSConfig c = config(&f, 1); c.allow_discovery = discovery; c.cluster.bytes[0]++;
            TLSFixture copy = f; copy.cluster = c.cluster;
            char san[128]; uri(&copy, 1, san, sizeof san);
            X509 *x = certificate(f.keys[1], f.root, f.ca_key, san, "clientAuth,serverAuth", false);
            save_cert(f.scratch, x); X509_free(x); c.certificate_file = f.scratch;
            CHECK(server_peer_tls_new(&c, &other, NULL) == SERVER_OK);
        }
        if (i == 2) {
            ServerPeerTLSConfig c = config(&f, 1); c.allow_discovery = discovery;
            c.peer = f.id[0]; c.certificate_file = f.cert[0]; c.private_key_file = f.key[0];
            CHECK(server_peer_tls_new(&c, &other, NULL) == SERVER_OK);
        }
        if (discovery) CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], i ? NULL : &expected, NULL, &a) == SERVER_OK);
        else CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &expected, NULL, &a) == SERVER_OK);
        CHECK(server_peer_tls_connection_new(other ? other : f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
        handshake(a, b, false);
        CHECK(server_peer_tls_mode(a) == SERVER_PEER_TLS_UNVERIFIED || server_peer_tls_mode(b) == SERVER_PEER_TLS_UNVERIFIED);
        server_peer_tls_connection_free(a); server_peer_tls_connection_free(b); CHECK(server_peer_tls_free(other) == SERVER_OK);
        close(fd[0]); close(fd[1]);
    }
    fixture_free(&f);
}
static void limits_and_eof(void) {
    TLSFixture f; fixture_new(&f); int fd[2]; tcp_pair(fd);
    ServerPeerTLSConnection *a, *b, *list[8], *extra;
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, NULL, NULL, &a) == SERVER_INVALID);
    CHECK(!fcntl(fd[0], F_SETFL, 0));
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &a) == SERVER_INVALID);
    CHECK(!fcntl(fd[0], F_SETFL, O_NONBLOCK));
    for (unsigned i = 0; i < 8; i++) CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &list[i]) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &extra) == SERVER_FULL && !extra);
    for (unsigned i = 0; i < 8; i++) server_peer_tls_connection_free(list[i]);
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &a) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
    handshake(a, b, true);
    server_peer_tls_connection_free(b); close(fd[1]);
    char data[16]; ssize_t n; uint64_t until = now_ms()+3000;
    do { n = server_peer_tls_read(a, data, sizeof data); CHECK(now_ms() < until); } while (n < 0 && errno == EAGAIN);
    CHECK(n == -1 && errno == EIO); /* A naked EOF never becomes close_notify. */
    server_peer_tls_connection_free(a); close(fd[0]); fixture_free(&f);
}

/* An independent OpenSSL endpoint exercises protocol rejection before the
 * adapter's local credential checks; it deliberately accepts our certificate. */
static int test_alpn(SSL *ssl, const unsigned char **out, unsigned char *n,
                     const unsigned char *in, unsigned len, void *ctx) {
    (void)ssl; (void)in; (void)len;
    *out = ctx; *n = (unsigned char)strlen(ctx); return SSL_TLSEXT_ERR_OK;
}
static void wire_policy(bool discovery) {
    TLSFixture f; fixture_new(&f);
    if (discovery) fixture_discovery(&f, 0);
    for (unsigned which = 0; which < 10; which++) {
        int fd[2]; tcp_pair(fd);
        bool client = which == 4 || which == 5 || which == 7 || which == 8;
        bool success = which == 4 || which == 5 || which == 9;
        SSL_CTX *ctx = SSL_CTX_new(TLS_method()); CHECK(ctx);
        CHECK(SSL_CTX_set_min_proto_version(ctx, which == 2 ? TLS1_2_VERSION : TLS1_3_VERSION));
        CHECK(SSL_CTX_set_max_proto_version(ctx, which == 2 ? TLS1_2_VERSION : TLS1_3_VERSION));
        if (which != 0) {
            CHECK(SSL_CTX_use_certificate(ctx, f.leaves[1]) && SSL_CTX_use_PrivateKey(ctx, f.keys[1]));
        }
        if (which == 3 || which == 7) {
            X509 *foreign = certificate(f.keys[1], NULL, f.keys[1], NULL, NULL, false);
            CHECK(SSL_CTX_use_certificate(ctx, foreign)); X509_free(foreign);
        }
        SSL_CTX_set_num_tickets(ctx, 0);
        bool select_discovery = which == 8 ? !discovery : discovery;
        if (client) SSL_CTX_set_alpn_select_cb(ctx, test_alpn, select_discovery ? (void *)"gogo-discovery/1" : (void *)"gogo-peer/2");
        SSL *raw = SSL_new(ctx); CHECK(raw && SSL_set_fd(raw, fd[1]));
        static const unsigned char good[] = "\x0b" "gogo-peer/2", seed[] = "\x10" "gogo-discovery/1", bad[] = "\x02" "h2";
        static const unsigned char both[] = "\x10" "gogo-discovery/1" "\x0b" "gogo-peer/2";
        if (client) SSL_set_accept_state(raw);
        else {
            if (which != 6) CHECK(!SSL_set_alpn_protos(raw, which == 9 ? both : which == 1 ? bad : discovery ? seed : good,
                which == 9 ? sizeof both-1 : which == 1 ? sizeof bad-1 : discovery ? sizeof seed-1 : sizeof good-1));
            SSL_set_connect_state(raw);
        }
        ServerPeerTLSConnection *a;
        if (discovery && client) CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], NULL, NULL, &a) == SERVER_OK);
        else CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], client, client ? &f.id[1] : NULL, NULL, &a) == SERVER_OK);
        uint64_t until = now_ms()+5000; bool complete = false;
        for (;;) {
            PeerResult r = server_peer_tls_handshake(a);
            ERR_clear_error(); int n = SSL_do_handshake(raw); int e = n == 1 ? 0 : SSL_get_error(raw, n);
            if (r == PEER_AUTH) { CHECK(!success); break; }
            CHECK(r == PEER_BUSY || r == PEER_OK);
            if (n != 1 && e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) { CHECK(!success); break; }
            if (r == PEER_OK && n == 1) { CHECK(success); complete = true; break; }
            CHECK(now_ms() < until);
        }
        if (complete) {
            CHECK(SSL_version(raw) == TLS1_3_VERSION);
            CHECK(server_peer_tls_mode(a) == (discovery && which != 9 ? SERVER_PEER_TLS_DISCOVERY : SERVER_PEER_TLS_ACTOR));
            if (which == 4) {
                ERR_clear_error(); CHECK(SSL_shutdown(raw) >= 0);
                char byte; ssize_t n;
                do { n = server_peer_tls_read(a, &byte, 1); CHECK(now_ms() < until); } while (n < 0 && errno == EAGAIN);
                CHECK(n == 0);
            } else {
                CHECK(SSL_key_update(raw, SSL_KEY_UPDATE_REQUESTED));
                CHECK(SSL_write(raw, "data", 4) == 4);
                char bytes[4]; ssize_t n;
                do { n = server_peer_tls_read(a, bytes, 4); CHECK(now_ms() < until); } while (n < 0 && errno == EAGAIN);
                CHECK(n == 4 && !memcmp(bytes, "data", 4));
                CHECK(server_peer_tls_write(a, bytes, 4) == 4);
                int k;
                do { ERR_clear_error(); k = SSL_read(raw, bytes, 4); CHECK(k > 0 || SSL_get_error(raw, k) == SSL_ERROR_WANT_READ); CHECK(now_ms() < until); } while (k < 0);
                CHECK(k == 4 && !memcmp(bytes, "data", 4));
            }
        }
        server_peer_tls_connection_free(a); SSL_free(raw); SSL_CTX_free(ctx); close(fd[0]); close(fd[1]);
    }
    fixture_free(&f);
}

static void discovery_channels(void) {
    TLSFixture f; fixture_new(&f); int fd[2]; tcp_pair(fd); ServerPeerTLSConnection *a, *b;
    CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], NULL, NULL, &a) == SERVER_INVALID && !a);
    fixture_discovery(&f, 0);
    /* Explicit discovery on the client cannot fall back against a static-only listener. */
    CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], NULL, NULL, &a) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
    handshake(a, b, false); server_peer_tls_connection_free(a); server_peer_tls_connection_free(b);
    close(fd[0]); close(fd[1]); fixture_discovery(&f, 1);
    CHECK(server_peer_tls_mode(NULL) == SERVER_PEER_TLS_UNVERIFIED);
    for (unsigned i = 0; i < 2; i++) {
        tcp_pair(fd); TLSFault fault = {.chunk=7, .alternate=true}; ServerSocketOps raw = {.ctx=&fault, .write=fault_write};
        CHECK(server_peer_tls_connection_new(f.tls[i], fd[0], true, NULL, NULL, &a) == SERVER_INVALID);
        /* Unknown remote identity works in either PeerID order. */
        CHECK(server_peer_tls_seed_new(f.tls[i], fd[0], NULL, &raw, &a) == SERVER_OK);
        CHECK(server_peer_tls_connection_new(f.tls[1-i], fd[1], false, NULL, NULL, &b) == SERVER_OK);
        Peer128 id = {{0x55}}, saved = id;
        CHECK(!server_peer_tls_discovery_channel(a, f.tls[i], &id) && peer128_equal(&id, &saved));
        CHECK(server_peer_tls_mode(a) == SERVER_PEER_TLS_UNVERIFIED);
        handshake(a, b, true);
        CHECK(server_peer_tls_mode(a) == SERVER_PEER_TLS_DISCOVERY && server_peer_tls_mode(b) == SERVER_PEER_TLS_DISCOVERY);
        CHECK(server_peer_tls_discovery_channel(a, f.tls[i], &id) && peer128_equal(&id, &f.id[1-i]));
        CHECK(server_peer_tls_discovery_channel(b, f.tls[1-i], &id) && peer128_equal(&id, &f.id[i]));
        saved = id;
        CHECK(!server_peer_tls_channel(a, f.tls[i], &id) && peer128_equal(&id, &saved));
        ServerPeerTLSConfig c = config(&f, i); c.allow_discovery = true; ServerPeerTLS *clone;
        CHECK(server_peer_tls_new(&c, &clone, NULL) == SERVER_OK);
        CHECK(!server_peer_tls_discovery_channel(a, clone, &id) && peer128_equal(&id, &saved));
        CHECK(server_peer_tls_free(clone) == SERVER_OK && server_peer_tls_free(f.tls[i]) == SERVER_BUSY);
        /* Discovery uses the same nonblocking authenticated byte transport. */
        uint64_t until = now_ms()+5000; char data[] = "member bytes", got[sizeof data]; size_t sent = 0, read = 0;
        while (sent < sizeof data || read < sizeof got) {
            if (sent < sizeof data) {
                ssize_t n = server_peer_tls_write(a, data+sent, sizeof data-sent);
                if (n < 0) CHECK(errno == EAGAIN); else sent += (size_t)n;
            }
            if (read < sizeof got) {
                ssize_t n = server_peer_tls_read(b, got+read, sizeof got-read);
                if (n < 0) CHECK(errno == EAGAIN); else { CHECK(n > 0); read += (size_t)n; }
            }
            CHECK(now_ms() < until);
        }
        CHECK(!memcmp(data, got, sizeof data));
        server_peer_tls_connection_free(a); server_peer_tls_connection_free(b); close(fd[0]); close(fd[1]);
    }
    /* Both connection kinds share the same hard context pool limit. */
    tcp_pair(fd); ServerPeerTLSConnection *connections[8], *extra;
    for (unsigned i = 0; i < 8; i++) {
        if (i & 1) CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], NULL, NULL, &connections[i]) == SERVER_OK);
        else CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &connections[i]) == SERVER_OK);
    }
    CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], NULL, NULL, &extra) == SERVER_FULL && !extra);
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &extra) == SERVER_FULL && !extra);
    for (unsigned i = 0; i < 8; i++) server_peer_tls_connection_free(connections[i]);
    close(fd[0]); close(fd[1]);
    /* A seed dial must not change the shared context's Actor ALPN, and an
     * explicitly pinned seed remains supported in the same context. */
    for (unsigned i = 0; i < 2; i++) {
        tcp_pair(fd);
        if (i) CHECK(server_peer_tls_seed_new(f.tls[0], fd[0], &f.id[1], NULL, &a) == SERVER_OK);
        else CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], NULL, &a) == SERVER_OK);
        CHECK(server_peer_tls_connection_new(f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
        handshake(a, b, true); Peer128 id;
        CHECK(server_peer_tls_channel(a, f.tls[0], &id) == !i);
        CHECK(server_peer_tls_discovery_channel(a, f.tls[0], &id) == !!i);
        CHECK(peer128_equal(&id, &f.id[1]));
        server_peer_tls_connection_free(a); server_peer_tls_connection_free(b); close(fd[0]); close(fd[1]);
    }
    fixture_free(&f);
}

typedef struct EncryptedIO { int fd[2]; ServerPeerTLSConnection *tls[2]; } EncryptedIO;
static ServerPeerTLSConnection *by_fd(void *ctx, int fd) {
    EncryptedIO *io = ctx;
    for (unsigned i = 0; i < 2; i++) if (io->fd[i] == fd) return io->tls[i];
    CHECK(false); return NULL;
}
static ssize_t encrypted_read(void *ctx, int fd, void *data, size_t n) { return server_peer_tls_read(by_fd(ctx, fd), data, n); }
static ssize_t encrypted_write(void *ctx, int fd, const void *data, size_t n) { return server_peer_tls_write(by_fd(ctx, fd), data, n); }
static uint32_t encrypted_events(void *ctx, int fd, uint32_t app) { return server_peer_tls_events(by_fd(ctx, fd), app); }
static uint32_t encrypted_ready(void *ctx, int fd, uint32_t events) { return server_peer_tls_ready(by_fd(ctx, fd), events); }
static bool encrypted_pending(void *ctx, int fd) { return server_peer_tls_pending(by_fd(ctx, fd)); }
static void reactor_transport(ServerPollBackend backend, bool discovery) {
    TLSFixture f; fixture_new(&f); EncryptedIO io; tcp_pair(io.fd);
    if (discovery) { fixture_discovery(&f, 0); fixture_discovery(&f, 1); }
    TLSFault fault = { .chunk=7, .alternate=true }; ServerSocketOps raw = { .ctx=&fault, .write=fault_write };
    if (discovery) CHECK(server_peer_tls_seed_new(f.tls[0], io.fd[0], NULL, &raw, &io.tls[0]) == SERVER_OK);
    else CHECK(server_peer_tls_connection_new(f.tls[0], io.fd[0], true, &f.id[1], &raw, &io.tls[0]) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1], io.fd[1], false, NULL, NULL, &io.tls[1]) == SERVER_OK);
    handshake(io.tls[0], io.tls[1], true);
    for (unsigned i = 0; i < 2; i++) {
        Peer128 id;
        CHECK(server_peer_tls_channel(io.tls[i], f.tls[i], &id) == !discovery);
        CHECK(server_peer_tls_discovery_channel(io.tls[i], f.tls[i], &id) == discovery);
    }
    ServerReactorConfig c; server_reactor_defaults(&c);
    c.backend = backend; c.max_connections = 2; c.prefix_bytes = 4; c.io_bytes_per_pass = 17;
    c.socket_ops = (ServerSocketOps){ &io, encrypted_read, encrypted_write };
    c.map_events = encrypted_events; c.map_ready = encrypted_ready; c.pending = encrypted_pending;
    ServerReactor *reactor; CHECK(server_reactor_new_owned(&c, 0, &reactor) == SERVER_OK);
    ServerInbox *in[2]; ServerConnection conn[2];
    for (unsigned i = 0; i < 2; i++) {
        ServerInboxLimits lim = { .generation=1, .max_items=1, .max_bytes=8192, .max_payload=4096, .max_producers=1, .max_sessions=1 };
        CHECK(server_inbox_new(&lim, NULL, &in[i]) == SERVER_OK && server_inbox_session_open(in[i], 0, 1) == SERVER_OK);
        ServerProducer *p; CHECK(server_producer_new(in[i], 1, &p) == SERVER_OK);
        ServerTag tag = { .session_slot=0, .session_generation=1 };
        CHECK(server_reactor_attach(reactor, io.fd[i], p, &tag, &conn[i]) == SERVER_OK);
        server_reactor_resume(reactor, conn[i]);
    }
    unsigned char frame[23] = {19,0,0,0};
    for (unsigned i = 4; i < sizeof frame; i++) frame[i] = (unsigned char)i;
    /* Differing frame/budget lengths expose SSL_write retry-length changes. */
    for (unsigned i = 0; i < 40; i++) for (unsigned j = 0; j < 2; j++)
        CHECK(server_reactor_write(reactor, conn[j], frame, sizeof frame) == SERVER_OK);
    uint64_t until = now_ms()+10000; unsigned got[2] = {0};
    while (got[0] < 40 || got[1] < 40) {
        uint32_t count; CHECK(server_reactor_poll(reactor, 1, NULL, 0, &count) == SERVER_OK);
        for (unsigned i = 0; i < 2; i++) {
            ServerTerminal end; CHECK(!server_inbox_terminal_take(in[i], &end));
            ServerMessage *m = server_inbox_take(in[i], 1, 4096);
            if (m) { CHECK(server_message_length(m) == sizeof frame && !memcmp(server_message_data(m), frame, sizeof frame)); server_message_release(m); got[i]++; }
        }
        CHECK(now_ms() < until);
    }
    /* One TLS record, 100 application frames. Once decoded, delivery must
     * continue even with no fd readability and with RX quota exhausted. */
    unsigned char batch[2300]; for (unsigned i = 0; i < 100; i++) memcpy(batch+i*sizeof frame, frame, sizeof frame);
    CHECK(server_peer_tls_write(io.tls[1], batch, sizeof batch) == sizeof batch);
    unsigned received = 0; bool buffered = false;
    while (received < 100) {
        uint32_t count; CHECK(server_reactor_poll(reactor, 1, NULL, 0, &count) == SERVER_OK);
        ServerMessage *m = server_inbox_take(in[0], 1, 4096);
        if (m) {
            CHECK(server_message_length(m) == sizeof frame && !memcmp(server_message_data(m), frame, sizeof frame));
            struct pollfd p = { .fd=io.fd[0], .events=POLLIN };
            if (server_peer_tls_pending(io.tls[0]) && poll(&p, 1, 0) == 0) buffered = true;
            /* Keep the detached RX charge for another poll. */
            CHECK(server_reactor_poll(reactor, 0, NULL, 0, &count) == SERVER_OK);
            server_message_release(m); received++;
        }
        CHECK(now_ms() < until);
    }
    CHECK(buffered);
    server_reactor_free(reactor);
    for (unsigned i = 0; i < 2; i++) { server_peer_tls_connection_free(io.tls[i]); server_inbox_free(in[i]); }
    fixture_free(&f);
}
static void *independent_thread(void *unused) {
    (void)unused; basic_and_retry(); discovery_channels(); return NULL;
}
static void independent_owners(void) {
    pthread_t threads[3];
    for (unsigned i = 0; i < 3; i++) CHECK(!pthread_create(&threads[i], NULL, independent_thread, NULL));
    for (unsigned i = 0; i < 3; i++) CHECK(!pthread_join(threads[i], NULL));
}

/* 1.7: with read-ahead, one recv can buffer several records. A record left
 * as ciphertext behind the one just read is reported pending although the
 * socket has nothing new to say (no edge), so a reactor does not stall; a
 * buffered partial record is not pending (wait for the socket, no spin). */
static bool socket_readable(int fd) { struct pollfd p = {.fd = fd, .events = POLLIN}; return poll(&p, 1, 0) == 1; }
static ssize_t read_wait(ServerPeerTLSConnection *c, void *data, size_t size) {
    uint64_t until = now_ms()+5000; ssize_t n;
    while ((n = server_peer_tls_read(c, data, size)) < 0) { CHECK(errno == EAGAIN && now_ms() < until); }
    return n;
}
/* Waits (bounded) until fd has at least n unread bytes. */
static void wait_bytes(int fd, int n) {
    uint64_t until = now_ms()+5000; int got = 0;
    while (ioctl(fd, FIONREAD, &got) == 0 && got < n) { CHECK(now_ms() < until); struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
    CHECK(got >= n);
}
static void read_ahead_buffered(void) {
    TLSFixture f; fixture_new(&f); int fd[2]; tcp_pair(fd);
    TLSFault fault = {0}; ServerSocketOps raw = { .ctx=&fault, .write=fault_write };
    ServerPeerTLSConnection *a, *b;
    CHECK(server_peer_tls_connection_new(f.tls[0], fd[0], true, &f.id[1], &raw, &a) == SERVER_OK);
    CHECK(server_peer_tls_connection_new(f.tls[1], fd[1], false, NULL, NULL, &b) == SERVER_OK);
    handshake(a, b, true);
    unsigned char one[100], two[100], three[300], got[300];
    memset(one, 1, sizeof one); memset(two, 2, sizeof two); memset(three, 3, sizeof three);
    CHECK(server_peer_tls_write(a, one, sizeof one) == sizeof one && server_peer_tls_write(a, two, sizeof two) == sizeof two);
    wait_bytes(fd[1], 2*(5+sizeof one+1+16)); /* both TLS 1.3 records (header, data, type, tag) reached b */
    CHECK(read_wait(b, got, sizeof got) == sizeof one && !memcmp(got, one, sizeof one));
    /* Record two was read ahead: no socket edge is left, it is still pending. */
    CHECK(!socket_readable(fd[1]) && server_peer_tls_pending(b));
    CHECK(server_peer_tls_read(b, got, sizeof got) == sizeof two && !memcmp(got, two, sizeof two));
    CHECK(!server_peer_tls_pending(b) && server_peer_tls_read(b, got, sizeof got) == -1 && errno == EAGAIN);
    /* Part of a record: buffered, yet not pending until the socket brings the rest. */
    fault.chunk = 16; fault.alternate = true; fault.writes = 1; /* next write passes 16 bytes, the one after stalls */
    CHECK(server_peer_tls_write(a, three, sizeof three) == -1 && errno == EAGAIN);
    wait_bytes(fd[1], 16);
    CHECK(server_peer_tls_read(b, got, sizeof got) == -1 && errno == EAGAIN);
    CHECK(!server_peer_tls_pending(b) && !socket_readable(fd[1]));
    fault.chunk = 0; fault.alternate = false; uint64_t until = now_ms()+5000; ssize_t n;
    while ((n = server_peer_tls_write(a, three, sizeof three)) < 0) CHECK(errno == EAGAIN && now_ms() < until);
    CHECK(n == sizeof three && read_wait(b, got, sizeof got) == sizeof three && !memcmp(got, three, sizeof three));
    server_peer_tls_connection_free(a); server_peer_tls_connection_free(b);
    close(fd[0]); close(fd[1]); fixture_free(&f);
}
int main(void) {
    startup(); certificates_rejected(); basic_and_retry(); wrong_identity(false); limits_and_eof();
    wire_policy(false); reactor_transport(SERVER_POLL_PORTABLE, false); reactor_transport(SERVER_POLL_AUTO, false);
    discovery_channels(); wrong_identity(true); wire_policy(true);
    reactor_transport(SERVER_POLL_PORTABLE, true); reactor_transport(SERVER_POLL_AUTO, true); independent_owners();
    read_ahead_buffered();
    puts("peer TLS: 15 passed, 0 failed"); return 0;
}
