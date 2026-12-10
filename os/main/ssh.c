/*
 * Nucleo - client SSH 2 minimo (vedi ssh.h)
 *
 * Pacchetti (RFC 4253): in chiaro durante il primo scambio chiavi, poi aes-gcm@openssh.com
 * (RFC 5647): la lunghezza resta in chiaro come dato autenticato, il resto e' cifrato, 16 byte di
 * etichetta in coda, e il contatore dell'IV avanza a ogni pacchetto. Scambio chiavi
 * curve25519-sha256 (RFC 8731), firma della chiave host verificata sull'hash di scambio.
 */
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
/* i lettori e gli scrittori si inizializzano con { inizio, fine }: il terzo campo parte a zero */
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/sha256.h"
#include "mbedtls/sha512.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/rsa.h"
#include "mbedtls/gcm.h"
#include "mbedtls/base64.h"
#include "ssh.h"
#include "swap.h"

static const char *TAG = "ssh";

#define RBUF        6144            /* un pacchetto in arrivo: i dati del canale sono al massimo MAX_PKT */
#define TBUF        2048
#define MAX_PKT     4096            /* pacchetto massimo che accettiamo sul canale */
#define WINDOW      16384           /* finestra del canale: quanto il server puo' mandare prima di aspettare */
#define VERSION     "SSH-2.0-Nucleo_0.1"

enum {
    M_DISCONNECT = 1, M_IGNORE = 2, M_UNIMPL = 3, M_DEBUG = 4, M_SERVICE_REQUEST = 5, M_SERVICE_ACCEPT = 6,
    M_EXT_INFO = 7, M_KEXINIT = 20, M_NEWKEYS = 21, M_KEX_ECDH_INIT = 30, M_KEX_ECDH_REPLY = 31,
    M_USERAUTH_REQUEST = 50, M_USERAUTH_FAILURE = 51, M_USERAUTH_SUCCESS = 52, M_USERAUTH_BANNER = 53,
    M_GLOBAL_REQUEST = 80, M_REQUEST_FAILURE = 82, M_CHANNEL_OPEN = 90, M_CHANNEL_OPEN_CONFIRMATION = 91,
    M_CHANNEL_OPEN_FAILURE = 92, M_CHANNEL_WINDOW_ADJUST = 93, M_CHANNEL_DATA = 94, M_CHANNEL_EXTENDED_DATA = 95,
    M_CHANNEL_EOF = 96, M_CHANNEL_CLOSE = 97, M_CHANNEL_REQUEST = 98, M_CHANNEL_SUCCESS = 99,
    M_CHANNEL_FAILURE = 100,
};

enum { HK_ECDSA, HK_RSA256, HK_RSA512 };

struct ssh {
    int fd;
    char err[64];
    uint8_t *rb, *tb;
    char vs[256];                   /* versione del server, senza CR LF */
    uint8_t *ic;                    /* il nostro KEXINIT (serve all'hash di scambio) */
    int icn;
    uint8_t sid[32];
    bool have_sid, service_ok;
    int hk_alg, key_len;
    char hk_type[32];
    uint8_t hk_fp[32];
    bool enc_out, enc_in;
    mbedtls_gcm_context gout, gin;
    uint8_t iv_out[12], iv_in[12];
    uint32_t seq_out, seq_in;
    uint32_t rchan;                 /* numero del canale dalla parte del server */
    uint32_t rwin, rmax;            /* quanto possiamo mandare, e a pacchetti di quanto */
    uint32_t lwin;                  /* quanto puo' ancora mandarci il server */
    bool open;
    bool parked;                    /* ibernata: i buffer sono nello swap */
    swap_parked_t prb, ptb;
};

/* ---------------------------------------------------------------- utilita' */

static int rng(void *p, unsigned char *b, size_t n)
{
    (void) p;
    esp_fill_random(b, n);
    return 0;
}

static void fail(ssh_t *s, const char *why)
{
    if (!s->err[0]) {
        snprintf(s->err, sizeof(s->err), "%s", why);
    }
    ESP_LOGW(TAG, "%s", why);
}

const char *ssh_error(const ssh_t *s)
{
    return s->err;
}

static void be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

/* scrittura di un payload: p avanza, cap e' la fine del buffer */
typedef struct {
    uint8_t *p, *end;
    bool over;
} wr_t;

static void w_bytes(wr_t *w, const void *d, size_t n)
{
    if (w->p + n > w->end) {
        w->over = true;
        return;
    }
    memcpy(w->p, d, n);
    w->p += n;
}

static void w_u8(wr_t *w, uint8_t v)
{
    w_bytes(w, &v, 1);
}

static void w_u32(wr_t *w, uint32_t v)
{
    uint8_t b[4];
    be32(b, v);
    w_bytes(w, b, 4);
}

static void w_str(wr_t *w, const void *d, size_t n)
{
    w_u32(w, (uint32_t) n);
    w_bytes(w, d, n);
}

static void w_cstr(wr_t *w, const char *s)
{
    w_str(w, s, strlen(s));
}

/* intero senza segno in big endian come mpint: niente zeri in testa, uno zero se il bit alto e' 1 */
static void w_mpint(wr_t *w, const uint8_t *b, size_t n)
{
    while (n && !*b) {
        b++;
        n--;
    }
    const bool pad = n && (b[0] & 0x80);
    w_u32(w, (uint32_t) (n + pad));
    if (pad) {
        w_u8(w, 0);
    }
    w_bytes(w, b, n);
}

/* lettura di un payload */
typedef struct {
    const uint8_t *p, *end;
    bool bad;
} rd_t;

static uint8_t r_u8(rd_t *r)
{
    if (r->p + 1 > r->end) {
        r->bad = true;
        return 0;
    }
    return *r->p++;
}

static uint32_t r_u32(rd_t *r)
{
    if (r->p + 4 > r->end) {
        r->bad = true;
        return 0;
    }
    const uint32_t v = rd32(r->p);
    r->p += 4;
    return v;
}

static const uint8_t *r_str(rd_t *r, uint32_t *n)
{
    *n = r_u32(r);
    if (r->bad || r->p + *n > r->end) {
        r->bad = true;
        *n = 0;
        return NULL;
    }
    const uint8_t *d = r->p;
    r->p += *n;
    return d;
}

static bool str_is(const uint8_t *d, uint32_t n, const char *s)
{
    return d && n == strlen(s) && !memcmp(d, s, n);
}

/* ---------------------------------------------------------------- rete */

static bool send_all(ssh_t *s, const uint8_t *d, size_t n)
{
    while (n) {
        const int k = send(s->fd, d, n, 0);
        if (k <= 0) {
            fail(s, "CONNECTION LOST");
            return false;
        }
        d += k;
        n -= (size_t) k;
    }
    return true;
}

static bool read_full(ssh_t *s, uint8_t *d, size_t n)
{
    while (n) {
        const int k = recv(s->fd, d, n, 0);
        if (k <= 0) {
            fail(s, k == 0 ? "CONNECTION CLOSED" : "CONNECTION LOST");
            return false;
        }
        d += k;
        n -= (size_t) k;
    }
    return true;
}

static void iv_next(uint8_t iv[12])
{
    for (int i = 11; i >= 4; i--) {
        if (++iv[i]) {
            break;
        }
    }
}

/* Il payload sta in tb + 5; si aggiungono lunghezza, riempimento ed eventuale cifratura */
static bool send_packet(ssh_t *s, size_t plen)
{
    const size_t bs = s->enc_out ? 16 : 8;
    const size_t head = s->enc_out ? 1 : 5;     /* con GCM la lunghezza non conta per l'allineamento */
    size_t pad = bs - ((head + plen) % bs);
    if (pad < 4) {
        pad += bs;
    }
    const size_t len = 1 + plen + pad;
    if (5 + plen + pad + 16 > TBUF) {
        fail(s, "PACKET TOO BIG");
        return false;
    }
    be32(s->tb, (uint32_t) len);
    s->tb[4] = (uint8_t) pad;
    esp_fill_random(s->tb + 5 + plen, pad);
    size_t total = 4 + len;
    if (s->enc_out) {
        if (mbedtls_gcm_crypt_and_tag(&s->gout, MBEDTLS_GCM_ENCRYPT, len, s->iv_out, 12, s->tb, 4, s->tb + 4,
                                      s->tb + 4, 16, s->tb + 4 + len) != 0) {
            fail(s, "ENCRYPTION FAILED");
            return false;
        }
        iv_next(s->iv_out);
        total += 16;
    }
    s->seq_out++;
    return send_all(s, s->tb, total);
}

/* Un pacchetto: *p e *n sono il payload (il primo byte e' il tipo) */
static bool recv_packet(ssh_t *s, const uint8_t **p, uint32_t *n)
{
    if (!read_full(s, s->rb, 4)) {
        return false;
    }
    const uint32_t len = rd32(s->rb);
    const uint32_t tag = s->enc_in ? 16 : 0;
    if (len < 5 || len + 4 + tag > RBUF) {
        fail(s, "BAD PACKET");
        return false;
    }
    if (!read_full(s, s->rb + 4, len + tag)) {
        return false;
    }
    if (s->enc_in) {
        if (mbedtls_gcm_auth_decrypt(&s->gin, len, s->iv_in, 12, s->rb, 4, s->rb + 4 + len, 16, s->rb + 4,
                                     s->rb + 4) != 0) {
            fail(s, "PACKET FAILED AUTHENTICATION");
            return false;
        }
        iv_next(s->iv_in);
    }
    s->seq_in++;
    const uint8_t pad = s->rb[4];
    if (pad + 1u > len) {
        fail(s, "BAD PADDING");
        return false;
    }
    *p = s->rb + 5;
    *n = len - pad - 1;
    return *n > 0;
}

/* il prossimo pacchetto che non sia ignore/debug/ext-info */
static bool recv_msg(ssh_t *s, const uint8_t **p, uint32_t *n)
{
    for (;;) {
        if (!recv_packet(s, p, n)) {
            return false;
        }
        const uint8_t t = (*p)[0];
        if (t == M_IGNORE || t == M_DEBUG || t == M_EXT_INFO || t == M_UNIMPL) {
            continue;
        }
        if (t == M_DISCONNECT) {
            rd_t r = { *p + 1, *p + *n };
            r_u32(&r);
            uint32_t dl;
            const uint8_t *d = r_str(&r, &dl);
            char why[48];
            snprintf(why, sizeof(why), "SERVER: %.*s", (int) (dl > 40 ? 40 : dl), d ? (const char *) d : "");
            fail(s, why);
            return false;
        }
        return true;
    }
}

/* ---------------------------------------------------------------- scambio chiavi */

static const char *KEX_ALGS = "curve25519-sha256,curve25519-sha256@libssh.org";
static const char *HK_ALGS = "ecdsa-sha2-nistp256,rsa-sha2-512,rsa-sha2-256";
static const char *ENC_ALGS = "aes128-gcm@openssh.com,aes256-gcm@openssh.com";

/* il primo dei nostri algoritmi che il server ha nella sua lista */
static bool pick(const char *ours, const uint8_t *theirs, uint32_t tn, char *out, size_t on)
{
    const char *a = ours;
    while (*a) {
        const char *e = strchr(a, ',');
        const size_t al = e ? (size_t) (e - a) : strlen(a);
        const uint8_t *t = theirs, *tend = theirs + tn;
        while (t < tend) {
            const uint8_t *c = memchr(t, ',', tend - t);
            const size_t tl = c ? (size_t) (c - t) : (size_t) (tend - t);
            if (tl == al && !memcmp(t, a, al)) {
                snprintf(out, on, "%.*s", (int) al, a);
                return true;
            }
            t += tl + 1;
        }
        a += al + (e ? 1 : 0);
    }
    return false;
}

static bool send_kexinit(ssh_t *s)
{
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_KEXINIT);
    uint8_t cookie[16];
    esp_fill_random(cookie, sizeof(cookie));
    w_bytes(&w, cookie, 16);
    w_cstr(&w, KEX_ALGS);
    w_cstr(&w, HK_ALGS);
    w_cstr(&w, ENC_ALGS);
    w_cstr(&w, ENC_ALGS);
    w_cstr(&w, "hmac-sha2-256");
    w_cstr(&w, "hmac-sha2-256");
    w_cstr(&w, "none");
    w_cstr(&w, "none");
    w_cstr(&w, "");
    w_cstr(&w, "");
    w_u8(&w, 0);
    w_u32(&w, 0);
    const size_t n = w.p - (s->tb + 5);
    heap_caps_free(s->ic);
    s->ic = heap_caps_malloc(n, MALLOC_CAP_8BIT);
    if (!s->ic) {
        fail(s, "NOT ENOUGH MEMORY");
        return false;
    }
    memcpy(s->ic, s->tb + 5, n);
    s->icn = (int) n;
    return send_packet(s, n);
}

static void sha_str(mbedtls_sha256_context *h, const void *d, size_t n)
{
    uint8_t b[4];
    be32(b, (uint32_t) n);
    mbedtls_sha256_update(h, b, 4);
    mbedtls_sha256_update(h, d, n);
}

static void sha_mpint(mbedtls_sha256_context *h, const uint8_t *b, size_t n)
{
    uint8_t tmp[40];
    wr_t w = { tmp, tmp + sizeof(tmp) };
    w_mpint(&w, b, n);
    mbedtls_sha256_update(h, tmp, w.p - tmp);
}

/* chiave derivata (RFC 4253 7.2): HASH(K || H || lettera || session_id) */
static void derive(const ssh_t *s, const uint8_t K[32], const uint8_t H[32], char letter, uint8_t out[32])
{
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    sha_mpint(&h, K, 32);
    mbedtls_sha256_update(&h, H, 32);
    mbedtls_sha256_update(&h, (const uint8_t *) &letter, 1);
    mbedtls_sha256_update(&h, s->sid, 32);
    mbedtls_sha256_finish(&h, out);
    mbedtls_sha256_free(&h);
}

static bool verify_hostkey(ssh_t *s, const uint8_t *ks, uint32_t ksn, const uint8_t *sig, uint32_t sign,
                           const uint8_t H[32])
{
    rd_t k = { ks, ks + ksn }, g = { sig, sig + sign };
    uint32_t tn, sn;
    const uint8_t *t = r_str(&k, &tn);
    const uint8_t *st = r_str(&g, &sn);
    (void) st;
    uint32_t bn;
    const uint8_t *blob = r_str(&g, &bn);
    if (k.bad || g.bad) {
        return false;
    }
    if (s->hk_alg == HK_ECDSA) {
        uint32_t cn, qn;
        r_str(&k, &cn);
        const uint8_t *q = r_str(&k, &qn);
        rd_t b = { blob, blob + bn };
        uint32_t rn, ssn;
        const uint8_t *rr = r_str(&b, &rn), *ss = r_str(&b, &ssn);
        if (!str_is(t, tn, "ecdsa-sha2-nistp256") || k.bad || b.bad) {
            return false;
        }
        mbedtls_ecp_group grp;
        mbedtls_ecp_point Q;
        mbedtls_mpi r, sv;
        mbedtls_ecp_group_init(&grp);
        mbedtls_ecp_point_init(&Q);
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&sv);
        uint8_t hh[32];
        mbedtls_sha256(H, 32, hh, 0);
        bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                  mbedtls_ecp_point_read_binary(&grp, &Q, q, qn) == 0 && mbedtls_mpi_read_binary(&r, rr, rn) == 0 &&
                  mbedtls_mpi_read_binary(&sv, ss, ssn) == 0 && mbedtls_ecdsa_verify(&grp, hh, 32, &Q, &r, &sv) == 0;
        mbedtls_ecp_group_free(&grp);
        mbedtls_ecp_point_free(&Q);
        mbedtls_mpi_free(&r);
        mbedtls_mpi_free(&sv);
        return ok;
    }
    /* RSA: ssh-rsa, e, n; firma PKCS#1 v1.5 con SHA-256 o SHA-512 */
    uint32_t en, nn;
    const uint8_t *e = r_str(&k, &en), *nb = r_str(&k, &nn);
    if (!str_is(t, tn, "ssh-rsa") || k.bad) {
        return false;
    }
    while (nn && !*nb) {
        nb++;
        nn--;
    }
    if (nn < 128 || nn > 1024 || bn > nn) {
        return false;
    }
    uint8_t *sg = heap_caps_calloc(1, nn, MALLOC_CAP_8BIT);
    if (!sg) {
        return false;
    }
    memcpy(sg + nn - bn, blob, bn);             /* la firma ha la lunghezza della chiave */
    const bool s512 = s->hk_alg == HK_RSA512;
    uint8_t hh[64];
    if (s512) {
        mbedtls_sha512(H, 32, hh, 0);
    } else {
        mbedtls_sha256(H, 32, hh, 0);
    }
    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    const mbedtls_md_type_t md = s512 ? MBEDTLS_MD_SHA512 : MBEDTLS_MD_SHA256;
    bool ok = mbedtls_rsa_import_raw(&rsa, nb, nn, NULL, 0, NULL, 0, NULL, 0, e, en) == 0 &&
              mbedtls_rsa_complete(&rsa) == 0 && mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V15, md) == 0 &&
              mbedtls_rsa_pkcs1_verify(&rsa, md, s512 ? 64 : 32, hh, sg) == 0;
    mbedtls_rsa_free(&rsa);
    heap_caps_free(sg);
    return ok;
}

/* Lo scambio, dopo il KEXINIT del server (is, isn) e il nostro gia' mandato */
static bool do_kex(ssh_t *s, const uint8_t *is, uint32_t isn)
{
    rd_t r = { is + 17, is + isn };             /* tipo e cookie */
    uint32_t n[10];
    const uint8_t *l[10];
    for (int i = 0; i < 10; i++) {
        l[i] = r_str(&r, &n[i]);
    }
    char kex[40], hk[40], enc_cs[40], enc_sc[40];
    if (r.bad || !pick(KEX_ALGS, l[0], n[0], kex, sizeof(kex)) || !pick(HK_ALGS, l[1], n[1], hk, sizeof(hk)) ||
        !pick(ENC_ALGS, l[2], n[2], enc_cs, sizeof(enc_cs)) || !pick(ENC_ALGS, l[3], n[3], enc_sc, sizeof(enc_sc))) {
        fail(s, "NO COMMON ALGORITHM (ED25519-ONLY HOST?)");
        return false;
    }
    s->hk_alg = !strcmp(hk, "ecdsa-sha2-nistp256") ? HK_ECDSA : !strcmp(hk, "rsa-sha2-512") ? HK_RSA512 : HK_RSA256;
    snprintf(s->hk_type, sizeof(s->hk_type), "%.31s", hk);
    const int klen_out = strstr(enc_cs, "aes256") ? 32 : 16, klen_in = strstr(enc_sc, "aes256") ? 32 : 16;

    /* X25519 */
    mbedtls_ecp_group grp;
    mbedtls_mpi d, z;
    mbedtls_ecp_point Q, Qp;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecp_point_init(&Qp);
    uint8_t qc[32], qs[32], K[32], H[32];
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
              mbedtls_ecp_gen_keypair(&grp, &d, &Q, rng, NULL) == 0 && mbedtls_mpi_write_binary_le(&Q.X, qc, 32) == 0;
    if (ok) {
        wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
        w_u8(&w, M_KEX_ECDH_INIT);
        w_str(&w, qc, 32);
        ok = send_packet(s, w.p - (s->tb + 5));
    }
    const uint8_t *p = NULL;
    uint32_t pn = 0;
    if (ok) {
        ok = recv_msg(s, &p, &pn) && p[0] == M_KEX_ECDH_REPLY;
        if (!ok) {
            fail(s, "KEY EXCHANGE FAILED");
        }
    }
    const uint8_t *ks = NULL, *qsp = NULL, *sig = NULL;
    uint32_t ksn = 0, qsn = 0, sign = 0;
    if (ok) {
        rd_t rr = { p + 1, p + pn };
        ks = r_str(&rr, &ksn);
        qsp = r_str(&rr, &qsn);
        sig = r_str(&rr, &sign);
        ok = !rr.bad && qsn == 32;
        if (ok) {
            memcpy(qs, qsp, 32);
            qs[31] &= 0x7F;                     /* RFC 7748: il bit alto non conta */
            ok = mbedtls_mpi_read_binary_le(&Qp.X, qs, 32) == 0 && mbedtls_mpi_lset(&Qp.Z, 1) == 0 &&
                 mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, rng, NULL) == 0 &&
                 mbedtls_mpi_write_binary_le(&z, K, 32) == 0;
            memcpy(qs, qsp, 32);
        }
        if (!ok) {
            fail(s, "BAD KEY EXCHANGE REPLY");
        }
    }
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_point_free(&Qp);
    if (!ok) {
        return false;
    }
    /* hash di scambio: V_C V_S I_C I_S K_S Q_C Q_S K (K come intero big endian dei 32 byte X25519) */
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    sha_str(&h, VERSION, strlen(VERSION));
    sha_str(&h, s->vs, strlen(s->vs));
    sha_str(&h, s->ic, s->icn);
    sha_str(&h, is, isn);
    sha_str(&h, ks, ksn);
    sha_str(&h, qc, 32);
    sha_str(&h, qs, 32);
    sha_mpint(&h, K, 32);
    mbedtls_sha256_finish(&h, H);
    mbedtls_sha256_free(&h);
    if (!s->have_sid) {
        memcpy(s->sid, H, 32);
        s->have_sid = true;
    }
    if (!verify_hostkey(s, ks, ksn, sig, sign, H)) {
        fail(s, "HOST KEY SIGNATURE IS WRONG");
        return false;
    }
    mbedtls_sha256(ks, ksn, s->hk_fp, 0);

    /* NEWKEYS e chiavi nuove in ciascun verso */
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_NEWKEYS);
    if (!send_packet(s, 1)) {
        return false;
    }
    uint8_t k[32];
    derive(s, K, H, 'A', k);
    memcpy(s->iv_out, k, 12);
    derive(s, K, H, 'C', k);
    mbedtls_gcm_free(&s->gout);
    mbedtls_gcm_init(&s->gout);
    mbedtls_gcm_setkey(&s->gout, MBEDTLS_CIPHER_ID_AES, k, klen_out * 8);
    s->enc_out = true;
    if (!recv_msg(s, &p, &pn) || p[0] != M_NEWKEYS) {
        fail(s, "KEY EXCHANGE NOT CONFIRMED");
        return false;
    }
    derive(s, K, H, 'B', k);
    memcpy(s->iv_in, k, 12);
    derive(s, K, H, 'D', k);
    mbedtls_gcm_free(&s->gin);
    mbedtls_gcm_init(&s->gin);
    mbedtls_gcm_setkey(&s->gin, MBEDTLS_CIPHER_ID_AES, k, klen_in * 8);
    s->enc_in = true;
    memset(k, 0, sizeof(k));
    memset(K, 0, sizeof(K));
    ESP_LOGI(TAG, "chiavi: %s, host %s, %s", kex, hk, enc_cs);
    return true;
}

/* KEXINIT del server: lo si copia (il buffer di ricezione serve allo scambio) e si fa lo scambio */
static bool kex_with(ssh_t *s, const uint8_t *p, uint32_t pn)
{
    uint8_t *is = heap_caps_malloc(pn, MALLOC_CAP_8BIT);
    if (!is) {
        fail(s, "NOT ENOUGH MEMORY");
        return false;
    }
    memcpy(is, p, pn);
    const bool ok = do_kex(s, is, pn);
    heap_caps_free(is);
    return ok;
}

/* ---------------------------------------------------------------- connessione */

ssh_t *ssh_new(void)
{
    ssh_t *s = heap_caps_calloc(1, sizeof(ssh_t), MALLOC_CAP_8BIT);
    if (!s) {
        return NULL;
    }
    s->fd = -1;
    s->rb = heap_caps_malloc(RBUF, MALLOC_CAP_8BIT);
    s->tb = heap_caps_malloc(TBUF, MALLOC_CAP_8BIT);
    mbedtls_gcm_init(&s->gout);
    mbedtls_gcm_init(&s->gin);
    if (!s->rb || !s->tb) {
        ssh_free(s);
        return NULL;
    }
    return s;
}

void ssh_free(ssh_t *s)
{
    if (!s) {
        return;
    }
    if (s->fd >= 0) {
        close(s->fd);
    }
    mbedtls_gcm_free(&s->gout);
    mbedtls_gcm_free(&s->gin);
    if (s->parked) {
        swap_drop(s->prb.id);
        swap_drop(s->ptb.id);
    }
    heap_caps_free(s->rb);
    heap_caps_free(s->tb);
    heap_caps_free(s->ic);
    memset(s, 0, sizeof(*s));
    heap_caps_free(s);
}

int ssh_connect(ssh_t *s, const char *host, int port)
{
    char ps[8];
    snprintf(ps, sizeof(ps), "%d", port);
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    if (getaddrinfo(host, ps, &hints, &ai) != 0 || !ai) {
        fail(s, "HOST NOT FOUND");
        return -1;
    }
    s->fd = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = { .tv_sec = 10 };
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    const int one = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));     /* i tasti partono subito */
    const int c = connect(s->fd, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (c != 0) {
        fail(s, "CAN'T REACH THE HOST");
        return -1;
    }
    /* versioni: il server puo' mandare righe di testo prima della sua */
    if (!send_all(s, (const uint8_t *) VERSION "\r\n", strlen(VERSION) + 2)) {
        return -1;
    }
    for (int lines = 0;; lines++) {
        size_t n = 0;
        char ch = 0;
        while (n < sizeof(s->vs) - 1) {
            if (!read_full(s, (uint8_t *) &ch, 1)) {
                return -1;
            }
            if (ch == '\n') {
                break;
            }
            if (ch != '\r') {
                s->vs[n++] = ch;
            }
        }
        s->vs[n] = 0;
        if (!strncmp(s->vs, "SSH-2.0-", 8) || !strncmp(s->vs, "SSH-1.99-", 9)) {
            break;
        }
        if (lines > 20) {
            fail(s, "NOT AN SSH SERVER");
            return -1;
        }
    }
    if (!send_kexinit(s)) {
        return -1;
    }
    const uint8_t *p;
    uint32_t pn;
    if (!recv_msg(s, &p, &pn) || p[0] != M_KEXINIT) {
        fail(s, "NOT AN SSH SERVER");
        return -1;
    }
    return kex_with(s, p, pn) ? 0 : -1;
}

void ssh_hostkey(const ssh_t *s, char type[32], char fingerprint[48])
{
    snprintf(type, 32, "%s", s->hk_type);
    size_t o = 0;
    mbedtls_base64_encode((unsigned char *) fingerprint, 48, &o, s->hk_fp, 32);
    while (o && fingerprint[o - 1] == '=') {
        o--;
    }
    fingerprint[o] = 0;
}

/* ---------------------------------------------------------------- autenticazione */

static int service(ssh_t *s)
{
    if (s->service_ok) {
        return 0;                   /* un secondo tentativo di accesso non la richiede di nuovo */
    }
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_SERVICE_REQUEST);
    w_cstr(&w, "ssh-userauth");
    if (!send_packet(s, w.p - (s->tb + 5))) {
        return -1;
    }
    const uint8_t *p;
    uint32_t pn;
    if (!recv_msg(s, &p, &pn) || p[0] != M_SERVICE_ACCEPT) {
        fail(s, "LOGIN NOT OFFERED");
        return -1;
    }
    s->service_ok = true;
    return 0;
}

static int auth_reply(ssh_t *s)
{
    for (;;) {
        const uint8_t *p;
        uint32_t pn;
        if (!recv_msg(s, &p, &pn)) {
            return -1;
        }
        if (p[0] == M_USERAUTH_BANNER) {
            continue;
        }
        if (p[0] == M_USERAUTH_SUCCESS) {
            return 0;
        }
        fail(s, "LOGIN REFUSED");
        return -1;
    }
}

int ssh_auth_password(ssh_t *s, const char *user, const char *password)
{
    if (service(s) != 0) {
        return -1;
    }
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_USERAUTH_REQUEST);
    w_cstr(&w, user);
    w_cstr(&w, "ssh-connection");
    w_cstr(&w, "password");
    w_u8(&w, 0);
    w_cstr(&w, password);
    const bool sent = !w.over && send_packet(s, w.p - (s->tb + 5));
    memset(s->tb, 0, TBUF);                     /* la password non resta nel buffer */
    if (!sent) {
        return -1;
    }
    s->err[0] = 0;
    const int r = auth_reply(s);
    if (r && !strcmp(s->err, "LOGIN REFUSED")) {
        snprintf(s->err, sizeof(s->err), "WRONG USER OR PASSWORD");     /* non una connessione caduta */
    }
    return r;
}

static bool p256_public(const uint8_t priv[32], uint8_t q[65])
{
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    size_t ol = 0;
    const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 && mbedtls_mpi_read_binary(&d, priv, 32) == 0 &&
                    mbedtls_ecp_mul(&grp, &Q, &d, &grp.G, rng, NULL) == 0 &&
                    mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &ol, q, 65) == 0 && ol == 65;
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    return ok;
}

static size_t key_blob(const uint8_t q[65], uint8_t *out, size_t n)
{
    wr_t w = { out, out + n };
    w_cstr(&w, "ecdsa-sha2-nistp256");
    w_cstr(&w, "nistp256");
    w_str(&w, q, 65);
    return w.over ? 0 : (size_t) (w.p - out);
}

bool ssh_key_generate(uint8_t priv[32])
{
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                    mbedtls_ecp_gen_keypair(&grp, &d, &Q, rng, NULL) == 0 && mbedtls_mpi_write_binary(&d, priv, 32) == 0;
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    return ok;
}

bool ssh_key_line(const uint8_t priv[32], char *out, size_t n)
{
    uint8_t q[65], blob[128];
    if (!p256_public(priv, q)) {
        return false;
    }
    const size_t bl = key_blob(q, blob, sizeof(blob));
    const int k = snprintf(out, n, "ecdsa-sha2-nistp256 ");
    size_t o = 0;
    if (k < 0 || (size_t) k >= n || mbedtls_base64_encode((unsigned char *) out + k, n - k, &o, blob, bl) != 0) {
        return false;
    }
    snprintf(out + k + o, n - k - o, " nucleo");
    return true;
}

int ssh_auth_key(ssh_t *s, const char *user, const uint8_t priv[32])
{
    uint8_t q[65], blob[128];
    if (!p256_public(priv, q) || service(s) != 0) {
        fail(s, "KEY NOT USABLE");
        return -1;
    }
    const size_t bl = key_blob(q, blob, sizeof(blob));
    /* firma su: session_id, poi la richiesta stessa fino alla chiave */
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    sha_str(&h, s->sid, 32);
    const uint8_t t = M_USERAUTH_REQUEST, yes = 1;
    mbedtls_sha256_update(&h, &t, 1);
    sha_str(&h, user, strlen(user));
    sha_str(&h, "ssh-connection", 14);
    sha_str(&h, "publickey", 9);
    mbedtls_sha256_update(&h, &yes, 1);
    sha_str(&h, "ecdsa-sha2-nistp256", 19);
    sha_str(&h, blob, bl);
    uint8_t hh[32];
    mbedtls_sha256_finish(&h, hh);
    mbedtls_sha256_free(&h);
    mbedtls_ecp_group grp;
    mbedtls_mpi d, r, sv;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&sv);
    uint8_t rb[33], sb[33];
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 && mbedtls_mpi_read_binary(&d, priv, 32) == 0 &&
              mbedtls_ecdsa_sign(&grp, &r, &sv, &d, hh, 32, rng, NULL) == 0 && mbedtls_mpi_write_binary(&r, rb, 32) == 0 &&
              mbedtls_mpi_write_binary(&sv, sb, 32) == 0;
    mbedtls_ecp_group_free(&grp);
    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&sv);
    if (!ok) {
        fail(s, "SIGNING FAILED");
        return -1;
    }
    uint8_t sig[128];                           /* nome (23) + r e s come mpint (fino a 37 + 37) */
    wr_t sw = { sig, sig + sizeof(sig) };
    wr_t inner;
    uint8_t in[80];
    inner = (wr_t) { in, in + sizeof(in) };
    w_mpint(&inner, rb, 32);
    w_mpint(&inner, sb, 32);
    w_cstr(&sw, "ecdsa-sha2-nistp256");
    w_str(&sw, in, inner.p - in);
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_USERAUTH_REQUEST);
    w_cstr(&w, user);
    w_cstr(&w, "ssh-connection");
    w_cstr(&w, "publickey");
    w_u8(&w, 1);
    w_cstr(&w, "ecdsa-sha2-nistp256");
    w_str(&w, blob, bl);
    w_str(&w, sig, sw.p - sig);
    if (w.over || sw.over || inner.over || !send_packet(s, w.p - (s->tb + 5))) {
        return -1;
    }
    s->err[0] = 0;
    const int rr = auth_reply(s);
    if (rr && !strcmp(s->err, "LOGIN REFUSED")) {
        snprintf(s->err, sizeof(s->err), "KEY NOT ACCEPTED");
    }
    return rr;
}

/* ---------------------------------------------------------------- sessione */

static int channel_reply(ssh_t *s)
{
    for (;;) {
        const uint8_t *p;
        uint32_t pn;
        if (!recv_msg(s, &p, &pn)) {
            return -1;
        }
        if (p[0] == M_CHANNEL_SUCCESS) {
            return 0;
        }
        if (p[0] == M_CHANNEL_FAILURE) {
            return -1;
        }
        if (p[0] == M_CHANNEL_WINDOW_ADJUST && pn >= 9) {
            s->rwin += rd32(p + 5);
        }
    }
}

static bool small_reply(ssh_t *s, uint8_t type, bool with_chan)
{
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, type);
    if (with_chan) {
        w_u32(&w, s->rchan);
    }
    return send_packet(s, w.p - (s->tb + 5));
}

static int open_session(ssh_t *s, uint32_t id)
{
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_CHANNEL_OPEN);
    w_cstr(&w, "session");
    w_u32(&w, id);
    w_u32(&w, WINDOW);
    w_u32(&w, MAX_PKT);
    if (!send_packet(s, w.p - (s->tb + 5))) {
        return -1;
    }
    const uint8_t *p;
    uint32_t pn;
    do {
        if (!recv_msg(s, &p, &pn)) {
            return -1;
        }
    } while (p[0] != M_CHANNEL_OPEN_CONFIRMATION && p[0] != M_CHANNEL_OPEN_FAILURE);
    if (p[0] != M_CHANNEL_OPEN_CONFIRMATION || pn < 17) {
        fail(s, "NO SESSION");
        return -1;
    }
    s->rchan = rd32(p + 5);
    s->rwin = rd32(p + 9);
    s->rmax = rd32(p + 13);
    s->lwin = WINDOW;
    return 0;
}

int ssh_exec(ssh_t *s, const char *cmd)
{
    if (open_session(s, 1) != 0) {
        return -1;
    }
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_CHANNEL_REQUEST);
    w_u32(&w, s->rchan);
    w_cstr(&w, "exec");
    w_u8(&w, 1);
    w_cstr(&w, cmd);
    if (w.over || !send_packet(s, w.p - (s->tb + 5)) || channel_reply(s) != 0) {
        fail(s, "COMMAND REFUSED");
        return -1;
    }
    /* l'uscita del comando non interessa: si aspetta lo stato e la chiusura del canale */
    int status = -1;
    for (;;) {
        const uint8_t *p;
        uint32_t pn;
        if (!recv_msg(s, &p, &pn)) {
            return -1;
        }
        if (p[0] == M_CHANNEL_REQUEST) {
            rd_t r = { p + 5, p + pn };
            uint32_t n;
            const uint8_t *name = r_str(&r, &n);
            r_u8(&r);
            if (str_is(name, n, "exit-status")) {
                status = (int) r_u32(&r);
            }
        } else if (p[0] == M_CHANNEL_WINDOW_ADJUST && pn >= 9) {
            s->rwin += rd32(p + 5);
        } else if (p[0] == M_CHANNEL_CLOSE) {
            small_reply(s, M_CHANNEL_CLOSE, true);
            return status;
        }
    }
}

int ssh_shell(ssh_t *s, int cols, int rows)
{
    if (open_session(s, 0) != 0) {
        return -1;
    }
    /* pty xterm della misura dello schermo, poi la shell */
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_CHANNEL_REQUEST);
    w_u32(&w, s->rchan);
    w_cstr(&w, "pty-req");
    w_u8(&w, 1);
    w_cstr(&w, "xterm");
    w_u32(&w, (uint32_t) cols);
    w_u32(&w, (uint32_t) rows);
    w_u32(&w, 0);
    w_u32(&w, 0);
    w_str(&w, "\0", 1);
    if (!send_packet(s, w.p - (s->tb + 5)) || channel_reply(s) != 0) {
        fail(s, "NO TERMINAL ON THE SERVER");
        return -1;
    }
    w = (wr_t) { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_CHANNEL_REQUEST);
    w_u32(&w, s->rchan);
    w_cstr(&w, "shell");
    w_u8(&w, 1);
    if (!send_packet(s, w.p - (s->tb + 5)) || channel_reply(s) != 0) {
        fail(s, "NO SHELL ON THE SERVER");
        return -1;
    }
    s->open = true;
    return 0;
}

/* un pacchetto arrivato a sessione aperta; false se la sessione e' finita */
static bool handle(ssh_t *s, const uint8_t *p, uint32_t pn, ssh_data_fn fn, void *ctx)
{
    rd_t r = { p + 1, p + pn };
    switch (p[0]) {
    case M_CHANNEL_DATA:
    case M_CHANNEL_EXTENDED_DATA: {
        r_u32(&r);
        if (p[0] == M_CHANNEL_EXTENDED_DATA) {
            r_u32(&r);
        }
        uint32_t n;
        const uint8_t *d = r_str(&r, &n);
        if (d && fn) {
            fn(ctx, d, (int) n);
        }
        s->lwin = s->lwin > n ? s->lwin - n : 0;
        if (s->lwin < WINDOW / 2) {
            /* la finestra si riapre: il server puo' continuare a mandare */
            wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
            w_u8(&w, M_CHANNEL_WINDOW_ADJUST);
            w_u32(&w, s->rchan);
            w_u32(&w, WINDOW - s->lwin);
            s->lwin = WINDOW;
            return send_packet(s, w.p - (s->tb + 5));
        }
        return true;
    }
    case M_CHANNEL_WINDOW_ADJUST:
        r_u32(&r);
        s->rwin += r_u32(&r);
        return true;
    case M_CHANNEL_REQUEST: {
        r_u32(&r);
        uint32_t n;
        r_str(&r, &n);
        const bool want = r_u8(&r);
        return !want || small_reply(s, M_CHANNEL_FAILURE, true);
    }
    case M_GLOBAL_REQUEST: {
        uint32_t n;
        r_str(&r, &n);
        const bool want = r_u8(&r);
        return !want || small_reply(s, M_REQUEST_FAILURE, false);
    }
    case M_KEXINIT:
        /* il server rinnova le chiavi: lo scambio si rifa' con lo stesso session_id */
        return send_kexinit(s) && kex_with(s, p, pn);
    case M_CHANNEL_EOF:
        return true;
    case M_CHANNEL_CLOSE:
        small_reply(s, M_CHANNEL_CLOSE, true);
        s->open = false;
        fail(s, "SESSION CLOSED");
        return false;
    default:
        return true;
    }
}

int ssh_poll(ssh_t *s, int timeout_ms, ssh_data_fn fn, void *ctx)
{
    if (!s->open) {
        return -1;
    }
    for (int first = 1;; first = 0) {
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(s->fd, &rs);
        struct timeval tv = { .tv_sec = first ? timeout_ms / 1000 : 0, .tv_usec = first ? (timeout_ms % 1000) * 1000 : 0 };
        const int k = select(s->fd + 1, &rs, NULL, NULL, &tv);
        if (k < 0) {
            fail(s, "CONNECTION LOST");
            return -1;
        }
        if (k == 0) {
            return 0;
        }
        const uint8_t *p;
        uint32_t pn;
        if (!recv_msg(s, &p, &pn) || !handle(s, p, pn, fn, ctx)) {
            s->open = false;
            return -1;
        }
    }
}

int ssh_write(ssh_t *s, const void *data, int n)
{
    const uint8_t *d = data;
    int sent = 0;
    while (s->open && sent < n) {
        if (!s->rwin) {
            /* la finestra del server e' chiusa: si aspetta che la riapra */
            if (ssh_poll(s, 200, NULL, NULL) < 0) {
                return -1;
            }
            continue;
        }
        uint32_t k = (uint32_t) (n - sent);
        k = k > s->rwin ? s->rwin : k;
        k = k > s->rmax ? s->rmax : k;
        k = k > TBUF - 64 ? TBUF - 64 : k;
        wr_t w = { s->tb + 5, s->tb + TBUF - 32 };
        w_u8(&w, M_CHANNEL_DATA);
        w_u32(&w, s->rchan);
        w_str(&w, d + sent, k);
        if (w.over || !send_packet(s, w.p - (s->tb + 5))) {
            return -1;
        }
        s->rwin -= k;
        sent += (int) k;
    }
    return sent;
}

int ssh_resize(ssh_t *s, int cols, int rows)
{
    if (!s->open) {
        return -1;
    }
    wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
    w_u8(&w, M_CHANNEL_REQUEST);
    w_u32(&w, s->rchan);
    w_cstr(&w, "window-change");
    w_u8(&w, 0);
    w_u32(&w, (uint32_t) cols);
    w_u32(&w, (uint32_t) rows);
    w_u32(&w, 0);
    w_u32(&w, 0);
    return send_packet(s, w.p - (s->tb + 5)) ? 0 : -1;
}

void ssh_disconnect(ssh_t *s)
{
    if (s->fd >= 0 && s->enc_out && s->tb && s->rb) {
        wr_t w = { s->tb + 5, s->tb + TBUF - 64 };
        w_u8(&w, M_DISCONNECT);
        w_u32(&w, 11);                          /* by application */
        w_cstr(&w, "bye");
        w_cstr(&w, "");
        send_packet(s, w.p - (s->tb + 5));
    }
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    s->open = false;
}

bool ssh_hibernate(ssh_t *s)
{
    if (s->parked) {
        return true;
    }
    /* la connessione e le chiavi restano: il server aspetta, i suoi dati restano nel TCP */
    const bool a = swap_park((void **) &s->rb, RBUF, MALLOC_CAP_8BIT, &s->prb);
    const bool b = swap_park((void **) &s->tb, TBUF, MALLOC_CAP_8BIT, &s->ptb);
    s->parked = true;
    return a && b;
}

bool ssh_wake(ssh_t *s)
{
    if (!s->parked) {
        return true;
    }
    const bool a = swap_unpark((void **) &s->rb, &s->prb);
    const bool b = swap_unpark((void **) &s->tb, &s->ptb);
    s->parked = false;
    return a && b;
}

void ssh_abort(ssh_t *s)
{
    const int fd = s->fd;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
}
