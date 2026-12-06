/*
 * Nucleo - fisica del movimento
 *
 * Molle parametrizzate come in SwiftUI (response = periodo in secondi senza
 * smorzamento, damping = frazione di smorzamento critico), interrompibili in
 * qualunque momento conservando la velocita'. Rubber banding e decelerazione
 * dello scroll con le costanti di UIScrollView.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float x;        /* posizione */
    float v;        /* velocita' (unita'/s) */
    float target;
    float k, c;     /* rigidezza e smorzamento (massa 1) */
} spring_t;

void spring_init(spring_t *s, float x, float response, float damping);
void spring_params(spring_t *s, float response, float damping);
void spring_set(spring_t *s, float x);              /* salto senza animazione */
void spring_to(spring_t *s, float target);
bool spring_step(spring_t *s, float dt);            /* true se ancora in movimento */
bool spring_moving(const spring_t *s);

/* Curve di Bezier cubiche come in CSS/UIKit */
float bezier(float t, float x1, float y1, float x2, float y2);
#define EASE_IN_OUT(t)  bezier((t), 0.42f, 0.0f, 0.58f, 1.0f)
#define EASE_OUT(t)     bezier((t), 0.0f, 0.0f, 0.58f, 1.0f)
#define EASE_SMOOTH(t)  bezier((t), 0.25f, 0.1f, 0.25f, 1.0f)

/* Rubber banding di UIScrollView: offset oltre il bordo -> offset visibile */
float rubberband(float overshoot, float dimension);

/* Scroll con inerzia: decelerazione esponenziale, rimbalzo a molla sui bordi */
typedef struct {
    float pos, vel;             /* px, px/s */
    float min, max;
    bool dragging;
    bool bouncing;
    float grab_pos, grab_finger;
    spring_t bounce;
} scroller_t;

void scroller_init(scroller_t *s, float min, float max);
void scroller_grab(scroller_t *s, float finger);
void scroller_drag(scroller_t *s, float finger);
void scroller_release(scroller_t *s, float finger_velocity);
bool scroller_step(scroller_t *s, float dt);       /* true se in movimento */

/* Stima della velocita' del dito sugli ultimi ~80 ms */
typedef struct {
    float t[8], x[8], y[8];
    int n, head;
} vtrack_t;

void vtrack_reset(vtrack_t *v);
void vtrack_add(vtrack_t *v, float t, float x, float y);
void vtrack_velocity(const vtrack_t *v, float *vx, float *vy);    /* px/s */

static inline float lerpf(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline float clampf(float x, float lo, float hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float smoothstep(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0, 1);
    return t * t * (3 - 2 * t);
}
