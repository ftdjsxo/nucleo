/*
 * Nucleo SDK - parti interne del sistema (non per le app)
 *
 * Processi (par.c), il motore di NucleoFoundation (nf.c) e di NucleoUI (nui.c), e gli aganci con la
 * shell (ui.c) e con File (files.c).
 */
#pragma once
#include "Nucleo/Nucleo.h"
#include "apps.h"
#include "swap.h"

/* ---------------------------------------------------------------- processi (par.c) */

typedef enum {
    NKP_FREE,
    NKP_LOADING,                        /* si carica (codice, dati, rilocazioni) */
    NKP_RESIDENT,                       /* in RAM */
    NKP_PARKING,                        /* va nello swap */
    NKP_SWAPPED,                        /* nello swap: la zona e i dati grandi sono sulla scheda */
    NKP_RESUMING,                       /* torna dallo swap */
    NKP_FAILED,
} nkp_state_t;

typedef struct nk_proc nk_proc_t;

/* il processo che sta girando su questo task (NULL: il sistema) */
nk_proc_t *nk_current(void);
nk_proc_t *nk_set_current(nk_proc_t *p);    /* torna quello di prima */
/* memoria del processo di adesso (zona) o del sistema */
void *nk_malloc(size_t n);
void *nk_calloc(size_t n, size_t m);
void *nk_realloc(void *p, size_t n);
void nk_free(void *p);
size_t nk_zone_free(size_t *min);           /* la zona del processo corrente: libera adesso e al minimo */
bool nk_proc_alive(const nk_proc_t *p);     /* in RAM: si puo' chiamare il suo codice */
const char *nk_proc_name(const nk_proc_t *p);

/* NFData: la lista dei dati grandi del processo (par.c li parcheggia) */
typedef struct nk_data_list nk_data_list_t;
void nk_data_link(NFData *d);
void nk_data_unlink(NFData *d);
bool nk_data_park_all(nk_proc_t *p);
bool nk_data_unpark_all(nk_proc_t *p);

/* NUI: lo stato dell'applicazione di un processo */
typedef struct {
    const NUIApplicationDelegate *delegate;
    void *ctx;
    NUIViewController *root;
    bool fullscreen;
    bool launched;
    float now;
} nui_host_t;
nui_host_t *nk_host(nk_proc_t *p);

/* ---------------------------------------------------------------- app .par (par.c) */

/* registro: i .par in /sd/apps e quelli aperti da File */
typedef struct {
    char path[128];
    NFManifest man;
    uint32_t code, zone;                /* byte di codice (IRAM) e di zona (dati, statiche, heap) */
} nk_app_info_t;
int nk_registry_count(void);
const nk_app_info_t *nk_registry_get(int i);
const nk_app_info_t *nk_registry_for_type(const char *ext);   /* l'app che apre questa estensione */
bool nk_read_manifest(const char *path, NFManifest *out);
bool nk_read_info(const char *path, nk_app_info_t *out);
void nk_registry_scan(void);
void nk_install_bundled(void);

/* lancia (o riporta davanti) il .par, con un file da aprire (anche NULL): poi ui_switch_app(&app_par) */
bool nk_launch(const char *par, const char *file);
/* l'app davanti (di sistema) vuole un blocco da need: le app .par in background vanno nello swap e i
   loro posti tornano al sistema (in un lavoratore); done sul thread principale */
void nk_reclaim(size_t need, NFBlock done, void *ctx);
/* componenti di sistema con cache che possono andare nello swap (come didReceiveMemoryWarning):
   fn gira su un lavoratore quando serve RAM per l'app davanti o per avviare un processo */
void nk_pressure_register(void (*fn)(size_t need));
/* lo stesso, subito, da un lavoratore o da un task di sistema (mai dalla UI: scrive sulla scheda) */
void nk_make_room(size_t need);
/* lo stesso per una memoria precisa (MALLOC_CAP_EXEC | MALLOC_CAP_32BIT: la IRAM, dove sta il codice
   delle app .par): per chi la vuole, come le copertine di Spotify */
void nk_make_room_caps(size_t need, uint32_t caps);
/* NucleoMedia (nm_movie.c): i motori dei film di un processo, quando va in background e quando finisce */
void nm_proc_suspend(nk_proc_t *p);
bool nk_proc_front(const nk_proc_t *p);
void nm_proc_gone(nk_proc_t *p);
/* nf_net.c: richieste e pagine web delle app; in background si annullano, a processo finito si rendono */
void nf_net_proc_suspend(nk_proc_t *p);
void nf_net_proc_gone(nk_proc_t *p);
void nf_net_frame(nk_proc_t *p);        /* a ogni frame dell'app davanti: gli eventi della rete */
extern app_t app_par;

/* app in NucleoScript (nscript_app.c): il .par con NFProcessScript ha lo script dopo l'intestazione */
#define NK_SCRIPT_HEAP (15 * 1024 + 256)  /* zona 15680 B: come quella di Text, il posto non cresce */
#define NK_SCRIPT_DIR "/sd/apps/Claude"
void ns_app_main(uint32_t src_off, uint32_t src_len);   /* il punto d'ingresso, con il processo corrente */
bool ns_app_defers_home(void *ctx);                       /* ctx: quello del delegate */
/* par.c: scrive NK_SCRIPT_DIR/<name>.par (sostituisce quello con lo stesso nome) e lo mette nel registro e
   nella home (se c'e' posto); path: dove */
bool nk_script_write(const char *name, const uint8_t icon[7], const char *src, size_t n, char *path, size_t pn);

/* collegamenti nella home (NVS): percorsi dei .par */
#define NK_LINKS_MAX 8
int nk_links_count(void);
const nk_app_info_t *nk_link(int i);
bool nk_link_add(const char *par);
void nk_link_remove(int i);

/* ---------------------------------------------------------------- NucleoFoundation (nf.c) */

void nf_init(void);
void nk_init(void);                         /* all'avvio, prima del montaggio della scheda */
/* la shell torna alla home (ui.c) */
void ui_go_home(void);
void nf_tick(float now);                    /* timer del thread principale, dal frame della shell */
void nf_post_system(const char *name, void *object);
size_t nf_data_bytes_size(const NFData *d);

/* ---------------------------------------------------------------- NucleoUI (nui.c) */

/* lo strato degli avvisi, dei menu e delle richieste: sopra qualsiasi app */
void nui_overlay_frame(float now, float dt);
void nui_overlay_draw(float ox, float oy);
bool nui_overlay_touch(int phase, float x, float y, float vx, float vy);
void nui_overlay_dismiss(void);             /* l'app cambia: si chiude senza scelta */

/* un processo NUI dentro la finestra della shell */
void nui_host_frame(nui_host_t *h, float now, float dt);
void nui_host_draw(nui_host_t *h, float ox, float oy);
void nui_host_touch(nui_host_t *h, int phase, float x, float y, float vx, float vy);
bool nui_host_keyboard(nui_host_t *h);
bool nui_host_defers_home(nui_host_t *h);     /* tastiera o pulsanti in fondo: la chiusura vuole due swipe */
