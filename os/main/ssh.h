/*
 * Nucleo - client SSH 2 minimo (profilo Rete), sopra mbedTLS
 *
 * Quello che serve a un terminale, con la RAM di un ESP32: scambio chiavi curve25519-sha256,
 * chiavi host ecdsa-sha2-nistp256 o rsa-sha2-256/512 (mbedTLS non ha Ed25519), cifratura
 * aes128/256-gcm@openssh.com, login con password o con una chiave ECDSA P-256 di Nucleo, una
 * sessione con pty e shell. Il ri-scambio delle chiavi chiesto dal server e' gestito.
 * Funzioni bloccanti: le chiama un task di rete, mai la UI.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct ssh ssh_t;

/* dati del canale (l'uscita della shell) */
typedef void (*ssh_data_fn)(void *ctx, const uint8_t *data, int n);

ssh_t *ssh_new(void);
void ssh_free(ssh_t *s);

/* Connessione e scambio chiavi; 0 se riuscito, altrimenti un errore leggibile in ssh_error */
int ssh_connect(ssh_t *s, const char *host, int port);
/* chiave host del server: tipo ("ecdsa-sha2-nistp256") e impronta SHA256 in base64 come ssh-keygen -l */
void ssh_hostkey(const ssh_t *s, char type[32], char fingerprint[48]);

int ssh_auth_password(ssh_t *s, const char *user, const char *password);
/* chiave privata P-256 (32 byte); pub_blob e' la chiave pubblica nel formato SSH (vedi ssh_key_blob) */
int ssh_auth_key(ssh_t *s, const char *user, const uint8_t priv[32]);
/* Chiave di Nucleo: nuova (priv) e la sua riga per authorized_keys ("ecdsa-sha2-nistp256 AAAA... nucleo") */
bool ssh_key_generate(uint8_t priv[32]);
bool ssh_key_line(const uint8_t priv[32], char *out, size_t n);

/* Sessione: pty (xterm) e shell */
int ssh_shell(ssh_t *s, int cols, int rows);
/* Un comando senza terminale, prima della shell (per installare la chiave): il suo stato di uscita */
int ssh_exec(ssh_t *s, const char *cmd);
/* Legge quello che arriva per al massimo timeout_ms; i dati della shell vanno a fn. <0 se la sessione e' finita */
int ssh_poll(ssh_t *s, int timeout_ms, ssh_data_fn fn, void *ctx);
int ssh_write(ssh_t *s, const void *data, int n);
int ssh_resize(ssh_t *s, int cols, int rows);
void ssh_disconnect(ssh_t *s);
/* Da un altro task: interrompe la connessione (il task bloccato in rete esce con un errore) */
void ssh_abort(ssh_t *s);
/* App in background: i buffer della sessione (8 KB) nello swap; la connessione resta aperta.
   ssh_wake false: buffer persi (scheda tolta), la sessione si chiude con ssh_free */
bool ssh_hibernate(ssh_t *s);
bool ssh_wake(ssh_t *s);

const char *ssh_error(const ssh_t *s);
