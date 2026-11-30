#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#include "peer_config.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static ServerResult problem(ServerPeerError *e, ServerResult r, uint32_t line, const char *field, int err) {
    if (e) *e = (ServerPeerError){r, line, err, field};
    return r;
}
static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool server_peer_id_parse(const char *s, Peer128 *out) {
    if (!s || !out || strlen(s) != 32) return false;
    Peer128 id;
    for (unsigned i = 0; i < 16; i++) {
        int hi = hex((unsigned char)s[2*i]), lo = hex((unsigned char)s[2*i+1]);
        if (hi < 0 || lo < 0) return false;
        id.bytes[i] = (uint8_t)(16*hi+lo);
    }
    if (!peer128_valid(&id)) return false;
    *out = id; return true;
}
void server_peer_id_format(const Peer128 *id, char out[33]) {
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; i++) { out[2*i] = digits[id->bytes[i] >> 4]; out[2*i+1] = digits[id->bytes[i] & 15]; }
    out[32] = 0;
}
static bool number(const char *s, uint32_t max, uint32_t *out) {
    uint32_t n = 0;
    if (!*s) return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || n > (max - (unsigned)(*s-'0')) / 10) return false;
        n = n*10 + (unsigned)(*s-'0');
    }
    if (!n) return false;
    *out = n; return true;
}
static bool address_valid(const ServerPeerAddress *a, bool wildcard) {
    bool zero = !(a->ip[0] | a->ip[1] | a->ip[2] | a->ip[3]);
    return a->port && (zero ? wildcard : a->ip[0] && a->ip[0] < 224);
}
bool server_peer_address_parse(const char *s, bool wildcard, ServerPeerAddress *out) {
    if (!s || !out) return false;
    const char *sep = strchr(s, ':'); uint32_t port;
    if (!sep || sep == s || sep-s >= INET_ADDRSTRLEN || !number(sep+1, 65535, &port)) return false;
    char ip[INET_ADDRSTRLEN]; memcpy(ip, s, (size_t)(sep-s)); ip[sep-s] = 0;
    ServerPeerAddress a = {.port = (uint16_t)port};
    if (inet_pton(AF_INET, ip, a.ip) != 1 || !address_valid(&a, wildcard)) return false;
    *out = a; return true;
}
static bool same_address(const ServerPeerAddress *a, const ServerPeerAddress *b) {
    return a->port == b->port && !memcmp(a->ip, b->ip, sizeof a->ip);
}
static uint32_t ipv4(const uint8_t ip[4]) {
    return (uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 | (uint32_t)ip[2] << 8 | ip[3];
}
static uint32_t mask(unsigned bits) { return bits ? UINT32_MAX << (32-bits) : 0; }
bool server_peer_range_parse(const char *s, ServerPeerRange *out) {
    if (!s || !out) return false;
    const char *slash = strchr(s, '/');
    if (!slash || slash == s || slash-s >= INET_ADDRSTRLEN) return false;
    uint32_t bits = 0;
    if (strcmp(slash+1, "0") && !number(slash+1, 32, &bits)) return false;
    char text[INET_ADDRSTRLEN]; memcpy(text, s, (size_t)(slash-s)); text[slash-s] = 0;
    ServerPeerRange range = {.bits=(uint8_t)bits};
    if (inet_pton(AF_INET, text, range.network) != 1 || (ipv4(range.network) & ~mask(bits))) return false;
    *out = range; return true;
}
bool server_peer_address_allowed(const ServerPeerConfig *c, const uint8_t ip[4]) {
    if (!c || !ip) return false;
    if (!c->discovery) return true;
    for (uint32_t i = 0; i < c->range_count && i < SERVER_PEER_RANGES; ++i)
        if (c->ranges[i].bits <= 32 && (ipv4(ip) & mask(c->ranges[i].bits)) == ipv4(c->ranges[i].network)) return true;
    return false;
}
uint32_t server_peer_capacity(const ServerPeerConfig *c) { return c->discovery ? (c->max_peers ? c->max_peers : 64) : c->peer_count; }
uint32_t server_peer_discovery_capacity(const ServerPeerConfig *c) {
    return c->max_discovery ? c->max_discovery : (c->max_pending < 4 ? c->max_pending : 4);
}
uint32_t server_peer_discovery_interval(const ServerPeerConfig *c) { return c->discovery_ms ? c->discovery_ms : 5000; }
uint32_t server_peer_member_ttl(const ServerPeerConfig *c) { return c->member_ttl_ms ? c->member_ttl_ms : 60000; }
bool server_peer_name_valid(const char name[32]) {
    const char *end = memchr(name, 0, 32); if (!end) return false;
    for (const char *p = name; p < end; ++p) {
        bool alnum = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9');
        if (!alnum && (p == name || (*p != '_' && *p != '-' && *p != '.'))) return false;
    }
    return true;
}
static bool path_valid(const char *s) {
    const char *end = memchr(s, 0, SERVER_PEER_PATH);
    if (!end || s[0] != '/' || end <= s+1 || end[-1] == '/') return false;
    for (const char *p = s; p < end; p++) if ((unsigned char)*p < 32 || *p == 127) return false;
    for (const char *p = s+1; p < end;) {
        const char *next = strchr(p, '/');
        if (!next) next = end;
        size_t n = (size_t)(next-p);
        if (!n || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return false;
        p = next == end ? end : next+1;
    }
    return true;
}
ServerResult server_peer_config_validate(const ServerPeerConfig *c, ServerPeerError *e) {
    const char *bad = NULL;
    if (!c) bad = "config";
    else if (!peer128_valid(&c->cluster)) bad = "cluster";
    else if (!path_valid(c->state_dir)) bad = "state-dir";
    else if (!address_valid(&c->listen, true)) bad = "listen";
    else if (!address_valid(&c->advertise, false)) bad = "advertise";
    else if (c->security != PEER_HMAC && c->security != PEER_TLS) bad = "security";
    else if (c->security == PEER_HMAC && !path_valid(c->psk_file)) bad = "psk-file";
    else if (c->security == PEER_HMAC && (c->tls_cert_file[0] || c->tls_key_file[0] || c->tls_ca_file[0])) bad = "tls-files";
    else if (c->security == PEER_TLS && c->psk_file[0]) bad = "psk-file";
    else if (c->security == PEER_TLS && !path_valid(c->tls_cert_file)) bad = "tls-cert-file";
    else if (c->security == PEER_TLS && !path_valid(c->tls_key_file)) bad = "tls-key-file";
    else if (c->security == PEER_TLS && !path_valid(c->tls_ca_file)) bad = "tls-ca-file";
    else if (!c->max_pending || c->max_pending > SERVER_PEER_LIMIT) bad = "max-pending";
    else if (!c->handshake_ms || c->handshake_ms > 60000) bad = "handshake-ms";
    else if (!c->connect_ms || c->connect_ms > 60000) bad = "connect-ms";
    else if (c->drain_ms > 60000) bad = "drain-ms";
    else if (c->app_drain_ms > 600000) bad = "app-drain-ms";
    else if ((c->heartbeat_ms || c->heartbeat_timeout_ms) &&
        (!c->heartbeat_ms || c->heartbeat_ms >= c->heartbeat_timeout_ms || c->heartbeat_timeout_ms > 60000)) bad = "heartbeat-timeout-ms";
    else if (c->peer_count > SERVER_PEER_LIMIT) bad = "peer";
    else if (c->discovery > SERVER_DISCOVERY_BOOTSTRAP || (c->discovery && c->security != PEER_TLS)) bad = "discovery";
    else if (!server_peer_name_valid(c->peer_name)) bad = "peer-name";
    else if (c->seed_count > SERVER_PEER_SEEDS || (!c->seed_count && c->discovery == SERVER_DISCOVERY_JOIN)) bad = "seed";
    else if (c->range_count > SERVER_PEER_RANGES || (c->discovery && !c->range_count)) bad = "allow-peer-cidr";
    else if (!c->discovery && (c->seed_count || c->range_count || c->max_peers || c->max_discovery || c->discovery_ms || c->member_ttl_ms)) bad = "discovery";
    else if (server_peer_capacity(c) > SERVER_PEER_LIMIT || c->peer_count > server_peer_capacity(c)) bad = "max-peers";
    else if (server_peer_discovery_capacity(c) > 32 || server_peer_discovery_capacity(c) > c->max_pending) bad = "max-discovery";
    else if (server_peer_discovery_interval(c) > 60000) bad = "discovery-ms";
    else if (server_peer_member_ttl(c) > 600000 || server_peer_member_ttl(c) < server_peer_discovery_interval(c)) bad = "member-ttl-ms";
    if (bad) return problem(e, SERVER_INVALID, 0, bad, 0);
    for (uint32_t i = 0; i < c->range_count; ++i) {
        const ServerPeerRange *r = &c->ranges[i];
        if (r->bits > 32 || (ipv4(r->network) & ~mask(r->bits))) return problem(e, SERVER_INVALID, 0, "allow-peer-cidr", 0);
    }
    if (!server_peer_address_allowed(c, c->advertise.ip)) return problem(e, SERVER_INVALID, 0, "advertise", 0);
    for (uint32_t i = 0; i < c->seed_count; ++i) {
        const ServerPeerSeed *s = &c->seeds[i];
        if (!address_valid(&s->address, false) || !server_peer_address_allowed(c, s->address.ip) || same_address(&s->address, &c->advertise))
            return problem(e, SERVER_INVALID, 0, "seed", 0);
        for (uint32_t j = 0; j < i; ++j) if (same_address(&s->address, &c->seeds[j].address)) return problem(e, SERVER_INVALID, 0, "seed", 0);
    }
    for (uint32_t i = 0; i < c->peer_count; i++) {
        const ServerPeerSeed *p = &c->peers[i];
        if (!peer128_valid(&p->id) || !address_valid(&p->address, false) || same_address(&p->address, &c->advertise) || !server_peer_address_allowed(c, p->address.ip))
            return problem(e, SERVER_INVALID, 0, "peer", 0);
        for (uint32_t j = 0; j < i; j++) if (peer128_equal(&p->id, &c->peers[j].id) || same_address(&p->address, &c->peers[j].address))
            return problem(e, SERVER_INVALID, 0, "peer", 0);
    }
    return problem(e, SERVER_OK, 0, NULL, 0);
}
static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r')) s[--n] = 0;
    return s;
}
ServerResult server_peer_config_parse(const void *text, size_t bytes, ServerPeerConfig *out, ServerPeerError *e) {
    if (!text || !out || !bytes || bytes > SERVER_PEER_CONFIG_BYTES || memchr(text, 0, bytes))
        return problem(e, SERVER_INVALID, 0, "config", 0);
    ServerPeerConfig c = {.max_pending = 64, .handshake_ms = 5000, .connect_ms = 5000,
        .heartbeat_ms = 1000, .heartbeat_timeout_ms = 5000, .drain_ms = 1000, .app_drain_ms = 5000};
    const char *s = text; size_t offset = 0; uint32_t line = 0, seen = 0;
    static const char *const keys[] = {"cluster", "state-dir", "listen", "advertise", "security", "psk-file",
                                      "max-pending", "handshake-ms", "connect-ms", "peer", "heartbeat-ms", "heartbeat-timeout-ms",
                                      "tls-cert-file", "tls-key-file", "tls-ca-file", "discovery", "seed", "allow-peer-cidr",
                                      "max-peers", "max-discovery", "discovery-ms", "member-ttl-ms", "peer-name", "drain-ms", "app-drain-ms"};
    while (offset < bytes) {
        size_t end = offset; line++;
        while (end < bytes && s[end] != '\n') end++;
        if (end-offset >= 2048) return problem(e, SERVER_INVALID, line, "line", 0);
        char buf[2048]; memcpy(buf, s+offset, end-offset); buf[end-offset] = 0; offset = end+1;
        char *key = trim(buf);
        if (!*key || *key == '#') continue;
        char *eq = strchr(key, '=');
        if (!eq) return problem(e, SERVER_INVALID, line, "key", 0);
        *eq = 0; char *value = trim(eq+1); key = trim(key);
        unsigned k;
        for (k = 0; k < sizeof keys/sizeof *keys; k++) if (!strcmp(key, keys[k])) break;
        if (k == sizeof keys/sizeof *keys) return problem(e, SERVER_INVALID, line, "key", 0);
        if (k != 9 && k != 16 && k != 17 && (seen & (1u << k))) return problem(e, SERVER_INVALID, line, keys[k], 0);
        seen |= 1u << k;
        bool ok = true;
        switch (k) {
        case 0: ok = server_peer_id_parse(value, &c.cluster); break;
        case 1: case 5: case 12: case 13: case 14:
            ok = *value && strlen(value) < SERVER_PEER_PATH;
            if (ok) strcpy(k == 1 ? c.state_dir : k == 5 ? c.psk_file : k == 12 ? c.tls_cert_file :
                k == 13 ? c.tls_key_file : c.tls_ca_file, value);
            break;
        case 2: ok = server_peer_address_parse(value, true, &c.listen); break;
        case 3: ok = server_peer_address_parse(value, false, &c.advertise); break;
        case 4:
            c.security = !strcmp(value, "experimental-hmac") ? PEER_HMAC : !strcmp(value, "mutual-tls") ? PEER_TLS : 0;
            ok = c.security != 0; break;
        case 6: ok = number(value, SERVER_PEER_LIMIT, &c.max_pending); break;
        case 7: ok = number(value, 60000, &c.handshake_ms); break;
        case 8: ok = number(value, 60000, &c.connect_ms); break;
        case 10: ok = number(value, 60000, &c.heartbeat_ms); break;
        case 11: ok = number(value, 60000, &c.heartbeat_timeout_ms); break;
        case 15:
            c.discovery = !strcmp(value, "join") ? SERVER_DISCOVERY_JOIN : !strcmp(value, "bootstrap") ? SERVER_DISCOVERY_BOOTSTRAP : 0;
            ok = c.discovery || !strcmp(value, "static"); break;
        case 16: {
            ok = c.seed_count < SERVER_PEER_SEEDS;
            if (ok) {
                ServerPeerSeed *seed = &c.seeds[c.seed_count]; char *at = strchr(value, '@');
                if (at) { *at = 0; ok = server_peer_id_parse(value, &seed->id); }
                ok = ok && server_peer_address_parse(at ? at+1 : value, false, &seed->address);
                if (ok) ++c.seed_count;
            }
            break;
        }
        case 17:
            ok = c.range_count < SERVER_PEER_RANGES && server_peer_range_parse(value, &c.ranges[c.range_count]);
            if (ok) ++c.range_count;
            break;
        case 18: ok = number(value, SERVER_PEER_LIMIT, &c.max_peers); break;
        case 19: ok = number(value, 32, &c.max_discovery); break;
        case 20: ok = number(value, 60000, &c.discovery_ms); break;
        case 21: ok = number(value, 600000, &c.member_ttl_ms); break;
        case 22: ok = strlen(value) < sizeof c.peer_name; if (ok) strcpy(c.peer_name, value); break;
        case 23: ok = number(value, 60000, &c.drain_ms) && c.drain_ms; break;
        case 24: ok = number(value, 600000, &c.app_drain_ms) && c.app_drain_ms; break;
        case 9: {
            char *at = strchr(value, '@');
            ok = at && c.peer_count < SERVER_PEER_LIMIT;
            if (ok) {
                *at = 0;
                ServerPeerSeed *p = &c.peers[c.peer_count];
                ok = server_peer_id_parse(value, &p->id) && server_peer_address_parse(at+1, false, &p->address) &&
                     !same_address(&p->address, &c.advertise);
                for (uint32_t j = 0; ok && j < c.peer_count; j++)
                    ok = !peer128_equal(&p->id, &c.peers[j].id) && !same_address(&p->address, &c.peers[j].address);
                if (ok) c.peer_count++;
            }
            break;
        }
        }
        if (!ok) return problem(e, SERVER_INVALID, line, keys[k], 0);
    }
    for (unsigned k = 0; k < 5; k++) if (!(seen & (1u << k))) return problem(e, SERVER_INVALID, 0, keys[k], 0);
    ServerResult result = server_peer_config_validate(&c, e);
    if (result == SERVER_OK) *out = c;
    return result;
}
ServerResult server_peer_config_load(const char *path, ServerPeerConfig *out, ServerPeerError *e) {
    if (!path || !out) return problem(e, SERVER_INVALID, 0, "config", 0);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return problem(e, SERVER_IO, 0, "config", errno);
    struct stat st; int saved = 0;
    if (fstat(fd, &st)) saved = errno;
    else if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > SERVER_PEER_CONFIG_BYTES) saved = EINVAL;
    else if ((st.st_uid != geteuid() && st.st_uid != 0) || (st.st_mode & 0022)) saved = EACCES;
    if (saved) { close(fd); return problem(e, SERVER_IO, 0, "config", saved); }
    char *buf = malloc(SERVER_PEER_CONFIG_BYTES+1);
    if (!buf) { close(fd); return problem(e, SERVER_NOMEM, 0, "config", 0); }
    size_t n = 0;
    while (n <= SERVER_PEER_CONFIG_BYTES) {
        ssize_t got = read(fd, buf+n, SERVER_PEER_CONFIG_BYTES+1-n);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { saved = errno; break; }
        if (!got) break;
        n += (size_t)got;
    }
    close(fd);
    ServerResult result = saved ? problem(e, SERVER_IO, 0, "config", saved) : server_peer_config_parse(buf, n, out, e);
    free(buf); return result;
}
