/*
 * Nucleo SDK - l'intestazione di un'app
 *
 *   #include <Nucleo/Nucleo.h>
 *
 *   NUCLEO_APP("Text", "\x7E\x42\x5A\x42\x5A\x42\x7E", "txt,md", 0, 16 * 1024);   // le entitlement
 *
 *   static void launched(const char *path, void *ctx) { ... NUIApplicationSetRootViewController(vc); }
 *   static const NUIApplicationDelegate app = { .didFinishLaunching = launched };
 *   void NUIMain(void) { NUIApplicationMain(&app, NULL); }
 *
 * Le entitlement stanno nel .par e il sistema le legge senza caricare l'app: il titolo e l'icona
 * (7 righe di 7 punti, bit 6 a sinistra, scritte come stringa di 7 byte) per la home e per File, le
 * estensioni dei file che l'app
 * apre (File le propone per quei file), le regole del processo e la memoria della zona.
 */
#pragma once
#include "NucleoFoundation.h"
#include "NucleoUI.h"
#include "NucleoMedia.h"

#ifdef __cplusplus
extern "C" {
#endif

/* regole del processo */
enum {
    NFProcessNoSwap = 1 << 0,           /* in background resta in RAM (chi suona, chi scarica) */
    NFProcessNoKill = 1 << 1,           /* il sistema non la chiude per fare posto ad altre */
    NFProcessPriority = 1 << 2,         /* ha la precedenza sugli altri processi */
    /* l'aspetto: senza nessuno dei due segue il tema del sistema (Impostazioni > Light mode) */
    NFProcessDarkAppearance = 1 << 3,   /* sempre scura (film, giochi, foto) */
    NFProcessLightAppearance = 1 << 4,  /* sempre chiara */
    /* il .par ha uno script NucleoScript al posto del codice (le app scritte da Claude): lo esegue il sistema */
    NFProcessScript = 1 << 5,
};

typedef struct {
    char magic[4];                      /* "NKM1" */
    char name[24];
    uint8_t icon[7];
    uint8_t flags;                      /* NFProcess* */
    char types[40];                     /* "txt,md,log" */
    uint32_t heap;                      /* byte per malloc oltre a globali e statiche */
    uint32_t sdk;                       /* la versione dell'SDK con cui e' compilata */
} NFManifest;

#define NUCLEO_SDK_VERSION 1

#define NUCLEO_APP(NAME, ICON7, TYPES, FLAGS, HEAP)                                                         \
    __attribute__((section(".nk_manifest"), used)) const NFManifest NucleoManifest = {                    \
        { 'N', 'K', 'M', '1' }, NAME, ICON7, FLAGS, TYPES, HEAP, NUCLEO_SDK_VERSION }

/* il punto d'ingresso: chiama NUIApplicationMain */
void NUIMain(void);

#ifdef __cplusplus
}
#endif
