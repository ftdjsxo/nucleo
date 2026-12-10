/*
 * Nucleo - schermata di blocco e codice di 4 cifre (vedi lock.h)
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "mbedtls/sha256.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "gfx.h"
#include "net.h"
#include "apps.h"
#include "lock.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
#define NP 300                      /* punti della nuvola, come nell'app 3D */
#define FOCAL 250.0f
#define CAM 3.4f
#define C_RED HEX(0xE8192C)
#define MAX_FAILS 5
#define LOCKOUT_S 30.0f

/* tastierino: 3 colonne, 4 righe; ultima riga: annulla, 0, cancella */
#define KEY_R 17.0f
#define KEY_Y0 172.0f
#define KEY_DY 38.0f
#define KEY_DX (48.0f * W / 172)      /* colonne del tastierino, in proporzione allo schermo */
static const float KEY_X[3] = { W / 2.0f - KEY_DX, W / 2.0f, W / 2.0f + KEY_DX };
#define SLOT_Y 140.0f
#define TITLE_Y 122.0f
enum { K_CANCEL = 9, K_ZERO = 10, K_DEL = 11 };

enum { L_UNLOCKED, L_LOCKED, L_PIN, L_UNLOCKING, L_SETUP };
enum { SU_CURRENT, SU_CHOICE, SU_NEW, SU_CONFIRM };
enum { G_NONE, G_KEY, G_LIFT, G_SPIN, G_CHOICE, G_SWIPE_DOWN };

static const int AUTOLOCK_STEPS[4] = { 0, 30, 60, 300 };

static struct {
    int state;
    float now;
    /* nuvola */
    float ry, rx, spin;             /* rotazione, velocita' del giro dato con il dito */
    float ot;                       /* orologio della nuvola: si ferma con lo standby, l'ora vera no */
    spring_t motion;                /* 1 la nuvola si muove, 0 ferma (standby) */
    spring_t pin_p;                 /* 0 nuvola grande e orologio, 1 nuvola piccola e tastierino */
    spring_t lift;                  /* contenuto sollevato dal dito (px) */
    spring_t pulse;                 /* battito a ogni cifra */
    spring_t shake;                 /* codice sbagliato */
    spring_t explode;               /* sblocco */
    spring_t overlay;               /* configurazione dalle impostazioni: entra dal basso */
    float red_until;
    /* tastierino */
    spring_t key_s[12];
    int key;
    char entry[5];
    int nentry;
    int fails;
    float lockout_until;
    /* tocco */
    int g;
    float x0, y0, t0, lx;
    /* configurazione */
    int su_step;
    char su_first[5];
    char msg[32];
    float msg_until;
    spring_t choice_s[2];
    int choice;
    /* codice */
    bool has_pin;
    char hash[65];
    char salt[33];
    bool test_pin;
    char test[5];
    int autolock;
    bool just_unlocked;
} L = { .key = -1, .choice = -1 };

/* ---------------------------------------------------------------- codice */

static void pin_hash(const char *salt, const char *pin, char out[65])
{
    unsigned char d[32];
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, (const unsigned char *) salt, strlen(salt));
    mbedtls_sha256_update(&c, (const unsigned char *) pin, strlen(pin));
    mbedtls_sha256_finish(&c, d);
    mbedtls_sha256_free(&c);
    for (int i = 0; i < 32; i++) {
        snprintf(out + 2 * i, 3, "%02x", d[i]);
    }
}

static bool pin_ok(const char *pin)
{
    if (L.test_pin) {
        return !strcmp(pin, L.test);
    }
    char h[65];
    pin_hash(L.salt, pin, h);
    return L.has_pin && !strcmp(h, L.hash);
}

static void pin_save(const char *pin)
{
    if (!pin) {
        cfg_put("pin_hash", "");
        cfg_put("pin_salt", "");
        L.has_pin = false;
        L.hash[0] = L.salt[0] = 0;
        return;
    }
    uint8_t r[16];
    esp_fill_random(r, sizeof(r));
    for (int i = 0; i < 16; i++) {
        snprintf(L.salt + 2 * i, 3, "%02x", r[i]);
    }
    pin_hash(L.salt, pin, L.hash);
    cfg_put("pin_salt", L.salt);
    cfg_put("pin_hash", L.hash);
    L.has_pin = true;
}

bool lock_has_pin(void)
{
    return L.has_pin || L.test_pin;
}

int lock_autolock_s(void)
{
    return L.autolock;
}

void lock_cycle_autolock(void)
{
    int k = 0;
    while (k < 4 && AUTOLOCK_STEPS[k] != L.autolock) {
        k++;
    }
    L.autolock = AUTOLOCK_STEPS[(k + 1) % 4];
    char v[8];
    snprintf(v, sizeof(v), "%d", L.autolock);
    cfg_put("autolock", v);
}

void lock_set_test_pin(const char *pin)
{
    L.test_pin = true;
    snprintf(L.test, sizeof(L.test), "%s", pin);
}

/* ---------------------------------------------------------------- stato */

static void tune(spring_t *s, float response, float damping)
{
    spring_params(s, response, damping);
}

static void clear_entry(void)
{
    L.nentry = 0;
    L.entry[0] = 0;
}

/*
 * La nuvola (5 KB di punti) esiste solo mentre la schermata di blocco si vede: si costruisce quando
 * serve (~0,3 ms) e si libera allo sblocco. Fissa nel firmware toglieva 5 KB alle app.
 */
typedef struct {
    float pts[NP][3];
    uint16_t order[NP];
    float depth[NP];
} orb_t;
static orb_t *ORB;

static bool orb_ready(void)
{
    if (ORB) {
        return true;
    }
    ORB = heap_caps_malloc(sizeof(orb_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!ORB) {
        return false;
    }
    const float ga = 2.39996323f;
    for (int i = 0; i < NP; i++) {
        const float y = 1 - 2 * (i + 0.5f) / NP, r = fsqrt(1 - y * y), th = ga * i;
        ORB->pts[i][0] = fcos(th) * r;
        ORB->pts[i][1] = y;
        ORB->pts[i][2] = fsin(th) * r;
        ORB->order[i] = (uint16_t) i;
        ORB->depth[i] = 0;
    }
    return true;
}

void lock_init(void)
{
    /* sfera di Fibonacci: punti distribuiti in modo uniforme */
    const float ga = 2.39996323f;
    (void) ga;
    cfg_get("pin_hash", L.hash, sizeof(L.hash));
    cfg_get("pin_salt", L.salt, sizeof(L.salt));
    L.has_pin = strlen(L.hash) == 64 && L.salt[0];
    char v[8];
    L.autolock = cfg_get("autolock", v, sizeof(v)) ? atoi(v) : 60;
    spring_init(&L.pin_p, 0, 0.42f, 0.86f);
    spring_init(&L.lift, 0, 0.36f, 0.82f);
    spring_init(&L.pulse, 0, 0.18f, 0.45f);
    spring_init(&L.shake, 0, 0.22f, 0.18f);
    spring_init(&L.explode, 0, 0.5f, 1.0f);
    spring_init(&L.motion, 1, 0.45f, 1.0f);
    spring_init(&L.overlay, 0, 0.38f, 0.9f);
    for (int i = 0; i < 12; i++) {
        spring_init(&L.key_s[i], 1, 0.3f, 0.6f);
    }
    for (int i = 0; i < 2; i++) {
        spring_init(&L.choice_s[i], 1, 0.3f, 0.6f);
    }
#ifdef NUCLEO_AUTOPILOT
    /* il copione parte dalla home e blocca piu' avanti, con un codice noto; il giro dimostrativo
       parte dalla schermata di blocco */
#ifdef NUCLEO_DEMO
    L.state = L_LOCKED;
#else
    L.state = L_UNLOCKED;
#endif
    lock_set_test_pin("1234");
#else
    L.state = L_LOCKED;
#endif
}

void lock_skip(void)
{
    L.state = L_UNLOCKED;
}

void lock_now(void)
{
    if (L.state == L_LOCKED || L.state == L_PIN) {
        return;
    }
    L.state = L_LOCKED;
    clear_entry();
    spring_set(&L.pin_p, 0);
    spring_set(&L.lift, 0);
    spring_set(&L.explode, 0);
    spring_set(&L.overlay, 0);
}

bool lock_active(void)
{
    return L.state != L_UNLOCKED;
}

bool lock_covers(void)
{
    return L.state == L_LOCKED || L.state == L_PIN || (L.state == L_SETUP && L.overlay.x > 0.999f);
}

bool lock_just_unlocked(void)
{
    const bool j = L.just_unlocked;
    L.just_unlocked = false;
    return j;
}

static void start_unlock(void)
{
    L.state = L_UNLOCKING;
    L.just_unlocked = true;         /* la home rientra mentre i punti esplodono */
    L.fails = 0;
    tune(&L.explode, 0.5f, 1.0f);
    spring_set(&L.explode, 0);
    spring_to(&L.explode, 1);
}

static void wrong(void)
{
    L.shake.v = 900;                /* la molla poco smorzata fa il tremolio */
    spring_to(&L.shake, 0);
    L.red_until = L.now + 0.7f;
    clear_entry();
}

static void exit_setup(const char *msg)
{
    snprintf(L.msg, sizeof(L.msg), "%s", msg ? msg : "");
    L.msg_until = L.now + 1.8f;
    tune(&L.overlay, 0.38f, 0.92f);
    spring_to(&L.overlay, 0);
    clear_entry();
}

void lock_setup(void)
{
    L.state = L_SETUP;
    L.su_step = lock_has_pin() && !L.test_pin ? SU_CURRENT : SU_NEW;
    clear_entry();
    spring_set(&L.explode, 0);
    L.msg[0] = 0;
    spring_set(&L.pin_p, 1);
    tune(&L.overlay, 0.38f, 0.9f);
    spring_to(&L.overlay, 1);
}

/* quattro cifre inserite */
static void entry_done(void)
{
    if (L.state == L_PIN) {
        if (pin_ok(L.entry)) {
            start_unlock();
            clear_entry();
        } else {
            L.fails++;
            if (L.fails >= MAX_FAILS) {
                L.lockout_until = L.now + LOCKOUT_S;
                L.fails = 0;
            }
            wrong();
        }
        return;
    }
    switch (L.su_step) {
    case SU_CURRENT:
        if (pin_ok(L.entry)) {
            L.su_step = SU_CHOICE;
            clear_entry();
        } else {
            wrong();
        }
        break;
    case SU_NEW:
        snprintf(L.su_first, sizeof(L.su_first), "%s", L.entry);
        L.su_step = SU_CONFIRM;
        clear_entry();
        break;
    case SU_CONFIRM:
        if (!strcmp(L.entry, L.su_first)) {
            pin_save(L.entry);
            exit_setup("PASSCODE ON");
        } else {
            snprintf(L.msg, sizeof(L.msg), "DIDN'T MATCH, TRY AGAIN");
            L.msg_until = L.now + 2.0f;
            L.su_step = SU_NEW;
            wrong();
        }
        break;
    default:
        break;
    }
}

void lock_frame(float now, float dt)
{
    L.now = now;
    if (L.state == L_UNLOCKED) {
        if (ORB) {
            heap_caps_free(ORB);        /* sbloccato: la nuvola torna RAM */
            ORB = NULL;
        }
        return;
    }
    /* la nuvola gira piano; il giro dato con il dito rallenta come una trottola. Tutto col suo
       orologio, moltiplicato per il moto: si ferma piano prima dello standby e riparte piano dopo */
    spring_step(&L.motion, dt);
    const float mdt = dt * L.motion.x;
    L.ot += mdt;
    L.ry += (0.45f + L.spin) * mdt;
    L.spin *= expf(-dt * 1.6f);
    L.rx = 0.38f + 0.06f * fsin(L.ot * 0.7f);
    spring_step(&L.pin_p, dt);
    if (L.g != G_LIFT) {
        spring_step(&L.lift, dt);
    }
    spring_step(&L.pulse, dt);
    spring_step(&L.shake, dt);
    spring_step(&L.explode, dt);
    spring_step(&L.overlay, dt);
    for (int i = 0; i < 12; i++) {
        spring_step(&L.key_s[i], dt);
    }
    for (int i = 0; i < 2; i++) {
        spring_step(&L.choice_s[i], dt);
    }
    if (L.state == L_UNLOCKING && L.explode.x > 0.985f) {
        L.state = L_UNLOCKED;
        spring_set(&L.explode, 0);  /* la prossima volta la nuvola riparte intera */
        spring_set(&L.pin_p, 0);
    }
    if (L.state == L_SETUP && L.overlay.target < 0.5f && L.overlay.x < 0.01f) {
        L.state = L_UNLOCKED;
    }
}

/* ---------------------------------------------------------------- disegno */

/* la nuvola: centro, raggio in pixel, quanto e' grande rispetto alla schermata bloccata */
static void draw_cloud(float cx, float cy, float rad, float alpha)
{
    if (!orb_ready()) {
        return;                         /* niente RAM per la nuvola: l'orologio basta */
    }
    const float cxr = fcos(L.rx), sxr = fsin(L.rx), cyr = fcos(L.ry), syr = fsin(L.ry);
    const float ex = L.explode.x, burst = 1 + 5.5f * ex * ex;
    const float pulse = L.pulse.x;
    const float t = L.ot;
    const float red = clampf((L.red_until - L.now) / 0.7f, 0, 1);
    const uint16_t acc = ui_accent();
    const float k = rad / 70.0f;    /* misura dei punti con la nuvola */
    float sx[NP], sy[NP];
    uint8_t band[NP];
    for (int i = 0; i < NP; i++) {
        const float *p = ORB->pts[i];
        /* respiro: un'onda che scorre lungo l'asse, piu' il battito delle cifre */
        const float r = (1 + 0.055f * fsin(t * 2.1f + p[1] * 4.0f) + 0.16f * pulse) * burst;
        const float x = p[0] * r, y = p[1] * r, z = p[2] * r;
        /* rotazione: prima attorno all'asse verticale, poi l'inclinazione */
        const float x1 = x * cyr + z * syr, z1 = -x * syr + z * cyr;
        const float y2 = y * cxr - z1 * sxr, z2 = y * sxr + z1 * cxr;
        const float s = FOCAL / (CAM - z2 * 0.85f) * (rad / 73.5f);
        sx[i] = cx + x1 * s;
        sy[i] = cy - y2 * s;
        ORB->depth[i] = z2;
        band[i] = p[1] > -0.08f && p[1] < 0.08f;
    }
    /* dal lontano al vicino: l'ordine del frame prima e' quasi giusto (insertion sort) */
    for (int i = 1; i < NP; i++) {
        const uint16_t v = ORB->order[i];
        int j = i - 1;
        while (j >= 0 && ORB->depth[ORB->order[j]] > ORB->depth[v]) {
            ORB->order[j + 1] = ORB->order[j];
            j--;
        }
        ORB->order[j + 1] = v;
    }
    const float fade = alpha * (1 - ex);
    if (fade < 0.01f) {
        return;
    }
    for (int n = 0; n < NP; n++) {
        const int i = ORB->order[n];
        const float near = clampf((ORB->depth[i] / (burst > 1 ? burst : 1) + 1.0f) * 0.5f, 0, 1);
        uint16_t col = band[i] ? acc : gfx_mix(C_TEXT3, C_TEXT, 0.2f + 0.8f * near);
        if (pulse > 0.02f && !band[i]) {
            col = gfx_mix(col, acc, clampf(pulse * 2.2f, 0, 0.7f));
        }
        if (red > 0) {
            col = gfx_mix(col, C_RED, red);
        }
        gfx_dot(sx[i], sy[i], (1.5f + 2.7f * near) * k * (1 + ex), col, fade * (0.3f + 0.7f * near));
    }
}

static void draw_keypad(float ox, float oy, float a)
{
    const bool locked_out = L.state == L_PIN && L.now < L.lockout_until;
    for (int k = 0; k < 12; k++) {
        const float x = ox + KEY_X[k % 3], y = oy + KEY_Y0 + (k / 3) * KEY_DY, s = L.key_s[k].x;
        if (k == K_CANCEL) {
            gfx_text(x, y + 4, &font_label, "CANCEL", C_TEXT2, a, ALIGN_CENTER, 0.6f);
            continue;
        }
        if (k == K_DEL) {
            if (L.nentry) {
                /* freccia a punti verso sinistra */
                for (int i = -2; i <= 2; i++) {
                    gfx_dot(x - 3 + (i < 0 ? -i : i) * 2.6f * s, y + i * 2.6f * s, 3.0f * s, C_TEXT, a);
                }
                gfx_rect(x - 3, y - 1.2f, 12 * s, 2.4f, 1.2f, C_TEXT, a);
            }
            continue;
        }
        const int digit = k == K_ZERO ? 0 : k + 1;
        gfx_dot(x, y, KEY_R * 2 * s, s < 0.97f ? C_TILE2 : C_TILE, a * (locked_out ? 0.4f : 1));
        char d[2] = { (char) ('0' + digit), 0 };
        gfx_dottext(x - 4.6f * s, y - 7.5f * s, 2.3f * s, 1.9f * s, d, C_TEXT, a * (locked_out ? 0.4f : 1), 0, ALIGN_LEFT, 1);
    }
}

static void draw_slots(float ox, float oy, float a)
{
    const float sh = L.shake.x * 0.35f;
    const uint16_t acc = ui_accent();
    for (int i = 0; i < 4; i++) {
        const float x = ox + W / 2 - 33 + i * 22 + sh, y = oy + SLOT_Y;
        if (i < L.nentry) {
            gfx_dot(x, y, 12, acc, a);
        } else {
            gfx_dot(x, y, 12, C_TEXT3, a);
            gfx_dot(x, y, 8, C_BG, a);
        }
    }
}

static const char *pin_title(void)
{
    if (L.state == L_PIN) {
        return "ENTER PASSCODE";
    }
    switch (L.su_step) {
    case SU_CURRENT: return "CURRENT PASSCODE";
    case SU_NEW: return "NEW PASSCODE";
    case SU_CONFIRM: return "CONFIRM PASSCODE";
    default: return "PASSCODE";
    }
}

static void draw_clock(float ox, float oy, float a)
{
    int hh, mm;
    ui_clock_hm(&hh, &mm);
    char hs[4], ms[4], date[32];
    snprintf(hs, sizeof(hs), "%02d", hh);
    snprintf(ms, sizeof(ms), "%02d", mm);
    const float pitch = 6.2f, dot = 4.6f;
    const float wg = gfx_dottext_width("00", pitch), total = wg * 2 + pitch * 3, x0 = ox + (W - total) / 2;
    gfx_dottext(x0, oy + 46, pitch, dot, hs, C_TEXT, a, 0.10f, ALIGN_LEFT, 1);
    const float colon = 0.35f + 0.65f * (0.5f + 0.5f * fcos((L.now - floorf(L.now)) * 6.2831853f));
    gfx_dottext(x0 + wg + pitch, oy + 46, pitch, dot, ":", ui_accent(), a * colon, 0, ALIGN_LEFT, 1);
    gfx_dottext(x0 + wg + pitch * 3, oy + 46, pitch, dot, ms, C_TEXT, a, 0.10f, ALIGN_LEFT, 1);
    ui_date_text(date, sizeof(date));
    gfx_text(ox + W / 2, oy + 112, &font_label, date, C_TEXT2, a, ALIGN_CENTER, 2.0f);
}

void lock_draw(void)
{
    if (L.state == L_UNLOCKED) {
        return;
    }
    const float ex = L.explode.x;
    if (L.state == L_SETUP) {
        /* configurazione: tastierino che sale sopra le impostazioni */
        const float o = clampf(L.overlay.x, 0, 1);
        const float oy = (1 - o) * H;
        gfx_rect(0, oy, W, H, 0, C_BG, 1);
        draw_cloud(W / 2, oy + 64, 30, 1);
        if (L.su_step == SU_CHOICE) {
            gfx_text(W / 2, oy + TITLE_Y, &font_label, "PASSCODE", C_TEXT2, 1, ALIGN_CENTER, 1.2f);
            static const char *const LBL[2] = { "CHANGE PASSCODE", "TURN PASSCODE OFF" };
            for (int i = 0; i < 2; i++) {
                const float s = L.choice_s[i].x, w = 140, h = 40, y = oy + 160 + i * 52;
                gfx_rect(W / 2 - w * s / 2, y + h * (1 - s) / 2, w * s, h * s, h * s / 2, i ? C_TILE2 : C_TILE, 1);
                gfx_text(W / 2, y + h / 2 + 4, &font_label, LBL[i], i ? C_RED : C_TEXT, 1, ALIGN_CENTER, 0.8f);
            }
            gfx_text(W / 2, oy + 290, &font_label, "CANCEL", C_TEXT2, 1, ALIGN_CENTER, 0.6f);
            return;
        }
        const bool msg = L.msg[0] && L.now < L.msg_until;
        gfx_text(W / 2, oy + TITLE_Y, &font_label, msg ? L.msg : pin_title(), msg ? C_RED : C_TEXT2, 1, ALIGN_CENTER, 1.2f);
        draw_slots(0, oy, 1);
        draw_keypad(0, oy, 1);
        return;
    }
    /* sblocco: lo sfondo nero sfuma e lascia vedere la home che rientra */
    const float bg = L.state == L_UNLOCKING ? 1 - clampf(ex * 1.4f, 0, 1) : 1;
    if (bg > 0.004f) {
        gfx_rect(0, 0, W, H, 0, C_BG, bg);
    }
    const float p = clampf(L.pin_p.x, 0, 1);
    const float lift = L.lift.x;                    /* negativo: il dito porta su */
    const float a_idle = (1 - p) * (L.state == L_UNLOCKING ? 1 - clampf(ex * 2, 0, 1) : 1);
    /* nuvola: dalla meta' bassa (bloccata) alla cima (tastierino) */
    const float cy = lerpf(198, 64, p) + lift * (1 - p) * 0.6f;
    const float rad = lerpf(60, 30, p);
    draw_cloud(W / 2, cy, rad, 1);
    if (a_idle > 0.01f) {
        draw_clock(0, lift * 0.35f - p * 40, a_idle);
        /* invito: chevron di punti che sale e scende */
        const float b = 4 * fsin(L.now * 3.0f);
        for (int i = -2; i <= 2; i++) {
            gfx_dot(W / 2 + i * 3.2f, 286 - (i < 0 ? -i : i) * -2.4f - 4 + b + lift, 3.0f, C_TEXT2, a_idle);
        }
        gfx_text(W / 2, 306 + lift, &font_label, lock_has_pin() ? "SWIPE UP TO ENTER PASSCODE" : "SWIPE UP TO UNLOCK",
                 C_TEXT2, a_idle, ALIGN_CENTER, 0.8f);
    }
    const float a_pin = p * (L.state == L_UNLOCKING ? 1 - clampf(ex * 2, 0, 1) : 1);
    if (a_pin > 0.01f) {
        const float oy = (1 - p) * 60;
        const bool locked_out = L.now < L.lockout_until;
        char t[32];
        if (locked_out) {
            snprintf(t, sizeof(t), "TRY AGAIN IN %d S", (int) (L.lockout_until - L.now) + 1);
        }
        gfx_text(W / 2, oy + TITLE_Y, &font_label, locked_out ? t : pin_title(), locked_out ? C_RED : C_TEXT2, a_pin,
                 ALIGN_CENTER, 1.2f);
        draw_slots(0, oy, a_pin);
        draw_keypad(0, oy, a_pin);
    }
}

/* ---------------------------------------------------------------- tocchi */

static int key_at(float x, float y, float oy)
{
    for (int k = 0; k < 12; k++) {
        const float dx = x - KEY_X[k % 3], dy = y - (oy + KEY_Y0 + (k / 3) * KEY_DY);
        if (dx * dx + dy * dy < (KEY_R + 3) * (KEY_R + 3)) {
            return k;
        }
    }
    return -1;
}

static void press_key(int k)
{
    if (k == K_CANCEL) {
        if (L.state == L_SETUP) {
            exit_setup(NULL);
        } else {
            clear_entry();
            tune(&L.pin_p, 0.42f, 0.86f);
            spring_to(&L.pin_p, 0);
            L.state = L_LOCKED;
        }
        return;
    }
    if (k == K_DEL) {
        if (L.nentry) {
            L.entry[--L.nentry] = 0;
        }
        return;
    }
    if (L.nentry >= 4) {
        return;
    }
    L.entry[L.nentry++] = (char) ('0' + (k == K_ZERO ? 0 : k + 1));
    L.entry[L.nentry] = 0;
    L.pulse.v = 6;                  /* la nuvola batte */
    spring_to(&L.pulse, 0);
    if (L.nentry == 4) {
        entry_done();
    }
}

static void to_pin_or_unlock(void)
{
    if (lock_has_pin()) {
        L.state = L_PIN;
        clear_entry();
        tune(&L.pin_p, 0.42f, 0.86f);
        spring_to(&L.pin_p, 1);
    } else {
        start_unlock();
    }
    spring_to(&L.lift, 0);
}

void lock_touch(int phase, float x, float y, float vx, float vy)
{
    const bool keypad = L.state == L_PIN || (L.state == L_SETUP && L.su_step != SU_CHOICE);
    const float oy = L.state == L_SETUP ? (1 - clampf(L.overlay.x, 0, 1)) * H : (1 - clampf(L.pin_p.x, 0, 1)) * 60;
    if (phase == 0) {
        L.x0 = x;
        L.y0 = y;
        L.lx = x;
        L.t0 = L.now;
        L.g = G_NONE;
        L.key = -1;
        if (L.state == L_UNLOCKING) {
            return;
        }
        if (L.state == L_SETUP && L.su_step == SU_CHOICE) {
            for (int i = 0; i < 2; i++) {
                if (fabsf(x - W / 2) < 72 && y > oy + 160 + i * 52 && y < oy + 200 + i * 52) {
                    L.g = G_CHOICE;
                    L.choice = i;
                    tune(&L.choice_s[i], 0.2f, 1.0f);
                    spring_to(&L.choice_s[i], 0.94f);
                }
            }
            if (L.g == G_NONE && y > oy + 275) {
                exit_setup(NULL);
            }
            return;
        }
        if (keypad && !(L.state == L_PIN && L.now < L.lockout_until)) {
            L.key = key_at(x, y, oy);
            if (L.key >= 0) {
                L.g = G_KEY;
                tune(&L.key_s[L.key], 0.12f, 1.0f);
                spring_to(&L.key_s[L.key], 0.88f);
            }
        }
        return;
    }
    if (phase == 1) {
        const float dx = x - L.x0, dy = y - L.y0;
        if (L.g == G_NONE && L.state == L_LOCKED && (fabsf(dx) > 8 || fabsf(dy) > 8)) {
            L.g = fabsf(dy) >= fabsf(dx) ? G_LIFT : G_SPIN;
        }
        if (L.g == G_NONE && L.state == L_PIN && dy > 12 && fabsf(dy) > fabsf(dx)) {
            L.g = G_SWIPE_DOWN;
        }
        if (L.g == G_LIFT) {
            spring_set(&L.lift, dy < 0 ? -rubberband(-dy, 260) : rubberband(dy, 260) * 0.3f);
        } else if (L.g == G_SPIN) {
            L.ry += (x - L.lx) * 0.012f;
            L.lx = x;
        } else if (L.g == G_KEY && key_at(x, y, oy) != L.key) {
            tune(&L.key_s[L.key], 0.3f, 0.6f);
            spring_to(&L.key_s[L.key], 1);
            L.g = G_NONE;
        }
        return;
    }
    /* fine del tocco */
    switch (L.g) {
    case G_KEY:
        tune(&L.key_s[L.key], 0.3f, 0.6f);
        spring_to(&L.key_s[L.key], 1);
        press_key(L.key);
        break;
    case G_LIFT:
        if (L.lift.x < -70 || vy < -500) {
            L.lift.v = vy;
            to_pin_or_unlock();
        } else {
            tune(&L.lift, 0.36f, 0.82f);
            L.lift.v = vy;
            spring_to(&L.lift, 0);
        }
        break;
    case G_SPIN:
        L.spin = clampf(vx * 0.012f, -12, 12);
        break;
    case G_SWIPE_DOWN:
        if (y - L.y0 > 60) {
            press_key(K_CANCEL);
        }
        break;
    case G_CHOICE:
        tune(&L.choice_s[L.choice], 0.3f, 0.6f);
        spring_to(&L.choice_s[L.choice], 1);
        if (phase == 2 && L.choice == 0) {
            L.su_step = SU_NEW;
            clear_entry();
        } else if (phase == 2 && L.choice == 1) {
            pin_save(NULL);
            L.test_pin = false;
            exit_setup("PASSCODE OFF");
        }
        break;
    default:
        /* tocco breve sulla schermata bloccata: al codice (o un saltello della scritta) */
        if (L.state == L_LOCKED && phase == 2 && lock_has_pin()) {
            to_pin_or_unlock();
        } else if (L.state == L_LOCKED && phase == 2) {
            L.lift.v = -380;
            spring_to(&L.lift, 0);
        }
        break;
    }
    L.g = G_NONE;
}

void lock_motion(bool on)
{
    spring_to(&L.motion, on ? 1.0f : 0.0f);
}
