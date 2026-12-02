/* The I/O helper on the ESP32-S3 (runtime/vm/iohelper.h; docs/plans/
 * 2026-12-02-board-async-design.md section 5.2): one FreeRTOS task,
 * `gogo_io`, pinned to core 0 at priority IO_PRIORITY (above the LCD
 * render task, below every ESP-IDF task), running jobs in submission
 * order. Built with CONFIG_GOGO_IO_HELPER (default off until the board
 * tests of the plan pass).
 *
 * The task is created by the first start (a tls or ble port opening, the
 * first /sd call), never at boot, so firmware that never uses them pays
 * nothing; its stack and control block come from internal RAM. A start
 * that fails (no memory) leaves jobs running inline on the VM task, as
 * before the helper, and a later start tries again. Once the task exists
 * the VM task never runs a job itself (FatFs keeps one caller).
 *
 * The queue is an intrusive list under a spinlock; the task sleeps on its
 * notification. After each job it stores IOJ_DONE (release), its last
 * access to the job, and wakes the VM task (platform_notify). */
#include "sdkconfig.h"
#if CONFIG_GOGO_IO_HELPER
#include "iohelper.h"
#include "platform_esp.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

/* Not measured yet (no board): the largest jobs (PSA X25519 / P-256,
 * nimble_port_init, FatFs with LFN and exFAT on the stack, a log line's
 * vfprintf) ran on the VM task's 16 KB before. 8 KB until a board's
 * io_stack_free says; then trim to the high-water mark + 1 KB (plan, a
 * [board] TODO). An overflow is caught by FreeRTOS's stack canary
 * (CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY, ESP-IDF's default, on). */
#define IO_STACK_BYTES 8192u
#define IO_PRIORITY    2
#define IO_CORE        0
#define IO_YIELD_US    200000u /* a job running this long without blocking gives CPU0's idle a tick */

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t task;
static IoJob *head, *tail;
static volatile uint32_t pending;     /* submitted, not DONE (under lock) */
static volatile int64_t job_t0;       /* when the running job started, or last yielded (task only) */
static uint32_t jobs, max_us, starts_failed;

static void loop(void *arg) {
    (void)arg;
    for (;;) {
        portENTER_CRITICAL(&lock);
        IoJob *j = head;
        if (j) {
            head = j->next;
            if (!head) tail = NULL;
        }
        portEXIT_CRITICAL(&lock);
        if (!j) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        j->next = NULL;
        __atomic_store_n(&j->state, (uint32_t)IOJ_RUNNING, __ATOMIC_RELAXED);
        int64_t t0 = esp_timer_get_time();
        job_t0 = t0;
        if (!__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE)) j->run(j);
        int64_t us = esp_timer_get_time() - t0;
        j->us = us > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        /* The last access to j: the VM task may reuse or free it now. */
        __atomic_store_n(&j->state, (uint32_t)IOJ_DONE, __ATOMIC_RELEASE);
        portENTER_CRITICAL(&lock);
        pending--;
        jobs++;
        if ((uint32_t)us > max_us) max_us = (uint32_t)us;
        portEXIT_CRITICAL(&lock);
        platform_notify();
    }
}

static int h_start(void *ctx) {
    (void)ctx;
    if (task) return 0;
    if (xTaskCreatePinnedToCore(loop, "gogo_io", IO_STACK_BYTES, NULL, IO_PRIORITY, &task, IO_CORE) != pdPASS) {
        task = NULL;
        if (!starts_failed++)
            platform_esp_log("gogo: io helper not started (free %u): calls block the VM",
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return -1;
    }
    return 0;
}

static int h_submit(void *ctx, IoJob *j) {
    (void)ctx;
    if (!task) return -1;
    j->next = NULL;
    portENTER_CRITICAL(&lock);
    if (tail) tail->next = j; else head = j;
    tail = j;
    pending++;
    portEXIT_CRITICAL(&lock);
    xTaskNotifyGive(task);
    return 0;
}

static void h_drain(void *ctx) {
    (void)ctx;
    while (task) {
        portENTER_CRITICAL(&lock);
        uint32_t n = pending;
        portEXIT_CRITICAL(&lock);
        if (!n) return;
        vTaskDelay(1);
    }
}

const IoHelper esp_io_helper = { .ctx = NULL, .start = h_start, .submit = h_submit, .drain = h_drain };

/* fs_fat.c's disk reads, on the helper: a job that has run IO_YIELD_US
 * without blocking (the first exFAT Usage scans the bitmap) gives CPU0's
 * idle task a tick, so the task watchdog never sees it starved. */
void iohelper_esp_maybe_yield(void) {
    if (!task || xTaskGetCurrentTaskHandle() != task) return;
    int64_t now = esp_timer_get_time();
    if (now - job_t0 < (int64_t)IO_YIELD_US) return;
    vTaskDelay(1);
    job_t0 = esp_timer_get_time();
}

void iohelper_esp_stats(uint32_t *n_jobs, uint32_t *longest_us, uint32_t *stack_free, bool *running) {
    portENTER_CRITICAL(&lock);
    *n_jobs = jobs;
    *longest_us = max_us;
    portEXIT_CRITICAL(&lock);
    *running = task != NULL;
    *stack_free = task ? (uint32_t)uxTaskGetStackHighWaterMark(task) : 0u;
}
#else
typedef int iohelper_esp_unused;
#endif
