/*
 * Nucleo - emulatore di terminale (il sottoinsieme di xterm che usano shell, vim, less, htop, tmux)
 *
 * Griglia fissa di TERM_COLS x TERM_ROWS celle. Ogni cella e' un byte di carattere nel font del
 * terminale (font_mono.c: ASCII, Latin-1, linee e blocchi), i colori di primo piano e di sfondo
 * (16 colori: i 256 e quelli a 24 bit si avvicinano al piu' simile) e la sottolineatura.
 * term_feed legge i byte che arrivano dal server (UTF-8); le risposte che il terminale deve dare
 * (posizione del cursore, identita') escono dalla funzione reply. Nessun lock qui dentro: chi usa
 * il terminale da due task lo protegge.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "swap.h"

#define TERM_COLS   40
#define TERM_ROWS   26
#define TERM_CW     6               /* cella in pixel */
#define TERM_CH     11

enum { TA_UNDER = 1 };

typedef struct {
    uint8_t ch;                     /* glifo: 0x20..0xFF del font del terminale */
    uint8_t color;                  /* primo piano nei 4 bit bassi, sfondo in quelli alti */
    uint8_t attr;
} term_cell_t;

typedef void (*term_reply_fn)(void *ctx, const char *s, int n);

typedef struct {
    int cx, cy;
    uint8_t fg, bg, attr;
    bool bold, reverse;
    bool g0_dec, g1_dec, shift_out, origin, wrap;
} term_cursor_t;

typedef struct {
    term_cell_t *cells;             /* schermo attivo (TERM_ROWS * TERM_COLS) */
    term_cell_t *main, *alt;        /* principale e alternativo (vim, less: allocato mentre serve) */
    term_cursor_t c, saved;
    int top, bot;                   /* zona di scorrimento */
    bool cursor_on, app_cursor, autowrap, insert;
    uint8_t tabs[TERM_COLS];
    uint8_t last;                   /* ultimo glifo scritto (REP) */
    /* lettore delle sequenze */
    int state;
    int par[16], npar;
    char priv, inter;
    bool str_esc;
    uint32_t cp;
    int utf_left;
    uint16_t rowver[TERM_ROWS];     /* cresce quando la riga cambia: il disegno rifa' solo quelle */
    term_reply_fn reply;
    void *reply_ctx;
    bool parked, on_alt;            /* ibernato: gli schermi sono nello swap, cells e' NULL */
    swap_parked_t pmain, palt;
} term_t;

bool term_init(term_t *t, term_reply_fn reply, void *ctx);
void term_free(term_t *t);
/* App in background: gli schermi nello swap (cells NULL finche' non si risveglia). term_wake false:
   persi, il terminale torna vuoto */
bool term_hibernate(term_t *t);
bool term_wake(term_t *t);
void term_reset(term_t *t);
void term_feed(term_t *t, const uint8_t *d, int n);

/* Tasti che non sono caratteri: la sequenza da mandare (dipende dalla modalita' dei cursori) */
enum { TK_UP, TK_DOWN, TK_RIGHT, TK_LEFT, TK_HOME, TK_END, TK_PGUP, TK_PGDN };
int term_keyseq(const term_t *t, int key, char out[8]);

/* Glifi del font (font_mono.c) e colori della tavolozza nel formato del pannello */
extern const uint8_t term_font[224][33];
uint16_t term_rgb(int index);

/*
 * Disegno di una riga della griglia (in un gfx_custom): la riga row dello schermo del terminale con
 * l'angolo in alto a sinistra in (ox, oy); cur_x = colonna del cursore in questa riga, o -1.
 * cur_bg / cur_fg: colori del cursore (formato RGB565 normale).
 */
void term_raster_row(const term_t *t, int row, int ox, int oy, int cur_x, uint16_t cur_bg, uint16_t cur_fg,
                     uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1);
