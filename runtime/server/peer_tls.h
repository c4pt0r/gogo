/* Host TLS 1.3 transport. Requires OpenSSL >= 3.0; never linked into MCU.
 * No process-global callbacks, environment configuration or VM access. */
#ifndef GOGO_SERVER_PEER_TLS_H
#define GOGO_SERVER_PEER_TLS_H
#include "peer_config.h"
#include "reactor.h"
typedef struct ServerPeerTLS ServerPeerTLS;
typedef struct ServerPeerTLSConnection ServerPeerTLSConnection;
typedef enum ServerPeerTLSMode {
    SERVER_PEER_TLS_UNVERIFIED, SERVER_PEER_TLS_ACTOR, SERVER_PEER_TLS_DISCOVERY
} ServerPeerTLSMode;
typedef struct ServerPeerTLSConfig {
    Peer128 cluster, peer;
    const char *certificate_file, *private_key_file, *ca_file;
    uint32_t max_connections; /* 1..512, including handshakes */
    bool allow_discovery; /* explicit CA-based seed admission, default false */
} ServerPeerTLSConfig;
typedef struct ServerPeerTLSError {
    const char *field; /* static label, never secret/input bytes */
    int system_errno, verify_error;
    unsigned long library_error;
} ServerPeerTLSError;
/* Blocking startup only. Files <=64 KiB each, regular, no final symlink;
 * parents trusted. Certificate/CA owned by root/euid and not group/world
 * writable. Key owned by euid, exactly 0600, one link, unencrypted PEM.
 * At most 8 certificates in the local chain and 32 explicit trust anchors.
 * No system-root fallback or interactive password callback.
 * Leaf SAN must contain exactly one canonical URI:
 *   urn:gogo:peer:<lowercase 32-hex cluster>:<lowercase 32-hex PeerID>
 * CN, DNS SAN and IP address do not authorize a peer identity. Own chain,
 * validity, client/server purpose, private key and SAN are checked at startup.
 * TLS 1.3 only, mutual certificates, no 0-RTT or resumption. Actor ALPN is
 * gogo-peer/2; allow_discovery additionally accepts gogo-discovery/1. */
ServerResult server_peer_tls_new(const ServerPeerTLSConfig *, ServerPeerTLS **out, ServerPeerTLSError *error);
/* Owner-only after startup; BUSY preserves the context while connections exist. */
ServerResult server_peer_tls_free(ServerPeerTLS *tls);
/* Borrowed NONBLOCK fd remains the caller's responsibility. Fresh SSL state
 * per attempt, no reset/reuse. expected_peer is required for outbound dials;
 * inbound may pass NULL and authorizes the returned identity against its
 * policy AFTER TLS verification. With discovery enabled, an inbound connection
 * may select either protocol; dispatch by verified mode before application I/O.
 * Optional raw socket hooks are owner-only. */
ServerResult server_peer_tls_connection_new(ServerPeerTLS *, int fd, bool dialer, const Peer128 *expected_peer,
                                           const ServerSocketOps *raw_io, ServerPeerTLSConnection **out);
/* Discovery-only outbound connection. Requires allow_discovery. expected_peer
 * is optional: NULL trusts the configured CA + exact cluster/SAN and learns
 * PeerID from the verified certificate. There is NO Actor ALPN fallback.
 * This connection cannot initialize an Actor session; no PeerID dial ordering
 * applies to discovery. Same bounded pool, borrowed fd and owner contract. */
ServerResult server_peer_tls_seed_new(ServerPeerTLS *, int fd, const Peer128 *expected_peer,
                                     const ServerSocketOps *raw_io, ServerPeerTLSConnection **out);
void server_peer_tls_connection_free(ServerPeerTLSConnection *);
/* Drive on ONE I/O owner until OK/BUSY/error. BUSY exposes desired fd events.
 * Caller enforces the handshake deadline and closes on every failure. */
PeerResult server_peer_tls_handshake(ServerPeerTLSConnection *);
uint32_t server_peer_tls_handshake_events(const ServerPeerTLSConnection *);
bool server_peer_tls_identity(const ServerPeerTLSConnection *, Peer128 *peer);
/* UNVERIFIED until TLS, certificate, cluster, ALPN and optional pin all pass;
 * also UNVERIFIED after a fatal error. No caller-controlled mode switching. */
ServerPeerTLSMode server_peer_tls_mode(const ServerPeerTLSConnection *);
/* Verified ACTOR channel belongs to this exact startup credential context.
 * A discovery connection is rejected even with the same credentials/PeerID. */
bool server_peer_tls_channel(const ServerPeerTLSConnection *, const ServerPeerTLS *, Peer128 *peer);
bool server_peer_tls_discovery_channel(const ServerPeerTLSConnection *, const ServerPeerTLS *, Peer128 *peer);
/* Nonblocking authenticated application I/O. EAGAIN means wait for mapped
 * readiness, not a failed session. A pending write must be retried with the
 * same bytes/length. Zero read is verified close_notify; bare TCP EOF is error.
 * On fatal error stop socket I/O and retire transport buffers before freeing
 * TLS. free never accesses/closes the fd, which may already be retired. */
ssize_t server_peer_tls_read(ServerPeerTLSConnection *, void *data, size_t size);
ssize_t server_peer_tls_write(ServerPeerTLSConnection *, const void *data, size_t size);
uint32_t server_peer_tls_events(const ServerPeerTLSConnection *, uint32_t application_events);
uint32_t server_peer_tls_ready(const ServerPeerTLSConnection *, uint32_t fd_events);
bool server_peer_tls_pending(const ServerPeerTLSConnection *);
/* No I/O after a fatal error. This snapshot contains no key/certificate bytes. */
void server_peer_tls_error(const ServerPeerTLSConnection *, ServerPeerTLSError *out);
#endif
