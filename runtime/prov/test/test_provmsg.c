/* The provisioning messages against bytes Python's protobuf produced from
 * network_provisioning's network_config.proto (esp_prov.py's encoder; the
 * credentials are dummies), plus malformed input, the PIN, the session
 * handshake's end and the session's clock. */
#include "test.h"
#include "provmsg.h"
#include <string.h>

void test_host_arena_forget(void);
void test_host_arena_forget(void) {}   /* test_main.c calls it; no VM here */

#define SAME(buf, n, ...)                                                   \
    do {                                                                    \
        static const uint8_t want_[] = { __VA_ARGS__ };                     \
        CHECK_EQ((n), sizeof want_);                                        \
        CHECK((n) == sizeof want_ && memcmp((buf), want_, sizeof want_) == 0); \
    } while (0)

static const uint8_t set_msg[] = {
    0x08, 0x02, 0x62, 0x2a, 0x0a, 0x09, 0x67, 0x6f, 0x67, 0x6f, 0x2d, 0x74, 0x65, 0x73, 0x74, 0x12,
    0x13, 0x6e, 0x6f, 0x74, 0x2d, 0x61, 0x2d, 0x72, 0x65, 0x61, 0x6c, 0x2d, 0x70, 0x61, 0x73, 0x73,
    0x77, 0x6f, 0x72, 0x64, 0x1a, 0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x20, 0x06,
};

TEST(prov_decode_set) {
    ProvRequest q;
    CHECK_EQ(prov_decode(set_msg, sizeof set_msg, &q), PROV_DEC_OK);
    CHECK_EQ(q.msg, PROV_MSG_SET_CONFIG);
    CHECK_EQ(q.bad, 0);
    CHECK_EQ(q.ssid_len, 9);
    CHECK(memcmp(q.ssid, "gogo-test", 9) == 0);
    CHECK_EQ(q.pass_len, 19);
    CHECK(memcmp(q.pass, "not-a-real-password", 19) == 0);
}

TEST(prov_decode_get_apply) {
    static const uint8_t get[] = { 0x52, 0x00 }, apply[] = { 0x08, 0x04, 0x72, 0x00 };
    ProvRequest q;
    CHECK_EQ(prov_decode(get, sizeof get, &q), PROV_DEC_OK);
    CHECK_EQ(q.msg, PROV_MSG_GET_STATUS);
    CHECK_EQ(prov_decode(apply, sizeof apply, &q), PROV_DEC_OK);
    CHECK_EQ(q.msg, PROV_MSG_APPLY_CONFIG);
    CHECK_EQ(prov_decode(NULL, 0, &q), PROV_DEC_OK);   /* all defaults: get status */
    CHECK_EQ(q.msg, PROV_MSG_GET_STATUS);
}

TEST(prov_decode_bad) {
    ProvRequest q;
    /* every truncation of the set message is malformed or a short field */
    for (size_t n = 1; n < sizeof set_msg; n++) CHECK(prov_decode(set_msg, n, &q) != PROV_DEC_OK || q.bad);
    static const uint8_t thread[] = { 0x08, 0x06 }, resp[] = { 0x08, 0x01 };
    CHECK_EQ(prov_decode(thread, sizeof thread, &q), PROV_DEC_UNKNOWN);
    CHECK_EQ(prov_decode(resp, sizeof resp, &q), PROV_DEC_UNKNOWN);
    static const uint8_t group[] = { 0x0b }, longvar[] = { 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01 };
    CHECK_EQ(prov_decode(group, sizeof group, &q), PROV_DEC_MALFORMED);
    CHECK_EQ(prov_decode(longvar, sizeof longvar, &q), PROV_DEC_MALFORMED);
    static const uint8_t zero_key[] = { 0x00, 0x00 };
    CHECK_EQ(prov_decode(zero_key, sizeof zero_key, &q), PROV_DEC_MALFORMED);
    /* set without a payload, an empty SSID, a 33-byte SSID, a 64-byte passphrase */
    static const uint8_t nopay[] = { 0x08, 0x02 }, nossid[] = { 0x08, 0x02, 0x62, 0x02, 0x12, 0x00 };
    CHECK_EQ(prov_decode(nopay, sizeof nopay, &q), PROV_DEC_OK);
    CHECK(q.bad);
    CHECK_EQ(prov_decode(nossid, sizeof nossid, &q), PROV_DEC_OK);
    CHECK(q.bad);
    uint8_t m[80] = { 0x08, 0x02, 0x62, 35, 0x0a, 33 };
    memset(m + 6, 'a', 33);
    CHECK_EQ(prov_decode(m, 6 + 33, &q), PROV_DEC_OK);
    CHECK(q.bad);
    uint8_t p[80] = { 0x08, 0x02, 0x62, 69, 0x0a, 1, 'x', 0x12, 64 };
    memset(p + 9, 'b', 64);
    CHECK_EQ(prov_decode(p, 9 + 64, &q), PROV_DEC_OK);
    CHECK(q.bad);
    p[3] = 68;
    p[8] = 63;   /* 63 bytes: the longest passphrase */
    CHECK_EQ(prov_decode(p, 9 + 63, &q), PROV_DEC_OK);
    CHECK(!q.bad);
    CHECK_EQ(q.pass_len, 63);
    /* an open network: no passphrase field */
    static const uint8_t open[] = { 0x08, 0x02, 0x62, 0x03, 0x0a, 0x01, 'o' };
    CHECK_EQ(prov_decode(open, sizeof open, &q), PROV_DEC_OK);
    CHECK(!q.bad);
    CHECK_EQ(q.pass_len, 0);
}

TEST(prov_encode) {
    uint8_t b[64];
    size_t n = prov_encode_status(b, sizeof b, PROV_STA_CONNECTING, 0, NULL, 0);
    SAME(b, n, 0x08, 0x01, 0x5a, 0x02, 0x10, 0x01);
    n = prov_encode_status(b, sizeof b, PROV_STA_FAILED, PROV_FAIL_AUTH, NULL, 0);
    SAME(b, n, 0x08, 0x01, 0x5a, 0x04, 0x10, 0x03, 0x50, 0x00);
    n = prov_encode_status(b, sizeof b, PROV_STA_FAILED, PROV_FAIL_NOT_FOUND, NULL, 0);
    SAME(b, n, 0x08, 0x01, 0x5a, 0x04, 0x10, 0x03, 0x50, 0x01);
    n = prov_encode_status(b, sizeof b, PROV_STA_CONNECTED, 0, (const uint8_t *)"gogo-test", 9);
    SAME(b, n, 0x08, 0x01, 0x5a, 0x0d, 0x5a, 0x0b, 0x1a, 0x09, 0x67, 0x6f, 0x67, 0x6f, 0x2d, 0x74, 0x65, 0x73, 0x74);
    n = prov_encode_resp(b, sizeof b, PROV_MSG_SET_CONFIG, PROV_STATUS_OK);
    SAME(b, n, 0x08, 0x03, 0x6a, 0x00);
    n = prov_encode_resp(b, sizeof b, PROV_MSG_SET_CONFIG, PROV_STATUS_INVALID_ARG);
    SAME(b, n, 0x08, 0x03, 0x6a, 0x02, 0x08, 0x04);
    n = prov_encode_resp(b, sizeof b, PROV_MSG_APPLY_CONFIG, PROV_STATUS_OK);
    SAME(b, n, 0x08, 0x05, 0x7a, 0x00);
    CHECK_EQ(prov_encode_resp(b, sizeof b, PROV_MSG_GET_STATUS, 0), 0);
    CHECK_EQ(prov_encode_status(b, 16, PROV_STA_CONNECTED, 0, (const uint8_t *)"gogo-test", 9), 0);   /* 17 bytes */
}

TEST(prov_version) {
    char s[128];
    size_t n = prov_version_json(s, sizeof s, 2, 1);
    CHECK_EQ(n, strlen(s));
    CHECK(strcmp(s, "{\"prov\":{\"ver\":\"v1.1\",\"sec_ver\":2,\"sec_patch_ver\":1,\"cap\":[\"wifi_prov\"]}}") == 0);
    CHECK_EQ(prov_version_json(s, 20, 2, 1), 0);
}

static uint32_t seq[4];
static int seq_i;
static uint32_t fake_rnd(void) { return seq[seq_i++]; }

TEST(prov_pin) {
    char pin[7];
    seq[0] = 4294000000u;   /* rejected */
    seq[1] = 0xFFFFFFFFu;   /* rejected */
    seq[2] = 1234567u;
    seq_i = 0;
    prov_pin(pin, fake_rnd);
    CHECK(strcmp(pin, "234567") == 0);
    CHECK_EQ(seq_i, 3);
    seq[0] = 42;
    seq_i = 0;
    prov_pin(pin, fake_rnd);
    CHECK(strcmp(pin, "000042") == 0);
}

/* SessionData from Python's protobuf (protocomm's session.proto): sec 2
 * Response1 (proofs shortened), Response0, Response1 with a failure
 * status. */
TEST(prov_session_ready) {
    static const uint8_t resp1[] = { 0x10, 0x02, 0x62, 0x11, 0x08, 0x03, 0xba, 0x01, 0x0c, 0x12, 0x04,
                                     0x00, 0x01, 0x02, 0x03, 0x1a, 0x04, 0x00, 0x01, 0x02, 0x03 };
    static const uint8_t resp0[] = { 0x10, 0x02, 0x62, 0x11, 0x08, 0x01, 0xaa, 0x01, 0x0c, 0x12, 0x04,
                                     0x01, 0x01, 0x01, 0x01, 0x1a, 0x04, 0x02, 0x02, 0x02, 0x02 };
    static const uint8_t failed[] = { 0x10, 0x02, 0x62, 0x0d, 0x08, 0x03, 0xba, 0x01, 0x08,
                                      0x08, 0x01, 0x12, 0x04, 0x00, 0x01, 0x02, 0x03 };
    CHECK(prov_session_ready(resp1, sizeof resp1));
    CHECK(!prov_session_ready(resp0, sizeof resp0));
    CHECK(!prov_session_ready(failed, sizeof failed));
    CHECK(!prov_session_ready(resp1, sizeof resp1 - 1));   /* truncated */
    CHECK(!prov_session_ready(resp1, 0));
    CHECK(!prov_session_ready(set_msg, sizeof set_msg));
}

#define S 1000   /* ms */

static ProvClock clock_at(int64_t start) {
    ProvClock c;
    memset(&c, 0, sizeof c);
    c.start_ms = start;
    return c;
}

/* The flow a person follows with the phone app: connect, type the PIN,
 * then the network name and password; the config comes late in the
 * window. The phone is never dropped once the handshake is done. */
TEST(prov_session_person_typing) {
    int64_t t0 = 5000;
    ProvClock c = clock_at(t0);
    CHECK_EQ(prov_session_step(&c, t0 + 10 * S), PROV_GO);
    c.phone = true;
    c.phone_ms = t0 + 10 * S;                                   /* connects */
    CHECK_EQ(prov_session_step(&c, t0 + 69 * S), PROV_GO);      /* typing the PIN: 59 s */
    c.authed = true;                                            /* handshake at 69 s */
    for (int64_t t = 69; t < 120; t++) CHECK_EQ(prov_session_step(&c, t0 + t * S), PROV_GO);
    c.applying = true;                                          /* apply at 110 s */
    CHECK_EQ(prov_session_step(&c, t0 + 111 * S), PROV_GO);
    c.applying = false;                                         /* joined at 112 s */
    c.connected = true;
    c.connected_ms = t0 + 112 * S;
    CHECK_EQ(prov_session_step(&c, t0 + 113 * S), PROV_GO);
    c.reported = true;
    c.reported_ms = t0 + 113 * S;
    CHECK_EQ(prov_session_step(&c, t0 + 114 * S), PROV_GO);
    CHECK_EQ(prov_session_step(&c, t0 + 114 * S + 500), PROV_SAVE);
}

/* A phone that does not finish the handshake is dropped after 60 s, and
 * again 60 s after the loop said so (the caller resets phone_ms). */
TEST(prov_session_drop_unauthenticated) {
    ProvClock c = clock_at(0);
    c.phone = true;
    c.phone_ms = 2 * S;
    CHECK_EQ(prov_session_step(&c, 62 * S - 1), PROV_GO);
    CHECK_EQ(prov_session_step(&c, 62 * S), PROV_DROP);
    c.phone_ms = 62 * S;
    CHECK_EQ(prov_session_step(&c, 63 * S), PROV_GO);
    c.authed = true;
    c.phone_ms = 2 * S;
    CHECK_EQ(prov_session_step(&c, 100 * S), PROV_GO);
    c.phone = false;
    c.authed = false;
    CHECK_EQ(prov_session_step(&c, 100 * S), PROV_GO);
}

/* The window: nothing joined: a timeout at 120 s; a join under way gets
 * 30 s more; a join that succeeded in the grace period or just before
 * the deadline is saved (it used to be thrown away). */
TEST(prov_session_deadline) {
    ProvClock c = clock_at(1000);
    CHECK_EQ(prov_session_step(&c, 1000 + 120 * S - 1), PROV_GO);
    CHECK_EQ(prov_session_step(&c, 1000 + 120 * S), PROV_TIMEOUT);
    c.applying = true;                                          /* apply at 118 s */
    CHECK_EQ(prov_session_step(&c, 1000 + 120 * S), PROV_GO);
    CHECK_EQ(prov_session_step(&c, 1000 + 149 * S), PROV_GO);
    CHECK_EQ(prov_session_step(&c, 1000 + 150 * S), PROV_TIMEOUT);
    c.applying = false;                                         /* joined at 125 s */
    c.connected = true;
    c.connected_ms = 1000 + 125 * S;
    CHECK_EQ(prov_session_step(&c, 1000 + 125 * S + 100), PROV_SAVE);
    ProvClock d = clock_at(0);                                  /* joined at 119 s, seen at 119.5 */
    d.connected = true;
    d.connected_ms = 119 * S;
    d.reported = true;
    d.reported_ms = 119 * S + 500;
    CHECK_EQ(prov_session_step(&d, 119 * S + 900), PROV_GO);
    CHECK_EQ(prov_session_step(&d, 120 * S), PROV_SAVE);
}

TEST(prov_session_done_early) {
    ProvClock c = clock_at(0);
    c.connected = true;                                         /* the phone went away before it asked */
    c.connected_ms = 30 * S;
    CHECK_EQ(prov_session_step(&c, 40 * S - 1), PROV_GO);
    CHECK_EQ(prov_session_step(&c, 40 * S), PROV_SAVE);
    ProvClock r = clock_at(0);
    r.refused = PROV_MAX_REFUSED - 1;
    CHECK_EQ(prov_session_step(&r, S), PROV_GO);
    r.refused = PROV_MAX_REFUSED;
    CHECK_EQ(prov_session_step(&r, S), PROV_REFUSED);
}
