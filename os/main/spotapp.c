/*
 * Nucleo - app Spotify (telecomando con le API ufficiali, vedi spotify.h)
 *
 * In riproduzione: copertina, titolo che scorre, artista, barra trascinabile, precedente,
 * play/pausa, successivo. In alto la pillola del dispositivo su cui suona: un tocco apre il
 * pannello "PLAY ON" con il volume e gli altri dispositivi (telefono, computer, casse Spotify
 * Connect, Nucleo stesso se e' acceso come altoparlante): toccandone uno l'ascolto passa li'.
 * Da li' si arriva anche a una cassa Bluetooth: tramite il telefono o il computer che la usa.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "nucleo_cfg.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "media.h"
#include "spotify.h"
#include "apps.h"
#include "nk.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
#define M 8
#define COVER_X ((W - SPOT_COVER) / 2)
#define COVER_Y 46
#define TITLE_Y 202
#define BAR_Y 233
#define CTRL_Y 278
#define SHEET_ROW_Y0 112.0f
#define SHEET_ROW_H 44.0f
#define LIST_Y0 48.0f
#define LIST_H 52.0f
#define LIST_GAP 4.0f
#define SP_GREEN HEX(0x1ED760)      /* il verde di Spotify: in quest'app al posto del colore d'accento */
#define LIB_BTN_X (W - M - 15.0f)   /* pulsante delle playlist, in alto a destra */
#define LIB_BTN_Y 25.0f

enum { G_NONE, G_BTN, G_SCRUB, G_DEVICE_PILL, G_SHEET_ROW, G_SHEET_BACK, G_VOLUME, G_SHEET_BTN, G_LIB_BTN, G_LIST_ROW,
       G_LIST_SCROLL, G_LIST_BACK, G_IDLE_LIB };

typedef struct {
    float now;
    spot_state_t st;
    int g, btn, row;
    spring_t btn_s[3], pill_s, back_s, row_s, knob, sheet, play_s;
    float pill_w, back_w;
    float scrub;                    /* 0..1 durante il trascinamento */
    float vol;                      /* 0..1 durante il trascinamento del volume */
    bool vol_drag;
    int optimistic;                 /* -1 nessuno, 0 pausa, 1 play: si mostra subito, lo stato arriva dopo */
    float optimistic_until;
    float seek_until;
    uint32_t seek_ms;
    float title_t;
    char shown_title[96];
    /* volume: si manda mentre si trascina (al massimo ogni 400 ms) e si tiene quello scelto finche'
       Spotify non lo conferma, invece di tornare al vecchio per qualche secondo */
    int vol_set;                    /* -1 nessuno */
    float vol_set_until, vol_sent_at;
    /* playlist */
    spring_t lib, lib_btn_s, idle_btn_s;
    scroller_t list;
    spot_playlists_t pl;
    float x0, y0;
    int played_row;                 /* toccata ora: si evidenzia subito */
    float played_until;
    /* copertina mostrata: quella che arriva, quella che se ne va, e la dissolvenza fra le due */
    const uint16_t *cov_cur, *cov_prev;
    const uint16_t *cov_cur_b[SPOT_COVER_BANDS], *cov_prev_b[SPOT_COVER_BANDS];
    bool cover_hidden;
    uint32_t cov_ver;
    float cov_t;
} spotui_t;
/* lo stato dell'interfaccia di Spotify: allocato all'apertura, liberato dopo la chiusura */
static spotui_t *SUI;
#define S (*SUI)
static bool SUI_open;

static void SUI_free(void *ctx)
{
    (void) ctx;
    if (!SUI_open && SUI) {
        heap_caps_free(SUI);
        SUI = NULL;
    }
}

static bool SUI_alloc(void)
{
    SUI_open = true;
    if (SUI) {
        return true;
    }
    SUI = heap_caps_calloc(1, sizeof(spotui_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!SUI) {
        return false;
    }
    S.optimistic = -1;
    S.vol_set = -1;
    S.played_row = -1;
    S.cov_t = 1;
    return true;
}

/* dopo l'animazione di chiusura (che disegna ancora): la RAM torna libera */
static void SUI_release_later(void)
{
    SUI_open = false;
    NFMainThread.dispatchAfter(900, SUI_free, NULL);
}

/* ---------------------------------------------------------------- utilita' */

static float long_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha)
{
    char part[24];
    float adv = 0;
    const size_t n = strlen(s);
    for (size_t i = 0; i < n; i += sizeof(part) - 1) {
        snprintf(part, sizeof(part), "%s", s + i);
        adv += gfx_text(x + adv, y, f, part, color, alpha, ALIGN_LEFT, 0);
    }
    return adv;
}

static float long_width(const font_t *f, const char *s)
{
    char part[24];
    float w = 0;
    const size_t n = strlen(s);
    for (size_t i = 0; i < n; i += sizeof(part) - 1) {
        snprintf(part, sizeof(part), "%s", s + i);
        w += gfx_text_width(f, part, 0);
    }
    return w;
}

static void marquee(float x, float y, float w, const font_t *f, const char *s, uint16_t color, float alpha, float t)
{
    const float tw = long_width(f, s);
    if (tw <= w) {
        long_text(x + (w - tw) / 2, y, f, s, color, alpha);
        return;
    }
    const float gap = 36, span = tw + gap, speed = 28;
    const float cycle = 2.5f + span / speed;
    const float u = fmodf(t, cycle);
    const float off = u < 2.5f ? 0 : (u - 2.5f) * speed;
    gfx_clip(x, y - f->ascent - 2, x + w, y + f->descent + 2);
    long_text(x - off, y, f, s, color, alpha);
    long_text(x - off + span, y, f, s, color, alpha);
    gfx_noclip();
}

static void fmt_time(char *b, int n, uint32_t ms, bool minus)
{
    const int t = (int) (ms / 1000);
    snprintf(b, n, "%s%d:%02d", minus ? "-" : "", t / 60, t % 60);
}

static void icon_play(float cx, float cy, float s, uint16_t c, float a)
{
    gfx_tri(cx - 6 * s, cy - 9 * s, cx - 6 * s, cy + 9 * s, cx + 10 * s, cy, c, a, 7);
}

static void icon_pause(float cx, float cy, float s, uint16_t c, float a)
{
    gfx_rect(cx - 8 * s, cy - 9 * s, 5.5f * s, 18 * s, 1.5f * s, c, a);
    gfx_rect(cx + 2.5f * s, cy - 9 * s, 5.5f * s, 18 * s, 1.5f * s, c, a);
}

static void icon_skip(float cx, float cy, float s, bool next, uint16_t c, float a)
{
    const float d = next ? 1 : -1;
    gfx_tri(cx - 7 * d * s, cy - 8 * s, cx - 7 * d * s, cy + 8 * s, cx + 6 * d * s, cy, c, a, 7);
    gfx_rect(next ? cx + 6 * s : cx - 9 * s, cy - 8 * s, 3 * s, 16 * s, 1 * s, c, a);
}

/* tre barre a punti: il segno dell'app, e il dispositivo attivo nell'elenco */
static void bars(float x, float y, float s, uint16_t c, float a, float t, bool live)
{
    for (int k = 0; k < 3; k++) {
        const float v = live ? 0.35f + 0.65f * (0.5f + 0.5f * fsin(t * 7.0f + k * 1.9f)) : 0.45f;
        const float bh = (4 + 12 * v) * s;
        gfx_rect(x + k * 6 * s, y - bh, 3.5f * s, bh, 1.5f * s, c, a);
    }
}

typedef struct {
    const uint16_t *px;
    const uint16_t *band[SPOT_COVER_BANDS];     /* ESP32: le fasce di SPOT_COVER_BAND_ROWS righe */
    int x, y;
    int a;                          /* opacita' 0..32: sotto c'e' gia' quello che e' stato disegnato */
} blit_t;

static blit_t s_cover_blit[2];      /* la copertina che se ne va e quella che arriva */

/* RGB565 (ordine normale) sparso in 32 bit, per miscelare i tre canali con una moltiplicazione */
static inline uint32_t spread565(uint16_t c)
{
    return (c | ((uint32_t) c << 16)) & 0x07E0F81FU;
}

/* pixel della copertina (ordine del pannello) su quello che c'e' sotto, con opacita' a (0..32) */
static inline uint16_t HOT_IRAM over(uint16_t fg_px, uint16_t bg_px, int a)
{
    const uint32_t fg = spread565(__builtin_bswap16(fg_px)), bg = spread565(__builtin_bswap16(bg_px));
    const uint32_t o = ((fg * a + bg * (32 - a)) >> 5) & 0x07E0F81FU;
    return __builtin_bswap16((uint16_t) (o | (o >> 16)));
}

static void HOT_IRAM cover_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    const blit_t *b = ctx;
    const int cx0 = x0 > b->x ? x0 : b->x, cx1 = x1 < b->x + SPOT_COVER ? x1 : b->x + SPOT_COVER;
    const int ry0 = y0 > b->y ? y0 : b->y, ry1 = y1 < b->y + SPOT_COVER ? y1 : b->y + SPOT_COVER;
#if NUCLEO_FULL
    if (b->a >= 32) {
        for (int y = ry0; cx0 < cx1 && y < ry1; y++) {
            memcpy(buf + (y - by0) * stride + (cx0 - bx0), b->px + (y - b->y) * SPOT_COVER + (cx0 - b->x),
                   (cx1 - cx0) * 2);
        }
        return;
    }
    for (int y = ry0; cx0 < cx1 && y < ry1; y++) {
        uint16_t *d = buf + (y - by0) * stride + (cx0 - bx0);
        const uint16_t *s = b->px + (y - b->y) * SPOT_COVER + (cx0 - b->x);
        for (int x = cx0; x < cx1; x++, d++, s++) {
            *d = over(*s, *d, b->a);
        }
    }
#else
    /* ESP32: la copertina puo' stare nella IRAM, che si legge solo a parole da 32 bit (due pixel), e sta
       in fasce di SPOT_COVER_BAND_ROWS righe */
    for (int y = ry0; cx0 < cx1 && y < ry1; y++) {
        uint16_t *d = buf + (y - by0) * stride + (cx0 - bx0);
        const int ly = y - b->y;
        const volatile uint32_t *w = (const volatile uint32_t *) b->band[ly / SPOT_COVER_BAND_ROWS];
        const int row = (ly % SPOT_COVER_BAND_ROWS) * SPOT_COVER;
        for (int x = cx0 - b->x; x < cx1 - b->x; x++, d++) {
            const uint32_t v = w[(row + x) >> 1];
            const uint16_t px = (uint16_t) ((x & 1) ? v >> 16 : v);
            *d = b->a >= 32 ? px : over(px, *d, b->a);
        }
    }
#endif
}

static bool playing(void)
{
    return S.optimistic >= 0 && S.now < S.optimistic_until ? S.optimistic == 1 : S.st.playing;
}

static uint32_t position_ms(void)
{
    if (S.now < S.seek_until) {
        return S.seek_ms;
    }
    uint32_t p = S.st.progress_ms;
    if (S.st.playing) {
        p += (uint32_t) ((esp_timer_get_time() - S.st.sampled_us) / 1000);
    }
    return S.st.duration_ms && p > S.st.duration_ms ? S.st.duration_ms : p;
}

/* ---------------------------------------------------------------- disegno */

static void center_msg(float ox, float oy, const char *big, const char *small, const char *small2)
{
    gfx_dottext(ox + W / 2, oy + 150, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
    if (small) {
        gfx_text(ox + W / 2, oy + 192, &font_label, small, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
    }
    if (small2) {
        gfx_text(ox + W / 2, oy + 208, &font_label, small2, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
    }
}

static void draw_device_pill(float ox, float oy, const char *label)
{
    /* nome del dispositivo in ASCII maiuscolo, accorciato con i puntini se supera lo spazio fino al
       pulsante delle playlist */
    char up[48];
    media_fold(label, false, up, sizeof(up));
    for (char *c = up; *c; c++) {
        *c = (char) (*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
    }
    up[23] = 0;
    ui_fit(up, sizeof(up), &font_label, 1.0f, LIB_BTN_X - 15 - 8 - M - 34);
    const float tw = gfx_text_width(&font_label, up, 1.0f);
    const float w = 34 + tw, h = 26, s = S.pill_s.x, x = ox + M, y = oy + 12;
    S.pill_w = w;
    gfx_rect(x + w * (1 - s) / 2, y + h * (1 - s) / 2, w * s, h * s, h * s / 2, C_TILE2, 1);
    bars(x + 9, y + 20, 0.7f, SP_GREEN, 1, S.now, playing());
    gfx_text(x + 27, y + 17, &font_label, up, C_TEXT, 1, ALIGN_LEFT, 1.0f);
}

/* tre righe di punti: le playlist */
static void draw_lib_button(float ox, float oy)
{
    const float s = S.lib_btn_s.x, cx = ox + LIB_BTN_X, cy = oy + LIB_BTN_Y;
    gfx_dot(cx, cy, 30 * s, C_TILE2, 1);
    for (int r = -1; r <= 1; r++) {
        gfx_dot(cx - 6 * s, cy + r * 5 * s, 2.4f * s, SP_GREEN, 1);
        for (int k = 0; k < 3; k++) {
            gfx_dot(cx - 1 * s + k * 3.2f * s, cy + r * 5 * s, 2.2f * s, C_TEXT, 1);
        }
    }
}

static void draw_player(float ox, float oy)
{
    const uint16_t acc = SP_GREEN;
    draw_device_pill(ox, oy, S.st.device[0] ? S.st.device : "DEVICES");
    draw_lib_button(ox, oy);

    /*
     * Copertina. Al cambio la vecchia sfuma e la nuova entra sfumando: con due immagini (S3, due
     * buffer) e' una dissolvenza incrociata; sull'ESP32 il buffer e' uno solo, la vecchia sparisce
     * nel riquadro di sfondo prima che la nuova venga scritta (spotify_lite.c aspetta) e poi entra.
     */
    const float ct = clampf(S.cov_t, 0, 1), ease = ct * ct * (3 - 2 * ct);
    const int covx = (int) lroundf(ox) + COVER_X, covy = (int) lroundf(oy) + COVER_Y;
    if (!S.cov_cur || S.cov_prev || ease < 1) {
        gfx_rect(ox + COVER_X, oy + COVER_Y, SPOT_COVER, SPOT_COVER, 10, C_TILE, 1);
        bars(ox + W / 2 - 16, oy + COVER_Y + SPOT_COVER / 2 + 16, 2.0f, C_TEXT3, 1, 0, false);
    }
    const blit_t *layers[2] = { NULL, NULL };
    if (S.cov_prev) {
        const int a = S.cov_cur ? 32 : (int) lroundf((1 - ease) * 32);
        s_cover_blit[0] = (blit_t) { .px = S.cov_prev, .x = covx, .y = covy, .a = a };
        memcpy(s_cover_blit[0].band, S.cov_prev_b, sizeof(S.cov_prev_b));
        layers[0] = a > 0 ? &s_cover_blit[0] : NULL;
    }
    if (S.cov_cur) {
        const int a = (int) lroundf(ease * 32);
        s_cover_blit[1] = (blit_t) { .px = S.cov_cur, .x = covx, .y = covy, .a = a };
        memcpy(s_cover_blit[1].band, S.cov_cur_b, sizeof(S.cov_cur_b));
        layers[1] = a > 0 ? &s_cover_blit[1] : NULL;
    }
    for (int k = 0; k < 2; k++) {
        if (layers[k]) {
            /* la versione cambia con l'opacita': durante la dissolvenza la zona si ridisegna */
            gfx_custom(covx, covy, SPOT_COVER, SPOT_COVER, cover_raster, (void *) layers[k],
                       S.st.cover_ver * 64u + (uint32_t) layers[k]->a * 2u + (uint32_t) k);
        }
    }

    char t[96], a[96];
    media_fold(S.st.title, false, t, sizeof(t));
    media_fold(S.st.artist, false, a, sizeof(a));
    if (strcmp(t, S.shown_title)) {
        snprintf(S.shown_title, sizeof(S.shown_title), "%s", t);
        S.title_t = S.now;
    }
    marquee(ox + M + 4, oy + TITLE_Y, W - 2 * M - 8, &font_body, t, C_TEXT, 1, S.now - S.title_t);
    marquee(ox + M + 4, oy + TITLE_Y + 17, W - 2 * M - 8, &font_label, a, C_TEXT2, 1, S.now - S.title_t);

    /* barra */
    const float bx = ox + M + 6, bw = W - 2 * M - 12, k = S.knob.x;
    const uint32_t dur = S.st.duration_ms;
    const uint32_t pos = S.g == G_SCRUB ? (uint32_t) (S.scrub * dur) : position_ms();
    const float f = dur ? clampf((float) pos / dur, 0, 1) : 0;
    const float th = 4 + 2 * k;
    gfx_rect(bx, oy + BAR_Y - th / 2, bw, th, th / 2, C_TILE2, 1);
    gfx_rect(bx, oy + BAR_Y - th / 2, fmaxf(bw * f, th), th, th / 2, acc, 1);
    gfx_dot(bx + bw * f, oy + BAR_Y, 8 + 8 * k, C_TEXT, 1);
    char tl[16], tr[16];
    fmt_time(tl, sizeof(tl), pos, false);
    fmt_time(tr, sizeof(tr), dur > pos ? dur - pos : 0, true);
    gfx_text(bx, oy + BAR_Y + 17, &font_label, tl, C_TEXT2, 1, ALIGN_LEFT, 0.6f);
    gfx_text(bx + bw, oy + BAR_Y + 17, &font_label, tr, C_TEXT2, 1, ALIGN_RIGHT, 0.6f);

    /* comandi */
    const float cx[3] = { W / 2.0f - 50, W / 2.0f, W / 2.0f + 50 };
    for (int i = 0; i < 3; i++) {
        const float s = S.btn_s[i].x, x = ox + cx[i], y = oy + CTRL_Y;
        if (i == 1) {
            gfx_dot(x, y, 52 * s, acc, 1);
            const uint16_t fg = C_BG;
            const float p = S.play_s.x;
            if (p < 0.98f) {
                icon_play(x + 2, y, s * (1 - p * 0.4f), fg, 1 - p);
            }
            if (p > 0.02f) {
                icon_pause(x, y, s * (0.6f + p * 0.4f), fg, p);
            }
        } else {
            icon_skip(x, y, s, i == 2, C_TEXT, 1);
        }
    }
}

static void draw_sheet(float ox, float oy, float p)
{
    const uint16_t acc = SP_GREEN;
    const float y0 = oy + (1 - p) * H;
    gfx_rect(ox, y0, W, H, 0, C_BG, 1);
    S.back_w = ui_draw_back(ox + M, y0 + 12, "PLAYER", S.back_s.x, 1);
    gfx_dottext(ox + M + 4, y0 + 56, 2.4f, 1.9f, "PLAY ON", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
    /* volume del dispositivo attivo */
    const int vol = S.vol_drag ? (int) lroundf(S.vol * 100) : (S.vol_set >= 0 ? S.vol_set : S.st.volume);
    const float vx = ox + M + 6, vw = W - 2 * M - 12, vy = y0 + 92;
    if (vol >= 0 && S.st.status == SPOT_ACTIVE) {
        gfx_rect(vx, vy - 3, vw, 6, 3, C_TILE2, 1);
        gfx_rect(vx, vy - 3, fmaxf(vw * vol / 100.0f, 6), 6, 3, C_TEXT, 1);
        gfx_dot(vx + vw * vol / 100.0f, vy, 14, C_TEXT, 1);
        char v[12];
        snprintf(v, sizeof(v), "%d", vol);
        gfx_text(ox + W - M - 6, vy - 10, &font_label, v, C_TEXT2, 1, ALIGN_RIGHT, 0.6f);
    } else {
        gfx_text(vx, vy + 4, &font_label, "VOLUME NOT AVAILABLE", C_TEXT3, 1, ALIGN_LEFT, 0.6f);
    }
    if (!S.st.ndev) {
        gfx_text(ox + W / 2, y0 + 170, &font_label, "NO DEVICES ONLINE", C_TEXT2, 1, ALIGN_CENTER, 0.8f);
        gfx_text(ox + W / 2, y0 + 188, &font_label, "OPEN SPOTIFY ON A PHONE", C_TEXT3, 1, ALIGN_CENTER, 0.6f);
        gfx_text(ox + W / 2, y0 + 202, &font_label, "OR A COMPUTER", C_TEXT3, 1, ALIGN_CENTER, 0.6f);
        return;
    }
    for (int i = 0; i < S.st.ndev; i++) {
        const spot_device_t *d = &S.st.dev[i];
        const float y = y0 + SHEET_ROW_Y0 + i * (SHEET_ROW_H + 4);
        if (y > oy + H) {
            break;
        }
        const float sc = i == S.row && S.g == G_SHEET_ROW ? S.row_s.x : 1;
        const float rw = (W - 2 * M) * sc, rh = SHEET_ROW_H * sc;
        gfx_rect(ox + W / 2 - rw / 2, y + SHEET_ROW_H / 2 - rh / 2, rw, rh, 12 * sc, C_TILE, 1);
        char nm[40], ty[20];
        media_fold(d->name, false, nm, sizeof(nm));
        /* il nome si ferma prima delle barre del dispositivo che suona */
        ui_fit(nm, sizeof(nm), &font_body, 0, (d->active ? W - M - 26 - 6 : W - M - 12) - (M + 12));
        snprintf(ty, sizeof(ty), "%.15s", d->type);
        for (char *c = ty; *c; c++) {
            *c = (char) (*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
        }
        gfx_text(ox + M + 12, y + 19, &font_body, nm, d->active ? acc : C_TEXT, 1, ALIGN_LEFT, 0);
        gfx_text(ox + M + 12, y + 35, &font_label, ty, C_TEXT2, 1, ALIGN_LEFT, 0.6f);
        if (d->active) {
            bars(ox + W - M - 26, y + SHEET_ROW_H / 2 + 8, 1.0f, acc, 1, S.now, playing());
        }
    }
}

typedef struct {
    const uint16_t *px;
    int x, y;
} thumb_blit_t;

static thumb_blit_t s_thumbs[16];

static void HOT_IRAM thumb_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    const thumb_blit_t *b = ctx;
    const int cx0 = x0 > b->x ? x0 : b->x, cx1 = x1 < b->x + SPOT_THUMB ? x1 : b->x + SPOT_THUMB;
    const int ry0 = y0 > b->y ? y0 : b->y, ry1 = y1 < b->y + SPOT_THUMB ? y1 : b->y + SPOT_THUMB;
#if NUCLEO_FULL
    for (int y = ry0; cx0 < cx1 && y < ry1; y++) {
        memcpy(buf + (y - by0) * stride + (cx0 - bx0), b->px + (y - b->y) * SPOT_THUMB + (cx0 - b->x), (cx1 - cx0) * 2);
    }
#else
    /* ESP32: la miniatura puo' stare nella IRAM, che si legge solo a parole da 32 bit (due pixel) */
    const volatile uint32_t *w = (const volatile uint32_t *) b->px;
    for (int y = ry0; cx0 < cx1 && y < ry1; y++) {
        uint16_t *d = buf + (y - by0) * stride + (cx0 - bx0);
        const int row = (y - b->y) * SPOT_THUMB;
        for (int x = cx0; x < cx1; x++) {
            const int k = row + (x - b->x);
            const uint32_t v = w[k >> 1];
            *d++ = (uint16_t) ((k & 1) ? v >> 16 : v);
        }
    }
#endif
}

static float list_max(void)
{
    const float content = LIST_Y0 + S.pl.n * (LIST_H + LIST_GAP) + 16;
    return content > H ? content - H : 0;
}

static void draw_list(float ox, float oy)
{
    gfx_rect(ox, oy, W, H, 0, C_BG, 1);
    S.back_w = ui_draw_back(ox + M, oy + 12, "PLAYER", S.back_s.x, 1);
    gfx_text(ox + W - M - 4, oy + 30, &font_label, "PLAYLISTS", C_TEXT2, 1, ALIGN_RIGHT, 1.0f);
    if (!S.pl.n) {
        const char *big = S.pl.loading || !S.pl.error[0] ? "LOADING" : "ERROR";
        gfx_dottext(ox + W / 2, oy + 140, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
        if (S.pl.error[0]) {
            gfx_text(ox + W / 2, oy + 180, &font_label, S.pl.error, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
        }
        return;
    }
    int nb = 0, lo = -1, hi = -1;
    gfx_clip(ox, oy + 44, ox + W, oy + H);
    for (int i = 0; i < S.pl.n; i++) {
        const float y = oy + LIST_Y0 + i * (LIST_H + LIST_GAP) - S.list.pos;
        if (y > oy + H || y + LIST_H < oy + 40) {
            continue;
        }
        lo = lo < 0 ? i : lo;
        hi = i;
        const spot_playlist_t *p = &S.pl.list[i];
        const bool cur = (S.played_row == i && S.now < S.played_until) ||
                         (S.st.context_uri[0] && !strcmp(S.st.context_uri, p->uri));
        const float sc = i == S.row && S.g == G_LIST_ROW ? S.row_s.x : 1;
        const float rw = (W - 2 * M) * sc, rh = LIST_H * sc;
        gfx_rect(ox + W / 2 - rw / 2, y + LIST_H / 2 - rh / 2, rw, rh, 12 * sc, C_TILE, 1);
        /* miniatura (o il cuore a punti dei brani salvati, o un riquadro in attesa) */
        const float tx = ox + M + 6, ty = y + (LIST_H - SPOT_THUMB) / 2;
        const uint16_t *th = spot_thumb(i);
        if (th && sc > 0.999f && nb < (int) (sizeof(s_thumbs) / sizeof(s_thumbs[0]))) {
            thumb_blit_t *b = &s_thumbs[nb++];
            *b = (thumb_blit_t) { .px = th, .x = (int) lroundf(tx), .y = (int) lroundf(ty) };
            gfx_custom(b->x, b->y, SPOT_THUMB, SPOT_THUMB, thumb_raster, b, S.pl.ver * 64u + (uint32_t) i);
        } else {
            gfx_rect(tx, ty, SPOT_THUMB, SPOT_THUMB, 6, i == 0 && !p->image[0] ? SP_GREEN : C_TILE2, 1);
            if (i == 0 && !p->image[0]) {
                static const uint8_t HEART[7] = { 0x00, 0x36, 0x7F, 0x7F, 0x3E, 0x1C, 0x08 };
                gfx_doticon(tx + 9, ty + 9, 3.2f, 2.6f, HEART, C_BG, 1);
            }
        }
        char nm[64], sub[48];
        const float max_w = (cur ? W - M - 22 - 6 : W - M - 8) - (M + 54);
        media_fold(p->name, false, nm, sizeof(nm));
        ui_fit(nm, sizeof(nm), &font_body, 0, max_w);
        if (p->tracks >= 0) {
            char ow[24];
            media_fold(p->owner, false, ow, sizeof(ow));
            ow[12] = 0;
            snprintf(sub, sizeof(sub), "%d %s%s%s", p->tracks, p->tracks == 1 ? "SONG" : "SONGS", ow[0] ? "  " : "", ow);
        } else {
            snprintf(sub, sizeof(sub), "PLAYLIST");
        }
        for (char *c = sub; *c; c++) {
            *c = (char) (*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
        }
        if (p->tracks >= 0 && gfx_text_width(&font_label, sub, 0.4f) > max_w) {
            /* il proprietario solo se c'e' posto, il numero dei brani sempre */
            snprintf(sub, sizeof(sub), "%d %s", p->tracks, p->tracks == 1 ? "SONG" : "SONGS");
        }
        gfx_clip(ox + M + 50, oy + 44, ox + W - M - 6, oy + H);
        gfx_text(ox + M + 54, y + 23, &font_body, nm, cur ? SP_GREEN : C_TEXT, 1, ALIGN_LEFT, 0);
        gfx_text(ox + M + 54, y + 39, &font_label, sub, C_TEXT2, 1, ALIGN_LEFT, 0.4f);
        gfx_clip(ox, oy + 44, ox + W, oy + H);
        if (cur) {
            bars(ox + W - M - 22, y + LIST_H / 2 + 8, 0.8f, SP_GREEN, 1, S.now, playing());
        }
    }
    gfx_noclip();
    if (lo >= 0) {
        spot_want_thumbs(lo, hi + 2);
    }
}

static void spot_draw(float ox, float oy)
{
    const float lp = clampf(S.lib.x, 0, 1);
    if (lp > 0.999f) {
        draw_list(ox, oy);
        return;
    }
    const float sp = clampf(S.sheet.x, 0, 1);
    if (sp < 0.999f) {
        switch (S.st.status) {
        case SPOT_LOGGED_OUT:
            gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "SPOTIFY", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
            bars(ox + W / 2 - 24, oy + 112, 3.0f, SP_GREEN, 1, S.now, true);
#if NUCLEO_FULL
            center_msg(ox, oy, "LOG IN", "SETTINGS > SYNC, THEN OPEN", "SPOTIFY IN THE WEB APP");
#else
            {
                /* ESP32: la pagina di login la serve l'app stessa, da aprire su un telefono */
                char url[40];
                if (spot_login_url(url, sizeof(url))) {
                    center_msg(ox, oy, "LOG IN", "OPEN ON YOUR PHONE", url);
                } else {
                    center_msg(ox, oy, "LOG IN", "STARTING THE LOGIN PAGE", NULL);
                }
            }
#endif
            break;
        case SPOT_CONNECTING:
            gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "SPOTIFY", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
            for (int i = 0; i < 3; i++) {
                const float p = 0.5f + 0.5f * fsin(S.now * 6.0f - i * 0.9f);
                gfx_dot(ox + W / 2 - 14 + i * 14, oy + H / 2, 5 + 2 * p, C_TEXT2, 0.4f + 0.6f * p);
            }
            break;
        case SPOT_OFFLINE:
        case SPOT_ERROR:
            gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "SPOTIFY", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
            center_msg(ox, oy, S.st.status == SPOT_OFFLINE ? "OFFLINE" : "ERROR", S.st.error,
                       !strcmp(S.st.error, "NEEDS HOME WI-FI") ? "SAVE IT FROM THE WEB APP"
                       : !strcmp(S.st.error, "NO WI-FI") ? "SETTINGS > WI-FI" : NULL);
            break;
        case SPOT_IDLE: {
            draw_device_pill(ox, oy, "DEVICES");
            draw_lib_button(ox, oy);
            center_msg(ox, oy, "NOTHING", "NOTHING IS PLAYING", "PICK A PLAYLIST TO START");
            /* pillola verde: alle playlist */
            const float s = S.idle_btn_s.x, w = 112, h = 34, x = ox + W / 2 - w * s / 2, y = oy + 236 + h * (1 - s) / 2;
            gfx_rect(x, y, w * s, h * s, h * s / 2, SP_GREEN, 1);
            gfx_text(ox + W / 2, y + h * s / 2 + 4, &font_label, "PLAYLISTS", C_BG, 1, ALIGN_CENTER, 1.2f);
            break;
        }
        case SPOT_ACTIVE:
            draw_player(ox, oy);
            break;
        }
    }
    if (sp > 0.001f) {
        draw_sheet(ox, oy, sp);
    }
    /* le playlist entrano da destra (copiate opache, la pagina sotto non si miscela) */
    if (lp > 0.001f) {
        draw_list(ox + (1 - lp) * W, oy);
    }
}

/* ---------------------------------------------------------------- app */

static void spot_app_open(void)
{
    if (!SUI_alloc()) {
        return;
    }
    spot_open();
    for (int i = 0; i < 3; i++) {
        spring_init(&S.btn_s[i], 1, 0.35f, 0.6f);
    }
    spring_init(&S.pill_s, 1, 0.3f, 0.7f);
    spring_init(&S.back_s, 1, 0.3f, 0.7f);
    spring_init(&S.row_s, 1, 0.3f, 0.7f);
    spring_init(&S.knob, 0, 0.25f, 0.8f);
    spring_init(&S.sheet, 0, 0.34f, 0.92f);
    spring_init(&S.play_s, 0, 0.22f, 0.85f);
    spring_init(&S.lib, 0, 0.34f, 0.92f);
    spring_init(&S.lib_btn_s, 1, 0.3f, 0.7f);
    spring_init(&S.idle_btn_s, 1, 0.3f, 0.7f);
    scroller_init(&S.list, 0, 0);
    S.cov_cur = S.cov_prev = NULL;
    memset(S.cov_cur_b, 0, sizeof(S.cov_cur_b));
    memset(S.cov_prev_b, 0, sizeof(S.cov_prev_b));
    S.cov_ver = 0;
    S.cov_t = 1;
    S.vol_set = -1;
    S.played_row = -1;
    S.g = G_NONE;
    S.optimistic = -1;
    S.pill_w = 90;
    S.back_w = 80;
    spot_state(&S.st);
}

static void spot_app_close(void)
{
    if (!SUI) {
        SUI_open = false;               /* mai partita: niente da chiudere */
        return;
    }
    spot_close();
    S.g = G_NONE;
    SUI_release_later();
}

static bool spot_ready(void)
{
    return SUI != NULL;
}

static void spot_frame(float now, float dt)
{
    S.now = now;
    spot_state(&S.st);
    /* il lettore non si vede (la lista e' tutta davanti): la copertina si lascia, cosi' puo' andare nello
       swap; le miniature invece si lasciano quando c'e' il lettore */
    const float lib = S.lib.x;
    if (lib > 0.999f) {
        if (S.cov_cur || S.cov_prev) {
            S.cov_cur = S.cov_prev = NULL;
            memset(S.cov_cur_b, 0, sizeof(S.cov_cur_b));
            memset(S.cov_prev_b, 0, sizeof(S.cov_prev_b));
        }
        S.cover_hidden = true;
        spot_cover_visible(false);
    } else {
        if (S.cover_hidden) {
            S.cover_hidden = false;
            S.cov_ver = S.st.cover_ver - 1;     /* si riprende la copertina com'e' adesso */
        }
        spot_cover_visible(true);
        if (lib < 0.001f) {
            spot_want_thumbs(-100, -100);       /* nessuna riga della lista sullo schermo */
        }
    }
    if (!S.cover_hidden && S.st.cover_ver != S.cov_ver) {     /* nascosta: nessun puntatore nuovo */
        S.cov_ver = S.st.cover_ver;
        if (S.st.cover != S.cov_cur) {
            S.cov_prev = S.cov_cur;
            memcpy(S.cov_prev_b, S.cov_cur_b, sizeof(S.cov_cur_b));
            S.cov_cur = S.st.cover;
            memcpy(S.cov_cur_b, S.st.cover_band, sizeof(S.cov_cur_b));
            S.cov_t = 0;
        }
    }
    /* 0,25 s: la meta' dell'attesa di spotify_lite.c prima di riscrivere il buffer */
    S.cov_t += dt / 0.25f;
    if (S.cov_t >= 1) {
        S.cov_t = 1;
        S.cov_prev = NULL;
        memset(S.cov_prev_b, 0, sizeof(S.cov_prev_b));
    }
    if (S.optimistic >= 0 && (now > S.optimistic_until || (S.st.playing == (S.optimistic == 1)))) {
        S.optimistic = -1;
    }
    for (int i = 0; i < 3; i++) {
        spring_step(&S.btn_s[i], dt);
    }
    spring_step(&S.pill_s, dt);
    spring_step(&S.back_s, dt);
    spring_step(&S.row_s, dt);
    spring_step(&S.knob, dt);
    spring_step(&S.sheet, dt);
    spring_to(&S.play_s, playing() ? 1 : 0);
    spring_step(&S.play_s, dt);
    spring_step(&S.lib, dt);
    spring_step(&S.lib_btn_s, dt);
    spring_step(&S.idle_btn_s, dt);
    spot_playlists(&S.pl);
    S.list.max = list_max();
    scroller_step(&S.list, dt);
    /* il volume scelto resta finche' Spotify non lo conferma (o per 5 s) */
    if (S.vol_set >= 0 && (now > S.vol_set_until || abs(S.st.volume - S.vol_set) <= 2)) {
        S.vol_set = -1;
    }
}

static void press(spring_t *s, float to)
{
    spring_params(s, 0.2f, 1.0f);
    spring_to(s, to);
}

static void release(spring_t *s)
{
    spring_params(s, 0.38f, 0.58f);
    spring_to(s, 1);
}

static int btn_at(float x, float y)
{
    const float cx[3] = { W / 2.0f - 50, W / 2.0f, W / 2.0f + 50 };
    for (int i = 0; i < 3; i++) {
        if (fabsf(x - cx[i]) < 24 && fabsf(y - CTRL_Y) < 28) {
            return i;
        }
    }
    return -1;
}

static int sheet_row_at(float y)
{
    for (int i = 0; i < S.st.ndev; i++) {
        const float ry = SHEET_ROW_Y0 + i * (SHEET_ROW_H + 4);
        if (y >= ry && y < ry + SHEET_ROW_H) {
            return i;
        }
    }
    return -1;
}

static int list_row_at(float y)
{
    for (int i = 0; i < S.pl.n; i++) {
        const float ry = LIST_Y0 + i * (LIST_H + LIST_GAP) - S.list.pos;
        if (y >= ry && y < ry + LIST_H && y > 44) {
            return i;
        }
    }
    return -1;
}

static void open_list(void)
{
    spot_cmd(SPOT_PLAYLISTS_REFRESH, 0);
    spring_to(&S.lib, 1);
}

#if defined(NUCLEO_SDK_TEST)
/* la prova sulla scheda (sdktest.c): la lista delle playlist come con il dito */
void spotapp_test_list(bool on)
{
    if (!SUI) {
        return;
    }
    if (on) {
        open_list();
    } else {
        spring_to(&S.lib, 0);
    }
}

/* la lista lanciata con un colpo di dito (vel in px/s, positiva verso il basso) */
void spotapp_test_scroll(float vel)
{
    if (SUI) {
        S.list.vel = vel;
    }
}
#endif

static void send_volume(bool final)
{
    const int v = (int) lroundf(S.vol * 100);
    if (final || S.now - S.vol_sent_at > 0.4f) {
        spot_cmd(SPOT_VOLUME, v);
        S.vol_sent_at = S.now;
        S.vol_set = v;
        S.vol_set_until = S.now + 5.0f;
    }
}

static void spot_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    const bool list = S.lib.target > 0.5f;
    const bool sheet = S.sheet.target > 0.5f;
    const bool active = S.st.status == SPOT_ACTIVE;
    const bool idle = S.st.status == SPOT_IDLE;
    const float bx = M + 6, bw = W - 2 * M - 12;
    if (phase == 0) {
        S.g = G_NONE;
        S.x0 = x;
        S.y0 = y;
        if (list) {
            if (y < 12 + UI_BACK_H + 8 && x < M + S.back_w + 10) {
                S.g = G_LIST_BACK;
                press(&S.back_s, 0.92f);
            } else if ((S.row = list_row_at(y)) >= 0) {
                S.g = G_LIST_ROW;
                press(&S.row_s, 0.96f);
            }
            return;
        }
        if (sheet) {
            if (y < 12 + UI_BACK_H + 8 && x < M + S.back_w + 10) {
                S.g = G_SHEET_BACK;
                press(&S.back_s, 0.92f);
            } else if (fabsf(y - 92) < 16 && S.st.volume >= 0 && active) {
                S.g = G_VOLUME;
                S.vol_drag = true;
                S.vol = clampf((x - bx) / bw, 0, 1);
                send_volume(false);
            } else if ((S.row = sheet_row_at(y)) >= 0) {
                S.g = G_SHEET_ROW;
                press(&S.row_s, 0.96f);
            }
            return;
        }
        if ((active || idle) && fabsf(x - LIB_BTN_X) < 20 && fabsf(y - LIB_BTN_Y) < 20) {
            S.g = G_LIB_BTN;
            press(&S.lib_btn_s, 0.86f);
            return;
        }
        if ((active || idle) && y < 12 + 26 + 8 && x < M + S.pill_w + 8) {
            S.g = G_DEVICE_PILL;
            press(&S.pill_s, 0.92f);
            return;
        }
        if (idle && fabsf(x - W / 2) < 60 && y > 230 && y < 276) {
            S.g = G_IDLE_LIB;
            press(&S.idle_btn_s, 0.92f);
            return;
        }
        if (!active) {
            return;
        }
        const int b = btn_at(x, y);
        if (b >= 0) {
            S.g = G_BTN;
            S.btn = b;
            press(&S.btn_s[b], 0.86f);
        } else if (fabsf(y - BAR_Y) < 16 && S.st.duration_ms) {
            S.g = G_SCRUB;
            S.scrub = clampf((x - bx) / bw, 0, 1);
            spring_to(&S.knob, 1);
        }
        return;
    }
    if (phase == 1) {
        if (S.g == G_SCRUB) {
            S.scrub = clampf((x - bx) / bw, 0, 1);
        } else if (S.g == G_VOLUME) {
            S.vol = clampf((x - bx) / bw, 0, 1);
            send_volume(false);
        } else if (S.g == G_BTN && btn_at(x, y) != S.btn) {
            release(&S.btn_s[S.btn]);
            S.g = G_NONE;
        } else if (S.g == G_SHEET_ROW && sheet_row_at(y) != S.row) {
            release(&S.row_s);
            S.g = G_NONE;
        } else if ((S.g == G_LIST_ROW || S.g == G_NONE) && list && (fabsf(x - S.x0) > 8 || fabsf(y - S.y0) > 8)) {
            if (S.g == G_LIST_ROW) {
                release(&S.row_s);
            }
            S.g = G_LIST_SCROLL;
            scroller_grab(&S.list, S.y0);
        }
        if (S.g == G_LIST_SCROLL) {
            scroller_drag(&S.list, y);
        }
        return;
    }
    switch (S.g) {
    case G_BTN:
        release(&S.btn_s[S.btn]);
        if (S.btn == 0) {
            spot_cmd(SPOT_PREV, 0);
        } else if (S.btn == 2) {
            spot_cmd(SPOT_NEXT, 0);
        } else {
            const bool to_play = !playing();
            S.optimistic = to_play;
            S.optimistic_until = S.now + 2.5f;
            spot_cmd(to_play ? SPOT_PLAY : SPOT_PAUSE, 0);
        }
        break;
    case G_SCRUB:
        spring_to(&S.knob, 0);
        S.seek_ms = (uint32_t) (S.scrub * S.st.duration_ms);
        S.seek_until = S.now + 2.0f;
        spot_cmd(SPOT_SEEK, (int) S.seek_ms);
        break;
    case G_DEVICE_PILL:
        release(&S.pill_s);
        if (phase == 2) {
            spot_cmd(SPOT_DEVICES_REFRESH, 0);
            spring_to(&S.sheet, 1);
        }
        break;
    case G_LIB_BTN:
        release(&S.lib_btn_s);
        if (phase == 2) {
            open_list();
        }
        break;
    case G_IDLE_LIB:
        release(&S.idle_btn_s);
        if (phase == 2) {
            open_list();
        }
        break;
    case G_SHEET_BACK:
        release(&S.back_s);
        if (phase == 2) {
            spring_to(&S.sheet, 0);
        }
        break;
    case G_LIST_BACK:
        release(&S.back_s);
        if (phase == 2) {
            spring_to(&S.lib, 0);
        }
        break;
    case G_LIST_SCROLL:
        scroller_release(&S.list, vy);
        break;
    case G_LIST_ROW:
        release(&S.row_s);
        if (phase == 2 && S.row < S.pl.n) {
            spot_cmd(SPOT_PLAY_CONTEXT, S.row);
            S.played_row = S.row;
            S.played_until = S.now + 4.0f;
            S.optimistic = 1;
            S.optimistic_until = S.now + 2.5f;
            spring_to(&S.lib, 0);
        }
        break;
    case G_VOLUME:
        S.vol_drag = false;
        send_volume(true);
        break;
    case G_SHEET_ROW:
        release(&S.row_s);
        if (phase == 2 && S.row < S.st.ndev) {
            if (!S.st.dev[S.row].active) {
                spot_cmd(SPOT_TRANSFER, S.row);
            }
            spring_to(&S.sheet, 0);
        }
        break;
    default:
        break;
    }
    S.g = G_NONE;
}

/* tre barre: il suono che arriva da lontano */
static const uint8_t ICON_SPOTIFY[7] = { 0x00, 0x7E, 0x00, 0x3C, 0x00, 0x18, 0x00 };

/* i comandi del lettore e le righe della lista arrivano in fondo: la chiusura dal bordo vuole due swipe (apps.h) */
static bool spot_defers_home(void)
{
    return true;
}

const app_t app_spotify = {
    .name = "Spotify",
    .icon = ICON_SPOTIFY,
    .fullscreen = true,
    .open = spot_app_open,
    .close = spot_app_close,
    .frame = spot_frame,
    .draw = spot_draw,
    .touch = spot_touch,
    .ready = spot_ready,
    .defers_home = spot_defers_home,
    .appearance = APPEARANCE_DARK,          /* entitlement: resta scura anche nel tema chiaro */
};
