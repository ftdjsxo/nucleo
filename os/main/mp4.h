/*
 * Nucleo - lettura dei file MP4 (ISO BMFF)
 *
 * Solo quello che serve a riprodurre: dal box moov si ricavano, per la traccia
 * video (MJPEG) e per quella audio (AAC), la posizione nel file, la dimensione
 * e il tempo di ogni campione. Le tabelle stanno in PSRAM: 12 byte per campione,
 * un'ora di video a 30 fps con il suo audio occupa ~3 MB.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t count;
    uint32_t *off;          /* posizione nel file */
    uint32_t *size;         /* byte */
    uint32_t *pts;          /* tempo di presentazione, in unita' di timescale */
    uint32_t timescale;
    uint32_t skip;          /* unita' da saltare all'inizio (edit list: il priming dell'AAC) */
    uint32_t max_size;
} mp4_track_t;

enum { MP4_AUDIO_AAC, MP4_AUDIO_MP3 };

typedef struct {
    bool has_video, has_audio;
    uint8_t audio_codec;            /* MP4_AUDIO_AAC (AAC-LC) o MP4_AUDIO_MP3 */
    mp4_track_t video, audio;
    uint16_t width, height;         /* video codificato */
    uint32_t sample_rate;           /* audio */
    uint8_t channels;
    float duration;                 /* secondi */
    char title[64];                 /* dal tag ©nam, altrimenti vuoto */
} mp4_t;

/* Legge l'indice del file (fd aperto in lettura); false se non e' un MP4 MJPEG/AAC riproducibile */
bool mp4_open(int fd, mp4_t *m, char *err, int errlen);
void mp4_free(mp4_t *m);
/* durata dal solo mvhd, senza leggere le tabelle: per la libreria */
float mp4_probe_duration(int fd);

/* Secondi del campione i */
static inline double mp4_time(const mp4_track_t *t, uint32_t i)
{
    const int64_t u = (int64_t) t->pts[i] - t->skip;
    return (double) u / t->timescale;
}

/* Ultimo campione che inizia entro sec (0 se prima dell'inizio) */
uint32_t mp4_find(const mp4_track_t *t, double sec);
