/*
 * Nucleo - servizio audio
 *
 * Un'unica uscita: l'I2S0 in modo PDM sul GPIO del buzzer passivo. Il PDM e'
 * PWM ad alta frequenza generato dall'hardware a partire dai campioni PCM,
 * che arrivano in DMA: nessun lavoro della CPU per campione. Un task di
 * mixaggio ad alta priorita' (il "thread audio" di iOS) somma due sorgenti:
 *  - il flusso del lettore (musica, audio dei video): anello di campioni mono
 *    alla frequenza della sorgente, ricampionati a quella d'uscita;
 *  - la voce del piano: armoniche sintetizzate con inviluppo.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/*
 * Frequenza d'uscita: quella che l'hardware produce davvero. In PDM TX il driver
 * ESP-IDF tiene solo la parte intera del divisore di MCLK (riduce il rumore), quindi
 * il campionamento vale 160 MHz / (N * 1024): con N = 3 sono 52083,3 Hz esatti.
 * Chiedere 44100 darebbe comunque 52083 Hz, e la musica suonerebbe il 18% piu' acuta.
 */
#include "nucleo_cfg.h"
#if NUCLEO_BOARD_ILI9341
#define AUDIO_RATE_HZ 44100     /* ESP32: PDM TX dell'I2S0 con i divisori del driver */
#define AUDIO_RATE 44100.0f
#else
#define AUDIO_RATE_HZ 52083
#define AUDIO_RATE (160000000.0f / (3 * 1024))
#endif

void audio_init(void);

/*
 * Servizio a richiesta (kernel.h): I2S, DMA, anello e mixer esistono solo fra un'acquisizione e
 * il rilascio, piu' 3 s. Senza PSRAM sono 24 KB di RAM interna che tornano liberi. Dalla UI le
 * versioni asincrone; il flusso si apre solo dopo un'acquisizione riuscita.
 */
bool audio_acquire(void);
void audio_release(void);
void audio_acquire_async(void);
void audio_release_async(void);
void audio_set_mute(bool mute);
void audio_set_volume(float v);         /* 0..1 */

/* Flusso del lettore: apre a `rate` Hz (mono), scrive bloccando quando l'anello e' pieno */
void audio_stream_open(int rate);
int audio_stream_write(const int16_t *pcm, int n, int timeout_ms);
void audio_stream_pause(bool pause);   /* con dissolvenza di 5 ms: niente click */
bool audio_stream_paused(void);
/* il servizio audio e' acceso (qualcosa suona o ha appena suonato) */
bool audio_running(void);
void audio_stream_flush(void);          /* scarta quanto e' in coda (salti, cambi di brano) */
void audio_stream_close(void);
/* Campioni in coda non ancora suonati (0 = il flusso ha finito) */
uint32_t audio_stream_queued(void);
/* Campioni della sorgente gia' usciti dal buzzer dall'apertura */
double audio_stream_played(void);
/* Secondi di flusso gia' usciti dal buzzer: l'orologio a cui si aggancia il video */
double audio_stream_clock(void);
/* Livello recente del flusso 0..1 (per gli indicatori) */
float audio_stream_level(void);

/* Voce del piano */
void audio_tone_on(float freq);
void audio_tone_off(void);
