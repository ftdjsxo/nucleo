/*
 * Nucleo - Wi-Fi del profilo Rete (ESP32, versione leggera)
 *
 * Solo client. Il driver e' un servizio del kernel (kernel.h): esiste fra un wifi_use(true) e
 * l'ultimo wifi_use(false), piu' un minuto, poi la sua RAM torna libera. Tutte le operazioni girano
 * su un task di rete (core 0): la UI chiede e legge lo stato pubblicato, non aspetta mai.
 * La rete scelta si salva nelle impostazioni (NVS "nucleo") e ci si ricollega da soli.
 * Nell'emulatore la radio non c'e': la rete e' la scheda Ethernet di QEMU, mostrata come una rete.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define WIFI_SCAN_MAX 12

typedef enum { WIFI_OFF, WIFI_IDLE, WIFI_CONNECTING, WIFI_CONNECTED, WIFI_FAILED } wifi_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;                    /* dBm */
    bool secure;
    bool saved;                     /* e' nel portachiavi: ci si collega senza chiedere la password */
} wifi_ap_t;

typedef struct {
    wifi_state_t state;
    char ssid[33];                  /* rete in uso, o quella salvata */
    char ip[16];
    char error[32];                 /* WRONG PASSWORD, NOT FOUND, ... */
    int8_t rssi;                    /* segnale della rete collegata (dBm), aggiornato ogni 3 s */
    bool scanning;
    int nap;
    wifi_ap_t ap[WIFI_SCAN_MAX];    /* l'ultima ricerca, dal segnale piu' forte */
    uint32_t ver;                   /* cambia a ogni aggiornamento */
} wifi_info_t;

void wifi_init(void);
void wifi_info(wifi_info_t *out);
void wifi_use(bool on);             /* chi usa la rete (pagina Wi-Fi, app): si accende e si collega */
void wifi_scan(void);
void wifi_join(const char *ssid, const char *pass);    /* nel portachiavi e si collega; pass NULL: quella salvata */
bool wifi_saved(const char *ssid);  /* la rete e' nel portachiavi (fino a 8 reti, nella flash) */
void wifi_forget(void);            /* toglie dal portachiavi la rete di adesso (e passa a un'altra salvata) */
/* Solo stato e segnale, senza copiare l'elenco delle reti: per la barra di stato, a ogni frame */
void wifi_brief(wifi_state_t *state, int8_t *rssi);
/* Standby: la radio si ferma (esp_wifi_stop) e poi riparte e si ricollega */
void wifi_standby(bool sleep);
void wifi_selftest(void);      /* solo nelle build di prova */
/* Per il centro di controllo: in piu' la rete (ssid, n >= 33) e l'errore (err, n >= 32) */
void wifi_status(wifi_state_t *state, int8_t *rssi, char *ssid, char *err);
