/*
 * Nucleo - kernel: servizi a richiesta (vedi kernel.h)
 *
 * Avvii e arresti girano sotto un mutex ricorsivo. Gli arresti per inattivita' li fa la coda
 * utility (un timer ogni 500 ms vi accoda il controllo): mai nel task della UI e mai nel task di
 * esp_timer, dove un'attesa di qualche millisecondo ritarderebbe la sveglia del frame.
 */
#include "storage.h"
#include "swap.h"
#include "kernel.h"
#include "nk.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "runloop.h"
#include "nucleo_cfg.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#if NUCLEO_BOARD_ILI9341
#include "lcd.h"
#endif

static const char *TAG = "kernel";

static SemaphoreHandle_t s_mx;
static kservice_t *s_list;

static void lock(void)
{
    xSemaphoreTakeRecursive(s_mx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(s_mx);
}

static unsigned free_kb(void)
{
    return (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024);
}

static void enlist(kservice_t *s)
{
    for (kservice_t *p = s_list; p; p = p->next) {
        if (p == s) {
            return;
        }
    }
    s->next = s_list;
    s_list = s;
}

bool k_acquire(kservice_t *s)
{
    lock();
    enlist(s);
    bool ok = true;
    if (!s->running) {
        const unsigned before = free_kb();
        ok = s->start();
        s->running = ok;
        if (ok) {
            ESP_LOGI(TAG, "%s acceso: RAM libera %u -> %u KB (IRAM blocco %u)", s->name, before, free_kb(),
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
        } else {
            ESP_LOGW(TAG, "%s non parte: servono circa %u KB, liberi %u", s->name, (unsigned) (s->ram / 1024),
                     before);
        }
    }
    if (ok) {
        s->users++;
    }
    unlock();
    return ok;
}

static void acquire_job(void *data)
{
    kservice_t *s = *(kservice_t **) data;
    k_acquire(s);
}

void k_acquire_async(kservice_t *s)
{
    rl_async(QOS_UTILITY, acquire_job, &s, sizeof(s));
}

void k_release(kservice_t *s)
{
    lock();
    if (s->users > 0 && --s->users == 0) {
        s->idle_since = esp_timer_get_time();
    }
    unlock();
}

static void release_job(void *data)
{
    k_release(*(kservice_t **) data);
}

/* Dalla UI: stessa coda dell'avvio asincrono, quindi nell'ordine giusto anche se l'avvio non e' corso */
void k_release_async(kservice_t *s)
{
    rl_async(QOS_UTILITY, release_job, &s, sizeof(s));
}

/* Standby (main.c): nessun servizio parte o si ferma mentre l'ESP32 dorme. Prendere il lock aspetta
   anche l'avvio o l'arresto in corso (la radio a meta' inizializzazione non deve andare in light sleep) */
void k_freeze(bool on)
{
    if (on) {
        lock();
    } else {
        unlock();
    }
}

bool k_running(const kservice_t *s)
{
    return s->running;
}

/* Ferma i servizi inattivi da piu' del loro linger */
static void tick_job(void *data)
{
    (void) data;
    const int64_t now = esp_timer_get_time();
    lock();
    for (kservice_t *s = s_list; s; s = s->next) {
        if (s->running && s->users == 0 && !(s->wanted && s->wanted()) &&
            now - s->idle_since > (int64_t) s->linger_ms * 1000) {
            const unsigned before = free_kb();
            s->stop();
            s->running = false;
            ESP_LOGI(TAG, "%s spento: RAM libera %u -> %u KB", s->name, before, free_kb());
        }
    }
    unlock();
}

/* pressione di memoria (nk_pressure_register): i servizi senza utenti si spengono subito, senza
   aspettare il loro linger (la radio un minuto, l'audio qualche secondo) */
static void k_pressure(size_t need)
{
    (void) need;
    lock();
    for (kservice_t *s = s_list; s; s = s->next) {
        if (s->running && s->users == 0 && !(s->wanted && s->wanted())) {
            const unsigned before = free_kb();
            s->stop();
            s->running = false;
            ESP_LOGI(TAG, "%s spento per fare posto: RAM libera %u -> %u KB", s->name, before, free_kb());
        }
    }
    unlock();
}

static void tick_cb(void *arg)
{
    (void) arg;
    rl_async(QOS_UTILITY, tick_job, NULL, 0);
}

/* ---------------------------------------------------------------- profili */

#define HO_MAGIC 0x4b48414eu         /* "NAHK" */
typedef struct {
    uint32_t magic;
    uint32_t len;
    uint8_t data[K_HANDOVER_MAX];
} handover_t;
static RTC_NOINIT_ATTR handover_t s_rtc_ho;     /* sopravvive al riavvio software */
static handover_t s_ho;                         /* la copia letta all'avvio */

k_profile_t k_profile(void)
{
    return NUCLEO_NET ? K_RETE : K_GRAFICA;
}

static const esp_partition_t *profile_partition(k_profile_t p)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                    p == K_RETE ? ESP_PARTITION_SUBTYPE_APP_OTA_1 : ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
}

bool k_profile_available(k_profile_t p)
{
    const esp_partition_t *part = profile_partition(p);
    esp_app_desc_t d;
    const esp_err_t e = part ? esp_ota_get_partition_description(part, &d) : ESP_ERR_NOT_FOUND;
    if (e != ESP_OK) {
        rl_log("kernel: profilo %s non nella flash (%s)", p == K_RETE ? "Rete" : "Grafica", esp_err_to_name(e));
    }
    return e == ESP_OK;
}

bool k_switch(k_profile_t p, const void *state, size_t n)
{
    const esp_partition_t *part = profile_partition(p);
    if (!part || p == k_profile() || n > K_HANDOVER_MAX) {
        return false;
    }
#if NUCLEO_BOARD_ILI9341
    lcd_wait_idle();                /* nessuna striscia a meta' sul bus */
#endif
    const int64_t t0 = esp_timer_get_time();
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        ESP_LOGE(TAG, "profilo %s non avviabile", p == K_RETE ? "Rete" : "Grafica");
        return false;
    }
    ESP_LOGI(TAG, "profilo %s: riavvio caldo (partizione scelta in %lld ms)", p == K_RETE ? "Rete" : "Grafica",
             (long long) ((esp_timer_get_time() - t0) / 1000));
    memcpy(s_rtc_ho.data, state, n);
    s_rtc_ho.len = n;
    s_rtc_ho.magic = HO_MAGIC;
#if NUCLEO_BOARD_ILI9341
    lcd_warm_handover();
#endif
    /* la microSD ferma: nessun parcheggio ne' controllo della scheda a meta' durante il riavvio */
    storage_hold(true);
    swap_hold(true);
    esp_restart();
    return false;
}

size_t k_handover(void *state, size_t n)
{
    const size_t k = s_ho.magic == HO_MAGIC ? (s_ho.len < n ? s_ho.len : n) : 0;
    memcpy(state, s_ho.data, k);
    return k;
}

void k_init(void)
{
    /* lo stato consegnato vale solo dopo un riavvio software, e una volta sola */
    if (s_rtc_ho.magic == HO_MAGIC && s_rtc_ho.len <= K_HANDOVER_MAX && esp_reset_reason() == ESP_RST_SW) {
        s_ho = s_rtc_ho;
        ESP_LOGI(TAG, "profilo %s, avviato a caldo", k_profile() == K_RETE ? "Rete" : "Grafica");
    }
    s_rtc_ho.magic = 0;
    s_mx = xSemaphoreCreateRecursiveMutex();
    const esp_timer_create_args_t ta = { .callback = tick_cb, .dispatch_method = ESP_TIMER_TASK, .name = "kernel" };
    esp_timer_handle_t t;
    esp_timer_create(&ta, &t);
    esp_timer_start_periodic(t, 500000);
    nk_pressure_register(k_pressure);
}
