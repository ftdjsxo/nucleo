/*
 * Nucleo - schermata di blocco e codice di 4 cifre
 *
 * Si blocca all'accensione, con il pulsante BOOT e dopo il tempo di inattivita' scelto nelle
 * impostazioni. Sblocco con uno scorrimento verso l'alto; se c'e' un codice, il tastierino.
 * Animazione: una nuvola 3D di punti (come l'app 3D) che ruota e respira, sale e si fa piccola sopra
 * il tastierino, pulsa a ogni cifra, trema rossa a un codice sbagliato ed esplode allo sblocco.
 * Lo stesso tastierino serve a impostare, cambiare e togliere il codice dalle impostazioni.
 * Il codice non si salva in chiaro: in NVS c'e' SHA-256 di un sale casuale e delle cifre.
 */
#pragma once
#include <stdbool.h>

void lock_init(void);
void lock_now(void);                /* blocca subito (pulsante BOOT, inattivita') */
bool lock_active(void);             /* prende i tocchi: bloccato, in sblocco o nella configurazione */
bool lock_covers(void);             /* copre tutto lo schermo: sotto non serve disegnare */
bool lock_just_unlocked(void);      /* vero una volta, al frame in cui finisce lo sblocco */
void lock_frame(float now, float dt);
void lock_draw(void);
void lock_touch(int phase, float x, float y, float vx, float vy);

/* impostazioni */
bool lock_has_pin(void);
void lock_setup(void);              /* imposta, cambia o togli il codice (tastierino sopra le impostazioni) */
int lock_autolock_s(void);          /* 0 = mai */
void lock_cycle_autolock(void);     /* mai -> 30 s -> 1 min -> 5 min -> mai */
void lock_set_test_pin(const char *pin);
/* la nuvola si ferma (prima dello standby) e riparte (dopo, a sistema pronto) */
void lock_motion(bool on);
void lock_skip(void);               /* dopo un cambio di profilo (kernel.h): la shell era gia' sbloccata */    /* solo per il copione del benchmark (in RAM) */
