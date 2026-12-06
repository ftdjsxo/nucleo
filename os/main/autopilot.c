/*
 * Nucleo - pilota automatico per le misure
 *
 * Nella build di prova (idf.py -B build-bench -D NUCLEO_AUTOPILOT=1 build) i
 * gesti non arrivano dal touch ma da questo copione, scandito dall'orologio
 * del firmware. Nell'emulatore con --bench il tempo e' quello virtuale, quindi
 * ogni passaggio cade sempre nello stesso frame: le misure per scena sono
 * ripetibili e non dipendono dal Mac. Il copione tocca tutte le app.
 */
#include <stddef.h>
#include "autopilot.h"
#include "lock.h"

enum { SCENE, TAP, SWIPE, LOCK, END };

typedef struct {
    float t;                /* secondi dall'avvio del copione */
    uint8_t kind;
    float x0, y0, x1, y1;
    float dur;              /* durata del contatto */
    const char *name;
} step_t;

#define S_(t, n)                     { t, SCENE, 0, 0, 0, 0, 0, n }
#define TAP_(t, x, y, d)             { t, TAP, x, y, x, y, d, NULL }
#define SWIPE_(t, x0, y0, x1, y1, d) { t, SWIPE, x0, y0, x1, y1, d, NULL }
#define LOCK_(t)                     { t, LOCK, 0, 0, 0, 0, 0, NULL }  /* come il pulsante BOOT */

static const step_t SCRIPT[] = {
    S_(0.0f, "avvio"),
    S_(2.5f, "home: lancio e rimbalzo"),
    SWIPE_(2.6f, 86, 280, 86, 60, 0.14f),
    SWIPE_(4.2f, 86, 60, 86, 300, 0.12f),

    S_(6.0f, "3D: apertura"),
    TAP_(6.0f, 45, 235, 0.08f),
    S_(7.0f, "3D punti: rotazione"),
    SWIPE_(7.6f, 40, 200, 130, 230, 0.40f),
    S_(9.5f, "3D punti: cambio forma"),
    TAP_(9.5f, 86, 170, 0.08f),
    S_(11.5f, "3D: pagina"),
    SWIPE_(11.5f, 150, 200, 20, 205, 0.11f),
    S_(12.5f, "3D solido"),
    TAP_(13.6f, 86, 170, 0.08f),
    SWIPE_(14.3f, 30, 220, 110, 200, 0.30f),
    S_(15.5f, "3D: pagina"),
    SWIPE_(15.5f, 150, 200, 20, 205, 0.11f),
    S_(16.5f, "3D onde"),
    TAP_(16.7f, 60, 230, 0.08f),
    TAP_(17.4f, 120, 150, 0.08f),
    S_(19.5f, "chiusura app"),
    SWIPE_(19.5f, 86, 316, 86, 120, 0.26f),

    S_(21.0f, "Water: apertura"),
    TAP_(21.0f, 127, 235, 0.08f),
    S_(22.2f, "Water: goccia"),
    TAP_(22.2f, 70, 120, 0.08f),
    S_(23.7f, "Water: scia"),
    SWIPE_(23.7f, 20, 200, 150, 260, 0.50f),
    S_(25.7f, "Water: ritorno alla calma"),
    S_(29.0f, "chiusura app"),
    SWIPE_(29.0f, 86, 316, 86, 120, 0.26f),

    S_(30.5f, "Piano: apertura"),
    TAP_(30.5f, 45, 300, 0.08f),
    S_(31.5f, "Piano: note e glissando"),
    TAP_(31.6f, 50, 285, 0.35f),
    TAP_(32.1f, 50, 235, 0.35f),
    TAP_(32.6f, 50, 184, 0.35f),
    SWIPE_(33.2f, 50, 290, 50, 110, 0.90f),
    TAP_(34.4f, 140, 272, 0.30f),
    S_(35.0f, "chiusura app"),
    SWIPE_(35.0f, 86, 316, 86, 120, 0.26f),

    S_(36.5f, "home: scorrimento lento"),
    SWIPE_(36.5f, 86, 300, 86, 40, 1.50f),
    SWIPE_(38.0f, 86, 300, 86, 60, 0.20f),  /* in fondo di sicuro: la home e' piu' lunga di quanto scorre piano */
    S_(38.6f, "Settings: apertura"),
    TAP_(38.6f, 127, 195, 0.08f),
    S_(39.8f, "Settings: scroll"),
    SWIPE_(39.8f, 86, 270, 86, 100, 0.16f),
    SWIPE_(40.8f, 86, 90, 86, 280, 0.16f),
    S_(42.0f, "chiusura app"),
    SWIPE_(42.0f, 86, 316, 86, 120, 0.26f),
    S_(43.5f, "centro di controllo"),
    SWIPE_(43.5f, 86, 4, 86, 230, 0.35f),
    SWIPE_(44.6f, 40, 63, 150, 63, 0.60f),
    SWIPE_(45.6f, 86, 300, 86, 60, 0.26f),
    S_(46.8f, "Glyph"),
    TAP_(46.8f, 45, 120, 0.08f),
    TAP_(48.0f, 40, 80, 0.06f),
    SWIPE_(48.3f, 30, 150, 150, 250, 0.50f),
    TAP_(49.0f, 130, 60, 0.06f),
    S_(50.5f, "chiusura app"),
    SWIPE_(50.5f, 86, 316, 86, 120, 0.26f),

    /* Musica e video dalla microSD (run/media.img): la home e' in fondo, Music in alto a sinistra */
    S_(52.0f, "Music: apertura"),
    TAP_(52.0f, 45, 50, 0.08f),
    S_(54.0f, "Music: avvio brano"),
    TAP_(54.0f, 86, 71, 0.08f),
    S_(55.5f, "Music: riproduzione"),
    S_(59.5f, "Music: brano successivo"),
    TAP_(59.5f, 136, 280, 0.08f),
    S_(61.5f, "Music: pausa e ripresa"),
    TAP_(61.5f, 86, 280, 0.08f),
    TAP_(62.5f, 86, 280, 0.08f),
    S_(63.5f, "Music: salto nel brano"),
    SWIPE_(63.5f, 40, 222, 120, 222, 0.50f),
    S_(65.0f, "Music: libreria"),
    SWIPE_(65.0f, 40, 160, 150, 160, 0.30f),
    S_(66.5f, "chiusura app"),
    SWIPE_(66.5f, 86, 316, 86, 120, 0.26f),
    S_(68.0f, "home con la musica"),
    SWIPE_(68.0f, 86, 120, 86, 300, 0.30f),
    SWIPE_(69.0f, 86, 300, 86, 60, 0.26f),
    S_(70.5f, "Video: apertura"),
    TAP_(70.5f, 127, 50, 0.08f),
    TAP_(71.3f, 86, 71, 0.08f),             /* il primo video della libreria */
    S_(72.0f, "Video: riproduzione"),
    S_(78.0f, "Video: comandi"),
    TAP_(78.0f, 120, 40, 0.08f),
    S_(80.0f, "Video: pausa e ripresa"),
    TAP_(80.0f, 89, 160, 0.08f),
    TAP_(81.5f, 89, 160, 0.08f),
    S_(82.5f, "Video: trascinamento"),
    SWIPE_(82.5f, 25, 70, 25, 200, 0.90f),
    S_(84.0f, "Video: dopo il salto"),
    S_(88.0f, "Video: video successivo"),
    TAP_(88.0f, 120, 40, 0.08f),
    TAP_(88.6f, 89, 228, 0.08f),
    S_(89.5f, "Video: secondo video"),
    S_(96.0f, "chiusura app"),
    SWIPE_(96.0f, 4, 160, 150, 160, 0.30f),

    /* Foto (con le foto di esempio in /photos): la home torna in cima, Photos e' a destra */
    S_(97.5f, "home: ritorno in cima"),
    SWIPE_(97.5f, 86, 120, 86, 300, 0.30f),
    S_(99.0f, "Photos: apertura"),
    TAP_(99.0f, 127, 300, 0.08f),
    S_(100.0f, "Photos: miniature"),
    S_(102.0f, "Photos: visore"),
    TAP_(102.0f, 30, 75, 0.08f),
    S_(103.5f, "Photos: scorrimento"),
    SWIPE_(103.5f, 150, 160, 20, 160, 0.25f),
    SWIPE_(104.6f, 150, 160, 20, 160, 0.25f),
    S_(106.0f, "Photos: girata"),
    TAP_(106.0f, 86, 200, 0.06f),
    TAP_(106.2f, 86, 200, 0.06f),
    S_(108.0f, "chiusura app"),
    SWIPE_(108.0f, 4, 160, 150, 160, 0.30f),

    /* Schermata di blocco (il copione ha il codice 1234): nuvola, tastierino, sblocco */
    S_(110.0f, "Lock: blocco"),
    LOCK_(110.0f),
    S_(110.6f, "Lock: nuvola di punti"),
    S_(113.0f, "Lock: verso il codice"),
    SWIPE_(113.0f, 86, 300, 86, 120, 0.25f),
    S_(114.2f, "Lock: codice"),
    TAP_(114.4f, 38, 172, 0.08f),
    TAP_(114.8f, 86, 172, 0.08f),
    TAP_(115.2f, 134, 172, 0.08f),
    TAP_(115.6f, 38, 210, 0.08f),
    S_(115.7f, "Lock: sblocco"),
    { 117.5f, END, 0, 0, 0, 0, 0, NULL },
};

#define NSTEPS (sizeof(SCRIPT) / sizeof(SCRIPT[0]))

static struct {
    bool started, done;
    float t0;
    size_t next;            /* prossimo passo da attivare */
    int gesture;            /* passo del contatto in corso, -1 nessuno */
    int scene;
    uint32_t seq;
    bool was_down;
} A = { .gesture = -1, .scene = -1 };

static const char *s_names[AUTOPILOT_MAX_SCENES];
static int s_nscenes;

bool autopilot_touch(float now, touch_state_t *t)
{
    if (A.done) {
        return false;
    }
    if (!A.started) {
        A.started = true;
        A.t0 = now;
    }
    const float ts = now - A.t0;
    while (A.next < NSTEPS && SCRIPT[A.next].t <= ts) {
        const step_t *s = &SCRIPT[A.next];
        if (s->kind == SCENE) {
            /* le scene con lo stesso nome condividono la riga dei risultati */
            int k = 0;
            while (k < s_nscenes && s_names[k] != s->name) {
                k++;
            }
            if (k == s_nscenes && s_nscenes < AUTOPILOT_MAX_SCENES) {
                s_names[s_nscenes++] = s->name;
            }
            A.scene = k < AUTOPILOT_MAX_SCENES ? k : AUTOPILOT_MAX_SCENES - 1;
        } else if (s->kind == END) {
            A.done = true;
        } else if (s->kind == LOCK) {
            lock_now();
        } else {
            A.gesture = (int) A.next;
        }
        A.next++;
    }
    bool down = false;
    float x = 0, y = 0;
    if (A.gesture >= 0 && !A.done) {
        const step_t *g = &SCRIPT[A.gesture];
        const float k = (ts - g->t) / g->dur;
        if (k <= 1.0f) {
            const float c = k < 0 ? 0 : k;
            down = true;
            x = g->x0 + (g->x1 - g->x0) * c;
            y = g->y0 + (g->y1 - g->y0) * c;
        } else {
            A.gesture = -1;
            x = g->x1;
            y = g->y1;
        }
    }
    if (down || A.was_down) {
        A.seq++;
    }
    A.was_down = down;
    t->down = down;
    t->x = down ? x : t->x;
    t->y = down ? y : t->y;
    t->rx = t->x;               /* i campioni del copione sono gia' all'istante del frame */
    t->ry = t->y;
    t->t_us = (int64_t) (now * 1e6f);
    t->seq = A.seq;
    return !A.done;
}

int autopilot_scene(void)
{
    return A.scene;
}

const char *autopilot_scene_name(int k)
{
    return k >= 0 && k < s_nscenes ? s_names[k] : "";
}

int autopilot_scene_count(void)
{
    return s_nscenes;
}

bool autopilot_done(void)
{
    return A.done;
}
