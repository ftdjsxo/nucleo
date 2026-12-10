/*
 * NucleoFoundation - le basi del Nucleo SDK
 *
 * Oggetti con conteggio dei riferimenti (NFObject, NFClass), thread su cui mandare lavoro
 * (NFMainThread, NFUtilityThread, NFBackgroundThread), notifiche (NFNotificationCenter), file
 * (NFFileManager), dati spostabili (NFData), preferenze (NFUserDefaults), la cartella dell'app in
 * /Library (NFLibrary), i segreti (NFKeychain) e il registro (NFLog).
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

/* ---------------------------------------------------------------- Library */

/*
 * La cartella dell'app sulla microSD: /Library/<App>/. Ci stanno il suo <App>.state (le preferenze, sotto)
 * e i file che le servono per funzionare: cache, documenti, conversazioni. I nomi sono relativi alla
 * cartella e possono avere sottocartelle ("Caches/foto.bin"), che si creano da sole.
 *
 * Cifrato o in chiaro lo sceglie l'app, file per file. NFLibraryEncrypted: AES-128 con una chiave di questo
 * dispositivo; resta leggibile dopo il riavvio, ma tolta la scheda il file non si legge altrove. In chiaro:
 * i byte come sono, leggibili dal computer. La lettura riconosce da sola un file cifrato; NFLibraryAppend
 * continua il file come e' gia'.
 *
 * Senza scheda (NFLibraryAvailable false) le funzioni falliscono: l'app rifa' i suoi file o ne fa a meno.
 * Bloccano per il trasferimento: da NFUtilityThread o NFBackgroundThread, mai dal thread principale.
 */
typedef enum { NFLibraryPlain = 0, NFLibraryEncrypted = 1 } NFLibraryProtection;

bool NFLibraryAvailable(void);
bool NFLibraryWrite(const char *name, const void *data, size_t n, NFLibraryProtection p);  /* crea o sostituisce */
bool NFLibraryAppend(const char *name, const void *data, size_t n);
int NFLibraryRead(const char *name, uint32_t offset, void *dst, size_t n);  /* byte letti, -1 se non c'e' */
int32_t NFLibrarySize(const char *name);                                       /* -1 se non c'e' */
bool NFLibraryRemove(const char *name);

/* ---------------------------------------------------------------- preferenze */

/*
 * Come le user defaults di iOS. Con la microSD stanno in /Library/<App>/<App>.state, righe "chiave=valore"
 * leggibili dal computer, o cifrate se l'app lo chiede con NFDefaultsSetProtection (vale per le scritture
 * successive); senza scheda nella flash. Si possono chiamare dal thread principale: il .state si legge una
 * volta e resta in RAM, le modifiche si scrivono in background. Le chiavi sono dell'app (fino a 15
 * caratteri, senza "=" ne' a capo). Niente segreti qui: per quelli c'e' NFKeychain.
 */
int32_t NFDefaultsInt(const char *key, int32_t def);
void NFDefaultsSetInt(const char *key, int32_t v);
bool NFDefaultsString(const char *key, char *out, size_t n);
void NFDefaultsSetString(const char *key, const char *v);
void NFDefaultsSetProtection(NFLibraryProtection p);

/* ---------------------------------------------------------------- portachiavi */

/* i segreti dell'app (token, password, chiavi): nella flash del dispositivo, mai sulla scheda. Chiavi fino a
   15 caratteri; NFKeychainSet con "" o NULL cancella. Scrivere nella flash ferma la UI per un attimo: solo
   quando il valore cambia davvero (un valore uguale non si riscrive) */
bool NFKeychainGet(const char *key, char *out, size_t n);
bool NFKeychainSet(const char *key, const char *v);

/* ---------------------------------------------------------------- rete */

/*
 * Richieste HTTP e HTTPS (i certificati delle autorita' note sono nel sistema). Ogni richiesta ha un task
 * suo: la risposta arriva a pezzi a data(), su quel task e con l'app come processo corrente, cosi' una
 * risposta lunga (uno stream) si analizza mentre arriva senza fermare la UI; quello che serve alla UI va al
 * thread principale con NFMainThread.dispatch. end() arriva sul thread principale, alla fine. Il Wi-Fi si
 * accende da solo per la richiesta. Quando l'app va in background le sue richieste si annullano (end non
 * arriva): al ritorno l'app sa da se' che cosa era rimasto a meta'.
 */
typedef struct NFHTTPRequest NFHTTPRequest;
typedef struct {
    /* il corpo a pezzi (con NFHTTPRequestSetBodyLength): riempie buf, al piu' cap byte, e dice quanti */
    size_t (*body)(NFHTTPRequest *r, char *buf, size_t cap, void *ctx);
    void (*response)(NFHTTPRequest *r, int status, void *ctx);              /* arrivate le intestazioni */
    void (*data)(NFHTTPRequest *r, const char *bytes, size_t n, void *ctx);  /* un pezzo della risposta */
    /* sul thread principale: error NULL se la risposta e' arrivata tutta ("NO WI-FI", "CONNECTION LOST"...) */
    void (*end)(NFHTTPRequest *r, int status, const char *error, void *ctx);
} NFHTTPHandler;

NFHTTPRequest *NFHTTPRequestCreate(const char *method, const char *url);   /* NFRelease quando non serve */
void NFHTTPRequestSetHeader(NFHTTPRequest *r, const char *name, const char *value);
bool NFHTTPRequestSetBody(NFHTTPRequest *r, const void *body, size_t n);    /* copiato */
void NFHTTPRequestSetBodyLength(NFHTTPRequest *r, size_t n);                /* il corpo lo da' handler.body */
bool NFHTTPRequestStart(NFHTTPRequest *r, const NFHTTPHandler *h, void *ctx);
void NFHTTPRequestCancel(NFHTTPRequest *r);     /* dopo: nessuna chiamata all'app, nemmeno end */
int NFHTTPRequestStatus(const NFHTTPRequest *r);

/* il Wi-Fi acceso finche' l'app lo vuole (una chat aperta: il primo messaggio parte subito); in background
   il sistema lo rende da solo */
void NFNetworkUse(bool on);
bool NFNetworkConnected(void);

/*
 * Gli eventi della rete: l'app registra un delegate e a ogni cambio di stato riceve la chiamata giusta,
 * sul thread principale e solo mentre e' davanti. Appena registrato arriva lo stato di adesso; tornando
 * dal background, quello di quel momento. isNegotiating: la radio si accende o si sta collegando (anche
 * dopo una caduta, quando ci riprova da sola); didLoseConnection: niente rete, con il motivo ("NO WI-FI",
 * "WRONG PASSWORD", "NOT FOUND"...). NULL toglie il delegate.
 */
typedef enum { NFNetworkStateDisconnected, NFNetworkStateNegotiating, NFNetworkStateConnected } NFNetworkState;
typedef struct {
    void (*didConnectToNetwork)(const char *network, void *ctx);
    void (*didLoseConnection)(const char *reason, void *ctx);
    void (*isNegotiating)(const char *network, void *ctx);
} NFNetworkDelegate;
void NFNetworkSetDelegate(const NFNetworkDelegate *delegate, void *ctx);
NFNetworkState NFNetworkGetState(void);

/*
 * Una pagina web sul dispositivo per mandargli un valore dal telefono o dal computer sulla stessa rete (una
 * chiave lunga, un indirizzo): titolo, spiegazione, un link e un campo nascosto. done arriva sul thread
 * principale con il valore, una volta sola, poi la pagina si chiude. NFWebFormAddress dice l'indirizzo da
 * aprire quando il Wi-Fi e' collegato. Attenzione: la pagina e' in HTTP semplice, sulla rete di casa.
 */
typedef void (*NFWebFormDone)(const char *value, void *ctx);
bool NFWebFormPresent(const char *title, const char *prompt, const char *link, NFWebFormDone done, void *ctx);
bool NFWebFormAddress(char *out, size_t n);
void NFWebFormDismiss(void);

/* ---------------------------------------------------------------- testo */

/* UTF-8 -> quello che i font di sistema disegnano (ASCII: a' -> a, apostrofi e virgolette curve, ... ),
   a capo compresi; out sempre terminata. Torna i byte di in consumati: una lettera spezzata in fondo (un
   testo che arriva a pezzi) resta per la volta dopo */
size_t NFTextToASCII(const char *in, size_t len, char *out, size_t n);

/* ---------------------------------------------------------------- app in NucleoScript */

/*
 * Le app che Claude scrive per il Nucleo: uno script in NucleoScript (un sottoinsieme di JavaScript) che il
 * sistema esegue, in un .par con NFProcessScript. NFScriptGuide: le istruzioni per il modello (formato della
 * risposta, linguaggio, funzioni), da mandare come system prompt. NFScriptInstall legge la risposta dal file
 * name della Library dell'app (testo in chiaro: "NAME: ...", "ICON: ...", il codice fra ```), compila il
 * codice, lo fa girare qualche frame senza schermo e lo installa in /sd/apps/Claude/<Nome>.par, nella home se
 * c'e' posto. Torna 0 se e' installata (il nome in name), 1 se il codice ha un errore (in err: da rimandare al
 * modello perche' lo corregga), -1 per un problema del dispositivo (niente scheda, memoria). Lenta (scheda,
 * compilazione): da NFUtilityThread.
 */
const char *NFScriptGuide(void);
int NFScriptInstall(const char *file, char *name, size_t name_n, char *err, size_t errn);

/* ---------------------------------------------------------------- varie */

int64_t NFTimeMicros(void);
/* il blocco di RAM del sistema piu' grande che si puo' chiedere adesso (per NFData, immagini): chi
   sceglie una qualita' (foto, fotogrammi) la sceglie da qui */
size_t NFMemoryAvailable(void);
void NFLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif
