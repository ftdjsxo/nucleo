/*
 * Nucleo - motore grafico (vedi gfx.h)
 *
 * Rasterizzazione a span: ogni forma (rettangolo ad angoli continui, disco)
 * e' descritta riga per riga dal suo intervallo [l, r) in 4 sotto-righe;
 * i pixel interni si riempiono a parole da 32 bit, solo quelli di bordo si
 * miscelano con la copertura calcolata. I pixel nel buffer sono gia' nel
 * formato del pannello (RGB565 big endian).
 */
#include <stddef.h>
#include <stdlib.h>
#include "esp_log.h"
#include <string.h>
#include <math.h>
#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "gfx.h"
#include "fastmath.h"
#include "lcd.h"
#include "runloop.h"

#if NUCLEO_FULL
#define GFX_MAX_CMDS    512
#else
#define GFX_MAX_CMDS    400     /* senza PSRAM: 13 KB di RAM interna in piu' (il frame piu' fitto ne usa 339) */
#endif
#define POOL_BYTES      4096    /* testi e bitmap dei comandi di un frame */
#define TEXT_MAX        28
#define CORNER_EXT      1.25f   /* l'angolo continuo si estende oltre il raggio nominale */
#define CORNER_N        4.0f    /* esponente della superellisse */
#define PROF_N          64

enum { CMD_RECT = 1, CMD_DOT, CMD_TEXT, CMD_DOTTEXT, CMD_DOTICON, CMD_TRI, CMD_CUSTOM };

typedef struct {
    uint8_t type;
    uint8_t align;
    uint8_t alpha;          /* 0..255 */
    uint8_t ghost;          /* opacita' dei punti spenti (testo a punti) */
    uint16_t color;
    uint16_t slen;          /* byte di s */
    grect_t clip;           /* gia' intersecato con lo schermo */
    grect_t bbox;           /* gia' intersecato con il clip */
    float a, b, c, d, e, f;
    const void *ptr;
    void *ctx;
    uint32_t version;
    const char *s;          /* nel pool del frame; ultimo campo: escluso dal memcmp */
} gcmd_t;

/*
 * La lista del frame che si costruisce, intera. Del frame gia' mostrato basta sapere cosa c'era e dove:
 * un'impronta di ogni comando (testo compreso) e il suo riquadro, 12 byte invece di 64 piu' i testi.
 * Una lista sola invece di due: 25 KB di RAM interna in meno, e il confronto costa lo stesso.
 */
typedef struct {
    uint32_t h;
    grect_t bbox;
} gprev_t;

static gcmd_t s_list[GFX_MAX_CMDS];
static int s_count;
static char s_pool[POOL_BYTES];
static int s_pool_n;
static gprev_t s_prev[GFX_MAX_CMDS];
static int s_nprev;
static bool s_first = true;
static grect_t s_clip;
static grect_t s_base;          /* il clip dei comandi non esce mai da qui */
static float s_layer = 1.0f;
static float s_prof[PROF_N + 1];

/* ---------------------------------------------------------------- font a punti */

typedef struct {
    char ch;
    uint8_t w;
    uint8_t rows[7];
} dotglyph_t;

/* Matrice 5x7, bit 4 = colonna sinistra */
static const dotglyph_t s_dots[] = {
    { '0', 5, { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { '1', 5, { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', 5, { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } },
    { '3', 5, { 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E } },
    { '4', 5, { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } },
    { '5', 5, { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', 5, { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } },
    { '7', 5, { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', 5, { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } },
    { '9', 5, { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { ':', 1, { 0x00, 0x10, 0x10, 0x00, 0x10, 0x10, 0x00 } },
    { '.', 1, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10 } },
    { ' ', 3, { 0, 0, 0, 0, 0, 0, 0 } },
    { '-', 3, { 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00 } },
    { '%', 5, { 0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13 } },
    { '/', 5, { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 } },
    { '#', 5, { 0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A } },
    { '+', 5, { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 } },
    { '\x7f', 3, { 0x08, 0x14, 0x08, 0x00, 0x00, 0x00, 0x00 } },   /* gradi */
    { 'A', 5, { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'B', 5, { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', 5, { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } },
    { 'D', 5, { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E } },
    { 'E', 5, { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } },
    { 'F', 5, { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'G', 5, { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { 'H', 5, { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'I', 3, { 0x1C, 0x08, 0x08, 0x08, 0x08, 0x08, 0x1C } },
    { 'J', 5, { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C } },
    { 'K', 5, { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } },
    { 'L', 5, { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', 5, { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'N', 5, { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 } },
    { 'O', 5, { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'P', 5, { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'Q', 5, { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D } },
    { 'R', 5, { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', 5, { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'T', 5, { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', 5, { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'V', 5, { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'W', 5, { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A } },
    { 'X', 5, { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', 5, { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 } },
    { 'Z', 5, { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F } },
};

static const dotglyph_t *dot_glyph(char ch)
{
    if (ch >= 'a' && ch <= 'z') {
        ch -= 32;
    }
    for (size_t i = 0; i < sizeof(s_dots) / sizeof(s_dots[0]); i++) {
        if (s_dots[i].ch == ch) {
            return &s_dots[i];
        }
    }
    return &s_dots[12];     /* spazio */
}

static int dot_columns(const char *s)
{
    int cols = 0, n = 0;
    for (; *s; s++, n++) {
        cols += dot_glyph(*s)->w;
    }
    return n ? cols + n - 1 : 0;
}

float gfx_dottext_width(const char *s, float pitch)
{
    return dot_columns(s) * pitch;
}

/* ---------------------------------------------------------------- utilita' */

static inline grect_t rect_isect(grect_t a, grect_t b)
{
    grect_t r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0,
                  a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
    return r;
}

static inline bool rect_empty(grect_t r)
{
    return r.x0 >= r.x1 || r.y0 >= r.y1;
}

static inline grect_t rect_union(grect_t a, grect_t b)
{
    if (rect_empty(a)) {
        return b;
    }
    if (rect_empty(b)) {
        return a;
    }
    grect_t r = { a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                  a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
    return r;
}

static inline grect_t rect_from_f(float x0, float y0, float x1, float y1)
{
    grect_t r = { (int16_t) ffloor(x0), (int16_t) ffloor(y0), (int16_t) fceil(x1), (int16_t) fceil(y1) };
    return r;
}

static const grect_t SCREEN = { 0, 0, GFX_W, GFX_H };

uint16_t gfx_mix(uint16_t a, uint16_t b, float t)
{
    if (t <= 0) {
        return a;
    }
    if (t >= 1) {
        return b;
    }
    const uint32_t k = (uint32_t) (t * 32.0f + 0.5f);
    const uint32_t x = (a | ((uint32_t) a << 16)) & 0x07E0F81F;
    const uint32_t y = (b | ((uint32_t) b << 16)) & 0x07E0F81F;
    uint32_t r = ((y * k + x * (32 - k)) >> 5) & 0x07E0F81F;
    return (uint16_t) (r | (r >> 16));
}

static inline uint32_t expand(uint16_t c)
{
    return (c | ((uint32_t) c << 16)) & 0x07E0F81F;
}

/* Miscela un pixel del buffer (big endian) con il colore espanso, a5 = 0..32 */
static inline void IRAM_ATTR blend_px(uint16_t *p, uint32_t fgx, uint32_t a5)
{
    const uint16_t d = __builtin_bswap16(*p);
    const uint32_t bg = (d | ((uint32_t) d << 16)) & 0x07E0F81F;
    uint32_t r = ((fgx * a5 + bg * (32 - a5)) >> 5) & 0x07E0F81F;
    *p = __builtin_bswap16((uint16_t) (r | (r >> 16)));
}

#if NUCLEO_HAS_PIE
/* Kernel vettoriali PIE (pie.S): 8 pixel per istruzione, indirizzi allineati a 16 byte */
extern void pie_fill_blocks(uint16_t *dst, uint32_t blocks8, uint32_t pattern);
extern void pie_blend_blocks(uint16_t *dst, uint32_t blocks16, const uint8_t *k);
extern void pie_shade_blocks(uint16_t *dst, uint32_t blocks16, const uint8_t *alpha, const uint8_t *k);

static const uint8_t s_shade_k[2] __attribute__((aligned(4))) = { 0x1F, 0x07 };
#endif

static inline void IRAM_ATTR shade_px(uint16_t *p, uint32_t a5)
{
    const uint16_t d = __builtin_bswap16(*p);
    uint32_t x = (d | ((uint32_t) d << 16)) & 0x07E0F81F;
    x = ((x * (32 - a5)) >> 5) & 0x07E0F81F;
    *p = __builtin_bswap16((uint16_t) (x | (x >> 16)));
}

/*
 * Scurisce n pixel del buffer verso il nero, ognuno con il suo alfa (0..32). Con le righe
 * allineate a 8 byte, n multiplo di 16 e alfa allineato a 16 lavora il kernel PIE.
 */
void IRAM_ATTR gfx_shade_span(uint16_t *p, int n, const uint8_t *a5)
{
#if NUCLEO_HAS_PIE
    if (!(((uintptr_t) p) & 7) && !(n & 15) && !(((uintptr_t) a5) & 15)) {
        pie_shade_blocks(p, (uint32_t) n >> 4, a5, s_shade_k);
        return;
    }
#endif
    for (int i = 0; i < n; i++) {
        if (a5[i]) {
            shade_px(&p[i], a5[i]);
        }
    }
}

static inline void IRAM_ATTR fill_row(uint16_t *p, int n, uint16_t csw)
{
    if (n <= 0) {
        return;
    }
#if NUCLEO_HAS_PIE
    if (n >= 24) {
        while (((uintptr_t) p) & 15) {
            *p++ = csw;
            n--;
        }
        const int blk = n >> 3;
        pie_fill_blocks(p, blk, csw | ((uint32_t) csw << 16));
        p += blk << 3;
        n &= 7;
        for (int i = 0; i < n; i++) {
            p[i] = csw;
        }
        return;
    }
#endif
    if (((uintptr_t) p) & 2) {
        *p++ = csw;
        n--;
    }
    const uint32_t c2 = csw | ((uint32_t) csw << 16);
    uint32_t *q = (uint32_t *) p;
    const int m = n >> 1;
    for (int i = 0; i < m; i++) {
        q[i] = c2;
    }
    if (n & 1) {
        p[n - 1] = csw;
    }
}

/* Colore costante (non scambiato) con alfa a5 = 0..32 su n pixel del buffer */
static void IRAM_ATTR blend_span(uint16_t *p, int n, uint16_t color, uint32_t fgx, uint32_t a5)
{
#if NUCLEO_HAS_PIE
    if (n >= 32) {
        while (((uintptr_t) p) & 15) {
            blend_px(p++, fgx, a5);
            n--;
        }
        const int blk = n >> 4;
        const uint8_t k[8] __attribute__((aligned(4))) = {
            (uint8_t) (color >> 11), (uint8_t) ((color >> 5) & 63), (uint8_t) (color & 31), (uint8_t) a5, 0x1F, 0x07,
        };
        pie_blend_blocks(p, blk, k);
        p += blk << 4;
        n &= 15;
    }
#else
    (void) color;
#endif
    for (int i = 0; i < n; i++) {
        blend_px(&p[i], fgx, a5);
    }
}

/* All'avvio: i kernel vettoriali devono dare gli stessi pixel del codice scalare */
#if NUCLEO_HAS_PIE
static void pie_selftest(void)
{
    static uint16_t a[64] __attribute__((aligned(16))), b[64];
    uint32_t seed = 12345, bad = 0, maxd = 0;
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < 64; i++) {
            seed = seed * 1103515245 + 12345;
            a[i] = b[i] = (uint16_t) (seed >> 8);
        }
        seed = seed * 1103515245 + 12345;
        const uint16_t color = (uint16_t) (seed >> 7);
        const uint32_t a5 = (seed >> 3) % 33;
        const uint8_t k[8] __attribute__((aligned(4))) = {
            (uint8_t) (color >> 11), (uint8_t) ((color >> 5) & 63), (uint8_t) (color & 31), (uint8_t) a5, 0x1F, 0x07,
        };
        pie_blend_blocks(a, 4, k);
        const uint32_t fgx = expand(color);
        for (int i = 0; i < 64; i++) {
            blend_px(&b[i], fgx, a5);
            const uint16_t x = __builtin_bswap16(a[i]), y = __builtin_bswap16(b[i]);
            const int dr = abs((x >> 11) - (y >> 11)), dg = abs(((x >> 5) & 63) - ((y >> 5) & 63)),
                      db = abs((x & 31) - (y & 31));
            const int d = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
            maxd = d > maxd ? d : maxd;
            bad += d > 1;
        }
    }
    /* scurimento con l'alfa per pixel, su righe allineate a 8 (non a 16) come quelle delle strisce */
    static uint16_t sh[4 + 64] __attribute__((aligned(16))), sr[64];
    static uint8_t al[64] __attribute__((aligned(16)));
    for (int round = 0; round < 20; round++) {
        for (int i = 0; i < 64; i++) {
            seed = seed * 1103515245 + 12345;
            sh[4 + i] = sr[i] = (uint16_t) (seed >> 8);
            al[i] = (uint8_t) ((seed >> 3) % 33);
        }
        gfx_shade_span(&sh[4], 64, al);
        for (int i = 0; i < 64; i++) {
            shade_px(&sr[i], al[i]);
            bad += sh[4 + i] != sr[i];
        }
    }
    static uint16_t f[40] __attribute__((aligned(16)));
    pie_fill_blocks(f, 5, 0xA5C3A5C3);
    for (int i = 0; i < 40; i++) {
        bad += f[i] != 0xA5C3;
    }
    if (bad) {
        ESP_LOGE("gfx", "kernel PIE: %lu pixel sbagliati (scarto massimo %lu)", (unsigned long) bad,
                 (unsigned long) maxd);
    } else {
        ESP_LOGI("gfx", "kernel PIE: ok (scarto massimo %lu sul canale, arrotondamento)", (unsigned long) maxd);
    }
}

/* ---------------------------------------------------------------- costruzione della lista */

#endif

static void start_worker(void);

void gfx_init(void)
{
    /* Profilo dell'angolo: rientro in funzione della distanza dal bordo dritto */
    for (int i = 0; i <= PROF_N; i++) {
        const float v = (float) i / PROF_N;
        s_prof[i] = 1.0f - powf(1.0f - powf(v, CORNER_N), 1.0f / CORNER_N);
    }
    start_worker();
#if NUCLEO_HAS_PIE
    pie_selftest();
#endif
}

void gfx_begin(void)
{
    s_count = 0;
    s_pool_n = 0;
    s_base = SCREEN;
    s_clip = SCREEN;
    s_layer = 1.0f;
}

void gfx_clip(float x0, float y0, float x1, float y1)
{
    s_clip = rect_isect(rect_from_f(x0, y0, x1, y1), s_base);
}

void gfx_noclip(void)
{
    s_clip = s_base;
}

void gfx_get_clip(int *x0, int *y0, int *x1, int *y1)
{
    *x0 = s_clip.x0;
    *y0 = s_clip.y0;
    *x1 = s_clip.x1;
    *y1 = s_clip.y1;
}

void gfx_base_clip(int x0, int y0, int x1, int y1)
{
    const grect_t r = { (int16_t) x0, (int16_t) y0, (int16_t) x1, (int16_t) y1 };
    s_base = rect_isect(r, SCREEN);
    s_clip = s_base;
}

void gfx_base_noclip(void)
{
    s_base = SCREEN;
    s_clip = SCREEN;
}

float gfx_get_layer_alpha(void)
{
    return s_layer;
}

void gfx_layer_alpha(float a)
{
    s_layer = a < 0 ? 0 : (a > 1 ? 1 : a);
}

static bool s_light;                    /* tema chiaro per i comandi che arrivano */
static uint16_t s_fill;                 /* il fondo delle strisce (ordine del pannello) */

void gfx_set_light(bool on)
{
    s_light = on;
}

bool gfx_get_light(void)
{
    return s_light;
}

void gfx_set_base_light(bool on)
{
    s_fill = on ? 0xFFFF : 0;
}

/* un grigio (i tre canali vicini) con la luminosita' rovesciata; un colore vero resta com'e' */
static uint16_t light_color(uint16_t c)
{
    const int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    const int r8 = r << 3 | r >> 2, g8 = g << 2 | g >> 4, b8 = b << 3 | b >> 2;
    const int mx = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
    const int mn = r8 < g8 ? (r8 < b8 ? r8 : b8) : (g8 < b8 ? g8 : b8);
    if (mx - mn > 24) {
        return c;
    }
    /* grigio neutro: in RGB565 il verde ha un bit in piu', invertire i canali da soli darebbe un grigio rosa */
    const int v = 255 - (r8 + g8 + b8) / 3;
    return RGB(v, v, v);
}

static gcmd_t *push(uint8_t type, uint16_t color, float alpha, grect_t bbox)
{
    if (s_light) {
        color = light_color(color);
    }
    alpha *= s_layer;
    if (alpha <= 0.002f || s_count >= GFX_MAX_CMDS) {
        return NULL;
    }
    bbox = rect_isect(bbox, s_clip);
    if (rect_empty(bbox)) {
        return NULL;
    }
    gcmd_t *c = &s_list[s_count++];
    memset(c, 0, sizeof(*c));
    c->type = type;
    c->color = color;
    c->alpha = (uint8_t) (alpha >= 1 ? 255 : alpha * 255.0f + 0.5f);
    c->clip = s_clip;
    c->bbox = bbox;
    return c;
}

/* Copia n byte (piu' lo zero finale) nel pool del frame */
static void pool_put(gcmd_t *c, const void *src, int n)
{
    if (s_pool_n + n + 1 > POOL_BYTES) {
        c->s = "";
        return;
    }
    char *d = &s_pool[s_pool_n];
    memcpy(d, src, n);
    d[n] = 0;
    s_pool_n += n + 1;
    c->s = d;
    c->slen = (uint16_t) n;
}

void gfx_rect(float x, float y, float w, float h, float radius, uint16_t color, float alpha)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    gcmd_t *c = push(CMD_RECT, color, alpha, rect_from_f(x, y, x + w, y + h));
    if (!c) {
        return;
    }
    float ext = radius * CORNER_EXT;
    const float lim = (w < h ? w : h) * 0.5f;
    c->a = x;
    c->b = y;
    c->c = w;
    c->d = h;
    c->e = ext > lim ? lim : ext;
}

void gfx_dot(float cx, float cy, float d, uint16_t color, float alpha)
{
    if (d <= 0.05f) {
        return;
    }
    const float r = d * 0.5f;
    gcmd_t *c = push(CMD_DOT, color, alpha, rect_from_f(cx - r, cy - r, cx + r, cy + r));
    if (!c) {
        return;
    }
    c->a = cx;
    c->b = cy;
    c->c = d;
}

static const font_glyph_t *glyph(const font_t *f, char ch)
{
    unsigned u = (unsigned char) ch;
    if (u == FONT_DEGREE) {
        return &f->glyphs[95];
    }
    if (u < 32 || u > 126) {
        u = '?';
    }
    return &f->glyphs[u - 32];
}

float gfx_text_width(const font_t *f, const char *s, float tracking)
{
    float w = 0;
    int n = 0;
    for (; *s; s++, n++) {
        w += glyph(f, *s)->adv16 / 16.0f;
    }
    return n ? w + (n - 1) * tracking : 0;
}

float gfx_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha,
               int align, float tracking)
{
    const float w = gfx_text_width(f, s, tracking);
    if (align == ALIGN_CENTER) {
        x -= w * 0.5f;
    } else if (align == ALIGN_RIGHT) {
        x -= w;
    }
    gcmd_t *c = push(CMD_TEXT, color, alpha,
                     rect_from_f(x - 2, y - f->ascent - 1, x + w + 3, y + f->descent + 1));
    if (!c) {
        return w;
    }
    c->a = x;
    c->b = y;
    c->e = tracking;
    c->ptr = f;
    pool_put(c, s, strnlen(s, TEXT_MAX - 1));
    return w;
}

void gfx_dottext(float x, float y, float pitch, float dot, const char *s, uint16_t color, float alpha,
                 float ghost, int align, float reveal)
{
    const float w = gfx_dottext_width(s, pitch);
    if (align == ALIGN_CENTER) {
        x -= w * 0.5f;
    } else if (align == ALIGN_RIGHT) {
        x -= w;
    }
    gcmd_t *c = push(CMD_DOTTEXT, color, alpha, rect_from_f(x - 1, y - 1, x + w + 1, y + 7 * pitch + 1));
    if (!c) {
        return;
    }
    c->a = x;
    c->b = y;
    c->c = pitch;
    c->d = dot;
    c->f = reveal;
    c->ghost = (uint8_t) (ghost * 255.0f + 0.5f);
    pool_put(c, s, strnlen(s, TEXT_MAX - 1));
}

void gfx_dottext_vert(float x, float y, float pitch, float dot, const char *s, uint16_t color, float alpha, int align)
{
    const float w = gfx_dottext_width(s, pitch);
    if (align == ALIGN_CENTER) {
        y -= w * 0.5f;
    } else if (align == ALIGN_RIGHT) {
        y -= w;
    }
    gcmd_t *c = push(CMD_DOTTEXT, color, alpha, rect_from_f(x - 7 * pitch - 1, y - 1, x + 1, y + w + 1));
    if (!c) {
        return;
    }
    c->a = x;
    c->b = y;
    c->c = pitch;
    c->d = dot;
    c->e = 1;               /* verticale */
    c->f = 1;
    pool_put(c, s, strnlen(s, TEXT_MAX - 1));
}

void gfx_doticon(float x, float y, float pitch, float dot, const uint8_t rows[7], uint16_t color, float alpha)
{
    gcmd_t *c = push(CMD_DOTICON, color, alpha, rect_from_f(x - 1, y - 1, x + 7 * pitch + 1, y + 7 * pitch + 1));
    if (!c) {
        return;
    }
    c->a = x;
    c->b = y;
    c->c = pitch;
    c->d = dot;
    pool_put(c, rows, 7);
}

void gfx_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint16_t color, float alpha,
             uint8_t aa_edges)
{
    /* area con segno: scarta i triangoli degeneri */
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (area > -0.01f && area < 0.01f) {
        return;
    }
    const float xmin = fminf_(x0, fminf_(x1, x2)), xmax = fmaxf_(x0, fmaxf_(x1, x2));
    const float ymin = fminf_(y0, fminf_(y1, y2)), ymax = fmaxf_(y0, fmaxf_(y1, y2));
    gcmd_t *c = push(CMD_TRI, color, alpha, rect_from_f(xmin - 1, ymin - 1, xmax + 1, ymax + 1));
    if (!c) {
        return;
    }
    c->a = x0;
    c->b = y0;
    c->c = x1;
    c->d = y1;
    c->e = x2;
    c->f = y2;
    c->align = aa_edges;
}

void gfx_custom(float x, float y, float w, float h, gfx_custom_fn fn, void *ctx, uint32_t version)
{
    gcmd_t *c = push(CMD_CUSTOM, 0, 1, rect_from_f(x, y, x + w, y + h));
    if (!c) {
        return;
    }
    c->ptr = (const void *) fn;
    c->ctx = ctx;
    c->version = version;
}

/* ---------------------------------------------------------------- rasterizzazione */

static inline float IRAM_ATTR corner_inset(float dist_norm)
{
    const float p = dist_norm * PROF_N;
    int i = (int) p;
    if (i >= PROF_N) {
        return s_prof[PROF_N];
    }
    const float t = p - i;
    return s_prof[i] + (s_prof[i + 1] - s_prof[i]) * t;
}

typedef struct {
    uint16_t *buf;
    int stride;
    int bx0, by0;           /* origine del buffer in coordinate schermo */
} target_t;

/* Primitiva di clamp(x, 0, 1) */
static inline float IRAM_ATTR clamp_prim(float v)
{
    if (v <= 0) {
        return 0;
    }
    return v < 1 ? 0.5f * v * v : v - 0.5f;
}

/* Media di clamp(x(t), 0, 1) con x lineare da xa a xb, t in [0, 1]: forma chiusa */
static inline float IRAM_ATTR avg_clamp(float xa, float xb)
{
    const float k = xb - xa;
    if (k > -1e-3f && k < 1e-3f) {
        const float v = 0.5f * (xa + xb);
        return v <= 0 ? 0 : (v >= 1 ? 1 : v);
    }
    return (clamp_prim(xb) - clamp_prim(xa)) / k;
}

/* Bordi sinistro e destro del rettangolo ad angoli continui alla quota y */
static inline void IRAM_ATTR rect_edges(float a, float b, float c, float d, float e, float inv_e, float y,
                                        float *l, float *r)
{
    float inset = 0;
    if (e > 0) {
        float dy = 0;
        if (y < b + e) {
            dy = b + e - y;
        } else if (y > b + d - e) {
            dy = y - (b + d - e);
        }
        if (dy > 0) {
            inset = e * corner_inset(dy > e ? 1.0f : dy * inv_e);
        }
    }
    *l = a + inset;
    *r = a + c - inset;
}

/*
 * Rettangolo ad angoli continui. In ogni riga il bordo e' approssimato da un
 * segmento tra la quota alta e la quota bassa del pixel: l'area coperta di
 * ogni pixel di bordo ha una forma chiusa, l'interno si riempie a parole.
 */
static void IRAM_ATTR raster_rect(const target_t *t, grect_t R, float a, float b, float c, float d, float e,
                                  uint16_t color, uint32_t alpha255)
{
    const uint16_t csw = __builtin_bswap16(color);
    const uint32_t fgx = expand(color);
    const float k = alpha255 * (32.0f / 255.0f);
    const float inv_e = e > 0 ? 1.0f / e : 0;
    const float ys0 = b + e, ys1 = b + d - e;
    const float lf = a, rf = a + c;
    const int lpx = ffloor(lf), rpx = ffloor(rf);
    const uint32_t a_l = (uint32_t) ((1.0f - (lf - lpx)) * k + 0.5f);
    const uint32_t a_r = (uint32_t) ((rf - rpx) * k + 0.5f);
    const uint32_t a_full = (uint32_t) (k + 0.5f);

    for (int py = R.y0; py < R.y1; py++) {
        uint16_t *row = t->buf + (py - t->by0) * t->stride - t->bx0;

        /* Righe dritte e interamente coperte: due pixel di bordo e un riempimento */
        if (py >= ys0 && py + 1 <= ys1 && py >= b && py + 1 <= b + d) {
            if (lpx == rpx) {
                if (lpx >= R.x0 && lpx < R.x1) {
                    const uint32_t a5 = (uint32_t) ((rf - lf) * k + 0.5f);
                    if (a5 >= 32) {
                        row[lpx] = csw;
                    } else if (a5) {
                        blend_px(&row[lpx], fgx, a5);
                    }
                }
                continue;
            }
            if (lpx >= R.x0 && lpx < R.x1 && a_l) {
                if (a_l >= 32) {
                    row[lpx] = csw;
                } else {
                    blend_px(&row[lpx], fgx, a_l);
                }
            }
            if (rpx >= R.x0 && rpx < R.x1 && a_r) {
                if (a_r >= 32) {
                    row[rpx] = csw;
                } else {
                    blend_px(&row[rpx], fgx, a_r);
                }
            }
            int fs = lpx + 1, fe = rpx;
            if (fs < R.x0) {
                fs = R.x0;
            }
            if (fe > R.x1) {
                fe = R.x1;
            }
            if (fe > fs) {
                if (a_full >= 32) {
                    fill_row(&row[fs], fe - fs, csw);
                } else {
                    blend_span(&row[fs], fe - fs, color, fgx, a_full);
                }
            }
            continue;
        }

        /* Righe d'angolo o tagliate in verticale */
        const float ya = py < b ? b : (float) py;
        const float yb = py + 1 > b + d ? b + d : (float) (py + 1);
        const float fv = yb - ya;
        if (fv <= 0) {
            continue;
        }
        float lA, rA, lB, rB;
        rect_edges(a, b, c, d, e, inv_e, ya, &lA, &rA);
        rect_edges(a, b, c, d, e, inv_e, yb, &lB, &rB);
        const float lmin = fminf_(lA, lB), lmax = fmaxf_(lA, lB);
        const float rmin = fminf_(rA, rB), rmax = fmaxf_(rA, rB);
        int xs = ffloor(lmin), xe = fceil(rmax);
        if (xs < R.x0) {
            xs = R.x0;
        }
        if (xe > R.x1) {
            xe = R.x1;
        }
        int fs = fceil(lmax), fe = ffloor(rmin);
        if (fs < xs) {
            fs = xs;
        }
        if (fe > xe) {
            fe = xe;
        }
        if (fe <= fs) {
            fs = fe = xe;
        }
        const float kv = fv * k;
        for (int px = xs; px < xe; px++) {
            if (px == fs) {
                px = fe - 1;
                continue;
            }
            float cov = 1.0f - avg_clamp(lA - px, lB - px) - avg_clamp(px + 1 - rA, px + 1 - rB);
            if (cov <= 0) {
                continue;
            }
            const uint32_t a5 = (uint32_t) (cov * kv + 0.5f);
            if (a5 >= 32) {
                row[px] = csw;
            } else if (a5) {
                blend_px(&row[px], fgx, a5);
            }
        }
        if (fe > fs) {
            const uint32_t a5 = (uint32_t) (kv + 0.5f);
            if (a5 >= 32) {
                fill_row(&row[fs], fe - fs, csw);
            } else if (a5) {
                for (int px = fs; px < fe; px++) {
                    blend_px(&row[px], fgx, a5);
                }
            }
        }
    }
}

static void IRAM_ATTR raster_text(const target_t *t, grect_t R, const gcmd_t *c)
{
    const font_t *f = c->ptr;
    const uint16_t csw = __builtin_bswap16(c->color);
    const uint32_t fgx = expand(c->color);
    uint8_t lut[16];
    for (int n = 0; n < 16; n++) {
        lut[n] = (uint8_t) ((n * c->alpha * 32 + 15 * 255 / 2) / (15 * 255));
    }
    float pen = c->a;
    const int base = ffloor(c->b + 0.5f);

    for (const char *s = c->s; *s; s++) {
        const font_glyph_t *g = glyph(f, *s);
        const int gx = ffloor(pen + 0.5f) + g->xo;
        const int gy = base + g->yo;
        pen += g->adv16 / 16.0f + c->e;
        if (!g->w || gx >= R.x1 || gx + g->w <= R.x0 || gy >= R.y1 || gy + g->h <= R.y0) {
            continue;
        }
        const int y0 = gy > R.y0 ? gy : R.y0, y1 = gy + g->h < R.y1 ? gy + g->h : R.y1;
        const int x0 = gx > R.x0 ? gx : R.x0, x1 = gx + g->w < R.x1 ? gx + g->w : R.x1;
        const uint8_t *bits = f->bits + g->off;
        for (int py = y0; py < y1; py++) {
            uint16_t *row = t->buf + (py - t->by0) * t->stride - t->bx0;
            int i = (py - gy) * g->w + (x0 - gx);
            for (int px = x0; px < x1; px++, i++) {
                const uint32_t nib = (bits[i >> 1] >> ((i & 1) ? 0 : 4)) & 0xF;
                if (!nib) {
                    continue;
                }
                const uint32_t a5 = lut[nib];
                if (a5 >= 32) {
                    row[px] = csw;
                } else if (a5) {
                    blend_px(&row[px], fgx, a5);
                }
            }
        }
    }
}

static inline float ease_out_back(float x)
{
    const float c1 = 1.70158f, c3 = c1 + 1;
    const float u = x - 1;
    return 1 + c3 * u * u * u + c1 * u * u;
}

/*
 * Disco con antialiasing dalla distanza dal centro: i pixel interni si
 * scrivono e basta, solo l'anello di bordo (spesso ~1.4 px) richiede una sqrt.
 */
/*
 * Disco con antialiasing. Per ogni riga due radici danno gli estremi esterno
 * (copertura > 0) e interno (copertura piena): l'interno si riempie in blocco
 * con i kernel vettoriali, solo i pochi pixel di bordo calcolano la copertura,
 * in virgola fissa (posizioni in 1/256 di pixel): 0.5 - (d^2 - r^2) / 2r,
 * cioe' la distanza dal bordo linearizzata, esatta entro la fascia di un pixel.
 */
/* Dischi piccoli (la maggior parte: punti del testo, Glyph, 3D): pochi pixel, la copertura
 * per pixel costa meno delle radici per riga */
static void IRAM_ATTR raster_disc_small(const target_t *t, grect_t R, float cx, float cy, float d,
                                        uint16_t color, uint32_t alpha255)
{
    const float r = d * 0.5f;
    grect_t bb = rect_isect(rect_from_f(cx - r - 0.5f, cy - r - 0.5f, cx + r + 0.5f, cy + r + 0.5f), R);
    if (rect_empty(bb)) {
        return;
    }
    const uint16_t csw = __builtin_bswap16(color);
    const uint32_t fgx = expand(color);
    const float k = alpha255 * (32.0f / 255.0f);
    const float rin = r - 0.5f, rout = r + 0.5f;
    const float rin2 = rin > 0 ? rin * rin : -1.0f, rout2 = rout * rout;
    /* r + 0.5 - sqrt(d2) linearizzata attorno a r: esatta entro la banda di 1 px */
    const float r2 = r * r, inv2r = 0.5f / (r > 0.5f ? r : 0.5f);
    const float cap = d < 1.0f ? d : 1.0f;
    for (int py = bb.y0; py < bb.y1; py++) {
        uint16_t *row = t->buf + (py - t->by0) * t->stride - t->bx0;
        const float dy = py + 0.5f - cy, dy2 = dy * dy;
        if (dy2 >= rout2) {
            continue;
        }
        for (int px = bb.x0; px < bb.x1; px++) {
            const float dx = px + 0.5f - cx;
            const float d2 = dx * dx + dy2;
            if (d2 >= rout2) {
                continue;
            }
            float cov = (d2 <= rin2) ? 1.0f : 0.5f - (d2 - r2) * inv2r;
            if (cov <= 0) {
                continue;
            }
            cov = cov > cap ? cap : cov;
            const uint32_t a5 = (uint32_t) (cov * k + 0.5f);
            if (a5 >= 32) {
                row[px] = csw;
            } else if (a5) {
                blend_px(&row[px], fgx, a5);
            }
        }
    }
}

static void IRAM_ATTR raster_disc(const target_t *t, grect_t R, float cx, float cy, float d,
                                  uint16_t color, uint32_t alpha255)
{
    const float r = d * 0.5f;
    if (r < 0.05f || !alpha255) {
        return;
    }
    if (d < 7.0f) {
        raster_disc_small(t, R, cx, cy, d, color, alpha255);
        return;
    }
    grect_t bb = rect_isect(rect_from_f(cx - r - 0.5f, cy - r - 0.5f, cx + r + 0.5f, cy + r + 0.5f), R);
    if (rect_empty(bb)) {
        return;
    }
    const uint16_t csw = __builtin_bswap16(color);
    const uint32_t fgx = expand(color);
    const float rin = r - 0.5f, rout = r + 0.5f;
    const float rin2 = rin > 0 ? rin * rin : -1.0f, rout2 = rout * rout;
    /* virgola fissa: posizioni Q8, quadrati Q16 */
    const int32_t cx8 = (int32_t) (cx * 256.0f + 0.5f), cy8 = (int32_t) (cy * 256.0f + 0.5f);
    const int32_t r8 = (int32_t) (r * 256.0f + 0.5f) > 1 ? (int32_t) (r * 256.0f + 0.5f) : 1;
    const int32_t r2q = r8 * r8;
    const int32_t rout2q = (int32_t) (rout2 * 65536.0f);
    /* copertura Q8 = 128 - (d2 - r2) / (2 r), con il reciproco in Q24 */
    const int64_t recip = ((int64_t) 1 << 24) / (2 * r8);
    /* dischi piccoli: la copertura non arriva mai al pieno */
    const int32_t cap8 = d < 1.0f ? (int32_t) (d * 256.0f) : 256;
    const uint32_t ka = alpha255 * 32 * 256 / 255;      /* alfa 0..32 in Q8 */
    const uint32_t a5_full = (uint32_t) ((cap8 * ka + (1 << 15)) >> 16);
    for (int py = bb.y0; py < bb.y1; py++) {
        uint16_t *row = t->buf + (py - t->by0) * t->stride - t->bx0;
        const float dy = py + 0.5f - cy, dy2 = dy * dy;
        if (dy2 >= rout2) {
            continue;
        }
        /* estremi della riga: pixel con il centro entro la circonferenza esterna / interna */
        const float hout = fsqrt(rout2 - dy2);
        int xo0 = (int) fceil(cx - hout - 0.5f), xo1 = (int) ffloor(cx + hout - 0.5f) + 1;
        xo0 = xo0 < bb.x0 ? bb.x0 : xo0;
        xo1 = xo1 > bb.x1 ? bb.x1 : xo1;
        int xi0 = xo1, xi1 = xo1;
        if (dy2 < rin2 && cap8 >= 256) {
            const float hin = fsqrt(rin2 - dy2);
            xi0 = (int) fceil(cx - hin - 0.5f);
            xi1 = (int) ffloor(cx + hin - 0.5f) + 1;
            xi0 = xi0 < xo0 ? xo0 : (xi0 > xo1 ? xo1 : xi0);
            xi1 = xi1 > xo1 ? xo1 : (xi1 < xi0 ? xi0 : xi1);
        }
        const int32_t dy8 = (py << 8) + 128 - cy8;
        const int32_t dy2q = dy8 * dy8;
        /* bordi: copertura per pixel in interi */
        for (int pass = 0; pass < 2; pass++) {
            const int x0 = pass ? xi1 : xo0, x1 = pass ? xo1 : xi0;
            for (int px = x0; px < x1; px++) {
                const int32_t dx8 = (px << 8) + 128 - cx8;
                const int32_t d2 = dx8 * dx8 + dy2q;
                if (d2 >= rout2q) {
                    continue;
                }
                int32_t cov = 128 - (int32_t) (((int64_t) (d2 - r2q) * recip) >> 24);
                if (cov <= 0) {
                    continue;
                }
                cov = cov > cap8 ? cap8 : cov;
                const uint32_t a5 = ((uint32_t) cov * ka + (1 << 15)) >> 16;
                if (a5 >= 32) {
                    row[px] = csw;
                } else if (a5) {
                    blend_px(&row[px], fgx, a5);
                }
            }
        }
        /* interno: pieno */
        if (xi1 > xi0) {
            if (a5_full >= 32) {
                fill_row(row + xi0, xi1 - xi0, csw);
            } else if (a5_full) {
                blend_span(row + xi0, xi1 - xi0, color, fgx, a5_full);
            }
        }
    }
}

static inline void IRAM_ATTR raster_dot_cell(const target_t *t, grect_t R, float cx, float cy, float d,
                                             uint16_t color, uint32_t al)
{
    raster_disc(t, R, cx, cy, d, color, al);
}

static void IRAM_ATTR raster_dottext(const target_t *t, grect_t R, const gcmd_t *c)
{
    const float pitch = c->c, dot = c->d;
    const int ncols = dot_columns(c->s);
    const bool vert = c->e != 0;            /* schermo in orizzontale: righe verso sinistra */
    int col = 0;
    for (const char *s = c->s; *s; s++) {
        const dotglyph_t *g = dot_glyph(*s);
        const int w = g->w + (s[1] ? 1 : 0);    /* colonna di spaziatura */
        for (int gc = 0; gc < w; gc++, col++) {
            const float along = (vert ? c->b : c->a) + (col + 0.5f) * pitch;
            if (vert ? (along + pitch < R.y0 || along - pitch > R.y1) : (along + pitch < R.x0 || along - pitch > R.x1)) {
                continue;
            }
            float scale = 1, fade = 1;
            if (c->f < 1.0f) {
                /* Comparsa a onda da sinistra a destra */
                const float spread = 1.2f;
                float lp = c->f * (1 + spread) - (ncols > 1 ? (float) col / (ncols - 1) : 0) * spread;
                lp = lp < 0 ? 0 : (lp > 1 ? 1 : lp);
                scale = ease_out_back(lp);
                fade = lp * 2 > 1 ? 1 : lp * 2;
            }
            for (int row = 0; row < 7; row++) {
                const float cx = vert ? c->a - (row + 0.5f) * pitch : along;
                const float cy = vert ? along : c->b + (row + 0.5f) * pitch;
                const bool on = gc < g->w && (g->rows[row] >> (4 - gc)) & 1;
                const uint32_t al = on ? (uint32_t) (c->alpha * fade) : (uint32_t) (c->ghost * c->alpha / 255 * fade);
                if (al) {
                    raster_dot_cell(t, R, cx, cy, dot * (on ? scale : 1), c->color, al);
                }
            }
        }
    }
}

static void IRAM_ATTR raster_doticon(const target_t *t, grect_t R, const gcmd_t *c)
{
    for (int row = 0; row < 7; row++) {
        const uint8_t bits = (uint8_t) c->s[row];
        for (int col = 0; col < 7; col++) {
            if ((bits >> (6 - col)) & 1) {
                raster_dot_cell(t, R, c->a + (col + 0.5f) * c->c, c->b + (row + 0.5f) * c->c, c->d,
                                c->color, c->alpha);
            }
        }
    }
}

/* Cicli CPU per tipo di comando (profilo) */
uint32_t g_prof_cycles[8];

/*
 * Triangolo con copertura dalla distanza dai lati: per ogni lato la distanza
 * con segno del centro del pixel (positiva dentro); copertura = minimo dei
 * clamp(d + 0.5). I lati senza antialiasing contano pieni fino a mezzo pixel fuori.
 */
/* Copertura di un pixel: minimo sui tre lati (con antialiasing: distanza limitata a 0..1) */
static inline float IRAM_ATTR tri_cov(const float d[3], uint8_t aa)
{
    float cov = 1.0f;
    for (int i = 0; i < 3; i++) {
        float ci;
        if (aa & (1 << i)) {
            ci = d[i] <= 0 ? 0 : (d[i] >= 1 ? 1 : d[i]);
        } else {
            ci = d[i] > 0 ? 1.0f : 0.0f;   /* pieno fino a mezzo pixel fuori */
        }
        cov = ci < cov ? ci : cov;
    }
    return cov;
}

/*
 * Triangolo a strisce: per ogni riga si ricavano dai tre lati l'intervallo dei
 * pixel toccati e quello dei pixel coperti del tutto. L'interno si riempie in
 * blocco; la copertura per pixel si calcola solo nelle due frange di bordo.
 */
static void IRAM_ATTR raster_tri(const target_t *t, grect_t R, const gcmd_t *c)
{
    const float vx[3] = { c->a, c->c, c->e }, vy[3] = { c->b, c->d, c->f };
    float nx[3], ny[3], d0[3], inv[3];
    const float area = (vx[1] - vx[0]) * (vy[2] - vy[0]) - (vx[2] - vx[0]) * (vy[1] - vy[0]);
    const float sgn = area > 0 ? 1.0f : -1.0f;
    const uint8_t aa = c->align;
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;
        float ex = vx[j] - vx[i], ey = vy[j] - vy[i];
        const float len = fsqrt(ex * ex + ey * ey);
        const float il = len > 1e-6f ? 1.0f / len : 0;
        /* normale verso l'interno; d = distanza dal lato + 0.5 */
        nx[i] = -ey * il * sgn;
        ny[i] = ex * il * sgn;
        d0[i] = -(nx[i] * vx[i] + ny[i] * vy[i]) + 0.5f;
        inv[i] = (nx[i] > 1e-5f || nx[i] < -1e-5f) ? 1.0f / nx[i] : 0;
    }
    const uint16_t csw = __builtin_bswap16(c->color);
    const uint32_t fgx = expand(c->color);
    const float k = c->alpha * (32.0f / 255.0f);
    const uint32_t a5in = (uint32_t) (k + 0.5f);

    for (int py = R.y0; py < R.y1; py++) {
        const float cy = py + 0.5f;
        /* [ol, orr): pixel toccati; [il, ir): pixel pieni */
        float ol = R.x0, orr = R.x1, il = R.x0, ir = R.x1;
        float B[3];
        bool empty = false;
        for (int i = 0; i < 3; i++) {
            B[i] = ny[i] * cy + d0[i];            /* d(px) = nx * (px + 0.5) + B */
            const float full = (aa & (1 << i)) ? 1.0f : 0.0f;
            if (inv[i] > 0) {
                /* d cresce verso destra: limite sinistro */
                ol = fmaxf_(ol, -B[i] * inv[i] - 0.5f);
                il = fmaxf_(il, (full - B[i]) * inv[i] - 0.5f);
            } else if (inv[i] < 0) {
                orr = fminf_(orr, -B[i] * inv[i] + 0.5f);
                ir = fminf_(ir, (full - B[i]) * inv[i] + 0.5f);
            } else if (B[i] <= 0) {
                empty = true;
            } else if (B[i] < full) {
                il = R.x1;                      /* lato orizzontale a meta' pixel: tutto parziale */
            }
        }
        if (empty) {
            continue;
        }
        int xs = (int) ffloor(ol), xe = (int) fceil(orr);
        xs = xs < R.x0 ? R.x0 : xs;
        xe = xe > R.x1 ? R.x1 : xe;
        if (xs >= xe) {
            continue;
        }
        int is = (int) fceil(il), ie = (int) ffloor(ir);
        is = is < xs ? xs : (is > xe ? xe : is);
        ie = ie > xe ? xe : (ie < is ? is : ie);
        uint16_t *row = t->buf + (py - t->by0) * t->stride - t->bx0;
        /* frange: copertura per pixel */
        for (int pass = 0; pass < 2; pass++) {
            const int x0 = pass ? ie : xs, x1 = pass ? xe : is;
            if (x0 >= x1) {
                continue;
            }
            float d[3];
            for (int i = 0; i < 3; i++) {
                d[i] = nx[i] * (x0 + 0.5f) + B[i];
            }
            for (int px = x0; px < x1; px++) {
                const float cov = tri_cov(d, aa);
                d[0] += nx[0];
                d[1] += nx[1];
                d[2] += nx[2];
                if (cov <= 0) {
                    continue;
                }
                const uint32_t a5 = (uint32_t) (cov * k + 0.5f);
                if (a5 >= 32) {
                    row[px] = csw;
                } else if (a5) {
                    blend_px(&row[px], fgx, a5);
                }
            }
        }
        /* interno */
        if (ie > is) {
            if (a5in >= 32) {
                fill_row(row + is, ie - is, csw);
            } else if (a5in) {
                blend_span(row + is, ie - is, c->color, fgx, a5in);
            }
        }
    }
}

/* Comando libero; con opacita' parziale si salva la zona e si miscela dopo (una copia per core) */
static uint16_t *s_scratch[2];

static void IRAM_ATTR raster_custom(const target_t *t, grect_t R, const gcmd_t *c)
{
    const gfx_custom_fn fn = (gfx_custom_fn) c->ptr;
    const int w = R.x1 - R.x0;
    uint16_t *scratch = s_scratch[esp_cpu_get_core_id()];
    if (c->alpha == 255 || !scratch) {
        fn(c->ctx, t->buf, t->stride, t->bx0, t->by0, R.x0, R.y0, R.x1, R.y1);
        return;
    }
    for (int y = R.y0; y < R.y1; y++) {
        memcpy(&scratch[(y - R.y0) * w], t->buf + (y - t->by0) * t->stride + (R.x0 - t->bx0), w * 2);
    }
    fn(c->ctx, t->buf, t->stride, t->bx0, t->by0, R.x0, R.y0, R.x1, R.y1);
    const uint32_t a5 = (c->alpha * 32 + 127) / 255;
    for (int y = R.y0; y < R.y1; y++) {
        uint16_t *d = t->buf + (y - t->by0) * t->stride + (R.x0 - t->bx0);
        const uint16_t *b = &scratch[(y - R.y0) * w];
        for (int x = 0; x < w; x++) {
            const uint32_t fg = expand(__builtin_bswap16(d[x]));
            const uint32_t bg = expand(__builtin_bswap16(b[x]));
            const uint32_t o = ((fg * a5 + bg * (32 - a5)) >> 5) & 0x07E0F81FU;
            d[x] = __builtin_bswap16((uint16_t) (o | (o >> 16)));
        }
    }
}

static void IRAM_ATTR render_strip(uint16_t *buf, grect_t S, const gcmd_t *list, int n)
{
    const target_t t = { buf, S.x1 - S.x0, S.x0, S.y0 };
    fill_row(buf, (S.x1 - S.x0) * (S.y1 - S.y0), s_fill);  /* fondo: nero, o bianco nel tema chiaro */
    for (int i = 0; i < n; i++) {
        const gcmd_t *c = &list[i];
        const grect_t R = rect_isect(c->bbox, S);
        if (rect_empty(R)) {
            continue;
        }
        const uint32_t c0 = esp_cpu_get_cycle_count();
        switch (c->type) {
        case CMD_RECT:
            raster_rect(&t, R, c->a, c->b, c->c, c->d, c->e, c->color, c->alpha);
            break;
        case CMD_DOT:
            raster_disc(&t, R, c->a, c->b, c->c, c->color, c->alpha);
            break;
        case CMD_TEXT:
            raster_text(&t, R, c);
            break;
        case CMD_DOTTEXT:
            raster_dottext(&t, R, c);
            break;
        case CMD_DOTICON:
            raster_doticon(&t, R, c);
            break;
        case CMD_TRI:
            raster_tri(&t, R, c);
            break;
        case CMD_CUSTOM:
            raster_custom(&t, R, c);
            break;
        default:
            break;
        }
        g_prof_cycles[c->type] += esp_cpu_get_cycle_count() - c0;
    }
}

static void (*s_write_hook)(int phase, int x0, int y0, int x1, int y1);

/*
 * Secondo disegnatore sul core 0: le strisce si disegnano a coppie, la prima
 * sul core 1 e la seconda qui, e partono verso il pannello nell'ordine giusto.
 * Il core 0 e' anche quello del Wi-Fi: se quando il core 1 ha finito la sua striscia
 * l'altra non e' ancora cominciata (il disegnatore e' fermo dietro alla radio), se la
 * prende il core 1 invece di aspettare con il bus che si svuota.
 */
enum { W_IDLE, W_POSTED, W_RUNNING, W_STOLEN };

static struct {
    TaskHandle_t task;
    SemaphoreHandle_t go, done;
    uint16_t *buf;
    grect_t S;
    const gcmd_t *list;
    int n;
    volatile uint32_t state;
    uint32_t stolen;
} s_w;

static bool w_claim(uint32_t to)
{
    uint32_t exp = W_POSTED;
    return __atomic_compare_exchange_n(&s_w.state, &exp, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void gfx_worker(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_w.go, portMAX_DELAY);
        if (!w_claim(W_RUNNING)) {
            continue;               /* l'ha gia' disegnata il core 1 */
        }
        render_strip(s_w.buf, s_w.S, s_w.list, s_w.n);
        __atomic_store_n(&s_w.state, W_IDLE, __ATOMIC_RELEASE);
        xSemaphoreGive(s_w.done);
    }
}

/* la seconda striscia della coppia: fatta dal disegnatore, o qui se non e' ancora partito */
static void w_finish(void)
{
    if (w_claim(W_STOLEN)) {
        render_strip(s_w.buf, s_w.S, s_w.list, s_w.n);
        __atomic_store_n(&s_w.state, W_IDLE, __ATOMIC_RELEASE);
        s_w.stolen++;
        return;
    }
    xSemaphoreTake(s_w.done, portMAX_DELAY);
}

static void start_worker(void)
{
    for (int k = 0; k < 2; k++) {
        s_scratch[k] = heap_caps_malloc(LCD_STRIP_PIX * 2, MALLOC_CAP_SPIRAM);     /* senza PSRAM: niente (opaco) */
    }
    s_w.go = xSemaphoreCreateBinary();
    s_w.done = xSemaphoreCreateBinary();
    /* sopra lwIP (18) e il tocco (19); audio (21), timer (22) e Wi-Fi (23) restano sopra */
    /* ~2,4 KB usati dal disegno piu' fitto (misurato): 4,5 KB con il margine per i raster delle app */
    xTaskCreatePinnedToCore(gfx_worker, "gfx0", 4608, NULL, RL_PRIO_RENDER, &s_w.task, 0);
}

void gfx_set_write_hook(void (*hook)(int phase, int x0, int y0, int x1, int y1))
{
    s_write_hook = hook;
}

/* impronta di un comando: i campi fino a s (azzerati da push: il riempimento e' sempre zero) e il testo */
/* (h ^ w) * K con K dispari e' una biiezione di h: un comando che cambia in una parola sola cambia
   sempre l'impronta; il rimescolamento serve solo alla fine */
static inline uint32_t mix(uint32_t h, uint32_t w)
{
    return (h ^ w) * 0x9E3779B1u;
}

static uint32_t cmd_hash(const gcmd_t *c)
{
    _Static_assert(offsetof(gcmd_t, s) % 4 == 0, "gcmd_t: campi a parole");
    const uint32_t *w = (const uint32_t *) c;
    uint32_t h = 0x811C9DC5u;
    for (size_t k = 0; k < offsetof(gcmd_t, s) / 4; k++) {
        h = mix(h, w[k]);
    }
    const uint8_t *t = (const uint8_t *) c->s;
    int n = c->slen;
    while (n >= 4) {
        uint32_t v;
        memcpy(&v, t, 4);
        h = mix(h, v);
        t += 4;
        n -= 4;
    }
    uint32_t v = 0;
    if (n > 0) {
        memcpy(&v, t, (size_t) n);
    }
    h = mix(h, v ^ ((uint32_t) c->slen << 24));
    return h ^ (h >> 15);
}

/* una zona dello schermo: disegnata a strisce e mandata al pannello (la prima coppia pronta prima del bus) */
static void present_rect(grect_t D, const gcmd_t *L, int nl, gfx_stats_t *st)
{
    const int w = D.x1 - D.x0;
    const int rows = LCD_STRIP_PIX / w;
    /*
     * La prima coppia di strisce si disegna prima di toccare il bus; poi si
     * aspetta il momento giusto rispetto alla scansione e si parte subito:
     * dall'attesa al primo pixel passano pochi microsecondi.
     */
    bool started = false;
    int64_t t0 = 0;
    int y = D.y0;
    while (y < D.y1) {
        const int ya = (y + rows < D.y1) ? y + rows : D.y1;
        const bool pair = s_w.task && ya < D.y1;
        const int yb = pair ? ((ya + rows < D.y1) ? ya + rows : D.y1) : ya;
        t0 = esp_timer_get_time();
        uint16_t *a = lcd_get_buffer();
        uint16_t *b = pair ? lcd_get_buffer() : NULL;
        const int64_t t1 = esp_timer_get_time();
        if (pair) {
            s_w.buf = b;
            s_w.S = (grect_t) { D.x0, (int16_t) ya, D.x1, (int16_t) yb };
            s_w.list = L;
            s_w.n = nl;
            __atomic_store_n(&s_w.state, W_POSTED, __ATOMIC_RELEASE);
            xSemaphoreGive(s_w.go);
        }
        render_strip(a, (grect_t) { D.x0, (int16_t) y, D.x1, (int16_t) ya }, L, nl);
        if (!started) {
            if (pair) {
                /* anche la seconda striscia pronta: il bus parte e non si ferma */
                w_finish();
            }
            st->lat_render_us = (uint32_t) (esp_timer_get_time() - t1);
            /*
             * Tutto cio' che non mostra pixel va prima del controllo sulla scansione:
             * bus libero, lettura della linea, finestra (CASET/RASET/RAMWR, il pannello
             * poi aspetta i dati). Dopo il controllo resta solo l'avvio della DMA:
             * fra "adesso e' sicuro" e il primo pixel non passa quasi niente.
             */
            if (s_write_hook) {
                s_write_hook(0, D.x0, D.y0, D.x1, D.y1);
            }
            const int64_t tw = esp_timer_get_time();
            lcd_window(D.x0, D.y0, D.x1, D.y1);
            st->lat_window_us = (uint32_t) (esp_timer_get_time() - tw);
            if (s_write_hook) {
                s_write_hook(1, D.x0, D.y0, D.x1, D.y1);
            }
        }
        lcd_push(a, w * (ya - y));
        if (!started) {
            st->t_first_push = esp_timer_get_time();
            st->lat_buf_us = (uint32_t) (t1 - t0);
            started = true;
            if (pair) {
                lcd_push(b, w * (yb - ya));
            }
        } else if (pair) {
            w_finish();
            lcd_push(b, w * (yb - ya));
        }
        st->wait_us += t1 - t0;
        st->render_us += esp_timer_get_time() - t1;
        y = yb;
    }
    st->dirty_px += (uint32_t) (w * (D.y1 - D.y0));
    st->dirty = D;                      /* l'ultima zona scritta: e' quella che la scansione misura */
}

/*
 * Le zone cambiate, raccolte comando per comando, diventano una o due zone da mandare. Prima erano sempre
 * un rettangolo solo, l'unione di tutto: un'animazione in alto e un numero che cambia in basso
 * riscrivevano ogni volta anche quello che sta in mezzo (la copertina di Spotify fra la pillola del
 * dispositivo e il tempo). Due zone separate costano una seconda attesa della scansione: si tengono
 * separate solo se in mezzo restano almeno 32 righe e si risparmia almeno un quarto dei pixel.
 */
#define DIRTY_MAX 48
#define DIRTY_GAP 32

static int dirty_zones(const grect_t *R, int nr, grect_t out[2])
{
    grect_t C[DIRTY_MAX];
    int nc = 0;
    /* per riga d'inizio (inserzione: pochi elementi) */
    grect_t S[DIRTY_MAX];
    for (int i = 0; i < nr; i++) {
        int j = i;
        while (j > 0 && S[j - 1].y0 > R[i].y0) {
            S[j] = S[j - 1];
            j--;
        }
        S[j] = R[i];
    }
    for (int i = 0; i < nr; i++) {
        if (nc && S[i].y0 <= C[nc - 1].y1 + DIRTY_GAP) {
            C[nc - 1] = rect_union(C[nc - 1], S[i]);
        } else {
            C[nc++] = S[i];
        }
    }
    /* al piu' due: si uniscono le vicine piu' strette */
    while (nc > 2) {
        int best = 0;
        for (int i = 1; i + 1 < nc; i++) {
            if (C[i + 1].y0 - C[i].y1 < C[best + 1].y0 - C[best].y1) {
                best = i;
            }
        }
        C[best] = rect_union(C[best], C[best + 1]);
        for (int i = best + 1; i + 1 < nc; i++) {
            C[i] = C[i + 1];
        }
        nc--;
    }
    if (nc == 2) {
        const grect_t U = rect_union(C[0], C[1]);
        const int32_t au = (int32_t) (U.x1 - U.x0) * (U.y1 - U.y0);
        const int32_t a2 = (int32_t) (C[0].x1 - C[0].x0) * (C[0].y1 - C[0].y0) +
                           (int32_t) (C[1].x1 - C[1].x0) * (C[1].y1 - C[1].y0);
        if (a2 * 4 > au * 3) {
            C[0] = U;
            nc = 1;
        }
    }
    out[0] = C[0];
    out[1] = nc > 1 ? C[1] : C[0];
    return nc;
}

void gfx_invalidate(void)
{
    s_first = true;
}

void gfx_present(bool full, gfx_stats_t *st)
{
    const gcmd_t *L = s_list;
    const int nl = s_count, np = s_nprev;
    grect_t D = { 0, 0, 0, 0 };
    grect_t R[DIRTY_MAX];
    int nr = 0;
    bool many = false;

    const uint32_t diff_c0 = esp_cpu_get_cycle_count();
    /* nello stesso giro: confronto con il frame mostrato e impronte di questo, al posto di quelle */
    for (int i = 0; i < nl; i++) {
        const uint32_t h = cmd_hash(&L[i]);
        if (i >= np || s_prev[i].h != h) {
            grect_t r = L[i].bbox;
            if (i < np) {
                r = rect_union(r, s_prev[i].bbox);
            }
            D = rect_union(D, r);
            r = rect_isect(r, SCREEN);
            if (!rect_empty(r)) {
                if (nr < DIRTY_MAX) {
                    R[nr++] = r;
                } else {
                    many = true;
                }
            }
        }
        s_prev[i] = (gprev_t) { h, L[i].bbox };
    }
    for (int i = nl; i < np; i++) {
        D = rect_union(D, s_prev[i].bbox);  /* comandi spariti */
        const grect_t r = rect_isect(s_prev[i].bbox, SCREEN);
        if (!rect_empty(r)) {
            if (nr < DIRTY_MAX) {
                R[nr++] = r;
            } else {
                many = true;
            }
        }
    }
    s_nprev = nl;
    D = (full || s_first) ? SCREEN : rect_isect(D, SCREEN);
    grect_t Z[2] = { D, D };
    int nz = rect_empty(D) ? 0 : 1;
    if (nz && !full && !s_first && !many && nr > 1) {
        nz = dirty_zones(R, nr, Z);
    }

    const uint32_t diff_end = esp_cpu_get_cycle_count();
    memset(st, 0, sizeof(*st));
    st->cmds = nl;
    st->diff_cycles = diff_end - diff_c0;
    for (int z = 0; z < nz; z++) {
        present_rect(Z[z], L, nl, st);
        st->presented = true;
    }
    if (nz) {
        s_first = false;
    }
}
