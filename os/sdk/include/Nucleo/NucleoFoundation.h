/*
 * NucleoFoundation - le basi del Nucleo SDK
 *
 * Oggetti con conteggio dei riferimenti (NFObject, NFClass), thread su cui mandare lavoro
 * (NFMainThread, NFUtilityThread, NFBackgroundThread), notifiche (NFNotificationCenter), file
 * (NFFileManager), dati spostabili (NFData), preferenze (NFUserDefaults) e il registro (NFLog).
 *
 * Memoria. In un'app .par malloc, calloc, realloc, free e NFAlloc usano la zona del processo: resta
 * sempre allo stesso indirizzo, anche quando l'app va in background e il sistema la mette nello swap
 * della microSD; al ritorno e' di nuovo li', con i puntatori validi. I blocchi grandi stanno in NFData:
 * sono spostabili, il sistema li parcheggia nello swap quando la RAM serve e li riporta quando
 * servono. NFDataBytes da' l'indirizzo di adesso, valido fino alla fine della callback in corso.
 */
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- oggetti */

typedef struct NFClass NFClass;

/* ogni oggetto comincia con questo */
typedef struct NFObject {
    const NFClass *isa;
    int32_t refs;
} NFObject;

struct NFClass {
    const char *name;
    const NFClass *super;
    size_t size;                            /* sizeof dell'istanza */
    void (*init)(void *self);               /* dopo l'azzeramento; la classe chiama quella della super */
    void (*dealloc)(void *self);            /* prima della liberazione; chiama quella della super */
};

extern const NFClass kNFObject;           /* la classe base */

void *NFAlloc(const NFClass *cls);          /* nuovo, a zero, un riferimento, init chiamata */
void *NFRetain(void *obj);
void NFRelease(void *obj);                  /* all'ultimo riferimento: dealloc e libera */
bool NFIsKindOf(const void *obj, const NFClass *cls);
const char *NFClassName(const void *obj);

/* ---------------------------------------------------------------- thread */

typedef void (*NFBlock)(void *ctx);

typedef struct {
    const char *name;
    /* mette fn in coda su questo thread; false se la coda e' piena */
    bool (*dispatch)(NFBlock fn, void *ctx);
    /* dopo ms millisecondi (sul thread principale: allineato ai frame) */
    bool (*dispatchAfter)(uint32_t ms, NFBlock fn, void *ctx);
    /* fn su questo thread, poi done sul thread principale */
    bool (*dispatchThen)(NFBlock fn, NFBlock done, void *ctx);
    bool (*isCurrent)(void);
} NFThread;

extern const NFThread NFMainThread;         /* la UI: mai attese qui */
extern const NFThread NFUtilityThread;      /* lavoro chiesto dall'utente: leggere, decodificare */
extern const NFThread NFBackgroundThread;   /* lavoro che puo' aspettare: indici, pulizie */

/* ---------------------------------------------------------------- notifiche */

typedef void (*NFObserverFn)(const char *name, void *object, void *ctx);

/* l'osservatore si chiama sul thread principale */
void NFNotificationObserve(const char *name, NFObserverFn fn, void *ctx);
void NFNotificationRemove(NFObserverFn fn, void *ctx);
void NFNotificationPost(const char *name, void *object);

/* del sistema */
#define NFStorageDidMountNotification "NFStorageDidMount"
#define NFStorageWillUnmountNotification "NFStorageWillUnmount"
#define NFMemoryWarningNotification "NFMemoryWarning"

/* ---------------------------------------------------------------- file */

typedef struct {
    uint32_t size;
    uint32_t modified;                      /* secondi dal 1970 */
    bool directory;
} NFFileInfo;

/* percorsi completi: la scheda e' in /sd */
bool NFFileExists(const char *path);
bool NFFileGetInfo(const char *path, NFFileInfo *out);
/* una chiamata per voce (niente "." e ".."): false da fn ferma; -1 se la cartella non si apre */
int NFFileListDirectory(const char *dir, bool (*fn)(const char *name, const NFFileInfo *info, void *ctx), void *ctx);
bool NFFileMakeDirectory(const char *path);
bool NFFileRemove(const char *path);        /* anche cartelle, con quello che contengono */
bool NFFileMove(const char *from, const char *to);
bool NFFileCopy(const char *from, const char *to);      /* anche cartelle; lento: da NFUtilityThread */
/* il nome dopo l'ultima "/", l'estensione dopo l'ultimo "." (senza punto, "" se non c'e') */
const char *NFPathName(const char *path);
const char *NFPathExtension(const char *path);

/* ---------------------------------------------------------------- dati */

typedef struct NFData NFData;

NFData *NFDataCreate(size_t length);                    /* a zero */
NFData *NFDataCreateWithContentsOfFile(const char *path, size_t max);   /* NULL se non si legge */
size_t NFDataLength(const NFData *d);
bool NFDataSetLength(NFData *d, size_t length);
/* l'indirizzo di adesso, valido fino alla fine della callback; NULL se sta tornando dallo swap */
void *NFDataBytes(NFData *d);
bool NFDataWriteToFile(NFData *d, const char *path);
/* NFData e' un NFObject: NFRetain / NFRelease */

/* ---------------------------------------------------------------- preferenze */

/* le chiavi sono dell'app (fino a 15 caratteri) */
int32_t NFDefaultsInt(const char *key, int32_t def);
void NFDefaultsSetInt(const char *key, int32_t v);
bool NFDefaultsString(const char *key, char *out, size_t n);
void NFDefaultsSetString(const char *key, const char *v);

/* ---------------------------------------------------------------- varie */

int64_t NFTimeMicros(void);
/* il blocco di RAM del sistema piu' grande che si puo' chiedere adesso (per NFData, immagini): chi
   sceglie una qualita' (foto, fotogrammi) la sceglie da qui */
size_t NFMemoryAvailable(void);
void NFLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif
