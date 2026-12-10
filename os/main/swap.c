/*
 * Nucleo - parcheggio sulla microSD (vedi swap.h)
 *
 * Un file di 2 MB creato una volta, diviso in pagine da 4 KB; in RAM solo la mappa delle pagine
 * (64 byte) e la tabella dei blocchi parcheggiati. Il file si apre solo durante un trasferimento:
 * aperto, la FAT gli tiene 4 KB di cache. Sul modulo ILI9341 la microSD divide il bus col touch:
 * l'I/O va a pezzi da 2 KB (uno o due comandi della scheda, ~5 ms), e fra un pezzo e l'altro il
 * task del touch, che ha priorita' piu' alta, prende il bus.
 *
 * Sicurezza. Sulla scheda i dati vanno cifrati (AES-128 in modo CTR, chiave casuale nuova a ogni
 * avvio, contatore diverso a ogni parcheggio): tolta la scheda, o al riavvio, il file non dice
 * niente. Ogni blocco ha il suo CRC32 in RAM, controllato al rientro: un blocco rovinato non torna
 * mai in memoria come se fosse buono. Le schede si numerano (gen): con una scheda tolta senza
 * espellerla i blocchi che c'erano sono persi e swap_in() lo dice, anche se poi ne entra un'altra.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "aes/esp_aes.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "ff.h"
#include "board.h"
#include "nucleo_cfg.h"
#include "runloop.h"
#include "storage.h"
#include "swap.h"

static const char *TAG = "swap";

#define SWAP_NAME   "/nucleo.swp"
#define PAGE        4096
#define PAGES       512                 /* 2 MB */
#define CHUNK       2048
#define ENTRIES     32

static struct {
    SemaphoreHandle_t mx;
    bool on;                            /* file pronto su una scheda montata */
    bool closing;                       /* espulsione chiesta: niente parcheggi nuovi */
    bool keyed;
    uint16_t gen;                       /* la scheda di adesso: cambia a ogni montaggio */
    uint8_t used[PAGES / 8];
    uint32_t used_pages;
    uint8_t key[16];
    uint32_t seq;                       /* contatore dei parcheggi: il flusso AES non si ripete mai */
    struct {
        uint16_t page, npages, gen;
        uint32_t size, crc, seq;
        bool live;
    } e[ENTRIES];
    uint32_t out_bytes, out_us, in_bytes, in_us;
} W;

static void lock(void)
{
    if (!W.mx) {
        W.mx = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(W.mx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(W.mx);
}

/*
 * Il file con le funzioni di FatFs, non con open/read: nel profilo Rete la scheda e' montata senza lo
 * strato POSIX (storage.c). Il FIL (~560 byte) vive solo durante il trasferimento. Sempre azzerato:
 * se il file non c'e', f_open rende il buffer del FIL (buffer dinamici) anche se non l'ha mai preso, e
 * con un FIL da malloc libererebbe un indirizzo a caso.
 */
static char s_path[16];

static FIL *file_open(BYTE mode)
{
    snprintf(s_path, sizeof(s_path), "%s%s", storage_drive(), SWAP_NAME);
    FIL *f = calloc(1, sizeof(FIL));
    if (f && f_open(f, s_path, mode) != FR_OK) {
        free(f);
        f = NULL;
    }
    return f;
}

static bool file_close(FIL *f)
{
    const bool ok = f_close(f) == FR_OK;
    free(f);
    return ok;
}

/* il file della dimensione giusta: la FAT alloca i cluster una volta, poi si scrive dentro */
static bool make_file(void)
{
    FIL *f = file_open(FA_READ | FA_WRITE | FA_OPEN_ALWAYS);
    if (!f) {
        ESP_LOGW(TAG, "file di swap non creato");
        return false;
    }
    if (f_size(f) >= (FSIZE_t) PAGES * PAGE) {
        return file_close(f);
    }
    const int64_t t0 = esp_timer_get_time();
    const bool ok = f_lseek(f, (FSIZE_t) PAGES * PAGE) == FR_OK && f_tell(f) == (FSIZE_t) PAGES * PAGE;
    const bool closed = file_close(f);
    ESP_LOGI(TAG, "file di swap: %d KB in %lld ms", PAGES * PAGE / 1024, (long long) (esp_timer_get_time() - t0) / 1000);
    return ok && closed;
}

void swap_attach(void)
{
    lock();
    if (!W.keyed) {
        /* chiave dal generatore hardware, mescolata con l'istante del primo montaggio */
        esp_fill_random(W.key, sizeof(W.key));
        const uint64_t t = (uint64_t) esp_timer_get_time() ^ ((uint64_t) esp_cpu_get_cycle_count() << 32);
        for (int i = 0; i < 8; i++) {
            W.key[i] ^= (uint8_t) (t >> (8 * i));
        }
        W.keyed = true;
    }
    W.gen++;                            /* i blocchi di una scheda di prima non valgono piu' */
    memset(W.used, 0, sizeof(W.used));
    W.used_pages = 0;
    W.closing = false;
    W.on = make_file();
    unlock();
    if (W.on) {
        ESP_LOGI(TAG, "attivo: %d KB sulla microSD", PAGES * PAGE / 1024);
    }
}

bool swap_detach(void)
{
    lock();
    W.closing = true;                   /* da qui niente parcheggi nuovi: quelli in giro possono rientrare */
    bool busy = false;
    for (int i = 0; i < ENTRIES; i++) {
        busy |= W.e[i].live && W.e[i].gen == W.gen;
    }
    if (!busy) {
        W.on = false;
    }
    unlock();
    return !busy;
}

void swap_reopen(void)
{
    lock();
    W.closing = false;
    unlock();
}

void swap_lost(void)
{
    lock();
    if (W.on && W.used_pages) {
        ESP_LOGW(TAG, "scheda tolta senza espellerla: %u KB parcheggiati persi", (unsigned) (W.used_pages * PAGE / 1024));
    }
    W.on = false;
    W.gen++;
    memset(W.used, 0, sizeof(W.used));
    W.used_pages = 0;
    unlock();
}

bool swap_ready(void)
{
    return W.on;
}

uint32_t swap_total_bytes(void)
{
    return W.on ? PAGES * PAGE : 0;
}

uint32_t swap_used_bytes(void)
{
    return W.on ? W.used_pages * PAGE : 0;
}

static bool page_used(int p)
{
    return W.used[p / 8] & (1 << (p % 8));
}

static void mark(int p, int n, bool on)
{
    for (int i = p; i < p + n; i++) {
        if (on) {
            W.used[i / 8] |= (uint8_t) (1 << (i % 8));
        } else {
            W.used[i / 8] &= (uint8_t) ~(1 << (i % 8));
        }
    }
    W.used_pages = on ? W.used_pages + n : W.used_pages - n;
}

/* la prima corsa libera di n pagine */
static int find_run(int n)
{
    for (int p = 0, run = 0; p < PAGES; p++) {
        run = page_used(p) ? 0 : run + 1;
        if (run == n) {
            return p - n + 1;
        }
    }
    return -1;
}

/* copia che va bene anche da e verso la IRAM (solo parole da 32 bit): i blocchi della IRAM hanno
   indirizzo e dimensione multipli di 4 */
static void copy_any(void *dst, const void *src, size_t n)
{
    if ((esp_ptr_in_iram(dst) || esp_ptr_in_iram(src)) && !((uintptr_t) dst & 3) && !((uintptr_t) src & 3)) {
        uint32_t *d = dst;
        const uint32_t *s = src;
        for (size_t i = 0; i < n / 4; i++) {
            d[i] = s[i];
        }
        return;
    }
    memcpy(dst, src, n);
}

/* AES-CTR: contatore = (numero del parcheggio, posizione nel blocco a 16 byte). Cifra e decifra */
static void swap_crypt(uint8_t *buf, size_t n, uint32_t seq, uint32_t off)
{
    esp_aes_context ctx;
    esp_aes_init(&ctx);
    esp_aes_setkey(&ctx, W.key, 128);
    uint8_t nonce[16] = { 0 }, stream[16];
    memcpy(nonce, &seq, sizeof(seq));
    const uint32_t blk = off / 16;
    nonce[12] = (uint8_t) (blk >> 24);
    nonce[13] = (uint8_t) (blk >> 16);
    nonce[14] = (uint8_t) (blk >> 8);
    nonce[15] = (uint8_t) blk;
    size_t nc_off = 0;
    esp_aes_crypt_ctr(&ctx, n, &nc_off, nonce, stream, buf, buf);
    esp_aes_free(&ctx);
}

swap_id_t swap_out(const void *data, size_t n)
{
    if (!n || !W.on || W.closing) {
        return -1;
    }
    /* il pezzo cifrato passa da qui: la RAM del chiamante non si tocca. DMA: la scheda lo prende cosi' */
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        return -1;
    }
    lock();
    swap_id_t id = -1;
    const int np = (int) ((n + PAGE - 1) / PAGE);
    int slot = -1;
    for (int i = 0; i < ENTRIES && slot < 0; i++) {
        slot = W.e[i].live ? -1 : i;
    }
    const int p = W.on && !W.closing && slot >= 0 ? find_run(np) : -1;
    if (p >= 0) {
        const int64_t t0 = esp_timer_get_time();
        const uint32_t seq = ++W.seq;
        uint32_t crc = 0;
        FIL *f = file_open(FA_READ | FA_WRITE);
        bool ok = f && f_lseek(f, (FSIZE_t) p * PAGE) == FR_OK;
        for (size_t off = 0; ok && off < n; off += CHUNK) {
            const UINT k = n - off < CHUNK ? n - off : CHUNK;
            copy_any(buf, (const uint8_t *) data + off, k);
            crc = esp_rom_crc32_le(crc, buf, k);
            swap_crypt(buf, k, seq, off);
            UINT bw = 0;
            ok = f_write(f, buf, k, &bw) == FR_OK && bw == k;
        }
        if (f) {
            ok = file_close(f) && ok;
        }
        if (ok) {
            mark(p, np, true);
            W.e[slot].page = (uint16_t) p;
            W.e[slot].npages = (uint16_t) np;
            W.e[slot].gen = W.gen;
            W.e[slot].size = (uint32_t) n;
            W.e[slot].crc = crc;
            W.e[slot].seq = seq;
            W.e[slot].live = true;
            W.out_bytes += (uint32_t) n;
            W.out_us += (uint32_t) (esp_timer_get_time() - t0);
            id = (swap_id_t) slot;
        }
    }
    unlock();
    heap_caps_free(buf);
    return id;
}

bool swap_in(swap_id_t id, void *dst, size_t n)
{
    /* si legge e si decifra qui, poi si copia: la destinazione puo' essere IRAM */
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        ESP_LOGW(TAG, "swap_in %d: niente buffer", id);
        return false;
    }
    lock();
    /* blocco di questa scheda, e per intero: il CRC copre tutto il blocco */
    bool ok = W.on && id >= 0 && id < ENTRIES && W.e[id].live && W.e[id].gen == W.gen && n == W.e[id].size;
    if (!ok) {
        ESP_LOGW(TAG, "swap_in %d rifiutato: on %d live %d gen %u/%u misura %u/%u", id, W.on,
                 id >= 0 && id < ENTRIES ? W.e[id].live : -1, id >= 0 && id < ENTRIES ? W.e[id].gen : 0, W.gen,
                 (unsigned) n, id >= 0 && id < ENTRIES ? (unsigned) W.e[id].size : 0);
    }
    if (ok) {
        const int64_t t0 = esp_timer_get_time();
        FIL *f = file_open(FA_READ);
        FRESULT fr_dbg = f ? f_lseek(f, (FSIZE_t) W.e[id].page * PAGE) : FR_INT_ERR;
        ok = f && fr_dbg == FR_OK;
        if (!ok) {
            ESP_LOGW(TAG, "swap_in %d: apertura %d posizionamento %d", id, f != NULL, (int) fr_dbg);
        }
        uint32_t crc = 0;
        uint8_t *d = dst;
        for (size_t off = 0; ok && off < n; off += CHUNK) {
            const UINT k = n - off < CHUNK ? n - off : CHUNK;
            UINT br = 0;
            /* nella IRAM si passa dal buffer (a parole), altrove si legge direttamente */
            uint8_t *t = esp_ptr_in_iram(d) ? buf : d + off;
            const FRESULT fr = f_read(f, t, k, &br);
            ok = fr == FR_OK && br == k;
            if (!ok) {
                ESP_LOGW(TAG, "swap_in %d: lettura a %u: errore %d, %u/%u byte", id, (unsigned) off, (int) fr,
                         (unsigned) br, (unsigned) k);
            }
            if (ok) {
                swap_crypt(t, k, W.e[id].seq, off);
                crc = esp_rom_crc32_le(crc, t, k);
                if (t == buf) {
                    copy_any(d + off, buf, k);
                }
            }
        }
        if (f) {
            file_close(f);
        }
        if (ok && crc != W.e[id].crc) {
            ESP_LOGW(TAG, "blocco %d rovinato sulla scheda: scartato", id);
            ok = false;
        }
        if (!ok) {
            memset(buf, 0, CHUNK);      /* niente dati a meta' */
            for (size_t off = 0; off < n; off += CHUNK) {
                copy_any(d + off, buf, n - off < CHUNK ? n - off : CHUNK);
            }
        }
        W.in_bytes += (uint32_t) n;
        W.in_us += (uint32_t) (esp_timer_get_time() - t0);
    }
    unlock();
    heap_caps_free(buf);
    return ok;
}

bool swap_park(void **p, size_t n, uint32_t caps, swap_parked_t *pk)
{
    pk->id = -1;
    pk->n = n;
    pk->caps = caps;
    if (!*p || !n) {
        return false;
    }
    pk->id = swap_out(*p, n);
    if (pk->id < 0) {
        return false;                   /* niente swap: resta in RAM */
    }
    heap_caps_free(*p);
    *p = NULL;
    return true;
}

bool swap_unpark(void **p, swap_parked_t *pk)
{
    if (pk->id < 0) {
        return *p != NULL;              /* non era parcheggiato */
    }
    void *m = heap_caps_malloc(pk->n, pk->caps);
    const bool ok = m && swap_in(pk->id, m, pk->n);
    swap_drop(pk->id);
    pk->id = -1;
    if (!ok) {
        heap_caps_free(m);
        m = NULL;
    }
    *p = m;
    return ok;
}

void swap_drop(swap_id_t id)
{
    lock();
    if (id >= 0 && id < ENTRIES && W.e[id].live) {
        if (W.e[id].gen == W.gen) {
            mark(W.e[id].page, W.e[id].npages, false);
        }
        W.e[id].live = false;
    }
    unlock();
}

void swap_hold(bool on)
{
    if (on) {
        lock();                     /* aspetta il trasferimento in corso */
    } else {
        unlock();
    }
}

void swap_stats(uint32_t *out_bytes, uint32_t *out_us, uint32_t *in_bytes, uint32_t *in_us)
{
    *out_bytes = W.out_bytes;
    *out_us = W.out_us;
    *in_bytes = W.in_bytes;
    *in_us = W.in_us;
}

/* ---------------------------------------------------------------- prova */

#if defined(NUCLEO_SWAP_TEST)
static void selftest(void *arg)
{
    (void) arg;
    while (!swap_ready()) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
    board_touch_gap_us(true);
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "prova: touch a riposo, buco massimo %u ms", (unsigned) board_touch_gap_us(true) / 1000);
#if NUCLEO_NET
    /* in Rete con la radio accesa restano ~28 KB: blocchi da 4 KB */
    enum { BIG = 8192 };
    static const size_t SIZES[3] = { 2760, 6144, 8192 };
#else
    enum { BIG = 16384 };
    static const size_t SIZES[3] = { 4096, 8192, 16384 };
#endif
    uint8_t *a = heap_caps_malloc(BIG, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    uint8_t *b = heap_caps_malloc(BIG, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!a || !b) {
        ESP_LOGW(TAG, "prova: niente RAM per i blocchi");
        vTaskDelete(NULL);
    }
    for (int s = 0; s < 3; s++) {
        const size_t n = SIZES[s];
        int64_t t_out = 0, t_in = 0;
        int bad = 0;
        board_touch_gap_us(true);
        for (int r = 0; r < 5; r++) {
            for (size_t i = 0; i < n; i++) {
                a[i] = (uint8_t) (i * 7 + r * 13 + s);
            }
            int64_t t0 = esp_timer_get_time();
            const swap_id_t id = swap_out(a, n);
            t_out += esp_timer_get_time() - t0;
            memset(b, 0, n);
            t0 = esp_timer_get_time();
            const bool good = swap_in(id, b, n) && memcmp(a, b, n) == 0;
            t_in += esp_timer_get_time() - t0;
            if (!good) {
                int first = -1, last = -1;
                for (size_t i = 0; i < n; i++) {
                    if (a[i] != b[i]) {
                        last = (int) i;
                        first = first < 0 ? (int) i : first;
                    }
                }
                ESP_LOGW(TAG, "prova: blocco da %u diverso da %d a %d (pagina %d)", (unsigned) n, first, last,
                         id >= 0 ? W.e[id].page : -1);
            }
            bad += !good;
            swap_drop(id);
        }
        ESP_LOGI(TAG, "prova %5u B: fuori %5.1f ms (%3.0f KB/s), dentro %5.1f ms (%3.0f KB/s), %d errori, "
                      "buco massimo del touch %u ms", (unsigned) n, t_out / 5000.0, n * 5 / 1.024 / t_out * 1000,
                 t_in / 5000.0, n * 5 / 1.024 / t_in * 1000, bad, (unsigned) board_touch_gap_us(true) / 1000);
    }
    /* carico in sottofondo: 16 KB fuori e dentro ogni mezzo secondo, durante il benchmark a copione.
       Con la scheda tolta o espulsa si aspetta che torni */
    ESP_LOGI(TAG, "prova: carico continuo in sottofondo");
    int64_t t_log = esp_timer_get_time();
    uint32_t done = 0, bad = 0;
    board_touch_gap_us(true);
    for (;;) {
        if (swap_ready()) {
            for (size_t i = 0; i < BIG; i += 4) {
                *(uint32_t *) (a + i) = (uint32_t) (i * 2654435761u + done);
            }
            const swap_id_t id = swap_out(a, BIG);
            if (id >= 0) {
                bad += !swap_in(id, b, BIG) || memcmp(a, b, BIG) != 0;
                swap_drop(id);
                done += 2 * BIG / 1024;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        if (esp_timer_get_time() - t_log > 10000000) {
            ESP_LOGI(TAG, "carico: %u KB in 10 s, %u errori, buco massimo del touch %u ms", (unsigned) done,
                     (unsigned) bad, (unsigned) board_touch_gap_us(true) / 1000);
            done = 0;
            t_log = esp_timer_get_time();
        }
    }
}

void swap_selftest_start(void)
{
    const BaseType_t r = xTaskCreatePinnedToCore(selftest, "swaptest", 4096, NULL, RL_PRIO_BACKGROUND, NULL, 0);
    if (r != pdPASS) {
        ESP_LOGW(TAG, "prova: task non creato (RAM libera %u)", (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
}
#else
void swap_selftest_start(void)
{
}
#endif
