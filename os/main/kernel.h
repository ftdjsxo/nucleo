/*
 * Nucleo - kernel: servizi a richiesta
 *
 * Il nucleo residente (runloop, display, touch, shell) resta sempre acceso. Il resto e' fatto di
 * servizi che prendono RAM solo mentre servono: uscita audio, poi rete e sessioni. Chi usa un
 * servizio lo acquisisce e lo rilascia; quando nessuno lo usa piu' il kernel lo ferma dopo un
 * po' (linger: un brano dopo l'altro non riaccende l'hardware) e la sua RAM torna libera.
 *
 * Sull'ESP32 il codice sta in flash e non si scarica: si gestisce la RAM (task, buffer, DMA).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct kservice {
    const char *name;
    uint32_t ram;                   /* RAM interna che prende acceso (byte, stima per i log) */
    uint32_t linger_ms;             /* resta acceso cosi' a lungo dopo l'ultimo rilascio */
    bool (*start)(void);            /* false se non parte (RAM): tutto quello che ha preso e' reso */
    void (*stop)(void);
    /* se c'e': true quando qualcuno l'ha appena chiesto ma la richiesta non e' ancora arrivata al servizio
       (la radio: wifi_use dalla UI): il kernel non lo spegne ne' per fare posto ne' a fine linger */
    bool (*wanted)(void);
    /* del kernel */
    int users;
    bool running;
    int64_t idle_since;
    struct kservice *next;
} kservice_t;

void k_init(void);

/*
 * Avvia il servizio se non gira e conta un utente; false se non e' partito. Puo' bloccare
 * qualche millisecondo (allocazioni, driver): non dal task della UI, che usa k_acquire_async.
 */
bool k_acquire(kservice_t *s);
void k_acquire_async(kservice_t *s);
void k_release(kservice_t *s);
void k_release_async(kservice_t *s);       /* dalla UI, dopo un k_acquire_async */
bool k_running(const kservice_t *s);
/* Standby: avvii e arresti dei servizi aspettano il risveglio (solo dal task che dorme) */
void k_freeze(bool on);

/*
 * Profili: due firmware nella flash, Grafica (senza radio, tutta la RAM per le animazioni) e Rete
 * (Wi-Fi e servizi di rete). Le librerie della radio prendono RAM fissa appena sono nel firmware,
 * e quella non si libera a caldo: per questo sono due immagini. Si passa dall'una all'altra con un
 * riavvio caldo: il pannello resta acceso con l'ultima immagine (lcd_warm_handover) e il nuovo
 * profilo riceve lo stato della shell (al massimo K_HANDOVER_MAX byte).
 */
typedef enum { K_GRAFICA = 0, K_RETE = 1 } k_profile_t;
#define K_HANDOVER_MAX 96

k_profile_t k_profile(void);
bool k_profile_available(k_profile_t p);   /* l'altro firmware e' nella flash */
/* Dal task della UI, a bus fermo: consegna lo stato e riavvia nell'altro profilo. Non torna se riesce. */
bool k_switch(k_profile_t p, const void *state, size_t n);
/* Dopo un riavvio caldo: lo stato consegnato dal profilo di prima (0 se l'avvio e' a freddo) */
size_t k_handover(void *state, size_t n);
