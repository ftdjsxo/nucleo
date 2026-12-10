/*
 * Nucleo - parcheggio sulla microSD ("swap" esplicito)
 *
 * L'ESP32 non ha memoria virtuale: non c'e' uno swap trasparente. Qui si parcheggiano a mano blocchi
 * di dati grandi e poco usati in un file della microSD e li si riprende quando servono; nel frattempo
 * la loro RAM e' libera. Le funzioni bloccano per il tempo del trasferimento: si chiamano da un task
 * di lavoro, mai dalla UI.
 *
 * Si accende da solo quando la scheda si monta (storage.c) e si spegne quando la si espelle o la si
 * toglie. Sulla scheda i dati sono cifrati con una chiave che vive solo in RAM, e ogni blocco e'
 * controllato al rientro (swap.c). swap_in() puo' sempre fallire (scheda tolta, blocco rovinato): chi
 * parcheggia deve saper rifare i suoi dati o farne a meno.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int16_t swap_id_t;              /* -1: niente */

bool swap_ready(void);                  /* acceso: scheda montata e file di swap pronto */
uint32_t swap_total_bytes(void);        /* 0 senza scheda */
uint32_t swap_used_bytes(void);
swap_id_t swap_out(const void *data, size_t n);
bool swap_in(swap_id_t id, void *dst, size_t n);   /* n = la dimensione parcheggiata */
void swap_drop(swap_id_t id);

/*
 * Ibernazione di un processo (kernel.h): un buffer allocato con heap_caps_malloc(n, caps) va nello
 * swap e la sua RAM si libera (*p = NULL); al risveglio torna in un blocco nuovo, *p e' l'indirizzo
 * nuovo (chi teneva altri puntatori dentro il blocco li ricalcola). false da swap_park: niente swap
 * (il blocco resta in RAM, *p non cambia); false da swap_unpark: dati persi (*p = NULL).
 * Anche IRAM: indirizzo e dimensione multipli di 4.
 */
typedef struct {
    swap_id_t id;
    size_t n;
    uint32_t caps;
} swap_parked_t;
bool swap_park(void **p, size_t n, uint32_t caps, swap_parked_t *pk);
bool swap_unpark(void **p, swap_parked_t *pk);

/* dal task della scheda (storage.c) */
void swap_attach(void);                 /* scheda montata: file pronto (lo crea la prima volta) */
bool swap_detach(void);                 /* prima di espellerla: niente parcheggi nuovi; false se ce ne sono */
void swap_reopen(void);                 /* espulsione annullata: si torna a parcheggiare */
void swap_lost(void);                   /* tolta senza espellerla: i blocchi parcheggiati sono persi */

/* il lucchetto dei trasferimenti della scheda (swap e /Library, library.c): lo standby (main.c) lo tiene
   mentre l'ESP32 dorme, perche' nessun trasferimento parta; dallo stesso task on e off */
void swap_hold(bool on);
/* totali dall'avvio: byte e microsecondi in uscita e in entrata */
void swap_stats(uint32_t *out_bytes, uint32_t *out_us, uint32_t *in_bytes, uint32_t *in_us);

/* prova (-D NUCLEO_SWAP_TEST=1): velocita' e buchi del touch, poi carico continuo in sottofondo */
void swap_selftest_start(void);
