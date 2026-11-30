#ifndef GOGO_PEER_HOST_FIXTURE_H
#define GOGO_PEER_HOST_FIXTURE_H
#include "peer_host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s (errno %d)\n", __FILE__, __LINE__, #x, errno); abort(); } } while (0)
typedef struct HostFixture { char root[128], key[160]; ServerPeerConfig config; } HostFixture;
static inline void put_file(const char *path, const void *data, size_t size) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600); CHECK(fd >= 0);
    CHECK(fchmod(fd, 0600) == 0 && write(fd, data, size) == (ssize_t)size && close(fd) == 0);
}
static inline void remove_tree(const char *path) {
    DIR *dir = opendir(path); CHECK(dir);
    struct dirent *ent;
    while ((ent = readdir(dir))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char file[2048]; CHECK(snprintf(file, sizeof file, "%s/%s", path, ent->d_name) < (int)sizeof file);
        struct stat st; CHECK(!lstat(file, &st));
        if (S_ISDIR(st.st_mode)) remove_tree(file); else CHECK(!unlink(file));
    }
    closedir(dir); CHECK(!rmdir(path));
}
static inline void fixture_new(HostFixture *f) {
    memset(f, 0, sizeof *f); strcpy(f->root, "/tmp/gogo-peer-host.XXXXXX"); CHECK(mkdtemp(f->root));
    snprintf(f->key, sizeof f->key, "%s/key", f->root);
    Peer128 key[2]; CHECK(!getentropy(key, sizeof key));
    char text[66]; server_peer_id_format(&key[0], text); server_peer_id_format(&key[1], text+32); text[64] = '\n';
    put_file(f->key, text, 65);
    ServerPeerConfig *c = &f->config;
    c->cluster.bytes[0] = 0xa7; c->security = PEER_HMAC;
    c->listen = c->advertise = (ServerPeerAddress){{127,0,0,1},4371};
    c->max_pending = 4; c->handshake_ms = c->connect_ms = 1000;
    strcpy(c->psk_file, f->key); snprintf(c->state_dir, sizeof c->state_dir, "%s/state", f->root);
    CHECK(!mkdir(c->state_dir, 0700));
}
static inline void fixture_path(const HostFixture *f, const char *file, char out[2048]) {
    CHECK(snprintf(out, 2048, "%s/%s", f->config.state_dir, file) < 2048);
}
static inline void id_text(const Peer128 *id, char out[64]) {
    strcpy(out, "gogo-peer-id-v1\n"); server_peer_id_format(id, out+strlen(out)); strcat(out, "\n");
}
static inline ServerPeerHost *open_host(const ServerPeerConfig *c) {
    ServerPeerHost *h = NULL; ServerPeerError error;
    ServerResult r = server_peer_host_open(c, &h, &error);
    if (r != SERVER_OK) fprintf(stderr, "host open: result=%d field=%s errno=%d\n", r, error.field, error.system_errno);
    CHECK(r == SERVER_OK && h && !error.field); return h;
}
#endif
