/*
 * Nucleo - pilota automatico (solo nella build di prova con NUCLEO_AUTOPILOT)
 */
#pragma once
#include <stdbool.h>
#include "board.h"

#define AUTOPILOT_MAX_SCENES 48

/* Riempie il tocco del frame dal copione; false quando il copione e' finito */
bool autopilot_touch(float now, touch_state_t *t);
int autopilot_scene(void);                 /* scena in corso, -1 prima dell'inizio */
const char *autopilot_scene_name(int k);
int autopilot_scene_count(void);
bool autopilot_done(void);
