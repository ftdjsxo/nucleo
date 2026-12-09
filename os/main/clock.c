/*
 * Nucleo - orologio di sistema (vedi clock.h)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "runloop.h"
#include "clock.h"

static const char *TAG = "clock";

#define VALID_AFTER 1600000000LL        /* settembre 2020: prima di cosi' l'ora non e' mai stata impostata */
#define TZ_ROME     "CET-1CEST,M3.5.0,M10.5.0/3"
#define SAVE_EVERY  (10 * 60 * 1000000LL)

static int64_t s_saved_at;              /* esp_timer dell'ultimo salvataggio */
static bool s_fallback;                 /* l'ora viene da NVS o dalla compilazione, non dall'RTC */

static int64_t now_epoch(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

static void set_epoch(int64_t sec)
{
    const struct timeval tv = { .tv_sec = (time_t) sec };
    settimeofday(&tv, NULL);
}

static void save_job(void *arg)
{
    (void) arg;
    nvs_handle_t h;
    const int64_t t = now_epoch();
    if (t < VALID_AFTER || nvs_open("nucleo", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i64(h, "clock", t);
    nvs_commit(h);
    nvs_close(h);
}

static void save_soon(void)
{
    s_saved_at = esp_timer_get_time();
    rl_async(QOS_UTILITY, save_job, NULL, 0);
}

/* la data della compilazione alle 09:41 */
static int64_t build_epoch(void)
{
    static const char *MON = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char m[4] = { 0 };
    int d = 1, y = 2026;
    sscanf(__DATE__, "%3s %d %d", m, &d, &y);
    const char *p = strstr(MON, m);
    struct tm tm = { .tm_year = y - 1900, .tm_mon = p ? (int) (p - MON) / 3 : 0, .tm_mday = d, .tm_hour = 9,
                     .tm_min = 41, .tm_isdst = -1 };
    return mktime(&tm);
}

void clock_init(void)
{
    setenv("TZ", TZ_ROME, 1);
    tzset();
    s_saved_at = esp_timer_get_time();
    if (now_epoch() >= VALID_AFTER) {
        return;                         /* riavvio a caldo: l'RTC ha continuato a contare */
    }
    int64_t t = build_epoch();
    nvs_handle_t h;
    if (nvs_open("nucleo", NVS_READONLY, &h) == ESP_OK) {
        int64_t saved = 0;
        if (nvs_get_i64(h, "clock", &saved) == ESP_OK && saved > t) {
            t = saved;                  /* l'ultima ora conosciuta: meglio della compilazione */
        }
        nvs_close(h);
    }
    set_epoch(t);
    s_fallback = true;
    ESP_LOGI(TAG, "ora non impostata: si riparte da %lld", (long long) t);
}

void clock_now(struct tm *out)
{
    const time_t t = time(NULL);
    localtime_r(&t, out);
}

void clock_set_local(int year, int month, int day, int hour, int minute)
{
    struct tm tm = { .tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day, .tm_hour = hour, .tm_min = minute,
                     .tm_isdst = -1 };
    const time_t t = mktime(&tm);
    if (t <= 0) {
        return;
    }
    set_epoch(t);
    s_fallback = false;
    /* in NVS tre secondi dopo l'ultima modifica: girando le rotelle si scrive una volta sola */
    s_saved_at = esp_timer_get_time() - SAVE_EVERY + 3000000;
    ESP_LOGI(TAG, "ora impostata: %04d-%02d-%02d %02d:%02d", year, month, day, hour, minute);
}

void clock_tick(void)
{
    if (esp_timer_get_time() - s_saved_at > SAVE_EVERY) {
        save_soon();
    }
}

int64_t clock_epoch_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t) tv.tv_sec * 1000000 + tv.tv_usec;
}

void clock_restore(int64_t epoch_us)
{
    /* dopo il cambio di profilo: se l'RTC non ha tenuto l'ora (emulatore), quella di prima piu' l'avvio */
    if (!s_fallback || epoch_us / 1000000 < VALID_AFTER) {
        return;
    }
    s_fallback = false;
    const int64_t t = epoch_us + esp_timer_get_time();
    const struct timeval tv = { .tv_sec = (time_t) (t / 1000000), .tv_usec = (suseconds_t) (t % 1000000) };
    settimeofday(&tv, NULL);
}
