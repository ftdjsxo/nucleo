/*
 * NucleoFoundation - la rete per le app (NFNetwork*, NFHTTP*, NFWebForm*: vedi NucleoFoundation.h)
 *
 * Una richiesta HTTP(S) ha un task suo (8 KB di pila: la stretta di mano TLS ci gira sopra), vivo solo per
 * la richiesta; i certificati sono quelli di ESP-IDF. Lo stato della richiesta sta in RAM del sistema
 * (nf_job_t), non nella zona dell'app: il task tocca la memoria dell'app solo dentro le chiamate all'app
 * (body, response, data), segnate da in_app, e mai dopo un annullamento. Quando l'app va in background
 * (par_close) le sue richieste si annullano e si aspetta che il task sia uscito dal codice dell'app: dopo
 * la sua zona puo' andare nello swap. La fine (end) arriva sul thread principale, se l'app e' ancora li'.
 *
 * Il Wi-Fi si accende per la durata della richiesta (wifi_use) e resta acceso un minuto (il linger del
 * kernel), cosi' una chat non si ricollega a ogni messaggio. NFWebForm: una pagina sul dispositivo per
 * mandargli un valore dal telefono (una chiave, un indirizzo), con un server HTTP che vive solo finche' serve.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nucleo_cfg.h"
#include "nk.h"
#include "runloop.h"

#if NUCLEO_NET
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "wifi.h"
#endif

static const char *TAG = "nf-net";

typedef struct nf_job {
    struct nf_job *next;
    nk_proc_t *proc;
    NFHTTPRequest *req;
    NFHTTPHandler h;
    void *ctx;
    char method[8];
    char *url;
    char *hdrs;                         /* "Nome\0valore\0Nome\0valore\0", hdrs_len byte */
    size_t hdrs_len;
    uint8_t *body;                      /* copiato (NFHTTPRequestSetBody) */
    size_t body_n;
    size_t body_len;                    /* con h.body: la lunghezza annunciata */
    bool use_provider;
    TaskHandle_t task;
    volatile bool running, cancelled, orphan, in_app;
    int status;
    char error[48];
} nf_job_t;

struct NFHTTPRequest {
    NFObject obj;
    nf_job_t *job;
};

static nf_job_t *s_jobs;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void job_free(nf_job_t *j)
{
    portENTER_CRITICAL(&s_lock);
    for (nf_job_t **pp = &s_jobs; *pp; pp = &(*pp)->next) {
        if (*pp == j) {
            *pp = j->next;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    heap_caps_free(j->url);
    heap_caps_free(j->hdrs);
    heap_caps_free(j->body);
    heap_caps_free(j);
}

/* annulla e aspetta che il task sia fuori dal codice dell'app (non da quel task stesso) */
static void job_cancel(nf_job_t *j)
{
    portENTER_CRITICAL(&s_lock);
    j->cancelled = true;
    portEXIT_CRITICAL(&s_lock);
    if (j->task && j->task == xTaskGetCurrentTaskHandle()) {
        return;
    }
    for (int i = 0; i < 400 && j->in_app; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

static void req_dealloc(void *self)
{
    NFHTTPRequest *r = self;
    nf_job_t *j = r->job;
    r->job = NULL;
    if (!j) {
        return;
    }
    bool free_now;
    portENTER_CRITICAL(&s_lock);
    free_now = !j->running;
    if (!free_now) {
        j->orphan = true;               /* il task la rende quando finisce */
        j->cancelled = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (free_now) {
        job_free(j);
    } else {
        job_cancel(j);
    }
}

static const NFClass kNFHTTPRequest = { "NFHTTPRequest", &kNFObject, sizeof(NFHTTPRequest), NULL, req_dealloc };

NFHTTPRequest *NFHTTPRequestCreate(const char *method, const char *url)
{
    if (!url || !url[0]) {
        return NULL;
    }
    NFHTTPRequest *r = NFAlloc(&kNFHTTPRequest);
    nf_job_t *j = heap_caps_calloc(1, sizeof(nf_job_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    char *u = heap_caps_malloc(strlen(url) + 1, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!r || !j || !u) {
        heap_caps_free(j);
        heap_caps_free(u);
        NFRelease(r);
        return NULL;
    }
    strcpy(u, url);
    j->url = u;
    snprintf(j->method, sizeof(j->method), "%s", method && method[0] ? method : "GET");
    j->req = r;
    r->job = j;
    return r;
}

void NFHTTPRequestSetHeader(NFHTTPRequest *r, const char *name, const char *value)
{
    if (!r || !r->job || r->job->running || !name || !value) {
        return;
    }
    nf_job_t *j = r->job;
    const size_t add = strlen(name) + strlen(value) + 2;
    char *h = heap_caps_realloc(j->hdrs, j->hdrs_len + add, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!h) {
        return;
    }
    strcpy(h + j->hdrs_len, name);
    strcpy(h + j->hdrs_len + strlen(name) + 1, value);
    j->hdrs = h;
    j->hdrs_len += add;
}

bool NFHTTPRequestSetBody(NFHTTPRequest *r, const void *body, size_t n)
{
    if (!r || !r->job || r->job->running) {
        return false;
    }
    nf_job_t *j = r->job;
    heap_caps_free(j->body);
    j->body = n ? heap_caps_malloc(n, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL) : NULL;
    if (n && !j->body) {
        j->body_n = 0;
        return false;
    }
    memcpy(j->body, body, n);
    j->body_n = n;
    j->use_provider = false;
    return true;
}

void NFHTTPRequestSetBodyLength(NFHTTPRequest *r, size_t n)
{
    if (r && r->job && !r->job->running) {
        r->job->body_len = n;
        r->job->use_provider = true;
    }
}

void NFHTTPRequestCancel(NFHTTPRequest *r)
{
    if (r && r->job && r->job->running) {
        job_cancel(r->job);
    }
}

int NFHTTPRequestStatus(const NFHTTPRequest *r)
{
    return r && r->job ? r->job->status : 0;
}

#if NUCLEO_NET

/* dentro e fuori dal codice dell'app: false se annullata (allora niente chiamata) */
static bool enter_app(nf_job_t *j)
{
    bool ok;
    portENTER_CRITICAL(&s_lock);
    ok = !j->cancelled && (!j->proc || nk_proc_alive(j->proc));     /* la zona dell'app e' in RAM */
    if (ok) {
        j->in_app = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (ok) {
        nk_set_current(j->proc);
    }
    return ok;
}

static void leave_app(nf_job_t *j)
{
    nk_set_current(NULL);
    j->in_app = false;
}

static void end_main(void *data)
{
    nf_job_t *j = *(nf_job_t **) data;
    bool call;
    portENTER_CRITICAL(&s_lock);
    call = !j->cancelled && !j->orphan;
    portEXIT_CRITICAL(&s_lock);
    if (call && (!j->proc || nk_proc_alive(j->proc)) && j->h.end) {
        nk_proc_t *prev = nk_set_current(j->proc);
        j->h.end(j->req, j->status, j->error[0] ? j->error : NULL, j->ctx);
        nk_set_current(prev);
    }
    bool free_it;
    portENTER_CRITICAL(&s_lock);
    j->running = false;
    free_it = j->orphan;
    portEXIT_CRITICAL(&s_lock);
    if (free_it) {
        job_free(j);
    }
}

static void fail(nf_job_t *j, const char *why)
{
    if (!j->error[0]) {
        snprintf(j->error, sizeof(j->error), "%s", why);
    }
}

static bool wait_network(nf_job_t *j)
{
    const int64_t until = esp_timer_get_time() + 20 * 1000000LL;
    static wifi_info_t w;               /* grande: fuori dalla pila (un task alla volta lo legge, basta) */
    while (!j->cancelled) {
        wifi_state_t st;
        int8_t rssi;
        wifi_brief(&st, &rssi);
        if (st == WIFI_CONNECTED) {
            return true;
        }
        if (esp_timer_get_time() > until || st == WIFI_FAILED) {
            wifi_info(&w);
            fail(j, !w.ssid[0] ? "NO WI-FI" : st == WIFI_FAILED ? "WI-FI NOT CONNECTED" : "NO INTERNET");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

static void http_run(nf_job_t *j)
{
    /* le app in background e le cache vanno nello swap prima della stretta di mano TLS (~36 KB) */
    nk_make_room(36 * 1024);
    esp_http_client_config_t c = {
        .url = j->url,
        .timeout_ms = 5000,             /* a pezzi: fra un pezzo e l'altro si guarda se e' annullata */
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) {
        fail(j, "NOT ENOUGH MEMORY");
        return;
    }
    const char *m = j->method;
    esp_http_client_set_method(h, !strcmp(m, "POST") ? HTTP_METHOD_POST : !strcmp(m, "PUT") ? HTTP_METHOD_PUT
                                  : !strcmp(m, "DELETE") ? HTTP_METHOD_DELETE : !strcmp(m, "PATCH") ? HTTP_METHOD_PATCH
                                  : HTTP_METHOD_GET);
    for (size_t o = 0; o < j->hdrs_len;) {
        const char *name = j->hdrs + o, *value = name + strlen(name) + 1;
        esp_http_client_set_header(h, name, value);
        o += strlen(name) + strlen(value) + 2;
    }
    const size_t blen = j->use_provider ? j->body_len : j->body_n;
    char *buf = heap_caps_malloc(1024, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!buf || esp_http_client_open(h, (int) blen) != ESP_OK) {
        fail(j, buf ? "CAN'T CONNECT" : "NOT ENOUGH MEMORY");
        goto done;
    }
    /* il corpo: copiato, o a pezzi dall'app */
    for (size_t sent = 0; sent < blen && !j->cancelled;) {
        const char *p;
        size_t k;
        if (j->use_provider) {
            k = 0;
            if (enter_app(j)) {
                k = j->h.body ? j->h.body(j->req, buf, 1024, j->ctx) : 0;
                leave_app(j);
            }
            if (!k || k > 1024) {
                fail(j, "BODY ENDED EARLY");
                goto done;
            }
            p = buf;
        } else {
            p = (const char *) j->body + sent;
            k = blen - sent < 1024 ? blen - sent : 1024;
        }
        if (sent + k > blen) {
            k = blen - sent;
        }
        for (size_t w = 0; w < k;) {
            const int r = esp_http_client_write(h, p + w, (int) (k - w));
            if (r <= 0) {
                fail(j, "CONNECTION LOST");
                goto done;
            }
            w += (size_t) r;
        }
        sent += k;
    }
    if (j->cancelled) {
        goto done;
    }
    int64_t len = esp_http_client_fetch_headers(h);
    for (int64_t until = esp_timer_get_time() + 60 * 1000000LL; len == -ESP_ERR_HTTP_EAGAIN && !j->cancelled &&
                                                                  esp_timer_get_time() < until;) {
        len = esp_http_client_fetch_headers(h);
    }
    if (len < 0) {
        fail(j, "NO ANSWER");
        goto done;
    }
    j->status = esp_http_client_get_status_code(h);
    if (enter_app(j)) {
        if (j->h.response) {
            j->h.response(j->req, j->status, j->ctx);
        }
        leave_app(j);
    }
    /* la risposta a pezzi; un silenzio di 90 s chiude (uno stream vivo manda almeno i suoi ping) */
    int64_t last = esp_timer_get_time();
    while (!j->cancelled) {
        const int k = esp_http_client_read(h, buf, 1024);
        if (k == -ESP_ERR_HTTP_EAGAIN) {
            if (esp_timer_get_time() - last > 90 * 1000000LL) {
                fail(j, "NO ANSWER");
                break;
            }
            continue;
        }
        if (k <= 0) {
            if (!esp_http_client_is_complete_data_received(h)) {
                fail(j, "CONNECTION LOST");
            }
            break;
        }
        last = esp_timer_get_time();
        if (enter_app(j)) {
            if (j->h.data) {
                j->h.data(j->req, buf, (size_t) k, j->ctx);
            }
            leave_app(j);
        }
    }
done:
    heap_caps_free(buf);
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
}

static void worker(void *arg)
{
    nf_job_t *j = arg;
    wifi_use(true);
    if (wait_network(j) && !j->cancelled) {
        http_run(j);
    }
    wifi_use(false);                    /* la radio resta accesa ancora un minuto (linger) */
    if (j->error[0] && !j->cancelled) {
        ESP_LOGW(TAG, "%s %s: %s (HTTP %d)", j->method, j->url, j->error, j->status);
    }
    if (!rl_main_async(end_main, &j, sizeof(j))) {
        portENTER_CRITICAL(&s_lock);
        j->running = false;
        const bool free_it = j->orphan;
        portEXIT_CRITICAL(&s_lock);
        if (free_it) {
            job_free(j);
        }
    }
    vTaskDelete(NULL);
}

bool NFHTTPRequestStart(NFHTTPRequest *r, const NFHTTPHandler *h, void *ctx)
{
    if (!r || !r->job || r->job->running || !h) {
        return false;
    }
    nf_job_t *j = r->job;
    j->h = *h;
    j->ctx = ctx;
    j->proc = nk_current();
    j->status = 0;
    j->error[0] = 0;
    j->cancelled = j->orphan = j->in_app = false;
    j->running = true;
    portENTER_CRITICAL(&s_lock);
    j->next = s_jobs;
    s_jobs = j;
    portEXIT_CRITICAL(&s_lock);
    if (xTaskCreatePinnedToCore(worker, "nf-http", 8192, j, RL_PRIO_UTILITY, &j->task, 0) != pdPASS) {
        portENTER_CRITICAL(&s_lock);
        for (nf_job_t **pp = &s_jobs; *pp; pp = &(*pp)->next) {
            if (*pp == j) {
                *pp = j->next;
                break;
            }
        }
        j->running = false;
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- la radio tenuta dall'app */

#define NET_HOLDERS 4
static struct {
    nk_proc_t *proc;
    int n;
} s_hold[NET_HOLDERS];

void NFNetworkUse(bool on)
{
    nk_proc_t *p = nk_current();
    bool call = false;
    portENTER_CRITICAL(&s_lock);
    int i = 0, freei = -1;
    for (; i < NET_HOLDERS && s_hold[i].proc != p; i++) {
        if (!s_hold[i].proc && freei < 0) {
            freei = i;
        }
    }
    if (on) {
        if (i == NET_HOLDERS && freei >= 0) {
            i = freei;
            s_hold[i].proc = p;
            s_hold[i].n = 0;
        }
        if (i < NET_HOLDERS) {
            s_hold[i].n++;
            call = true;
        }
    } else if (i < NET_HOLDERS && s_hold[i].n > 0) {
        if (--s_hold[i].n == 0) {
            s_hold[i].proc = NULL;
        }
        call = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (call) {
        wifi_use(on);
    }
}

bool NFNetworkConnected(void)
{
    wifi_state_t st;
    int8_t rssi;
    wifi_brief(&st, &rssi);
    return st == WIFI_CONNECTED;
}

/* ---------------------------------------------------------------- eventi della rete */

/*
 * Il delegate dell'app (NFNetworkSetDelegate): lo stato si guarda a ogni frame dell'app davanti
 * (nf_net_frame, da par.c) e a ogni cambio parte la chiamata giusta, sul thread principale. Una radio
 * chiesta dall'app (NFNetworkUse) che si sta ancora accendendo conta come trattativa.
 */
static struct {
    nk_proc_t *proc;
    const NFNetworkDelegate *d;
    void *ctx;
    int last;                           /* l'ultimo stato detto all'app, -1 nessuno */
} s_dlg[NET_HOLDERS];

static bool holds_radio(nk_proc_t *p)
{
    for (int i = 0; i < NET_HOLDERS; i++) {
        if (s_hold[i].proc == p && s_hold[i].n > 0) {
            return true;
        }
    }
    return false;
}

NFNetworkState NFNetworkGetState(void)
{
    wifi_state_t st;
    int8_t rssi;
    wifi_brief(&st, &rssi);
    if (st == WIFI_CONNECTED) {
        return NFNetworkStateConnected;
    }
    if (st == WIFI_CONNECTING || (st == WIFI_OFF && holds_radio(nk_current()))) {
        return NFNetworkStateNegotiating;
    }
    return NFNetworkStateDisconnected;
}

void NFNetworkSetDelegate(const NFNetworkDelegate *d, void *ctx)
{
    nk_proc_t *p = nk_current();
    portENTER_CRITICAL(&s_lock);
    int i = 0, freei = -1;
    for (; i < NET_HOLDERS && s_dlg[i].proc != p; i++) {
        if (!s_dlg[i].proc && freei < 0) {
            freei = i;
        }
    }
    if (i == NET_HOLDERS) {
        i = freei;
    }
    if (i >= 0) {
        s_dlg[i].proc = d ? p : NULL;
        s_dlg[i].d = d;
        s_dlg[i].ctx = ctx;
        s_dlg[i].last = -1;             /* lo stato di adesso arriva al prossimo frame */
    }
    portEXIT_CRITICAL(&s_lock);
}

/* par.c, a ogni frame dell'app davanti (con l'app come processo corrente) */
void nf_net_frame(nk_proc_t *p)
{
    int i = 0;
    for (; i < NET_HOLDERS && s_dlg[i].proc != p; i++) {
    }
    if (i == NET_HOLDERS || !s_dlg[i].d) {
        return;
    }
    const NFNetworkState now = NFNetworkGetState();
    if ((int) now == s_dlg[i].last) {
        return;
    }
    s_dlg[i].last = (int) now;
    static wifi_info_t w;
    wifi_info(&w);
    const NFNetworkDelegate *d = s_dlg[i].d;
    void *ctx = s_dlg[i].ctx;
    if (now == NFNetworkStateConnected) {
        if (d->didConnectToNetwork) {
            d->didConnectToNetwork(w.ssid, ctx);
        }
    } else if (now == NFNetworkStateNegotiating) {
        if (d->isNegotiating) {
            d->isNegotiating(w.ssid, ctx);
        }
    } else if (d->didLoseConnection) {
        const char *why = w.error[0] ? w.error : !w.ssid[0] ? "NO WI-FI" : w.state == WIFI_OFF ? "WI-FI OFF" : "NOT CONNECTED";
        d->didLoseConnection(why, ctx);
    }
}

/* ---------------------------------------------------------------- pagina per il telefono */

static struct {
    httpd_handle_t server;
    nk_proc_t *proc;
    NFWebFormDone done;
    void *ctx;
    char title[48], prompt[160], link[96];
    bool wifi;
} W;

typedef struct {
    NFWebFormDone done;
    void *ctx;
    nk_proc_t *proc;
    char value[200];
    bool has;
} form_result_t;

static void html_put(httpd_req_t *req, const char *s)
{
    char b[96];
    size_t k = 0;
    for (; *s; s++) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : *s == '"' ? "&quot;" : NULL;
        if (k + 8 > sizeof(b)) {
            httpd_resp_send_chunk(req, b, (ssize_t) k);
            k = 0;
        }
        if (e) {
            memcpy(b + k, e, strlen(e));
            k += strlen(e);
        } else {
            b[k++] = *s;
        }
    }
    if (k) {
        httpd_resp_send_chunk(req, b, (ssize_t) k);
    }
}

static esp_err_t form_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
                                  "<title>Nucleo</title><style>body{font:17px -apple-system,system-ui,sans-serif;"
                                  "background:#0b0b0b;color:#f4f4f4;margin:0;padding:28px;max-width:520px}"
                                  "h1{font-size:24px}p{color:#aaa;line-height:1.45}a{color:#d97757}"
                                  "input{width:100%;box-sizing:border-box;font-size:17px;padding:14px;border-radius:12px;"
                                  "border:1px solid #333;background:#161616;color:#fff}button{margin-top:14px;width:100%;"
                                  "padding:14px;border:0;border-radius:12px;background:#f4f4f4;color:#000;font-size:17px;"
                                  "font-weight:600}</style><h1>");
    html_put(req, W.title);
    httpd_resp_sendstr_chunk(req, "</h1><p>");
    html_put(req, W.prompt);
    if (W.link[0]) {
        httpd_resp_sendstr_chunk(req, " <a target=_blank href=\"");
        html_put(req, W.link);
        httpd_resp_sendstr_chunk(req, "\">");
        html_put(req, W.link);
        httpd_resp_sendstr_chunk(req, "</a>");
    }
    httpd_resp_sendstr_chunk(req, "</p><form method=post action=/set><input name=v type=password autocomplete=off "
                                  "autocapitalize=off spellcheck=false autofocus><button>Send to Nucleo</button></form>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void form_deliver(void *data)
{
    const form_result_t *r = data;
    if (r->done && nk_proc_alive(r->proc)) {
        nk_proc_t *prev = nk_set_current(r->proc);
        r->done(r->has ? r->value : NULL, r->ctx);
        nk_set_current(prev);
    }
}

static void form_stop_job(void *data)
{
    (void) data;
    NFWebFormDismiss();
}

static esp_err_t form_post(httpd_req_t *req)
{
    char body[320];
    const int n = req->content_len < sizeof(body) - 1 ? (int) req->content_len : (int) sizeof(body) - 1;
    int got = 0;
    while (got < n) {
        const int k = httpd_req_recv(req, body + got, n - got);
        if (k <= 0) {
            break;
        }
        got += k;
    }
    body[got] = 0;
    form_result_t r = { .done = W.done, .ctx = W.ctx, .proc = W.proc };
    const char *v = strstr(body, "v=");
    size_t o = 0;
    for (const char *s = v ? v + 2 : ""; *s && *s != '&' && o + 1 < sizeof(r.value); s++) {
        if (*s == '+') {
            r.value[o++] = ' ';
        } else if (*s == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) {
            r.value[o++] = (char) (hexv(s[1]) << 4 | hexv(s[2]));
            s += 2;
        } else {
            r.value[o++] = *s;
        }
    }
    r.value[o] = 0;
    /* spazi intorno (un incolla dal telefono): via */
    while (o && (r.value[o - 1] == ' ' || r.value[o - 1] == '\n' || r.value[o - 1] == '\r')) {
        r.value[--o] = 0;
    }
    r.has = o > 0;
    memset(body, 0, sizeof(body));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req, r.has ? "<!doctype html><meta name=viewport content='width=device-width'><body style='font:17px "
                                    "system-ui;background:#0b0b0b;color:#f4f4f4;padding:28px'><h2>Sent</h2><p>You can close "
                                    "this page and go back to Nucleo.</p>"
                                  : "<!doctype html><body style='font:17px system-ui;padding:28px'>Empty: go back and try again.");
    if (r.has) {
        W.done = NULL;                  /* una volta sola */
        rl_main_async(form_deliver, &r, sizeof(r));
        rl_async(QOS_UTILITY, form_stop_job, NULL, 0);     /* il server non si ferma da dentro un suo gestore */
    }
    memset(&r, 0, sizeof(r));
    return ESP_OK;
}

bool NFWebFormPresent(const char *title, const char *prompt, const char *link, NFWebFormDone done, void *ctx)
{
    NFWebFormDismiss();
    snprintf(W.title, sizeof(W.title), "%s", title ? title : "");
    snprintf(W.prompt, sizeof(W.prompt), "%s", prompt ? prompt : "");
    snprintf(W.link, sizeof(W.link), "%s", link ? link : "");
    W.done = done;
    W.ctx = ctx;
    W.proc = nk_current();
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 4096;
    c.max_uri_handlers = 2;
    c.max_open_sockets = 3;
    c.lru_purge_enable = true;
    if (httpd_start(&W.server, &c) != ESP_OK) {
        W.server = NULL;
        return false;
    }
    static const httpd_uri_t GET = { .uri = "/", .method = HTTP_GET, .handler = form_get };
    static const httpd_uri_t POST = { .uri = "/set", .method = HTTP_POST, .handler = form_post };
    httpd_register_uri_handler(W.server, &GET);
    httpd_register_uri_handler(W.server, &POST);
    wifi_use(true);
    W.wifi = true;
    return true;
}

void NFWebFormDismiss(void)
{
    if (W.server) {
        httpd_stop(W.server);
        W.server = NULL;
    }
    if (W.wifi) {
        wifi_use(false);
        W.wifi = false;
    }
}

bool NFWebFormAddress(char *out, size_t n)
{
    static wifi_info_t w;
    wifi_info(&w);
    if (!W.server || w.state != WIFI_CONNECTED || !w.ip[0]) {
        return false;
    }
    snprintf(out, n, "http://%s/", w.ip);
    return true;
}

/* ---------------------------------------------------------------- dal sistema */

/* par.c: l'app va in background (prima che la sua zona possa andare nello swap) */
void nf_net_proc_suspend(nk_proc_t *p)
{
    for (;;) {
        nf_job_t *hit = NULL;
        portENTER_CRITICAL(&s_lock);
        for (nf_job_t *j = s_jobs; j; j = j->next) {
            if (j->proc == p && j->running && !j->cancelled) {
                hit = j;
                break;
            }
        }
        portEXIT_CRITICAL(&s_lock);
        if (!hit) {
            break;
        }
        job_cancel(hit);
    }
    if (W.proc == p) {
        NFWebFormDismiss();
        W.proc = NULL;
    }
    for (int i = 0; i < NET_HOLDERS; i++) {
        if (s_dlg[i].proc == p) {
            s_dlg[i].last = -1;         /* al ritorno: lo stato di quel momento */
        }
    }
    int n = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < NET_HOLDERS; i++) {
        if (s_hold[i].proc == p) {
            n = s_hold[i].n;
            s_hold[i].proc = NULL;
            s_hold[i].n = 0;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    while (n-- > 0) {
        wifi_use(false);
    }
}

/* par.c: il processo e' finito: la sua zona se ne va senza dealloc, le richieste restano al sistema */
void nf_net_proc_gone(nk_proc_t *p)
{
    nf_net_proc_suspend(p);
    for (int i = 0; i < NET_HOLDERS; i++) {
        if (s_dlg[i].proc == p) {
            s_dlg[i].proc = NULL;
            s_dlg[i].d = NULL;
        }
    }
    for (;;) {
        nf_job_t *idle = NULL;
        portENTER_CRITICAL(&s_lock);
        for (nf_job_t *j = s_jobs; j; j = j->next) {
            if (j->proc == p) {
                if (j->running) {
                    j->orphan = true;           /* il task la rende quando finisce */
                } else if (!idle) {
                    idle = j;
                }
            }
        }
        portEXIT_CRITICAL(&s_lock);
        if (!idle) {
            break;
        }
        job_free(idle);
    }
}

#else   /* senza rete (S3: la rete e' di net.c, non per le app) */

bool NFHTTPRequestStart(NFHTTPRequest *r, const NFHTTPHandler *h, void *ctx)
{
    return false;
}

void NFNetworkUse(bool on)
{
}

bool NFNetworkConnected(void)
{
    return false;
}

NFNetworkState NFNetworkGetState(void)
{
    return NFNetworkStateDisconnected;
}

void NFNetworkSetDelegate(const NFNetworkDelegate *d, void *ctx)
{
}

void nf_net_frame(nk_proc_t *p)
{
}

bool NFWebFormPresent(const char *title, const char *prompt, const char *link, NFWebFormDone done, void *ctx)
{
    return false;
}

void NFWebFormDismiss(void)
{
}

bool NFWebFormAddress(char *out, size_t n)
{
    return false;
}

void nf_net_proc_suspend(nk_proc_t *p)
{
}

void nf_net_proc_gone(nk_proc_t *p)
{
}

#endif
