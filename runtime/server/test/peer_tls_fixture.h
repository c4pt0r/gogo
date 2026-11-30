#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_tls.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #x, errno); ERR_print_errors_fp(stderr); abort(); } } while (0)
typedef struct TLSFixture {
    char dir[80], ca[120], cert[2][120], key[2][120], scratch[120];
    Peer128 cluster, id[2];
    EVP_PKEY *ca_key, *keys[2];
    X509 *root, *leaves[2];
    ServerPeerTLS *tls[2];
} TLSFixture;
static inline uint64_t now_ms(void) {
    struct timespec t; CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec*1000 + (uint64_t)t.tv_nsec/1000000;
}
static inline void extension(X509 *cert, X509 *issuer, int nid, const char *value) {
    X509V3_CTX ctx; X509V3_set_ctx(&ctx, issuer, cert, NULL, NULL, 0);
    X509_EXTENSION *e = X509V3_EXT_conf_nid(NULL, &ctx, nid, (char *)value);
    CHECK(e && X509_add_ext(cert, e, -1)); X509_EXTENSION_free(e);
}
static inline X509 *certificate(EVP_PKEY *key, X509 *ca, EVP_PKEY *signer, const char *san, const char *eku, bool expired) {
    X509 *x = X509_new(); CHECK(x && X509_set_version(x, 2));
    CHECK(ASN1_INTEGER_set(X509_get_serialNumber(x), ca ? 2 : 1));
    CHECK(X509_gmtime_adj(X509_getm_notBefore(x), -3600));
    CHECK(X509_gmtime_adj(X509_getm_notAfter(x), expired ? -60 : 86400));
    CHECK(X509_set_pubkey(x, key));
    X509_NAME *name = X509_get_subject_name(x);
    CHECK(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)(ca ? "test peer" : "test root"), -1, -1, 0));
    CHECK(X509_set_issuer_name(x, ca ? X509_get_subject_name(ca) : name));
    extension(x, ca ? ca : x, NID_basic_constraints, ca ? "critical,CA:FALSE" : "critical,CA:TRUE");
    extension(x, ca ? ca : x, NID_key_usage, ca ? "critical,digitalSignature" : "critical,keyCertSign,cRLSign");
    if (eku) extension(x, ca, NID_ext_key_usage, eku);
    if (san) extension(x, ca, NID_subject_alt_name, san);
    CHECK(X509_sign(x, signer, EVP_sha256()) > 0); return x;
}
static inline void uri(const TLSFixture *f, unsigned i, char *out, size_t n) {
    char group[33], peer[33]; server_peer_id_format(&f->cluster, group); server_peer_id_format(&f->id[i], peer);
    CHECK(snprintf(out, n, "URI:urn:gogo:peer:%s:%s", group, peer) == 83);
}
static inline void save_cert(const char *path, X509 *x) {
    FILE *out = fopen(path, "w"); CHECK(out && PEM_write_X509(out, x) && !fclose(out)); CHECK(!chmod(path, 0600));
}
static inline void save_key(const char *path, EVP_PKEY *key, bool encrypted) {
    FILE *out = fopen(path, "w"); unsigned char password[] = "test-only";
    CHECK(out && PEM_write_PrivateKey(out, key, encrypted ? EVP_aes_256_cbc() : NULL,
        encrypted ? password : NULL, encrypted ? sizeof password-1 : 0, NULL, NULL) && !fclose(out)); CHECK(!chmod(path, 0600));
}
static inline ServerPeerTLSConfig config(const TLSFixture *f, unsigned i) {
    return (ServerPeerTLSConfig){ .cluster=f->cluster, .peer=f->id[i], .certificate_file=f->cert[i],
        .private_key_file=f->key[i], .ca_file=f->ca, .max_connections=8 };
}
static inline void fixture_new(TLSFixture *f) {
    memset(f, 0, sizeof *f); strcpy(f->dir, "/tmp/gogo-peer-tls-XXXXXX"); CHECK(mkdtemp(f->dir));
    snprintf(f->ca, sizeof f->ca, "%s/ca.pem", f->dir); snprintf(f->scratch, sizeof f->scratch, "%s/scratch", f->dir);
    f->cluster.bytes[0] = 0xab; f->id[0].bytes[0] = 1; f->id[1].bytes[0] = 2;
    f->ca_key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1"); CHECK(f->ca_key);
    f->root = certificate(f->ca_key, NULL, f->ca_key, NULL, NULL, false); save_cert(f->ca, f->root);
    for (unsigned i = 0; i < 2; i++) {
        snprintf(f->cert[i], sizeof f->cert[i], "%s/peer%u.pem", f->dir, i);
        snprintf(f->key[i], sizeof f->key[i], "%s/peer%u.key", f->dir, i);
        f->keys[i] = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1"); CHECK(f->keys[i]);
        char san[128]; uri(f, i, san, sizeof san);
        f->leaves[i] = certificate(f->keys[i], f->root, f->ca_key, san, "serverAuth,clientAuth", false);
        save_cert(f->cert[i], f->leaves[i]); save_key(f->key[i], f->keys[i], false);
        ServerPeerTLSConfig c = config(f, i); ServerPeerTLSError error;
        CHECK(server_peer_tls_new(&c, &f->tls[i], &error) == SERVER_OK);
    }
}
static inline void fixture_discovery(TLSFixture *f, unsigned i) {
    CHECK(server_peer_tls_free(f->tls[i]) == SERVER_OK);
    ServerPeerTLSConfig c = config(f, i); c.allow_discovery = true;
    CHECK(server_peer_tls_new(&c, &f->tls[i], NULL) == SERVER_OK);
}
static inline void fixture_free(TLSFixture *f) {
    for (unsigned i = 0; i < 2; i++) {
        CHECK(server_peer_tls_free(f->tls[i]) == SERVER_OK);
        X509_free(f->leaves[i]); EVP_PKEY_free(f->keys[i]); CHECK(!unlink(f->cert[i]) && !unlink(f->key[i]));
    }
    X509_free(f->root); EVP_PKEY_free(f->ca_key); CHECK(!unlink(f->ca));
    (void)unlink(f->scratch); CHECK(!rmdir(f->dir));
}
static inline void tcp_pair(int fd[2]) {
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0); CHECK(listen_fd >= 0);
    struct sockaddr_in addr = { .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK) };
    CHECK(!bind(listen_fd, (struct sockaddr *)&addr, sizeof addr) && !listen(listen_fd, 1));
    socklen_t len = sizeof addr; CHECK(!getsockname(listen_fd, (struct sockaddr *)&addr, &len));
    fd[0] = socket(AF_INET, SOCK_STREAM, 0); CHECK(fd[0] >= 0 && !connect(fd[0], (struct sockaddr *)&addr, len));
    fd[1] = accept(listen_fd, NULL, NULL); CHECK(fd[1] >= 0); close(listen_fd);
    for (unsigned i = 0; i < 2; i++) CHECK(!fcntl(fd[i], F_SETFL, O_NONBLOCK));
}
static inline void handshake(ServerPeerTLSConnection *a, ServerPeerTLSConnection *b, bool success) {
    uint64_t until = now_ms()+5000;
    for (;;) {
        PeerResult x = server_peer_tls_handshake(a), y = server_peer_tls_handshake(b);
        if (x == PEER_AUTH || y == PEER_AUTH) { CHECK(!success); return; }
        CHECK((x == PEER_OK || x == PEER_BUSY) && (y == PEER_OK || y == PEER_BUSY));
        if (x == PEER_OK && y == PEER_OK) { CHECK(success); return; }
        CHECK(now_ms() < until);
    }
}
typedef struct TLSFault { size_t chunk; unsigned writes; bool stall, alternate; } TLSFault;
static inline ssize_t fault_write(void *ctx, int fd, const void *data, size_t n) {
    TLSFault *f = ctx;
    if (f->stall || (f->alternate && (++f->writes & 1))) { errno = EAGAIN; return -1; }
    if (f->chunk && n > f->chunk) n = f->chunk;
#ifdef MSG_NOSIGNAL
    return send(fd, data, n, MSG_NOSIGNAL);
#else
    return send(fd, data, n, 0);
#endif
}
