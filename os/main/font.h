#pragma once
#include <stdint.h>

/* Glifo 4 bpp: bitmap w*h nibble a partire da off; (xo, yo) = angolo in alto a sinistra
 * rispetto all'origine sulla linea di base; adv16 = avanzamento in 1/16 px */
typedef struct {
    uint32_t off;
    uint8_t w, h;
    int8_t xo, yo;
    uint16_t adv16;
} font_glyph_t;

typedef struct {
    const font_glyph_t *glyphs;     /* codici 32..126, poi il grado */
    const uint8_t *bits;
    int8_t ascent;
    int8_t descent;
    uint8_t line_h;
} font_t;

extern const font_t font_label, font_body, font_title, font_head;

#define FONT_DEGREE 127     /* carattere da usare per il simbolo dei gradi */
