/*
 * Nucleo - pagina Sync delle impostazioni (la disegna e la tocca la shell, ui.c)
 */
#pragma once
#include <stdbool.h>

void syncui_enter(void);                    /* accende rete e server */
void syncui_leave(void);                    /* li spegne */
bool syncui_running(char *ip, int n);       /* rete accesa (o in accensione) e il suo indirizzo */
void syncui_frame(float now, float dt);
void syncui_draw(float ox, float oy);
int syncui_touch(int phase, float x, float y);  /* 1 = indietro */
bool syncui_keyboard(void);                 /* tastiera aperta: i bordi non chiudono l'app */
