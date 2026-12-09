/*
 * Nucleo - Impostazioni > Data e ora (selettore a rotelle, picker.h)
 */
#pragma once
#include <stdbool.h>

void dtpage_enter(void);
void dtpage_leave(void);
void dtpage_frame(float now, float dt);
void dtpage_draw(float ox, float oy);
/* fasi come le app; vy = velocita' del dito al rilascio (px/s). 1 = indietro */
int dtpage_touch(int phase, float x, float y, float vy);
/* la riga delle impostazioni: "09 DEC 2026  14:32" */
bool dtpage_text(char *b, int n);
