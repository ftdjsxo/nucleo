/*
 * Nucleo - pagina Wi-Fi delle impostazioni (ESP32, versione leggera)
 *
 * La disegna e la tocca la shell (ui.c) come la pagina Sync dell'S3: stessa interfaccia, syncui.h.
 * Vive nel profilo Rete (kernel.h): dal profilo Grafica la riga Wi-Fi fa il cambio e la riapre.
 * Due schermate: l'elenco (la rete salvata col suo stato, poi quelle trovate) e la password, con la
 * tastiera sullo schermo. Mentre la pagina e' aperta il Wi-Fi resta acceso (wifi_use).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "motion.h"
#include "font.h"
#include "gfx.h"
#include "apps.h"
#include "syncui.h"
#include "kernel.h"
#include "kbd.h"
#include "lcd.h"
#include "nucleo_cfg.h"
#if NUCLEO_NET
#include "wifi.h"
#endif

#define W LCD_W
#define H LCD_H
#define M 8
#define LIST_Y  150.0f              /* prima riga delle reti trovate */
#define ROW_H   34.0f

#if NUCLEO_NET

static struct {
    float back_w;
    spring_t back_s;
    int pressing;                   /* 0 niente, 1 indietro, 2 riga, 3 dimentica, 4 mostra */
    bool password;                  /* schermata della password */
    bool show;                      /* password in chiaro */
    char ssid[33];
    kbd_t kbd;
    wifi_info_t info;
    float now, last_scan;
    float scroll, drag_y0, drag_s0;
    bool dragging;
    int row;                        /* riga premuta */
} Y;

void syncui_enter(void)
{
    memset(&Y, 0, sizeof(Y));
    spring_init(&Y.back_s, 1, 0.38f, 0.58f);
    Y.row = -1;
    wifi_use(true);
    wifi_scan();
}

void syncui_leave(void)
{
    memset(Y.kbd.text, 0, sizeof(Y.kbd.text));
    wifi_use(false);
}

bool syncui_running(char *ip, int n)
{
    wifi_info_t i;
    wifi_info(&i);
    if (n > 0) {
        snprintf(ip, n, "%s", i.state == WIFI_CONNECTED ? i.ip : "");
    }
    return i.state == WIFI_CONNECTING || i.state == WIFI_CONNECTED;
}

bool syncui_keyboard(void)
{
    return Y.password;
}

void syncui_frame(float now, float dt)
{
    Y.now = now;
    spring_step(&Y.back_s, dt);
    wifi_info(&Y.info);
    if (Y.password) {
        kbd_frame(&Y.kbd, now, dt);
    } else if (now - Y.last_scan > 10 && !Y.info.scanning) {
        Y.last_scan = now;          /* l'elenco si rinnova da solo mentre lo guardi */
        wifi_scan();
    }
}

static const char *state_text(const wifi_info_t *i, char *b, size_t n)
{
    switch (i->state) {
    case WIFI_CONNECTED:
        snprintf(b, n, "CONNECTED  %s", i->ip);
        break;
    case WIFI_CONNECTING:
        snprintf(b, n, "CONNECTING");
        break;
    case WIFI_FAILED:
        snprintf(b, n, "%s", i->error[0] ? i->error : "CAN'T CONNECT");
        break;
    case WIFI_OFF:
        snprintf(b, n, "STARTING");
        break;
    default:
        snprintf(b, n, "NOT CONNECTED");
        break;
    }
    return b;
}

/* tacche del segnale: quattro punti che crescono */
static void draw_signal(float x, float y, int rssi, uint16_t c)
{
    const int bars = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
    for (int k = 0; k < 4; k++) {
        gfx_rect(x + k * 5, y - 3 - k * 3, 3, 4 + k * 3, 1, k < bars ? c : C_TEXT3, 1);
    }
}

static void draw_lock(float x, float y, uint16_t c)
{
    gfx_rect(x, y - 5, 8, 6, 1.5f, c, 1);
    gfx_rect(x + 1.5f, y - 10, 5, 6, 2.5f, c, 1);
    gfx_rect(x + 3, y - 8, 2, 3, 1, C_TILE, 1);
}

static void draw_list(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    char b[48];
    /* la rete salvata */
    gfx_rect(ox + M, oy + 72, W - 2 * M, 58, 14, C_TILE, 1);
    if (Y.info.ssid[0]) {
        char name[33];
        snprintf(name, sizeof(name), "%s", Y.info.ssid);
        ui_fit(name, sizeof(name), &font_body, 0, W - 2 * M - 90);
        gfx_text(ox + M + 14, oy + 96, &font_body, name, C_TEXT, 1, ALIGN_LEFT, 0);
        const bool bad = Y.info.state == WIFI_FAILED;
        gfx_text(ox + M + 14, oy + 116, &font_label, state_text(&Y.info, b, sizeof(b)),
                 bad ? HEX(0xFF4433) : Y.info.state == WIFI_CONNECTED ? acc : C_TEXT2, 1, ALIGN_LEFT, 0.8f);
        gfx_rect(ox + W - M - 72, oy + 87, 60, 26, 13, Y.pressing == 3 ? acc : C_TILE2, 1);
        gfx_text(ox + W - M - 42, oy + 104, &font_label, "FORGET", C_TEXT, 1, ALIGN_CENTER, 0.6f);
    } else {
        gfx_text(ox + M + 14, oy + 96, &font_body, "No network", C_TEXT, 1, ALIGN_LEFT, 0);
        gfx_text(ox + M + 14, oy + 116, &font_label, "CHOOSE ONE BELOW", C_TEXT2, 1, ALIGN_LEFT, 0.8f);
    }
    /* le reti trovate */
    gfx_text(ox + M + 6, oy + LIST_Y - 8, &font_label, Y.info.scanning && !Y.info.nap ? "SEARCHING" : "NETWORKS",
             C_TEXT2, 1, ALIGN_LEFT, 1.2f);
    gfx_clip(ox, oy + LIST_Y, ox + W, oy + H);
    for (int i = 0; i < Y.info.nap; i++) {
        const wifi_ap_t *a = &Y.info.ap[i];
        const float y = oy + LIST_Y + 4 + i * ROW_H - Y.scroll;
        if (y + ROW_H < oy + LIST_Y || y > oy + H) {
            continue;
        }
        const bool cur = !strcmp(a->ssid, Y.info.ssid);
        gfx_rect(ox + M, y, W - 2 * M, ROW_H - 4, 10, i == Y.row ? C_TILE2 : C_TILE, 1);
        char name[33];
        snprintf(name, sizeof(name), "%s", a->ssid);
        ui_fit(name, sizeof(name), &font_body, 0, W - 2 * M - (a->saved ? 104 : 64));
        gfx_text(ox + M + 12, y + 20, &font_body, name, cur ? acc : C_TEXT, 1, ALIGN_LEFT, 0);
        if (a->saved) {
            /* nel portachiavi: un tocco e ci si collega, senza password */
            gfx_text(ox + W - M - 56, y + 20, &font_label, "SAVED", C_TEXT2, 1, ALIGN_RIGHT, 0.6f);
        }
        if (a->secure) {
            draw_lock(ox + W - M - 46, y + 20, C_TEXT2);
        }
        draw_signal(ox + W - M - 30, y + 21, a->rssi, C_TEXT);
    }
    gfx_noclip();
}

static void draw_password(float ox, float oy)
{
    char name[33];
    snprintf(name, sizeof(name), "%s", Y.ssid);
    ui_fit(name, sizeof(name), &font_body, 0, W - 2 * M - 12);
    gfx_text(ox + M + 6, oy + 84, &font_label, "PASSWORD FOR", C_TEXT2, 1, ALIGN_LEFT, 1.2f);
    gfx_text(ox + M + 6, oy + 104, &font_body, name, C_TEXT, 1, ALIGN_LEFT, 0);
    /* il campo: punti o testo in chiaro, con il cursore che lampeggia */
    gfx_rect(ox + M, oy + 114, W - 2 * M, 30, 10, C_TILE, 1);
    char shown[KBD_MAX + 2];
    if (Y.show) {
        snprintf(shown, sizeof(shown), "%s", Y.kbd.text);
    } else {
        int k = 0;
        for (; k < Y.kbd.len; k++) {
            shown[k] = '*';
        }
        shown[k] = 0;
    }
    /* se non ci sta si vede la fine, dove si scrive */
    const char *p = shown;
    while (*p && gfx_text_width(&font_body, p, 0) > W - 2 * M - 70) {
        p++;
    }
    const float tw = gfx_text(ox + M + 10, oy + 135, &font_body, p, C_TEXT, 1, ALIGN_LEFT, 0);
    if (fmodf(Y.now, 1.0f) < 0.6f) {
        gfx_rect(ox + M + 11 + tw, oy + 121, 2, 17, 1, ui_accent(), 1);
    }
    gfx_rect(ox + W - M - 50, oy + 118, 44, 22, 11, Y.pressing == 4 || Y.show ? C_TILE2 : C_DARK, 1);
    gfx_text(ox + W - M - 28, oy + 133, &font_label, Y.show ? "HIDE" : "SHOW", C_TEXT2, 1, ALIGN_CENTER, 0.6f);
    kbd_draw(&Y.kbd, ox, oy);
}

void syncui_draw(float ox, float oy)
{
    Y.back_w = ui_draw_back(ox + M, oy + 30, Y.password ? "NETWORKS" : "SETTINGS", Y.back_s.x, 1);
    gfx_dottext(ox + W - M - 4, oy + 37, 2.0f, 1.6f, "WI-FI", C_TEXT2, 1, 0, ALIGN_RIGHT, 1);
    if (Y.password) {
        draw_password(ox, oy);
    } else {
        draw_list(ox, oy);
    }
}

static void choose(int i)
{
    const wifi_ap_t *a = &Y.info.ap[i];
    if (a->saved) {
        wifi_join(a->ssid, NULL);   /* gia' nel portachiavi: la sua password */
        return;
    }
    if (!a->secure) {
        wifi_join(a->ssid, "");     /* rete aperta: niente password */
        return;
    }
    snprintf(Y.ssid, sizeof(Y.ssid), "%s", a->ssid);
    kbd_open(&Y.kbd, "", 63);
    Y.show = false;
    Y.password = true;
}

int syncui_touch(int phase, float x, float y)
{
    const bool on_back = y > 24 && y < 30 + 28 + 8 && x < M + Y.back_w + 10;
    if (phase == 0) {
        Y.pressing = on_back ? 1 : 0;
        if (on_back) {
            spring_params(&Y.back_s, 0.2f, 1.0f);
            spring_to(&Y.back_s, 0.92f);
        } else if (Y.password) {
            if (y > 114 && y < 144 && x > W - M - 56) {
                Y.pressing = 4;
            } else {
                kbd_touch(&Y.kbd, 0, x, y);
            }
        } else if (Y.info.ssid[0] && y > 84 && y < 116 && x > W - M - 76) {
            Y.pressing = 3;
        } else if (y >= LIST_Y) {
            Y.dragging = false;
            Y.drag_y0 = y;
            Y.drag_s0 = Y.scroll;
            const int i = (int) floorf((y - LIST_Y - 4 + Y.scroll) / ROW_H);
            Y.row = i >= 0 && i < Y.info.nap ? i : -1;
        }
        return 0;
    }
    if (phase == 1) {
        if (Y.pressing == 1 && !on_back) {
            Y.pressing = 0;
            spring_params(&Y.back_s, 0.38f, 0.58f);
            spring_to(&Y.back_s, 1);
        } else if (Y.password && !Y.pressing) {
            kbd_touch(&Y.kbd, 1, x, y);
        } else if (!Y.password && y >= LIST_Y - 20 && (Y.row >= 0 || Y.dragging)) {
            /* trascinare scorre la lista e annulla il tocco sulla riga */
            if (fabsf(y - Y.drag_y0) > 6) {
                Y.dragging = true;
                Y.row = -1;
            }
            if (Y.dragging) {
                const float max = fmaxf(0, Y.info.nap * ROW_H + 8 - (H - LIST_Y));
                Y.scroll = fminf(fmaxf(Y.drag_s0 - (y - Y.drag_y0), 0), max);
            }
        }
        return 0;
    }
    /* sollevato */
    const int was = Y.pressing;
    Y.pressing = 0;
    if (was == 1) {
        spring_params(&Y.back_s, 0.38f, 0.58f);
        spring_to(&Y.back_s, 1);
        if (on_back) {
            if (Y.password) {
                Y.password = false;     /* dalla password si torna all'elenco */
                memset(Y.kbd.text, 0, sizeof(Y.kbd.text));
                return 0;
            }
            return 1;
        }
        return 0;
    }
    if (Y.password) {
        if (was == 4) {
            Y.show = !Y.show;
        } else if (kbd_touch(&Y.kbd, 2, x, y) == KBD_DONE && Y.kbd.len > 0) {
            wifi_join(Y.ssid, Y.kbd.text);
            memset(Y.kbd.text, 0, sizeof(Y.kbd.text));
            Y.password = false;
        }
        return 0;
    }
    if (was == 3) {
        wifi_forget();
        return 0;
    }
    if (Y.row >= 0 && !Y.dragging) {
        choose(Y.row);
    }
    Y.row = -1;
    Y.dragging = false;
    return 0;
}

#else   /* profilo Grafica: la pagina si apre solo nel profilo Rete (ui.c fa il cambio) */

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
