/* Host peer startup inputs. No VM pointers, DNS, sockets or filesystem writes
 * during parsing. The controller owns the returned immutable snapshot. */
#ifndef GOGO_SERVER_PEER_CONFIG_H
#define GOGO_SERVER_PEER_CONFIG_H
#include "inbox.h"
#include "../dist/peer/session.h"

#define SERVER_PEER_LIMIT 256u
#define SERVER_PEER_PATH 1024u
#define SERVER_PEER_CONFIG_BYTES 65536u
#define SERVER_PEER_SEEDS 16u
#define SERVER_PEER_RANGES 16u
enum { SERVER_DISCOVERY_STATIC, SERVER_DISCOVERY_JOIN, SERVER_DISCOVERY_BOOTSTRAP };
typedef struct ServerPeerAddress { uint8_t ip[4]; uint16_t port; } ServerPeerAddress;
typedef struct ServerPeerSeed { Peer128 id; ServerPeerAddress address; } ServerPeerSeed;
typedef struct ServerPeerRange { uint8_t network[4], bits; } ServerPeerRange;
typedef struct ServerPeerConfig {
    Peer128 cluster;
    ServerPeerAddress listen, advertise;
    char state_dir[SERVER_PEER_PATH], psk_file[SERVER_PEER_PATH];
    char tls_cert_file[SERVER_PEER_PATH], tls_key_file[SERVER_PEER_PATH], tls_ca_file[SERVER_PEER_PATH];
    uint8_t security; /* explicit experimental-hmac or mutual-tls; no fallback */
    uint32_t peer_count, max_pending, handshake_ms, connect_ms;
    ServerPeerSeed peers[SERVER_PEER_LIMIT];
    /* Zero/zero in programmatic inputs selects 1000/5000 ms defaults.
     * Otherwise 1 <= heartbeat_ms < heartbeat_timeout_ms <= 60000. */
    uint32_t heartbeat_ms, heartbeat_timeout_ms;
    uint32_t drain_ms; /* zero in programmatic inputs selects 1000 ms */
    uint32_t app_drain_ms; /* application drain; zero in programmatic inputs selects 5000 ms */
    uint8_t discovery;
    char peer_name[32];
    uint32_t seed_count, range_count, max_peers, max_discovery, discovery_ms, member_ttl_ms;
    ServerPeerSeed seeds[SERVER_PEER_SEEDS]; /* optional ID pin, zero learns certificate ID */
    ServerPeerRange ranges[SERVER_PEER_RANGES];
} ServerPeerConfig;
typedef struct ServerPeerError {
    ServerResult result;
    uint32_t line; /* configuration line, otherwise zero */
    int system_errno;
    const char *field; /* static diagnostic label; never input or key material */
} ServerPeerError;

/* Text IDs are exactly 32 hex digits, nonzero. Output unchanged on failure. */
bool server_peer_id_parse(const char *text, Peer128 *out);
void server_peer_id_format(const Peer128 *id, char out[33]);
/* Numeric IPv4, nonzero port. Wildcard is only allowed for listen. */
bool server_peer_address_parse(const char *text, bool wildcard, ServerPeerAddress *out);
bool server_peer_range_parse(const char *text, ServerPeerRange *out);
bool server_peer_address_allowed(const ServerPeerConfig *, const uint8_t ip[4]);
uint32_t server_peer_capacity(const ServerPeerConfig *);
uint32_t server_peer_discovery_capacity(const ServerPeerConfig *);
uint32_t server_peer_discovery_interval(const ServerPeerConfig *);
uint32_t server_peer_member_ttl(const ServerPeerConfig *);
bool server_peer_name_valid(const char name[32]); /* empty or ASCII name, at most 31 bytes */
/* Strict bounded key=value text. Unknown/duplicate keys and peers fail.
 * Required: cluster, state-dir, listen, advertise, security.
 * experimental-hmac requires psk-file and forbids TLS paths; mutual-tls
 * requires tls-cert-file, tls-key-file, tls-ca-file and forbids psk-file.
 * Paths are absolute without empty, dot or dot-dot components; state-dir
 * and all parents are provisioned/trusted by the host operator.
 * Optional peer=ID@IP:PORT (repeatable), max-pending (1..256),
 * handshake-ms/connect-ms (1..60000), heartbeat-ms (default 1000),
 * heartbeat-timeout-ms (default 5000, greater than heartbeat-ms, <=60000).
 * drain-ms (default 1000, 1..60000) bounds transport shutdown flushing.
 * app-drain-ms (default 5000, 1..600000) bounds the application drain that
 * precedes it (and is the default per-domain drain deadline).
 * peer-name (0..31 ASCII) labels this process in static or dynamic mode.
 * TLS discovery: discovery=join|bootstrap (default static), repeatable
 * seed=[ID@]IP:PORT and allow-peer-cidr=canonical-IPv4/prefix. Join requires
 * a seed; both dynamic modes require explicit allowed CIDRs. Optional
 * max-peers (1..256, default 64), max-discovery (1..min(32,max-pending),
 * default min(4,max-pending)), discovery-ms (default 5000, <=60000),
 * member-ttl-ms (default 60000, interval..600000).
 * Discovery fields are forbidden in static mode and HMAC stays static.
 * No inline comments or substitutions.
 * Outputs remain unchanged on failure, except the optional error. */
ServerResult server_peer_config_parse(const void *text, size_t bytes, ServerPeerConfig *out, ServerPeerError *error);
/* File is regular, owned by root or effective uid, not group/world writable.
 * The final component cannot be a symlink; parents must be trusted. */
ServerResult server_peer_config_load(const char *path, ServerPeerConfig *out, ServerPeerError *error);
/* Rechecks programmatically constructed inputs. */
ServerResult server_peer_config_validate(const ServerPeerConfig *config, ServerPeerError *error);
#endif
