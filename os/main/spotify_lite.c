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
    ESP_LOGI(TAG, "rinnovo del token: HTTP %d %s", code, ok ? "ok" : "");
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
    n->cover_ver = P.st.cover_ver;
    P.st = *n;
    portEXIT_CRITICAL(&P.lock);
    if (strcmp(s_img_url, s_cover_url)) {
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
static uint32_t *s_cover;                       /* SPOT_COVER x SPOT_COVER RGB565, ordine del pannello */

typedef struct {
    esp_http_client_handle_t h;
    int out_w, out_h;                           /* immagine dopo la riduzione del decoder */
    int ox, oy, side;                           /* il quadrato centrale che diventa la copertina */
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

static inline void cover_put(int x, int y, uint16_t c)
{
    volatile uint32_t *w = &s_cover[(y * SPOT_COVER + x) >> 1];
    const uint32_t v = *w;
    *w = (x & 1) ? (v & 0x0000FFFFu) | ((uint32_t) c << 16) : (v & 0xFFFF0000u) | c;
}

/* un blocco RGB888 del decoder: i pixel della copertina che vi cadono dentro (il piu' vicino) */
static UINT jpg_out(JDEC *jd, void *bitmap, JRECT *r)
{
    const jpg_io_t *io = jd->device;
    const uint8_t *px = bitmap;
    const int bw = r->right - r->left + 1;
    const int s = SPOT_COVER, sq = io->side;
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
            cover_put(tx, ty, __builtin_bswap16(c));
        }
    }
    return 1;
}

static bool load_cover(const char *url)
{
    if (!s_cover) {
        /* 32 KB nella IRAM (letta e scritta a parole da 32 bit), che nel profilo Rete e' quasi tutta
           libera: il codice messo in IRAM deve lasciargliene (idf.py size: IRAM libera >= 33 KB).
           Se non c'e', la DRAM va bene uguale, quando la stretta di mano TLS non la occupa */
        const size_t cn = SPOT_COVER * SPOT_COVER * 2;
        /* il codice delle app .par sta nella IRAM: se la divide, le app vanno nello swap e la rendono */
        nk_make_room_caps(cn, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        s_cover = heap_caps_malloc(cn, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        if (!s_cover) {
            s_cover = heap_caps_malloc(cn, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        }
        if (!s_cover) {
            ESP_LOGW(TAG, "copertina: niente memoria (IRAM libera %u, DRAM blocco %u)",
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT),
                     (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL));
            return false;
        }
    }
    /* https -> http: il server delle immagini risponde anche senza TLS */
    static char u[168];
    snprintf(u, sizeof(u), "http%s", !strncmp(url, "https", 5) ? url + 5 : url + 4);
    esp_http_client_config_t c = { .url = u, .timeout_ms = 8000, .buffer_size = 1024, .buffer_size_tx = 512 };
    jpg_io_t io = { .h = esp_http_client_init(&c) };
    void *pool = heap_caps_malloc(3100, MALLOC_CAP_8BIT);
    JDEC jd;
    bool ok = false;
    if (io.h && pool && esp_http_client_open(io.h, 0) == ESP_OK && esp_http_client_fetch_headers(io.h) >= 0 &&
        esp_http_client_get_status_code(io.h) == 200 && jd_prepare(&jd, jpg_in, pool, 3100, &io) == JDR_OK) {
        /* la riduzione piu' forte che lascia l'immagine almeno grande quanto la copertina */
        int k = 0;
        while (k < 3 && (int) (jd.width >> (k + 1)) >= SPOT_COVER && (int) (jd.height >> (k + 1)) >= SPOT_COVER) {
            k++;
        }
        io.out_w = (int) jd.width >> k;
        io.out_h = (int) jd.height >> k;
        io.side = io.out_w < io.out_h ? io.out_w : io.out_h;
        io.ox = (io.out_w - io.side) / 2;
        io.oy = (io.out_h - io.side) / 2;
        const JRESULT jr = jd_decomp(&jd, jpg_out, (BYTE) k);
        ok = jr == JDR_OK;
        ESP_LOGI(TAG, "copertina %ux%u, ridotta di %d: %s", jd.width, jd.height, 1 << k, ok ? "ok" : "errore");
    } else {
        ESP_LOGW(TAG, "copertina non scaricata");
    }
    if (io.h) {
        esp_http_client_close(io.h);
        esp_http_client_cleanup(io.h);
    }
    heap_caps_free(pool);
    portENTER_CRITICAL(&P.lock);
    P.st.cover = ok ? (const uint16_t *) s_cover : NULL;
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
        P.pl[k] = heap_caps_calloc(SPOT_PLAYLISTS, sizeof(spot_playlist_t), MALLOC_CAP_8BIT);
    }
    spot_playlist_t *L = P.pl[k];
    int n = 0, code = 0;
    char err[48] = "";
    if (L) {
        memset(L, 0, sizeof(spot_playlist_t) * SPOT_PLAYLISTS);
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
        if (code == 200) {
            int m = n;
            for (int i = n; i < SPOT_PLAYLISTS; i++) {
                if (L[i].uri[0]) {
                    if (m != i) {
                        L[m] = L[i];
                    }
                    m++;
                }
            }
            n = m;
        } else if (code == 401 || code == 403) {
            snprintf(err, sizeof(err), "LOG IN AGAIN TO ALLOW PLAYLISTS");
        } else if (code == 429) {
            snprintf(err, sizeof(err), "SPOTIFY IS BUSY, TRY AGAIN SOON");
        } else {
            snprintf(err, sizeof(err), code ? "COULD NOT READ PLAYLISTS" : "NO INTERNET");
        }
    }
    ESP_LOGI(TAG, "playlist: %d (HTTP %d)", n, code);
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
    portENTER_CRITICAL(&P.lock);
    P.st.cover = NULL;
    P.st.cover_ver++;
    uint32_t *cv = s_cover;
    s_cover = NULL;
    portEXIT_CRITICAL(&P.lock);
    heap_caps_free(cv);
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
                rl_main_async(mem_release, NULL, 0);    /* il blocco dello stato torna alla RAM */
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
    }
}

/* ---------------------------------------------------------------- API */

static void load_account(void)
{
    cfg_get("sp_client", P.client_id, sizeof(P.client_id));
    cfg_get("sp_refresh", P.refresh, sizeof(P.refresh));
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

const uint16_t *spot_thumb(int i)
{
    (void) i;
    return NULL;                    /* senza PSRAM le playlist non hanno miniature */
}

void spot_want_thumbs(int lo, int hi)
{
    (void) lo;
    (void) hi;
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
