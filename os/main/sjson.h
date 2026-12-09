/*
 * Nucleo - lettore JSON a flusso
 *
 * Legge un documento JSON a pezzi, come arriva dalla rete, senza costruire l'albero: per ogni
 * valore semplice chiama una funzione con il percorso ("item.artists[].name"), il testo del
 * valore e il suo tipo. Gli elementi degli array hanno "[]" nel percorso; l'indice di un livello
 * si legge con sjson_index. Pochi byte di stato: serve dove la PSRAM non c'e' (ESP32).
 * I testi arrivano cosi' come sono (UTF-8, con gli escape gia' risolti), tagliati a SJSON_VAL.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SJSON_DEPTH 10
#define SJSON_PATH  112
#define SJSON_VAL   448             /* i token di Spotify sono lunghi circa 300 caratteri */

enum { SJ_STR, SJ_NUM, SJ_TRUE, SJ_FALSE, SJ_NULL };

typedef struct sjson sjson_t;
typedef void (*sjson_cb)(sjson_t *j, const char *path, const char *val, int type);

struct sjson {
    sjson_cb cb;
    void *ctx;
    char path[SJSON_PATH];
    uint8_t base[SJSON_DEPTH];      /* lunghezza del percorso del contenitore a ogni livello */
    uint8_t arr[SJSON_DEPTH];       /* il contenitore e' un array */
    int16_t idx[SJSON_DEPTH];       /* indice corrente negli array */
    int depth;
    int st;                         /* stato del lettore */
    bool key_next;                  /* in un oggetto, la prossima stringa e' una chiave */
    char key[48];
    char val[SJSON_VAL];
    int vlen;
    uint32_t uni;                   /* \uXXXX in lettura */
    int uni_n;
    bool error;
};

void sjson_init(sjson_t *j, sjson_cb cb, void *ctx);
void sjson_feed(sjson_t *j, const char *data, int n);
int sjson_index(const sjson_t *j, int level);   /* indice dell'array al livello (0 = radice) */
