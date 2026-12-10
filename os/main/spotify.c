/*
 * Nucleo - Spotify con le API ufficiali (vedi spotify.h)
 *
 * Un task (core 0, priorita' utility) fa tutte le richieste: rinnovo del token, stato della
 * riproduzione ogni 1,5 s mentre l'app e' aperta, comandi, elenco dei dispositivi, copertina.
 * Le connessioni HTTPS restano aperte fra una richiesta e l'altra (una per host): la stretta di
 * mano TLS si paga una volta sola. Il JSON si legge con cJSON in PSRAM.
 *
 * Con -D NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:PORTA la stessa API la risponde tools/spotsim.py
 * (prove senza un account vero).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_jpeg_dec.h"
#include "cJSON.h"
#include "runloop.h"
#include "net.h"
#include "spotify.h"

static const char *TAG = "spotify";

#ifdef NUCLEO_SPOTIFY_MOCK
#define API_BASE NUCLEO_SPOTIFY_MOCK "/v1"
#define TOKEN_URL NUCLEO_SPOTIFY_MOCK "/api/token"
#else
#define API_BASE "https://api.spotify.com/v1"
#define TOKEN_URL "https://accounts.spotify.com/api/token"
#endif

#define JSON_MAX (256 * 1024)
#define IMAGE_MAX (512 * 1024)
#define POLL_MS 1500

typedef struct {
    int cmd, arg;
} cmd_t;

typedef struct {
    char *buf;
    int len, cap, max;
} body_t;

static struct {
    QueueHandle_t q;
    portMUX_TYPE lock;
    spot_state_t st;
    volatile bool open;
    bool running;                   /* il task c'e': vive solo con l'app aperta */
    bool net_held;
    /* account */
    char client_id[64];
    char refresh[512];
    char access[512];
    int64_t access_until_us;
    bool auth_failed;               /* refresh token rifiutato: si aspetta un nuovo login */
    volatile int retry_after;       /* secondi chiesti da Spotify con l'ultimo 429 */
    int64_t calm_until_us;          /* dopo un 429 non si chiama niente fino a qui */
    int64_t profile_at_us;          /* ultimo tentativo di leggere nome e Premium */
    char user_id[64];               /* id dell'account: serve per "Liked Songs" */
    /* playlist: due copie, si riempie quella non pubblicata */
    spot_playlist_t *pl[2];
    int pl_n[2], pl_pub;
    uint32_t pl_ver;
    volatile bool pl_loading;
    char pl_error[48];
    uint16_t *thumb[SPOT_PLAYLISTS];
    volatile bool thumb_ok[SPOT_PLAYLISTS];
    bool thumb_failed[SPOT_PLAYLISTS];
    volatile int want_lo, want_hi;
    int64_t retry_at_us;            /* dopo un errore di rete si riprova piu' tardi */
    /* copertina: due buffer, si scrive in quello non pubblicato */
    uint16_t *cover[2];
    int cover_pub;
    char cover_url[256];
    char track_uri[64];
    int64_t devices_at_us;
    esp_http_client_handle_t api, acc;
    /* immagini: una connessione per server (i.scdn.co, mosaic.scdn.co, image-cdn-...): passando da uno
       all'altro non si rifa' ogni volta la stretta di mano TLS */
    struct {
        char host[64];
        esp_http_client_handle_t h;
        int64_t used;
    } img[3];
    int64_t thumb_retry_us;         /* dopo un errore di rete le miniature riprovano piu' tardi */
} P = { .lock = portMUX_INITIALIZER_UNLOCKED, .cover_pub = -1, .pl_pub = -1, .want_hi = 8 };

/* cJSON in PSRAM: le risposte di Spotify fanno alberi da decine di KB */
static void *ps_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

/* ---------------------------------------------------------------- HTTP */

static esp_err_t on_http(esp_http_client_event_t *e)
{
    body_t *b = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && e->header_value &&
        !strcasecmp(e->header_key, "Retry-After")) {
        P.retry_after = atoi(e->header_value);
    }
    if (e->event_id == HTTP_EVENT_ON_DATA && b && e->data_len > 0) {
        if (b->len + e->data_len + 1 > b->cap) {
            int cap = b->cap ? b->cap * 2 : 8192;
            while (cap < b->len + e->data_len + 1) {
                cap *= 2;
            }
            if (cap > b->max + 1) {
                cap = b->max + 1;
            }
            if (b->len + e->data_len + 1 > cap) {
                return ESP_FAIL;
            }
            char *nb = heap_caps_realloc(b->buf, cap, MALLOC_CAP_SPIRAM);
            if (!nb) {
                return ESP_FAIL;
            }
            b->buf = nb;
            b->cap = cap;
        }
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
        b->buf[b->len] = 0;
    }
    return ESP_OK;
}

static esp_http_client_handle_t make_client(const char *url)
{
    esp_http_client_config_t c = {
        .url = url,
        .event_handler = on_http,
        .timeout_ms = 10000,
        .keep_alive_enable = true,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
#ifndef NUCLEO_SPOTIFY_MOCK
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    return esp_http_client_init(&c);
}

/* una richiesta sulla connessione dell'host; torna lo stato HTTP (0 se la rete non risponde) */
static int request(esp_http_client_handle_t *hc, const char *url, esp_http_client_method_t m, const char *ctype,
                   const char *body, bool auth, body_t *out)
{
    /* due tentativi: la connessione tenuta aperta puo' averla chiusa il server nel frattempo */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!*hc) {
            *hc = make_client(url);
            if (!*hc) {
                return 0;
            }
        }
        esp_http_client_handle_t c = *hc;
        esp_http_client_set_url(c, url);
        esp_http_client_set_method(c, m);
        esp_http_client_set_user_data(c, out);
        if (auth) {
            char h[540];
            snprintf(h, sizeof(h), "Bearer %s", P.access);
            esp_http_client_set_header(c, "Authorization", h);
        } else {
            esp_http_client_delete_header(c, "Authorization");
        }
        if (ctype) {
            esp_http_client_set_header(c, "Content-Type", ctype);
        } else {
            esp_http_client_delete_header(c, "Content-Type");
        }
        /* PUT e POST senza corpo vogliono comunque Content-Length: 0 */
        esp_http_client_set_post_field(c, body ? body : "", body ? (int) strlen(body) : 0);
        if (out) {
            out->len = 0;
        }
        if (esp_http_client_perform(c) == ESP_OK) {
            return esp_http_client_get_status_code(c);
        }
        esp_http_client_cleanup(c);
        *hc = NULL;
    }
    return 0;
}

static void body_free(body_t *b)
{
    heap_caps_free(b->buf);
    memset(b, 0, sizeof(*b));
}

static void url_encode(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *) in; *p && o + 4 < n; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-_.~", *p)) {
            out[o++] = (char) *p;
        } else {
            o += snprintf(out + o, n - o, "%%%02X", *p);
        }
    }
    out[o] = 0;
}

/* ---------------------------------------------------------------- stato */

static void set_status(spot_status_t s, const char *err)
{
    portENTER_CRITICAL(&P.lock);
    P.st.status = s;
    snprintf(P.st.error, sizeof(P.st.error), "%s", err ? err : "");
    portEXIT_CRITICAL(&P.lock);
}

static void copy_str(char *dst, size_t n, const cJSON *o)
{
    snprintf(dst, n, "%s", cJSON_IsString(o) && o->valuestring ? o->valuestring : "");
}

/* ---------------------------------------------------------------- token */

static bool refresh_token(void)
{
    char enc[600], body[800];
    url_encode(P.refresh, enc, sizeof(enc));
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s&client_id=%s", enc, P.client_id);
    body_t b = { .max = JSON_MAX };
    const int code = request(&P.acc, TOKEN_URL, HTTP_METHOD_POST, "application/x-www-form-urlencoded", body, false, &b);
    bool ok = false;
    if (code == 200 && b.buf) {
        cJSON *j = cJSON_Parse(b.buf);
        const cJSON *at = cJSON_GetObjectItem(j, "access_token");
        const cJSON *ex = cJSON_GetObjectItem(j, "expires_in");
        const cJSON *rt = cJSON_GetObjectItem(j, "refresh_token");
        if (cJSON_IsString(at)) {
            snprintf(P.access, sizeof(P.access), "%s", at->valuestring);
            const int secs = cJSON_IsNumber(ex) ? ex->valueint : 3600;
            P.access_until_us = esp_timer_get_time() + (int64_t) (secs - 60) * 1000000;
            ok = true;
        }
        /* Spotify a volte ruota il refresh token: quello nuovo va salvato */
        if (cJSON_IsString(rt) && strcmp(rt->valuestring, P.refresh)) {
            snprintf(P.refresh, sizeof(P.refresh), "%s", rt->valuestring);
            cfg_put("sp_refresh", P.refresh);
        }
        cJSON_Delete(j);
    } else if (code == 400 || code == 401) {
        /* token revocato o scaduto (Spotify chiede un nuovo login ogni tanto): non si insiste */
        P.auth_failed = true;
        set_status(SPOT_ERROR, "LOG IN AGAIN FROM SYNC");
    } else {
        P.retry_at_us = esp_timer_get_time() + 10 * 1000000LL;
        set_status(SPOT_OFFLINE, code ? "SPOTIFY UNAVAILABLE" : "NO INTERNET");
    }
    ESP_LOGI(TAG, "rinnovo del token: HTTP %d %s", code, ok ? "ok" : "");
    body_free(&b);
    return ok;
}

static bool ensure_token(void)
{
    if (P.access[0] && esp_timer_get_time() < P.access_until_us) {
        return true;
    }
    if (P.auth_failed || esp_timer_get_time() < P.retry_at_us) {
        return false;
    }
    return refresh_token();
}

/* richiesta all'API con il token; un 401 rinnova il token e riprova */
static int api(esp_http_client_method_t m, const char *path, const char *json, body_t *out)
{
    if (!ensure_token()) {
        return -1;
    }
    if (esp_timer_get_time() < P.calm_until_us) {
        return 429;                     /* Spotify ha chiesto di aspettare: non si insiste */
    }
    char url[256];
    snprintf(url, sizeof(url), "%s%s", API_BASE, path);
    P.retry_after = 0;
    int code = request(&P.api, url, m, json ? "application/json" : NULL, json, true, out);
    if (code == 401 && !P.auth_failed && refresh_token()) {
        if (out) {
            out->len = 0;
        }
        code = request(&P.api, url, m, json ? "application/json" : NULL, json, true, out);
    }
    if (code == 429) {
        /* troppe richieste: si aspetta quanto chiede Spotify (almeno 5 s, al massimo 5 minuti) */
        const int wait = P.retry_after < 5 ? 5 : (P.retry_after > 300 ? 300 : P.retry_after);
        P.calm_until_us = esp_timer_get_time() + (int64_t) wait * 1000000;
        ESP_LOGW(TAG, "Spotify chiede di aspettare %d s (HTTP 429)", wait);
    }
    return code;
}

/* nome e Premium, se il login dalla webapp e' arrivato senza (Spotify non li aveva dati subito) */
static void fetch_profile(void)
{
    P.profile_at_us = esp_timer_get_time();
    body_t b = { .max = JSON_MAX };
    if (api(HTTP_METHOD_GET, "/me", NULL, &b) == 200 && b.buf) {
        cJSON *j = cJSON_Parse(b.buf);
        const cJSON *dn = cJSON_GetObjectItem(j, "display_name"), *id = cJSON_GetObjectItem(j, "id");
        const cJSON *pr = cJSON_GetObjectItem(j, "product");
        char user[48] = "", product[16] = "";
        copy_str(user, sizeof(user), cJSON_IsString(dn) && dn->valuestring[0] ? dn : id);
        copy_str(product, sizeof(product), pr);
        copy_str(P.user_id, sizeof(P.user_id), id);
        cJSON_Delete(j);
        if (user[0]) {
            cfg_put("sp_user", user);
            cfg_put("sp_product", product);
            portENTER_CRITICAL(&P.lock);
            snprintf(P.st.user, sizeof(P.st.user), "%s", user);
            P.st.premium = !strcmp(product, "premium");
            portEXIT_CRITICAL(&P.lock);
            ESP_LOGI(TAG, "account: %s (%s)", user, product);
        }
    }
    body_free(&b);
}

/* ---------------------------------------------------------------- immagini */

static esp_http_client_handle_t *img_client(const char *url)
{
    char host[64] = "";
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    const char *e = strchr(h, '/');
    snprintf(host, sizeof(host), "%.*s", (int) (e ? e - h : (int) strlen(h)) > 63 ? 63 : (int) (e ? e - h : (int) strlen(h)), h);
    int pick = 0;
    for (int i = 0; i < 3; i++) {
        if (!strcmp(P.img[i].host, host)) {
            pick = i;
            goto found;
        }
        if (P.img[i].used < P.img[pick].used) {
            pick = i;
        }
    }
    /* il server meno usato di recente lascia il posto a questo */
    if (P.img[pick].h) {
        esp_http_client_cleanup(P.img[pick].h);
        P.img[pick].h = NULL;
    }
    snprintf(P.img[pick].host, sizeof(P.img[pick].host), "%s", host);
found:
    P.img[pick].used = esp_timer_get_time();
    return &P.img[pick].h;
}

/* JPEG -> quadrato centrale side x side (media dei pixel che cadono in ognuno), RGB565 del pannello */
static bool decode_square(const uint8_t *jpg, int len, uint16_t *dst, int side)
{
    jpeg_dec_config_t jc = DEFAULT_JPEG_DEC_CONFIG();
    jc.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    jpeg_dec_handle_t jd = NULL;
    jpeg_dec_io_t io = { .inbuf = (uint8_t *) jpg, .inbuf_len = len };
    jpeg_dec_header_info_t hi;
    uint16_t *px = NULL;
    bool ok = false;
    if (jpeg_dec_open(&jc, &jd) == JPEG_ERR_OK && jpeg_dec_parse_header(jd, &io, &hi) == JPEG_ERR_OK &&
        hi.width >= 8 && hi.height >= 8 && hi.width <= 1024 && hi.height <= 1024) {
        const int w = hi.width, h = hi.height;
        px = heap_caps_aligned_alloc(16, (size_t) ((w + 15) & ~15) * ((h + 15) & ~15) * 2, MALLOC_CAP_SPIRAM);
        io.outbuf = (uint8_t *) px;
        if (px && jpeg_dec_process(jd, &io) == JPEG_ERR_OK) {
            const int sq = w < h ? w : h, ox = (w - sq) / 2, oy = (h - sq) / 2;
            for (int y = 0; y < side; y++) {
                const int y0 = oy + y * sq / side;
                int y1 = oy + (y + 1) * sq / side;
                y1 = y1 > y0 ? y1 : y0 + 1;
                for (int x = 0; x < side; x++) {
                    const int x0 = ox + x * sq / side;
                    int x1 = ox + (x + 1) * sq / side;
                    x1 = x1 > x0 ? x1 : x0 + 1;
                    uint32_t r = 0, g = 0, b = 0, n = 0;
                    for (int yy = y0; yy < y1; yy++) {
                        for (int xx = x0; xx < x1; xx++) {
                            const uint16_t c = __builtin_bswap16(px[yy * w + xx]);
                            r += c >> 11;
                            g += (c >> 5) & 63;
                            b += c & 31;
                            n++;
                        }
                    }
                    n = n ? n : 1;
                    dst[y * side + x] = __builtin_bswap16((uint16_t) ((r / n) << 11 | (g / n) << 5 | (b / n)));
                }
            }
            ok = true;
        }
    }
    if (jd) {
        jpeg_dec_close(jd);
    }
    heap_caps_free(px);
    return ok;
}

static void load_cover(const char *url)
{
    body_t b = { .max = IMAGE_MAX };
    const int code = request(img_client(url), url, HTTP_METHOD_GET, NULL, NULL, false, &b);
    const int k = P.cover_pub == 0 ? 1 : 0;
    if (!P.cover[k]) {
        P.cover[k] = heap_caps_malloc(SPOT_COVER * SPOT_COVER * 2, MALLOC_CAP_SPIRAM);
    }
    /* nel buffer non pubblicato, poi si pubblica */
    if (code == 200 && b.len > 0 && P.cover[k] && decode_square((uint8_t *) b.buf, b.len, P.cover[k], SPOT_COVER)) {
        portENTER_CRITICAL(&P.lock);
        P.cover_pub = k;
        P.st.cover = P.cover[k];
        P.st.cover_ver++;
        portEXIT_CRITICAL(&P.lock);
    }
    body_free(&b);
}

/* una miniatura per volta: prima le righe visibili, poi le altre; false se non c'e' niente da fare */
static bool load_one_thumb(void)
{
    const int pub = P.pl_pub;
    if (pub < 0 || esp_timer_get_time() < P.thumb_retry_us) {
        return false;
    }
    const int n = P.pl_n[pub];
    const int lo = P.want_lo < 0 ? 0 : P.want_lo, hi = P.want_hi >= n ? n - 1 : P.want_hi;
    int pick = -1;
    for (int pass = 0; pass < 2 && pick < 0; pass++) {
        const int a = pass ? 0 : lo, z = pass ? n - 1 : hi;
        for (int i = a; i <= z && pick < 0; i++) {
            if (!P.thumb_ok[i] && !P.thumb_failed[i] && P.pl[pub][i].image[0]) {
                pick = i;
            }
        }
    }
    if (pick < 0) {
        return false;
    }
    if (!P.thumb[pick]) {
        P.thumb[pick] = heap_caps_malloc(SPOT_THUMB * SPOT_THUMB * 2, MALLOC_CAP_SPIRAM);
    }
    const char *url = P.pl[pub][pick].image;
    body_t b = { .max = IMAGE_MAX };
    const int64_t t0 = esp_timer_get_time();
    const int code = request(img_client(url), url, HTTP_METHOD_GET, NULL, NULL, false, &b);
    const bool ok = code == 200 && b.len > 0 && P.thumb[pick] &&
                    decode_square((uint8_t *) b.buf, b.len, P.thumb[pick], SPOT_THUMB);
    if (!ok) {
        ESP_LOGW(TAG, "miniatura %d: HTTP %d, %d byte, %s", pick, code, b.len, code == 200 ? "JPEG non decodificato" : url);
    } else {
        ESP_LOGD(TAG, "miniatura %d: %d byte in %d ms", pick, b.len, (int) ((esp_timer_get_time() - t0) / 1000));
    }
    body_free(&b);
    if (code == 0 || code >= 500 || code == 429) {
        /* rete o server: si riprova fra qualche secondo, non si rinuncia */
        P.thumb_retry_us = esp_timer_get_time() + 5 * 1000000LL;
        return false;
    }
    if (pub == P.pl_pub) {
        P.thumb_ok[pick] = ok;
        P.thumb_failed[pick] = !ok;
        portENTER_CRITICAL(&P.lock);
        P.pl_ver++;
        portEXIT_CRITICAL(&P.lock);
    }
    return true;
}

/* ---------------------------------------------------------------- richieste */

static void parse_device(spot_device_t *d, const cJSON *o)
{
    copy_str(d->id, sizeof(d->id), cJSON_GetObjectItem(o, "id"));
    copy_str(d->name, sizeof(d->name), cJSON_GetObjectItem(o, "name"));
    copy_str(d->type, sizeof(d->type), cJSON_GetObjectItem(o, "type"));
    d->active = cJSON_IsTrue(cJSON_GetObjectItem(o, "is_active"));
    const cJSON *v = cJSON_GetObjectItem(o, "volume_percent");
    const bool can = !cJSON_IsFalse(cJSON_GetObjectItem(o, "supports_volume"));
    d->volume = cJSON_IsNumber(v) && can ? v->valueint : -1;
}

static void poll_devices(void)
{
    body_t b = { .max = JSON_MAX };
    const int code = api(HTTP_METHOD_GET, "/me/player/devices", NULL, &b);
    if (code == 200 && b.buf) {
        cJSON *j = cJSON_Parse(b.buf);
        const cJSON *arr = cJSON_GetObjectItem(j, "devices");
        spot_device_t dev[SPOT_DEVICES];
        int n = 0;
        const cJSON *o;
        cJSON_ArrayForEach(o, arr) {
            if (n < SPOT_DEVICES && !cJSON_IsTrue(cJSON_GetObjectItem(o, "is_restricted"))) {
                parse_device(&dev[n++], o);
            }
        }
        portENTER_CRITICAL(&P.lock);
        memcpy(P.st.dev, dev, sizeof(dev));
        P.st.ndev = n;
        portEXIT_CRITICAL(&P.lock);
        cJSON_Delete(j);
    }
    P.devices_at_us = esp_timer_get_time();
    body_free(&b);
}

static void poll_player(void)
{
    body_t b = { .max = JSON_MAX };
    const int code = api(HTTP_METHOD_GET, "/me/player?additional_types=episode", NULL, &b);
    if (code < 0) {
        body_free(&b);
        return;
    }
    if (code == 204 || (code == 200 && !b.len)) {
        /* niente in riproduzione su nessun dispositivo */
        portENTER_CRITICAL(&P.lock);
        P.st.status = SPOT_IDLE;
        P.st.playing = false;
        P.st.title[0] = P.st.artist[0] = P.st.device[0] = 0;
        P.st.error[0] = 0;
        portEXIT_CRITICAL(&P.lock);
        body_free(&b);
        return;
    }
    if (code == 429) {
        /* lo stato resta quello di prima: si riprende appena Spotify lo consente */
        body_free(&b);
        return;
    }
    if (code != 200 || !b.buf) {
        set_status(code ? SPOT_ERROR : SPOT_OFFLINE, code ? "SPOTIFY ERROR" : "NO INTERNET");
        ESP_LOGW(TAG, "stato: HTTP %d", code);
        body_free(&b);
        return;
    }
    cJSON *j = cJSON_Parse(b.buf);
    if (!j) {
        body_free(&b);
        return;
    }
    spot_state_t n;
    portENTER_CRITICAL(&P.lock);
    n = P.st;
    portEXIT_CRITICAL(&P.lock);
    n.status = SPOT_ACTIVE;
    n.error[0] = 0;
    n.playing = cJSON_IsTrue(cJSON_GetObjectItem(j, "is_playing"));
    const cJSON *pr = cJSON_GetObjectItem(j, "progress_ms");
    n.progress_ms = cJSON_IsNumber(pr) ? (uint32_t) pr->valuedouble : 0;
    n.sampled_us = esp_timer_get_time();
    n.shuffle = cJSON_IsTrue(cJSON_GetObjectItem(j, "shuffle_state"));
    const cJSON *rp = cJSON_GetObjectItem(j, "repeat_state");
    n.repeat = cJSON_IsString(rp) ? (!strcmp(rp->valuestring, "context") ? 1 : !strcmp(rp->valuestring, "track") ? 2 : 0) : 0;
    const cJSON *cx = cJSON_GetObjectItem(j, "context");
    copy_str(n.context_uri, sizeof(n.context_uri), cJSON_IsObject(cx) ? cJSON_GetObjectItem(cx, "uri") : NULL);
    const cJSON *dv = cJSON_GetObjectItem(j, "device");
    spot_device_t d = { 0 };
    if (dv) {
        parse_device(&d, dv);
    }
    snprintf(n.device, sizeof(n.device), "%s", d.name);
    snprintf(n.device_type, sizeof(n.device_type), "%s", d.type);
    n.volume = d.volume;
    const cJSON *it = cJSON_GetObjectItem(j, "item");
    char cover[256] = "", uri[64] = "";
    if (cJSON_IsObject(it)) {
        copy_str(n.title, sizeof(n.title), cJSON_GetObjectItem(it, "name"));
        copy_str(uri, sizeof(uri), cJSON_GetObjectItem(it, "uri"));
        const cJSON *du = cJSON_GetObjectItem(it, "duration_ms");
        n.duration_ms = cJSON_IsNumber(du) ? (uint32_t) du->valuedouble : 0;
        /* artisti separati da virgola (per gli episodi: il podcast) */
        n.artist[0] = 0;
        const cJSON *ar = cJSON_GetObjectItem(it, "artists");
        const cJSON *a;
        cJSON_ArrayForEach(a, ar) {
            const cJSON *nm = cJSON_GetObjectItem(a, "name");
            if (cJSON_IsString(nm)) {
                const size_t l = strlen(n.artist);
                snprintf(n.artist + l, sizeof(n.artist) - l, "%s%s", l ? ", " : "", nm->valuestring);
            }
        }
        const cJSON *al = cJSON_GetObjectItem(it, "album");
        const cJSON *show = cJSON_GetObjectItem(it, "show");
        if (!n.artist[0] && show) {
            copy_str(n.artist, sizeof(n.artist), cJSON_GetObjectItem(show, "name"));
        }
        copy_str(n.album, sizeof(n.album), cJSON_GetObjectItem(al ? al : show, "name"));
        /* copertina: l'immagine piu' piccola che sia almeno grande quanto la copertina sullo schermo */
        const cJSON *imgs = cJSON_GetObjectItem(al ? al : (show ? show : it), "images");
        int best = 1 << 30;
        cJSON_ArrayForEach(a, imgs) {
            const cJSON *w = cJSON_GetObjectItem(a, "width"), *u = cJSON_GetObjectItem(a, "url");
            const int wi = cJSON_IsNumber(w) ? w->valueint : 300;
            if (cJSON_IsString(u) && wi >= SPOT_COVER && wi < best) {
                best = wi;
                snprintf(cover, sizeof(cover), "%s", u->valuestring);
            }
        }
    } else {
        n.title[0] = n.artist[0] = n.album[0] = 0;
        n.duration_ms = 0;
    }
    cJSON_Delete(j);
    body_free(&b);
    portENTER_CRITICAL(&P.lock);
    n.cover = P.st.cover;
    n.cover_ver = P.st.cover_ver;
    memcpy(n.dev, P.st.dev, sizeof(n.dev));
    n.ndev = P.st.ndev;
    P.st = n;
    portEXIT_CRITICAL(&P.lock);
    if (strcmp(uri, P.track_uri)) {
        snprintf(P.track_uri, sizeof(P.track_uri), "%s", uri);
    }
    if (cover[0] && strcmp(cover, P.cover_url)) {
        snprintf(P.cover_url, sizeof(P.cover_url), "%s", cover);
        load_cover(cover);
    } else if (!cover[0] && P.cover_url[0]) {
        P.cover_url[0] = 0;
        portENTER_CRITICAL(&P.lock);
        P.st.cover = NULL;
        P.st.cover_ver++;
        portEXIT_CRITICAL(&P.lock);
    }
}

/* immagine piu' piccola che sia almeno grande quanto la miniatura */
static void pick_image(const cJSON *imgs, int min, char *out, size_t n)
{
    int best = 1 << 30;
    const cJSON *a;
    out[0] = 0;
    cJSON_ArrayForEach(a, imgs) {
        const cJSON *w = cJSON_GetObjectItem(a, "width"), *u = cJSON_GetObjectItem(a, "url");
        const int wi = cJSON_IsNumber(w) ? w->valueint : 640;      /* le copertine a mosaico non dicono la misura */
        if (cJSON_IsString(u) && wi >= min && wi < best) {
            best = wi;
            snprintf(out, n, "%s", u->valuestring);
        }
    }
}

static void fetch_playlists(void)
{
    P.pl_loading = true;
    if (!P.user_id[0]) {
        fetch_profile();
    }
    const int k = P.pl_pub == 0 ? 1 : 0;
    if (!P.pl[k]) {
        P.pl[k] = heap_caps_calloc(SPOT_PLAYLISTS, sizeof(spot_playlist_t), MALLOC_CAP_SPIRAM);
    }
    spot_playlist_t *L = P.pl[k];
    int n = 0;
    char err[48] = "";
    /* prima voce: i brani salvati (il loro contesto e' spotify:user:<id>:collection) */
    body_t b = { .max = JSON_MAX };
    int code = L ? api(HTTP_METHOD_GET, "/me/tracks?limit=1", NULL, &b) : 0;
    if (code == 200 && b.buf && P.user_id[0]) {
        cJSON *j = cJSON_Parse(b.buf);
        const cJSON *tot = cJSON_GetObjectItem(j, "total");
        memset(&L[n], 0, sizeof(L[n]));
        snprintf(L[n].name, sizeof(L[n].name), "Liked Songs");
        snprintf(L[n].owner, sizeof(L[n].owner), "%.31s", P.st.user);
        snprintf(L[n].uri, sizeof(L[n].uri), "spotify:user:%.46s:collection", P.user_id);
        L[n].tracks = cJSON_IsNumber(tot) ? tot->valueint : 0;
        n++;
        cJSON_Delete(j);
    }
    body_free(&b);
    b = (body_t) { .max = JSON_MAX };
    code = L ? api(HTTP_METHOD_GET, "/me/playlists?limit=49", NULL, &b) : 0;
    if (code == 200 && b.buf) {
        cJSON *j = cJSON_Parse(b.buf);
        const cJSON *it;
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(j, "items")) {
            if (n >= SPOT_PLAYLISTS || !cJSON_IsObject(it)) {
                continue;
            }
            spot_playlist_t *pl = &L[n];
            memset(pl, 0, sizeof(*pl));
            copy_str(pl->name, sizeof(pl->name), cJSON_GetObjectItem(it, "name"));
            copy_str(pl->uri, sizeof(pl->uri), cJSON_GetObjectItem(it, "uri"));
            const cJSON *ow = cJSON_GetObjectItem(it, "owner");
            copy_str(pl->owner, sizeof(pl->owner), ow ? cJSON_GetObjectItem(ow, "display_name") : NULL);
            /* il numero dei brani: "tracks" (o "items" nelle risposte piu' recenti) con "total" */
            const cJSON *tr = cJSON_GetObjectItem(it, "tracks");
            if (!cJSON_IsObject(tr)) {
                tr = cJSON_GetObjectItem(it, "items");
            }
            const cJSON *tot = cJSON_IsObject(tr) ? cJSON_GetObjectItem(tr, "total") : NULL;
            pl->tracks = cJSON_IsNumber(tot) ? tot->valueint : -1;
            pick_image(cJSON_GetObjectItem(it, "images"), SPOT_THUMB, pl->image, sizeof(pl->image));
            if (pl->uri[0]) {
                n++;
            }
        }
        cJSON_Delete(j);
    } else if (code == 401 || code == 403) {
        snprintf(err, sizeof(err), "LOG IN AGAIN TO ALLOW PLAYLISTS");
    } else if (code == 429) {
        snprintf(err, sizeof(err), "SPOTIFY IS BUSY, TRY AGAIN SOON");
    } else if (code != 200) {
        snprintf(err, sizeof(err), code ? "COULD NOT READ PLAYLISTS" : "NO INTERNET");
    }
    body_free(&b);
    ESP_LOGI(TAG, "playlist: %d (HTTP %d)", n, code);
    /* si pubblica la copia nuova; restano le miniature delle playlist con la stessa immagine allo stesso posto */
    const int old = P.pl_pub;
    for (int i = 0; i < SPOT_PLAYLISTS; i++) {
        const bool same = L && old >= 0 && i < n && i < P.pl_n[old] && !strcmp(L[i].image, P.pl[old][i].image);
        if (!same) {
            P.thumb_ok[i] = false;
            P.thumb_failed[i] = false;
        }
    }
    portENTER_CRITICAL(&P.lock);
    if (L && (n || !err[0])) {
        P.pl_n[k] = n;
        P.pl_pub = k;
    }
    snprintf(P.pl_error, sizeof(P.pl_error), "%s", err);
    P.pl_ver++;
    portEXIT_CRITICAL(&P.lock);
    P.pl_loading = false;
}

/* avvia una playlist sul dispositivo attivo, o sul primo disponibile se non ce n'e' uno */
static int play_context(int i, const spot_state_t *s)
{
    const int pub = P.pl_pub;
    if (pub < 0 || i < 0 || i >= P.pl_n[pub]) {
        return 0;
    }
    char json[160], path[120];
    snprintf(json, sizeof(json), "{\"context_uri\":\"%s\"}", P.pl[pub][i].uri);
    int code = api(HTTP_METHOD_PUT, "/me/player/play", json, NULL);
    if (code == 404 && s->ndev > 0) {
        int d = 0;
        for (int k = 0; k < s->ndev; k++) {
            if (!strcmp(s->dev[k].type, "Computer") || !strcmp(s->dev[k].type, "Smartphone")) {
                d = k;
                break;
            }
        }
        snprintf(path, sizeof(path), "/me/player/play?device_id=%s", s->dev[d].id);
        code = api(HTTP_METHOD_PUT, path, json, NULL);
    }
    return code;
}

static void do_cmd(const cmd_t *c)
{
    char path[200], json[160];
    spot_state_t s;
    portENTER_CRITICAL(&P.lock);
    s = P.st;
    portEXIT_CRITICAL(&P.lock);
    int code = 0;
    switch (c->cmd) {
    case SPOT_PLAY:
        code = api(HTTP_METHOD_PUT, "/me/player/play", NULL, NULL);
        break;
    case SPOT_PAUSE:
        code = api(HTTP_METHOD_PUT, "/me/player/pause", NULL, NULL);
        break;
    case SPOT_NEXT:
        code = api(HTTP_METHOD_POST, "/me/player/next", NULL, NULL);
        break;
    case SPOT_PREV:
        code = api(HTTP_METHOD_POST, "/me/player/previous", NULL, NULL);
        break;
    case SPOT_SEEK:
        snprintf(path, sizeof(path), "/me/player/seek?position_ms=%d", c->arg);
        code = api(HTTP_METHOD_PUT, path, NULL, NULL);
        break;
    case SPOT_VOLUME:
        snprintf(path, sizeof(path), "/me/player/volume?volume_percent=%d", c->arg < 0 ? 0 : (c->arg > 100 ? 100 : c->arg));
        code = api(HTTP_METHOD_PUT, path, NULL, NULL);
        break;
    case SPOT_SHUFFLE:
        snprintf(path, sizeof(path), "/me/player/shuffle?state=%s", c->arg ? "true" : "false");
        code = api(HTTP_METHOD_PUT, path, NULL, NULL);
        break;
    case SPOT_REPEAT:
        snprintf(path, sizeof(path), "/me/player/repeat?state=%s", c->arg == 1 ? "context" : c->arg == 2 ? "track" : "off");
        code = api(HTTP_METHOD_PUT, path, NULL, NULL);
        break;
    case SPOT_TRANSFER:
        if (c->arg >= 0 && c->arg < s.ndev) {
            /* l'ascolto passa a un altro dispositivo e continua da li' */
            snprintf(json, sizeof(json), "{\"device_ids\":[\"%s\"],\"play\":true}", s.dev[c->arg].id);
            code = api(HTTP_METHOD_PUT, "/me/player", json, NULL);
        }
        break;
    case SPOT_DEVICES_REFRESH:
        poll_devices();
        return;
    case SPOT_PLAYLISTS_REFRESH:
        fetch_playlists();
        return;
    case SPOT_PLAY_CONTEXT:
        if (!s.ndev) {
            poll_devices();
            portENTER_CRITICAL(&P.lock);
            s = P.st;
            portEXIT_CRITICAL(&P.lock);
        }
        code = play_context(c->arg, &s);
        break;
    }
    /* un 403 sul volume vuol dire solo che quel dispositivo non lo lascia regolare (i telefoni) */
    if (code == 403 && c->cmd != SPOT_VOLUME) {
        set_status(SPOT_ERROR, s.premium ? "SPOTIFY REFUSED THE COMMAND" : "SPOTIFY PREMIUM NEEDED");
    } else if (code == 404) {
        set_status(SPOT_IDLE, "NO ACTIVE DEVICE");
    }
    ESP_LOGI(TAG, "comando %d: HTTP %d", c->cmd, code);
}

/* comandi in coda: del volume conta solo l'ultimo (il cursore ne manda tanti mentre si trascina) */
static void run_cmds(cmd_t first)
{
    cmd_t c = first, next;
    for (;;) {
        bool more = xQueueReceive(P.q, &next, 0) == pdTRUE;
        if (c.cmd == SPOT_VOLUME && more && next.cmd == SPOT_VOLUME) {
            c = next;
            continue;
        }
        do_cmd(&c);
        if (!more) {
            break;
        }
        c = next;
    }
}

/* app chiusa: si lasciano le connessioni tenute aperte. Socket e buffer (memoria interna) servono
   ad altri, per esempio al server della pagina Sync, e con la rete spenta non porterebbero a nulla */
static void drop_clients(void)
{
    esp_http_client_handle_t *all[] = { &P.api, &P.acc, &P.img[0].h, &P.img[1].h, &P.img[2].h };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (*all[i]) {
            esp_http_client_cleanup(*all[i]);
            *all[i] = NULL;
        }
    }
    for (int i = 0; i < 3; i++) {
        P.img[i].host[0] = 0;
    }
}

static void spot_task(void *arg)
{
    (void) arg;
    cJSON_Hooks hooks = { .malloc_fn = ps_malloc, .free_fn = heap_caps_free };
    cJSON_InitHooks(&hooks);
    int64_t next_poll = 0;
    for (;;) {
        cmd_t c;
        /* fra un giro e l'altro dello stato si caricano le miniature, una per volta */
        int64_t wait_us = next_poll - esp_timer_get_time();
        wait_us = wait_us < 0 ? 0 : wait_us;
        const bool got = xQueueReceive(P.q, &c, P.open ? pdMS_TO_TICKS(wait_us / 1000) : portMAX_DELAY) == pdTRUE;
        if (!P.open) {
            /* app chiusa: via le connessioni e il task stesso, la pila torna alla memoria interna */
            drop_clients();
            bool quit = false;
            portENTER_CRITICAL(&P.lock);
            if (!P.open) {
                P.running = false;
                quit = true;
            }
            portEXIT_CRITICAL(&P.lock);
            if (quit) {
                vTaskDelete(NULL);
            }
            continue;
        }
        if (!P.refresh[0] || !P.client_id[0]) {
            set_status(SPOT_LOGGED_OUT, NULL);
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;
        }
        if (P.auth_failed) {
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;                   /* resta il messaggio: nuovo login dalla webapp */
        }
        if (!net_online()) {
            net_info_t ni;
            net_info(&ni);
            set_status(ni.mode == NET_AP ? SPOT_OFFLINE : SPOT_CONNECTING,
                       ni.mode == NET_AP ? "NEEDS HOME WI-FI" : (ni.mode == NET_FAILED ? "NO NETWORK" : NULL));
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;
        }
        if (got) {
            run_cmds(c);
            /* Spotify aggiorna lo stato con un attimo di ritardo dopo un comando */
            next_poll = esp_timer_get_time() + 350 * 1000LL;
            continue;
        }
        if (esp_timer_get_time() >= next_poll) {
            poll_player();
            if (esp_timer_get_time() - P.devices_at_us > 10 * 1000000LL) {
                poll_devices();
            }
            if (!P.st.user[0] && esp_timer_get_time() - P.profile_at_us > 60 * 1000000LL) {
                fetch_profile();
            }
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
        }
        /* le miniature una dopo l'altra fino al prossimo giro dello stato (i comandi le interrompono) */
        while (esp_timer_get_time() < next_poll && uxQueueMessagesWaiting(P.q) == 0 && load_one_thumb()) {
        }
    }
}

/* ---------------------------------------------------------------- API */

static void load_account(void)
{
    cfg_get("sp_client", P.client_id, sizeof(P.client_id));
    cfg_get("sp_refresh", P.refresh, sizeof(P.refresh));
#if defined(NUCLEO_SPOTIFY_MOCK) && defined(NUCLEO_DEMO)
    /* giro dimostrativo: un account del simulatore (tools/spotsim.py), senza passare dalla webapp */
    if (!P.refresh[0]) {
        snprintf(P.client_id, sizeof(P.client_id), "sim-client");
        snprintf(P.refresh, sizeof(P.refresh), "sim-refresh");
    }
#endif
    char product[16];
    cfg_get("sp_user", P.st.user, sizeof(P.st.user));
    cfg_get("sp_product", product, sizeof(product));
    P.st.premium = !strcmp(product, "premium");
}

void spot_open(void)
{
    if (!P.q) {
        P.q = xQueueCreate(8, sizeof(cmd_t));
        load_account();
    }
    portENTER_CRITICAL(&P.lock);
    P.open = true;
    const bool start = !P.running;
    P.running = true;
    portEXIT_CRITICAL(&P.lock);
    if (start) {
        xQueueReset(P.q);               /* comandi rimasti da prima della chiusura: non valgono piu' */
        xTaskCreatePinnedToCore(spot_task, "spotify", 8192, NULL, RL_PRIO_UTILITY, NULL, 0);
    }
    if (!P.net_held) {
        net_acquire();
        P.net_held = true;
    }
    set_status(P.refresh[0] ? SPOT_CONNECTING : SPOT_LOGGED_OUT, NULL);
    P.devices_at_us = 0;
    spot_cmd(SPOT_DEVICES_REFRESH, 0);
}

void spot_close(void)
{
    P.open = false;
    if (P.net_held) {
        net_release();
        P.net_held = false;
    }
    if (P.q) {
        spot_cmd(SPOT_DEVICES_REFRESH, 0);      /* sveglia il task: con l'app chiusa lascia le connessioni */
    }
}

void spot_state(spot_state_t *out)
{
    portENTER_CRITICAL(&P.lock);
    *out = P.st;
    portEXIT_CRITICAL(&P.lock);
}

void spot_cmd(int cmd, int arg)
{
    if (P.q) {
        const cmd_t c = { cmd, arg };
        xQueueSend(P.q, &c, 0);
    }
}

void spot_playlists(spot_playlists_t *out)
{
    portENTER_CRITICAL(&P.lock);
    out->list = P.pl_pub >= 0 ? P.pl[P.pl_pub] : NULL;
    out->n = P.pl_pub >= 0 ? P.pl_n[P.pl_pub] : 0;
    out->ver = P.pl_ver;
    out->loading = P.pl_loading;
    snprintf(out->error, sizeof(out->error), "%s", P.pl_error);
    portEXIT_CRITICAL(&P.lock);
}

const uint16_t *spot_thumb(int i)
{
    return i >= 0 && i < SPOT_PLAYLISTS && P.thumb_ok[i] ? P.thumb[i] : NULL;
}

void spot_cover_visible(bool on)
{
    (void) on;                      /* con la PSRAM la copertina resta dov'e' */
}

void spot_want_thumbs(int lo, int hi)
{
    P.want_lo = lo;
    P.want_hi = hi;
}

bool spot_login(const char *client_id, const char *refresh_token, const char *user, const char *product)
{
    if (!client_id[0] || strlen(client_id) >= sizeof(P.client_id) || !refresh_token[0] ||
        strlen(refresh_token) >= sizeof(P.refresh)) {
        return false;
    }
    const bool ok = cfg_put("sp_client", client_id) && cfg_put("sp_refresh", refresh_token) &&
                    cfg_put("sp_user", user ? user : "") && cfg_put("sp_product", product ? product : "");
    snprintf(P.client_id, sizeof(P.client_id), "%s", client_id);
    snprintf(P.refresh, sizeof(P.refresh), "%s", refresh_token);
    P.access[0] = 0;
    P.auth_failed = false;
    P.retry_at_us = 0;
    portENTER_CRITICAL(&P.lock);
    snprintf(P.st.user, sizeof(P.st.user), "%s", user ? user : "");
    P.st.premium = product && !strcmp(product, "premium");
    P.st.status = SPOT_CONNECTING;
    portEXIT_CRITICAL(&P.lock);
    ESP_LOGI(TAG, "login: %s (%s)", user ? user : "", product ? product : "");
    return ok;
}

void spot_logout(void)
{
    cfg_put("sp_refresh", "");
    cfg_put("sp_user", "");
    cfg_put("sp_product", "");
    P.refresh[0] = P.access[0] = 0;
    P.user_id[0] = 0;
    portENTER_CRITICAL(&P.lock);
    P.pl_pub = -1;
    P.pl_ver++;
    P.st.user[0] = 0;
    P.st.status = SPOT_LOGGED_OUT;
    portEXIT_CRITICAL(&P.lock);
}

void spot_account(char client_id[64], char user[48], char product[16], bool *logged_in)
{
    if (!P.q) {
        load_account();
    }
    snprintf(client_id, 64, "%s", P.client_id);
    portENTER_CRITICAL(&P.lock);
    snprintf(user, 48, "%s", P.st.user);
    snprintf(product, 16, "%s", P.st.premium ? "premium" : (P.st.user[0] ? "free" : ""));
    portEXIT_CRITICAL(&P.lock);
    *logged_in = P.refresh[0] != 0;
}
