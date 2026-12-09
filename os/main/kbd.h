/*
 * Nucleo - tastiera sullo schermo (password Wi-Fi, terminale)
 *
 * QWERTY a 10 tasti per riga (24 pixel sul vetro largo 240), maiuscole, due pagine di simboli:
 * copre l'ASCII stampabile, quello che i font sanno disegnare e che le password usano.
 * La pagina che la ospita la disegna in basso con kbd_draw e le passa i tocchi; il testo e'
 * in kbd_t.text. Al tasto invio kbd_touch restituisce KBD_DONE.
 */
#pragma once
#include <stdbool.h>
#include "motion.h"

#define KBD_H       172             /* altezza della tastiera, dal fondo del vetro */
#define KBD_MAX     64

enum { KBD_NONE, KBD_TYPED, KBD_DONE };

typedef struct {
    char text[KBD_MAX + 1];
    int len, max;
    int mode;                       /* 0 minuscole, 1 maiuscole, 2 numeri, 3 simboli */
    bool caps_lock;
    int pressed;                    /* tasto sotto il dito, -1 nessuno */
    float flash_t;                  /* l'ultimo tasto battuto si illumina un attimo */
    int flash;
    float now;
    int key;                        /* l'ultimo tasto: il carattere, 0x7F cancella, '\r' invio (terminale) */
    float press_t, rep_t;           /* cancella tenuto premuto: si ripete */
    bool repeating;
    uint8_t pressed_act;
} kbd_t;

void kbd_open(kbd_t *k, const char *initial, int max);
/* Torna quante volte il tasto cancella tenuto premuto ha cancellato in questo frame (gia' tolte da text) */
int kbd_frame(kbd_t *k, float now, float dt);
void kbd_draw(const kbd_t *k, float ox, float oy);
int kbd_touch(kbd_t *k, int phase, float x, float y);
