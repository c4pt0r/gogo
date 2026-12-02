/* The "tls" port over mbedTLS (tls.h has the contract and the design). */
#include "tls.h"
#include "net_int.h"
#include "heap.h"
#include "bytes.h"
#include "msg.h"
#include "opcodes.h"
#include "host.h"
#include "iohelper.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#if GOGO_TLS_MBEDTLS_HOOKS
#include <pthread.h>
#endif

#include "mbedtls/ssl.h"
#include "mbedtls/platform.h"
#include "mbedtls/platform_time.h"
#include "psa/crypto.h"
#if !defined(MBEDTLS_VERSION_MAJOR) || MBEDTLS_VERSION_MAJOR < 4
#include "mbedtls/psa_util.h"   /* mbedtls_psa_get_random: mbedTLS 3.x's config RNG */
#endif

#if (GOGO_TLS_MAX) != 1u
#error "GOGO_TLS_MAX: only 1 (per net stack) is implemented"
#endif

#define HOST_MAX 253u
#define RX_CAP TCP_MSS           /* ciphertext buffer: one segment (our window) */
#define DATA_MAX TCP_MSS         /* plaintext per Chunk */
#define RETRY_MS 50u
/* The record buffers mbedTLS allocates: content plus header, IV, MAC and
 * padding (MBEDTLS_SSL_*_BUFFER_LEN, internal to mbedTLS; an upper bound). */
#define RECORD_SLACK 512u

/* TlsConn.flags */
enum {
    TS_KICK = 1,        /* the drain has work */
    TS_HS_DONE = 2,     /* handshake over, Connected posted */
    TS_FIN = 4,         /* the peer's FIN taken: the ciphertext ends with rx */
    TS_CLOSED = 8,      /* the terminal Closed posted (any reason but Normal) */
    TS_SHUT = 16,       /* Shutdown asked: close_notify after the writes */
    TS_SHUT_DONE = 32,  /* close_notify acknowledged, FIN queued */
    TS_DEAD = 64,       /* failed: reset at the next drain */
    TS_RETRY = 128,     /* a Chunk or a Done waits for the owner's room until retry_at */
    TS_EOF = 256,       /* Closed{Normal} posted (the peer finished sending) */
    TS_OFFLOAD = 512,   /* the ClientKeyExchange step runs on the I/O helper: it owns ssl */
    TS_ZOMBIE = 1024    /* ended while offloaded: freed when the step returns */
};

struct TlsConn {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    void *verify;               /* the board's (TlsHw.verify_setup) */
    const TlsHw *hw;            /* the board's hooks (its Vm's board->tls) */
    const Vm *vm;               /* the Vm whose port this is (its clocks) */
    NetState *ns;               /* its stack (vm->net): TlsState, counters */
    TcpPcb *c;
    /* Output in flight (bio_send): mbedTLS's own buffer from tx_base, tx_len
     * bytes, of which tx_acked are acknowledged but not yet reported. */
    const uint8_t *tx_base;
    uint32_t tx_len, tx_acked;
    uint32_t retry_at;
    uint64_t hs_t0;             /* TlsHw.clock_us at the first handshake slice */
    uint16_t rx_off, rx_len;    /* ciphertext waiting for mbedTLS */
    uint16_t flags;
    uint8_t verify_set;
    /* The offloaded step (TS_OFFLOAD; docs/plans/2026-12-02-board-async-design.md
     * section 8): the job, its result and how long it ran. */
    const IoHelper *io;         /* the board's helper (VmBoard.io), NULL: none */
    IoJob job;
    int off_r;
    uint32_t off_us;
    uint8_t rx[RX_CAP];
};
typedef struct TlsConn TlsConn;

#define TLS_CHARGE_BYTES (sizeof(TlsConn) + MBEDTLS_SSL_IN_CONTENT_LEN + MBEDTLS_SSL_OUT_CONTENT_LEN + \
                          2u * RECORD_SLACK)
#define TLS_CHARGE_WORDS ((uint16_t)((TLS_CHARGE_BYTES + 3u) / 4u))
/* Room for one Chunk (DATA_MAX bytes; Seq and TimeMs may need boxes) and
 * the control events after it. */
#define DATA_WORDS (7u + 4u + 2u + (DATA_MAX + 3u) / 4u)
#define ROOM_64W(vm, p) ((uint8_t)((msg_footprint_words(DATA_WORDS + pid_msg_words(vm, (p)->id)) + \
                                   tcp_event_reserve(vm) + 63u) / 64u))

/* mbedTLS's platform hooks are process-global and get no context: the
 * state the port keeps outside the Vm (tls.h: every Vm of a process shares
 * one TlsHw).
 *   hw:   the TlsHw the hooks use (the first tls_init's; NULL before).
 *         Kept when PSA fails: the hooks stay installed, and PSA may have
 *         memory from hw already. A later tls_init with hw tries PSA again;
 *   ready: psa_crypto_init succeeded;
 *   said: a refused tls_init (another TlsHw) was logged;
 *   mu:   serializes tls_init and said (Vms on several threads may open
 *         tls at once).
 * said and mu only where gogo installs the hooks (a firmware has one
 * board, one TlsHw, one Vm task). hw and ready are written only under mu,
 * and every reader (the hooks, an open) runs after its own thread's
 * tls_init. */
static struct {
    const TlsHw *hw;
    bool ready;
#if GOGO_TLS_MBEDTLS_HOOKS
    bool said;
    pthread_mutex_t mu;
#endif
} glue
#if GOGO_TLS_MBEDTLS_HOOKS
    = { .mu = PTHREAD_MUTEX_INITIALIZER }
#endif
;

#if GOGO_TLS_MBEDTLS_HOOKS
/* The Vm whose connection this thread is driving through mbedTLS (NULL
 * outside): the context-free time hooks read its clocks. Per thread, so
 * Vms on different threads (each on its owner thread) each see their own;
 * set and restored around every mbedTLS call that can read the time
 * (drain_conn, u_fin). __thread: a GCC / Clang extension. */
static __thread const Vm *clock_vm;

static const Vm *clock_enter(const Vm *vm) {
    const Vm *prev = clock_vm;
    clock_vm = vm;
    return prev;
}
#define clock_leave(prev) (clock_vm = (prev))
#else
#define clock_enter(vm) ((void)(vm), (const Vm *)NULL)
#define clock_leave(prev) ((void)(prev))
#endif

const TlsStats *tls_stats(const NetState *ns) { return &ns->tls.st; }

/* ---- mbedTLS platform glue ---- */

#if GOGO_TLS_MBEDTLS_HOOKS
static void *tls_calloc(size_t n, size_t size) {
    if (size && n > SIZE_MAX / size) return NULL;
    size_t total = n * size;
    return glue.hw->alloc(total != 0u ? total : 1u);
}

static void tls_free(void *p) { glue.hw->free(p); }

static mbedtls_time_t tls_time(mbedtls_time_t *t) {
    /* mbedTLS asks only while verifying a peer: the Vm of the connection
     * being driven. */
    mbedtls_time_t now = (mbedtls_time_t)(clock_vm ? vm_unix_time_ms(clock_vm) / 1000 : 0);
    if (t) *t = now;
    return now;
}
#endif

#if GOGO_TLS_MBEDTLS_HOOKS
#if defined(MBEDTLS_PLATFORM_MS_TIME_ALT)
mbedtls_ms_time_t mbedtls_ms_time(void) { return (mbedtls_ms_time_t)(clock_vm ? vm_now(clock_vm) : 0u); }
#endif

/* PSA's randomness: the board's cryptographic source, TlsHw.random
 * (MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG); never vm_random, which may be
 * predictable. With GOGO_TLS_MBEDTLS_HOOKS 0 the platform's mbedTLS port
 * defines it (ESP-IDF: esp_fill_random, the source the ESP's TlsHw.random
 * uses too), and TlsHw.random only guards open. */
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *ctx, uint8_t *out,
                                             size_t size, size_t *len) {
    (void)ctx;
    *len = 0;
    if (!glue.hw || glue.hw->random(out, size) != 0) return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *len = size;
    return PSA_SUCCESS;
}
#endif

static bool init_locked(const TlsHw *hw) {
    if (!hw || (glue.hw && glue.hw != hw)) return false;   /* one TlsHw per process */
    if (glue.ready) return true;
    if (!glue.hw) {
        glue.hw = hw;           /* before psa_crypto_init, which allocates and draws */
#if GOGO_TLS_MBEDTLS_HOOKS
        mbedtls_platform_set_calloc_free(tls_calloc, tls_free);
        mbedtls_platform_set_time(tls_time);
#endif
    }
    if (psa_crypto_init() != PSA_SUCCESS) return false;   /* hw stays bound: a retry may work */
    psa_interruptible_set_max_ops(GOGO_TLS_MAX_OPS);   /* process-wide too */
    glue.ready = true;
    return true;
}

#if GOGO_TLS_MBEDTLS_HOOKS
bool tls_init(const TlsHw *hw) {
    pthread_mutex_lock(&glue.mu);
    bool ok = init_locked(hw);
    pthread_mutex_unlock(&glue.mu);
    return ok;
}

/* tls_init for an open on vm; a TlsHw other than the bound one is logged
 * once per process. */
static bool bind_hw(const Vm *vm, const TlsHw *hw) {
    pthread_mutex_lock(&glue.mu);
    bool ok = init_locked(hw), say = !ok && glue.hw && glue.hw != hw && !glue.said;
    if (say) glue.said = true;
    pthread_mutex_unlock(&glue.mu);
    if (say) {
        static const char msg[] = "gogo: tls: this board's TlsHw is not the one mbedTLS is bound to "
                                  "(one per process): tls refused\n";
        vm_write_err(vm, msg, sizeof msg - 1u);
    }
    return ok;
}
#else
bool tls_init(const TlsHw *hw) { return init_locked(hw); }   /* one Vm task */
#define bind_hw(vm, hw) ((void)(vm), init_locked(hw))
#endif

/* ---- the bio: TCP underneath ---- */

/* Output stays in mbedTLS's buffer until TCP has it acknowledged: the first
 * call offers it (TCP sends from it), later calls report what was ACKed. */
static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    TlsConn *t = ctx;
    if (!t->tx_len) {
        t->tx_base = buf;
        t->tx_len = (uint32_t)len;
        t->tx_acked = 0;
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (buf != t->tx_base || len < t->tx_len) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    t->tx_len = (uint32_t)len;              /* records added behind (a flight) */
    if (!t->tx_acked) return MBEDTLS_ERR_SSL_WANT_WRITE;
    uint32_t n = t->tx_acked;
    t->tx_base += n;
    t->tx_len -= n;
    t->tx_acked = 0;
    return (int)n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    TlsConn *t = ctx;
    uint32_t n = (uint32_t)(t->rx_len - t->rx_off);
    if (!n) return (t->flags & TS_FIN) ? 0 : MBEDTLS_ERR_SSL_WANT_READ;   /* 0: EOF */
    if (n > len) n = (uint32_t)len;
    memcpy(buf, t->rx + t->rx_off, n);
    t->rx_off = (uint16_t)(t->rx_off + n);
    if (t->rx_off == t->rx_len) t->rx_off = t->rx_len = 0;
    return (int)n;
}

/* ---- connection state ---- */

static void conn_free(TlsConn *t) {
    /* A step on the helper owns ssl: the connection becomes a zombie,
     * still the stack's one connection (a new open is refused, as a second
     * open is), no longer any pcb's; the completion frees it. */
    if (t->flags & TS_OFFLOAD) {
        t->flags |= TS_ZOMBIE;
        t->c = NULL;
        return;
    }
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    if (t->verify_set) t->hw->verify_free(t->verify);
    if (t->ns->tls.conn == t) {
        t->ns->tls.conn = NULL;
        t->ns->tls.st.live = 0;
    }
    t->hw->free(t);
}

/* ECDHE groups in our order of preference. X25519 first where the crypto
 * has it (ESP-IDF): the ECDHE step is not sliced and X25519 is
 * the cheaper one on the ESP32-S3 (StickS3, mbedTLS -O2: 204 ms against
 * P-256's ~300 ms; docs/known-issues.md). */
static const uint16_t groups[] = {
#if defined(PSA_WANT_ECC_MONTGOMERY_255) && !defined(GOGO_TLS_NO_X25519)
    MBEDTLS_SSL_IANA_TLS_GROUP_X25519,
#endif
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1, MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1, MBEDTLS_SSL_IANA_TLS_GROUP_NONE
};

/* AEAD suites with ECDHE only (forward secrecy, no CBC), whatever else the
 * platform's mbedTLS has enabled (ESP-IDF's is shared and configured for
 * more); a suite the build lacks is skipped. The host config
 * (MBEDTLS_SSL_CIPHERSUITES) is the same list. */
static const int suites[] = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256, 0
};

static TlsConn *conn_new(const Vm *vm, NetState *ns, const TlsHw *hw, const char *host) {
    TlsConn *t = hw->alloc(sizeof *t);
    if (!t) return NULL;
    t->hw = hw;
    t->vm = vm;
    t->ns = ns;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    if (mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) goto fail;
    if (hw->verify_setup(&t->conf, &t->verify) != 0) goto fail;
    t->verify_set = 1;
#if !defined(MBEDTLS_VERSION_MAJOR) || MBEDTLS_VERSION_MAJOR < 4
    /* mbedTLS 3.x: the SSL config carries the RNG, and mbedtls_ssl_setup
     * fails with MBEDTLS_ERR_SSL_NO_RNG without one. 4.x (TF-PSA-Crypto)
     * has no RNG in the config: it draws from PSA itself, the same state
     * mbedtls_psa_get_random uses here. */
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
#endif
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_groups(&t->conf, groups);
    mbedtls_ssl_conf_ciphersuites(&t->conf, suites);
    mbedtls_ssl_conf_min_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_2);   /* 1.3 cannot be sliced */
    if (mbedtls_ssl_setup(&t->ssl, &t->conf) != 0 || mbedtls_ssl_set_hostname(&t->ssl, host) != 0) goto fail;
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    return t;
fail:
    conn_free(t);
    return NULL;
}

/* Closed{reason} to the owner: Normal at most once, then the terminal
 * one (any other reason) at most once; after the terminal one TCP posts no
 * Closed of its own (u_closed). */
static void post_closed(Vm *vm, TlsConn *t, int32_t reason) {
    uint16_t f = reason == GOGO_E_OK ? TS_EOF : TS_CLOSED;
    if (t->flags & (f | TS_CLOSED)) return;
    t->flags |= f;
    tcp_post(vm, t->c, TYPE_CLOSED, reason);
}

/* A failure: Closed{reason} now, the reset at the next drain (callers
 * inside TCP's input must not end the connection). */
static void fail(Vm *vm, TlsConn *t, int32_t reason) {
    tcp_fail_outs(vm, t->c);                    /* their Dones before the Closed */
    post_closed(vm, t, reason);
    t->flags |= TS_DEAD | TS_KICK;
}

static int32_t reason_of(const TlsConn *t, int r) {
    t->ns->tls.st.last_error = r;
    if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) return GOGO_E_BADCERT;
    if (r == MBEDTLS_ERR_SSL_CONN_EOF) return GOGO_E_RESET;
    return GOGO_E_TLS;
}

static uint64_t slice_start(const TlsConn *t) { return t->hw->clock_us ? t->hw->clock_us() : 0u; }
static uint32_t slice_us(const TlsConn *t, uint64_t t0) {
    uint64_t t1 = slice_start(t);
    return t1 > t0 ? (uint32_t)(t1 - t0) : 0u;
}
static void io_slice(const TlsConn *t, uint64_t t0) {
    TlsStats *st = &t->ns->tls.st;
    uint32_t us = slice_us(t, t0);
    if (us > st->max_io_us) st->max_io_us = us;
}

/* ---- the drain's work ---- */

/* The offload bio: while the helper runs a step, mbedTLS's output stays in
 * its buffer (the step's forced flush gets WANT_WRITE, as the real
 * bio_send's first offer of a record does) and no input is read; neither
 * touches the TlsConn, which the VM thread keeps using. */
static int off_send(void *ctx, const unsigned char *buf, size_t len) {
    (void)ctx; (void)buf; (void)len;
    return MBEDTLS_ERR_SSL_WANT_WRITE;
}
static int off_recv(void *ctx, unsigned char *buf, size_t len) {
    (void)ctx; (void)buf; (void)len;
    return MBEDTLS_ERR_SSL_WANT_READ;
}

/* The helper's job: one handshake step (ClientKeyExchange: the ECDHE key
 * generation and agreement, which cannot be sliced). It reads no input
 * and no clock; the time hooks see no Vm on this thread. */
static void off_run(IoJob *j) {
    TlsConn *t = (TlsConn *)(void *)((char *)j - offsetof(TlsConn, job));
    uint64_t t0 = t->hw->clock_us ? t->hw->clock_us() : 0u;
    t->off_r = mbedtls_ssl_handshake_step(&t->ssl);
    uint64_t t1 = t->hw->clock_us ? t->hw->clock_us() : 0u;
    t->off_us = t1 > t0 ? (uint32_t)(t1 - t0) : 0u;
}

/* Hands the ClientKeyExchange step to the I/O helper (VM thread). Only
 * with nothing of earlier steps left to send: no record in mbedTLS's
 * output buffer (out_left 0: the step's own flush is then a no-op) and
 * none with TCP (tx_len 0: TCP holds no pointer into that buffer while the
 * helper writes it). That is the rule: the steps before it read the
 * server's flight, and each began with a complete flush. The one
 * exception is a server that asks for a client certificate: the empty
 * Certificate goes out in the step before, and its flush may still be
 * pending; that step then runs here, as without a helper. False: not
 * handed over. The context then belongs to the helper until
 * offload_done. */
static bool offload(TlsConn *t) {
    if (t->ssl.MBEDTLS_PRIVATE(out_left) || t->tx_len) return false;
    mbedtls_ssl_set_bio(&t->ssl, t, off_send, off_recv, NULL);
    t->flags |= TS_OFFLOAD;
    io_job_init(&t->job, off_run);
    io_submit(t->io, &t->job);                  /* without a running helper: here, now */
    return true;
}

/* The offloaded step returned (VM thread): the context is the VM's again.
 * False if t is gone (a zombie, freed here). */
static bool offload_done(Vm *vm, TlsConn *t) {
    TlsStats *st = &t->ns->tls.st;
    t->flags &= (uint16_t)~TS_OFFLOAD;
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    st->offloads++;
    uint32_t us = t->job.us ? t->job.us : t->off_us;   /* the helper's measure (a queue wait too), else run's */
    if (us > st->offload_max_us) st->offload_max_us = us;
    if (t->flags & TS_ZOMBIE) {
        t->flags &= (uint16_t)~TS_ZOMBIE;
        conn_free(t);
        return false;
    }
    int r = t->off_r;
    if (r == 0 || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ ||
        r == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS) {
        /* The record is in mbedTLS's buffer and TCP has none of it, so no
         * ACK will come: the next step must run to send it. */
        t->flags |= TS_KICK;
        return true;
    }
    fail(vm, t, reason_of(t, r));
    return true;
}

static void handshake(Vm *vm, TlsConn *t) {
    TlsStats *st = &t->ns->tls.st;
    int32_t state = t->ssl.MBEDTLS_PRIVATE(state);
    if (t->io && state == MBEDTLS_SSL_CLIENT_KEY_EXCHANGE && offload(t)) return;
    uint64_t t0 = slice_start(t);
    if (!t->hs_t0) t->hs_t0 = t0 ? t0 : 1u;
    int r = mbedtls_ssl_handshake_step(&t->ssl);
    uint32_t us = slice_us(t, t0);
    st->steps++;
    if (us > st->max_step_us) {
        st->max_step_us = us;
        st->max_step_state = state;
    }
    if (r == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS) {
        st->restarts++;
        t->flags |= TS_KICK;
        return;
    }
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return;   /* rx or an ACK kicks */
    if (r != 0) {
        fail(vm, t, reason_of(t, r));
        return;
    }
    t->flags |= TS_KICK;
    if (!mbedtls_ssl_is_handshake_over(&t->ssl)) return;
    t->flags |= TS_HS_DONE;
    st->handshakes++;
    st->last_hs_us = slice_us(t, t->hs_t0);
    tcp_until_clear(t->ns, t->c);
    tcp_post(vm, t->c, TYPE_NET_CONNECTED, -1);
}

/* The Outs in order, a record (at most OUT_CONTENT_LEN) at a time; an
 * Out is Done once its last record is acknowledged. 1: blocked (events
 * held before the Dones: retried), else 0. */
static int pump_write(Vm *vm, TlsConn *t) {
    TcpPcb *c = t->c;
    StreamOut *o = tcp_stream(c->port);
    if (o->n && !tcp_flush(vm, c->port)) return 1;     /* Connected before any Done */
    while (o->n && !(t->flags & TS_DEAD)) {
        uint32_t len = 0;
        const uint8_t *d = stream_out_head(vm, o, &len);
        if (!d || c->wr_off >= len) {
            tcp_write_done(vm, c);
            continue;
        }
        uint32_t n = len - c->wr_off;
        if (n > MBEDTLS_SSL_OUT_CONTENT_LEN) n = MBEDTLS_SSL_OUT_CONTENT_LEN;
        uint64_t t0 = slice_start(t);
        int r = mbedtls_ssl_write(&t->ssl, d + c->wr_off, n);   /* the same call again after WANT_WRITE */
        io_slice(t, t0);
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) return 0;
        if (r < 0) {
            fail(vm, t, reason_of(t, r));
            return 0;
        }
        c->wr_off += (uint32_t)r;
    }
    return 0;
}

/* Decrypted data to the owner while it has room. 0: nothing more for now;
 * 1: blocked on the owner's room (retried); -1: failed. */
static int pump_read(Vm *vm, TlsConn *t) {
    Port *p = t->c->port;
    while (!(t->flags & (TS_EOF | TS_CLOSED | TS_DEAD))) {
        uint64_t t0 = slice_start(t);
        int r = mbedtls_ssl_read(&t->ssl, NULL, 0);   /* decrypts the next record, takes nothing */
        io_slice(t, t0);
        size_t avail = mbedtls_ssl_get_bytes_avail(&t->ssl);
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            post_closed(vm, t, GOGO_E_OK);
            return 0;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
        if (r < 0) {
            fail(vm, t, reason_of(t, r));
            return -1;
        }
        if (!avail) {
            if ((t->flags & TS_FIN) && t->rx_len == t->rx_off) {   /* EOF at a record boundary */
                post_closed(vm, t, GOGO_E_OK);
                return 0;
            }
            continue;                               /* an empty record */
        }
        uint32_t n = avail < DATA_MAX ? (uint32_t)avail : DATA_MAX;
        Actor *o = port_owner(vm, p);
        if (!o) return 0;                           /* exiting: its close frees us */
        uint8_t *w;
        Msg *m = tcp_chunk_new(vm, t->c, n, &w);
        if (!m) return 1;
        if (!net_room(vm, o, msg_charge_words(vm, m), tcp_event_reserve(vm))) {
            msg_free(vm, m);
            return 1;
        }
        t0 = slice_start(t);
        r = mbedtls_ssl_read(&t->ssl, w, n);
        io_slice(t, t0);
        if (r != (int)n) {                          /* cannot happen */
            msg_free(vm, m);
            fail(vm, t, GOGO_E_TLS);
            return -1;
        }
        if (!tcp_chunk_send(vm, t->c, m)) {         /* cannot happen: net_room said yes */
            fail(vm, t, GOGO_E_TLS);
            return -1;
        }
    }
    return 0;
}

static void drive(Vm *vm, TlsConn *t) {
    t->flags &= (uint16_t)~(TS_KICK | TS_RETRY);
    /* While the helper owns the context nothing here touches it (a KICK
     * from rx or an ACK meanwhile is cleared above, or the VM would spin);
     * its completion comes before anything reads t->c (NULL in a zombie). */
    if (t->flags & TS_OFFLOAD) {
        if (!io_job_done(&t->job) || !offload_done(vm, t)) return;
    }
    TcpPcb *c = t->c;
    if (!(t->flags & TS_DEAD) && c->state != TCP_SYN_SENT) {
        if (!(t->flags & TS_HS_DONE)) {
            handshake(vm, t);
        } else {
            int blocked = pump_write(vm, t);
            if (pump_read(vm, t) > 0 || blocked) {
                t->flags |= TS_RETRY;
                t->retry_at = (uint32_t)vm_now(vm) + RETRY_MS;
            }
            if ((t->flags & (TS_SHUT | TS_SHUT_DONE | TS_DEAD)) == TS_SHUT && !tcp_stream(c->port)->n) {
                int r = mbedtls_ssl_close_notify(&t->ssl);
                if (r == 0) {
                    t->flags |= TS_SHUT_DONE;
                    tcp_shutdown(vm, c);
                } else if (r != MBEDTLS_ERR_SSL_WANT_WRITE && r != MBEDTLS_ERR_SSL_WANT_READ) {
                    fail(vm, t, reason_of(t, r));
                }
            }
        }
    }
    if (t->flags & TS_DEAD) {
        tcp_abort(vm, c, -1, true);                 /* ended() frees t */
        return;
    }
    tcp_output(vm, c);
}

/* drive with this thread's clock Vm set (the time hooks). */
static void drain_conn(Vm *vm, TlsConn *t) {
    const Vm *prev = clock_enter(vm);
    drive(vm, t);
    clock_leave(prev);
}

/* ---- TcpUpper ---- */

/* Stack ns's connection, if c is it (GOGO_TLS_MAX 1: the only one). */
static TlsConn *conn_of(const NetState *ns, const TcpPcb *c) {
    TlsConn *t = ns->tls.conn;
    return t && t->c == c ? t : NULL;
}

static bool u_rx(Vm *vm, TcpPcb *c, const uint8_t *p, uint32_t n) {
    TlsConn *t = conn_of(vm->net, c);
    if (!t) return true;
    if (t->rx_off) {
        memmove(t->rx, t->rx + t->rx_off, (size_t)(t->rx_len - t->rx_off));
        t->rx_len = (uint16_t)(t->rx_len - t->rx_off);
        t->rx_off = 0;
    }
    if (t->rx_len + n > RX_CAP) return false;      /* not ACKed: the peer resends */
    memcpy(t->rx + t->rx_len, p, n);
    t->rx_len = (uint16_t)(t->rx_len + n);
    t->flags |= TS_KICK;
    return true;
}

/* The peer's FIN. After the handshake, what is left is delivered now (a
 * connection that sent its own FIN may end right after this); refused (not
 * ACKed, the peer resends) while the owner has no room for it. */
static bool u_fin(Vm *vm, TcpPcb *c) {
    TlsConn *t = conn_of(vm->net, c);
    if (!t) return true;
    t->flags |= TS_FIN | TS_KICK;
    int r = 0;
    if ((t->flags & (TS_HS_DONE | TS_DEAD)) == TS_HS_DONE) {
        const Vm *prev = clock_enter(vm);
        r = pump_read(vm, t);
        clock_leave(prev);
    }
    if (r > 0) {
        t->flags &= (uint16_t)~TS_FIN;
        t->flags |= TS_RETRY;
        t->retry_at = (uint32_t)vm_now(vm) + RETRY_MS;
        return false;
    }
    return true;
}

static void u_connected(Vm *vm, TcpPcb *c) {
    TlsConn *t = conn_of(vm->net, c);
    if (t) t->flags |= TS_KICK;
}

static void u_acked(Vm *vm, TcpPcb *c, uint32_t n) {
    TlsConn *t = conn_of(vm->net, c);
    if (!t) return;
    t->tx_acked += n;
    t->flags |= TS_KICK;
}

static const uint8_t *u_tx(const NetState *ns, const TcpPcb *c, uint32_t *len) {
    const TlsConn *t = conn_of(ns, c);
    if (!t) {
        *len = 0;
        return NULL;
    }
    *len = t->tx_len - t->tx_acked;
    return t->tx_base + t->tx_acked;
}

static void u_ended(NetState *ns, TcpPcb *c) {
    TlsConn *t = conn_of(ns, c);
    if (t) conn_free(t);
}

static bool u_closed(const NetState *ns, const TcpPcb *c) {
    const TlsConn *t = conn_of(ns, c);
    return t && (t->flags & TS_CLOSED);
}

static bool retry_due(const TlsConn *t) {
    return (t->flags & TS_RETRY) && (int32_t)((uint32_t)vm_now(t->vm) - t->retry_at) >= 0;
}

static bool u_pending(const NetState *ns) {
    const TlsConn *t = ns->tls.conn;
    if (t && (t->flags & TS_OFFLOAD)) return io_job_done(&t->job);   /* nothing else until it returns */
    return t && ((t->flags & (TS_KICK | TS_DEAD)) || retry_due(t));
}

static void u_drain(Vm *vm) {
    TlsConn *t = vm->net->tls.conn;
    if (t) drain_conn(vm, t);
}

/* Only the blocked-delivery retry is a deadline: work left for the next
 * drain (TS_KICK, TS_DEAD) is pending(), which the scheduler checks before
 * it reports idle (vm_step). */
static bool u_next_deadline(const NetState *ns, uint64_t *deadline) {
    const TlsConn *t = ns->tls.conn;
    if (!t || !(t->flags & TS_RETRY)) return false;
    uint64_t now = vm_now(t->vm);
    int32_t left = (int32_t)(t->retry_at - (uint32_t)now);
    *deadline = left > 0 ? now + (uint32_t)left : now;
    return true;
}

static const TcpUpper upper = {
    &net_tls_driver, u_rx, u_fin, u_connected, u_acked, u_tx, u_ended, u_pending, u_drain, u_next_deadline, u_closed
};

/* ---- the "tls" port ---- */

/* DialTLS{IP, Port, TimeoutMs, Host}. */
static int t_open(Vm *vm, const Actor *owner, Port *p, uint16_t index, term cfg) {
    NetState *ns = vm->net;
    (void)index;
    const uint32_t *o = obj_of(vm, owner, cfg);
    int32_t f[3];
    const uint8_t *host;
    uint32_t hlen;
    if (!o || hdr_words(o[0]) != 6u) return -1;
    for (uint32_t i = 0; i < 3u; i++) {
        if (!int_val(vm, owner, o[2 + i], &f[i])) return -1;
    }
    if (!name_bytes(vm, owner, o[5], &host, &hlen) || hlen == 0 || hlen > HOST_MAX || !ns || ns->tls.conn) return -1;
    for (uint32_t i = 0; i < hlen; i++) {
        if (!host[i]) return -1;                /* not a C string */
    }
    const TlsHw *hw = vm->board->tls;
    uint8_t probe;
    if (!hw || !bind_hw(vm, hw) || hw->random(&probe, 1) != 0) return -1;   /* no secure randomness: no TLS */
    /* The I/O helper runs the key exchange: started now, before the
     * connection's memory exists; if it cannot start, the step runs here. */
    const IoHelper *io = vm->board->io;
    (void)io_start(io);
    ns->upper = &upper;
    if (vm_unix_time_ms(vm) <= 0) {             /* certificates cannot be checked */
        tcp_hold_closed(ns, p, GOGO_E_NOTIME);
        return 0;
    }
    char name[HOST_MAX + 1u];
    memcpy(name, host, hlen);
    name[hlen] = 0;
    if (f[2] == 0) f[2] = (int32_t)GOGO_TLS_HANDSHAKE_MS;
    TcpPcb *c = tcp_dial(ns, p, f, 3);
    if (!c) return -1;
    TlsConn *t = conn_new(vm, ns, hw, name);
    if (!t) {
        tcp_close_port(vm, p);                  /* SYN_SENT: just frees the slot */
        return -1;
    }
    t->c = c;
    t->io = io;
    ns->tls.conn = t;
    c->flags |= TF_UPPER;
    p->charge_words = (uint16_t)(p->charge_words + TLS_CHARGE_WORDS);
    p->room_64w = ROOM_64W(vm, p);
    ns->tls.st.opens++;
    ns->tls.st.live = 1;
    return 0;
}

/* The TLS state goes with the port. TCP then resets the connection unless
 * it was shut down, which this layer does only once its close_notify is
 * acknowledged (TS_SHUT_DONE): then TCP finishes the close as an orphan. */
static void t_close(Vm *vm, Port *p) {
    TcpPcb *c = tcp_pcb_of(vm->net, p);
    if (c && (c->flags & TF_UPPER)) {
        c->flags &= (uint8_t)~TF_UPPER;
        TlsConn *t = conn_of(vm->net, c);
        if (t) conn_free(t);
    }
    tcp_close_port(vm, p);
}

/* Out{Data} and Shutdown{}. */
static void t_command(Vm *vm, const Actor *from, Port *p, term msg) {
    TcpPcb *c = tcp_pcb_of(vm->net, p);
    const uint32_t *o = obj_of(vm, from, msg);
    TlsConn *t = vm->net->tls.conn;
    bool live = c && t && t->c == c;
    if (!o || hdr_kind(o[0]) != K_STRUCT) {
        vm->net->st.tx_bad++;
        return;
    }
    if (o[1] == TYPE_OUT) {                     /* refused (Done{-1}) once ended or after Shutdown */
        if (tcp_out(vm, from, p, live && !(t->flags & TS_SHUT) ? c : NULL, msg)) t->flags |= TS_KICK;
        return;
    }
    if (!live) return;                          /* the connection has ended */
    switch (o[1]) {
    case TYPE_NET_SHUTDOWN:
        if (hdr_words(o[0]) != 2u) break;
        t->flags |= TS_SHUT | TS_KICK;
        return;
    default:
        break;
    }
    vm->net->st.tx_bad++;
}

const PortDriver net_tls_driver = {
    .name = PORT_NAME_TLS, .cfg_type = TYPE_NET_DIALTLS, .event_type = TYPE_CHUNK, .close = t_close,
    .can_event = tcp_port_can_event, .command_term = t_command, .open_term = t_open
};
