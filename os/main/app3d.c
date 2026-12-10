/*
 * Nucleo - app 3D: tre demo in tempo reale renderizzate in software
 *
 *  PUNTI  nuvola di 300 punti che si trasforma tra sfera, toro e cubo
 *  SOLIDO sfera geodetica a 80 facce, luce diffusa e speculare, bordo d'accento
 *  ONDE   superficie di 15x15 punti con onde che partono dal tocco
 *
 * Trascinando si ruota (con inerzia), un lancio orizzontale cambia demo.
 */
#include <math.h>
#include "esp_heap_caps.h"
#include <string.h>
#include "fastmath.h"
#include "motion.h"
#include "apps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lcd.h"
#include "nk.h"
#include "runloop.h"
#include "esp_log.h"

#define W LCD_W
#define H LCD_H
#define CX (W / 2.0f)
#define CY 168.0f
#define FOCAL 250.0f
#define CAM_DIST 3.4f
#define NPAGES 3

static const char *TITLES[NPAGES] = { "PUNTI", "SOLIDO", "ONDE" };

static struct {
    float now;
    spring_t page;          /* pagina visibile, animata */
    int target_page;
    float rx, ry;           /* rotazione */
    float vx, vy;           /* velocita' angolare (rad/s) */
    bool dragging;
    float lx, ly;
    spring_t pulse;         /* tocco sul solido */
    /* punti */
    int shape_from, shape_to;
    spring_t morph;
    /* onde */
    struct {
        float x, z, t;
    } rip[6];
    int nrip;
} S;

/* ---------------------------------------------------------------- geometria */

#define NP 300
/* Sfera geodetica: icosaedro suddiviso una volta (42 vertici, 80 facce) */
#define GV_MAX 42
#define GF_MAX 80
/*
 * La geometria (14 KB) esiste solo con l'app aperta: si costruisce all'apertura e si libera alla
 * chiusura (fissa nel firmware toglieva 14 KB a tutte le altre app). Sta in quattro pezzi da 3,6 KB al
 * massimo: con la musica che suona la RAM libera c'e' ma e' divisa, e un blocco da 14 KB non si trova.
 */
typedef struct {
    uint16_t order[NP];
    float depth[NP];
    float gv[GV_MAX][3];
    uint8_t gf[GF_MAX][3];
    int16_t gadj[GF_MAX][3];            /* faccia vicina su ogni lato */
} geo_t;
static geo_t *G;
static float (*s_shp[3])[3];            /* le tre forme, NP punti l'una */
#define s_shapes s_shp
#define s_order (G->order)
#define s_depth (G->depth)
#define s_gv (G->gv)
#define s_gf (G->gf)
#define s_gadj (G->gadj)

static void build_shapes(void)
{
    /* sfera di Fibonacci */
    const float ga = 2.39996323f;
    for (int i = 0; i < NP; i++) {
        const float y = 1 - 2 * (i + 0.5f) / NP, r = fsqrt(1 - y * y), th = ga * i;
        s_shapes[0][i][0] = fcos(th) * r;
        s_shapes[0][i][1] = y;
        s_shapes[0][i][2] = fsin(th) * r;
    }
    /* toro 20 x 15 */
    for (int i = 0; i < NP; i++) {
        const float u = (i % 20) * 6.2831853f / 20, v = (i / 20) * 6.2831853f / 15;
        const float R = 0.72f, r = 0.32f;
        s_shapes[1][i][0] = (R + r * fcos(v)) * fcos(u);
        s_shapes[1][i][1] = r * fsin(v);
        s_shapes[1][i][2] = (R + r * fcos(v)) * fsin(u);
    }
    /* cubo: 50 punti per faccia su una griglia leggermente sfalsata */
    for (int i = 0; i < NP; i++) {
        const int face = i / 50, k = i % 50;
        const float a = ((k % 7) + 0.5f) / 7 * 2 - 1, b = ((k / 7) + 0.5f) / 7.2f * 2 - 1;
        float p[3];
        const float s = 0.78f;
        switch (face) {
        case 0: p[0] = s; p[1] = a * s; p[2] = b * s; break;
        case 1: p[0] = -s; p[1] = a * s; p[2] = b * s; break;
        case 2: p[0] = a * s; p[1] = s; p[2] = b * s; break;
        case 3: p[0] = a * s; p[1] = -s; p[2] = b * s; break;
        case 4: p[0] = a * s; p[1] = b * s; p[2] = s; break;
        default: p[0] = a * s; p[1] = b * s; p[2] = -s; break;
        }
        memcpy(s_shapes[2][i], p, sizeof(p));
    }
    for (int i = 0; i < NP; i++) {
        s_order[i] = i;
    }
}

static int s_nv, s_nf;

static int geo_vertex(float x, float y, float z)
{
    const float n = 1.0f / fsqrt(x * x + y * y + z * z);
    x *= n;
    y *= n;
    z *= n;
    for (int i = 0; i < s_nv; i++) {
        const float dx = s_gv[i][0] - x, dy = s_gv[i][1] - y, dz = s_gv[i][2] - z;
        if (dx * dx + dy * dy + dz * dz < 1e-6f) {
            return i;
        }
    }
    s_gv[s_nv][0] = x;
    s_gv[s_nv][1] = y;
    s_gv[s_nv][2] = z;
    return s_nv++;
}

static void build_geodesic(void)
{
    static const uint8_t ifc[20][3] = {
        { 0, 11, 5 }, { 0, 5, 1 }, { 0, 1, 7 }, { 0, 7, 10 }, { 0, 10, 11 }, { 1, 5, 9 }, { 5, 11, 4 },
        { 11, 10, 2 }, { 10, 7, 6 }, { 7, 1, 8 }, { 3, 9, 4 }, { 3, 4, 2 }, { 3, 2, 6 }, { 3, 6, 8 },
        { 3, 8, 9 }, { 4, 9, 5 }, { 2, 4, 11 }, { 6, 2, 10 }, { 8, 6, 7 }, { 9, 8, 1 },
    };
    /* vertici dell'icosaedro: (+-1, +-t, 0) e permutazioni cicliche, t = sezione aurea */
    static const float canon[12][3] = {
        { -1, 1.618034f, 0 }, { 1, 1.618034f, 0 }, { -1, -1.618034f, 0 }, { 1, -1.618034f, 0 },
        { 0, -1, 1.618034f }, { 0, 1, 1.618034f }, { 0, -1, -1.618034f }, { 0, 1, -1.618034f },
        { 1.618034f, 0, -1 }, { 1.618034f, 0, 1 }, { -1.618034f, 0, -1 }, { -1.618034f, 0, 1 },
    };
    s_nv = s_nf = 0;
    for (int f = 0; f < 20; f++) {
        int v[3], m[3];
        for (int k = 0; k < 3; k++) {
            const float *p = canon[ifc[f][k]];
            v[k] = geo_vertex(p[0], p[1], p[2]);
        }
        for (int k = 0; k < 3; k++) {
            const float *a = s_gv[v[k]], *b = s_gv[v[(k + 1) % 3]];
            m[k] = geo_vertex(a[0] + b[0], a[1] + b[1], a[2] + b[2]);
        }
        const int tri[4][3] = { { v[0], m[0], m[2] }, { v[1], m[1], m[0] }, { v[2], m[2], m[1] }, { m[0], m[1], m[2] } };
        for (int q = 0; q < 4; q++) {
            for (int k = 0; k < 3; k++) {
                s_gf[s_nf][k] = (uint8_t) tri[q][k];
            }
            s_nf++;
        }
    }
    /* Adiacenza: la faccia che condivide ogni lato */
    for (int f = 0; f < s_nf; f++) {
        for (int e = 0; e < 3; e++) {
            const int a = s_gf[f][e], b = s_gf[f][(e + 1) % 3];
            s_gadj[f][e] = -1;
            for (int g = 0; g < s_nf && s_gadj[f][e] < 0; g++) {
                if (g == f) {
                    continue;
                }
                for (int k = 0; k < 3; k++) {
                    if (s_gf[g][k] == b && s_gf[g][(k + 1) % 3] == a) {
                        s_gadj[f][e] = g;
                    }
                }
            }
        }
    }
}

/* ---------------------------------------------------------------- trasformazioni */

typedef struct {
    float m[3][3];
} mat3_t;

static mat3_t rot_xy(float rx, float ry)
{
    const float cx = fcos(rx), sx = fsin(rx), cy = fcos(ry), sy = fsin(ry);
    /* R = Rx * Ry */
    mat3_t r = { { { cy, 0, sy }, { sx * sy, cx, -sx * cy }, { -cx * sy, sx, cx * cy } } };
    return r;
}

static inline void xf(const mat3_t *r, const float p[3], float o[3])
{
    o[0] = r->m[0][0] * p[0] + r->m[0][1] * p[1] + r->m[0][2] * p[2];
    o[1] = r->m[1][0] * p[0] + r->m[1][1] * p[1] + r->m[1][2] * p[2];
    o[2] = r->m[2][0] * p[0] + r->m[2][1] * p[1] + r->m[2][2] * p[2];
}

/* Proiezione prospettica; z positivo verso chi guarda. Restituisce la scala */
static inline float project(const float p[3], float ox, float oy, float *sx, float *sy)
{
    const float s = FOCAL / (CAM_DIST - p[2]);
    *sx = ox + CX + p[0] * s;
    *sy = oy + CY - p[1] * s;
    return s;
}

/* ---------------------------------------------------------------- demo */

static float ease_io(float x)
{
    x = clampf(x, 0, 1);
    return x * x * (3 - 2 * x);
}

static void draw_points(float ox, float oy)
{
    const mat3_t r = rot_xy(S.rx, S.ry);
    const float m = S.morph.x;
    const float (*A)[3] = s_shapes[S.shape_from], (*B)[3] = s_shapes[S.shape_to];
    float sx[NP], sy[NP];
    uint8_t eq[NP];
    for (int i = 0; i < NP; i++) {
        /* ogni punto parte con un piccolo ritardo: la forma si ricompone a onda */
        const float k = ease_io(m * 1.6f - (float) i / NP * 0.6f);
        const float p[3] = { lerpf(A[i][0], B[i][0], k), lerpf(A[i][1], B[i][1], k), lerpf(A[i][2], B[i][2], k) };
        float q[3];
        xf(&r, p, q);
        project(q, ox, oy, &sx[i], &sy[i]);
        s_depth[i] = q[2];
        eq[i] = p[1] > -0.07f && p[1] < 0.07f;
    }
    /* dal lontano al vicino: insertion sort, l'ordine del frame prima e' quasi giusto */
    for (int i = 1; i < NP; i++) {
        const uint16_t v = s_order[i];
        int j = i - 1;
        while (j >= 0 && s_depth[s_order[j]] > s_depth[v]) {
            s_order[j + 1] = s_order[j];
            j--;
        }
        s_order[j + 1] = v;
    }
    const uint16_t acc = ui_accent();
    for (int n = 0; n < NP; n++) {
        const int i = s_order[n];
        const float near = clampf((s_depth[i] + 1.0f) * 0.5f, 0, 1);
        const uint16_t col = eq[i] ? acc : gfx_mix(C_TEXT3, C_TEXT, 0.25f + 0.75f * near);
        gfx_dot(sx[i], sy[i], 1.6f + 2.6f * near, col, 0.35f + 0.65f * near);
    }
}

static void draw_solid(float ox, float oy)
{
    const float pulse = S.pulse.x;
    const mat3_t r = rot_xy(S.rx, S.ry);
    float tv[GV_MAX][3], px[GV_MAX], py[GV_MAX];
    for (int i = 0; i < s_nv; i++) {
        float p[3] = { s_gv[i][0] * 0.88f * pulse, s_gv[i][1] * 0.88f * pulse, s_gv[i][2] * 0.88f * pulse };
        xf(&r, p, tv[i]);
        project(tv[i], ox, oy, &px[i], &py[i]);
    }
    /* ombra morbida sotto l'oggetto */
    for (int k = 0; k < 3; k++) {
        const float w = 120 - k * 26, h = 14 - k * 3;
        gfx_rect(ox + CX - w / 2, oy + 268 - h / 2, w, h, h / 2, HEX(0x1A1A1A), 0.5f + k * 0.2f);
    }
    /* facce visibili ordinate dalla piu' lontana */
    int vis[GF_MAX], nvis = 0;
    float fz[GF_MAX];
    bool front[GF_MAX];
    for (int f = 0; f < s_nf; f++) {
        const float *a = tv[s_gf[f][0]], *b = tv[s_gf[f][1]], *c = tv[s_gf[f][2]];
        const float area = (px[s_gf[f][1]] - px[s_gf[f][0]]) * (py[s_gf[f][2]] - py[s_gf[f][0]]) -
                           (px[s_gf[f][2]] - px[s_gf[f][0]]) * (py[s_gf[f][1]] - py[s_gf[f][0]]);
        front[f] = area < 0;
        if (front[f]) {
            fz[f] = a[2] + b[2] + c[2];
            vis[nvis++] = f;
        }
    }
    for (int i = 1; i < nvis; i++) {
        const int v = vis[i];
        int j = i - 1;
        while (j >= 0 && fz[vis[j]] > fz[v]) {
            vis[j + 1] = vis[j];
            j--;
        }
        vis[j + 1] = v;
    }
    const uint16_t acc = ui_accent();
    /* luce dall'alto a sinistra, verso chi guarda */
    const float L[3] = { -0.45f, 0.62f, 0.64f };
    for (int n = 0; n < nvis; n++) {
        const int f = vis[n];
        const float *a = tv[s_gf[f][0]], *b = tv[s_gf[f][1]], *c = tv[s_gf[f][2]];
        float nx = (a[0] + b[0] + c[0]), ny = (a[1] + b[1] + c[1]), nz = (a[2] + b[2] + c[2]);
        const float inv = 1.0f / fsqrt(nx * nx + ny * ny + nz * nz);
        nx *= inv;
        ny *= inv;
        nz *= inv;
        const float diff = fmaxf_(0, nx * L[0] + ny * L[1] + nz * L[2]);
        /* speculare di Blinn-Phong con l'osservatore lungo +z */
        float hx = L[0], hy = L[1], hz = L[2] + 1;
        const float hn = 1.0f / fsqrt(hx * hx + hy * hy + hz * hz);
        float sp = fmaxf_(0, (nx * hx + ny * hy + nz * hz) * hn);
        sp = sp * sp;
        sp = sp * sp;
        sp = sp * sp;
        sp = sp * sp;     /* ^16 */
        const float rim = (1 - nz) * (1 - nz);
        const float lum = 0.10f + 0.62f * diff + 0.55f * sp;
        const uint8_t g = (uint8_t) clampf(lum * 255, 0, 255);
        uint16_t col = RGB(g, g, g);
        col = gfx_mix(col, acc, clampf(rim * 0.85f, 0, 0.85f));
        /* antialiasing solo sui lati di contorno (vicino nascosto) */
        uint8_t aa = 0;
        for (int e = 0; e < 3; e++) {
            const int g2 = s_gadj[f][e];
            if (g2 < 0 || !front[g2]) {
                aa |= 1 << e;
            }
        }
        gfx_tri(px[s_gf[f][0]], py[s_gf[f][0]], px[s_gf[f][1]], py[s_gf[f][1]], px[s_gf[f][2]], py[s_gf[f][2]],
                col, 1, aa);
    }
}

#define WG 15

static void draw_waves(float ox, float oy)
{
    /* vista inclinata dall'alto, ruota con il dito attorno all'asse verticale */
    const mat3_t r = rot_xy(0.62f + S.rx * 0.3f, S.ry);
    const uint16_t acc = ui_accent();
    float amp[6], front[6];
    for (int k = 0; k < S.nrip; k++) {
        const float age = S.now - S.rip[k].t;
        front[k] = age * 1.3f;
        amp[k] = 0.22f * fexp(-age * 0.9f);
    }
    float px[WG * WG], py[WG * WG], pz[WG * WG], hh[WG * WG];
    for (int j = 0; j < WG; j++) {
        for (int i = 0; i < WG; i++) {
            const float x = (i - (WG - 1) * 0.5f) / ((WG - 1) * 0.5f) * 0.95f;
            const float z = (j - (WG - 1) * 0.5f) / ((WG - 1) * 0.5f) * 0.95f;
            const float d = fsqrt(x * x + z * z);
            float h = 0.07f * fsin(d * 4.0f - S.now * 2.4f);
            for (int k = 0; k < S.nrip; k++) {
                const float dx = x - S.rip[k].x, dz = z - S.rip[k].z;
                const float g = (fsqrt(dx * dx + dz * dz) - front[k]) * 5.0f;
                if (g > -3 && g < 3) {
                    h += amp[k] * fexp(-g * g) * fcos(g * 1.6f);
                }
            }
            float p[3] = { x, h, z }, q[3];
            xf(&r, p, q);
            const int n = j * WG + i;
            project(q, ox, oy, &px[n], &py[n]);
            pz[n] = q[2];
            hh[n] = h;
        }
    }
    /* righe lontane prima: con questa vista basta l'ordine della griglia ribaltato se serve */
    const bool flip = fcos(S.ry) < 0;
    for (int jj = 0; jj < WG; jj++) {
        const int j = flip ? jj : WG - 1 - jj;
        for (int i = 0; i < WG; i++) {
            const int n = j * WG + i;
            const float near = clampf((pz[n] + 1.1f) / 2.2f, 0, 1);
            const float crest = clampf(hh[n] * 6.0f, 0, 1);
            const uint16_t col = gfx_mix(gfx_mix(C_TEXT3, C_TEXT, 0.3f + 0.7f * near), acc, crest);
            gfx_dot(px[n], py[n], 1.4f + 3.0f * near + 2.0f * crest, col, 0.4f + 0.6f * near);
        }
    }
}

/* ---------------------------------------------------------------- app */

static volatile bool s_built;
static volatile bool s_building;
static bool s_open;

/* In background all'avvio: le forme e la sfera geodetica (con le adiacenze) */
static void a3d_build(void)
{
    build_shapes();
    build_geodesic();
    /* primo ordinamento per profondita' con la rotazione iniziale: nei frame poi l'ordine
     * e' gia' quasi giusto e l'insertion sort costa pochissimo */
    const mat3_t r = rot_xy(0.35f, 0.6f);
    for (int i = 0; i < NP; i++) {
        float q[3];
        xf(&r, s_shapes[0][i], q);
        s_depth[i] = q[2];
    }
    for (int i = 1; i < NP; i++) {
        const uint16_t v = s_order[i];
        int j = i - 1;
        while (j >= 0 && s_depth[s_order[j]] > s_depth[v]) {
            s_order[j + 1] = s_order[j];
            j--;
        }
        s_order[j + 1] = v;
    }
    s_built = true;
}

static void a3d_prepare(void)
{
}

static void geo_free(void)
{
    for (int k = 0; k < 3; k++) {
        heap_caps_free(s_shp[k]);
        s_shp[k] = NULL;
    }
    heap_caps_free(G);
    G = NULL;
    s_built = false;
}

static bool geo_alloc(void)
{
    G = heap_caps_malloc(sizeof(geo_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    for (int k = 0; k < 3; k++) {
        s_shp[k] = heap_caps_malloc(NP * sizeof(s_shp[k][0]), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    }
    if (!G || !s_shp[0] || !s_shp[1] || !s_shp[2]) {
        geo_free();
        return false;
    }
    return true;
}

/* la geometria si costruisce su un lavoratore del sistema mentre la finestra si apre: nessun frame
   lungo; il lavoro chiude da solo (s_built, poi s_building), senza callback che possano perdersi */
static void build_job(void *data)
{
    (void) data;
    a3d_build();
    s_building = false;
}

static void a3d_open(void)
{
    s_open = true;
    if (!G && !s_building) {
        if (!geo_alloc()) {
            /* niente RAM: la shell lo vede (a3d_ready), libera memoria e richiama questa */
            ESP_LOGW("3d", "geometria: niente RAM (blocco %u B)",
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));
        } else {
            s_building = true;
            if (!rl_async(QOS_UTILITY, build_job, NULL, 0)) {
                build_job(NULL);        /* coda piena: subito, qui */
            }
        }
    }
    spring_init(&S.page, 0, 0.42f, 0.88f);
    S.target_page = 0;
    S.rx = 0.35f;
    S.ry = 0.6f;
    S.vx = 0;
    S.vy = 0.6f;
    S.dragging = false;
    spring_init(&S.pulse, 1, 0.45f, 0.45f);
    spring_init(&S.morph, 1, 0.9f, 1.0f);
    S.shape_from = S.shape_to = 0;
    S.nrip = 0;
}

static void free_geo(void *ctx)
{
    (void) ctx;
    if (!s_open && G && !s_building) {
        geo_free();
    }
}

static bool a3d_ready(void)
{
    return G != NULL;
}

static void a3d_close(void)
{
    /* la chiusura anima ancora la finestra per qualche frame: la geometria si libera dopo */
    s_open = false;
    NFMainThread.dispatchAfter(800, free_geo, NULL);
}

static void a3d_frame(float now, float dt)
{
    S.now = now;
    if (!G || !s_built) {
        return;
    }
    spring_step(&S.page, dt);
    spring_step(&S.pulse, dt);
    spring_step(&S.morph, dt);
    if (!S.dragging) {
        /* inerzia che si spegne verso una rotazione lenta e costante */
        const float k = fexp(-dt * 1.8f);
        S.vy = 0.5f + (S.vy - 0.5f) * k;
        S.vx = S.vx * k;
        S.ry += S.vy * dt;
        S.rx += S.vx * dt;
    }
    S.rx = clampf(S.rx, -1.3f, 1.3f);
    while (S.nrip && now - S.rip[0].t > 4) {
        memmove(&S.rip[0], &S.rip[1], (S.nrip - 1) * sizeof(S.rip[0]));
        S.nrip--;
    }
}

static void a3d_draw(float ox, float oy)
{
    if (!G || !s_built) {
        return;                         /* niente RAM per la geometria */
    }
    const float pg = S.page.x;
    for (int p = 0; p < NPAGES; p++) {
        const float off = (p - pg) * W;
        if (off <= -W || off >= W) {
            continue;
        }
        const float x = ox + off;
        gfx_dottext(x + W / 2, oy + 34, 2.6f, 2.0f, TITLES[p], C_TEXT2, 1, 0, ALIGN_CENTER, 1);
        switch (p) {
        case 0: draw_points(x, oy); break;
        case 1: draw_solid(x, oy); break;
        default: draw_waves(x, oy); break;
        }
    }
    /* indicatore di pagina: la pillola segue la pagina con la molla */
    for (int p = 0; p < NPAGES; p++) {
        const float k = clampf(1 - fabsf(pg - p), 0, 1);
        const float w = 6 + 12 * k;
        const float x = ox + W / 2 - 22 + p * 22;
        gfx_rect(x - w / 2, oy + 292, w, 6, 3, gfx_mix(C_TEXT3, ui_accent(), k), 1);
    }
}

static void a3d_touch(int phase, float x, float y, float vx, float vy)
{
    if (phase == 0) {
        S.dragging = true;
        S.lx = x;
        S.ly = y;
        S.vx = S.vy = 0;
        return;
    }
    if (phase == 1) {
        S.ry += (x - S.lx) * 0.012f;
        S.rx += (y - S.ly) * 0.012f;
        S.lx = x;
        S.ly = y;
        return;
    }
    S.dragging = false;
    if (phase == 3 && fabsf(vx) > 700 && fabsf(vx) > 2 * fabsf(vy)) {
        /* lancio orizzontale: pagina successiva o precedente */
        S.target_page = (int) clampf(S.target_page + (vx < 0 ? 1 : -1), 0, NPAGES - 1);
        S.page.v = -vx / W * 0.4f;
        spring_to(&S.page, S.target_page);
        S.vy = 0.5f;
        return;
    }
    if (phase == 3) {
        S.vy = vx * 0.012f;
        S.vx = vy * 0.012f;
        return;
    }
    /* tocco breve */
    switch (S.target_page) {
    case 0:
        S.shape_from = S.shape_to;
        S.shape_to = (S.shape_to + 1) % 3;
        spring_set(&S.morph, 0);
        spring_to(&S.morph, 1);
        break;
    case 1:
        S.pulse.v = 3.5f;
        break;
    default:
        if (S.nrip == 6) {
            memmove(&S.rip[0], &S.rip[1], 5 * sizeof(S.rip[0]));
            S.nrip--;
        }
        /* il tocco sullo schermo diventa un punto approssimato sul piano */
        S.rip[S.nrip].x = (x - CX) / 60.0f;
        S.rip[S.nrip].z = (y - CY) / 45.0f;
        S.rip[S.nrip].t = S.now;
        S.nrip++;
        break;
    }
}

static const uint8_t ICON_3D[7] = { 0x0F, 0x13, 0x7D, 0x45, 0x46, 0x7C, 0x00 };

const app_t app_3d = {
    .name = "3D",
    .icon = ICON_3D,
    .fullscreen = true,
    .prepare = a3d_prepare,
    .ready = a3d_ready,
    .open = a3d_open,
    .close = a3d_close,
    .frame = a3d_frame,
    .draw = a3d_draw,
    .touch = a3d_touch,
    .appearance = APPEARANCE_DARK,          /* entitlement: resta scura anche nel tema chiaro */
};
