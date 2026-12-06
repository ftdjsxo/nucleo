/*
 * Nucleo - rete per la sincronizzazione
 *
 * Sulla scheda: se e' salvata la Wi-Fi di casa ci si collega (12 s al massimo), altrimenti
 * Nucleo crea la sua rete NUCLEO-xxxx (WPA2, password mostrata sullo schermo, 192.168.4.1).
 * Nell'emulatore il Wi-Fi non esiste: con CONFIG_NUCLEO_NET_EMULATOR si usa la scheda di rete
 * emulata (OpenCores Ethernet di QEMU), il resto e' identico.
 * Accensione e spegnimento girano su un task loro: la UI non aspetta mai.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { NET_OFF, NET_STARTING, NET_AP, NET_STA, NET_ETH, NET_FAILED, NET_STOPPING } net_mode_t;

typedef struct {
    net_mode_t mode;
    char ip[16];
    char ssid[33];          /* rete a cui si e' collegati o rete creata */
    char pass[17];          /* password della rete creata (solo NET_AP) */
    bool tried_home;        /* la Wi-Fi di casa non ha risposto: si e' passati alla rete propria */
    char error[40];
} net_info_t;

void net_start(void);           /* pagina Sync: rete e server */
void net_stop(void);
void net_acquire(void);         /* app che va su internet: solo la rete */
void net_release(void);
bool net_online(void);          /* collegati a una rete con internet (Wi-Fi di casa o emulatore) */
void net_info(net_info_t *out);

/* Impostazioni in flash (NVS, spazio "nucleo"); un valore vuoto cancella la chiave */
bool cfg_get(const char *key, char *out, size_t n);
bool cfg_put(const char *key, const char *val);

/* Wi-Fi di casa salvata (NVS): ssid vuoto per dimenticarla */
bool net_set_home(const char *ssid, const char *pass);
void net_get_home(char ssid[33]);
