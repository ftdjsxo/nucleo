/*
 * Nucleo - emulatore di terminale (vedi term.h)
 *
 * Il lettore segue lo schema di VT500 (terra, ESC, CSI, stringhe OSC/DCS) e capisce le sequenze
 * che servono davvero: movimenti del cursore, cancellazioni, inserimenti e cancellazioni di righe e
 * caratteri, zona di scorrimento, schermo alternativo, colori, set grafico DEC delle linee.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "term.h"
#include "swap.h"

#define COLS TERM_COLS
#define ROWS TERM_ROWS
#define DEF_FG 7
#define DEF_BG 0

enum { S_GROUND, S_ESC, S_CSI, S_STR, S_CHARSET0, S_CHARSET1, S_SKIP1 };

/* tavolozza: i colori ANSI di un terminale moderno su fondo nero */
static const uint32_t PALETTE[16] = {
    0x000000, 0xE05555, 0x2DC97E, 0xE5D04A, 0x4C8EEA, 0xC66BD0, 0x2BB3CF, 0xD4D4D4,
    0x6A6A6A, 0xFF6E6E, 0x4CE39A, 0xFFF06A, 0x74A9FF, 0xE38AEB, 0x52D4EC, 0xFFFFFF,
};

static uint16_t rgb565(uint32_t c)
{
    return (uint16_t) (((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x1F));
}

uint16_t term_rgb(int i)
{
    return rgb565(PALETTE[i & 15]);
}

/* il colore della tavolozza piu' vicino (256 colori e 24 bit) */
static int nearest(int r, int g, int b)
{
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 16; i++) {
        const int dr = r - (int) (PALETTE[i] >> 16), dg = g - (int) ((PALETTE[i] >> 8) & 255),
                  db = b - (int) (PALETTE[i] & 255);
        const int d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

static int color256(int n)
{
    if (n < 16) {
        return n;
    }
    if (n < 232) {
        static const uint8_t LV[6] = { 0, 95, 135, 175, 215, 255 };
        n -= 16;
        return nearest(LV[n / 36], LV[(n / 6) % 6], LV[n % 6]);
    }
    const int v = 8 + (n - 232) * 10;
    return nearest(v, v, v);
}

/* ---------------------------------------------------------------- celle */

static term_cell_t *row_of(term_t *t, int y)
{
    return t->cells + y * COLS;
}

static void touch(term_t *t, int y0, int y1)
{
    for (int y = y0; y <= y1 && y < ROWS; y++) {
        if (y >= 0) {
            t->rowver[y]++;
        }
    }
}

static term_cell_t blank(const term_t *t)
{
    /* le cancellazioni usano lo sfondo corrente (come xterm) */
    return (term_cell_t) { ' ', (uint8_t) (DEF_FG | t->c.bg << 4), 0 };
}

static void clear_cells(term_t *t, int y, int x0, int x1)
{
    const term_cell_t b = blank(t);
    term_cell_t *r = row_of(t, y);
    for (int x = x0; x < x1 && x < COLS; x++) {
        if (x >= 0) {
            r[x] = b;
        }
    }
    touch(t, y, y);
}

static void clear_rows(term_t *t, int y0, int y1)
{
    for (int y = y0; y <= y1; y++) {
        clear_cells(t, y, 0, COLS);
    }
}

static void scroll_up(term_t *t, int top, int bot, int n)
{
    if (n <= 0 || top > bot) {
        return;
    }
    if (n > bot - top + 1) {
        n = bot - top + 1;
    }
    memmove(row_of(t, top), row_of(t, top + n), (size_t) (bot - top + 1 - n) * COLS * sizeof(term_cell_t));
    clear_rows(t, bot - n + 1, bot);
    touch(t, top, bot);
}

static void scroll_down(term_t *t, int top, int bot, int n)
{
    if (n <= 0 || top > bot) {
        return;
    }
    if (n > bot - top + 1) {
        n = bot - top + 1;
    }
    memmove(row_of(t, top + n), row_of(t, top), (size_t) (bot - top + 1 - n) * COLS * sizeof(term_cell_t));
    clear_rows(t, top, top + n - 1);
    touch(t, top, bot);
}

static void linefeed(term_t *t)
{
    if (t->c.cy == t->bot) {
        scroll_up(t, t->top, t->bot, 1);
    } else if (t->c.cy < ROWS - 1) {
        t->c.cy++;
    }
}

static void reverse_index(term_t *t)
{
    if (t->c.cy == t->top) {
        scroll_down(t, t->top, t->bot, 1);
    } else if (t->c.cy > 0) {
        t->c.cy--;
    }
}

static void put_glyph(term_t *t, uint8_t g)
{
    if (t->c.wrap) {
        t->c.wrap = false;
        if (t->autowrap) {
            t->c.cx = 0;
            linefeed(t);
        }
    }
    term_cell_t *r = row_of(t, t->c.cy);
    if (t->insert) {
        memmove(r + t->c.cx + 1, r + t->c.cx, (size_t) (COLS - 1 - t->c.cx) * sizeof(term_cell_t));
    }
    int fg = t->c.fg, bg = t->c.bg;
    if (t->c.bold && fg < 8) {
        fg += 8;                    /* grassetto: il colore brillante */
    }
    if (t->c.reverse) {
        const int k = fg;
        fg = bg;
        bg = k;
    }
    r[t->c.cx] = (term_cell_t) { g, (uint8_t) (fg | bg << 4), t->c.attr };
    t->rowver[t->c.cy]++;
    t->last = g;
    if (t->c.cx == COLS - 1) {
        t->c.wrap = true;           /* a capo rimandato al prossimo carattere, come xterm */
    } else {
        t->c.cx++;
    }
}

/* ---------------------------------------------------------------- caratteri */

/* set grafico DEC (ESC ( 0) per 0x5F..0x7E */
static const uint8_t DEC[32] = {
    ' ', 0x94, 0x8C, '>', '>', '<', '/', 0xB0, 0xB1, '/', '/', 0x85, 0x83, 0x82, 0x84, 0x8A,
    0x80, 0x80, 0x80, 0x80, 0x80, 0x86, 0x87, 0x89, 0x88, 0x81, 0x95, 0x96, 0x97, 0x98, 0xA3, 0xB7,
};

/* larghezza 2 sullo schermo (CJK, emoji): chi conta le colonne se lo aspetta */
static bool wide(uint32_t c)
{
    return (c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0xA4CF) || (c >= 0xAC00 && c <= 0xD7A3) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) || (c >= 0xFF00 && c <= 0xFF60) ||
           (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F300 && c <= 0x1FAFF) || (c >= 0x20000 && c <= 0x3FFFD);
}

static bool zero_width(uint32_t c)
{
    return (c >= 0x0300 && c <= 0x036F) || (c >= 0x200B && c <= 0x200F) || (c >= 0x20D0 && c <= 0x20FF) ||
           (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF;
}

/* un carattere Unicode nel glifo che piu' gli somiglia */
static uint8_t glyph_for(uint32_t c)
{
    if (c >= 0x20 && c < 0x7F) {
        return (uint8_t) c;
    }
    if (c >= 0xA0 && c <= 0xFF) {
        return (uint8_t) c;
    }
    if (c >= 0x2500 && c <= 0x257F) {
        switch (c) {
        case 0x2500: case 0x2501: case 0x2550: case 0x2504: case 0x2505: case 0x2508: case 0x2509:
        case 0x254C: case 0x254D: case 0x2574: case 0x2576: case 0x2578: case 0x257A: case 0x257C: case 0x257E:
            return 0x80;
        case 0x2502: case 0x2503: case 0x2551: case 0x2506: case 0x2507: case 0x250A: case 0x250B:
        case 0x254E: case 0x254F: case 0x2575: case 0x2577: case 0x2579: case 0x257B: case 0x257D: case 0x257F:
            return 0x81;
        case 0x250C: case 0x250D: case 0x250E: case 0x250F: case 0x2552: case 0x2553: case 0x2554: case 0x256D:
            return 0x82;
        case 0x2510: case 0x2511: case 0x2512: case 0x2513: case 0x2555: case 0x2556: case 0x2557: case 0x256E:
            return 0x83;
        case 0x2514: case 0x2515: case 0x2516: case 0x2517: case 0x2558: case 0x2559: case 0x255A: case 0x2570:
            return 0x84;
        case 0x2518: case 0x2519: case 0x251A: case 0x251B: case 0x255B: case 0x255C: case 0x255D: case 0x256F:
            return 0x85;
        default:
            break;
        }
        if (c >= 0x251C && c <= 0x2523) {
            return 0x86;
        }
        if (c >= 0x2524 && c <= 0x252B) {
            return 0x87;
        }
        if (c >= 0x252C && c <= 0x2533) {
            return 0x88;
        }
        if (c >= 0x2534 && c <= 0x253B) {
            return 0x89;
        }
        if ((c >= 0x253C && c <= 0x254B) || (c >= 0x256A && c <= 0x256C)) {
            return 0x8A;
        }
        if (c >= 0x255E && c <= 0x2560) {
            return 0x86;
        }
        if (c >= 0x2561 && c <= 0x2563) {
            return 0x87;
        }
        if (c >= 0x2564 && c <= 0x2566) {
            return 0x88;
        }
        if (c >= 0x2567 && c <= 0x2569) {
            return 0x89;
        }
        return '+';
    }
    if (c >= 0x2580 && c <= 0x259F) {
        if (c == 0x2580 || c == 0x2594) {
            return 0x8E;
        }
        if (c >= 0x2581 && c <= 0x2584) {
            return 0x8F;
        }
        if ((c >= 0x2585 && c <= 0x258B) || c == 0x2593) {
            return 0x8B;
        }
        if (c >= 0x258C && c <= 0x258F) {
            return 0x90;
        }
        if (c == 0x2590 || c == 0x2595) {
            return 0x91;
        }
        if (c == 0x2591) {
            return 0x8D;
        }
        return 0x8C;
    }
    if (c >= 0x2800 && c <= 0x28FF) {
        return c == 0x2800 ? ' ' : 0x8D;        /* braille dei grafici (btop): una trama */
    }
    switch (c) {
    case 0x2022: case 0x25CF: case 0x2219: case 0x25AA: return 0x92;
    case 0x2026: return 0x93;
    case 0x25C6: case 0x2666: return 0x94;
    case 0x2264: return 0x95;
    case 0x2265: return 0x96;
    case 0x03C0: return 0x97;
    case 0x2260: return 0x98;
    case 0x2190: case 0x25C0: case 0x25C2: return 0x99;
    case 0x2192: case 0x279C: case 0x27A4: case 0x25B6: case 0x25B8: return 0x9A;
    case 0x2191: case 0x25B2: return 0x9B;
    case 0x2193: case 0x25BC: return 0x9C;
    case 0x20AC: return 0x9D;
    case 0x2713: case 0x2714: case 0x2705: return 0x9E;
    case 0x2717: case 0x2718: case 0x274C: return 0x9F;
    case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032: return '\'';
    case 0x201C: case 0x201D: case 0x201E: case 0x2033: return '"';
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015: case 0x2212: return '-';
    case 0x2039: case 0x276E: return '<';
    case 0x203A: case 0x276F: return '>';
    case 0x25CB: case 0x25E6: return 'o';
    case 0x00D7: return 0xD7;
    case 0xE0B0: case 0xE0B2: return 0x8B;     /* separatori powerline: il blocco pieno nel colore */
    case 0xE0B1: return '>';
    case 0xE0B3: return '<';
    default: return '?';
    }
}

static void put_cp(term_t *t, uint32_t c)
{
    if (zero_width(c)) {
        return;
    }
    const bool dec = t->c.shift_out ? t->c.g1_dec : t->c.g0_dec;
    if (dec && c >= 0x5F && c <= 0x7E) {
        put_glyph(t, DEC[c - 0x5F]);
        return;
    }
    if (wide(c)) {
        put_glyph(t, 0x92);         /* due colonne: un punto e uno spazio */
        put_glyph(t, ' ');
        return;
    }
    put_glyph(t, glyph_for(c));
}

/* ---------------------------------------------------------------- comandi */

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void move_to(term_t *t, int x, int y)
{
    const int y0 = t->c.origin ? t->top : 0, y1 = t->c.origin ? t->bot : ROWS - 1;
    t->c.cx = clampi(x, 0, COLS - 1);
    t->c.cy = clampi(y, y0, y1);
    t->c.wrap = false;
}

static void reply(term_t *t, const char *s)
{
    if (t->reply) {
        t->reply(t->reply_ctx, s, (int) strlen(s));
    }
}

static void save_cursor(term_t *t)
{
    t->saved = t->c;
}

static void restore_cursor(term_t *t)
{
    t->c = t->saved;
    t->c.cx = clampi(t->c.cx, 0, COLS - 1);
    t->c.cy = clampi(t->c.cy, 0, ROWS - 1);
}

static void all_dirty(term_t *t)
{
    touch(t, 0, ROWS - 1);
}

static void alt_screen(term_t *t, bool on)
{
    if (on && t->cells == t->main) {
        if (!t->alt) {
            t->alt = heap_caps_malloc(ROWS * COLS * sizeof(term_cell_t), MALLOC_CAP_8BIT);
            if (!t->alt) {
                return;             /* senza memoria si resta sullo schermo principale */
            }
        }
        t->cells = t->alt;
        clear_rows(t, 0, ROWS - 1);     /* lo schermo alternativo parte sempre vuoto */
    } else if (!on && t->cells == t->alt) {
        t->cells = t->main;
        heap_caps_free(t->alt);     /* 3 KB: tornano liberi appena vim si chiude */
        t->alt = NULL;
    }
    all_dirty(t);
}

static void set_mode(term_t *t, bool on)
{
    for (int i = 0; i < (t->npar ? t->npar : 1); i++) {
        const int m = t->par[i];
        if (t->priv == '?') {
            switch (m) {
            case 1: t->app_cursor = on; break;
            case 6: t->c.origin = on; move_to(t, 0, on ? t->top : 0); break;
            case 7: t->autowrap = on; break;
            case 25: t->cursor_on = on; touch(t, t->c.cy, t->c.cy); break;
            case 47:
            case 1047: alt_screen(t, on); break;
            case 1048: on ? save_cursor(t) : restore_cursor(t); break;
            case 1049:
                if (on) {
                    save_cursor(t);
                    alt_screen(t, true);
                } else {
                    alt_screen(t, false);
                    restore_cursor(t);
                }
                break;
            default: break;     /* mouse, incolla fra parentesi, ...: non servono qui */
            }
        } else if (!t->priv && m == 4) {
            t->insert = on;
        }
    }
}

static void sgr(term_t *t)
{
    if (!t->npar) {
        t->par[0] = 0;
        t->npar = 1;
    }
    for (int i = 0; i < t->npar; i++) {
        const int p = t->par[i];
        if (p == 0) {
            t->c.fg = DEF_FG;
            t->c.bg = DEF_BG;
            t->c.attr = 0;
            t->c.bold = t->c.reverse = false;
        } else if (p == 1) {
            t->c.bold = true;
        } else if (p == 4) {
            t->c.attr |= TA_UNDER;
        } else if (p == 7) {
            t->c.reverse = true;
        } else if (p == 22) {
            t->c.bold = false;
        } else if (p == 24) {
            t->c.attr &= (uint8_t) ~TA_UNDER;
        } else if (p == 27) {
            t->c.reverse = false;
        } else if (p >= 30 && p <= 37) {
            t->c.fg = (uint8_t) (p - 30);
        } else if (p == 39) {
            t->c.fg = DEF_FG;
        } else if (p >= 40 && p <= 47) {
            t->c.bg = (uint8_t) (p - 40);
        } else if (p == 49) {
            t->c.bg = DEF_BG;
        } else if (p >= 90 && p <= 97) {
            t->c.fg = (uint8_t) (p - 90 + 8);
        } else if (p >= 100 && p <= 107) {
            t->c.bg = (uint8_t) (p - 100 + 8);
        } else if ((p == 38 || p == 48) && i + 1 < t->npar) {
            int col = -1;
            if (t->par[i + 1] == 5 && i + 2 < t->npar) {
                col = color256(t->par[i + 2]);
                i += 2;
            } else if (t->par[i + 1] == 2 && i + 4 < t->npar) {
                col = nearest(t->par[i + 2], t->par[i + 3], t->par[i + 4]);
                i += 4;
            }
            if (col >= 0) {
                if (p == 38) {
                    t->c.fg = (uint8_t) col;
                } else {
                    t->c.bg = (uint8_t) col;
                }
            }
        }
    }
}

static int par(const term_t *t, int i, int def)
{
    return i < t->npar && t->par[i] > 0 ? t->par[i] : def;
}

static void csi(term_t *t, char f)
{
    const int n = par(t, 0, 1);
    term_cell_t *r = row_of(t, t->c.cy);
    if (t->priv && f != 'h' && f != 'l' && f != 'c' && f != 'n') {
        return;
    }
    if (t->inter) {
        if (t->inter == '!' && f == 'p') {          /* DECSTR: reset leggero */
            t->cursor_on = t->autowrap = true;
            t->insert = t->app_cursor = t->c.origin = false;
            t->top = 0;
            t->bot = ROWS - 1;
            t->par[0] = 0;
            t->npar = 1;
            sgr(t);
        }
        return;                                     /* stile del cursore e simili */
    }
    switch (f) {
    case '@': {
        const int k = clampi(n, 0, COLS - t->c.cx);
        memmove(r + t->c.cx + k, r + t->c.cx, (size_t) (COLS - t->c.cx - k) * sizeof(term_cell_t));
        clear_cells(t, t->c.cy, t->c.cx, t->c.cx + k);
        break;
    }
    case 'A': move_to(t, t->c.cx, t->c.cy - n < t->top && t->c.cy >= t->top ? t->top : t->c.cy - n); break;
    case 'B': move_to(t, t->c.cx, t->c.cy + n > t->bot && t->c.cy <= t->bot ? t->bot : t->c.cy + n); break;
    case 'C': case 'a': move_to(t, t->c.cx + n, t->c.cy); break;
    case 'D': move_to(t, t->c.cx - n, t->c.cy); break;
    case 'E': move_to(t, 0, t->c.cy + n); break;
    case 'F': move_to(t, 0, t->c.cy - n); break;
    case 'G': case '`': move_to(t, n - 1, t->c.cy); break;
    case 'H': case 'f': {
        const int y0 = t->c.origin ? t->top : 0;
        move_to(t, par(t, 1, 1) - 1, y0 + n - 1);
        break;
    }
    case 'I':
        for (int k = 0; k < n; k++) {
            int x = t->c.cx + 1;
            while (x < COLS - 1 && !t->tabs[x]) {
                x++;
            }
            t->c.cx = x < COLS ? x : COLS - 1;
        }
        break;
    case 'Z':
        for (int k = 0; k < n; k++) {
            int x = t->c.cx - 1;
            while (x > 0 && !t->tabs[x]) {
                x--;
            }
            t->c.cx = x > 0 ? x : 0;
        }
        break;
    case 'J': {
        const int m = t->npar ? t->par[0] : 0;
        if (m == 0) {
            clear_cells(t, t->c.cy, t->c.cx, COLS);
            clear_rows(t, t->c.cy + 1, ROWS - 1);
        } else if (m == 1) {
            clear_rows(t, 0, t->c.cy - 1);
            clear_cells(t, t->c.cy, 0, t->c.cx + 1);
        } else if (m == 2 || m == 3) {
            clear_rows(t, 0, ROWS - 1);
        }
        break;
    }
    case 'K': {
        const int m = t->npar ? t->par[0] : 0;
        clear_cells(t, t->c.cy, m == 0 ? t->c.cx : 0, m == 1 ? t->c.cx + 1 : COLS);
        break;
    }
    case 'L':
        if (t->c.cy >= t->top && t->c.cy <= t->bot) {
            scroll_down(t, t->c.cy, t->bot, n);
            t->c.cx = 0;
        }
        break;
    case 'M':
        if (t->c.cy >= t->top && t->c.cy <= t->bot) {
            scroll_up(t, t->c.cy, t->bot, n);
            t->c.cx = 0;
        }
        break;
    case 'P': {
        const int k = clampi(n, 0, COLS - t->c.cx);
        memmove(r + t->c.cx, r + t->c.cx + k, (size_t) (COLS - t->c.cx - k) * sizeof(term_cell_t));
        clear_cells(t, t->c.cy, COLS - k, COLS);
        break;
    }
    case 'X': clear_cells(t, t->c.cy, t->c.cx, t->c.cx + n); break;
    case 'S': scroll_up(t, t->top, t->bot, n); break;
    case 'T': scroll_down(t, t->top, t->bot, n); break;
    case 'b':
        for (int k = 0; k < n && k < COLS * ROWS; k++) {
            put_glyph(t, t->last ? t->last : ' ');
        }
        break;
    case 'c':
        if (!t->priv) {
            reply(t, "\x1b[?1;2c");     /* VT100 con attributi */
        } else if (t->priv == '>') {
            reply(t, "\x1b[>0;10;0c");
        }
        break;
    case 'd': move_to(t, t->c.cx, (t->c.origin ? t->top : 0) + n - 1); break;
    case 'e': move_to(t, t->c.cx, t->c.cy + n); break;
    case 'g':
        if (!t->npar || t->par[0] == 0) {
            t->tabs[t->c.cx] = 0;
        } else if (t->par[0] == 3) {
            memset(t->tabs, 0, sizeof(t->tabs));
        }
        break;
    case 'h': set_mode(t, true); break;
    case 'l': set_mode(t, false); break;
    case 'm': sgr(t); break;
    case 'n':
        if (!t->priv && t->npar && t->par[0] == 5) {
            reply(t, "\x1b[0n");
        } else if (t->npar && t->par[0] == 6) {
            char b[24];
            snprintf(b, sizeof(b), "\x1b[%d;%dR", t->c.cy + 1 - (t->c.origin ? t->top : 0), t->c.cx + 1);
            reply(t, b);
        }
        break;
    case 'r': {
        const int top = par(t, 0, 1) - 1, bot = par(t, 1, ROWS) - 1;
        if (top < bot && bot < ROWS) {
            t->top = top;
            t->bot = bot;
        } else {
            t->top = 0;
            t->bot = ROWS - 1;
        }
        move_to(t, 0, t->c.origin ? t->top : 0);
        break;
    }
    case 's': save_cursor(t); break;
    case 'u': restore_cursor(t); break;
    case 't':
        if (t->npar && t->par[0] == 18) {
            char b[24];
            snprintf(b, sizeof(b), "\x1b[8;%d;%dt", ROWS, COLS);
            reply(t, b);
        }
        break;
    default: break;
    }
}

static void esc(term_t *t, uint8_t b)
{
    t->state = S_GROUND;
    switch (b) {
    case '[': t->state = S_CSI; t->npar = 0; t->par[0] = 0; t->priv = 0; t->inter = 0; break;
    case ']': case 'P': case '_': case '^': case 'X': t->state = S_STR; t->str_esc = false; break;
    case '(': t->state = S_CHARSET0; break;
    case ')': t->state = S_CHARSET1; break;
    case '*': case '+': case '#': case '%': case ' ': t->state = S_SKIP1; break;
    case '7': save_cursor(t); break;
    case '8': restore_cursor(t); break;
    case 'D': linefeed(t); break;
    case 'E': t->c.cx = 0; linefeed(t); break;
    case 'M': reverse_index(t); break;
    case 'H': t->tabs[t->c.cx] = 1; break;
    case 'c': term_reset(t); break;
    default: break;     /* ESC = / > (tastierino), ESC \ fuori da una stringa */
    }
}

static void control(term_t *t, uint8_t b)
{
    switch (b) {
    case '\b':
        if (t->c.cx > 0) {
            t->c.cx--;
        }
        t->c.wrap = false;
        break;
    case '\t': {
        int x = t->c.cx + 1;
        while (x < COLS - 1 && !t->tabs[x]) {
            x++;
        }
        t->c.cx = x < COLS ? x : COLS - 1;
        break;
    }
    case '\n': case '\v': case '\f': linefeed(t); t->c.wrap = false; break;
    case '\r': t->c.cx = 0; t->c.wrap = false; break;
    case 0x0E: t->c.shift_out = true; break;
    case 0x0F: t->c.shift_out = false; break;
    default: break;
    }
}

void term_feed(term_t *t, const uint8_t *d, int n)
{
    const int cy0 = t->c.cy;
    for (int i = 0; i < n; i++) {
        const uint8_t b = d[i];
        if (t->state == S_STR) {
            /* titoli della finestra e simili: si saltano fino a BEL o ESC \ */
            if (b == 0x07 || (t->str_esc && b == '\\')) {
                t->state = S_GROUND;
            } else if (b == 0x18 || b == 0x1A) {
                t->state = S_GROUND;
            }
            t->str_esc = b == 0x1B;
            continue;
        }
        if (b == 0x1B) {
            t->utf_left = 0;
            t->state = S_ESC;
            continue;
        }
        if (b == 0x18 || b == 0x1A) {
            t->state = S_GROUND;
            continue;
        }
        if (b < 0x20) {
            control(t, b);
            continue;
        }
        switch (t->state) {
        case S_ESC:
            esc(t, b);
            continue;
        case S_CHARSET0:
        case S_CHARSET1:
            if (t->state == S_CHARSET0) {
                t->c.g0_dec = b == '0';
            } else {
                t->c.g1_dec = b == '0';
            }
            t->state = S_GROUND;
            continue;
        case S_SKIP1:
            t->state = S_GROUND;
            continue;
        case S_CSI:
            if (b >= '0' && b <= '9') {
                if (!t->npar) {
                    t->npar = 1;
                }
                int *p = &t->par[t->npar - 1];
                *p = *p > 99999 ? *p : *p * 10 + (b - '0');
            } else if (b == ';' || b == ':') {
                if (!t->npar) {
                    t->npar = 1;
                }
                if (t->npar < 16) {
                    t->par[t->npar++] = 0;
                }
            } else if (b >= '<' && b <= '?') {
                t->priv = (char) b;
            } else if (b >= 0x20 && b <= 0x2F) {
                t->inter = (char) b;
            } else if (b >= 0x40 && b <= 0x7E) {
                csi(t, (char) b);
                t->state = S_GROUND;
            } else {
                t->state = S_GROUND;
            }
            continue;
        default:
            break;
        }
        /* testo, UTF-8 */
        if (b < 0x80) {
            t->utf_left = 0;
            if (b != 0x7F) {
                put_cp(t, b);
            }
        } else if (b < 0xC0) {
            if (t->utf_left) {
                t->cp = t->cp << 6 | (b & 0x3F);
                if (--t->utf_left == 0) {
                    put_cp(t, t->cp);
                }
            }
        } else if (b < 0xE0) {
            t->cp = b & 0x1F;
            t->utf_left = 1;
        } else if (b < 0xF0) {
            t->cp = b & 0x0F;
            t->utf_left = 2;
        } else if (b < 0xF5) {
            t->cp = b & 0x07;
            t->utf_left = 3;
        } else {
            put_cp(t, '?');
        }
    }
    /* la riga che il cursore lascia e quella dove arriva si ridisegnano */
    touch(t, cy0, cy0);
    touch(t, t->c.cy, t->c.cy);
}

/* ---------------------------------------------------------------- inizio e fine */

void term_reset(term_t *t)
{
    alt_screen(t, false);
    memset(&t->c, 0, sizeof(t->c));
    t->c.fg = DEF_FG;
    t->c.bg = DEF_BG;
    t->saved = t->c;
    t->top = 0;
    t->bot = ROWS - 1;
    t->cursor_on = t->autowrap = true;
    t->app_cursor = t->insert = false;
    t->state = S_GROUND;
    t->utf_left = 0;
    memset(t->tabs, 0, sizeof(t->tabs));
    for (int x = 8; x < COLS; x += 8) {
        t->tabs[x] = 1;
    }
    clear_rows(t, 0, ROWS - 1);
}

bool term_init(term_t *t, term_reply_fn reply_fn, void *ctx)
{
    memset(t, 0, sizeof(*t));
    t->main = heap_caps_malloc(ROWS * COLS * sizeof(term_cell_t), MALLOC_CAP_8BIT);
    if (!t->main) {
        return false;
    }
    t->cells = t->main;
    t->reply = reply_fn;
    t->reply_ctx = ctx;
    term_reset(t);
    return true;
}

void term_free(term_t *t)
{
    if (t->parked) {
        swap_drop(t->pmain.id);
        swap_drop(t->palt.id);
    }
    heap_caps_free(t->main);
    heap_caps_free(t->alt);
    memset(t, 0, sizeof(*t));
}

bool term_hibernate(term_t *t)
{
    if (t->parked) {
        return true;
    }
    const size_t sz = ROWS * COLS * sizeof(term_cell_t);
    t->on_alt = t->alt && t->cells == t->alt;
    const bool a = swap_park((void **) &t->main, sz, MALLOC_CAP_8BIT, &t->pmain);
    const bool b = !t->alt || swap_park((void **) &t->alt, sz, MALLOC_CAP_8BIT, &t->palt);
    if (!t->alt && t->palt.id >= 0) {
        t->palt.id = -1;
    }
    t->parked = true;
    t->cells = t->on_alt ? t->alt : t->main;      /* NULL se e' nello swap */
    return a && b;
}

bool term_wake(term_t *t)
{
    if (!t->parked) {
        return true;
    }
    bool ok = swap_unpark((void **) &t->main, &t->pmain);
    if (t->palt.id >= 0) {
        ok = swap_unpark((void **) &t->alt, &t->palt) && ok;
    }
    t->parked = false;
    if (!t->main) {
        /* persi: uno schermo vuoto, la sessione decide se andare avanti */
        t->main = heap_caps_calloc(ROWS * COLS, sizeof(term_cell_t), MALLOC_CAP_8BIT);
        heap_caps_free(t->alt);
        t->alt = NULL;
        t->on_alt = false;
        if (t->main) {
            t->cells = t->main;
            clear_rows(t, 0, ROWS - 1);
        }
    }
    t->cells = t->on_alt && t->alt ? t->alt : t->main;
    for (int r = 0; r < ROWS; r++) {
        t->rowver[r]++;                             /* si ridisegna tutto */
    }
    return ok && t->cells;
}

int term_keyseq(const term_t *t, int key, char out[8])
{
    static const char FIN[] = { 'A', 'B', 'C', 'D', 'H', 'F' };
    if (key <= TK_END) {
        out[0] = 0x1B;
        out[1] = t->app_cursor ? 'O' : '[';
        out[2] = FIN[key];
        return 3;
    }
    memcpy(out, key == TK_PGUP ? "\x1b[5~" : "\x1b[6~", 4);
    return 4;
}

/* ---------------------------------------------------------------- disegno */

static inline uint32_t spread(uint16_t c)
{
    return (c | (uint32_t) c << 16) & 0x07E0F81F;
}

static inline uint16_t unspread(uint32_t v)
{
    v &= 0x07E0F81F;
    return (uint16_t) (v | v >> 16);
}

void term_raster_row(const term_t *t, int row, int ox, int oy, int cur_x, uint16_t cur_bg, uint16_t cur_fg,
                               uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1)
{
    const term_cell_t *r = t->cells + row * COLS;
    const int ry0 = y0 > oy ? y0 : oy, ry1 = y1 < oy + TERM_CH ? y1 : oy + TERM_CH;
    if (ry0 >= ry1) {
        return;
    }
    int c0 = (x0 - ox) / TERM_CW, c1 = (x1 - ox + TERM_CW - 1) / TERM_CW;
    c0 = c0 < 0 ? 0 : c0;
    c1 = c1 > COLS ? COLS : c1;
    uint16_t lut[16];
    int lut_key = -1;
    for (int c = c0; c < c1; c++) {
        const term_cell_t *cell = &r[c];
        uint16_t fg, bg;
        int key;
        if (c == cur_x) {
            fg = cur_fg;
            bg = cur_bg;
            key = 0x10000;
        } else {
            fg = term_rgb(cell->color & 15);
            bg = term_rgb(cell->color >> 4);
            key = cell->color;
        }
        if (key != lut_key) {
            /* sedici sfumature fra sfondo e primo piano, nel formato del pannello */
            const uint32_t f = spread(fg), b = spread(bg);
            for (int a = 0; a < 16; a++) {
                const uint32_t w = (uint32_t) (a * 32 + 7) / 15;     /* 0..32 */
                lut[a] = __builtin_bswap16(unspread((f * w + b * (32 - w)) >> 5));
            }
            lut_key = key;
        }
        const uint8_t *g = term_font[(cell->ch < 0x20 ? 0x20 : cell->ch) - 0x20];
        const int px0 = ox + c * TERM_CW;
        const int sx0 = px0 > x0 ? px0 : x0, sx1 = px0 + TERM_CW < x1 ? px0 + TERM_CW : x1;
        for (int y = ry0; y < ry1; y++) {
            const int gy = y - oy;
            uint16_t *d = buf + (y - by0) * stride + (sx0 - bx0);
            if (gy == TERM_CH - 1 && (cell->attr & TA_UNDER)) {
                for (int x = sx0; x < sx1; x++) {
                    *d++ = lut[15];
                }
                continue;
            }
            const uint8_t *gr = g + gy * 3;
            for (int x = sx0; x < sx1; x++) {
                const int gx = x - px0;
                const uint8_t v = gr[gx >> 1];
                *d++ = lut[(gx & 1) ? (v & 15) : (v >> 4)];
            }
        }
    }
}
