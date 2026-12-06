/*
 * Nucleo - altoparlante Spotify Connect (vedi speaker.h). Senza cspot nella build: solo lo stato.
 */
#include <stdio.h>
#include <string.h>
#include "speaker.h"

bool speaker_login(const char *access_token, const char *user)
{
    (void) access_token;
    (void) user;
    return false;
}

void speaker_logout(void)
{
}

void speaker_info(speaker_info_t *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->error, sizeof(out->error), "not in this firmware build");
}
