/*
 * Nucleo come altoparlante Spotify Connect (cspot, non ufficiale e sperimentale)
 *
 * Spotify da fine 2025 nega la chiave audio a questi ricevitori per la maggior parte degli account:
 * il login riesce, la musica no. Resta come esperimento per gli account che la ricevono ancora.
 * Il login lo fa la webapp (token OAuth con il client ID desktop di Spotify, come librespot);
 * il ricevitore lo usa una volta e tiene le credenziali riutilizzabili che Spotify restituisce.
 */
#pragma once
#include <stdbool.h>

typedef enum { SPK_OFF, SPK_CONNECTING, SPK_READY, SPK_PLAYING, SPK_FAILED } speaker_state_t;

typedef struct {
    bool available;         /* compilato in questa build */
    bool logged_in;         /* ha le credenziali */
    char user[48];
    speaker_state_t state;
    char error[64];
} speaker_info_t;

bool speaker_login(const char *access_token, const char *user);
void speaker_logout(void);
void speaker_info(speaker_info_t *out);
