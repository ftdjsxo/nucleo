/*
 * Nucleo - server della sincronizzazione: la webapp (in flash, compressa) e la sua API
 * per la microSD. Contratto dell'API: os/web/README e tools/websim.py.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool busy;              /* un caricamento in corso */
    char name[48];          /* file in arrivo (o l'ultimo arrivato) */
    uint64_t done, total;   /* byte del file in arrivo */
    uint32_t files;         /* file ricevuti in questa sessione */
    uint32_t deleted;
    float last_request;     /* secondi dall'avvio dell'ultima richiesta: un browser e' collegato */
} sync_activity_t;

bool sync_server_start(void);
void sync_server_stop(void);
void sync_activity(sync_activity_t *out);
