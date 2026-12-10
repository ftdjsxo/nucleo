/*
 * Nucleo - Spotify sull'ESP32 senza PSRAM (profilo Rete, vedi spotify.h e kernel.h)
 *
 * Lo stesso telecomando della versione S3 (spotify.c), con la memoria di un ESP32: le risposte
 * della Web API non si accumulano, passano dal lettore JSON a flusso (sjson.c) che ne tiene solo
 * i campi che servono. Una connessione HTTPS a api.spotify.com resta aperta fra una richiesta e
 * l'altra (la stretta di mano TLS si paga una volta); quella per i token si chiude dopo l'uso.
 * Un task (core 0) fa tutte le richieste mentre l'app e' aperta; la UI legge lo stato pubblicato.
 *
 * Il login lo fa il browser di un telefono o di un computer sulla stessa rete: l'app accende un
 * piccolo server con una pagina sola (os/web-lite/spotify.html, OAuth PKCE con il Client ID
 * dell'utente) che consegna il refresh token. Da li' Nucleo fa da solo.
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
#include "esp_http_server.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "runloop.h"
#include "net.h"
#include "media.h"
#include "wifi.h"
#include "sjson.h"
#include "swap.h"
#include "nk.h"
#include "spotify.h"
#include "esp32/rom/tjpgd.h"

static const char *TAG = "spotify";

#ifdef NUCLEO_SPOTIFY_MOCK
/* prove senza account: tools/spotsim.py risponde come la Web API (-D NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:PORTA) */
#define API_BASE    NUCLEO_SPOTIFY_MOCK "/v1"
#define TOKEN_URL   NUCLEO_SPOTIFY_MOCK "/api/token"
#else
#define API_BASE    "https://api.spotify.com/v1"
#define TOKEN_URL   "https://accounts.spotify.com/api/token"
#endif
#define POLL_MS     1500

typedef struct {
    int cmd, arg;
} cmd_t;

typedef struct {
    QueueHandle_t q;
    portMUX_TYPE lock;
    spot_state_t st;
    volatile bool open;
    bool running;                   /* il task c'e': vive solo con l'app aperta */
    bool wifi_held;
    /* account */
    char client_id[64];
    char refresh[256];
    char access[448];
    int64_t access_until_us;
    bool auth_failed;               /* refresh token rifiutato: si aspetta un nuovo login */
    volatile int retry_after;       /* secondi chiesti da Spotify con l'ultimo 429 */
    int64_t calm_until_us;          /* dopo un 429 non si chiama niente fino a qui */
    int64_t profile_at_us;
    int64_t retry_at_us;            /* dopo un errore di rete si riprova piu' tardi */
    int64_t devices_at_us;
    char user_id[64];
    /* playlist: due copie allocate con l'app aperta, si riempie quella non pubblicata */
    spot_playlist_t *pl[2];
    int pl_n[2], pl_pub;
    uint32_t pl_ver;
    volatile bool pl_loading;
    char pl_error[48];
    int64_t pl_retry_us;            /* letture fallite per la memoria: il prossimo tentativo */
    int pl_retries;
    esp_http_client_handle_t api, acc;
    httpd_handle_t web;
} spot_p_t;

/*
 * Tutto lo stato di Spotify sta in un blocco allocato con l'app (spot_open) e liberato quando il suo
 * task finisce: con Spotify chiusa non tiene RAM (prima erano 10 KB fissi nel firmware). I token si
 * rileggono dall'NVS alla prossima apertura.
 */
typedef struct {
    spot_p_t p;
    sjson_t json;                       /* lavoro dei parser: la pila del task serve alla stretta di mano TLS */
    spot_state_t next;
    spot_device_t dev[SPOT_DEVICES];
    int ndev;
    spot_device_t cur;
    int cover_tries;
    char cover_tried[160];              /* l'ultima copertina tentata: i tentativi si contano per lei */
    char img_url[160], img_pending[160];
    int img_best, img_w, img_idx;
    char cover_url[160];                /* la copertina mostrata */
} spot_mem_t;
static spot_mem_t *M;

/*
 * Miniature delle playlist (solo con lo swap): come le celle di una tabella, in RAM ci sono solo quelle
 * delle righe sullo schermo (e le due dopo), al piu' THUMB_RAM, nella IRAM accanto alla copertina se
 * c'e' posto. Quelle che escono vanno nello swap e tornano da li' senza riscaricarle. Le scarica il task
 * di Spotify nei tempi morti fra una chiamata e l'altra; la memoria di una miniatura la libera solo la UI
 * (spot_want_thumbs), quando la sua riga non si disegna: il raster non legge mai memoria resa.
 */
#define TKEY        81                  /* 'i' + 20 byte (i.scdn.co/image/<id>), 'm' + 80 (mosaico 2x2), 'u' + indirizzo */
#define THUMB_RAM   8
#define THUMB_BYTES (SPOT_THUMB * SPOT_THUMB * 2)
enum { T_NONE, T_RAM, T_PARKED, T_FAILED, T_STALE, T_STALE2 };     /* STALE2: gia' non si disegna, si rende */
typedef struct {
    uint8_t key[SPOT_PLAYLISTS][TKEY];
    uint16_t key_w[SPOT_PLAYLISTS];     /* larghezza dell'immagine scelta */
    uint32_t key_hash[SPOT_PLAYLISTS];
    uint32_t px_hash[SPOT_PLAYLISTS];   /* la chiave di quello che c'e' in px / nello swap */
    uint32_t *px[SPOT_PLAYLISTS];
    swap_id_t sid[SPOT_PLAYLISTS];
    volatile uint8_t st[SPOT_PLAYLISTS];
    volatile int want_lo, want_hi;
    int64_t retry_us;
    /* lettura delle playlist: l'immagine in esame */
    int pi, pimg, pw;
    char purl[200];
} thumbs_t;
static thumbs_t *T;
static uint32_t *s_cover;                       /* SPOT_COVER x SPOT_COVER RGB565, ordine del pannello: */
static uint32_t *s_cover_lo;                    /* meta' alta e meta' bassa, 16 KB ciascuna, dove c'e' posto */
/* la copertina si vede (spot_cover_visible); con la lista davanti va nello swap o si rende */
static volatile bool s_cover_want = true;
static swap_id_t s_cover_sid[2] = { -1, -1 };
static bool s_cover_parked;
static void cover_drop_parked(void);
static void cover_policy(void);
#define P (M->p)
#define s_json (M->json)
#define s_next (M->next)
#define s_dev (M->dev)
#define s_ndev (M->ndev)
#define s_cur (M->cur)
#define s_cover_tries (M->cover_tries)
#define s_cover_tried (M->cover_tried)
#define s_img_url (M->img_url)
#define s_img_pending (M->img_pending)
#define s_img_best (M->img_best)
#define s_img_w (M->img_w)
#define s_img_idx (M->img_idx)
#define s_cover_url (M->cover_url)

static bool mem_ready(void)
{
    if (M) {
        return true;
    }
    M = heap_caps_calloc(1, sizeof(spot_mem_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!M) {
        return false;
    }
    portMUX_INITIALIZE(&P.lock);
    P.pl_pub = -1;
    s_img_idx = -1;
    return true;
}

/* sul thread della UI, quando il task e' finito e l'app e' chiusa */
static void mem_release(void *data)
{
    (void) data;
    if (M && !P.open && !P.running) {
        if (P.q) {
            vQueueDelete(P.q);
        }
        heap_caps_free(s_cover);
        heap_caps_free(s_cover_lo);
        s_cover = NULL;
        s_cover_lo = NULL;
        cover_drop_parked();
        s_cover_want = true;
        if (T) {
            for (int i = 0; i < SPOT_PLAYLISTS; i++) {
                heap_caps_free(T->px[i]);
                if (T->sid[i] >= 0) {
                    swap_drop(T->sid[i]);
                }
            }
            heap_caps_free(T);
            T = NULL;
        }
        heap_caps_free(M);
        M = NULL;
    }
}

/* lavoro dei parser: statico, la pila del task serve alla stretta di mano TLS */

/* ---------------------------------------------------------------- HTTP */

static esp_err_t on_http(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && e->header_value &&
        !strcasecmp(e->header_key, "Retry-After")) {
        P.retry_after = atoi(e->header_value);
    }
    if (e->event_id == HTTP_EVENT_ON_DATA && e->user_data && e->data_len > 0) {
        sjson_feed(e->user_data, e->data, e->data_len);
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
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
#ifndef NUCLEO_SPOTIFY_MOCK
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    return esp_http_client_init(&c);
}

/* una richiesta; il corpo della risposta va a `parse` (se c'e'). Torna lo stato HTTP, 0 senza rete */
static int request(esp_http_client_handle_t *hc, const char *url, esp_http_client_method_t m, const char *ctype,
                   const char *body, bool auth, sjson_t *parse)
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
        esp_http_client_set_user_data(c, parse);
        if (auth) {
            static char h[460];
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
        if (parse) {
            sjson_init(parse, parse->cb, parse->ctx);
        }
        if (esp_http_client_perform(c) == ESP_OK) {
            return esp_http_client_get_status_code(c);
        }
        esp_http_client_cleanup(c);
        *hc = NULL;
    }
    return 0;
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

/* testo per lo schermo: i font coprono l'ASCII, gli accenti diventano lettere semplici */
static void text(char *dst, size_t n, const char *utf8)
{
    media_fold(utf8, false, dst, (int) n);
}

/* ---------------------------------------------------------------- stato */

static void set_status(spot_status_t s, const char *err)
{
    portENTER_CRITICAL(&P.lock);
    P.st.status = s;
    snprintf(P.st.error, sizeof(P.st.error), "%s", err ? err : "");
    portEXIT_CRITICAL(&P.lock);
}

/* ---------------------------------------------------------------- token */

typedef struct {
    char access[448];
    char refresh[256];
    int expires;
} token_t;

static void token_cb(sjson_t *j, const char *path, const char *val, int type)
{
    token_t *t = j->ctx;
    if (!strcmp(path, "access_token")) {
        snprintf(t->access, sizeof(t->access), "%s", val);
    } else if (!strcmp(path, "refresh_token")) {
        snprintf(t->refresh, sizeof(t->refresh), "%s", val);
    } else if (!strcmp(path, "expires_in") && type == SJ_NUM) {
        t->expires = atoi(val);
    }
}

static bool refresh_token(void)
{
    static char enc[400], body[600];
    static token_t t;
    memset(&t, 0, sizeof(t));
    url_encode(P.refresh, enc, sizeof(enc));
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s&client_id=%s", enc, P.client_id);
    sjson_init(&s_json, token_cb, &t);
    const int code = request(&P.acc, TOKEN_URL, HTTP_METHOD_POST, "application/x-www-form-urlencoded", body, false, &s_json);
    /* la connessione dei token serve una volta all'ora: la sua sessione TLS torna alla RAM subito */
    if (P.acc) {
        esp_http_client_cleanup(P.acc);
        P.acc = NULL;
    }
    bool ok = false;
    if (code == 200 && t.access[0]) {
        snprintf(P.access, sizeof(P.access), "%s", t.access);
        P.access_until_us = esp_timer_get_time() + (int64_t) ((t.expires ? t.expires : 3600) - 60) * 1000000;
        ok = true;
        /* Spotify a volte ruota il refresh token: quello nuovo va salvato */
        if (t.refresh[0] && strcmp(t.refresh, P.refresh)) {
            snprintf(P.refresh, sizeof(P.refresh), "%s", t.refresh);
            cfg_put("sp_refresh", P.refresh);
        }
    } else if (code == 400 || code == 401) {
        /* token revocato o scaduto: non si insiste, serve un nuovo login */
        P.auth_failed = true;
        set_status(SPOT_ERROR, "LOG IN AGAIN");
    } else {
        P.retry_at_us = esp_timer_get_time() + 10 * 1000000LL;
        set_status(SPOT_OFFLINE, code ? "SPOTIFY UNAVAILABLE" : "NO INTERNET");
    }
    ESP_LOGI(TAG, "rinnovo del token: HTTP %d %s (IRAM blocco %u)", code, ok ? "ok" : "", (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
    memset(&t, 0, sizeof(t));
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
static int api(esp_http_client_method_t m, const char *path, const char *json, sjson_t *parse)
{
    if (!ensure_token()) {
        return -1;
    }
    if (esp_timer_get_time() < P.calm_until_us) {
        return 429;
    }
    static char url[256];
    snprintf(url, sizeof(url), "%s%s", API_BASE, path);
    P.retry_after = 0;
    int code = request(&P.api, url, m, json ? "application/json" : NULL, json, true, parse);
    if (code == 401 && !P.auth_failed && refresh_token()) {
        code = request(&P.api, url, m, json ? "application/json" : NULL, json, true, parse);
    }
    if (code == 429) {
        const int wait = P.retry_after < 5 ? 5 : (P.retry_after > 300 ? 300 : P.retry_after);
        P.calm_until_us = esp_timer_get_time() + (int64_t) wait * 1000000;
        ESP_LOGW(TAG, "Spotify chiede di aspettare %d s (HTTP 429)", wait);
    }
    return code;
}

/* ---------------------------------------------------------------- profilo */

typedef struct {
    char name[48], id[64], product[16];
} me_t;

static void me_cb(sjson_t *j, const char *path, const char *val, int type)
{
    me_t *m = j->ctx;
    if (!strcmp(path, "display_name") && type == SJ_STR) {
        text(m->name, sizeof(m->name), val);
    } else if (!strcmp(path, "id")) {
        snprintf(m->id, sizeof(m->id), "%s", val);
    } else if (!strcmp(path, "product")) {
        snprintf(m->product, sizeof(m->product), "%s", val);
    }
}

static void fetch_profile(void)
{
    P.profile_at_us = esp_timer_get_time();
    static me_t m;
    memset(&m, 0, sizeof(m));
    sjson_init(&s_json, me_cb, &m);
    if (api(HTTP_METHOD_GET, "/me", NULL, &s_json) == 200 && m.id[0]) {
        snprintf(P.user_id, sizeof(P.user_id), "%s", m.id);
        const char *user = m.name[0] ? m.name : m.id;
        cfg_put("sp_user", user);
        cfg_put("sp_product", m.product);
        portENTER_CRITICAL(&P.lock);
        snprintf(P.st.user, sizeof(P.st.user), "%.47s", user);
        P.st.premium = !strcmp(m.product, "premium");
        portEXIT_CRITICAL(&P.lock);
    }
}

/* ---------------------------------------------------------------- dispositivi */


/* campo di un dispositivo; vale per /me/player/devices e per il "device" di /me/player */
static void device_field(spot_device_t *d, const char *key, const char *val, int type, bool *restricted)
{
    if (!strcmp(key, "id")) {
        snprintf(d->id, sizeof(d->id), "%s", val);
    } else if (!strcmp(key, "name")) {
        text(d->name, sizeof(d->name), val);
    } else if (!strcmp(key, "type")) {
        snprintf(d->type, sizeof(d->type), "%s", val);
    } else if (!strcmp(key, "is_active")) {
        d->active = type == SJ_TRUE;
    } else if (!strcmp(key, "volume_percent")) {
        d->volume = type == SJ_NUM ? atoi(val) : -1;
    } else if (!strcmp(key, "supports_volume") && type == SJ_FALSE) {
        d->volume = -1;
        d->type[sizeof(d->type) - 1] = 1;   /* segno: il volume non si regola (sotto si ripulisce) */
    } else if (!strcmp(key, "is_restricted") && restricted) {
        *restricted = type == SJ_TRUE;
    }
}

static void devices_cb(sjson_t *j, const char *path, const char *val, int type)
{
    if (strncmp(path, "devices[].", 10)) {
        return;
    }
    const int i = sjson_index(j, 2);
    if (i >= SPOT_DEVICES) {
        return;
    }
    if (i >= s_ndev) {
        memset(&s_dev[i], 0, sizeof(s_dev[i]));
        s_dev[i].volume = -1;
        s_ndev = i + 1;
    }
    bool r = false;
    device_field(&s_dev[i], path + 10, val, type, &r);
    if (r) {
        s_dev[i].id[0] = 0;          /* dispositivo con restrizioni: non comandabile, si salta */
    }
}

static void poll_devices(void)
{
    s_ndev = 0;
    sjson_init(&s_json, devices_cb, NULL);
    const int code = api(HTTP_METHOD_GET, "/me/player/devices", NULL, &s_json);
    if (code == 200) {
        spot_device_t dev[SPOT_DEVICES];
        int n = 0;
        for (int i = 0; i < s_ndev; i++) {
            if (s_dev[i].id[0]) {
                dev[n] = s_dev[i];
                dev[n].type[sizeof(dev[n].type) - 1] = 0;
                n++;
            }
        }
        portENTER_CRITICAL(&P.lock);
        memcpy(P.st.dev, dev, sizeof(spot_device_t) * n);
        P.st.ndev = n;
        portEXIT_CRITICAL(&P.lock);
    }
    P.devices_at_us = esp_timer_get_time();
}

/* ---------------------------------------------------------------- riproduzione */

static bool load_cover(const char *url);

/* copertina: l'immagine piu' piccola che sia almeno grande quanto quella sullo schermo */

static void image_candidate(void)
{
    if (s_img_pending[0] && s_img_w >= SPOT_COVER && s_img_w < s_img_best) {
        s_img_best = s_img_w;
        snprintf(s_img_url, sizeof(s_img_url), "%s", s_img_pending);
    }
}

static void image_field(sjson_t *j, const char *key, const char *val, int level)
{
    const int i = sjson_index(j, level);
    if (i != s_img_idx) {
        s_img_pending[0] = 0;
        s_img_w = 0;
        s_img_idx = i;
    }
    if (!strcmp(key, "url")) {
        snprintf(s_img_pending, sizeof(s_img_pending), "%s", val);
    } else if (!strcmp(key, "width")) {
        s_img_w = atoi(val);
    }
    image_candidate();
}

static void player_cb(sjson_t *j, const char *path, const char *val, int type)
{
    spot_state_t *n = &s_next;
    if (!strcmp(path, "is_playing")) {
        n->playing = type == SJ_TRUE;
    } else if (!strcmp(path, "progress_ms")) {
        n->progress_ms = (uint32_t) strtoul(val, NULL, 10);
    } else if (!strcmp(path, "shuffle_state")) {
        n->shuffle = type == SJ_TRUE;
    } else if (!strcmp(path, "repeat_state")) {
        n->repeat = !strcmp(val, "context") ? 1 : !strcmp(val, "track") ? 2 : 0;
    } else if (!strcmp(path, "context.uri")) {
        snprintf(n->context_uri, sizeof(n->context_uri), "%s", val);
    } else if (!strncmp(path, "device.", 7)) {
        device_field(&s_cur, path + 7, val, type, NULL);
    } else if (!strcmp(path, "item.name")) {
        text(n->title, sizeof(n->title), val);
    } else if (!strcmp(path, "item.duration_ms")) {
        n->duration_ms = (uint32_t) strtoul(val, NULL, 10);
    } else if (!strcmp(path, "item.artists[].name")) {
        /* artisti separati da virgola */
        char a[64];
        text(a, sizeof(a), val);
        const size_t l = strlen(n->artist);
        snprintf(n->artist + l, sizeof(n->artist) - l, "%s%s", l ? ", " : "", a);
    } else if (!strcmp(path, "item.show.name")) {
        if (!n->artist[0]) {
            text(n->artist, sizeof(n->artist), val);    /* gli episodi: il podcast */
        }
        if (!n->album[0]) {
            text(n->album, sizeof(n->album), val);
        }
    } else if (!strcmp(path, "item.album.name")) {
        text(n->album, sizeof(n->album), val);
    } else if (!strncmp(path, "item.album.images[].", 20)) {
        image_field(j, path + 20, val, 4);      /* radice, item, album, images */
    } else if (!strncmp(path, "item.images[].", 14)) {
        image_field(j, path + 14, val, 3);      /* episodi: le immagini dell'episodio */
    }
}

static void poll_player(void)
{
    portENTER_CRITICAL(&P.lock);
    s_next = P.st;
    portEXIT_CRITICAL(&P.lock);
    spot_state_t *n = &s_next;
    n->title[0] = n->artist[0] = n->album[0] = n->context_uri[0] = 0;
    n->duration_ms = n->progress_ms = 0;
    n->playing = false;
    memset(&s_cur, 0, sizeof(s_cur));
    s_cur.volume = -1;
    s_img_url[0] = s_img_pending[0] = 0;
    s_img_best = 1 << 30;
    s_img_w = 0;
    s_img_idx = -1;
    sjson_init(&s_json, player_cb, NULL);
    /* market=from_token: senza, ogni brano porta l'elenco dei paesi dove si puo' ascoltare */
    const int code = api(HTTP_METHOD_GET, "/me/player?additional_types=episode&market=from_token", NULL, &s_json);
    if (code < 0 || code == 429) {
        return;                     /* niente token o Spotify chiede di aspettare: lo stato resta */
    }
    if (code == 204) {
        /* niente in riproduzione su nessun dispositivo */
        portENTER_CRITICAL(&P.lock);
        P.st.status = SPOT_IDLE;
        P.st.playing = false;
        P.st.title[0] = P.st.artist[0] = P.st.device[0] = 0;
        P.st.error[0] = 0;
        portEXIT_CRITICAL(&P.lock);
        return;
    }
    if (code != 200) {
        set_status(code ? SPOT_ERROR : SPOT_OFFLINE, code ? "SPOTIFY ERROR" : "NO INTERNET");
        ESP_LOGW(TAG, "stato: HTTP %d", code);
        return;
    }
    n->status = n->title[0] || n->device[0] || s_cur.name[0] ? SPOT_ACTIVE : SPOT_IDLE;
    n->error[0] = 0;
    n->sampled_us = esp_timer_get_time();
    snprintf(n->device, sizeof(n->device), "%s", s_cur.name);
    s_cur.type[sizeof(s_cur.type) - 1] = 0;
    snprintf(n->device_type, sizeof(n->device_type), "%s", s_cur.type);
    n->volume = s_cur.volume;
    portENTER_CRITICAL(&P.lock);
    memcpy(n->dev, P.st.dev, sizeof(n->dev));
    n->ndev = P.st.ndev;
    n->cover = P.st.cover;
    n->cover_lo = P.st.cover_lo;
    n->cover_ver = P.st.cover_ver;
    P.st = *n;
    portEXIT_CRITICAL(&P.lock);
    if (strcmp(s_img_url, s_cover_url) && s_cover_want) {
        snprintf(s_cover_url, sizeof(s_cover_url), "%s", s_img_url);
        if (strcmp(s_img_url, s_cover_tried)) {
            snprintf(s_cover_tried, sizeof(s_cover_tried), "%s", s_img_url);
            s_cover_tries = 0;
        }
        if (s_img_url[0]) {
            /* il buffer e' uno: prima la vecchia copertina sfuma (spotapp.c, 0,25 s), poi si riscrive */
            if (P.st.cover) {
                portENTER_CRITICAL(&P.lock);
                P.st.cover = NULL;
                P.st.cover_ver++;
                portEXIT_CRITICAL(&P.lock);
                vTaskDelay(pdMS_TO_TICKS(320));
            }
            /* un download interrotto (la rete, la RAM in quel momento): si riprova al giro dopo, due volte */
            if (!load_cover(s_img_url) && ++s_cover_tries < 3) {
                s_cover_url[0] = 0;
            }
        } else {
            portENTER_CRITICAL(&P.lock);
            P.st.cover = NULL;
            P.st.cover_ver++;
            portEXIT_CRITICAL(&P.lock);
        }
    }
}

/* ---------------------------------------------------------------- copertina */

/*
 * La copertina sta nella IRAM: nel profilo Rete ne restano 39 KB liberi che nessuno usa, mentre
 * la RAM dati e' tutta di radio e TLS. La IRAM si legge e si scrive solo a parole da 32 bit:
 * due pixel per parola (spotapp.c li legge cosi'). Il JPEG arriva in HTTP semplice (il server
 * delle immagini lo serve: niente seconda sessione TLS) e va dritto nel TJpgDec della ROM, che lo
 * chiede a pezzi e lo riduce gia' in decodifica: in RAM dati restano solo i suoi 3 KB di lavoro.
 */

typedef struct {
    esp_http_client_handle_t h;
    int out_w, out_h;                           /* immagine dopo la riduzione del decoder */
    int ox, oy, side;                           /* il quadrato centrale che diventa la copertina */
    uint32_t *dst;                              /* dove va (la copertina o una miniatura), a parole */
    uint32_t *dst_lo;                           /* le righe da split in giu' (la copertina in due pezzi) */
    int dside, split;                           /* il lato; la prima riga di dst_lo */
} jpg_io_t;

static UINT jpg_in(JDEC *jd, BYTE *buf, UINT n)
{
    jpg_io_t *io = jd->device;
    UINT got = 0;
    while (got < n) {
        static char skip[64];
        char *dst = buf ? (char *) buf + got : skip;
        const int want = buf ? (int) (n - got) : (int) (n - got < sizeof(skip) ? n - got : sizeof(skip));
        const int k = esp_http_client_read(io->h, dst, want);
        if (k <= 0) {
            break;
        }
        got += (UINT) k;
    }
    return got;
}

static inline void cover_put(const jpg_io_t *io, int x, int y, uint16_t c)
{
    volatile uint32_t *w = y < io->split ? &io->dst[(y * io->dside + x) >> 1]
                                         : &io->dst_lo[((y - io->split) * io->dside + x) >> 1];
    const uint32_t v = *w;
    *w = (x & 1) ? (v & 0x0000FFFFu) | ((uint32_t) c << 16) : (v & 0xFFFF0000u) | c;
}

/* un blocco RGB888 del decoder: i pixel della copertina che vi cadono dentro (il piu' vicino) */
static UINT jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
    const jpg_io_t *io = jd->device;
    const uint8_t *px = bitmap;
    const int bw = r->right - r->left + 1;
    const int s = io->dside, sq = io->side;
    int ty0 = ((r->top - io->oy) * s + sq - 1) / sq, ty1 = ((r->bottom + 1 - io->oy) * s + sq - 1) / sq;
    int tx0 = ((r->left - io->ox) * s + sq - 1) / sq, tx1 = ((r->right + 1 - io->ox) * s + sq - 1) / sq;
    ty0 = ty0 < 0 ? 0 : ty0;
    tx0 = tx0 < 0 ? 0 : tx0;
    ty1 = ty1 > s ? s : ty1;
    tx1 = tx1 > s ? s : tx1;
    for (int ty = ty0; ty < ty1; ty++) {
        const int sy = io->oy + ty * sq / s - r->top;
        for (int tx = tx0; tx < tx1; tx++) {
            const int sx = io->ox + tx * sq / s - r->left;
            const uint8_t *p = px + (sy * bw + sx) * 3;
            const uint16_t c = (uint16_t) ((p[0] & 0xF8) << 8 | (p[1] & 0xFC) << 3 | p[2] >> 3);
            cover_put(io, tx, ty, __builtin_bswap16(c));
        }
    }
    return 1;
}

/* un JPEG dal server delle immagini, in HTTP semplice, decodificato a pezzi nel quadrato dst (side x side) */
static bool decode_url(const char *url, uint32_t *dst, uint32_t *dst_lo, int side)
{
    /* https -> http: il server delle immagini risponde anche senza TLS */
    static char u[232];
    snprintf(u, sizeof(u), "http%s", !strncmp(url, "https", 5) ? url + 5 : url + 4);
    esp_http_client_config_t c = { .url = u, .timeout_ms = 8000, .buffer_size = 1024, .buffer_size_tx = 512 };
    jpg_io_t io = { .h = esp_http_client_init(&c), .dst = dst, .dst_lo = dst_lo, .dside = side,
                    .split = dst_lo ? side / 2 : side };
    void *pool = heap_caps_malloc(3100, MALLOC_CAP_8BIT);
    JDEC jd;
    bool ok = false;
    if (io.h && pool && esp_http_client_open(io.h, 0) == ESP_OK && esp_http_client_fetch_headers(io.h) >= 0 &&
        esp_http_client_get_status_code(io.h) == 200 && jd_prepare(&jd, jpg_in, pool, 3100, &io) == JDR_OK) {
        /* la riduzione piu' forte che lascia l'immagine almeno grande quanto il quadrato */
        int k = 0;
        while (k < 3 && (int) (jd.width >> (k + 1)) >= side && (int) (jd.height >> (k + 1)) >= side) {
            k++;
        }
        io.out_w = (int) jd.width >> k;
        io.out_h = (int) jd.height >> k;
        io.side = io.out_w < io.out_h ? io.out_w : io.out_h;
        io.ox = (io.out_w - io.side) / 2;
        io.oy = (io.out_h - io.side) / 2;
        const JRESULT jr = jd_decomp(&jd, jpg_out, (BYTE) k);
        ok = jr == JDR_OK;
        ESP_LOGI(TAG, "%s %ux%u, ridotta di %d: %s", side == SPOT_COVER ? "copertina" : "miniatura", jd.width,
                 jd.height, 1 << k, ok ? "ok" : "errore");
    } else {
        ESP_LOGW(TAG, "%s non scaricata", side == SPOT_COVER ? "copertina" : "miniatura");
    }
    if (io.h) {
        esp_http_client_close(io.h);
        esp_http_client_cleanup(io.h);
    }
    heap_caps_free(pool);
    return ok;
}

static uint32_t *half_alloc(size_t n)
{
    /* la IRAM vera (28 KB) se c'e' posto, letta e scritta a parole; altrimenti la RAM normale */
    uint32_t *p = heap_caps_malloc(n, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
}

static bool load_cover(const char *url)
{
    if (!s_cover || !s_cover_lo) {
        /* 32 KB in due pezzi da 16: interi non stanno nella IRAM (una regione da 28 KB) e nella RAM
           normale, con la radio e TLS al lavoro, un blocco cosi' non c'e' quasi mai */
        const size_t hn = SPOT_COVER * SPOT_COVER;          /* meta' copertina, 2 byte a pixel */
        nk_make_room(hn);
        if (!s_cover) {
            s_cover = half_alloc(hn);
        }
        if (!s_cover_lo) {
            s_cover_lo = half_alloc(hn);
        }
        if (!s_cover || !s_cover_lo) {
            ESP_LOGW(TAG, "copertina: niente memoria (IRAM blocco %u, RAM blocco %u)",
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT),
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));
            return false;
        }
    }
    const bool ok = decode_url(url, s_cover, s_cover_lo, SPOT_COVER);
    portENTER_CRITICAL(&P.lock);
    P.st.cover = ok ? (const uint16_t *) s_cover : NULL;
    P.st.cover_lo = ok ? (const uint16_t *) s_cover_lo : NULL;
    P.st.cover_ver++;
    portEXIT_CRITICAL(&P.lock);
    return ok;
}

/* ---------------------------------------------------------------- playlist */

typedef struct {
    spot_playlist_t *list;
    int n;
    int total;
} pl_ctx_t;

/* ---------------------------------------------------------------- miniature: chiavi */

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool hex_in(const char *h, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        const int a = hexval(h[2 * i]), b = hexval(h[2 * i + 1]);
        if (a < 0 || b < 0) {
            return false;
        }
        out[i] = (uint8_t) (a << 4 | b);
    }
    return true;
}

/* l'indirizzo dell'immagine in forma corta: .../image/<40 esadecimali> o mosaic.scdn.co/<lato>/<160> */
static bool key_from_url(const char *url, uint8_t key[TKEY])
{
    const char *m = strstr(url, "mosaic.scdn.co/");
    if (m) {
        const char *ids = strchr(m + 15, '/');
        if (ids && strlen(ids + 1) >= 160 && hex_in(ids + 1, key + 1, 80)) {
            key[0] = 'm';
            return true;
        }
        return false;
    }
    const char *im = strstr(url, "/image/");
    if (im && strlen(im + 7) >= 40 && hex_in(im + 7, key + 1, 20)) {
        key[0] = 'i';
        return true;
    }
    /* un indirizzo corto d'altro tipo (il simulatore, altri server): com'e' */
    if (strlen(url) < TKEY - 1) {
        key[0] = 'u';
        memcpy(key + 1, url, strlen(url) + 1);
        return true;
    }
    return false;
}

static void url_from_key(const uint8_t key[TKEY], char *out, size_t n)
{
    static const char H[] = "0123456789abcdef";
    if (key[0] == 'u') {
        snprintf(out, n, "%.*s", TKEY - 1, (const char *) key + 1);
        return;
    }
    const int bytes = key[0] == 'm' ? 80 : 20;
    int k = snprintf(out, n, key[0] == 'm' ? "http://mosaic.scdn.co/60/" : "http://i.scdn.co/image/");
    for (int i = 0; i < bytes && k + 2 < (int) n; i++) {
        out[k++] = H[key[1 + i] >> 4];
        out[k++] = H[key[1 + i] & 15];
    }
    out[k] = 0;
}

static uint32_t key_hash(const uint8_t key[TKEY])
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < TKEY; i++) {
        h = (h ^ key[i]) * 16777619u;
    }
    return h ? h : 1;
}

/* l'immagine in esame (T->purl, T->pw) per la playlist T->pi: la piu' piccola almeno grande quanto la
   miniatura; i mosaici si chiedono comunque da 60 */
static void thumb_candidate(void)
{
    if (!T || !T->purl[0] || T->pi < 0 || T->pi >= SPOT_PLAYLISTS) {
        return;
    }
    const int i = T->pi;
    const int w = T->pw > 0 ? T->pw : 640;
    uint8_t k[TKEY] = { 0 };
    if (!key_from_url(T->purl, k)) {
        return;
    }
    const int eff = k[0] == 'm' ? 60 : w;
    const int cur = T->key[i][0] ? T->key_w[i] : 0;
    const bool better = !cur || (eff >= SPOT_THUMB && (cur < SPOT_THUMB || eff < cur)) || (cur < SPOT_THUMB && eff > cur);
    if (better) {
        memcpy(T->key[i], k, TKEY);
        T->key_w[i] = (uint16_t) eff;
    }
    T->purl[0] = 0;
}

static void playlists_cb(sjson_t *j, const char *path, const char *val, int type)
{
    pl_ctx_t *c = j->ctx;
    if (!strcmp(path, "total") && type == SJ_NUM) {
        c->total = atoi(val);       /* /me/tracks: quanti brani salvati */
        return;
    }
    if (strncmp(path, "items[].", 8)) {
        return;
    }
    const int i = sjson_index(j, 2) + c->n;
    if (i >= SPOT_PLAYLISTS) {
        return;
    }
    spot_playlist_t *p = &c->list[i];
    const char *k = path + 8;
    if (!strcmp(k, "name")) {
        text(p->name, sizeof(p->name), val);
    } else if (!strcmp(k, "uri")) {
        snprintf(p->uri, sizeof(p->uri), "%s", val);
    } else if (!strcmp(k, "owner.display_name") && type == SJ_STR) {
        text(p->owner, sizeof(p->owner), val);
    } else if ((!strcmp(k, "tracks.total") || !strcmp(k, "items.total")) && type == SJ_NUM) {
        p->tracks = atoi(val);
    } else if (T && !strncmp(k, "images[].", 9)) {
        const int img = sjson_index(j, 4);
        if (i != T->pi || img != T->pimg) {
            thumb_candidate();
            T->pi = i;
            T->pimg = img;
            T->purl[0] = 0;
            T->pw = 0;
        }
        if (!strcmp(k + 9, "url") && type == SJ_STR) {
            snprintf(T->purl, sizeof(T->purl), "%s", val);
        } else if (!strcmp(k + 9, "width") && type == SJ_NUM) {
            T->pw = atoi(val);
        }
    }
}

static void fetch_playlists(void)
{
    P.pl_loading = true;
    P.pl_retry_us = 0;
    /* la lista sta entrando: quando e' tutta davanti la copertina se ne va (cover_policy) e la lettura
       (TLS, ~17 KB contigui per ogni blocco che arriva) trova la RAM */
    for (int i = 0; i < 25 && s_cover_want; i++) {
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    cover_policy();
    nk_make_room(20 * 1024);
    if (!P.user_id[0]) {
        fetch_profile();
    }
    const int k = P.pl_pub == 0 ? 1 : 0;
    if (!P.pl[k]) {
        P.pl[k] = heap_caps_calloc(SPOT_PLAYLISTS, sizeof(spot_playlist_t), MALLOC_CAP_8BIT);
    }
    spot_playlist_t *L = P.pl[k];
    int n = 0, code = 0;
    char err[48] = "";
    if (L) {
        memset(L, 0, sizeof(spot_playlist_t) * SPOT_PLAYLISTS);
        if (!T && swap_ready()) {
            T = heap_caps_calloc(1, sizeof(thumbs_t), MALLOC_CAP_8BIT);
            if (T) {
                for (int i = 0; i < SPOT_PLAYLISTS; i++) {
                    T->sid[i] = -1;
                }
            }
        }
        if (T) {
            memset(T->key, 0, sizeof(T->key));
            memset(T->key_w, 0, sizeof(T->key_w));
            T->pi = T->pimg = -1;
        }
        /* prima voce: i brani salvati (il loro contesto e' spotify:user:<id>:collection) */
        static pl_ctx_t c;
        c = (pl_ctx_t) { .list = L, .n = 0, .total = -1 };
        sjson_init(&s_json, playlists_cb, &c);
        if (api(HTTP_METHOD_GET, "/me/tracks?limit=1&fields=total", NULL, &s_json) == 200 && P.user_id[0]) {
            memset(&L[0], 0, sizeof(L[0]));
            snprintf(L[0].name, sizeof(L[0].name), "Liked Songs");
            snprintf(L[0].owner, sizeof(L[0].owner), "%.31s", P.st.user);
            snprintf(L[0].uri, sizeof(L[0].uri), "spotify:user:%.46s:collection", P.user_id);
            L[0].tracks = c.total > 0 ? c.total : 0;
            n = 1;
        }
        c = (pl_ctx_t) { .list = L, .n = n, .total = -1 };
        sjson_init(&s_json, playlists_cb, &c);
        static char path[64];
        snprintf(path, sizeof(path), "/me/playlists?limit=%d", SPOT_PLAYLISTS - n);
        code = api(HTTP_METHOD_GET, path, NULL, &s_json);
        thumb_candidate();
        if (code == 200) {
            int m = n;
            for (int i = n; i < SPOT_PLAYLISTS; i++) {
                if (L[i].uri[0]) {
                    if (m != i) {
                        L[m] = L[i];
                        if (T) {
                            memcpy(T->key[m], T->key[i], TKEY);
                            T->key_w[m] = T->key_w[i];
                        }
                    }
                    m++;
                }
            }
            for (int i = m; T && i < SPOT_PLAYLISTS; i++) {
                T->key[i][0] = 0;
            }
            n = m;
        } else if (code == 401 || code == 403) {
            snprintf(err, sizeof(err), "LOG IN AGAIN TO ALLOW PLAYLISTS");
        } else if (code == 429) {
            snprintf(err, sizeof(err), "SPOTIFY IS BUSY, TRY AGAIN SOON");
        } else if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) < 18 * 1024) {
            /* la connessione cifrata non ha trovato posto: si riprova da soli fra poco (fino a 3 volte) */
            snprintf(err, sizeof(err), P.pl_retries < 3 ? "NOT ENOUGH MEMORY, RETRYING" : "NOT ENOUGH MEMORY");
            if (P.pl_retries++ < 3) {
                P.pl_retry_us = esp_timer_get_time() + 3 * 1000000LL;
            }
            ESP_LOGW(TAG, "playlist: niente RAM per la lettura (blocco %u KB)",
                     (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
        } else {
            snprintf(err, sizeof(err), code ? "COULD NOT READ PLAYLISTS" : "NO INTERNET");
        }
    }
    ESP_LOGI(TAG, "playlist: %d (HTTP %d)", n, code);
    if (code == 200) {
        P.pl_retries = 0;
    }
    /* miniature di playlist cambiate: quelle in RAM le rende la UI (T_STALE), quelle nello swap si buttano */
    for (int i = 0; T && L && (n || !err[0]) && i < SPOT_PLAYLISTS; i++) {
        T->key_hash[i] = T->key[i][0] ? key_hash(T->key[i]) : 0;
        if (T->px_hash[i] == T->key_hash[i]) {
            continue;
        }
        if (T->sid[i] >= 0) {
            swap_drop(T->sid[i]);
            T->sid[i] = -1;
        }
        portENTER_CRITICAL(&P.lock);
        const uint8_t was = T->st[i];
        T->st[i] = was == T_RAM ? T_STALE : (was == T_STALE || was == T_STALE2) ? was : T_NONE;
        T->px_hash[i] = 0;
        portEXIT_CRITICAL(&P.lock);
    }
    portENTER_CRITICAL(&P.lock);
    if (L && (n || !err[0])) {
        P.pl_n[k] = n;
        P.pl_pub = k;
    }
    snprintf(P.pl_error, sizeof(P.pl_error), "%s", L ? err : "NOT ENOUGH MEMORY");
    P.pl_ver++;
    portEXIT_CRITICAL(&P.lock);
    P.pl_loading = false;
}

static int play_context(int i, const spot_state_t *s)
{
    const int pub = P.pl_pub;
    if (pub < 0 || i < 0 || i >= P.pl_n[pub]) {
        return 0;
    }
    static char json[160], path[120];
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

/* ---------------------------------------------------------------- comandi */

static void do_cmd(const cmd_t *c)
{
    static char path[200], json[160];
    spot_state_t *const s = &s_next;    /* lo stato per poll_player e' libero fra un giro e l'altro */
    portENTER_CRITICAL(&P.lock);
    *s = P.st;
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
        if (c->arg >= 0 && c->arg < s->ndev) {
            snprintf(json, sizeof(json), "{\"device_ids\":[\"%s\"],\"play\":true}", s->dev[c->arg].id);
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
        if (!s->ndev) {
            poll_devices();
            portENTER_CRITICAL(&P.lock);
            *s = P.st;
            portEXIT_CRITICAL(&P.lock);
        }
        code = play_context(c->arg, s);
        break;
    }
    /* un 403 sul volume vuol dire solo che quel dispositivo non lo lascia regolare (i telefoni) */
    if (code == 403 && c->cmd != SPOT_VOLUME) {
        set_status(SPOT_ERROR, s->premium ? "SPOTIFY REFUSED THE COMMAND" : "SPOTIFY PREMIUM NEEDED");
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
        const bool more = xQueueReceive(P.q, &next, 0) == pdTRUE;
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

/* ---------------------------------------------------------------- pagina di login */

extern const uint8_t spot_html_start[] asm("_binary_spotify_html_start");
extern const uint8_t spot_html_end[] asm("_binary_spotify_html_end");

static esp_err_t web_index(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, (const char *) spot_html_start, spot_html_end - spot_html_start);
}

static void json_str(char *out, size_t n, const char *s)
{
    size_t o = 0;
    for (; *s && o + 2 < n; s++) {
        if (*s == '"' || *s == '\\') {
            out[o++] = '\\';
        }
        out[o++] = *s;
    }
    out[o] = 0;
}

static esp_err_t web_status(httpd_req_t *r)
{
    char cid[64], user[48], product[16], b[400], ju[100], jc[130];
    bool in;
    spot_account(cid, user, product, &in);
    json_str(ju, sizeof(ju), user);
    json_str(jc, sizeof(jc), cid);
    snprintf(b, sizeof(b), "{\"logged_in\":%s,\"user\":\"%s\",\"product\":\"%s\",\"client_id\":\"%s\"}",
             in ? "true" : "false", ju, product, jc);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, b);
}

typedef struct {
    char client_id[64], refresh[256], user[48], product[16];
} login_t;

static void login_cb(sjson_t *j, const char *path, const char *val, int type)
{
    login_t *l = j->ctx;
    if (!strcmp(path, "client_id")) {
        snprintf(l->client_id, sizeof(l->client_id), "%s", val);
    } else if (!strcmp(path, "refresh_token")) {
        snprintf(l->refresh, sizeof(l->refresh), "%s", val);
    } else if (!strcmp(path, "user")) {
        text(l->user, sizeof(l->user), val);
    } else if (!strcmp(path, "product")) {
        snprintf(l->product, sizeof(l->product), "%s", val);
    }
}

static esp_err_t web_login(httpd_req_t *r)
{
    /* sul heap solo per la richiesta: la pagina di login si usa una volta */
    struct work {
        login_t l;
        sjson_t j;
        char buf[256];
    } *w = heap_caps_calloc(1, sizeof(struct work), MALLOC_CAP_8BIT);
    if (!w) {
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    sjson_init(&w->j, login_cb, &w->l);
    int left = r->content_len;
    if (left <= 0 || left > 2048) {
        heap_caps_free(w);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad body");
    }
    while (left > 0) {
        const int got = httpd_req_recv(r, w->buf, left < (int) sizeof(w->buf) ? left : (int) sizeof(w->buf));
        if (got <= 0) {
            heap_caps_free(w);
            return ESP_FAIL;
        }
        sjson_feed(&w->j, w->buf, got);
        left -= got;
    }
    const bool ok = spot_login(w->l.client_id, w->l.refresh, w->l.user, w->l.product);
    memset(w, 0, sizeof(*w));
    heap_caps_free(w);
    if (!ok) {
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "missing client_id or refresh_token");
    }
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static esp_err_t web_logout(httpd_req_t *r)
{
    spot_logout();
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static void web_start(void)
{
    if (P.web) {
        return;
    }
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 4096;
    c.core_id = 0;
    c.max_open_sockets = 3;
    c.max_uri_handlers = 4;
    c.lru_purge_enable = true;
    const esp_err_t e = httpd_start(&P.web, &c);
    if (e != ESP_OK) {
        P.web = NULL;
        ESP_LOGW(TAG, "pagina di login non avviata: %s (RAM libera %u KB)", esp_err_to_name(e),
                 (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) / 1024));
        return;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = web_index },
        { .uri = "/api/spotify", .method = HTTP_GET, .handler = web_status },
        { .uri = "/api/spotify", .method = HTTP_POST, .handler = web_login },
        { .uri = "/api/spotify", .method = HTTP_DELETE, .handler = web_logout },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(P.web, &uris[i]);
    }
    ESP_LOGI(TAG, "pagina di login accesa");
}

static void web_stop(void)
{
    if (P.web) {
        httpd_stop(P.web);
        P.web = NULL;
    }
}

bool spot_login_url(char *out, int n)
{
    wifi_info_t w;
    wifi_info(&w);
    if (!M || w.state != WIFI_CONNECTED || !P.web) {
        if (n > 0) {
            out[0] = 0;
        }
        return false;
    }
    snprintf(out, n, "HTTP://%s", w.ip);
    return true;
}

/* ---------------------------------------------------------------- task */

/* app chiusa: via connessioni, server e playlist; la loro RAM serve ad altri */
static bool thumb_step(void);
static uint32_t *half_alloc(size_t n);

static void cover_drop_parked(void)
{
    for (int k = 0; k < 2; k++) {
        if (s_cover_sid[k] >= 0) {
            swap_drop(s_cover_sid[k]);
            s_cover_sid[k] = -1;
        }
    }
    s_cover_parked = false;
}

/*
 * In RAM solo quello che si vede. Con la lista davanti (il lettore non si disegna e la UI ha gia' lasciato
 * i puntatori) la copertina va nello swap, o se lo swap non c'e' si rende e si riscarichera'; i suoi 32 KB
 * servono alla lettura delle playlist (TLS) e alle miniature. Con il lettore di nuovo davanti torna.
 */
static void cover_policy(void)
{
    const size_t hn = SPOT_COVER * SPOT_COVER;          /* meta' copertina */
    if (!s_cover_want && (s_cover || s_cover_lo)) {
        portENTER_CRITICAL(&P.lock);
        const bool shown = P.st.cover != NULL;
        P.st.cover = NULL;
        P.st.cover_lo = NULL;
        P.st.cover_ver++;
        portEXIT_CRITICAL(&P.lock);
        vTaskDelay(pdMS_TO_TICKS(60));                  /* i frame in corso hanno lo stato senza */
        cover_drop_parked();
        if (shown && s_cover && s_cover_lo && swap_ready()) {
            s_cover_sid[0] = swap_out(s_cover, hn);
            s_cover_sid[1] = swap_out(s_cover_lo, hn);
            s_cover_parked = s_cover_sid[0] >= 0 && s_cover_sid[1] >= 0;
            if (!s_cover_parked) {
                cover_drop_parked();
            }
        }
        if (!s_cover_parked) {
            s_cover_url[0] = 0;                         /* si riscarica quando torna il lettore */
        }
        heap_caps_free(s_cover);
        heap_caps_free(s_cover_lo);
        s_cover = s_cover_lo = NULL;
        ESP_LOGI(TAG, "copertina %s: 32 KB alla RAM", s_cover_parked ? "nello swap" : "resa, si riscarichera'");
    } else if (s_cover_want && s_cover_parked) {
        bool ok = !strcmp(s_img_url, s_cover_url);      /* nel frattempo e' cambiato il brano: si scarica la nuova */
        if (ok) {
            nk_make_room(hn);
            s_cover = half_alloc(hn);
            s_cover_lo = half_alloc(hn);
            ok = s_cover && s_cover_lo && swap_in(s_cover_sid[0], s_cover, hn) && swap_in(s_cover_sid[1], s_cover_lo, hn);
        }
        cover_drop_parked();
        if (ok) {
            portENTER_CRITICAL(&P.lock);
            P.st.cover = (const uint16_t *) s_cover;
            P.st.cover_lo = (const uint16_t *) s_cover_lo;
            P.st.cover_ver++;
            portEXIT_CRITICAL(&P.lock);
            ESP_LOGI(TAG, "copertina tornata dallo swap");
        } else {
            heap_caps_free(s_cover);
            heap_caps_free(s_cover_lo);
            s_cover = s_cover_lo = NULL;
            s_cover_url[0] = 0;
        }
    }
}

static void drop_all(void)
{
    if (P.api) {
        esp_http_client_cleanup(P.api);
        P.api = NULL;
    }
    if (P.acc) {
        esp_http_client_cleanup(P.acc);
        P.acc = NULL;
    }
    web_stop();
    portENTER_CRITICAL(&P.lock);
    spot_playlist_t *a = P.pl[0], *b = P.pl[1];
    P.pl[0] = P.pl[1] = NULL;
    P.pl_pub = -1;
    P.pl_n[0] = P.pl_n[1] = 0;
    P.pl_ver++;
    portEXIT_CRITICAL(&P.lock);
    heap_caps_free(a);
    heap_caps_free(b);
    /* la copertina e le miniature si rendono sul thread della UI, a finestra chiusa (mem_release): la
       chiusura anima ancora la finestra e le sta disegnando */
    portENTER_CRITICAL(&P.lock);
    P.st.cover = NULL;
    P.st.cover_lo = NULL;
    P.st.cover_ver++;
    portEXIT_CRITICAL(&P.lock);
    s_cover_url[0] = 0;
}

static void spot_task(void *arg)
{
    (void) arg;
    int64_t next_poll = 0;
    /* le chiamate all'API sono TLS (~36 KB nella stretta di mano): le app in background e le cache
       vanno nello swap prima, non quando la connessione e' gia' a meta' */
    nk_make_room(36 * 1024);
    for (;;) {
        cmd_t c;
        int64_t wait_us = next_poll - esp_timer_get_time();
        wait_us = wait_us < 0 ? 0 : wait_us;
        const bool got = xQueueReceive(P.q, &c, P.open ? pdMS_TO_TICKS(wait_us / 1000) : portMAX_DELAY) == pdTRUE;
        if (!P.open) {
            drop_all();
            bool quit = false;
            portENTER_CRITICAL(&P.lock);
            if (!P.open) {
                P.running = false;
                quit = true;
            }
            portEXIT_CRITICAL(&P.lock);
            if (quit) {
                NFMainThread.dispatchAfter(1000, mem_release, NULL);    /* lo stato torna alla RAM a finestra chiusa */
                vTaskDelete(NULL);
            }
            continue;
        }
        static wifi_info_t w;
        wifi_info(&w);
        if (w.state != WIFI_CONNECTED) {
            web_stop();
            set_status(!w.ssid[0] ? SPOT_OFFLINE : SPOT_CONNECTING,
                       !w.ssid[0] ? "NO WI-FI" : (w.state == WIFI_FAILED ? "WI-FI NOT CONNECTED" : NULL));
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;
        }
        /* la pagina di login c'e' solo finche' serve: i suoi 6 KB tornano alla RAM dopo il login */
        if (!P.refresh[0] || !P.client_id[0]) {
            web_start();
            set_status(SPOT_LOGGED_OUT, NULL);
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;
        }
        if (P.auth_failed) {
            web_start();
            next_poll = esp_timer_get_time() + POLL_MS * 1000LL;
            continue;
        }
        web_stop();
        cover_policy();
        if (got) {
            run_cmds(c);
            next_poll = esp_timer_get_time() + 350 * 1000LL;   /* Spotify aggiorna lo stato con un attimo di ritardo */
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
        /* playlist non lette per la memoria: si riprova da soli, con la lista davanti */
        if (P.pl_retry_us && esp_timer_get_time() >= P.pl_retry_us && !s_cover_want) {
            fetch_playlists();
        }
        /* fino al prossimo giro: le miniature delle righe sullo schermo, una alla volta */
        while (esp_timer_get_time() < next_poll && uxQueueMessagesWaiting(P.q) == 0 && P.open && thumb_step()) {
            cover_policy();
        }
    }
}

/* un passo del lavoro sulle miniature: true se ha fatto qualcosa */
static bool thumb_step(void)
{
    const int pub = P.pl_pub;
    if (!T || pub < 0 || !swap_ready() || esp_timer_get_time() < T->retry_us) {
        return false;
    }
    const int n = P.pl_n[pub];
    const int lo = T->want_lo, hi = T->want_hi < n - 1 ? T->want_hi : n - 1;
    /* quelle uscite dallo schermo: una copia nello swap (la RAM la rende la UI quando non le disegna) */
    for (int i = 0; i < n; i++) {
        if ((i < lo - 1 || i > hi + 1) && T->st[i] == T_RAM && T->sid[i] < 0 && T->px[i]) {
            const swap_id_t id = swap_out(T->px[i], THUMB_BYTES);
            if (id < 0) {
                return false;
            }
            T->sid[i] = id;
            ESP_LOGI(TAG, "miniatura %d nello swap", i);
            return true;
        }
    }
    if (lo < 0 || hi < lo) {
        return false;                   /* nessuna riga sullo schermo: niente da caricare */
    }
    int in_ram = 0;
    for (int i = 0; i < n; i++) {
        in_ram += T->st[i] == T_RAM || T->st[i] == T_STALE || T->st[i] == T_STALE2;
    }
    for (int i = lo; i <= hi; i++) {
        const uint8_t st = T->st[i];
        if ((st != T_NONE && st != T_PARKED) || !T->key[i][0] || in_ram >= THUMB_RAM) {
            continue;
        }
        /* nella IRAM se c'e' posto (si legge a parole), altrimenti nella DRAM */
        uint32_t *px = heap_caps_malloc(THUMB_BYTES, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        if (!px) {
            px = heap_caps_malloc(THUMB_BYTES, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        }
        if (!px) {
            T->retry_us = esp_timer_get_time() + 2000000LL;
            return false;
        }
        bool ok;
        if (st == T_PARKED && T->sid[i] >= 0) {
            ok = swap_in(T->sid[i], px, THUMB_BYTES);      /* dallo swap: niente rete */
            ESP_LOGI(TAG, "miniatura %d dallo swap: %s", i, ok ? "ok" : "persa");
        } else {
            char url[200];
            url_from_key(T->key[i], url, sizeof(url));
            /* a parole, volatile: il compilatore ne farebbe un memset a byte, e la IRAM li rifiuta */
            volatile uint32_t *vz = px;
            for (int k = 0; k < THUMB_BYTES / 4; k++) {
                vz[k] = 0;
            }
            ok = decode_url(url, px, NULL, SPOT_THUMB);
            if (ok) {
                T->px_hash[i] = T->key_hash[i];
            }
        }
        if (!ok) {
            heap_caps_free(px);
            if (T->sid[i] >= 0) {
                swap_drop(T->sid[i]);
                T->sid[i] = -1;
            }
            portENTER_CRITICAL(&P.lock);
            T->st[i] = st == T_PARKED ? T_NONE : T_FAILED;    /* dallo swap perso: si riscarica */
            portEXIT_CRITICAL(&P.lock);
            return true;
        }
        portENTER_CRITICAL(&P.lock);
        T->px[i] = px;
        T->st[i] = T_RAM;
        portEXIT_CRITICAL(&P.lock);
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------- API */

static void load_account(void)
{
    cfg_get("sp_client", P.client_id, sizeof(P.client_id));
    cfg_get("sp_refresh", P.refresh, sizeof(P.refresh));
#ifdef NUCLEO_SPOTIFY_MOCK
    if (!P.refresh[0]) {
        /* col simulatore (tools/spotsim.py) un account finto: si prova senza la pagina di login */
        snprintf(P.client_id, sizeof(P.client_id), "sim-client");
        snprintf(P.refresh, sizeof(P.refresh), "sim-emu");
    }
#endif
    char product[16];
    cfg_get("sp_user", P.st.user, sizeof(P.st.user));
    cfg_get("sp_product", product, sizeof(product));
    P.st.premium = !strcmp(product, "premium");
}

void spot_open(void)
{
    if (!mem_ready()) {
        return;
    }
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
        xQueueReset(P.q);
        /* 8 KB: la stretta di mano TLS gira su questa pila */
        xTaskCreatePinnedToCore(spot_task, "spotify", 8192, NULL, RL_PRIO_UTILITY, NULL, 0);
    }
    if (!P.wifi_held) {
        wifi_use(true);
        P.wifi_held = true;
    }
    set_status(P.refresh[0] ? SPOT_CONNECTING : SPOT_LOGGED_OUT, NULL);
    P.devices_at_us = 0;
    spot_cmd(SPOT_DEVICES_REFRESH, 0);
}

void spot_close(void)
{
    if (!M) {
        return;
    }
    P.open = false;
    if (P.wifi_held) {
        wifi_use(false);
        P.wifi_held = false;
    }
    if (P.q) {
        spot_cmd(SPOT_DEVICES_REFRESH, 0);      /* sveglia il task: con l'app chiusa lascia tutto */
    }
}

void spot_state(spot_state_t *out)
{
    if (!M) {
        memset(out, 0, sizeof(*out));
        out->status = SPOT_LOGGED_OUT;
        return;
    }
    portENTER_CRITICAL(&P.lock);
    *out = P.st;
    portEXIT_CRITICAL(&P.lock);
}

void spot_cmd(int cmd, int arg)
{
    if (M && P.q) {
        const cmd_t c = { cmd, arg };
        xQueueSend(P.q, &c, 0);
    }
}

void spot_playlists(spot_playlists_t *out)
{
    if (!M) {
        memset(out, 0, sizeof(*out));
        return;
    }
    portENTER_CRITICAL(&P.lock);
    out->list = P.pl_pub >= 0 ? P.pl[P.pl_pub] : NULL;
    out->n = P.pl_pub >= 0 ? P.pl_n[P.pl_pub] : 0;
    out->ver = P.pl_ver;
    out->loading = P.pl_loading;
    snprintf(out->error, sizeof(out->error), "%s", P.pl_error);
    portEXIT_CRITICAL(&P.lock);
}

/* dal thread della UI: off quando la UI ha gia' lasciato i puntatori della copertina */
void spot_cover_visible(bool on)
{
    s_cover_want = on;
}

/* dal thread della UI: la miniatura della riga i, se e' in RAM (resta valida fino al prossimo
   spot_want_thumbs, che e' la UI stessa a chiamare) */
const uint16_t *spot_thumb(int i)
{
    if (!M || !T || i < 0 || i >= SPOT_PLAYLISTS) {
        return NULL;
    }
    return T->st[i] == T_RAM ? (const uint16_t *) T->px[i] : NULL;
}

/* dal thread della UI, dopo aver disegnato le righe lo..hi: la RAM delle miniature fuori da li' (gia'
   copiate nello swap, o di playlist cambiate) torna libera qui, dove nessun raster le legge piu' */
void spot_want_thumbs(int lo, int hi)
{
    if (!M || !T) {
        return;
    }
    T->want_lo = lo;
    T->want_hi = hi;
    for (int i = 0; i < SPOT_PLAYLISTS; i++) {
        uint32_t *px = NULL;
        portENTER_CRITICAL(&P.lock);
        if (T->st[i] == T_STALE) {
            T->st[i] = T_STALE2;        /* puo' essere nel frame appena disegnato: si rende al prossimo */
        } else if (T->st[i] == T_STALE2 || (T->st[i] == T_RAM && T->sid[i] >= 0 && (i < lo - 1 || i > hi + 1))) {
            px = T->px[i];
            T->px[i] = NULL;
            T->st[i] = T->st[i] == T_STALE2 ? T_NONE : T_PARKED;
        }
        portEXIT_CRITICAL(&P.lock);
        heap_caps_free(px);
    }
}

bool spot_login(const char *client_id, const char *refresh_token, const char *user, const char *product)
{
    if (!mem_ready()) {
        return false;
    }
    if (!client_id[0] || strlen(client_id) >= sizeof(P.client_id) || !refresh_token[0] ||
        strlen(refresh_token) >= sizeof(P.refresh)) {
        return false;
    }
    const bool ok = cfg_put("sp_client", client_id) && cfg_put("sp_refresh", refresh_token) &&
                    cfg_put("sp_user", user ? user : "") && cfg_put("sp_product", product ? product : "");
    snprintf(P.client_id, sizeof(P.client_id), "%s", client_id);
    snprintf(P.refresh, sizeof(P.refresh), "%s", refresh_token);
    P.access[0] = 0;
    P.access_until_us = 0;
    P.auth_failed = false;
    P.retry_at_us = 0;
    portENTER_CRITICAL(&P.lock);
    snprintf(P.st.user, sizeof(P.st.user), "%s", user ? user : "");
    P.st.premium = product && !strcmp(product, "premium");
    portEXIT_CRITICAL(&P.lock);
    ESP_LOGI(TAG, "login ricevuto dalla pagina%s", ok ? "" : " (non salvato)");
    spot_cmd(SPOT_DEVICES_REFRESH, 0);
    return ok;
}

void spot_logout(void)
{
    cfg_put("sp_refresh", "");
    cfg_put("sp_user", "");
    cfg_put("sp_product", "");
    if (!M) {
        return;
    }
    P.refresh[0] = P.access[0] = 0;
    P.user_id[0] = 0;
    portENTER_CRITICAL(&P.lock);
    P.st.user[0] = 0;
    P.st.status = SPOT_LOGGED_OUT;
    portEXIT_CRITICAL(&P.lock);
}

void spot_account(char client_id[64], char user[48], char product[16], bool *logged_in)
{
    if (!M) {
        /* app chiusa: dall'NVS, senza allocare lo stato */
        char refresh[8];
        cfg_get("sp_client", client_id, 64);
        cfg_get("sp_user", user, 48);
        cfg_get("sp_product", product, 16);
        refresh[0] = 0;
        cfg_get("sp_refresh", refresh, sizeof(refresh));
        *logged_in = refresh[0] != 0;
        return;
    }
    if (!P.q) {
        load_account();
    }
    snprintf(client_id, 64, "%s", P.client_id);
    snprintf(user, 48, "%s", P.st.user);
    snprintf(product, 16, "%s", P.st.premium ? "premium" : "");
    *logged_in = P.refresh[0] != 0;
}
