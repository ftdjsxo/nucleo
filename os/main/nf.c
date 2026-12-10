/*
 * NucleoFoundation (Nucleo/NucleoFoundation.h): oggetti, thread, notifiche, file, dati, preferenze
 *
 * Il codice di un'app .par gira solo quando il suo processo e' in RAM: i lavori, i timer e le notifiche
 * ricordano il processo che li ha chiesti e lo rimettono "corrente" (par.c) mentre girano, cosi'
 * malloc e NFAlloc vanno nella sua zona. Un processo che va nello swap aspetta prima che i suoi lavori
 * finiscano (par.c); timer e notifiche per un processo che non e' in RAM si saltano.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/semphr.h"
#include "library.h"
#include "media.h"
#include "nk.h"
#include "runloop.h"

static const char *TAG = "nf";

/* ---------------------------------------------------------------- oggetti */

const NFClass kNFObject = { "NFObject", NULL, sizeof(NFObject), NULL, NULL };

void *NFAlloc(const NFClass *cls)
{
    NFObject *o = nk_calloc(1, cls->size);
    if (!o) {
        return NULL;
    }
    o->isa = cls;
    o->refs = 1;
    for (const NFClass *c = cls; c; c = c->super) {
        if (c->init) {
            c->init(o);                 /* la prima init trovata chiama quelle delle super */
            break;
        }
    }
    return o;
}

void *NFRetain(void *obj)
{
    if (obj) {
        __atomic_add_fetch(&((NFObject *) obj)->refs, 1, __ATOMIC_ACQ_REL);
    }
    return obj;
}

void NFRelease(void *obj)
{
    NFObject *o = obj;
    if (!o || __atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL) > 0) {
        return;
    }
    for (const NFClass *c = o->isa; c; c = c->super) {
        if (c->dealloc) {
            c->dealloc(o);
            break;
        }
    }
    nk_free(o);
}

bool NFIsKindOf(const void *obj, const NFClass *cls)
{
    for (const NFClass *c = obj ? ((const NFObject *) obj)->isa : NULL; c; c = c->super) {
        if (c == cls) {
            return true;
        }
    }
    return false;
}

const char *NFClassName(const void *obj)
{
    return obj ? ((const NFObject *) obj)->isa->name : "nil";
}

/* ---------------------------------------------------------------- thread */

static TaskHandle_t s_main;

typedef struct {
    NFBlock fn, done;
    void *ctx;
    nk_proc_t *proc;
} job_t;

static void run_done(void *data)
{
    const job_t *j = data;
    if (!j->proc || nk_proc_alive(j->proc)) {
        nk_proc_t *prev = nk_set_current(j->proc);
        j->done(j->ctx);
        nk_set_current(prev);
    }
}

static void run_job(void *data)
{
    const job_t *j = data;
    if (j->proc && !nk_proc_alive(j->proc)) {
        return;                         /* il processo non c'e' piu' */
    }
    nk_proc_t *prev = nk_set_current(j->proc);
    j->fn(j->ctx);
    nk_set_current(prev);
    if (j->done) {
        rl_main_async(run_done, j, sizeof(*j));
    }
}

static bool post(qos_t q, bool main, NFBlock fn, NFBlock done, void *ctx)
{
    const job_t j = { fn, done, ctx, nk_current() };
    return main ? rl_main_async(run_job, &j, sizeof(j)) : rl_async(q, run_job, &j, sizeof(j));
}

static bool main_dispatch(NFBlock fn, void *ctx)
{
    return post(QOS_UTILITY, true, fn, NULL, ctx);
}

static bool util_dispatch(NFBlock fn, void *ctx)
{
    return post(QOS_UTILITY, false, fn, NULL, ctx);
}

static bool back_dispatch(NFBlock fn, void *ctx)
{
    return post(QOS_BACKGROUND, false, fn, NULL, ctx);
}

static bool util_then(NFBlock fn, NFBlock done, void *ctx)
{
    return post(QOS_UTILITY, false, fn, done, ctx);
}

static bool back_then(NFBlock fn, NFBlock done, void *ctx)
{
    return post(QOS_BACKGROUND, false, fn, done, ctx);
}

static bool main_then(NFBlock fn, NFBlock done, void *ctx)
{
    return post(QOS_UTILITY, true, fn, done, ctx);
}

/* timer del thread principale: si controllano a ogni frame */
#define TIMERS 16
static struct {
    int64_t due;
    NFBlock fn;
    void *ctx;
    nk_proc_t *proc;
} s_timers[TIMERS];
static portMUX_TYPE s_tlock = portMUX_INITIALIZER_UNLOCKED;

static bool after(uint32_t ms, NFBlock fn, void *ctx)
{
    bool ok = false;
    portENTER_CRITICAL(&s_tlock);
    for (int i = 0; i < TIMERS && !ok; i++) {
        if (!s_timers[i].fn) {
            s_timers[i].due = esp_timer_get_time() + (int64_t) ms * 1000;
            s_timers[i].fn = fn;
            s_timers[i].ctx = ctx;
            s_timers[i].proc = nk_current();
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_tlock);
    return ok;
}

static bool other_after(uint32_t ms, NFBlock fn, void *ctx)
{
    (void) ms;
    return util_dispatch(fn, ctx);  /* fuori dal thread principale: niente attese, subito in coda */
}

static bool is_main(void)
{
    return s_main && xTaskGetCurrentTaskHandle() == s_main;
}

static bool not_main(void)
{
    return !is_main();
}

const NFThread NFMainThread = { "main", main_dispatch, after, main_then, is_main };
const NFThread NFUtilityThread = { "utility", util_dispatch, other_after, util_then, not_main };
const NFThread NFBackgroundThread = { "background", back_dispatch, other_after, back_then, not_main };

void nf_tick(float now)
{
    (void) now;
    if (!s_main) {
        s_main = xTaskGetCurrentTaskHandle();
    }
    const int64_t t = esp_timer_get_time();
    for (int i = 0; i < TIMERS; i++) {
        NFBlock fn = NULL;
        void *ctx = NULL;
        nk_proc_t *p = NULL;
        portENTER_CRITICAL(&s_tlock);
        if (s_timers[i].fn && t >= s_timers[i].due) {
            fn = s_timers[i].fn;
            ctx = s_timers[i].ctx;
            p = s_timers[i].proc;
            s_timers[i].fn = NULL;
        }
        portEXIT_CRITICAL(&s_tlock);
        if (fn && (!p || nk_proc_alive(p))) {
            nk_proc_t *prev = nk_set_current(p);
            fn(ctx);
            nk_set_current(prev);
        }
    }
}

/* ---------------------------------------------------------------- notifiche */

#define OBSERVERS 24
static struct {
    char name[24];
    NFObserverFn fn;
    void *ctx;
    nk_proc_t *proc;
} s_obs[OBSERVERS];

void NFNotificationObserve(const char *name, NFObserverFn fn, void *ctx)
{
    for (int i = 0; i < OBSERVERS; i++) {
        if (!s_obs[i].fn) {
            snprintf(s_obs[i].name, sizeof(s_obs[i].name), "%s", name);
            s_obs[i].fn = fn;
            s_obs[i].ctx = ctx;
            s_obs[i].proc = nk_current();
            return;
        }
    }
    ESP_LOGW(TAG, "troppi osservatori");
}

void NFNotificationRemove(NFObserverFn fn, void *ctx)
{
    for (int i = 0; i < OBSERVERS; i++) {
        if (s_obs[i].fn == fn && s_obs[i].ctx == ctx) {
            s_obs[i].fn = NULL;
        }
    }
}

typedef struct {
    char name[24];
    void *object;
} note_t;

static void deliver(void *data)
{
    const note_t *n = data;
    for (int i = 0; i < OBSERVERS; i++) {
        if (s_obs[i].fn && !strcmp(s_obs[i].name, n->name) && (!s_obs[i].proc || nk_proc_alive(s_obs[i].proc))) {
            nk_proc_t *prev = nk_set_current(s_obs[i].proc);
            s_obs[i].fn(n->name, n->object, s_obs[i].ctx);
            nk_set_current(prev);
        }
    }
}

void NFNotificationPost(const char *name, void *object)
{
    note_t n = { .object = object };
    snprintf(n.name, sizeof(n.name), "%s", name);
    if (is_main()) {
        deliver(&n);
    } else {
        rl_main_async(deliver, &n, sizeof(n));
    }
}

void nf_post_system(const char *name, void *object)
{
    NFNotificationPost(name, object);
}

/* ---------------------------------------------------------------- file */

bool NFFileExists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

bool NFFileGetInfo(const char *path, NFFileInfo *out)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    out->size = (uint32_t) st.st_size;
    out->modified = (uint32_t) st.st_mtime;
    out->directory = S_ISDIR(st.st_mode);
    return true;
}

int NFFileListDirectory(const char *dir, bool (*fn)(const char *name, const NFFileInfo *info, void *ctx), void *ctx)
{
    DIR *d = opendir(dir);
    if (!d) {
        return -1;
    }
    char *path = malloc(300);
    int n = 0;
    struct dirent *e;
    while (path && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        NFFileInfo info = { .directory = e->d_type == DT_DIR };
        snprintf(path, 300, "%s/%s", dir, e->d_name);
        NFFileGetInfo(path, &info);
        n++;
        if (!fn(e->d_name, &info, ctx)) {
            break;
        }
    }
    free(path);
    closedir(d);
    return n;
}

bool NFFileMakeDirectory(const char *path)
{
    return mkdir(path, 0775) == 0 || errno == EEXIST;
}

bool NFFileRemove(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }
    DIR *d = opendir(path);
    char *sub = malloc(300);
    bool ok = d && sub;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        snprintf(sub, 300, "%s/%s", path, e->d_name);
        ok = NFFileRemove(sub);
    }
    if (d) {
        closedir(d);
    }
    free(sub);
    return ok && rmdir(path) == 0;
}

bool NFFileMove(const char *from, const char *to)
{
    return rename(from, to) == 0;
}

static bool copy_file(const char *from, const char *to)
{
    const int in = open(from, O_RDONLY);
    if (in < 0) {
        return false;
    }
    const int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    uint8_t *buf = heap_caps_malloc(2048, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    bool ok = out >= 0 && buf;
    while (ok) {
        const int n = read(in, buf, 2048);
        if (n <= 0) {
            ok = n == 0;
            break;
        }
        ok = write(out, buf, n) == n;
    }
    heap_caps_free(buf);
    close(in);
    if (out >= 0) {
        close(out);
    }
    if (!ok) {
        unlink(to);
    }
    return ok;
}

bool NFFileCopy(const char *from, const char *to)
{
    struct stat st;
    if (stat(from, &st) != 0 || NFFileExists(to)) {
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        return copy_file(from, to);
    }
    if (!NFFileMakeDirectory(to)) {
        return false;
    }
    DIR *d = opendir(from);
    char *a = malloc(300), *b = malloc(300);
    bool ok = d && a && b;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        snprintf(a, 300, "%s/%s", from, e->d_name);
        snprintf(b, 300, "%s/%s", to, e->d_name);
        ok = NFFileCopy(a, b);
    }
    if (d) {
        closedir(d);
    }
    free(a);
    free(b);
    return ok;
}

const char *NFPathName(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

const char *NFPathExtension(const char *path)
{
    const char *n = NFPathName(path);
    const char *d = strrchr(n, '.');
    return d && d != n ? d + 1 : "";
}

/* ---------------------------------------------------------------- dati */

struct NFData {
    NFObject obj;
    uint8_t *bytes;                     /* RAM del sistema: spostabile, parcheggiata nello swap */
    size_t length, cap;
    swap_parked_t pk;
    bool parked;
    nk_proc_t *owner;
    NFData *next;
};

static void data_dealloc(void *self)
{
    NFData *d = self;
    nk_data_unlink(d);
    if (d->parked) {
        swap_drop(d->pk.id);
    }
    heap_caps_free(d->bytes);
}

static const NFClass kNFData = { "NFData", &kNFObject, sizeof(NFData), NULL, data_dealloc };

NFData *NFDataCreate(size_t length)
{
    /* l'oggetto nella RAM del sistema, non nella zona: il sistema lo ritrova sempre (par.c) */
    nk_proc_t *owner = nk_set_current(NULL);
    NFData *d = NFAlloc(&kNFData);
    nk_set_current(owner);
    if (!d) {
        return NULL;
    }
    d->cap = length ? length : 16;
    d->bytes = heap_caps_calloc(1, d->cap, MALLOC_CAP_8BIT);
    if (!d->bytes) {
        heap_caps_free(d);              /* non e' ancora nella lista: si libera e basta */
        return NULL;
    }
    d->length = length;
    d->owner = owner;
    nk_data_link(d);
    return d;
}

/* il processo si chiude: via i dati anche se qualcuno li tiene ancora */
void nf_data_destroy(NFData *d)
{
    data_dealloc(d);
    heap_caps_free(d);
}

NFData *NFDataCreateWithContentsOfFile(const char *path, size_t max)
{
    struct stat st;
    if (stat(path, &st) != 0 || (max && (size_t) st.st_size > max)) {
        return NULL;
    }
    NFData *d = NFDataCreate((size_t) st.st_size);
    if (!d) {
        return NULL;
    }
    const int fd = open(path, O_RDONLY);
    size_t got = 0;
    while (fd >= 0 && got < d->length) {
        const int n = read(fd, d->bytes + got, d->length - got > 4096 ? 4096 : d->length - got);
        if (n <= 0) {
            break;
        }
        got += (size_t) n;
    }
    if (fd >= 0) {
        close(fd);
    }
    if (got != d->length) {
        NFRelease(d);
        return NULL;
    }
    return d;
}

size_t NFDataLength(const NFData *d)
{
    return d ? d->length : 0;
}

size_t nf_data_bytes_size(const NFData *d)
{
    return d ? d->cap : 0;
}

bool NFDataSetLength(NFData *d, size_t length)
{
    if (!d || d->parked) {
        return false;
    }
    if (length > d->cap) {
        size_t cap = d->cap;
        while (cap < length) {
            cap = cap * 3 / 2 + 64;
        }
        uint8_t *b = heap_caps_realloc(d->bytes, cap, MALLOC_CAP_8BIT);
        if (!b) {
            return false;
        }
        memset(b + d->cap, 0, cap - d->cap);
        d->bytes = b;
        d->cap = cap;
    }
    d->length = length;
    return true;
}

void *NFDataBytes(NFData *d)
{
    return d && !d->parked ? d->bytes : NULL;
}

bool NFDataWriteToFile(NFData *d, const char *path)
{
    if (!d || d->parked) {
        return false;
    }
    /* prima un file accanto, poi lo scambio: un'interruzione non lascia un file a meta' */
    char tmp[200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd < 0) {
        return false;
    }
    size_t put = 0;
    while (put < d->length) {
        const int n = write(fd, d->bytes + put, d->length - put > 4096 ? 4096 : d->length - put);
        if (n <= 0) {
            break;
        }
        put += (size_t) n;
    }
    const bool ok = put == d->length && fsync(fd) == 0;
    close(fd);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(path);
    return rename(tmp, path) == 0;
}

/* parcheggio di tutti i dati di un processo (par.c, da un lavoratore) */
bool nf_data_park(NFData *d)
{
    if (d->parked || !d->bytes) {
        return true;
    }
    if (!swap_park((void **) &d->bytes, d->cap, MALLOC_CAP_8BIT, &d->pk)) {
        return false;
    }
    d->parked = true;
    return true;
}

bool nf_data_unpark(NFData *d)
{
    if (!d->parked) {
        return true;
    }
    const bool ok = swap_unpark((void **) &d->bytes, &d->pk);
    d->parked = false;
    if (!ok) {
        /* persi (scheda tolta): il blocco torna vuoto, l'app lo vede a zero */
        d->bytes = heap_caps_calloc(1, d->cap, MALLOC_CAP_8BIT);
        d->length = 0;
    }
    return ok;
}

NFData *nf_data_next(NFData *d)
{
    return d->next;
}

void nf_data_set_next(NFData *d, NFData *n)
{
    d->next = n;
}

nk_proc_t *nf_data_owner(const NFData *d)
{
    return d->owner;
}

/* ---------------------------------------------------------------- preferenze */

/*
 * Con la microSD le preferenze di un'app stanno in /Library/<App>/<App>.state: righe "chiave=valore" (a
 * capo e barra rovesciata scritti \n e \\), in chiaro o cifrato come sceglie l'app (NFDefaultsSetProtection),
 * come le user defaults di iOS. Il file si legge una volta quando l'app lo chiede e resta in RAM; ogni
 * modifica si scrive in background (NFUtilityThread): la UI non aspetta mai la scheda. Una chiave che il
 * .state non ha ancora si cerca nella flash, dove stanno le preferenze di prima della scheda (e dove vanno
 * quando la scheda non c'e').
 */
#define STATE_MAX 2048

static struct {
    SemaphoreHandle_t mx;
    char app[24];
    char *text;                         /* il .state in RAM: righe "chiave=valore\n" */
    size_t len;
    bool loaded;
    bool encrypted;
} D;

static const char *app_name(void)
{
    return nk_current() ? nk_proc_name(nk_current()) : "System";
}

static void d_lock(void)
{
    if (!D.mx) {
        D.mx = xSemaphoreCreateRecursiveMutex();
    }
    xSemaphoreTakeRecursive(D.mx, portMAX_DELAY);
}

static void d_unlock(void)
{
    xSemaphoreGiveRecursive(D.mx);
}

/* il .state dell'app di adesso in RAM (sotto d_lock); false senza scheda */
static bool state_load(void)
{
    if (!lib_ready()) {
        return false;
    }
    const char *app = app_name();
    if (D.loaded && !strcmp(D.app, app)) {
        return true;
    }
    free(D.text);
    D.text = calloc(1, STATE_MAX + 1);
    D.len = 0;
    D.loaded = false;
    D.encrypted = false;
    if (!D.text) {
        return false;
    }
    snprintf(D.app, sizeof(D.app), "%s", app);
    char name[40];
    snprintf(name, sizeof(name), "%s.state", app);
    const int n = lib_read(app, name, 0, D.text, STATE_MAX);
    D.len = n > 0 ? (size_t) n : 0;
    D.text[D.len] = 0;
    D.loaded = true;
    return true;
}

/* il valore della chiave (gia' senza i caratteri di fuga); false se il .state non ce l'ha */
static bool state_get(const char *key, char *out, size_t n)
{
    const size_t kl = strlen(key);
    for (const char *l = D.text; l && *l;) {
        const char *e = strchr(l, '\n');
        const size_t ll = e ? (size_t) (e - l) : strlen(l);
        if (ll > kl && !strncmp(l, key, kl) && l[kl] == '=') {
            size_t o = 0;
            for (const char *v = l + kl + 1; v < l + ll && o + 1 < n; v++) {
                if (*v == '\\' && v + 1 < l + ll) {
                    v++;
                    out[o++] = *v == 'n' ? '\n' : *v;
                } else {
                    out[o++] = *v;
                }
            }
            out[o] = 0;
            return true;
        }
        l = e ? e + 1 : NULL;
    }
    return false;
}

typedef struct {
    char app[24];
    char *text;
    size_t len;
    bool encrypted;
} state_save_t;

static void state_save_job(void *data)
{
    const state_save_t *j = data;
    char name[40];
    snprintf(name, sizeof(name), "%s.state", j->app);
    if (!lib_write(j->app, name, j->text, j->len, j->encrypted)) {
        ESP_LOGW(TAG, "%s: preferenze non scritte sulla scheda", j->app);
    }
    free(j->text);
}

/* scrive la chiave nel .state in RAM e lo salva in background */
static bool state_set(const char *key, const char *val)
{
    if (!state_load()) {
        return false;
    }
    char *nt = calloc(1, STATE_MAX + 1);
    if (!nt) {
        return false;
    }
    size_t o = 0;
    const size_t kl = strlen(key);
    for (const char *l = D.text; *l;) {
        const char *e = strchr(l, '\n');
        const size_t ll = e ? (size_t) (e - l) + 1 : strlen(l);
        if (!(ll > kl && !strncmp(l, key, kl) && l[kl] == '=') && o + ll <= STATE_MAX) {
            memcpy(nt + o, l, ll);
            o += ll;
        }
        l += ll;
    }
    if (o && nt[o - 1] != '\n' && o < STATE_MAX) {
        nt[o++] = '\n';
    }
    /* la riga nuova, con i caratteri di fuga */
    char line[256];
    size_t k = (size_t) snprintf(line, sizeof(line), "%s=", key);
    for (const char *v = val; *v && k + 3 < sizeof(line); v++) {
        if (*v == '\n' || *v == '\\') {
            line[k++] = '\\';
            line[k++] = *v == '\n' ? 'n' : '\\';
        } else {
            line[k++] = *v;
        }
    }
    line[k++] = '\n';
    if (o + k > STATE_MAX) {
        free(nt);
        return false;
    }
    memcpy(nt + o, line, k);
    o += k;
    nt[o] = 0;
    if (D.len == o && !memcmp(D.text, nt, o)) {
        free(nt);                       /* uguale: niente da scrivere */
        return true;
    }
    free(D.text);
    D.text = nt;
    D.len = o;
    state_save_t j = { .len = o, .encrypted = D.encrypted, .text = malloc(o + 1) };
    snprintf(j.app, sizeof(j.app), "%s", D.app);
    if (j.text) {
        memcpy(j.text, nt, o + 1);
        if (!rl_async(QOS_UTILITY, state_save_job, &j, sizeof(j))) {
            free(j.text);
        }
    }
    return true;
}

static bool defaults_open(nvs_handle_t *h)
{
    /* uno spazio NVS per app: "nd" e un hash del nome */
    const char *name = app_name();
    uint32_t x = 2166136261u;
    for (const char *s = name; *s; s++) {
        x = (x ^ (uint8_t) *s) * 16777619u;
    }
    char ns[12];
    snprintf(ns, sizeof(ns), "nd%08lx", (unsigned long) x);
    return nvs_open(ns, NVS_READWRITE, h) == ESP_OK;
}

static bool nvs_string(const char *key, char *out, size_t n)
{
    nvs_handle_t h;
    bool ok = false;
    if (defaults_open(&h)) {
        size_t len = n;
        ok = nvs_get_str(h, key, out, &len) == ESP_OK;
        if (!ok) {
            int32_t v;
            if (nvs_get_i32(h, key, &v) == ESP_OK) {
                snprintf(out, n, "%ld", (long) v);
                ok = true;
            }
        }
        nvs_close(h);
    }
    return ok;
}

void NFDefaultsSetProtection(NFLibraryProtection p)
{
    d_lock();
    if (state_load()) {
        D.encrypted = p == NFLibraryEncrypted;
    }
    d_unlock();
}

bool NFDefaultsString(const char *key, char *out, size_t n)
{
    if (!n) {
        return false;
    }
    d_lock();
    const bool ok = state_load() && state_get(key, out, n);
    d_unlock();
    return ok || nvs_string(key, out, n);
}

int32_t NFDefaultsInt(const char *key, int32_t def)
{
    char b[16];
    if (!NFDefaultsString(key, b, sizeof(b))) {
        return def;
    }
    char *end = NULL;
    const long v = strtol(b, &end, 10);
    return end && end != b ? (int32_t) v : def;
}

void NFDefaultsSetString(const char *key, const char *v)
{
    d_lock();
    const bool done = state_set(key, v ? v : "");
    d_unlock();
    if (done) {
        return;
    }
    nvs_handle_t h;
    if (defaults_open(&h)) {
        char cur[96];
        size_t cl = sizeof(cur);
        /* uguale: niente scrittura nella flash (ferma la cache di tutti e due i core, la UI salta) */
        if (nvs_get_str(h, key, cur, &cl) != ESP_OK || strcmp(cur, v)) {
            nvs_set_str(h, key, v);
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

void NFDefaultsSetInt(const char *key, int32_t v)
{
    char b[16];
    snprintf(b, sizeof(b), "%ld", (long) v);
    d_lock();
    const bool done = state_set(key, b);
    d_unlock();
    if (done) {
        return;
    }
    nvs_handle_t h;
    if (defaults_open(&h)) {
        int32_t cur;
        if (nvs_get_i32(h, key, &cur) != ESP_OK || cur != v) {
            nvs_set_i32(h, key, v);
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

/* ---------------------------------------------------------------- Library */

bool NFLibraryAvailable(void)
{
    return lib_ready();
}

bool NFLibraryWrite(const char *name, const void *data, size_t n, NFLibraryProtection p)
{
    return lib_write(app_name(), name, data, n, p == NFLibraryEncrypted);
}

bool NFLibraryAppend(const char *name, const void *data, size_t n)
{
    return lib_append(app_name(), name, data, n);
}

int NFLibraryRead(const char *name, uint32_t offset, void *dst, size_t n)
{
    return lib_read(app_name(), name, offset, dst, n);
}

int32_t NFLibrarySize(const char *name)
{
    return lib_size(app_name(), name);
}

bool NFLibraryRemove(const char *name)
{
    return lib_remove(app_name(), name);
}

/* ---------------------------------------------------------------- portachiavi */

/* i segreti dell'app nella flash: uno spazio NVS suo ("nk" e l'hash del nome), mai sulla scheda */
static bool keychain_open(nvs_handle_t *h)
{
    const char *name = app_name();
    uint32_t x = 2166136261u;
    for (const char *s = name; *s; s++) {
        x = (x ^ (uint8_t) *s) * 16777619u;
    }
    char ns[12];
    snprintf(ns, sizeof(ns), "nk%08lx", (unsigned long) x);
    return nvs_open(ns, NVS_READWRITE, h) == ESP_OK;
}

bool NFKeychainGet(const char *key, char *out, size_t n)
{
    nvs_handle_t h;
    bool ok = false;
    if (n && keychain_open(&h)) {
        size_t len = n;
        ok = nvs_get_str(h, key, out, &len) == ESP_OK;
        nvs_close(h);
    }
    return ok;
}

bool NFKeychainSet(const char *key, const char *v)
{
    nvs_handle_t h;
    if (!keychain_open(&h)) {
        return false;
    }
    bool ok;
    if (!v || !v[0]) {
        const esp_err_t e = nvs_erase_key(h, key);
        ok = e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND;
    } else {
        size_t cl = 0;
        /* uguale: niente scrittura (la flash ferma la UI) */
        const esp_err_t g = nvs_get_str(h, key, NULL, &cl);
        ok = false;
        if (g == ESP_OK && cl == strlen(v) + 1) {
            char *c = malloc(cl);
            if (c) {
                size_t l2 = cl;
                ok = nvs_get_str(h, key, c, &l2) == ESP_OK && !strcmp(c, v);
                free(c);
            }
        }
        if (!ok) {
            ok = nvs_set_str(h, key, v) == ESP_OK;
        }
    }
    ok = nvs_commit(h) == ESP_OK && ok;
    nvs_close(h);
    return ok;
}

/* ---------------------------------------------------------------- testo */

size_t NFTextToASCII(const char *in, size_t len, char *out, size_t n)
{
    if (!n) {
        return 0;
    }
    return media_fold_text(in, len, out, n);
}

/* ---------------------------------------------------------------- varie */

size_t NFMemoryAvailable(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
}

int64_t NFTimeMicros(void)
{
    return esp_timer_get_time();
}

void NFLog(const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    ESP_LOGI(nk_current() ? nk_proc_name(nk_current()) : "app", "%s", b);
}

void nf_init(void)
{
}
