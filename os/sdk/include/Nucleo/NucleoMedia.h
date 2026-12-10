/*
 * NucleoMedia - film del Nucleo SDK
 *
 * NMMovie legge un MP4 con video MJPEG (quello che prepara tools/mkmedia.sh e la sincronizzazione):
 * del file tiene in RAM solo le intestazioni (~1 KB, qualunque sia la durata); dove sta ogni
 * fotogramma si legge dalle tabelle sulla scheda, a finestre, mentre il film va avanti.
 * NMPlayerView lo mostra: un task del sistema decodifica i fotogrammi in due buffer a turno (niente
 * strappi), al ritmo del film, saltando quelli che arriverebbero tardi; la UI resta a 60 fps. Sull'ESP32
 * senza PSRAM i fotogrammi sono a meta' risoluzione e 256 colori; l'audio non c'e'. In background
 * la vista si ferma e restituisce i fotogrammi da sola; tornando mostra di nuovo quello dov'era.
 */
#pragma once
#include "NucleoUI.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NMMovie NMMovie;             /* un NFObject */

/* apre e legge l'indice dei fotogrammi: lento (centinaia di ms), da NFUtilityThread. NULL se non e'
   un MP4 con video MJPEG */
NMMovie *NMMovieOpen(const char *path);
float NMMovieDuration(const NMMovie *m);    /* secondi */
float NMMovieFrameRate(const NMMovie *m);
int NMMovieWidth(const NMMovie *m);
int NMMovieHeight(const NMMovie *m);
uint32_t NMMovieFrameCount(const NMMovie *m);
bool NMMovieHasAudio(const NMMovie *m);     /* c'e' una traccia audio (che qui non suona) */

typedef struct NMPlayerView NMPlayerView;
typedef struct {
    void (*didFinish)(NMPlayerView *p, void *ctx);      /* arrivato in fondo */
} NMPlayerViewDelegate;
struct NMPlayerView {
    NUIView view;
    NMMovie *movie;
    const NMPlayerViewDelegate *delegate;
    void *ctx;
    bool landscape;                         /* girato di 90 gradi: si tiene la scheda di lato (in alto a destra) */
    /* del sistema */
    void *engine;
};
extern const NUIViewClass kNMPlayerView;
NMPlayerView *NMPlayerViewCreate(NUIRect frame);
void NMPlayerViewSetMovie(NMPlayerView *p, NMMovie *movie);   /* la vista tiene un riferimento */
void NMPlayerViewPlay(NMPlayerView *p);
void NMPlayerViewPause(NMPlayerView *p);
bool NMPlayerViewIsPlaying(const NMPlayerView *p);
void NMPlayerViewSeek(NMPlayerView *p, float seconds);
float NMPlayerViewPosition(const NMPlayerView *p);

#ifdef __cplusplus
}
#endif
