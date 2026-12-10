/*
 * Nucleo SDK - le app .par incluse nel firmware (tabella generata da CMake: nk_bundled.c)
 */
#pragma once
#include <stdint.h>

typedef struct {
    const char *name;                   /* "Text": diventa /sd/apps/Text.par */
    const uint8_t *start, *end;
} nk_bundled_t;

extern const nk_bundled_t nk_bundled[];
extern const int nk_bundled_n;
