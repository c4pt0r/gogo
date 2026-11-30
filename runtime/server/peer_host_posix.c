#define _POSIX_C_SOURCE 200809L
#include "peer_host.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

struct ServerPeerHost {
    ServerPeerConfig config;
    Peer128 id, boot;
    uint8_t psk[PEER_PSK_BYTES];
    int dir, lock;
};
static const char id_header[] = "gogo-peer-id-v1\n";
enum { ID_BYTES = sizeof id_header-1 + 33 };
static void wipe(void *p, size_t n) { volatile uint8_t *b = p; while (n--) *b++ = 0; }
static bool nonzero(const uint8_t *p, size_t n) { uint8_t any = 0; while (n--) any |= *p++; return any != 0; }
static ServerResult host_error(ServerPeerError *e, ServerResult result, const char *field, int err) {
    if (e) *e = (ServerPeerError){result, 0, err, field};
    return result;
}
/* All requests here fit getentropy's 256-byte bound. Failure is terminal;
 * there is no fallback to time, pid, rand(), or the legacy VM PRNG. */
static bool entropy(void *p, size_t n) {
    int rc;
    do { rc = getentropy(p, n); } while (rc && errno == EINTR);
    if (!rc && nonzero(p, n)) return true;
    if (!rc) errno = EIO;
    wipe(p, n); return false;
}
static bool private_file(int fd, bool single_link) {
    struct stat s;
    if (fstat(fd, &s)) return false;
    if (!S_ISREG(s.st_mode) || s.st_uid != geteuid() || (s.st_mode & 07777) != 0600 ||
        (single_link && s.st_nlink != 1)) { errno = EACCES; return false; }
    return true;
}
static bool read_exact(int fd, void *p, size_t n) {
    uint8_t *b = p; size_t have = 0;
    while (have < n) {
        ssize_t got = read(fd, b+have, n-have);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { if (!got) errno = EINVAL; return false; }
        have += (size_t)got;
    }
    uint8_t extra; ssize_t got;
    do { got = read(fd, &extra, 1); } while (got < 0 && errno == EINTR);
    if (got) { if (got > 0) errno = EINVAL; return false; }
    return true;
}
static bool sync_fd(int fd) {
    int rc; do { rc = fsync(fd); } while (rc && errno == EINTR);
    return rc == 0;
}
static bool read_psk(const char *path, uint8_t out[PEER_PSK_BYTES]) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    char text[65] = {0}; uint8_t key[32] = {0};
    bool ok = private_file(fd, true) && read_exact(fd, text, sizeof text);
    if (ok && text[64] != '\n') { ok = false; errno = EINVAL; }
    if (ok) for (unsigned i = 0; i < 64; i++) {
        unsigned char ch = (unsigned char)text[i]; int n = -1;
        if (ch >= '0' && ch <= '9') n = ch-'0';
        else if (ch >= 'a' && ch <= 'f') n = ch-'a'+10;
        else if (ch >= 'A' && ch <= 'F') n = ch-'A'+10;
        if (n < 0) { ok = false; errno = EINVAL; break; }
        key[i/2] = (uint8_t)((key[i/2] << 4) | n);
    }
    if (ok && !nonzero(key, sizeof key)) { ok = false; errno = EINVAL; }
    int saved = errno;
    if (ok) memcpy(out, key, sizeof key);
    wipe(text, sizeof text); wipe(key, sizeof key); close(fd);
    errno = ok ? 0 : saved ? saved : EINVAL;
    return ok;
}
static bool read_id(int dir, Peer128 *id) {
    int fd = openat(dir, "peer.id", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    char text[ID_BYTES];
    /* A crash between linkat and unlinkat can leave an extra private temp
     * name for the SAME public identity. Preserve that identity on restart. */
    bool ok = private_file(fd, false) && read_exact(fd, text, sizeof text);
    if (ok) {
        ok = !memcmp(text, id_header, sizeof id_header-1) && text[ID_BYTES-1] == '\n';
        text[ID_BYTES-1] = 0;
        if (ok) ok = server_peer_id_parse(text+sizeof id_header-1, id);
        if (!ok) errno = EINVAL;
    }
    int saved = errno; close(fd); errno = saved;
    return ok;
}
static bool create_id(int dir, Peer128 *id) {
    Peer128 fresh, suffix;
    if (!entropy(&fresh, sizeof fresh) || !entropy(&suffix, sizeof suffix)) return false;
    char name[64] = "peer.id.tmp.", text[ID_BYTES+1];
    server_peer_id_format(&suffix, name+strlen(name));
    memcpy(text, id_header, sizeof id_header-1);
    server_peer_id_format(&fresh, text+sizeof id_header-1); text[ID_BYTES-1] = '\n';
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    /* Do not change process umask in a threaded embedding host. */
    bool ok = fchmod(fd, 0600) == 0;
    size_t n = 0;
    while (ok && n < ID_BYTES) {
        ssize_t wrote = write(fd, text+n, ID_BYTES-n);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) { if (!wrote) errno = EIO; ok = false; break; }
        n += (size_t)wrote;
    }
    if (ok) ok = sync_fd(fd);
    int saved = errno;
    if (close(fd) && ok) { ok = false; saved = errno; }
    if (ok && linkat(dir, name, dir, "peer.id", 0)) { ok = false; saved = errno; }
    /* Never overwrite or remove peer.id, even if sync/unlink later fails. */
    if (unlinkat(dir, name, 0) && ok) { ok = false; saved = errno; }
    if (ok && !sync_fd(dir)) { ok = false; saved = errno; }
    if (ok) *id = fresh;
    errno = saved; return ok;
}
ServerResult server_peer_host_open(const ServerPeerConfig *c, ServerPeerHost **out, ServerPeerError *e) {
    if (!out) return host_error(e, SERVER_INVALID, "host", 0);
    *out = NULL;
    ServerResult result = server_peer_config_validate(c, e);
    if (result != SERVER_OK) return result;
    ServerPeerHost *h = calloc(1, sizeof *h);
    if (!h) return host_error(e, SERVER_NOMEM, "host", 0);
    h->config = *c; h->dir = h->lock = -1;
    const char *field = "psk-file";
    if (!read_psk(c->psk_file, h->psk)) goto fail;
    field = "state-dir";
    h->dir = open(c->state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (h->dir < 0) goto fail;
    struct stat st;
    if (fstat(h->dir, &st)) goto fail;
    if (st.st_uid != geteuid() || (st.st_mode & 07777) != 0700) { errno = EACCES; goto fail; }
    field = "identity-lock";
    /* O_NONBLOCK also avoids a hostile FIFO stalling startup before fstat. */
    h->lock = openat(h->dir, "peer.lock", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (h->lock >= 0) {
        if (fchmod(h->lock, 0600)) goto fail;
    } else if (errno == EEXIST) {
        h->lock = openat(h->dir, "peer.lock", O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    }
    if (h->lock < 0 || !private_file(h->lock, true)) goto fail;
    if (flock(h->lock, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            server_peer_host_close(h); return host_error(e, SERVER_BUSY, field, EWOULDBLOCK);
        }
        goto fail;
    }
    field = "peer.id";
    if (!read_id(h->dir, &h->id) && (errno != ENOENT || !create_id(h->dir, &h->id))) goto fail;
    /* Also sync after an earlier attempt failed following publication. */
    if (!sync_fd(h->dir)) goto fail;
    for (uint32_t i = 0; i < c->peer_count; i++) if (peer128_equal(&c->peers[i].id, &h->id)) {
        server_peer_host_close(h); return host_error(e, SERVER_INVALID, "peer-self", 0);
    }
    field = "peer-boot";
    if (!entropy(&h->boot, sizeof h->boot)) goto fail;
    *out = h; return host_error(e, SERVER_OK, NULL, 0);
fail:
    result = host_error(e, SERVER_IO, field, errno);
    server_peer_host_close(h); return result;
}
void server_peer_host_close(ServerPeerHost *h) {
    if (!h) return;
    /* close, not LOCK_UN: inherited descriptors retain the process lock
     * until all copies close. Hosts must open after fork, before threads. */
    if (h->lock >= 0) close(h->lock);
    if (h->dir >= 0) close(h->dir);
    wipe(h, sizeof *h); free(h);
}
const ServerPeerConfig *server_peer_host_config(const ServerPeerHost *h) { return &h->config; }
const Peer128 *server_peer_host_id(const ServerPeerHost *h) { return &h->id; }
const Peer128 *server_peer_host_boot(const ServerPeerHost *h) { return &h->boot; }
const ServerPeerSeed *server_peer_host_find(const ServerPeerHost *h, const Peer128 *id) {
    if (h && id) for (uint32_t i = 0; i < h->config.peer_count; i++)
        if (peer128_equal(&h->config.peers[i].id, id)) return &h->config.peers[i];
    return NULL;
}
PeerResult server_peer_host_session_init(const ServerPeerHost *h, PeerSessionLease *l,
                                        uint64_t caps, uint64_t now, PeerSession *out) {
    return server_peer_host_session_init_required(h, l, caps, PEER_CAP_IDENTITY, now, out);
}
PeerResult server_peer_host_session_init_required(const ServerPeerHost *h, PeerSessionLease *l,
                                        uint64_t caps, uint64_t required, uint64_t now, PeerSession *out) {
    if (!h || !l || !out || (caps & ~PEER_CAP_KNOWN) ||
        !(required & PEER_CAP_IDENTITY) || (required & ~caps) ||
        (caps & (PEER_CAP_IDENTITY | PEER_CAP_REF64)) != (PEER_CAP_IDENTITY | PEER_CAP_REF64)) return PEER_INVALID;
    if (!server_peer_host_find(h, &l->peer)) return PEER_UNKNOWN_ROUTE;
    PeerHello hello = {.role = peer128_compare(&h->id, &l->peer) < 0 ? PEER_DIALER : PEER_ACCEPTOR,
        .auth = PEER_HMAC, .capabilities = caps, .required = required,
        .max_frame = PEER_FRAME_MAX, .cluster = h->config.cluster, .peer = h->id, .boot = h->boot};
    if (!entropy(hello.nonce, sizeof hello.nonce)) return PEER_AUTH;
    return peer_session_init(out, l, &hello, h->psk, now, h->config.handshake_ms);
}
