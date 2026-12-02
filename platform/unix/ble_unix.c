/* The "ble" port on gogovm (ble_unix.h): the radio is a Unix-domain
 * socket. Opening the port listens on it ("advertising"); a client that
 * connects plays the phone, one at a time, over a line protocol:
 *
 *   gogovm -> phone, on accept:  adv NAME
 *                                svc UUID              (per service)
 *                                chr K UUID FLAGS      (per characteristic, K from 0)
 *                                end
 *   phone -> gogovm:  connect PEER MTU   the connection (Connected); first
 *                     mtu N              the ATT MTU changed (MTUChanged)
 *                                        (an MTU is clamped to 23..517, as
 *                                        a board's stack allows; a line
 *                                        with no number is ignored)
 *                     read K             answered: value K HEX | error K CODE
 *                     write K HEX        answered: ok K | error K CODE (Written)
 *                     writenr K HEX      no answer (Written)
 *                     sub K 0|1          answered: ok K | error K CODE (Subscribed)
 *                     drop               the link is lost (reason 0x08), closed
 *                     (end of file)      the phone disconnected (reason 0x13)
 *   gogovm -> phone:  notify K HEX       a SendNotify
 *                     busy               to a second phone (then closed)
 *
 * UUIDs as gogo/ble writes them (4 hex digits or the 36-character form),
 * data as lower-case hex (- for none), CODE an ATT error: 2 read not
 * permitted, 3 write not permitted, 6 not supported (no Notify), 13 too
 * long, 17 insufficient resources (the event queue is full). Port close
 * closes the phone's socket and the listener, and removes the file if it
 * is still the one the port made.
 *
 * The path: $GOGO_BLE, else $TMPDIR/gogo-ble-PID.sock (or under /tmp),
 * one per process, which gogovm names on stderr. Open refuses a path
 * that exists and is not a socket (errors.BadPath: never removed), and
 * one where another VM listens (errors.Busy); a socket nobody listens on
 * (a VM that was killed) is replaced.
 * tests/ble is the phone of the tests.
 *
 * The socket's thread is the radio side: it queues events with ble_post
 * under `mu` and wakes the VM, and answers reads from the values itself,
 * as NimBLE's task does on the board. The phone's socket is non-blocking:
 * a phone that stops reading its answers for WRITE_WAIT_MS is hung up on
 * (reason 0x08), and port close does not wait for it. */
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "ble_unix.h"
#include "platform_unix.h"
#include "gogo_errors.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static BleBoard board;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;    /* board's queue, the values, conn */
static pthread_mutex_t wmu = PTHREAD_MUTEX_INITIALIZER;   /* writes to the phone's socket */

static struct {
    BleConfig cfg;                   /* the thread's copy (start) */
    uint8_t *val[BLE_MAX_CHARS];     /* the values (malloc), NULL: empty */
    uint16_t vlen[BLE_MAX_CHARS];
    int lfd, cfd;                    /* listener, phone (-1: none) */
    int stop[2];                     /* the thread's stop pipe */
    bool connected;                  /* the phone sent connect (mu) */
    bool running;
    pthread_t th;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    dev_t dev;                       /* the socket file bind made */
    ino_t ino;
} u = { .lfd = -1, .cfd = -1, .stop = { -1, -1 } };

#define WRITE_WAIT_MS 2000
#define BLE_MTU_SIM_MAX 517  /* the largest ATT MTU (a 512-byte value and its header) */   /* a phone that does not read: hung up after this */

static void hal_lock(void *ctx) { (void)ctx; pthread_mutex_lock(&mu); }
static void hal_unlock(void *ctx) { (void)ctx; pthread_mutex_unlock(&mu); }

/* ---- the phone's socket ---- */

/* Writes all of s (n bytes) to fd (non-blocking), under wmu; false if
 * the phone is gone, has not read for WRITE_WAIT_MS, or the port is
 * closing (the stop pipe). */
static bool write_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p[2] = { { fd, POLLOUT, 0 }, { u.stop[0], POLLIN, 0 } };
            int r = poll(p, 2, WRITE_WAIT_MS);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0 || p[1].revents || !(p[0].revents & POLLOUT)) break;
            continue;
        }
        if (w <= 0) break;
        s += w;
        n -= (size_t)w;
    }
    return n == 0;
}

static bool send_line(int fd, const char *s, size_t n) {
    pthread_mutex_lock(&wmu);
    bool ok = write_all(fd, s, n);
    pthread_mutex_unlock(&wmu);
    return ok;
}

static size_t put_hex(char *o, const uint8_t *d, uint32_t len) {
    static const char hex[] = "0123456789abcdef";
    if (!len) {
        o[0] = '-';
        return 1;
    }
    for (uint32_t i = 0; i < len; i++) {
        o[2 * i] = hex[d[i] >> 4];
        o[2 * i + 1] = hex[d[i] & 15];
    }
    return 2u * len;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* s as bytes into out (cap); the count, or -1 (odd, not hex, too long). */
static int32_t get_hex(const char *s, uint8_t *out, uint32_t cap) {
    if (!strcmp(s, "-")) return 0;
    size_t n = strlen(s);
    if (n % 2u || n / 2u > cap) return -1;
    for (size_t i = 0; i < n; i += 2u) {
        int a = hex_digit(s[i]), b = hex_digit(s[i + 1u]);
        if (a < 0 || b < 0) return -1;
        out[i / 2u] = (uint8_t)(a << 4 | b);
    }
    return (int32_t)(n / 2u);
}

/* A UUID as gogo/ble writes it. */
static void uuid_text(const BleUuid *x, char *o) {
    if (x->len == 2u) {
        snprintf(o, 8, "%02x%02x", x->b[1], x->b[0]);
        return;
    }
    size_t k = 0;
    for (int i = 15; i >= 0; i--) {
        if (i == 11 || i == 9 || i == 7 || i == 5) o[k++] = '-';
        k += (size_t)snprintf(o + k, 3, "%02x", x->b[i]);
    }
    o[k] = 0;
}

/* False if the phone did not take it. */
static bool say_gatt(int fd) {
    char line[96];
    int n = snprintf(line, sizeof line, "adv %s\n", u.cfg.name);
    bool ok = send_line(fd, line, (size_t)n);
    for (uint32_t s = 0; ok && s < u.cfg.nsvc; s++) {
        char t[40];
        uuid_text(&u.cfg.svc[s], t);
        n = snprintf(line, sizeof line, "svc %s\n", t);
        ok = send_line(fd, line, (size_t)n);
        for (uint32_t k = u.cfg.first[s]; ok && k < u.cfg.first[s + 1u]; k++) {
            uuid_text(&u.cfg.chr[k], t);
            n = snprintf(line, sizeof line, "chr %u %s %u\n", (unsigned)k, t, (unsigned)u.cfg.flags[k]);
            ok = send_line(fd, line, (size_t)n);
        }
    }
    return ok && send_line(fd, "end\n", 4);
}

/* Queues an event and wakes the VM; false if it did not fit. */
static bool post(uint32_t ev, uint32_t arg, const uint8_t *d, uint32_t len) {
    pthread_mutex_lock(&mu);
    bool ok = ble_post(&board, ev, arg, d, len);
    pthread_mutex_unlock(&mu);
    if (ok) platform_notify();
    return ok;
}

static bool reply(int fd, const char *what, unsigned k, int code) {
    char line[48];
    int n = code ? snprintf(line, sizeof line, "error %u %d\n", k, code) : snprintf(line, sizeof line, "%s %u\n", what, k);
    return send_line(fd, line, (size_t)n);
}

/* An MTU from the phone, clamped to what a board's stack allows; false
 * if s is not a number. */
static bool get_mtu(const char *s, uint32_t *mtu) {
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (end == s || *end || errno == ERANGE) return false;
    *mtu = v < BLE_MTU_MIN ? BLE_MTU_MIN : v > BLE_MTU_SIM_MAX ? BLE_MTU_SIM_MAX : (uint32_t)v;
    return true;
}

/* One line from the phone; false: drop the connection (reason in *why;
 * 0x08 when an answer could not be written: the phone does not read). */
static bool handle(int fd, char *line, uint32_t *why) {
    static uint8_t buf[BLE_VALUE_MAX];
    char *argv[4] = { NULL, NULL, NULL, NULL };
    int argc = 0;
    char *save = NULL;
    for (char *t = strtok_r(line, " ", &save); t && argc < 4; t = strtok_r(NULL, " ", &save)) argv[argc++] = t;
    if (!argc) return true;
    pthread_mutex_lock(&mu);
    bool conn = u.connected;
    pthread_mutex_unlock(&mu);
    uint32_t mtu;
    if (!strcmp(argv[0], "connect") && argc == 3 && !conn) {
        if (!get_mtu(argv[2], &mtu)) return true;
        pthread_mutex_lock(&mu);
        u.connected = true;
        pthread_mutex_unlock(&mu);
        post(BLE_EV_CONNECTED, mtu, (const uint8_t *)argv[1], (uint32_t)strnlen(argv[1], BLE_PEER_MAX));
        return true;
    }
    if (!conn) return true;                        /* nothing but connect before it */
    if (!strcmp(argv[0], "drop")) {
        *why = 0x08;
        return false;
    }
    if (!strcmp(argv[0], "mtu") && argc == 2) {
        if (get_mtu(argv[1], &mtu)) post(BLE_EV_MTU, mtu, NULL, 0);
        return true;
    }
    if (argc < 2) return true;
    unsigned k = (unsigned)strtoul(argv[1], NULL, 10);
    uint8_t f = k < u.cfg.nchr ? u.cfg.flags[k] : 0;
    *why = 0x08;
    if (!strcmp(argv[0], "read")) {
        if (!(f & BLE_F_READ)) return reply(fd, "", k, 2);
        static char out[32 + 2u * BLE_VALUE_MAX];
        pthread_mutex_lock(&mu);
        size_t n = (size_t)snprintf(out, 32, "value %u ", k);
        n += put_hex(out + n, u.val[k], u.vlen[k]);
        pthread_mutex_unlock(&mu);
        out[n++] = '\n';
        return send_line(fd, out, n);
    }
    if ((!strcmp(argv[0], "write") || !strcmp(argv[0], "writenr")) && argc == 3) {
        bool resp = argv[0][5] == 0;
        int32_t n = get_hex(argv[2], buf, sizeof buf);
        int code = !(f & (resp ? BLE_F_WRITE : BLE_F_WRITE_NR)) ? 3 : n < 0 ? 13 : 0;
        /* The response goes out before anything the program does about
         * the write (a notify takes wmu too), so a phone sees them in
         * that order, as on air. */
        pthread_mutex_lock(&wmu);
        if (!code && !post(BLE_EV_WRITTEN, k, buf, (uint32_t)n)) code = 17;
        bool ok = true;
        if (resp) {
            char line[48];
            int m = code ? snprintf(line, sizeof line, "error %u %d\n", k, code) : snprintf(line, sizeof line, "ok %u\n", k);
            ok = write_all(fd, line, (size_t)m);
        }
        pthread_mutex_unlock(&wmu);
        return ok;
    }
    if (!strcmp(argv[0], "sub") && argc == 3) {
        if (!(f & BLE_F_NOTIFY)) return reply(fd, "", k, 6);
        char line[24];
        int m = snprintf(line, sizeof line, "ok %u\n", k);
        pthread_mutex_lock(&wmu);
        post(BLE_EV_SUBSCRIBED, k | (argv[2][0] == '1' ? 1u << 8 : 0u), NULL, 0);
        bool ok = write_all(fd, line, (size_t)m);
        pthread_mutex_unlock(&wmu);
        return ok;
    }
    return true;
}

/* Ends the phone's connection (reason why, if it had connected). */
static void hang_up(uint32_t why) {
    pthread_mutex_lock(&mu);
    bool conn = u.connected;
    u.connected = false;
    int fd = u.cfd;
    u.cfd = -1;
    pthread_mutex_unlock(&mu);
    if (fd >= 0) {
        pthread_mutex_lock(&wmu);   /* no notify is writing to it */
        close(fd);
        pthread_mutex_unlock(&wmu);
    }
    if (conn) post(BLE_EV_DISCONNECTED, why, NULL, 0);
}

static void *thread_main(void *arg) {
    (void)arg;
    static char line[64 + 2u * BLE_VALUE_MAX];
    size_t fill = 0;
    for (;;) {
        struct pollfd p[3] = { { u.stop[0], POLLIN, 0 }, { u.lfd, POLLIN, 0 }, { -1, POLLIN, 0 } };
        pthread_mutex_lock(&mu);
        p[2].fd = u.cfd;
        pthread_mutex_unlock(&mu);
        if (poll(p, 3, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p[0].revents) break;
        if (p[1].revents & POLLIN) {
            int fd = accept(u.lfd, NULL, NULL);
            if (fd >= 0 && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0) {
                close(fd);
                fd = -1;
            }
            if (fd >= 0) {
                pthread_mutex_lock(&mu);
                bool taken = u.cfd >= 0;
                if (!taken) u.cfd = fd;
                pthread_mutex_unlock(&mu);
                if (taken) {
                    send_line(fd, "busy\n", 5);
                    close(fd);
                } else {
                    fill = 0;
                    if (!say_gatt(fd)) hang_up(0x08);
                }
            }
        }
        if (p[2].fd >= 0 && p[2].revents) {
            ssize_t r = read(p[2].fd, line + fill, sizeof line - 1u - fill);
            if (r <= 0) {
                if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                hang_up(0x13);
                continue;
            }
            fill += (size_t)r;
            char *nl;
            uint32_t why = 0;
            bool keep = true;
            while (keep && (nl = memchr(line, '\n', fill)) != NULL) {
                *nl = 0;
                keep = handle(p[2].fd, line, &why);
                size_t used = (size_t)(nl - line) + 1u;
                memmove(line, nl + 1, fill - used);
                fill -= used;
            }
            if (!keep || fill == sizeof line - 1u) hang_up(keep ? 0x13 : why);
        }
    }
    return NULL;
}

/* ---- the HAL ---- */

static void drop_values(void) {
    for (uint32_t k = 0; k < BLE_MAX_CHARS; k++) {
        free(u.val[k]);
        u.val[k] = NULL;
        u.vlen[k] = 0;
    }
}

/* Makes way for a socket at a: 0 if nothing is there, or a dead
 * socket was removed; else why not. */
static int clear_path(const struct sockaddr_un *a) {
    struct stat st;
    if (lstat(a->sun_path, &st) != 0) return errno == ENOENT ? 0 : GOGO_E_IO;
    if (!S_ISSOCK(st.st_mode)) return GOGO_E_BADPATH;   /* someone's file: left alone */
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0) return GOGO_E_IO;
    int r = connect(probe, (const struct sockaddr *)a, sizeof *a);
    int err = errno;
    close(probe);
    if (r == 0) return GOGO_E_BUSY;                    /* a live VM's */
    if (err != ECONNREFUSED) return GOGO_E_IO;
    return unlink(a->sun_path) == 0 || errno == ENOENT ? 0 : GOGO_E_IO;
}

/* The phone's socket path into a (BadPath if too long). */
static int sock_path(struct sockaddr_un *a, bool *named) {
    const char *path = getenv("GOGO_BLE");
    char def[sizeof u.path + 32u];
    *named = path && *path;
    if (!*named) {
        const char *tmp = getenv("TMPDIR");
        size_t tl = tmp ? strlen(tmp) : 0;
        while (tl > 1u && tmp[tl - 1u] == '/') tl--;
        snprintf(def, sizeof def, "%.*s/gogo-ble-%ld.sock", tl ? (int)tl : 4, tl ? tmp : "/tmp", (long)getpid());
        path = def;
    }
    if (strlen(path) >= sizeof a->sun_path) return GOGO_E_BADPATH;
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    memcpy(a->sun_path, path, strlen(path) + 1u);
    return 0;
}

/* port.Open's quick checks (VM thread): the path (someone's file:
 * BadPath; another VM listening: Busy). While a stop of our own earlier
 * session is pending its socket still listens: left to start. */
static int hal_check(void *ctx, bool stopping) {
    (void)ctx;
    struct sockaddr_un a;
    bool named;
    int r = sock_path(&a, &named);
    return r || stopping ? r : clear_path(&a);
}

/* The values go only at open and close, on the VM thread (ble.h). */
static void hal_clear(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&mu);
    drop_values();
    pthread_mutex_unlock(&mu);
}

/* On the I/O helper (or the VM thread without one). */
static int hal_start(void *ctx, const BleConfig *cfg) {
    (void)ctx;
    const char *path = getenv("GOGO_BLE");
    char def[sizeof u.path + 32u];
    bool named = path && *path;
    if (!named) {
        const char *tmp = getenv("TMPDIR");
        size_t tl = tmp ? strlen(tmp) : 0;
        while (tl > 1u && tmp[tl - 1u] == '/') tl--;
        snprintf(def, sizeof def, "%.*s/gogo-ble-%ld.sock", tl ? (int)tl : 4, tl ? tmp : "/tmp", (long)getpid());
        path = def;
    }
    struct sockaddr_un a;
    if (strlen(path) >= sizeof a.sun_path) return GOGO_E_BADPATH;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path) + 1u);
    int r = clear_path(&a);
    if (r) return r;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return GOGO_E_IO;
    struct stat st;
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        r = errno == EADDRINUSE ? GOGO_E_BUSY : GOGO_E_IO;   /* another VM was quicker */
        close(fd);
        return r;
    }
    if (lstat(path, &st) != 0 || listen(fd, 2) != 0 || pipe(u.stop) != 0) {
        close(fd);
        unlink(path);
        return GOGO_E_IO;
    }
    u.dev = st.st_dev;
    u.ino = st.st_ino;
    pthread_mutex_lock(&mu);
    u.cfg = *cfg;
    u.lfd = fd;
    u.cfd = -1;
    u.connected = false;
    pthread_mutex_unlock(&mu);
    memcpy(u.path, path, strlen(path) + 1u);
    if (pthread_create(&u.th, NULL, thread_main, NULL) != 0) {
        close(fd);
        close(u.stop[0]);
        close(u.stop[1]);
        u.lfd = u.stop[0] = u.stop[1] = -1;
        unlink(u.path);
        return GOGO_E_IO;
    }
    u.running = true;
    if (!named) fprintf(stderr, "gogovm: ble: the phone's socket is %s\n", u.path);
    return 0;
}

/* Removes the socket file, if it is still the one start made. */
static void remove_own(void) {
    struct stat st;
    if (lstat(u.path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_dev == u.dev && st.st_ino == u.ino) unlink(u.path);
}

static void hal_stop(void *ctx) {
    (void)ctx;
    if (!u.running) return;
    ssize_t w = write(u.stop[1], "x", 1);
    (void)w;
    pthread_join(u.th, NULL);
    u.running = false;
    pthread_mutex_lock(&mu);
    if (u.cfd >= 0) close(u.cfd);
    u.cfd = -1;
    u.connected = false;
    pthread_mutex_unlock(&mu);
    close(u.lfd);
    close(u.stop[0]);
    close(u.stop[1]);
    u.lfd = u.stop[0] = u.stop[1] = -1;
    remove_own();
}

static int hal_set_value(void *ctx, uint32_t chr, const uint8_t *d, uint32_t len) {
    (void)ctx;
    uint8_t *v = NULL;
    if (len) {
        v = malloc(len);
        if (!v) return GOGO_E_NOMEMORY;
        memcpy(v, d, len);
    }
    pthread_mutex_lock(&mu);
    free(u.val[chr]);
    u.val[chr] = v;
    u.vlen[chr] = (uint16_t)len;
    pthread_mutex_unlock(&mu);
    return 0;
}

static int hal_notify(void *ctx, uint32_t chr, const uint8_t *d, uint32_t len) {
    (void)ctx;
    static char out[32 + 2u * BLE_VALUE_MAX];   /* VM thread only */
    pthread_mutex_lock(&mu);
    int fd = u.connected ? u.cfd : -1;
    pthread_mutex_unlock(&mu);
    if (fd < 0) return GOGO_E_CLOSED;
    size_t n = (size_t)snprintf(out, 32, "notify %u ", (unsigned)chr);
    n += put_hex(out + n, d, len);
    out[n++] = '\n';
    /* hang_up takes fd from u.cfd, then closes it under wmu: while this
     * holds wmu and u.cfd is still fd, fd stays open */
    pthread_mutex_lock(&wmu);
    pthread_mutex_lock(&mu);
    bool same = u.cfd == fd;
    pthread_mutex_unlock(&mu);
    /* A phone that does not read fills the socket buffer: the first
     * write does not wait (BLE_AGAIN, tried again by the driver, as a
     * board's stack without a buffer); once part of the line is out, the
     * rest is written in full, so the line protocol stays whole. */
    int r = GOGO_E_CLOSED;
    if (same) {
        ssize_t w;
        do w = send(fd, out, n, MSG_DONTWAIT); while (w < 0 && errno == EINTR);
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) r = BLE_AGAIN;
        else if (w > 0 && write_all(fd, out + w, n - (size_t)w)) r = 0;
        else (void)shutdown(fd, SHUT_RDWR);   /* half a line out: the thread sees the end and hangs up */
    }
    pthread_mutex_unlock(&wmu);
    return r;
}

const BleHal ble_unix_hal = {
    .ctx = NULL, .board = &board,
    .check = hal_check, .start = hal_start, .stop = hal_stop, .clear = hal_clear,
    .set_value = hal_set_value, .notify = hal_notify,
    .lock = hal_lock, .unlock = hal_unlock,
};
