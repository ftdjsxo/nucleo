/*
 * Nucleo - interfaccia (shell, centro di controllo, app)
 */
#pragma once
#include <stdbool.h>
#include "board.h"

typedef struct {
    float fps;          /* frame elaborati al secondo */
    float frame_ms;     /* medio, dall'inizio del frame alla fine della DMA */
    float frame_max_ms;
    float render_ms;    /* CPU di rasterizzazione per frame */
    float spi_pct;      /* occupazione del bus del display */
    int dropped;        /* tick a 60 Hz persi nell'ultimo secondo */
    int cmds;
} perf_t;

void ui_init(void);
/* Costruisce la display list del frame; dt in secondi */
void ui_frame(float now, float dt, const touch_state_t *touch);
void ui_set_perf(const perf_t *p);
/* Standby: la luce si e' spenta, il ciclo principale puo' dormire; poi si risveglia */
bool ui_standby_ready(void);
void ui_standby_wake(void);
void ui_standby_light(void);    /* la luce, dopo il primo fotogramma del risveglio */
