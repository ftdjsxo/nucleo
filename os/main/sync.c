/*
 * Nucleo - server della sincronizzazione (vedi sync.h)
 *
 * Gira sul task di esp_http_server (core 0, priorita' bassa): la UI non lo sente. I file
 * arrivano in un file temporaneo nella cartella di destinazione e prendono il loro nome solo
 * a caricamento finito, cosi' la libreria non vede mai un file a meta'. Dopo ogni modifica
 * la libreria si rilegge, una volta sola anche se arrivano dieci file di fila.
 */
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "media.h"
#include "storage.h"
#include "net.h"
#include "apps.h"
#include "web_assets.h"
#include "spotify.h"
#include "speaker.h"
#include "sync.h"

static const char *TAG = "sync";

#define PATH_LEN 256
#define CHUNK (16 * 1024)

static struct {
    httpd_handle_t srv;
    portMUX_TYPE lock;
    sync_activity_t act;
    TimerHandle_t rescan;
} S = { .lock = portMUX_INITIALIZER_UNLOCKED };

/* ---------------------------------------------------------------- utilita' */

static void touch_activity(void)
{
    portENTER_CRITICAL(&S.lock);
    S.act.last_request = esp_timer_get_time() / 1e6f;
    portEXIT_CRITICAL(&S.lock);
}

static void rescan_cb(TimerHandle_t t)
{
    (void) t;
    media_rescan();
}

static void library_changed(void)
{
    if (S.rescan) {
        xTimerReset(S.rescan, 0);
    }
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1));
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
            *o++ = (char) (hexval(p[1]) * 16 + hexval(p[2]));
            p += 2;
        } else if (*p == '+') {
            *o++ = ' ';
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

/* parametro della query, decodificato; false se manca */
static bool query(httpd_req_t *req, const char *key, char *out, size_t n)
{
    const size_t ql = httpd_req_get_url_query_len(req) + 1;
    if (ql <= 1 || ql > 1024) {
        return false;
    }
    char *q = malloc(ql);
    bool ok = q && httpd_req_get_url_query_str(req, q, ql) == ESP_OK && httpd_query_key_value(q, key, out, n) == ESP_OK;
    free(q);
    if (ok) {
        url_decode(out);
    }
    return ok;
}

/* percorso della scheda dal parametro: assoluto, senza "..", senza barre rovesciate */
static bool sd_path(httpd_req_t *req, const char *key, char *full, size_t n)
{
    char p[PATH_LEN];
    if (!query(req, key, p, sizeof(p)) || p[0] != '/' || strstr(p, "..") || strchr(p, '\\')) {
        return false;
    }
    size_t l = strlen(p);
    while (l > 1 && p[l - 1] == '/') {
        p[--l] = 0;
    }
    return snprintf(full, n, "%s%s", SD_ROOT, strcmp(p, "/") ? p : "") < (int) n;
}

static esp_err_t send_json_status(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg)
{
    char b[160];
    snprintf(b, sizeof(b), "{\"error\":\"%s\"}", msg);
    return send_json_status(req, status, b);
}

/*
 * Un PUT rifiutato prima di leggere il corpo: se il server risponde e chiude mentre il browser sta
 * ancora mandando, il browser vede un errore di rete invece della risposta. Fino a 4 MB si legge e si
 * butta il resto; oltre si chiude la connessione dopo la risposta (la webapp controlla prima spazio e
 * conflitti, quindi qui ci si arriva di rado).
 */
static esp_err_t fail_put(httpd_req_t *req, const char *status, const char *msg)
{
    size_t left = req->content_len;
    if (left <= 4 * 1024 * 1024) {
        char buf[512];
        while (left > 0) {
            const int r = httpd_req_recv(req, buf, left < sizeof(buf) ? left : sizeof(buf));
            if (r <= 0) {
                break;
            }
            left -= r;
        }
    }
    if (left > 0) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    return fail(req, status, msg);
}

static esp_err_t ok(httpd_req_t *req)
{
    return send_json_status(req, "200 OK", "{\"ok\":true}");
}

/* JSON a pezzi: si manda appena il buffer si riempie */
typedef struct {
    httpd_req_t *req;
    char b[1024];
    size_t n;
} jw_t;

static void jw_flush(jw_t *w)
{
    if (w->n) {
        httpd_resp_send_chunk(w->req, w->b, w->n);
        w->n = 0;
    }
}

static void jw_raw(jw_t *w, const char *s)
{
    while (*s) {
        if (w->n == sizeof(w->b)) {
            jw_flush(w);
        }
        w->b[w->n++] = *s++;
    }
}

static void jw_fmt(jw_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jw_fmt(jw_t *w, const char *fmt, ...)
{
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    jw_raw(w, t);
}

static void jw_str(jw_t *w, const char *s)
{
    jw_raw(w, "\"");
    for (; *s; s++) {
        char e[8];
        const unsigned char c = (unsigned char) *s;
        if (c == '"' || c == '\\') {
            e[0] = '\\';
            e[1] = (char) c;
            e[2] = 0;
        } else if (c < 0x20) {
            snprintf(e, sizeof(e), "\\u%04x", c);
        } else {
            e[0] = (char) c;
            e[1] = 0;
        }
        jw_raw(w, e);
    }
    jw_raw(w, "\"");
}

static void jw_begin(jw_t *w, httpd_req_t *req)
{
    w->req = req;
    w->n = 0;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static esp_err_t jw_end(jw_t *w)
{
    jw_flush(w);
    return httpd_resp_send_chunk(w->req, NULL, 0);
}

static bool mkdirs(const char *full)
{
    char p[PATH_LEN + 8];
    snprintf(p, sizeof(p), "%s", full);
    for (char *s = p + strlen(SD_ROOT) + 1; *s; s++) {
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0775);
            *s = '/';
        }
    }
    struct stat st;
    return mkdir(p, 0775) == 0 || (stat(p, &st) == 0 && S_ISDIR(st.st_mode));
}

static bool rm_rf(const char *full, int depth)
{
    struct stat st;
    if (stat(full, &st) != 0) {
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(full) == 0;
    }
    if (depth > 8) {
        return false;
    }
    DIR *d = opendir(full);
    if (!d) {
        return false;
    }
    char *child = malloc(PATH_LEN + 8);
    struct dirent *e;
    bool good = child != NULL;
    while (good && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        snprintf(child, PATH_LEN + 8, "%s/%s", full, e->d_name);
        good = rm_rf(child, depth + 1);
    }
    closedir(d);
    free(child);
    return good && rmdir(full) == 0;
}

static const char *mime_of(const char *p)
{
    const char *dot = strrchr(p, '.');
    static const char *const T[][2] = {
        { ".html", "text/html; charset=utf-8" }, { ".js", "text/javascript; charset=utf-8" },
        { ".css", "text/css; charset=utf-8" }, { ".json", "application/json" }, { ".txt", "text/plain; charset=utf-8" },
        { ".svg", "image/svg+xml" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
        { ".mp3", "audio/mpeg" }, { ".mp4", "video/mp4" }, { ".ttf", "font/ttf" }, { ".woff2", "font/woff2" },
        { ".ico", "image/x-icon" },
    };
    for (size_t i = 0; dot && i < sizeof(T) / sizeof(T[0]); i++) {
        if (!strcasecmp(dot, T[i][0])) {
            return T[i][1];
        }
    }
    return "application/octet-stream";
}

static void sd_space(uint64_t *total, uint64_t *free_b)
{
    *total = *free_b = 0;
    if (storage_state() == SD_READY) {
        esp_vfs_fat_info(SD_ROOT, total, free_b);
    }
}

/* ---------------------------------------------------------------- API */

static esp_err_t h_info(httpd_req_t *req)
{
    touch_activity();
    /* la scheda non ha un orologio: l'ora la porta il browser (?now=secondi unix), per le date dei file */
    char now[16];
    if (query(req, "now", now, sizeof(now))) {
        const long long t = atoll(now);
        if (t > 1600000000LL && time(NULL) < 1600000000) {
            const struct timeval tv = { .tv_sec = (time_t) t };
            settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "ora dal browser: %lld", t);
        }
    }
    net_info_t ni;
    net_info(&ni);
    uint64_t total, free_b;
    sd_space(&total, &free_b);
    static const char *const MODES[] = { "off", "starting", "ap", "sta", "eth", "failed", "stopping" };
    static const char *const SD[] = { "pending", "ready", "absent", "ejecting", "ejected" };
    jw_t *w = malloc(sizeof(jw_t));
    if (!w) {
        return fail(req, "500 Internal Server Error", "out of memory");
    }
    jw_begin(w, req);
    jw_fmt(w, "{\"name\":\"Nucleo\",\"fw\":\"0.1\",\"accent\":\"#%06lX\",\"net\":{\"mode\":\"%s\",\"ssid\":",
           (unsigned long) ui_accent_rgb(), MODES[ni.mode]);
    jw_str(w, ni.ssid);
    jw_fmt(w, ",\"ip\":\"%s\"},\"sd\":{\"state\":\"%s\",\"total\":%llu,\"free\":%llu},", ni.ip,
           SD[storage_state()], (unsigned long long) total, (unsigned long long) free_b);
    jw_raw(w, "\"screen\":{\"w\":172,\"h\":320}}");
    const esp_err_t e = jw_end(w);
    free(w);
    return e;
}

static uint32_t file_size(const char *full)
{
    struct stat st;
    return stat(full, &st) == 0 ? (uint32_t) st.st_size : 0;
}

static void lib_list(jw_t *w, int kind)
{
    const int n = kind == 0 ? media_music_count() : (kind == 1 ? media_video_count() : media_photo_count());
    for (int i = 0; i < n; i++) {
        const media_track_t *t = kind == 0 ? media_music(i) : (kind == 1 ? media_video(i) : media_photo(i));
        if (!t) {
            continue;
        }
        jw_raw(w, i ? ",{\"path\":" : "{\"path\":");
        jw_str(w, t->path + strlen(SD_ROOT));
        if (kind != 2) {
            jw_raw(w, ",\"title\":");
            jw_str(w, t->title);
        }
        if (kind == 0) {
            jw_raw(w, ",\"artist\":");
            jw_str(w, t->artist);
            jw_fmt(w, ",\"kbps\":%u", t->kbps);
        }
        if (kind != 2) {
            jw_fmt(w, ",\"duration\":%.1f", (double) t->duration);
        }
        jw_fmt(w, ",\"size\":%lu}", (unsigned long) file_size(t->path));
    }
}

static esp_err_t h_library(httpd_req_t *req)
{
    touch_activity();
    jw_t *w = malloc(sizeof(jw_t));
    if (!w) {
        return fail(req, "500 Internal Server Error", "out of memory");
    }
    jw_begin(w, req);
    jw_fmt(w, "{\"version\":%lu,\"ready\":%s,\"music\":[", (unsigned long) media_library_version(),
           media_library_ready() ? "true" : "false");
    lib_list(w, 0);
    jw_raw(w, "],\"video\":[");
    lib_list(w, 1);
    jw_raw(w, "],\"photos\":[");
    lib_list(w, 2);
    jw_raw(w, "]}");
    const esp_err_t e = jw_end(w);
    free(w);
    return e;
}

static esp_err_t h_list(httpd_req_t *req)
{
    touch_activity();
    char full[PATH_LEN + 8];
    if (!sd_path(req, "path", full, sizeof(full))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    DIR *d = opendir(full);
    if (!d) {
        return fail(req, "404 Not Found", "no such folder");
    }
    jw_t *w = malloc(sizeof(jw_t));
    char *child = malloc(PATH_LEN + 300);
    if (!w || !child) {
        closedir(d);
        free(w);
        free(child);
        return fail(req, "500 Internal Server Error", "out of memory");
    }
    jw_begin(w, req);
    jw_raw(w, "{\"path\":");
    const char *rel = full + strlen(SD_ROOT);
    jw_str(w, rel[0] ? rel : "/");
    jw_raw(w, ",\"entries\":[");
    struct dirent *e;
    bool first = true;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, ".nucleo-upload", 14)) {
            continue;
        }
        snprintf(child, PATH_LEN + 300, "%s/%s", full, e->d_name);
        struct stat st;
        const bool has = stat(child, &st) == 0;
        jw_raw(w, first ? "{\"name\":" : ",{\"name\":");
        first = false;
        jw_str(w, e->d_name);
        jw_fmt(w, ",\"dir\":%s,\"size\":%lu,\"mtime\":%lu}", (has ? S_ISDIR(st.st_mode) : e->d_type == DT_DIR) ? "true" : "false",
               has ? (unsigned long) st.st_size : 0UL, has ? (unsigned long) st.st_mtime : 0UL);
    }
    closedir(d);
    jw_raw(w, "]}");
    const esp_err_t r = jw_end(w);
    free(w);
    free(child);
    return r;
}

static esp_err_t h_get_file(httpd_req_t *req)
{
    touch_activity();
    char full[PATH_LEN + 8], dl[4] = "";
    if (!sd_path(req, "path", full, sizeof(full))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    query(req, "dl", dl, sizeof(dl));
    const int fd = open(full, O_RDONLY);
    if (fd < 0) {
        return fail(req, "404 Not Found", "no such file");
    }
    httpd_resp_set_type(req, mime_of(full));
    char cd[PATH_LEN * 3 + 64];
    if (dl[0] == '1') {
        /* nome del file codificato (RFC 5987): va bene anche con lettere accentate */
        const char *name = strrchr(full, '/') + 1;
        char *o = cd + snprintf(cd, sizeof(cd), "attachment; filename*=UTF-8''");
        for (const unsigned char *p = (const unsigned char *) name; *p && o < cd + sizeof(cd) - 4; p++) {
            if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-._~", *p)) {
                *o++ = (char) *p;
            } else {
                o += sprintf(o, "%%%02X", *p);
            }
        }
        *o = 0;
        httpd_resp_set_hdr(req, "Content-Disposition", cd);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    size_t bl = CHUNK;
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA);
    if (!buf) {
        bl = 4096;
        buf = malloc(bl);
    }
    esp_err_t e = ESP_OK;
    ssize_t r;
    while (buf && (r = read(fd, buf, bl)) > 0) {
        if ((e = httpd_resp_send_chunk(req, (const char *) buf, r)) != ESP_OK) {
            break;
        }
    }
    close(fd);
    free(buf);
    return e == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : e;
}

static esp_err_t h_put_file(httpd_req_t *req)
{
    touch_activity();
    char full[PATH_LEN + 8], ow[4] = "";
    if (!sd_path(req, "path", full, sizeof(full)) || !strcmp(full, SD_ROOT)) {
        return fail_put(req, "400 Bad Request", "bad path");
    }
    if (storage_state() != SD_READY) {
        return fail_put(req, "503 Service Unavailable", "no card");
    }
    query(req, "overwrite", ow, sizeof(ow));
    struct stat st;
    if (stat(full, &st) == 0 && (ow[0] != '1' || S_ISDIR(st.st_mode))) {
        return fail_put(req, "409 Conflict", "already exists");
    }
    uint64_t total, free_b;
    sd_space(&total, &free_b);
    if ((uint64_t) req->content_len + 256 * 1024 > free_b) {
        return fail_put(req, "507 Insufficient Storage", "card full");
    }
    char tmp[PATH_LEN + 32];
    char *slash = strrchr(full, '/');
    *slash = 0;
    const bool dir_ok = mkdirs(full);
    snprintf(tmp, sizeof(tmp), "%s/.nucleo-upload.tmp", full);
    *slash = '/';
    if (!dir_ok) {
        return fail_put(req, "500 Internal Server Error", "cannot create folder");
    }
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_DMA);
    if (fd < 0 || !buf) {
        if (fd >= 0) {
            close(fd);
        }
        free(buf);
        return fail_put(req, "500 Internal Server Error", fd < 0 ? "cannot write" : "out of memory");
    }
    portENTER_CRITICAL(&S.lock);
    S.act.busy = true;
    snprintf(S.act.name, sizeof(S.act.name), "%s", slash + 1);
    S.act.done = 0;
    S.act.total = req->content_len;
    portEXIT_CRITICAL(&S.lock);

    size_t left = req->content_len;
    int timeouts = 0;
    bool good = true;
    while (left > 0) {
        const int r = httpd_req_recv(req, (char *) buf, left < CHUNK ? left : CHUNK);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) {
            continue;
        }
        if (r <= 0) {
            good = false;
            break;
        }
        timeouts = 0;
        if (write(fd, buf, r) != r) {
            good = false;
            break;
        }
        left -= r;
        portENTER_CRITICAL(&S.lock);
        S.act.done += r;
        S.act.last_request = esp_timer_get_time() / 1e6f;
        portEXIT_CRITICAL(&S.lock);
    }
    free(buf);
    good = close(fd) == 0 && good;
    if (good && ow[0] == '1') {
        unlink(full);
    }
    if (good && rename(tmp, full) != 0) {
        good = false;
    }
    if (!good) {
        unlink(tmp);
    }
    portENTER_CRITICAL(&S.lock);
    S.act.busy = false;
    if (good) {
        S.act.files++;
    }
    portEXIT_CRITICAL(&S.lock);
    library_changed();
    if (!good) {
        ESP_LOGW(TAG, "caricamento interrotto: %s", full);
        return fail(req, "500 Internal Server Error", "upload failed");
    }
    ESP_LOGI(TAG, "ricevuto %s (%u byte)", full, (unsigned) req->content_len);
    char b[PATH_LEN + 48];
    snprintf(b, sizeof(b), "{\"ok\":true,\"path\":");
    jw_t *w = malloc(sizeof(jw_t));
    if (!w) {
        return ok(req);
    }
    httpd_resp_set_status(req, "201 Created");
    jw_begin(w, req);
    jw_raw(w, b);
    jw_str(w, full + strlen(SD_ROOT));
    jw_raw(w, "}");
    const esp_err_t e = jw_end(w);
    free(w);
    return e;
}

static esp_err_t h_delete(httpd_req_t *req)
{
    touch_activity();
    char full[PATH_LEN + 8], rec[4] = "";
    if (!sd_path(req, "path", full, sizeof(full)) || !strcmp(full, SD_ROOT)) {
        return fail(req, "400 Bad Request", "bad path");
    }
    query(req, "recursive", rec, sizeof(rec));
    struct stat st;
    if (stat(full, &st) != 0) {
        return fail(req, "404 Not Found", "no such file");
    }
    bool good;
    if (S_ISDIR(st.st_mode)) {
        good = rec[0] == '1' ? rm_rf(full, 0) : rmdir(full) == 0;
    } else {
        good = unlink(full) == 0;
    }
    library_changed();
    if (!good) {
        return fail(req, "409 Conflict", S_ISDIR(st.st_mode) && rec[0] != '1' ? "folder not empty" : "cannot delete");
    }
    portENTER_CRITICAL(&S.lock);
    S.act.deleted++;
    portEXIT_CRITICAL(&S.lock);
    return ok(req);
}

static esp_err_t h_rename(httpd_req_t *req)
{
    touch_activity();
    char from[PATH_LEN + 8], to[PATH_LEN + 8];
    if (!sd_path(req, "from", from, sizeof(from)) || !sd_path(req, "to", to, sizeof(to)) || !strcmp(from, SD_ROOT)) {
        return fail(req, "400 Bad Request", "bad path");
    }
    struct stat st;
    if (!strcasecmp(from, to)) {
        /* solo maiuscole e minuscole: per FAT e' lo stesso nome, si passa da un nome temporaneo */
        char tmp[PATH_LEN + 32];
        snprintf(tmp, sizeof(tmp), "%s.nucleo-rename", from);
        const bool good = strcmp(from, to) == 0 || (rename(from, tmp) == 0 && rename(tmp, to) == 0);
        library_changed();
        return good ? ok(req) : fail(req, "500 Internal Server Error", "cannot rename");
    }
    if (stat(to, &st) == 0) {
        return fail(req, "409 Conflict", "already exists");
    }
    char *slash = strrchr(to, '/');
    *slash = 0;
    mkdirs(to);
    *slash = '/';
    const bool good = rename(from, to) == 0;
    library_changed();
    return good ? ok(req) : fail(req, "500 Internal Server Error", "cannot rename");
}

static esp_err_t h_mkdir(httpd_req_t *req)
{
    touch_activity();
    char full[PATH_LEN + 8];
    if (!sd_path(req, "path", full, sizeof(full)) || !strcmp(full, SD_ROOT)) {
        return fail(req, "400 Bad Request", "bad path");
    }
    return mkdirs(full) ? ok(req) : fail(req, "500 Internal Server Error", "cannot create folder");
}

static esp_err_t h_wifi_get(httpd_req_t *req)
{
    touch_activity();
    char ssid[33];
    net_get_home(ssid);
    net_info_t ni;
    net_info(&ni);
    static const char *const MODES[] = { "off", "starting", "ap", "sta", "eth", "failed", "stopping" };
    jw_t *w = malloc(sizeof(jw_t));
    if (!w) {
        return fail(req, "500 Internal Server Error", "out of memory");
    }
    jw_begin(w, req);
    jw_raw(w, "{\"ssid\":");
    jw_str(w, ssid);
    jw_fmt(w, ",\"mode\":\"%s\"}", MODES[ni.mode]);
    const esp_err_t e = jw_end(w);
    free(w);
    return e;
}

/* valore stringa di una chiave in un JSON piccolo e piatto (con gli escape di base) */
static bool json_str(const char *js, const char *key, char *out, size_t n)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p) {
        return false;
    }
    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < n) {
        if (*p == '\\' && p[1]) {
            p++;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return *p == '"';
}

static esp_err_t h_wifi_post(httpd_req_t *req)
{
    touch_activity();
    if (req->content_len > 512) {
        return fail(req, "400 Bad Request", "too long");
    }
    char body[513];
    int got = 0;
    while (got < (int) req->content_len) {
        const int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            return fail(req, "400 Bad Request", "bad body");
        }
        got += r;
    }
    body[got] = 0;
    char ssid[64] = "", pass[80] = "";
    json_str(body, "ssid", ssid, sizeof(ssid));
    json_str(body, "password", pass, sizeof(pass));
    if (strlen(ssid) > 32 || strlen(pass) > 63 || (pass[0] && strlen(pass) < 8)) {
        return fail(req, "400 Bad Request", "invalid ssid or password");
    }
    return net_set_home(ssid, pass) ? ok(req) : fail(req, "500 Internal Server Error", "cannot save");
}

/* ---------------------------------------------------------------- Spotify */

static esp_err_t read_body(httpd_req_t *req, char *body, size_t n)
{
    if (req->content_len >= n) {
        return ESP_FAIL;
    }
    int got = 0;
    while (got < (int) req->content_len) {
        const int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;
    return ESP_OK;
}

static esp_err_t h_spotify_get(httpd_req_t *req)
{
    touch_activity();
    char cid[64], user[48], product[16];
    bool logged;
    spot_account(cid, user, product, &logged);
    speaker_info_t sp;
    speaker_info(&sp);
    static const char *const SP[] = { "off", "connecting", "ready", "playing", "failed" };
    jw_t *w = malloc(sizeof(jw_t));
    if (!w) {
        return fail(req, "500 Internal Server Error", "out of memory");
    }
    jw_begin(w, req);
    jw_raw(w, "{\"client_id\":");
    jw_str(w, cid);
    jw_fmt(w, ",\"logged_in\":%s,\"user\":", logged ? "true" : "false");
    jw_str(w, user);
    jw_raw(w, ",\"product\":");
    jw_str(w, product);
    jw_fmt(w, ",\"online\":%s,\"error\":\"\",\"speaker\":{\"enabled\":%s,\"logged_in\":%s,\"user\":",
           net_online() ? "true" : "false", sp.available ? "true" : "false", sp.logged_in ? "true" : "false");
    jw_str(w, sp.user);
    jw_fmt(w, ",\"state\":\"%s\",\"error\":", SP[sp.state]);
    jw_str(w, sp.error);
    jw_raw(w, "}}");
    const esp_err_t e = jw_end(w);
    free(w);
    return e;
}

static esp_err_t h_spotify_post(httpd_req_t *req)
{
    touch_activity();
    char *body = malloc(2048);
    char *cid = malloc(64), *rt = malloc(512), *user = malloc(64), *product = malloc(16);
    esp_err_t e;
    if (!body || !cid || !rt || !user || !product || read_body(req, body, 2048) != ESP_OK) {
        e = fail(req, "400 Bad Request", "bad body");
    } else {
        cid[0] = rt[0] = user[0] = product[0] = 0;
        json_str(body, "client_id", cid, 64);
        json_str(body, "refresh_token", rt, 512);
        json_str(body, "user", user, 64);
        json_str(body, "product", product, 16);
        user[47] = 0;
        e = spot_login(cid, rt, user, product) ? ok(req) : fail(req, "400 Bad Request", "missing client_id or refresh_token");
    }
    free(body);
    free(cid);
    free(rt);
    free(user);
    free(product);
    return e;
}

static esp_err_t h_spotify_delete(httpd_req_t *req)
{
    touch_activity();
    spot_logout();
    return ok(req);
}

static esp_err_t h_speaker_post(httpd_req_t *req)
{
    touch_activity();
    speaker_info_t si;
    speaker_info(&si);
    if (!si.available) {
        return fail_put(req, "501 Not Implemented", "the speaker receiver is not in this firmware build");
    }
    char *body = malloc(2048), *tok = malloc(1024), *user = malloc(64);
    esp_err_t e;
    if (!body || !tok || !user || read_body(req, body, 2048) != ESP_OK) {
        e = fail(req, "400 Bad Request", "bad body");
    } else {
        tok[0] = user[0] = 0;
        json_str(body, "access_token", tok, 1024);
        json_str(body, "user", user, 64);
        user[47] = 0;
        e = speaker_login(tok, user) ? ok(req) : fail(req, "400 Bad Request", "missing access_token");
    }
    free(body);
    free(tok);
    free(user);
    return e;
}

static esp_err_t h_speaker_delete(httpd_req_t *req)
{
    touch_activity();
    speaker_logout();
    return ok(req);
}

/* ---------------------------------------------------------------- webapp */

static esp_err_t h_static(httpd_req_t *req)
{
    touch_activity();
    char uri[96];
    snprintf(uri, sizeof(uri), "%.95s", req->uri);
    char *q = strchr(uri, '?');
    if (q) {
        *q = 0;
    }
    /* "/" e "/login" (ritorno dal login di Spotify) sono la webapp */
    if (!strcmp(uri, "/") || !strcmp(uri, "/login")) {
        snprintf(uri, sizeof(uri), "/index.html");
    }
    for (int i = 0; i < web_assets_n; i++) {
        const web_asset_t *a = &web_assets[i];
        if (!strcmp(a->path, uri)) {
            httpd_resp_set_type(req, mime_of(a->path));
            httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
            httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
            return httpd_resp_send(req, (const char *) a->start, a->end - a->start);
        }
    }
    if (!strcmp(uri, "/index.html")) {
        httpd_resp_set_type(req, "text/html");
        return httpd_resp_sendstr(req, "<!doctype html><title>Nucleo</title><body style=\"background:#000;color:#eee;"
                                       "font-family:sans-serif\"><h1>Nucleo</h1><p>The web app is not in this firmware "
                                       "build (os/web was empty).</p>");
    }
    return fail(req, "404 Not Found", "not found");
}

/* ---------------------------------------------------------------- avvio */

bool sync_server_start(void)
{
    if (S.srv) {
        return true;
    }
    if (!S.rescan) {
        S.rescan = xTimerCreate("rescan", pdMS_TO_TICKS(1200), pdFALSE, NULL, rescan_cb);
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 20;
    cfg.stack_size = 8192;
    cfg.core_id = 0;
    cfg.task_priority = 5;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.max_open_sockets = 7;
    const esp_err_t err = httpd_start(&S.srv, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "server non partito: %s (memoria interna libera %u, blocco massimo %u)", esp_err_to_name(err),
                 (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        S.srv = NULL;
        return false;
    }
    const httpd_uri_t U[] = {
        { .uri = "/api/info", .method = HTTP_GET, .handler = h_info },
        { .uri = "/api/library", .method = HTTP_GET, .handler = h_library },
        { .uri = "/api/list", .method = HTTP_GET, .handler = h_list },
        { .uri = "/api/file", .method = HTTP_GET, .handler = h_get_file },
        { .uri = "/api/file", .method = HTTP_PUT, .handler = h_put_file },
        { .uri = "/api/file", .method = HTTP_DELETE, .handler = h_delete },
        { .uri = "/api/rename", .method = HTTP_POST, .handler = h_rename },
        { .uri = "/api/mkdir", .method = HTTP_POST, .handler = h_mkdir },
        { .uri = "/api/wifi", .method = HTTP_GET, .handler = h_wifi_get },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi_post },
        { .uri = "/api/spotify", .method = HTTP_GET, .handler = h_spotify_get },
        { .uri = "/api/spotify", .method = HTTP_POST, .handler = h_spotify_post },
        { .uri = "/api/spotify", .method = HTTP_DELETE, .handler = h_spotify_delete },
        { .uri = "/api/spotify/speaker", .method = HTTP_POST, .handler = h_speaker_post },
        { .uri = "/api/spotify/speaker", .method = HTTP_DELETE, .handler = h_speaker_delete },
        { .uri = "/*", .method = HTTP_GET, .handler = h_static },
    };
    for (size_t i = 0; i < sizeof(U) / sizeof(U[0]); i++) {
        httpd_register_uri_handler(S.srv, &U[i]);
    }
    portENTER_CRITICAL(&S.lock);
    memset(&S.act, 0, sizeof(S.act));
    portEXIT_CRITICAL(&S.lock);
    ESP_LOGI(TAG, "server pronto, webapp: %d file", web_assets_n);
    return true;
}

void sync_server_stop(void)
{
    if (S.srv) {
        httpd_stop(S.srv);
        S.srv = NULL;
    }
}

void sync_activity(sync_activity_t *out)
{
    portENTER_CRITICAL(&S.lock);
    *out = S.act;
    portEXIT_CRITICAL(&S.lock);
}
