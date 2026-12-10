/*
 * Nucleo - libreria e motore di riproduzione (vedi media.h)
 */
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_audio_dec.h"
#include "esp_mp3_dec.h"
#include "esp_aac_dec.h"
#include "audio.h"
#include "storage.h"
#include "nk.h"
#include "runloop.h"
#include "media.h"
#include "kernel.h"
#if NUCLEO_FULL
#include "mp4.h"
#endif

static const char *TAG = "media";

#if NUCLEO_FULL
#define PCM_MAX     4096            /* campioni mono per giro di decodifica */
#define OUT_BYTES   9216            /* uscita del decoder: 2048 campioni stereo a 16 bit */
#define MP3_BUF     8192
#else
/*
 * Senza PSRAM, quanto serve a un frame MP3 e niente di piu' (14,5 KB di RAM interna in meno, che
 * con la musica accesa servono a Water): ogni giro di decodifica e' un frame, al massimo 1152
 * campioni (MPEG-1 layer II e III); l'uscita e' un frame stereo a 16 bit; l'ingresso tiene almeno
 * un frame, che e' lungo al piu' 1728 byte, perche' si ricarica quando ne restano meno di 2048.
 */
#define PCM_MAX     1152
#define OUT_BYTES   (1152 * 2 * 2)
#define MP3_BUF     4096
#endif
#if NUCLEO_FULL
#define HIST        256             /* bande dei blocchi in coda: ~6 s di musica (anello audio di 2 s) */
#else
#define HIST        64              /* ~1,7 s: l'anello audio e' di 93 ms (6 KB -> 1,5 KB di RAM interna) */
#endif
#define PRIO_MEDIA  10
#if NUCLEO_FULL
#define MEDIA_STACK 8192
#else
#define MEDIA_STACK 5120
#endif

/* ---------------------------------------------------------------- testo */

/* Lettere accentate dell'insieme Latin-1 (U+00C0..U+00FF) -> lettera base */
static const char LATIN1_BASE[65] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";

static void emit(char *out, int n, int *k, uint32_t cp)
{
    const char *rep = NULL;
    char one[2] = { 0, 0 };
    if (cp >= 32 && cp < 127) {
        one[0] = (char) cp;
    } else if (cp >= 0xC0 && cp <= 0xFF) {
        one[0] = LATIN1_BASE[cp - 0xC0];
    } else if (cp == 0xA0) {
        one[0] = ' ';
    } else if (cp == 0x2018 || cp == 0x2019 || cp == 0xB4) {
        one[0] = '\'';
    } else if (cp == 0x201C || cp == 0x201D) {
        one[0] = '"';
    } else if (cp == 0x2013 || cp == 0x2014) {
        one[0] = '-';
    } else if (cp == 0x2026) {
        rep = "...";
    } else if (cp >= 32) {
        one[0] = '?';
    }
    if (!rep) {
        rep = one;
    }
    for (; *rep && *k < n - 1; rep++) {
        out[(*k)++] = *rep;
    }
}

/* come media_fold ma per un testo lungo che arriva a pezzi: tiene gli a capo (il tab diventa uno spazio), non
   toglie gli spazi in fondo, e si ferma prima di una lettera UTF-8 spezzata alla fine: torna i byte di in
   consumati (out sempre terminata) */
size_t media_fold_text(const char *in, size_t len, char *out, size_t n)
{
    int k = 0;
    size_t i = 0;
    while (i < len && k < (int) n - 4) {           /* "..." al massimo per carattere */
        const uint8_t c = (uint8_t) in[i];
        uint32_t cp = c;
        size_t used = 1;
        if (c >= 0xC0 && c < 0xF8) {
            const size_t extra = c >= 0xF0 ? 3 : (c >= 0xE0 ? 2 : 1);
            if (i + extra >= len) {
                break;                              /* spezzata in fondo: la volta dopo */
            }
            uint32_t v = c & (0x3F >> extra);
            size_t j = 1;
            for (; j <= extra && ((uint8_t) in[i + j] & 0xC0) == 0x80; j++) {
                v = v << 6 | ((uint8_t) in[i + j] & 0x3F);
            }
            if (j == extra + 1) {
                cp = v;
                used = extra + 1;
            }
        }
        i += used;
        if (cp == '\n') {
            out[k++] = '\n';
        } else if (cp == '\t') {
            out[k++] = ' ';
        } else if (cp != '\r') {
            emit(out, (int) n, &k, cp);
        }
    }
    out[k] = 0;
    return i;
}

void media_fold(const char *in, bool latin1, char *out, int n)
{
    int k = 0;
    const uint8_t *p = (const uint8_t *) in;
    while (*p && k < n - 1) {
        uint32_t cp = *p++;
        if (!latin1 && cp >= 0xC0 && cp < 0xF8) {
            const int extra = cp >= 0xF0 ? 3 : (cp >= 0xE0 ? 2 : 1);
            uint32_t v = cp & (0x3F >> extra);
            int i = 0;
            for (; i < extra && (p[i] & 0xC0) == 0x80; i++) {
                v = v << 6 | (p[i] & 0x3F);
            }
            if (i == extra) {
                cp = v;
                p += extra;
            }
        }
        emit(out, n, &k, cp);
    }
    out[k] = 0;
    while (k > 0 && out[k - 1] == ' ') {
        out[--k] = 0;
    }
}

/* ---------------------------------------------------------------- MP3 */

typedef struct {
    int sr, kbps, len, spf, ch, ver;
} mp3hdr_t;

static bool mp3_header(const uint8_t *p, mp3hdr_t *h)
{
    static const uint16_t BR1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    static const uint16_t BR2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
    static const uint16_t SR[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) {
        return false;
    }
    const int v = (p[1] >> 3) & 3, layer = (p[1] >> 1) & 3;
    const int bi = p[2] >> 4, si = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (v == 1 || layer != 1 || bi == 0 || bi == 15 || si == 3) {
        return false;
    }
    h->ver = v == 3 ? 0 : (v == 2 ? 1 : 2);
    h->sr = SR[h->ver][si];
    h->kbps = h->ver == 0 ? BR1[bi] : BR2[bi];
    h->spf = h->ver == 0 ? 1152 : 576;
    h->len = (h->ver == 0 ? 144000 : 72000) * h->kbps / h->sr + pad;
    h->ch = (p[3] >> 6) == 3 ? 1 : 2;
    return true;
}

/* Un'intestazione e' buona se la successiva sta dove deve, con la stessa frequenza */
static int mp3_sync(const uint8_t *b, int len, int from, mp3hdr_t *h)
{
    for (int i = from; i + 4 <= len; i++) {
        if (!mp3_header(b + i, h)) {
            continue;
        }
        mp3hdr_t n;
        if (i + h->len + 4 > len) {
            return i;               /* la successiva non e' nel buffer: ci si fida */
        }
        if (mp3_header(b + i + h->len, &n) && n.sr == h->sr && n.ver == h->ver) {
            return i;
        }
    }
    return -1;
}

static uint32_t syncsafe(const uint8_t *p)
{
    return (uint32_t) (p[0] & 0x7F) << 21 | (uint32_t) (p[1] & 0x7F) << 14 | (uint32_t) (p[2] & 0x7F) << 7 | (p[3] & 0x7F);
}

static bool pread_all(int fd, uint32_t off, void *buf, uint32_t len)
{
    if (lseek(fd, off, SEEK_SET) < 0) {
        return false;
    }
    return read(fd, buf, len) == (ssize_t) len;
}

/* Testo di un frame ID3: codifica (Latin-1, UTF-16 con BOM, UTF-16BE, UTF-8) -> ASCII */
static void id3_text(const uint8_t *d, uint32_t len, char *out, int n)
{
    if (len < 2) {
        return;
    }
    const uint8_t enc = d[0];
    d++;
    len--;
    if (enc == 0 || enc == 3) {
        char tmp[256];
        const uint32_t k = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
        memcpy(tmp, d, k);
        tmp[k] = 0;
        media_fold(tmp, enc == 0, out, n);
        return;
    }
    bool be = enc == 2;
    if (len >= 2 && ((d[0] == 0xFF && d[1] == 0xFE) || (d[0] == 0xFE && d[1] == 0xFF))) {
        be = d[0] == 0xFE;
        d += 2;
        len -= 2;
    }
    int k = 0;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        const uint32_t cu = be ? (uint32_t) d[i] << 8 | d[i + 1] : (uint32_t) d[i + 1] << 8 | d[i];
        if (!cu) {
            break;
        }
        emit(out, n, &k, cu >= 0xD800 && cu < 0xE000 ? '?' : cu);
    }
    out[k] = 0;
}

typedef struct {
    uint32_t start, end;            /* dati audio, tag esclusi */
    uint32_t frames;                /* dal tag Xing/Info, 0 se assente */
    uint8_t toc[100];
    bool has_toc;
    mp3hdr_t h;
    float duration;
} mp3info_t;

/* Tag, primo frame valido e durata */
static bool mp3_probe(int fd, mp3info_t *mi, media_track_t *t)
{
    memset(mi, 0, sizeof(*mi));
    const off_t fsize = lseek(fd, 0, SEEK_END);
    if (fsize < 128) {
        return false;
    }
    uint8_t h[10];
    mi->end = (uint32_t) fsize;
    uint8_t v1[128];
    if (pread_all(fd, mi->end - 128, v1, 128) && !memcmp(v1, "TAG", 3)) {
        mi->end -= 128;
        if (t && !t->title[0]) {
            char tmp[31];
            memcpy(tmp, v1 + 3, 30);
            tmp[30] = 0;
            media_fold(tmp, true, t->title, sizeof(t->title));
            memcpy(tmp, v1 + 33, 30);
            media_fold(tmp, true, t->artist, sizeof(t->artist));
        }
    }
    /* ID3v2 in testa (anche piu' d'uno di fila) */
    while (pread_all(fd, mi->start, h, 10) && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        const uint32_t ver = h[3], size = syncsafe(h + 6);
        const uint32_t tag_end = mi->start + 10 + size + (h[5] & 0x10 ? 10 : 0);
        uint32_t pos = mi->start + 10;
        if ((h[5] & 0x40) && ver >= 3) {
            uint8_t e[4];
            if (pread_all(fd, pos, e, 4)) {
                pos += ver == 4 ? syncsafe(e) : 4 + (uint32_t) (e[0] << 24 | e[1] << 16 | e[2] << 8 | e[3]);
            }
        }
        const uint32_t fh = ver == 2 ? 6 : 10;
        while (t && pos + fh <= tag_end) {
            uint8_t f[10];
            if (!pread_all(fd, pos, f, fh) || !f[0]) {
                break;
            }
            const uint32_t fs = ver == 2 ? (uint32_t) (f[3] << 16 | f[4] << 8 | f[5])
                                         : (ver == 4 ? syncsafe(f + 4) : (uint32_t) (f[4] << 24 | f[5] << 16 | f[6] << 8 | f[7]));
            const bool title = ver == 2 ? !memcmp(f, "TT2", 3) : !memcmp(f, "TIT2", 4);
            const bool artist = ver == 2 ? !memcmp(f, "TP1", 3) : !memcmp(f, "TPE1", 4);
            if ((title || artist) && fs > 1 && fs < 512) {
                uint8_t d[512];
                if (pread_all(fd, pos + fh, d, fs)) {
                    id3_text(d, fs, title ? t->title : t->artist, title ? sizeof(t->title) : sizeof(t->artist));
                }
            }
            pos += fh + fs;
        }
        mi->start = tag_end;
    }
    /* primo frame */
    uint8_t *b = malloc(4096);
    if (!b) {
        return false;
    }
    bool ok = false;
    for (uint32_t base = mi->start; base < mi->end && base < mi->start + 64 * 1024; base += 4096 - 8) {
        const uint32_t n = mi->end - base < 4096 ? mi->end - base : 4096;
        if (!pread_all(fd, base, b, n)) {
            break;
        }
        const int i = mp3_sync(b, (int) n, 0, &mi->h);
        if (i >= 0) {
            mi->start = base + i;
            ok = true;
            /* tag Xing/Info dopo le informazioni laterali */
            const int side = mi->h.ver == 0 ? (mi->h.ch == 1 ? 17 : 32) : (mi->h.ch == 1 ? 9 : 17);
            const uint8_t *x = b + i + 4 + side;
            if (i + 4 + side + 120 <= (int) n && (!memcmp(x, "Xing", 4) || !memcmp(x, "Info", 4))) {
                const uint32_t fl = (uint32_t) (x[4] << 24 | x[5] << 16 | x[6] << 8 | x[7]);
                const uint8_t *q = x + 8;
                if (fl & 1) {
                    mi->frames = (uint32_t) (q[0] << 24 | q[1] << 16 | q[2] << 8 | q[3]);
                    q += 4;
                }
                if (fl & 2) {
                    q += 4;
                }
                if (fl & 4) {
                    memcpy(mi->toc, q, 100);
                    mi->has_toc = true;
                }
                mi->start += mi->h.len;     /* il frame del tag e' silenzio: si salta */
            }
            break;
        }
    }
    free(b);
    if (!ok) {
        return false;
    }
    if (mi->frames) {
        mi->duration = (float) mi->frames * mi->h.spf / mi->h.sr;
    } else {
        mi->duration = (float) (mi->end - mi->start) * 8.0f / (mi->h.kbps * 1000.0f);
    }
    if (t) {
        t->duration = mi->duration;
        t->kbps = (uint16_t) (mi->frames ? (mi->end - mi->start) * 8.0f / mi->duration / 1000.0f + 0.5f : mi->h.kbps);
    }
    return true;
}

typedef struct {
    asrc_t base;
    int fd;
    mp3info_t mi;
    esp_audio_dec_handle_t dec;
    uint8_t *in;
    uint32_t in_len, in_pos, file_pos;      /* in[0] e' il byte file_pos del file */
    uint8_t *out;
    uint32_t out_len;
    bool ok;                                /* almeno un frame decodificato */
    bool tried;                             /* il decoder ha gia' visto un frame */
} mp3src_t;

/* Il decoder MP3 di Espressif si alloca al primo frame: 28,4 KB contigui di RAM interna */
#define MP3_DEC_RAM (29 * 1024)
static bool s_open_nomem;                   /* l'ultima mp3_open e' fallita per la RAM */

static bool mp3_refill(mp3src_t *s)
{
    if (s->in_pos) {
        memmove(s->in, s->in + s->in_pos, s->in_len - s->in_pos);
        s->file_pos += s->in_pos;
        s->in_len -= s->in_pos;
        s->in_pos = 0;
    }
    const uint32_t have_end = s->file_pos + s->in_len;
    uint32_t want = MP3_BUF - s->in_len;
    if (have_end >= s->mi.end) {
        return s->in_len > 0;
    }
    if (want > s->mi.end - have_end) {
        want = s->mi.end - have_end;
    }
    const ssize_t r = read(s->fd, s->in + s->in_len, want);
    if (r > 0) {
        s->in_len += (uint32_t) r;
    }
    return s->in_len > 0;
}

static int downmix(const int16_t *pcm, int frames, int ch, int16_t *mono)
{
    if (ch == 1) {
        memcpy(mono, pcm, frames * sizeof(int16_t));
    } else {
        for (int i = 0; i < frames; i++) {
            mono[i] = (int16_t) (((int32_t) pcm[2 * i] + pcm[2 * i + 1]) >> 1);
        }
    }
    return frames;
}

static int mp3_decode(asrc_t *a, int16_t *mono, int max)
{
    mp3src_t *s = (mp3src_t *) a;
    for (int tries = 0; tries < 64; tries++) {
        if (s->in_len - s->in_pos < 2048 && !mp3_refill(s)) {
            return 0;
        }
        mp3hdr_t h;
        const int i = mp3_sync(s->in, (int) s->in_len, (int) s->in_pos, &h);
        if (i < 0) {
            /* niente intestazioni nel buffer: si tengono gli ultimi 3 byte e si legge oltre */
            if (s->file_pos + s->in_len >= s->mi.end) {
                return 0;
            }
            s->in_pos = s->in_len > 3 ? s->in_len - 3 : s->in_len;
            continue;
        }
        s->in_pos = (uint32_t) i;
        if (s->in_pos + h.len > s->in_len) {
            if (s->file_pos + s->in_len >= s->mi.end) {
                return 0;                       /* ultimo frame troncato */
            }
            mp3_refill(s);
            continue;
        }
        esp_audio_dec_in_raw_t raw = { .buffer = s->in + s->in_pos, .len = (uint32_t) h.len };
        esp_audio_dec_out_frame_t out = { .buffer = s->out, .len = s->out_len };
        /* il primo frame alloca lo stato del decoder: se il blocco non c'era, il fallimento e' la RAM */
        const bool first = !s->tried;
        const size_t room = first ? heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : 0;
        s->tried = true;
        const esp_audio_err_t e = esp_audio_dec_process(s->dec, &raw, &out);
        s->in_pos += (uint32_t) h.len;
        if (e != ESP_AUDIO_ERR_OK && !s->ok && (e == ESP_AUDIO_ERR_MEM_LACK || (first && room < MP3_DEC_RAM))) {
            /* il decoder non si e' potuto inizializzare: fallirebbe uguale a ogni frame */
            s->base.nomem = true;
            return -1;
        }
        if (e != ESP_AUDIO_ERR_OK || !out.decoded_size) {
            continue;       /* frame rovinato o riserva di bit mancante dopo un salto: il prossimo */
        }
        s->ok = true;
        const int frames = (int) (out.decoded_size / (2 * h.ch));
        return downmix((const int16_t *) s->out, frames < max ? frames : max, h.ch, mono);
    }
    return -1;
}

static bool mp3_seek(asrc_t *a, double t)
{
    mp3src_t *s = (mp3src_t *) a;
    const double dur = s->mi.duration > 0 ? s->mi.duration : 1;
    const double f = t <= 0 ? 0 : (t >= dur ? 1 : t / dur);
    uint32_t off;
    if (s->mi.has_toc) {
        /* tabella del VBR: 100 punti, ciascuno in 1/256 del file */
        const double pc = f * 100;
        const int i = pc >= 99 ? 99 : (int) pc;
        const double a0 = s->mi.toc[i], a1 = i < 99 ? s->mi.toc[i + 1] : 256;
        off = (uint32_t) ((a0 + (a1 - a0) * (pc - i)) / 256.0 * (s->mi.end - s->mi.start));
    } else {
        off = (uint32_t) (f * (s->mi.end - s->mi.start));
    }
    s->file_pos = s->mi.start + off;
    s->in_len = s->in_pos = 0;
    lseek(s->fd, s->file_pos, SEEK_SET);
    esp_audio_dec_reset(s->dec);
    return true;
}

static void mp3_close(asrc_t *a)
{
    mp3src_t *s = (mp3src_t *) a;
    if (s->dec) {
        esp_audio_dec_close(s->dec);
    }
    close(s->fd);
    free(s->in);
    free(s->out);
    free(s);
}

/* Il primo frame alloca lo stato del decoder: lo si decodifica subito e si torna all'inizio del brano */
static esp_audio_err_t mp3_prime(mp3src_t *s)
{
    esp_audio_err_t e = ESP_AUDIO_ERR_FAIL;
    for (int tries = 0; tries < 8 && mp3_refill(s); tries++) {
        mp3hdr_t h;
        const int i = mp3_sync(s->in, (int) s->in_len, (int) s->in_pos, &h);
        if (i < 0 || (uint32_t) i + h.len > s->in_len) {
            s->in_pos = s->in_len > 3 ? s->in_len - 3 : s->in_len;
            continue;
        }
        esp_audio_dec_in_raw_t raw = { .buffer = s->in + i, .len = (uint32_t) h.len };
        esp_audio_dec_out_frame_t out = { .buffer = s->out, .len = s->out_len };
        e = esp_audio_dec_process(s->dec, &raw, &out);
        break;
    }
    s->tried = true;
    s->in_len = s->in_pos = 0;
    s->file_pos = s->mi.start;
    lseek(s->fd, s->file_pos, SEEK_SET);
    return e;
}

static asrc_t *mp3_open(const char *path)
{
    mp3src_t *s = calloc(1, sizeof(*s));
    s_open_nomem = !s;
    if (!s) {
        return NULL;
    }
    s->fd = open(path, O_RDONLY);
    s->in = heap_caps_malloc(MP3_BUF, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    /* 8BIT: il decoder scrive campioni da 16 bit, e con il solo INTERNAL l'ESP32 puo' dare IRAM
       (accessibile solo a 32 bit: LoadStoreError appena il brano parte, visto sulla scheda vera) */
    s->out = heap_caps_malloc(OUT_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s->out_len = OUT_BYTES;
    esp_audio_dec_cfg_t cfg = { .type = ESP_AUDIO_TYPE_MP3 };
    esp_audio_err_t de = ESP_AUDIO_ERR_FAIL;
    if (s->fd < 0 || !s->in || !s->out || !mp3_probe(s->fd, &s->mi, NULL) ||
        (de = esp_audio_dec_open(&cfg, &s->dec)) != ESP_AUDIO_ERR_OK) {
        s_open_nomem = (s->fd >= 0 && (!s->in || !s->out)) || de == ESP_AUDIO_ERR_MEM_LACK;
        ESP_LOGW(TAG, "MP3 non apribile%s: %s", s_open_nomem ? " (RAM)" : "", path);
        if (s->fd >= 0) {
            close(s->fd);
        }
        free(s->in);
        free(s->out);
        free(s);
        return NULL;
    }
    s->base = (asrc_t) { .rate = s->mi.h.sr, .duration = s->mi.duration, .decode = mp3_decode, .seek = mp3_seek,
                         .close = mp3_close };
    s->file_pos = s->mi.start;
    lseek(s->fd, s->file_pos, SEEK_SET);
    /* il decoder si prepara adesso, prima di uscita audio e buffer del lettore (claim_audio): i suoi
       29 KB contigui si prendono per primi, finche' la RAM non e' ancora divisa in pezzi */
    const size_t room = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const esp_audio_err_t pe = mp3_prime(s);
    if (pe == ESP_AUDIO_ERR_MEM_LACK || (pe != ESP_AUDIO_ERR_OK && room < MP3_DEC_RAM)) {
        ESP_LOGW(TAG, "decoder senza RAM: servono %u KB contigui, il blocco piu' grande e' %u KB",
                 (unsigned) (MP3_DEC_RAM / 1024), (unsigned) (room / 1024));
        s_open_nomem = true;
        mp3_close(&s->base);
        return NULL;
    }
    return &s->base;
}

/* ---------------------------------------------------------------- analisi a bande */

static const float BAND_HZ[MEDIA_BANDS] = { 60, 100, 160, 250, 400, 630, 1000, 1600, 2500, 4000, 6300, 10000 };

/* ---------------------------------------------------------------- motore */

static SemaphoreHandle_t s_lib_mx;          /* la lista dei brani: scansione, swap e lettore */
static swap_parked_t s_lib_pk;
static volatile bool s_lib_parked;
static volatile bool s_unpark_asked;
static bool lib_unpark(void);
void media_rescan_soft(void);
static void ensure_task(void);
static bool post_raw(int op, int i, double t, void *p);
static void scan(void);
static void clear_library(void);

enum { C_PLAY, C_TOGGLE, C_PAUSE, C_NEXT, C_PREV, C_SEEK, C_STOP, C_SOURCE, C_RESCAN, C_PLAY_PATH, C_UNPARK };

typedef struct {
    int op;
    int i;
    double t;
    asrc_t *src;
} cmd_t;

typedef struct {
    int64_t at;                     /* campione del flusso a cui inizia il blocco */
    uint32_t gen;
    uint8_t b[MEDIA_BANDS];
} hist_t;

static struct {
    QueueHandle_t q;
    /*
     * La scansione riempie liste nuove e poi le pubblica, cosi' la UI (e il server della
     * sincronizzazione) leggono sempre una lista intera; le vecchie si liberano sul thread della UI,
     * fra un frame e l'altro (nessuno le sta leggendo). Sull'ESP32 la lista dei brani va nello swap
     * quando il sistema chiede RAM e Musica non e' aperta (media_pressure): il lettore se la riprende
     * nel suo task quando gli serve.
     */
    media_track_t *music, *video, *photos;
    int n_music, n_video, n_photos;
    volatile bool rescan_pending;
    volatile bool ready;
    volatile uint32_t version;

    asrc_t *src;
    bool src_music;
    volatile bool nomem;            /* l'ultimo brano non e' partito per la RAM (lo mostra Music) */
    volatile int track;
    volatile media_state_t state;
    portMUX_TYPE lock;              /* base e apertura del flusso cambiano insieme */
    volatile double base, duration;
    bool eof;
    int16_t *pcm;
    int pend_off, pend_n;
    int64_t written;

    /* bande */
    float bq[MEDIA_BANDS][3];       /* b0, a1, a2 (b2 = -b0) */
    float z[MEDIA_BANDS][4];
    int bq_rate;
    hist_t *hist;
    volatile uint32_t hist_w, hist_gen;
} E = { .track = -1, .lock = portMUX_INITIALIZER_UNLOCKED };

static void bands_setup(int rate)
{
    if (rate == E.bq_rate) {
        return;
    }
    E.bq_rate = rate;
    for (int k = 0; k < MEDIA_BANDS; k++) {
        const float fc = BAND_HZ[k] < rate * 0.45f ? BAND_HZ[k] : rate * 0.45f;
        const float w0 = 2 * (float) M_PI * fc / rate, q = 1.6f;
        const float al = sinf(w0) / (2 * q), a0 = 1 + al;
        E.bq[k][0] = al / a0;
        E.bq[k][1] = -2 * cosf(w0) / a0;
        E.bq[k][2] = (1 - al) / a0;
    }
    memset(E.z, 0, sizeof(E.z));
}

/* Energia per banda del blocco appena decodificato, con il campione a cui suonera' */
static void bands_push(const int16_t *x, int n)
{
    if (!E.hist) {
        return;
    }
    hist_t *h = &E.hist[E.hist_w % HIST];
    for (int k = 0; k < MEDIA_BANDS; k++) {
        const float b0 = E.bq[k][0], a1 = E.bq[k][1], a2 = E.bq[k][2];
        float x1 = E.z[k][0], x2 = E.z[k][1], y1 = E.z[k][2], y2 = E.z[k][3], e = 0;
        /* un campione su due basta per l'energia; le bande alte restano sotto Nyquist/2 */
        const int step = BAND_HZ[k] < E.bq_rate * 0.2f ? 2 : 1;
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            const float xi = x[i] * (1.0f / 32768.0f);
            const float y = b0 * (xi - x2) - a1 * y1 - a2 * y2;
            x2 = x1;
            x1 = xi;
            y2 = y1;
            y1 = y;
            if ((i % step) == 0) {
                e += y * y;
                cnt++;
            }
        }
        E.z[k][0] = x1;
        E.z[k][1] = x2;
        E.z[k][2] = y1;
        E.z[k][3] = y2;
        /* dB sotto il fondo scala -> 0..255 (da -66 dB a -6 dB) */
        const float db = 10 * log10f(e / (cnt ? cnt : 1) + 1e-10f);
        const float v = (db + 66) / 60;
        h->b[k] = (uint8_t) (v <= 0 ? 0 : (v >= 1 ? 255 : v * 255));
    }
    h->at = E.written;
    h->gen = E.hist_gen;
    E.hist_w++;
}

/* Riapre il flusso alla posizione t: base e flusso cambiano insieme per chi legge lo stato */
static void restart_stream(double t)
{
    /*
     * Sezione critica e non un seqlock: chi legge e' la UI, sullo stesso core e a priorita'
     * piu' alta; se interrompesse lo scrittore a meta' aspetterebbe per sempre un task
     * che non puo' piu' girare.
     */
    portENTER_CRITICAL(&E.lock);
    audio_stream_open(E.src->rate);
    E.base = t;
    E.written = 0;
    E.pend_n = E.pend_off = 0;
    E.eof = false;
    E.hist_gen++;
    portEXIT_CRITICAL(&E.lock);
    bands_setup(E.src->rate);
}

static kservice_t s_player;      /* il servizio del lettore, piu' sotto */

static void close_src(void)
{
    if (E.src) {
        audio_stream_close();
        E.src->close(E.src);
        E.src = NULL;
        audio_release();            /* il kernel spegne l'uscita audio se non serve ad altri */
        k_release(&s_player);
    }
    E.state = MEDIA_IDLE;
}

/*
 * Il servizio "player" (kernel.h): buffer PCM e storico delle bande esistono solo mentre c'e'
 * una sorgente, piu' 5 s. Li usa il task media (che li prende e li lascia) e la UI legge le
 * bande sotto E.lock, quindi lo spegnimento non la coglie a meta'.
 */
static bool player_start(void)
{
    hist_t *h = big_calloc(HIST, sizeof(hist_t));
    int16_t *p = heap_caps_malloc(PCM_MAX * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);    /* non IRAM */
    if (!h || !p) {
        heap_caps_free(h);
        heap_caps_free(p);
        return false;
    }
    portENTER_CRITICAL(&E.lock);
    E.hist = h;
    E.hist_w = 0;
    E.hist_gen++;
    E.pcm = p;
    portEXIT_CRITICAL(&E.lock);
    return true;
}

static void player_stop(void)
{
    portENTER_CRITICAL(&E.lock);
    hist_t *h = E.hist;
    int16_t *p = E.pcm;
    E.hist = NULL;
    E.pcm = NULL;
    portEXIT_CRITICAL(&E.lock);
    heap_caps_free(h);
    heap_caps_free(p);
}

static kservice_t s_player = {
    .name = "player",
    .ram = HIST * sizeof(hist_t) + PCM_MAX * sizeof(int16_t),
    .linger_ms = 5000,
    .start = player_start,
    .stop = player_stop,
};

/* Uscita audio e buffer del lettore per la sorgente appena aperta; se non partono la si chiude */
static bool claim_audio(void)
{
    if (k_acquire(&s_player)) {
        if (audio_acquire()) {
            return true;
        }
        k_release(&s_player);
    }
    E.src->close(E.src);
    E.src = NULL;
    E.nomem = true;
    return false;
}

/*
 * Niente RAM per il decoder: prima di dirlo, il sistema chiude le app .par in background (nk_reclaim,
 * sul thread principale) e si riprova una volta. Come iOS: l'app davanti ha la memoria.
 */
static bool s_retried;

static int s_retry_track;

static void retry_now(void *ctx)
{
    (void) ctx;
    media_play_track(s_retry_track);
}

static void reclaim_and_retry(void *data)
{
    s_retry_track = *(const int *) data;
    nk_reclaim(60 * 1024, retry_now, NULL);     /* le app .par in background vanno nello swap, poi si riprova */
}

static bool retry_after_reclaim(int i)
{
    if (s_retried) {
        return false;
    }
    s_retried = true;
    E.nomem = false;
    return rl_main_async(reclaim_and_retry, &i, sizeof(i));
}

static void start_track(int i)
{
    close_src();
    if (i < 0 || i >= E.n_music) {
        return;
    }
    E.track = i;
    char path[sizeof(E.music[0].path)];
    lib_unpark();
    xSemaphoreTake(s_lib_mx, portMAX_DELAY);
    snprintf(path, sizeof(path), "%s", E.music ? E.music[i].path : "");
    xSemaphoreGive(s_lib_mx);
    E.src = mp3_open(path);
    E.nomem = !E.src && s_open_nomem;
    if (E.nomem && retry_after_reclaim(i)) {
        return;
    }
    if (!E.src || !claim_audio()) {
        if (E.nomem && retry_after_reclaim(i)) {
            return;
        }
        return;
    }
    s_retried = false;
    E.src_music = true;
    E.duration = E.src->duration;
    restart_stream(0);
    E.state = MEDIA_PLAYING;
}

static double position(void)
{
    return E.base + audio_stream_clock();
}


static void handle(const cmd_t *c)
{
    switch (c->op) {
    case C_PLAY:
        start_track(c->i);
        break;
    case C_TOGGLE:
    case C_PAUSE: {
        if (!E.src) {
            if (c->op == C_TOGGLE && E.n_music) {
                start_track(E.track >= 0 ? E.track : 0);
            }
            break;
        }
        const bool pause = c->op == C_TOGGLE ? E.state == MEDIA_PLAYING : c->i != 0;
        if (E.state == MEDIA_ENDED) {
            break;
        }
        audio_stream_pause(pause);
        E.state = pause ? MEDIA_PAUSED : MEDIA_PLAYING;
        break;
    }
    case C_NEXT:
        if (E.n_music) {
            const bool paused = E.state == MEDIA_PAUSED;
            start_track((E.track + 1) % E.n_music);
            if (paused && E.src) {
                audio_stream_pause(true);
                E.state = MEDIA_PAUSED;
            }
        }
        break;
    case C_PREV:
        if (E.n_music) {
            const bool paused = E.state == MEDIA_PAUSED;
            if (E.src && E.src_music && position() > 3.0) {
                E.src->seek(E.src, 0);
                restart_stream(0);
            } else {
                start_track((E.track + E.n_music - 1) % E.n_music);
            }
            if (paused && E.src) {
                audio_stream_pause(true);
                E.state = MEDIA_PAUSED;
            }
        }
        break;
    case C_SEEK:
        if (E.src) {
            const bool paused = E.state == MEDIA_PAUSED;
            double t = c->t < 0 ? 0 : c->t;
            if (E.duration > 0 && t > E.duration - 0.5) {
                t = E.duration - 0.5;
            }
            if (E.src->seek(E.src, t)) {
                restart_stream(t);
                audio_stream_pause(paused);
                if (E.state == MEDIA_ENDED) {
                    E.state = MEDIA_PLAYING;
                }
            }
        }
        break;
    case C_STOP:
        close_src();
        break;
    case C_RESCAN:
        E.rescan_pending = false;
        if (storage_state() == SD_READY) {
            scan();
        } else {
            clear_library();
        }
        break;
    case C_UNPARK:
        lib_unpark();
        s_unpark_asked = false;
        break;
    case C_PLAY_PATH:
        lib_unpark();
        for (int k = 0; E.music && k < E.n_music; k++) {
            if (!strcmp(E.music[k].path, (const char *) c->src)) {
                start_track(k);
                break;
            }
        }
        free(c->src);
        break;
    case C_SOURCE:
        close_src();
        E.src = c->src;
        if (!claim_audio()) {
            break;
        }
        E.src_music = false;
        E.duration = E.src->duration;
        restart_stream(0);
        audio_stream_pause(c->i != 0);
        E.state = c->i ? MEDIA_PAUSED : MEDIA_PLAYING;
        break;
    }
}

/* ---------------------------------------------------------------- libreria */

/* ---- la lista dei brani nello swap (sull'ESP32, quando il sistema chiede RAM) */


static bool lib_unpark(void)
{
    if (!s_lib_parked) {
        return true;
    }
    xSemaphoreTake(s_lib_mx, portMAX_DELAY);
    bool ok = true;
    if (s_lib_parked) {
        void *p = NULL;
        ok = swap_unpark(&p, &s_lib_pk);
        if (!ok) {
            p = big_calloc(MEDIA_MAX, sizeof(media_track_t));
            E.n_music = 0;              /* persa (scheda tolta): si rilegge alla prossima scansione */
        }
        E.music = p;
        s_lib_parked = false;
        E.version++;
        ESP_LOGI(TAG, "libreria tornata dallo swap%s: %d brani", ok ? "" : " (PERSA)", E.n_music);
    }
    xSemaphoreGive(s_lib_mx);
    return ok;
}

/* da un lavoratore del sistema: Musica chiusa, nessuna scansione: la lista va nello swap */
static void media_pressure(size_t need)
{
    (void) need;
#if !NUCLEO_FULL
    if (s_lib_parked || !E.music || !E.n_music || music_is_open() || E.rescan_pending) {
        return;
    }
    xSemaphoreTake(s_lib_mx, portMAX_DELAY);
    /* di nuovo sotto il mutex: due pressioni insieme (la radio e un'app che si apre) passano
       tutte e due il controllo qui sopra, e la seconda non deve toccare il blocco della prima */
    void *p = E.music;
    swap_parked_t pk;
    if (!s_lib_parked && p && swap_park(&p, MEDIA_MAX * sizeof(media_track_t), MALLOC_CAP_8BIT, &pk)) {
        s_lib_pk = pk;
        E.music = NULL;
        s_lib_parked = true;
        ESP_LOGI(TAG, "libreria nello swap: %u KB alla RAM", (unsigned) (MEDIA_MAX * sizeof(media_track_t) / 1024));
    }
    xSemaphoreGive(s_lib_mx);
#endif
}

/* scheda espulsa o tolta: la libreria si svuota */
static void clear_library(void)
{
    ESP_LOGI(TAG, "libreria svuotata (scheda %d)", (int) storage_state());
    portENTER_CRITICAL(&E.lock);
    E.n_music = 0;
    E.n_video = 0;
    E.n_photos = 0;
    E.track = -1;
    portEXIT_CRITICAL(&E.lock);
    E.version++;
    E.ready = true;
}

static int cmp_track(const void *a, const void *b)
{
    return strcasecmp(((const media_track_t *) a)->path, ((const media_track_t *) b)->path);
}

static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && !strcasecmp(dot, ext) && name[0] != '.';
}

static void scan_dir(const char *dir, const char *ext, media_track_t *list, int *n, int max)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) && *n < max) {
        if (e->d_type == DT_DIR || !(has_ext(e->d_name, ext) || (!strcmp(ext, ".jpg") && has_ext(e->d_name, ".jpeg")))) {
            continue;
        }
        media_track_t *t = &list[*n];
        memset(t, 0, sizeof(*t));
        if (snprintf(t->path, sizeof(t->path), "%s/%s", dir, e->d_name) >= (int) sizeof(t->path)) {
            continue;
        }
        /* titolo di riserva: il nome del file senza estensione */
        char name[sizeof(t->title)];
        snprintf(name, sizeof(name), "%.*s", (int) (strrchr(e->d_name, '.') - e->d_name), e->d_name);
        if (!strcmp(ext, ".mp3")) {
            const int fd = open(t->path, O_RDONLY);
            mp3info_t mi;
            const bool ok = fd >= 0 && mp3_probe(fd, &mi, t);
            if (fd >= 0) {
                close(fd);
            }
            if (!ok) {
                continue;
            }
        }
        if (!strcmp(ext, ".mp4")) {
            const int fd = open(t->path, O_RDONLY);
            if (fd >= 0) {
#if NUCLEO_FULL
                t->duration = mp4_probe_duration(fd);
#endif
                close(fd);
            }
        }
        if (!t->title[0]) {
            media_fold(name, false, t->title, sizeof(t->title));
        }
        (*n)++;
    }
    closedir(d);
    qsort(list, *n, sizeof(media_track_t), cmp_track);
}

static void free_lists(void *data)
{
    media_track_t *const *l = data;
    for (int i = 0; i < 3; i++) {
        heap_caps_free(l[i]);
    }
}

static void scan(void)
{
    lib_unpark();
    media_track_t *mu = big_calloc(MEDIA_MAX, sizeof(media_track_t));
    media_track_t *vi = big_calloc(MEDIA_MAX_VIDEO, sizeof(media_track_t));
    media_track_t *ph = big_calloc(MEDIA_MAX_PHOTOS, sizeof(media_track_t));
    if (!mu || !vi || !ph) {
        heap_caps_free(mu);
        heap_caps_free(vi);
        heap_caps_free(ph);
        ESP_LOGW(TAG, "libreria: niente RAM per rileggerla, resta quella di prima");
        E.ready = true;
        return;
    }
    int nm = 0, nv = 0, np = 0;
    scan_dir(SD_ROOT "/music", ".mp3", mu, &nm, MEDIA_MAX);
    scan_dir(SD_ROOT "/video", ".mp4", vi, &nv, MEDIA_MAX_VIDEO);
    scan_dir(SD_ROOT "/photos", ".jpg", ph, &np, MEDIA_MAX_PHOTOS);
    if (!nm) {
        scan_dir(SD_ROOT, ".mp3", mu, &nm, MEDIA_MAX);
    }
    if (!nv) {
        scan_dir(SD_ROOT, ".mp4", vi, &nv, MEDIA_MAX_VIDEO);
    }
    for (int i = 0; i < nm; i++) {
        ESP_LOGI(TAG, "brano %d: %s - %s, %.0f s, %u kbit/s", i, mu[i].title, mu[i].artist,
                 (double) mu[i].duration, mu[i].kbps);
    }
    for (int i = 0; i < nv; i++) {
        ESP_LOGI(TAG, "video %d: %s", i, vi[i].title);
    }
    ESP_LOGI(TAG, "foto: %d", np);
    xSemaphoreTake(s_lib_mx, portMAX_DELAY);
    /* il brano in corso resta lo stesso anche se cambia posto nella lista */
    int track = -1;
    if (E.music && E.track >= 0 && E.track < E.n_music) {
        for (int i = 0; i < nm; i++) {
            if (!strcmp(mu[i].path, E.music[E.track].path)) {
                track = i;
                break;
            }
        }
    }
    media_track_t *old[3] = { E.music, E.video, E.photos };
    portENTER_CRITICAL(&E.lock);
    E.music = mu;
    E.video = vi;
    E.photos = ph;
    E.n_music = nm;
    E.n_video = nv;
    E.n_photos = np;
    if (E.track >= 0) {
        E.track = track >= 0 ? track : (E.src_music ? E.track : -1);
    }
    portEXIT_CRITICAL(&E.lock);
    xSemaphoreGive(s_lib_mx);
    if (track < 0 && E.src_music && E.track >= nm) {
        E.track = -1;
    }
    if (!rl_main_async(free_lists, old, sizeof(old))) {
        free_lists(old);
    }
    E.version++;
    E.ready = true;
}

/* ---------------------------------------------------------------- task */

/* scheda a caldo (storage.h), sul task della UI: tolta o espulsa si chiude il brano e si svuota la
   libreria; montata dopo l'avvio si rilegge (all'avvio la legge media_task) */
static void on_sd(sd_event_t ev)
{
    if (ev == SD_EV_LEAVING) {
        media_stop();
    }
    if (ev == SD_EV_LEAVING || E.ready) {
        media_rescan();
    }
}

/*
 * Il task del lettore vive solo mentre c'e' lavoro: un brano aperto, comandi in coda, la scansione.
 * Fermo da 2 s senza sorgente, finisce e la sua pila (8 KB) torna alla RAM; il primo comando lo
 * ricrea (post_raw). Come il servizio audio di iOS: in RAM solo mentre suona.
 */
static volatile bool s_task_on;
static portMUX_TYPE s_task_lock = portMUX_INITIALIZER_UNLOCKED;
static void media_task(void *arg);

static void ensure_task(void)
{
    bool start = false;
    portENTER_CRITICAL(&s_task_lock);
    if (!s_task_on) {
        s_task_on = true;
        start = true;
    }
    portEXIT_CRITICAL(&s_task_lock);
    /* core 1 sotto la UI: decodifica nei tempi morti fra un frame e l'altro */
    /* pila: il decoder MP3 e la scansione ne usano ~3 KB (misurato), 5 KB con il margine */
    if (start && xTaskCreatePinnedToCore(media_task, "media", MEDIA_STACK, NULL, PRIO_MEDIA, NULL, 1) != pdPASS) {
        s_task_on = false;
    }
}

static void media_task(void *arg)
{
    (void) arg;
    static bool booted;
    if (!booted) {
        booted = true;
        while (storage_state() == SD_PENDING) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (storage_state() == SD_READY) {
            scan();
        } else {
            E.version++;
            E.ready = true;
        }
    }
    for (;;) {
        /* con lavoro da fare si guarda la coda senza aspettare */
        const bool busy = E.src && !E.eof;
        cmd_t c;
        TickType_t wait = busy ? 0 : (E.src ? pdMS_TO_TICKS(10) : pdMS_TO_TICKS(2000));
        bool got = false;
        while (xQueueReceive(E.q, &c, wait) == pdTRUE) {
            handle(&c);
            wait = 0;
            got = true;
        }
        if (!E.src && !got) {
            bool quit = false;
            portENTER_CRITICAL(&s_task_lock);
            if (!E.src && uxQueueMessagesWaiting(E.q) == 0) {
                s_task_on = false;
                quit = true;
            }
            portEXIT_CRITICAL(&s_task_lock);
            if (quit) {
                vTaskDelete(NULL);
            }
            continue;
        }
        if (!E.src) {
            continue;
        }
        if (!E.eof) {
            if (!E.pend_n) {
                const int n = E.src->decode(E.src, E.pcm, PCM_MAX);
                if (n < 0 && E.src->nomem) {
                    /* niente RAM per il decoder: ci si ferma qui, senza provare i brani dopo
                       (fallirebbero tutti); Music lo dice e un tocco su play riprova */
                    ESP_LOGW(TAG, "decoder senza RAM: servono %d KB contigui, il blocco piu' grande e' %u KB",
                             MP3_DEC_RAM / 1024,
                             (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                                          MALLOC_CAP_8BIT) / 1024));
                    close_src();
                    E.nomem = true;
                    continue;
                }
                if (n <= 0) {
                    E.eof = true;
                    continue;
                }
                bands_push(E.pcm, n);
                E.pend_off = 0;
                E.pend_n = n;
            }
            /* l'anello pieno blocca qui al massimo 20 ms: i comandi non aspettano */
            const int w = audio_stream_write(E.pcm + E.pend_off, E.pend_n, 20);
            E.pend_off += w;
            E.pend_n -= w;
            E.written += w;
        } else if (E.state == MEDIA_PLAYING && audio_stream_queued() == 0) {
            if (E.src_music) {
                if (E.track + 1 < E.n_music) {
                    start_track(E.track + 1);
                } else {
                    close_src();
                    E.track = 0;
                }
            } else {
                E.state = MEDIA_ENDED;
            }
        }
    }
}

void media_init(void)
{
    E.q = xQueueCreate(8, sizeof(cmd_t));
    E.music = big_calloc(MEDIA_MAX, sizeof(media_track_t));
    E.video = big_calloc(MEDIA_MAX_VIDEO, sizeof(media_track_t));
    E.photos = big_calloc(MEDIA_MAX_PHOTOS, sizeof(media_track_t));
    s_lib_mx = xSemaphoreCreateMutex();
    nk_pressure_register(media_pressure);
#if NUCLEO_FULL
    k_acquire(&s_player);           /* con la PSRAM i buffer del lettore restano, come prima */
#endif
    esp_mp3_dec_register();
    esp_aac_dec_register();
    storage_listen(on_sd);
    storage_init();
    ensure_task();                  /* la prima scansione; poi il task vive solo quando serve */
}

/* ---------------------------------------------------------------- API */

static bool post_raw(int op, int i, double t, void *p)
{
    const cmd_t c = { .op = op, .i = i, .t = t, .src = p };
    const bool ok = E.q && xQueueSend(E.q, &c, 0) == pdTRUE;
    if (ok) {
        ensure_task();
    }
    return ok;
}

static void post(int op, int i, double t, asrc_t *src)
{
    if (!post_raw(op, i, t, src) && src) {
        src->close(src);
    }
}

bool media_library_ready(void)
{
    if (s_lib_parked) {
        media_rescan_soft();            /* nello swap: torna (nel task del lettore), intanto "READING" */
        return false;
    }
    return E.ready;
}

uint32_t media_library_version(void)
{
    return E.version;
}

int media_music_count(void)
{
    return E.ready ? E.n_music : 0;
}

const media_track_t *media_music(int i)
{
    return E.ready && !s_lib_parked && E.music && i >= 0 && i < E.n_music ? &E.music[i] : NULL;
}

int media_video_count(void)
{
    return E.ready ? E.n_video : 0;
}

const media_track_t *media_video(int i)
{
    return E.ready && i >= 0 && i < E.n_video ? &E.video[i] : NULL;
}

int media_photo_count(void)
{
    return E.ready ? E.n_photos : 0;
}

const media_track_t *media_photo(int i)
{
    return E.ready && i >= 0 && i < E.n_photos ? &E.photos[i] : NULL;
}

int media_find(const char *path, int *kind)
{
    lib_unpark();                       /* un tocco in File: la lista torna subito */
    for (int k = 0; k < 3; k++) {
        const int n = k == 0 ? E.n_music : (k == 1 ? E.n_video : E.n_photos);
        const media_track_t *l = k == 0 ? E.music : (k == 1 ? E.video : E.photos);
        for (int i = 0; i < n; i++) {
            if (!strcmp(l[i].path, path)) {
                *kind = k;
                return i;
            }
        }
    }
    return -1;
}

/* la lista dei brani torna dallo swap nel task del lettore (una richiesta per volta) */

void media_rescan_soft(void)
{
    if (!s_unpark_asked && s_lib_parked) {
        s_unpark_asked = post_raw(C_UNPARK, 0, 0, NULL);
    }
}

void media_rescan(void)
{
    if (!E.rescan_pending) {
        E.rescan_pending = true;
        if (!post_raw(C_RESCAN, 0, 0, NULL)) {
            E.rescan_pending = false;
        }
    }
}

void media_play_path(const char *path)
{
    char *p = strdup(path);
    if (p && !post_raw(C_PLAY_PATH, 0, 0, p)) {
        free(p);
    }
}

void media_play_track(int i)
{
    post(C_PLAY, i, 0, NULL);
}

void media_toggle(void)
{
    post(C_TOGGLE, 0, 0, NULL);
}

void media_pause(bool pause)
{
    post(C_PAUSE, pause, 0, NULL);
}

void media_next(void)
{
    post(C_NEXT, 0, 0, NULL);
}

void media_prev(void)
{
    post(C_PREV, 0, 0, NULL);
}

void media_seek(double t)
{
    post(C_SEEK, 0, t, NULL);
}

void media_stop(void)
{
    post(C_STOP, 0, 0, NULL);
}

void media_play_source(asrc_t *src, bool paused)
{
    post(C_SOURCE, paused, 0, src);
}

void media_status(media_status_t *st)
{
    portENTER_CRITICAL(&E.lock);
    st->state = E.state;
    st->music = E.src_music && E.state != MEDIA_IDLE;
    st->track = E.track;
    st->nomem = E.nomem;
    st->duration = E.duration;
    st->pos = st->state == MEDIA_IDLE ? 0 : position();
    portEXIT_CRITICAL(&E.lock);
    if (st->duration > 0 && st->pos > st->duration) {
        st->pos = st->duration;
    }
    st->buffering = st->state == MEDIA_PLAYING && !E.eof && audio_stream_queued() == 0;
}

void media_bands(float out[MEDIA_BANDS])
{
    memset(out, 0, sizeof(float) * MEDIA_BANDS);
    if (E.state != MEDIA_PLAYING) {
        return;
    }
    const int64_t played = (int64_t) audio_stream_played();
    /* sotto il lock: il player puo' spegnersi e liberare lo storico (al massimo 256 voci) */
    portENTER_CRITICAL(&E.lock);
    const uint32_t w = E.hist_w, gen = E.hist_gen;
    for (uint32_t k = 1; E.hist && k <= HIST && k <= w; k++) {
        const hist_t *h = &E.hist[(w - k) % HIST];
        if (h->gen != gen) {
            break;
        }
        if (h->at <= played) {
            for (int b = 0; b < MEDIA_BANDS; b++) {
                out[b] = h->b[b] * (1.0f / 255.0f);
            }
            break;
        }
    }
    portEXIT_CRITICAL(&E.lock);
}
