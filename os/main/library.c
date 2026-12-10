/*
 * Nucleo - /Library sulla microSD (vedi library.h)
 *
 * Con le funzioni di FatFs e il volume della scheda (storage_drive), come lo swap: vanno con e senza lo
 * strato POSIX. Ogni operazione prende il lucchetto dei trasferimenti della scheda (swap_hold): lo standby
 * lo tiene mentre l'ESP32 dorme, e l'I/O va a pezzi da 2 KB come quello dello swap, cosi' fra un pezzo e
 * l'altro il task del touch (sul modulo ILI9341 divide il bus con la scheda) prende il bus.
 *
 * File cifrato: un'intestazione di 16 byte (magia "NLb\1", nonce casuale di 8 byte, 4 byte di controllo
 * della chiave) e poi i dati in AES-128 CTR, con il contatore = nonce | 0 | numero del blocco da 16 byte.
 * Il controllo (i primi 4 byte di AES(nonce | FFFFFFFF | 0)) dice se il file e' stato cifrato con la
 * chiave di questo dispositivo: un file in chiaro che cominciasse per caso con la stessa magia non passa.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "aes/esp_aes.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "ff.h"
#include "nvs.h"
#include "storage.h"
#include "swap.h"
#include "library.h"

static const char *TAG = "library";

#define LIB_ROOT    "/Library"
#define CHUNK       1024                /* a pezzi da 1 KB: poca RAM, e il touch prende il bus fra un pezzo e l'altro */
static const char MAGIC[4] = { 'N', 'L', 'b', 1 };

typedef struct {
    char magic[4];
    uint8_t nonce[8];
    uint8_t kcv[4];
} lhead_t;

static uint8_t s_key[16];
static bool s_keyed;
static char s_path[176], s_tmp[184];           /* sotto il lucchetto */

bool lib_ready(void)
{
    return storage_state() == SD_READY;
}

static void io_lock(void)
{
    swap_hold(true);
}

static void io_unlock(void)
{
    swap_hold(false);
}

/* la chiave del dispositivo: nella flash, creata la prima volta che serve (una scrittura sola) */
static bool device_key(void)
{
    if (s_keyed) {
        return true;
    }
    nvs_handle_t h;
    if (nvs_open("nk_lib", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    size_t n = sizeof(s_key);
    esp_err_t e = nvs_get_blob(h, "key", s_key, &n);
    if (e != ESP_OK || n != sizeof(s_key)) {
        esp_fill_random(s_key, sizeof(s_key));
        const uint64_t t = (uint64_t) esp_timer_get_time() ^ ((uint64_t) esp_cpu_get_cycle_count() << 32);
        for (int i = 0; i < 8; i++) {
            s_key[8 + i] ^= (uint8_t) (t >> (8 * i));
        }
        e = nvs_set_blob(h, "key", s_key, sizeof(s_key));
        if (e == ESP_OK) {
            e = nvs_commit(h);
        }
        ESP_LOGI(TAG, "chiave del dispositivo per i file cifrati: %s", e == ESP_OK ? "creata" : "non salvata");
    }
    nvs_close(h);
    s_keyed = e == ESP_OK;
    return s_keyed;
}

static void aes_block(esp_aes_context *ctx, const uint8_t nonce[8], uint32_t mid, uint32_t blk, uint8_t out[16])
{
    uint8_t c[16];
    memcpy(c, nonce, 8);
    for (int i = 0; i < 4; i++) {
        c[8 + i] = (uint8_t) (mid >> (24 - 8 * i));
        c[12 + i] = (uint8_t) (blk >> (24 - 8 * i));
    }
    esp_aes_crypt_ecb(ctx, ESP_AES_ENCRYPT, c, out);
}

static void kcv(const uint8_t nonce[8], uint8_t out[4])
{
    esp_aes_context ctx;
    esp_aes_init(&ctx);
    esp_aes_setkey(&ctx, s_key, 128);
    uint8_t b[16];
    aes_block(&ctx, nonce, 0xFFFFFFFFu, 0, b);
    memcpy(out, b, 4);
    esp_aes_free(&ctx);
}

/* cifra e decifra da qualunque posizione dei dati */
static void crypt(uint8_t *buf, size_t n, const uint8_t nonce[8], uint32_t off)
{
    esp_aes_context ctx;
    esp_aes_init(&ctx);
    esp_aes_setkey(&ctx, s_key, 128);
    uint8_t ks[16];
    size_t i = 0;
    while (i < n) {
        const uint32_t pos = off + (uint32_t) i;
        aes_block(&ctx, nonce, 0, pos / 16, ks);
        for (uint32_t j = pos % 16; j < 16 && i < n; j++, i++) {
            buf[i] ^= ks[j];
        }
    }
    esp_aes_free(&ctx);
}

/* copia che va bene anche da e verso la IRAM (solo parole da 32 bit) */
static void copy_any(void *dst, const void *src, size_t n)
{
    if ((esp_ptr_in_iram(dst) || esp_ptr_in_iram(src)) && !((uintptr_t) dst & 3) && !((uintptr_t) src & 3)) {
        uint32_t *d = dst;
        const uint32_t *s = src;
        for (size_t i = 0; i < (n + 3) / 4; i++) {
            d[i] = s[i];
        }
        return;
    }
    memcpy(dst, src, n);
}

static bool make_path(const char *app, const char *name)
{
    if (!app || !name || !app[0] || !name[0] || strstr(name, "..") || strchr(app, '/')) {
        return false;
    }
    const int k = snprintf(s_path, sizeof(s_path), "%s%s/%s/%s", storage_drive(), LIB_ROOT, app, name);
    return k > 0 && k < (int) sizeof(s_path) - 5;
}

/* le cartelle che mancano lungo il percorso p (fino all'ultima "/") */
static void make_dirs(const char *p)
{
    char d[sizeof(s_tmp)];
    const char *slash = strchr(p, '/');                 /* dopo "0:" */
    while (slash && (slash = strchr(slash + 1, '/'))) {
        const size_t k = (size_t) (slash - p);
        memcpy(d, p, k);
        d[k] = 0;
        f_mkdir(d);
    }
}

/* 1: cifrato con la chiave di qui (intestazione in *h); 0: in chiaro; -1: cifrato altrove o illeggibile */
static int head_check(FIL *f, lhead_t *h)
{
    if (f_size(f) < sizeof(*h)) {
        return 0;
    }
    UINT x = 0;
    if (f_lseek(f, 0) != FR_OK || f_read(f, h, sizeof(*h), &x) != FR_OK || x != sizeof(*h)) {
        return -1;
    }
    if (memcmp(h->magic, MAGIC, 4)) {
        return 0;
    }
    uint8_t c[4];
    if (!device_key()) {
        return -1;
    }
    kcv(h->nonce, c);
    return memcmp(c, h->kcv, 4) ? -1 : 1;
}

/* dati e intestazione dal buffer del chiamante a pezzi, cifrati se serve */
static bool put(FIL *f, uint8_t *buf, const void *data, size_t n, const lhead_t *h, uint32_t off)
{
    for (size_t o = 0; o < n; o += CHUNK) {
        const UINT k = n - o < CHUNK ? n - o : CHUNK;
        copy_any(buf, (const uint8_t *) data + o, k);
        if (h) {
            crypt(buf, k, h->nonce, off + (uint32_t) o);
        }
        UINT bw = 0;
        if (f_write(f, buf, k, &bw) != FR_OK || bw != k) {
            return false;
        }
    }
    return true;
}

bool lib_write(const char *app, const char *name, const void *data, size_t n, bool encrypted)
{
    if (!lib_ready() || (encrypted && !device_key())) {
        return false;
    }
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    FIL *f = calloc(1, sizeof(FIL));           /* azzerato: f_open fallito rende il suo buffer */
    bool ok = false;
    io_lock();
    if (buf && f && lib_ready() && make_path(app, name)) {
        snprintf(s_tmp, sizeof(s_tmp), "%s.new", s_path);
        FRESULT fr = f_open(f, s_tmp, FA_WRITE | FA_CREATE_ALWAYS);
        if (fr == FR_NO_PATH) {
            make_dirs(s_tmp);
            memset(f, 0, sizeof(*f));
            fr = f_open(f, s_tmp, FA_WRITE | FA_CREATE_ALWAYS);
        }
        if (fr == FR_OK) {
            lhead_t h;
            ok = true;
            if (encrypted) {
                memcpy(h.magic, MAGIC, 4);
                esp_fill_random(h.nonce, sizeof(h.nonce));
                kcv(h.nonce, h.kcv);
                UINT bw = 0;
                ok = f_write(f, &h, sizeof(h), &bw) == FR_OK && bw == sizeof(h);
            }
            ok = ok && put(f, buf, data, n, encrypted ? &h : NULL, 0);
            ok = f_close(f) == FR_OK && ok;
            /* la nuova versione intera prende il posto della vecchia */
            if (ok) {
                f_unlink(s_path);
                ok = f_rename(s_tmp, s_path) == FR_OK;
            }
            if (!ok) {
                f_unlink(s_tmp);
            }
        }
    }
    io_unlock();
    free(f);
    heap_caps_free(buf);
    return ok;
}

bool lib_append(const char *app, const char *name, const void *data, size_t n)
{
    if (!lib_ready()) {
        return false;
    }
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    FIL *f = calloc(1, sizeof(FIL));
    bool ok = false;
    io_lock();
    if (buf && f && lib_ready() && make_path(app, name) && f_open(f, s_path, FA_READ | FA_WRITE | FA_OPEN_EXISTING) == FR_OK) {
        lhead_t h;
        const int enc = head_check(f, &h);
        const uint32_t size = (uint32_t) f_size(f);
        ok = enc >= 0 && f_lseek(f, size) == FR_OK &&
             put(f, buf, data, n, enc ? &h : NULL, size - (enc ? (uint32_t) sizeof(h) : 0));
        ok = f_close(f) == FR_OK && ok;
    }
    io_unlock();
    free(f);
    heap_caps_free(buf);
    return ok;
}

int lib_read(const char *app, const char *name, uint32_t off, void *dst, size_t n)
{
    if (!lib_ready()) {
        return -1;
    }
    /* il buffer serve solo per la IRAM (a parole): in DRAM si legge e si decifra sul posto */
    uint8_t *buf = esp_ptr_in_iram(dst) ? heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : NULL;
    FIL *f = calloc(1, sizeof(FIL));
    int got = -1;
    io_lock();
    if ((buf || !esp_ptr_in_iram(dst)) && f && lib_ready() && make_path(app, name) && f_open(f, s_path, FA_READ) == FR_OK) {
        lhead_t h;
        const int enc = head_check(f, &h);
        if (enc >= 0 && f_lseek(f, off + (enc ? sizeof(h) : 0)) == FR_OK) {
            got = 0;
            uint8_t *d = dst;
            while ((size_t) got < n) {
                const UINT k = n - (size_t) got < CHUNK ? n - (size_t) got : CHUNK;
                /* nella IRAM si passa dal buffer (a parole), altrove si legge direttamente */
                uint8_t *t = esp_ptr_in_iram(d) ? buf : d + got;
                UINT br = 0;
                if (f_read(f, t, k, &br) != FR_OK) {
                    got = -1;
                    break;
                }
                if (enc) {
                    crypt(t, br, h.nonce, off + (uint32_t) got);
                }
                if (t == buf) {
                    copy_any(d + got, buf, br);
                }
                got += (int) br;
                if (br < k) {
                    break;
                }
            }
        }
        f_close(f);
    }
    io_unlock();
    free(f);
    heap_caps_free(buf);
    return got;
}

int32_t lib_size(const char *app, const char *name)
{
    if (!lib_ready()) {
        return -1;
    }
    FIL *f = calloc(1, sizeof(FIL));
    int32_t size = -1;
    io_lock();
    if (f && lib_ready() && make_path(app, name) && f_open(f, s_path, FA_READ) == FR_OK) {
        lhead_t h;
        const int enc = head_check(f, &h);
        if (enc >= 0) {
            size = (int32_t) f_size(f) - (enc ? (int32_t) sizeof(h) : 0);
        }
        f_close(f);
    }
    io_unlock();
    free(f);
    return size;
}

bool lib_remove(const char *app, const char *name)
{
    if (!lib_ready()) {
        return false;
    }
    io_lock();
    const bool ok = lib_ready() && make_path(app, name) && f_unlink(s_path) == FR_OK;
    io_unlock();
    return ok;
}
