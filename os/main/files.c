/*
 * Nucleo - File
 *
 * Esplora la microSD: cartelle prima, poi i file, in ordine alfabetico. Un tocco su una
 * cartella ci entra (il pulsante in alto torna su), su un brano, un video o una foto lo apre
 * nell'app giusta. Gli altri file mostrano solo nome, misura e data.
 *
 * Leggere una cartella puo' costare decine di millisecondi: lo fa la coda utility e il
 * risultato arriva alla UI gia' ordinato, intero, con un messaggio sulla coda main.
 */
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include "esp_heap_caps.h"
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
#define ROW_Y0 48.0f
#define ROW_H 44.0f
#define ROW_GAP 4.0f
#if NUCLEO_FULL
#define MAX_ENTRIES 400
#else
#define MAX_ENTRIES 128         /* senza PSRAM: fino a 14 KB di RAM interna, solo se la cartella e' cosi' grande */
#endif
#define FIRST_ENTRIES 16        /* la lista parte da qui e raddoppia quando serve */
#define PATH_MAX_LEN 200

typedef struct {
    char name[96];
    bool dir;
    uint32_t size;
    uint32_t mtime;
} entry_t;

enum { ERR_NONE, ERR_READ, ERR_MEMORY };

typedef struct {
    char path[PATH_MAX_LEN];
    entry_t *e;
    int n;
    int error;
    uint32_t seq;
} listing_t;

enum { G_NONE, G_ROW, G_SCROLL, G_BACK, G_EJECT, G_MOUNT };
enum { K_DIR, K_MUSIC, K_VIDEO, K_PHOTO, K_OTHER };

static struct {
    char path[PATH_MAX_LEN];        /* relativo alla scheda: "" e' la radice */
    entry_t *e;
    int n;
    bool loading;
    int error;                      /* ERR_*: non si riprova da soli, solo riaprendo o cambiando cartella */
    bool keep_path;                 /* alla riapertura si torna nella cartella di prima */
    char play[PATH_MAX_LEN + 110];  /* brano da far partire alla chiusura, quando la lista e' liberata */
    uint32_t seq;                   /* richiesta in corso: le risposte vecchie si buttano */
    float scroll_stack[8];
    int depth;
    scroller_t list;
    int g, row;
    float x0, y0;
    spring_t row_s, back_s, enter;
    float back_w;
    int info;                       /* riga con i dettagli aperti, -1 nessuna */
    spring_t info_s;
    uint32_t lib_ver;
    float now;
    sd_state_t sd;                  /* lo stato della scheda al frame prima */
    spring_t eject_s;
} F = { .info = -1 };

/* espelli: triangolo sopra una barra */
static const uint8_t ICON_EJECT[7] = { 0x00, 0x08, 0x1C, 0x3E, 0x7F, 0x00, 0x7F };
#define EJECT_X (W - M - 18)        /* centro del tasto nell'intestazione, alla radice */

static const uint8_t ICON_DIR[7]   = { 0x00, 0x70, 0x7F, 0x41, 0x41, 0x41, 0x7F };
static const uint8_t ICON_NOTE[7]  = { 0x0F, 0x09, 0x09, 0x09, 0x3B, 0x7B, 0x30 };
static const uint8_t ICON_FILM[7]  = { 0x7F, 0x55, 0x7F, 0x41, 0x7F, 0x55, 0x7F };
static const uint8_t ICON_PIC[7]   = { 0x7F, 0x41, 0x45, 0x41, 0x51, 0x6B, 0x7F };
static const uint8_t ICON_DOC[7]   = { 0x7C, 0x46, 0x47, 0x41, 0x5D, 0x41, 0x7F };

static int kind_of(const entry_t *e)
{
    if (e->dir) {
        return K_DIR;
    }
    const char *dot = strrchr(e->name, '.');
    if (!dot) {
        return K_OTHER;
    }
    if (!strcasecmp(dot, ".mp3")) {
        return K_MUSIC;
    }
    if (!strcasecmp(dot, ".mp4")) {
        return K_VIDEO;
    }
    if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) {
        return K_PHOTO;
    }
    return K_OTHER;
}

static void fmt_size(char *b, size_t n, uint32_t s)
{
    if (s < 1024) {
        snprintf(b, n, "%u B", (unsigned) s);
    } else if (s < 1024 * 1024) {
        snprintf(b, n, "%.1f KB", s / 1024.0);
    } else {
        snprintf(b, n, "%.1f MB", s / (1024.0 * 1024.0));
    }
}

/* ---------------------------------------------------------------- lettura in sottofondo */

static int cmp_entry(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) {
        return x->dir ? -1 : 1;
    }
    return strcasecmp(x->name, y->name);
}

static void apply_listing(void *data)
{
    listing_t *l = *(listing_t **) data;
    if (l->seq == F.seq) {
        heap_caps_free(F.e);
        F.e = l->e;
        F.n = l->n;
        F.error = l->error;
        F.loading = false;
        F.list.max = 0;
    } else {
        heap_caps_free(l->e);
    }
    free(l);
}

static void list_job(void *data)
{
    listing_t *l = *(listing_t **) data;
    char full[PATH_MAX_LEN + 8];
    snprintf(full, sizeof(full), "%s%s", SD_ROOT, l->path);
    DIR *d = opendir(full[0] ? full : "/");
    if (!d) {
        l->error = ERR_READ;
    } else {
        struct dirent *de;
        int cap = 0;
        while ((de = readdir(d)) && l->n < MAX_ENTRIES) {
            /* niente file nascosti ne' cartelle di sistema */
            if (de->d_name[0] == '.' || !strcmp(de->d_name, "System Volume Information")) {
                continue;
            }
            if (l->n == cap) {
                /* la lista cresce con la cartella: senza PSRAM, con un brano che suona, restano
                   pochi KB e nessun blocco da 14 KB */
                const int nc = cap ? (2 * cap < MAX_ENTRIES ? 2 * cap : MAX_ENTRIES) : FIRST_ENTRIES;
                entry_t *ne = heap_caps_realloc_prefer(l->e, nc * sizeof(entry_t), 2, MALLOC_CAP_SPIRAM,
                                                       MALLOC_CAP_8BIT);
                if (!ne) {
                    l->error = ERR_MEMORY;
                    break;
                }
                l->e = ne;
                cap = nc;
            }
            entry_t *e = &l->e[l->n];
            snprintf(e->name, sizeof(e->name), "%.95s", de->d_name);
            e->dir = de->d_type == DT_DIR;
            e->size = e->mtime = 0;
            char fp[PATH_MAX_LEN + 380];
            snprintf(fp, sizeof(fp), "%.207s/%.255s", full, de->d_name);
            struct stat st;
            if (stat(fp, &st) == 0) {
                e->size = (uint32_t) st.st_size;
                e->mtime = (uint32_t) st.st_mtime;
                e->dir = S_ISDIR(st.st_mode);
            }
            l->n++;
        }
        closedir(d);
        if (l->error) {
            heap_caps_free(l->e);
            l->e = NULL;
            l->n = 0;
        } else if (l->n) {
            qsort(l->e, l->n, sizeof(entry_t), cmp_entry);
        }
    }
    if (!rl_main_async(apply_listing, &l, sizeof(l))) {
        heap_caps_free(l->e);
        free(l);
    }
}

static void load(void)
{
    listing_t *l = calloc(1, sizeof(*l));
    if (!l) {
        return;
    }
    snprintf(l->path, sizeof(l->path), "%s", F.path);
    l->seq = ++F.seq;
    F.loading = true;
    F.info = -1;
    if (!rl_async(QOS_UTILITY, list_job, &l, sizeof(l))) {
        free(l);
        F.loading = false;
        F.error = ERR_READ;
    }
}

static void enter_dir(const char *name)
{
    const size_t len = strlen(F.path);
    if (len + strlen(name) + 2 >= sizeof(F.path)) {
        return;
    }
    if (F.depth < 8) {
        F.scroll_stack[F.depth] = F.list.pos;
    }
    F.depth++;
    snprintf(F.path + len, sizeof(F.path) - len, "/%s", name);
    scroller_init(&F.list, 0, 0);
    spring_set(&F.enter, 0.4f);
    spring_to(&F.enter, 0);
    load();
}

static void go_up(void)
{
    char *slash = strrchr(F.path, '/');
    if (!slash) {
        return;
    }
    *slash = 0;
    F.depth = F.depth > 0 ? F.depth - 1 : 0;
    scroller_init(&F.list, 0, 0);
    if (F.depth < 8) {
        F.list.pos = F.scroll_stack[F.depth];
    }
    spring_set(&F.enter, -0.4f);
    spring_to(&F.enter, 0);
    load();
}

/* ---------------------------------------------------------------- disegno */

static float list_max(void)
{
    const float content = ROW_Y0 + F.n * (ROW_H + ROW_GAP) + (F.info >= 0 ? 40 : 0) + 16;
    return content > H ? content - H : 0;
}

static float row_y(int i)
{
    float y = ROW_Y0 + i * (ROW_H + ROW_GAP);
    if (F.info >= 0 && i > F.info) {
        y += 40 * F.info_s.x;
    }
    return y;
}

static void files_draw(float ox, float oy)
{
    const uint16_t acc = ui_accent();
    const char *leaf = strrchr(F.path, '/');
    if (F.depth > 0 && leaf) {
        char up[24];
        const char *parent_end = leaf;
        const char *parent = F.path;
        for (const char *p = F.path; p < parent_end; p++) {
            if (*p == '/') {
                parent = p + 1;
            }
        }
        if (parent >= parent_end) {
            snprintf(up, sizeof(up), "SD");
        } else {
            snprintf(up, sizeof(up), "%.*s", (int) (parent_end - parent) > 14 ? 14 : (int) (parent_end - parent),
                     parent);
        }
        for (char *c = up; *c; c++) {
            *c = (char) (*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
        }
        F.back_w = ui_draw_back(ox + M, oy + 12, up, F.back_s.x, 1);
    } else {
        gfx_dottext(ox + M + 4, oy + 16, 2.4f, 1.9f, "FILES", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
    }

    const sd_state_t sd = storage_state();
    const bool root_ready = F.depth == 0 && sd == SD_READY;
    if (root_ready) {
        /* espelli: prima di togliere la scheda */
        const float s = F.eject_s.x;
        gfx_dot(ox + EJECT_X, oy + 20, 26 * s, C_TILE, 1);
        gfx_doticon(ox + EJECT_X - 6.0f * s, oy + 20 - 6.0f * s, 2.0f * s, 1.7f * s, ICON_EJECT, C_TEXT, 1);
    }
    const char *big = NULL, *small = NULL, *hint = NULL;
    if (sd == SD_ABSENT) {
        big = "NO CARD";
        small = "Insert a microSD card";
    } else if (sd == SD_EJECTING) {
        big = "EJECTING";
        small = "";
    } else if (sd == SD_EJECTED) {
        big = "EJECTED";
        small = "Safe to remove the card";
        hint = "Tap to use it again";
    } else if (sd == SD_PENDING || (F.loading && !F.e)) {
        big = "READING";
        small = "";
    } else if (F.error) {
        big = "ERROR";
        small = F.error == ERR_MEMORY ? "Not enough free memory" : "Cannot read this folder";
    } else if (!F.n) {
        big = "EMPTY";
        small = F.depth ? "This folder is empty" : "The card is empty";
    }
    if (big) {
        gfx_dottext(ox + W / 2, oy + 130, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
        gfx_text(ox + W / 2, oy + 172, &font_label, small, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
        if (hint) {
            gfx_text(ox + W / 2, oy + 192, &font_label, hint, ui_accent(), 1, ALIGN_CENTER, 0.6f);
        }
        return;
    }
    if (storage_eject_refused()) {
        /* l'espulsione non e' andata: si dice perche' al posto del numero di file */
        gfx_text(ox + (root_ready ? EJECT_X - 18 : W - M - 4), oy + 24, &font_label, "SWAP IN USE", C_TEXT2, 1,
                 ALIGN_RIGHT, 0.6f);
    } else {
        char cnt[8];
        snprintf(cnt, sizeof(cnt), "%d", F.n);
        gfx_dottext(ox + (root_ready ? EJECT_X - 18 : W - M - 4), oy + 16, 2.4f, 1.9f, cnt, C_TEXT3, 1, 0,
                    ALIGN_RIGHT, 1);
    }

    const float shift = F.enter.x * W;          /* la lista nuova entra di lato */
    const float la = gfx_get_layer_alpha();
    gfx_layer_alpha(la * (1 - fabsf(F.enter.x) * 1.5f > 0 ? 1 - fabsf(F.enter.x) * 1.5f : 0));
    gfx_clip(ox, oy + 40, ox + W, oy + H);
    for (int i = 0; i < F.n; i++) {
        const float y = oy + row_y(i) - F.list.pos;
        if (y > oy + H || y + ROW_H + 40 < oy + 36) {
            continue;
        }
        const entry_t *e = &F.e[i];
        const int k = kind_of(e);
        const float sc = i == F.row && F.g == G_ROW ? F.row_s.x : 1;
        const float rw = (W - 2 * M) * sc, rh = ROW_H * sc;
        const float rx = ox + shift + W / 2 - rw / 2;
        gfx_rect(rx, y + ROW_H / 2 - rh / 2, rw, rh, 12 * sc, C_TILE, 1);
        static const uint8_t *const ICONS[5] = { ICON_DIR, ICON_NOTE, ICON_FILM, ICON_PIC, ICON_DOC };
        gfx_doticon(ox + shift + M + 10, y + ROW_H / 2 - 7, 2.0f, 1.7f, ICONS[k], k == K_DIR ? acc : C_TEXT2, 1);
        char sub[32];
        if (k == K_DIR) {
            snprintf(sub, sizeof(sub), "FOLDER");
        } else {
            fmt_size(sub, sizeof(sub), e->size);
        }
        gfx_clip(ox + shift + M + 30, oy + 40, ox + shift + W - M - 6, oy + H);
        /* i font coprono l'ASCII: le lettere accentate diventano quelle senza accento */
        char folded[96];
        media_fold(e->name, false, folded, sizeof(folded));
        ui_row_text(ox + shift + M + 32, y + 19, &font_body, folded, C_TEXT, 1, (W - M - 6) - (M + 32) - 2);
        gfx_text(ox + shift + M + 32, y + 35, &font_label, sub, C_TEXT2, 1, ALIGN_LEFT, 0.6f);
        gfx_clip(ox, oy + 40, ox + W, oy + H);
        if (i == F.info && F.info_s.x > 0.01f) {
            /* dettagli: nome intero e data */
            const float a = F.info_s.x;
            char line[64], full[96];
            media_fold(e->name, false, full, sizeof(full));
            snprintf(line, sizeof(line), "%.40s", full);
            gfx_text(ox + M + 8, y + ROW_H + 14, &font_label, line, C_TEXT, a, ALIGN_LEFT, 0.4f);
            if (e->mtime > 0) {
                const time_t t = e->mtime;
                struct tm tm;
                gmtime_r(&t, &tm);
                snprintf(line, sizeof(line), "%02d.%02d.%04d  %02d:%02d", tm.tm_mday, tm.tm_mon + 1,
                         tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
                gfx_text(ox + M + 8, y + ROW_H + 30, &font_label, line, C_TEXT2, a, ALIGN_LEFT, 0.6f);
            }
        }
    }
    gfx_noclip();
    gfx_layer_alpha(la);
}

/* ---------------------------------------------------------------- app */

static void files_open(void)
{
    if (!F.keep_path) {
        F.path[0] = 0;
        F.depth = 0;
    }
    F.error = ERR_NONE;
    const float keep = F.list.pos;
    scroller_init(&F.list, 0, 0);
    F.list.pos = keep;
    spring_init(&F.row_s, 1, 0.3f, 0.7f);
    spring_init(&F.back_s, 1, 0.3f, 0.7f);
    spring_init(&F.enter, 0, 0.32f, 0.95f);
    spring_init(&F.info_s, 0, 0.3f, 0.9f);
    spring_init(&F.eject_s, 1, 0.3f, 0.7f);
    F.sd = storage_state();
    F.g = G_NONE;
    F.row = -1;
    F.info = -1;
    F.back_w = 60;
    F.lib_ver = media_library_version();
    if (storage_state() == SD_READY) {
        load();
    }
}

static void files_close(void)
{
    F.g = G_NONE;
    F.keep_path = F.e != NULL;
#if !NUCLEO_FULL
    /* senza PSRAM la lista non resta in memoria ad app chiusa: un brano che parte dopo vuole
       28 KB contigui per il decoder MP3. Alla riapertura si rilegge la stessa cartella */
    heap_caps_free(F.e);
    F.e = NULL;
    F.n = 0;
    F.loading = false;
    F.seq++;                        /* una lettura ancora in corso si butta */
#endif
    if (F.play[0]) {
        media_play_path(F.play);
        F.play[0] = 0;
    }
}

/* la scheda se ne va (espulsa o tolta): si lascia la lista e si torna alla radice */
static void drop_listing(void)
{
    heap_caps_free(F.e);
    F.e = NULL;
    F.n = 0;
    F.loading = false;
    F.error = ERR_NONE;
    F.seq++;                        /* una lettura ancora in corso si butta */
    F.path[0] = 0;
    F.depth = 0;
    F.info = -1;
    F.keep_path = false;
    scroller_init(&F.list, 0, 0);
}

static void files_frame(float now, float dt)
{
    F.now = now;
    const sd_state_t sd = storage_state();
    if (sd != F.sd) {
        F.sd = sd;
        if (sd != SD_READY) {
            drop_listing();
        }
    }
    if (sd != SD_READY) {
        spring_step(&F.eject_s, dt);
        return;
    }
    /* la scheda e' cambiata (sincronizzazione) o e' appena pronta: si rilegge */
    if (F.lib_ver != media_library_version() ||
        (!F.e && !F.loading && !F.error && storage_state() == SD_READY)) {
        F.lib_ver = media_library_version();
        load();
    }
    F.list.max = list_max();
    scroller_step(&F.list, dt);
    spring_step(&F.row_s, dt);
    spring_step(&F.back_s, dt);
    spring_step(&F.enter, dt);
    spring_step(&F.info_s, dt);
    spring_step(&F.eject_s, dt);
}

static int row_at(float y)
{
    for (int i = 0; i < F.n; i++) {
        const float ry = row_y(i) - F.list.pos;
        if (y >= ry && y < ry + ROW_H) {
            return i;
        }
    }
    return -1;
}

static void open_entry(int i)
{
    const entry_t *e = &F.e[i];
    const int k = kind_of(e);
    if (k == K_DIR) {
        enter_dir(e->name);
        return;
    }
    char full[PATH_MAX_LEN + 110];
    snprintf(full, sizeof(full), "%s%s/%s", SD_ROOT, F.path, e->name);
    int kind = -1;
    const bool in_lib = media_find(full, &kind) >= 0;
    if (k == K_MUSIC && in_lib && kind == 0) {
        /* parte quando File si chiude (il frame dopo): prima si libera la lista */
        snprintf(F.play, sizeof(F.play), "%s", full);
        music_show_player();
        ui_switch_app(&app_music);
#if NUCLEO_FULL
    } else if (k == K_VIDEO && in_lib && kind == 1) {
        video_open_path(full);
        ui_switch_app(&app_video);
    } else if (k == K_PHOTO && in_lib && kind == 2) {
        photos_open_path(full);
        ui_switch_app(&app_photos);
#endif
    } else {
        /* fuori dalle cartelle della libreria, o un altro tipo: si aprono i dettagli */
        F.info = F.info == i ? -1 : i;
        spring_set(&F.info_s, 0);
        spring_to(&F.info_s, F.info >= 0 ? 1 : 0);
    }
}

static void files_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    if (phase == 0) {
        F.x0 = x;
        F.y0 = y;
        F.g = G_NONE;
        const sd_state_t sd = storage_state();
        if (sd == SD_EJECTED) {
            F.g = G_MOUNT;              /* un tocco la rimonta */
            return;
        }
        if (F.depth == 0 && sd == SD_READY && y < 40 && fabsf(x - EJECT_X) < 20) {
            F.g = G_EJECT;
            spring_params(&F.eject_s, 0.2f, 1.0f);
            spring_to(&F.eject_s, 0.85f);
            return;
        }
        if (sd != SD_READY) {
            return;
        }
        if (F.depth > 0 && y < 12 + UI_BACK_H + 8 && x < M + F.back_w + 10) {
            F.g = G_BACK;
            spring_params(&F.back_s, 0.2f, 1.0f);
            spring_to(&F.back_s, 0.92f);
            return;
        }
        F.row = y > 40 ? row_at(y) : -1;
        if (F.row >= 0) {
            F.g = G_ROW;
            spring_params(&F.row_s, 0.2f, 1.0f);
            spring_to(&F.row_s, 0.96f);
        }
        return;
    }
    if (F.g == G_EJECT || F.g == G_MOUNT) {
        if (phase >= 2) {
            spring_params(&F.eject_s, 0.38f, 0.58f);
            spring_to(&F.eject_s, 1);
            const bool tap = phase == 2 && fabsf(x - F.x0) < 12 && fabsf(y - F.y0) < 12;
            if (tap && F.g == G_MOUNT) {
                storage_mount();
            } else if (tap) {
                storage_eject();
            }
            F.g = G_NONE;
        }
        return;
    }
    if (phase == 1) {
        if (F.g != G_SCROLL && F.g != G_BACK && (fabsf(x - F.x0) > 8 || fabsf(y - F.y0) > 8)) {
            spring_params(&F.row_s, 0.38f, 0.58f);
            spring_to(&F.row_s, 1);
            F.g = G_SCROLL;
            scroller_grab(&F.list, F.y0);
        }
        if (F.g == G_SCROLL) {
            scroller_drag(&F.list, y);
        }
        return;
    }
    if (F.g == G_SCROLL) {
        scroller_release(&F.list, vy);
    } else if (F.g == G_ROW) {
        spring_params(&F.row_s, 0.38f, 0.58f);
        spring_to(&F.row_s, 1);
        if (phase == 2 && F.row < F.n) {
            open_entry(F.row);
        }
    } else if (F.g == G_BACK) {
        spring_params(&F.back_s, 0.38f, 0.58f);
        spring_to(&F.back_s, 1);
        if (phase == 2) {
            go_up();
        }
    }
    F.g = G_NONE;
}

static const uint8_t ICON_FILES[7] = { 0x00, 0x70, 0x7F, 0x41, 0x41, 0x41, 0x7F };

const app_t app_files = {
    .name = "Files",
    .icon = ICON_FILES,
    .fullscreen = true,
    .open = files_open,
    .close = files_close,
    .frame = files_frame,
    .draw = files_draw,
    .touch = files_touch,
};
