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
#include "apps.h"
#include "lock.h"
#include "nk.h"
#include "media.h"
#include "runloop.h"

static const char *TAG = "sdk";

extern const app_t app_spotify, app_terminal, app_music;

static char s_txt[128], s_jpg[128], s_mp4[128];
static int s_step;

static bool find(const char *dir, const char *ext, char *out, size_t n)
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

static void launch(const char *app, const char *file)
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

static void make_room_job(void *data)
{
    (void) data;
    nk_make_room(200 * 1024);           /* tutto quello che puo' andare nello swap ci va */
    ram("dopo aver messo tutto nello swap");
    ESP_LOGI(TAG, "fine");
}

/*
 * Il giro: Spotify (con la copertina), Video, Photos, Musica, di nuovo Spotify; dopo ogni chiusura la
 * RAM, alla fine tutto nello swap: quello che manca rispetto all'avvio non e' stato reso.
 */
static void step(void *ctx)
{
    (void) ctx;
    uint32_t next = 0;
    ui_keep_awake();                    /* la prova non tocca lo schermo: niente blocco automatico */
    switch (s_step++) {
    case 0:
        lock_skip();
        if (!find("/sd/documents", "txt", s_txt, sizeof(s_txt))) {
            find("/sd", "txt", s_txt, sizeof(s_txt));
        }
        if (!find("/sd/photos", "jpg", s_jpg, sizeof(s_jpg))) {
            find("/sd", "jpg", s_jpg, sizeof(s_jpg));
        }
        if (!find("/sd/video", "mp4", s_mp4, sizeof(s_mp4))) {
            find("/sd", "mp4", s_mp4, sizeof(s_mp4));
        }
        ram("avvio");
        ESP_LOGI(TAG, "Spotify: aperta");
        ui_switch_app(&app_spotify);
        next = 15000;
        break;
    case 1:
    case 3:
    case 5:
    case 7:
    case 9:
        ram("app aperta");
        ui_go_home();
        next = 3000;
        break;
    case 2:
        ram("Spotify chiusa");
        launch("Video", s_mp4);
        next = 10000;
        break;
    case 4:
        ram("Video chiusa");
        launch("Photos", s_jpg);
        next = 6000;
        break;
    case 6:
        ram("Photos chiusa");
        ESP_LOGI(TAG, "Musica: aperta, primo brano");
        ui_switch_app(&app_music);
        media_play_track(0);
        next = 8000;
        break;
    case 8:
        media_stop();
        ram("Musica chiusa e ferma");
        ESP_LOGI(TAG, "Spotify: di nuovo");
        ui_switch_app(&app_spotify);
        next = 15000;
        break;
    default:
        ram("Spotify chiusa di nuovo");
        rl_async(QOS_UTILITY, make_room_job, NULL, 0);
        return;
    }
    NFMainThread.dispatchAfter(next, step, NULL);
}

void sdk_test_start(void)
{
    NFMainThread.dispatchAfter(1500, step, NULL);
}
#endif
