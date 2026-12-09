/*
 * Nucleo - sincronizzazione con la scansione del pannello (vedi vsync.c)
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Misura la scansione con 45h; false se il pannello non risponde */
bool vsync_init(void);
bool vsync_ok(void);
float vsync_period_us(void);

/* Istante in cui iniziare il frame perche', dopo scene_us di costruzione della
 * scena, la scrittura parta davanti al fascio del refresh successivo */
int64_t vsync_frame_start(float scene_us);

/* Istante (us) in cui comincia la scrittura del frame corrente: e' a fase fissa
 * rispetto al refresh, quindi tra due frame passa sempre un periodo esatto.
 * Le animazioni usano questo orologio, non l'ora di risveglio del task. */
int64_t vsync_frame_time(void);

/* Prima di scrivere la zona [x0,x1) x [y0,y1): aspetta se la scansione la strapperebbe */
void vsync_wait_safe(int x0, int y0, int x1, int y1);

/* Dopo la scrittura: aggiorna le stime di latenza e di velocita' */
void vsync_write_done(int x0, int y0, int x1, int y1, int64_t t_first_push, int64_t t_done);

/* Diagnostica dell'ultima scrittura: linea all'ingresso, limiti, stime, attesa */
typedef struct {
    float s, a, b, w, l, wait_us;
    float rd_err;           /* ultima lettura della linea: scarto dalla previsione (linee) */
    int rd_line;
} vsync_diag_t;
const vsync_diag_t *vsync_diag(void);

/* Statistiche dall'ultima chiamata: errore medio di fase (linee), frame che hanno aspettato, attesa totale */
void vsync_stats(float *err_lines, int *waits, float *wait_ms, float *period_us);

/* Lettura della linea a bus libero e correzione della fase */
void vsync_correct(void);
/* Dopo lo sleep del pannello la scansione riparte da capo: si rimisura */
void vsync_resync(void);
/* Attesa precisa del task della UI, svegliata da un timer sul core 1 (non dipende dal core 0) */
void vsync_sleep_us(int64_t us);
