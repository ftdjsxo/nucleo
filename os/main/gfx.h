/*
 * Nucleo - motore grafico
 *
 * Ogni frame la UI ricostruisce una display list (modo immediato). La lista
 * viene confrontata con quella del frame precedente: solo il rettangolo che
 * contiene i comandi cambiati viene rasterizzato, a strisce, e inviato al
 * pannello mentre si disegna la striscia successiva.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "font.h"
#include "lcd.h"

#define GFX_W LCD_W
#define GFX_H LCD_H

/* RGB565 nativo */
#define RGB(r, g, b) ((uint16_t) ((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define HEX(h) RGB(((h) >> 16) & 0xff, ((h) >> 8) & 0xff, (h) & 0xff)

enum { ALIGN_LEFT = 0, ALIGN_CENTER = 1, ALIGN_RIGHT = 2 };

typedef struct {
    int16_t x0, y0, x1, y1;
} grect_t;

typedef struct {
    uint32_t cmds;          /* comandi nella lista */
    uint32_t dirty_px;      /* pixel ridisegnati */
    uint32_t render_us;     /* tempo CPU di rasterizzazione */
    uint32_t wait_us;       /* attesa del bus (buffer e finestra) */
    bool presented;
    uint32_t diff_cycles;   /* confronto delle liste */
    grect_t dirty;          /* zona riscritta */
    int64_t t_first_push;   /* primo pixel affidato alla DMA */
    uint32_t lat_window_us, lat_buf_us, lat_render_us;  /* fasi fino al primo invio */
} gfx_stats_t;

/* Chiamata prima di scrivere la zona cambiata (sincronizzazione con la scansione):
 * fase 0 prima della finestra sul pannello (bus libero), fase 1 subito prima della DMA */
void gfx_set_write_hook(void (*hook)(int phase, int x0, int y0, int x1, int y1));

void gfx_init(void);

/* Profilo: cicli CPU spesi per tipo di comando (1 rect, 2 dot, 3 text, 4 dottext, 5 doticon) */
extern uint32_t g_prof_cycles[8];

/* Costruzione della lista del frame */
void gfx_begin(void);
void gfx_clip(float x0, float y0, float x1, float y1);
void gfx_noclip(void);
void gfx_get_clip(int *x0, int *y0, int *x1, int *y1);   /* il ritaglio di adesso (per rimetterlo) */
void gfx_layer_alpha(float a);          /* moltiplica l'opacita' dei comandi successivi */
/*
 * Tema chiaro. Con gfx_set_light(true) i colori grigi dei comandi successivi si invertono (nero -> bianco,
 * testo chiaro -> scuro, i grigi delle schede -> grigi chiari); i colori veri (accento, verde, rosso) e i
 * pixel delle immagini (gfx_custom) restano. La shell lo accende per il sistema e lo cambia intorno a
 * un'app che forza il suo aspetto. gfx_set_base_light: il fondo delle strisce (bianco o nero).
 * gfx_invalidate: il prossimo frame si ridisegna tutto (dopo un cambio di tema).
 */
void gfx_set_light(bool on);
bool gfx_get_light(void);
void gfx_set_base_light(bool on);
void gfx_invalidate(void);
float gfx_get_layer_alpha(void);
/* Clip di base, in pixel interi: anche gfx_clip e gfx_noclip restano dentro questa zona */
void gfx_base_clip(int x0, int y0, int x1, int y1);
void gfx_base_noclip(void);

/* Rettangolo ad angoli continui (superellisse), coordinate sub-pixel */
void gfx_rect(float x, float y, float w, float h, float radius, uint16_t color, float alpha);
/* Punto (disco) di diametro d */
void gfx_dot(float cx, float cy, float d, uint16_t color, float alpha);
/* Testo Space Grotesk, y = linea di base; restituisce la larghezza */
float gfx_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha,
               int align, float tracking);
float gfx_text_width(const font_t *f, const char *s, float tracking);
/* Testo a matrice di punti 5x7: y = bordo superiore; ghost = opacita' dei punti spenti;
 * reveal 0..1 fa comparire i punti colonna per colonna (1 = tutto visibile) */
void gfx_dottext(float x, float y, float pitch, float dot, const char *s, uint16_t color, float alpha,
                 float ghost, int align, float reveal);
float gfx_dottext_width(const char *s, float pitch);
/* Testo a punti per lo schermo tenuto in orizzontale (ruotato a sinistra): scorre verso il
 * basso a partire da y, con la parte alta dei glifi sul lato x (le righe vanno verso x - 7 pitch) */
void gfx_dottext_vert(float x, float y, float pitch, float dot, const char *s, uint16_t color, float alpha, int align);
/* Icona 7x7 punti da una bitmap di 7 righe (bit 6 = colonna sinistra) */
void gfx_doticon(float x, float y, float pitch, float dot, const uint8_t rows[7], uint16_t color, float alpha);

/* Triangolo pieno; aa_edges: bit 0 lato v0-v1, bit 1 v1-v2, bit 2 v2-v0 con antialiasing.
 * I lati senza antialiasing (condivisi con altre facce) si allargano di mezzo pixel:
 * le facce adiacenti si sovrappongono e non lasciano fessure. */
void gfx_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint16_t color, float alpha,
             uint8_t aa_edges);

/* Disegno libero: fn scrive i pixel (formato del pannello) della zona [x0,x1)x[y0,y1) nel
 * buffer, dove il pixel (x, y) dello schermo e' buf[(y - by0) * stride + (x - bx0)].
 * version cambia quando il contenuto cambia (la diff confronta solo i comandi). */
typedef void (*gfx_custom_fn)(void *ctx, uint16_t *buf, int stride, int bx0, int by0,
                              int x0, int y0, int x1, int y1);
void gfx_custom(float x, float y, float w, float h, gfx_custom_fn fn, void *ctx, uint32_t version);
/* Per i comandi liberi: scurisce n pixel del buffer verso il nero con l'alfa di ognuno (0..32) */
void gfx_shade_span(uint16_t *p, int n, const uint8_t *a5);

/* Confronta con il frame precedente, disegna e invia; full = ridisegna tutto */
void gfx_present(bool full, gfx_stats_t *st);

/* Utilita' colore */
uint16_t gfx_mix(uint16_t a, uint16_t b, float t);
