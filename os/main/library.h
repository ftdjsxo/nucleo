/*
 * Nucleo - /Library sulla microSD
 *
 * Ogni app ha la sua cartella /Library/<App>/ quando c'e' la scheda: il suo <App>.state (le preferenze
 * di NFDefaults, come le user defaults di iOS) e i file che le servono per funzionare (cache,
 * conversazioni, immagini gia' pronte). Senza scheda le preferenze stanno nella flash e i file non ci
 * sono: chi li usa li rifa' o ne fa a meno.
 *
 * Cifrato o in chiaro lo sceglie chi scrive il file. Cifrato: AES-128 in modo CTR con una chiave del
 * dispositivo (nella flash, creata la prima volta), un nonce casuale per file e un controllo della chiave
 * nell'intestazione: resta valido dopo il riavvio, ma tolta la scheda non si legge altrove. In chiaro: i
 * byte cosi' come sono, leggibili dal computer. La lettura riconosce da sola un file cifrato. I segreti
 * (token, password, chiavi) non vanno qui: restano nella flash (NFKeychain, nf.c).
 *
 * Come lo swap, un file si apre solo per l'operazione: la scheda si puo' espellere fra una e l'altra, e
 * durante lo standby nessuna operazione parte. Le funzioni bloccano per il trasferimento: si chiamano da
 * un thread di lavoro, mai dalla UI. name puo' avere sottocartelle ("Caches/c17.rgb"): si creano da sole.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool lib_ready(void);                   /* scheda montata (e non in espulsione) */
/* crea o sostituisce il file (la vecchia versione resta finche' la nuova non e' intera) */
bool lib_write(const char *app, const char *name, const void *data, size_t n, bool encrypted);
/* in fondo al file, cifrato com'e' gia' il file; false se il file non c'e' */
bool lib_append(const char *app, const char *name, const void *data, size_t n);
/* i dati da off: i byte letti (meno di n alla fine), -1 se il file non c'e' o non si decifra. dst anche IRAM
   (indirizzo e misura multipli di 4) */
int lib_read(const char *app, const char *name, uint32_t off, void *dst, size_t n);
int32_t lib_size(const char *app, const char *name);    /* i byte dei dati, -1 se non c'e' */
bool lib_remove(const char *app, const char *name);
