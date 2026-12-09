/*
 * Nucleo - rotella di un selettore (vedi picker.h)
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "gfx.h"
#include "apps.h"
#include "esp_attr.h"
#include "picker.h"

enum { M_IDLE, M_FINGER, M_DECEL, M_SPRING };

#define RATE        0.998f              /* decelerazione di UIScrollView, al millisecondo */
#define PROJECT_S   (RATE / (1 - RATE) / 1000.0f)   /* dove si fermerebbe: v * 0.4995 s */
#define SNAP_V      1.2f                /* sotto questa velocita' (righe/s) ci si aggancia e basta */

static float wrapf(float v, float n)
{
    v = fmodf(v, n);
    return v < 0 ? v + n : v;
}

static int wrapi(int v, int n)
{
    v %= n;
    return v < 0 ? v + n : v;
}

static float clampf_(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void wheel_init(wheel_t *w, int n, bool loop, int value)
{
    w->n = n;
    w->loop = loop;
    w->pos = (float) value;
    w->vel = 0;
    w->mode = M_IDLE;
    w->value = value;
    w->changed = false;
    w->caught = false;
    spring_init(&w->sp, w->pos, 0.32f, 1.0f);
}

static void spring_go(wheel_t *w, float target, float v)
{
    spring_init(&w->sp, w->pos, 0.32f, 1.0f);
    w->sp.v = v;
    spring_to(&w->sp, target);
    w->mode = M_SPRING;
}

/* la riga piu' vicina a target che vale value (le circolari hanno infinite copie) */
static float nearest_copy(const wheel_t *w, int value, float around)
{
    if (!w->loop) {
        return (float) value;
    }
    const float k = roundf((around - value) / w->n);
    return value + k * w->n;
}

void wheel_set(wheel_t *w, int value, bool animated)
{
    if (animated) {
        spring_go(w, nearest_copy(w, value, w->pos), 0);
    } else {
        w->pos = (float) value;
        w->mode = M_IDLE;
        w->value = value;
    }
}

bool wheel_moving(const wheel_t *w)
{
    return w->mode != M_IDLE;
}

bool wheel_hit(const wheel_t *w, float x, float y, float cy)
{
    return x >= w->x && x < w->x + w->w && fabsf(y - cy) < PICK_R;
}

void wheel_touch_begin(wheel_t *w)
{
    /* un dito sulla rotella che corre la ferma dov'e' */
    w->caught = w->mode == M_DECEL || w->mode == M_SPRING;
    if (w->caught) {
        w->mode = M_IDLE;
    }
}

void wheel_grab(wheel_t *w, float y)
{
    w->mode = M_FINGER;
    w->grab_pos = w->pos;
    w->grab_y = y;
}

void wheel_drag(wheel_t *w, float y)
{
    if (w->mode != M_FINGER) {
        return;
    }
    const float raw = w->grab_pos - (y - w->grab_y) / PICK_ROW;
    if (w->loop) {
        w->pos = raw;
        return;
    }
    /* oltre la prima e l'ultima riga la rotella si tende (rubber band di UIScrollView) */
    const float last = (float) (w->n - 1);
    if (raw < 0) {
        w->pos = -rubberband(-raw * PICK_ROW, 2 * PICK_R) / PICK_ROW;
    } else if (raw > last) {
        w->pos = last + rubberband((raw - last) * PICK_ROW, 2 * PICK_R) / PICK_ROW;
    } else {
        w->pos = raw;
    }
}

static void settle(wheel_t *w)
{
    w->mode = M_IDLE;
    w->vel = 0;
    const int v = w->loop ? wrapi((int) lroundf(w->pos), w->n) : (int) clampf_(roundf(w->pos), 0, w->n - 1);
    w->pos = w->loop ? wrapf(roundf(w->pos), (float) w->n) : (float) v;
    if (v != w->value) {
        w->value = v;
        w->changed = true;
    }
}

void wheel_release(wheel_t *w, float vy)
{
    if (w->mode != M_FINGER) {
        /* toccata e lasciata senza trascinare: se correva, si aggancia dove l'ha fermata il dito */
        if (w->caught) {
            spring_go(w, roundf(w->pos), 0);
        }
        w->caught = false;
        return;
    }
    w->caught = false;
    const float v = -vy / PICK_ROW;
    const float last = (float) (w->n - 1);
    if (!w->loop && (w->pos < 0 || w->pos > last)) {
        spring_go(w, w->pos < 0 ? 0 : last, v);     /* torna dentro con una molla */
        return;
    }
    if (fabsf(v) < SNAP_V) {
        spring_go(w, roundf(w->pos), v);
        return;
    }
    /* decelerazione esponenziale verso la riga dove si sarebbe fermata: ci arriva esatta */
    float to = roundf(w->pos + v * PROJECT_S);
    if (!w->loop) {
        to = clampf_(to, 0, last);
    }
    w->from = w->pos;
    w->to = to;
    w->t = 0;
    w->mode = M_DECEL;
}

void wheel_tap(wheel_t *w, float y, float cy)
{
    if (w->caught) {
        wheel_release(w, 0);
        return;
    }
    const float d = clampf_((y - cy) / PICK_R, -0.999f, 0.999f);
    const int k = (int) lroundf(asinf(d) * PICK_R / PICK_ROW);
    if (!k) {
        return;
    }
    float to = roundf(w->pos) + k;
    if (!w->loop) {
        to = clampf_(to, 0, w->n - 1);
    }
    spring_go(w, to, 0);
}

bool wheel_step(wheel_t *w, float dt)
{
    switch (w->mode) {
    case M_DECEL: {
        w->t += dt;
        const float f = powf(RATE, w->t * 1000.0f);
        w->pos = w->to + (w->from - w->to) * f;
        if (fabsf(w->pos - w->to) * PICK_ROW < 0.2f) {
            w->pos = w->to;
            settle(w);
        }
        return true;
    }
    case M_SPRING:
        spring_step(&w->sp, dt);
        w->pos = w->sp.x;
        if (!spring_moving(&w->sp)) {
            w->pos = w->sp.target;
            settle(w);
        }
        return true;
    case M_FINGER:
        return true;
    default:
        return false;
    }
}

/* ---------------------------------------------------------------- disegno */

/*
 * Il cilindro per riga di pixel, calcolato una volta: per lo scostamento dy dal centro (0..2R),
 * U[dy] e' la lunghezza d'arco fino al bordo alto della riga di pixel, C[dy] il coseno a meta' riga.
 */
#define RI ((int) PICK_R)
static float s_u[2 * RI + 1];
static uint8_t s_alpha[2 * RI];             /* fuori dalla fascia: sfuma con l'inclinazione (0..32) */
static bool s_cyl_ok;

static void cylinder_init(void)
{
    for (int i = 0; i <= 2 * RI; i++) {
        const float d = clampf_((i - PICK_R) / PICK_R, -1, 1);
        s_u[i] = asinf(d) * PICK_R;
    }
    for (int i = 0; i < 2 * RI; i++) {
        const float um = (s_u[i] + s_u[i + 1]) * 0.5f, c = cosf(um / PICK_R);
        s_alpha[i] = fabsf(um) < PICK_ROW * 0.5f ? 32 : (uint8_t) (0.7f * c * c * 32 + 0.5f);
    }
    s_cyl_ok = true;
}

static inline uint32_t spread(uint16_t c)
{
    return (c | (uint32_t) c << 16) & 0x07E0F81F;
}

static inline uint16_t unspread(uint32_t v)
{
    v &= 0x07E0F81F;
    return (uint16_t) (v | v >> 16);
}

static const font_glyph_t *glyph_of(const font_t *f, char c)
{
    if (c < 32 || c > 126) {
        c = '?';
    }
    return &f->glyphs[c - 32];
}

static inline int nib(const font_t *f, const font_glyph_t *g, int x, int y)
{
    const uint32_t i = (uint32_t) (y * g->w + x);
    const uint8_t b = f->bits[g->off + i / 2];
    return (i & 1) ? (b & 15) : (b >> 4);
}

/* le righe visibili, preparate al momento del disegno: testo gia' posato in pixel interi */
static void prepare_rows(wheel_t *w)
{
    const font_t *f = w->font;
    const int k0 = (int) floorf(w->pos - 1.5708f * PICK_R / PICK_ROW - 0.5f);     /* un quarto di cilindro sopra */
    w->k0 = k0;
    w->nrows = 0;
    for (int k = k0; k < k0 + PICK_MAXROWS; k++) {
        wheel_row_t *r = &w->rows[w->nrows++];
        r->ng = 0;
        int idx = k;
        if (w->loop) {
            idx = wrapi(k, w->n);
        } else if (k < 0 || k >= w->n) {
            continue;
        }
        char txt[12];
        w->label(w, idx, txt, sizeof(txt));
        r->color = spread(!w->valid || w->valid(w, idx) ? C_TEXT : C_TEXT3);
        float tw = 0;
        for (const char *p = txt; *p; p++) {
            tw += glyph_of(f, *p)->adv16 / 16.0f;
        }
        float pen = w->align == ALIGN_LEFT ? w->pad : w->align == ALIGN_RIGHT ? w->w - w->pad - tw : (w->w - tw) * 0.5f;
        for (const char *p = txt; *p && r->ng < PICK_MAXGLYPHS; p++) {
            const font_glyph_t *g = glyph_of(f, *p);
            if (g->w && g->h) {
                r->g[r->ng] = g;
                r->gx[r->ng] = (int16_t) lroundf(pen + g->xo);
                r->ng++;
            }
            pen += g->adv16 / 16.0f;
        }
    }
}

static void IRAM_ATTR wheel_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    const wheel_t *w = ctx;
    const font_t *f = w->font;
    const int left = w->ox, right = w->ox + (int) w->w, cy = w->oy;
    const int cx0 = x0 > left ? x0 : left, cx1 = x1 < right ? x1 : right;
    const int top = y0 > cy - RI ? y0 : cy - RI, bot = y1 < cy + RI ? y1 : cy + RI;
    if (cx0 >= cx1 || top >= bot) {
        return;
    }
    /* linea di base: il centro delle cifre sul centro della riga */
    const font_glyph_t *g0 = glyph_of(f, '0');
    const float base = -(g0->yo + g0->h * 0.5f);
    const float cpos = w->pos * PICK_ROW;
    for (int y = top; y < bot; y++) {
        const int dy = y - (cy - RI);
        const float c0 = cpos + s_u[dy], c1 = cpos + s_u[dy + 1];
        const int alpha = s_alpha[dy];
        if (!alpha) {
            continue;
        }
        const int ka = (int) floorf((c0 + PICK_ROW * 0.5f) / PICK_ROW);
        const int kb = (int) floorf((c1 + PICK_ROW * 0.5f - 1e-3f) / PICK_ROW);
        uint16_t *row = buf + (y - by0) * stride;
        for (int k = ka; k <= kb; k++) {
            const int ri = k - w->k0;
            if (ri < 0 || ri >= w->nrows) {
                continue;
            }
            const wheel_row_t *r = &w->rows[ri];
            if (!r->ng) {
                continue;
            }
            float v0 = c0 - k * PICK_ROW, v1 = c1 - k * PICK_ROW;
            v0 = v0 < -PICK_ROW * 0.5f ? -PICK_ROW * 0.5f : v0;
            v1 = v1 > PICK_ROW * 0.5f ? PICK_ROW * 0.5f : v1;
            if (v1 <= v0) {
                continue;
            }
            /* righe del glifo coperte da questa riga di pixel, con il loro peso (somma 256) */
            const float span = v1 - v0;
            for (int gi = 0; gi < r->ng; gi++) {
                const font_glyph_t *g = r->g[gi];
                const float r0 = v0 - base - g->yo, r1 = v1 - base - g->yo;
                if (r1 <= 0 || r0 >= g->h) {
                    continue;
                }
                int js = (int) floorf(r0), je = (int) ceilf(r1);
                js = js < 0 ? 0 : js;
                je = je > g->h ? g->h : je;
                int wt[8], nj = 0;
                const int step = (je - js) > 8 ? (je - js + 7) / 8 : 1;    /* righe molto schiacciate: a campioni */
                for (int j = js; j < je && nj < 8; j += step) {
                    const float a = j < r0 ? r0 : (float) j, b = j + step > r1 ? r1 : (float) (j + step);
                    wt[nj++] = b > a ? (int) ((b - a) / span * 256 * alpha / 32 / step + 0.5f) : 0;
                }
                const int gx0 = w->ox + r->gx[gi];
                int sx0 = gx0 > cx0 ? gx0 : cx0, sx1 = gx0 + g->w < cx1 ? gx0 + g->w : cx1;
                for (int x = sx0; x < sx1; x++) {
                    const int gx = x - gx0;
                    int acc = 0;
                    for (int q = 0, j = js; q < nj; q++, j += step) {
                        acc += wt[q] * nib(f, g, gx, j);
                    }
                    int a = (acc * 32 + 15 * 128) / (15 * 256);     /* 0..32 */
                    if (a <= 0) {
                        continue;
                    }
                    a = a > 32 ? 32 : a;
                    uint16_t *d = row + (x - bx0);
                    const uint32_t bg = spread(__builtin_bswap16(*d));
                    *d = __builtin_bswap16(unspread((r->color * a + bg * (32 - a)) >> 5));
                }
            }
        }
    }
}

void wheel_draw(wheel_t *w, float ox, float cy)
{
    if (!s_cyl_ok) {
        cylinder_init();
    }
    w->ox = (int) lroundf(ox + w->x);
    w->oy = (int) lroundf(cy);
    prepare_rows(w);
    const uint32_t ver = (uint32_t) lroundf(w->pos * PICK_ROW * 8) * 2654435761u ^ w->valid_ver * 40503u;
    gfx_custom(w->ox, w->oy - PICK_R, w->w, 2 * PICK_R, wheel_raster, w, ver);
}
