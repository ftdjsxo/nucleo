/*
 * Nucleo - Spotify con le API ufficiali (Web API): cosa sta suonando e dove, comandi, volume,
 * scelta del dispositivo. L'audio esce dal dispositivo scelto (telefono, computer, casse Spotify
 * Connect), non da Nucleo. Il login lo fa la webapp di Sync (OAuth PKCE con il Client ID
 * dell'app sviluppatore dell'utente) e consegna il refresh token: da li' Nucleo fa da solo.
 * Tutte le richieste HTTPS girano su un task loro: la UI legge solo lo stato pubblicato.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "nucleo_cfg.h"

#if NUCLEO_FULL
#define SPOT_COVER 136              /* copertina quadrata, lato in pixel */
#define SPOT_COVER_BANDS 1
#else
/* ESP32: 32 KB in 4 fasce da 32 righe (8 KB l'una), nella IRAM se c'e' posto, a parole da 32 bit
   (spotify_lite.c): pezzi piccoli entrano anche nella RAM frammentata */
#define SPOT_COVER 128
#define SPOT_COVER_BANDS 4
#endif
#define SPOT_COVER_BAND_ROWS (SPOT_COVER / SPOT_COVER_BANDS)
#define SPOT_DEVICES 8
#define SPOT_THUMB 40               /* miniatura delle playlist */
#if NUCLEO_FULL
#define SPOT_PLAYLISTS 50           /* la prima voce e' "Liked Songs" */
#define SPOT_IMAGE_URL 256          /* i mosaici (copertine 2x2) hanno indirizzi di quasi 200 caratteri */
#else
/* ESP32 senza PSRAM (spotify_lite.c): meno playlist e niente miniature */
#define SPOT_PLAYLISTS 30
#define SPOT_IMAGE_URL 1
#endif

typedef struct {
    char name[64];
    char owner[32];
    char uri[72];
    char image[SPOT_IMAGE_URL];
    int tracks;
} spot_playlist_t;

typedef enum { SPOT_LOGGED_OUT, SPOT_OFFLINE, SPOT_CONNECTING, SPOT_IDLE, SPOT_ACTIVE, SPOT_ERROR } spot_status_t;

typedef struct {
    char id[44];
    char name[40];
    char type[16];                  /* Computer, Smartphone, Speaker, ... */
    bool active;
    int volume;                     /* -1 se non regolabile */
} spot_device_t;

typedef struct {
    spot_status_t status;
    char error[48];
    char user[48];
    bool premium;
    /* brano */
    bool playing;
    char title[96], artist[96], album[64];
    uint32_t progress_ms, duration_ms;
    int64_t sampled_us;             /* quando e' stato letto progress_ms (per farlo avanzare in locale) */
    bool shuffle;
    int repeat;                     /* 0 off, 1 contesto, 2 brano */
    char context_uri[72];           /* playlist o album da cui suona */
    /* dispositivo attivo e gli altri */
    char device[40];
    char device_type[16];
    int volume;
    int ndev;
    spot_device_t dev[SPOT_DEVICES];
    /* copertina: SPOT_COVER x SPOT_COVER RGB565 nell'ordine del pannello, NULL se non c'e' */
    const uint16_t *cover;
    const uint16_t *cover_band[SPOT_COVER_BANDS];  /* ESP32: le fasce (cover == cover_band[0]) */
    uint32_t cover_ver;
} spot_state_t;

enum { SPOT_PLAY, SPOT_PAUSE, SPOT_NEXT, SPOT_PREV, SPOT_SEEK, SPOT_VOLUME, SPOT_TRANSFER, SPOT_DEVICES_REFRESH,
       SPOT_SHUFFLE, SPOT_REPEAT, SPOT_PLAYLISTS_REFRESH, SPOT_PLAY_CONTEXT };

void spot_open(void);               /* l'app si apre: rete e richieste periodiche */
void spot_close(void);
void spot_state(spot_state_t *out);
void spot_cmd(int cmd, int arg);    /* arg: ms per SEEK, % per VOLUME, indice per TRANSFER e PLAY_CONTEXT */

/* Playlist dell'account (dopo SPOT_PLAYLISTS_REFRESH): elenco pubblicato, versione, errore */
typedef struct {
    const spot_playlist_t *list;
    int n;
    uint32_t ver;
    bool loading;
    char error[48];
} spot_playlists_t;
void spot_playlists(spot_playlists_t *out);
const uint16_t *spot_thumb(int i);              /* SPOT_THUMB x SPOT_THUMB, NULL se non ancora arrivata */
void spot_want_thumbs(int lo, int hi);          /* righe visibili: le loro miniature per prime */
/* la copertina si vede (il lettore e' sullo schermo)? Prima di dire di no la UI lascia i suoi puntatori:
   sull'ESP32 la copertina va nello swap (o si rende) mentre c'e' la lista e torna con il lettore */
void spot_cover_visible(bool on);

#if !NUCLEO_FULL
/* ESP32: dove aprire la pagina di login dal telefono ("http://192.168.1.23/"), false senza rete */
bool spot_login_url(char *out, int n);
#endif

/* login dalla webapp */
bool spot_login(const char *client_id, const char *refresh_token, const char *user, const char *product);
void spot_logout(void);
void spot_account(char client_id[64], char user[48], char product[16], bool *logged_in);
