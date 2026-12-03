#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_tls.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#if OPENSSL_VERSION_NUMBER < 0x30000000L
#error "The host peer TLS backend requires OpenSSL >= 3.0"
#endif

#define TLS_FILE_MAX (64u * 1024u)
static const unsigned char alpn[] = "\x0b" "gogo-peer/2";
static const unsigned char discovery_alpn[] = "\x10" "gogo-discovery/1";
static const char identity_prefix[] = "urn:gogo:peer:";

struct ServerPeerTLS {
    SSL_CTX *ssl;
    BIO_METHOD *bio;
    Peer128 cluster, peer;
    uint32_t limit, live;
    bool allow_discovery;
};
struct ServerPeerTLSConnection {
    ServerPeerTLS *owner;
    SSL *ssl;
    ServerSocketOps raw;
    int fd;
    Peer128 expected, remote;
    bool check_peer, ready, failed, eof;
    /* The last SSL_read wanted socket bytes: what read-ahead buffered is
     * an incomplete record, so only a socket edge can make progress. */
    bool starved;
    ServerPeerTLSMode requested, negotiated;
    uint32_t handshake_want, read_want, write_want;
    const void *write_data;
    size_t write_size;
    ServerPeerTLSError error;
};

static void error_set(ServerPeerTLSError *e, const char *field, int syserr) {
    if (e) *e = (ServerPeerTLSError){ .field = field, .system_errno = syserr, .library_error = ERR_peek_last_error() };
}
static bool space(unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* Snapshot each input before parsing; no filename-based library loader can
 * reopen a different inode or read an unbounded stream. */
static ServerResult file_read(const char *path, bool key, unsigned char **out, size_t *size,
                              ServerPeerTLSError *error, const char *field) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) { error_set(error, field, errno); return SERVER_IO; }
    struct stat st;
    int saved = 0;
    if (fstat(fd, &st)) saved = errno;
    else if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > TLS_FILE_MAX ||
        (key ? (st.st_uid != geteuid() || (st.st_mode & 07777) != 0600 || st.st_nlink != 1) :
               ((st.st_uid != 0 && st.st_uid != geteuid()) || (st.st_mode & 0022)))) saved = EACCES;
    if (saved) { close(fd); error_set(error, field, saved); return SERVER_IO; }
    unsigned char *p = malloc(TLS_FILE_MAX + 1);
    if (!p) { close(fd); error_set(error, field, ENOMEM); return SERVER_NOMEM; }
    size_t n = 0;
    while (n <= TLS_FILE_MAX) {
        ssize_t k = read(fd, p+n, TLS_FILE_MAX+1-n);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) { saved = errno; break; }
        if (!k) break;
        n += (size_t)k;
    }
    close(fd);
    if (!saved && (!n || n > TLS_FILE_MAX || memchr(p, 0, n))) saved = EINVAL;
    if (saved) {
        if (key) OPENSSL_cleanse(p, TLS_FILE_MAX+1);
        free(p); error_set(error, field, saved); return SERVER_IO;
    }
    p[n] = 0; *out = p; *size = n; return SERVER_OK;
}

static STACK_OF(X509) *certificates(const unsigned char *p, size_t size, int limit) {
    const char begin[] = "-----BEGIN CERTIFICATE-----", end[] = "-----END CERTIFICATE-----";
    STACK_OF(X509) *certs = sk_X509_new_null();
    if (!certs) return NULL;
    while (size) {
        if (space(*p)) { p++; size--; continue; }
        if (sk_X509_num(certs) == limit || size < sizeof begin-1 || memcmp(p, begin, sizeof begin-1)) goto bad;
        const unsigned char *tail = (const unsigned char *)strstr((const char *)p+sizeof begin-1, end);
        if (!tail) goto bad;
        size_t n = (size_t)(tail-p) + sizeof end-1;
        BIO *in = BIO_new_mem_buf(p, (int)n);
        if (!in) goto bad;
        X509 *cert = PEM_read_bio_X509(in, NULL, NULL, NULL);
        BIO_free(in);
        if (!cert) goto bad;
        if (!sk_X509_push(certs, cert)) { X509_free(cert); goto bad; }
        p += n; size -= n;
    }
    if (sk_X509_num(certs)) return certs;
bad:
    sk_X509_pop_free(certs, X509_free); return NULL;
}

static int no_password(char *buf, int size, int rwflag, void *ctx) {
    (void)buf; (void)size; (void)rwflag; (void)ctx; return 0;
}
static EVP_PKEY *private_key(const unsigned char *p, size_t n) {
    /* Only a single unencrypted PEM key. Never fall back to a terminal prompt. */
    while (n && space(*p)) { p++; n--; }
    static const char *const kinds[] = { "PRIVATE KEY", "EC PRIVATE KEY", "RSA PRIVATE KEY" };
    bool found = false;
    for (size_t i = 0; i < sizeof kinds/sizeof *kinds; i++) {
        char begin[64]; int len = snprintf(begin, sizeof begin, "-----BEGIN %s-----", kinds[i]);
        if (n >= (size_t)len && !memcmp(p, begin, (size_t)len)) found = true;
    }
    if (!found || strstr((const char *)p, "ENCRYPTED")) return NULL;
    BIO *in = BIO_new_mem_buf(p, (int)n);
    if (!in) return NULL;
    EVP_PKEY *key = PEM_read_bio_PrivateKey(in, NULL, no_password, NULL);
    char rest[256]; int got;
    while ((got = BIO_read(in, rest, sizeof rest)) > 0) {
        for (int i = 0; i < got; i++) if (!space((unsigned char)rest[i])) { EVP_PKEY_free(key); key = NULL; }
    }
    BIO_free(in); return key;
}
static bool lower_hex(const unsigned char *p, Peer128 *id) {
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 16; i++) {
        unsigned v = 0;
        for (unsigned j = 0; j < 2; j++) {
            unsigned c = p[2*i+j];
            if (c >= '0' && c <= '9') c -= '0';
            else if (c >= 'a' && c <= 'f') c = c-'a'+10;
            else return false;
            v = 16*v+c;
        }
        id->bytes[i] = (uint8_t)v; nonzero |= v;
    }
    return nonzero != 0;
}
static bool certificate_identity(X509 *cert, const Peer128 *cluster, Peer128 *peer) {
    if (!cert) return false;
    int critical = 0;
    GENERAL_NAMES *names = X509_get_ext_d2i(cert, NID_subject_alt_name, &critical, NULL);
    if (!names) return false; /* includes duplicate SAN extensions */
    unsigned matches = 0; bool valid = true;
    Peer128 found = {{0}};
    for (int i = 0; i < sk_GENERAL_NAME_num(names); i++) {
        GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
        if (name->type != GEN_URI) continue;
        const unsigned char *p = ASN1_STRING_get0_data(name->d.uniformResourceIdentifier);
        int n = ASN1_STRING_length(name->d.uniformResourceIdentifier);
        if (n < (int)sizeof identity_prefix-1 || memcmp(p, identity_prefix, sizeof identity_prefix-1)) continue;
        matches++;
        Peer128 group;
        size_t prefix = sizeof identity_prefix-1;
        if (n != (int)(prefix+65) || p[prefix+32] != ':' ||
            !lower_hex(p+prefix, &group) || !lower_hex(p+prefix+33, &found) ||
            !peer128_equal(&group, cluster)) valid = false;
    }
    GENERAL_NAMES_free(names);
    if (!valid || matches != 1) return false;
    *peer = found; return true;
}
static bool verify_local(SSL_CTX *ssl, STACK_OF(X509) *chain, int purpose, ServerPeerTLSError *error) {
    X509_STORE_CTX *check = X509_STORE_CTX_new();
    if (!check) return false;
    bool ok = X509_STORE_CTX_init(check, SSL_CTX_get_cert_store(ssl), sk_X509_value(chain, 0), chain) == 1 &&
        X509_STORE_CTX_set_purpose(check, purpose) == 1;
    if (ok) {
        X509_VERIFY_PARAM *param = X509_STORE_CTX_get0_param(check);
        X509_VERIFY_PARAM_set_depth(param, 8);
        X509_VERIFY_PARAM_set_auth_level(param, 2);
        ok = X509_verify_cert(check) == 1;
    }
    if (!ok && error) error->verify_error = X509_STORE_CTX_get_error(check);
    X509_STORE_CTX_free(check); return ok;
}

static int select_alpn(SSL *ssl, const unsigned char **out, unsigned char *size,
                       const unsigned char *in, unsigned n, void *arg) {
    (void)ssl; const ServerPeerTLS *tls = arg;
    const unsigned char *actor = NULL, *discovery = NULL;
    /* Validate the entire vector before selecting. Each native dialer offers
     * one protocol only. If a foreign client offers both, prefer Actor; the
     * selected mode still gates the appropriate application handler. */
    for (unsigned i = 0; i < n;) {
        unsigned len = in[i++];
        if (!len || len > n-i) return SSL_TLSEXT_ERR_ALERT_FATAL;
        if (len == sizeof alpn-2 && !memcmp(in+i, alpn+1, len)) actor = in+i;
        if (tls->allow_discovery && len == sizeof discovery_alpn-2 && !memcmp(in+i, discovery_alpn+1, len)) discovery = in+i;
        i += len;
    }
    if (!actor && !discovery) return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = actor ? actor : discovery;
    *size = actor ? sizeof alpn-2 : sizeof discovery_alpn-2;
    return SSL_TLSEXT_ERR_OK;
}
static int bio_create(BIO *b) { BIO_set_init(b, 1); BIO_set_data(b, NULL); return 1; }
static int bio_destroy(BIO *b) { if (b) BIO_set_data(b, NULL); return 1; }
static long bio_ctrl(BIO *b, int cmd, long n, void *p) {
    (void)b; (void)n; (void)p; return cmd == BIO_CTRL_FLUSH ? 1 : 0;
}
static int bio_read(BIO *b, char *data, int n) {
    ServerPeerTLSConnection *c = BIO_get_data(b); BIO_clear_retry_flags(b);
    ssize_t got = c->raw.read ? c->raw.read(c->raw.ctx, c->fd, data, (size_t)n) : recv(c->fd, data, (size_t)n, 0);
    if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_read(b);
    return (int)got;
}
static int bio_write(BIO *b, const char *data, int n) {
    ServerPeerTLSConnection *c = BIO_get_data(b); BIO_clear_retry_flags(b);
    ssize_t sent;
    if (c->raw.write) sent = c->raw.write(c->raw.ctx, c->fd, data, (size_t)n);
    else {
#ifdef MSG_NOSIGNAL
        sent = send(c->fd, data, (size_t)n, MSG_NOSIGNAL);
#else
        sent = send(c->fd, data, (size_t)n, 0);
#endif
    }
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_write(b);
    return (int)sent;
}

ServerResult server_peer_tls_new(const ServerPeerTLSConfig *config, ServerPeerTLS **out, ServerPeerTLSError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!config || !peer128_valid(&config->cluster) || !peer128_valid(&config->peer) ||
        !config->certificate_file || !config->private_key_file || !config->ca_file ||
        !config->max_connections || config->max_connections > 512) { error_set(error, "config", 0); return SERVER_INVALID; }
    ERR_clear_error();
    ServerPeerTLS *tls = calloc(1, sizeof *tls);
    if (!tls) return SERVER_NOMEM;
    tls->cluster = config->cluster; tls->peer = config->peer; tls->limit = config->max_connections;
    tls->allow_discovery = config->allow_discovery;
    unsigned char *bytes = NULL; size_t size = 0;
    STACK_OF(X509) *chain = NULL, *roots = NULL;
    EVP_PKEY *key = NULL;
    ServerResult result = SERVER_INVALID;
    const char *field = "context";
    tls->ssl = SSL_CTX_new(TLS_method());
    tls->bio = BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(), "gogo peer socket");
    if (!tls->ssl || !tls->bio || !BIO_meth_set_create(tls->bio, bio_create) ||
        !BIO_meth_set_destroy(tls->bio, bio_destroy) || !BIO_meth_set_ctrl(tls->bio, bio_ctrl) ||
        !BIO_meth_set_read(tls->bio, bio_read) || !BIO_meth_set_write(tls->bio, bio_write)) goto failed;
    if (!SSL_CTX_set_min_proto_version(tls->ssl, TLS1_3_VERSION) || !SSL_CTX_set_max_proto_version(tls->ssl, TLS1_3_VERSION)) goto failed;
    SSL_CTX_set_security_level(tls->ssl, 2);
    SSL_CTX_set_verify(tls->ssl, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    SSL_CTX_set_verify_depth(tls->ssl, 8);
    SSL_CTX_set_max_cert_list(tls->ssl, TLS_FILE_MAX);
    SSL_CTX_set_options(tls->ssl, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
    SSL_CTX_set_session_cache_mode(tls->ssl, SSL_SESS_CACHE_OFF);
    if (!SSL_CTX_set_num_tickets(tls->ssl, 0) || !SSL_CTX_set_max_early_data(tls->ssl, 0)) goto failed;
    /* Read-ahead: one recv takes the header and body of a record (and any
     * following records) instead of two. Buffered ciphertext is not counted
     * by SSL_pending, so server_peer_tls_pending uses SSL_has_pending. */
    SSL_CTX_set_read_ahead(tls->ssl, 1);
    SSL_CTX_set_mode(tls->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_alpn_select_cb(tls->ssl, select_alpn, tls);
    if (SSL_CTX_set_alpn_protos(tls->ssl, alpn, sizeof alpn-1)) goto failed;
    field = "ca-file";
    result = file_read(config->ca_file, false, &bytes, &size, error, field);
    if (result != SERVER_OK) goto done;
    roots = certificates(bytes, size, 32); free(bytes); bytes = NULL;
    result = SERVER_INVALID;
    if (!roots) goto failed;
    for (int i = 0; i < sk_X509_num(roots); i++) {
        X509 *root = sk_X509_value(roots, i);
        if (X509_check_ca(root) <= 0 || !X509_STORE_add_cert(SSL_CTX_get_cert_store(tls->ssl), root)) goto failed;
    }
    field = "certificate-file";
    result = file_read(config->certificate_file, false, &bytes, &size, error, field);
    if (result != SERVER_OK) goto done;
    chain = certificates(bytes, size, 8); free(bytes); bytes = NULL;
    result = SERVER_INVALID;
    Peer128 id;
    if (!chain || !certificate_identity(sk_X509_value(chain, 0), &tls->cluster, &id) || !peer128_equal(&id, &tls->peer)) goto failed;
    if (!verify_local(tls->ssl, chain, X509_PURPOSE_SSL_CLIENT, error) ||
        !verify_local(tls->ssl, chain, X509_PURPOSE_SSL_SERVER, error)) goto failed;
    if (!SSL_CTX_use_certificate(tls->ssl, sk_X509_value(chain, 0))) goto failed;
    for (int i = 1; i < sk_X509_num(chain); i++) if (!SSL_CTX_add1_chain_cert(tls->ssl, sk_X509_value(chain, i))) goto failed;
    field = "private-key-file";
    result = file_read(config->private_key_file, true, &bytes, &size, error, field);
    if (result != SERVER_OK) goto done;
    key = private_key(bytes, size); OPENSSL_cleanse(bytes, TLS_FILE_MAX+1); free(bytes); bytes = NULL;
    result = SERVER_INVALID;
    if (!key || !SSL_CTX_use_PrivateKey(tls->ssl, key) || !SSL_CTX_check_private_key(tls->ssl)) goto failed;
    *out = tls; tls = NULL; result = SERVER_OK; goto done;
failed:
    if (error) { error->field = field; error->library_error = ERR_peek_last_error(); }
done:
    EVP_PKEY_free(key); sk_X509_pop_free(chain, X509_free); sk_X509_pop_free(roots, X509_free);
    if (tls) { SSL_CTX_free(tls->ssl); BIO_meth_free(tls->bio); free(tls); }
    return result;
}
ServerResult server_peer_tls_free(ServerPeerTLS *tls) {
    if (!tls) return SERVER_OK;
    if (__atomic_load_n(&tls->live, __ATOMIC_ACQUIRE)) return SERVER_BUSY;
    SSL_CTX_free(tls->ssl); BIO_meth_free(tls->bio); free(tls); return SERVER_OK;
}
static ServerResult connection_open(ServerPeerTLS *, int, bool, ServerPeerTLSMode, const Peer128 *,
                                    const ServerSocketOps *, ServerPeerTLSConnection **);
static ServerResult connection_new(ServerPeerTLS *tls, int fd, bool dialer, ServerPeerTLSMode mode,
                                   const Peer128 *expected, const ServerSocketOps *raw, ServerPeerTLSConnection **out) {
    if (!out) return SERVER_INVALID;
    *out = NULL;
    if (!tls || fd < 0 || (dialer && mode == SERVER_PEER_TLS_ACTOR && !expected) ||
        (mode == SERVER_PEER_TLS_DISCOVERY && !tls->allow_discovery) || (expected &&
        (!peer128_valid(expected) || peer128_equal(expected, &tls->peer)))) return SERVER_INVALID;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK)) return SERVER_INVALID;
    /* live is shared by the I/O shards that create connections (design
     * §7.2): one slot is taken with a compare-and-swap, returned on failure. */
    uint32_t live = __atomic_load_n(&tls->live, __ATOMIC_RELAXED);
    do { if (live >= tls->limit) return SERVER_FULL; }
    while (!__atomic_compare_exchange_n(&tls->live, &live, live+1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    ServerResult r = connection_open(tls, fd, dialer, mode, expected, raw, out);
    if (r != SERVER_OK) __atomic_sub_fetch(&tls->live, 1, __ATOMIC_ACQ_REL);
    return r;
}
static ServerResult connection_open(ServerPeerTLS *tls, int fd, bool dialer, ServerPeerTLSMode mode,
                                    const Peer128 *expected, const ServerSocketOps *raw, ServerPeerTLSConnection **out) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) return SERVER_IO;
#endif
    ServerPeerTLSConnection *c = calloc(1, sizeof *c);
    if (!c) return SERVER_NOMEM;
    c->owner = tls; c->fd = fd; c->check_peer = expected != NULL;
    c->requested = dialer ? mode : SERVER_PEER_TLS_UNVERIFIED;
    if (expected) c->expected = *expected;
    if (raw) c->raw = *raw;
    c->read_want = SERVER_READ; c->write_want = SERVER_WRITE;
    c->handshake_want = dialer ? SERVER_WRITE : SERVER_READ;
    c->ssl = SSL_new(tls->ssl);
    BIO *bio = BIO_new(tls->bio);
    if (!c->ssl || !bio) { SSL_free(c->ssl); BIO_free(bio); free(c); return SERVER_NOMEM; }
    if (dialer && mode == SERVER_PEER_TLS_DISCOVERY && SSL_set_alpn_protos(c->ssl, discovery_alpn, sizeof discovery_alpn-1)) {
        SSL_free(c->ssl); BIO_free(bio); free(c); return SERVER_NOMEM;
    }
    BIO_set_data(bio, c); SSL_set_bio(c->ssl, bio, bio);
    if (dialer) SSL_set_connect_state(c->ssl); else SSL_set_accept_state(c->ssl);
    *out = c; return SERVER_OK;
}
ServerResult server_peer_tls_connection_new(ServerPeerTLS *tls, int fd, bool dialer, const Peer128 *expected,
                                           const ServerSocketOps *raw, ServerPeerTLSConnection **out) {
    return connection_new(tls, fd, dialer, SERVER_PEER_TLS_ACTOR, expected, raw, out);
}
ServerResult server_peer_tls_seed_new(ServerPeerTLS *tls, int fd, const Peer128 *expected,
                                     const ServerSocketOps *raw, ServerPeerTLSConnection **out) {
    return connection_new(tls, fd, true, SERVER_PEER_TLS_DISCOVERY, expected, raw, out);
}
void server_peer_tls_connection_free(ServerPeerTLSConnection *c) {
    if (!c) return;
    SSL_free(c->ssl); __atomic_sub_fetch(&c->owner->live, 1, __ATOMIC_ACQ_REL); free(c);
}
static void fatal(ServerPeerTLSConnection *c, const char *field, int syserr) {
    c->failed = true;
    error_set(&c->error, field, syserr);
    c->error.verify_error = (int)SSL_get_verify_result(c->ssl);
}
/* Must be the next OpenSSL call on the same owner after each failed I/O. */
static uint32_t io_error(ServerPeerTLSConnection *c, int result, bool reading, const char *field) {
    int saved = errno, e = SSL_get_error(c->ssl, result);
    if (e == SSL_ERROR_WANT_READ) return SERVER_READ;
    if (e == SSL_ERROR_WANT_WRITE) return SERVER_WRITE;
    if (reading && e == SSL_ERROR_ZERO_RETURN) c->eof = true;
    else fatal(c, field, e == SSL_ERROR_SYSCALL ? saved : 0);
    return 0;
}
PeerResult server_peer_tls_handshake(ServerPeerTLSConnection *c) {
    if (!c) return PEER_INVALID;
    if (c->failed) return PEER_AUTH;
    if (c->ready) return PEER_OK;
    ERR_clear_error(); errno = 0;
    int n = SSL_do_handshake(c->ssl);
    if (n != 1) { c->handshake_want = io_error(c, n, false, "handshake"); return c->failed ? PEER_AUTH : PEER_BUSY; }
    const unsigned char *selected; unsigned len;
    SSL_get0_alpn_selected(c->ssl, &selected, &len);
    ServerPeerTLSMode mode = SERVER_PEER_TLS_UNVERIFIED;
    if (len == sizeof alpn-2 && !memcmp(selected, alpn+1, len)) mode = SERVER_PEER_TLS_ACTOR;
    if (c->owner->allow_discovery && len == sizeof discovery_alpn-2 && !memcmp(selected, discovery_alpn+1, len)) mode = SERVER_PEER_TLS_DISCOVERY;
    X509 *cert = SSL_get1_peer_certificate(c->ssl);
    bool ok = SSL_get_verify_result(c->ssl) == X509_V_OK && !SSL_session_reused(c->ssl) &&
        mode != SERVER_PEER_TLS_UNVERIFIED && (!c->requested || c->requested == mode) &&
        certificate_identity(cert, &c->owner->cluster, &c->remote) && !peer128_equal(&c->remote, &c->owner->peer) &&
        (!c->check_peer || peer128_equal(&c->expected, &c->remote));
    X509_free(cert);
    if (!ok) { fatal(c, "remote-identity", 0); return PEER_AUTH; }
    c->negotiated = mode; c->ready = true; c->handshake_want = 0; return PEER_OK;
}
uint32_t server_peer_tls_handshake_events(const ServerPeerTLSConnection *c) { return c && !c->failed ? c->handshake_want : 0; }
bool server_peer_tls_identity(const ServerPeerTLSConnection *c, Peer128 *out) {
    if (!c || !c->ready || c->failed || !out) return false;
    *out = c->remote; return true;
}
ServerPeerTLSMode server_peer_tls_mode(const ServerPeerTLSConnection *c) {
    return c && c->ready && !c->failed ? c->negotiated : SERVER_PEER_TLS_UNVERIFIED;
}
bool server_peer_tls_channel(const ServerPeerTLSConnection *c, const ServerPeerTLS *owner, Peer128 *out) {
    return owner && c && c->owner == owner && server_peer_tls_mode(c) == SERVER_PEER_TLS_ACTOR && server_peer_tls_identity(c, out);
}
bool server_peer_tls_discovery_channel(const ServerPeerTLSConnection *c, const ServerPeerTLS *owner, Peer128 *out) {
    return owner && c && c->owner == owner && server_peer_tls_mode(c) == SERVER_PEER_TLS_DISCOVERY && server_peer_tls_identity(c, out);
}
ssize_t server_peer_tls_read(ServerPeerTLSConnection *c, void *data, size_t size) {
    if (!c || !data || !size || size > INT_MAX) { errno = EINVAL; return -1; }
    if (!c->ready || c->failed) { errno = EIO; return -1; }
    if (c->eof) return 0;
    if (c->write_data && c->write_want == SERVER_WRITE) { errno = EAGAIN; return -1; }
    ERR_clear_error(); errno = 0;
    int n = SSL_read(c->ssl, data, (int)size);
    if (n > 0) { c->read_want = SERVER_READ; c->starved = false; return n; }
    c->read_want = io_error(c, n, true, "read");
    c->starved = c->read_want == SERVER_READ;
    if (c->eof) return 0;
    errno = c->failed ? EIO : EAGAIN; return -1;
}
ssize_t server_peer_tls_write(ServerPeerTLSConnection *c, const void *data, size_t size) {
    if (!c || !data || !size || size > INT_MAX) { errno = EINVAL; return -1; }
    if (!c->ready || c->failed || c->eof) { errno = EIO; return -1; }
    if (c->read_want == SERVER_WRITE) { errno = EAGAIN; return -1; }
    if (c->write_data && (c->write_data != data || c->write_size != size)) {
        fatal(c, "write-retry", EINVAL); errno = EINVAL; return -1;
    }
    ERR_clear_error(); errno = 0;
    int n = SSL_write(c->ssl, data, (int)size);
    if (n > 0) { c->write_data = NULL; c->write_size = 0; c->write_want = SERVER_WRITE; return n; }
    c->write_data = data; c->write_size = size;
    c->write_want = io_error(c, n, false, "write");
    errno = c->failed ? EIO : EAGAIN; return -1;
}
uint32_t server_peer_tls_events(const ServerPeerTLSConnection *c, uint32_t app) {
    if (!c || !c->ready || c->failed) return 0;
    if (c->write_data && c->write_want == SERVER_WRITE) return (app & SERVER_WRITE) ? SERVER_WRITE : 0;
    if (c->read_want == SERVER_WRITE) return (app & SERVER_READ) ? SERVER_WRITE : 0;
    return ((app & SERVER_READ) ? c->read_want : 0) | ((app & SERVER_WRITE) ? c->write_want : 0);
}
uint32_t server_peer_tls_ready(const ServerPeerTLSConnection *c, uint32_t fd) {
    if (!c || !c->ready || c->failed) return 0;
    if (fd & SERVER_END) fd |= SERVER_READ | SERVER_WRITE;
    if (c->write_data && c->write_want == SERVER_WRITE) return fd & SERVER_WRITE;
    if (c->read_want == SERVER_WRITE) return (fd & SERVER_WRITE) ? SERVER_READ : 0;
    return ((fd & c->read_want) ? SERVER_READ : 0) | ((fd & c->write_want) ? SERVER_WRITE : 0);
}
/* Decrypted bytes, or buffered ciphertext that may hold a whole record
 * (read-ahead fills the buffer past the record SSL_read returned; no socket
 * edge will announce it). After a read that wanted more socket bytes, the
 * buffer holds only part of a record: wait for the socket, never spin. */
bool server_peer_tls_pending(const ServerPeerTLSConnection *c) {
    return c && c->ready && !c->failed && !c->eof &&
        !(c->write_data && c->write_want == SERVER_WRITE) &&
        (SSL_pending(c->ssl) > 0 || (!c->starved && SSL_has_pending(c->ssl)));
}
void server_peer_tls_error(const ServerPeerTLSConnection *c, ServerPeerTLSError *out) {
    if (out) *out = c ? c->error : (ServerPeerTLSError){ .field = "connection" };
}
