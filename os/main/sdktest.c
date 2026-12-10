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

static const char *TAG = "sdk";

extern const app_t app_spotify, app_terminal;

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
    ESP_LOGI(TAG, "%s: RAM libera %u KB, blocco %u KB", when,
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
             (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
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
        ram("prima delle app");
        launch("Text", s_txt);
        next = 6000;
        break;
    case 1:
    case 3:
    case 5:
    case 7:
        ram("app aperta");
        ui_go_home();
        next = 2500;
        break;
    case 2:
        launch("Photos", s_jpg);
        next = 6000;
        break;
    case 4:
        launch("Video", s_mp4);
        next = 16000;
        break;
    case 6:
        launch("Text", s_txt);          /* Video in background: si ferma e va nello swap se serve */
        next = 5000;
        break;
    case 8:
        launch("Video", "");            /* torna dallo swap dov'era */
        next = 10000;
        break;
    case 9:
    case 11:
        ram("app aperta");
        ui_go_home();
        next = 3000;
        break;
    case 10:
        /* app di sistema con la rete, dopo le .par: devono trovare posto (swap) e la radio */
        ram("prima di Spotify");
        ESP_LOGI(TAG, "Spotify: aperta");
        ui_switch_app(&app_spotify);
        next = 12000;
        break;
    case 12:
        ram("prima del Terminale");
        ESP_LOGI(TAG, "Terminale: aperto");
        ui_switch_app(&app_terminal);
        next = 10000;
        break;
    default:
        ui_go_home();
        ram("fine");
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
