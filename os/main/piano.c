/*
 * Nucleo - app Piano: un'ottava sul buzzer passivo
 *
 * Il suono viene dal servizio audio (PDM sul buzzer): fondamentale e due
 * armoniche con l'inviluppo di una corda, attacco immediato, decadimento
 * verso un sostegno mentre il tasto resta premuto, rilascio rapido.
 *
 * La tastiera e' ruotata: tasti bianchi orizzontali dal Do in basso al Do
 * dell'ottava sopra, i neri sul lato destro. Scorrendo il dito si passa da
 * una nota all'altra.
 */
#include <stdio.h>
#include "audio.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "apps.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
#define M 8
#define KEYS_TOP 96.0f
#define KEYS_BOTTOM 298.0f
#define KH ((KEYS_BOTTOM - KEYS_TOP) / 8)
#define BLACK_W (W / 2.0f)
#define BLACK_H (KH * 0.62f)
#define OCT_MIN 3
#define OCT_MAX 6
#define SUSTAIN 0.32f

static const char *NOTE_NAMES[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
static const uint8_t WHITE[8] = { 0, 2, 4, 5, 7, 9, 11, 12 };
/* tasti neri: semitono e tasto bianco sotto cui stanno */
static const uint8_t BLACK[5] = { 1, 3, 6, 8, 10 };
static const uint8_t BLACK_AFTER[5] = { 0, 1, 3, 4, 5 };
/* rapporti del temperamento equabile */
static const float SEMI[13] = {
    1.0f, 1.0594631f, 1.1224620f, 1.1892071f, 1.2599210f, 1.3348399f, 1.4142136f,
    1.4983071f, 1.5874011f, 1.6817928f, 1.7817974f, 1.8877486f, 2.0f,
};

static struct {
    float now;
    int octave;
    int note;               /* semitono suonato 0..12, -1 nessuno */
    int shown;              /* ultima nota mostrata */
    bool held;
    float env;              /* inviluppo 0..1 */
    float freq;
    float note_t;           /* inizio della nota */
    float wave_ph;
    int btn;                /* bottone d'ottava premuto: 0 meno, 1 piu', -1 nessuno */
    spring_t key[13];
    spring_t btn_s[2];
} P;

/* ---------------------------------------------------------------- suono */

/* La voce e' nel servizio audio: PDM sul buzzer, armoniche e inviluppo sintetizzati */

static float note_freq(int semi)
{
    /* Do dell'ottava: C4 = 261.63 Hz */
    const float c = 261.62557f * (P.octave >= 4 ? (float) (1 << (P.octave - 4)) : 1.0f / (1 << (4 - P.octave)));
    return c * SEMI[semi];
}

static void note_on(int semi)
{
    P.note = semi;
    P.shown = semi;
    P.held = true;
    P.env = 1;
    P.note_t = P.now;
    P.freq = note_freq(semi);
    audio_tone_on(P.freq);
    for (int i = 0; i < 13; i++) {
        spring_to(&P.key[i], i == semi ? 1 : 0);
    }
    spring_params(&P.key[semi], 0.12f, 1.0f);
}

static void note_off(void)
{
    if (P.note >= 0) {
        spring_params(&P.key[P.note], 0.45f, 1.0f);
        spring_to(&P.key[P.note], 0);
    }
    P.held = false;
    audio_tone_off();
}

/* ---------------------------------------------------------------- geometria */

static frect_t white_rect(int k)
{
    const float y = KEYS_BOTTOM - (k + 1) * KH;
    return (frect_t) { M, y + 1.5f, W - 2 * M, KH - 3 };
}

static frect_t black_rect(int b)
{
    const float cy = KEYS_BOTTOM - (BLACK_AFTER[b] + 1) * KH;
    return (frect_t) { W - M - BLACK_W, cy - BLACK_H / 2, BLACK_W, BLACK_H };
}

static int key_at(float x, float y)
{
    for (int b = 0; b < 5; b++) {
        const frect_t r = black_rect(b);
        if (x >= r.x - 2 && y >= r.y - 1 && y < r.y + r.h + 1) {
            return BLACK[b];
        }
    }
    if (y < KEYS_TOP - 4 || y > KEYS_BOTTOM + 6) {
        return -1;
    }
    int k = (int) ((KEYS_BOTTOM - y) / KH);
    k = k < 0 ? 0 : (k > 7 ? 7 : k);
    return WHITE[k];
}

static frect_t btn_rect(int i)
{
    return (frect_t) { i ? W - M - 30 : M, 20, 30, 30 };
}

/* ---------------------------------------------------------------- app */

static void piano_open(void)
{
    P.octave = P.octave ? P.octave : 4;
    P.note = -1;
    P.shown = -1;
    P.held = false;
    P.env = 0;
    P.btn = -1;
    for (int i = 0; i < 13; i++) {
        spring_init(&P.key[i], 0, 0.3f, 1.0f);
    }
    for (int i = 0; i < 2; i++) {
        spring_init(&P.btn_s[i], 1, 0.35f, 0.6f);
    }
    audio_acquire_async();          /* l'uscita audio si accende mentre l'app si apre (kernel.h) */
}

static void piano_close(void)
{
    P.held = false;
    P.env = 0;
    P.note = -1;
    audio_tone_off();
    audio_release_async();
}

static void piano_frame(float now, float dt)
{
    P.now = now;
    for (int i = 0; i < 13; i++) {
        spring_step(&P.key[i], dt);
    }
    for (int i = 0; i < 2; i++) {
        spring_step(&P.btn_s[i], dt);
    }
    if (P.note < 0 && P.env <= 0) {
        return;
    }
    if (P.held) {
        P.env = SUSTAIN + (P.env - SUSTAIN) * fexp(-dt / 0.45f);
    } else {
        P.env *= fexp(-dt / 0.07f);
        if (P.env < 0.01f) {
            P.env = 0;
            P.note = -1;
        }
    }
    P.wave_ph += dt * (2 + P.freq / 110.0f);
}

static void piano_draw(float ox, float oy)
{
    const uint16_t acc = ui_accent();

    /* Ottava */
    for (int i = 0; i < 2; i++) {
        frect_t r = btn_rect(i);
        const float s = P.btn_s[i].x;
        const bool en = i ? P.octave < OCT_MAX : P.octave > OCT_MIN;
        gfx_rect(ox + r.x + r.w * (1 - s) / 2, oy + r.y + r.h * (1 - s) / 2, r.w * s, r.h * s, 15 * s, C_TILE, 1);
        gfx_dottext(ox + r.x + r.w / 2, oy + r.y + r.h / 2 - 7, 2.0f, 1.6f, i ? "+" : "-", en ? C_TEXT : C_TEXT3, 1,
                    0, ALIGN_CENTER, 1);
    }

    /* Nota: nome a punti che si accende con l'inviluppo */
    char nm[8], hz[24];
    if (P.shown >= 0) {
        const int semi = P.shown % 12, oct = P.octave + P.shown / 12;
        snprintf(nm, sizeof(nm), "%s%d", NOTE_NAMES[semi], oct);
        snprintf(hz, sizeof(hz), "%.1f HZ", (double) P.freq);
    } else {
        snprintf(nm, sizeof(nm), "C%d", P.octave);
        snprintf(hz, sizeof(hz), "OCTAVE %d", P.octave);
    }
    const float reveal = P.shown >= 0 ? clampf((P.now - P.note_t) / 0.16f, 0, 1) : 1;
    const uint16_t ncol = P.shown >= 0 ? gfx_mix(C_TEXT, acc, clampf(P.env * 1.4f, 0, 1)) : C_TEXT3;
    gfx_dottext(ox + W / 2, oy + 18, 4.2f, 3.3f, nm, ncol, 1, 0.07f, ALIGN_CENTER, reveal);
    gfx_text(ox + W / 2, oy + 66, &font_label, hz, C_TEXT2, 1, ALIGN_CENTER, 1.6f);

    /* Onda: una fila di punti che vibra con la nota e si spegne con lei */
    const int nw = (int) ((W - 28) / 9.0f) + 1;     /* 17 punti a 172, 24 a 240 */
    for (int i = 0; i < nw; i++) {
        const float x = ox + (W - (nw - 1) * 9.0f) / 2 + i * 9.0f;
        const float a = P.env;
        const float y = oy + 82 + fsin(i * 0.9f - P.wave_ph * 6.2831853f) * 5.0f * a;
        gfx_dot(x, y, 2.2f + 1.4f * a, a > 0.02f ? gfx_mix(C_TEXT3, acc, clampf(a * 1.6f, 0, 1)) : C_TEXT3, 1);
    }

    /* Tasti bianchi */
    for (int k = 0; k < 8; k++) {
        const frect_t r = white_rect(k);
        const float p = P.key[WHITE[k]].x;
        const float in = 1.5f * p;
        gfx_rect(ox + r.x + in, oy + r.y + in * 0.5f, r.w - 2 * in, r.h - in, 7, gfx_mix(C_TEXT, acc, p), 1);
        if (WHITE[k] % 12 == 0) {
            char b[6];
            snprintf(b, sizeof(b), "C%d", P.octave + WHITE[k] / 12);
            gfx_text(ox + r.x + 10, oy + r.y + r.h / 2 + 4, &font_label, b, gfx_mix(C_TEXT2, C_TEXT, p), 1,
                     ALIGN_LEFT, 1.0f);
        }
    }
    /* Tasti neri, con un bordo nero che li stacca dai bianchi */
    for (int b = 0; b < 5; b++) {
        const frect_t r = black_rect(b);
        const float p = P.key[BLACK[b]].x;
        gfx_rect(ox + r.x - 2.5f, oy + r.y - 2.5f, r.w + 2.5f + M, r.h + 5, 8, C_BG, 1);
        gfx_rect(ox + r.x, oy + r.y, r.w, r.h, 6, gfx_mix(C_TILE2, acc, p), 1);
    }
}

static void piano_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    (void) vy;
    if (phase == 0) {
        for (int i = 0; i < 2; i++) {
            const frect_t r = btn_rect(i);
            if (x >= r.x - 6 && x < r.x + r.w + 6 && y >= r.y - 6 && y < r.y + r.h + 6) {
                P.btn = i;
                spring_params(&P.btn_s[i], 0.2f, 1.0f);
                spring_to(&P.btn_s[i], 0.88f);
                return;
            }
        }
        const int k = key_at(x, y);
        if (k >= 0) {
            note_on(k);
        }
        return;
    }
    if (phase == 1) {
        if (P.btn < 0 && P.held) {
            const int k = key_at(x, y);
            if (k >= 0 && k != P.note) {
                note_off();
                note_on(k);         /* scivolando si suona la nota successiva */
            }
        }
        return;
    }
    if (P.btn >= 0) {
        const int i = P.btn;
        spring_params(&P.btn_s[i], 0.38f, 0.58f);
        spring_to(&P.btn_s[i], 1);
        const frect_t r = btn_rect(i);
        if (phase == 2 && x >= r.x - 6 && x < r.x + r.w + 6 && y >= r.y - 6 && y < r.y + r.h + 6) {
            P.octave += i ? 1 : -1;
            P.octave = P.octave < OCT_MIN ? OCT_MIN : (P.octave > OCT_MAX ? OCT_MAX : P.octave);
            P.shown = -1;
        }
        P.btn = -1;
        return;
    }
    note_off();
}

static const uint8_t ICON_PIANO[7] = { 0x0C, 0x0A, 0x09, 0x08, 0x38, 0x78, 0x30 };

/* i tasti arrivano in fondo: la chiusura dal bordo vuole due swipe (apps.h) */
static bool piano_defers_home(void)
{
    return true;
}

const app_t app_piano = {
    .name = "Piano",
    .icon = ICON_PIANO,
    .fullscreen = true,
    .open = piano_open,
    .close = piano_close,
    .frame = piano_frame,
    .draw = piano_draw,
    .touch = piano_touch,
    .defers_home = piano_defers_home,
};
