/*
 * Nucleo - matematica veloce per i cicli interni
 *
 * Sull'ESP32-S3 floorf, ceilf, fminf, sqrtf, expf e sinf sono chiamate di
 * libreria da decine o centinaia di istruzioni. Queste versioni inline usano
 * la conversione float->int dell'FPU (una istruzione) e approssimazioni
 * polinomiali con errore ben sotto la risoluzione del display.
 */
#pragma once
#include <stdint.h>

static inline int ffloor(float x)
{
    const int i = (int) x;
    return i - (x < (float) i);
}

static inline int fceil(float x)
{
    const int i = (int) x;
    return i + (x > (float) i);
}

static inline float fminf_(float a, float b)
{
    return a < b ? a : b;
}

static inline float fmaxf_(float a, float b)
{
    return a > b ? a : b;
}

/* 2^x per x in [-126, 126]: parte intera negli esponenti, frazione con un polinomio di 3o grado */
static inline float fexp2(float x)
{
    if (x < -126.0f) {
        return 0.0f;
    }
    const int i = ffloor(x);
    const float f = x - i;
    const float p = 1.0f + f * (0.6951786f + f * (0.2261336f + f * 0.0781062f));
    union { uint32_t u; float f; } v = { .u = (uint32_t) (i + 127) << 23 };
    return v.f * p;
}

static inline float fexp(float x)
{
    return fexp2(x * 1.4426950409f);
}

/* sin(x) con riduzione a [-pi, pi] e parabola corretta (errore < 0.001) */
static inline float fsin(float x)
{
    const float tp = 1.0f / 6.2831853f;
    x *= tp;
    x -= (float) ffloor(x + 0.5f);          /* x in [-0.5, 0.5) giri */
    float y = 8.0f * x - 16.0f * x * (x < 0 ? -x : x);
    y = 0.225f * (y * (y < 0 ? -y : y) - y) + y;
    return y;
}

static inline float fcos(float x)
{
    return fsin(x + 1.5707963f);
}

/* radice quadrata: stima dai bit dell'esponente e due passi di Newton */
static inline float fsqrt(float x)
{
    if (x <= 0) {
        return 0;
    }
    union { float f; uint32_t u; } v = { .f = x };
    v.u = 0x1FBD1DF5u + (v.u >> 1);
    float y = v.f;
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}
