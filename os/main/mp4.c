/*
 * Nucleo - lettura dei file MP4 (vedi mp4.h)
 *
 * Il file viene dalla scheda: ogni dimensione si verifica prima di usarla.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "mp4.h"

#define MOOV_MAX        (8u << 20)      /* indici piu' grandi: file da ore, non per questo schermo */
#define SAMPLE_MAX      (256u << 10)    /* un fotogramma JPEG 320x176 sta in poche decine di KB */
#define FOURCC(a, b, c, d) (((uint32_t) (a) << 24) | ((uint32_t) (b) << 16) | ((uint32_t) (c) << 8) | (uint32_t) (d))

static inline uint32_t be16(const uint8_t *p)
{
    return (uint32_t) p[0] << 8 | p[1];
}

static inline uint32_t be32(const uint8_t *p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static inline uint64_t be64(const uint8_t *p)
{
    return (uint64_t) be32(p) << 32 | be32(p + 4);
}

/* Box successivo in [*cur, end): tipo e contenuto; false a fine lista o se malformato */
static bool box_next(const uint8_t **cur, const uint8_t *end, uint32_t *type, const uint8_t **body, uint32_t *len)
{
    const uint8_t *p = *cur;
    if (end - p < 8) {
        return false;
    }
    uint64_t size = be32(p);
    uint32_t hdr = 8;
    if (size == 1) {
        if (end - p < 16) {
            return false;
        }
        size = be64(p + 8);
        hdr = 16;
    } else if (size == 0) {
        size = (uint64_t) (end - p);
    }
    if (size < hdr || size > (uint64_t) (end - p)) {
        return false;
    }
    *type = be32(p + 4);
    *body = p + hdr;
    *len = (uint32_t) (size - hdr);
    *cur = p + size;
    return true;
}

static bool box_find(const uint8_t *p, uint32_t len, uint32_t type, const uint8_t **body, uint32_t *blen)
{
    const uint8_t *cur = p, *end = p + len;
    uint32_t t;
    while (box_next(&cur, end, &t, body, blen)) {
        if (t == type) {
            return true;
        }
    }
    return false;
}

/* Lunghezza di un descrittore MPEG-4 (fino a 4 byte da 7 bit) */
static bool desc_len(const uint8_t **p, const uint8_t *end, uint32_t *len)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (*p >= end) {
            return false;
        }
        const uint8_t b = *(*p)++;
        v = v << 7 | (b & 0x7F);
        if (!(b & 0x80)) {
            *len = v;
            return true;
        }
    }
    return false;
}

/* esds: tipo dell'oggetto (0x6C JPEG, 0x40 audio MPEG-4, 0x69/0x6B MP3) e configurazione */
static bool parse_esds(const uint8_t *b, uint32_t len, uint8_t *oti, const uint8_t **dsi, uint32_t *dsi_len)
{
    const uint8_t *p = b + 4, *end = b + len;   /* versione e flag */
    uint32_t l;
    if (len < 6 || *p++ != 0x03 || !desc_len(&p, end, &l) || end - p < 3) {
        return false;
    }
    p += 2;                                     /* ES_ID */
    const uint8_t fl = *p++;
    if (fl & 0x80) {
        p += 2;
    }
    if (fl & 0x40) {
        if (p >= end) {
            return false;
        }
        p += 1 + *p;
    }
    if (fl & 0x20) {
        p += 2;
    }
    if (p >= end || *p++ != 0x04 || !desc_len(&p, end, &l) || end - p < 13) {
        return false;
    }
    *oti = p[0];
    const uint8_t *dend = p + l < end ? p + l : end;
    p += 13;
    *dsi = NULL;
    *dsi_len = 0;
    if (p < dend && *p++ == 0x05 && desc_len(&p, dend, &l) && l <= (uint32_t) (dend - p)) {
        *dsi = p;
        *dsi_len = l;
    }
    return true;
}

typedef struct {
    uint32_t handler, timescale;
    int64_t media_time;
    const uint8_t *stsd, *stts, *stsc, *stsz, *stco;
    uint32_t stsd_len, stts_len, stsc_len, stsz_len, stco_len;
    bool co64;
} trak_t;

static bool parse_trak(const uint8_t *b, uint32_t len, trak_t *t)
{
    memset(t, 0, sizeof(*t));
    const uint8_t *mdia, *x, *minf, *stbl;
    uint32_t mdia_len, xl, minf_len, stbl_len;
    if (box_find(b, len, FOURCC('e', 'd', 't', 's'), &x, &xl) && box_find(x, xl, FOURCC('e', 'l', 's', 't'), &x, &xl) &&
        xl >= 8) {
        const uint32_t n = be32(x + 4);
        const bool v1 = x[0] == 1;
        const uint32_t esz = v1 ? 20 : 12;
        /* il primo segmento non vuoto dice da dove parte la traccia */
        for (uint32_t i = 0; i < n && 8 + (i + 1) * esz <= xl; i++) {
            const uint8_t *e = x + 8 + i * esz;
            const int64_t mt = v1 ? (int64_t) be64(e + 8) : (int32_t) be32(e + 4);
            if (mt >= 0) {
                t->media_time = mt;
                break;
            }
        }
    }
    if (!box_find(b, len, FOURCC('m', 'd', 'i', 'a'), &mdia, &mdia_len)) {
        return false;
    }
    if (box_find(mdia, mdia_len, FOURCC('m', 'd', 'h', 'd'), &x, &xl) && xl >= 24) {
        t->timescale = x[0] == 1 ? (xl >= 32 ? be32(x + 20) : 0) : be32(x + 12);
    }
    if (box_find(mdia, mdia_len, FOURCC('h', 'd', 'l', 'r'), &x, &xl) && xl >= 12) {
        t->handler = be32(x + 8);
    }
    if (!box_find(mdia, mdia_len, FOURCC('m', 'i', 'n', 'f'), &minf, &minf_len) ||
        !box_find(minf, minf_len, FOURCC('s', 't', 'b', 'l'), &stbl, &stbl_len)) {
        return false;
    }
    box_find(stbl, stbl_len, FOURCC('s', 't', 's', 'd'), &t->stsd, &t->stsd_len);
    box_find(stbl, stbl_len, FOURCC('s', 't', 't', 's'), &t->stts, &t->stts_len);
    box_find(stbl, stbl_len, FOURCC('s', 't', 's', 'c'), &t->stsc, &t->stsc_len);
    box_find(stbl, stbl_len, FOURCC('s', 't', 's', 'z'), &t->stsz, &t->stsz_len);
    if (!box_find(stbl, stbl_len, FOURCC('s', 't', 'c', 'o'), &t->stco, &t->stco_len)) {
        t->co64 = box_find(stbl, stbl_len, FOURCC('c', 'o', '6', '4'), &t->stco, &t->stco_len);
    }
    return t->timescale && t->stsd && t->stts && t->stsc && t->stsz && t->stco;
}

static void track_free(mp4_track_t *k)
{
    free(k->off);
    free(k->size);
    free(k->pts);
    memset(k, 0, sizeof(*k));
}

/* Tabelle dei campioni: dimensioni (stsz), tempi (stts), posizioni (stsc + stco) */
static bool build_track(const trak_t *t, mp4_track_t *k)
{
    memset(k, 0, sizeof(*k));
    if (t->stsz_len < 12 || t->stco_len < 8 || t->stsc_len < 8 || t->stts_len < 8) {
        return false;
    }
    const uint32_t fixed = be32(t->stsz + 4);
    uint32_t count = be32(t->stsz + 8);
    if (!fixed && (t->stsz_len - 12) / 4 < count) {
        count = (t->stsz_len - 12) / 4;
    }
    if (!count || count > 4000000) {
        return false;
    }
    k->off = heap_caps_malloc(count * 4, MALLOC_CAP_SPIRAM);
    k->size = heap_caps_malloc(count * 4, MALLOC_CAP_SPIRAM);
    k->pts = heap_caps_malloc(count * 4, MALLOC_CAP_SPIRAM);
    if (!k->off || !k->size || !k->pts) {
        track_free(k);
        return false;
    }
    k->timescale = t->timescale;
    k->skip = t->media_time > 0 && t->media_time < UINT32_MAX ? (uint32_t) t->media_time : 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t s = fixed ? fixed : be32(t->stsz + 12 + i * 4);
        k->size[i] = s;
        if (s > k->max_size) {
            k->max_size = s;
        }
    }
    if (k->max_size > SAMPLE_MAX) {
        track_free(k);
        return false;
    }

    /* tempi */
    const uint32_t nts = be32(t->stts + 4);
    uint64_t ts = 0;
    uint32_t i = 0, delta = 0;
    for (uint32_t e = 0; e < nts && 8 + (e + 1) * 8 <= t->stts_len && i < count; e++) {
        const uint32_t n = be32(t->stts + 8 + e * 8);
        delta = be32(t->stts + 12 + e * 8);
        for (uint32_t j = 0; j < n && i < count; j++, i++) {
            k->pts[i] = (uint32_t) (ts > UINT32_MAX ? UINT32_MAX : ts);
            ts += delta;
        }
    }
    for (; i < count; i++) {
        k->pts[i] = (uint32_t) (ts > UINT32_MAX ? UINT32_MAX : ts);
        ts += delta;
    }

    /* posizioni: i campioni di un chunk sono contigui a partire dal suo inizio */
    const uint32_t nchunks = be32(t->stco + 4);
    const uint32_t csz = t->co64 ? 8 : 4;
    if ((t->stco_len - 8) / csz < nchunks) {
        track_free(k);
        return false;
    }
    const uint32_t nsc = be32(t->stsc + 4);
    uint32_t s = 0;
    for (uint32_t e = 0; e < nsc && 8 + (e + 1) * 12 <= t->stsc_len && s < count; e++) {
        const uint32_t first = be32(t->stsc + 8 + e * 12);
        const uint32_t spc = be32(t->stsc + 12 + e * 12);
        const uint32_t next = e + 1 < nsc && 8 + (e + 2) * 12 <= t->stsc_len ? be32(t->stsc + 8 + (e + 1) * 12)
                                                                             : nchunks + 1;
        for (uint32_t c = first; c < next && c >= 1 && c <= nchunks && s < count; c++) {
            const uint8_t *cp = t->stco + 8 + (c - 1) * csz;
            const uint64_t o64 = t->co64 ? be64(cp) : be32(cp);
            if (o64 > UINT32_MAX) {
                break;
            }
            uint32_t o = (uint32_t) o64;
            for (uint32_t j = 0; j < spc && s < count; j++, s++) {
                k->off[s] = o;
                o += k->size[s];
            }
        }
    }
    k->count = s;
    return s > 0;
}

/* Titolo da moov/udta/meta/ilst/©nam */
static void parse_title(const uint8_t *moov, uint32_t len, char *out, int outlen)
{
    const uint8_t *u, *m, *il, *nm, *d;
    uint32_t ul, ml, ill, nml, dl;
    if (!box_find(moov, len, FOURCC('u', 'd', 't', 'a'), &u, &ul) || !box_find(u, ul, FOURCC('m', 'e', 't', 'a'), &m, &ml) ||
        ml < 4 || !box_find(m + 4, ml - 4, FOURCC('i', 'l', 's', 't'), &il, &ill) ||
        !box_find(il, ill, FOURCC(0xA9, 'n', 'a', 'm'), &nm, &nml) || !box_find(nm, nml, FOURCC('d', 'a', 't', 'a'), &d, &dl) ||
        dl <= 8) {
        return;
    }
    const uint32_t n = dl - 8 < (uint32_t) outlen - 1 ? dl - 8 : (uint32_t) outlen - 1;
    memcpy(out, d + 8, n);
    out[n] = 0;
}

static bool read_at(int fd, uint64_t off, void *buf, uint32_t len)
{
    if (lseek(fd, (off_t) off, SEEK_SET) < 0) {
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

bool mp4_open(int fd, mp4_t *m, char *err, int errlen)
{
    memset(m, 0, sizeof(*m));
    const off_t fsize = lseek(fd, 0, SEEK_END);
    uint64_t pos = 0;
    uint8_t *moov = NULL;
    uint32_t moov_len = 0;
    /* il moov puo' stare in testa (faststart) o in fondo, dopo i dati */
    while (pos + 8 <= (uint64_t) fsize) {
        uint8_t h[16];
        if (!read_at(fd, pos, h, 16 <= fsize - pos ? 16 : 8)) {
            break;
        }
        uint64_t size = be32(h);
        uint32_t hdr = 8;
        if (size == 1) {
            size = be64(h + 8);
            hdr = 16;
        } else if (size == 0) {
            size = (uint64_t) fsize - pos;
        }
        if (size < hdr || pos + size > (uint64_t) fsize) {
            break;
        }
        if (be32(h + 4) == FOURCC('m', 'o', 'o', 'v')) {
            if (size - hdr > MOOV_MAX) {
                snprintf(err, errlen, "INDEX TOO BIG");
                return false;
            }
            moov_len = (uint32_t) (size - hdr);
            moov = heap_caps_malloc(moov_len, MALLOC_CAP_SPIRAM);
            if (!moov || !read_at(fd, pos + hdr, moov, moov_len)) {
                free(moov);
                snprintf(err, errlen, "READ ERROR");
                return false;
            }
            break;
        }
        pos += size;
    }
    if (!moov) {
        snprintf(err, errlen, "NOT AN MP4");
        return false;
    }

    const uint8_t *b;
    uint32_t bl;
    if (box_find(moov, moov_len, FOURCC('m', 'v', 'h', 'd'), &b, &bl) && bl >= 20) {
        const bool v1 = b[0] == 1;
        const uint32_t scale = v1 ? (bl >= 32 ? be32(b + 20) : 0) : be32(b + 12);
        const uint64_t dur = v1 ? (bl >= 32 ? be64(b + 24) : 0) : be32(b + 16);
        m->duration = scale ? (float) ((double) dur / scale) : 0;
    }
    parse_title(moov, moov_len, m->title, sizeof(m->title));

    bool video_codec_bad = false;
    const uint8_t *cur = moov, *end = moov + moov_len;
    uint32_t type;
    while (box_next(&cur, end, &type, &b, &bl)) {
        trak_t t;
        if (type != FOURCC('t', 'r', 'a', 'k') || !parse_trak(b, bl, &t) || t.stsd_len < 16) {
            continue;
        }
        const uint8_t *e = t.stsd + 8;              /* prima voce della descrizione dei campioni */
        const uint32_t elen = be32(e), fmt = be32(e + 4);
        if (elen > t.stsd_len - 8 || elen < 16) {
            continue;
        }
        if (t.handler == FOURCC('v', 'i', 'd', 'e') && !m->has_video && elen >= 86) {
            bool mjpeg = fmt == FOURCC('j', 'p', 'e', 'g') || fmt == FOURCC('m', 'j', 'p', 'a') ||
                         fmt == FOURCC('M', 'J', 'P', 'G') || fmt == FOURCC('A', 'V', 'D', 'J');
            const uint8_t *es;
            uint32_t esl;
            if (fmt == FOURCC('m', 'p', '4', 'v') && box_find(e + 86, elen - 86, FOURCC('e', 's', 'd', 's'), &es, &esl)) {
                uint8_t oti;
                const uint8_t *dsi;
                uint32_t dl;
                mjpeg = parse_esds(es, esl, &oti, &dsi, &dl) && oti == 0x6C;
            }
            if (!mjpeg) {
                video_codec_bad = true;
                continue;
            }
            if (build_track(&t, &m->video)) {
                m->has_video = true;
                m->width = (uint16_t) be16(e + 32);
                m->height = (uint16_t) be16(e + 34);
            }
        } else if (t.handler == FOURCC('s', 'o', 'u', 'n') && !m->has_audio &&
                   (fmt == FOURCC('m', 'p', '4', 'a') || fmt == FOURCC('.', 'm', 'p', '3')) && elen >= 36) {
            const uint32_t ver = be16(e + 16);
            const uint32_t kids = 36 + (ver == 1 ? 16 : (ver == 2 ? 36 : 0));
            const uint8_t *es = NULL, *dsi = NULL;
            uint32_t esl = 0, dl = 0;
            uint8_t oti = 0;
            if (fmt == FOURCC('.', 'm', 'p', '3')) {
                oti = 0x6B;
            } else if (elen <= kids || !box_find(e + kids, elen - kids, FOURCC('e', 's', 'd', 's'), &es, &esl) ||
                       !parse_esds(es, esl, &oti, &dsi, &dl)) {
                continue;
            }
            uint32_t rate = 0, ch = 0;
            uint8_t codec;
            if (oti == 0x6B || oti == 0x69) {
                /* MP3 (MPEG-1/2 Layer III), un frame per campione: frequenza e canali dalla voce */
                codec = MP4_AUDIO_MP3;
                rate = be32(e + 32) >> 16;
                ch = be16(e + 24);
            } else if (oti == 0x40 && dsi && dl >= 2) {
                /* AudioSpecificConfig: tipo (5 bit), frequenza (4 bit, 15 = esplicita), canali (4 bit) */
                static const uint32_t RATES[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                                    22050, 16000, 12000, 11025, 8000, 7350 };
                const uint32_t aot = dsi[0] >> 3, fi = (dsi[0] & 7) << 1 | dsi[1] >> 7;
                if (fi < 13) {
                    rate = RATES[fi];
                    ch = (dsi[1] >> 3) & 15;
                } else if (fi == 15 && dl >= 5) {
                    rate = (uint32_t) (dsi[1] & 0x7F) << 17 | (uint32_t) dsi[2] << 9 | (uint32_t) dsi[3] << 1 |
                           dsi[4] >> 7;
                    ch = (dsi[4] >> 3) & 15;
                }
                if (aot != 2) {
                    continue;           /* solo AAC-LC */
                }
                codec = MP4_AUDIO_AAC;
            } else {
                continue;
            }
            if (!rate || !ch || ch > 2) {
                continue;               /* mono o stereo */
            }
            if (build_track(&t, &m->audio)) {
                m->has_audio = true;
                m->audio_codec = codec;
                m->sample_rate = rate;
                m->channels = (uint8_t) ch;
            }
        }
    }
    free(moov);
    if (!m->has_video) {
        snprintf(err, errlen, video_codec_bad ? "NOT MJPEG" : "NO VIDEO");
        mp4_free(m);
        return false;
    }
    if (m->duration <= 0) {
        m->duration = (float) mp4_time(&m->video, m->video.count - 1);
    }
    return true;
}

float mp4_probe_duration(int fd)
{
    const off_t fsize = lseek(fd, 0, SEEK_END);
    uint64_t pos = 0;
    while (pos + 8 <= (uint64_t) fsize) {
        uint8_t h[16];
        if (!read_at(fd, pos, h, 16 <= fsize - pos ? 16 : 8)) {
            return 0;
        }
        uint64_t size = be32(h);
        uint32_t hdr = 8;
        if (size == 1) {
            size = be64(h + 8);
            hdr = 16;
        } else if (size == 0) {
            size = (uint64_t) fsize - pos;
        }
        if (size < hdr || pos + size > (uint64_t) fsize) {
            return 0;
        }
        if (be32(h + 4) == FOURCC('m', 'o', 'o', 'v')) {
            /* il mvhd e' il primo figlio del moov: basta la sua testa */
            uint8_t b[48];
            if (size - hdr < sizeof(b) || !read_at(fd, pos + hdr, b, sizeof(b)) ||
                be32(b + 4) != FOURCC('m', 'v', 'h', 'd')) {
                return 0;
            }
            const uint8_t *mv = b + 8;
            const uint32_t ml = sizeof(b) - 8;
            const bool v1 = mv[0] == 1;
            const uint32_t scale = v1 ? (ml >= 32 ? be32(mv + 20) : 0) : be32(mv + 12);
            const uint64_t dur = v1 ? (ml >= 32 ? be64(mv + 24) : 0) : be32(mv + 16);
            return scale ? (float) ((double) dur / scale) : 0;
        }
        pos += size;
    }
    return 0;
}

void mp4_free(mp4_t *m)
{
    track_free(&m->video);
    track_free(&m->audio);
    m->has_video = m->has_audio = false;
}

uint32_t mp4_find(const mp4_track_t *t, double sec)
{
    if (!t->count) {
        return 0;
    }
    const double u = sec * t->timescale + t->skip;
    uint32_t lo = 0, hi = t->count - 1;
    if (u <= t->pts[0]) {
        return 0;
    }
    while (lo < hi) {
        const uint32_t mid = (lo + hi + 1) / 2;
        if (t->pts[mid] <= u) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}
