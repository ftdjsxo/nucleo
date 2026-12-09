/*
 * Nucleo - rotella di un selettore (come le ruote di UIPickerView)
 *
 * Gli elementi stanno su un cilindro visto di fronte: il disegno proietta ogni riga di pixel sul
 * cilindro (le righe lontane dal centro si schiacciano e sfumano). Il dito la trascina 1:1; al
 * rilascio decelera come UIScrollView (0.998 al millisecondo) verso la riga piu' vicina al punto
 * in cui si fermerebbe, e ci arriva esatta. Lenta o toccata, si aggancia con una molla.
 * Le rotelle circolari (ore, minuti) girano senza fine; le altre si tendono oltre i bordi.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "font.h"
#include "motion.h"

#define PICK_ROW    32.0f               /* altezza di una riga al centro */
#define PICK_R      94.0f               /* raggio del cilindro: alto 2R */

#define PICK_MAXROWS    12          /* righe preparate per il disegno: mezzo giro di cilindro, pi*R/ROW + 2 */
#define PICK_MAXGLYPHS  5

typedef struct wheel wheel_t;
typedef struct {
    const font_glyph_t *g[PICK_MAXGLYPHS];
    int16_t gx[PICK_MAXGLYPHS];         /* x del glifo nella colonna, in pixel interi */
    uint8_t ng;
    uint32_t color;                     /* colore del testo, gia' "spread" */
} wheel_row_t;
typedef void (*wheel_label_fn)(const wheel_t *w, int i, char *b, int n);
typedef bool (*wheel_valid_fn)(const wheel_t *w, int i);

struct wheel {
    int n;
    bool loop;
    float x, w;                         /* colonna, in coordinate della pagina */
    int align;                          /* ALIGN_LEFT / CENTER / RIGHT, con il margine qui sotto */
    float pad;
    const font_t *font;
    wheel_label_fn label;
    wheel_valid_fn valid;               /* NULL: tutti validi; gli altri in grigio */
    uint32_t valid_ver;                 /* cambia quando cambia quali sono validi */
    void *ctx;
    /* moto, in elementi */
    float pos, vel;
    int mode;
    float grab_pos, grab_y, from, to, t;
    spring_t sp;
    bool caught;                        /* fermata dal dito mentre correva */
    int value;
    bool changed;
    /* disegno */
    int ox, oy;
    int k0, nrows;
    wheel_row_t rows[PICK_MAXROWS];
};

void wheel_init(wheel_t *w, int n, bool loop, int value);
void wheel_set(wheel_t *w, int value, bool animated);
bool wheel_moving(const wheel_t *w);
bool wheel_hit(const wheel_t *w, float x, float y, float cy);
void wheel_touch_begin(wheel_t *w);
void wheel_grab(wheel_t *w, float y);
void wheel_drag(wheel_t *w, float y);
void wheel_release(wheel_t *w, float vy);   /* px/s del dito */
void wheel_tap(wheel_t *w, float y, float cy);
bool wheel_step(wheel_t *w, float dt);      /* true se si muove */
void wheel_draw(wheel_t *w, float ox, float cy);
