/*
 * Nucleo - scheda microSD
 *
 * SDMMC a 4 bit sui pin della scheda Waveshare (CLK 16, CMD 15, D0 17, D1 18,
 * D2 13, D3 14), FAT montata in /sd. Il montaggio gira in background
 * all'avvio: le app chiedono lo stato e non aspettano mai la scheda.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SD_ROOT "/sd"

typedef enum {
    SD_PENDING,     /* montaggio in corso */
    SD_READY,
    SD_ABSENT,      /* nessuna scheda o non leggibile */
} sd_state_t;

void storage_init(void);            /* avvia il montaggio (non blocca) */
sd_state_t storage_state(void);
uint64_t storage_capacity(void);    /* byte, 0 se assente */

/* Notifica (sulla coda della UI) quando il montaggio finisce */
void storage_on_ready(void (*cb)(void));
