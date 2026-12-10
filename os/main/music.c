/*
 * Nucleo - app Musica
 *
 * Due pagine affiancate: la libreria (i brani della scheda, /music) e la
 * riproduzione. Si passa dall'una all'altra scorrendo in orizzontale o
 * scegliendo un brano. La musica continua quando l'app si chiude.
 *
 * Il visualizzatore e' una matrice di punti 12 x 9: ogni colonna e' una
 * banda di frequenza (60 Hz .. 10 kHz) di cio' che esce in quel momento dal
 * buzzer. Le bande le calcola il decoder per ogni blocco e le data con la
 * posizione nel flusso: qui si legge quella del campione che sta suonando,
 * non quella dell'ultimo decodificato (che e' fino a 2 s avanti).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "media.h"
#include "storage.h"
#include "apps.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
#define M 8
#define ROW_Y0 46.0f
#define ROW_H 50.0f
#define ROW_GAP 6.0f
#define VIS_COLS MEDIA_BANDS
#define VIS_ROWS 9
#define VIS_X0 14.0f
#define VIS_X1 (W - 14.0f)
#define VIS_Y0 44.0f
#define VIS_PITCH 12.0f
#define BAR_Y 222.0f
#define BAR_X0 (M + 6.0f)
#define BAR_X1 (W - M - 6.0f)
#define CTRL_Y 280.0f
#define PILL_H 44.0f

enum { G_NONE, G_ROW, G_SCROLL, G_PAGE, G_BTN, G_SCRUB, G_BACK, G_PILL, G_PILL_BTN };

static struct {
    float now;
    float ox, oy;
    spring_t page;              /* 0 libreria, 1 riproduzione */
    scroller_t list;
    int g;
    float x0, y0, page0;
    int row;                    /* riga premuta */
    spring_t row_s;
    spring_t btn[3];            /* precedente, play/pausa, successivo */
    spring_t pill_s;
    spring_t back_s;            /* pulsante LIBRARY */
    float back_w;
    int btn_i;
    double scrub_t;
    float seek_until;           /* dopo un salto lo stato arriva con un frame di ritardo */
    spring_t knob;
    float lv[VIS_COLS];         /* livelli mostrati, con attacco rapido e discesa lenta */
    float pk[VIS_COLS];         /* punto di picco che cade piano */
    float pk_hold[VIS_COLS];
    spring_t playing_s;         /* morph dell'icona play <-> pausa */
    int shown_track;
    float title_t;
    uint32_t lib_ver;
    media_status_t st;
} U;

/* ---------------------------------------------------------------- utilita' */

static void fmt_time(char *b, int n, double s, bool minus)
{
    if (s < 0) {
        s = 0;
    }
    const int t = (int) s;
    snprintf(b, n, "%s%d:%02d", minus ? "-" : "", (t / 60) % 1000, t % 60);
}

static float list_max(void)
{
    const int n = media_music_count();
    const float content = ROW_Y0 + n * (ROW_H + ROW_GAP) + (U.st.track >= 0 ? PILL_H + 22 : 12);
    return content > H ? content - H : 0;
}

/* Testo piu' lungo del limite di un comando: a pezzi, uno dopo l'altro */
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

/* Riga di testo che scorre se non ci sta (pausa ai due capi) */
static void marquee(float x, float y, float w, const font_t *f, const char *s, uint16_t color, float alpha, float t)
{
    const float tw = long_width(f, s);
    if (tw <= w) {
        long_text(x, y, f, s, color, alpha);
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

/* Icone vettoriali dei comandi */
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

static float btn_x(int i)
{
    return W / 2.0f + (i - 1) * 50.0f;
}

/* ---------------------------------------------------------------- app */

static bool s_show_player;

void music_show_player(void)
{
    s_show_player = true;
}

static bool s_open;

bool music_is_open(void)
{
    return s_open;
}

static void music_open(void)
{
    s_open = true;
    media_status(&U.st);
    spring_init(&U.page, s_show_player || (U.st.track >= 0 && U.st.state != MEDIA_IDLE) ? 1 : 0, 0.34f, 0.9f);
    s_show_player = false;
    scroller_init(&U.list, 0, list_max());
    spring_init(&U.row_s, 1, 0.3f, 0.7f);
    spring_init(&U.pill_s, 1, 0.3f, 0.7f);
    spring_init(&U.back_s, 1, 0.3f, 0.7f);
    U.back_w = 90;
    for (int i = 0; i < 3; i++) {
        spring_init(&U.btn[i], 1, 0.35f, 0.6f);
    }
    spring_init(&U.knob, 0, 0.25f, 0.8f);
    spring_init(&U.playing_s, U.st.state == MEDIA_PLAYING, 0.22f, 0.85f);
    U.g = G_NONE;
    U.row = -1;
    U.btn_i = -1;
    U.shown_track = U.st.track;
    U.title_t = -10;
    U.lib_ver = media_library_version();
}

static void music_close(void)
{
    s_open = false;
    /* la musica continua: si chiude solo la vista */
    U.g = G_NONE;
}

static void music_frame(float now, float dt)
{
    U.now = now;
    media_status(&U.st);
    if (U.lib_ver != media_library_version()) {
        U.lib_ver = media_library_version();
        scroller_init(&U.list, 0, list_max());
    }
    U.list.max = list_max();
    scroller_step(&U.list, dt);
    spring_step(&U.page, dt);
    spring_step(&U.row_s, dt);
    spring_step(&U.pill_s, dt);
    spring_step(&U.back_s, dt);
    spring_step(&U.knob, dt);
    for (int i = 0; i < 3; i++) {
        spring_step(&U.btn[i], dt);
    }
    spring_to(&U.playing_s, U.st.state == MEDIA_PLAYING ? 1 : 0);
    spring_step(&U.playing_s, dt);
    if (U.st.track != U.shown_track) {
        U.shown_track = U.st.track;
        U.title_t = now;
    }

    /* visualizzatore: sale subito, scende con una costante di 120 ms; il picco resta 0,4 s */
    float b[MEDIA_BANDS];
    media_bands(b);
    const float fall = fexp(-dt / 0.12f);
    for (int i = 0; i < VIS_COLS; i++) {
        U.lv[i] = b[i] > U.lv[i] ? b[i] : U.lv[i] * fall + b[i] * (1 - fall);
        if (U.lv[i] >= U.pk[i]) {
            U.pk[i] = U.lv[i];
            U.pk_hold[i] = now;
        } else if (now - U.pk_hold[i] > 0.4f) {
            U.pk[i] -= dt * 0.9f;
            if (U.pk[i] < U.lv[i]) {
                U.pk[i] = U.lv[i];
            }
        }
    }
}

static void draw_empty(float ox, float oy, const char *big, const char *small)
{
    gfx_dottext(ox + W / 2, oy + 130, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
    gfx_text(ox + W / 2, oy + 172, &font_label, small, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
}

static void draw_library(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "MUSIC", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
    if (!storage_present()) {
        draw_empty(ox, oy, "NO CARD", "Insert a microSD card");
        return;
    }
    if (!media_library_ready()) {
        draw_empty(ox, oy, "READING", "Looking for music...");
        return;
    }
    const int n = media_music_count();
    if (!n) {
        draw_empty(ox, oy, "NO MUSIC", "Copy .mp3 files to /music");
        return;
    }
    char cnt[8];
    snprintf(cnt, sizeof(cnt), "%d", n);
    gfx_dottext(ox + W - M - 4, oy + 16, 2.4f, 1.9f, cnt, C_TEXT3, 1, 0, ALIGN_RIGHT, 1);

    const float scroll = U.list.pos;
    gfx_clip(ox, oy + 36, ox + W, oy + H);
    for (int i = 0; i < n; i++) {
        const float y = oy + ROW_Y0 + i * (ROW_H + ROW_GAP) - scroll;
        if (y > oy + H || y + ROW_H < oy + 30) {
            continue;
        }
        const media_track_t *t = media_music(i);
        const float s = i == U.row ? U.row_s.x : 1;
        const float rw = (W - 2 * M) * s, rh = ROW_H * s;
        const bool cur = i == U.st.track && U.st.state != MEDIA_IDLE;
        gfx_rect(ox + W / 2 - rw / 2, y + ROW_H / 2 - rh / 2, rw, rh, 14 * s, C_TILE, 1);
        char sub[64], dur[24];
        fmt_time(dur, sizeof(dur), t->duration, false);
        snprintf(sub, sizeof(sub), "%.26s%s%s", t->artist, t->artist[0] ? "  " : "", dur);
        gfx_clip(ox + M + 6, oy + 36, ox + W - M - (cur ? 30 : 8), oy + H);
        ui_row_text(ox + M + 12, y + 22, &font_body, t->title, cur ? acc : C_TEXT, 1, (W - M - (cur ? 30 : 8)) - (M + 12) - 2);
        gfx_text(ox + M + 12, y + 39, &font_label, sub, C_TEXT2, 1, ALIGN_LEFT, 0);
        gfx_clip(ox, oy + 36, ox + W, oy + H);
        if (cur) {
            /* tre barre che ballano con la musica */
            float b[MEDIA_BANDS];
            memcpy(b, U.lv, sizeof(b));
            for (int k = 0; k < 3; k++) {
                const float v = U.st.state == MEDIA_PLAYING ? 0.25f + 0.75f * b[2 + k * 3] : 0.2f;
                const float bh = 4 + 14 * v;
                gfx_rect(ox + W - M - 26 + k * 6, y + ROW_H / 2 + 9 - bh, 3.5f, bh, 1.5f, acc, 1);
            }
        }
    }
    gfx_noclip();

    /* mini lettore in basso: torna alla riproduzione */
    if (U.st.track >= 0 && U.st.state != MEDIA_IDLE) {
        const media_track_t *t = media_music(U.st.track);
        const float s = U.pill_s.x;
        const float pw = (W - 2 * M) * s, ph = PILL_H * s;
        const float py = oy + H - PILL_H - 18;
        gfx_rect(ox + W / 2 - pw / 2 - 3, py + PILL_H / 2 - ph / 2 - 3, pw + 6, ph + 6, 25, C_BG, 1);
        gfx_rect(ox + W / 2 - pw / 2, py + PILL_H / 2 - ph / 2, pw, ph, 22 * s, C_TILE2, 1);
        if (t) {
            gfx_clip(ox + M + 10, py, ox + W - M - 44, py + PILL_H);
            ui_row_text(ox + M + 16, py + 27, &font_label, t->title, C_TEXT, 1, (W - M - 44) - (M + 16) - 2);
            gfx_noclip();
        }
        const float cx = ox + W - M - 24, cy = py + PILL_H / 2;
        const float p = U.playing_s.x;
        if (p < 0.98f) {
            icon_play(cx, cy, 0.62f * (1 - p * 0.4f), C_TEXT, 1 - p);
        }
        if (p > 0.02f) {
            icon_pause(cx, cy, 0.62f * (0.6f + p * 0.4f), C_TEXT, p);
        }
    }
}

static void draw_player(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    const media_track_t *t = media_music(U.st.track >= 0 ? U.st.track : 0);
    const bool active = U.st.state != MEDIA_IDLE && U.st.music;

    U.back_w = ui_draw_back(ox + M, oy + 12, "LIBRARY", U.back_s.x, 1);
    if (media_music_count()) {
        char idx[24];
        snprintf(idx, sizeof(idx), "%d/%d", (U.st.track >= 0 ? U.st.track : 0) + 1, media_music_count());
        gfx_dottext(ox + W - M - 4, oy + 16, 2.0f, 1.6f, idx, C_TEXT3, 1, 0, ALIGN_RIGHT, 1);
    }

    /* matrice di punti: accesi dal basso fino al livello, il picco nel colore d'accento */
    const float colw = (VIS_X1 - VIS_X0) / VIS_COLS;
    for (int c = 0; c < VIS_COLS; c++) {
        const float x = ox + VIS_X0 + (c + 0.5f) * colw;
        const int lit = (int) (U.lv[c] * VIS_ROWS + 0.35f);
        const int peak = (int) (U.pk[c] * VIS_ROWS + 0.35f) - 1;
        for (int r = 0; r < VIS_ROWS; r++) {
            const float y = oy + VIS_Y0 + (VIS_ROWS - 1 - r + 0.5f) * VIS_PITCH;
            if (r < lit) {
                gfx_dot(x, y, 7.2f, r == peak ? acc : C_TEXT, 1);
            } else if (r == peak && peak > 0) {
                gfx_dot(x, y, 6.0f, acc, 0.85f);
            } else {
                gfx_dot(x, y, 5.0f, C_TEXT3, 0.55f);
            }
        }
    }

    if (!t) {
        draw_empty(ox, oy + 60, media_library_ready() ? "NO MUSIC" : "READING", "Copy .mp3 files to /music");
        return;
    }

    /* titolo e artista: compaiono da sinistra quando cambia il brano */
    const float rv = clampf((U.now - U.title_t) / 0.35f, 0, 1);
    const float slide = (1 - EASE_OUT(rv)) * 14;
    marquee(ox + M + 4 + slide, oy + 178, W - 2 * M - 8, &font_title, t->title, C_TEXT, rv, U.now - U.title_t);
    if (t->artist[0]) {
        marquee(ox + M + 4 + slide * 1.6f, oy + 199, W - 2 * M - 8, &font_body, t->artist, C_TEXT2, rv,
                U.now - U.title_t);
    }

    /* barra di avanzamento */
    const double dur = U.st.duration > 0 ? U.st.duration : t->duration;
    const bool hold = U.g == G_SCRUB || (U.now < U.seek_until && fabs(U.st.pos - U.scrub_t) > 0.4);
    const double pos = hold ? U.scrub_t : (active ? U.st.pos : 0);
    const float f = dur > 0 ? clampf((float) (pos / dur), 0, 1) : 0;
    const float bw = BAR_X1 - BAR_X0;
    const float k = U.knob.x;
    const float th = 4 + 2 * k;
    gfx_rect(ox + BAR_X0, oy + BAR_Y - th / 2, bw, th, th / 2, C_TILE2, 1);
    if (f > 0) {
        gfx_rect(ox + BAR_X0, oy + BAR_Y - th / 2, fmaxf(bw * f, th), th, th / 2, k > 0.01f ? acc : C_TEXT, 1);
    }
    if (k > 0.01f) {
        gfx_dot(ox + BAR_X0 + bw * f, oy + BAR_Y, 8 + 8 * k, C_TEXT, k);
    }
    char a[24], b[24];
    fmt_time(a, sizeof(a), pos, false);
    fmt_time(b, sizeof(b), dur - pos, true);
    if (U.st.nomem && U.st.state == MEDIA_IDLE) {
        /* il brano non e' partito: senza PSRAM il decoder MP3 vuole 28 KB contigui */
        gfx_text(ox + (BAR_X0 + BAR_X1) / 2, oy + BAR_Y + 20, &font_label, "Not enough free memory",
                 acc, 1, ALIGN_CENTER, 0.4f);
    } else {
        gfx_text(ox + BAR_X0, oy + BAR_Y + 20, &font_label, a, C_TEXT2, 1, ALIGN_LEFT, 0.4f);
        gfx_text(ox + BAR_X1, oy + BAR_Y + 20, &font_label, b, C_TEXT2, 1, ALIGN_RIGHT, 0.4f);
    }

    /* comandi */
    for (int i = 0; i < 3; i++) {
        const float s = U.btn[i].x, cx = ox + btn_x(i), cy = oy + CTRL_Y;
        if (i == 1) {
            gfx_dot(cx, cy, 56 * s, acc, 1);
            const float p = U.playing_s.x;
            if (p < 0.98f) {
                icon_play(cx + 1, cy, s * (1 - p * 0.4f), C_BG, 1 - p);
            }
            if (p > 0.02f) {
                icon_pause(cx, cy, s * (0.6f + p * 0.4f), C_BG, p);
            }
        } else {
            if (s < 0.99f) {
                gfx_dot(cx, cy, 44 * (1.6f - s), C_TILE2, clampf((1 - s) * 8, 0, 1));
            }
            icon_skip(cx, cy, s, i == 2, C_TEXT, 1);
        }
    }
}

static void music_draw(float ox, float oy)
{
    U.ox = ox;
    U.oy = oy;
    const float p = U.page.x;
    if (p < 0.999f) {
        draw_library(ox - p * W, oy);
    }
    if (p > 0.001f) {
        draw_player(ox + (1 - p) * W, oy);
    }
}

/* ---------------------------------------------------------------- tocchi */

static int row_at(float y)
{
    const float ly = y + U.list.pos - ROW_Y0;
    if (ly < 0) {
        return -1;
    }
    const int i = (int) (ly / (ROW_H + ROW_GAP));
    if (i >= media_music_count() || ly - i * (ROW_H + ROW_GAP) > ROW_H) {
        return -1;
    }
    return i;
}

static bool pill_hit(float y)
{
    return U.st.track >= 0 && U.st.state != MEDIA_IDLE && y > H - PILL_H - 22 && y < H - 14;
}

static int btn_at(float x, float y)
{
    for (int i = 0; i < 3; i++) {
        if (fabsf(x - btn_x(i)) < 24 && fabsf(y - CTRL_Y) < 30) {
            return i;
        }
    }
    return -1;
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

static double scrub_time(float x)
{
    const double dur = U.st.duration;
    return dur * clampf((x - BAR_X0) / (BAR_X1 - BAR_X0), 0, 1);
}

static void go_page(int p, float v)
{
    spring_params(&U.page, 0.34f, 0.9f);
    U.page.v = v;
    spring_to(&U.page, (float) p);
}

static void music_touch(int phase, float x, float y, float vx, float vy)
{
    const bool on_player = U.page.target > 0.5f;
    if (phase == 0) {
        U.x0 = x;
        U.y0 = y;
        U.page0 = U.page.x;
        U.g = G_NONE;
        if (!on_player) {
            if (pill_hit(y)) {
                if (x > W - M - 50) {
                    U.g = G_PILL_BTN;
                } else {
                    U.g = G_PILL;
                    press(&U.pill_s, 0.96f);
                }
                return;
            }
            U.row = row_at(y);
            if (U.row >= 0 && y > 36) {
                U.g = G_ROW;
                press(&U.row_s, 0.96f);
            }
            return;
        }
        if (y < 12 + UI_BACK_H + 10 && x < M + U.back_w + 10) {
            U.g = G_BACK;
            press(&U.back_s, 0.92f);
            return;
        }
        const int b = btn_at(x, y);
        if (b >= 0) {
            U.g = G_BTN;
            U.btn_i = b;
            press(&U.btn[b], 0.86f);
            return;
        }
        if (fabsf(y - BAR_Y) < 16 && U.st.music && U.st.duration > 0) {
            U.g = G_SCRUB;
            U.scrub_t = scrub_time(x);
            spring_to(&U.knob, 1);
        }
        return;
    }
    if (phase == 1) {
        const float dx = x - U.x0, dy = y - U.y0;
        switch (U.g) {
        case G_ROW:
        case G_PILL:
        case G_NONE:
            if (U.g == G_ROW) {
                release(&U.row_s);
            }
            if (U.g == G_PILL) {
                release(&U.pill_s);
            }
            if (fabsf(dx) > fabsf(dy) && (on_player || U.st.track >= 0)) {
                U.g = G_PAGE;
            } else if (!on_player) {
                U.g = G_SCROLL;
                scroller_grab(&U.list, U.y0);
                scroller_drag(&U.list, y);
            } else {
                U.g = G_PAGE;
            }
            break;
        case G_SCROLL:
            scroller_drag(&U.list, y);
            break;
        case G_PAGE: {
            float p = U.page0 - dx / W;
            if (p < 0) {
                p = -rubberband(-p * W, W) / W;
            } else if (p > 1) {
                p = 1 + rubberband((p - 1) * W, W) / W;
            }
            spring_set(&U.page, p);
            break;
        }
        case G_SCRUB:
            U.scrub_t = scrub_time(x);
            break;
        case G_BTN:
            if (btn_at(x, y) != U.btn_i) {
                release(&U.btn[U.btn_i]);
                U.g = G_NONE;
            }
            break;
        default:
            break;
        }
        return;
    }
    /* fine del tocco */
    switch (U.g) {
    case G_ROW:
        release(&U.row_s);
        if (phase == 2 && U.row >= 0) {
            media_play_track(U.row);
            U.shown_track = -2;         /* il titolo rientra quando arriva lo stato nuovo */
            go_page(1, 0);
        }
        break;
    case G_PILL:
        release(&U.pill_s);
        if (phase == 2) {
            go_page(1, 0);
        }
        break;
    case G_PILL_BTN:
        if (phase == 2) {
            media_toggle();
        }
        break;
    case G_SCROLL:
        scroller_release(&U.list, vy);
        break;
    case G_PAGE: {
        const float v = -vx / W;
        const float proj = U.page.x + v * 0.2f;
        go_page(proj > 0.5f && (U.st.track >= 0 || U.page0 > 0.5f) ? 1 : 0, v);
        break;
    }
    case G_BACK:
        release(&U.back_s);
        if (phase == 2) {
            go_page(0, 0);
        }
        break;
    case G_BTN:
        release(&U.btn[U.btn_i]);
        if (U.btn_i == 0) {
            media_prev();
        } else if (U.btn_i == 1) {
            media_toggle();
        } else {
            media_next();
        }
        break;
    case G_SCRUB:
        media_seek(U.scrub_t);
        U.seek_until = U.now + 0.6f;
        spring_to(&U.knob, 0);
        break;
    default:
        break;
    }
    U.g = G_NONE;
    U.row = -1;
}

static const uint8_t ICON_MUSIC[7] = { 0x1F, 0x11, 0x11, 0x11, 0x11, 0x77, 0x77 };

/* i comandi del lettore e la libreria arrivano in fondo: la chiusura dal bordo vuole due swipe (apps.h) */
static bool music_defers_home(void)
{
    return true;
}

const app_t app_music = {
    .name = "Music",
    .icon = ICON_MUSIC,
    .fullscreen = true,
    .open = music_open,
    .close = music_close,
    .frame = music_frame,
    .draw = music_draw,
    .touch = music_touch,
    .defers_home = music_defers_home,
};
