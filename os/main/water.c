/*
 * Nucleo - app Acqua: onde sulla foto
 *
 * Una superficie d'acqua a meta' risoluzione (86x160 celle) evolve con
 * l'equazione delle onde discreta: ogni cella diventa la media dei quattro
 * vicini meno il proprio valore precedente, con un po' di smorzamento.
 * Per ogni pixel la pendenza della superficie sposta il punto della foto che
 * si vede (rifrazione) e schiarisce o scurisce il colore (riflesso della
 * luce che viene dall'alto a sinistra).
 *
 * I due core lavorano insieme: mentre il core 1 disegna il frame con la
 * superficie corrente, il core 0 calcola i due passi successivi. Servono tre
 * buffer: quello mostrato resta in sola lettura per entrambi.
 *
 * Il disegno passa da due comandi liberi del motore grafico: la foto ferma,
 * che non cambia mai e quindi non si ridisegna, e sopra la zona con le onde,
 * limitata alle righe in cui la superficie si muove. Quando l'acqua torna
 * calma non si ridisegna piu' nulla.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "nucleo_cfg.h"
#include "esp_log.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "apps.h"
#include "runloop.h"
#include "lcd.h"

#define W LCD_W
#define H LCD_H
/*
 * Lato della cella in pixel: 2 con la PSRAM. Senza, si sceglie all'apertura: 4 (tre buffer da 10 KB
 * invece che da 39) se la RAM interna basta; se no 5 (6,6 KB) o 8 (2,7 KB), come quando Music suona
 * e i suoi buffer lasciano meno di 30 KB. Le onde sono piu' grezze ma ci sono.
 */
#if NUCLEO_FULL
#define CS 2
#define SW (W / CS)
#define SH (H / CS)
#define ST (SW + 2)                 /* bordo di una cella a zero tutto intorno */
#define CELLS (ST * (SH + 2))
#else
/* solo i lati che dividono il vetro senza avanzi (240x320: tutti; 172x320: solo 4) */
static const uint8_t CS_TRY[] = {
    4,
#if LCD_W % 5 == 0 && LCD_H % 5 == 0
    5,
#endif
#if LCD_W % 8 == 0 && LCD_H % 8 == 0
    8,
#endif
};
_Static_assert(LCD_W % 4 == 0 && LCD_H % 4 == 0, "celle di 4 pixel senza avanzi");
static struct {
    int cs, sw, sh, st, cells;
    uint16_t bt[LCD_W / 4];         /* celle grandi: per blocco di 4 px, cella a sinistra << 8 | peso */
} G;
#define CS (G.cs)
#define SW (G.sw)
#define SH (G.sh)
#define ST (G.st)
#define CELLS (G.cells)
#endif
#define CALM 3                      /* sotto questa altezza la superficie e' ferma */
#define REFRACT 6                   /* spostamento = pendenza >> REFRACT */
#define SHINE 4                     /* luce = pendenza >> SHINE */
#define MAX_DROPS 24

extern const uint16_t photo_px[W * H];
extern const char *const photo_credit;

typedef struct {
    float x, y, r;
    int strength;
} drop_t;

static struct {
    int16_t *buf[3];
    int prev, cur;                  /* cur = superficie mostrata (la piu' recente) */
    int row0, row1;                 /* righe attive di cur (celle); row0 >= row1 se calma */
    const uint16_t *ph;             /* foto, byte del pannello: copia in PSRAM o la flash */
    uint16_t *ph_be, *ph_le;        /* copie in PSRAM: ordine del pannello e ordine nativo */
    volatile bool ph_ready;
    int wy0, wy1;                   /* righe dello schermo coperte dal comando delle onde */
    uint32_t version;
    int ox, oy;                     /* origine della finestra in pixel interi */
    float now;
    float lx, ly;                   /* ultimo punto del trascinamento */
    float opened;
    bool first_drop;
    drop_t drops[MAX_DROPS];        /* gocce in attesa: si applicano tra un passo e l'altro */
    int ndrops;
} S;

/* Lavoro per la coda interactive (core 0): due passi da (prev, cur) */
static struct {
    SemaphoreHandle_t done;
    bool busy;
    int prev, cur, spare;           /* ingresso */
    int row0, row1;
    int lo, hi;                     /* uscita: righe attive del nuovo cur (spare) */
    bool calm;
} J;

/* ---------------------------------------------------------------- simulazione */

static void drop_apply(const drop_t *dp)
{
    int16_t *h = S.buf[S.cur];
    const float cx = dp->x / CS, cy = dp->y / CS, r = dp->r / CS < 1.5f ? 1.5f : dp->r / CS;
    const int x0 = (int) ffloor(cx - r), x1 = (int) fceil(cx + r);
    const int y0 = (int) ffloor(cy - r), y1 = (int) fceil(cy + r);
    for (int j = y0; j <= y1; j++) {
        if (j < 0 || j >= SH) {
            continue;
        }
        for (int i = x0; i <= x1; i++) {
            if (i < 0 || i >= SW) {
                continue;
            }
            const float dx = i + 0.5f - cx, dy = j + 0.5f - cy;
            const float d2 = (dx * dx + dy * dy) / (r * r);
            if (d2 < 1) {
                /* campana morbida: niente frequenze alte che sporcano le onde */
                const float k = (1 - d2) * (1 - d2);
                int v = h[(j + 1) * ST + i + 1] - (int) (dp->strength * k);
                /* limite: la somma di quattro vicini resta nei 16 bit */
                h[(j + 1) * ST + i + 1] = (int16_t) (v < -8000 ? -8000 : v);
            }
        }
    }
    const int r0 = y0 - 2 < 0 ? 0 : y0 - 2, r1 = y1 + 3 > SH ? SH : y1 + 3;
    if (S.row0 >= S.row1) {
        S.row0 = r0;
        S.row1 = r1;
    } else {
        S.row0 = r0 < S.row0 ? r0 : S.row0;
        S.row1 = r1 > S.row1 ? r1 : S.row1;
    }
}

static void drop(float x, float y, float radius, int strength)
{
    if (S.ndrops < MAX_DROPS) {
        S.drops[S.ndrops++] = (drop_t) { x, y, radius, strength };
    }
}

/*
 * Un passo: out = media dei vicini di a meno old, smorzata, sulle righe attive
 * allargate di una. out puo' coincidere con old (si legge e si scrive la stessa
 * cella). Restituisce le righe calcolate e quelle rimaste attive.
 */
static void HOT_IRAM step(const int16_t *a, const int16_t *old, int16_t *out, int row0, int row1, int *pj0,
                           int *pj1, int *plo, int *phi)
{
    /* le onde si allargano di una cella per passo */
    const int j0 = row0 - 1 < 0 ? 0 : row0 - 1;
    const int j1 = row1 + 1 > SH ? SH : row1 + 1;
    int lo = SH, hi = 0;
    for (int j = j0; j < j1; j++) {
        const int16_t *pa = a + (j + 1) * ST + 1;
        const int16_t *po = old + (j + 1) * ST + 1;
        int16_t *pb = out + (j + 1) * ST + 1;
        unsigned live = 0;
        for (int i = 0; i < SW; i++) {
            int n = ((pa[i - 1] + pa[i + 1] + pa[i - ST] + pa[i + ST]) >> 1) - po[i];
            n -= n >> 5;
            pb[i] = (int16_t) n;
            /* |n| > CALM senza salti */
            live |= (unsigned) (n + CALM) > 2 * CALM;
        }
        if (live) {
            lo = j < lo ? j : lo;
            hi = j + 1;
        }
    }
    *pj0 = j0;
    *pj1 = j1;
    *plo = lo;
    *phi = hi;
}

static void sim_job(void *arg)
{
    {
        int16_t *P = S.buf[J.prev], *C = S.buf[J.cur], *X = S.buf[J.spare];
        int j0, j1, lo, hi;
        /* passo 1 sul posto in prev, che non e' mostrato */
        step(C, P, P, J.row0, J.row1, &j0, &j1, &lo, &hi);
        J.calm = lo >= hi;
        if (!J.calm) {
            /* passo 2 nel buffer libero: cur e' mostrato e resta intatto */
            step(P, C, X, lo, hi, &j0, &j1, &J.lo, &J.hi);
            J.calm = J.lo >= J.hi;
            /* fuori dalle righe calcolate il buffer libero ha dati vecchi: a zero */
            memset(X, 0, (j0 + 1) * ST * sizeof(int16_t));
            memset(X + (j1 + 1) * ST, 0, (SH + 1 - j1) * ST * sizeof(int16_t));
        }
        xSemaphoreGive(J.done);
    }
}

/* Raccoglie il risultato dei passi lanciati nel frame precedente */
static void sim_sync(void)
{
    if (!J.busy) {
        return;
    }
    xSemaphoreTake(J.done, portMAX_DELAY);
    J.busy = false;
    if (J.calm) {
        /* calma: azzera i residui, cosi' la prossima goccia parte pulita */
        for (int k = 0; k < 3; k++) {
            memset(S.buf[k], 0, CELLS * sizeof(int16_t));
        }
        S.row0 = S.row1 = 0;
        return;
    }
    S.prev = J.prev;
    S.cur = J.spare;
    S.row0 = J.lo;
    S.row1 = J.hi;
}

static void sim_start(void)
{
    J.prev = S.prev;
    J.cur = S.cur;
    J.spare = 3 - S.prev - S.cur;
    J.row0 = S.row0;
    J.row1 = S.row1;
    J.busy = rl_async(QOS_INTERACTIVE, sim_job, NULL, 0);
}

/* ---------------------------------------------------------------- disegno */

#define MASK 0x07E0F81FU

static inline uint16_t bswap(uint16_t v)
{
    return (uint16_t) ((v >> 8) | (v << 8));
}

/* Copia [x0, x1) di una riga della foto (coordinate schermo) nel buffer */
static inline void put_row(uint16_t *d, const uint16_t *row, int x0, int x1)
{
    const int a = x0 < S.ox ? S.ox : x0, b = x1 > S.ox + W ? S.ox + W : x1;
    if (b > a) {
        memcpy(d + a, row + (a - S.ox), (b - a) * 2);
    }
}

/* Foto ferma; le righe delle onde le disegna l'altro comando */
static void HOT_IRAM photo_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    (void) ctx;
    for (int y = y0; y < y1; y++) {
        if (y >= S.wy0 && y < S.wy1) {
            continue;
        }
        const int py = y - S.oy;
        if (py >= 0 && py < H) {
            put_row(buf + (y - by0) * stride - bx0, S.ph + py * W, x0, x1);
        }
    }
}

/* Pixel schiarito o scurito: v in ordine nativo, risultato nell'ordine del pannello */
static inline uint16_t shade(uint16_t v, uint32_t k, uint32_t add)
{
    const uint32_t e = (v | ((uint32_t) v << 16)) & MASK;
    const uint32_t o = ((e * k + add) >> 5) & MASK;
    return bswap((uint16_t) (o | (o >> 16)));
}

#if !NUCLEO_FULL
/*
 * Versione senza PSRAM: celle di cs x cs pixel, una riga alla volta. La luce si calcola dalla foto in
 * flash (ordine del pannello), senza la copia nell'ordine nativo. Con cs costante (4, il caso
 * normale) il compilatore ne fa una versione apposta: copie di 8 byte e divisione con uno shift.
 */
static inline __attribute__((always_inline)) void raster_cells(const int cs, uint16_t *buf, int stride, int bx0,
                                                               int by0, int x0, int y0, int x1, int y1)
{
    const int16_t *h = S.buf[S.cur];
    const uint16_t *be = S.ph;
    uint16_t l0[W];
    for (int y = y0; y < y1; y++) {
        const int py = y - S.oy;
        if (py < 0 || py >= H) {
            continue;
        }
        const int16_t *r = h + (py / cs + 1) * ST + 1;
        const uint16_t *p0 = be + py * W;
        for (int ci = 0; ci < SW; ci++) {
            const int gx = r[ci - 1] - r[ci + 1];
            const int gy = r[ci - ST] - r[ci + ST];
            const int px = ci * cs;
            if ((gx | gy) == 0) {
                memcpy(&l0[px], &p0[px], cs * 2);
                continue;
            }
            int qx = px + (gx >> REFRACT), qy = py + (gy >> REFRACT);
            qx = qx < 0 ? 0 : (qx > W - cs ? W - cs : qx);
            qy = qy < 0 ? 0 : (qy > H - 1 ? H - 1 : qy);
            const uint16_t *q = be + qy * W + qx;
            int a = (gx + gy) >> SHINE;
            if (a == 0) {
                memcpy(&l0[px], q, cs * 2);
                continue;
            }
            a = a > 20 ? 20 : (a < -14 ? -14 : a);
            const uint32_t k = a > 0 ? 32 - a : 32 + a;
            const uint32_t add = a > 0 ? MASK * (uint32_t) a : 0;
            for (int i = 0; i < cs; i++) {
                l0[px + i] = shade(bswap(q[i]), k, add);
            }
        }
        put_row(buf + (y - by0) * stride - bx0, l0, x0, x1);
    }
}

/*
 * Celle grandi (5 o 8 px, quando la RAM non basta per le 4): a pendenza costante per cella si
 * vedrebbero quadretti da 8. La superficie si disegna invece a blocchi di 4x4 px, come nel modo
 * normale: la pendenza di ogni blocco si interpola fra i centri delle celle, una volta per gruppo
 * di 4 righe, e il ciclo sui pixel e' quello delle celle da 4. Stesso costo, stesso aspetto.
 */
static bool HOT_IRAM smooth_group(int g, int *gbx, int *gby)
{
    const int cs = G.cs, sw = G.sw, sh = G.sh, st = G.st;
    const int16_t *h = S.buf[S.cur];
    /* centro del gruppo in unita' di cella rispetto ai centri, in 1/256: due righe di celle e peso */
    const int u = (2 * (g * 4 + 2)) * 128 / cs - 128;
    int c0 = u < 0 ? 0 : u >> 8, c1 = c0 + 1;
    const int t = u < 0 ? 0 : u & 255;
    c1 = c1 > sh - 1 ? sh - 1 : c1;
    const int16_t *r0 = h + (c0 + 1) * st + 1, *r1 = h + (c1 + 1) * st + 1;
    int gxa[W / 4], gya[W / 4];
    int any = 0;
    for (int ci = 0; ci < sw; ci++) {
        const int gx0 = r0[ci - 1] - r0[ci + 1], gy0 = r0[ci - st] - r0[ci + st];
        const int gx1 = r1[ci - 1] - r1[ci + 1], gy1 = r1[ci - st] - r1[ci + st];
        gxa[ci] = gx0 + (((gx1 - gx0) * t) >> 8);
        gya[ci] = gy0 + (((gy1 - gy0) * t) >> 8);
        any |= gxa[ci] | gya[ci];
    }
    if (!any) {
        return false;
    }
    for (int bk = 0; bk < W / 4; bk++) {
        const int ca = G.bt[bk] >> 8, w = G.bt[bk] & 255;
        const int cb = ca + 1 < sw ? ca + 1 : ca;
        gbx[bk] = gxa[ca] + (((gxa[cb] - gxa[ca]) * w) >> 8);
        gby[bk] = gya[ca] + (((gya[cb] - gya[ca]) * w) >> 8);
    }
    return true;
}

static void HOT_IRAM raster_smooth(uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1)
{
    const uint16_t *be = S.ph;
    uint16_t l0[W];
    int gbx[W / 4], gby[W / 4];
    const int pa = x0 - S.ox < 0 ? 0 : x0 - S.ox, pb = x1 - S.ox > W ? W : x1 - S.ox;
    if (pa >= pb) {
        return;
    }
    const int ba = pa >> 2, bb = (pb + 3) >> 2;
    int group = -1;
    bool live = false;
    for (int y = y0; y < y1; y++) {
        const int py = y - S.oy;
        if (py < 0 || py >= H) {
            continue;
        }
        if (py >> 2 != group) {
            group = py >> 2;
            live = smooth_group(group, gbx, gby);
        }
        const uint16_t *p0 = be + py * W;
        if (!live) {
            put_row(buf + (y - by0) * stride - bx0, p0, x0, x1);
            continue;
        }
        for (int bk = ba; bk < bb; bk++) {
            const int gx = gbx[bk], gy = gby[bk];
            const int px = bk * 4;
            if ((gx | gy) == 0) {
                memcpy(&l0[px], &p0[px], 8);
                continue;
            }
            int qx = px + (gx >> REFRACT), qy = py + (gy >> REFRACT);
            qx = qx < 0 ? 0 : (qx > W - 4 ? W - 4 : qx);
            qy = qy < 0 ? 0 : (qy > H - 1 ? H - 1 : qy);
            const uint16_t *q = be + qy * W + qx;
            int a = (gx + gy) >> SHINE;
            if (a == 0) {
                memcpy(&l0[px], q, 8);
                continue;
            }
            a = a > 20 ? 20 : (a < -14 ? -14 : a);
            const uint32_t k = a > 0 ? 32 - a : 32 + a;
            const uint32_t add = a > 0 ? MASK * (uint32_t) a : 0;
            for (int i = 0; i < 4; i++) {
                l0[px + i] = shade(bswap(q[i]), k, add);
            }
        }
        put_row(buf + (y - by0) * stride - bx0, l0, x0, x1);
    }
}

/* Per ogni blocco di 4 px: la cella il cui centro sta a sinistra del centro del blocco e il peso
   della successiva, in 1/256 */
static void bt_init(void)
{
    for (int bk = 0; bk < W / 4; bk++) {
        const int v = (2 * (bk * 4 + 2)) * 128 / G.cs - 128;
        G.bt[bk] = (uint16_t) (v < 0 ? 0 : (((v >> 8) << 8) | (v & 255)));
    }
}

static void HOT_IRAM water_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    (void) ctx;
    if (G.cs == 4) {
        raster_cells(4, buf, stride, bx0, by0, x0, y0, x1, y1);
    } else {
        raster_smooth(buf, stride, bx0, by0, x0, y0, x1, y1);
    }
}
#else
/*
 * Foto vista attraverso l'acqua. Una cella copre 2x2 pixel: pendenza,
 * spostamento e luce si calcolano una volta per cella e servono due righe.
 * Le righe si compongono in buffer larghi quanto la foto, poi si copia la
 * parte richiesta.
 */
static void HOT_IRAM water_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    (void) ctx;
    const int16_t *h = S.buf[S.cur];
    const uint16_t *be = S.ph;
    const uint16_t *le = S.ph_le;
    uint16_t l0[W], l1[W];
    int y = y0;
    while (y < y1) {
        const int py = y - S.oy;
        if (py < 0 || py >= H) {
            y++;
            continue;
        }
        /* due righe insieme quando la cella e' tutta nella striscia */
        const bool pair = !(py & 1) && y + 1 < y1;
        const int16_t *r = h + ((py >> 1) + 1) * ST + 1;
        const uint16_t *p0 = be + py * W, *p1 = p0 + W;
        for (int ci = 0; ci < SW; ci++) {
            const int gx = r[ci - 1] - r[ci + 1];
            const int gy = r[ci - ST] - r[ci + ST];
            const int px = ci * 2;
            if ((gx | gy) == 0) {
                l0[px] = p0[px];
                l0[px + 1] = p0[px + 1];
                if (pair) {
                    l1[px] = p1[px];
                    l1[px + 1] = p1[px + 1];
                }
                continue;
            }
            int qx = px + (gx >> REFRACT), qy = py + (gy >> REFRACT);
            qx = qx < 0 ? 0 : (qx > W - 2 ? W - 2 : qx);
            qy = qy < 0 ? 0 : (qy > H - 2 ? H - 2 : qy);
            /* la luce arriva dall'alto a sinistra: le pendenze rivolte verso di lei brillano */
            int a = (gx + gy) >> SHINE;
            if (a == 0 || !le) {
                const uint16_t *q = be + qy * W + qx;
                l0[px] = q[0];
                l0[px + 1] = q[1];
                if (pair) {
                    l1[px] = q[W];
                    l1[px + 1] = q[W + 1];
                }
                continue;
            }
            a = a > 20 ? 20 : (a < -14 ? -14 : a);
            const uint32_t k = a > 0 ? 32 - a : 32 + a;
            const uint32_t add = a > 0 ? MASK * (uint32_t) a : 0;
            const uint16_t *q = le + qy * W + qx;
            l0[px] = shade(q[0], k, add);
            l0[px + 1] = shade(q[1], k, add);
            if (pair) {
                l1[px] = shade(q[W], k, add);
                l1[px + 1] = shade(q[W + 1], k, add);
            }
        }
        put_row(buf + (y - by0) * stride - bx0, l0, x0, x1);
        if (pair) {
            put_row(buf + (y + 1 - by0) * stride - bx0, l1, x0, x1);
            y += 2;
        } else {
            y++;
        }
    }
}
#endif

/* ---------------------------------------------------------------- app */

static void bufs_free(void)
{
    for (int k = 0; k < 3; k++) {
        heap_caps_free(S.buf[k]);
        S.buf[k] = NULL;
    }
}

/* I tre buffer della superficie, tutti o nessuno: con uno solo mancante l'acqua resterebbe ferma */
static bool bufs_alloc(void)
{
#if NUCLEO_FULL
    for (int k = 0; k < 3; k++) {
        S.buf[k] = heap_caps_malloc(CELLS * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!S.buf[k]) {
            S.buf[k] = heap_caps_malloc(CELLS * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        }
        if (!S.buf[k]) {
            bufs_free();
            return false;
        }
    }
    return true;
#else
    for (size_t t = 0; t < sizeof(CS_TRY); t++) {
        G.cs = CS_TRY[t];
        G.sw = W / G.cs;
        G.sh = H / G.cs;
        G.st = G.sw + 2;
        G.cells = G.st * (G.sh + 2);
        int k = 0;
        while (k < 3 && (S.buf[k] = heap_caps_malloc(CELLS * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT))) {
            k++;
        }
        if (k == 3) {
            bt_init();
            if (t > 0) {
                ESP_LOGI("water", "celle %dx%d: la RAM libera non basta per quelle da 4", G.cs, G.cs);
            }
            return true;
        }
        bufs_free();
    }
    ESP_LOGW("water", "niente RAM per la superficie: la foto resta ferma");
    return false;
#endif
}

static void water_open(void)
{
    if (!J.done) {
        J.done = xSemaphoreCreateBinary();
    }
    if (!S.buf[0] && bufs_alloc()) {
        for (int k = 0; k < 3; k++) {
            memset(S.buf[k], 0, CELLS * sizeof(int16_t));
        }
    }
    S.prev = 0;
    S.cur = 1;
    S.ph = S.ph_ready ? S.ph_be : photo_px;     /* copia in PSRAM se pronta, altrimenti la flash */
    S.row0 = S.row1 = 0;
    S.wy0 = S.wy1 = 0;
    S.ndrops = 0;
    S.first_drop = true;
    S.opened = S.now;
}

static void water_close(void)
{
    sim_sync();
    bufs_free();
}

/*
 * All'avvio, in background: le due copie della foto in PSRAM (ordine del pannello
 * e ordine nativo). Restano per sempre: 220 KB su 8 MB, e l'apertura non le rifa'.
 */
static void water_prepare(void)
{
    uint16_t *be = heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
    uint16_t *le = heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
    if (!be || !le) {
        heap_caps_free(be);
        heap_caps_free(le);
        return;
    }
    memcpy(be, photo_px, W * H * 2);
    for (int i = 0; i < W * H; i++) {
        le[i] = bswap(photo_px[i]);
    }
    S.ph_be = be;
    S.ph_le = le;
    S.ph_ready = true;
}

static void water_frame(float now, float dt)
{
    (void) dt;
    S.now = now;
    if (!S.buf[0] || !S.buf[1] || !S.buf[2]) {
        return;
    }
    /* i passi calcolati dal core 0 durante il frame precedente */
    sim_sync();
    /* una goccia di benvenuto quando la finestra ha finito di aprirsi */
    if (S.first_drop && now - S.opened > 0.45f) {
        S.first_drop = false;
        drop(W / 2, H * 0.42f, 9, 2600);
    }
    for (int k = 0; k < S.ndrops; k++) {
        drop_apply(&S.drops[k]);
    }
    S.ndrops = 0;
    if (S.row0 < S.row1) {
        /* si mostra cur; intanto il core 0 prepara i due passi successivi (~240 px/s) */
        S.version++;
        sim_start();
    }
}

static void water_draw(float ox, float oy)
{
    S.ox = (int) ffloor(ox + 0.5f);
    S.oy = (int) ffloor(oy + 0.5f);
    S.wy0 = S.wy1 = 0;
    /* in dissolvenza la foto si disegna piena e sopra un velo nero: costa meno che miscelarla */
    const float la = gfx_get_layer_alpha();
    gfx_layer_alpha(1);
    gfx_custom(S.ox, S.oy, W, H, photo_raster, NULL, 1);
    if (S.buf[0] && S.row0 < S.row1) {
        /* ogni cella copre due righe; le pendenze leggono anche la riga sopra e sotto */
        S.wy0 = S.oy + (S.row0 - 1) * CS;
        S.wy1 = S.oy + (S.row1 + 1) * CS;
        gfx_custom(S.ox, S.wy0, W, S.wy1 - S.wy0, water_raster, NULL, S.version);
    }
    if (la < 0.999f) {
        gfx_rect(ox, oy, W, H, 0, C_BG, 1 - la);
    }
    gfx_layer_alpha(la);
    if (photo_credit[0]) {
        gfx_text(ox + 12, oy + 22, &font_label, photo_credit, C_TEXT, 0.75f, ALIGN_LEFT, 1.2f);
    }
}

static void water_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    (void) vy;
    const float px = x - S.ox, py = y - S.oy;
    if (phase == 0) {
        drop(px, py, 8, 2200);
        S.lx = px;
        S.ly = py;
    } else if (phase == 1) {
        /* scia: gocce piccole lungo il tratto percorso, una ogni 4 px */
        const float dx = px - S.lx, dy = py - S.ly;
        const float len = fsqrt(dx * dx + dy * dy);
        int n = (int) (len / 4);
        n = n > 8 ? 8 : n;
        for (int k = 1; k <= n; k++) {
            drop(S.lx + dx * k / n, S.ly + dy * k / n, 6, 700);
        }
        if (n > 0) {
            S.lx = px;
            S.ly = py;
        }
    }
}

static const uint8_t ICON_WATER[7] = { 0x1C, 0x22, 0x49, 0x55, 0x49, 0x22, 0x1C };

const app_t app_water = {
    .name = "Water",
    .icon = ICON_WATER,
    .fullscreen = true,
    .prepare = water_prepare,
    .open = water_open,
    .close = water_close,
    .frame = water_frame,
    .draw = water_draw,
    .touch = water_touch,
    .appearance = APPEARANCE_DARK,          /* entitlement: resta scura anche nel tema chiaro */
};
