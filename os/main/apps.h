/*
 * Nucleo - interfaccia delle app
 *
 * La shell apre l'app con lo zoom dal suo tile e le passa ogni frame il
 * tempo, i tocchi e l'origine della finestra (che si muove durante le
 * transizioni). Fasi del tocco: 0 inizio, 1 movimento, 2 fine di un tocco
 * breve, 3 fine di un trascinamento. Velocita' in px/s.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "gfx.h"
#include "font.h"

typedef struct {
    float x, y, w, h;
} frect_t;

/* Tema condiviso */
#define C_BG        0x0000
#define C_TILE      HEX(0x161616)
#define C_TILE2     HEX(0x262626)
#define C_TEXT      HEX(0xF4F4F4)
#define C_TEXT2     HEX(0x8E8E8E)
#define C_TEXT3     HEX(0x3C3C3C)
#define C_DARK      HEX(0x0B0B0B)

typedef struct {
    const char *name;
    const uint8_t *icon;            /* 7 righe di 7 punti */
    bool fullscreen;                /* senza barra di stato */
    bool landscape;                 /* si tiene in orizzontale: indicatore home sul lato sinistro */
    bool (*is_landscape)(void);     /* se c'e': orientamento che cambia con la pagina */
    void (*prepare)(void);          /* all'avvio, in background: il lavoro pesante una tantum */
    void (*open)(void);
    void (*close)(void);
    void (*frame)(float now, float dt);
    void (*draw)(float ox, float oy);
    void (*touch)(int phase, float x, float y, float vx, float vy);
    bool (*keyboard)(void);         /* se c'e' e dice true: tastiera aperta, i gesti dai bordi si spengono */
    /* se c'e' e dice false: lo stato dell'app non e' ancora in RAM (open non ha trovato posto). La shell
       non chiama frame, draw e touch, mostra l'attesa, libera RAM (nk_reclaim) e richiama open */
    bool (*ready)(void);
    /* se c'e' e dice true: comandi (pulsanti, tasti) arrivano fino in fondo. La chiusura dal bordo basso
       vuole allora due swipe, come iOS a schermo intero: il primo accende la barra (e il tocco resta
       all'app), il secondo entro 3 s chiude. Con la tastiera aperta (keyboard) e' sempre cosi' */
    bool (*defers_home)(void);
    /* l'aspetto (entitlement): 0 segue il tema del sistema, 1 sempre scura (Spotify, i giochi, i film), 2 sempre
       chiara */
    int8_t appearance;
} app_t;
enum { APPEARANCE_SYSTEM, APPEARANCE_DARK, APPEARANCE_LIGHT };

extern const app_t app_3d, app_water, app_piano, app_music, app_video, app_photos, app_files, app_spotify, app_terminal;
/* una sessione SSH aperta (termapp.c): lo standby non spegne la radio */
bool terminal_busy(void);

/* Apertura di un elemento da un'altra app (File): da chiamare prima di ui_switch_app */
void music_show_player(void);
bool music_is_open(void);           /* Musica e' davanti (la sua libreria non va nello swap) */
void video_open_path(const char *path);
void photos_open_path(const char *path);

/* Servizi della shell per le app */
uint16_t ui_accent(void);
uint32_t ui_accent_rgb(void);  /* 0xRRGGBB */
bool ui_reduce_motion(void);
bool ui_silent(void);         /* "Silent" nel centro di controllo */
/* Pulsante "indietro" (pillola con freccia a punti) in x, y (angolo in alto a sinistra): torna la larghezza */
#define UI_BACK_H 28.0f
float ui_draw_back(float x, float y, const char *label, float scale, float alpha);
/* testo piu' largo del suo spazio (righe di lista, pillole): finisce con "..." (Standard 5.5).
   ui_fit accorcia il buffer, ui_row_text disegna anche oltre il limite di un comando di testo */
void ui_fit(char *s, size_t cap, const font_t *f, float tracking, float max_w);
float ui_row_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha, float max_w);
/* Ora e data della home (per la schermata di blocco) */
void ui_clock_hm(int *hh, int *mm);
void ui_date_text(char *b, size_t n);
/* Chiude l'app aperta e apre questa al suo posto (dal frame successivo) */
void ui_switch_app(const app_t *app);
void ui_keep_awake(void);          /* come un tocco per il blocco automatico (un film che va) */
