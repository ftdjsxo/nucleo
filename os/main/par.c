/*
 * Nucleo SDK - processi e app .par
 *
 * Un .par (os/sdk/tools/mkpar.py) e': intestazione con le entitlement, codice, dati, rilocazioni,
 * import per nome e i loro nomi. Il caricamento:
 *   - il codice va nella IRAM (eseguibile, letta e scritta a parole da 32 bit), nel posto delle app;
 *   - dati, statiche e la memoria di malloc vanno nella zona, un blocco di DRAM sempre allo stesso
 *     indirizzo: in background va nello swap, e quando torna e' di nuovo li', con i puntatori validi;
 *   - le rilocazioni spostano gli indirizzi assoluti (letterali del codice, puntatori nei dati) dal
 *     link alle posizioni vere; gli import (funzioni e oggetti del sistema, per nome: NUIViewCreate,
 *     NFMainThread, malloc, memcpy...) si risolvono sulla tabella degli export qui sotto, come dyld.
 *
 * Il posto del codice e la zona sono uno solo: c'e' in RAM un'app .par per volta, quella davanti; le
 * altre aspettano nello swap. Passando da un'app all'altra la zona di quella che lascia va nello swap
 * (in un lavoratore, durante l'animazione dell'apertura: nessun frame perso) e quella che arriva torna
 * dallo swap o si carica dal .par; il codice si rilegge dal .par e si riloca negli stessi posti. Un
 * processo NFProcessNoSwap resta in RAM e tiene il posto finche' vive.
 *
 * I dati grandi (NFData) stanno fuori dalla zona, nella RAM del sistema: quando l'app va in background
 * vanno subito nello swap e la loro RAM torna libera per chi e' davanti.
 */
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "multi_heap.h"
#include "nvs.h"
#include "nk.h"
#include "nucleo_cfg.h"
#include "runloop.h"
#include "storage.h"
#include "lcd.h"

static const char *TAG = "par";

#define ZONE_POOL (24 * 1024)
#define CODE_POOL (24 * 1024)
#define PROCS 4
#define APPS_DIR SD_ROOT "/apps"

/* ---------------------------------------------------------------- formato */

typedef struct {
    char magic[4];                      /* "PAR1" */
    uint32_t hdr_size;
    NFManifest man;
    uint32_t text_link, text_size;
    uint32_t data_link, data_size, bss_size;
    uint32_t entry;
    uint32_t nrel;                      /* (posto << 2) | (nei dati << 1) | (punta ai dati) */
    uint32_t nimp;                      /* coppie: (posto << 2) | (nei dati << 1), posizione del nome */
    uint32_t strtab_size;
} par_hdr_t;

_Static_assert(sizeof(NFManifest) == 84, "NFManifest");

/* uno script (NFProcessScript): text_size sono i byte dello script, niente codice, dati o rilocazioni */
static bool is_script(const par_hdr_t *h)
{
    return (h->man.flags & NFProcessScript) != 0;
}

/* i byte che vanno nel posto del codice (IRAM) */
static uint32_t code_of(const par_hdr_t *h)
{
    return is_script(h) ? 0 : h->text_size;
}
_Static_assert(sizeof(par_hdr_t) == 128, "par_hdr_t");

/* ---------------------------------------------------------------- processi */

struct nk_proc {
    bool used;
    volatile nkp_state_t state;
    char path[128];
    NFManifest man;
    par_hdr_t hdr;
    uint32_t zone_size;
    multi_heap_handle_t heap;
    swap_id_t zone_swap;
    NFData *datas;
    nui_host_t host;
    int64_t used_at;
    char pending_file[128];             /* da aprire appena l'app e' pronta */
    bool front;
    bool data_parked;
};

static nk_proc_t *s_procs;              /* PROCS posti, alla prima app (niente RAM fissa per chi non le usa) */
static uint8_t *s_zone;
static uint32_t *s_code;
static nk_proc_t *volatile s_resident;  /* quello che sta nella zona e nel posto del codice */
static nk_proc_t *s_front;              /* quello davanti (app_par) */
static SemaphoreHandle_t s_heap_mx;
/* il ciclo di vita dei processi (caricare, parcheggiare, rendere i posti) gira su lavoratori di
   code diverse: uno alla volta */
static SemaphoreHandle_t s_proc_mx;
static void proc_lock(void)
{
    if (xSemaphoreTakeRecursive(s_proc_mx, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "%s aspetta i processi da 2 s (li tiene %s)", pcTaskGetName(NULL),
                 xSemaphoreGetMutexHolder(s_proc_mx) ? pcTaskGetName(xSemaphoreGetMutexHolder(s_proc_mx)) : "?");
        xSemaphoreTakeRecursive(s_proc_mx, portMAX_DELAY);
    }
}
static void proc_unlock(void)
{
    xSemaphoreGiveRecursive(s_proc_mx);
}
static char s_error[48];

/* il processo corrente di ogni task (thread principale e lavoratori) */
#define CUR_SLOTS 6
static struct {
    TaskHandle_t task;
    nk_proc_t *proc;
} s_cur[CUR_SLOTS];
static portMUX_TYPE s_cur_lock = portMUX_INITIALIZER_UNLOCKED;

nk_proc_t *nk_current(void)
{
    const TaskHandle_t t = xTaskGetCurrentTaskHandle();
    for (int i = 0; i < CUR_SLOTS; i++) {
        if (s_cur[i].task == t) {
            return s_cur[i].proc;
        }
    }
    return NULL;
}

nk_proc_t *nk_set_current(nk_proc_t *p)
{
    const TaskHandle_t t = xTaskGetCurrentTaskHandle();
    nk_proc_t *prev = NULL;
    int freei = -1;
    portENTER_CRITICAL(&s_cur_lock);
    for (int i = 0; i < CUR_SLOTS; i++) {
        if (s_cur[i].task == t) {
            prev = s_cur[i].proc;
            s_cur[i].proc = p;
            portEXIT_CRITICAL(&s_cur_lock);
            return prev;
        }
        if (!s_cur[i].task && freei < 0) {
            freei = i;
        }
    }
    if (freei >= 0) {
        s_cur[freei].task = t;
        s_cur[freei].proc = p;
    }
    portEXIT_CRITICAL(&s_cur_lock);
    return prev;
}

/* davanti: l'app che l'utente sta usando (durante l'animazione di chiusura non lo e' piu') */
bool nk_proc_front(const nk_proc_t *p)
{
    return p && p->used && p->front;
}

bool nk_proc_alive(const nk_proc_t *p)
{
    return p && p->used && p->state == NKP_RESIDENT && s_resident == p;
}

const char *nk_proc_name(const nk_proc_t *p)
{
    return p ? p->man.name : "system";
}

nui_host_t *nk_host(nk_proc_t *p)
{
    return p ? &p->host : NULL;
}

/* ---------------------------------------------------------------- memoria della zona */

static uint32_t s_zone_size;

static bool in_zone(const void *ptr)
{
    return s_zone && (const uint8_t *) ptr >= s_zone && (const uint8_t *) ptr < s_zone + s_zone_size;
}

void *nk_malloc(size_t n)
{
    nk_proc_t *p = nk_current();
    if (!p || !p->heap) {
        return heap_caps_malloc(n, MALLOC_CAP_8BIT);
    }
    xSemaphoreTake(s_heap_mx, portMAX_DELAY);
    void *m = multi_heap_malloc(p->heap, n);
    xSemaphoreGive(s_heap_mx);
    if (!m) {
        ESP_LOGW(TAG, "%s: zona piena (%u byte chiesti)", p->man.name, (unsigned) n);
    }
    return m;
}

void *nk_calloc(size_t n, size_t m)
{
    void *p = nk_malloc(n * m);
    if (p) {
        memset(p, 0, n * m);
    }
    return p;
}

/* la zona del processo corrente: libera adesso e al minimo da quando e' nata (0 senza processo) */
size_t nk_zone_free(size_t *min)
{
    nk_proc_t *p = nk_current();
    if (!p || !p->heap) {
        if (min) {
            *min = 0;
        }
        return 0;
    }
    if (min) {
        *min = multi_heap_minimum_free_size(p->heap);
    }
    return multi_heap_free_size(p->heap);
}

void nk_free(void *ptr)
{
    if (!ptr) {
        return;
    }
    if (in_zone(ptr)) {
        nk_proc_t *p = s_resident;
        if (p && p->heap) {
            xSemaphoreTake(s_heap_mx, portMAX_DELAY);
            multi_heap_free(p->heap, ptr);
            xSemaphoreGive(s_heap_mx);
        }
        return;
    }
    heap_caps_free(ptr);
}

void *nk_realloc(void *ptr, size_t n)
{
    if (!ptr) {
        return nk_malloc(n);
    }
    if (in_zone(ptr)) {
        nk_proc_t *p = s_resident;
        xSemaphoreTake(s_heap_mx, portMAX_DELAY);
        void *m = p && p->heap ? multi_heap_realloc(p->heap, ptr, n) : NULL;
        xSemaphoreGive(s_heap_mx);
        return m;
    }
    return heap_caps_realloc(ptr, n, MALLOC_CAP_8BIT);
}

/* ---------------------------------------------------------------- dati grandi del processo */

NFData *nf_data_next(NFData *d);
void nf_data_set_next(NFData *d, NFData *n);
nk_proc_t *nf_data_owner(const NFData *d);
bool nf_data_park(NFData *d);
bool nf_data_unpark(NFData *d);
static NFData *s_sys_datas;
static portMUX_TYPE s_data_lock = portMUX_INITIALIZER_UNLOCKED;

void nk_data_link(NFData *d)
{
    nk_proc_t *p = nf_data_owner(d);
    portENTER_CRITICAL(&s_data_lock);
    NFData **head = p ? &p->datas : &s_sys_datas;
    nf_data_set_next(d, *head);
    *head = d;
    portEXIT_CRITICAL(&s_data_lock);
}

void nk_data_unlink(NFData *d)
{
    nk_proc_t *p = nf_data_owner(d);
    portENTER_CRITICAL(&s_data_lock);
    NFData **head = p ? &p->datas : &s_sys_datas;
    if (*head == d) {
        *head = nf_data_next(d);
    } else {
        for (NFData *c = *head; c; c = nf_data_next(c)) {
            if (nf_data_next(c) == d) {
                nf_data_set_next(c, nf_data_next(d));
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_data_lock);
}

bool nk_data_park_all(nk_proc_t *p)
{
    bool ok = true;
    for (NFData *d = p->datas; d; d = nf_data_next(d)) {
        ok = nf_data_park(d) && ok;
    }
    return ok;
}

bool nk_data_unpark_all(nk_proc_t *p)
{
    bool ok = true;
    for (NFData *d = p->datas; d; d = nf_data_next(d)) {
        ok = nf_data_unpark(d) && ok;
    }
    return ok;
}

/* ---------------------------------------------------------------- export (il "dyld" di Nucleo) */

#include "nk_exports.h"
#include "nk_bundled.h"

static const void *find_export(const char *name)
{
    for (size_t i = 0; i < sizeof(EXPORTS) / sizeof(EXPORTS[0]); i++) {
        if (!strcmp(EXPORTS[i].name, name)) {
            return EXPORTS[i].addr;
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- caricamento */

static bool read_all(int fd, void *b, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const int r = read(fd, (uint8_t *) b + got, n - got);
        if (r <= 0) {
            return false;
        }
        got += (size_t) r;
    }
    return true;
}

static bool read_header(int fd, par_hdr_t *h)
{
    return read_all(fd, h, sizeof(*h)) && !memcmp(h->magic, "PAR1", 4) && h->hdr_size == sizeof(*h) &&
           !memcmp(h->man.magic, "NKM1", 4) && h->man.sdk <= NUCLEO_SDK_VERSION;
}

static uint32_t zone_of(const par_hdr_t *h)
{
    return ((h->data_size + h->bss_size + 7) & ~7u) + h->man.heap + 64;
}

bool nk_read_info(const char *path, nk_app_info_t *out)
{
    const int fd = open(path, O_RDONLY);
    par_hdr_t h;
    const bool ok = fd >= 0 && read_header(fd, &h);
    if (fd >= 0) {
        close(fd);
    }
    if (ok) {
        snprintf(out->path, sizeof(out->path), "%s", path);
        out->man = h.man;
        out->man.name[sizeof(out->man.name) - 1] = 0;
        out->man.types[sizeof(out->man.types) - 1] = 0;
        out->code = code_of(&h);
        out->zone = zone_of(&h);
    }
    return ok;
}

bool nk_read_manifest(const char *path, NFManifest *out)
{
    const int fd = open(path, O_RDONLY);
    par_hdr_t h;
    const bool ok = fd >= 0 && read_header(fd, &h);
    if (fd >= 0) {
        close(fd);
    }
    if (ok) {
        *out = h.man;
        out->name[sizeof(out->name) - 1] = 0;
        out->types[sizeof(out->types) - 1] = 0;
    }
    return ok;
}

/* una parola del posto del codice (IRAM: solo a 32 bit) o della zona */
static uint32_t *site(uint32_t off, bool in_data)
{
    return in_data ? (uint32_t *) (s_zone + off) : s_code + off / 4;
}

static uint32_t get_word(uint32_t off, bool in_data)
{
    if (in_data) {
        uint32_t v;
        memcpy(&v, s_zone + off, 4);
        return v;
    }
    return *site(off, false);
}

static void put_word(uint32_t off, bool in_data, uint32_t v)
{
    if (in_data) {
        memcpy(s_zone + off, &v, 4);
    } else {
        *site(off, false) = v;
    }
}

/*
 * Codice nella IRAM, rilocazioni e import. with_data: anche i dati iniziali nella zona (primo
 * caricamento); al ritorno dallo swap la zona c'e' gia' (con i puntatori gia' rilocati) e si rifa'
 * solo il codice: stessi posti, stesso risultato.
 */
static bool load_image(nk_proc_t *p, bool with_data)
{
    const par_hdr_t *h = &p->hdr;
    if (is_script(h)) {
        return true;                    /* lo script si compila nella zona all'avvio (ns_app_main) */
    }
    const int fd = open(p->path, O_RDONLY);
    if (fd < 0) {
        snprintf(s_error, sizeof(s_error), "CANNOT OPEN THE APP");
        return false;
    }
    bool ok = lseek(fd, h->hdr_size, SEEK_SET) >= 0;
    uint32_t *tmp = malloc(1024);
    if (ok && !tmp) {
        snprintf(s_error, sizeof(s_error), "NOT ENOUGH MEMORY NOW");
        ok = false;
    }
    for (uint32_t off = 0; ok && off < h->text_size; off += 1024) {
        const uint32_t n = h->text_size - off < 1024 ? h->text_size - off : 1024;
        ok = read_all(fd, tmp, n);
        for (uint32_t i = 0; ok && i < (n + 3) / 4; i++) {
            s_code[off / 4 + i] = tmp[i];           /* IRAM: a parole */
        }
    }
    if (with_data) {
        ok = ok && read_all(fd, s_zone, h->data_size);
        if (ok) {
            memset(s_zone + h->data_size, 0, p->zone_size - h->data_size);
        }
    } else {
        ok = ok && lseek(fd, h->hdr_size + h->text_size + h->data_size, SEEK_SET) >= 0;
    }
    const uint32_t dcode = (uint32_t) s_code - h->text_link, ddata = (uint32_t) s_zone - h->data_link;
    /* rilocazioni: nel codice sempre, nei dati solo al primo caricamento */
    for (uint32_t i = 0; ok && i < h->nrel; i += 256) {
        const uint32_t n = h->nrel - i < 256 ? h->nrel - i : 256;
        ok = read_all(fd, tmp, n * 4);
        for (uint32_t k = 0; ok && k < n; k++) {
            const uint32_t e = tmp[k], off = e >> 2;
            const bool in_data = e & 2, to_data = e & 1;
            if (in_data && !with_data) {
                continue;
            }
            if (off + 4 > (in_data ? h->data_size + h->bss_size : h->text_size)) {
                ok = false;
                break;
            }
            put_word(off, in_data, get_word(off, in_data) + (to_data ? ddata : dcode));
        }
    }
    /* import: i nomi alla fine del file */
    uint32_t *imp = ok && h->nimp ? malloc(h->nimp * 8) : NULL;
    char *str = ok && h->strtab_size ? malloc(h->strtab_size) : NULL;
    if (ok && h->nimp && (!imp || !str)) {
        snprintf(s_error, sizeof(s_error), "NOT ENOUGH MEMORY NOW");
        ok = false;
    }
    ok = ok && (!h->nimp || (read_all(fd, imp, h->nimp * 8) && read_all(fd, str, h->strtab_size)));
    for (uint32_t k = 0; ok && k < h->nimp; k++) {
        const uint32_t e = imp[2 * k], off = e >> 2, name = imp[2 * k + 1];
        const bool in_data = e & 2;
        if (name >= h->strtab_size || off + 4 > (in_data ? h->data_size : h->text_size)) {
            ok = false;
            break;
        }
        if (in_data && !with_data) {
            continue;
        }
        const void *addr = find_export(str + name);
        if (!addr) {
            ESP_LOGW(TAG, "%s: il sistema non ha %s", p->man.name, str + name);
            snprintf(s_error, sizeof(s_error), "NEEDS A NEWER NUCLEO");
            ok = false;
            break;
        }
        put_word(off, in_data, get_word(off, in_data) + (uint32_t) addr);
    }
    free(imp);
    free(str);
    free(tmp);
    close(fd);
    if (!ok && !s_error[0]) {
        snprintf(s_error, sizeof(s_error), "DAMAGED APP");
    }
    return ok;
}

/*
 * Il posto del codice e la zona: grandi quanto l'app piu' grande tra quelle installate (e quella che
 * parte), non di piu': la RAM che avanza resta al sistema. Si prendono alla prima app e restano finche'
 * c'e' un processo (i processi nello swap tornano agli stessi indirizzi).
 */
static uint32_t s_code_size;

/* un blocco in fondo al blocco libero piu' grande (cosi' non lo spezza): prima il resto del blocco,
   poi il nostro (che cade alla fine), poi il resto si rende. L'allocatore cerca nella classe di misura
   sopra: il pezzo che resta deve avere margine. Se non va, un'allocazione normale */
static void *alloc_at_end(size_t n, uint32_t caps)
{
    const size_t big = heap_caps_get_largest_free_block(caps);
    const size_t margin = n / 4 + 512;
    void *front = big > n + margin + 64 ? heap_caps_malloc(big - n - margin, caps) : NULL;
    void *m = heap_caps_malloc(n, caps);
    heap_caps_free(front);
    return m ? m : heap_caps_malloc(n, caps);
}

/*
 * I posti del codice e della zona. Quando l'app davanti (di sistema) vuole RAM, i processi .par vanno
 * tutti nello swap e i due posti tornano al sistema (pools_release); alla prima app che torna si
 * riprendono, e di solito allo stesso indirizzo di prima (stanno in fondo al blocco libero): i
 * processi nello swap riprendono da dove erano. Se l'indirizzo e' un altro, i loro puntatori non
 * valgono piu': ripartono da capo (come quando iOS chiude un'app in background).
 */
static uint8_t *s_zone_was;
static uint32_t *s_code_was;
void nf_data_destroy(NFData *d);

static void forget_swapped(void)
{
    for (int i = 0; s_procs && i < PROCS; i++) {
        nk_proc_t *q = &s_procs[i];
        if (q->used && (q->state == NKP_SWAPPED || q->state == NKP_RESUMING)) {
            ESP_LOGW(TAG, "%s: la zona non torna allo stesso indirizzo, riparte da capo", q->man.name);
            nm_proc_gone(q);
            nf_net_proc_gone(q);
            while (q->datas) {
                nf_data_destroy(q->datas);
            }
            swap_drop(q->zone_swap);
            q->zone_swap = -1;
            q->heap = NULL;
            memset(&q->host, 0, sizeof(q->host));
            q->host.fullscreen = true;
            q->state = NKP_LOADING;
            q->data_parked = false;
        }
    }
}

static size_t largest(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
}

static size_t largest_block(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
}

static bool pools_for(const nk_proc_t *p)
{
    if (!s_heap_mx) {
        s_heap_mx = xSemaphoreCreateMutex();
    }
    if (!s_zone) {
        if (!s_zone_size) {
            uint32_t zone = p->zone_size, code = code_of(&p->hdr);
            for (int i = 0; i < nk_registry_count(); i++) {
                const nk_app_info_t *a = nk_registry_get(i);
                zone = a->zone > zone && a->zone <= ZONE_POOL ? a->zone : zone;
                code = a->code > code && a->code <= CODE_POOL ? a->code : code;
            }
            s_zone_size = (zone + 15) & ~15u;
            s_code_size = (code + 15) & ~15u;
        }
        s_code = alloc_at_end(s_code_size, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        s_zone = alloc_at_end(s_zone_size, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (!s_code || !s_zone) {
            /* la RAM e' dell'app che suona (o di chi e' davanti): i processi restano nello swap, si riprova */
            heap_caps_free(s_code);
            heap_caps_free(s_zone);
            s_code = NULL;
            s_zone = NULL;
            snprintf(s_error, sizeof(s_error), "NOT ENOUGH MEMORY NOW");
            ESP_LOGW(TAG, "posti delle app: niente RAM (blocco %u B)", (unsigned) largest_block());
            return false;
        }
        if (s_zone_was && (s_zone != s_zone_was || s_code != s_code_was)) {
            forget_swapped();
        }
        s_zone_was = NULL;
        s_code_was = NULL;
        ESP_LOGI(TAG, "posti delle app: codice %u B (IRAM), zona %u B", (unsigned) s_code_size, (unsigned) s_zone_size);
    }
    return true;
}

static bool park_resident(void);

/*
 * Un'app installata dopo che i posti sono stati presi (un'app scritta da Claude) puo' volere una zona piu'
 * grande: il processo in RAM va nello swap, i posti si rifanno della misura giusta e i processi nello swap
 * ripartono da capo (le loro zone tornerebbero a un altro indirizzo).
 */
static bool pools_grow(const nk_proc_t *p)
{
    if (!s_zone || (p->zone_size <= s_zone_size && code_of(&p->hdr) <= s_code_size)) {
        return true;
    }
    if (!park_resident()) {
        return false;
    }
    ESP_LOGI(TAG, "%s vuole una zona di %u B (presa %u B): posti nuovi", p->man.name, (unsigned) p->zone_size,
             (unsigned) s_zone_size);
    heap_caps_free(s_zone);
    heap_caps_free(s_code);
    s_zone = NULL;
    s_code = NULL;
    s_zone_size = s_code_size = 0;
    s_zone_was = NULL;
    s_code_was = NULL;
    forget_swapped();
    return true;
}

/* la zona del processo in RAM va nello swap (da un lavoratore) */
static bool park_resident(void)
{
    nk_proc_t *r = s_resident;
    if (!r) {
        return true;
    }
    if (r->man.flags & NFProcessNoSwap) {
        snprintf(s_error, sizeof(s_error), "CLOSE %s FIRST", r->man.name);
        return false;
    }
    r->state = NKP_PARKING;
    nk_data_park_all(r);
    r->data_parked = true;
    r->zone_swap = swap_out(s_zone, r->zone_size);
    if (r->zone_swap < 0) {
        /* niente swap: il processo si chiude (le app lo sanno: lo swap puo' mancare) */
        ESP_LOGW(TAG, "%s: niente swap, si chiude", r->man.name);
        r->used = false;
        r->state = NKP_FREE;
    } else {
        r->state = NKP_SWAPPED;
        ESP_LOGI(TAG, "%s nello swap: %u KB", r->man.name, (unsigned) (r->zone_size / 1024));
    }
    s_resident = NULL;
    return true;
}

typedef struct {
    nk_proc_t *p;
} job_t;

static void launched(void *data);

/* caricamento o ritorno dallo swap, da un lavoratore */
static void run_pressure(size_t need);

static void bring_in_locked(void *data);

static void bring_in(void *data)
{
    proc_lock();
    bring_in_locked(data);
    proc_unlock();
}

static void bring_in_locked(void *data)
{
    nk_proc_t *p = ((job_t *) data)->p;
    s_error[0] = 0;
    /* per avviarla servono la zona e qualche KB per caricarla: se non ci sono, le cache del sistema
       (la libreria di Musica...) vanno nello swap prima */
    bool ok = pools_grow(p);
    const size_t want = (s_zone ? 0 : (s_zone_size ? s_zone_size : p->zone_size)) + 6144;
    if (largest() < want) {
        run_pressure(want);
    }
    ok = ok && pools_for(p);                 /* se la zona torna altrove, i processi nello swap ripartono */
    if (!ok) {
        run_pressure(s_zone_size + 6144);
        ok = pools_for(p);
    }
    const bool resume = p->state == NKP_RESUMING;
    ok = ok && (s_resident == p || park_resident());
    if (ok && s_resident != p) {
        if (resume) {
            ok = load_image(p, false) && swap_in(p->zone_swap, s_zone, p->zone_size);
            if (ok) {
                swap_drop(p->zone_swap);
                p->zone_swap = -1;
            }
            if (!ok && !s_error[0]) {
                snprintf(s_error, sizeof(s_error), "APP LOST (SWAP)");
            }
        } else {
            ok = load_image(p, true);
            if (ok) {
                const uint32_t start = (p->hdr.data_size + p->hdr.bss_size + 7) & ~7u;
                p->heap = multi_heap_register(s_zone + start, p->zone_size - start);
                ok = p->heap != NULL;
            }
        }
        if (ok) {
            s_resident = p;
        }
    }
    if (ok && p->data_parked) {
        nk_data_unpark_all(p);
        p->data_parked = false;
    }
    p->state = ok ? NKP_RESIDENT : NKP_FAILED;
    ESP_LOGI(TAG, "%s %s%s%s", p->man.name, resume ? "torna dallo swap" : "caricata", ok ? "" : ": ",
             ok ? "" : s_error);
    rl_main_async(launched, data, sizeof(job_t));
}

/* sul thread principale, con l'app in RAM */
static void launched(void *data)
{
    nk_proc_t *p = ((job_t *) data)->p;
    if (p->state != NKP_RESIDENT) {
        return;
    }
    nk_proc_t *prev = nk_set_current(p);
    nui_host_t *h = &p->host;
    if (!h->delegate) {
        /* primo avvio: il punto d'ingresso registra il delegate */
        if (is_script(&p->hdr)) {
            ns_app_main(p->hdr.hdr_size, p->hdr.text_size);
        } else {
            void (*entry)(void) = (void (*)(void)) ((uint32_t) s_code + p->hdr.entry - p->hdr.text_link);
            entry();
        }
    }
    if (h->delegate && !h->launched) {
        h->launched = true;
        if (h->delegate->didFinishLaunching) {
            h->delegate->didFinishLaunching(p->pending_file[0] ? p->pending_file : NULL, h->ctx);
        }
        p->pending_file[0] = 0;
    } else if (h->delegate && p->front) {
        if (h->delegate->willEnterForeground) {
            h->delegate->willEnterForeground(h->ctx);
        }
        if (p->pending_file[0] && h->delegate->openFile) {
            h->delegate->openFile(p->pending_file, h->ctx);
        }
        p->pending_file[0] = 0;
        if (h->delegate->didBecomeActive) {
            h->delegate->didBecomeActive(h->ctx);
        }
    }
    app_par.fullscreen = h->fullscreen;
    nk_set_current(prev);
}

static void quit_now(void *ctx);

static nk_proc_t *find_proc(const char *path)
{
    for (int i = 0; s_procs && i < PROCS; i++) {
        if (s_procs[i].used && !strcmp(s_procs[i].path, path)) {
            return &s_procs[i];
        }
    }
    return NULL;
}

/* un posto libero; pieni: si chiude quello usato meno di recente che si puo' chiudere */
static nk_proc_t *new_proc(void)
{
    nk_proc_t *old = NULL;
    for (int i = 0; i < PROCS; i++) {
        if (!s_procs[i].used) {
            return &s_procs[i];
        }
        nk_proc_t *q = &s_procs[i];
        if (q != s_resident && q->state == NKP_SWAPPED && !(q->man.flags & NFProcessNoKill) &&
            (!old || q->used_at < old->used_at)) {
            old = q;
        }
    }
    if (old) {
        ESP_LOGI(TAG, "%s chiusa per fare posto", old->man.name);
        quit_now(old);
        return old;
    }
    return NULL;
}

/*
 * Un'app di sistema vuole RAM. In un lavoratore (la UI non aspetta la scheda): i dati grandi delle app
 * .par in background vanno nello swap; se non basta, anche la zona di quella in RAM, e i posti del
 * codice e della zona tornano al sistema (pools_for li riprende allo stesso indirizzo). Nessuna app si
 * chiude: tornandoci, riparte dallo swap com'era.
 */
typedef struct {
    size_t need;
    NFBlock done;
    void *ctx;
} reclaim_t;

#define PRESSURE_MAX 6
static void (*s_pressure[PRESSURE_MAX])(size_t);
static int s_npressure;

void nk_pressure_register(void (*fn)(size_t need))
{
    if (s_npressure < PRESSURE_MAX) {
        s_pressure[s_npressure++] = fn;
    }
}

static void run_pressure(size_t need)
{
    for (int i = 0; i < s_npressure && largest() < need; i++) {
        s_pressure[i](need);
    }
}

static void reclaim_done(void *data)
{
    const reclaim_t *r = data;
    r->done(r->ctx);
}

/* il blocco piu' grande della memoria chiesta: la DRAM di solito, la IRAM per chi la vuole (copertine) */
static size_t largest_of(uint32_t caps)
{
    return caps ? heap_caps_get_largest_free_block(caps) : largest();
}

static void reclaim_core_caps(size_t need, uint32_t caps)
{
    proc_lock();
    const bool iram = caps && !(caps & MALLOC_CAP_8BIT);
    bool front_par = false;
    for (int i = 0; s_procs && i < PROCS; i++) {
        nk_proc_t *p = &s_procs[i];
        front_par |= p->used && p->front;
        if (!iram && largest_of(caps) < need && p->used && !p->front && p->state == NKP_RESIDENT &&
            !p->data_parked && !(p->man.flags & NFProcessNoSwap)) {
            nk_data_park_all(p);
            p->data_parked = true;
            ESP_LOGI(TAG, "%s: dati grandi nello swap per l'app davanti", p->man.name);
        }
    }
    if (!iram) {
        run_pressure(need);             /* le cache del sistema (la libreria di Musica...) */
    }
    /* i posti delle app: la zona in DRAM e il codice in IRAM; resi, i processi aspettano nello swap */
    if (largest_of(caps) < need && !front_par && s_zone &&
        (!s_resident || !(s_resident->man.flags & NFProcessNoSwap))) {
        park_resident();
        s_zone_was = s_zone;
        s_code_was = s_code;
        heap_caps_free(s_zone);
        heap_caps_free(s_code);
        s_zone = NULL;
        s_code = NULL;
        ESP_LOGI(TAG, "processi nello swap, posti resi: RAM libera %u KB (blocco %u KB, IRAM %u KB)",
                 (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024), (unsigned) (largest() / 1024),
                 (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT) / 1024));
    }
    proc_unlock();
}

static void reclaim_core(size_t need)
{
    reclaim_core_caps(need, 0);
}

void nk_make_room(size_t need)
{
    if (largest() < need && s_proc_mx) {
        reclaim_core(need);
    }
}

void nk_make_room_caps(size_t need, uint32_t caps)
{
    if (largest_of(caps) < need && s_proc_mx) {
        reclaim_core_caps(need, caps);
    }
}

static void reclaim_work(void *data)
{
    const reclaim_t *r = data;
    ESP_LOGI(TAG, "posto per %u KB: RAM libera %u KB, blocco %u KB", (unsigned) (r->need / 1024),
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024), (unsigned) (largest() / 1024));
    reclaim_core(r->need);
    if (r->done) {
        rl_main_async(reclaim_done, r, sizeof(*r));
    }
}

void nk_reclaim(size_t need, NFBlock done, void *ctx)
{
    const reclaim_t r = { need, done, ctx };
    if (largest() >= need || !rl_async(QOS_UTILITY, reclaim_work, &r, sizeof(r))) {
        if (done) {
            done(ctx);
        }
    }
}

bool nk_launch(const char *par, const char *file)
{
    if (!s_procs) {
        s_procs = heap_caps_calloc(PROCS, sizeof(nk_proc_t), MALLOC_CAP_8BIT);
        if (!s_procs) {
            return false;
        }
    }
    nk_proc_t *p = find_proc(par);
    if (!p) {
        p = new_proc();
        if (!p) {
            snprintf(s_error, sizeof(s_error), "TOO MANY APPS OPEN");
            return false;
        }
        memset(p, 0, sizeof(*p));
        snprintf(p->path, sizeof(p->path), "%s", par);
        const int fd = open(par, O_RDONLY);
        const bool ok = fd >= 0 && read_header(fd, &p->hdr);
        if (fd >= 0) {
            close(fd);
        }
        const uint32_t zone = zone_of(&p->hdr);
        /* piu' grande dei posti gia' presi (installata dopo): pools_grow li rifa' */
        if (!ok || code_of(&p->hdr) > CODE_POOL || zone > ZONE_POOL) {
            ESP_LOGW(TAG, "%s: non e' un'app per questo sistema (codice %u, zona %u)", par,
                     (unsigned) p->hdr.text_size, (unsigned) zone);
            return false;
        }
        p->man = p->hdr.man;
        p->man.name[sizeof(p->man.name) - 1] = 0;
        p->zone_size = zone;
        p->zone_swap = -1;
        p->host.fullscreen = true;      /* come le app di sistema: la barra dell'app al posto di quella di stato */
        p->used = true;
        p->state = NKP_LOADING;
    }
    snprintf(p->pending_file, sizeof(p->pending_file), "%s", file ? file : "");
    s_front = p;
    p->front = true;
    p->used_at = esp_timer_get_time();
    app_par.name = p->man.name;
    app_par.icon = p->man.icon;
    app_par.fullscreen = p->host.fullscreen;
    return true;
}

/* ---------------------------------------------------------------- l'app della shell */

static const uint8_t ICON_APP[7] = { 0x7F, 0x41, 0x5D, 0x55, 0x5D, 0x41, 0x7F };
static float s_now;

static void par_open(void)
{
    nk_proc_t *p = s_front;
    if (!p) {
        return;
    }
    p->front = true;
    const job_t j = { p };
    if (p->state == NKP_FAILED) {
        /* l'ultima volta non c'era RAM: si riprova (dallo swap, se lo stato e' ancora li') */
        p->state = p->zone_swap >= 0 ? NKP_SWAPPED : p->heap ? NKP_RESIDENT : NKP_LOADING;
    }
    if (p->state == NKP_LOADING) {
        rl_async(QOS_UTILITY, bring_in, &j, sizeof(j));
    } else if (p->state == NKP_SWAPPED || (p->state == NKP_RESIDENT && s_resident != p)) {
        p->state = NKP_RESUMING;
        rl_async(QOS_UTILITY, bring_in, &j, sizeof(j));
    } else if (p->state == NKP_RESIDENT) {
        if (p->data_parked) {
            p->state = NKP_RESUMING;   /* in RAM ma con i dati grandi nello swap: tornano prima */
            rl_async(QOS_UTILITY, bring_in, &j, sizeof(j));
        } else {
            launched((void *) &j);
        }
    }
}

static void park_data_job(void *data)
{
    nk_proc_t *p = ((job_t *) data)->p;
    proc_lock();
    if (p->used && !p->front && p->state == NKP_RESIDENT && !(p->man.flags & NFProcessNoSwap) && !p->data_parked) {
        nk_data_park_all(p);
        p->data_parked = true;
        ESP_LOGI(TAG, "%s in background: dati grandi nello swap", p->man.name);
    }
    proc_unlock();
}

static void park_data_later(void *ctx)
{
    const job_t j = { ctx };
    rl_async(QOS_BACKGROUND, park_data_job, &j, sizeof(j));
}

static void par_close(void)
{
    nk_proc_t *p = s_front;
    nui_overlay_dismiss();
    if (!p) {
        return;
    }
    p->front = false;
    nm_proc_suspend(p);                 /* i film si fermano e rendono i fotogrammi, prima dello swap */
    if (nk_proc_alive(p) && p->host.delegate) {
        nk_proc_t *prev = nk_set_current(p);
        if (p->host.delegate->willResignActive) {
            p->host.delegate->willResignActive(p->host.ctx);
        }
        if (p->host.delegate->didEnterBackground) {
            p->host.delegate->didEnterBackground(p->host.ctx);
        }
        nk_set_current(prev);
        /* dopo l'animazione di chiusura: i dati grandi nello swap (la zona ci va quando serve il posto) */
        nk_set_current(NULL);
        NFMainThread.dispatchAfter(700, park_data_later, p);
        nk_set_current(prev);
    }
    /* dopo willResignActive e didEnterBackground (l'app ha salvato e fermato le sue): le richieste di rete
       ancora in corso si fermano qui, prima che la zona possa andare nello swap */
    nf_net_proc_suspend(p);
}

static void par_frame(float now, float dt)
{
    s_now = now;
    nk_proc_t *p = s_front;
    if (nk_proc_alive(p)) {
        nk_proc_t *prev = nk_set_current(p);
        nf_net_frame(p);
        nui_host_frame(&p->host, now, dt);
        nk_set_current(prev);
        app_par.fullscreen = p->host.fullscreen;
        app_par.appearance = (p->man.flags & NFProcessDarkAppearance) ? APPEARANCE_DARK
                             : (p->man.flags & NFProcessLightAppearance) ? APPEARANCE_LIGHT : APPEARANCE_SYSTEM;
    }
}

static void par_draw(float ox, float oy)
{
    nk_proc_t *p = s_front;
    if (nk_proc_alive(p) && p->host.launched) {
        nk_proc_t *prev = nk_set_current(p);
        nui_host_draw(&p->host, ox, oy);
        nk_set_current(prev);
        return;
    }
    /* mentre arriva: icona e nome, come la schermata d'avvio */
    const float W = LCD_W, cy = oy + 140;
    const uint8_t *icon = p ? p->man.icon : ICON_APP;
    gfx_doticon(ox + W / 2 - 14, cy - 14, 4.0f, 3.4f, icon, ui_accent(), 1);
    gfx_text(ox + W / 2, cy + 46, &font_body, p ? p->man.name : "", C_TEXT, 1, ALIGN_CENTER, 0);
    if (p && p->state == NKP_FAILED) {
        gfx_text(ox + W / 2, cy + 70, &font_label, s_error[0] ? s_error : "CANNOT OPEN", C_TEXT2, 1, ALIGN_CENTER,
                 0.8f);
    } else {
        for (int k = 0; k < 3; k++) {
            const float a = 0.3f + 0.7f * (0.5f + 0.5f * sinf(s_now * 6 - k * 0.9f));
            gfx_dot(ox + W / 2 - 10 + k * 10, cy + 70, 4, C_TEXT2, a);
        }
    }
}

static void par_touch(int phase, float x, float y, float vx, float vy)
{
    nk_proc_t *p = s_front;
    if (nk_proc_alive(p) && p->host.launched) {
        nk_proc_t *prev = nk_set_current(p);
        nui_host_touch(&p->host, phase, x, y, vx, vy);
        nk_set_current(prev);
    }
}

static bool par_keyboard(void)
{
    nk_proc_t *p = s_front;
    if (!nk_proc_alive(p)) {
        return false;
    }
    nk_proc_t *prev = nk_set_current(p);
    const bool k = nui_host_keyboard(&p->host);
    nk_set_current(prev);
    return k;
}

static bool par_defers_home(void)
{
    nk_proc_t *p = s_front;
    if (!nk_proc_alive(p)) {
        return false;
    }
    nk_proc_t *prev = nk_set_current(p);
    const bool d = nui_host_defers_home(&p->host) || (is_script(&p->hdr) && ns_app_defers_home(p->host.ctx));
    nk_set_current(prev);
    return d;
}

app_t app_par = {
    .name = "App",
    .icon = ICON_APP,
    .open = par_open,
    .close = par_close,
    .frame = par_frame,
    .draw = par_draw,
    .touch = par_touch,
    .keyboard = par_keyboard,
    .defers_home = par_defers_home,
};

/* NUIApplication, dalla parte del processo */
void NUIApplicationMain(const NUIApplicationDelegate *delegate, void *ctx)
{
    nk_proc_t *p = nk_current();
    if (p) {
        p->host.delegate = delegate;
        p->host.ctx = ctx;
    }
}

void NUIApplicationSetRootViewController(NUIViewController *vc)
{
    nk_proc_t *p = nk_current();
    if (p) {
        if (vc) {
            NFRetain(vc);
        }
        if (p->host.root) {
            NFRelease(p->host.root);
        }
        p->host.root = vc;
    }
}

void NUIApplicationSetFullscreen(bool fullscreen)
{
    nk_proc_t *p = nk_current();
    if (p) {
        p->host.fullscreen = fullscreen;
    }
}

void nf_data_destroy(NFData *d);

static void quit_now(void *ctx)
{
    nk_proc_t *p = ctx;
    nm_proc_gone(p);                    /* motori dei film e file: la zona non passa dai dealloc */
    nf_net_proc_gone(p);
    if (p == s_resident) {
        s_resident = NULL;
    }
    /* i dati grandi (e i loro oggetti) sono nella RAM del sistema: si liberano qui, anche nello swap */
    while (p->datas) {
        nf_data_destroy(p->datas);
    }
    if (p->zone_swap >= 0) {
        swap_drop(p->zone_swap);
    }
    p->used = false;
    p->state = NKP_FREE;
    if (s_front == p) {
        s_front = NULL;
    }
    bool any = false;
    for (int i = 0; i < PROCS; i++) {
        any |= s_procs[i].used;
    }
    if (!any && s_zone) {
        /* nessun processo: i posti tornano al sistema */
        heap_caps_free(s_zone);
        heap_caps_free(s_code);
        s_zone = NULL;
        s_code = NULL;
        s_zone_size = s_code_size = 0;
    }
    if (!any) {
        s_zone_was = NULL;
        s_code_was = NULL;
    }
}

void NUIApplicationQuit(void)
{
    nk_proc_t *p = nk_current();
    if (p) {
        ui_go_home();
        nk_set_current(NULL);
        NFMainThread.dispatchAfter(800, quit_now, p);
        nk_set_current(p);
    }
}

const char *NUIApplicationBundlePath(void)
{
    nk_proc_t *p = nk_current();
    return p ? p->path : "";
}

/* ---------------------------------------------------------------- registro e collegamenti */

#define REG_MAX 32
static nk_app_info_t *s_reg;
static int s_nreg;

static void reg_add(const char *path)
{
    for (int i = 0; i < s_nreg; i++) {
        if (!strcmp(s_reg[i].path, path)) {
            return;
        }
    }
    nk_app_info_t info;
    if (s_nreg >= REG_MAX || !nk_read_info(path, &info)) {
        return;
    }
    nk_app_info_t *r = realloc(s_reg, (s_nreg + 1) * sizeof(nk_app_info_t));
    if (r) {
        s_reg = r;
        s_reg[s_nreg++] = info;
    }
}

static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[200];
    while (d && (e = readdir(d))) {
        const char *dot = strrchr(e->d_name, '.');
        if (dot && !strcasecmp(dot, ".par")) {
            snprintf(path, sizeof(path), "%s/%.100s", dir, e->d_name);
            reg_add(path);
        }
    }
    if (d) {
        closedir(d);
    }
}

void nk_registry_scan(void)
{
    s_nreg = 0;
    nk_install_bundled();
    scan_dir(APPS_DIR);
    scan_dir(NK_SCRIPT_DIR);            /* le app scritte da Claude */
    ESP_LOGI(TAG, "%d app in %s", s_nreg, APPS_DIR);
}

/* un processo che non e' davanti con quel .par (una versione vecchia): si chiude, riparte con quella nuova */
static void drop_proc_job(void *data)
{
    nk_proc_t *p = find_proc((const char *) data);
    if (p && !p->front) {
        ESP_LOGI(TAG, "%s: nuova versione, il processo riparte", p->man.name);
        quit_now(p);
    }
}

static void link_job(void *data)
{
    nk_link_add((const char *) data);
}

bool nk_script_write(const char *name, const uint8_t icon[7], const char *src, size_t n, char *path, size_t pn)
{
    par_hdr_t h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, "PAR1", 4);
    h.hdr_size = sizeof(h);
    memcpy(h.man.magic, "NKM1", 4);
    snprintf(h.man.name, sizeof(h.man.name), "%s", name);
    memcpy(h.man.icon, icon, 7);
    h.man.flags = NFProcessScript;
    h.man.heap = NK_SCRIPT_HEAP;
    h.man.sdk = NUCLEO_SDK_VERSION;
    h.text_size = (uint32_t) n;
    NFFileMakeDirectory(APPS_DIR);
    NFFileMakeDirectory(NK_SCRIPT_DIR);
    snprintf(path, pn, "%s/%s.par", NK_SCRIPT_DIR, name);
    char tmp[140];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(&h, 1, sizeof(h), f) == sizeof(h) && fwrite(src, 1, n, f) == n;
    if (f) {
        ok = fclose(f) == 0 && ok;
    }
    if (ok) {
        unlink(path);
        ok = rename(tmp, path) == 0;
    } else {
        unlink(tmp);
    }
    if (!ok) {
        return false;
    }
    /* nel registro (le informazioni nuove se c'era) e nella home */
    for (int i = 0; i < s_nreg; i++) {
        if (!strcmp(s_reg[i].path, path)) {
            nk_read_info(path, &s_reg[i]);
        }
    }
    reg_add(path);
    rl_main_async(drop_proc_job, path, strlen(path) + 1);
    rl_main_async(link_job, path, strlen(path) + 1);
    return true;
}

int nk_registry_count(void)
{
    return s_nreg;
}

const nk_app_info_t *nk_registry_get(int i)
{
    return i >= 0 && i < s_nreg ? &s_reg[i] : NULL;
}

static bool type_in(const char *types, const char *ext)
{
    const size_t n = strlen(ext);
    for (const char *t = types; n && *t;) {
        const char *c = strchr(t, ',');
        const size_t len = c ? (size_t) (c - t) : strlen(t);
        if (len == n && !strncasecmp(t, ext, n)) {
            return true;
        }
        t += len + (c ? 1 : 0);
    }
    return false;
}

const nk_app_info_t *nk_registry_for_type(const char *ext)
{
    for (int i = 0; i < s_nreg; i++) {
        if (type_in(s_reg[i].man.types, ext)) {
            return &s_reg[i];
        }
    }
    return NULL;
}

/* collegamenti: percorsi in NVS ("links", separati da a capo), manifest letti alla prima richiesta */
static nk_app_info_t *s_links;
static int s_nlinks = -1;

static void links_load(void)
{
    if (s_nlinks >= 0) {
        return;
    }
    s_nlinks = 0;
    nvs_handle_t h;
    char *buf = malloc(NK_LINKS_MAX * 130);
    size_t n = NK_LINKS_MAX * 130;
    if (buf && nvs_open("nucleo", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, "links", buf, &n) == ESP_OK) {
            for (char *s = buf, *e; s && *s && s_nlinks < NK_LINKS_MAX; s = e ? e + 1 : NULL) {
                e = strchr(s, '\n');
                if (e) {
                    *e = 0;
                }
                nk_app_info_t *r = realloc(s_links, (s_nlinks + 1) * sizeof(nk_app_info_t));
                if (!r) {
                    break;
                }
                s_links = r;
                nk_app_info_t *l = &s_links[s_nlinks++];
                if (!nk_read_info(s, l)) {
                    /* scheda assente: il nome dal file, l'icona di base */
                    memset(l, 0, sizeof(*l));
                    snprintf(l->path, sizeof(l->path), "%s", s);
                    snprintf(l->man.name, sizeof(l->man.name), "%.*s", (int) (strcspn(NFPathName(s), ".")),
                             NFPathName(s));
                    memcpy(l->man.icon, ICON_APP, 7);
                }
            }
        }
        nvs_close(h);
    }
    free(buf);
}

static void links_save(void)
{
    char *buf = malloc(NK_LINKS_MAX * 130);
    if (!buf) {
        return;
    }
    buf[0] = 0;
    for (int i = 0; i < s_nlinks; i++) {
        strcat(buf, s_links[i].path);
        if (i + 1 < s_nlinks) {
            strcat(buf, "\n");
        }
    }
    nvs_handle_t h;
    if (nvs_open("nucleo", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "links", buf);
        nvs_commit(h);
        nvs_close(h);
    }
    free(buf);
}

int nk_links_count(void)
{
    links_load();
    return s_nlinks;
}

const nk_app_info_t *nk_link(int i)
{
    links_load();
    return i >= 0 && i < s_nlinks ? &s_links[i] : NULL;
}

bool nk_link_add(const char *par)
{
    links_load();
    if (s_nlinks >= NK_LINKS_MAX) {
        return false;
    }
    for (int i = 0; i < s_nlinks; i++) {
        if (!strcmp(s_links[i].path, par)) {
            nk_read_info(par, &s_links[i]);     /* una versione nuova: nome e icona */
            return true;
        }
    }
    nk_app_info_t info;
    if (!nk_read_info(par, &info)) {
        return false;
    }
    nk_app_info_t *r = realloc(s_links, (s_nlinks + 1) * sizeof(nk_app_info_t));
    if (!r) {
        return false;
    }
    s_links = r;
    s_links[s_nlinks++] = info;
    links_save();
    reg_add(par);
    return true;
}

void nk_link_remove(int i)
{
    links_load();
    if (i < 0 || i >= s_nlinks) {
        return;
    }
    memmove(&s_links[i], &s_links[i + 1], (s_nlinks - i - 1) * sizeof(nk_app_info_t));
    s_nlinks--;
    links_save();
}

/* le app incluse nel firmware sulla scheda, se mancano o sono diverse (prima della scansione) */
void nk_install_bundled(void)
{
#if 1
    if (!nk_bundled_n || storage_state() != SD_READY) {
        return;
    }
    NFFileMakeDirectory(APPS_DIR);
    uint8_t *buf = malloc(512);
    for (int i = 0; buf && i < nk_bundled_n; i++) {
        const nk_bundled_t *b = &nk_bundled[i];
        const size_t n = (size_t) (b->end - b->start);
        char path[64], tmp[72];
        snprintf(path, sizeof(path), "%s/%s.par", APPS_DIR, b->name);
        struct stat st;
        bool same = stat(path, &st) == 0 && (size_t) st.st_size == n;
        const int fd = same ? open(path, O_RDONLY) : -1;
        for (size_t off = 0; same && fd >= 0 && off < n; off += 512) {
            const size_t k = n - off < 512 ? n - off : 512;
            same = read_all(fd, buf, k) && !memcmp(buf, b->start + off, k);
        }
        if (fd >= 0) {
            close(fd);
        }
        if (same) {
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        const int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0664);
        bool ok = out >= 0;
        for (size_t off = 0; ok && off < n; off += 512) {
            const size_t k = n - off < 512 ? n - off : 512;
            memcpy(buf, b->start + off, k);
            ok = write(out, buf, k) == (int) k;
        }
        if (out >= 0) {
            close(out);
        }
        if (ok) {
            unlink(path);
            ok = rename(tmp, path) == 0;
        }
        ESP_LOGI(TAG, "%s: %s", path, ok ? "installata dal firmware" : "non installata");
    }
    free(buf);
#endif
}

static void scan_job(void *ctx)
{
    (void) ctx;
    nk_registry_scan();
}

static void on_sd(sd_event_t ev)
{
    if (ev == SD_EV_READY) {
        s_nlinks = -1;                  /* i manifest si rileggono */
        NFUtilityThread.dispatch(scan_job, NULL);
        nf_post_system(NFStorageDidMountNotification, NULL);
    } else {
        nf_post_system(NFStorageWillUnmountNotification, NULL);
    }
}

void nk_init(void)
{
    if (!s_proc_mx) {
        s_proc_mx = xSemaphoreCreateRecursiveMutex();
    }
    nf_init();
    storage_listen(on_sd);
}
