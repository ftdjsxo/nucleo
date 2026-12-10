/*
 * App in NucleoScript (nscript.h). Un .par con NFProcessScript ha lo script al posto del codice: il
 * sistema lo compila all'avvio nella zona del processo (come la heap di un'app in C) e lo fa girare con
 * le funzioni di qui. Disegno immediato: draw() a ogni frame ridisegna tutto (la presentazione del
 * sistema manda al pannello solo quello che cambia), update(dt) prima, touch(type, x, y) per il dito,
 * button() che disegna e dice se e' stato toccato. Lo swap porta via la zona intera: macchina, oggetti
 * e bytecode tornano allo stesso indirizzo e lo script riprende da dov'era.
 *
 * Qui anche le app scritte da Claude (NFScriptInstall): dalla risposta il nome, l'icona e il codice; il
 * codice si compila e gira qualche frame senza schermo (in un task con la sua pila) prima di diventare
 * /sd/apps/Claude/<Nome>.par. Un errore torna a Claude, che lo corregge.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "font.h"
#include "gfx.h"
#include "library.h"
#include "nk.h"
#include "nscript.h"
#include "Nucleo/NucleoUI.h"

static const char *TAG = "nscript";

#define BUDGET      400000              /* salti indietro e chiamate per ogni chiamata dal sistema */
#define STACK_LIMIT 4096                /* pila C per il compilatore e le callback annidate (la UI ne ha 8 KB) */
#define FETCH_SLOTS 2
#define FETCH_MAX   (5 * 1024)
#define SRC_MAX     (24 * 1024)
#define SAVE_MAX    4096
/* la zona meno la macchina (pila, chiamate: circa 2 KB) e le viste: quello che resta agli oggetti dello script */
#define SCRIPT_GC_LIMIT (NK_SCRIPT_HEAP - 3 * 1024)

typedef struct script script_t;

typedef struct {
    script_t *s;
    NFHTTPRequest *req;
    ns_val cb;
    NFData *body;
    size_t len;
    bool over, used;
} fetch_t;

struct script {
    nk_proc_t *proc;
    ns_vm *vm;
    NUIView *view;
    bool headless;                      /* la prova prima dell'installazione: niente schermo, niente avvisi */
    bool failed;
    char err[160];
    uint32_t src_off, src_len;
    float t;                            /* secondi dall'avvio */
    float ox, oy;                       /* la vista sullo schermo, durante draw */
    bool in_draw;
    bool down;
    float fx, fy;                       /* il dito, mentre e' giu' */
    bool tap;                           /* un tocco breve per button() e tapped() del prossimo draw */
    float tx, ty;
    bool bottom, bottom_now;            /* un pulsante sul bordo basso: la chiusura vuole due swipe */
    ns_val cb_ask, cb_menu, cb_confirm;
    fetch_t fetch[FETCH_SLOTS];
};

static script_t *S_of(ns_vm *vm)
{
    return ns_user(vm);
}

/* ---------------------------------------------------------------- chiamate nello script */

/* il processo giusto (la zona per le allocazioni) mentre gira lo script */
static nk_proc_t *enter(script_t *S)
{
    return S->headless ? NULL : nk_set_current(S->proc);
}

static void leave(script_t *S, nk_proc_t *prev)
{
    if (!S->headless) {
        nk_set_current(prev);
    }
}

static void check_error(script_t *S)
{
    const char *e = ns_error(S->vm);
    if (e && !S->failed) {
        S->failed = true;
        snprintf(S->err, sizeof(S->err), "%s", e);
        if (!S->headless) {
            ESP_LOGW(TAG, "%s: %s", nk_proc_name(S->proc), e);
        }
    }
}

/* la funzione globale name, se lo script ce l'ha */
static void call(script_t *S, const char *name, ns_val *argv, int argc)
{
    if (S->failed || !ns_has(S->vm, name)) {
        return;
    }
    ns_call(S->vm, name, argv, argc, NULL);
    check_error(S);
}

static void call_value(script_t *S, ns_val fn, ns_val *argv, int argc)
{
    if (S->failed || (fn.t != NS_FUN && fn.t != NS_NAT)) {
        return;
    }
    ns_call_value(S->vm, fn, argv, argc, NULL);
    check_error(S);
}

/* ---------------------------------------------------------------- argomenti */

static float num(ns_val *argv, int argc, int i, float def)
{
    if (i >= argc || argv[i].t == NS_NULL) {
        return def;
    }
    const float f = ns_tonum(argv[i]);
    return f == f ? f : def;
}

static const char *str(ns_val *argv, int argc, int i, char *buf, size_t n)
{
    if (i >= argc || argv[i].t == NS_NULL) {
        buf[0] = 0;
        return buf;
    }
    if (argv[i].t == NS_STR) {
        return ns_str_ptr(argv[i]);
    }
    ns_tostring(argv[i], buf, n);
    return buf;
}

static uint32_t rgb_of565(NUIColor c)
{
    const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | (b * 255 / 31);
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
}

/* 0xRRGGBB, o "#rrggbb" / "#rgb" */
static NUIColor color(ns_val *argv, int argc, int i, uint32_t def)
{
    uint32_t h = def;
    if (i < argc && argv[i].t == NS_NUM && argv[i].u.n >= 0) {
        h = (uint32_t) argv[i].u.n & 0xFFFFFF;
    } else if (i < argc && argv[i].t == NS_STR) {
        const char *s = ns_str_ptr(argv[i]);
        const size_t n = strlen(s);
        if (s[0] == '#' && (n == 7 || n == 4)) {
            uint32_t v = 0;
            bool ok = true;
            for (size_t k = 1; k < n; k++) {
                const int d = hexv(s[k]);
                ok &= d >= 0;
                v = n == 7 ? v << 4 | (uint32_t) (d & 15) : v << 8 | (uint32_t) ((d & 15) * 17);
            }
            h = ok ? v : def;
        }
    }
    return NUIColorRGB(h);
}

static NUIFont font_arg(ns_val *argv, int argc, int i)
{
    if (i < argc && argv[i].t == NS_STR) {
        const char *s = ns_str_ptr(argv[i]);
        if (!strcasecmp(s, "small") || !strcasecmp(s, "caption")) {
            return NUIFontCaption;
        }
        if (!strcasecmp(s, "title") || !strcasecmp(s, "medium")) {
            return NUIFontTitle;
        }
        if (!strcasecmp(s, "big") || !strcasecmp(s, "large") || !strcasecmp(s, "huge")) {
            return NUIFontLargeTitle;
        }
    } else if (i < argc && argv[i].t == NS_NUM) {
        const float px = argv[i].u.n;
        return px < 15 ? NUIFontCaption : px < 20 ? NUIFontBody : px < 27 ? NUIFontTitle : NUIFontLargeTitle;
    }
    return NUIFontBody;
}

static const font_t *font_of(NUIFont f)
{
    return f == NUIFontCaption ? &font_label : f == NUIFontTitle ? &font_title : f == NUIFontLargeTitle ? &font_head
                                                                                                        : &font_body;
}

static NUIAlign align_arg(ns_val *argv, int argc, int i)
{
    if (i < argc && argv[i].t == NS_STR) {
        const char *s = ns_str_ptr(argv[i]);
        if (!strcasecmp(s, "center") || !strcasecmp(s, "middle")) {
            return NUIAlignCenter;
        }
        if (!strcasecmp(s, "right") || !strcasecmp(s, "end")) {
            return NUIAlignRight;
        }
    }
    return NUIAlignLeft;
}

static bool drawing(script_t *S)
{
    return S->in_draw && !S->headless;
}

/* ---------------------------------------------------------------- disegno */

static ns_val n_clear(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (drawing(S)) {
        NUIFillRect(NUIRectMake(S->ox, S->oy, NUIScreenWidth(), NUIScreenHeight()), 0, color(argv, argc, 0, 0x000000), 1);
    }
    return ns_null();
}

static ns_val n_rect(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (drawing(S)) {
        const float w = num(argv, argc, 2, 0), h = num(argv, argc, 3, 0);
        if (w > 0 && h > 0) {
            float r = num(argv, argc, 5, 0);
            r = r < 0 ? 0 : r > w / 2 ? w / 2 : r > h / 2 ? h / 2 : r;
            NUIFillRect(NUIRectMake(S->ox + num(argv, argc, 0, 0), S->oy + num(argv, argc, 1, 0), w, h), r,
                        color(argv, argc, 4, 0xF4F4F4), num(argv, argc, 6, 1));
        }
    }
    return ns_null();
}

static ns_val n_circle(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    const float r = num(argv, argc, 2, 0);
    if (drawing(S) && r > 0) {
        NUIFillCircle(S->ox + num(argv, argc, 0, 0), S->oy + num(argv, argc, 1, 0), 2 * r, color(argv, argc, 3, 0xF4F4F4),
                      num(argv, argc, 4, 1));
    }
    return ns_null();
}

static ns_val n_line(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (!drawing(S)) {
        return ns_null();
    }
    const float x1 = S->ox + num(argv, argc, 0, 0), y1 = S->oy + num(argv, argc, 1, 0);
    const float x2 = S->ox + num(argv, argc, 2, 0), y2 = S->oy + num(argv, argc, 3, 0);
    const NUIColor c = color(argv, argc, 4, 0xF4F4F4);
    float w = num(argv, argc, 5, 2);
    w = w < 0.5f ? 0.5f : w > 40 ? 40 : w;
    const float dx = x2 - x1, dy = y2 - y1, len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) {
        NUIFillCircle(x1, y1, w, c, 1);
        return ns_null();
    }
    /* un rettangolo ruotato: due triangoli, con i bordi esterni smussati */
    const float nx = -dy / len * w / 2, ny = dx / len * w / 2;
    gfx_tri(x1 + nx, y1 + ny, x2 + nx, y2 + ny, x2 - nx, y2 - ny, c, 1, 0x3);
    gfx_tri(x1 + nx, y1 + ny, x2 - nx, y2 - ny, x1 - nx, y1 - ny, c, 1, 0x6);
    return ns_null();
}

/* il testo dello script in ASCII (il font non ha altro) */
static void ascii(const char *s, char *out, size_t n)
{
    NFTextToASCII(s, strlen(s), out, n);    /* tiene 4 byte di margine: out un po' piu' grande del testo */
}

static ns_val n_text(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char raw[200], s[208];
    ascii(str(argv, argc, 0, raw, sizeof(raw)), s, sizeof(s));
    const NUIFont f = font_arg(argv, argc, 4);
    if (drawing(S) && s[0]) {
        NUIDrawText(s, S->ox + num(argv, argc, 1, 0), S->oy + num(argv, argc, 2, 0) + font_of(f)->ascent, f,
                    color(argv, argc, 3, 0xF4F4F4), align_arg(argv, argc, 5), 0);
    }
    return ns_num(NUITextWidth(f, s));
}

static ns_val n_text_width(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    char raw[200], s[208];
    ascii(str(argv, argc, 0, raw, sizeof(raw)), s, sizeof(s));
    return ns_num(NUITextWidth(font_arg(argv, argc, 1), s));
}

/* testo a capo nelle parole dentro w: disegna (se draw) e torna l'altezza */
static float wrap(const char *text, float x, float y, float w, NUIFont f, NUIColor c, NUIAlign al, bool draw)
{
    const size_t n = strlen(text);
    char *t = malloc(n + 8);            /* NFTextToASCII vuole 4 byte di margine */
    if (!t) {
        return 0;
    }
    NFTextToASCII(text, n, t, n + 8);
    const float lh = (float) font_of(f)->line_h + 2;
    const float ax = al == NUIAlignCenter ? x + w / 2 : al == NUIAlignRight ? x + w : x;
    char line[128];
    int lines = 0;
    const char *p = t;
    while (*p) {
        if (*p == '\n') {
            lines++;                    /* una riga vuota */
            p++;
            continue;
        }
        /* le parole intere che stanno nella riga */
        size_t best = 0, k = 0;
        for (;;) {
            size_t j = k;
            while (p[j] == ' ') {
                j++;
            }
            while (p[j] && p[j] != ' ' && p[j] != '\n') {
                j++;
            }
            if (j == k || j >= sizeof(line)) {
                break;
            }
            memcpy(line, p, j);
            line[j] = 0;
            if (NUITextWidth(f, line) > w) {
                break;
            }
            best = k = j;
            if (!p[j] || p[j] == '\n') {
                break;
            }
        }
        if (!best) {
            /* una parola piu' larga della riga: i caratteri che stanno (almeno uno) */
            size_t j = 0;
            while (p[j] && p[j] != '\n' && j + 1 < sizeof(line)) {
                line[j] = p[j];
                line[j + 1] = 0;
                if (j > 0 && NUITextWidth(f, line) > w) {
                    break;
                }
                j++;
            }
            best = j ? j : 1;
        }
        memcpy(line, p, best);
        line[best] = 0;
        if (draw && line[0]) {
            NUIDrawText(line, ax, y + lines * lh + font_of(f)->ascent, f, c, al, 0);
        }
        lines++;
        p += best;
        while (*p == ' ') {
            p++;
        }
        if (*p == '\n') {
            p++;
        }
    }
    free(t);
    return lines * lh;
}

static ns_val n_paragraph(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char raw[64];
    const char *s = str(argv, argc, 0, raw, sizeof(raw));
    const float w = num(argv, argc, 3, NUIScreenWidth());
    if (w < 8) {
        return ns_num(0);
    }
    return ns_num(wrap(s, S->ox + num(argv, argc, 1, 0), S->oy + num(argv, argc, 2, 0), w, font_arg(argv, argc, 5),
                       color(argv, argc, 4, 0xF4F4F4), align_arg(argv, argc, 6), drawing(S)));
}

static bool hit_tap(script_t *S, float x, float y, float w, float h)
{
    if (S->tap && S->tx >= x && S->tx < x + w && S->ty >= y && S->ty < y + h) {
        S->tap = false;                 /* un tocco, un pulsante */
        return true;
    }
    return false;
}

static ns_val n_button(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char raw[64], label[72];
    ascii(str(argv, argc, 0, raw, sizeof(raw)), label, sizeof(label));
    const float x = num(argv, argc, 1, 0), y = num(argv, argc, 2, 0), w = num(argv, argc, 3, 120),
                h = num(argv, argc, 4, 44);
    if (y + h > NUIScreenHeight() - 28 && w > 0 && h > 0) {
        S->bottom_now = true;
    }
    const bool hit = hit_tap(S, x, y, w, h);
    if (drawing(S) && w > 0 && h > 0) {
        const bool custom = argc > 5 && argv[5].t != NS_NULL;
        const NUIColor bg = custom ? color(argv, argc, 5, 0x262626) : NUIColorRGB(0x262626);
        const bool pressed = S->down && S->fx >= x && S->fx < x + w && S->fy >= y && S->fy < y + h;
        const float r = h / 2 < 12 ? h / 2 : 12;
        NUIFillRect(NUIRectMake(S->ox + x, S->oy + y, w, h), r, bg, pressed ? 0.55f : 1);
        /* il testo chiaro sui colori scuri, scuro sui chiari */
        const uint32_t c = rgb_of565(bg);
        const float lum = 0.3f * (c >> 16) + 0.59f * ((c >> 8) & 255) + 0.11f * (c & 255);
        const NUIColor fg = lum > 150 ? NUIColorRGB(0x000000) : NUIColorRGB(0xF4F4F4);
        NUIDrawText(label, S->ox + x + w / 2, S->oy + y + h / 2 + 6, NUIFontBody, fg, NUIAlignCenter, w - 12);
    }
    return ns_bool(hit);
}

static ns_val n_tapped(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    return ns_bool(hit_tap(S, num(argv, argc, 0, 0), num(argv, argc, 1, 0), num(argv, argc, 2, 0),
                           num(argv, argc, 3, 0)));
}

static ns_val n_rgb(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) vm;
    (void) self;
    const int r = (int) num(argv, argc, 0, 0), g = (int) num(argv, argc, 1, 0), b = (int) num(argv, argc, 2, 0);
#define CL(v) ((v) < 0 ? 0 : (v) > 255 ? 255 : (v))
    return ns_num((float) (CL(r) << 16 | CL(g) << 8 | CL(b)));
#undef CL
}

/* ---------------------------------------------------------------- tempo, salvataggio, varie */

static ns_val n_now(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    (void) argv;
    (void) argc;
    return ns_num(S_of(vm)->t);
}

static ns_val n_date(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    (void) argv;
    (void) argc;
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const ns_val o = ns_new_object(vm);
    ns_push(vm, o);
    ns_obj_set(vm, o, "year", ns_num((float) (tm.tm_year + 1900)));
    ns_obj_set(vm, o, "month", ns_num((float) (tm.tm_mon + 1)));
    ns_obj_set(vm, o, "day", ns_num((float) tm.tm_mday));
    ns_obj_set(vm, o, "hour", ns_num((float) tm.tm_hour));
    ns_obj_set(vm, o, "minute", ns_num((float) tm.tm_min));
    ns_obj_set(vm, o, "second", ns_num((float) tm.tm_sec));
    ns_obj_set(vm, o, "weekday", ns_num((float) tm.tm_wday));
    ns_pop(vm, 1);
    return o;
}

/* la chiave come nome di file nella Library dell'app */
static bool key_file(ns_val *argv, int argc, char *out, size_t n)
{
    char raw[48];
    const char *k = str(argv, argc, 0, raw, sizeof(raw));
    size_t o = 0;
    for (; *k && o + 6 < n && o < 32; k++) {
        const char c = *k;
        out[o++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ? c : '_';
    }
    if (!o) {
        return false;
    }
    snprintf(out + o, n - o, ".json");
    return true;
}

static ns_val n_save(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char file[48];
    if (!key_file(argv, argc, file, sizeof(file))) {
        return ns_throw(vm, "save needs a key");
    }
    char *b = malloc(SAVE_MAX);
    if (!b) {
        return ns_throw(vm, "save: no memory");
    }
    const size_t n = ns_json_stringify(vm, argc > 1 ? argv[1] : ns_null(), b, SAVE_MAX);
    if (!n) {
        free(b);
        return ns_throw(vm, "save: value too large (max 4 KB)");
    }
    bool ok = true;
    if (!S->headless) {
        if (NFLibraryAvailable()) {
            ok = NFLibraryWrite(file, b, n, NFLibraryPlain);
        } else if (n < 200) {
            NFDefaultsSetString(file, b);
        } else {
            ok = false;
        }
    }
    free(b);
    return ns_bool(ok);
}

static ns_val n_load(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char file[48];
    const ns_val def = argc > 1 ? argv[1] : ns_null();
    if (S->headless || !key_file(argv, argc, file, sizeof(file))) {
        return def;
    }
    char *b = malloc(SAVE_MAX + 1);
    if (!b) {
        return def;
    }
    int n = -1;
    if (NFLibraryAvailable()) {
        const int32_t sz = NFLibrarySize(file);
        n = sz > 0 && sz <= SAVE_MAX ? NFLibraryRead(file, 0, b, (size_t) sz) : -1;
    } else if (NFDefaultsString(file, b, SAVE_MAX)) {
        n = (int) strlen(b);
    }
    ns_val r = def;
    if (n > 0) {
        bool ok;
        const ns_val v = ns_json_parse(vm, b, (size_t) n, &ok);
        r = ok ? v : def;
    }
    free(b);
    return r;
}

static ns_val n_print(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char b[200];
    size_t o = 0;
    b[0] = 0;
    for (int i = 0; i < argc && o + 2 < sizeof(b); i++) {
        if (i) {
            b[o++] = ' ';
        }
        o += ns_tostring(argv[i], b + o, sizeof(b) - o);
        o = o < sizeof(b) ? o : sizeof(b) - 1;
    }
    b[o] = 0;
    if (!S->headless) {
        ESP_LOGI(TAG, "%s: %s", nk_proc_name(S->proc), b);
    }
    return ns_null();
}

static ns_val n_quit(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    (void) argv;
    (void) argc;
    if (!S_of(vm)->headless) {
        NUIApplicationQuit();
    }
    return ns_null();
}

/* ---------------------------------------------------------------- avvisi, menu, testo */

static ns_val take(script_t *S, ns_val *slot)
{
    const ns_val v = *slot;
    ns_unroot(S->vm, v);
    *slot = ns_null();
    return v;
}

static void ask_done(const char *text, void *ctx)
{
    script_t *S = ctx;
    nk_proc_t *prev = enter(S);
    const ns_val cb = take(S, &S->cb_ask);
    ns_push(S->vm, cb);
    ns_val arg = text ? ns_cstr(S->vm, text) : ns_null();
    ns_pop(S->vm, 1);
    call_value(S, cb, &arg, 1);
    leave(S, prev);
}

static ns_val n_ask(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char tb[64], ib[64];
    const char *title = str(argv, argc, 0, tb, sizeof(tb));
    const bool two = argc >= 2 && (argv[1].t == NS_FUN || argv[1].t == NS_NAT);
    const char *initial = two ? "" : str(argv, argc, 1, ib, sizeof(ib));
    const ns_val cb = two ? argv[1] : argc > 2 ? argv[2] : ns_null();
    if (S->headless || S->cb_ask.t != NS_NULL || NUIOverlayVisible()) {
        return ns_bool(false);
    }
    S->cb_ask = cb;
    ns_root(vm, cb);
    char t[64];
    ascii(title, t, sizeof(t));
    NUIPromptPresent(t, initial, ask_done, S);
    return ns_bool(true);
}

static void menu_done(int index, void *ctx)
{
    script_t *S = ctx;
    nk_proc_t *prev = enter(S);
    const ns_val cb = take(S, &S->cb_menu);
    ns_val arg = ns_num((float) index);
    call_value(S, cb, &arg, 1);
    leave(S, prev);
}

static ns_val n_menu(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (S->headless || S->cb_menu.t != NS_NULL || NUIOverlayVisible() || argc < 2 || argv[1].t != NS_ARR) {
        return ns_bool(false);
    }
    char tb[64], t[48];
    ascii(str(argv, argc, 0, tb, sizeof(tb)), t, sizeof(t));
    static char items[10][24];
    const char *ptr[10];
    int n = ns_arr_len(argv[1]);
    n = n > 10 ? 10 : n;
    for (int i = 0; i < n; i++) {
        char raw[48];
        ns_val v = ns_arr_get(argv[1], i);
        ascii(str(&v, 1, 0, raw, sizeof(raw)), items[i], sizeof(items[i]));
        ptr[i] = items[i];
    }
    S->cb_menu = argc > 2 ? argv[2] : ns_null();
    ns_root(vm, S->cb_menu);
    NUIContextMenuPresent(t, ptr, n, 0, 0, NUIScreenHeight() / 2, menu_done, S);
    return ns_bool(true);
}

static ns_val n_alert(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (S->headless || NUIOverlayVisible()) {
        return ns_null();
    }
    char tb[64], mb[120], t[64], m[120];
    ascii(str(argv, argc, 0, tb, sizeof(tb)), t, sizeof(t));
    ascii(str(argv, argc, 1, mb, sizeof(mb)), m, sizeof(m));
    NUIAlertPresent(t, m, "OK", NULL, false, NULL, NULL);
    return ns_null();
}

static void confirm_done(int result, void *ctx)
{
    script_t *S = ctx;
    nk_proc_t *prev = enter(S);
    const ns_val cb = take(S, &S->cb_confirm);
    ns_val arg = ns_bool(result == 1);
    call_value(S, cb, &arg, 1);
    leave(S, prev);
}

static ns_val n_confirm(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    if (S->headless || S->cb_confirm.t != NS_NULL || NUIOverlayVisible()) {
        return ns_bool(false);
    }
    char tb[64], mb[120], t[64], m[120];
    ascii(str(argv, argc, 0, tb, sizeof(tb)), t, sizeof(t));
    ascii(str(argv, argc, 1, mb, sizeof(mb)), m, sizeof(m));
    S->cb_confirm = argc > 2 ? argv[2] : ns_null();
    ns_root(vm, S->cb_confirm);
    NUIAlertPresent(t, m, "OK", "Cancel", false, confirm_done, S);
    return ns_bool(true);
}

/* ---------------------------------------------------------------- rete */

static void fetch_free(fetch_t *f)
{
    if (f->req) {
        NFRelease(f->req);
    }
    if (f->body) {
        NFRelease(f->body);
    }
    if (f->s && f->s->vm) {
        ns_unroot(f->s->vm, f->cb);
    }
    f->req = NULL;
    f->body = NULL;
    f->cb = ns_null();
    f->used = false;
}

/* sul task della richiesta */
static void fetch_data(NFHTTPRequest *r, const char *bytes, size_t n, void *ctx)
{
    (void) r;
    fetch_t *f = ctx;
    if (!f->body) {
        f->body = NFDataCreate(FETCH_MAX);
    }
    char *b = f->body ? NFDataBytes(f->body) : NULL;
    if (!b || f->len + n > FETCH_MAX) {
        f->over = true;
        return;
    }
    memcpy(b + f->len, bytes, n);
    f->len += n;
}

static void fetch_end(NFHTTPRequest *r, int status, const char *error, void *ctx)
{
    (void) r;
    fetch_t *f = ctx;
    script_t *S = f->s;
    nk_proc_t *prev = enter(S);
    const ns_val cb = f->cb;
    ns_push(S->vm, cb);
    ns_val args[2] = { ns_null(), ns_num(error ? 0 : (float) status) };
    const char *b = f->body ? NFDataBytes(f->body) : NULL;
    if (!error && !f->over && (b || !f->len)) {
        args[0] = ns_str(S->vm, b ? b : "", f->len);
    }
    if (f->over) {
        ESP_LOGW(TAG, "%s: fetch oltre %u byte", nk_proc_name(S->proc), (unsigned) FETCH_MAX);
    }
    fetch_free(f);
    ns_push(S->vm, args[0]);
    call_value(S, cb, args, 2);
    ns_pop(S->vm, 2);
    leave(S, prev);
}

static const NFHTTPHandler FETCH = { NULL, NULL, fetch_data, fetch_end };

static ns_val n_fetch(ns_vm *vm, ns_val self, ns_val *argv, int argc)
{
    (void) self;
    script_t *S = S_of(vm);
    char ub[256];
    const char *url = str(argv, argc, 0, ub, sizeof(ub));
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) {
        return ns_throw(vm, "fetch needs an http:// or https:// address");
    }
    if (S->headless) {
        return ns_bool(true);
    }
    fetch_t *f = NULL;
    for (int i = 0; i < FETCH_SLOTS && !f; i++) {
        f = S->fetch[i].used ? NULL : &S->fetch[i];
    }
    if (!f) {
        return ns_throw(vm, "too many fetches at once (max 2)");
    }
    memset(f, 0, sizeof(*f));
    f->s = S;
    f->used = true;
    f->cb = argc > 1 ? argv[1] : ns_null();
    ns_root(vm, f->cb);
    f->req = NFHTTPRequestCreate("GET", url);
    if (!f->req || !NFHTTPRequestStart(f->req, &FETCH, f)) {
        fetch_free(f);
        return ns_bool(false);
    }
    return ns_bool(true);
}

/* in background le richieste si annullano (il sistema): qui si rende il resto */
static void fetch_cancel_all(script_t *S)
{
    for (int i = 0; i < FETCH_SLOTS; i++) {
        fetch_t *f = &S->fetch[i];
        if (f->used) {
            if (f->req) {
                NFHTTPRequestCancel(f->req);
            }
            fetch_free(f);
        }
    }
}

/* ---------------------------------------------------------------- il mondo dello script */

/* le funzioni e i colori dello script: in flash (la zona resta allo script) */
static const ns_fnobj F_clear = NS_FN(n_clear), F_rect = NS_FN(n_rect), F_circle = NS_FN(n_circle),
                      F_line = NS_FN(n_line), F_text = NS_FN(n_text), F_text_width = NS_FN(n_text_width),
                      F_paragraph = NS_FN(n_paragraph), F_button = NS_FN(n_button), F_tapped = NS_FN(n_tapped),
                      F_rgb = NS_FN(n_rgb), F_now = NS_FN(n_now), F_date = NS_FN(n_date), F_save = NS_FN(n_save),
                      F_load = NS_FN(n_load), F_print = NS_FN(n_print), F_quit = NS_FN(n_quit), F_ask = NS_FN(n_ask),
                      F_menu = NS_FN(n_menu), F_alert = NS_FN(n_alert), F_confirm = NS_FN(n_confirm),
                      F_fetch = NS_FN(n_fetch);

static const ns_builtin APP[] = {
    { "clear", &F_clear, NULL, 0 }, { "rect", &F_rect, NULL, 0 }, { "circle", &F_circle, NULL, 0 },
    { "line", &F_line, NULL, 0 }, { "text", &F_text, NULL, 0 }, { "textWidth", &F_text_width, NULL, 0 },
    { "paragraph", &F_paragraph, NULL, 0 }, { "button", &F_button, NULL, 0 }, { "tapped", &F_tapped, NULL, 0 },
    { "rgb", &F_rgb, NULL, 0 }, { "now", &F_now, NULL, 0 }, { "date", &F_date, NULL, 0 },
    { "save", &F_save, NULL, 0 }, { "load", &F_load, NULL, 0 }, { "print", &F_print, NULL, 0 },
    { "quit", &F_quit, NULL, 0 }, { "ask", &F_ask, NULL, 0 }, { "menu", &F_menu, NULL, 0 },
    { "alert", &F_alert, NULL, 0 }, { "confirm", &F_confirm, NULL, 0 }, { "fetch", &F_fetch, NULL, 0 },
    { "W", NULL, NULL, 240 }, { "H", NULL, NULL, 320 },
    { "BG", NULL, NULL, 0x000000 }, { "CARD", NULL, NULL, 0x161616 }, { "FILL", NULL, NULL, 0x262626 },
    { "TEXT", NULL, NULL, 0xF4F4F4 }, { "DIM", NULL, NULL, 0x8E8E8E }, { "FAINT", NULL, NULL, 0x3C3C3C },
    { "RED", NULL, NULL, 0xFF4433 }, { "GREEN", NULL, NULL, 0x34C759 }, { "BLUE", NULL, NULL, 0x0A84FF },
    { "YELLOW", NULL, NULL, 0xFFD60A }, { "ORANGE", NULL, NULL, 0xFF9F0A }, { "PURPLE", NULL, NULL, 0xBF5AF2 },
    { "PINK", NULL, NULL, 0xFF375F }, { "TEAL", NULL, NULL, 0x40C8E0 }, { "WHITE", NULL, NULL, 0xFFFFFF },
    { "BLACK", NULL, NULL, 0x000000 }, { "GRAY", NULL, NULL, 0x8E8E8E },
};

static void define(script_t *S)
{
    /* il colore scelto nelle Impostazioni: l'unico nome nella memoria dello script */
    ns_set(S->vm, "ACCENT", ns_num((float) (S->headless ? 0x0A84FF : rgb_of565(NUIColorAccent()))));
    ns_seed(S->vm, esp_random());
}

/* ---------------------------------------------------------------- la vista */

static void draw_failed(script_t *S, NUIRect r)
{
    NUIFillRect(r, 0, NUIColorBackground, 1);
    NUIDrawText("This app stopped", r.x + 16, r.y + 70, NUIFontTitle, NUIColorLabel, NUIAlignLeft, r.w - 32);
    wrap(S->err, r.x + 16, r.y + 86, r.w - 32, NUIFontBody, NUIColorSecondaryLabel, NUIAlignLeft, true);
    NUIFillRect(NUIRectMake(r.x + 16, r.y + r.h - 96, r.w - 32, 44), 12, NUIColorTertiaryBackground, 1);
    NUIDrawText("Close", r.x + r.w / 2, r.y + r.h - 96 + 28, NUIFontBody, NUIColorLabel, NUIAlignCenter, 0);
}

static void sv_draw(NUIView *self, NUIRect r)
{
    script_t *S = self->userData;
    if (!S) {
        return;
    }
    if (S->failed) {
        draw_failed(S, r);
        return;
    }
    nk_proc_t *prev = enter(S);
    S->ox = r.x;
    S->oy = r.y;
    S->in_draw = true;
    S->bottom_now = false;
    NUIPushClip(r);
    if (ns_has(S->vm, "draw")) {
        call(S, "draw", NULL, 0);
    } else {
        NUIFillRect(r, 0, NUIColorBackground, 1);
    }
    NUIPopClip();
    S->in_draw = false;
    S->bottom = S->bottom_now;
    S->tap = false;                     /* non preso da nessun pulsante: scade */
    leave(S, prev);
}

static void sv_tick(NUIView *self, float dt)
{
    script_t *S = self->userData;
    if (!S || S->failed) {
        return;
    }
    S->t += dt;
    nk_proc_t *prev = enter(S);
    ns_val arg = ns_num(dt);
    call(S, "update", &arg, 1);
    leave(S, prev);
}

static bool sv_touch(NUIView *self, const NUIEvent *e)
{
    script_t *S = self->userData;
    if (!S) {
        return false;
    }
    const NUIRect r = NUIViewScreenRect(self);
    const float x = e->x - r.x, y = e->y - r.y;
    if (S->failed) {
        if (e->phase == NUITouchEnded && y >= r.h - 96 && y < r.h - 52) {
            NUIApplicationQuit();
        }
        return true;
    }
    const char *type = e->phase == NUITouchBegan ? "down" : e->phase == NUITouchMoved ? "move" : "up";
    S->down = e->phase == NUITouchBegan || e->phase == NUITouchMoved;
    S->fx = x;
    S->fy = y;
    if (e->phase == NUITouchEnded) {
        S->tap = true;                  /* un tocco breve: per button() e tapped() */
        S->tx = x;
        S->ty = y;
    }
    nk_proc_t *prev = enter(S);
    if (ns_has(S->vm, "touch")) {
        ns_val args[3];
        args[0] = ns_cstr(S->vm, type);
        args[1] = ns_num(x);
        args[2] = ns_num(y);
        call(S, "touch", args, 3);
    }
    leave(S, prev);
    return true;
}

static const NUIViewClass ScriptView = {
    { "ScriptView", &kNUIView.base, sizeof(NUIView), NULL, NULL }, sv_draw, sv_touch, sv_tick, NULL,
};

static void sc_load(NUIViewController *vc)
{
    NUIView *v = NUIViewAlloc(&ScriptView, NUIRectMake(0, 0, NUIScreenWidth(), NUIScreenHeight()));
    v->userData = vc->userData;
    vc->view = v;
}

static const NUIViewControllerClass ScriptController = {
    { "ScriptController", &kNUIViewController.base, sizeof(NUIViewController), NULL, NULL },
    sc_load, NULL, NULL, NULL, NULL, NULL, NULL,
};

/* ---------------------------------------------------------------- il processo */

static void *zone_alloc(size_t n)
{
    return nk_malloc(n);
}

static void zone_free(void *p)
{
    nk_free(p);
}

/* il compilatore lavora nella RAM del sistema (la zona tiene solo il programma) */
static void *sys_alloc(size_t n)
{
    return malloc(n);
}

static void sys_free(void *p)
{
    free(p);
}

static char *read_source(const char *path, uint32_t off, uint32_t len)
{
    if (!len || len > SRC_MAX) {
        return NULL;
    }
    char *src = malloc(len + 1);
    FILE *f = src ? fopen(path, "rb") : NULL;
    const bool ok = f && fseek(f, (long) off, SEEK_SET) == 0 && fread(src, 1, len, f) == len;
    if (f) {
        fclose(f);
    }
    if (!ok) {
        free(src);
        return NULL;
    }
    src[len] = 0;
    return src;
}

static void app_launched(const char *path, void *ctx)
{
    (void) path;
    script_t *S = ctx;
    const ns_config cfg = { zone_alloc, zone_free, SCRIPT_GC_LIMIT, STACK_LIMIT, BUDGET, sys_alloc, sys_free,
                            APP, (int) (sizeof(APP) / sizeof(APP[0])) };
    S->vm = ns_new(&cfg);
    char *src = S->vm ? read_source(NUIApplicationBundlePath(), S->src_off, S->src_len) : NULL;
    if (!S->vm || !src) {
        S->failed = true;
        snprintf(S->err, sizeof(S->err), !S->vm ? "Not enough memory to start." : "The app file can't be read.");
    } else {
        ns_set_user(S->vm, S);
        define(S);
        if (!ns_run(S->vm, src, S->src_len)) {
            check_error(S);
        }
        free(src);
        call(S, "start", NULL, 0);
        size_t low;
        const size_t free_now = nk_zone_free(&low);
        ESP_LOGI(TAG, "%s: avviata, %u byte dello script, zona libera %u (al minimo %u)", nk_proc_name(S->proc),
                 (unsigned) ns_heap_used(S->vm), (unsigned) free_now, (unsigned) low);
    }
    NUIViewController *vc = NUIViewControllerAlloc(&ScriptController);
    vc->userData = S;
    NUIApplicationSetRootViewController(vc);
    NFRelease(vc);
    NUIApplicationSetFullscreen(true);
}

static void app_resign(void *ctx)
{
    script_t *S = ctx;
    S->down = false;
    S->tap = false;
    size_t low;
    const size_t free_now = nk_zone_free(&low);
    ESP_LOGI(TAG, "%s: in pausa, %u byte dello script, zona libera %u (al minimo %u)", nk_proc_name(S->proc),
             S->vm ? (unsigned) ns_heap_used(S->vm) : 0, (unsigned) free_now, (unsigned) low);
    if (S->vm) {
        call(S, "pause", NULL, 0);
    }
}

static void app_background(void *ctx)
{
    fetch_cancel_all(ctx);
}

static void app_active(void *ctx)
{
    script_t *S = ctx;
    if (S->vm) {
        call(S, "resume", NULL, 0);
    }
}

static const NUIApplicationDelegate SCRIPT_APP = {
    .didFinishLaunching = app_launched,
    .willResignActive = app_resign,
    .didEnterBackground = app_background,
    .didBecomeActive = app_active,
};

void ns_app_main(uint32_t src_off, uint32_t src_len)
{
    script_t *S = nk_calloc(1, sizeof(script_t));
    if (!S) {
        return;
    }
    S->proc = nk_current();
    S->src_off = src_off;
    S->src_len = src_len;
    S->cb_ask = S->cb_menu = S->cb_confirm = ns_null();
    NUIApplicationMain(&SCRIPT_APP, S);
}

bool ns_app_defers_home(void *ctx)
{
    const script_t *S = ctx;
    return S && !S->failed && S->bottom;
}

/* ---------------------------------------------------------------- la prova senza schermo */

/* la memoria della prova: quanto la zona di un'app (meno le viste e il resto), nella RAM del sistema */
static size_t s_check_used;
#define CHECK_LIMIT (NK_SCRIPT_HEAP - 1024)

static void *check_alloc(size_t n)
{
    if (s_check_used + n + 8 > CHECK_LIMIT) {
        return NULL;
    }
    size_t *p = malloc(n + sizeof(size_t) * 2);
    if (!p) {
        return NULL;
    }
    p[0] = n;
    s_check_used += n + 8;              /* con l'intestazione del blocco, come nella zona */
    return p + 2;
}

static void check_free(void *q)
{
    if (q) {
        size_t *p = (size_t *) q - 2;
        s_check_used -= p[0] + 8;
        free(p);
    }
}

typedef struct {
    const char *src;
    size_t len;
    char *err;
    size_t errn;
    bool ok;
    SemaphoreHandle_t done;
} check_t;

static void check_run(check_t *c)
{
    s_check_used = 0;
    script_t *S = calloc(1, sizeof(script_t));
    if (!S) {
        snprintf(c->err, c->errn, "out of memory");
        return;
    }
    S->headless = true;
    S->cb_ask = S->cb_menu = S->cb_confirm = ns_null();
    const ns_config cfg = { check_alloc, check_free, SCRIPT_GC_LIMIT, STACK_LIMIT, BUDGET, sys_alloc, sys_free,
                            APP, (int) (sizeof(APP) / sizeof(APP[0])) };
    S->vm = ns_new(&cfg);
    if (!S->vm || ns_error(S->vm)) {
        snprintf(c->err, c->errn, "out of memory");
        ns_free(S->vm);
        free(S);
        return;
    }
    ns_set_user(S->vm, S);
    define(S);
    if (!ns_run(S->vm, c->src, c->len)) {
        check_error(S);
    }
    if (!S->failed && !ns_has(S->vm, "draw")) {
        S->failed = true;
        snprintf(S->err, sizeof(S->err), "the app has no draw() function");
    }
    call(S, "start", NULL, 0);
    /* qualche frame, un tocco al centro e uno in alto */
    static const float TAPS[][2] = { { 120, 160 }, { 120, 60 }, { 120, 260 } };
    for (int frame = 0; frame < 8 && !S->failed; frame++) {
        if (frame >= 2 && frame < 5) {
            ns_val a[3] = { ns_cstr(S->vm, "down"), ns_num(TAPS[frame - 2][0]), ns_num(TAPS[frame - 2][1]) };
            call(S, "touch", a, 3);
            a[0] = ns_cstr(S->vm, "up");
            call(S, "touch", a, 3);
            S->tap = true;
            S->tx = TAPS[frame - 2][0];
            S->ty = TAPS[frame - 2][1];
        }
        S->t += 1 / 30.0f;
        ns_val dt = ns_num(1 / 30.0f);
        call(S, "update", &dt, 1);
        S->in_draw = true;
        call(S, "draw", NULL, 0);
        S->in_draw = false;
        S->tap = false;
    }
    call(S, "pause", NULL, 0);
    c->ok = !S->failed;
    if (S->failed) {
        snprintf(c->err, c->errn, "%s", S->err);
    }
    ESP_LOGI(TAG, "prova: %s (memoria %u byte)", c->ok ? "ok" : c->err, (unsigned) s_check_used);
    ns_free(S->vm);
    free(S);
}

static void check_task(void *arg)
{
    check_t *c = arg;
    check_run(c);
    xSemaphoreGive(c->done);
    vTaskDelete(NULL);
}

/* in un task con una pila sua (il compilatore e' ricorsivo): il lavoratore che chiama ne ha poca */
static bool check_script(const char *src, size_t len, char *err, size_t errn)
{
    check_t c = { src, len, err, errn, false, xSemaphoreCreateBinary() };
    if (!c.done) {
        snprintf(err, errn, "out of memory");
        return false;
    }
    if (xTaskCreatePinnedToCore(check_task, "nscheck", 4096 + STACK_LIMIT + 2048, &c, uxTaskPriorityGet(NULL), NULL,
                                tskNO_AFFINITY) != pdPASS) {
        vSemaphoreDelete(c.done);
        snprintf(err, errn, "out of memory");
        return false;
    }
    xSemaphoreTake(c.done, portMAX_DELAY);
    vSemaphoreDelete(c.done);
    return c.ok;
}

/* ---------------------------------------------------------------- le app scritte da Claude */

static const char *line_after(const char *text, const char *key)
{
    const size_t k = strlen(key);
    for (const char *p = text; p && *p;) {
        while (*p == ' ' || *p == '*' || *p == '#') {
            p++;
        }
        if (!strncasecmp(p, key, k)) {
            return p + k;
        }
        p = strchr(p, '\n');
        p = p ? p + 1 : NULL;
    }
    return NULL;
}

static void parse_name(const char *text, char *name, size_t n)
{
    const char *p = line_after(text, "NAME:");
    size_t o = 0;
    while (p && *p == ' ') {
        p++;
    }
    for (; p && *p && *p != '\n' && o + 1 < n && o < 16; p++) {
        const char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-') {
            name[o++] = c;
        }
    }
    while (o && name[o - 1] == ' ') {
        o--;
    }
    name[o] = 0;
    if (!o) {
        snprintf(name, n, "My App");
    }
    /* i nomi delle app del sistema hanno le loro cartelle nella Library */
    static const char *const TAKEN[] = { "Claude", "Spotify", "Music", "Files", "Photos", "Video", "Text",
                                         "Settings", "System", "Clock", "Terminal", "Piano" };
    for (size_t i = 0; i < sizeof(TAKEN) / sizeof(TAKEN[0]); i++) {
        if (!strcasecmp(name, TAKEN[i])) {
            strncat(name, " 2", n - strlen(name) - 1);
            break;
        }
    }
}

static void parse_icon(const char *text, uint8_t icon[7])
{
    static const uint8_t DEF[7] = { 0x7F, 0x41, 0x5D, 0x55, 0x5D, 0x41, 0x7F };
    memcpy(icon, DEF, 7);
    const char *p = line_after(text, "ICON:");
    uint8_t v[7];
    int k = 0;
    while (p && *p && *p != '\n' && k < 7) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (p[0] == '0' && (p[1] | 32) == 'x') {
            p += 2;
        }
        int d = 0, x = 0;
        while (hexv(*p) >= 0 && d < 2) {
            x = x * 16 + hexv(*p++);
            d++;
        }
        if (!d) {
            break;
        }
        v[k++] = (uint8_t) (x & 0x7F);
    }
    if (k == 7) {
        memcpy(icon, v, 7);
    }
}

/* il codice fra ``` e ``` (la prima riga dopo l'apertura: dopo la lingua) */
static bool parse_code(char *text, const char **code, size_t *len)
{
    char *a = strstr(text, "```");
    if (!a) {
        return false;
    }
    a = strchr(a, '\n');
    if (!a) {
        return false;
    }
    a++;
    char *b = strstr(a, "\n```");
    if (!b) {
        b = a + strlen(a);              /* risposta tagliata: senza chiusura */
    }
    *code = a;
    *len = (size_t) (b - a);
    return *len > 0;
}

const char *NFScriptGuide(void);

int NFScriptInstall(const char *file, char *name, size_t name_n, char *err, size_t errn)
{
    err[0] = 0;
    if (name_n) {
        name[0] = 0;
    }
    if (!lib_ready()) {
        snprintf(err, errn, "No microSD: apps live on the card.");
        return -1;
    }
    const char *app = nk_current() ? nk_proc_name(nk_current()) : "System";
    const int32_t n = lib_size(app, file);
    if (n <= 0) {
        snprintf(err, errn, "The reply was lost.");
        return -1;
    }
    if (n > SRC_MAX + 2048) {
        snprintf(err, errn, "the program is too long (keep it under %u KB)", (unsigned) (SRC_MAX / 1024));
        return 1;
    }
    char *text = malloc((size_t) n + 1);
    if (!text) {
        snprintf(err, errn, "Not enough memory now.");
        return -1;
    }
    if (lib_read(app, file, 0, text, (size_t) n) != n) {
        free(text);
        snprintf(err, errn, "The reply can't be read.");
        return -1;
    }
    text[n] = 0;
    const char *code;
    size_t len;
    if (!parse_code(text, &code, &len)) {
        free(text);
        snprintf(err, errn, "the reply has no ```js code block");
        return 1;
    }
    char nm[24];
    uint8_t icon[7];
    parse_name(text, nm, sizeof(nm));
    parse_icon(text, icon);
    if (!check_script(code, len, err, errn)) {
        free(text);
        return strstr(err, "out of memory") && !strstr(err, "line") ? -1 : 1;
    }
    char path[128];
    const bool ok = nk_script_write(nm, icon, code, len, path, sizeof(path));
    free(text);
    if (!ok) {
        snprintf(err, errn, "The app can't be written to the card.");
        return -1;
    }
    snprintf(name, name_n, "%s", nm);
    ESP_LOGI(TAG, "app %s installata: %s (%u byte)", nm, path, (unsigned) len);
    return 0;
}

/* ---------------------------------------------------------------- la guida per Claude */

static const char GUIDE[] =
    "You write apps for Nucleo, a tiny handheld computer with a 240x320 touch screen (portrait) and a font that "
    "shows plain ASCII only. Apps are written in NucleoScript, a small subset of JavaScript run by an interpreter "
    "with about 12 KB of memory. Write small, simple, robust apps that work on the first try.\n"
    "\n"
    "REPLY FORMAT. Reply with exactly these three parts and nothing else:\n"
    "NAME: <the app name: 1 to 16 letters, digits or spaces>\n"
    "ICON: <7 hex bytes: a 7x7 pixel icon, one byte per row from the top, bit 6 (0x40) is the leftmost pixel>\n"
    "```js\n"
    "<the whole program>\n"
    "```\n"
    "\n"
    "LANGUAGE (only these features exist):\n"
    "- Numbers are 32-bit floats (about 7 digits; integers are exact up to 16777216). Strings, true, false, null "
    "(undefined is the same as null), arrays, plain objects, functions.\n"
    "- let, const, var; function declarations; arrow functions (x => x * 2, (a, b) => { ... }); closures.\n"
    "- if/else, while, do/while, for (;;), for (const x of array), for (const key in object), switch, break, "
    "continue, return, the ternary ?:.\n"
    "- Operators: + - * / % ** ++ -- += -= *= /= %= == != === !== < <= > >= && || ! typeof in. == and === are "
    "the same (no type coercion).\n"
    "- Template strings: `Score: ${score}`.\n"
    "- NOT available: classes, this, new for your own types, try/catch/throw, async/await, Promise, regular "
    "expressions, destructuring, spread (...), default parameter values, getters/setters, labels, bitwise "
    "operators (& | ^ ~ << >>), Map, Set, Date (use date()), setTimeout/setInterval (use update(dt) and now()).\n"
    "- Arrays: length, a[i], push, pop, shift, unshift, slice, splice, indexOf, includes, join, reverse, concat, "
    "sort (with or without a compare function), map, filter, forEach, find, findIndex, some, every, reduce, fill. "
    "new Array(n) makes n nulls (use new Array(n).fill(0)).\n"
    "- Strings: length, s[i], charAt, charCodeAt, indexOf, lastIndexOf, includes, startsWith, endsWith, slice, "
    "substring, substr, split, trim, toUpperCase, toLowerCase, replace and replaceAll (plain text, no regex), "
    "repeat, padStart, padEnd; String.fromCharCode. Numbers: toFixed(digits), toString().\n"
    "- Math: floor ceil round abs sqrt sin cos tan asin acos atan atan2 exp log pow min max random trunc sign "
    "hypot PI E. Also parseInt, parseFloat, isNaN, Number(x), String(x), Boolean(x), Array.isArray, "
    "Number.isInteger, Object.keys, Object.values, JSON.stringify, JSON.parse.\n"
    "- Top-level declarations are global and can be used before the line that declares them. Assigning a "
    "variable that was never declared is an error: declare everything with let or const.\n"
    "\n"
    "THE APP. The system calls these functions if you define them:\n"
    "- start(): once, when the app opens.\n"
    "- update(dt): every frame (30 to 60 per second), before draw; dt is in seconds. Move and animate here.\n"
    "- draw(): every frame. Redraw the whole screen each time, starting with clear(). Drawing functions work only "
    "inside draw().\n"
    "- touch(type, x, y): type is \"down\", \"move\" or \"up\".\n"
    "- pause(): the app leaves the screen (save here). resume(): it comes back.\n"
    "\n"
    "DRAWING (x, y in pixels from the top-left corner; colors are numbers 0xRRGGBB):\n"
    "- clear(color): the whole screen (default BG).\n"
    "- rect(x, y, w, h, color, radius, alpha): radius and alpha are optional.\n"
    "- circle(x, y, r, color, alpha): centered on x, y.\n"
    "- line(x1, y1, x2, y2, color, width).\n"
    "- text(str, x, y, color, size, align): y is the TOP of the text. size: \"small\" (13 px tall), \"body\" (17, "
    "the default), \"title\" (22) or \"big\" (32). align: \"left\" (default), \"center\" (x is the middle) or "
    "\"right\" (x is the right edge). Returns the width. It does not wrap: use paragraph for long text.\n"
    "- paragraph(str, x, y, width, color, size, align): wraps the words inside width, returns the height used.\n"
    "- textWidth(str, size).\n"
    "- button(label, x, y, w, h, color): draws a button and returns true on the frame it is tapped. Call it inside "
    "draw and react right there: if (button(\"Reset\", 20, 240, 200, 44)) { score = 0; }. color is optional "
    "(default dark gray); the label is white or black to match.\n"
    "- tapped(x, y, w, h): true on the frame a tap lands in that area (cells, cards, custom buttons).\n"
    "- Colors: BG (black), CARD (0x161616), FILL (0x262626), TEXT (near white), DIM (gray, for secondary text), "
    "FAINT (dark gray), ACCENT (the user's accent color), RED, GREEN, BLUE, YELLOW, ORANGE, PURPLE, PINK, TEAL, "
    "WHITE, BLACK, GRAY, and rgb(r, g, b). Design for a black background: the system turns it into a light theme "
    "when the user chose Light mode.\n"
    "- W and H: the screen size (240 and 320). Keep buttons out of the bottom 28 pixels when you can (the system "
    "gesture to go home starts there).\n"
    "\n"
    "OTHER FUNCTIONS:\n"
    "- now(): seconds since the app started. date(): {year, month (1-12), day, hour, minute, second, weekday "
    "(0 = Sunday)}.\n"
    "- save(key, value): keeps any JSON value (up to 4 KB per key) across launches. load(key, fallback): the "
    "saved value or the fallback.\n"
    "- ask(title, initial, callback): one line of text from the on-screen keyboard; callback(text), text is null "
    "if cancelled. initial can be left out: ask(title, callback).\n"
    "- menu(title, items, callback): up to 10 short strings; callback(index), -1 if dismissed.\n"
    "- alert(title, message). confirm(title, message, callback): callback(true or false).\n"
    "- fetch(url, callback): HTTP or HTTPS GET; callback(body, status): body is a string up to 5 KB, or null on "
    "any error. Only free APIs that need no key. At most 2 at once. The network can be off: always handle null.\n"
    "- print(...): writes to the debug log. quit(): closes the app.\n"
    "\n"
    "STYLE:\n"
    "- Large touch targets (at least 40 px tall), a clear layout, few colors, a title near the top (y 12 to 16).\n"
    "- Small memory: no big arrays or long strings, don't create many objects on every frame.\n"
    "- Plain ASCII text only (no emoji, no accented letters).\n"
    "- It must work offline unless the user asked for online data.\n"
    "- If the request is vague, make good choices yourself; never ask questions in the reply.\n"
    "\n"
    "EXAMPLE:\n"
    "NAME: Counter\n"
    "ICON: 08 08 08 7F 08 08 08\n"
    "```js\n"
    "let count = load(\"count\", 0);\n"
    "\n"
    "function draw() {\n"
    "  clear();\n"
    "  text(\"Counter\", W / 2, 14, TEXT, \"title\", \"center\");\n"
    "  text(String(count), W / 2, 100, ACCENT, \"big\", \"center\");\n"
    "  if (button(\"+1\", 20, 180, 200, 48, ACCENT)) {\n"
    "    count++;\n"
    "    save(\"count\", count);\n"
    "  }\n"
    "  if (button(\"Reset\", 20, 236, 200, 44)) {\n"
    "    count = 0;\n"
    "    save(\"count\", count);\n"
    "  }\n"
    "}\n"
    "```\n";

const char *NFScriptGuide(void)
{
    return GUIDE;
}
