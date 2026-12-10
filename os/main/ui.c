/*
 * Nucleo - interfaccia
 *
 * Shell in modo immediato: ogni frame aggiorna la fisica (molle, scroll,
 * gesti) e descrive la scena al motore grafico, che ridisegna solo cio'
 * che e' cambiato.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "esp_timer.h"
#include "gfx.h"
#include "net.h"
#include "lcd.h"
#include "swap.h"
#include "nk.h"
#include "media.h"

static bool app_ready(int a);
static void app_wait_memory(float now);
static const char *s_wait_msg;
#include "storage.h"
#include "clock.h"
#include "dtpage.h"
#include "kernel.h"
#if NUCLEO_BOARD_ILI9341
#include "wifi.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "motion.h"
#include "ui.h"
#include "fastmath.h"
#include "apps.h"
#include "syncui.h"
#include "lock.h"
#include "board.h"
#include "runloop.h"
#include "audio.h"

/* Nella UI bastano le versioni veloci: niente chiamate di libm nei cicli per punto */
#define sinf(x)  fsin(x)
#define cosf(x)  fcos(x)
#define expf(x)  fexp(x)
#define sqrtf(x) fsqrt(x)

#define W LCD_W
#define H LCD_H

/* ---------------------------------------------------------------- tema */


static const uint16_t ACCENTS[3] = { HEX(0xFF5A1F), HEX(0xE8192C), HEX(0xF4F4F4) };
static const uint32_t ACCENTS_RGB[3] = { 0xFF5A1F, 0xE8192C, 0xF4F4F4 };    /* per la webapp */
static const char *ACCENT_NAMES[3] = { "Orange", "Red", "White" };

static const uint8_t ICON_SETTINGS[7] = { 0x1C, 0x22, 0x49, 0x5D, 0x49, 0x22, 0x1C };
static const uint8_t ICON_TIMER[7]    = { 0x1C, 0x22, 0x49, 0x4D, 0x41, 0x22, 0x1C };
static const uint8_t ICON_SYSTEM[7]   = { 0x2A, 0x7F, 0x22, 0x6B, 0x22, 0x7F, 0x2A };
static const uint8_t ICON_GLYPH[7]    = { 0x08, 0x2A, 0x1C, 0x7F, 0x1C, 0x2A, 0x08 };
static const uint8_t ICON_SUN[7]      = { 0x49, 0x22, 0x1C, 0x5D, 0x1C, 0x22, 0x49 };

enum { APP_SETTINGS, APP_TIMER, APP_SYSTEM, APP_GLYPH, APP_3D, APP_WATER, APP_PIANO, APP_MUSIC, APP_VIDEO, APP_PHOTOS,
       APP_FILES, APP_SPOTIFY, APP_TERMINAL, APP_PAR, APP_COUNT };
/* tre barre: il suono che arriva da lontano (come in spotapp.c, per il tile del profilo Grafica) */
static const uint8_t ICON_SPOTIFY_TILE[7] = { 0x00, 0x7E, 0x00, 0x3C, 0x00, 0x18, 0x00 };
/* ">_" come in termapp.c */
static const uint8_t ICON_TERMINAL_TILE[7] = { 0x00, 0x40, 0x20, 0x10, 0x20, 0x4F, 0x00 };
static const char *APP_NAMES[APP_COUNT] = { "Settings", "Timer", "System", "Glyph", [APP_SPOTIFY] = "Spotify",
                                            [APP_TERMINAL] = "Terminal" };
static const uint8_t *APP_ICONS[APP_COUNT] = { ICON_SETTINGS, ICON_TIMER, ICON_SYSTEM, ICON_GLYPH,
                                               [APP_SPOTIFY] = ICON_SPOTIFY_TILE, [APP_TERMINAL] = ICON_TERMINAL_TILE };
/* App nei loro file, con l'interfaccia di apps.h, e ordine dei tile nella home */
/* (le coordinate dei tocchi di autopilot.c dipendono da quest'ordine: aggiornarle insieme) */
#if NUCLEO_FULL
static const app_t *const EXT[APP_COUNT] = { [APP_PAR] = &app_par, [APP_3D] = &app_3d, [APP_WATER] = &app_water, [APP_PIANO] = &app_piano,
                                             [APP_MUSIC] = &app_music, [APP_VIDEO] = &app_video,
                                             [APP_PHOTOS] = &app_photos, [APP_FILES] = &app_files,
                                             [APP_SPOTIFY] = &app_spotify };
static const uint8_t TILE_APP[] = { APP_3D, APP_WATER, APP_PIANO, APP_PHOTOS, APP_FILES, APP_SPOTIFY,
                                    APP_MUSIC, APP_VIDEO, APP_GLYPH, APP_TIMER, APP_SYSTEM, APP_SETTINGS };
#elif NUCLEO_BOARD_ILI9341
/*
 * ESP32 senza PSRAM: niente Video e Photos. Spotify c'e' nel profilo Rete (kernel.h); nel profilo
 * Grafica il suo tile fa il cambio. In fondo alla lista: le posizioni degli altri tile (e le
 * coordinate del copione del benchmark) restano quelle di prima.
 */
static const app_t *const EXT[APP_COUNT] = { [APP_PAR] = &app_par, [APP_3D] = &app_3d, [APP_WATER] = &app_water, [APP_PIANO] = &app_piano,
                                             [APP_MUSIC] = &app_music, [APP_FILES] = &app_files,
#if NUCLEO_NET
                                             [APP_SPOTIFY] = &app_spotify, [APP_TERMINAL] = &app_terminal,
#endif
};
static const uint8_t TILE_APP[] = { APP_3D, APP_WATER, APP_PIANO, APP_FILES, APP_MUSIC, APP_GLYPH,
                                    APP_TIMER, APP_SYSTEM, APP_SETTINGS, APP_SPOTIFY, APP_TERMINAL };
#else
/* versione leggera (senza PSRAM): niente Video, Photos e Spotify */
static const app_t *const EXT[APP_COUNT] = { [APP_PAR] = &app_par, [APP_3D] = &app_3d, [APP_WATER] = &app_water, [APP_PIANO] = &app_piano,
                                             [APP_MUSIC] = &app_music, [APP_FILES] = &app_files };
static const uint8_t TILE_APP[] = { APP_3D, APP_WATER, APP_PIANO, APP_FILES, APP_MUSIC, APP_GLYPH,
                                    APP_TIMER, APP_SYSTEM, APP_SETTINGS };
#endif
#define N_TILE_APPS ((int) sizeof(TILE_APP))

static const char *app_name(int a)
{
    return EXT[a] ? EXT[a]->name : APP_NAMES[a];
}

static const uint8_t *app_icon(int a)
{
    return EXT[a] ? EXT[a]->icon : APP_ICONS[a];
}

/* A schermo intero: niente barra di stato e sfondo nero */
static bool app_fullscreen(int a)
{
    return a == APP_GLYPH || (a >= 0 && EXT[a] && EXT[a]->fullscreen);
}

/* Da tenere in orizzontale (ruotata a sinistra): il bordo basso e' il lato sinistro del pannello */
static bool app_landscape(int a)
{
    return a >= 0 && EXT[a] && (EXT[a]->is_landscape ? EXT[a]->is_landscape() : EXT[a]->landscape);
}

static inline bool hit(frect_t r, float x, float y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* ---------------------------------------------------------------- stato */

enum {
    G_NONE, G_PENDING, G_HOME_SCROLL, G_CC_DRAG, G_CC_SLIDER, G_APP_DISMISS_UP, G_APP_DISMISS_BACK,
    G_APP, G_APP_SCROLL, G_SWALLOW, G_SLIDER, G_LOCK, G_OVERLAY,
};

/* Tile della home: 0 batteria, 1 core, 2..8 app, 9 uptime */
#define TILE_UPTIME (2 + N_TILE_APPS)
#define TILE_FIXED (TILE_UPTIME + 1)
/* dopo l'uptime i collegamenti alle app .par (par.c): le posizioni dei tile di sistema non cambiano */
#define TILE_COUNT_MAX (TILE_FIXED + NK_LINKS_MAX)
static int tile_count(void)
{
    return TILE_FIXED + nk_links_count();
}

static struct {
    float now, dt;
    float boot_t0;
    perf_t perf;

    /* gesto in corso */
    bool down;
    int g;
    float x0, y0, x, y, t0;
    int press;              /* tile/controllo premuto, -1 nessuno */
    vtrack_t vt;
    uint32_t last_seq;

    /* home */
    scroller_t home;
    spring_t tile_scale[TILE_COUNT_MAX];

    /* app */
    int app;                /* app aperta, -1 nessuna */
    int switch_to;          /* app da aprire al posto di quella aperta (dal frame successivo) */
    bool sync_on;           /* pagina Sync aperta nelle impostazioni: rete e server accesi */
    bool dt_on;             /* pagina Data e ora */
    float last_touch;       /* per il blocco automatico */
    float lock_t0;
    bool boot_was_down;
    int standby;            /* 0 acceso, 1 la luce si spegne, 2 pronto per lo standby (main.c) */
    bool woke;
    float woke_t;           /* risveglio: la nuvola riparte poco dopo, a frame regolari */
    spring_t sync_p, dt_p;
    int app_tile;
    spring_t app_p;         /* 0 = nel suo tile, 1 = a schermo intero */
    /* chiusura in due tempi (apps.h, defers_home): il primo swipe dal bordo basso accende la barra */
    float home_armed_until;
    spring_t home_glow;     /* 0..1: la barra accesa */
    bool edge_touch;        /* il tocco in corso e' partito dalla fascia in fondo, ed e' andato all'app */
    spring_t win_dx, win_dy;    /* la scheda presa in mano segue il dito; al rilascio torna a 0 */
    frect_t app_from;

    /* centro di controllo */
    spring_t cc;            /* 0 chiuso, 1 aperto */
    float cc_grab;
    bool toggles[6];
    spring_t toggle_t[6];
    spring_t cc_scale[6];
    float brightness;
    spring_t bright_s;      /* luminosita' animata (tocco sulla barra); durante il drag segue il dito */
    spring_t knob_s;        /* manopola dello slider di Settings: si ingrandisce mentre la si tiene */
    float slider_v0, slider_x0;
    spring_t backlight;

    /* impostazioni */
    int accent;
    spring_t accent_t;
    uint16_t accent_from, accent_to;
    bool hud;
    bool reduce_motion;
    scroller_t settings;
    spring_t sw_t[2];       /* interruttori HUD e movimento ridotto */
    bool light;             /* tema chiaro di sistema (Impostazioni > Light mode, salvato nella flash) */
    spring_t light_t;       /* il suo interruttore */

    /* timer */
    bool sw_running;
    float sw_acc, sw_start;
    float laps[3];
    int nlaps;
    spring_t btn_scale[2];

    /* glyph */
    struct {
        float x, y, t;
    } ripples[8];
    int nripple;
    float last_ripple;
} U;

static uint16_t accent(void)
{
    return gfx_mix(U.accent_from, U.accent_to, U.accent_t.x);
}

static float uptime(void)
{
    return U.now;
}

/* Animazioni piu' brevi e senza rimbalzo con "movimento ridotto" */
static void tune(spring_t *s, float response, float damping)
{
    if (U.reduce_motion) {
        spring_params(s, response * 0.8f, 1.0f);
    } else {
        spring_params(s, response, damping);
    }
}

/* ---------------------------------------------------------------- data e ora */

static int s_build_day, s_build_month, s_build_year, s_build_wday;
static const char *MONTHS = "JANFEBMARAPRMAYJUNJULAUGSEPOCTNOVDEC";
static const char *WDAYS = "SUNMONTUEWEDTHUFRISAT";

static void parse_build_date(void)
{
    char m[4] = { 0 };
    sscanf(__DATE__, "%3s %d %d", m, &s_build_day, &s_build_year);
    for (int i = 0; i < 12; i++) {
        if (!strncmp(m, MONTHS + 3 * i, 3) || !strncasecmp(m, MONTHS + 3 * i, 3)) {
            s_build_month = i + 1;
        }
    }
    /* Zeller (0 = domenica) */
    int y = s_build_year, mo = s_build_month, d = s_build_day;
    if (mo < 3) {
        mo += 12;
        y--;
    }
    const int h = (d + 13 * (mo + 1) / 5 + y + y / 4 - y / 100 + y / 400) % 7;
    s_build_wday = (h + 6) % 7;
}

/* L'ora di sistema (clock.h): impostata in Impostazioni > Data e ora */
static void clock_hm(int *hh, int *mm, int *ss)
{
    struct tm t;
    clock_now(&t);
    *hh = t.tm_hour;
    *mm = t.tm_min;
    *ss = t.tm_sec;
}

static void date_text(char *b, size_t n)
{
    struct tm t;
    clock_now(&t);
    snprintf(b, n, "%.3s  %02d  %.3s", WDAYS + 3 * t.tm_wday, t.tm_mday, MONTHS + 3 * t.tm_mon);
}

/* ---------------------------------------------------------------- layout della home */

#define HOME_TOP    0
#define M           8
#define TW          ((W - 2 * M - GAP) / 2)   /* due colonne: 74 a 172, 108 a 240 */
#define GAP         8

static void swap_text(char *b, size_t n);

static frect_t home_tile_rect(int i)
{
    const float y0 = 116, y1 = y0 + 86;
    if (i < 2) {
        return (frect_t) { M + i * (TW + GAP), y0, TW, 78 };
    }
    /* app e uptime: griglia a due colonne */
    const int k = i - 2;
    return (frect_t) { M + (k % 2) * (TW + GAP), y1 + (k / 2) * 74, TW, 66 };
}

#define HOME_ROWS       ((tile_count() - 2 + 1) / 2)    /* app, uptime e collegamenti, due per riga */
#define HOME_CONTENT_H  (116 + 86 + (HOME_ROWS - 1) * 74 + 66 + 18)

/* Tile sullo schermo, con lo scroll e la scala della pressione */
static frect_t tile_on_screen(int i)
{
    frect_t r = home_tile_rect(i);
    r.y -= U.home.pos;
    const float s = U.tile_scale[i].x;
    const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    r.w *= s;
    r.h *= s;
    r.x = cx - r.w / 2;
    r.y = cy - r.h / 2;
    return r;
}

/* Entrata a cascata all'avvio */
static float boot_k(float delay)
{
    return EASE_OUT(clampf((U.now - U.boot_t0 - delay) / 0.55f, 0, 1));
}

/* ---------------------------------------------------------------- disegno: elementi comuni */

static void draw_battery_glyph(float x, float y, float pct, float alpha)
{
    /* pila 18x9 a punti di contorno: corpo, polo, riempimento */
    gfx_rect(x, y, 18, 9, 3, C_TEXT2, alpha);
    gfx_rect(x + 1.2f, y + 1.2f, 15.6f, 6.6f, 2, C_BG, alpha);
    gfx_rect(x + 2.2f, y + 2.2f, 13.6f * clampf(pct / 100.0f, 0.06f, 1), 4.6f, 1.2f,
             pct < 20 ? ACCENTS[1] : C_TEXT, alpha);
    gfx_rect(x + 18.6f, y + 3, 1.6f, 3, 0.6f, C_TEXT2, alpha);
}

static float battery_pct(void)
{
    /* Curva tipica di una LiPo a riposo */
    static const float v[] = { 3.30f, 3.60f, 3.70f, 3.75f, 3.80f, 3.87f, 3.95f, 4.02f, 4.08f, 4.15f, 4.20f };
    const float bv = board_battery_v();
    if (bv <= v[0]) {
        return 0;
    }
    for (int i = 1; i < 11; i++) {
        if (bv < v[i]) {
            return (i - 1 + (bv - v[i - 1]) / (v[i] - v[i - 1])) * 10.0f;
        }
    }
    return 100;
}

#if NUCLEO_BOARD_ILI9341
/*
 * Wi-Fi al posto del punto: quattro colonne di punti. Collegato: accese secondo il segnale.
 * In collegamento: si accendono una dopo l'altra, nel colore d'accento. Spento o senza rete
 * (e sempre nel profilo Grafica, che la radio non ce l'ha): tutte spente.
 */
static void draw_wifi_glyph(float alpha)
{
    wifi_state_t st = WIFI_OFF;
    int8_t rssi = 0;
#if NUCLEO_NET
    wifi_brief(&st, &rssi);
#endif
    int lit = 0;
    uint16_t on = C_TEXT;
    if (st == WIFI_CONNECTED) {
        lit = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
    } else if (st == WIFI_CONNECTING) {
        lit = 1 + (int) (U.now * 3.0f) % 4;
        on = accent();
    }
    for (int k = 0; k < 4; k++) {
        for (int d = 0; d <= k; d++) {
            gfx_dot(6.5f + k * 3.6f, 17.0f - d * 3.3f, 2.4f, k < lit ? on : C_TEXT3, alpha);
        }
    }
}
#endif

static void draw_status_bar(float alpha, bool opaque)
{
    if (opaque) {
        gfx_rect(0, 0, W, 24, 0, C_BG, 1);
    }
#if NUCLEO_BOARD_ILI9341
    draw_wifi_glyph(alpha);
#else
    gfx_dot(14, 12, 6, accent(), alpha);
#endif
    gfx_text(22, 16, &font_label, "NUCLEO", C_TEXT, alpha, ALIGN_LEFT, 1.4f);
    if (board_battery_v() < 0) {
        gfx_text(W - 12, 16, &font_label, "USB", C_TEXT, alpha, ALIGN_RIGHT, 1.4f);     /* niente batteria */
        return;
    }
    char b[8];
    const float pct = battery_pct();
    snprintf(b, sizeof(b), "%d", (int) lroundf(pct));
    gfx_text(W - 34, 16, &font_label, b, C_TEXT, alpha, ALIGN_RIGHT, 0.6f);
    draw_battery_glyph(W - 30, 7.5f, pct, alpha);
}

static void draw_switch(float x, float y, float t, float alpha)
{
    /* interruttore 40x24: binario che passa al colore d'accento, manopola a molla */
    gfx_rect(x, y, 40, 24, 12, gfx_mix(C_TILE2, accent(), clampf(t, 0, 1)), alpha);
    /* la manopola resta bianca anche nel tema chiaro, con un bordo per staccarla dal binario chiaro */
    const bool light = gfx_get_light();
    gfx_set_light(false);
    if (light) {
        gfx_dot(x + 12 + 16 * t, y + 12, 20.5f, HEX(0xC8C8CC), alpha);
    }
    gfx_dot(x + 12 + 16 * t, y + 12, 19, HEX(0xFFFFFF), alpha);
    gfx_set_light(light);
}

/* ---------------------------------------------------------------- home */

static void draw_home(float alpha)
{
    const float so = U.home.pos;
    gfx_layer_alpha(alpha);
    gfx_clip(0, 24, W, H);

    /* Orologio a matrice di punti con i due punti che respirano */
    int hh, mm, ss;
    clock_hm(&hh, &mm, &ss);
    char hs[4], ms[4];
    snprintf(hs, sizeof(hs), "%02d", hh);
    snprintf(ms, sizeof(ms), "%02d", mm);
    const float pitch = 6.2f, dot = 4.6f, cy = 34 - so;
    const float reveal = clampf((U.now - U.boot_t0) / 0.9f, 0, 1);
    const float wg = gfx_dottext_width("00", pitch);
    const float total = wg * 2 + pitch * 3;
    const float x0 = (W - total) / 2;
    gfx_dottext(x0, cy, pitch, dot, hs, C_TEXT, alpha, 0.10f, ALIGN_LEFT, reveal);
    const float colon = 0.35f + 0.65f * (0.5f + 0.5f * cosf((U.now - floorf(U.now)) * 6.2831853f));
    gfx_dottext(x0 + wg + pitch, cy, pitch, dot, ":", accent(), alpha * colon * reveal, 0, ALIGN_LEFT, 1);
    gfx_dottext(x0 + wg + pitch * 3, cy, pitch, dot, ms, C_TEXT, alpha, 0.10f, ALIGN_LEFT, reveal);

    /* Data */
    char date[24];
    date_text(date, sizeof(date));
    gfx_text(W / 2, 98 - so + (1 - boot_k(0.25f)) * 10, &font_label, date, C_TEXT2, alpha * boot_k(0.25f),
             ALIGN_CENTER, 2.0f);

    /* Tile */
    for (int i = 0; i < tile_count(); i++) {
        const float k = boot_k(0.3f + 0.05f * i);
        if (k <= 0) {
            continue;
        }
        frect_t r = tile_on_screen(i);
        r.y += (1 - k) * 28;
        if (r.y > H || r.y + r.h < 24) {
            continue;
        }
        /* il tile dell'app aperta diventa la finestra: non va disegnato sotto */
        if (U.app >= 0 && U.app_tile == i && U.app_p.x > 0.001f) {
            continue;
        }
        const float a = k;
        gfx_layer_alpha(alpha * a);
        gfx_rect(r.x, r.y, r.w, r.h, 20 * U.tile_scale[i].x, C_TILE, 1);
        const float s = U.tile_scale[i].x;
        const float px = r.x + 11 * s, py = r.y;
        char b[16];
        if (i < 2 && board_battery_v() < 0) {
            /* niente batteria ne' sensore: memoria interna libera e frame al secondo */
            const bool ram = i == 0;
            const size_t total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
            const float v = ram ? heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024.0f : U.perf.fps;
            gfx_text(px, py + 19, &font_label, ram ? "RAM" : "FPS", C_TEXT2, 1, ALIGN_LEFT, 1.2f);
            snprintf(b, sizeof(b), "%d", (int) lroundf(v));
            gfx_dottext(px, py + 28, 4.0f * s, 3.1f * s, b, C_TEXT, 1, 0.06f, ALIGN_LEFT, 1);
            gfx_text(px + gfx_dottext_width(b, 4.0f * s) + 3 * s, py + 38 * s, &font_label, ram ? "KB" : "", C_TEXT2, 1,
                     ALIGN_LEFT, 0);
            const float yc = py + 66 * s + (r.h - 78 * s) / 2;
            const int lit = (int) lroundf(ram ? clampf(v * 1024.0f / (total ? total : 1) * 10, 0, 10) : clampf(v / 6, 0, 10));
            const uint32_t sw_total = ram ? swap_total_bytes() : 0;
            if (sw_total) {
                /* con lo swap sulla microSD (swap.h) due barre: RAM libera, e sotto lo swap, acceso
                   l'usato (almeno un punto se c'e' qualcosa) e spento il disponibile; il colore della
                   seconda barra e' quello della scritta SWAP in alto e dell'usato a destra */
                const uint32_t used = swap_used_bytes();
                const int sl = used ? (int) clampf(ceilf(used * 10.0f / sw_total), 1, 10) : 0;
                for (int d = 0; d < 10; d++) {
                    const float dx = px + 2 + d * 5.4f * s;
                    gfx_dot(dx, yc - 4 * s, 2.8f * s, d < lit ? C_TEXT : C_TEXT3, 1);
                    gfx_dot(dx, yc + 4 * s, 2.8f * s, d < sl ? accent() : C_TEXT3, 1);
                }
                /* in alto a destra, sulla riga di RAM: SWAP e l'usato */
                const float right = r.x + r.w - 11 * s;
                char u[12];
                if (used < 1000 * 1024) {
                    snprintf(u, sizeof(u), "%uK", (unsigned) (used / 1024));
                } else {
                    snprintf(u, sizeof(u), "%.1fM", used / 1048576.0);
                }
                gfx_text(right, py + 19, &font_label, u, accent(), 1, ALIGN_RIGHT, 0.6f);
                gfx_text(right - gfx_text_width(&font_label, u, 0.6f) - 4, py + 19, &font_label, "SWAP", C_TEXT2, 1,
                         ALIGN_RIGHT, 1.2f);
            } else {
                for (int d = 0; d < 10; d++) {
                    gfx_dot(px + 2 + d * 5.4f * s, yc, 3.2f * s, d < lit ? (ram ? C_TEXT : accent()) : C_TEXT3, 1);
                }
            }
        } else if (i == 0) {
            const float pct = battery_pct();
            gfx_text(px, py + 19, &font_label, "BATTERY", C_TEXT2, 1, ALIGN_LEFT, 1.2f);
            snprintf(b, sizeof(b), "%d", (int) lroundf(pct));
            gfx_dottext(px, py + 28, 4.0f * s, 3.1f * s, b, C_TEXT, 1, 0.06f, ALIGN_LEFT, 1);
            gfx_text(px + gfx_dottext_width(b, 4.0f * s) + 3 * s, py + 38 * s, &font_label, "%", C_TEXT2, 1,
                     ALIGN_LEFT, 0);
            const int lit = (int) lroundf(pct / 10.0f);
            for (int d = 0; d < 10; d++) {
                gfx_dot(px + 2 + d * 5.4f * s, py + 66 * s + (r.h - 78 * s) / 2, 3.2f * s,
                        d < lit ? (pct < 20 ? ACCENTS[1] : C_TEXT) : C_TEXT3, 1);
            }
        } else if (i == 1) {
            const float t = board_temp_c();
            gfx_text(px, py + 19, &font_label, "CORE", C_TEXT2, 1, ALIGN_LEFT, 1.2f);
            snprintf(b, sizeof(b), "%d", (int) lroundf(t));
            gfx_dottext(px, py + 28, 4.0f * s, 3.1f * s, b, C_TEXT, 1, 0.06f, ALIGN_LEFT, 1);
            gfx_text(px + gfx_dottext_width(b, 4.0f * s) + 3 * s, py + 38 * s, &font_label, "\x7f" "C", C_TEXT2, 1,
                     ALIGN_LEFT, 0);
            const int lit = (int) lroundf(clampf((t - 20) / 6.0f, 0, 10));
            for (int d = 0; d < 10; d++) {
                gfx_dot(px + 2 + d * 5.4f * s, py + 66 * s + (r.h - 78 * s) / 2, 3.2f * s,
                        d < lit ? accent() : C_TEXT3, 1);
            }
        } else if (i < TILE_UPTIME) {
            const int app = TILE_APP[i - 2];
            gfx_doticon(px, py + 11 * s, 3.4f * s, 2.7f * s, app_icon(app), C_TEXT, 1);
            gfx_text(px, py + r.h - 11 * s, &font_body, app_name(app), C_TEXT, 1, ALIGN_LEFT, 0);
        } else if (i >= TILE_FIXED) {
            /* collegamento a un'app .par: icona e nome dalle sue entitlement */
            const nk_app_info_t *l = nk_link(i - TILE_FIXED);
            if (l) {
                gfx_doticon(px, py + 11 * s, 3.4f * s, 2.7f * s, l->man.icon, accent(), 1);
                ui_row_text(px, py + r.h - 11 * s, &font_body, l->man.name, C_TEXT, 1, r.w - 22 * s);
            }
        } else {
            /* Uptime: anello di 30 punti che si accende un secondo alla volta */
            const float up = uptime();
            const int sec = (int) up % 60;
            const float ccx = r.x + r.w / 2, ccy = r.y + r.h / 2, rad = 26 * s;
            for (int d = 0; d < 30; d++) {
                const float ang = d * (6.2831853f / 30) - 1.5707963f;
                const bool on = d < sec / 2;
                const bool head = d == sec / 2;
                float sz = 2.6f * s, al = on ? 1.0f : 0.25f;
                uint16_t col = on ? C_TEXT : C_TEXT3;
                if (head) {
                    const float ph = up - floorf(up);
                    sz = (2.6f + 1.6f * (1 - ph)) * s;
                    col = accent();
                    al = 1;
                }
                gfx_dot(ccx + cosf(ang) * rad, ccy + sinf(ang) * rad, sz, col, al);
            }
            /* al centro i minuti, l'anello conta i secondi */
            snprintf(b, sizeof(b), "%02d", ((int) up / 60) % 100);
            gfx_dottext(ccx, ccy - 12 * s, 2.6f * s, 2.0f * s, b, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
            gfx_text(ccx, ccy + 16 * s, &font_label, "MIN", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
        }
    }
    gfx_layer_alpha(1);
    gfx_noclip();
}

/* ---------------------------------------------------------------- app */

static const frect_t BTN_LEFT = { M, 238, TW, 44 }, BTN_RIGHT = { M + TW + GAP, 238, TW, 44 };

static float stopwatch_time(void)
{
    return U.sw_acc + (U.sw_running ? U.now - U.sw_start : 0);
}

static void fmt_sw(char *b, size_t n, float t)
{
    const int cs = (int) (t * 100) % 100, s = (int) t % 60, m = ((int) t / 60) % 100;
    snprintf(b, n, "%02d:%02d.%02d", m, s, cs);
}

/* swap: "16K/2M", "1.2M/2M", "OFF" senza scheda */
static void swap_text(char *b, size_t n)
{
    const uint32_t total = swap_total_bytes(), used = swap_used_bytes();
    if (!total) {
        snprintf(b, n, "OFF");
    } else if (used < 1000 * 1024) {
        snprintf(b, n, "%uK/%uM", (unsigned) (used / 1024), (unsigned) (total >> 20));
    } else {
        snprintf(b, n, "%.1fM/%uM", used / 1048576.0, (unsigned) (total >> 20));
    }
}

/* Righe delle impostazioni, in coordinate della finestra */
#define SET_ROW_Y(i)   (66 + (i) * 58)
/* Luminosita' minima dello slider: la luce segue il quadrato (circa 4% qui), lo schermo resta leggibile
   e non si puo' spegnere per sbaglio */
/* secondi sulla schermata di blocco prima dello standby (schermo e CPU spenti) */
#define STANDBY_S   8.0f
#define BRIGHT_MIN  0.2f

/* righe delle impostazioni: 0 accento, 11 tema chiaro, 1 prestazioni, 2 meno movimento, 3 luminosita', 4 Sync,
   5 codice, 6 blocco automatico, 9 data e ora, 10 microSD, 7 display, 8 versione. Senza rete (build leggera)
   niente Sync */
#if NUCLEO_FULL || NUCLEO_BOARD_ILI9341
/* sull'ESP32 la riga 4 e' il Wi-Fi: la sua pagina sta nel profilo Rete (kernel.h) */
static const int8_t SET_IDS[] = { 0, 11, 1, 2, 3, 4, 5, 6, 9, 10, 7, 8 };
#else
static const int8_t SET_IDS[] = { 0, 11, 1, 2, 3, 5, 6, 9, 10, 7, 8 };
#endif
#define SET_ROWS        ((int) sizeof(SET_IDS))
#define SETTINGS_H      (SET_ROW_Y(SET_ROWS) + 12)

static void draw_settings_list(float ox, float oy);
static void app_window(frect_t *r, float *radius);

static void draw_app_settings(float ox, float oy)
{
    /* pagina Sync (o Data e ora) che entra da destra, la lista scivola un po' a sinistra e si scurisce */
    const bool dt = U.dt_on || U.dt_p.x > U.sync_p.x;
    const float p = dt ? U.dt_p.x : U.sync_p.x;
    if (p < 0.999f) {
        /* la lista scorre e la barra di stato le sta sopra senza fondo: si taglia sotto la barra,
           come nella home */
        frect_t r;
        float radius;
        app_window(&r, &radius);
        const float top = r.y > oy + 24 ? r.y : oy + 24;
        gfx_clip(r.x, top, r.x + r.w, r.y + r.h);
        const float la = gfx_get_layer_alpha();
        gfx_layer_alpha(la * (1 - 0.7f * clampf(p, 0, 1)));
        draw_settings_list(ox - p * W * 0.3f, oy);
        gfx_layer_alpha(la);
        gfx_clip(r.x, r.y, r.x + r.w, r.y + r.h);
    }
    if (p > 0.001f) {
        gfx_rect(ox + (1 - p) * W, oy, W, H, 0, C_BG, 1);
        if (dt) {
            dtpage_draw(ox + (1 - p) * W, oy);
        } else {
            syncui_draw(ox + (1 - p) * W, oy);
        }
    }
}

static void draw_settings_list(float ox, float oy)
{
    const float so = U.settings.pos;
    gfx_text(ox + 14, oy + 50 - so, &font_head, "Settings", C_TEXT, 1, ALIGN_LEFT, -0.3f);
    for (int i = 0; i < SET_ROWS; i++) {
        const float y = oy + SET_ROW_Y(i) - so;
        if (y > H || y + 50 < 0) {
            continue;
        }
        gfx_rect(ox + M, y, W - 2 * M, 50, 18, C_TILE, 1);
        const float tx = ox + M + 14, ty = y + 30;
        switch (SET_IDS[i]) {
        case 0:
            gfx_text(tx, y + 20, &font_body, "Accent", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, ACCENT_NAMES[U.accent], C_TEXT2, 1, ALIGN_LEFT, 1);
            for (int k = 0; k < 3; k++) {
                const float cx = ox + W - 76 + k * 22, cy = y + 25;
                if (k == U.accent) {
                    gfx_dot(cx, cy, 20, C_TEXT, 1);
                    gfx_dot(cx, cy, 16.5f, C_TILE, 1);
                }
                gfx_dot(cx, cy, 13, ACCENTS[k], 1);
            }
            break;
        case 11:
            gfx_text(tx, ty, &font_body, "Light mode", C_TEXT, 1, ALIGN_LEFT, 0);
            draw_switch(ox + W - M - 52, y + 13, U.light_t.x, 1);
            break;
        case 1:
            gfx_text(tx, ty, &font_body, "Performance", C_TEXT, 1, ALIGN_LEFT, 0);
            draw_switch(ox + W - M - 52, y + 13, U.sw_t[0].x, 1);
            break;
        case 2:
            gfx_text(tx, ty, &font_body, "Less motion", C_TEXT, 1, ALIGN_LEFT, 0);
            draw_switch(ox + W - M - 52, y + 13, U.sw_t[1].x, 1);
            break;
        case 3: {
            gfx_text(tx, y + 20, &font_body, "Brightness", C_TEXT, 1, ALIGN_LEFT, 0);
            const float bx = tx, bw = W - 2 * M - 28, by = y + 33;
            gfx_rect(bx, by, bw, 6, 3, C_TILE2, 1);
            gfx_rect(bx, by, 6 + (bw - 6) * U.brightness, 6, 3, C_TEXT, 1);
            gfx_dot(bx + 3 + (bw - 6) * U.brightness, by + 3, 14 * U.knob_s.x, C_TEXT, 1);
            break;
        }
        case 4: {
            char ip[16];
            const bool on = syncui_running(ip, sizeof(ip));
#if NUCLEO_BOARD_ILI9341
            gfx_text(tx, y + 20, &font_body, "Wi-Fi", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, on ? (ip[0] ? ip : "CONNECTING") : "OFF", on ? accent() : C_TEXT2, 1,
                     ALIGN_LEFT, 0.8f);
#else
            gfx_text(tx, y + 20, &font_body, "Sync", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, on ? (ip[0] ? ip : "STARTING") : "FROM A BROWSER",
                     on ? accent() : C_TEXT2, 1, ALIGN_LEFT, 0.8f);
#endif
            /* freccia a punti: si entra in una pagina */
            for (int k = -2; k <= 2; k++) {
                gfx_dot(ox + W - M - 22 + (2 - (k < 0 ? -k : k)) * 2.2f, y + 25 + k * 2.2f, 2.6f, C_TEXT2, 1);
            }
            break;
        }
        case 5:
            gfx_text(tx, y + 20, &font_body, "Passcode", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, lock_has_pin() ? "ON  4 DIGITS" : "OFF", lock_has_pin() ? accent() : C_TEXT2,
                     1, ALIGN_LEFT, 0.8f);
            for (int k = -2; k <= 2; k++) {
                gfx_dot(ox + W - M - 22 + (2 - (k < 0 ? -k : k)) * 2.2f, y + 25 + k * 2.2f, 2.6f, C_TEXT2, 1);
            }
            break;
        case 6: {
            const int al = lock_autolock_s();
            char v[16];
            if (al == 0) {
                snprintf(v, sizeof(v), "NEVER");
            } else if (al < 60) {
                snprintf(v, sizeof(v), "%d S", al);
            } else {
                snprintf(v, sizeof(v), "%d MIN", al / 60);
            }
            gfx_text(tx, ty, &font_body, "Auto-lock", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(ox + W - M - 14, ty, &font_label, v, C_TEXT2, 1, ALIGN_RIGHT, 0.8f);
            break;
        }
        case 9: {
            char v[48];
            dtpage_text(v, sizeof(v));
            gfx_text(tx, y + 20, &font_body, "Date & Time", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, v, C_TEXT2, 1, ALIGN_LEFT, 0.8f);
            for (int k = -2; k <= 2; k++) {
                gfx_dot(ox + W - M - 22 + (2 - (k < 0 ? -k : k)) * 2.2f, y + 25 + k * 2.2f, 2.6f, C_TEXT2, 1);
            }
            break;
        }
        case 10: {
            /* microSD: capacita' e swap, e il tasto per espellerla (o rimontarla) */
            const sd_state_t sd = storage_state();
            char v[40], sw[20];
            const char *btn = sd == SD_READY ? "EJECT" : sd == SD_EJECTED ? "MOUNT" : NULL;
            uint16_t vc = C_TEXT2;
            if (storage_eject_refused()) {
                snprintf(v, sizeof(v), "SWAP IN USE");
                vc = accent();
            } else if (sd == SD_READY) {
                const double gb = storage_capacity() / 1e9;
                swap_text(sw, sizeof(sw));
                if (gb >= 10) {
                    snprintf(v, sizeof(v), "%.0f GB  SWAP %s", gb, sw);
                } else {
                    snprintf(v, sizeof(v), "%.1f GB  SWAP %s", gb, sw);
                }
            } else {
                snprintf(v, sizeof(v), "%s", sd == SD_PENDING ? "READING" : sd == SD_EJECTING ? "EJECTING"
                                              : sd == SD_EJECTED ? "SAFE TO REMOVE" : "NO CARD");
                vc = sd == SD_EJECTED ? accent() : C_TEXT2;
            }
            gfx_text(tx, y + 20, &font_body, "microSD", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, v, vc, 1, ALIGN_LEFT, 0.8f);
            if (btn) {
                const float bw = 58, bx = ox + W - M - 10 - bw;
                gfx_rect(bx, y + 13, bw, 24, 12, C_TILE2, 1);
                gfx_text(bx + bw / 2, y + 29, &font_label, btn, C_TEXT, 1, ALIGN_CENTER, 1.0f);
            }
            break;
        }
        case 7:
            gfx_text(tx, y + 20, &font_body, "Display", C_TEXT, 1, ALIGN_LEFT, 0);
            gfx_text(tx, y + 38, &font_label, LCD_NAME, C_TEXT2, 1, ALIGN_LEFT, 0.8f);
            break;
        default: {
            char b[28];
            gfx_text(tx, y + 20, &font_body, "Nucleo 0.1", C_TEXT, 1, ALIGN_LEFT, 0);
            snprintf(b, sizeof(b), "BUILD %02d.%02d.%04d", s_build_day, s_build_month, s_build_year);
            gfx_text(tx, y + 38, &font_label, b, C_TEXT2, 1, ALIGN_LEFT, 1);
            break;
        }
        }
    }
}

static void draw_app_timer(float ox, float oy)
{
    const float t = stopwatch_time();
    const float cx = ox + W / 2, cy = oy + 132, rad = 70;
    /* Lancetta: punti dell'anello illuminati dalla scia della posizione dei secondi */
    const float pos = fmodf(t, 60.0f) / 60.0f * 60.0f;
    for (int d = 0; d < 60; d++) {
        const float ang = d * (6.2831853f / 60) - 1.5707963f;
        float dist = pos - d;
        if (dist < 0) {
            dist += 60;
        }
        const float trail = (t > 0) ? expf(-dist / 5.0f) : 0;
        const bool major = d % 5 == 0;
        const float size = (major ? 3.4f : 2.4f) + 2.2f * trail;
        const uint16_t col = trail > 0.05f ? gfx_mix(C_TEXT3, accent(), trail) : (major ? C_TEXT2 : C_TEXT3);
        gfx_dot(cx + cosf(ang) * rad, cy + sinf(ang) * rad, size, col, 1);
    }
    char b[16];
    fmt_sw(b, sizeof(b), t);
    char mmss[6];
    memcpy(mmss, b, 5);
    mmss[5] = 0;
    gfx_dottext(cx, cy - 22, 5.0f, 3.8f, mmss, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
    gfx_text(cx, cy + 34, &font_title, b + 5, C_TEXT2, 1, ALIGN_CENTER, 0.5f);

    /* Pulsanti a pillola con la scala della pressione */
    const frect_t btn[2] = { BTN_LEFT, BTN_RIGHT };
    const char *lbl[2] = { U.sw_running ? "Lap" : "Reset", U.sw_running ? "Stop" : "Start" };
    for (int i = 0; i < 2; i++) {
        const float s = U.btn_scale[i].x;
        frect_t r = btn[i];
        const float bx = ox + r.x + r.w * (1 - s) / 2, by = oy + r.y + r.h * (1 - s) / 2;
        const uint16_t bg = i == 1 ? (U.sw_running ? C_TILE2 : accent()) : C_TILE;
        const uint16_t fg = (i == 1 && !U.sw_running && U.accent != 2) ? C_BG :
                            (i == 1 && !U.sw_running ? C_BG : C_TEXT);
        gfx_rect(bx, by, r.w * s, r.h * s, 22 * s, bg, 1);
        gfx_text(bx + r.w * s / 2, by + r.h * s / 2 + 5, &font_body, lbl[i], fg, 1, ALIGN_CENTER, 0);
    }
    for (int i = 0; i < U.nlaps && i < 2; i++) {
        char l[24], v[16];
        snprintf(l, sizeof(l), "LAP %d", U.nlaps - i);
        fmt_sw(v, sizeof(v), U.laps[i]);
        const float y = oy + 300 + i * 14;
        gfx_text(ox + 16, y, &font_label, l, C_TEXT2, 1, ALIGN_LEFT, 1.2f);
        gfx_text(ox + W - 16, y, &font_label, v, C_TEXT, 1, ALIGN_RIGHT, 0.8f);
    }
}

static void draw_app_system(float ox, float oy)
{
    gfx_text(ox + 14, oy + 50, &font_head, "System", C_TEXT, 1, ALIGN_LEFT, -0.3f);
    /* I valori cambiano due volte al secondo: la diff ridisegna solo loro */
    static float shown_at = -1;
    static perf_t p;
    if (U.now - shown_at > 0.5f) {
        p = U.perf;
        shown_at = U.now;
    }
    char rows[11][2][24];
    int n = 0;
#define ROW(k, ...) do { snprintf(rows[n][0], 24, "%s", k); snprintf(rows[n][1], 24, __VA_ARGS__); n++; } while (0)
#if NUCLEO_BOARD_ILI9341
    ROW("CHIP", "ESP32");
    ROW("CPU", "2 x 240 MHz");
    ROW("RAM", "%u KB FREE", (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    ROW("FLASH", "4 MB");
    ROW("DISPLAY", "ILI9341 %d MHZ", LCD_SPI_HZ / 1000000);
    ROW("TOUCH", "XPT2046");
#else
    ROW("CHIP", "ESP32-S3");
    ROW("CPU", "2 x 240 MHz");
    ROW("PSRAM", "8 MB OCTAL");
    ROW("FLASH", "16 MB");
    ROW("CORE", "%.1f \x7f" "C", board_temp_c());
    ROW("BATTERY", "%.2f V", board_battery_v());
#endif
    const int up = (int) uptime();
    ROW("UPTIME", "%02d:%02d:%02d", up / 3600, (up / 60) % 60, up % 60);
    ROW("FPS", "%.1f", p.fps);
    ROW("FRAME", "%.1f / %.1f MS", p.frame_ms, p.frame_max_ms);
    ROW("RENDER", "%.1f MS", p.render_ms);
    ROW("SPI BUS", "%.0f %%", p.spi_pct);
#undef ROW
    for (int i = 0; i < n; i++) {
        const float y = oy + 76 + i * 21;
        gfx_text(ox + 14, y, &font_label, rows[i][0], C_TEXT2, 1, ALIGN_LEFT, 1.2f);
        gfx_text(ox + W - 14, y, &font_label, rows[i][1], i >= 7 ? accent() : C_TEXT, 1, ALIGN_RIGHT, 0.6f);
        if (i < n - 1) {
            gfx_rect(ox + 14, y + 7, W - 28, 1, 0, C_TILE2, 1);
        }
    }
}

static void draw_app_glyph(float ox, float oy)
{
    /* Campo di punti che reagisce al tocco con onde concentriche: ogni frame cambia tutto lo schermo.
     * Passo di circa 16 px su qualunque display (11x20 sul 172x320, 15x20 sul 240x320) */
    enum { cols = (W * 10 + 78) / 156, rows = (H + 8) / 16 };
    const float px = (float) W / cols, py = (float) H / rows;
    const float t = U.now;
    /* Per onda: raggio del fronte e attenuazione, calcolati una volta per frame */
    float front[8], amp[8];
    for (int k = 0; k < U.nripple; k++) {
        const float age = t - U.ripples[k].t;
        front[k] = age * 190.0f;
        amp[k] = expf(-age * 1.3f);
    }
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            const float x = ox + (c + 0.5f) * px, y = oy + (r + 0.5f) * py;
            float e = 0.10f + 0.08f * sinf(t * 1.7f + c * 0.55f + r * 0.35f);
            for (int k = 0; k < U.nripple; k++) {
                const float dx = x - U.ripples[k].x, dy = y - U.ripples[k].y;
                const float g = (sqrtf(dx * dx + dy * dy) - front[k]) * (1.0f / 22.0f);
                if (g > -3.0f && g < 3.0f) {
                    e += expf(-g * g) * amp[k];
                }
            }
            e = clampf(e, 0, 1);
            gfx_dot(x, y, 2.6f + 8.0f * e, gfx_mix(C_TEXT3, e > 0.55f ? accent() : C_TEXT, e), 1);
        }
    }
}

/* Finestra dell'app: dal rettangolo del tile allo schermo intero, il raggio si scioglie nel bordo */
static void app_window(frect_t *r, float *radius)
{
    const float p = U.app_p.x;
    if (U.reduce_motion) {
        *r = (frect_t) { 0, 0, W, H };
        *radius = 0;
        return;
    }
    const frect_t a = U.app_from;
    r->x = lerpf(a.x, 0, p) + U.win_dx.x;
    r->y = lerpf(a.y, 0, p) + U.win_dy.x;
    r->w = lerpf(a.w, W, p);
    r->h = lerpf(a.h, H, p);
    *radius = lerpf(20, 0, clampf(p, 0, 1));
}

static void draw_app_body(void);
static bool app_light(int a);

/* la finestra dell'app con il suo aspetto (entitlement o tema del sistema), poi di nuovo quello del sistema */
static void draw_app(void)
{
    gfx_set_light(app_light(U.app));
    draw_app_body();
    gfx_set_light(U.light);
}

static void draw_app_body(void)
{
    const float p = U.app_p.x;
    if (U.app < 0 || p <= 0.001f) {
        return;
    }
    frect_t r;
    float radius;
    app_window(&r, &radius);
    const float card_alpha = U.reduce_motion ? clampf(p, 0, 1) : 1;
    const uint16_t bg = gfx_mix(C_TILE, app_fullscreen(U.app) ? C_BG : C_DARK, clampf(p, 0, 1));
    gfx_rect(r.x, r.y, r.w, r.h, radius, bg, card_alpha);

    /*
     * Morph icona -> app: all'inizio dell'apertura (e alla fine della chiusura) la
     * scheda mostra il contenuto del tile, che cresce con lei e svanisce; in chiusura
     * la scheda diventa di nuovo il tile, senza che l'icona compaia di colpo.
     */
    const float ta = (1 - smoothstep(0.06f, 0.4f, p)) * card_alpha;
    if (ta > 0.004f && U.app_tile >= 2 && U.app_tile < TILE_UPTIME && !U.reduce_motion) {
        const float sc = r.w / TW;
        gfx_clip(r.x, r.y, r.x + r.w, r.y + r.h);
        gfx_layer_alpha(ta);
        gfx_doticon(r.x + 11 * sc, r.y + 11 * sc, 3.4f * sc, 2.7f * sc, app_icon(U.app), C_TEXT, 1);
        gfx_layer_alpha(ta * ta);
        gfx_text(r.x + 11 * sc, r.y + r.h - 11 * sc, &font_body, app_name(U.app), C_TEXT, 1, ALIGN_LEFT, 0);
        gfx_layer_alpha(1);
        gfx_noclip();
    }

    /* Contenuto: entra presto (una finestra vuota che cresce sembra lenta), centrato nella
     * scheda che si allarga: sembra uno zoom dal tile, senza scalare il testo */
    const float ca = smoothstep(0.3f, 0.8f, p) * card_alpha;
    if (ca > 0) {
        gfx_clip(r.x, r.y, r.x + r.w, r.y + r.h);
        gfx_layer_alpha(ca);
        const float ox = r.x + (r.w - W) * 0.5f, oy = r.y + (r.h - H) * 0.5f;
        switch (U.app) {
        case APP_SETTINGS: draw_app_settings(ox, oy); break;
        case APP_TIMER: draw_app_timer(ox, oy); break;
        case APP_SYSTEM: draw_app_system(ox, oy); break;
        case APP_GLYPH: draw_app_glyph(ox, oy); break;
        default:
            if (app_ready(U.app)) {
                EXT[U.app]->draw(ox, oy);
            } else {
                gfx_dottext(ox + W / 2, oy + 130, 3.0f, 2.4f, "NO MEMORY", C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
                gfx_text(ox + W / 2, oy + 172, &font_label, s_wait_msg, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
            }
            break;
        }
        /* Indicatore home, sul bordo della scheda */
        /* acceso dal primo swipe (chiusura in due tempi): piu' lungo e pieno */
        const float g = clampf(U.home_glow.x, 0, 1);
        const float ia = ((!app_fullscreen(U.app) || p < 0.999f) ? 0.85f : 0.5f) * (1 - g) + g;
        const float il = 44 + 20 * g;
        if (app_landscape(U.app) && p > 0.5f) {
            gfx_rect(r.x + 5 - g, r.y + r.h / 2 - il / 2, 4 + 2 * g, il, 2 + g, C_TEXT, ia);
        } else {
            gfx_rect(r.x + r.w / 2 - il / 2, r.y + r.h - 9 - g, il, 4 + 2 * g, 2 + g, C_TEXT, ia);
        }
        gfx_layer_alpha(1);
        gfx_noclip();
    }
}

/* ---------------------------------------------------------------- centro di controllo */

static const char *CC_NAMES[6] = { "Wi-Fi", "BLE", "Silent", "Focus", "HUD", "Motion" };
#define CC_SLIDER   ((frect_t) { M, 40, W - 2 * M, 46 })

static frect_t cc_toggle_rect(int i)
{
    return (frect_t) { M + (i % 2) * (TW + GAP), 96 + (i / 2) * 62, TW, 54 };
}

static float cc_offset(void)
{
    const float s = U.cc.x;
    if (s > 1) {
        return rubberband((s - 1) * H, H);
    }
    return (s - 1) * H;
}

#if NUCLEO_BOARD_ILI9341
/* Wi-Fi vero: stato, segnale, rete. Nel profilo Grafica la radio non c'e': spento */
static wifi_state_t cc_wifi(int8_t *rssi, char ssid[33], char err[32])
{
    wifi_state_t st = WIFI_OFF;
    *rssi = 0;
    ssid[0] = err[0] = 0;
#if NUCLEO_NET
    wifi_status(&st, rssi, ssid, err);
#endif
    return st;
}
#endif

static bool cc_toggle_state(int i)
{
#if NUCLEO_BOARD_ILI9341
    if (i == 0) {
        int8_t r;
        char ss[33], er[32];
        return cc_wifi(&r, ss, er) == WIFI_CONNECTED;
    }
    if (i == 1) {
        return false;               /* sull'ESP32 di Nucleo il Bluetooth non c'e' */
    }
#endif
    if (i == 4) {
        return U.hud;
    }
    if (i == 5) {
        return !U.reduce_motion;
    }
    return U.toggles[i];
}

static void draw_cc(void)
{
    const float s = U.cc.x;
    if (s <= 0.001f) {
        return;
    }
    const float oy = cc_offset();
    /* ombra morbida sotto il pannello */
    for (int i = 0; i < 4; i++) {
        gfx_rect(0, oy + H - 6 + i * 4, W, 4, 0, C_BG, 0.45f - i * 0.1f);
    }
    gfx_rect(0, oy - 40, W, H + 40, 30, C_DARK, 1);
    gfx_dottext(M + 4, oy + 14, 2.4f, 1.9f, "CONTROL", C_TEXT2, 1, 0, ALIGN_LEFT, 1);

    /* Luminosita' */
    const frect_t sl = CC_SLIDER;
    gfx_rect(sl.x, oy + sl.y, sl.w, sl.h, 23, C_TILE, 1);
    const float fw = sl.h + (sl.w - sl.h) * U.brightness;
    gfx_rect(sl.x, oy + sl.y, fw, sl.h, 23, C_TEXT, 1);
    gfx_doticon(sl.x + 13, oy + sl.y + 11.5f, 3.2f, 2.3f, ICON_SUN, U.brightness > 0.12f ? C_BG : C_TEXT, 1);
    char b[8];
    snprintf(b, sizeof(b), "%d%%", (int) lroundf(U.brightness * 100));
    gfx_text(sl.x + sl.w - 14, oy + sl.y + 28, &font_label, b, U.brightness > 0.82f ? C_BG : C_TEXT2, 1,
             ALIGN_RIGHT, 0.8f);

    for (int i = 0; i < 6; i++) {
        frect_t r = cc_toggle_rect(i);
        const float sc = U.cc_scale[i].x;
        const float t = clampf(U.toggle_t[i].x, 0, 1);
        const float x = r.x + r.w * (1 - sc) / 2, y = oy + r.y + r.h * (1 - sc) / 2;
        gfx_rect(x, y, r.w * sc, r.h * sc, 18 * sc, gfx_mix(C_TILE, accent(), t), 1);
        const uint16_t fg = gfx_mix(C_TEXT, C_BG, U.accent == 2 ? t : t);
#if NUCLEO_BOARD_ILI9341
        if (i == 0) {
            /* Wi-Fi: quattro tacche crescenti, la potenza in percentuale e lo stato vero */
            int8_t rssi;
            char ssid[33], err[32], sub[33];
            const wifi_state_t st = cc_wifi(&rssi, ssid, err);
            const int lit = st == WIFI_CONNECTED ? (rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1)
                            : st == WIFI_CONNECTING ? 1 + (int) (U.now * 3.0f) % 4 : 0;
            const uint16_t off = gfx_mix(C_TEXT3, C_BG, t);
            for (int k = 0; k < 4; k++) {
                const float bh = (5 + k * 3.5f) * sc;
                gfx_rect(x + (10 + k * 6) * sc, y + 22 * sc - bh, 4 * sc, bh, 1.5f * sc, k < lit ? fg : off, 1);
            }
            if (st == WIFI_CONNECTED) {
                /* -100 dBm = 0%, -50 dBm o meglio = 100% */
                const int pct = rssi >= -50 ? 100 : rssi <= -100 ? 0 : 2 * (rssi + 100);
                char pc[8];
                snprintf(pc, sizeof(pc), "%d%%", pct);
                gfx_text(x + r.w * sc - 10 * sc, y + 21 * sc, &font_body, pc, fg, 1, ALIGN_RIGHT, 0);
            }
            gfx_text(x + 10 * sc, y + 36 * sc, &font_body, "Wi-Fi", fg, 1, ALIGN_LEFT, 0);
            snprintf(sub, sizeof(sub), "%s", st == WIFI_CONNECTED ? ssid : st == WIFI_CONNECTING ? "CONNECTING"
                                             : st == WIFI_FAILED ? (err[0] ? err : "NOT CONNECTED")
                                             : st == WIFI_IDLE ? "NOT CONNECTED" : "OFF");
            ui_fit(sub, sizeof(sub), &font_label, 0.6f, r.w - 18);
            gfx_text(x + 10 * sc, y + 48 * sc, &font_label, sub, gfx_mix(C_TEXT2, C_BG, t), 1, ALIGN_LEFT, 0.6f);
            continue;
        }
#endif
        gfx_dot(x + 14 * sc, y + 15 * sc, 7 * sc, fg, t > 0.5f ? 1 : 0.35f + 0.3f * t);
        gfx_text(x + 10 * sc, y + 36 * sc, &font_body, CC_NAMES[i], fg, 1, ALIGN_LEFT, 0);
        gfx_text(x + 10 * sc, y + 48 * sc, &font_label, cc_toggle_state(i) ? "ON" : "OFF",
                 gfx_mix(C_TEXT2, C_BG, t), 1, ALIGN_LEFT, 1.2f);
    }

    /* Colore d'accento */
    for (int k = 0; k < 3; k++) {
        const float cx = W / 2 - 28 + k * 28, cy = oy + 286;
        if (k == U.accent) {
            gfx_dot(cx, cy, 22, C_TEXT, 1);
            gfx_dot(cx, cy, 18.5f, C_DARK, 1);
        }
        gfx_dot(cx, cy, 14, ACCENTS[k], 1);
    }
    gfx_rect(W / 2 - 18, oy + H - 9, 36, 4, 2, C_TEXT3, 1);
}

static void set_toggle(int i, bool on)
{
    if (i == 4) {
        U.hud = on;
    } else if (i == 5) {
        U.reduce_motion = !on;
    } else {
        U.toggles[i] = on;
    }
    spring_to(&U.toggle_t[i], on ? 1 : 0);
    if (i == 4) {
        spring_to(&U.sw_t[0], on ? 1 : 0);
    }
    if (i == 5) {
        spring_to(&U.sw_t[1], on ? 0 : 1);
    }
}

/* tema chiaro di sistema: salvato nella flash (solo quando cambia) e tutto lo schermo ridisegnato */
static void set_light(bool on)
{
    if (on == U.light) {
        return;
    }
    U.light = on;
    spring_to(&U.light_t, on ? 1 : 0);
    cfg_put("appearance", on ? "light" : "dark");
    gfx_invalidate();
}

/* l'aspetto di un'app: il suo entitlement, o il tema del sistema */
static bool app_light(int a)
{
    const int8_t ap = a >= 0 && EXT[a] ? EXT[a]->appearance : APPEARANCE_SYSTEM;
    return ap == APPEARANCE_LIGHT || (ap == APPEARANCE_SYSTEM && U.light);
}

static void set_accent(int k)
{
    if (k == U.accent) {
        return;
    }
    U.accent_from = accent();
    U.accent_to = ACCENTS[k];
    U.accent = k;
    spring_set(&U.accent_t, 0);
    spring_to(&U.accent_t, 1);
}

/* ---------------------------------------------------------------- HUD prestazioni */

static void draw_hud(void)
{
    if (!U.hud) {
        return;
    }
    static float shown_at = -1;
    static char txt[28];
    if (U.now - shown_at > 0.25f) {
        snprintf(txt, sizeof(txt), "%.0f FPS  %.1f MS  %.0f%%", U.perf.fps, U.perf.frame_ms, U.perf.spi_pct);
        shown_at = U.now;
    }
    const float w = gfx_text_width(&font_label, txt, 0.8f) + 16;
    gfx_rect(W / 2 - w / 2, H - 46, w, 18, 9, C_BG, 0.82f);
    gfx_text(W / 2, H - 33, &font_label, txt, U.perf.dropped ? ACCENTS[1] : C_TEXT, 1, ALIGN_CENTER, 0.8f);
}

/* ---------------------------------------------------------------- gesti */

/* ---------------------------------------------------------------- app senza RAM per partire */

static bool s_wait_pending;
static float s_wait_last = -10;
static const char *s_wait_msg = "Freeing memory...";

static bool app_ready(int a)
{
    return !EXT[a] || !EXT[a]->ready || EXT[a]->ready();
}

/* dopo nk_reclaim, sul thread principale: si riprova ad aprire l'app ancora davanti */
static void app_retry_open(void *ctx)
{
    (void) ctx;
    s_wait_pending = false;
    if (U.app >= 0 && EXT[U.app] && !app_ready(U.app)) {
        EXT[U.app]->open();
        ESP_LOGI("ui", "%s aspettava RAM: libera %u KB, blocco %u KB, %s", EXT[U.app]->name,
                 (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024),
                 app_ready(U.app) ? "aperta" : "ancora niente");
        if (!app_ready(U.app)) {
            media_status_t ms;
            media_status(&ms);
            s_wait_msg = ms.state == MEDIA_PLAYING ? "Music is using the memory" : "Close an app to free memory";
        }
    }
}

/* ogni mezzo secondo: le app in background e le cache vanno nello swap, poi si riapre */
static void app_wait_memory(float now)
{
    if (s_wait_pending || now - s_wait_last < 0.5f) {
        return;
    }
    s_wait_pending = true;
    s_wait_last = now;
    ESP_LOGI("ui", "%s senza RAM per partire: si fa posto", EXT[U.app] ? EXT[U.app]->name : "?");
    nk_reclaim(24 * 1024, app_retry_open, NULL);
}

static void open_app_here(int tile, int app);

#if NUCLEO_BOARD_ILI9341
/*
 * Profili (kernel.h). Water, Musica e File vogliono tutta la RAM (superfici, decoder, microSD):
 * girano nel profilo senza radio. Le altre app restano dove sono. Il cambio parte all'inizio del frame dopo,
 * a bus fermo, e il nuovo profilo riceve lo stato della shell e riapre l'app dal suo riquadro.
 */
typedef struct {
    uint8_t version;
    int8_t app, tile, page;         /* page 1: la pagina Wi-Fi delle impostazioni */
    uint8_t accent, toggles, hud, reduce_motion;
    float brightness;
    int64_t epoch_us;               /* l'ora, se l'RTC non la tenesse nel riavvio */
} ui_handover_t;

static struct {
    bool pending;
    k_profile_t to;
    int8_t app, tile, page;
} s_sw;
static struct {
    int8_t app, tile, page;
} s_reopen = { -1, -1, 0 };

static k_profile_t app_profile(int app)
{
#if NUCLEO_NET
    (void) app;
    return k_profile();                 /* firmware unico: tutte le app qui, il Wi-Fi e' un servizio */
#endif
    /* Water vuole le superfici, Musica e File il lettore e la microSD, che il profilo Rete non ha;
       Spotify vuole la rete */
    if (app == APP_SPOTIFY || app == APP_TERMINAL) {
        return K_RETE;
    }
    return app == APP_WATER || app == APP_MUSIC || app == APP_FILES ? K_GRAFICA : k_profile();
}

static bool want_switch(k_profile_t to, int app, int tile, int page)
{
#if defined(NUCLEO_AUTOPILOT) && NUCLEO_NET
    return false;                   /* benchmark del profilo Rete: tutto qui, col Wi-Fi acceso */
#endif
    if (to == k_profile() || !k_profile_available(to)) {
        rl_log("profilo %s non disponibile: si resta qui", to == K_RETE ? "Rete" : "Grafica");
        return false;
    }
    s_sw.pending = true;
    s_sw.to = to;
    s_sw.app = app;
    s_sw.tile = tile;
    s_sw.page = page;
    return true;
}

static void do_switch(void)
{
    s_sw.pending = false;
    ui_handover_t h = { .version = 1, .app = s_sw.app, .tile = s_sw.tile, .page = s_sw.page,
                        .accent = (uint8_t) U.accent, .hud = U.hud, .reduce_motion = U.reduce_motion,
                        .brightness = U.brightness, .epoch_us = clock_epoch_us() };
    for (int i = 0; i < 4; i++) {
        h.toggles |= U.toggles[i] ? 1 << i : 0;
    }
    k_switch(s_sw.to, &h, sizeof(h));
    /* non riuscito: si resta qui e l'app si apre comunque */
    if (s_sw.app >= 0 && U.app != s_sw.app) {
        open_app_here(s_sw.tile, s_sw.app);
    }
}

static void take_handover(void)
{
    ui_handover_t h;
    if (k_handover(&h, sizeof(h)) != sizeof(h) || h.version != 1) {
        return;
    }
    U.accent = h.accent < 3 ? h.accent : 0;
    U.accent_from = U.accent_to = ACCENTS[U.accent];
    for (int i = 0; i < 4; i++) {
        U.toggles[i] = (h.toggles >> i) & 1;
        spring_set(&U.toggle_t[i], U.toggles[i]);
    }
    U.hud = h.hud;
    spring_set(&U.toggle_t[4], U.hud);
    spring_set(&U.sw_t[0], U.hud);
    U.reduce_motion = h.reduce_motion;
    spring_set(&U.toggle_t[5], !U.reduce_motion);
    spring_set(&U.sw_t[1], U.reduce_motion);
    U.brightness = clampf(h.brightness, BRIGHT_MIN, 1);
    clock_restore(h.epoch_us);
    lock_skip();
    s_reopen.app = h.app;
    s_reopen.tile = h.tile;
    s_reopen.page = h.page;
}
#endif

#if NUCLEO_BOARD_ILI9341
static void sync_page(bool on);

static int settings_tile(void)
{
    for (int k = 0; k < N_TILE_APPS; k++) {
        if (TILE_APP[k] == APP_SETTINGS) {
            return 2 + k;
        }
    }
    return 2;
}

/* dal centro di controllo: la pagina Wi-Fi delle impostazioni, nel profilo Rete */
static void open_wifi_page(void)
{
    spring_to(&U.cc, 0);
    if (k_profile() != K_RETE) {
        want_switch(K_RETE, APP_SETTINGS, settings_tile(), 1);
        return;
    }
    if (U.app != APP_SETTINGS) {
        if (U.app >= 0 && EXT[U.app]) {
            EXT[U.app]->close();
        }
        open_app_here(settings_tile(), APP_SETTINGS);
    }
    sync_page(true);
}
#endif

static void open_app(int tile, int app)
{
#if NUCLEO_BOARD_ILI9341
    if (app_profile(app) != k_profile() && want_switch(app_profile(app), app, tile, 0)) {
        return;
    }
#endif
    open_app_here(tile, app);
}

static void open_app_here(int tile, int app)
{
    if (!EXT[app] && app != APP_SETTINGS && app != APP_TIMER && app != APP_SYSTEM && app != APP_GLYPH) {
        return;                     /* app di un profilo che non c'e' (l'altro firmware manca): non si apre */
    }
    if (app != APP_PAR) {
        nk_reclaim(48 * 1024, NULL, NULL);  /* app di sistema: le .par in background vanno nello swap se serve RAM */
    }
    U.app = app;
    U.app_tile = tile;
    U.app_from = tile_on_screen(tile);
    if (U.app == APP_SETTINGS) {
        scroller_init(&U.settings, 0, SETTINGS_H - H);
    }
    if (EXT[app]) {
        EXT[app]->open();
    }
    spring_set(&U.win_dx, 0);
    spring_set(&U.win_dy, 0);
    tune(&U.app_p, 0.36f, 0.88f);
    spring_set(&U.app_p, 0);
    spring_to(&U.app_p, 1);
}

static void close_app(float velocity)
{
    /* si rientra nel tile a riposo (scala 1), non in quello premuto: alla fine non c'e' scatto */
    frect_t t = home_tile_rect(U.app_tile);
    t.y -= U.home.pos;
    U.app_from = t;
    tune(&U.app_p, 0.34f, 0.9f);
    tune(&U.win_dx, 0.34f, 0.9f);
    tune(&U.win_dy, 0.34f, 0.9f);
    U.app_p.v = velocity;
    spring_to(&U.app_p, 0);
    spring_to(&U.win_dx, 0);
    spring_to(&U.win_dy, 0);
    /* il tile ritorna a riposo mentre la finestra ci rientra */
    spring_to(&U.tile_scale[U.app_tile], 1);
}

static void sync_page(bool on)
{
    if (on == U.sync_on) {
        return;
    }
    U.sync_on = on;
    if (on) {
        syncui_enter();
    } else {
        syncui_leave();
    }
    tune(&U.sync_p, 0.34f, 0.92f);
    spring_to(&U.sync_p, on ? 1 : 0);
}

static void dt_page(bool on)
{
    if (on == U.dt_on) {
        return;
    }
    U.dt_on = on;
    if (on) {
        dtpage_enter();
    } else {
        dtpage_leave();
    }
    tune(&U.dt_p, 0.34f, 0.92f);
    spring_to(&U.dt_p, on ? 1 : 0);
}

static void press_begin(spring_t *s)
{
    spring_params(s, 0.2f, 1.0f);
    spring_to(s, 0.95f);
}

static void press_end(spring_t *s)
{
    tune(s, 0.38f, 0.58f);
    spring_to(s, 1.0f);
}

static void app_touch(int phase, float x, float y, float vx, float vy)
{
    /* phase: 0 inizio, 1 movimento, 2 fine (tocco breve), 3 fine (trascinamento) */
    if (U.app >= 0 && EXT[U.app]) {
        if (app_ready(U.app)) {
            EXT[U.app]->touch(phase, x, y, vx, vy);
        }
        return;
    }
    switch (U.app) {
    case APP_TIMER: {
        const frect_t btn[2] = { BTN_LEFT, BTN_RIGHT };
        if (phase == 0) {
            for (int i = 0; i < 2; i++) {
                if (hit(btn[i], x, y)) {
                    U.press = 100 + i;
                    press_begin(&U.btn_scale[i]);
                }
            }
        } else if (phase >= 2 && U.press >= 100) {
            const int i = U.press - 100;
            press_end(&U.btn_scale[i]);
            if (phase == 2 && hit(btn[i], x, y)) {
                if (i == 1) {
                    if (U.sw_running) {
                        U.sw_acc += U.now - U.sw_start;
                    } else {
                        U.sw_start = U.now;
                    }
                    U.sw_running = !U.sw_running;
                } else if (U.sw_running) {
                    memmove(&U.laps[1], &U.laps[0], 2 * sizeof(float));
                    U.laps[0] = stopwatch_time();
                    U.nlaps++;
                } else {
                    U.sw_acc = 0;
                    U.nlaps = 0;
                }
            }
            U.press = -1;
        }
        break;
    }
    case APP_SETTINGS: {
        if (U.sync_on) {
            if (syncui_touch(phase, x, y)) {
                sync_page(false);
            }
            break;
        }
        if (U.dt_on) {
            if (dtpage_touch(phase, x, y, vy)) {
                dt_page(false);
            }
            break;
        }
        const float yy = y + U.settings.pos;
        if (phase == 2) {
            for (int r = 0; r < SET_ROWS; r++) {
                if (yy >= SET_ROW_Y(r) && yy < SET_ROW_Y(r) + 50) {
                    const int i = SET_IDS[r];
                    if (i == 0) {
                        for (int k = 0; k < 3; k++) {
                            if (fabsf(x - (W - 76 + k * 22)) < 11) {
                                set_accent(k);
                            }
                        }
                    } else if (i == 11) {
                        set_light(!U.light);
                    } else if (i == 1) {
                        set_toggle(4, !U.hud);
                    } else if (i == 2) {
                        set_toggle(5, U.reduce_motion);
                    } else if (i == 3) {
                        tune(&U.bright_s, 0.3f, 1.0f);
                        spring_to(&U.bright_s, clampf((x - (M + 14) - 3) / (W - 2 * M - 28 - 6), BRIGHT_MIN, 1));
#if NUCLEO_FULL
                    } else if (i == 4) {
                        sync_page(true);
#elif NUCLEO_BOARD_ILI9341
                    } else if (i == 4) {
                        /* la pagina Wi-Fi e' del profilo Rete: da Grafica ci si passa e la si riapre */
                        if (k_profile() == K_RETE) {
                            sync_page(true);
                        } else {
                            want_switch(K_RETE, APP_SETTINGS, U.app_tile, 1);
                        }
#endif
                    } else if (i == 5) {
                        lock_setup();
                    } else if (i == 6) {
                        lock_cycle_autolock();
                    } else if (i == 9) {
                        dt_page(true);
                    } else if (i == 10 && x > W - M - 10 - 58 - 8) {
                        if (storage_state() == SD_EJECTED) {
                            storage_mount();
                        } else {
                            storage_eject();
                        }
                    }
                }
            }
        }
        break;
    }
    case APP_GLYPH:
        if (phase <= 1 && U.now - U.last_ripple > 0.12f) {
            if (U.nripple == 8) {
                memmove(&U.ripples[0], &U.ripples[1], 7 * sizeof(U.ripples[0]));
                U.nripple--;
            }
            U.ripples[U.nripple].x = x;
            U.ripples[U.nripple].y = y;
            U.ripples[U.nripple].t = U.now;
            U.nripple++;
            U.last_ripple = U.now;
        }
        break;
    default:
        break;
    }
}

static void touch_begin(float x, float y)
{
    U.g = G_NONE;
    U.press = -1;
    U.last_touch = U.now;
    if (lock_active()) {
        U.g = G_LOCK;              /* bloccato: i tocchi sono della schermata di blocco */
        U.lock_t0 = U.now;
        lock_touch(0, x, y, 0, 0);
        return;
    }
    const bool app_open = U.app >= 0 && U.app_p.target > 0.5f;
    if (nui_overlay_touch(0, x, y, 0, 0)) {
        U.g = G_OVERLAY;            /* avviso, menu o richiesta di NucleoUI: i tocchi sono suoi */
        return;
    }

    if (U.cc.target > 0.5f || U.cc.x > 0.02f) {
        /* Centro di controllo aperto (o in movimento): lo si afferra */
        const float oy = cc_offset();
        const frect_t sl = CC_SLIDER;
        if (U.cc.x > 0.95f && hit((frect_t) { sl.x, sl.y + oy, sl.w, sl.h }, x, y)) {
            U.g = G_CC_SLIDER;
            return;
        }
        for (int i = 0; i < 6; i++) {
            frect_t r = cc_toggle_rect(i);
            r.y += oy;
            if (U.cc.x > 0.95f && hit(r, x, y)) {
                U.press = 200 + i;
                press_begin(&U.cc_scale[i]);
            }
        }
        U.g = G_PENDING;
        U.cc_grab = U.cc.x;
        return;
    }
    /* in orizzontale il bordo alto del pannello e' il lato sinistro: li' ci sono i comandi */
    /* nelle app a schermo intero il centro di controllo si tira dal bordo vero (12 px): sotto
       ci sono i pulsanti dell'app, come "indietro" */
    if (y < (app_open && app_fullscreen(U.app) ? 12 : 26) && !(app_open && app_landscape(U.app))) {
        U.g = G_CC_DRAG;
        U.cc_grab = 0;
        return;
    }
    if (app_open) {
        /* con la tastiera aperta i suoi tasti arrivano ai bordi: indietro dal bordo si spegne, e la chiusura
           dal basso vuole due swipe, come quando l'app ha comandi in fondo (defers_home) */
        const bool kbd = (U.app == APP_SETTINGS && U.sync_on && syncui_keyboard()) ||
                         (EXT[U.app] && EXT[U.app]->keyboard && EXT[U.app]->keyboard()) || NUIOverlayVisible();
        const bool defer = kbd || (EXT[U.app] && EXT[U.app]->defers_home && EXT[U.app]->defers_home());
        U.edge_touch = false;
        if (y > H - 28) {
            if (!defer || U.now < U.home_armed_until) {
                U.home_armed_until = 0;         /* il secondo swipe (o un'app senza comandi in fondo): chiude */
                U.g = G_APP_DISMISS_UP;
                return;
            }
            U.edge_touch = true;                /* il tocco va all'app; uno swipe in su accende la barra */
        }
        if (x < 14 && !kbd) {
            U.g = G_APP_DISMISS_BACK;
            return;
        }
        U.g = G_PENDING;
        if (U.app == APP_SETTINGS && !U.sync_on && !U.dt_on) {
            /* barra della luminosita': sulla manopola si trascina subito, altrove decide il primo movimento */
            const float yrow = SET_ROW_Y(3) - U.settings.pos;
            const float bx = M + 14, bw = W - 2 * M - 28;
            if (y >= yrow && y < yrow + 50 && x >= bx - 12 && x <= bx + bw + 12) {
                const float knob = bx + 3 + (bw - 6) * U.brightness;
                if (fabsf(x - knob) < 18) {
                    U.g = G_SLIDER;
                    U.slider_v0 = U.brightness;
                    U.slider_x0 = x;
                    tune(&U.knob_s, 0.2f, 0.8f);
                    spring_to(&U.knob_s, 1.3f);
                    return;
                }
                U.press = 300;
            }
        }
        app_touch(0, x, y, 0, 0);
        return;
    }
    if (U.app >= 0) {
        U.g = G_SWALLOW;      /* transizione in corso */
        return;
    }
    /* Home: tile premuto, poi si decide tra tocco e scroll */
    for (int i = 0; i < tile_count(); i++) {
        if (hit(tile_on_screen(i), x, y) && y > 24) {
            U.press = i;
            press_begin(&U.tile_scale[i]);
            break;
        }
    }
    U.g = G_PENDING;
}

static void cancel_press(void)
{
    if (U.press == 300) {           /* candidato slider di Settings: niente da rilasciare */
        U.press = -1;
        return;
    }
    if (U.press >= 0 && U.press < TILE_COUNT_MAX) {
        press_end(&U.tile_scale[U.press]);
    } else if (U.press >= 200) {
        press_end(&U.cc_scale[U.press - 200]);
    } else if (U.press >= 100) {
        press_end(&U.btn_scale[U.press - 100]);
    }
    U.press = -1;
}

static void touch_move(float x, float y)
{
    U.last_touch = U.now;
    if (U.g == G_LOCK) {
        lock_touch(1, x, y, 0, 0);
        return;
    }
    if (U.g == G_OVERLAY) {
        nui_overlay_touch(1, x, y, 0, 0);
        return;
    }
    const float dx = x - U.x0, dy = y - U.y0;
    const bool app_open = U.app >= 0 && U.app_p.target > 0.5f;

    if ((U.g == G_PENDING || U.g == G_APP) && U.edge_touch && app_open && dy < -14 && -dy > fabsf(dx) * 1.2f) {
        /* primo swipe dal bordo con comandi in fondo: l'app perde il tocco (niente pressione), la barra si
           accende; il prossimo swipe entro 3 s chiude */
        U.edge_touch = false;
        cancel_press();
        app_touch(3, x, y, 0, 0);
        U.home_armed_until = U.now + 3.0f;
        U.g = G_SWALLOW;
        return;
    }
    if (U.g == G_PENDING && (fabsf(dx) > 6 || fabsf(dy) > 8)) {
        const bool on_slider = U.press == 300;
        cancel_press();
        if (U.cc.target > 0.5f || U.cc.x > 0.02f) {
            U.g = G_CC_DRAG;
        } else if (app_open) {
            if (U.app == APP_SETTINGS && !U.sync_on && !U.dt_on && on_slider && fabsf(dx) >= fabsf(dy)) {
                /* partito sulla barra della luminosita' e mosso in orizzontale: e' lo slider */
                U.press = -1;
                U.g = G_SLIDER;
                U.slider_v0 = U.brightness;
                U.slider_x0 = x;
                tune(&U.knob_s, 0.2f, 0.8f);
                spring_to(&U.knob_s, 1.3f);
            } else if (U.app == APP_SETTINGS && !U.sync_on && !U.dt_on && fabsf(dy) > fabsf(dx)) {
                U.press = -1;
                U.g = G_APP_SCROLL;
                scroller_grab(&U.settings, U.y0);
            } else {
                U.g = G_APP;
            }
        } else {
            U.g = G_HOME_SCROLL;
            scroller_grab(&U.home, U.y0);
        }
    }

    switch (U.g) {
    case G_HOME_SCROLL:
        scroller_drag(&U.home, y);
        break;
    case G_APP_SCROLL:
        scroller_drag(&U.settings, y);
        break;
    case G_CC_DRAG: {
        /* il pannello segue il dito; oltre l'apertura completa diventa elastico */
        const float s = U.cc_grab + dy / H;
        spring_set(&U.cc, s < 0 ? 0 : s);
        break;
    }
    case G_CC_SLIDER: {
        const frect_t sl = CC_SLIDER;
        spring_set(&U.bright_s, clampf((x - sl.x - sl.h / 2) / (sl.w - sl.h), BRIGHT_MIN, 1));
        break;
    }
    case G_APP_DISMISS_UP:
    case G_APP_DISMISS_BACK: {
        /* La finestra rimpicciolisce seguendo il dito */
        const float d = U.g == G_APP_DISMISS_UP ? -dy : dx;
        float p = 1 - (d > 0 ? d : 0) / 260.0f;
        if (p < 0.35f) {
            p = 0.35f - rubberband(0.35f - p, 1.0f) * 0.4f;
        }
        spring_set(&U.app_p, p);
        /* la scheda presa in mano: segue il dito di lato e un po' in verticale */
        spring_set(&U.win_dx, U.g == G_APP_DISMISS_UP ? dx * 0.85f : dx * 0.55f);
        spring_set(&U.win_dy, U.g == G_APP_DISMISS_UP ? dy * 0.3f : dy * 0.6f);
        break;
    }
    case G_SLIDER: {
        /* relativo: il valore si sposta quanto il dito, senza salti */
        const float bw = W - 2 * M - 28 - 6;
        spring_set(&U.bright_s, clampf(U.slider_v0 + (x - U.slider_x0) / bw, BRIGHT_MIN, 1));
        break;
    }
    case G_APP:
        app_touch(1, x, y, 0, 0);
        break;
    default:
        break;
    }
}

static void touch_end(float x, float y, float vx, float vy)
{
    if (U.g == G_LOCK) {
        const bool short_tap = fabsf(x - U.x0) < 10 && fabsf(y - U.y0) < 10 && U.now - U.lock_t0 < 0.5f;
        lock_touch(short_tap ? 2 : 3, x, y, vx, vy);
        U.g = G_NONE;
        return;
    }
    if (U.g == G_OVERLAY) {
        const bool short_tap = fabsf(x - U.x0) < 12 && fabsf(y - U.y0) < 12;
        nui_overlay_touch(short_tap ? 2 : 3, x, y, vx, vy);
        U.g = G_NONE;
        return;
    }
    const bool tap = U.g == G_PENDING;
    switch (U.g) {
    case G_PENDING:
        if (U.cc.target > 0.5f || U.cc.x > 0.02f) {
            /* tocco nel centro di controllo */
            if (U.press >= 200) {
                const int i = U.press - 200;
                cancel_press();
#if NUCLEO_BOARD_ILI9341
                if (i == 0) {
                    open_wifi_page();       /* il Wi-Fi non e' un interruttore: si apre la sua pagina */
                } else if (i != 1) {
                    set_toggle(i, !cc_toggle_state(i));
                }
#else
                set_toggle(i, !cc_toggle_state(i));
#endif
            } else {
                const float oy = cc_offset();
                bool used = false;
                for (int k = 0; k < 3; k++) {
                    const float cx = W / 2 - 28 + k * 28, cy = oy + 286;
                    if (fabsf(x - cx) < 13 && fabsf(y - cy) < 13) {
                        set_accent(k);
                        used = true;
                    }
                }
                if (!used && y > oy + H - 30) {
                    tune(&U.cc, 0.32f, 0.92f);
                    spring_to(&U.cc, 0);
                }
            }
        } else if (U.app >= 0) {
            app_touch(2, x, y, vx, vy);
        } else if (U.press >= 0) {
            const int i = U.press;
            press_end(&U.tile_scale[i]);
            U.press = -1;
            if (i >= 2 && i < TILE_UPTIME) {
                open_app(i, TILE_APP[i - 2]);
            } else if (i >= TILE_FIXED) {
                const nk_app_info_t *l = nk_link(i - TILE_FIXED);
                if (l && nk_launch(l->path, NULL)) {
                    open_app(i, APP_PAR);
                }
            } else {
                open_app(i, APP_SYSTEM);    /* batteria, temperatura e uptime aprono System */
            }
        }
        break;
    case G_HOME_SCROLL:
        scroller_release(&U.home, vy);
        break;
    case G_APP_SCROLL:
        scroller_release(&U.settings, vy);
        break;
    case G_CC_DRAG: {
        /* Proiezione con la velocita': un lancio decide anche a meta' corsa */
        const float vel = vy / H;
        const float projected = U.cc.x + vel * 0.18f;
        tune(&U.cc, 0.34f, 0.9f);
        U.cc.v = vel;
        spring_to(&U.cc, projected > 0.5f ? 1 : 0);
        break;
    }
    case G_APP_DISMISS_UP:
    case G_APP_DISMISS_BACK: {
        const float v = U.g == G_APP_DISMISS_UP ? -vy : vx;
        const float pv = -v / 260.0f;
        /* la scheda parte con la velocita' del dito, verso il tile o di nuovo a tutto schermo */
        U.win_dx.v = U.g == G_APP_DISMISS_UP ? vx * 0.85f : vx * 0.55f;
        U.win_dy.v = U.g == G_APP_DISMISS_UP ? vy * 0.3f : vy * 0.6f;
        if (U.app_p.x + pv * 0.2f < 0.82f) {
            close_app(pv);
        } else {
            tune(&U.app_p, 0.32f, 0.9f);
            tune(&U.win_dx, 0.32f, 0.9f);
            tune(&U.win_dy, 0.32f, 0.9f);
            U.app_p.v = pv;
            spring_to(&U.app_p, 1);
            spring_to(&U.win_dx, 0);
            spring_to(&U.win_dy, 0);
        }
        break;
    case G_SLIDER:
        tune(&U.knob_s, 0.3f, 0.7f);
        spring_to(&U.knob_s, 1);
        break;
    }
    case G_APP:
        app_touch(3, x, y, vx, vy);
        break;
    default:
        break;
    }
    if (!tap) {
        cancel_press();
    }
    if (U.press >= 100 && U.press < 300) {
        app_touch(3, x, y, vx, vy);
    }
    U.g = G_NONE;
}

/* ---------------------------------------------------------------- frame */

uint16_t ui_accent(void)
{
    return accent();
}

bool ui_reduce_motion(void)
{
    return U.reduce_motion;
}

uint32_t ui_accent_rgb(void)
{
    return ACCENTS_RGB[U.accent];
}

/* Pulsante "indietro" delle app: pillola scura, freccia a punti ed etichetta. Torna la larghezza. */
void ui_clock_hm(int *hh, int *mm)
{
    int ss;
    clock_hm(hh, mm, &ss);
}

void ui_date_text(char *b, size_t n)
{
    date_text(b, n);
}

bool ui_standby_ready(void)
{
    return U.standby == 2;
}

void ui_standby_wake(void)
{
    U.standby = 0;
    U.woke = true;
    U.boot_was_down = board_boot_pressed();     /* il BOOT che ha svegliato non rispegne */
}

/* la luce al suo livello, come un telefono: quando il pannello ha gia' la schermata (main.c) */
void ui_standby_light(void)
{
    spring_set(&U.backlight, U.brightness);
    lcd_set_backlight(U.brightness * U.brightness);
}

void ui_switch_app(const app_t *app)
{
    for (int a = 0; a < APP_COUNT; a++) {
        if (EXT[a] == app) {
            U.switch_to = a;
        }
    }
}

void ui_fit(char *s, size_t cap, const font_t *f, float tracking, float max_w)
{
    size_t len = strlen(s);
    if (gfx_text_width(f, s, tracking) <= max_w) {
        return;
    }
    const float dots = gfx_text_width(f, "...", tracking) + tracking;
    /* il prefisso piu' lungo che sta con i puntini, senza tagliare una lettera UTF-8 ne' finire con uno spazio */
    size_t lo = 0, hi = len;
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        const char keep = s[mid];
        s[mid] = 0;
        const bool fits = gfx_text_width(f, s, tracking) + dots <= max_w;
        s[mid] = keep;
        if (fits) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    while (lo > 0 && ((s[lo] & 0xC0) == 0x80 || s[lo - 1] == ' ')) {
        lo--;
    }
    if (lo + 4 > cap) {
        lo = cap > 4 ? cap - 4 : 0;
    }
    memcpy(s + lo, "...", 4);
}

float ui_row_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha, float max_w)
{
    char buf[128], part[24];
    snprintf(buf, sizeof(buf), "%s", s);
    ui_fit(buf, sizeof(buf), f, 0, max_w);
    float adv = 0;
    const size_t n = strlen(buf);
    for (size_t i = 0; i < n; i += sizeof(part) - 1) {
        snprintf(part, sizeof(part), "%s", buf + i);
        adv += gfx_text(x + adv, y, f, part, color, alpha, ALIGN_LEFT, 0);
    }
    return adv;
}

float ui_draw_back(float x, float y, const char *label, float scale, float alpha)
{
    const float tw = gfx_text_width(&font_label, label, 1.0f);
    const float w = 31 + tw, h = UI_BACK_H;
    const float cx = x + w / 2, cy = y + h / 2, sw = w * scale, sh = h * scale;
    gfx_rect(cx - sw / 2, cy - sh / 2, sw, sh, sh / 2, C_TILE2, alpha);
    const float chx = cx - sw / 2 + 12 * scale;
    for (int i = -2; i <= 2; i++) {
        gfx_dot(chx + (i < 0 ? -i : i) * 2.3f * scale, cy + i * 2.3f * scale, 2.7f * scale, C_TEXT, alpha);
    }
    gfx_text(chx + 10 * scale, cy + 4, &font_label, label, C_TEXT, alpha, ALIGN_LEFT, 1.0f);
    return w;
}

bool ui_silent(void)
{
    return U.toggles[2];
}

void ui_set_perf(const perf_t *p)
{
    U.perf = *p;
}

static void prepare_job(void *data)
{
    const app_t *a = *(const app_t *const *) data;
    a->prepare();
}

void ui_init(void)
{
    /* come iOS: il lavoro pesante delle app si prepara prima, fuori dal thread della UI */
    for (int i = 0; i < APP_COUNT; i++) {
        if (EXT[i] && EXT[i]->prepare) {
            rl_async(QOS_UTILITY, prepare_job, &EXT[i], sizeof(EXT[i]));
        }
    }
    memset(&U, 0, sizeof(U));
    parse_build_date();
    U.app = -1;
    U.switch_to = -1;
    spring_init(&U.sync_p, 0, 0.34f, 0.92f);
    spring_init(&U.dt_p, 0, 0.34f, 0.92f);
    lock_init();
    U.press = -1;
    U.boot_t0 = 0.15f;
    scroller_init(&U.home, 0, HOME_CONTENT_H - H);
    for (int i = 0; i < TILE_COUNT_MAX; i++) {       /* anche i collegamenti che arriveranno */
        spring_init(&U.tile_scale[i], 1, 0.35f, 0.6f);
    }
    for (int i = 0; i < 6; i++) {
        spring_init(&U.toggle_t[i], 0, 0.26f, 0.85f);
        spring_init(&U.cc_scale[i], 1, 0.35f, 0.6f);
    }
    for (int i = 0; i < 2; i++) {
        spring_init(&U.btn_scale[i], 1, 0.35f, 0.6f);
        spring_init(&U.sw_t[i], 0, 0.3f, 0.78f);
    }
    /* il tema: dalla flash, gia' giusto al primo frame (la microSD si monta dopo) */
    {
        char ap[8] = "";
        cfg_get("appearance", ap, sizeof(ap));
        U.light = !strcmp(ap, "light");
        spring_init(&U.light_t, U.light ? 1 : 0, 0.3f, 0.78f);
        gfx_set_base_light(U.light);
    }
    U.toggles[0] = U.toggles[1] = true;
    spring_set(&U.toggle_t[0], 1);
    spring_set(&U.toggle_t[1], 1);
    spring_set(&U.toggle_t[5], 1);          /* animazioni attive */
    spring_init(&U.app_p, 0, 0.36f, 0.88f);
    spring_init(&U.home_glow, 0, 0.3f, 0.85f);
    spring_init(&U.cc, 0, 0.34f, 0.9f);
    spring_init(&U.accent_t, 1, 0.5f, 1.0f);
    U.accent_from = U.accent_to = ACCENTS[0];
#ifdef NUCLEO_DEMO
    U.brightness = 1.0f;            /* video e screenshot del prodotto a piena luminosita' */
#else
    U.brightness = 0.8f;
#endif
#if NUCLEO_BOARD_ILI9341
    take_handover();                /* dopo un cambio di profilo: impostazioni e app da riaprire */
#endif
    spring_init(&U.bright_s, U.brightness, 0.3f, 1.0f);
    spring_init(&U.knob_s, 1, 0.3f, 0.7f);
    spring_init(&U.win_dx, 0, 0.34f, 0.9f);
    spring_init(&U.win_dy, 0, 0.34f, 0.9f);
#if NUCLEO_BOARD_ILI9341
    /* dopo un riavvio caldo la luce e' gia' accesa: niente dissolvenza d'accensione */
    spring_init(&U.backlight, lcd_warm() ? U.brightness : 0, 0.6f, 1.0f);
#else
    spring_init(&U.backlight, 0, 0.6f, 1.0f);
#endif
    spring_to(&U.backlight, U.brightness);
#if defined(NUCLEO_LEAK_TEST) && NUCLEO_NET
    lock_skip();
#endif
#if defined(NUCLEO_SPOT_TEST) && NUCLEO_NET
    /* prova: Spotify aperto all'avvio, senza schermata di blocco (copertina e memoria nel log) */
    lock_skip();
    for (int k = 0; k < N_TILE_APPS; k++) {
        if (TILE_APP[k] == APP_SPOTIFY) {
            s_reopen.app = APP_SPOTIFY;
            s_reopen.tile = (int8_t) (2 + k);
        }
    }
#endif
}

#if defined(NUCLEO_LEAK_TEST) && NUCLEO_NET
/*
 * Prova delle perdite di memoria nel profilo Rete: Spotify, Terminale e pagina Wi-Fi, tre giri
 * ciascuna (aperta 7 s, poi chiusa); a fine giro, con i servizi gia' spenti, la RAM a riposo.
 * Se cala di giro in giro, qualcosa resta allocato.
 */
static void leak_test(float now)
{
    static const char *NAMES[3] = { "Spotify", "Terminale", "pagina Wi-Fi" };
    static int step = -1;
    static float t0;
    static int phase;
    if (step < 0) {
        if (now < 6) {
            return;
        }
        ESP_LOGI("perdite", "inizio: RAM libera %u (blocco %u)", (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        step = 0;
        t0 = now;
        phase = 0;
    }
    if (step >= 9) {
        /* le connessioni chiuse restano in TIME_WAIT 120 s: l'ultima misura le aspetta */
        if (step == 9 && now - t0 > 100) {
            ESP_LOGI("perdite", "fine, 100 s dopo: RAM libera %u (blocco %u)",
                     (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            step = 10;
        }
        return;
    }
    const int app = step / 3;
    const float t = now - t0;
    if (phase == 0) {
        const int a = app == 0 ? APP_SPOTIFY : app == 1 ? APP_TERMINAL : APP_SETTINGS;
        for (int k = 0; k < N_TILE_APPS; k++) {
            if (TILE_APP[k] == a) {
                open_app_here(2 + k, a);
            }
        }
        phase = 1;
    } else if (phase == 1 && app == 2 && t > 1.0f) {
        sync_page(true);
        phase = 2;
    } else if ((phase == 1 || phase == 2) && t > 7.0f) {
        if (phase == 2) {
            sync_page(false);
        }
        close_app(0);
        phase = 3;
    } else if (phase == 3 && t > 13.5f) {
        ESP_LOGI("perdite", "%s, giro %d: RAM libera %u (blocco %u, minimo dall'avvio %u)", NAMES[app], step % 3 + 1,
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
        step++;
        t0 = now;
        phase = 0;
    }
}
#endif

/* collegamento tenuto premuto nella home: il suo menu */
static int s_link_menu = -1;

static void link_menu_done(int index, void *ctx)
{
    (void) ctx;
    const int i = s_link_menu;
    s_link_menu = -1;
    const nk_app_info_t *l = nk_link(i);
    if (index == 0 && l && nk_launch(l->path, NULL)) {
        open_app(TILE_FIXED + i, APP_PAR);
    } else if (index == 1) {
        nk_link_remove(i);
    }
}

static void link_hold(void)
{
    static float t0;
    static int pressed = -1;
    if (U.press != pressed) {
        pressed = U.press;
        t0 = U.now;
    }
    if (U.g == G_PENDING && U.app < 0 && pressed >= TILE_FIXED && pressed < tile_count() && U.now - t0 > 0.5f) {
        const int i = pressed - TILE_FIXED;
        const nk_app_info_t *l = nk_link(i);
        cancel_press();
        pressed = -1;
        U.g = G_SWALLOW;
        if (l) {
            static const char *const ITEMS[] = { "Open", "Remove from Home" };
            s_link_menu = i;
            const frect_t r = tile_on_screen(TILE_FIXED + i);
            NUIContextMenuPresent(l->man.name, ITEMS, 2, 1u << 1, 0, r.y + r.h / 2, link_menu_done, NULL);
        }
    }
}

/* qualcosa che si guarda senza toccare (un film): niente blocco ne' standby per inattivita' */
void ui_keep_awake(void)
{
    U.last_touch = U.now;
}

void ui_go_home(void)
{
    if (U.app >= 0) {
        close_app(0);
    }
}

void ui_frame(float now, float dt, const touch_state_t *t)
{
    nui_overlay_frame(now, dt);
    link_hold();
    U.home.max = HOME_CONTENT_H - H > 0 ? HOME_CONTENT_H - H : 0;
#if defined(NUCLEO_LEAK_TEST) && NUCLEO_NET
    leak_test(now);
#endif
#if NUCLEO_BOARD_ILI9341
    if (s_sw.pending) {
        do_switch();                /* all'inizio del frame: il bus e' fermo dopo lcd_wait_idle */
    }
    if (s_reopen.app >= 0 && now > U.boot_t0) {
        const int a = s_reopen.app, tile = s_reopen.tile, page = s_reopen.page;
        s_reopen.app = -1;
        open_app_here(tile, a);
        if (a == APP_SETTINGS && page == 1) {
            sync_page(true);
        }
    }
#endif
    U.now = now;
    U.dt = dt;

    /* Input: nuovi campioni del touch */
    if (t->seq != U.last_seq) {
        U.last_seq = t->seq;
        const float ts = t->t_us / 1e6f;
        if (t->down && !U.down) {
            /* il gesto parte da dove il dito si e' appoggiato, non da dove e' arrivato al frame */
            U.down = true;
            U.x0 = t->x0;
            U.y0 = t->y0;
            U.x = t->x;
            U.y = t->y;
            U.t0 = ts;
            vtrack_reset(&U.vt);
            vtrack_add(&U.vt, ts, t->x, t->y);
            touch_begin(t->x0, t->y0);
        } else if (t->down) {
            /* i campioni grezzi servono alla velocita' del lancio */
            U.x = t->x;
            U.y = t->y;
            vtrack_add(&U.vt, ts, t->x, t->y);
        } else if (U.down) {
            U.down = false;
            float vx, vy;
            vtrack_velocity(&U.vt, &vx, &vy);
            touch_end(U.x, U.y, vx, vy);
        }
    }

    /* un'app ha chiesto di passare a un'altra (File che apre una foto, un brano, un video) */
    if (U.switch_to >= 0) {
        const int a = U.switch_to;
        U.switch_to = -1;
        if (U.app >= 0 && U.app != a && EXT[U.app]) {
            EXT[U.app]->close();
        }
        for (int k = 0; k < N_TILE_APPS; k++) {
            if (TILE_APP[k] == a) {
                U.app_tile = 2 + k;
            }
        }
        U.app = a;
        U.app_from = tile_on_screen(U.app_tile);
        if (EXT[a]) {
            EXT[a]->open();
        }
        spring_to(&U.app_p, 1);
        if (U.down) {
            U.g = G_SWALLOW;            /* il resto del gesto non va all'app nuova */
        }
    }

    /* blocco: pulsante BOOT, inattivita' (non mentre si guarda un video) */
    if (U.woke) {
        U.woke = false;
        U.last_touch = now;
        U.woke_t = now;
    }
    if (U.woke_t > 0 && now - U.woke_t > 0.35f) {
        U.woke_t = 0;
        lock_motion(true);
    }
    if (t->down) {
        U.last_touch = now;
        if (U.standby == 1) {
            U.standby = 0;          /* toccato mentre la luce si spegneva: resta acceso */
            lock_motion(true);
        }
    }
    const bool boot_down = board_boot_pressed();
    if (boot_down && !U.boot_was_down) {
        lock_now();
#if NUCLEO_BOARD_ILI9341
        if (!U.standby) {
            U.standby = 1;          /* come il tasto di accensione: blocca e spegne */
            lock_motion(false);
        }
#endif
    }
    U.boot_was_down = boot_down;
#if NUCLEO_BOARD_ILI9341 && !defined(NUCLEO_WIFI_SET)
    /* qualche secondo sulla schermata di blocco senza tocchi: si spegne davvero (main.c, standby). Non nella
       build di servizio delle reti: la radio deve restare accesa per provare il collegamento */
    if (!U.standby && lock_covers() && now - U.last_touch > STANDBY_S) {
        U.standby = 1;
        lock_motion(false);         /* la nuvola rallenta mentre la luce si spegne */
    }
#endif
    if (!lock_active() && lock_autolock_s() > 0 && now - U.last_touch > lock_autolock_s() &&
        U.app != APP_VIDEO && !U.down) {
        lock_now();
    }
    lock_frame(now, dt);
    if (lock_just_unlocked()) {
        U.boot_t0 = now;            /* la home rientra con la cascata dell'accensione */
    }

    audio_set_mute(U.toggles[2]);       /* "Silent" nel centro di controllo */

    /* Il dito segue lo schermo: una posizione per frame, ricampionata all'istante del frame */
    if (U.down && t->down) {
        touch_move(t->rx, t->ry);
    }

    /* Fisica */
    scroller_step(&U.home, dt);
    if (U.app == APP_SETTINGS) {
        scroller_step(&U.settings, dt);
    }
    for (int i = 0; i < tile_count(); i++) {
        spring_step(&U.tile_scale[i], dt);
    }
    for (int i = 0; i < 6; i++) {
        spring_step(&U.toggle_t[i], dt);
        spring_step(&U.cc_scale[i], dt);
    }
    for (int i = 0; i < 2; i++) {
        spring_step(&U.btn_scale[i], dt);
        spring_step(&U.sw_t[i], dt);
    }
    spring_step(&U.light_t, dt);
    spring_step(&U.knob_s, dt);
    spring_step(&U.bright_s, dt);
#if NUCLEO_BOARD_ILI9341
    if (U.cc.x > 0.001f) {
        spring_to(&U.toggle_t[0], cc_toggle_state(0) ? 1 : 0);     /* il riquadro Wi-Fi segue la radio */
        spring_to(&U.toggle_t[1], 0);
    }
#endif
    spring_step(&U.sync_p, dt);
    if (U.sync_on || U.sync_p.x > 0.001f) {
        syncui_frame(now, dt);
    }
    spring_step(&U.dt_p, dt);
    if (U.dt_on || U.dt_p.x > 0.001f) {
        dtpage_frame(now, dt);
    }
    clock_tick();
    U.brightness = U.bright_s.x;
    if (U.g != G_APP_DISMISS_UP && U.g != G_APP_DISMISS_BACK) {
        spring_step(&U.win_dx, dt);
        spring_step(&U.win_dy, dt);
        spring_step(&U.app_p, dt);
        /* la barra accesa dal primo swipe si spegne da sola dopo 3 s */
        spring_to(&U.home_glow, U.now < U.home_armed_until ? 1 : 0);
        spring_step(&U.home_glow, dt);
        if (U.app >= 0 && U.app_p.target == 0 && !spring_moving(&U.app_p)) {
            if (EXT[U.app]) {
                EXT[U.app]->close();
            }
            if (U.app == APP_SETTINGS && U.sync_on) {
                sync_page(false);
                spring_set(&U.sync_p, 0);
            }
            if (U.app == APP_SETTINGS && U.dt_on) {
                dt_page(false);
                spring_set(&U.dt_p, 0);
            }
            U.app = -1;
            U.nripple = 0;
        }
    }
    if (U.g != G_CC_DRAG) {
        spring_step(&U.cc, dt);
    }
    spring_step(&U.accent_t, dt);
    if (U.app >= 0 && EXT[U.app]) {
        if (app_ready(U.app)) {
            EXT[U.app]->frame(now, dt);
        } else {
            app_wait_memory(now);
        }
    }
    while (U.nripple && U.now - U.ripples[0].t > 3.0f) {
        memmove(&U.ripples[0], &U.ripples[1], (U.nripple - 1) * sizeof(U.ripples[0]));
        U.nripple--;
    }

    /* Retroilluminazione: accensione dolce, poi segue la luminosita' */
#if NUCLEO_BL_TEST
    U.brightness = ((int) (now / 5) & 1) ? 1.0f : 0.5f;     /* prova: 50% e 100% ogni 5 s */
#endif
    if (now > U.boot_t0) {
        spring_to(&U.backlight, U.standby ? 0 : U.brightness);
    }
    if (spring_step(&U.backlight, dt) || U.backlight.x != U.backlight.target) {
        lcd_set_backlight(U.backlight.x * U.backlight.x);    /* percezione ~ quadratica */
    }
    if (U.standby == 1 && U.backlight.x < 0.02f) {
        lcd_set_backlight(0);
        U.standby = 2;
    }

    /* Scena: il tema del sistema, il fondo come quello che copre lo schermo */
    gfx_begin();
    gfx_set_light(U.light);
    {
        const bool full_app = U.app >= 0 && U.app_p.x >= 0.999f && !lock_covers();
        gfx_set_base_light(full_app ? app_light(U.app) : U.light);
    }
    if (lock_covers()) {
        lock_draw();                /* la schermata di blocco copre tutto: sotto non si disegna */
        return;
    }
    const float p = U.app >= 0 ? clampf(U.app_p.x, 0, 1) : 0;
    const bool covered = U.app >= 0 && p >= 0.999f && !U.reduce_motion;
    if (!covered) {
        if (U.app >= 0 && U.app_p.x > 0.001f && !U.reduce_motion) {
            /*
             * Sotto la finestra opaca la home non si vede: la si disegna solo nelle
             * quattro fasce intorno (gli angoli arrotondati restano nelle fasce sopra
             * e sotto). Le fasce non si sovrappongono: la trasparenza non si somma.
             */
            frect_t r;
            float radius;
            app_window(&r, &radius);
            const float ext = radius * 1.25f + 1;
            const int ty = (int) fceil(r.y + ext), by = (int) ffloor(r.y + r.h - ext);
            const int lx = (int) fceil(r.x), rx = (int) ffloor(r.x + r.w);
            const int band[4][4] = {
                { 0, 0, W, ty }, { 0, by > ty ? by : ty, W, H }, { 0, ty, lx, by }, { rx > lx ? rx : lx, ty, W, by },
            };
            for (int k = 0; k < 4; k++) {
                if (band[k][2] > band[k][0] && band[k][3] > band[k][1]) {
                    gfx_base_clip(band[k][0], band[k][1], band[k][2], band[k][3]);
                    draw_home(1.0f - 0.55f * p);
                    draw_status_bar(1.0f - 0.55f * p, true);
                }
            }
            gfx_base_noclip();
        } else {
            draw_home(1.0f - 0.55f * p);
            draw_status_bar(1.0f - 0.55f * p, true);
        }
    }
    draw_app();
    /* sopra l'app la barra di stato e gli avvisi di NucleoUI hanno il suo aspetto */
    gfx_set_light(U.app >= 0 ? app_light(U.app) : U.light);
    if (covered && !app_fullscreen(U.app)) {
        draw_status_bar(1, false);
    }
    nui_overlay_draw(0, 0);         /* avvisi, menu e richieste di NucleoUI, sopra l'app (o la home) */
    gfx_set_light(U.light);
    draw_cc();
    draw_hud();
    lock_draw();
}
