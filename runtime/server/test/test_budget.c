#define _POSIX_C_SOURCE 200809L
#include "budget.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static ServerBudget *node(ServerBudget *parent, const char *name, size_t bytes, size_t items,
                          size_t control_bytes, size_t control_items) {
    ServerBudgetLimits l = { bytes, items, control_bytes, control_items };
    ServerBudget *b;
    CHECK(server_budget_new(parent, name, &l, &b) == SERVER_OK);
    return b;
}

static ServerBudgetStats stats(ServerBudget *b) { ServerBudgetStats s; server_budget_stats(b, &s); return s; }

static void test_limits(void) {
    ServerBudgetLimits bad = { 100, 10, 100, 0 }; ServerBudget *b;
    CHECK(server_budget_new(NULL, "x", &bad, &b) == SERVER_INVALID && !b);
    bad = (ServerBudgetLimits){ SERVER_BUDGET_UNLIMITED, 10, 1, 0 };
    CHECK(server_budget_new(NULL, "x", &bad, &b) == SERVER_INVALID);
    CHECK(server_budget_new(NULL, "", &bad, &b) == SERVER_INVALID);

    ServerBudget *root = node(NULL, "process", 1000, SERVER_BUDGET_UNLIMITED, 200, 0);
    ServerBudget *a = node(root, "a", 600, 4, 100, 1);
    ServerBudget *z = node(root, "z", SERVER_BUDGET_UNLIMITED, SERVER_BUDGET_UNLIMITED, 0, 0);
    /* a's own data limit is 500 bytes and 3 items. */
    CHECK(server_budget_reserve(a, SERVER_BUDGET_DATA, 400, 1) == SERVER_OK);
    CHECK(server_budget_reserve(a, SERVER_BUDGET_DATA, 101, 1) == SERVER_FULL);
    CHECK(stats(a).refused_data == 1 && !stats(root).refused_data);
    CHECK(server_budget_reserve(a, SERVER_BUDGET_CONTROL, 150, 1) == SERVER_OK); /* control headroom */
    CHECK(stats(a).used_bytes == 550 && stats(root).used_bytes == 550 && stats(a).used_items == 2);
    /* Root has 450 left but only 250 for data: data refused at root. */
    CHECK(server_budget_reserve(z, SERVER_BUDGET_DATA, 251, 1) == SERVER_FULL);
    CHECK(stats(root).refused_data == 1 && !stats(z).refused_data && !stats(z).used_bytes);
    ServerBudgetRefusal r; CHECK(server_budget_last_refusal(z, &r));
    CHECK(!strcmp(r.node, "process") && r.budget_class == SERVER_BUDGET_DATA && r.bytes == 251 && r.serial == 2);
    CHECK(server_budget_reserve(z, SERVER_BUDGET_DATA, 250, 1) == SERVER_OK);
    CHECK(server_budget_reserve(z, SERVER_BUDGET_CONTROL, 200, 1) == SERVER_OK); /* root control reserve */
    CHECK(server_budget_reserve(z, SERVER_BUDGET_CONTROL, 1, 0) == SERVER_FULL);
    CHECK(stats(root).used_bytes == 1000 && stats(root).peak_bytes == 1000 && stats(root).refused_control == 1);
    /* Items limits are independent of bytes; rollback leaves no residue. */
    server_budget_release(z, 450, 2);
    CHECK(server_budget_reserve(a, SERVER_BUDGET_CONTROL, 1, 3) == SERVER_FULL);
    CHECK(server_budget_reserve(a, SERVER_BUDGET_CONTROL, 1, 1) == SERVER_OK);
    CHECK(server_budget_reserve(a, SERVER_BUDGET_CONTROL, 0, 0) == SERVER_OK);
    CHECK(server_budget_reserve(NULL, SERVER_BUDGET_DATA, 1, 1) == SERVER_OK);
    server_budget_release(a, 551, 3);
    CHECK(!stats(a).used_bytes && !stats(root).used_bytes && !stats(root).used_items);
    CHECK(stats(a).peak_bytes == 551 && stats(a).peak_items == 3);
    uint32_t cursor = 0; ServerBudgetStats s; const char *names[] = { "process", "a", "z" }; unsigned n = 0;
    while (server_budget_next(root, &cursor, &s)) { CHECK(!strcmp(s.name, names[n])); n++; }
    CHECK(n == 3 && !strcmp(stats(a).parent, "process") && !stats(root).parent[0]);
    server_budget_free(a); server_budget_free(z); server_budget_free(root);
    puts("budget: limits, control headroom, refusal attribution PASS");
}

static void test_leak_aborts(void) {
    fflush(stdout); pid_t pid = fork(); CHECK(pid >= 0);
    if (!pid) {
        fclose(stderr);
        ServerBudget *root = node(NULL, "root", 10, 10, 0, 0);
        (void)server_budget_reserve(root, SERVER_BUDGET_DATA, 1, 1);
        server_budget_free(root);
        _exit(0);
    }
    int status; CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    puts("budget: freeing a charged node aborts PASS");
}

static void test_config(void) {
    ServerBudgetConfig c, d; server_budget_config_defaults(&c);
    CHECK(server_budget_config_check(&c, 4200, NULL) == SERVER_OK);
    ServerBudgetLimits p = server_budget_config_process(&c);
    CHECK(p.bytes == SERVER_BUDGET_UNLIMITED && !p.control_bytes);
    const char *field;
    CHECK(server_budget_config_set(&c, "process-bytes=64m", &field) == SERVER_OK);
    CHECK(c.process_bytes == 64u*1024u*1024u && server_budget_config_process(&c).control_bytes == 8u*1024u*1024u);
    CHECK(server_budget_config_set(&c, "domain-rx-items=128", &field) == SERVER_OK);
    CHECK(server_budget_config_set(&c, "domain-rx-items=1k", &field) == SERVER_INVALID && !strcmp(field, "domain-rx-items"));
    CHECK(server_budget_config_set(&c, "max-calls=99999999", &field) == SERVER_INVALID);
    CHECK(server_budget_config_set(&c, "net-rx-bytes=unlimited", &field) == SERVER_INVALID);
    CHECK(server_budget_config_set(&c, "process-control-bytes=unlimited", &field) == SERVER_INVALID);
    CHECK(server_budget_config_set(&c, "nope=1", &field) == SERVER_INVALID && !strcmp(field, "limit"));
    CHECK(server_budget_config_set(&c, "channel-bytes=", &field) == SERVER_INVALID);
    CHECK(server_budget_config_set(&c, "channel-bytes=12q", &field) == SERVER_INVALID);
    CHECK(server_budget_config_set(&c, "channel-bytes=99999999999999999999", &field) == SERVER_INVALID);
    CHECK(c.domain_rx_items == 128 && c.channel_bytes == 256u*1024u);
    /* Round trip: format, then parse every line into fresh defaults. */
    char text[2048]; size_t n = server_budget_config_format(&c, text, sizeof text);
    CHECK(n < sizeof text && strstr(text, "process-control-bytes=auto\n"));
    server_budget_config_defaults(&d);
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
        CHECK(server_budget_config_set(&d, line, &field) == SERVER_OK);
    CHECK(!memcmp(&c, &d, sizeof c));
    char small[8]; CHECK(server_budget_config_format(&c, small, sizeof small) == n && strlen(small) < sizeof small);
    /* Structural checks name the field. */
    d = c; d.channel_items = 129;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "channel-items"));
    d = c; d.process_bytes = 4000;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "process-bytes"));
    d = c; d.process_bytes = SERVER_BUDGET_UNLIMITED; d.process_control_bytes = 5;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "process-control-bytes"));
    d = c; d.process_control_bytes = d.process_bytes;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "process-control-bytes"));
    d = c; d.connection_tx_bytes = d.net_tx_bytes+1;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "connection-tx-bytes"));
    d = c; d.domain_rx_bytes = 4000;
    CHECK(server_budget_config_check(&d, 4200, &field) == SERVER_INVALID && !strcmp(field, "domain-rx-bytes"));
    puts("budget: configuration keys, validation and format round trip PASS");
}

enum { THREADS = 8, ROUNDS = 20000 };
typedef struct Worker { ServerBudget *leaf; unsigned seed; size_t refused; } Worker;
static int done;
static void *hammer(void *ctx) {
    Worker *w = ctx; size_t held_bytes = 0, held_items = 0;
    for (unsigned i = 0; i < ROUNDS; i++) {
        w->seed = w->seed*1103515245u+12345u;
        size_t bytes = 1+(w->seed >> 16)%300;
        ServerBudgetClass k = (w->seed >> 8) & 1 ? SERVER_BUDGET_CONTROL : SERVER_BUDGET_DATA;
        if (server_budget_reserve(w->leaf, k, bytes, 1) == SERVER_OK) { held_bytes += bytes; held_items++; }
        else w->refused++;
        if (held_items > 4 || (w->seed & 3) == 0) { server_budget_release(w->leaf, held_bytes, held_items); held_bytes = held_items = 0; }
    }
    server_budget_release(w->leaf, held_bytes, held_items);
    return NULL;
}
static void *observe(void *ctx) {
    ServerBudget *root = ctx;
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
        uint32_t cursor = 0; ServerBudgetStats s;
        while (server_budget_next(root, &cursor, &s)) {
            CHECK(s.used_bytes <= s.limits.bytes && s.used_items <= s.limits.items);
            CHECK(s.peak_bytes <= s.limits.bytes);
        }
    }
    return NULL;
}
static void test_concurrency(void) {
    ServerBudget *root = node(NULL, "process", 4000, SERVER_BUDGET_UNLIMITED, 500, 0);
    ServerBudget *mid = node(root, "group", 3000, 20, 0, 4);
    Worker w[THREADS]; pthread_t t[THREADS], o;
    for (unsigned i = 0; i < THREADS; i++) {
        char name[16]; snprintf(name, sizeof name, "leaf.%u", i);
        /* 3 items < the 5 a hammer may hold: leaves refuse even when the
         * threads run one after another (a 1-2 core CI runner). */
        w[i] = (Worker){ node(i & 1 ? mid : root, name, 1200, 3, 0, 0), i+1, 0 };
    }
    CHECK(!pthread_create(&o, NULL, observe, root));
    for (unsigned i = 0; i < THREADS; i++) CHECK(!pthread_create(&t[i], NULL, hammer, &w[i]));
    size_t refused = 0;
    for (unsigned i = 0; i < THREADS; i++) { CHECK(!pthread_join(t[i], NULL)); refused += w[i].refused; }
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE); CHECK(!pthread_join(o, NULL));
    uint32_t cursor = 0; ServerBudgetStats s; uint64_t counted = 0;
    while (server_budget_next(root, &cursor, &s)) {
        CHECK(!s.used_bytes && !s.used_items); counted += s.refused_data+s.refused_control;
    }
    ServerBudgetRefusal r;
    CHECK(refused && counted == refused && server_budget_last_refusal(root, &r) && r.serial == refused);
    for (unsigned i = 0; i < THREADS; i++) server_budget_free(w[i].leaf);
    server_budget_free(mid); server_budget_free(root);
    puts("budget: concurrent reserve/release never exceeds a limit and returns to zero PASS");
}

int main(void) {
    test_limits();
    test_leak_aborts();
    test_config();
    test_concurrency();
    return 0;
}
