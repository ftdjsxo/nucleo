/*
 * Nucleo - fisica del movimento (vedi motion.h)
 */
#include <math.h>
#include <string.h>
#include "motion.h"

#define TAU 6.28318530718f

void spring_params(spring_t *s, float response, float damping)
{
    const float w = TAU / response;
    s->k = w * w;
    s->c = 2.0f * damping * w;
}

void spring_init(spring_t *s, float x, float response, float damping)
{
    s->x = s->target = x;
    s->v = 0;
    spring_params(s, response, damping);
}

void spring_set(spring_t *s, float x)
{
    s->x = s->target = x;
    s->v = 0;
}

void spring_to(spring_t *s, float target)
{
    s->target = target;
}

bool spring_moving(const spring_t *s)
{
    return s->x != s->target || s->v != 0;
}

bool spring_step(spring_t *s, float dt)
{
    if (!spring_moving(s)) {
        return false;
    }
    /* Eulero semi-implicito a 480 Hz: stabile anche con molle rigide */
    const int n = (int) ceilf(dt * 480.0f);
    const float h = dt / (n > 0 ? n : 1);
    for (int i = 0; i < n; i++) {
        const float a = -s->k * (s->x - s->target) - s->c * s->v;
        s->v += a * h;
        s->x += s->v * h;
    }
    /* Quiete: sotto il mezzo centesimo di unita' e quasi ferma */
    const float scale = fabsf(s->target) > 1.0f ? fabsf(s->target) : 1.0f;
    if (fabsf(s->x - s->target) < 0.0005f * scale && fabsf(s->v) < 0.01f * scale) {
        s->x = s->target;
        s->v = 0;
        return false;
    }
    return true;
}

/* Bezier cubica (0,0)-(x1,y1)-(x2,y2)-(1,1): risolve x(u) = t con Newton, poi y(u) */
float bezier(float t, float x1, float y1, float x2, float y2)
{
    if (t <= 0) {
        return 0;
    }
    if (t >= 1) {
        return 1;
    }
    const float cx = 3 * x1, bx = 3 * (x2 - x1) - cx, ax = 1 - cx - bx;
    const float cy = 3 * y1, by = 3 * (y2 - y1) - cy, ay = 1 - cy - by;
    float u = t;
    for (int i = 0; i < 6; i++) {
        const float x = ((ax * u + bx) * u + cx) * u - t;
        const float dx = (3 * ax * u + 2 * bx) * u + cx;
        if (fabsf(x) < 1e-5f || fabsf(dx) < 1e-6f) {
            break;
        }
        u -= x / dx;
    }
    u = u < 0 ? 0 : (u > 1 ? 1 : u);
    return ((ay * u + by) * u + cy) * u;
}

float rubberband(float overshoot, float dim)
{
    /* UIScrollView: f(x) = (1 - 1 / (x * c / d + 1)) * d, c = 0.55 */
    const float c = 0.55f;
    const float s = overshoot < 0 ? -1.0f : 1.0f;
    const float x = fabsf(overshoot);
    return s * (1.0f - 1.0f / (x * c / dim + 1.0f)) * dim;
}

/* ------------------------------------------------------------ scroller */

#define DECEL_RATE  0.998f      /* UIScrollView.DecelerationRate.normal, per ms */

void scroller_init(scroller_t *s, float min, float max)
{
    memset(s, 0, sizeof(*s));
    s->min = min;
    s->max = max;
    spring_init(&s->bounce, 0, 0.55f, 1.0f);
}

void scroller_grab(scroller_t *s, float finger)
{
    s->dragging = true;
    s->bouncing = false;
    s->vel = 0;
    s->grab_pos = s->pos;
    s->grab_finger = finger;
}

void scroller_drag(scroller_t *s, float finger)
{
    /* posizione "vera" seguendo il dito, poi elastica oltre i bordi */
    float p = s->grab_pos - (finger - s->grab_finger);
    const float dim = 320.0f;
    if (p < s->min) {
        p = s->min + rubberband(p - s->min, dim);
    } else if (p > s->max) {
        p = s->max + rubberband(p - s->max, dim);
    }
    s->pos = p;
}

void scroller_release(scroller_t *s, float finger_velocity)
{
    s->dragging = false;
    s->vel = -finger_velocity;
    if (s->pos < s->min || s->pos > s->max) {
        s->bouncing = true;
        s->bounce.x = s->pos;
        s->bounce.v = s->vel;
        spring_to(&s->bounce, s->pos < s->min ? s->min : s->max);
    }
}

bool scroller_step(scroller_t *s, float dt)
{
    if (s->dragging) {
        return false;
    }
    if (s->bouncing) {
        const bool moving = spring_step(&s->bounce, dt);
        s->pos = s->bounce.x;
        s->vel = s->bounce.v;
        if (!moving) {
            s->bouncing = false;
            s->vel = 0;
        }
        return moving;
    }
    if (fabsf(s->vel) < 6.0f) {
        s->vel = 0;
        return false;
    }
    /* Integrale esatto di v(t) = v0 * rate^t_ms */
    const float ms = dt * 1000.0f;
    const float decay = powf(DECEL_RATE, ms);
    const float lnr = logf(DECEL_RATE);
    s->pos += (s->vel / 1000.0f) * (decay - 1.0f) / lnr;
    s->vel *= decay;
    if (s->pos < s->min || s->pos > s->max) {
        /* Oltre il bordo: la quantita' di moto passa alla molla del rimbalzo */
        s->bouncing = true;
        s->bounce.x = s->pos;
        s->bounce.v = s->vel;
        spring_to(&s->bounce, s->pos < s->min ? s->min : s->max);
    }
    return true;
}

/* ------------------------------------------------------------ velocita' */

void vtrack_reset(vtrack_t *v)
{
    memset(v, 0, sizeof(*v));
}

void vtrack_add(vtrack_t *v, float t, float x, float y)
{
    v->t[v->head] = t;
    v->x[v->head] = x;
    v->y[v->head] = y;
    v->head = (v->head + 1) % 8;
    if (v->n < 8) {
        v->n++;
    }
}

void vtrack_velocity(const vtrack_t *v, float *vx, float *vy)
{
    *vx = *vy = 0;
    if (v->n < 2) {
        return;
    }
    const int last = (v->head + 7) % 8;
    /* campione piu' vecchio entro 80 ms */
    int first = last;
    for (int i = 1; i < v->n; i++) {
        const int j = (last - i + 8) % 8;
        if (v->t[last] - v->t[j] > 0.08f) {
            break;
        }
        first = j;
    }
    const float dt = v->t[last] - v->t[first];
    if (dt < 0.008f) {
        return;
    }
    *vx = (v->x[last] - v->x[first]) / dt;
    *vy = (v->y[last] - v->y[first]) / dt;
}
