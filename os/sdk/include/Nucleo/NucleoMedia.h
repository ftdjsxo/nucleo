/*
 * NucleoMedia - film del Nucleo SDK
 *
 * NMMovie legge un MP4 con video MJPEG (quello che prepara tools/mkmedia.sh e la sincronizzazione):
 * dal file tiene in RAM solo dove sta ogni fotogramma e quanto e' grande (8 byte l'uno, in un NFData
 * che va nello swap). NMPlayerView lo mostra: decodifica i fotogrammi su NFUtilityThread in due buffer
 * a turno (niente strappi), al ritmo del film, mentre la UI resta a 60 fps. Sull'ESP32 senza PSRAM
 * i fotogrammi sono a meta' risoluzione e 256 colori; l'audio non c'e'.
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
