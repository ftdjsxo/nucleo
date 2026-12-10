/*
 * Nucleo - code di lavoro con priorita' (vedi runloop.h)
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "runloop.h"
#include "esp_log.h"

typedef struct {
    rl_fn fn;
    uint8_t data[RL_DATA_MAX];
} item_t;

static QueueHandle_t s_q[QOS_COUNT], s_main;
static const UBaseType_t PRIO[QOS_COUNT] = { RL_PRIO_INTERACTIVE, RL_PRIO_UTILITY, RL_PRIO_BACKGROUND };
static const char *NAME[QOS_COUNT] = { "q-interactive", "q-utility", "q-background" };
#include "nucleo_cfg.h"
#if NUCLEO_FULL
static const UBaseType_t DEPTH[QOS_COUNT] = { 8, 8, 32 };
#define MAIN_DEPTH 16
#else
static const UBaseType_t DEPTH[QOS_COUNT] = { 8, 8, 12 };    /* senza PSRAM: 5 KB in meno di code */
#define MAIN_DEPTH 12
#endif

static void worker(void *arg)
{
    QueueHandle_t q = arg;
    item_t it;
    for (;;) {
        if (xQueueReceive(q, &it, portMAX_DELAY) == pdTRUE) {
            const int64_t t0 = esp_timer_get_time();
            it.fn(it.data);
            const int64_t us = esp_timer_get_time() - t0;
            if (us > 1000000) {
                /* chi tiene un lavoratore cosi' a lungo fa aspettare tutta la coda */
                ESP_LOGW("rl", "%s: lavoro lento %p, %lld ms (in coda: %u)", pcTaskGetName(NULL), (void *) it.fn,
                         (long long) (us / 1000), (unsigned) uxQueueMessagesWaiting(q));
            }
        }
    }
}

/*
 * Pile misurate con il benchmark (pilota: pila ...): interactive fa solo calcoli brevi (Water, ~0,9 KB);
 * utility carica le app .par, legge la scheda e fa lo swap (3,3 KB usati senza .par: si tiene larga);
 * background parcheggia nello swap.
 */
static const uint32_t STACK[QOS_COUNT] = { 2560, 5632, 4096 };

void rl_init(void)
{
    for (int k = 0; k < QOS_COUNT; k++) {
        s_q[k] = xQueueCreate(DEPTH[k], sizeof(item_t));
#if NUCLEO_FULL
        xTaskCreatePinnedToCore(worker, NAME[k], STACK[k] > 4096 ? STACK[k] : 4096, s_q[k], PRIO[k], NULL, 0);
#else
        /* la coda utility legge la microSD (File): sullo stesso core dell'interrupt del suo bus
           (board.c), sotto la UI e il decoder */
        xTaskCreatePinnedToCore(worker, NAME[k], STACK[k], s_q[k], PRIO[k], NULL, k == QOS_UTILITY ? 1 : 0);
#endif
    }
    s_main = xQueueCreate(MAIN_DEPTH, sizeof(item_t));
}

static bool post(QueueHandle_t q, rl_fn fn, const void *data, size_t size)
{
    if (!q || size > RL_DATA_MAX) {
        return false;
    }
    item_t it = { .fn = fn };
    if (data && size) {
        memcpy(it.data, data, size);
    }
    /* mai attendere: chi accoda (spesso la UI) non si ferma per una coda piena */
    return xQueueSend(q, &it, 0) == pdTRUE;
}

bool rl_async(qos_t qos, rl_fn fn, const void *data, size_t size)
{
    return qos < QOS_COUNT && post(s_q[qos], fn, data, size);
}

bool rl_main_async(rl_fn fn, const void *data, size_t size)
{
    return post(s_main, fn, data, size);
}

void rl_main_drain(int64_t deadline_us)
{
    item_t it;
    while (esp_timer_get_time() < deadline_us && xQueueReceive(s_main, &it, 0) == pdTRUE) {
        it.fn(it.data);
    }
}

static void print_line(void *data)
{
    fputs((const char *) data, stdout);
}

void rl_log(const char *fmt, ...)
{
    char b[RL_DATA_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b) - 1, fmt, ap);
    va_end(ap);
    n = n < 0 ? 0 : (n > (int) sizeof(b) - 2 ? (int) sizeof(b) - 2 : n);
    b[n] = '\n';
    b[n + 1] = 0;
    if (!rl_async(QOS_BACKGROUND, print_line, b, n + 2)) {
        /* coda piena (una raffica, come la tabella del benchmark): meglio un attimo di attesa che
           una riga persa */
        fputs(b, stdout);
    }
}
