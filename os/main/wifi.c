/*
 * Nucleo - Wi-Fi del profilo Rete (vedi wifi.h)
 *
 * Un task (core 0) esegue le richieste in ordine: uso, ricerca, collegamento, oblio. Il driver
 * (radio o, nell'emulatore, Ethernet) e' il servizio "wifi" del kernel: lo acquisisce il primo
 * uso, lo rilascia l'ultimo, e il kernel lo spegne dopo un minuto restituendo la sua RAM.
 * Lo stato si pubblica sotto un lock e la UI ne legge una copia.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#if CONFIG_NUCLEO_NET_EMULATOR
#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#else
#include "esp_wifi.h"
#endif
#include "runloop.h"
#include "kernel.h"
#include "net.h"
#include "wifi.h"
#include "media.h"
#include "nk.h"

static const char *TAG = "wifi";

#define EMU_SSID    "QEMU network"
#define RETRIES     3

enum { OP_USE, OP_SCAN, OP_JOIN, OP_FORGET };

typedef struct {
    int op;
    int on;
    char ssid[33];
    char pass[65];
} op_t;

static struct {
    QueueHandle_t q;
    portMUX_TYPE lock;
    wifi_info_t info;
    int users;                      /* del task di rete: 1 se la radio e' presa per chi la vuole */
    int wants;                      /* le richieste d'uso aperte (wifi_use), contate subito sotto lock */
    int64_t retry_us;               /* radio non partita (RAM): il prossimo tentativo */
    bool base_ready;
    bool want;                      /* c'e' una rete da raggiungere */
    volatile bool standby;          /* radio ferma per lo standby: le disconnessioni non si riprovano */
    int retries;
    char pass[65];
    esp_netif_t *netif;
#if CONFIG_NUCLEO_NET_EMULATOR
    esp_eth_handle_t eth;
    esp_eth_mac_t *mac;
    esp_eth_phy_t *phy;
    esp_eth_netif_glue_handle_t glue;
#endif
} N = { .lock = portMUX_INITIALIZER_UNLOCKED };

/* ---------------------------------------------------------------- stato pubblicato */

static void publish(wifi_state_t st, const char *err)
{
    portENTER_CRITICAL(&N.lock);
    N.info.state = st;
    if (err) {
        snprintf(N.info.error, sizeof(N.info.error), "%s", err);
    }
    if (st != WIFI_CONNECTED) {
        N.info.ip[0] = 0;
    }
    N.info.ver++;
    portEXIT_CRITICAL(&N.lock);
}

void wifi_brief(wifi_state_t *state, int8_t *rssi)
{
    portENTER_CRITICAL(&N.lock);
    *state = N.info.state;
    *rssi = N.info.rssi;
    portEXIT_CRITICAL(&N.lock);
}

void wifi_status(wifi_state_t *state, int8_t *rssi, char *ssid, char *err)
{
    portENTER_CRITICAL(&N.lock);
    *state = N.info.state;
    *rssi = N.info.rssi;
    memcpy(ssid, N.info.ssid, sizeof(N.info.ssid));
    memcpy(err, N.info.error, sizeof(N.info.error));
    portEXIT_CRITICAL(&N.lock);
}

void wifi_info(wifi_info_t *out)
{
    portENTER_CRITICAL(&N.lock);
    *out = N.info;
    portEXIT_CRITICAL(&N.lock);
}

static void set_ssid(const char *ssid)
{
    portENTER_CRITICAL(&N.lock);
    snprintf(N.info.ssid, sizeof(N.info.ssid), "%s", ssid);
    N.info.ver++;
    portEXIT_CRITICAL(&N.lock);
}

/* ---------------------------------------------------------------- reti salvate */

/*
 * Il portachiavi del Wi-Fi: fino a KC_MAX reti nella flash (impostazioni "nucleo"), ognuna con nome
 * ("wn<i>"), password ("wp<i>") e chiave WPA gia' calcolata ("wk<i>", il calcolo costa mezzo secondo).
 * In RAM solo i nomi; la password si legge quando ci si collega. "wifi_order" tiene gli indici dalla rete
 * usata per ultima: quando sono piene se ne va la meno usata. La rete di prima (wifi_ssid/wifi_pass)
 * entra da sola alla prima accensione.
 */
#define KC_MAX 8
static char s_kc[KC_MAX][33];
static char s_kc_order[KC_MAX + 1];
static int s_kc_cur = -1;               /* la rete scelta adesso */
static uint16_t s_kc_tried;             /* reti gia' provate in questo giro (bit) */
static bool s_kc_loaded;

static void kc_key(char out[8], char what, int i)
{
    out[0] = 'w';
    out[1] = what;
    out[2] = (char) ('0' + (i & 7));
    out[3] = 0;
}

static void kc_put(char what, int i, const char *v)
{
    char k[8];
    kc_key(k, what, i);
    cfg_put(k, v);
}

static void kc_touch(int slot)
{
    char o[KC_MAX + 1];
    int n = 0;
    o[n++] = (char) ('0' + slot);
    for (const char *c = s_kc_order; *c && n < KC_MAX; c++) {
        if (*c != '0' + slot) {
            o[n++] = *c;
        }
    }
    o[n] = 0;
    if (strcmp(o, s_kc_order)) {
        memcpy(s_kc_order, o, sizeof(o));
        cfg_put("wifi_order", s_kc_order);      /* solo quando cambia: la flash ferma la UI */
    }
}

static int kc_find(const char *ssid)
{
    for (int i = 0; ssid && ssid[0] && i < KC_MAX; i++) {
        if (!strcmp(s_kc[i], ssid)) {
            return i;
        }
    }
    return -1;
}

static int kc_count(void)
{
    int n = 0;
    for (int i = 0; i < KC_MAX; i++) {
        n += s_kc[i][0] != 0;
    }
    return n;
}

static void kc_load(void)
{
    if (s_kc_loaded) {
        return;
    }
    s_kc_loaded = true;
    for (int i = 0; i < KC_MAX; i++) {
        char k[8];
        kc_key(k, 'n', i);
        s_kc[i][0] = 0;
        cfg_get(k, s_kc[i], sizeof(s_kc[i]));
    }
    s_kc_order[0] = 0;
    cfg_get("wifi_order", s_kc_order, sizeof(s_kc_order));
    /* la rete di prima del portachiavi */
    char ssid[33] = "";
    cfg_get("wifi_ssid", ssid, sizeof(ssid));
    if (!kc_count() && ssid[0]) {
        char pass[65] = "", psk[65] = "";
        cfg_get("wifi_pass", pass, sizeof(pass));
        cfg_get("wifi_psk", psk, sizeof(psk));
        snprintf(s_kc[0], sizeof(s_kc[0]), "%s", ssid);
        kc_put('n', 0, ssid);
        kc_put('p', 0, pass);
        kc_put('k', 0, psk);
        cfg_put("wifi_pass", "");
        cfg_put("wifi_psk", "");
        memset(pass, 0, sizeof(pass));
        kc_touch(0);
        ESP_LOGI(TAG, "la rete salvata e' passata nel portachiavi");
    }
    /* l'ordine conosce solo reti che ci sono */
    char o[KC_MAX + 1];
    int n = 0;
    for (const char *c = s_kc_order; *c && n < KC_MAX; c++) {
        const int i = *c - '0';
        if (i >= 0 && i < KC_MAX && s_kc[i][0] && !memchr(o, *c, n)) {
            o[n++] = *c;
        }
    }
    for (int i = 0; i < KC_MAX && n < KC_MAX; i++) {
        if (s_kc[i][0] && !memchr(o, '0' + i, n)) {
            o[n++] = (char) ('0' + i);
        }
    }
    o[n] = 0;
    memcpy(s_kc_order, o, sizeof(o));
}

/* nuova (o la stessa con una password nuova): il posto libero, o quello della meno usata */
static int kc_add(const char *ssid, const char *pass)
{
    int slot = kc_find(ssid);
    for (int i = 0; slot < 0 && i < KC_MAX; i++) {
        if (!s_kc[i][0]) {
            slot = i;
        }
    }
    if (slot < 0) {
        const size_t n = strlen(s_kc_order);
        slot = n ? s_kc_order[n - 1] - '0' : KC_MAX - 1;
    }
    snprintf(s_kc[slot], sizeof(s_kc[slot]), "%s", ssid);
    kc_put('n', slot, ssid);
    kc_put('p', slot, pass ? pass : "");
    kc_put('k', slot, "");                      /* la chiave si ricalcola */
    kc_touch(slot);
    return slot;
}

static void kc_remove(int slot)
{
    if (slot < 0 || slot >= KC_MAX) {
        return;
    }
    s_kc[slot][0] = 0;
    kc_put('n', slot, "");
    kc_put('p', slot, "");
    kc_put('k', slot, "");
    char o[KC_MAX + 1];
    int n = 0;
    for (const char *c = s_kc_order; *c; c++) {
        if (*c != '0' + slot) {
            o[n++] = *c;
        }
    }
    o[n] = 0;
    memcpy(s_kc_order, o, sizeof(o));
    cfg_put("wifi_order", s_kc_order);
}

#if !CONFIG_NUCLEO_NET_EMULATOR
static bool s_no_psk;
#endif

/* la rete del posto slot diventa quella da raggiungere (password dalla flash) */
static bool kc_select(int slot)
{
    if (slot < 0 || slot >= KC_MAX || !s_kc[slot][0]) {
        return false;
    }
    char k[8];
    kc_key(k, 'p', slot);
    N.pass[0] = 0;
    cfg_get(k, N.pass, sizeof(N.pass));
    set_ssid(s_kc[slot]);
    s_kc_cur = slot;
#if !CONFIG_NUCLEO_NET_EMULATOR
    s_no_psk = false;
#endif
    N.want = true;
    return true;
}

/* la prossima rete salvata da provare fra quelle trovate dall'ultima ricerca (gia' in ordine di segnale) */
static int kc_next_visible(void)
{
    for (int i = 0; i < N.info.nap; i++) {
        const int slot = kc_find(N.info.ap[i].ssid);
        if (slot >= 0 && !(s_kc_tried & (1u << slot))) {
            return slot;
        }
    }
    return -1;
}

bool wifi_saved(const char *ssid)
{
    return kc_find(ssid) >= 0;
}

/* ---------------------------------------------------------------- eventi */

#if !CONFIG_NUCLEO_NET_EMULATOR
static char s_psk[65];              /* la chiave WPA2 gia' calcolata (vedi psk_prepare) */
static bool s_choosing;             /* piu' reti salvate: si cerca prima, poi si sceglie la migliore */
static void set_config(void);
#endif

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg;
    if (base == IP_EVENT && (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP)) {
        const ip_event_got_ip_t *e = data;
        portENTER_CRITICAL(&N.lock);
        snprintf(N.info.ip, sizeof(N.info.ip), IPSTR, IP2STR(&e->ip_info.ip));
        N.info.state = N.want ? WIFI_CONNECTED : WIFI_IDLE;
        N.info.error[0] = 0;
        N.info.rssi = -60;          /* finche' il task di rete non legge quello vero */
        N.info.ver++;
        portEXIT_CRITICAL(&N.lock);
        N.retries = 0;
        s_kc_tried = 0;
        if (s_kc_cur >= 0) {
            kc_touch(s_kc_cur);
            cfg_put("wifi_ssid", s_kc[s_kc_cur]);
        }
        ESP_LOGI(TAG, "collegato, indirizzo %s", N.info.ip);
        return;
    }
#if !CONFIG_NUCLEO_NET_EMULATOR
    if (base != WIFI_EVENT) {
        return;
    }
    if (id == WIFI_EVENT_STA_START && N.want) {
        if (kc_count() > 1 && esp_wifi_scan_start(NULL, false) == ESP_OK) {
            s_choosing = true;          /* il collegamento parte a ricerca finita, verso la rete migliore */
        } else {
            esp_wifi_connect();
        }
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        if (N.standby) {
            publish(WIFI_CONNECTING, NULL);     /* si ricollega al risveglio */
        } else if (!N.want) {
            publish(WIFI_IDLE, NULL);
#if !CONFIG_NUCLEO_NET_EMULATOR
        } else if (s_psk[0] && (d->reason == WIFI_REASON_AUTH_FAIL || d->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                                d->reason == WIFI_REASON_HANDSHAKE_TIMEOUT || d->reason == WIFI_REASON_MIC_FAILURE)) {
            ESP_LOGW(TAG, "la rete non accetta la chiave PSK (motivo %d): si usa la password", d->reason);
            s_no_psk = true;
            set_config();
            publish(WIFI_CONNECTING, NULL);
            esp_wifi_connect();
#endif
        } else if (N.info.state == WIFI_CONNECTED || ++N.retries < RETRIES) {
            publish(WIFI_CONNECTING, NULL);     /* caduta o primo tentativo andato male: si riprova */
            esp_wifi_connect();
        } else {
            const char *why = d->reason == WIFI_REASON_NO_AP_FOUND ? "NOT FOUND"
                              : (d->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || d->reason == WIFI_REASON_AUTH_FAIL ||
                                 d->reason == WIFI_REASON_HANDSHAKE_TIMEOUT || d->reason == WIFI_REASON_MIC_FAILURE)
                                ? "WRONG PASSWORD" : "CAN'T CONNECT";
            ESP_LOGW(TAG, "collegamento non riuscito (motivo %d)", d->reason);
            if (s_kc_cur >= 0) {
                s_kc_tried |= 1u << s_kc_cur;
            }
            const int next = kc_next_visible();
            if (next >= 0 && kc_select(next)) {
                ESP_LOGI(TAG, "si prova un'altra rete salvata");
                set_config();
                publish(WIFI_CONNECTING, NULL);
                esp_wifi_connect();
                return;
            }
            N.want = false;
            publish(WIFI_FAILED, why);
        }
    } else if (id == WIFI_EVENT_SCAN_DONE) {
        uint16_t n = 0;
        esp_wifi_scan_get_ap_num(&n);
        n = n > 24 ? 24 : n;
        wifi_ap_record_t *r = heap_caps_malloc(sizeof(wifi_ap_record_t) * (n ? n : 1), MALLOC_CAP_8BIT);
        wifi_ap_t ap[WIFI_SCAN_MAX];
        int k = 0;
        if (r && esp_wifi_scan_get_ap_records(&n, r) == ESP_OK) {
            /* gia' in ordine di segnale: si tiene la prima voce di ogni nome */
            for (int i = 0; i < n && k < WIFI_SCAN_MAX; i++) {
                const char *s = (const char *) r[i].ssid;
                if (!s[0]) {
                    continue;
                }
                bool dup = false;
                for (int j = 0; j < k; j++) {
                    dup |= !strcmp(ap[j].ssid, s);
                }
                if (dup) {
                    continue;
                }
                snprintf(ap[k].ssid, sizeof(ap[k].ssid), "%s", s);
                ap[k].rssi = r[i].rssi;
                ap[k].secure = r[i].authmode != WIFI_AUTH_OPEN;
                ap[k].saved = kc_find(s) >= 0;
                k++;
            }
        } else {
            esp_wifi_clear_ap_list();
        }
        heap_caps_free(r);
        int saved_seen = 0;
        for (int i = 0; i < k; i++) {
            saved_seen += ap[i].saved;
        }
        ESP_LOGI(TAG, "ricerca: %d reti in vista, %d salvate", k, saved_seen);     /* solo numeri: niente nomi */
        portENTER_CRITICAL(&N.lock);
        memcpy(N.info.ap, ap, sizeof(wifi_ap_t) * k);
        N.info.nap = k;
        N.info.scanning = false;
        N.info.ver++;
        portEXIT_CRITICAL(&N.lock);
        if (s_choosing) {
            /* la rete salvata con il segnale migliore (la lista e' gia' in ordine); nessuna in vista: l'ultima
               usata (magari e' nascosta) */
            s_choosing = false;
            int slot = -1;
            for (int i = 0; i < k && slot < 0; i++) {
                slot = kc_find(ap[i].ssid);
            }
            if (slot >= 0 && slot != s_kc_cur) {
                kc_select(slot);
                set_config();
                ESP_LOGI(TAG, "fra le reti salvate si sceglie quella con il segnale migliore");
            }
            if (N.want) {
                esp_wifi_connect();
            }
        }
    }
#endif
}

static void base_init(void)
{
    if (N.base_ready) {
        return;
    }
    esp_netif_init();
    const esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(e));
    }
    esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
#if !CONFIG_NUCLEO_NET_EMULATOR
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    N.netif = esp_netif_create_default_wifi_sta();
#endif
    N.base_ready = true;
}

static void load_saved(void);
#if !CONFIG_NUCLEO_NET_EMULATOR
static void set_config(void);
#endif

/* ---------------------------------------------------------------- driver (servizio del kernel) */

#if CONFIG_NUCLEO_NET_EMULATOR

/*
 * La radio vera costa piu' RAM dell'adattatore Ethernet di QEMU. Misurato sulla scheda: accenderla
 * toglie REAL_RADIO_KB di RAM interna (stack di rete e interfaccia sono gia' creati all'avvio).
 * L'emulatore occupa la differenza con blocchi della forma del driver Wi-Fi (pila del suo task,
 * buffer di ricezione statici, il resto a pezzi da 1 KB) e li libera quando il kernel spegne il
 * servizio: la RAM libera e la frammentazione seguono quelle della scheda.
 */
#define REAL_RADIO_KB   22
#define BALLAST_MAX     32
/* Sulla scheda il driver Wi-Fi ha anche variabili statiche, presenti dall'avvio anche a radio spenta:
   DRAM statica della build Rete 141488 byte sulla scheda, 123676 nell'emulatore (idf.py size) */
#define BOARD_STATIC_BYTES (141488 - 123676)
static void *s_ballast[BALLAST_MAX];
static int s_nballast;

static size_t ram_free(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
}

static void ballast_take(size_t eth_cost)
{
    static const int SHAPE[] = { 3584 + 360, 1600, 1600, 1600, 1600 };     /* task Wi-Fi, 4 RX statici */
    int need = REAL_RADIO_KB * 1024 - (int) eth_cost;
    for (size_t i = 0; need > 0 && s_nballast < BALLAST_MAX; i++) {
        const int want = i < sizeof(SHAPE) / sizeof(SHAPE[0]) ? SHAPE[i] : 1024;
        const int n = want < need ? want : need;
        void *p = heap_caps_malloc(n, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (!p) {
            break;                  /* come la radio vera: con questa RAM non sarebbe partita del tutto */
        }
        s_ballast[s_nballast++] = p;
        need -= n;
    }
    ESP_LOGI(TAG, "emulatore: radio come sulla scheda (Ethernet %u KB + %d KB di zavorra%s)",
             (unsigned) (eth_cost / 1024), (REAL_RADIO_KB * 1024 - (int) eth_cost - (need > 0 ? need : 0)) / 1024,
             need > 0 ? ", RAM finita" : "");
}

static void ballast_drop(void)
{
    while (s_nballast > 0) {
        heap_caps_free(s_ballast[--s_nballast]);
    }
}

static bool radio_start(void)
{
    base_init();
    const size_t before = ram_free();
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    N.netif = esp_netif_new(&cfg);
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    N.mac = esp_eth_mac_new_openeth(&mac_cfg);
    N.phy = esp_eth_phy_new_dp83848(&phy_cfg);
    esp_eth_config_t ec = ETH_DEFAULT_CONFIG(N.mac, N.phy);
    if (!N.netif || !N.mac || !N.phy || esp_eth_driver_install(&ec, &N.eth) != ESP_OK) {
        /* niente a meta': quello che e' partito si smonta, o ogni tentativo lascerebbe RAM indietro */
        if (N.phy) {
            N.phy->del(N.phy);
            N.phy = NULL;
        }
        if (N.mac) {
            N.mac->del(N.mac);
            N.mac = NULL;
        }
        if (N.netif) {
            esp_netif_destroy(N.netif);
            N.netif = NULL;
        }
        N.eth = NULL;
        if (ram_free() < 16 * 1024) {
            ESP_LOGW(TAG, "scheda di rete non avviata: RAM libera %u KB", (unsigned) (ram_free() / 1024));
        } else {
            ESP_LOGW(TAG, "nessuna scheda di rete (lancia l'emulatore con --http PORTA)");
        }
        return false;
    }
    N.glue = esp_eth_new_netif_glue(N.eth);
    esp_netif_attach(N.netif, N.glue);
    esp_eth_start(N.eth);
    const size_t after = ram_free();
    ballast_take(before > after ? before - after : 0);
    publish(WIFI_IDLE, NULL);
    return true;
}

static void radio_stop(void)
{
    ballast_drop();
    if (N.eth) {
        esp_eth_stop(N.eth);
        esp_eth_del_netif_glue(N.glue);
        esp_eth_driver_uninstall(N.eth);
        N.eth = NULL;
    }
    if (N.phy) {
        N.phy->del(N.phy);
        N.phy = NULL;
    }
    if (N.mac) {
        N.mac->del(N.mac);
        N.mac = NULL;
    }
    if (N.netif) {
        esp_netif_destroy(N.netif);
        N.netif = NULL;
    }
    publish(WIFI_OFF, NULL);
}

static void radio_connect(void)
{
    /* la LAN di QEMU c'e' gia': l'indirizzo arriva col DHCP, o e' gia' arrivato */
    esp_netif_ip_info_t ip = { 0 };
    if (N.netif && esp_netif_get_ip_info(N.netif, &ip) == ESP_OK && ip.ip.addr) {
        portENTER_CRITICAL(&N.lock);
        snprintf(N.info.ip, sizeof(N.info.ip), IPSTR, IP2STR(&ip.ip));
        N.info.state = WIFI_CONNECTED;
        N.info.error[0] = 0;
        N.info.ver++;
        portEXIT_CRITICAL(&N.lock);
        return;
    }
    publish(WIFI_CONNECTING, NULL);
}

static void radio_scan(void)
{
    portENTER_CRITICAL(&N.lock);
    snprintf(N.info.ap[0].ssid, sizeof(N.info.ap[0].ssid), EMU_SSID);
    N.info.ap[0].rssi = -42;
    N.info.ap[0].secure = true;     /* qualunque password va bene: cosi' anche la tastiera si prova */
    N.info.nap = 1;
    N.info.scanning = false;
    N.info.ver++;
    portEXIT_CRITICAL(&N.lock);
}

#else

static bool radio_start(void)
{
    const int64_t t0 = esp_timer_get_time();
    base_init();
    const int64_t t1 = esp_timer_get_time();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t e = esp_wifi_init(&cfg);
    const int64_t t2 = esp_timer_get_time();
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "radio non avviata: %s", esp_err_to_name(e));
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    /* la rete salvata si imposta prima dell'avvio: il collegamento parte una volta, da STA_START */
    load_saved();
    if (N.want) {
        set_config();
        publish(WIFI_CONNECTING, "");
    }
    const int64_t t3 = esp_timer_get_time();
    e = esp_wifi_start();
    if (e != ESP_OK) {
        esp_wifi_deinit();
        ESP_LOGW(TAG, "radio non avviata: %s", esp_err_to_name(e));
        return false;
    }
    ESP_LOGI(TAG, "radio avviata in %lld ms: rete %lld, init %lld, configurazione %lld, start %lld",
             (long long) (esp_timer_get_time() - t0) / 1000, (long long) (t1 - t0) / 1000, (long long) (t2 - t1) / 1000,
             (long long) (t3 - t2) / 1000, (long long) (esp_timer_get_time() - t3) / 1000);
    publish(WIFI_IDLE, NULL);
    return true;
}

static void radio_stop(void)
{
    N.want = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    publish(WIFI_OFF, NULL);
}

/*
 * Con WPA2 il driver ricava la chiave dalla password con PBKDF2-SHA1 (4096 giri, due blocchi): un
 * secondo di CPU sul core 0 a ogni accensione della radio, e la UI salta. La chiave si calcola qui
 * una volta, nel task di rete a bassa priorita', si salva in NVS e al driver va la PSK di 64 cifre
 * esadecimali, che usa cosi' com'e'. Se la rete la rifiuta (solo WPA3) si torna alla password.
 */
static void pbkdf2_sha1(const char *pass, const uint8_t *salt, size_t sl, uint8_t out[32])
{
    mbedtls_md_context_t c;
    mbedtls_md_init(&c);
    mbedtls_md_setup(&c, mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), 1);
    mbedtls_md_hmac_starts(&c, (const uint8_t *) pass, strlen(pass));
    for (uint8_t blk = 1; blk <= 2; blk++) {
        const uint8_t be[4] = { 0, 0, 0, blk };
        uint8_t u[20], t[20];
        mbedtls_md_hmac_reset(&c);
        mbedtls_md_hmac_update(&c, salt, sl);
        mbedtls_md_hmac_update(&c, be, 4);
        mbedtls_md_hmac_finish(&c, u);
        memcpy(t, u, 20);
        for (int i = 1; i < 4096; i++) {
            mbedtls_md_hmac_reset(&c);
            mbedtls_md_hmac_update(&c, u, 20);
            mbedtls_md_hmac_finish(&c, u);
            for (int j = 0; j < 20; j++) {
                t[j] ^= u[j];
            }
        }
        memcpy(out + (blk - 1) * 20, t, blk == 1 ? 20 : 12);
    }
    mbedtls_md_free(&c);
}

#if defined(NUCLEO_WIFI_CYCLE)
/* vettore di prova di IEEE 802.11i: "password" sulla rete "IEEE" */
void wifi_selftest(void)
{
    uint8_t k[32];
    char hex[65];
    pbkdf2_sha1("password", (const uint8_t *) "IEEE", 4, k);
    for (int i = 0; i < 32; i++) {
        snprintf(hex + 2 * i, 3, "%02x", k[i]);
    }
    ESP_LOGI(TAG, "PBKDF2 di prova: %s (%s)", hex,
             strcmp(hex, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e") ? "SBAGLIATO" : "giusto");
}
#endif

static void psk_prepare(void)
{
    s_psk[0] = 0;
    const size_t pl = strlen(N.pass);
    if (pl < 8 || pl > 63 || s_no_psk) {
        return;                     /* rete aperta, PSK gia' esadecimale o rifiutata */
    }
    char saved[65] = "", key[8];
    kc_key(key, 'k', s_kc_cur >= 0 ? s_kc_cur : 0);
    cfg_get(key, saved, sizeof(saved));
    if (strlen(saved) == 64) {
        memcpy(s_psk, saved, sizeof(s_psk));
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    uint8_t k[32];
    pbkdf2_sha1(N.pass, (const uint8_t *) N.info.ssid, strlen(N.info.ssid), k);
    for (int i = 0; i < 32; i++) {
        snprintf(s_psk + 2 * i, 3, "%02x", k[i]);
    }
    memset(k, 0, sizeof(k));
    if (s_kc_cur >= 0) {
        cfg_put(key, s_psk);
    }
    ESP_LOGI(TAG, "chiave della rete calcolata in %lld ms e salvata", (long long) (esp_timer_get_time() - t0) / 1000);
}

static void set_config(void)
{
    wifi_config_t c = { 0 };
    psk_prepare();
    const char *pw = s_psk[0] ? s_psk : N.pass;
    /* 32 caratteri di nome e 64 di password riempiono i campi del driver: lo zero finale non serve */
    memcpy(c.sta.ssid, N.info.ssid, strnlen(N.info.ssid, sizeof(c.sta.ssid)));
    memcpy(c.sta.password, pw, strnlen(pw, sizeof(c.sta.password)));
    c.sta.threshold.authmode = N.pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    c.sta.pmf_cfg.capable = true;
    esp_wifi_set_config(WIFI_IF_STA, &c);
    N.retries = 0;
}

static void radio_connect(void)
{
    esp_wifi_disconnect();
    set_config();
    publish(WIFI_CONNECTING, "");
    esp_wifi_connect();
}

static void radio_scan(void)
{
    if (esp_wifi_scan_start(NULL, false) != ESP_OK) {
        portENTER_CRITICAL(&N.lock);
        N.info.scanning = false;
        portEXIT_CRITICAL(&N.lock);
    }
}

#endif

/* quanto si libera prima di accendere la radio: il suo costo misurato sulla scheda (21 KB, a blocchi
   piccoli) piu' un margine per i primi pacchetti; .ram qui sotto e' il picco con traffico pieno */
#define RADIO_ROOM  (24 * 1024)

static bool radio_wanted(void);
static kservice_t s_radio = {
    .name = "wifi",
    .ram = 40 * 1024,
#if defined(NUCLEO_WIFI_CYCLE) || defined(NUCLEO_LEAK_TEST)
    .linger_ms = 1000,
#else
    .linger_ms = 60000,             /* passare da un'app all'altra non deve ricollegare */
#endif
    .start = radio_start,
    .stop = radio_stop,
    .wanted = radio_wanted,
};

void wifi_standby(bool sleep)
{
#if CONFIG_NUCLEO_NET_EMULATOR
    (void) sleep;                   /* nell'emulatore la rete e' un cavo: non dorme */
#else
    if (!k_running(&s_radio)) {
        return;
    }
    if (sleep) {
        N.standby = true;
        esp_wifi_stop();
    } else {
        N.standby = false;
        N.retries = 0;
        esp_wifi_start();           /* STA_START: si ricollega alla rete salvata */
    }
#endif
}

/* ---------------------------------------------------------------- task di rete */

static void load_saved(void)
{
    kc_load();
    s_kc_tried = 0;
    /* l'ultima usata; con piu' reti la ricerca all'avvio puo' sceglierne una con un segnale migliore */
    if (!(s_kc_order[0] && kc_select(s_kc_order[0] - '0'))) {
        N.want = false;
        N.pass[0] = 0;
        s_kc_cur = -1;
#if CONFIG_NUCLEO_NET_EMULATOR
        /* nell'emulatore la LAN di QEMU c'e' sempre, come una rete di casa gia' nota */
        set_ssid(EMU_SSID);
        N.want = true;
#else
        set_ssid("");
#endif
    }
}

static bool radio_wanted(void)
{
    portENTER_CRITICAL(&N.lock);
    const bool w = N.wants > 0;
    portEXIT_CRITICAL(&N.lock);
    return w;
}

/*
 * Dal task di rete: la radio presa o resa secondo le richieste aperte. Le richieste si contano in wifi_use
 * (sotto lock, subito), qui si riconcilia: un messaggio in piu' o in meno nella coda non sbilancia niente,
 * e il task lo rifa' da solo ogni 3 s. Una radio che non parte per la RAM si riprova dopo 5 s.
 */
static void use_sync(void)
{
    const bool want = radio_wanted();
    if (want && N.users == 0) {
        if (esp_timer_get_time() < N.retry_us) {
            return;
        }
        if (!k_running(&s_radio)) {
            /* la radio vuole ~26 KB: quello che non lavora (app in background, cache, servizi
               inattivi) va nello swap prima; resta in RAM solo cio' che e' attivo */
            nk_make_room(RADIO_ROOM);
        }
        if (!k_acquire(&s_radio)) {
            N.retry_us = esp_timer_get_time() + 5000000LL;
            media_status_t ms;
            media_status(&ms);
            publish(WIFI_FAILED, ms.state == MEDIA_PLAYING ? "MUSIC IS USING THE MEMORY" : "NOT ENOUGH MEMORY");
            return;
        }
        N.users = 1;
        N.retry_us = 0;
#if CONFIG_NUCLEO_NET_EMULATOR
        load_saved();
        if (N.want) {
            radio_connect();
        }
#endif
    } else if (!want && N.users > 0) {
        N.users = 0;
        k_release(&s_radio);        /* il kernel spegne la radio fra un minuto, se nessuno la riprende */
    }
}

/* segnale della rete collegata, per le tacche della barra di stato */
static void update_rssi(void)
{
    int8_t r = 0;
#if CONFIG_NUCLEO_NET_EMULATOR
    r = -42;
#else
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        r = ap.rssi;
    }
#endif
    portENTER_CRITICAL(&N.lock);
    N.info.rssi = r;
    portEXIT_CRITICAL(&N.lock);
}

/* il gestore della rete vive solo con la radio accesa o con richieste in coda: spento, la sua pila
   (4 KB) torna alla RAM; la prima richiesta lo ricrea (post) */
static volatile bool s_net_on;
static portMUX_TYPE s_net_lock = portMUX_INITIALIZER_UNLOCKED;

static void net_task(void *arg)
{
    (void) arg;
    op_t o;
    for (;;) {
        if (xQueueReceive(N.q, &o, pdMS_TO_TICKS(3000)) != pdTRUE) {
            if (N.info.state == WIFI_CONNECTED) {
                update_rssi();
            }
            use_sync();                 /* richieste e radio d'accordo anche se un messaggio e' mancato */
            bool quit = false;
            portENTER_CRITICAL(&s_net_lock);
            if (!k_running(&s_radio) && !radio_wanted() && uxQueueMessagesWaiting(N.q) == 0) {
                s_net_on = false;
                quit = true;
            }
            portEXIT_CRITICAL(&s_net_lock);
            if (quit) {
                vTaskDelete(NULL);
            }
            continue;
        }
        switch (o.op) {
        case OP_USE:
            use_sync();
            break;
        case OP_SCAN:
            if (k_running(&s_radio)) {
                radio_scan();
            }
            break;
        case OP_JOIN: {
            /* nel portachiavi prima: anche se il collegamento cade, al prossimo avvio si riprova. o.on: una
               rete gia' salvata, con la sua password */
            kc_load();
            const int slot = o.on && kc_find(o.ssid) >= 0 ? kc_find(o.ssid) : kc_add(o.ssid, o.pass);
            kc_touch(slot);
            kc_select(slot);
            s_kc_tried = 0;
            if (k_running(&s_radio)) {
                radio_connect();
            }
            break;
        }
        case OP_FORGET: {
            /* via dal portachiavi la rete di adesso; se ce ne sono altre si passa alla piu' usata */
            kc_load();
            kc_remove(s_kc_cur >= 0 ? s_kc_cur : kc_find(N.info.ssid));
            s_kc_cur = -1;
            N.pass[0] = 0;
            N.want = false;
            set_ssid("");
#if !CONFIG_NUCLEO_NET_EMULATOR
            if (k_running(&s_radio)) {
                esp_wifi_disconnect();
            }
#endif
            if (s_kc_order[0] && kc_select(s_kc_order[0] - '0')) {
                if (k_running(&s_radio)) {
                    radio_connect();
                }
                break;
            }
            publish(k_running(&s_radio) ? WIFI_IDLE : WIFI_OFF, "");
            break;
        }
        }
        memset(&o, 0, sizeof(o));   /* la password non resta in giro sullo stack */
    }
}

static void post(const op_t *o)
{
    if (!N.q) {
        return;
    }
    /* coda piena: un attimo di attesa; una richiesta d'uso persa la recupera comunque use_sync */
    const bool sent = xQueueSend(N.q, o, pdMS_TO_TICKS(o->op == OP_USE ? 0 : 50)) == pdTRUE;
    if (!sent && o->op != OP_USE) {
        ESP_LOGW(TAG, "rete: richiesta %d persa (coda piena)", o->op);
    }
    /* il task deve esserci anche se il messaggio non e' entrato: e' lui che riconcilia */
    {
        bool start = false;
        portENTER_CRITICAL(&s_net_lock);
        if (!s_net_on) {
            s_net_on = true;
            start = true;
        }
        portEXIT_CRITICAL(&s_net_lock);
        if (start && xTaskCreatePinnedToCore(net_task, "net", 4096, NULL, RL_PRIO_UTILITY, NULL, 0) != pdPASS) {
            s_net_on = false;
        }
    }
}

void wifi_use(bool on)
{
    portENTER_CRITICAL(&N.lock);
    if (on) {
        N.wants++;
    } else if (N.wants > 0) {
        N.wants--;
    }
    portEXIT_CRITICAL(&N.lock);
    const op_t o = { .op = OP_USE };
    post(&o);
}

void wifi_scan(void)
{
    portENTER_CRITICAL(&N.lock);
    N.info.scanning = true;
    N.info.ver++;
    portEXIT_CRITICAL(&N.lock);
    const op_t o = { .op = OP_SCAN };
    post(&o);
}

void wifi_join(const char *ssid, const char *pass)
{
    op_t o = { .op = OP_JOIN, .on = pass == NULL };     /* NULL: la password del portachiavi */
    snprintf(o.ssid, sizeof(o.ssid), "%s", ssid);
    snprintf(o.pass, sizeof(o.pass), "%s", pass ? pass : "");
    post(&o);
    memset(&o, 0, sizeof(o));
}

void wifi_forget(void)
{
    const op_t o = { .op = OP_FORGET };
    post(&o);
}

#if defined(NUCLEO_WIFI_SET)
/*
 * Build di servizio: nomi e password di reti da un file fuori dal repository (-D NUCLEO_WIFI_SET_FILE=percorso,
 * due righe per rete: nome, password), salvati nel portachiavi come dalla pagina Wi-Fi. Con una rete sola
 * diventa anche quella scelta; con piu' reti la scelta resta (le altre si usano quando quella non c'e').
 * Nel log nessun valore.
 */
extern const char wifi_set_start[] asm("_binary_wifi_set_txt_start");
extern const char wifi_set_end[] asm("_binary_wifi_set_txt_end");

/* una riga del file: false alla fine o se e' troppo lunga */
static bool set_line(const char **p, const char *e, char *out, size_t n)
{
    const char *nl = memchr(*p, '\n', e - *p);
    size_t l = nl ? (size_t) (nl - *p) : (size_t) (e - *p);
    while (l && ((*p)[l - 1] == '\0' || (*p)[l - 1] == '\r')) {
        l--;                            /* il file incorporato finisce con uno zero */
    }
    if (l >= n) {
        return false;
    }
    memcpy(out, *p, l);
    out[l] = 0;
    *p = nl ? nl + 1 : e;
    return true;
}

static void wifi_set_from_build(void)
{
    const char *p = wifi_set_start, *e = wifi_set_end;
    char first[33] = "";
    int saved = 0;
    kc_load();
    while (p < e && *p) {
        char ssid[33], pass[65];
        if (!set_line(&p, e, ssid, sizeof(ssid)) || !ssid[0] || !set_line(&p, e, pass, sizeof(pass))) {
            ESP_LOGW(TAG, "reti della build: formato non valido dopo %d", saved);
            break;
        }
        kc_add(ssid, pass);             /* nel portachiavi, come dalla pagina Wi-Fi */
        if (!saved) {
            snprintf(first, sizeof(first), "%s", ssid);
        }
        saved++;
        memset(pass, 0, sizeof(pass));
    }
    char cur[33] = "";
    cfg_get("wifi_ssid", cur, sizeof(cur));
    if (saved == 1 || (saved && !cur[0])) {
        cfg_put("wifi_ssid", first);
    }
    memset(first, 0, sizeof(first));
    ESP_LOGI(TAG, "reti della build salvate nel portachiavi: %d", saved);
}
#endif

void wifi_init(void)
{
    N.q = xQueueCreate(6, sizeof(op_t));
#if CONFIG_NUCLEO_NET_EMULATOR
    /* come la parte statica del driver Wi-Fi della scheda: presa all'avvio e mai resa */
    if (heap_caps_malloc(BOARD_STATIC_BYTES, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL)) {
        ESP_LOGI(TAG, "emulatore: %d byte fissi come le variabili statiche del Wi-Fi della scheda", BOARD_STATIC_BYTES);
    }
#endif
    /*
     * Stack TCP/IP, ciclo degli eventi e interfaccia restano per sempre (esp-netif non li smonta):
     * creati qui, all'avvio, stanno in fondo alla RAM. Creati alla prima accensione della radio
     * finivano in mezzo al blocco libero piu' grande e lo spezzavano per sempre (misurato: da 61 a 14 KB).
     */
    base_init();
#if defined(NUCLEO_WIFI_SET)
    wifi_set_from_build();
#endif
    char ssid[33] = "";
    cfg_get("wifi_ssid", ssid, sizeof(ssid));
    set_ssid(ssid);
    N.info.state = WIFI_OFF;
    s_net_on = true;
    xTaskCreatePinnedToCore(net_task, "net", 4096, NULL, RL_PRIO_UTILITY, NULL, 0);
}
