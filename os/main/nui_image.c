/*
 * NucleoUI - immagini (NUIImage): JPEG dalla scheda con il TJpgDec della ROM
 *
 * Il decoder della ROM da' blocchi RGB888 e sa ridurre di 2, 4 o 8 mentre decodifica. Si sceglie la
 * riduzione piu' piccola che fa stare l'immagine nel rettangolo chiesto e nella memoria data: RGB565
 * se ci sta, altrimenti 256 colori con una tavolozza fatta sull'immagine (median cut su un istogramma
 * a 12 bit, due passate del decoder) e un retino ordinato 4x4 che toglie le bande. I pixel stanno in un
 * NFData (spostabile: in background va nello swap) nel formato del pannello.
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32
#include "esp32/rom/tjpgd.h"
#elif CONFIG_IDF_TARGET_ESP32S3
#include "esp32s3/rom/tjpgd.h"
#endif
#include "nk.h"

static const char *TAG = "nui";

struct NUIImage {
    NFObject obj;
    int w, h;
    bool p8;                            /* indici a 8 bit e tavolozza in testa ai dati */
    NFData *data;                       /* p8: 256 colori (512 byte) + w*h indici; altrimenti w*h RGB565 */
    uint32_t gen;
};

static uint32_t s_gen;

static void image_dealloc(void *self)
{
    NFRelease(((NUIImage *) self)->data);
}

static const NFClass kNUIImage = { "NUIImage", &kNFObject, sizeof(NUIImage), NULL, image_dealloc };

int NUIImageWidth(const NUIImage *image)
{
    return image ? image->w : 0;
}

int NUIImageHeight(const NUIImage *image)
{
    return image ? image->h : 0;
}

/* ---------------------------------------------------------------- decodifica */

typedef struct {
    int fd;
    int mode;                           /* 0 istogramma, 1 RGB565, 2 indici */
    int ow, oh;
    uint16_t *hist;
    const uint8_t *lut;
    uint8_t *out8;
    uint16_t *out16;
} dec_t;

static UINT jin(JDEC *jd, BYTE *buf, UINT n)
{
    dec_t *d = jd->device;
    if (!buf) {
        return lseek(d->fd, n, SEEK_CUR) >= 0 ? n : 0;
    }
    const int r = read(d->fd, buf, n);
    return r > 0 ? (UINT) r : 0;
}

static const uint8_t BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

static inline uint16_t key12(int r, int g, int b)
{
    return (uint16_t) ((r >> 4) << 8 | (g >> 4) << 4 | (b >> 4));
}

static UINT jout(JDEC *jd, void *bitmap, JRECT *rc)
{
    dec_t *d = jd->device;
    const uint8_t *p = bitmap;
    const int bw = rc->right - rc->left + 1;
    for (int y = rc->top; y <= rc->bottom; y++) {
        for (int x = rc->left; x <= rc->right; x++, p += 3) {
            if (x >= d->ow || y >= d->oh) {
                continue;
            }
            if (d->mode == 0) {
                uint16_t *c = &d->hist[key12(p[0], p[1], p[2])];
                if (*c < 0xFFFF) {
                    (*c)++;
                }
            } else if (d->mode == 1) {
                const uint16_t c = (uint16_t) ((p[0] & 0xF8) << 8 | (p[1] & 0xFC) << 3 | p[2] >> 3);
                d->out16[y * d->ow + x] = __builtin_bswap16(c);
            } else {
                const int t = BAYER[y & 3][x & 3];
                const int r = p[0] + t > 255 ? 255 : p[0] + t, g = p[1] + t > 255 ? 255 : p[1] + t;
                const int b = p[2] + t > 255 ? 255 : p[2] + t;
                d->out8[y * d->ow + x] = d->lut[key12(r, g, b)];
            }
        }
        (void) bw;
    }
    return 1;
}

/* median cut sui 4096 colori dell'istogramma: tavolozza di n colori e tabella colore -> indice */
typedef struct {
    uint8_t lo[3], hi[3];
    uint8_t done;                       /* non si taglia piu' */
    uint32_t count;
} box_t;

static uint32_t box_count(const uint16_t *hist, box_t *b)
{
    uint32_t n = 0;
    uint8_t lo[3] = { 15, 15, 15 }, hi[3] = { 0, 0, 0 };
    for (int r = b->lo[0]; r <= b->hi[0]; r++) {
        for (int g = b->lo[1]; g <= b->hi[1]; g++) {
            for (int bl = b->lo[2]; bl <= b->hi[2]; bl++) {
                const uint16_t c = hist[r << 8 | g << 4 | bl];
                if (c) {
                    n += c;
                    lo[0] = r < lo[0] ? r : lo[0], hi[0] = r > hi[0] ? r : hi[0];
                    lo[1] = g < lo[1] ? g : lo[1], hi[1] = g > hi[1] ? g : hi[1];
                    lo[2] = bl < lo[2] ? bl : lo[2], hi[2] = bl > hi[2] ? bl : hi[2];
                }
            }
        }
    }
    if (n) {
        memcpy(b->lo, lo, 3);           /* il box si stringe sui colori che ci sono */
        memcpy(b->hi, hi, 3);
    }
    b->count = n;
    return n;
}

static int median_cut(const uint16_t *hist, uint16_t *pal, uint8_t *lut)
{
    box_t *box = malloc(256 * sizeof(box_t));
    if (!box) {
        return 0;
    }
    int n = 1;
    box[0] = (box_t) { { 0, 0, 0 }, { 15, 15, 15 }, 0, 0 };
    box_count(hist, &box[0]);
    while (n < 256) {
        /* il box da tagliare: il piu' popolato tra quelli che si possono tagliare */
        int best = -1;
        uint32_t score = 0;
        for (int i = 0; i < n; i++) {
            const int span = (box[i].hi[0] - box[i].lo[0]) + (box[i].hi[1] - box[i].lo[1]) + (box[i].hi[2] - box[i].lo[2]);
            const uint32_t s = span && !box[i].done ? box[i].count * (uint32_t) span : 0;
            if (s > score) {
                score = s;
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        box_t *b = &box[best];
        int ch = 0;
        for (int c = 1; c < 3; c++) {
            if (b->hi[c] - b->lo[c] > b->hi[ch] - b->lo[ch]) {
                ch = c;
            }
        }
        /* la mediana lungo il canale piu' lungo */
        uint32_t half = b->count / 2, acc = 0;
        int cut = b->lo[ch];
        for (int v = b->lo[ch]; v < b->hi[ch]; v++) {
            box_t slab = *b;
            slab.lo[ch] = slab.hi[ch] = (uint8_t) v;
            box_t tmp = slab;
            acc += box_count(hist, &tmp);
            cut = v;
            if (acc >= half) {
                break;
            }
        }
        box_t a = *b, c = *b;
        a.hi[ch] = (uint8_t) cut;
        c.lo[ch] = (uint8_t) (cut + 1);
        box_count(hist, &a);
        box_count(hist, &c);
        if (!a.count || !c.count) {
            b->done = 1;                /* non si taglia: resta com'e' */
            continue;
        }
        *b = a;
        box[n++] = c;
    }
    /* il colore di ogni box: la media pesata */
    for (int i = 0; i < n; i++) {
        uint64_t sr = 0, sg = 0, sb = 0, w = 0;
        for (int r = box[i].lo[0]; r <= box[i].hi[0]; r++) {
            for (int g = box[i].lo[1]; g <= box[i].hi[1]; g++) {
                for (int bl = box[i].lo[2]; bl <= box[i].hi[2]; bl++) {
                    const uint16_t c = hist[r << 8 | g << 4 | bl];
                    sr += (uint64_t) c * (r * 17), sg += (uint64_t) c * (g * 17), sb += (uint64_t) c * (bl * 17);
                    w += c;
                }
            }
        }
        const int R = w ? (int) (sr / w) : box[i].lo[0] * 17, G = w ? (int) (sg / w) : box[i].lo[1] * 17;
        const int B = w ? (int) (sb / w) : box[i].lo[2] * 17;
        pal[i] = __builtin_bswap16((uint16_t) ((R & 0xF8) << 8 | (G & 0xFC) << 3 | B >> 3));
        box[i].count = (uint32_t) (R << 16 | G << 8 | B);
    }
    /* ogni colore a 12 bit verso la voce piu' vicina */
    for (int k = 0; k < 4096; k++) {
        const int r = (k >> 8) * 17, g = ((k >> 4) & 15) * 17, b = (k & 15) * 17;
        int best = 0;
        uint32_t bd = UINT32_MAX;
        for (int i = 0; i < n; i++) {
            const int dr = r - (int) (box[i].count >> 16), dg = g - (int) ((box[i].count >> 8) & 255),
                      db = b - (int) (box[i].count & 255);
            const uint32_t dd = (uint32_t) (2 * dr * dr + 4 * dg * dg + 3 * db * db);
            if (dd < bd) {
                bd = dd;
                best = i;
            }
        }
        lut[k] = (uint8_t) best;
    }
    free(box);
    return n;
}

static bool prepare(dec_t *d, JDEC *jd, void *pool, const char *path)
{
    d->fd = open(path, O_RDONLY);
    if (d->fd < 0) {
        return false;
    }
    const JRESULT r = jd_prepare(jd, jin, pool, 3100, d);
    if (r != JDR_OK) {
        /* JDR_FMT3: un JPEG che il decoder della ROM non legge (progressivo, 4:4:4...) */
        ESP_LOGW(TAG, "%s: JPEG non letto (%d)", path, (int) r);
        close(d->fd);
        d->fd = -1;
        return false;
    }
    return true;
}

bool NUIImageJPEGSize(const char *path, int *width, int *height)
{
    void *pool = heap_caps_malloc(3100, MALLOC_CAP_8BIT);
    dec_t d = { .fd = -1 };
    JDEC jd;
    const bool ok = pool && prepare(&d, &jd, pool, path);
    if (ok) {
        *width = jd.width;
        *height = jd.height;
        close(d.fd);
    }
    heap_caps_free(pool);
    return ok;
}

NUIImage *NUIImageCreateFromJPEG(const char *path, int maxWidth, int maxHeight, size_t maxBytes)
{
    /* il lavoro della decodifica nella RAM del sistema; l'oggetto e i pixel sono dell'app */
    void *pool = heap_caps_malloc(3100, MALLOC_CAP_8BIT);
    dec_t d = { .fd = -1 };
    JDEC jd;
    if (!pool || !prepare(&d, &jd, pool, path)) {
        heap_caps_free(pool);
        return NULL;
    }
    int scale = 0;
    bool p8 = false;
    for (;; scale++) {
        d.ow = jd.width >> scale;
        d.oh = jd.height >> scale;
        const bool fits = (d.ow <= maxWidth && d.oh <= maxHeight) || scale == 3;
        if (fits && (size_t) d.ow * d.oh * 2 <= maxBytes) {
            break;
        }
        if (fits && (size_t) d.ow * d.oh + 512 <= maxBytes) {
            p8 = true;
            break;
        }
        if (scale == 3) {
            close(d.fd);
            heap_caps_free(pool);
            return NULL;                /* non ci sta nemmeno a 1/8 */
        }
    }
    NUIImage *img = NFAlloc(&kNUIImage);
    NFData *data = img ? NFDataCreate(p8 ? 512 + (size_t) d.ow * d.oh : (size_t) d.ow * d.oh * 2) : NULL;
    bool ok = data != NULL;
    if (ok && p8) {
        /* prima passata: l'istogramma; poi la tavolozza; seconda passata: gli indici */
        uint16_t *hist = heap_caps_calloc(4096, 2, MALLOC_CAP_8BIT);
        uint8_t *lut = heap_caps_malloc(4096, MALLOC_CAP_8BIT);
        ok = hist && lut;
        if (ok) {
            d.mode = 0;
            d.hist = hist;
            ok = jd_decomp(&jd, jout, (BYTE) scale) == JDR_OK;
        }
        uint8_t *bytes = NFDataBytes(data);
        ok = ok && median_cut(hist, (uint16_t *) bytes, lut) > 0;
        heap_caps_free(hist);
        if (ok) {
            close(d.fd);
            ok = prepare(&d, &jd, pool, path);
        }
        if (ok) {
            d.mode = 2;
            d.lut = lut;
            d.out8 = bytes + 512;
            ok = jd_decomp(&jd, jout, (BYTE) scale) == JDR_OK;
        }
        heap_caps_free(lut);
    } else if (ok) {
        d.mode = 1;
        d.out16 = NFDataBytes(data);
        ok = jd_decomp(&jd, jout, (BYTE) scale) == JDR_OK;
    }
    if (d.fd >= 0) {
        close(d.fd);
    }
    heap_caps_free(pool);
    if (!ok) {
        NFRelease(data);
        NFRelease(img);
        ESP_LOGW(TAG, "%s: non decodificato", path);
        return NULL;
    }
    img->w = d.ow;
    img->h = d.oh;
    img->p8 = p8;
    img->data = data;
    img->gen = ++s_gen;
    return img;
}

/* ---------------------------------------------------------------- disegno */

typedef struct {
    const NUIImage *img;
    NUIRect r;                          /* dove sta l'immagine sullo schermo */
} raster_t;

#define RASTERS 4
static raster_t s_ras[RASTERS];
static int s_ras_i;

static void image_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1)
{
    const raster_t *rs = ctx;
    const NUIImage *im = rs->img;
    const uint8_t *bytes = NFDataBytes(im->data);
    if (!bytes) {
        return;
    }
    /* colonne in virgola fissa 16.16: niente divisioni ne' float nel giro dei pixel */
    const int32_t sx = (int32_t) (im->w * 65536.0f / rs->r.w), sy = (int32_t) (im->h * 65536.0f / rs->r.h);
    const int32_t fx0 = (int32_t) ((x0 - rs->r.x) * (float) sx);
    const int n = x1 - x0;
    const uint16_t *pal = (const uint16_t *) bytes;
    for (int y = y0; y < y1; y++) {
        int iy = (int) (((int64_t) (y - (int) rs->r.y) * sy) >> 16);
        iy = iy < 0 ? 0 : iy >= im->h ? im->h - 1 : iy;
        uint16_t *out = buf + (y - by0) * stride + (x0 - bx0);
        int32_t fx = fx0;
        const int last = im->w - 1;
        if (im->p8) {
            const uint8_t *row = bytes + 512 + iy * im->w;
            for (int k = 0; k < n; k++, fx += sx) {
                const int ix = fx >> 16;
                *out++ = pal[row[ix < 0 ? 0 : ix > last ? last : ix]];
            }
        } else {
            const uint16_t *row = (const uint16_t *) bytes + iy * im->w;
            for (int k = 0; k < n; k++, fx += sx) {
                const int ix = fx >> 16;
                *out++ = row[ix < 0 ? 0 : ix > last ? last : ix];
            }
        }
    }
}

/* l'immagine adattata a r: tutta dentro (fit) o a riempire (fill, i bordi escono e si tagliano) */
void nui_image_draw(const NUIImage *im, NUIRect r, int mode)
{
    if (!im || !NFDataBytes(im->data) || im->w <= 0 || im->h <= 0) {
        return;
    }
    const float k = mode == NUIContentFill ? fmaxf(r.w / im->w, r.h / im->h) : fminf(r.w / im->w, r.h / im->h);
    const float w = im->w * k, h = im->h * k;
    raster_t *rs = &s_ras[s_ras_i++ % RASTERS];
    rs->img = im;
    rs->r = (NUIRect) { roundf(r.x + (r.w - w) / 2), roundf(r.y + (r.h - h) / 2), roundf(w), roundf(h) };
    NUIPushClip(r);
    gfx_custom(rs->r.x, rs->r.y, rs->r.w, rs->r.h, image_raster, rs, im->gen * 2654435761u ^ (uint32_t) (rs->r.x * 7 + rs->r.y * 131));
    NUIPopClip();
}
