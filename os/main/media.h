/*
 * Nucleo - libreria e motore di riproduzione
 *
 * Un task "media" (core 1, sotto la UI) monta la scheda, legge la libreria e
 * decodifica l'audio di quello che suona: un brano MP3 della libreria o la
 * traccia AAC del video aperto. Il PCM va nel flusso del servizio audio,
 * che ha 2 s di anello: il decoder corre avanti e un frame lento della UI
 * non si sente mai. Tutte le chiamate da qui sono non bloccanti tranne
 * media_stop e media_play_source, che consegnano la sorgente in modo sincrono.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MEDIA_BANDS 12
#include "nucleo_cfg.h"
#if NUCLEO_FULL
#define MEDIA_MAX   64
#define MEDIA_MAX_VIDEO MEDIA_MAX
#define MEDIA_MAX_PHOTOS 256
#else
#define MEDIA_MAX   24          /* senza PSRAM le liste stanno in RAM interna: niente video ne' foto */
#define MEDIA_MAX_VIDEO 1
#define MEDIA_MAX_PHOTOS 1
#endif

/* Sorgente audio: decodifica in PCM mono, salta a un istante */
typedef struct asrc asrc_t;
struct asrc {
    int rate;
    double duration;
    int (*decode)(asrc_t *s, int16_t *mono, int max);   /* campioni, 0 a fine brano, <0 errore */
    bool (*seek)(asrc_t *s, double t);
    void (*close)(asrc_t *s);
    bool nomem;             /* il decoder non ha trovato la RAM: e' inutile passare al brano dopo */
};

typedef struct {
    char path[128];
    char title[48];         /* ASCII: i font coprono 32..126 */
    char artist[40];
    float duration;         /* secondi, 0 se non noto */
    uint16_t kbps;
} media_track_t;

typedef enum { MEDIA_IDLE, MEDIA_PLAYING, MEDIA_PAUSED, MEDIA_ENDED } media_state_t;

typedef struct {
    media_state_t state;
    bool music;             /* sta suonando un brano della libreria */
    int track;              /* indice del brano (anche fermo: l'ultimo scelto) */
    double pos, duration;   /* secondi */
    bool buffering;         /* in riproduzione ma il decoder non tiene il passo */
    bool nomem;             /* l'ultimo brano non e' partito: RAM interna insufficiente */
} media_status_t;

void media_init(void);

/* Libreria (pronta dopo il montaggio della scheda) */
bool media_library_ready(void);
uint32_t media_library_version(void);
int media_music_count(void);
const media_track_t *media_music(int i);
int media_video_count(void);
const media_track_t *media_video(int i);
int media_photo_count(void);
const media_track_t *media_photo(int i);   /* path; title = nome del file */
/* indice nella sua lista (kind: 0 musica, 1 video, 2 foto), -1 se non c'e' */
int media_find(const char *path, int *kind);
/* rilegge la scheda (dopo una sincronizzazione): la versione della libreria cambia */
void media_rescan(void);
void media_play_path(const char *path);

/* Musica */
void media_play_track(int i);
void media_toggle(void);
void media_pause(bool pause);
void media_next(void);
void media_prev(void);              /* oltre 3 s riparte dall'inizio, altrimenti il precedente */
void media_seek(double t);
void media_stop(void);              /* sincrona: al ritorno la sorgente e' chiusa */

/* Audio del video: il motore usa src finche' non viene fermato (poi chiama src->close) */
void media_play_source(asrc_t *src, bool paused);

void media_status(media_status_t *st);
/* Energia per banda (0..1, scala logaritmica) di cio' che esce ora dal buzzer */
void media_bands(float out[MEDIA_BANDS]);

/* UTF-8 o Latin-1 -> ASCII stampabile (é -> e), sempre terminata */
void media_fold(const char *in, bool latin1, char *out, int n);
/* per i testi lunghi a pezzi (NFTextToASCII): a capo compresi, torna i byte di in consumati */
size_t media_fold_text(const char *in, size_t len, char *out, size_t n);
