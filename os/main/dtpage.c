/*
 * Nucleo - Impostazioni > Data e ora
 *
 * Un selettore a rotelle come quello di iOS: giorno, mese, anno, ore, minuti. Ore, minuti, giorni e
 * mesi girano senza fine, gli anni si tendono ai bordi. I giorni che il mese non ha restano in
 * grigio e, se ci si ferma sopra, la rotella torna all'ultimo valido. Quando tutte le rotelle sono
 * ferme l'ora si imposta (secondi a zero), come su iOS.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "motion.h"
#include "font.h"
#include "gfx.h"
#include "apps.h"
#include "nk.h"
#include "lcd.h"
#include "picker.h"
#include "clock.h"
#include "dtpage.h"

#define W LCD_W
#define H LCD_H
#define M 8
#define CY      160.0f                  /* centro del selettore */
#define YEAR0   2000
#define YEARS   100

enum { WD_DAY, WD_MON, WD_YEAR, WD_HOUR, WD_MIN, WD_N };

static const char *MONTH_NAMES[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

typedef struct {
    wheel_t wh[WD_N];
    int active;
    bool grabbed;
    spring_t back_s;
    float back_w;
    bool pressing;
    bool ready;
} dtpage_t;
/* le rotelle della data e dell'ora: solo con la pagina aperta */
static dtpage_t *DTP;
#define D (*DTP)
static bool DTP_open;

static void DTP_free(void *ctx)
{
    (void) ctx;
    if (!DTP_open && DTP) {
        heap_caps_free(DTP);
        DTP = NULL;
    }
}

static bool DTP_alloc(void)
{
    DTP_open = true;
    if (DTP) {
        return true;
    }
    DTP = heap_caps_calloc(1, sizeof(dtpage_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!DTP) {
        return false;
    }
    return true;
}

/* dopo l'animazione di chiusura (che disegna ancora): la RAM torna libera */
static void DTP_release_later(void)
{
    DTP_open = false;
    NFMainThread.dispatchAfter(900, DTP_free, NULL);
}

static int days_in(int year, int month)
{
    static const uint8_t DAYS[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return month == 2 && leap ? 29 : DAYS[month - 1];
}

static int cur_days(void)
{
    return days_in(YEAR0 + D.wh[WD_YEAR].value, D.wh[WD_MON].value + 1);
}

static void label_day(const wheel_t *w, int i, char *b, int n)
{
    (void) w;
    snprintf(b, n, "%d", i + 1);
}

static void label_month(const wheel_t *w, int i, char *b, int n)
{
    (void) w;
    snprintf(b, n, "%s", MONTH_NAMES[i % 12]);
}

static void label_year(const wheel_t *w, int i, char *b, int n)
{
    (void) w;
    snprintf(b, n, "%d", YEAR0 + i);
}

static void label_2d(const wheel_t *w, int i, char *b, int n)
{
    (void) w;
    snprintf(b, n, "%02d", i);
}

static bool day_valid(const wheel_t *w, int i)
{
    (void) w;
    return i < cur_days();
}

static void column(int k, float x, float w, int align, float pad, int n, bool loop, int value, wheel_label_fn label)
{
    wheel_t *wh = &D.wh[k];
    wheel_init(wh, n, loop, value);
    wh->x = x;
    wh->w = w;
    wh->align = align;
    wh->pad = pad;
    wh->font = &font_title;
    wh->label = label;
    wh->valid = NULL;
}

void dtpage_enter(void)
{
    if (!DTP_alloc()) {
        return;
    }
    struct tm t;
    clock_now(&t);
    /* dal bordo sinistro si torna indietro: le rotelle cominciano piu' in la' */
    column(WD_DAY, 16, 36, ALIGN_RIGHT, 6, 31, true, t.tm_mday - 1, label_day);
    column(WD_MON, 52, 50, ALIGN_LEFT, 8, 12, true, t.tm_mon, label_month);
    column(WD_YEAR, 102, 56, ALIGN_LEFT, 2, YEARS, false, t.tm_year + 1900 - YEAR0, label_year);
    column(WD_HOUR, 164, 36, ALIGN_RIGHT, 6, 24, true, t.tm_hour, label_2d);
    column(WD_MIN, 200, 36, ALIGN_LEFT, 6, 60, true, t.tm_min, label_2d);
    D.wh[WD_DAY].valid = day_valid;
    D.active = -1;
    D.pressing = false;
    spring_init(&D.back_s, 1, 0.38f, 0.58f);
    D.ready = true;
}

void dtpage_leave(void)
{
    if (DTP) {
        D.active = -1;
    }
    DTP_release_later();
}

static bool any_moving(void)
{
    for (int k = 0; k < WD_N; k++) {
        if (wheel_moving(&D.wh[k])) {
            return true;
        }
    }
    return false;
}

void dtpage_frame(float now, float dt)
{
    if (!DTP) {
        return;
    }
    (void) now;
    if (!D.ready) {
        return;
    }
    spring_step(&D.back_s, dt);
    for (int k = 0; k < WD_N; k++) {
        wheel_step(&D.wh[k], dt);
    }
    D.wh[WD_DAY].valid_ver = (uint32_t) cur_days();
    if (any_moving() || D.active >= 0) {
        return;
    }
    bool changed = false;
    for (int k = 0; k < WD_N; k++) {
        changed |= D.wh[k].changed;
        D.wh[k].changed = false;
    }
    if (!changed) {
        return;
    }
    const int dim = cur_days();
    if (D.wh[WD_DAY].value >= dim) {
        wheel_set(&D.wh[WD_DAY], dim - 1, true);    /* il 31 di novembre non c'e': si torna al 30 */
        return;
    }
    clock_set_local(YEAR0 + D.wh[WD_YEAR].value, D.wh[WD_MON].value + 1, D.wh[WD_DAY].value + 1,
                    D.wh[WD_HOUR].value, D.wh[WD_MIN].value);
}

void dtpage_draw(float ox, float oy)
{
    if (!DTP) {
        return;
    }
    if (!D.ready) {
        return;
    }
    D.back_w = ui_draw_back(ox + M, oy + 30, "SETTINGS", D.back_s.x, 1);
    gfx_dottext(ox + W - M - 4, oy + 37, 2.0f, 1.6f, "DATE/TIME", C_TEXT2, 1, 0, ALIGN_RIGHT, 1);
    /* la fascia della selezione, come su iOS: un rettangolo chiaro dietro la riga al centro */
    gfx_rect(ox + M, oy + CY - PICK_ROW / 2, W - 2 * M, PICK_ROW, 9, C_TILE2, 1);
    for (int k = 0; k < WD_N; k++) {
        wheel_draw(&D.wh[k], ox, oy + CY);
    }
    /* la data per intero sotto il selettore */
    struct tm t;
    clock_now(&t);
    static const char *WD = "SUNMONTUEWEDTHUFRISAT";
    char b[48];
    snprintf(b, sizeof(b), "%.3s %02d %.3s %04d  %02d:%02d", WD + 3 * t.tm_wday, t.tm_mday,
             "JANFEBMARAPRMAYJUNJULAUGSEPOCTNOVDEC" + 3 * t.tm_mon, t.tm_year + 1900, t.tm_hour, t.tm_min);
    gfx_text(ox + W / 2, oy + CY + PICK_R + 22, &font_label, b, C_TEXT2, 1, ALIGN_CENTER, 1.0f);
    gfx_text(ox + W / 2, oy + CY + PICK_R + 38, &font_label, "TIME ZONE  ROME", C_TEXT3, 1, ALIGN_CENTER, 1.0f);
}

int dtpage_touch(int phase, float x, float y, float vy)
{
    if (!DTP) {
        return 1;
    }
    const bool on_back = y > 24 && y < 30 + 28 + 8 && x < M + D.back_w + 10;
    if (phase == 0) {
        D.pressing = on_back;
        D.active = -1;
        if (on_back) {
            spring_params(&D.back_s, 0.2f, 1.0f);
            spring_to(&D.back_s, 0.92f);
            return 0;
        }
        for (int k = 0; k < WD_N; k++) {
            if (wheel_hit(&D.wh[k], x, y, CY)) {
                D.active = k;
                D.grabbed = false;
                wheel_touch_begin(&D.wh[k]);
            }
        }
        return 0;
    }
    if (phase == 1) {
        if (D.pressing && !on_back) {
            D.pressing = false;
            spring_params(&D.back_s, 0.38f, 0.58f);
            spring_to(&D.back_s, 1);
        }
        if (D.active >= 0) {
            if (!D.grabbed) {
                wheel_grab(&D.wh[D.active], y);     /* da qui, senza saltare la soglia del tocco */
                D.grabbed = true;
            } else {
                wheel_drag(&D.wh[D.active], y);
            }
        }
        return 0;
    }
    if (D.pressing) {
        D.pressing = false;
        spring_params(&D.back_s, 0.38f, 0.58f);
        spring_to(&D.back_s, 1);
        return on_back ? 1 : 0;
    }
    if (D.active >= 0) {
        wheel_t *w = &D.wh[D.active];
        if (phase == 2 && !D.grabbed) {
            wheel_tap(w, y, CY);
        } else {
            wheel_release(w, D.grabbed ? vy : 0);
        }
        D.active = -1;
    }
    return 0;
}

bool dtpage_text(char *b, int n)
{
    struct tm t;
    clock_now(&t);
    snprintf(b, n, "%02d %.3s %04d  %02d:%02d", t.tm_mday, "JANFEBMARAPRMAYJUNJULAUGSEPOCTNOVDEC" + 3 * t.tm_mon,
             t.tm_year + 1900, t.tm_hour, t.tm_min);
    return true;
}
