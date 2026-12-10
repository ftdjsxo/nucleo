/*
 * Nucleo - code di lavoro con priorita', come il main thread e le QoS di iOS
 *
 *   audio         core 0, prio 21  mixer: un buco nell'audio si sente piu' di un frame perso
 *   main          core 1, prio 20  il task della UI e nient'altro: input, coda main,
 *                                  animazioni, scena, disegno. Mai bloccato da altri.
 *   input         core 0, prio 19  touch: un tocco non aspetta mai il disegno
 *   render        core 0, prio 18  secondo disegnatore delle strisce (gfx.c)
 *   interactive   core 0, prio 16  lavoro che serve al frame successivo (es. simulazioni)
 *   utility       core 0, prio 8   lavoro atteso ma non legato al frame (es. sensori)
 *   background    core 0, prio 2   log, statistiche, manutenzione
 *
 * Il lavoro si accoda con i dati copiati dentro l'elemento (al massimo
 * RL_DATA_MAX byte): chi accoda non deve tenere vivo niente.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RL_PRIO_AUDIO       21
#define RL_PRIO_MAIN        20
#define RL_PRIO_INPUT       19
#define RL_PRIO_RENDER      20      /* il secondo disegnatore, sul core 0 (gfx.c): sopra tocco e lwIP, sotto l'audio */
#define RL_PRIO_INTERACTIVE 16
#define RL_PRIO_UTILITY     8
#define RL_PRIO_BACKGROUND  2

#define RL_DATA_MAX 240

/*
 * QOS_INTERACTIVE: calcoli brevi che la UI aspetta dentro il frame (la superficie di Water): niente I/O,
 * niente attese. QOS_UTILITY: il lavoro delle app e del sistema, scheda compresa (caricare, swap).
 * QOS_BACKGROUND: quello che puo' aspettare.
 */
typedef enum { QOS_INTERACTIVE, QOS_UTILITY, QOS_BACKGROUND, QOS_COUNT } qos_t;
typedef void (*rl_fn)(void *data);

void rl_init(void);

/* Accoda fn(copia di data) su una coda di sfondo; false se la coda e' piena */
bool rl_async(qos_t qos, rl_fn fn, const void *data, size_t size);

/* Accoda fn(copia di data) sul task della UI: gira all'inizio di un frame */
bool rl_main_async(rl_fn fn, const void *data, size_t size);

/* Dal task della UI: esegue il lavoro della coda main finche' c'e' tempo (fino a deadline_us) */
void rl_main_drain(int64_t deadline_us);

/* printf differito sulla coda background: il task della UI non scrive mai sulla console */
void rl_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
