/*
 * Nucleo - Foto
 *
 * Le foto stanno in /photos (JPEG; la webapp della sincronizzazione le converte gia' alla
 * misura dello schermo). Griglia di miniature quadrate e visore a tutto schermo che scorre
 * di lato; con un doppio tocco una foto orizzontale si gira e riempie lo schermo (si tiene
 * la scheda di lato, come nel lettore video).
 *
 * Il lavoro pesante (lettura dalla scheda, decodifica JPEG, ridimensionamento) lo fa un task
 * in sottofondo: la UI copia soltanto pixel gia' pronti, una riga per volta, nelle strisce.
 *  - visore: tre immagini pronte (quella mostrata e le due vicine) piu' quella girata;
 *  - miniature 56x56 ritagliate al centro, in cache (le piu' lontane da quelle visibili escono).
 */
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_jpeg_dec.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "media.h"
#include "storage.h"
#include "runloop.h"
#include "apps.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
#define M 8
#define COLS 3
#define GAP 2
#define CELL ((W - (COLS - 1) * GAP) / COLS)        /* 56 px */
#define GRID_Y0 44
#define THUMB_MAX 120                               /* miniature in memoria (6 KB l'una) */
#define FILE_MAX (6 * 1024 * 1024)
#define DEC_MAX_SIDE 640                            /* oltre si decodifica gia' rimpicciolita */

enum { ST_EMPTY, ST_READY, ST_FAILED };
enum { G_NONE, G_CELL, G_SCROLL, G_SWIPE, G_BACK, G_TAP };

typedef struct {
    volatile int want;              /* foto da preparare (-1 nessuna) */
    volatile int have;              /* foto pronta nel buffer */
    volatile uint8_t state;
    uint16_t *px;                   /* W x H */
} slot_t;

typedef struct {
    const uint16_t *px;
    int x, y, w, h;
} blit_t;

static struct {
    /* lavoro in sottofondo */
    TaskHandle_t task;
    SemaphoreHandle_t wake;
    volatile bool active;
    uint16_t *thumb[MEDIA_MAX_PHOTOS];
    volatile uint8_t thumb_st[MEDIA_MAX_PHOTOS];
    int thumb_n;
    volatile int vis_lo, vis_hi;    /* celle visibili */
    slot_t slot[3];
    slot_t rot;                     /* la foto corrente girata in orizzontale */
    volatile uint32_t ver;          /* cambia quando arriva qualcosa di nuovo */
    volatile uint32_t lib_ver;      /* versione della libreria su cui lavora il task */

    /* interfaccia */
    float now, ox, oy;
    scroller_t grid;
    spring_t view;                  /* 0 griglia, 1 visore */
    spring_t pos;                   /* foto mostrata (con la frazione durante lo scorrimento) */
    spring_t chrome;                /* barra del visore */
    spring_t rot_s;                 /* 0 dritta, 1 girata */
    spring_t press_s, back_s;
    float back_w;
    int g, cell;
    float x0, y0, pos0;
    float tap_t;                    /* ultimo tocco nel visore: la barra sparisce dopo un po' */
    float last_tap_t, last_tap_x;   /* per il doppio tocco */
    int cur;
    bool rotated;
    uint32_t ui_lib_ver;
    blit_t blits[64];
    int nblit;
} G = { .slot = { { .want = -1, .have = -1 }, { .want = -1, .have = -1 }, { .want = -1, .have = -1 } },
        .rot = { .want = -1, .have = -1 }, .cur = -1 };

/* ---------------------------------------------------------------- decodifica */

static uint16_t *decode_jpeg(const char *path, int *ow, int *oh)
{
    uint16_t *out = NULL;
    uint8_t *in = NULL;
    jpeg_dec_handle_t jd = NULL;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > FILE_MAX) {
        return NULL;
    }
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    in = heap_caps_malloc(st.st_size + 16, MALLOC_CAP_SPIRAM);
    int got = 0;
    while (in && got < st.st_size) {
        const int r = read(fd, in + got, st.st_size - got);
        if (r <= 0) {
            break;
        }
        got += r;
    }
    close(fd);
    if (!in || got != st.st_size) {
        goto done;
    }
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    jpeg_dec_io_t io = { .inbuf = in, .inbuf_len = got };
    jpeg_dec_header_info_t hi;
    if (jpeg_dec_open(&jc, &jd) != JPEG_ERR_OK || jpeg_dec_parse_header(jd, &io, &hi) != JPEG_ERR_OK) {
        goto done;
    }
    int w = hi.width, h = hi.height;
    if (w > DEC_MAX_SIDE || h > DEC_MAX_SIDE) {
        /* foto grande copiata a mano: la scala del decoder (fino a 1/8, lati multipli di 8) */
        int k = 2;
        while (k <= 8 && (w / k > DEC_MAX_SIDE || h / k > DEC_MAX_SIDE)) {
            k *= 2;
        }
        if (k > 8) {
            goto done;
        }
        jc.scale.width = (uint16_t) ((w / k) & ~7);
        jc.scale.height = (uint16_t) ((h / k) & ~7);
        jpeg_dec_close(jd);
        jd = NULL;
        io = (jpeg_dec_io_t) { .inbuf = in, .inbuf_len = got };
        if (jpeg_dec_open(&jc, &jd) != JPEG_ERR_OK || jpeg_dec_parse_header(jd, &io, &hi) != JPEG_ERR_OK) {
            goto done;
        }
        w = jc.scale.width;
        h = jc.scale.height;
    }
    out = heap_caps_aligned_alloc(16, (size_t) ((w + 15) & ~15) * ((h + 15) & ~15) * 2, MALLOC_CAP_SPIRAM);
    if (!out) {
        goto done;
    }
    io.outbuf = (uint8_t *) out;
    if (jpeg_dec_process(jd, &io) != JPEG_ERR_OK) {
        heap_caps_free(out);
        out = NULL;
        goto done;
    }
    *ow = w;
    *oh = h;
done:
    if (jd) {
        jpeg_dec_close(jd);
    }
    heap_caps_free(in);
    return out;
}

/* i pixel sono nell'ordine del pannello: si lavora sui canali */
static inline uint32_t px_expand(uint16_t be)
{
    const uint16_t c = __builtin_bswap16(be);
    return (c | ((uint32_t) c << 16)) & 0x07E0F81F;
}

static inline uint16_t px_pack(uint32_t x)
{
    x &= 0x07E0F81F;
    return __builtin_bswap16((uint16_t) (x | (x >> 16)));
}

/*
 * Foto adattata allo schermo (W x H) con il filtro bilineare, sfondo nero. Girata: la foto
 * orizzontale si legge tenendo la scheda di lato come nel lettore video (x = W-1-v, y = u).
 */
static void render_fit(const uint16_t *src, int sw, int sh, uint16_t *dst, bool rotate)
{
    const int tw = rotate ? H : W, th = rotate ? W : H;        /* area nel verso della foto */
    float s = fminf((float) tw / sw, (float) th / sh);
    if (s > 2) {
        s = 2;
    }
    const int dw = (int) lroundf(sw * s), dh = (int) lroundf(sh * s);
    const int x0 = (tw - dw) / 2, y0 = (th - dh) / 2;
    memset(dst, 0, W * H * 2);
    const float inv = 1.0f / s;
    for (int v = 0; v < dh; v++) {
        const float fy = fmaxf((v + 0.5f) * inv - 0.5f, 0);
        const int iy = (int) fy < sh - 1 ? (int) fy : sh - 2 < 0 ? 0 : sh - 2;
        const uint32_t wy = (uint32_t) ((fy - iy) * 32) > 32 ? 32 : (uint32_t) ((fy - iy) * 32);
        const uint16_t *r0 = src + iy * sw, *r1 = src + (iy + (sh > 1)) * sw;
        for (int u = 0; u < dw; u++) {
            const float fx = fmaxf((u + 0.5f) * inv - 0.5f, 0);
            const int ix = (int) fx < sw - 1 ? (int) fx : sw - 2 < 0 ? 0 : sw - 2;
            const uint32_t wx = (uint32_t) ((fx - ix) * 32) > 32 ? 32 : (uint32_t) ((fx - ix) * 32);
            const int ix1 = ix + (sw > 1);
            /* due passi lineari a 5 bit: i canali stanno separati in 32 bit */
            const uint32_t a = (px_expand(r0[ix]) * (32 - wx) + px_expand(r0[ix1]) * wx) >> 5;
            const uint32_t b = (px_expand(r1[ix]) * (32 - wx) + px_expand(r1[ix1]) * wx) >> 5;
            const uint16_t c = px_pack(((a & 0x07E0F81F) * (32 - wy) + (b & 0x07E0F81F) * wy) >> 5);
            const int X = x0 + u, Y = y0 + v;
            if (rotate) {
                dst[X * W + (W - 1 - Y)] = c;
            } else {
                dst[Y * W + X] = c;
            }
        }
    }
}

/* Miniatura CELL x CELL: quadrato centrale, media dei pixel che cadono in ogni punto */
static uint16_t *make_thumb(const uint16_t *src, int sw, int sh)
{
    uint16_t *t = heap_caps_malloc(CELL * CELL * 2, MALLOC_CAP_SPIRAM);
    if (!t) {
        return NULL;
    }
    const int side = sw < sh ? sw : sh;
    const int cx = (sw - side) / 2, cy = (sh - side) / 2;
    for (int y = 0; y < CELL; y++) {
        const int sy0 = cy + y * side / CELL, sy1 = cy + ((y + 1) * side / CELL > y * side / CELL ? (y + 1) * side / CELL : y * side / CELL + 1);
        for (int x = 0; x < CELL; x++) {
            const int sx0 = cx + x * side / CELL;
            int sx1 = cx + (x + 1) * side / CELL;
            if (sx1 <= sx0) {
                sx1 = sx0 + 1;
            }
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = sy0; yy < sy1 && yy < sh; yy++) {
                for (int xx = sx0; xx < sx1 && xx < sw; xx++) {
                    const uint16_t c = __builtin_bswap16(src[yy * sw + xx]);
                    r += c >> 11;
                    g += (c >> 5) & 63;
                    b += c & 31;
                    n++;
                }
            }
            n = n ? n : 1;
            t[y * CELL + x] = __builtin_bswap16((uint16_t) ((r / n) << 11 | (g / n) << 5 | (b / n)));
        }
    }
    return t;
}

static bool prepare_slot(slot_t *sl, int idx, bool rotate)
{
    const media_track_t *p = media_photo(idx);
    int w, h;
    uint16_t *img = p ? decode_jpeg(p->path, &w, &h) : NULL;
    if (!img) {
        if (sl->px) {
            memset(sl->px, 0, W * H * 2);
        }
        return false;
    }
    if (!sl->px) {
        sl->px = heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
    }
    if (sl->px) {
        render_fit(img, w, h, sl->px, rotate);
    }
    /* la miniatura viene gratis */
    if (idx < MEDIA_MAX_PHOTOS && G.thumb_st[idx] == ST_EMPTY && G.thumb_n < THUMB_MAX) {
        G.thumb[idx] = make_thumb(img, w, h);
        if (G.thumb[idx]) {
            G.thumb_n++;
            G.thumb_st[idx] = ST_READY;
        }
    }
    heap_caps_free(img);
    return sl->px != NULL;
}

static void drop_thumbs(void)
{
    for (int i = 0; i < MEDIA_MAX_PHOTOS; i++) {
        G.thumb_st[i] = ST_EMPTY;
        heap_caps_free(G.thumb[i]);
        G.thumb[i] = NULL;
    }
    G.thumb_n = 0;
}

/* fa posto per una miniatura nuova togliendo la piu' lontana da quelle visibili */
static void evict_far(void)
{
    const int mid = (G.vis_lo + G.vis_hi) / 2;
    int far = -1, best = -1;
    for (int i = 0; i < MEDIA_MAX_PHOTOS; i++) {
        if (G.thumb_st[i] == ST_READY && (i < G.vis_lo || i > G.vis_hi)) {
            const int d = abs(i - mid);
            if (d > best) {
                best = d;
                far = i;
            }
        }
    }
    if (far >= 0) {
        G.thumb_st[far] = ST_EMPTY;
        heap_caps_free(G.thumb[far]);
        G.thumb[far] = NULL;
        G.thumb_n--;
    }
}

static bool work_once(void)
{
    if (G.lib_ver != media_library_version()) {
        /* la libreria e' cambiata (sincronizzazione): gli indici non valgono piu' */
        G.lib_ver = media_library_version();
        drop_thumbs();
        for (int k = 0; k < 3; k++) {
            G.slot[k].have = -1;
            G.slot[k].state = ST_EMPTY;
        }
        G.rot.have = -1;
        G.ver++;
    }
    /* prima il visore: la foto mostrata, poi le vicine, poi quella girata */
    static const int order[3] = { 1, 2, 0 };
    for (int k = 0; k < 3; k++) {
        slot_t *sl = &G.slot[order[k]];
        const int want = sl->want;
        if (want >= 0 && want != sl->have) {
            sl->state = ST_EMPTY;
            const bool ok = prepare_slot(sl, want, false);
            if (sl->want == want) {
                sl->have = want;
                sl->state = ok ? ST_READY : ST_FAILED;
                G.ver++;
            }
            return true;
        }
    }
    if (G.rot.want >= 0 && G.rot.want != G.rot.have) {
        const int want = G.rot.want;
        G.rot.state = ST_EMPTY;
        const bool ok = prepare_slot(&G.rot, want, true);
        if (G.rot.want == want) {
            G.rot.have = want;
            G.rot.state = ok ? ST_READY : ST_FAILED;
            G.ver++;
        }
        return true;
    }
    /* poi le miniature visibili, dall'alto */
    const int n = media_photo_count();
    for (int i = G.vis_lo; i <= G.vis_hi && i < n; i++) {
        if (i < 0 || i >= MEDIA_MAX_PHOTOS || G.thumb_st[i] != ST_EMPTY) {
            continue;
        }
        if (G.thumb_n >= THUMB_MAX) {
            evict_far();
        }
        const media_track_t *p = media_photo(i);
        int w, h;
        uint16_t *img = p ? decode_jpeg(p->path, &w, &h) : NULL;
        uint16_t *t = img ? make_thumb(img, w, h) : NULL;
        heap_caps_free(img);
        G.thumb[i] = t;
        if (t) {
            G.thumb_n++;
        }
        G.thumb_st[i] = t ? ST_READY : ST_FAILED;
        G.ver++;
        return true;
    }
    return false;
}

static portMUX_TYPE s_task_lock = portMUX_INITIALIZER_UNLOCKED;

static void gallery_task(void *arg)
{
    (void) arg;
    for (;;) {
        xSemaphoreTake(G.wake, pdMS_TO_TICKS(250));
        while (G.active && media_library_ready() && work_once()) {
            /* un'immagine per giro: le priorita' si rivedono ogni volta */
        }
        /* app chiusa: il task finisce e rende la pila alla memoria interna (la cache delle miniature,
           in PSRAM, resta per la prossima apertura) */
        bool quit = false;
        portENTER_CRITICAL(&s_task_lock);
        if (!G.active) {
            G.task = NULL;
            quit = true;
        }
        portEXIT_CRITICAL(&s_task_lock);
        if (quit) {
            vTaskDelete(NULL);
        }
    }
}

/* ---------------------------------------------------------------- disegno */

static void IRAM_ATTR blit_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                  int y1)
{
    const blit_t *b = ctx;
    const int cx0 = x0 > b->x ? x0 : b->x, cx1 = x1 < b->x + b->w ? x1 : b->x + b->w;
    const int ry0 = y0 > b->y ? y0 : b->y, ry1 = y1 < b->y + b->h ? y1 : b->y + b->h;
    if (cx0 >= cx1) {
        return;
    }
    for (int y = ry0; y < ry1; y++) {
        memcpy(buf + (y - by0) * stride + (cx0 - bx0), b->px + (y - b->y) * b->w + (cx0 - b->x), (cx1 - cx0) * 2);
    }
}

static void blit(const uint16_t *px, float x, float y, int w, int h, uint32_t version)
{
    if (G.nblit >= (int) (sizeof(G.blits) / sizeof(G.blits[0]))) {
        return;
    }
    blit_t *b = &G.blits[G.nblit++];
    *b = (blit_t) { .px = px, .x = (int) lroundf(x), .y = (int) lroundf(y), .w = w, .h = h };
    gfx_custom(b->x, b->y, w, h, blit_raster, b, version);
}

static float grid_max(void)
{
    const int rows = (media_photo_count() + COLS - 1) / COLS;
    const float content = GRID_Y0 + rows * (CELL + GAP) + 16;
    return content > H ? content - H : 0;
}

static void draw_grid(float ox, float oy)
{
    gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "PHOTOS", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
    const char *big = NULL, *small = NULL;
    if (storage_state() == SD_ABSENT) {
        big = "NO CARD";
        small = "Insert a microSD card";
    } else if (!media_library_ready()) {
        big = "READING";
        small = "Looking for photos...";
    } else if (!media_photo_count()) {
        big = "NO PHOTOS";
        small = "Sync or copy .jpg files to /photos";
    }
    if (big) {
        gfx_dottext(ox + W / 2, oy + 130, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
        gfx_text(ox + W / 2, oy + 172, &font_label, small, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
        return;
    }
    const int n = media_photo_count();
    char cnt[8];
    snprintf(cnt, sizeof(cnt), "%d", n);
    gfx_dottext(ox + W - M - 4, oy + 16, 2.4f, 1.9f, cnt, C_TEXT3, 1, 0, ALIGN_RIGHT, 1);
    gfx_clip(ox, oy + 36, ox + W, oy + H);
    int lo = -1, hi = -1;
    for (int i = 0; i < n; i++) {
        const float x = ox + (i % COLS) * (CELL + GAP);
        const float y = oy + GRID_Y0 + (i / COLS) * (CELL + GAP) - G.grid.pos;
        if (y > oy + H || y + CELL < oy + 30) {
            continue;
        }
        lo = lo < 0 ? i : lo;
        hi = i;
        const float sc = i == G.cell && G.g == G_CELL ? G.press_s.x : 1;
        if (i < MEDIA_MAX_PHOTOS && G.thumb_st[i] == ST_READY && G.thumb[i] && sc > 0.999f) {
            blit(G.thumb[i], x, y, CELL, CELL, 0x40000000u | (uint32_t) i);
        } else {
            const float d = CELL * (1 - sc) / 2;
            gfx_rect(x + d, y + d, CELL - 2 * d, CELL - 2 * d, 0, i < MEDIA_MAX_PHOTOS && G.thumb_st[i] == ST_FAILED ?
                     C_TILE2 : C_TILE, 1);
        }
    }
    gfx_noclip();
    /* il task prepara anche una riga sopra e una sotto */
    if (lo >= 0 && (lo != G.vis_lo || hi != G.vis_hi)) {
        G.vis_lo = lo - COLS > 0 ? lo - COLS : 0;
        G.vis_hi = hi + COLS;
        xSemaphoreGive(G.wake);
    }
}

static void draw_viewer(float ox, float oy, float alpha)
{
    const int n = media_photo_count();
    if (!n) {
        return;
    }
    const float pos = G.pos.x, rt = G.rot_s.x;
    const int base = (int) floorf(pos);
    gfx_rect(ox, oy, W, H, 0, C_BG, 1);
    for (int i = base - 1; i <= base + 1; i++) {
        if (i < 0 || i >= n) {
            continue;
        }
        const float dx = (i - pos) * (W + 12);
        if (dx <= -W || dx >= W) {
            continue;
        }
        const slot_t *sl = NULL;
        for (int k = 0; k < 3; k++) {
            if (G.slot[k].have == i && G.slot[k].state == ST_READY) {
                sl = &G.slot[k];
            }
        }
        const bool show_rot = i == G.cur && rt > 0.5f && G.rot.have == i && G.rot.state == ST_READY;
        if (show_rot) {
            sl = &G.rot;
        }
        if (sl && sl->px) {
            blit(sl->px, ox + dx, oy, W, H, (show_rot ? 0x20000000u : 0x10000000u) | (uint32_t) i << 8 | (G.ver & 0xFF));
        } else {
            /* in arrivo: tre punti che pulsano */
            for (int k = 0; k < 3; k++) {
                const float p = 0.5f + 0.5f * fsin(G.now * 6.0f - k * 0.9f);
                gfx_dot(ox + dx + W / 2 - 14 + k * 14, oy + H / 2, 5 + 2 * p, C_TEXT2, 0.4f + 0.6f * p);
            }
        }
    }
    /* barra: indietro, posizione, nome */
    const float ca = G.chrome.x;
    if (ca > 0.01f) {
        gfx_layer_alpha(alpha * ca);
        gfx_rect(ox, oy, W, 52, 0, C_BG, 0.45f);
        G.back_w = ui_draw_back(ox + M, oy + 12, "PHOTOS", G.back_s.x, 1);
        char idx[16];
        snprintf(idx, sizeof(idx), "%d/%d", G.cur + 1, n);
        gfx_dottext(ox + W - M - 4, oy + 19, 2.0f, 1.6f, idx, C_TEXT, 1, 0, ALIGN_RIGHT, 1);
        const media_track_t *p = media_photo(G.cur);
        if (p) {
            char name[28];
            snprintf(name, sizeof(name), "%.27s", p->title);
            gfx_rect(ox, oy + H - 40, W, 40, 0, C_BG, 0.45f);
            gfx_text(ox + W / 2, oy + H - 16, &font_label, name, C_TEXT, 1, ALIGN_CENTER, 0.6f);
        }
        gfx_layer_alpha(alpha);
    }
}

static void gallery_draw(float ox, float oy)
{
    G.ox = ox;
    G.oy = oy;
    G.nblit = 0;
    /*
     * Il visore entra da destra sopra la griglia che si scurisce: le foto si copiano sempre
     * opache (memcpy), solo i rettangoli scuri si miscelano (kernel PIE). Una dissolvenza
     * delle foto passerebbe ogni pixel dal codice di miscela lento.
     */
    const float la = gfx_get_layer_alpha();
    const float v = clampf(G.view.x, 0, 1);
    if (v < 0.999f) {
        draw_grid(ox - v * W * 0.3f, oy);
        if (v > 0.001f) {
            gfx_rect(ox, oy, W, H, 0, C_BG, 0.7f * v);
        }
    }
    if (v > 0.001f) {
        draw_viewer(ox + (1 - v) * W, oy, la);
    }
}

/* ---------------------------------------------------------------- stato */

/* le tre immagini del visore seguono la foto corrente */
static void assign_slots(void)
{
    const int n = media_photo_count();
    const int need[3] = { G.cur - 1, G.cur, G.cur + 1 };
    bool have[3] = { false, false, false };
    bool used[3] = { false, false, false };
    for (int k = 0; k < 3; k++) {
        for (int j = 0; j < 3; j++) {
            if (G.slot[k].want == need[j] && need[j] >= 0 && need[j] < n && !have[j]) {
                have[j] = true;
                used[k] = true;
            }
        }
    }
    for (int j = 0; j < 3; j++) {
        if (have[j] || need[j] < 0 || need[j] >= n) {
            continue;
        }
        for (int k = 0; k < 3; k++) {
            if (!used[k]) {
                used[k] = true;
                G.slot[k].state = ST_EMPTY;
                G.slot[k].have = -1;
                G.slot[k].want = need[j];
                break;
            }
        }
    }
    xSemaphoreGive(G.wake);
}

static void set_cur(int i)
{
    if (i == G.cur) {
        return;
    }
    G.cur = i;
    G.rotated = false;
    spring_to(&G.rot_s, 0);
    G.rot.want = -1;
    assign_slots();
}

static void open_viewer(int i)
{
    G.cur = -1;
    set_cur(i);
    spring_set(&G.pos, (float) i);
    spring_to(&G.view, 1);
    spring_to(&G.chrome, 1);
    G.tap_t = G.now;
}

static int s_pending = -1;

void photos_open_path(const char *path)
{
    int kind;
    const int i = media_find(path, &kind);
    s_pending = kind == 2 ? i : -1;
}

static void gallery_open(void)
{
    if (!G.wake) {
        G.wake = xSemaphoreCreateBinary();
    }
    portENTER_CRITICAL(&s_task_lock);
    G.active = true;
    const bool start = !G.task;
    portEXIT_CRITICAL(&s_task_lock);
    if (start) {
        TaskHandle_t t = NULL;
        xTaskCreatePinnedToCore(gallery_task, "foto", 6144, NULL, RL_PRIO_UTILITY, &t, 1);
        portENTER_CRITICAL(&s_task_lock);
        G.task = t;
        portEXIT_CRITICAL(&s_task_lock);
    }
    scroller_init(&G.grid, 0, grid_max());
    spring_init(&G.view, 0, 0.34f, 0.92f);
    spring_init(&G.pos, 0, 0.32f, 0.92f);
    spring_init(&G.chrome, 1, 0.25f, 1.0f);
    spring_init(&G.rot_s, 0, 0.3f, 0.9f);
    spring_init(&G.press_s, 1, 0.3f, 0.7f);
    spring_init(&G.back_s, 1, 0.3f, 0.7f);
    G.g = G_NONE;
    G.cell = -1;
    G.back_w = 90;
    G.ui_lib_ver = media_library_version();
    G.vis_lo = 0;
    G.vis_hi = 3 * COLS * 4;
    xSemaphoreGive(G.wake);
    if (s_pending >= 0) {
        open_viewer(s_pending);
        spring_set(&G.view, 1);
        s_pending = -1;
    }
}

static void gallery_close(void)
{
    G.active = false;
    G.g = G_NONE;
}

static void gallery_frame(float now, float dt)
{
    G.now = now;
    if (G.ui_lib_ver != media_library_version()) {
        G.ui_lib_ver = media_library_version();
        if (G.view.target > 0.5f) {
            spring_to(&G.view, 0);
        }
        G.cur = -1;
        for (int k = 0; k < 3; k++) {
            G.slot[k].want = -1;
        }
        G.rot.want = -1;
        xSemaphoreGive(G.wake);
    }
    G.grid.max = grid_max();
    scroller_step(&G.grid, dt);
    spring_step(&G.view, dt);
    spring_step(&G.pos, dt);
    spring_step(&G.chrome, dt);
    spring_step(&G.rot_s, dt);
    spring_step(&G.press_s, dt);
    spring_step(&G.back_s, dt);
    if (G.view.target > 0.5f) {
        const int n = media_photo_count();
        int i = (int) lroundf(G.pos.x);
        i = i < 0 ? 0 : (i >= n ? n - 1 : i);
        if (n && G.g != G_SWIPE) {
            set_cur(i);
        }
        /* la barra sparisce da sola dopo un po' */
        if (G.chrome.target > 0.5f && now - G.tap_t > 4.0f && G.g == G_NONE) {
            spring_to(&G.chrome, 0);
        }
    }
}

/* ---------------------------------------------------------------- tocchi */

static int cell_at(float x, float y)
{
    const float gy = y + G.grid.pos - GRID_Y0;
    if (gy < 0 || y < 36) {
        return -1;
    }
    const int r = (int) (gy / (CELL + GAP)), c = (int) (x / (CELL + GAP));
    const int i = r * COLS + (c < COLS ? c : COLS - 1);
    return i < media_photo_count() ? i : -1;
}

static void gallery_touch(int phase, float x, float y, float vx, float vy)
{
    const bool viewer = G.view.target > 0.5f;
    if (phase == 0) {
        G.x0 = x;
        G.y0 = y;
        G.g = G_NONE;
        if (!viewer) {
            G.cell = cell_at(x, y);
            if (G.cell >= 0) {
                G.g = G_CELL;
                spring_params(&G.press_s, 0.2f, 1.0f);
                spring_to(&G.press_s, 0.94f);
            }
            return;
        }
        G.tap_t = G.now;
        if (G.chrome.x > 0.5f && y < 12 + UI_BACK_H + 10 && x < M + G.back_w + 10) {
            G.g = G_BACK;
            spring_params(&G.back_s, 0.2f, 1.0f);
            spring_to(&G.back_s, 0.92f);
            return;
        }
        G.g = G_TAP;
        G.pos0 = G.pos.x;
        return;
    }
    if (phase == 1) {
        const float dx = x - G.x0, dy = y - G.y0;
        if (!viewer) {
            if (G.g != G_SCROLL && (fabsf(dx) > 8 || fabsf(dy) > 8)) {
                spring_params(&G.press_s, 0.38f, 0.58f);
                spring_to(&G.press_s, 1);
                G.g = G_SCROLL;
                scroller_grab(&G.grid, G.y0);
            }
            if (G.g == G_SCROLL) {
                scroller_drag(&G.grid, y);
            }
            return;
        }
        if (G.g == G_TAP && fabsf(dx) > 8 && !G.rotated) {
            G.g = G_SWIPE;
        }
        if (G.g == G_SWIPE) {
            const int n = media_photo_count();
            float p = G.pos0 - dx / (W + 12);
            if (p < 0) {
                p = -rubberband(-p * W, W) / W;
            } else if (p > n - 1) {
                p = (n - 1) + rubberband((p - (n - 1)) * W, W) / W;
            }
            spring_set(&G.pos, p);
        }
        return;
    }
    switch (G.g) {
    case G_CELL:
        spring_params(&G.press_s, 0.38f, 0.58f);
        spring_to(&G.press_s, 1);
        if (phase == 2) {
            open_viewer(G.cell);
        }
        break;
    case G_SCROLL:
        scroller_release(&G.grid, vy);
        break;
    case G_BACK:
        spring_params(&G.back_s, 0.38f, 0.58f);
        spring_to(&G.back_s, 1);
        if (phase == 2) {
            spring_to(&G.view, 0);
        }
        break;
    case G_SWIPE: {
        const int n = media_photo_count();
        const float v = -vx / (W + 12);
        int target = (int) lroundf(G.pos.x + v * 0.25f);
        const int from = (int) lroundf(G.pos0);
        target = target > from + 1 ? from + 1 : (target < from - 1 ? from - 1 : target);
        target = target < 0 ? 0 : (target >= n ? n - 1 : target);
        G.pos.v = v;
        spring_to(&G.pos, (float) target);
        G.g = G_NONE;
        set_cur(target);
        break;
    }
    case G_TAP:
        if (phase == 2) {
            /* doppio tocco: la foto orizzontale si gira e riempie lo schermo */
            const bool dbl = G.now - G.last_tap_t < 0.35f && fabsf(x - G.last_tap_x) < 30;
            G.last_tap_t = dbl ? 0 : G.now;
            G.last_tap_x = x;
            if (dbl) {
                G.rotated = !G.rotated;
                if (G.rotated) {
                    G.rot.want = G.cur;
                    xSemaphoreGive(G.wake);
                }
                spring_to(&G.rot_s, G.rotated ? 1 : 0);
                spring_to(&G.chrome, 0);
            } else {
                spring_to(&G.chrome, G.chrome.target > 0.5f ? 0 : 1);
            }
        }
        break;
    default:
        break;
    }
    G.g = G_NONE;
}

static bool gallery_landscape(void)
{
    return G.view.target > 0.5f && G.rotated;
}

/* quattro quadrati: la griglia */
static const uint8_t ICON_PHOTOS[7] = { 0x77, 0x77, 0x77, 0x00, 0x77, 0x77, 0x77 };

const app_t app_photos = {
    .name = "Photos",
    .icon = ICON_PHOTOS,
    .fullscreen = true,
    .is_landscape = gallery_landscape,
    .open = gallery_open,
    .close = gallery_close,
    .frame = gallery_frame,
    .draw = gallery_draw,
    .touch = gallery_touch,
};
