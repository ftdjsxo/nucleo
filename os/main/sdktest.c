/*
 * Nucleo - prova dell'SDK sulla scheda vera (-D NUCLEO_SDK_TEST=1, tools/esp32.sh sdktest)
 *
 * Senza toccare lo schermo: dopo l'avvio apre da sola le app .par come farebbe File (Text con un .txt,
 * Photos con un .jpg, Video con un .mp4), poi riapre Text e Video per vedere i processi andare nello
 * swap e tornare. Il resto lo dicono i log del sistema (par:, nm:, nucleo:); alla fine "sdk: fine".
 */
#if defined(NUCLEO_SDK_TEST)
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "apps.h"
#include "lock.h"
#include "nk.h"
#include "media.h"
#include "runloop.h"

static const char *TAG = "sdk";

extern const app_t app_spotify, app_terminal, app_music;

__attribute__((unused)) static char s_txt[128], s_jpg[128], s_mp4[128];
static int s_step;

__attribute__((unused)) static bool find(const char *dir, const char *ext, char *out, size_t n)
{
    DIR *d = opendir(dir);
    if (!d) {
        return false;
    }
    bool ok = false;
    struct dirent *e;
    while (!ok && (e = readdir(d))) {
        const char *dot = strrchr(e->d_name, '.');
        if (e->d_name[0] != '.' && dot && !strcasecmp(dot + 1, ext) && strlen(dir) + strlen(e->d_name) + 2 <= n) {
            strcpy(out, dir);
            strcat(out, "/");
            strcat(out, e->d_name);
            ok = true;
        }
    }
    closedir(d);
    return ok;
}

static void ram(const char *when)
{
    ESP_LOGI(TAG, "%s: RAM libera %u KB, blocco %u KB | IRAM libera %u, blocco %u", when,
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
             (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
}

__attribute__((unused)) static void launch(const char *app, const char *file)
{
    char par[48];
    snprintf(par, sizeof(par), "/sd/apps/%s.par", app);
    const bool ok = nk_launch(par, file[0] ? file : NULL);
    /* i nomi dei file della scheda restano fuori dal log: basta il tipo */
    ESP_LOGI(TAG, "%s %s: %s", app, file[0] ? strrchr(file, '.') : "(dalla home)", ok ? "aperta" : "NON APERTA");
    if (ok) {
        ui_switch_app(&app_par);
    }
}

__attribute__((unused)) static void make_room_job(void *data)
{
    (void) data;
    nk_make_room(200 * 1024);           /* tutto quello che puo' andare nello swap ci va */
    ram("dopo aver messo tutto nello swap");
    ESP_LOGI(TAG, "fine");
}

/*
 * Il giro di Spotify: lettore (con la copertina), lista delle playlist (lettura in TLS, miniature),
 * di nuovo il lettore; la RAM a ogni passo.
 */
extern void spotapp_test_list(bool on);
extern void spotapp_test_scroll(float vel);

/*
 * La rete delle app sulla scheda: con Claude davanti (la sua zona in RAM), una richiesta HTTPS vera
 * all'API con una chiave finta e un corpo da 12 KB a pezzi (come una conversazione lunga): risponde 401
 * dopo la stretta di mano TLS e il corpo intero. Si misura la RAM piu' bassa durante la richiesta.
 */
#define NET_BODY (12 * 1024)
static size_t s_body_off;
static uint32_t s_min_free = UINT32_MAX;
static int64_t s_net_t0;

static size_t net_body(NFHTTPRequest *r, char *buf, size_t cap, void *ctx)
{
    static const char HEAD[] = "{\"model\":\"claude-haiku-5-5\",\"max_tokens\":16,\"messages\":[{\"role\":\"user\",\"content\":\"";
    static const char TAIL[] = "\"}]}";
    const size_t hl = sizeof(HEAD) - 1, tl = sizeof(TAIL) - 1;
    size_t k = 0;
    while (k < cap && s_body_off < NET_BODY) {
        const size_t o = s_body_off;
        buf[k++] = o < hl ? HEAD[o] : o >= NET_BODY - tl ? TAIL[o - (NET_BODY - tl)] : 'a' + (char) (o % 26);
        s_body_off++;
    }
    const uint32_t f = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    s_min_free = f < s_min_free ? f : s_min_free;
    return k;
}

static void net_data(NFHTTPRequest *r, const char *b, size_t n, void *ctx)
{
    const uint32_t f = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    s_min_free = f < s_min_free ? f : s_min_free;
}

static void net_end(NFHTTPRequest *r, int status, const char *error, void *ctx)
{
    ESP_LOGI(TAG, "rete delle app: HTTPS a api.anthropic.com, corpo %d KB: HTTP %d%s%s in %lld ms; RAM piu' bassa %u KB",
             NET_BODY / 1024, status, error ? ", errore " : "", error ? error : "",
             (long long) ((esp_timer_get_time() - s_net_t0) / 1000), (unsigned) (s_min_free / 1024));
    NFRelease(r);
}

static void net_test(void)
{
    static const NFHTTPHandler H = { net_body, NULL, net_data, net_end };
    NFHTTPRequest *r = NFHTTPRequestCreate("POST", "https://api.anthropic.com/v1/messages");
    if (!r) {
        ESP_LOGW(TAG, "rete delle app: niente richiesta");
        return;
    }
    NFHTTPRequestSetHeader(r, "x-api-key", "sk-ant-nucleo-test-invalid");
    NFHTTPRequestSetHeader(r, "anthropic-version", "2026-10-21");
    NFHTTPRequestSetHeader(r, "content-type", "application/json");
    NFHTTPRequestSetBodyLength(r, NET_BODY);
    s_body_off = 0;
    s_min_free = UINT32_MAX;
    s_net_t0 = esp_timer_get_time();
    if (!NFHTTPRequestStart(r, &H, NULL)) {
        ESP_LOGW(TAG, "rete delle app: la richiesta non parte");
        NFRelease(r);
    }
}

static void step(void *ctx)
{
    (void) ctx;
    uint32_t next = 0;
    ui_keep_awake();                    /* la prova non tocca lo schermo: niente blocco automatico */
    switch (s_step++) {
    case 0:
        lock_skip();
        ram("avvio");
        ESP_LOGI(TAG, "Spotify: aperta");
        ui_switch_app(&app_spotify);
        next = 15000;
        break;
    case 1:
        ram("lettore");
        ESP_LOGI(TAG, "Spotify: lista delle playlist");
        spotapp_test_list(true);
        next = 15000;
        break;
    case 2:
    case 3:
    case 4:
    case 5:
        /* giu' fino in fondo a colpi di dito: tutte le miniature passano dalla rete alla scheda */
        ram("lista");
        ESP_LOGI(TAG, "Spotify: lista giu'");
        spotapp_test_scroll(900);
        next = 7000;
        break;
    case 6:
        ESP_LOGI(TAG, "Spotify: lista su");
        spotapp_test_scroll(-5000);
        next = 6000;
        break;
    case 7:
        ram("lista in cima");
        ESP_LOGI(TAG, "Spotify: di nuovo il lettore");
        spotapp_test_list(false);
        next = 8000;
        break;
    case 8:
        ram("lettore di nuovo");
        spotapp_test_list(true);
        next = 8000;
        break;
    case 9:
        ram("lista di nuovo");
        ui_go_home();
        next = 3000;
        break;
    case 10:
        ram("Spotify chiusa");
        launch("Claude", "");
        next = 6000;
        break;
    case 11:
        ram("Claude aperta");
        net_test();
        next = 25000;
        break;
    case 12:
        ui_go_home();
        next = 3000;
        break;
    default:
        ram("Claude chiusa");
        ESP_LOGI(TAG, "fine");
        return;
    }
    NFMainThread.dispatchAfter(next, step, NULL);
}

void sdk_test_start(void)
{
    NFMainThread.dispatchAfter(1500, step, NULL);
}
#endif
