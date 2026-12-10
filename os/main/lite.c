/*
 * Nucleo - versione leggera (schede senza PSRAM, per ora l'ESP32 WROOM-32 con l'ILI9341)
 *
 * Niente rete, Sync, Spotify, Video e Photos. Qui restano le impostazioni salvate in NVS
 * (cfg_get/cfg_put, che nella versione completa stanno in net.c) e una pagina Sync vuota: la
 * riga non compare nelle impostazioni, ma la shell resta la stessa.
 */
#include <string.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "nucleo_cfg.h"
#include "net.h"
#include "syncui.h"

static void nvs_ready(void)
{
    static bool done;
    if (done) {
        return;
    }
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    done = e == ESP_OK;
}

bool cfg_get(const char *key, char *out, size_t n)
{
    nvs_ready();
    nvs_handle_t h;
    out[0] = 0;
    if (nvs_open("nucleo", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = n;
    const bool ok = nvs_get_str(h, key, out, &len) == ESP_OK;
    nvs_close(h);
    if (!ok) {
        out[0] = 0;
    }
    return ok;
}

bool cfg_put(const char *key, const char *val)
{
    nvs_ready();
    nvs_handle_t h;
    if (nvs_open("nucleo", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    /* uguale a quello salvato: niente scrittura. Scrivere nella flash spegne la cache di tutti e due i
       core per millisecondi (decine, se si cancella un settore) e la UI salta i frame */
    char cur[96];
    size_t cl = sizeof(cur);
    const esp_err_t ge = nvs_get_str(h, key, cur, &cl);
    if ((val && val[0] && ge == ESP_OK && !strcmp(cur, val)) || ((!val || !val[0]) && ge == ESP_ERR_NVS_NOT_FOUND)) {
        nvs_close(h);
        return true;
    }
    bool ok = (val && val[0] ? nvs_set_str(h, key, val) : nvs_erase_key(h, key)) == ESP_OK;
    if (val && !val[0]) {
        ok = true;              /* cancellare una chiave che non c'e' va bene */
    }
    ok = nvs_commit(h) == ESP_OK && ok;
    nvs_close(h);
    return ok;
}

#if !NUCLEO_BOARD_ILI9341
/* sull'ESP32 la pagina e' quella del Wi-Fi (wifiui.c) */
bool syncui_keyboard(void)
{
    return false;
}

void syncui_enter(void)
{
}

void syncui_leave(void)
{
}

bool syncui_running(char *ip, int n)
{
    if (n > 0) {
        ip[0] = 0;
    }
    return false;
}

void syncui_frame(float now, float dt)
{
    (void) now;
    (void) dt;
}

void syncui_draw(float ox, float oy)
{
    (void) ox;
    (void) oy;
}

int syncui_touch(int phase, float x, float y)
{
    (void) phase;
    (void) x;
    (void) y;
    return 1;
}
#endif
