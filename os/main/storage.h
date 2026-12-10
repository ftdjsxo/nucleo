/*
 * Nucleo - scheda microSD
 *
 * SDMMC a 4 bit sui pin della scheda Waveshare (CLK 16, CMD 15, D0 17, D1 18, D2 13, D3 14); sul
 * modulo ILI9341 in modo SPI, sul bus del touch. FAT montata in /sd. Il montaggio gira in background:
 * le app chiedono lo stato e non aspettano mai la scheda.
 *
 * A caldo: la scheda si puo' mettere e togliere con l'OS acceso. Un task la guarda ogni secondo
 * (sul modulo ILI9341, senza la linea "scheda presente", con un comando di reset quando manca e uno
 * di stato quando c'e'); montata, accende lo swap (swap.h). Prima di toglierla la si espelle
 * (Impostazioni, File): le app chiudono i file, lo swap si spegne, la FAT si smonta pulita.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SD_ROOT "/sd"

typedef enum {
    SD_PENDING,     /* montaggio in corso */
    SD_READY,
    SD_ABSENT,      /* nessuna scheda o non leggibile */
    SD_EJECTING,    /* espulsione chiesta: le app la lasciano, poi si smonta */
    SD_EJECTED,     /* espulsa e ancora nello slot: si puo' togliere */
} sd_state_t;

typedef enum {
    SD_EV_READY,    /* montata (anche all'avvio) */
    SD_EV_LEAVING,  /* sta per smontarsi, o e' gia' stata tolta: chiudere i file della scheda */
} sd_event_t;

void storage_init(void);            /* avvia il task della scheda (non blocca) */
sd_state_t storage_state(void);
bool storage_present(void);         /* montata o in montaggio: le app la aspettano */
uint64_t storage_capacity(void);    /* byte, 0 se assente */
/* il volume per le funzioni di FatFs ("0:"): nel profilo Rete la scheda non e' in /sd (niente POSIX) */
const char *storage_drive(void);

/* notifiche sul task della UI */
void storage_listen(void (*cb)(sd_event_t ev));

/*
 * Dalla UI: espelle (false se non c'e' una scheda montata). Le app chiudono i file subito; lo swap
 * smette di parcheggiare e aspetta fino a 2 s i blocchi in giro. Se restano dati parcheggiati da
 * chi e' ancora aperto l'espulsione si annulla: storage_eject_refused() per 3 s.
 */
bool storage_eject(void);
bool storage_eject_refused(void);
void storage_mount(void);           /* espulsa ma ancora nello slot: si rimonta */

/* standby (main.c): niente comandi alla scheda mentre l'ESP32 dorme; dallo stesso task on e off */
void storage_hold(bool on);
