/* Run the same fault injection on Xtensa with the production MCU limits.
 * Reclaim fixture allocations between tests (the host harness forgets
 * them instead); no network or user configuration is accessed here. */
#include "test_host.h"
#include "module.h"
#include "config.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct Block {
    struct Block *next;
    size_t bytes;
    double alignment;
} Block;
static Block *blocks;
static size_t used;

void test_host_arena_forget(void) {
    while (blocks) {
        Block *b = blocks;
        blocks = b->next;
        free(b);
    }
    used = 0;
}
static void *t_alloc(void *ctx, size_t n) {
    (void)ctx;
    if (n > GOGO_ARENA_BYTES - used) return NULL;
    Block *b = malloc(sizeof *b + n);
    if (!b) return NULL;
    b->next = blocks;
    b->bytes = n;
    blocks = b;
    used += n;
    return b + 1;
}
static void t_free(void *ctx, void *p, size_t n) {
    (void)ctx; (void)n;
    if (!p) return;
    Block *b = (Block *)p - 1;
    Block **at = &blocks;
    while (*at && *at != b) at = &(*at)->next;
    if (!*at) abort();
    *at = b->next;
    used -= b->bytes;
    free(b);
}
static void t_write(void *ctx, int stream, const char *s, size_t n) {
    (void)ctx; (void)stream;
    fwrite(s, 1, n, stdout);
}
static uint64_t t_now(void *ctx) { (void)ctx; return esp_timer_get_time() / 1000; }
static uint32_t t_random(void *ctx) { (void)ctx; return esp_random(); }
static void t_wake(void *ctx) { (void)ctx; }
static void t_wait(void *ctx, uint32_t ms) { (void)ctx; vTaskDelay(pdMS_TO_TICKS(ms)); }

gogo_host test_host = {
    .size = sizeof(gogo_host), .write = t_write, .alloc = t_alloc,
    .free = t_free, .now_ms = t_now, .random = t_random,
    .wake = t_wake, .wait = t_wait,
};
VmBoard test_board;
int test_vm_init(Vm *vm, const Image *img, uint16_t table_cap) {
    if (vm_init(vm, &test_host, NULL, &test_board, table_cap) != 0) return -1;
    if (img && module_install_static(vm, img) != GOGO_E_OK) return -1;
    return 0;
}

int main(void); /* the shared test runner */
void app_main(void) {
    /* Give a serial monitor time to reconnect after esptool's reset. */
    vTaskDelay(pdMS_TO_TICKS(3000));
    puts("GOGO DIST P1 ESP32-S3 BEGIN");
    int result = main();
    test_host_arena_forget();
    printf("GOGO DIST P1 ESP32-S3 %s\n", result ? "FAIL" : "PASS");
    fflush(stdout);
}
