/*
 * Nucleo SDK - NucleoMedia: NMMovie e NMPlayerView (vedi Nucleo/NucleoMedia.h)
 *
 * NMMovie legge del file MP4 solo le intestazioni di moov: le tabelle dei campioni (dove sta ogni
 * fotogramma e quanto e' lungo) restano sulla scheda e si leggono a finestre di 64 voci mentre il film
 * va avanti. In RAM: ~1 KB per film, qualunque sia la durata.
 *
 * NMPlayerView ha un motore nella RAM del sistema: due fotogrammi a 256 colori (tavolozza fissa
 * 6x7x6 con retinatura ordinata), decodificati dal TJpgDec della ROM su un task del core 0 che esiste
 * solo mentre c'e' da decodificare. La UI mostra il fotogramma pronto quando arriva il suo tempo; se la
 * decodifica resta indietro si saltano fotogrammi (in MJPEG ognuno sta in piedi da solo), il tempo del
 * film non rallenta mai. Il JPEG arriva dalla scheda a pezzi da 512 byte: nessun buffer del fotogramma.
 *
 * Il motore appartiene al processo che ha creato la vista: quando l'app va in background si ferma e
 * restituisce i fotogrammi (par.c, nm_proc_suspend); quando il processo finisce si libera tutto, file
 * compresi (nm_proc_gone), anche se la zona dell'app se ne e' gia' andata.
 */
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32
#include "esp32/rom/tjpgd.h"
#elif CONFIG_IDF_TARGET_ESP32S3
#include "esp32s3/rom/tjpgd.h"
#endif
#include "Nucleo/NucleoMedia.h"
#include "apps.h"
#include "nk.h"
#include "runloop.h"

static const char *TAG = "nm";

#define FCC(a, b, c, d) ((uint32_t) (a) << 24 | (uint32_t) (b) << 16 | (uint32_t) (c) << 8 | (uint32_t) (d))
#define SZ_WIN      64              /* voci di stsz lette insieme */
#define CO_WIN      32              /* voci di stco */
#define STSC_MAX    64
#define STTS_MAX    8
#define WORK_BYTES  3100            /* lavoro del TJpgDec della ROM */
#define PRIO_DEC    12              /* core 0: sotto il disegno (20), l'audio e la rete */
#define MAX_W       160             /* fotogramma in RAM: al massimo 160 x 120 */
#define MAX_H       120

/* ---------------------------------------------------------------- film */

struct NMMovie {
    NFObject obj;
    int fd;
    char path[96];
    uint16_t w, h;
    uint32_t count, timescale;
    float duration, fps;
    bool audio;
    bool cfr;                       /* tempi dalla frequenza media (stts troppo lunga) */
    uint32_t sz_const, sz_pos;
    uint32_t co_pos, nchunks;
    bool co64;
    uint32_t nstsc;
    uint32_t stsc_first[STSC_MAX], stsc_spc[STSC_MAX];
    uint32_t nstts;
    uint32_t stts_n[STTS_MAX], stts_d[STTS_MAX];
    /* finestre delle tabelle e cursore (solo il task di decodifica, o chi apre) */
    uint32_t sz_base, sz_n;
    uint32_t sz[SZ_WIN];
    uint32_t co_base, co_n;
    uint32_t co[CO_WIN];
    bool cur_ok;
    uint32_t cur_s, cur_chunk, cur_in, cur_off, cur_run;
};

/* i file aperti dai film, per processo: se il processo finisce senza chiuderli li chiude il sistema */
#define FDS 6
static struct {
    nk_proc_t *proc;
    int fd;
} s_fds[FDS];
static portMUX_TYPE s_fd_lock = portMUX_INITIALIZER_UNLOCKED;

static void fd_track(int fd, nk_proc_t *p)
{
    portENTER_CRITICAL(&s_fd_lock);
    for (int i = 0; i < FDS; i++) {
        if (!s_fds[i].proc) {
            s_fds[i].proc = p;
            s_fds[i].fd = fd;
            break;
        }
    }
    portEXIT_CRITICAL(&s_fd_lock);
}

static void fd_close(int fd)
{
    if (fd < 0) {
        return;
    }
    portENTER_CRITICAL(&s_fd_lock);
    for (int i = 0; i < FDS; i++) {
        if (s_fds[i].proc && s_fds[i].fd == fd) {
            s_fds[i].proc = NULL;
        }
    }
    portEXIT_CRITICAL(&s_fd_lock);
    close(fd);
}

static void movie_dealloc(void *self)
{
    NMMovie *m = self;
    fd_close(m->fd);
    m->fd = -1;
}

static const NFClass kNMMovie = { "NMMovie", &kNFObject, sizeof(NMMovie), NULL, movie_dealloc };

static inline uint32_t be32(const uint8_t *p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static bool rd(int fd, uint32_t pos, void *buf, size_t n)
{
    return lseek(fd, (off_t) pos, SEEK_SET) == (off_t) pos && read(fd, buf, n) == (ssize_t) n;
}

typedef struct {
    uint32_t type, body, end;
} box_t;

/* il box che comincia a pos, tutto dentro lim */
static bool box_at(int fd, uint32_t pos, uint32_t lim, box_t *b)
{
    uint8_t h[16];
    if (pos >= lim || lim - pos < 8 || !rd(fd, pos, h, 8)) {
        return false;
    }
    uint64_t size = be32(h);
    uint32_t hdr = 8;
    b->type = be32(h + 4);
    if (size == 1) {
        if (!rd(fd, pos + 8, h + 8, 8)) {
            return false;
        }
        size = (uint64_t) be32(h + 8) << 32 | be32(h + 12);
        hdr = 16;
    } else if (size == 0) {
        size = lim - pos;
    }
    if (size < hdr || size > lim - pos) {
        return false;
    }
    b->body = pos + hdr;
    b->end = pos + (uint32_t) size;
    return true;
}

static bool box_find(int fd, uint32_t from, uint32_t lim, uint32_t type, box_t *out)
{
    box_t b;
    for (uint32_t p = from; box_at(fd, p, lim, &b); p = b.end) {
        if (b.type == type) {
            *out = b;
            return true;
        }
    }
    return false;
}

static bool desc_len(const uint8_t **p, const uint8_t *end, uint32_t *l)
{
    *l = 0;
    for (int i = 0; i < 4 && *p < end; i++) {
        const uint8_t c = *(*p)++;
        *l = *l << 7 | (c & 0x7F);
        if (!(c & 0x80)) {
            return true;
        }
    }
    return false;
}

/* esds: e' JPEG (objectTypeIndication 0x6C)? */
static bool esds_jpeg(const uint8_t *b, uint32_t len)
{
    const uint8_t *p = b + 4, *end = b + len;
    uint32_t l;
    if (len < 8 || *p++ != 0x03 || !desc_len(&p, end, &l) || end - p < 3) {
        return false;
    }
    p += 2;
    const uint8_t fl = *p++;
    if (fl & 0x80) {
        p += 2;
    }
    if ((fl & 0x40) && p < end) {
        p += 1 + *p;
    }
    if (fl & 0x20) {
        p += 2;
    }
    return p < end && *p++ == 0x04 && desc_len(&p, end, &l) && p < end && *p == 0x6C;
}

static bool sample_entry_jpeg(int fd, const box_t *stsd, uint16_t *w, uint16_t *h)
{
    uint8_t e[200];
    const uint32_t at = stsd->body + 8;
    if (stsd->end < at + 36 || !rd(fd, at, e, 36)) {
        return false;
    }
    const uint32_t elen = be32(e), fmt = be32(e + 4);
    *w = (uint16_t) (e[32] << 8 | e[33]);
    *h = (uint16_t) (e[34] << 8 | e[35]);
    if (fmt == FCC('j', 'p', 'e', 'g') || fmt == FCC('m', 'j', 'p', 'a') || fmt == FCC('m', 'j', 'p', 'b')) {
        return true;
    }
    if (fmt != FCC('m', 'p', '4', 'v') || elen < 86 + 8) {
        return false;
    }
    /* mp4v: l'esds fra i figli della voce (dopo gli 86 byte fissi) dice se e' MJPEG */
    box_t es;
    if (!box_find(fd, at + 86, at + elen, FCC('e', 's', 'd', 's'), &es)) {
        return false;
    }
    const uint32_t n = es.end - es.body < sizeof(e) ? es.end - es.body : sizeof(e);
    return rd(fd, es.body, e, n) && esds_jpeg(e, n);
}

static bool parse_video(NMMovie *m, const box_t *trak)
{
    const int fd = m->fd;
    box_t mdia, hdlr, mdhd, minf, stbl, stsd, stts, stsc, stsz, stco;
    uint8_t b[40];
    if (!box_find(fd, trak->body, trak->end, FCC('m', 'd', 'i', 'a'), &mdia) ||
        !box_find(fd, mdia.body, mdia.end, FCC('h', 'd', 'l', 'r'), &hdlr) || !rd(fd, hdlr.body, b, 12)) {
        return false;
    }
    const uint32_t handler = be32(b + 8);
    if (handler == FCC('s', 'o', 'u', 'n')) {
        m->audio = true;
        return false;
    }
    if (handler != FCC('v', 'i', 'd', 'e') || m->count) {
        return false;
    }
    if (!box_find(fd, mdia.body, mdia.end, FCC('m', 'd', 'h', 'd'), &mdhd) || !rd(fd, mdhd.body, b, 32) ||
        !box_find(fd, mdia.body, mdia.end, FCC('m', 'i', 'n', 'f'), &minf) ||
        !box_find(fd, minf.body, minf.end, FCC('s', 't', 'b', 'l'), &stbl) ||
        !box_find(fd, stbl.body, stbl.end, FCC('s', 't', 's', 'd'), &stsd) ||
        !box_find(fd, stbl.body, stbl.end, FCC('s', 't', 't', 's'), &stts) ||
        !box_find(fd, stbl.body, stbl.end, FCC('s', 't', 's', 'c'), &stsc) ||
        !box_find(fd, stbl.body, stbl.end, FCC('s', 't', 's', 'z'), &stsz)) {
        return false;
    }
    double dur;
    if (b[0] == 1) {
        m->timescale = be32(b + 20);
        dur = (double) ((uint64_t) be32(b + 24) << 32 | be32(b + 28));
    } else {
        m->timescale = be32(b + 12);
        dur = be32(b + 16);
    }
    if (!m->timescale || !sample_entry_jpeg(fd, &stsd, &m->w, &m->h)) {
        return false;
    }
    m->co64 = !box_find(fd, stbl.body, stbl.end, FCC('s', 't', 'c', 'o'), &stco);
    if (m->co64 && !box_find(fd, stbl.body, stbl.end, FCC('c', 'o', '6', '4'), &stco)) {
        return false;
    }
    /* stsz: misura fissa o una per campione */
    if (!rd(fd, stsz.body + 4, b, 8)) {
        return false;
    }
    m->sz_const = be32(b);
    m->count = be32(b + 4);
    m->sz_pos = stsz.body + 12;
    /* stco / co64 */
    if (!rd(fd, stco.body + 4, b, 4)) {
        return false;
    }
    m->nchunks = be32(b);
    m->co_pos = stco.body + 8;
    /* stsc: le corse dei campioni per chunk, tutte in RAM */
    if (!rd(fd, stsc.body + 4, b, 4)) {
        return false;
    }
    m->nstsc = be32(b);
    if (!m->nstsc || m->nstsc > STSC_MAX) {
        ESP_LOGW(TAG, "stsc con %u corse: troppe", (unsigned) m->nstsc);
        return false;
    }
    for (uint32_t k = 0; k < m->nstsc; k++) {
        if (!rd(fd, stsc.body + 8 + k * 12, b, 8)) {
            return false;
        }
        m->stsc_first[k] = be32(b);
        m->stsc_spc[k] = be32(b + 4);
        if (!m->stsc_first[k] || !m->stsc_spc[k]) {
            return false;
        }
    }
    /* stts: i tempi; se le corse sono tante (frequenza variabile) basta la media */
    if (!rd(fd, stts.body + 4, b, 4)) {
        return false;
    }
    const uint32_t nstts = be32(b);
    m->cfr = nstts > STTS_MAX || nstts == 0;
    m->nstts = m->cfr ? 0 : nstts;
    for (uint32_t k = 0; k < m->nstts; k++) {
        if (!rd(fd, stts.body + 8 + k * 8, b, 8)) {
            return false;
        }
        m->stts_n[k] = be32(b);
        m->stts_d[k] = be32(b + 4);
    }
    if (!m->count || !m->nchunks || !m->w || !m->h) {
        return false;
    }
    m->duration = (float) (dur / m->timescale);
    m->fps = m->duration > 0 ? m->count / m->duration : 30;
    return true;
}

NMMovie *NMMovieOpen(const char *path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    NMMovie *m = NFAlloc(&kNMMovie);
    if (!m) {
        close(fd);
        return NULL;
    }
    m->fd = fd;
    snprintf(m->path, sizeof(m->path), "%s", path);
    fd_track(fd, nk_current());
    struct stat st;
    const uint32_t fsize = fstat(fd, &st) == 0 ? (uint32_t) st.st_size : 0;
    box_t moov, trak;
    if (box_find(fd, 0, fsize, FCC('m', 'o', 'o', 'v'), &moov)) {
        for (uint32_t p = moov.body; box_at(fd, p, moov.end, &trak); p = trak.end) {
            if (trak.type == FCC('t', 'r', 'a', 'k')) {
                parse_video(m, &trak);
            }
        }
    }
    if (!m->count) {
        ESP_LOGW(TAG, "%s: non e' un MP4 con video MJPEG", path);
        NFRelease(m);
        return NULL;
    }
    ESP_LOGI(TAG, "%s: %ux%u, %u fotogrammi, %.1f s, %.1f fps%s", path, m->w, m->h, (unsigned) m->count,
             m->duration, m->fps, m->audio ? ", con audio (qui non suona)" : "");
    return m;
}

float NMMovieDuration(const NMMovie *m)
{
    return m ? m->duration : 0;
}

float NMMovieFrameRate(const NMMovie *m)
{
    return m ? m->fps : 0;
}

int NMMovieWidth(const NMMovie *m)
{
    return m ? m->w : 0;
}

int NMMovieHeight(const NMMovie *m)
{
    return m ? m->h : 0;
}

uint32_t NMMovieFrameCount(const NMMovie *m)
{
    return m ? m->count : 0;
}

bool NMMovieHasAudio(const NMMovie *m)
{
    return m && m->audio;
}

/* tempo del fotogramma i, in secondi */
static float frame_time(const NMMovie *m, uint32_t i)
{
    if (m->cfr) {
        return i / m->fps;
    }
    uint64_t u = 0;
    uint32_t s = 0;
    for (uint32_t k = 0; k < m->nstts; k++) {
        if (i < s + m->stts_n[k]) {
            return (float) ((double) (u + (uint64_t) (i - s) * m->stts_d[k]) / m->timescale);
        }
        u += (uint64_t) m->stts_n[k] * m->stts_d[k];
        s += m->stts_n[k];
    }
    return m->duration;
}

/* l'ultimo fotogramma che comincia entro t */
static uint32_t frame_at(const NMMovie *m, float t)
{
    if (t <= 0) {
        return 0;
    }
    uint32_t i;
    if (m->cfr) {
        i = (uint32_t) (t * m->fps);
    } else {
        const uint64_t want = (uint64_t) ((double) t * m->timescale);
        uint64_t u = 0;
        uint32_t s = 0;
        i = m->count;
        for (uint32_t k = 0; k < m->nstts; k++) {
            const uint64_t span = (uint64_t) m->stts_n[k] * m->stts_d[k];
            if (want < u + span) {
                i = s + (uint32_t) ((want - u) / (m->stts_d[k] ? m->stts_d[k] : 1));
                break;
            }
            u += span;
            s += m->stts_n[k];
        }
    }
    return i < m->count ? i : m->count - 1;
}

static uint32_t size_of(NMMovie *m, uint32_t i)
{
    if (m->sz_const) {
        return m->sz_const;
    }
    if (i < m->sz_base || i >= m->sz_base + m->sz_n) {
        uint8_t raw[SZ_WIN * 4];
        const uint32_t n = m->count - i < SZ_WIN ? m->count - i : SZ_WIN;
        m->sz_n = 0;
        if (!rd(m->fd, m->sz_pos + i * 4, raw, n * 4)) {
            return 0;
        }
        for (uint32_t k = 0; k < n; k++) {
            m->sz[k] = be32(raw + k * 4);
        }
        m->sz_base = i;
        m->sz_n = n;
    }
    return m->sz[i - m->sz_base];
}

static uint32_t chunk_off(NMMovie *m, uint32_t c)
{
    if (c >= m->nchunks) {
        return 0;
    }
    if (c < m->co_base || c >= m->co_base + m->co_n) {
        uint8_t raw[CO_WIN * 8];
        const uint32_t step = m->co64 ? 8 : 4;
        const uint32_t n = m->nchunks - c < CO_WIN ? m->nchunks - c : CO_WIN;
        m->co_n = 0;
        if (!rd(m->fd, m->co_pos + c * step, raw, n * step)) {
            return 0;
        }
        for (uint32_t k = 0; k < n; k++) {
            m->co[k] = be32(raw + k * step + (m->co64 ? 4 : 0));     /* FAT32: sotto i 4 GB */
        }
        m->co_base = c;
        m->co_n = n;
    }
    return m->co[c - m->co_base];
}

/* dove sta il fotogramma i e quanto e' lungo: di seguito si avanza il cursore, altrimenti si ricalcola */
static bool locate(NMMovie *m, uint32_t i, uint32_t *off, uint32_t *size)
{
    if (i >= m->count) {
        return false;
    }
    if (!m->cur_ok || i < m->cur_s || i - m->cur_s > SZ_WIN) {
        uint32_t base = 0, k = 0, chunk = 0, in = 0;
        bool found = false;
        for (k = 0; k < m->nstsc; k++) {
            const uint32_t c0 = m->stsc_first[k] - 1;
            const uint32_t c1 = k + 1 < m->nstsc ? m->stsc_first[k + 1] - 1 : m->nchunks;
            if (c1 < c0) {
                return false;
            }
            const uint64_t n = (uint64_t) (c1 - c0) * m->stsc_spc[k];
            if (i < base + n) {
                chunk = c0 + (i - base) / m->stsc_spc[k];
                in = (i - base) % m->stsc_spc[k];
                found = true;
                break;
            }
            base += (uint32_t) n;
        }
        if (!found) {
            return false;
        }
        uint32_t o = chunk_off(m, chunk);
        for (uint32_t s = i - in; s < i; s++) {
            o += size_of(m, s);
        }
        m->cur_s = i;
        m->cur_chunk = chunk;
        m->cur_in = in;
        m->cur_off = o;
        m->cur_run = k;
        m->cur_ok = o != 0;
    }
    while (m->cur_ok && m->cur_s < i) {
        m->cur_off += size_of(m, m->cur_s);
        m->cur_s++;
        if (++m->cur_in >= m->stsc_spc[m->cur_run]) {
            m->cur_in = 0;
            m->cur_chunk++;
            if (m->cur_run + 1 < m->nstsc && m->cur_chunk + 1 >= m->stsc_first[m->cur_run + 1]) {
                m->cur_run++;
            }
            m->cur_off = chunk_off(m, m->cur_chunk);
        }
    }
    *off = m->cur_off;
    *size = size_of(m, i);
    return m->cur_ok && *off && *size;
}

/* ---------------------------------------------------------------- tavolozza */

/* 6 livelli di rosso, 7 di verde, 6 di blu: indice r*42 + g*6 + b, colori nell'ordine dei byte del pannello */
static uint16_t s_pal[256];
static bool s_pal_ok;

static void pal_init(void)
{
    if (s_pal_ok) {
        return;
    }
    for (int r = 0; r < 6; r++) {
        for (int g = 0; g < 7; g++) {
            for (int b = 0; b < 6; b++) {
                const int R = r * 51, G = g * 255 / 6, B = b * 51;
                const uint16_t c = (uint16_t) ((R & 0xF8) << 8 | (G & 0xFC) << 3 | B >> 3);
                s_pal[r * 42 + g * 6 + b] = __builtin_bswap16(c);
            }
        }
    }
    s_pal_ok = true;
}

static const uint8_t BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

/* livello (0..L-1) di v con la soglia t della matrice: floor(v*(L-1)/255 + (t+0.5)/16) */
static inline int q(int v, int l1, int t)
{
    const int x = (v * l1 * 257 + (2 * t + 1) * 2048) >> 16;
    return x > l1 ? l1 : x;
}

/* ---------------------------------------------------------------- motore */

/*
 * Fino a due decodificatori: il primo sul core 0 (sotto il disegno e l'audio), il secondo sul core 1
 * sotto la UI e il lettore audio, dove durante un film c'e' quasi solo attesa. Si prendono i fotogrammi
 * a turno, ognuno con il suo file aperto, e li mettono in tre buffer: uno sullo schermo, due in lavoro
 * o pronti. Con poca RAM i buffer sono due e il decodificatore uno.
 */
#define NBUF    3
#define NDEC    2
#define BAND    16                  /* righe per pezzo: un fotogramma sta in pezzi da 2,5 KB, anche nei buchi */
#define BANDS   ((MAX_H + BAND - 1) / BAND)
enum { B_FREE, B_BUSY, B_READY, B_SHOWN };

typedef struct nm_engine nm_engine_t;
typedef struct {
    nm_engine_t *e;
    int idx;
    int fd;
    uint32_t in_left;
    uint8_t *const *out;            /* i pezzi del fotogramma in lavoro */
    void *work;                     /* lavoro del TJpgDec: lo prende chi avvia il task, lo rende il task */
    volatile bool on;
} nm_dec_t;

struct nm_engine {
    nm_engine_t *next;
    nk_proc_t *proc;
    NMMovie *movie;
    uint8_t *buf[NBUF][BANDS];      /* buf[k][y / BAND] + (y % BAND) * ow: la riga y del fotogramma k */
    volatile uint8_t st[NBUF];
    volatile float pts[NBUF];
    int nbuf, ndec;
    int ow, oh, scale;
    volatile int shown;             /* -1: nessuno */
    volatile bool playing, want_one, abort, quit, at_end;
    volatile float want_t;
    volatile float clock;
    volatile uint32_t seek_gen;
    uint32_t seen_gen;              /* sotto mx */
    uint32_t next_frame;            /* sotto mx */
    float dec_s;                    /* tempo medio di una decodifica (per decodificatore) */
    bool room_asked;                /* chiesto al sistema di fare posto (nk_reclaim) */
    volatile bool room_done;
    int64_t kick_at;                /* l'ultimo tentativo di avviare i decodificatori */
    nm_dec_t dec[NDEC];
    SemaphoreHandle_t wake, mx;
    portMUX_TYPE spin;
    uint32_t gen;
    uint32_t n_dec, n_shown;
    int64_t stat_at;
    NUIRect r;                      /* disegno: dove sta il fotogramma */
    bool landscape;
};

static nm_engine_t *s_engines;
static portMUX_TYPE s_eng_lock = portMUX_INITIALIZER_UNLOCKED;

static UINT jin(JDEC *jd, BYTE *buf, UINT n)
{
    nm_dec_t *d = jd->device;
    if (d->e->abort) {
        return 0;
    }
    n = n < d->in_left ? n : d->in_left;
    if (!n) {
        return 0;
    }
    if (!buf) {
        if (lseek(d->fd, n, SEEK_CUR) < 0) {
            return 0;
        }
        d->in_left -= n;
        return n;
    }
    const int r = read(d->fd, buf, n);
    if (r <= 0) {
        return 0;
    }
    d->in_left -= (uint32_t) r;
    return (UINT) r;
}

static UINT jout(JDEC *jd, void *bitmap, JRECT *rc)
{
    nm_dec_t *d = jd->device;
    const nm_engine_t *e = d->e;
    const uint8_t *p = bitmap;
    for (int y = rc->top; y <= rc->bottom; y++) {
        uint8_t *row = y < e->oh ? d->out[y / BAND] + (y % BAND) * e->ow : NULL;
        const uint8_t *bay = BAYER[y & 3];
        for (int x = rc->left; x <= rc->right; x++, p += 3) {
            if (row && x < e->ow) {
                const int t = bay[x & 3];
                row[x] = (uint8_t) (q(p[0], 5, t) * 42 + q(p[1], 6, t) * 6 + q(p[2], 5, t));
            }
        }
    }
    return !e->abort;
}

static bool decode_at(nm_dec_t *d, void *work, uint32_t off, uint32_t size, uint8_t *const *dst)
{
    if (lseek(d->fd, (off_t) off, SEEK_SET) != (off_t) off) {
        return false;
    }
    d->in_left = size;
    d->out = dst;
    JDEC jd;
    if (jd_prepare(&jd, jin, work, WORK_BYTES, d) != JDR_OK) {
        return false;
    }
    return jd_decomp(&jd, jout, (BYTE) d->e->scale) == JDR_OK;
}

static int take_free(nm_engine_t *e)
{
    int b = -1;
    portENTER_CRITICAL(&e->spin);
    for (int k = 0; k < e->nbuf; k++) {
        if (e->st[k] == B_FREE) {
            e->st[k] = B_BUSY;
            b = k;
            break;
        }
    }
    portEXIT_CRITICAL(&e->spin);
    return b;
}

static void dec_task(void *arg)
{
    nm_dec_t *d = arg;
    nm_engine_t *e = d->e;
    void *work = d->work;
    if (d->idx > 0 && e->movie) {
        d->fd = open(e->movie->path, O_RDONLY);    /* il suo file: le letture non si pestano i piedi */
    } else {
        d->fd = e->movie ? e->movie->fd : -1;
    }
    for (;;) {
        /* il primo fa anche il fotogramma singolo (in pausa, dopo uno spostamento); il secondo solo film */
        const bool mine = e->playing || (d->idx == 0 && e->want_one);
        const bool can = work && d->fd >= 0 && e->buf[0][0] && d->idx < e->ndec && !e->quit;
        if (!can || !mine) {
            bool leave = false;
            portENTER_CRITICAL(&s_eng_lock);
            if (!can || !(e->playing || (d->idx == 0 && e->want_one)) || e->quit) {
                leave = true;
            }
            portEXIT_CRITICAL(&s_eng_lock);
            if (leave) {
                break;
            }
            continue;
        }
        const int b = take_free(e);
        if (b < 0) {
            xSemaphoreTake(e->wake, pdMS_TO_TICKS(20));    /* i pronti aspettano il loro tempo */
            continue;
        }
        /* quale fotogramma e dove sta: il cursore del film e' uno, per tutti e due */
        NMMovie *m = e->movie;
        xSemaphoreTake(e->mx, portMAX_DELAY);
        if (e->seen_gen != e->seek_gen) {
            e->seen_gen = e->seek_gen;
            e->next_frame = frame_at(m, e->clock);
            e->abort = false;
        }
        const uint32_t gen = e->seen_gen;
        const bool one = e->want_one && !e->playing;
        uint32_t i;
        if (one) {
            i = frame_at(m, e->want_t);
        } else {
            /* il fotogramma che sara' sullo schermo quando la decodifica finisce: gli altri si saltano */
            const uint32_t late = frame_at(m, e->clock + e->dec_s);
            i = e->next_frame > late ? e->next_frame : late;
        }
        uint32_t off = 0, size = 0;
        const bool end = i >= m->count || (!one && frame_time(m, i) >= m->duration);
        const bool where = !end && locate(m, i, &off, &size);
        if (!end) {
            e->next_frame = i + 1;
        }
        xSemaphoreGive(e->mx);
        if (end) {
            e->st[b] = B_FREE;
            if (e->playing) {
                e->playing = false;
                e->at_end = true;
            }
            continue;
        }
        const int64_t t0 = esp_timer_get_time();
        const bool ok = where && decode_at(d, work, off, size, e->buf[b]);
        const float took = (esp_timer_get_time() - t0) / 1e6f;
        portENTER_CRITICAL(&e->spin);
        if (ok && gen == e->seek_gen && !e->quit) {
            e->pts[b] = frame_time(m, i);
            e->st[b] = B_READY;
            e->n_dec++;
        } else {
            e->st[b] = B_FREE;
        }
        portEXIT_CRITICAL(&e->spin);
        e->dec_s = e->dec_s ? e->dec_s * 0.8f + took * 0.2f : took;
        if (one && (ok || !e->abort)) {
            e->want_one = false;
        }
        if (!ok && !e->abort && gen == e->seek_gen) {
            static int64_t s_warned;
            const int64_t now = esp_timer_get_time();
            if (now - s_warned > 1000000) {
                s_warned = now;
                ESP_LOGW(TAG, "fotogramma %u non decodificato (RAM libera %u KB)", (unsigned) i,
                         (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
            }
            if (d->idx > 0) {
                e->ndec = 1;            /* il secondo si ritira: con lui la RAM non basta */
            } else {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
    }
    if (d->idx > 0 && d->fd >= 0) {
        close(d->fd);
    }
    d->fd = -1;
    d->work = NULL;
    heap_caps_free(work);
    ESP_LOGI(TAG, "decodificatore %d: pila mai usata %u byte", d->idx, (unsigned) uxTaskGetStackHighWaterMark(NULL));
    portENTER_CRITICAL(&s_eng_lock);
    d->on = false;                      /* solo adesso: chi aspetta la fine trova il lavoro gia' reso */
    portEXIT_CRITICAL(&s_eng_lock);
    vTaskDelete(NULL);
}

static void dec_kick(nm_engine_t *e, int k)
{
    nm_dec_t *d = &e->dec[k];
    bool start = false;
    portENTER_CRITICAL(&s_eng_lock);
    if (!d->on && !e->quit) {
        d->on = true;
        start = true;
    }
    portEXIT_CRITICAL(&s_eng_lock);
    if (start) {
        /* il lavoro prima del task: senza, il task non parte e si riprova al prossimo frame (player_tick) */
        d->work = heap_caps_malloc(WORK_BYTES, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        /* il primo sul core 0 sotto il disegno; il secondo sul core 1 sotto UI, lettore e lavoratori */
        const BaseType_t r = !d->work ? pdFAIL
                             : k == 0 ? xTaskCreatePinnedToCore(dec_task, "nm-dec0", 3072, d, PRIO_DEC, NULL, 0)
                                      : xTaskCreatePinnedToCore(dec_task, "nm-dec1", 3072, d, 7, NULL, 1);
        if (r != pdPASS) {
            heap_caps_free(d->work);
            d->work = NULL;
            d->on = false;
        }
    }
}

static void task_kick(nm_engine_t *e)
{
    dec_kick(e, 0);
    if (e->playing && e->ndec > 1) {
        dec_kick(e, 1);
    }
    xSemaphoreGive(e->wake);
    xSemaphoreGive(e->wake);
}

static bool decoders_on(const nm_engine_t *e)
{
    for (int k = 0; k < NDEC; k++) {
        if (e->dec[k].on) {
            return true;
        }
    }
    return false;
}

/* ferma la decodifica e aspetta che i task se ne vadano (pochi ms: il TJpgDec si interrompe al
   prossimo pezzo letto) */
static void engine_stop(nm_engine_t *e)
{
    e->playing = false;
    e->want_one = false;
    e->abort = true;
    for (int k = 0; k < 300 && decoders_on(e); k++) {
        xSemaphoreGive(e->wake);
        vTaskDelay(1);
    }
    e->abort = false;
}

static void engine_free_frames(nm_engine_t *e)
{
    for (int k = 0; k < NBUF; k++) {
        for (int j = 0; j < BANDS; j++) {
            heap_caps_free(e->buf[k][j]);
            e->buf[k][j] = NULL;
        }
        e->st[k] = B_FREE;
    }
    e->nbuf = e->ndec = 0;
    e->shown = -1;
}

/* i fotogrammi: a meta' risoluzione se c'e' posto, altrimenti piu' piccoli; tre (due decodificatori)
   se la RAM lo permette, altrimenti due */
static bool frame_alloc(nm_engine_t *e, int k, int ow, int oh)
{
    for (int j = 0; j * BAND < oh; j++) {
        e->buf[k][j] = heap_caps_malloc((size_t) ow * BAND, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (!e->buf[k][j]) {
            return false;
        }
    }
    return true;
}

static bool engine_frames(nm_engine_t *e)
{
    if (e->buf[0][0]) {
        return true;
    }
    if (!e->movie) {
        return false;
    }
    engine_free_frames(e);
    for (int s = 1; s <= 3; s++) {
        const int ow = e->movie->w >> s, oh = e->movie->h >> s;
        if (ow > MAX_W || oh > MAX_H) {
            continue;
        }
        const size_t n = (size_t) ow * ((oh + BAND - 1) / BAND * BAND);
        if (!frame_alloc(e, 0, ow, oh) || !frame_alloc(e, 1, ow, oh)) {
            engine_free_frames(e);
            continue;
        }
        e->ow = ow;
        e->oh = oh;
        e->scale = s;
        e->nbuf = 2;
        e->ndec = 1;
        /* il terzo fotogramma e il secondo decodificatore solo con RAM in abbondanza: i due decodificatori
           (pila, lavoro, file: ~7 KB l'uno), le letture della scheda e il resto del sistema devono stare
           larghi (sulla scheda, con Photos in background, ne restavano 5 KB e le letture fallivano) */
        if (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) > n + 48 * 1024) {
            if (frame_alloc(e, 2, ow, oh)) {
                e->nbuf = 3;
                e->ndec = 2;
            } else {
                for (int j = 0; j < BANDS; j++) {
                    heap_caps_free(e->buf[2][j]);
                    e->buf[2][j] = NULL;
                }
            }
        }
        return true;
    }
    return false;
}

static void engine_destroy(nm_engine_t *e)
{
    e->quit = true;
    engine_stop(e);
    engine_free_frames(e);
    portENTER_CRITICAL(&s_eng_lock);
    for (nm_engine_t **pp = &s_engines; *pp; pp = &(*pp)->next) {
        if (*pp == e) {
            *pp = e->next;
            break;
        }
    }
    portEXIT_CRITICAL(&s_eng_lock);
    vSemaphoreDelete(e->wake);
    vSemaphoreDelete(e->mx);
    heap_caps_free(e);
}

static nm_engine_t *engine_new(void)
{
    nm_engine_t *e = heap_caps_calloc(1, sizeof(*e), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!e) {
        return NULL;
    }
    e->wake = xSemaphoreCreateCounting(4, 0);
    e->mx = xSemaphoreCreateMutex();
    if (!e->wake || !e->mx) {
        if (e->wake) {
            vSemaphoreDelete(e->wake);
        }
        if (e->mx) {
            vSemaphoreDelete(e->mx);
        }
        heap_caps_free(e);
        return NULL;
    }
    portMUX_INITIALIZE(&e->spin);
    for (int k = 0; k < NDEC; k++) {
        e->dec[k].e = e;
        e->dec[k].idx = k;
        e->dec[k].fd = -1;
    }
    e->shown = -1;
    e->proc = nk_current();
    pal_init();
    portENTER_CRITICAL(&s_eng_lock);
    e->next = s_engines;
    s_engines = e;
    portEXIT_CRITICAL(&s_eng_lock);
    return e;
}

/* par.c: l'app va in background (la zona puo' finire nello swap): niente decodifica, fotogrammi resi */
void nm_proc_suspend(nk_proc_t *p)
{
    for (nm_engine_t *e = s_engines; e; e = e->next) {
        if (e->proc == p) {
            engine_stop(e);
            engine_free_frames(e);
        }
    }
}

/* par.c: il processo e' finito (o riparte da capo): motori e file del sistema si liberano qui */
void nm_proc_gone(nk_proc_t *p)
{
    for (nm_engine_t *e = s_engines, *n; e; e = n) {
        n = e->next;
        if (e->proc == p) {
            engine_destroy(e);
        }
    }
    for (int i = 0; i < FDS; i++) {
        int fd = -1;
        portENTER_CRITICAL(&s_fd_lock);
        if (s_fds[i].proc == p) {
            fd = s_fds[i].fd;
            s_fds[i].proc = NULL;
        }
        portEXIT_CRITICAL(&s_fd_lock);
        if (fd >= 0) {
            close(fd);
        }
    }
}

/* ---------------------------------------------------------------- vista */

static void raster(void *ctx, uint16_t *buf, int stride, int bx0, int by0, int x0, int y0, int x1, int y1)
{
    const nm_engine_t *e = ctx;
    const int sh = e->shown;
    if (sh < 0 || !e->buf[sh][0]) {
        return;
    }
    uint8_t *const *src = e->buf[sh];
    const int ow = e->ow, oh = e->oh;
    const NUIRect r = e->r;
    const int n = x1 - x0;
    if (!e->landscape) {
        const int32_t sx = (int32_t) (ow * 65536.0f / r.w), sy = (int32_t) (oh * 65536.0f / r.h);
        const int32_t fx0 = (int32_t) ((x0 - r.x) * (float) sx);
        for (int y = y0; y < y1; y++) {
            int iy = (int) (((int64_t) (y - (int) r.y) * sy) >> 16);
            iy = iy < 0 ? 0 : iy >= oh ? oh - 1 : iy;
            const uint8_t *row = src[iy / BAND] + (iy % BAND) * ow;
            uint16_t *out = buf + (y - by0) * stride + (x0 - bx0);
            int32_t fx = fx0;
            for (int k = 0; k < n; k++, fx += sx) {
                const int ix = fx >> 16;
                *out++ = s_pal[row[ix < 0 ? 0 : ix >= ow ? ow - 1 : ix]];
            }
        }
        return;
    }
    /* di lato: il lato alto del film sul bordo destro del pannello, il sinistro su quello alto */
    const int32_t su = (int32_t) (ow * 65536.0f / r.h), sv = (int32_t) (oh * 65536.0f / r.w);
    const int right = (int) (r.x + r.w) - 1;
    for (int y = y0; y < y1; y++) {
        int u = (int) (((int64_t) (y - (int) r.y) * su) >> 16);
        u = u < 0 ? 0 : u >= ow ? ow - 1 : u;
        uint16_t *out = buf + (y - by0) * stride + (x0 - bx0);
        int32_t fv = (right - x0) * sv;
        for (int k = 0; k < n; k++, fv -= sv) {
            int v = fv >> 16;
            v = v < 0 ? 0 : v >= oh ? oh - 1 : v;
            *out++ = s_pal[src[v / BAND][(v % BAND) * ow + u]];
        }
    }
}

static void player_draw(NUIView *self, NUIRect r)
{
    NUIViewDraw(self, r);
    NMPlayerView *p = (NMPlayerView *) self;
    nm_engine_t *e = p->engine;
    if (!e || !p->movie || e->shown < 0) {
        return;
    }
    const float mw = p->movie->w, mh = p->movie->h;
    e->landscape = p->landscape;
    float w, h;
    if (p->landscape) {
        const float k = fminf(r.w / mh, r.h / mw);
        w = mh * k;
        h = mw * k;
    } else {
        const float k = fminf(r.w / mw, r.h / mh);
        w = mw * k;
        h = mh * k;
    }
    e->r = (NUIRect) { roundf(r.x + (r.w - w) / 2), roundf(r.y + (r.h - h) / 2), roundf(w), roundf(h) };
    NUIDrawPixels(e->r, raster, e, e->gen * 2654435761u ^ (uint32_t) (e->r.x * 7 + e->r.y * 131 + e->landscape));
}

/* sul thread principale, dopo nk_reclaim: il motore puo' non esserci piu' (vista chiusa nel frattempo) */
static void room_done(void *ctx)
{
    portENTER_CRITICAL(&s_eng_lock);
    for (nm_engine_t *e = s_engines; e; e = e->next) {
        if (e == ctx) {
            e->room_done = true;
        }
    }
    portEXIT_CRITICAL(&s_eng_lock);
}

static void player_tick(NUIView *self, float dt)
{
    NMPlayerView *p = (NMPlayerView *) self;
    nm_engine_t *e = p->engine;
    if (!e || !p->movie) {
        return;
    }
    /* l'app non e' davanti (la finestra si sta chiudendo, nm_proc_suspend ha gia' reso tutto): niente
       fotogrammi ne' decodifica finche' non torna, o resterebbero in RAM per tutto il background */
    if (e->proc && !nk_proc_front(e->proc)) {
        return;
    }
    if (!e->buf[0][0]) {
        /* tornata dal background (o appena impostata): i fotogrammi e quello del momento. Con poca RAM
           prima si chiede al sistema di fare posto (le altre app nello swap, la radio ferma si spegne),
           poi si prendono: altrimenti il film andrebbe a un quarto della risoluzione, o non partirebbe */
        const size_t want = (size_t) 2 * (p->movie->w / 2) * (p->movie->h / 2) + 20 * 1024;
        if (!e->room_asked && heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) < want + 16 * 1024) {
            e->room_asked = true;
            e->room_done = false;
            nk_reclaim(64 * 1024, room_done, e);
            return;
        }
        if (e->room_asked && !e->room_done) {
            return;
        }
        e->room_asked = false;
        if (!engine_frames(e)) {
            return;
        }
        e->want_t = e->clock;
        e->want_one = true;
        e->seek_gen++;
        task_kick(e);
    }
    const int64_t now = esp_timer_get_time();
    if (!e->playing) {
        e->stat_at = 0;
    } else if (!e->stat_at) {
        e->stat_at = now;
        e->n_dec = e->n_shown = 0;
    } else if (now - e->stat_at >= 5000000) {
        const float k = 1e6f / (now - e->stat_at);
        ESP_LOGI(TAG, "film: %.1f fotogrammi/s decodificati, %.1f mostrati (il film ne ha %.0f), %.0f ms l'uno, "
                 "%dx%d, %d decodificatori", e->n_dec * k, e->n_shown * k, p->movie->fps, e->dec_s * 1000, e->ow,
                 e->oh, e->ndec);
        e->stat_at = now;
        e->n_dec = e->n_shown = 0;
    }
    if ((e->playing || e->want_one) && !e->dec[0].on && now - e->kick_at > 300000) {
        e->kick_at = now;
        task_kick(e);                   /* non era partito (RAM): si riprova */
    }
    if (e->playing) {
        ui_keep_awake();                /* mentre il film va lo schermo non si blocca */
        const float c = e->clock + dt;
        e->clock = c < p->movie->duration ? c : p->movie->duration;
    }
    /* il pronto piu' recente il cui tempo e' arrivato va sullo schermo; i pronti piu' vecchi si buttano */
    const float due = e->clock + 0.5f / p->movie->fps;
    bool changed = false;
    portENTER_CRITICAL(&e->spin);
    int best = -1;
    for (int k = 0; k < e->nbuf; k++) {
        if (e->st[k] == B_READY && (!e->playing || e->pts[k] <= due) && (best < 0 || e->pts[k] > e->pts[best])) {
            best = k;
        }
    }
    if (best >= 0) {
        if (e->shown >= 0) {
            e->st[e->shown] = B_FREE;
        }
        for (int k = 0; k < e->nbuf; k++) {
            if (k != best && e->st[k] == B_READY && e->pts[k] < e->pts[best]) {
                e->st[k] = B_FREE;
            }
        }
        e->st[best] = B_SHOWN;
        e->shown = best;
        changed = true;
    }
    portEXIT_CRITICAL(&e->spin);
    if (changed) {
        e->gen++;
        e->n_shown++;
        xSemaphoreGive(e->wake);
        xSemaphoreGive(e->wake);
    }
    if (e->at_end && !decoders_on(e)) {
        e->at_end = false;
        e->clock = p->movie->duration;
        if (p->delegate && p->delegate->didFinish) {
            p->delegate->didFinish(p, p->ctx);
        }
    }
}

static void player_dealloc(void *self)
{
    NMPlayerView *p = self;
    if (p->engine) {
        engine_destroy(p->engine);
        p->engine = NULL;
    }
    NFRelease(p->movie);
    p->movie = NULL;
    kNUIView.base.dealloc(self);
}

const NUIViewClass kNMPlayerView = {
    { "NMPlayerView", &kNUIView.base, sizeof(NMPlayerView), NULL, player_dealloc }, player_draw, NULL, player_tick,
    NULL,
};

NMPlayerView *NMPlayerViewCreate(NUIRect frame)
{
    NMPlayerView *p = NUIViewAlloc(&kNMPlayerView, frame);
    if (p) {
        p->view.backgroundColor = NUIColorRGB(0x000000);
        p->view.userInteractionEnabled = false;     /* i tocchi vanno alla vista sotto (i comandi dell'app) */
    }
    return p;
}

void NMPlayerViewSetMovie(NMPlayerView *p, NMMovie *movie)
{
    if (!p) {
        return;
    }
    if (!p->engine) {
        p->engine = engine_new();
    }
    nm_engine_t *e = p->engine;
    if (e) {
        engine_stop(e);
        engine_free_frames(e);
        e->clock = 0;
        e->at_end = false;
        e->dec_s = 0;
    }
    if (movie) {
        NFRetain(movie);
        movie->cur_ok = false;
    }
    NFRelease(p->movie);
    p->movie = movie;
    if (e) {
        e->movie = movie;
    }
}

void NMPlayerViewPlay(NMPlayerView *p)
{
    nm_engine_t *e = p ? p->engine : NULL;
    if (!e || !p->movie) {
        return;
    }
    if (e->clock >= p->movie->duration - 0.5f / p->movie->fps) {
        e->clock = 0;                   /* dalla fine si ricomincia */
    }
    e->at_end = false;
    e->seek_gen++;
    e->playing = true;
    task_kick(e);
}

void NMPlayerViewPause(NMPlayerView *p)
{
    nm_engine_t *e = p ? p->engine : NULL;
    if (e) {
        e->playing = false;
    }
}

bool NMPlayerViewIsPlaying(const NMPlayerView *p)
{
    const nm_engine_t *e = p ? p->engine : NULL;
    return e && e->playing;
}

void NMPlayerViewSeek(NMPlayerView *p, float seconds)
{
    nm_engine_t *e = p ? p->engine : NULL;
    if (!e || !p->movie) {
        return;
    }
    const float d = p->movie->duration;
    e->clock = seconds < 0 ? 0 : seconds > d ? d : seconds;
    e->at_end = false;
    portENTER_CRITICAL(&e->spin);
    for (int k = 0; k < e->nbuf; k++) {
        if (e->st[k] == B_READY) {
            e->st[k] = B_FREE;          /* pronti di un altro punto del film */
        }
    }
    portEXIT_CRITICAL(&e->spin);
    e->abort = true;                    /* le decodifiche in corso sono di un altro punto */
    e->seek_gen++;
    if (!e->playing) {
        e->want_t = e->clock;
        e->want_one = true;
    }
    task_kick(e);
}

float NMPlayerViewPosition(const NMPlayerView *p)
{
    const nm_engine_t *e = p ? p->engine : NULL;
    return e ? e->clock : 0;
}
