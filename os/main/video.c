/*
 * Nucleo - app Video: MP4 (MJPEG + AAC) a tutto schermo, in orizzontale
 *
 * Si tiene la scheda ruotata a sinistra: il lato alto del video e' il bordo
 * destro del pannello. Coordinate "orizzontali" (lx, ly) in 320 x 172:
 *   px = 172 - ly,  py = lx
 *
 * Catena:
 *  - task "vdec" (core 0, sotto il disegno): legge un fotogramma JPEG dalla
 *    scheda (lettura allineata ai settori: DMA diretta, niente copie) e lo
 *    decodifica gia' ruotato di 90 gradi in RGB565 nell'ordine del pannello,
 *    in una di 4 caselle in PSRAM;
 *  - l'audio AAC lo decodifica il motore media (core 1) nel flusso del buzzer;
 *  - la UI, a ogni refresh, mostra il fotogramma piu' recente il cui tempo e'
 *    arrivato. Il tempo del video avanza con l'orologio dei refresh (cadenza
 *    regolare 2-2-2 a 30 fps su 60 Hz) e viene agganciato con dolcezza
 *    all'orologio dell'audio, che e' quello vero: cio' che e' uscito dal buzzer.
 *
 * Il video codificato e' 320x176 (blocchi JPEG da 8 px): le 2 righe in piu'
 * per lato restano fuori dallo schermo. Altre dimensioni fino a 384x216 si
 * centrano; quelle non multiple di 8 si ruotano in software.
 */
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_jpeg_dec.h"
#include "esp_audio_dec.h"
#include "esp_aac_dec.h"
#include "fastmath.h"
#include "motion.h"
#include "font.h"
#include "media.h"
#include "mp4.h"
#include "runloop.h"
#include "storage.h"
#include "apps.h"

static const char *TAG = "video";

#define W 172
#define H 320
#define LW 320.0f
#define LH 172.0f
#define NSLOT 4
#define PRIO_VDEC 12
#define VW_MAX 384
#define VH_MAX 216

enum { S_FREE, S_BUSY, S_READY, S_SHOWN, S_RETIRED };

typedef struct {
    uint16_t *px;                   /* fw x fh, gia' ruotato, nell'ordine del pannello */
    volatile uint8_t state;
    uint32_t gen, sample, retire_at;
    double pts;
} slot_t;

typedef struct {
    volatile int refs;
    portMUX_TYPE lock;
    char path[128];
    mp4_t m;
    volatile bool ready, failed, quit, eos;
    char err[24];
    int fw, fh;
    slot_t slot[NSLOT];
    volatile uint32_t gen;          /* cambia a ogni salto */
    volatile double seek_t;
    volatile bool preview;          /* trascinando la barra: solo il fotogramma di seek_t */
    volatile double clock;          /* tempo del video secondo la UI, per recuperare se in ritardo */
    volatile bool playing;
    SemaphoreHandle_t wake;
    /* statistiche */
    uint32_t decoded, skipped, fails;
    uint64_t dec_us;
    uint32_t dec_us_max;
} vsess_t;

/* ---------------------------------------------------------------- sessione */

static void sess_release(vsess_t *s)
{
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) {
        return;
    }
    mp4_free(&s->m);
    for (int i = 0; i < NSLOT; i++) {
        free(s->slot[i].px);
    }
    vSemaphoreDelete(s->wake);
    free(s);
}

static bool read_at(int fd, uint32_t off, void *buf, uint32_t len)
{
    if (lseek(fd, off, SEEK_SET) < 0) {
        return false;
    }
    uint8_t *p = buf;
    while (len) {
        const ssize_t r = read(fd, p, len);
        if (r <= 0) {
            return false;
        }
        p += r;
        len -= (uint32_t) r;
    }
    return true;
}

/* ---------------------------------------------------------------- audio AAC o MP3 */

typedef struct {
    asrc_t base;
    vsess_t *s;
    int fd;
    uint32_t next;
    uint32_t drop;                  /* campioni da scartare: priming dell'encoder, allineamento dei salti */
    esp_audio_dec_handle_t dec;
    uint8_t *in, *out;
    uint32_t out_len;
} aacsrc_t;

static int aac_decode(asrc_t *a, int16_t *mono, int max)
{
    aacsrc_t *s = (aacsrc_t *) a;
    const mp4_track_t *t = &s->s->m.audio;
    const int ch = s->s->m.channels;
    while (s->next < t->count) {
        const uint32_t i = s->next++;
        if (!read_at(s->fd, t->off[i], s->in, t->size[i])) {
            return -1;
        }
        esp_audio_dec_in_raw_t raw = { .buffer = s->in, .len = t->size[i] };
        esp_audio_dec_out_frame_t out = { .buffer = s->out, .len = s->out_len };
        esp_audio_err_t e = esp_audio_dec_process(s->dec, &raw, &out);
        if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out.needed_size <= 32768) {
            uint8_t *nb = realloc(s->out, out.needed_size);
            if (!nb) {
                return -1;
            }
            s->out = nb;
            s->out_len = out.needed_size;
            s->next--;
            continue;
        }
        if (e != ESP_AUDIO_ERR_OK || !out.decoded_size) {
            continue;
        }
        int n = (int) (out.decoded_size / (2 * ch));
        if (n > max) {
            n = max;
        }
        const int16_t *pcm = (const int16_t *) s->out;
        int from = 0;
        if (s->drop) {
            from = (int) (s->drop < (uint32_t) n ? s->drop : (uint32_t) n);
            s->drop -= (uint32_t) from;
        }
        for (int k = from; k < n; k++) {
            mono[k - from] = ch == 1 ? pcm[k] : (int16_t) (((int32_t) pcm[2 * k] + pcm[2 * k + 1]) >> 1);
        }
        if (n - from > 0) {
            return n - from;
        }
    }
    return 0;
}

static bool aac_seek(asrc_t *a, double t)
{
    aacsrc_t *s = (aacsrc_t *) a;
    const mp4_track_t *k = &s->s->m.audio;
    /*
     * Qualche blocco prima, decodificato e scartato: l'AAC ricostruisce la sovrapposizione delle
     * finestre (un blocco), l'MP3 la riserva di bit (main_data_begin arriva a 511 byte indietro).
     */
    const uint32_t back = s->s->m.audio_codec == MP4_AUDIO_MP3 ? 3 : 1;
    uint32_t i = mp4_find(k, t);
    i = i > back ? i - back : 0;
    const double t0 = mp4_time(k, i);
    s->next = i;
    s->drop = t > t0 ? (uint32_t) ((t - t0) * s->base.rate + 0.5) : 0;
    if (t <= 0) {
        s->drop = (uint32_t) ((uint64_t) k->skip * s->base.rate / k->timescale);
    }
    esp_audio_dec_reset(s->dec);
    return true;
}

static void aac_close(asrc_t *a)
{
    aacsrc_t *s = (aacsrc_t *) a;
    if (s->dec) {
        esp_audio_dec_close(s->dec);
    }
    if (s->fd >= 0) {
        close(s->fd);
    }
    free(s->in);
    free(s->out);
    vsess_t *v = s->s;
    free(s);
    sess_release(v);
}

static asrc_t *aac_open(vsess_t *v, double start)
{
    aacsrc_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->s = v;
    __atomic_add_fetch(&v->refs, 1, __ATOMIC_ACQ_REL);
    s->fd = open(v->path, O_RDONLY);
    s->in = heap_caps_malloc(v->m.audio.max_size + 16, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s->out_len = 2048 * 2 * 2;
    s->out = malloc(s->out_len);
    esp_aac_dec_cfg_t ac = ESP_AAC_DEC_CONFIG_DEFAULT();
    ac.sample_rate = (int32_t) v->m.sample_rate;
    ac.channel = v->m.channels;
    ac.bits_per_sample = 16;
    ac.no_adts_header = true;
    esp_audio_dec_cfg_t cfg = { .type = ESP_AUDIO_TYPE_AAC, .cfg = &ac, .cfg_sz = sizeof(ac) };
    if (v->m.audio_codec == MP4_AUDIO_MP3) {
        cfg = (esp_audio_dec_cfg_t) { .type = ESP_AUDIO_TYPE_MP3 };     /* un frame intero per campione */
    }
    if (s->fd < 0 || !s->in || !s->out || esp_audio_dec_open(&cfg, &s->dec) != ESP_AUDIO_ERR_OK) {
        s->dec = NULL;
        aac_close(&s->base);
        return NULL;
    }
    s->base = (asrc_t) { .rate = (int) v->m.sample_rate, .duration = v->m.duration, .decode = aac_decode,
                         .seek = aac_seek, .close = aac_close };
    aac_seek(&s->base, start);
    return &s->base;
}

/* ---------------------------------------------------------------- decodifica video */

/* Rotazione di 90 gradi in senso orario a blocchi 8x8 (per i formati non multipli di 8) */
static void rotate90(const uint16_t *src, int w, int h, uint16_t *dst)
{
    for (int by = 0; by < h; by += 8) {
        for (int bx = 0; bx < w; bx += 8) {
            for (int y = by; y < by + 8 && y < h; y++) {
                for (int x = bx; x < bx + 8 && x < w; x++) {
                    dst[x * h + (h - 1 - y)] = src[y * w + x];
                }
            }
        }
    }
}

static void vdec_task(void *arg)
{
    vsess_t *s = arg;
    jpeg_dec_handle_t jd = NULL;
    uint8_t *jin = NULL;
    uint16_t *tmp = NULL;
    const int fd = open(s->path, O_RDONLY);
    if (fd < 0) {
        snprintf(s->err, sizeof(s->err), "CANNOT OPEN");
        goto fail;
    }
    if (!mp4_open(fd, &s->m, s->err, sizeof(s->err))) {
        goto fail;
    }
    const int vw = s->m.width, vh = s->m.height;
    if (vw < 16 || vh < 16 || vw > VW_MAX || vh > VH_MAX) {
        snprintf(s->err, sizeof(s->err), "SIZE %dX%d", vw, vh);
        goto fail;
    }
    const bool sw_rot = (vw % 8) || (vh % 8);
    s->fw = vh;
    s->fh = vw;
    for (int i = 0; i < NSLOT; i++) {
        s->slot[i].px = heap_caps_aligned_alloc(16, (size_t) vw * vh * 2, MALLOC_CAP_SPIRAM);
        if (!s->slot[i].px) {
            snprintf(s->err, sizeof(s->err), "NO MEMORY");
            goto fail;
        }
    }
    /* in RAM interna (DMA diretta dalla scheda) se il fotogramma piu' grande ci sta */
    const uint32_t jcap = s->m.video.max_size + 1024;
    jin = heap_caps_aligned_alloc(4, jcap, jcap <= 48 * 1024 ? MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA : MALLOC_CAP_SPIRAM);
    if (sw_rot) {
        tmp = heap_caps_aligned_alloc(16, (size_t) vw * vh * 2, MALLOC_CAP_SPIRAM);
    }
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    jc.rotate = sw_rot ? JPEG_ROTATE_0D : JPEG_ROTATE_90D;
    if (!jin || (sw_rot && !tmp) || jpeg_dec_open(&jc, &jd) != JPEG_ERR_OK) {
        snprintf(s->err, sizeof(s->err), "NO MEMORY");
        goto fail;
    }
    if (s->m.has_audio) {
        asrc_t *a = aac_open(s, s->seek_t);
        if (a) {
            media_play_source(a, !s->playing);
        }
    }
    ESP_LOGI(TAG, "%s: %dx%d, %u fotogrammi, %.1f s, audio %s %u Hz", s->path, vw, vh, (unsigned) s->m.video.count,
             (double) s->m.duration, !s->m.has_audio ? "no" : s->m.audio_codec == MP4_AUDIO_MP3 ? "MP3" : "AAC", (unsigned) s->m.sample_rate);
    s->ready = true;

    const mp4_track_t *v = &s->m.video;
    uint32_t gen = s->gen - 1;      /* il primo giro posiziona su seek_t */
    uint32_t next = 0;
    bool preview_done = false;
    while (!s->quit) {
        if (gen != s->gen) {
            gen = s->gen;
            portENTER_CRITICAL(&s->lock);
            for (int i = 0; i < NSLOT; i++) {
                if (s->slot[i].state == S_READY) {
                    s->slot[i].state = S_FREE;
                }
            }
            portEXIT_CRITICAL(&s->lock);
            next = mp4_find(v, s->seek_t);
            s->eos = false;
            preview_done = false;
        }
        if (s->preview && preview_done) {
            xSemaphoreTake(s->wake, pdMS_TO_TICKS(10));
            continue;
        }
        if (next >= v->count) {
            s->eos = true;
            xSemaphoreTake(s->wake, pdMS_TO_TICKS(20));
            continue;
        }
        /* in ritardo sull'orologio: si salta avanti invece di mostrare fotogrammi vecchi */
        if (s->playing && !s->preview) {
            const double lag = s->clock - mp4_time(v, next);
            if (lag > 0.12) {
                const uint32_t j = mp4_find(v, s->clock + 0.05);
                if (j > next) {
                    s->skipped += j - next;
                    next = j;
                }
            }
        }
        int k = -1;
        portENTER_CRITICAL(&s->lock);
        for (int i = 0; i < NSLOT; i++) {
            if (s->slot[i].state == S_FREE) {
                k = i;
                s->slot[i].state = S_BUSY;
                break;
            }
        }
        portEXIT_CRITICAL(&s->lock);
        if (k < 0) {
            xSemaphoreTake(s->wake, pdMS_TO_TICKS(10));
            continue;
        }
        /* lettura allineata al settore: la scheda scrive direttamente nel buffer */
        const uint32_t off = v->off[next], size = v->size[next];
        const uint32_t a0 = off & ~511u, pre = off - a0;
        const uint32_t want = (pre + size + 511) & ~511u;
        bool ok = false;
        const int64_t t0 = esp_timer_get_time();
        if (want <= jcap && lseek(fd, a0, SEEK_SET) >= 0) {
            uint32_t got = 0;
            while (got < pre + size) {
                const ssize_t r = read(fd, jin + got, want - got);
                if (r <= 0) {
                    break;
                }
                got += (uint32_t) r;
            }
            if (got >= pre + size) {
                jpeg_dec_io_t io = { .inbuf = jin + pre, .inbuf_len = (int) size,
                                     .outbuf = (uint8_t *) (sw_rot ? tmp : s->slot[k].px) };
                jpeg_dec_header_info_t hi;
                const jpeg_error_t e1 = jpeg_dec_parse_header(jd, &io, &hi);
                /* l'intestazione riporta le dimensioni d'uscita, gia' ruotate */
                const bool dims = sw_rot ? hi.width == vw && hi.height == vh : hi.width == vh && hi.height == vw;
                const jpeg_error_t e2 = e1 == JPEG_ERR_OK && dims ? jpeg_dec_process(jd, &io) : JPEG_ERR_FAIL;
                ok = e1 == JPEG_ERR_OK && e2 == JPEG_ERR_OK;
                if (!ok && s->fails++ < 3) {
                    ESP_LOGW(TAG, "jpeg %u: header %d (%ux%u) decode %d, %u byte, inizio %02x %02x", (unsigned) next, e1,
                             hi.width, hi.height, e2, (unsigned) size, jin[pre], jin[pre + 1]);
                }
                if (ok && sw_rot) {
                    rotate90(tmp, vw, vh, s->slot[k].px);
                }
#ifdef VIDEO_BLACK_CHECK
                if (ok) {
                    const uint16_t *px = s->slot[k].px;
                    int nb = 0, fx = -1, fy = -1;
                    for (int i = 0; i < vw * vh; i++) {
                        if (px[i] == 0) {
                            if (!nb++) {
                                fx = i % s->fw;
                                fy = i / s->fw;
                            }
                        }
                    }
                    if (nb) {
                        ESP_LOGW(TAG, "fotogramma %u casella %d: %d pixel neri, il primo a %d,%d", (unsigned) next, k, nb,
                                 fx, fy);
                    }
                }
#endif
            }
        }
        const uint32_t us = (uint32_t) (esp_timer_get_time() - t0);
        s->dec_us += us;
        s->dec_us_max = us > s->dec_us_max ? us : s->dec_us_max;
        portENTER_CRITICAL(&s->lock);
        if (ok && gen == s->gen) {
            s->slot[k].gen = gen;
            s->slot[k].sample = next;
            s->slot[k].pts = mp4_time(v, next);
            s->slot[k].state = S_READY;
        } else {
            s->slot[k].state = S_FREE;
        }
        portEXIT_CRITICAL(&s->lock);
        if (ok) {
            s->decoded++;
        }
        next++;
        preview_done = s->preview;
    }
    goto done;
fail:
    ESP_LOGW(TAG, "%s: %s", s->path, s->err);
    s->failed = true;
done:
    if (jd) {
        jpeg_dec_close(jd);
    }
    free(jin);
    free(tmp);
    if (fd >= 0) {
        close(fd);
    }
    sess_release(s);
    vTaskDelete(NULL);
}

static vsess_t *sess_start(const char *path, double t, bool playing)
{
    vsess_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->refs = 2;                    /* la UI e il task */
    s->lock = (portMUX_TYPE) portMUX_INITIALIZER_UNLOCKED;
    snprintf(s->path, sizeof(s->path), "%s", path);
    s->wake = xSemaphoreCreateBinary();
    s->seek_t = t;
    s->clock = t;
    s->playing = playing;
    /* core 0 sotto il disegno: i fotogrammi si preparano mentre il core 1 fa la UI */
    if (xTaskCreatePinnedToCore(vdec_task, "vdec", 6144, s, PRIO_VDEC, NULL, 0) != pdPASS) {
        vSemaphoreDelete(s->wake);
        free(s);
        return NULL;
    }
    return s;
}

static void sess_stop(vsess_t *s)
{
    if (s) {
        s->quit = true;
        xSemaphoreGive(s->wake);
        sess_release(s);
    }
}

/* ---------------------------------------------------------------- stato della UI */

enum { B_PREV, B_PLAY, B_NEXT, B_BAR = 3, B_BACK = 4 };

static struct {
    vsess_t *s;
    int vi;
    bool started;
    float now, ox, oy;
    double vt;                      /* tempo del video */
    bool playing;
    uint32_t frame_no;
    int shown;
    uint32_t show_ver;
    const uint16_t *show_px;
    int show_fw, show_fh;
    float fx, fy;                   /* angolo del fotogramma sullo schermo (per il disegno) */
    spring_t ov;                    /* comandi 0..1 */
    spring_t btn[3];
    spring_t play_s;                /* morph play <-> pausa */
    spring_t knob;
    float last_touch;
    int press;
    bool scrubbing, was_playing;
    double scrub_t;
    uint32_t scrub_gen_t;
    float sync_hold;                /* dopo un salto l'audio riparte: per un attimo niente aggancio */
    float ended_t;
    float log_t;
    uint32_t log_decoded, log_frames, log_shown;
    /*
     * Sfumature dei comandi (in orizzontale sopra e sotto, sullo schermo colonne a destra e a
     * sinistra): applicate mentre si copia il fotogramma, con l'alfa di ogni colonna, invece di
     * dodici rettangoli trasparenti larghi 8 px che finivano tutti sul codice scalare.
     */
    /* libreria (in verticale) e lettore (in orizzontale) */
    spring_t page;                  /* 0 libreria, 1 lettore */
    scroller_t list;
    int lg;                         /* gesto nella libreria */
    int row;
    spring_t row_s;
    float x0, y0;
    spring_t back_s;
    float back_lw;                  /* larghezza del pulsante LIBRARY (in orizzontale) */
    int last_vi;                    /* l'ultimo video aperto e dove era arrivato */
    double last_t;
    uint32_t lib_ver;
    bool shade_on;
    int shade_x;                    /* colonna sinistra dello schermo dell'app */
    uint8_t shade_l[64] __attribute__((aligned(16)));
    uint8_t shade_r[64] __attribute__((aligned(16)));
} V = { .shown = -1, .press = -1 };

#define SHADE_W 64
#define SHADE_STEPS 8

static void pick_frame(void)
{
    vsess_t *s = V.s;
    int best = -1;
    bool freed = false;
    portENTER_CRITICAL(&s->lock);
    const uint32_t gen = s->gen;
    for (int i = 0; i < NSLOT; i++) {
        slot_t *sl = &s->slot[i];
        if (sl->state != S_READY || sl->gen != gen) {
            continue;
        }
        /* mezzo refresh di anticipo: la soglia cade fra due refresh, mai sul bordo */
        if ((V.scrubbing || sl->pts <= V.vt + 0.008) && (best < 0 || sl->pts > s->slot[best].pts)) {
            best = i;
        }
    }
    if (best >= 0) {
        for (int i = 0; i < NSLOT; i++) {
            slot_t *sl = &s->slot[i];
            if (sl->state == S_READY && sl->gen == gen && sl->pts < s->slot[best].pts) {
                sl->state = S_FREE;     /* superato: non si mostra */
                freed = true;
            }
        }
        if (V.shown >= 0 && s->slot[V.shown].state == S_SHOWN) {
            s->slot[V.shown].state = S_RETIRED;
            s->slot[V.shown].retire_at = V.frame_no + 2;
        }
        s->slot[best].state = S_SHOWN;
        V.shown = best;
        V.show_px = s->slot[best].px;
        V.show_fw = s->fw;
        V.show_fh = s->fh;
        V.show_ver++;
        V.log_shown++;
    }
    /* la casella mostrata si libera due frame dopo: il disegno l'ha gia' letta tutta */
    for (int i = 0; i < NSLOT; i++) {
        slot_t *sl = &s->slot[i];
        if (sl->state == S_RETIRED && (int32_t) (V.frame_no - sl->retire_at) >= 0) {
            sl->state = S_FREE;
            freed = true;
        }
    }
    portEXIT_CRITICAL(&s->lock);
    if (freed) {
        xSemaphoreGive(s->wake);
    }
}

static void start_video(int i, double t)
{
    const media_track_t *mt = media_video(i);
    if (!mt) {
        return;
    }
    if (V.s) {
        sess_stop(V.s);
    }
    V.vi = i;
    V.vt = t;
    V.shown = -1;
    V.show_px = NULL;
    V.ended_t = 0;
    V.sync_hold = V.now + 0.25f;
    V.playing = true;
    V.log_t = 0;                    /* le statistiche ripartono con la sessione */
    /* senza traccia audio il motore resterebbe sulla sorgente di prima */
    media_stop();
    V.s = sess_start(mt->path, t, true);
    V.last_touch = V.now;
    spring_to(&V.ov, 1);
}

static void seek_to(double t)
{
    vsess_t *s = V.s;
    if (!s || !s->ready) {
        return;
    }
    const double dur = s->m.duration;
    t = t < 0 ? 0 : (t > dur - 0.05 ? dur - 0.05 : t);
    s->preview = false;
    s->seek_t = t;
    s->gen++;
    xSemaphoreGive(s->wake);
    V.vt = t;
    V.ended_t = 0;
    V.sync_hold = V.now + 0.25f;
    if (s->m.has_audio) {
        media_seek(t);
    }
}

static void set_playing(bool on)
{
    V.playing = on;
    if (V.s && V.s->ready && V.s->m.has_audio) {
        media_pause(!on);
    }
}

/* ---------------------------------------------------------------- libreria */

#define LM 8
#define ROW_Y0 46.0f
#define ROW_H 50.0f
#define ROW_GAP 6.0f
enum { LG_NONE, LG_ROW, LG_SCROLL };

static float list_max(void)
{
    const float content = ROW_Y0 + media_video_count() * (ROW_H + ROW_GAP) + 12;
    return content > H ? content - H : 0;
}

static int row_at(float y)
{
    const float ly = y + V.list.pos - ROW_Y0;
    if (ly < 0) {
        return -1;
    }
    const int i = (int) (ly / (ROW_H + ROW_GAP));
    return i < media_video_count() && ly - i * (ROW_H + ROW_GAP) < ROW_H ? i : -1;
}

static float long_text(float x, float y, const font_t *f, const char *s, uint16_t color, float alpha)
{
    char part[24];
    float adv = 0;
    const size_t n = strlen(s);
    for (size_t i = 0; i < n; i += sizeof(part) - 1) {
        snprintf(part, sizeof(part), "%s", s + i);
        adv += gfx_text(x + adv, y, f, part, color, alpha, ALIGN_LEFT, 0);
    }
    return adv;
}

static void fmt_time(char *b, int n, double s, bool minus);

/* nel lettore: pausa e ritorno alla lista (la sessione si chiude, la posizione resta) */
static void go_library(void)
{
    if (V.s) {
        V.last_vi = V.vi;
        V.last_t = V.ended_t ? 0 : V.vt;
        sess_stop(V.s);
        V.s = NULL;
    }
    V.show_px = NULL;
    V.shown = -1;
    V.shade_on = false;
    media_stop();
    spring_to(&V.page, 0);
}

static void open_player(int i)
{
    start_video(i, i == V.last_vi ? V.last_t : 0);
    spring_to(&V.page, 1);
}

static void draw_library(float ox, float oy)
{
    gfx_dottext(ox + LM + 4, oy + 16, 2.4f, 1.9f, "VIDEOS", C_TEXT2, 1, 0, ALIGN_LEFT, 1);
    const char *big = NULL, *small = NULL;
    if (storage_state() == SD_ABSENT) {
        big = "NO CARD";
        small = "Insert a microSD card";
    } else if (!media_library_ready()) {
        big = "READING";
        small = "Looking for videos...";
    } else if (!media_video_count()) {
        big = "NO VIDEOS";
        small = "Sync or copy .mp4 files to /video";
    }
    if (big) {
        gfx_dottext(ox + W / 2, oy + 130, 3.0f, 2.4f, big, C_TEXT, 1, 0.08f, ALIGN_CENTER, 1);
        gfx_text(ox + W / 2, oy + 172, &font_label, small, C_TEXT2, 1, ALIGN_CENTER, 0.6f);
        return;
    }
    const int n = media_video_count();
    char cnt[8];
    snprintf(cnt, sizeof(cnt), "%d", n);
    gfx_dottext(ox + W - LM - 4, oy + 16, 2.4f, 1.9f, cnt, C_TEXT3, 1, 0, ALIGN_RIGHT, 1);
    const uint16_t acc = ui_accent();
    gfx_clip(ox, oy + 36, ox + W, oy + H);
    for (int i = 0; i < n; i++) {
        const float y = oy + ROW_Y0 + i * (ROW_H + ROW_GAP) - V.list.pos;
        if (y > oy + H || y + ROW_H < oy + 30) {
            continue;
        }
        const media_track_t *t = media_video(i);
        const float sc = i == V.row ? V.row_s.x : 1;
        const float rw = (W - 2 * LM) * sc, rh = ROW_H * sc;
        gfx_rect(ox + W / 2 - rw / 2, y + ROW_H / 2 - rh / 2, rw, rh, 14 * sc, C_TILE, 1);
        /* schermo a punti con il triangolo del play */
        const float ix = ox + LM + 12, iy = y + ROW_H / 2;
        gfx_rect(ix, iy - 11, 32, 22, 6, C_TILE2, 1);
        gfx_tri(ix + 13, iy - 6, ix + 13, iy + 6, ix + 22, iy, i == V.last_vi && V.last_t > 0 ? acc : C_TEXT, 1, 7);
        char sub[32];
        if (t->duration > 0) {
            fmt_time(sub, sizeof(sub), t->duration, false);
        } else {
            snprintf(sub, sizeof(sub), "MJPEG");
        }
        if (i == V.last_vi && V.last_t > 1) {
            char at[16];
            fmt_time(at, sizeof(at), V.last_t, false);
            const size_t l = strlen(sub);
            snprintf(sub + l, sizeof(sub) - l, "  RESUME %s", at);
        }
        gfx_clip(ox + LM + 50, oy + 36, ox + W - LM - 8, oy + H);
        long_text(ox + LM + 54, y + 22, &font_body, t->title, C_TEXT, 1);
        gfx_text(ox + LM + 54, y + 39, &font_label, sub, C_TEXT2, 1, ALIGN_LEFT, 0);
        gfx_clip(ox, oy + 36, ox + W, oy + H);
    }
    gfx_noclip();
}

static void library_touch(int phase, float x, float y, float vx, float vy)
{
    (void) vx;
    if (phase == 0) {
        V.x0 = x;
        V.y0 = y;
        V.lg = LG_NONE;
        V.row = y > 36 ? row_at(y) : -1;
        if (V.row >= 0) {
            V.lg = LG_ROW;
            spring_params(&V.row_s, 0.2f, 1.0f);
            spring_to(&V.row_s, 0.96f);
        }
        return;
    }
    if (phase == 1) {
        if (V.lg != LG_SCROLL && (fabsf(x - V.x0) > 8 || fabsf(y - V.y0) > 8)) {
            spring_params(&V.row_s, 0.38f, 0.58f);
            spring_to(&V.row_s, 1);
            V.lg = LG_SCROLL;
            scroller_grab(&V.list, V.y0);
        }
        if (V.lg == LG_SCROLL) {
            scroller_drag(&V.list, y);
        }
        return;
    }
    if (V.lg == LG_SCROLL) {
        scroller_release(&V.list, vy);
    } else if (V.lg == LG_ROW) {
        spring_params(&V.row_s, 0.38f, 0.58f);
        spring_to(&V.row_s, 1);
        if (phase == 2) {
            open_player(V.row);
        }
    }
    V.lg = LG_NONE;
}

static int s_pending_path = -1;

void video_open_path(const char *path)
{
    int kind;
    const int i = media_find(path, &kind);
    s_pending_path = kind == 1 ? i : -1;
}

static bool video_landscape(void)
{
    return V.page.target > 0.5f;
}

/* ---------------------------------------------------------------- app */

static void video_open(void)
{
    V.started = false;
    V.press = -1;
    V.scrubbing = false;
    spring_init(&V.ov, 1, 0.3f, 0.95f);
    for (int i = 0; i < 3; i++) {
        spring_init(&V.btn[i], 1, 0.35f, 0.6f);
    }
    spring_init(&V.play_s, 1, 0.22f, 0.85f);
    spring_init(&V.knob, 0, 0.25f, 0.8f);
    spring_init(&V.page, 0, 0.34f, 0.9f);
    spring_init(&V.row_s, 1, 0.3f, 0.7f);
    spring_init(&V.back_s, 1, 0.3f, 0.7f);
    scroller_init(&V.list, 0, list_max());
    V.lib_ver = media_library_version();
    V.row = -1;
    V.lg = LG_NONE;
    V.log_t = 0;
    if (s_pending_path >= 0) {
        open_player(s_pending_path);
        spring_set(&V.page, 1);
        s_pending_path = -1;
    }
}

static void video_close(void)
{
    if (V.s) {
        V.last_vi = V.vi;
        V.last_t = V.ended_t ? 0 : V.vt;
    }
    sess_stop(V.s);
    V.s = NULL;
    V.show_px = NULL;
    V.shown = -1;
    media_stop();
}

static void video_frame(float now, float dt)
{
    V.now = now;
    V.frame_no++;
    spring_step(&V.ov, dt);
    for (int i = 0; i < 3; i++) {
        spring_step(&V.btn[i], dt);
    }
    spring_to(&V.play_s, V.playing ? 1 : 0);
    spring_step(&V.play_s, dt);
    spring_step(&V.knob, dt);
    spring_step(&V.page, dt);
    spring_step(&V.row_s, dt);
    spring_step(&V.back_s, dt);
    if (V.lib_ver != media_library_version()) {
        V.lib_ver = media_library_version();
        V.last_vi = -1;
    }
    V.list.max = list_max();
    scroller_step(&V.list, dt);

    vsess_t *s = V.s;
    if (!s || !s->ready) {
        return;
    }

    /* orologio: refresh dopo refresh, agganciato all'audio */
    media_status_t st;
    media_status(&st);
    const bool audio = s->m.has_audio;
    if (V.playing && !V.scrubbing) {
        V.vt += dt;
        if (audio && now >= V.sync_hold && st.state != MEDIA_IDLE && !st.music) {
            const double err = st.pos - V.vt;
            if (st.buffering || fabs(err) > 0.12) {
                V.vt = st.pos;              /* audio fermo o lontano: si segue lui */
            } else {
                V.vt += err * 0.06;         /* correzione dolce, invisibile */
            }
        }
    }
    s->clock = V.vt;
    s->playing = V.playing && !V.scrubbing;
    pick_frame();

    /* fine: si passa al video successivo (e dall'ultimo al primo) */
    const bool ended = V.vt >= s->m.duration - 0.02 || (audio && st.state == MEDIA_ENDED && s->eos);
    if (ended && V.playing && !V.scrubbing) {
        if (!V.ended_t) {
            V.ended_t = now;
        } else if (now - V.ended_t > 0.8f) {
            start_video((V.vi + 1) % media_video_count(), 0);
            return;
        }
    }
    if (V.playing && !V.scrubbing && V.press < 0 && now - V.last_touch > 3.0f) {
        spring_to(&V.ov, 0);
    }

    /* statistiche ogni 5 s sulla coda di log */
    if (now - V.log_t > 5.0f) {
        if (V.log_t > 0) {
            const uint32_t dn = s->decoded - V.log_decoded;
            rl_log("video: t %.1f s, decodificati %u (%.1f/s), mostrati %u, saltati %u, jpeg medio %.1f ms max %.1f ms",
                   V.vt, (unsigned) dn, dn / (now - V.log_t), (unsigned) (V.log_shown - V.log_frames),
                   (unsigned) s->skipped, s->decoded ? (double) s->dec_us / s->decoded / 1000.0 : 0.0,
                   s->dec_us_max / 1000.0);
        }
        V.log_t = now;
        V.log_decoded = s->decoded;
        V.log_frames = V.log_shown;
    }
}

/* ---------------------------------------------------------------- disegno in orizzontale */

static inline float PX(float ly)
{
    return V.ox + LH - ly;
}

static inline float PY(float lx)
{
    return V.oy + lx;
}

static void lrect(float lx, float ly, float lw, float lh, float r, uint16_t c, float a)
{
    gfx_rect(PX(ly + lh), PY(lx), lh, lw, r, c, a);
}

static void ldot(float lx, float ly, float d, uint16_t c, float a)
{
    gfx_dot(PX(ly), PY(lx), d, c, a);
}

static void ltri(float x0, float y0, float x1, float y1, float x2, float y2, uint16_t c, float a)
{
    gfx_tri(PX(y0), PY(x0), PX(y1), PY(x1), PX(y2), PY(x2), c, a, 7);
}

/* testo a punti; ly = bordo alto delle lettere */
static void ltext(float lx, float ly, float pitch, float dot, const char *s, uint16_t c, float a, int align)
{
    gfx_dottext_vert(PX(ly), PY(lx), pitch, dot, s, c, a, align);
}

static void IRAM_ATTR video_raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1,
                                   int y1)
{
    (void) ctx;
    const uint16_t *px = V.show_px;
    const int fw = V.show_fw, fh = V.show_fh;
    const int fx = (int) lroundf(V.fx), fy = (int) lroundf(V.fy);
    const int cx0 = x0 > fx ? x0 : fx, cx1 = x1 < fx + fw ? x1 : fx + fw;
    if (!px || cx0 >= cx1) {
        return;
    }
    for (int y = y0; y < y1; y++) {
        const int row = y - fy;
        if (row >= 0 && row < fh) {
            memcpy(buf + (y - by0) * stride + (cx0 - bx0), px + row * fw + (cx0 - fx), (cx1 - cx0) * 2);
        }
    }
    if (!V.shade_on) {
        return;
    }
    for (int k = 0; k < 2; k++) {
        const int rx = V.shade_x + (k ? W - SHADE_W : 0);
        const uint8_t *al = k ? V.shade_r : V.shade_l;
        const int sx0 = x0 > rx ? x0 : rx, sx1 = x1 < rx + SHADE_W ? x1 : rx + SHADE_W;
        if (sx0 >= sx1) {
            continue;
        }
        for (int y = y0; y < y1; y++) {
            gfx_shade_span(buf + (y - by0) * stride + (sx0 - bx0), sx1 - sx0, al + (sx0 - rx));
        }
    }
}

static const float BTN_LX[3] = { 92, 160, 228 };
#define BTN_LY 80.0f
#define BAR_LY 147.0f
#define BAR_LX0 62.0f
#define BAR_LX1 258.0f

static void center_text(const char *big, const char *small)
{
    ltext(LW / 2, 64, 3.0f, 2.4f, big, C_TEXT, 1, ALIGN_CENTER);
    if (small) {
        ltext(LW / 2, 100, 1.8f, 1.4f, small, C_TEXT2, 1, ALIGN_CENTER);
    }
}

static void fmt_time(char *b, int n, double s, bool minus)
{
    const int t = s < 0 ? 0 : (int) s;
    snprintf(b, n, "%s%d:%02d", minus ? "-" : "", (t / 60) % 1000, t % 60);
}

static void player_draw(float ox, float oy)
{
    V.ox = ox;
    V.oy = oy;
    const float la = gfx_get_layer_alpha();
    vsess_t *s = V.s;

    /* intensita' delle sfumature dei comandi: cambia con la comparsa dei comandi e con l'app */
    const float shade = s && s->ready && !s->failed ? V.ov.x * la : 0;
    const uint32_t shade_q = (uint32_t) lroundf(clampf(shade, 0, 1) * 255);
    V.shade_on = V.show_px && shade_q > 0;
    if (V.shade_on) {
        V.shade_x = (int) lroundf(ox);
        for (int c = 0; c < SHADE_W; c++) {
            V.shade_l[c] = (uint8_t) lroundf(0.55f * (1 - (c >> 3) / (float) SHADE_STEPS) * shade * 32);
            V.shade_r[c] = (uint8_t) lroundf(0.55f * (1 - ((SHADE_W - 1 - c) >> 3) / (float) SHADE_STEPS) * shade * 32);
        }
    }
    if (V.show_px) {
        V.fx = ox + (W - V.show_fw) * 0.5f;
        V.fy = oy + (H - V.show_fh) * 0.5f;
        gfx_layer_alpha(1);
        gfx_custom(fmaxf(V.fx, ox), fmaxf(V.fy, oy), fminf(V.show_fw, W), fminf(V.show_fh, H), video_raster, NULL,
                   V.show_ver * 256u + (V.shade_on ? shade_q : 0));
        if (la < 0.999f) {
            gfx_rect(ox, oy, W, H, 0, C_BG, 1 - la);
        }
        gfx_layer_alpha(la);
    }

    if (storage_state() == SD_ABSENT) {
        center_text("NO CARD", "INSERT A MICROSD CARD");
        return;
    }
    if (!media_library_ready()) {
        center_text("READING", NULL);
        return;
    }
    if (!media_video_count()) {
        center_text("NO VIDEOS", "COPY MP4 FILES TO /VIDEO");
        return;
    }
    if (s && s->failed) {
        center_text("CANNOT PLAY", s->err);
    } else if (!V.show_px) {
        /* attesa del primo fotogramma: tre punti che pulsano */
        for (int i = 0; i < 3; i++) {
            const float p = 0.5f + 0.5f * fsin(V.now * 6.0f - i * 0.9f);
            ldot(LW / 2 - 14 + i * 14, LH / 2, 5 + 2 * p, C_TEXT2, 0.4f + 0.6f * p);
        }
    }

    const float o = V.ov.x;
    if (o < 0.01f || !s) {
        return;
    }
    gfx_layer_alpha(la * o);

    /* sfumature sopra e sotto: il testo si legge su qualunque immagine (sul fotogramma le fa video_raster) */
    if (!V.shade_on) {
        for (int i = 0; i < SHADE_STEPS; i++) {
            const float a = 0.55f * (1 - i / (float) SHADE_STEPS);
            lrect(0, i * 8, LW, 8, 0, C_BG, a);
            lrect(0, LH - (i + 1) * 8, LW, 8, 0, C_BG, a);
        }
    }
    gfx_layer_alpha(la * o);

    /* in alto: LIBRARY a sinistra, la posizione nella lista a destra; il titolo sopra la barra */
    {
        const float bs = V.back_s.x, bw = 98, bh = 26, bx = 10, by = 8;
        lrect(bx + bw * (1 - bs) / 2, by + bh * (1 - bs) / 2, bw * bs, bh * bs, bh * bs / 2, C_BG, 0.5f);
        for (int i = -2; i <= 2; i++) {
            ldot(bx + 11 + (i < 0 ? -i : i) * 2.2f * bs, by + bh / 2 + i * 2.2f * bs, 2.5f * bs, C_TEXT, 1);
        }
        ltext(bx + 22, by + bh / 2 - 3.5f * 1.6f, 1.6f, 1.3f, "LIBRARY", C_TEXT, 1, ALIGN_LEFT);
        V.back_lw = bw;
    }
    const media_track_t *mt = media_video(V.vi);
    char title[28], idx[24];
    snprintf(title, sizeof(title), "%.26s", mt ? mt->title : "");
    if (s->ready && s->m.title[0]) {
        media_fold(s->m.title, false, title, sizeof(title));
        title[26] = 0;
    }
    for (char *c = title; *c; c++) {
        *c = (char) (*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
    }
    ltext(16, 117, 1.8f, 1.5f, title, C_TEXT, 1, ALIGN_LEFT);
    snprintf(idx, sizeof(idx), "%d/%d", V.vi + 1, media_video_count());
    ltext(LW - 16, 14, 2.0f, 1.6f, idx, C_TEXT2, 1, ALIGN_RIGHT);

    if (!s->ready || s->failed) {
        gfx_layer_alpha(la);
        return;
    }
    /* barra e tempi */
    const double dur = s->m.duration;
    const double pos = V.scrubbing ? V.scrub_t : V.vt;
    const float f = dur > 0 ? clampf((float) (pos / dur), 0, 1) : 0;
    const float bw = BAR_LX1 - BAR_LX0, k = V.knob.x, th = 4 + 2 * k;
    lrect(BAR_LX0, BAR_LY - th / 2, bw, th, th / 2, C_TEXT, 0.3f);
    if (f > 0) {
        lrect(BAR_LX0, BAR_LY - th / 2, fmaxf(bw * f, th), th, th / 2, k > 0.01f ? ui_accent() : C_TEXT, 1);
    }
    ldot(BAR_LX0 + bw * f, BAR_LY, 8 + 8 * k, C_TEXT, 1);
    char a[24], b[24];
    fmt_time(a, sizeof(a), pos, false);
    fmt_time(b, sizeof(b), dur - pos, true);
    ltext(16, BAR_LY - 5.5f, 1.6f, 1.3f, a, C_TEXT, 1, ALIGN_LEFT);
    ltext(LW - 16, BAR_LY - 5.5f, 1.6f, 1.3f, b, C_TEXT, 1, ALIGN_RIGHT);

    /* comandi al centro */
    for (int i = 0; i < 3; i++) {
        const float sc = V.btn[i].x, cx = BTN_LX[i], cy = BTN_LY;
        if (i == B_PLAY) {
            ldot(cx, cy, 50 * sc, C_TEXT, 0.95f);
            const float p = V.play_s.x;
            if (p < 0.98f) {
                const float z = sc * (1 - p * 0.4f);
                ltri(cx - 6 * z + 2, cy - 10 * z, cx - 6 * z + 2, cy + 10 * z, cx + 11 * z + 2, cy, C_BG, 1 - p);
            }
            if (p > 0.02f) {
                const float z = sc * (0.6f + p * 0.4f);
                lrect(cx - 8 * z, cy - 10 * z, 6 * z, 20 * z, 1.5f * z, C_BG, p);
                lrect(cx + 2 * z, cy - 10 * z, 6 * z, 20 * z, 1.5f * z, C_BG, p);
            }
        } else {
            const float d = i == B_NEXT ? 1 : -1;
            ldot(cx, cy, 40 * sc, C_BG, 0.35f);
            ltri(cx - 7 * d * sc, cy - 9 * sc, cx - 7 * d * sc, cy + 9 * sc, cx + 6 * d * sc, cy, C_TEXT, 1);
            lrect(i == B_NEXT ? cx + 6 * sc : cx - 9 * sc, cy - 9 * sc, 3 * sc, 18 * sc, 1, C_TEXT, 1);
        }
    }
    gfx_layer_alpha(la);
}

/* Libreria e lettore in dissolvenza incrociata */
static void video_draw(float ox, float oy)
{
    /*
     * Dissolvenza attraverso il nero: prima la lista si scurisce, poi il lettore esce dal nero.
     * Il fotogramma si copia sempre opaco; si miscela solo il rettangolo nero (kernel PIE).
     */
    const float p = clampf(V.page.x, 0, 1);
    V.ox = ox;
    V.oy = oy;
    if (p < 0.5f) {
        V.shade_on = false;
        draw_library(ox, oy);
        if (p > 0.001f) {
            gfx_rect(ox, oy, W, H, 0, C_BG, p * 2);
        }
    } else {
        player_draw(ox, oy);
        if (p < 0.999f) {
            gfx_rect(ox, oy, W, H, 0, C_BG, (1 - p) * 2);
        }
    }
}

/* ---------------------------------------------------------------- tocchi */

static int hit_button(float lx, float ly)
{
    if (lx < 10 + V.back_lw + 8 && ly < 44) {
        return B_BACK;
    }
    for (int i = 0; i < 3; i++) {
        const float dx = lx - BTN_LX[i], dy = ly - BTN_LY;
        if (dx * dx + dy * dy < 30 * 30) {
            return i;
        }
    }
    if (ly > BAR_LY - 18 && ly < BAR_LY + 18 && lx > BAR_LX0 - 14 && lx < BAR_LX1 + 14) {
        return B_BAR;
    }
    return -1;
}

static double bar_time(float lx)
{
    const double dur = V.s && V.s->ready ? V.s->m.duration : 0;
    return dur * clampf((lx - BAR_LX0) / (BAR_LX1 - BAR_LX0), 0, 1);
}

static void scrub_preview(double t)
{
    vsess_t *s = V.s;
    V.scrub_t = t;
    /* un fotogramma nuovo solo se la posizione si e' spostata di almeno un fotogramma */
    const uint32_t ft = (uint32_t) (t * 30);
    if (ft != V.scrub_gen_t) {
        V.scrub_gen_t = ft;
        s->seek_t = t;
        s->preview = true;
        s->gen++;
        xSemaphoreGive(s->wake);
    }
}

static void video_touch(int phase, float x, float y, float vx, float vy)
{
    if (!video_landscape()) {
        library_touch(phase, x, y, vx, vy);
        return;
    }
    (void) vx;
    (void) vy;
    const float lx = y - V.oy, ly = LH - (x - V.ox);
    V.last_touch = V.now;
    const bool shown = V.ov.target > 0.5f && V.ov.x > 0.3f;
    vsess_t *s = V.s;
    const bool live = s && s->ready && !s->failed;
    if (phase == 0) {
        V.press = shown ? hit_button(lx, ly) : -1;
        if (!live && V.press != B_BACK) {
            V.press = -1;
        }
        if (V.press == B_BACK) {
            spring_params(&V.back_s, 0.2f, 1.0f);
            spring_to(&V.back_s, 0.9f);
        } else if (V.press >= 0 && V.press < 3) {
            spring_params(&V.btn[V.press], 0.2f, 1.0f);
            spring_to(&V.btn[V.press], 0.86f);
        } else if (V.press == B_BAR) {
            V.scrubbing = true;
            V.was_playing = V.playing;
            if (s->m.has_audio && V.playing) {
                media_pause(true);
            }
            V.scrub_gen_t = UINT32_MAX;
            scrub_preview(bar_time(lx));
            spring_to(&V.knob, 1);
        }
        return;
    }
    if (phase == 1) {
        if (V.press == B_BAR) {
            scrub_preview(bar_time(lx));
        } else if (V.press >= 0 && hit_button(lx, ly) != V.press) {
            spring_t *sp = V.press == B_BACK ? &V.back_s : &V.btn[V.press];
            spring_params(sp, 0.38f, 0.58f);
            spring_to(sp, 1);
            V.press = -1;
        }
        return;
    }
    const int p = V.press;
    V.press = -1;
    if (p == B_BACK) {
        spring_params(&V.back_s, 0.38f, 0.58f);
        spring_to(&V.back_s, 1);
        if (phase == 2) {
            go_library();
        }
        return;
    }
    if (p == B_BAR) {
        V.scrubbing = false;
        spring_to(&V.knob, 0);
        seek_to(V.scrub_t);
        set_playing(V.was_playing);
        return;
    }
    if (p >= 0) {
        spring_params(&V.btn[p], 0.38f, 0.58f);
        spring_to(&V.btn[p], 1);
        if (p == B_PLAY) {
            if (V.ended_t && !V.playing) {
                seek_to(0);
            }
            set_playing(!V.playing);
        } else if (p == B_PREV) {
            if (V.vt > 3.0) {
                seek_to(0);
            } else {
                start_video((V.vi + media_video_count() - 1) % media_video_count(), 0);
            }
        } else {
            start_video((V.vi + 1) % media_video_count(), 0);
        }
        return;
    }
    if (phase == 2) {
        /* tocco libero: mostra o nasconde i comandi */
        spring_to(&V.ov, shown ? 0 : 1);
    }
}

static const uint8_t ICON_VIDEO[7] = { 0x7F, 0x41, 0x49, 0x4D, 0x49, 0x41, 0x7F };

const app_t app_video = {
    .name = "Video",
    .icon = ICON_VIDEO,
    .fullscreen = true,
    .landscape = true,
    .is_landscape = video_landscape,
    .open = video_open,
    .close = video_close,
    .frame = video_frame,
    .draw = video_draw,
    .touch = video_touch,
};
