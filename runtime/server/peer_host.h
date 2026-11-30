/* Persistent process identity and security startup. Host-only;
 * the owner holds this object until all sessions and workers have stopped. */
#ifndef GOGO_SERVER_PEER_HOST_H
#define GOGO_SERVER_PEER_HOST_H
#include "peer_config.h"
#include "peer_tls.h"
typedef struct ServerPeerHost ServerPeerHost;

/* Blocking startup I/O, before worker/reactor threads start. state-dir must
 * already exist, be owned by effective uid, and have mode 0700. On a local
 * filesystem it is exclusively locked until close. Never unlink/replace a
 * live state directory or its lock, or clone it for a different peer.
 * In HMAC mode peer.id is atomically created once. TLS mode requires an
 * already provisioned identity matching the certificate; never regenerates it.
 * PSK file: owner-only regular file, exactly 64 hex digits + newline, holding
 * 32 independently generated random bytes. No default or password fallback.
 * No listen/connect is performed. A failed open leaves *out NULL and may
 * leave a valid newly created identity, which is reused on the next open. */
ServerResult server_peer_host_open(const ServerPeerConfig *config, ServerPeerHost **out, ServerPeerError *error);
/* Offline provisioning: locks the private state directory, atomically creates
 * peer.id if absent, returns the persistent ID, then unlocks. No key, network,
 * certificate, VM or thread needed. Existing invalid state is never replaced. */
ServerResult server_peer_identity_init(const char *state_dir, Peer128 *out, ServerPeerError *error);
void server_peer_host_close(ServerPeerHost *host);
const ServerPeerConfig *server_peer_host_config(const ServerPeerHost *host);
const Peer128 *server_peer_host_id(const ServerPeerHost *host);
const Peer128 *server_peer_host_boot(const ServerPeerHost *host);
const ServerPeerSeed *server_peer_host_find(const ServerPeerHost *host, const Peer128 *id);
/* NULL for explicit HMAC hosts. Borrowed until host close, after all users. */
ServerPeerTLS *server_peer_host_tls(const ServerPeerHost *host);
/* Owner-only session setup; lease belongs to the same controller and is
 * retained across reconnects. Rejects peers absent from the static list.
 * Capabilities must describe the actual host codec; identity + Ref64 are
 * mandatory for this native-wide host. Fresh OS entropy for every attempt.
 * Entropy failure returns PEER_AUTH, with no session/lease mutation. The
 * returned session still needs real HELLO/AUTH/READY and cleanup fencing. */
PeerResult server_peer_host_session_init(const ServerPeerHost *host, PeerSessionLease *lease,
                                        uint64_t capabilities, uint64_t now, PeerSession *out);
/* Additional mandatory capabilities are authenticated in HELLO, before
 * READY. required must include IDENTITY and be a subset of capabilities. */
PeerResult server_peer_host_session_init_required(const ServerPeerHost *host, PeerSessionLease *lease,
                                        uint64_t capabilities, uint64_t required, uint64_t now, PeerSession *out);
/* Verified connection must belong to this host's credential context. */
PeerResult server_peer_host_session_tls(const ServerPeerHost *host, PeerSessionLease *lease,
                                        const ServerPeerTLSConnection *channel, uint64_t capabilities,
                                        uint64_t required, uint64_t now, PeerSession *out);
#endif
